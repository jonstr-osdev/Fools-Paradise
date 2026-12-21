/*************************************************************************************//*
/
/ JON-STR 06-29-2026
/  - Intel HD Audio controller driver
/  - PCI discovery, CORB/RIRB, codec enumeration, WAV playback
/
*//*************************************************************************************/

#include "hda.h"
#include "pci.h"
#include "../arch/io.h"
#include "../arch/idt.h"
#include "../arch/pit.h"
#include "../arch/asm.h"
#include "../mm/pmm.h"
#include "../stdlib/string.h"
#include "../dbg.h"

/* ---- singleton controller ---- */

static hda_controller_t hda;

/* ================================================================
 * MMIO helpers
 * ================================================================ */

static inline u8 hda_read8(u32 offset)
{
    return *(volatile u8 *)(hda.mmio_base + offset);
}

static inline u16 hda_read16(u32 offset)
{
    return *(volatile u16 *)(hda.mmio_base + offset);
}

static inline u32 hda_read32(u32 offset)
{
    return *(volatile u32 *)(hda.mmio_base + offset);
}

static inline void hda_write8(u32 offset, u8 val)
{
    *(volatile u8 *)(hda.mmio_base + offset) = val;
}

static inline void hda_write16(u32 offset, u16 val)
{
    *(volatile u16 *)(hda.mmio_base + offset) = val;
}

static inline void hda_write32(u32 offset, u32 val)
{
    *(volatile u32 *)(hda.mmio_base + offset) = val;
}

/* ---- stream descriptor helpers ---- */

static inline u32 hda_sd_offset(u8 stream_idx)
{
    return HDA_SD_BASE + (u32)stream_idx * HDA_SD_SIZE;
}

static inline u32 hda_sd_read32(u8 stream_idx, u32 reg)
{
    return hda_read32(hda_sd_offset(stream_idx) + reg);
}

static inline void hda_sd_write32(u8 stream_idx, u32 reg, u32 val)
{
    hda_write32(hda_sd_offset(stream_idx) + reg, val);
}

static inline void hda_sd_write16(u8 stream_idx, u32 reg, u16 val)
{
    hda_write16(hda_sd_offset(stream_idx) + reg, val);
}

static inline u8 hda_sd_read8(u8 stream_idx, u32 reg)
{
    return hda_read8(hda_sd_offset(stream_idx) + reg);
}

static inline void hda_sd_write8(u8 stream_idx, u32 reg, u8 val)
{
    hda_write8(hda_sd_offset(stream_idx) + reg, val);
}

/* ---- DMA buffer allocation (pattern from xhci.c) ---- */

static void *hda_dma_alloc(u32 pages)
{
    void *mem = pmm_alloc_pages(pages);
    if (!mem)
    {
        dbg_printf("HDA DMA: alloc failed (%d pages)\r\n", pages);
        return (0);
    }
    memset(mem, 0, pages * 4096);
    return mem;
}

/* compute HDA stream format register value from sample rate, bits, channels */
static u16 hda_compute_format(u32 sample_rate, u16 bits, u16 channels)
{
    u16 fmt = 0;

    /* base rate */
    if (sample_rate == 44100 || sample_rate == 22050 || sample_rate == 11025)
    {
        fmt |= HDA_FMT_BASE_44K;
    }

    /* multiplier and divisor */
    if (sample_rate == 48000 || sample_rate == 44100)
    {
        fmt |= HDA_FMT_MULT(1) | HDA_FMT_DIV(1);
    }
    else if (sample_rate == 96000)
    {
        fmt |= HDA_FMT_MULT(2) | HDA_FMT_DIV(1);
    }
    else if (sample_rate == 192000)
    {
        fmt |= HDA_FMT_MULT(4) | HDA_FMT_DIV(1);
    }
    else if (sample_rate == 24000)
    {
        fmt |= HDA_FMT_MULT(1) | HDA_FMT_DIV(2);
    }
    else if (sample_rate == 16000)
    {
        fmt |= HDA_FMT_MULT(1) | HDA_FMT_DIV(3);
    }
    else if (sample_rate == 8000)
    {
        fmt |= HDA_FMT_MULT(1) | HDA_FMT_DIV(6);
    }
    else if (sample_rate == 22050)
    {
        fmt |= HDA_FMT_MULT(1) | HDA_FMT_DIV(2);
    }
    else if (sample_rate == 11025)
    {
        fmt |= HDA_FMT_MULT(1) | HDA_FMT_DIV(4);
    }
    else
    {
        fmt |= HDA_FMT_MULT(1) | HDA_FMT_DIV(1);
    }

    /* bits per sample */
    if (bits == 16)
    {
        fmt |= HDA_FMT_BITS_16;
    }
    else if (bits == 32)
    {
        fmt |= HDA_FMT_BITS_32;
    }

    /* channels */
    fmt |= HDA_FMT_CHAN(channels);

    return fmt;
}

/* ================================================================
 * Immediate Command interface -- codec verb send/receive
 * ================================================================ */

/* send a verb to the codec via the Immediate Command interface */
static u32 hda_codec_verb(u8 codec_addr, u16 nid, u32 verb)
{
    u32 cmd = ((u32)codec_addr << 28) | ((u32)nid << 20) | (verb & 0xFFFFF);

    /* wait for any previous IC to finish */
    u64 deadline = pit_timestamp_us() + 100000ULL; /* 100ms */
    while (hda_read16(HDA_REG_ICS) & HDA_ICS_ICB)
    {
        if (pit_timestamp_us() >= deadline)
        {
            dbg_printf("HDA: IC busy timeout\r\n");
            return 0;
        }
        __asm__ volatile("pause");
    }

    /* write command, then trigger execution */
    hda_write32(HDA_REG_ICW, cmd);
    hda_write16(HDA_REG_ICS, HDA_ICS_ICB);

    /* poll for completion -- ICB clears when command finishes */
    deadline = pit_timestamp_us() + 100000ULL;
    while (hda_read16(HDA_REG_ICS) & HDA_ICS_ICB)
    {
        if (pit_timestamp_us() >= deadline)
        {
            dbg_printf("HDA: verb timeout (cmd=0x%x)\r\n", cmd);
            return 0;
        }
        __asm__ volatile("pause");
    }

    /* check for valid response */
    if (!(hda_read16(HDA_REG_ICS) & HDA_ICS_IRV))
    {
        dbg_printf("HDA: no response (cmd=0x%x)\r\n", cmd);
        return 0;
    }

    return hda_read32(HDA_REG_IRR);
}

/* convenience wrappers */
static u32 hda_get_param(u16 nid, u8 param_id)
{
    return hda_codec_verb(hda.codec_addr, nid, HDA_VERB_GET_PARAM | param_id);
}

static void hda_set_verb(u16 nid, u32 verb)
{
    hda_codec_verb(hda.codec_addr, nid, verb);
}

/* ================================================================
 * Codec topology walker -- find DAC + output pin
 * ================================================================ */

static bool hda_find_output_path(void)
{
    /* get root node subnodes (function groups) */
    u32 subnode = hda_get_param(0x00, HDA_PARAM_SUBNODE_CNT);
    u16 fg_start = (u16)((subnode >> 16) & 0xFF);
    u16 fg_count = (u16)(subnode & 0xFF);
    dbg_printf("HDA: root subnodes: start=%d count=%d\r\n", fg_start, fg_count);

    for (u16 fg = fg_start; fg < fg_start + fg_count; fg++)
    {
        /* check function group type (must be audio = 0x01) */
        u32 fg_type = hda_get_param(fg, HDA_PARAM_FN_GROUP_TYPE) & 0xFF;
        if (fg_type != 0x01)
        {
            continue;
        }

        /* power on the function group */
        hda_set_verb(fg, HDA_VERB_SET_POWER | 0x00);
        pit_sleep_ms(10);

        /* enumerate widgets in this function group */
        u32 widget_sub = hda_get_param(fg, HDA_PARAM_SUBNODE_CNT);
        u16 w_start = (u16)((widget_sub >> 16) & 0xFF);
        u16 w_count = (u16)(widget_sub & 0xFF);
        dbg_printf("HDA: FG %d widgets: start=%d count=%d\r\n", fg, w_start, w_count);

        u16 first_dac = 0;
        u16 first_pin = 0;

        for (u16 w = w_start; w < w_start + w_count; w++)
        {
            u32 caps = hda_get_param(w, HDA_PARAM_AUDIO_WIDGET);
            u8 wtype = (caps >> 20) & 0xF;

            if (wtype == HDA_WIDGET_AUD_OUT && first_dac == 0)
            {
                first_dac = w;
                dbg_printf("HDA: found DAC at NID %d\r\n", w);
            }
            else if (wtype == HDA_WIDGET_PIN && first_pin == 0)
            {
                /* check pin capabilities -- must support output */
                u32 pcaps = hda_get_param(w, HDA_PARAM_PIN_CAPS);
                if (pcaps & (1u << 4))  /* output capable */
                {
                    first_pin = w;
                    dbg_printf("HDA: found output pin at NID %d\r\n", w);
                }
            }

            if (first_dac && first_pin)
            {
                break;
            }
        }

        if (first_dac && first_pin)
        {
            hda.dac_nid = first_dac;
            hda.pin_nid = first_pin;
            return true;
        }
    }

    dbg_printf("HDA: no DAC+pin output path found\r\n");
    return false;
}

/* ================================================================
 * Output stream configuration
 * ================================================================ */

static bool hda_setup_output_stream(void)
{
    /* GCAP tells us how many input/output streams exist
     * bits 15:12 = num output streams
     * bits 11:8  = num input streams
     * bits 7:4   = num bidi streams
     */
    u16 gcap = hda_read16(HDA_REG_GCAP);
    u8 num_iss = (gcap >> 8) & 0x0F;
    u8 num_oss = (gcap >> 12) & 0x0F;
    dbg_printf("HDA: GCAP=0x%x ISS=%d OSS=%d\r\n", gcap, num_iss, num_oss);

    if (num_oss == 0)
    {
        dbg_printf("HDA: no output streams available\r\n");
        return false;
    }

    /* first output stream descriptor is after all input stream descriptors */
    hda.out_stream_idx = num_iss;
    dbg_printf("HDA: using output stream descriptor index %d\r\n", hda.out_stream_idx);

    /* allocate BDL: 256 entries * 16 bytes = 4096 bytes = 1 page */
    hda.bdl = (hda_bdl_entry_t *)hda_dma_alloc(1);
    if (!hda.bdl)
    {
        dbg_printf("HDA: BDL alloc failed\r\n");
        return false;
    }

    return true;
}

/* apply cached master volume/mute to DAC and output pin amplifiers */
static void _hda_apply_amp(void)
{
    u32 max_step = hda.amp_steps ? (u32)hda.amp_steps : 0x7Fu;
    u32 gain = ((u32)hda.volume_pct * max_step + 50u) / 100u;

    if (gain > 0x7Fu)
    {
        gain = 0x7Fu;
    }

    if (hda.muted || hda.volume_pct == 0)
    {
        gain |= HDA_AMP_MUTE;
    }

    hda_set_verb(hda.dac_nid,
                 HDA_VERB_SET_AMP_GAIN | HDA_AMP_SET_OUTPUT |
                 HDA_AMP_SET_LR | gain);
    hda_set_verb(hda.pin_nid,
                 HDA_VERB_SET_AMP_GAIN | HDA_AMP_SET_OUTPUT |
                 HDA_AMP_SET_LR | gain);
}

/* configure the DAC and pin widgets for playback */
static void hda_configure_codec(u16 hda_format)
{
    u8 stream_id = 1;  /* stream tag (1-15), matches SD_CTL stream number */

    /* set DAC converter stream/channel: stream_id in bits 7:4, channel 0 */
    hda_set_verb(hda.dac_nid, HDA_VERB_SET_STREAM | ((u32)stream_id << 4));

    /* set DAC converter format */
    hda_set_verb(hda.dac_nid, HDA_VERB_SET_FORMAT | hda_format);

    /* power on DAC */
    hda_set_verb(hda.dac_nid, HDA_VERB_SET_POWER | 0x00);

    /* set pin widget: enable output, set EAPD if the pin has it */
    hda_set_verb(hda.pin_nid, HDA_VERB_SET_PIN_CTRL | HDA_PIN_OUT_EN);
    hda_set_verb(hda.pin_nid, HDA_VERB_SET_EAPD | 0x02);  /* EAPD enable */

    /* power on pin */
    hda_set_verb(hda.pin_nid, HDA_VERB_SET_POWER | 0x00);

    /* apply cached volume and mute state to DAC and output pin */
    _hda_apply_amp();
}

/* ================================================================
 * WAV parser
 * ================================================================ */

static bool wav_parse(u8 *data, u32 size, wav_info_t *info)
{
    if (size < sizeof(wav_riff_header_t) + sizeof(wav_chunk_header_t))
    {
        dbg_printf("HDA WAV: file too small (%d bytes)\r\n", size);
        return false;
    }

    wav_riff_header_t *riff = (wav_riff_header_t *)data;

    /* check RIFF and WAVE signatures */
    if (riff->riff_id != 0x46464952 || riff->wave_id != 0x45564157)
    {
        dbg_printf("HDA WAV: invalid RIFF/WAVE signature\r\n");
        return false;
    }

    /* walk chunks looking for 'fmt ' and 'data' */
    u8 *ptr = data + sizeof(wav_riff_header_t);
    u8 *end = data + size;
    wav_fmt_chunk_t *fmt = (0);
    u8 *pcm_data = (0);
    u32 pcm_size = 0;

    while (ptr + sizeof(wav_chunk_header_t) <= end)
    {
        wav_chunk_header_t *chunk = (wav_chunk_header_t *)ptr;
        u8 *chunk_data = ptr + sizeof(wav_chunk_header_t);

        if (chunk_data + chunk->chunk_size > end)
        {
            break;
        }

        if (chunk->chunk_id == 0x20746D66)  /* "fmt " */
        {
            if (chunk->chunk_size >= sizeof(wav_fmt_chunk_t))
            {
                fmt = (wav_fmt_chunk_t *)chunk_data;
            }
        }
        else if (chunk->chunk_id == 0x61746164)  /* "data" */
        {
            pcm_data = chunk_data;
            pcm_size = chunk->chunk_size;
        }

        /* advance to next chunk (pad to even boundary) */
        u32 advance = sizeof(wav_chunk_header_t) + chunk->chunk_size;
        if (advance & 1)
        {
            advance++;
        }
        ptr += advance;

        if (fmt && pcm_data)
        {
            break;
        }
    }

    if (!fmt)
    {
        dbg_printf("HDA WAV: no fmt chunk found\r\n");
        return false;
    }

    if (fmt->audio_format != 1)
    {
        dbg_printf("HDA WAV: not PCM (format=%d)\r\n", fmt->audio_format);
        return false;
    }

    if (!pcm_data || pcm_size == 0)
    {
        dbg_printf("HDA WAV: no data chunk found\r\n");
        return false;
    }

    info->sample_rate = fmt->sample_rate;
    info->channels = fmt->num_channels;
    info->bits_per_sample = fmt->bits_per_sample;
    info->pcm_data = pcm_data;
    info->pcm_size = pcm_size;

    dbg_printf("HDA WAV: %dHz %dch %dbit, PCM=%d bytes\r\n",
               info->sample_rate, info->channels,
               info->bits_per_sample, info->pcm_size);

    info->hda_format = hda_compute_format(info->sample_rate,
                                          info->bits_per_sample,
                                          info->channels);
    return true;
}

/* ================================================================
 * IRQ handler
 * ================================================================ */

/* Advance monotonic hardware stream position from LPIB and silence consumed span.
 * Must be called with interrupts disabled (IRQ context or cpu_save_cli()). */
static void _hda_advance_hw(void)
{
    if (!hda.streaming || !hda.stream_buf ||
        hda.stream_buf_size == 0 || hda.stream_frame_size == 0)
    {
        return;
    }

    u32 buf_size = hda.stream_buf_size;
    u32 frame_size = hda.stream_frame_size;
    u32 lpib = hda_sd_read32(hda.out_stream_idx, HDA_SD_LPIB);
    if (lpib >= buf_size)
    {
        lpib %= buf_size;
    }
    lpib -= (lpib % frame_size);

    u32 prev = hda.stream_last_lpib;
    if (lpib == prev)
    {
        return;
    }

    u32 delta;
    if (lpib > prev)
    {
        delta = lpib - prev;
        memset(hda.stream_buf + prev, 0, delta);
    }
    else
    {
        delta = (buf_size - prev) + lpib;
        memset(hda.stream_buf + prev, 0, buf_size - prev);
        if (lpib > 0)
        {
            memset(hda.stream_buf, 0, lpib);
        }
    }

    hda.stream_hw_pos += (u64)delta;
    hda.stream_last_lpib = lpib;
}

static void hda_irq_handler(registers_t *r)
{
    (void)r;

    u32 intsts = hda_read32(HDA_REG_INTSTS);

    /* clear any RIRB status to prevent level-triggered re-entry */
    u8 rirbsts = hda_read8(HDA_REG_RIRBSTS);
    if (rirbsts)
    {
        hda_write8(HDA_REG_RIRBSTS, rirbsts);
    }

    /* check if our output stream triggered the interrupt */
    if (intsts & HDA_INTCTL_SIE(hda.out_stream_idx))
    {
        u8 sd_sts = hda_sd_read8(hda.out_stream_idx, HDA_SD_STS);

        /* clear status bits by writing 1 */
        hda_sd_write8(hda.out_stream_idx, HDA_SD_STS, sd_sts);

        if (sd_sts & HDA_SDSTS_BCIS)
        {
            if (hda.streaming)
            {
                /* streaming mode: advance monotonic HW cursor & IRQ counter */
                hda.stream_irq_count++;
                _hda_advance_hw();
            }
            else
            {
                /* one-shot mode: stop the hardware */
                u32 ctl = hda_sd_read32(hda.out_stream_idx, HDA_SD_CTL) & 0x00FFFFFF;
                ctl &= ~(HDA_SDCTL_RUN | HDA_SDCTL_IOCE);
                hda_sd_write32(hda.out_stream_idx, HDA_SD_CTL, ctl);
                hda.playing = false;
            }
        }
    }
}

/* ================================================================
 * Playback control
 * ================================================================ */

static void hda_start_stream(u8 *pcm_data, u32 pcm_size, u16 hda_format)
{
    u8 idx = hda.out_stream_idx;
    u8 stream_id = 1;

    /* stop the stream if running */
    u32 ctl = hda_sd_read32(idx, HDA_SD_CTL) & 0x00FFFFFF;
    ctl &= ~HDA_SDCTL_RUN;
    hda_sd_write32(idx, HDA_SD_CTL, ctl);

    /* wait for stream to stop */
    for (int i = 0; i < 1000; i++)
    {
        if (!(hda_sd_read32(idx, HDA_SD_CTL) & HDA_SDCTL_RUN))
        {
            break;
        }
        __asm__ volatile("pause");
    }

    /* reset the stream */
    hda_sd_write32(idx, HDA_SD_CTL, HDA_SDCTL_SRST);
    for (int i = 0; i < 1000; i++)
    {
        if (hda_sd_read32(idx, HDA_SD_CTL) & HDA_SDCTL_SRST)
        {
            break;
        }
        __asm__ volatile("pause");
    }

    /* clear reset */
    hda_sd_write32(idx, HDA_SD_CTL, 0);
    for (int i = 0; i < 1000; i++)
    {
        if (!(hda_sd_read32(idx, HDA_SD_CTL) & HDA_SDCTL_SRST))
        {
            break;
        }
        __asm__ volatile("pause");
    }

    /* clear status bits */
    hda_sd_write8(idx, HDA_SD_STS,
                  HDA_SDSTS_BCIS | HDA_SDSTS_FIFOE | HDA_SDSTS_DESE);

    /* set up BDL -- single entry covering entire PCM buffer */
    hda.bdl[0].address = (u64)pcm_data;
    hda.bdl[0].length = pcm_size;
    hda.bdl[0].ioc = 1;    /* interrupt on completion */

    /* set BDL address */
    hda_sd_write32(idx, HDA_SD_BDLPL, (u32)(u64)hda.bdl);
    hda_sd_write32(idx, HDA_SD_BDLPU, (u32)((u64)hda.bdl >> 32));

    /* set cyclic buffer length */
    hda_sd_write32(idx, HDA_SD_CBL, pcm_size);

    /* set last valid index (0 = one BDL entry) */
    hda_sd_write16(idx, HDA_SD_LVI, 0);

    /* set stream format */
    hda_sd_write16(idx, HDA_SD_FMT, hda_format);

    /* configure codec widgets */
    hda_configure_codec(hda_format);

    /* enable stream interrupt in INTCTL (no CIE -- we poll RIRB) */
    u32 intctl = hda_read32(HDA_REG_INTCTL);
    intctl |= HDA_INTCTL_SIE(idx) | HDA_INTCTL_GIE;
    hda_write32(HDA_REG_INTCTL, intctl);

    /* start the stream: set RUN, IOCE, stream number */
    ctl = HDA_SDCTL_RUN | HDA_SDCTL_IOCE |
          ((u32)stream_id << HDA_SDCTL_STRM_SHIFT);
    hda_sd_write32(idx, HDA_SD_CTL, ctl);

    hda.playing = true;
    dbg_printf("HDA: stream started (%d bytes, fmt=0x%x)\r\n", pcm_size, hda_format);
}

/* ================================================================
 * Public API
 * ================================================================ */

void hda_init(void)
{
    memset(&hda, 0, sizeof(hda));
    hda.volume_pct = 100;
    hda.muted = false;
    hda.amp_steps = 0x7F;

    dbg_printf("HDA: searching for controller...\r\n");
    pci_device_t *dev = pci_find_device(0x04, 0x03, 0x00);
    if (!dev)
    {
        dbg_printf("HDA: no controller found\r\n");
        return;
    }
    dbg_printf("HDA: found at PCI %x:%x.%x (vendor=0x%x device=0x%x)\r\n",
               dev->bus, dev->dev, dev->func, dev->vendor_id, dev->device_id);

    u64 bar0 = pci_read_bar(dev, 0);
    if (bar0 == 0)
    {
        dbg_printf("HDA: BAR0 is zero\r\n");
        return;
    }

    if (bar0 >= 0x800000000ULL)
    {
        dbg_printf("HDA: BAR0 outside 32 GB identity map\r\n");
        return;
    }

    hda.mmio_base = bar0;
    dbg_printf("HDA: BAR0=0x%lx\r\n", bar0);

    /* enable bus mastering + memory space */
    pci_enable_bus_master(dev);

    /* controller reset: clear CRST, wait, set CRST, wait for CRST=1 */
    hda_write32(HDA_REG_GCTL, hda_read32(HDA_REG_GCTL) & ~HDA_GCTL_CRST);
    pit_sleep_ms(5);

    hda_write32(HDA_REG_GCTL, hda_read32(HDA_REG_GCTL) | HDA_GCTL_CRST);

    u64 deadline = pit_timestamp_us() + 1000000ULL; /* 1 second */
    while (!(hda_read32(HDA_REG_GCTL) & HDA_GCTL_CRST))
    {
        if (pit_timestamp_us() >= deadline)
        {
            dbg_printf("HDA: reset timeout\r\n");
            return;
        }
        __asm__ volatile("pause");
    }
    pit_sleep_ms(10);

    dbg_printf("HDA: controller reset complete\r\n");

    /* check STATESTS for responding codecs */
    u16 statests = hda_read16(HDA_REG_STATESTS);
    dbg_printf("HDA: STATESTS=0x%x\r\n", statests);

    if (statests == 0)
    {
        dbg_printf("HDA: no codecs detected\r\n");
        return;
    }

    /* find first responding codec */
    for (u8 i = 0; i < 15; i++)
    {
        if (statests & (1u << i))
        {
            hda.codec_addr = i;
            dbg_printf("HDA: codec found at address %d\r\n", i);
            break;
        }
    }

    /* clear STATESTS */
    hda_write16(HDA_REG_STATESTS, statests);

    /* read codec vendor/device */
    u32 vendor = hda_get_param(0x00, HDA_PARAM_VENDOR_ID);
    dbg_printf("HDA: codec vendor=0x%x device=0x%x\r\n",
               (vendor >> 16) & 0xFFFF, vendor & 0xFFFF);

    /* find output DAC + pin */
    if (!hda_find_output_path())
    {
        dbg_printf("HDA: no output path found\r\n");
        return;
    }

    /* probe codec output amp step count (NumSteps = bits 14:8) */
    {
        u32 amp_caps = hda_get_param(hda.dac_nid, HDA_PARAM_OUT_AMP_CAPS);
        u8 steps = (u8)((amp_caps >> 8) & 0x7Fu);
        if (steps == 0)
        {
            amp_caps = hda_get_param(hda.pin_nid, HDA_PARAM_OUT_AMP_CAPS);
            steps = (u8)((amp_caps >> 8) & 0x7Fu);
        }
        if (steps > 0)
        {
            hda.amp_steps = steps;
        }
    }

    /* set up output stream descriptor + BDL */
    if (!hda_setup_output_stream())
    {
        dbg_printf("HDA: output stream setup failed\r\n");
        return;
    }

    /* install IRQ handler */
    hda.irq = dev->irq_line;
    dbg_printf("HDA: installing IRQ handler on IRQ %d\r\n", hda.irq);
    irq_install_and_unmask(hda.irq, hda_irq_handler);

    hda.initialized = true;
    dbg_printf("HDA: initialization complete\r\n");
}

i32 hda_play_wav(u8 *wav_data, u32 wav_size)
{
    if (!hda.initialized)
    {
        dbg_printf("HDA: not initialized\r\n");
        return -1;
    }

    if (!wav_data || wav_size == 0)
    {
        dbg_printf("HDA: invalid WAV data\r\n");
        return -2;
    }

    if (hda.playing)
    {
        hda_stop();
    }

    wav_info_t info;
    if (!wav_parse(wav_data, wav_size, &info))
    {
        return -3;
    }

    hda_start_stream(info.pcm_data, info.pcm_size, info.hda_format);
    return 0;
}

void hda_stop(void)
{
    if (!hda.initialized || !hda.playing)
    {
        return;
    }

    u8 idx = hda.out_stream_idx;

    /* clear RUN bit */
    u32 ctl = hda_sd_read32(idx, HDA_SD_CTL) & 0x00FFFFFF;
    ctl &= ~HDA_SDCTL_RUN;
    hda_sd_write32(idx, HDA_SD_CTL, ctl);

    hda.playing = false;
    dbg_printf("HDA: playback stopped\r\n");
}

u8 hda_is_playing(void)
{
    return hda.playing ? 1 : 0;
}

void hda_set_volume(u8 pct)
{
    if (pct > 100)
    {
        pct = 100;
    }
    hda.volume_pct = pct;
    if (hda.initialized)
    {
        _hda_apply_amp();
    }
}

u8 hda_get_volume(void)
{
    return hda.volume_pct;
}

void hda_set_mute(u8 muted)
{
    hda.muted = (muted != 0);
    if (hda.initialized)
    {
        _hda_apply_amp();
    }
}

u8 hda_get_mute(void)
{
    return hda.muted ? 1 : 0;
}

/* ================================================================
 * Streaming API -- ping-pong DMA with 2 BDL entries
 * ================================================================ */

i32 hda_stream_open(u32 sample_rate, u16 bits, u16 channels, u32 buf_frames)
{
    if (!hda.initialized)
    {
        dbg_printf("HDA STREAM: not initialized\r\n");
        return -1;
    }

    if (hda.playing || hda.streaming)
    {
        dbg_printf("HDA STREAM: already active\r\n");
        return -2;
    }

    u32 frame_size = (u32)channels * ((u32)bits / 8);
    u32 half_size = buf_frames * frame_size;
    u32 total_size = half_size * 2;
    u32 pages = (total_size + 4095) / 4096;

    u8 *buf = hda.stream_dma_buf;
    if (!buf || hda.stream_dma_pages < pages)
    {
        if (buf && hda.stream_dma_pages > 0)
        {
            pmm_free_bulk(buf, hda.stream_dma_pages);
            hda.stream_dma_buf = (0);
            hda.stream_dma_pages = 0;
        }
        buf = (u8 *)hda_dma_alloc(pages);
        if (!buf)
        {
            dbg_printf("HDA STREAM: buffer alloc failed (%d pages)\r\n", pages);
            return -3;
        }
        hda.stream_dma_buf = buf;
        hda.stream_dma_pages = pages;
    }

    memset(buf, 0, total_size);

    hda.stream_buf = buf;
    hda.stream_buf_size = total_size;
    hda.stream_half_size = half_size;
    hda.stream_frame_size = frame_size;
    hda.stream_last_lpib = 0;
    hda.stream_hw_pos = 0;
    hda.stream_sw_pos = (u64)half_size; /* start writing at buffer midpoint -- DMA starts at 0 */
    hda.stream_irq_count = 0;
    hda.stream_rate = sample_rate;

    u8 idx = hda.out_stream_idx;
    u8 stream_id = 1;

    /* stop + reset stream */
    u32 ctl = hda_sd_read32(idx, HDA_SD_CTL) & 0x00FFFFFF;
    ctl &= ~HDA_SDCTL_RUN;
    hda_sd_write32(idx, HDA_SD_CTL, ctl);
    for (int i = 0; i < 1000; i++)
    {
        if (!(hda_sd_read32(idx, HDA_SD_CTL) & HDA_SDCTL_RUN))
        {
            break;
        }
        __asm__ volatile("pause");
    }

    hda_sd_write32(idx, HDA_SD_CTL, HDA_SDCTL_SRST);
    for (int i = 0; i < 1000; i++)
    {
        if (hda_sd_read32(idx, HDA_SD_CTL) & HDA_SDCTL_SRST)
        {
            break;
        }
        __asm__ volatile("pause");
    }

    hda_sd_write32(idx, HDA_SD_CTL, 0);
    for (int i = 0; i < 1000; i++)
    {
        if (!(hda_sd_read32(idx, HDA_SD_CTL) & HDA_SDCTL_SRST))
        {
            break;
        }
        __asm__ volatile("pause");
    }

    hda_sd_write8(idx, HDA_SD_STS,
                  HDA_SDSTS_BCIS | HDA_SDSTS_FIFOE | HDA_SDSTS_DESE);

    /* set up BDL -- two entries, both with IOC */
    hda.bdl[0].address = (u64)buf;
    hda.bdl[0].length = half_size;
    hda.bdl[0].ioc = 1;

    hda.bdl[1].address = (u64)(buf + half_size);
    hda.bdl[1].length = half_size;
    hda.bdl[1].ioc = 1;

    hda_sd_write32(idx, HDA_SD_BDLPL, (u32)(u64)hda.bdl);
    hda_sd_write32(idx, HDA_SD_BDLPU, (u32)((u64)hda.bdl >> 32));

    /* CBL = total size of both halves */
    hda_sd_write32(idx, HDA_SD_CBL, total_size);

    /* LVI = 1 (last valid index, 0-based: entries 0 and 1) */
    hda_sd_write16(idx, HDA_SD_LVI, 1);

    /* stream format */
    u16 hda_fmt = hda_compute_format(sample_rate, bits, channels);
    hda_sd_write16(idx, HDA_SD_FMT, hda_fmt);

    /* configure codec */
    hda_configure_codec(hda_fmt);

    /* enable stream interrupt and start DMA atomically */
    uint64_t flags = cpu_save_cli();
    u32 intctl = hda_read32(HDA_REG_INTCTL);
    intctl |= HDA_INTCTL_SIE(idx) | HDA_INTCTL_GIE;
    hda_write32(HDA_REG_INTCTL, intctl);

    hda.streaming = true;
    hda.playing = true;

    /* start: RUN + IOCE + stream number */
    ctl = HDA_SDCTL_RUN | HDA_SDCTL_IOCE |
          ((u32)stream_id << HDA_SDCTL_STRM_SHIFT);
    hda_sd_write32(idx, HDA_SD_CTL, ctl);
    cpu_restore_flags(flags);

    dbg_printf("HDA STREAM: opened %dHz %dbit %dch, half=%d bytes, fmt=0x%x\r\n",
               sample_rate, bits, channels, half_size, hda_fmt);
    return 0;
}

i32 hda_stream_write(u8 *data, u32 size)
{
    if (!hda.streaming || !data ||
        hda.stream_frame_size == 0 || hda.stream_buf_size == 0)
    {
        return -1;
    }

    uint64_t flags = cpu_save_cli();
    _hda_advance_hw();

    u32 buf_size = hda.stream_buf_size;
    u32 frame_size = hda.stream_frame_size;
    i64 queued = (i64)(hda.stream_sw_pos - hda.stream_hw_pos);

    if (queued <= 0)
    {
        /* exact underrun: re-anchor ahead of LPIB beyond DMA prefetch FIFO */
        u32 lead = frame_size * 256;
        if (lead > hda.stream_half_size)
        {
            lead = hda.stream_half_size;
        }
        hda.stream_sw_pos = hda.stream_hw_pos + (u64)lead;
        queued = (i64)lead;
    }

    u32 max_queued = buf_size - frame_size;
    if ((u64)queued >= (u64)max_queued)
    {
        cpu_restore_flags(flags);
        return 0;
    }

    u32 avail = max_queued - (u32)queued;
    u32 to_write = (size < avail) ? size : avail;
    to_write -= (to_write % frame_size);
    if (to_write == 0)
    {
        cpu_restore_flags(flags);
        return 0;
    }

    u32 wr = (u32)(hda.stream_sw_pos % (u64)buf_size);
    u32 first_chunk = buf_size - wr;
    if (first_chunk > to_write)
    {
        first_chunk = to_write;
    }

    memcpy(hda.stream_buf + wr, data, first_chunk);
    if (to_write > first_chunk)
    {
        memcpy(hda.stream_buf, data + first_chunk, to_write - first_chunk);
    }

    hda.stream_sw_pos += (u64)to_write;
    cpu_restore_flags(flags);

    return (i32)to_write;
}

i32 hda_stream_queued_frames(void)
{
    if (!hda.streaming || hda.stream_frame_size == 0 || hda.stream_buf_size == 0)
    {
        return -1;
    }

    uint64_t flags = cpu_save_cli();
    _hda_advance_hw();
    i64 queued = (i64)(hda.stream_sw_pos - hda.stream_hw_pos);
    cpu_restore_flags(flags);

    if (queued <= 0)
    {
        return 0;
    }
    return (i32)((u64)queued / (u64)hda.stream_frame_size);
}

void hda_stream_stop(void)
{
    if (!hda.streaming)
    {
        return;
    }

    u8 idx = hda.out_stream_idx;
    uint64_t flags = cpu_save_cli();

    u32 ctl = hda_sd_read32(idx, HDA_SD_CTL) & 0x00FFFFFF;
    ctl &= ~HDA_SDCTL_RUN;
    hda_sd_write32(idx, HDA_SD_CTL, ctl);

    hda.streaming = false;
    hda.playing = false;
    hda.stream_buf = (0);
    hda.stream_buf_size = 0;
    hda.stream_half_size = 0;
    hda.stream_last_lpib = 0;
    hda.stream_hw_pos = 0;
    hda.stream_sw_pos = 0;
    cpu_restore_flags(flags);

    dbg_printf("HDA STREAM: stopped\r\n");
}

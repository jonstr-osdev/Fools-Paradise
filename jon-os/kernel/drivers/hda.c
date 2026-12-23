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
#include "../task/task.h"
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
    void *mem = pmm_alloc_pages_zero(pages);
    if (!mem)
    {
        dbg_printf("HDA DMA: alloc failed (%d pages)\r\n", pages);
        return (0);
    }
    return mem;
}

/* Poll an HDA MMIO register (width = 2 or 4 bytes) until (reg & mask) == expected. */
static bool hda_wait_bits(u32 reg_offset, u8 width, u32 mask, u32 expected, u64 timeout_us)
{
    u64 deadline = pit_timestamp_us() + timeout_us;

    for (;;)
    {
        u32 val = (width == 2) ? (u32)hda_read16(reg_offset)
                               : hda_read32(reg_offset);
        if ((val & mask) == expected)
        {
            return true;
        }
        if (pit_timestamp_us() >= deadline)
        {
            return false;
        }
        __asm__ volatile("pause");
    }
}

/* compute HDA stream format register value from sample rate, bits, channels */
static u16 hda_compute_format(u32 sample_rate, u16 bits, u16 channels)
{
    static const struct {
        u32 rate;
        u16 fmt;
    } rate_table[] = {
        {  44100, HDA_FMT_BASE_44K | HDA_FMT_MULT(1) | HDA_FMT_DIV(1) },
        {  96000, HDA_FMT_MULT(2) | HDA_FMT_DIV(1) },
        { 192000, HDA_FMT_MULT(4) | HDA_FMT_DIV(1) },
        {  24000, HDA_FMT_MULT(1) | HDA_FMT_DIV(2) },
        {  16000, HDA_FMT_MULT(1) | HDA_FMT_DIV(3) },
        {   8000, HDA_FMT_MULT(1) | HDA_FMT_DIV(6) },
        {  22050, HDA_FMT_BASE_44K | HDA_FMT_MULT(1) | HDA_FMT_DIV(2) },
        {  11025, HDA_FMT_BASE_44K | HDA_FMT_MULT(1) | HDA_FMT_DIV(4) },
    };

    u16 fmt = HDA_FMT_MULT(1) | HDA_FMT_DIV(1); /* 48 kHz default */
    for (u32 i = 0; i < sizeof(rate_table) / sizeof(rate_table[0]); i++)
    {
        if (rate_table[i].rate == sample_rate)
        {
            fmt = rate_table[i].fmt;
            break;
        }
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
    if (!hda_wait_bits(HDA_REG_ICS, 2, HDA_ICS_ICB, 0, 100000ULL))
    {
        dbg_printf("HDA: IC busy timeout\r\n");
        return 0;
    }

    /* write command, then trigger execution */
    hda_write32(HDA_REG_ICW, cmd);
    hda_write16(HDA_REG_ICS, HDA_ICS_ICB);

    /* poll for completion -- ICB clears when command finishes */
    if (!hda_wait_bits(HDA_REG_ICS, 2, HDA_ICS_ICB, 0, 100000ULL))
    {
        dbg_printf("HDA: verb timeout (cmd=0x%x)\r\n", cmd);
        return 0;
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
    if (lpib < prev && (prev - lpib) < 256U)
    {
        /* Guard against transient Intel HDA LPIB read jitter on real hardware */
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

static void _hda_bus_mix_frames_locked(i16 *out_lr, u32 nframes)
{
    if (!out_lr || nframes == 0U)
    {
        return;
    }

    for (u32 f = 0U; f < nframes; f++)
    {
        i32 acc_l = 0;
        i32 acc_r = 0;

        for (u32 ci = 0U; ci < HDA_MAX_CLIENTS; ci++)
        {
            hda_client_t *c = &hda.clients[ci];
            if (!c->active || !c->ring_pcm)
            {
                continue;
            }
            u64 src_idx = c->read_fp >> 16;
            if (src_idx >= c->write_frames)
            {
                continue;
            }
            u32 i0 = (u32)(src_idx & (HDA_CLIENT_RING_FRAMES - 1U));
            i32 sl = 0;
            i32 sr = 0;

            if (c->step_fp == 0x10000ULL && (c->read_fp & 0xFFFFU) == 0U)
            {
                sl = (i32)c->ring_pcm[i0 * 2U];
                sr = (i32)c->ring_pcm[i0 * 2U + 1U];
            }
            else
            {
                u64 next_idx = (src_idx + 1ULL < c->write_frames) ? (src_idx + 1ULL) : src_idx;
                u32 i1 = (u32)(next_idx & (HDA_CLIENT_RING_FRAMES - 1U));
                i64 frac = (i64)(c->read_fp & 0xFFFFU);

                i32 l0 = (i32)c->ring_pcm[i0 * 2U];
                i32 r0 = (i32)c->ring_pcm[i0 * 2U + 1U];
                i32 l1 = (i32)c->ring_pcm[i1 * 2U];
                i32 r1 = (i32)c->ring_pcm[i1 * 2U + 1U];

                sl = l0 + (i32)(((i64)(l1 - l0) * frac) >> 16);
                sr = r0 + (i32)(((i64)(r1 - r0) * frac) >> 16);
            }

            acc_l += (sl * (i32)c->gain_q8) >> 8;
            acc_r += (sr * (i32)c->gain_q8) >> 8;

            c->read_fp += c->step_fp;
            if ((c->read_fp >> 16) > c->write_frames)
            {
                c->read_fp = c->write_frames << 16;
            }
        }

        if (acc_l > 32767)
        {
            acc_l = 32767;
        }
        else if (acc_l < -32768)
        {
            acc_l = -32768;
        }
        if (acc_r > 32767)
        {
            acc_r = 32767;
        }
        else if (acc_r < -32768)
        {
            acc_r = -32768;
        }

        out_lr[f * 2U] = (i16)acc_l;
        out_lr[f * 2U + 1U] = (i16)acc_r;
    }
}

/* Pull mixed stereo frames from all active clients into the HDA DMA ring.
 * Must be called with hda.bus_lock held and local interrupts disabled. */
static void _hda_bus_mix_pump_locked(bool from_irq)
{
    if (!hda.streaming || !hda.stream_buf ||
        hda.stream_buf_size == 0U || hda.stream_frame_size != 4U)
    {
        return;
    }

    _hda_advance_hw();

    u32 buf_size = hda.stream_buf_size;
    u32 guard_bytes = HDA_BUS_UNDERRUN_GUARD * 4U;
    u32 recover_bytes = HDA_BUS_RECOVERY_LEAD * 4U;

    i64 queued = (i64)(hda.stream_sw_pos - hda.stream_hw_pos);
    if (queued < (i64)guard_bytes)
    {
        /* True DMA underrun only: snap sw_pos safely ahead of HDA FIFO prefetch. */
        hda.stream_sw_pos = hda.stream_hw_pos + (u64)recover_bytes;
        queued = (i64)recover_bytes;
    }

    u32 min_ready_out = 0xFFFFFFFFU;
    u32 max_ready_out = 0U;
    u32 ready_clients = 0U;
    for (u32 ci = 0U; ci < HDA_MAX_CLIENTS; ci++)
    {
        hda_client_t *c = &hda.clients[ci];
        if (!c->active || !c->ring_pcm || c->step_fp == 0ULL)
        {
            continue;
        }
        u64 end_fp = c->write_frames << 16;
        if (!from_irq && c->step_fp != 0x10000ULL && c->write_frames > 0ULL)
        {
            /* Keep 1 lookahead sample for continuous linear interpolation across write bursts */
            end_fp = (c->write_frames - 1ULL) << 16;
        }
        if (c->read_fp >= end_fp)
        {
            continue;
        }
        u64 rem_fp = end_fp - c->read_fp;
        u32 out_f = (u32)(rem_fp / c->step_fp);
        if (out_f == 0U)
        {
            if (from_irq)
            {
                out_f = 1U;
            }
            else
            {
                continue;
            }
        }
        ready_clients++;
        if (out_f < min_ready_out)
        {
            min_ready_out = out_f;
        }
        if (out_f > max_ready_out)
        {
            max_ready_out = out_f;
        }
    }

    u32 target_frames = (max_ready_out > 0U) ? HDA_BUS_TARGET_LEAD : HDA_BUS_SILENCE_FLOOR;
    u32 target_bytes = target_frames * 4U;
    if (target_bytes > buf_size - 4U)
    {
        target_bytes = buf_size - 4U;
    }
    if ((u64)queued >= (u64)target_bytes)
    {
        return;
    }

    u32 need_bytes = target_bytes - (u32)queued;
    u32 need_frames = need_bytes / 4U;
    if (need_frames == 0U)
    {
        return;
    }

    if (!from_irq)
    {
        /* Task-context write/query: never pad silence past a client's current burst,
         * and when multiple clients are open wait for siblings while DMA has safe cushion. */
        if (max_ready_out == 0U)
        {
            return;
        }
        if (ready_clients < hda.active_clients && queued >= (i64)recover_bytes)
        {
            return;
        }
        if (need_frames > min_ready_out)
        {
            need_frames = min_ready_out;
        }
    }
    else if (max_ready_out > 0U && min_ready_out < need_frames)
    {
        /* IRQ context: if DMA still has >= silence floor cushion, avoid splitting a client chunk. */
        u32 q_frames = (u32)((u64)queued / 4U);
        if (q_frames + min_ready_out >= HDA_BUS_SILENCE_FLOOR)
        {
            need_frames = min_ready_out;
        }
    }

    i16 mix_tmp[256 * 2];
    while (need_frames > 0U)
    {
        u32 chunk = (need_frames > 256U) ? 256U : need_frames;
        _hda_bus_mix_frames_locked(mix_tmp, chunk);

        u32 bytes = chunk * 4U;
        u32 wr = (u32)(hda.stream_sw_pos % (u64)buf_size);
        u32 first = buf_size - wr;
        if (first > bytes)
        {
            first = bytes;
        }
        memcpy(hda.stream_buf + wr, (const u8 *)mix_tmp, first);
        if (bytes > first)
        {
            memcpy(hda.stream_buf, ((const u8 *)mix_tmp) + first, bytes - first);
        }

        hda.stream_sw_pos += (u64)bytes;
        need_frames -= chunk;
    }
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
            uint64_t flags;
            SPINLOCK_LOCK(&hda.bus_lock, flags);
            if (hda.streaming)
            {
                /* streaming mode: advance monotonic HW cursor & pump software audio bus */
                hda.stream_irq_count++;
                _hda_bus_mix_pump_locked(true);
            }
            else
            {
                /* one-shot mode: stop the hardware */
                u32 ctl = hda_sd_read32(hda.out_stream_idx, HDA_SD_CTL) & 0x00FFFFFF;
                ctl &= ~(HDA_SDCTL_RUN | HDA_SDCTL_IOCE);
                hda_sd_write32(hda.out_stream_idx, HDA_SD_CTL, ctl);
                hda.playing = false;
            }
            SPINLOCK_UNLOCK(&hda.bus_lock, flags);
        }
    }
}

/* ================================================================
 * Playback control
 * ================================================================ */

static void hda_sd_reset_and_start(u8 *buf, u32 total_size, u16 hda_format,
                                   u16 bdl_entries, bool streaming)
{
    u8 idx = hda.out_stream_idx;
    u8 stream_id = 1;
    u32 sd_ctl = hda_sd_offset(idx) + HDA_SD_CTL;

    /* stop the stream if running */
    u32 ctl = hda_sd_read32(idx, HDA_SD_CTL) & 0x00FFFFFF;
    ctl &= ~HDA_SDCTL_RUN;
    hda_sd_write32(idx, HDA_SD_CTL, ctl);
    (void)hda_wait_bits(sd_ctl, 4, HDA_SDCTL_RUN, 0, 10000ULL);

    /* reset the stream */
    hda_sd_write32(idx, HDA_SD_CTL, HDA_SDCTL_SRST);
    (void)hda_wait_bits(sd_ctl, 4, HDA_SDCTL_SRST, HDA_SDCTL_SRST, 10000ULL);

    /* clear reset */
    hda_sd_write32(idx, HDA_SD_CTL, 0);
    (void)hda_wait_bits(sd_ctl, 4, HDA_SDCTL_SRST, 0, 10000ULL);

    /* clear status bits */
    hda_sd_write8(idx, HDA_SD_STS,
                  HDA_SDSTS_BCIS | HDA_SDSTS_FIFOE | HDA_SDSTS_DESE);

    /* populate BDL entries (1 entry for one-shot WAV, 2 halves for streaming) */
    u32 entry_size = total_size / (u32)bdl_entries;
    for (u16 i = 0; i < bdl_entries; i++)
    {
        hda.bdl[i].address = (u64)(buf + (u32)i * entry_size);
        hda.bdl[i].length  = entry_size;
        hda.bdl[i].ioc     = 1;
    }

    /* set BDL address, cyclic buffer length, last valid index, and format */
    hda_sd_write32(idx, HDA_SD_BDLPL, (u32)(u64)hda.bdl);
    hda_sd_write32(idx, HDA_SD_BDLPU, (u32)((u64)hda.bdl >> 32));
    hda_sd_write32(idx, HDA_SD_CBL, total_size);
    hda_sd_write16(idx, HDA_SD_LVI, (u16)(bdl_entries - 1));
    hda_sd_write16(idx, HDA_SD_FMT, hda_format);

    /* configure codec widgets */
    hda_configure_codec(hda_format);

    /* enable stream interrupt and start DMA atomically */
    uint64_t flags;
    SPINLOCK_LOCK(&hda.bus_lock, flags);
    u32 intctl = hda_read32(HDA_REG_INTCTL);
    intctl |= HDA_INTCTL_SIE(idx) | HDA_INTCTL_GIE;
    hda_write32(HDA_REG_INTCTL, intctl);

    hda.streaming = streaming;
    hda.playing = true;

    /* start the stream: set RUN, IOCE, stream number */
    ctl = HDA_SDCTL_RUN | HDA_SDCTL_IOCE |
          ((u32)stream_id << HDA_SDCTL_STRM_SHIFT);
    hda_sd_write32(idx, HDA_SD_CTL, ctl);
    SPINLOCK_UNLOCK(&hda.bus_lock, flags);
}

static void hda_start_stream(u8 *pcm_data, u32 pcm_size, u16 hda_format)
{
    hda_sd_reset_and_start(pcm_data, pcm_size, hda_format, 1, false);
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

    void *mmio = pci_map_mmio_device(dev, 0, (0));
    if (!mmio)
    {
        dbg_printf("HDA: BAR0 invalid or outside identity map\r\n");
        return;
    }

    hda.mmio_base = (u64)mmio;
    dbg_printf("HDA: BAR0=0x%lx\r\n", hda.mmio_base);

    /* controller reset: clear CRST, wait, set CRST, wait for CRST=1 */
    hda_write32(HDA_REG_GCTL, hda_read32(HDA_REG_GCTL) & ~HDA_GCTL_CRST);
    pit_sleep_ms(5);

    hda_write32(HDA_REG_GCTL, hda_read32(HDA_REG_GCTL) | HDA_GCTL_CRST);

    if (!hda_wait_bits(HDA_REG_GCTL, 4, HDA_GCTL_CRST, HDA_GCTL_CRST, 1000000ULL))
    {
        dbg_printf("HDA: reset timeout\r\n");
        return;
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

    if (hda.streaming && hda.active_clients > 0U)
    {
        return -4;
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
 * Multi-Client Software Audio Bus + Backward-Compatible Streaming API
 * ================================================================ */

static i32 _hda_hw_bus_start(void)
{
    if (!hda.initialized)
    {
        return -1;
    }
    if (hda.streaming)
    {
        return 0;
    }

    if (hda.playing)
    {
        hda_stop();
    }

    u32 frame_size = 4U; /* 16-bit stereo */
    u32 total_size = HDA_BUS_DMA_FRAMES * frame_size;
    u32 half_size = total_size / 2U;
    u32 pages = (total_size + 4095U) / 4096U;

    u8 *buf = hda.stream_dma_buf;
    if (!buf || hda.stream_dma_pages < pages)
    {
        if (buf && hda.stream_dma_pages > 0U)
        {
            pmm_free_bulk(buf, hda.stream_dma_pages);
            hda.stream_dma_buf = (0);
            hda.stream_dma_pages = 0U;
        }
        buf = (u8 *)hda_dma_alloc(pages);
        if (!buf)
        {
            dbg_printf("HDA BUS: DMA alloc failed (%u pages)\r\n", pages);
            return -3;
        }
        hda.stream_dma_buf = buf;
        hda.stream_dma_pages = pages;
    }

    memset(buf, 0, total_size);

    uint64_t flags;
    SPINLOCK_LOCK(&hda.bus_lock, flags);
    if (hda.streaming)
    {
        SPINLOCK_UNLOCK(&hda.bus_lock, flags);
        return 0;
    }
    hda.stream_buf = buf;
    hda.stream_buf_size = total_size;
    hda.stream_half_size = half_size;
    hda.stream_frame_size = frame_size;
    hda.stream_last_lpib = 0U;
    hda.stream_hw_pos = 0ULL;
    hda.stream_sw_pos = (u64)(512U * frame_size);
    hda.stream_irq_count = 0U;
    hda.stream_rate = HDA_BUS_RATE;
    SPINLOCK_UNLOCK(&hda.bus_lock, flags);

    u16 hda_fmt = hda_compute_format(HDA_BUS_RATE, 16, 2);
    hda_sd_reset_and_start(buf, total_size, hda_fmt, (u16)HDA_BUS_BDL_ENTRIES, true);

    dbg_printf("HDA BUS: started %uHz 16bit 2ch ring=%u bytes bdl=%u\r\n",
               HDA_BUS_RATE, total_size, HDA_BUS_BDL_ENTRIES);
    return 0;
}

static void _hda_hw_bus_stop(void)
{
    uint64_t flags;
    SPINLOCK_LOCK(&hda.bus_lock, flags);
    if (!hda.streaming || hda.active_clients > 0U)
    {
        SPINLOCK_UNLOCK(&hda.bus_lock, flags);
        return;
    }

    u8 idx = hda.out_stream_idx;
    u32 ctl = hda_sd_read32(idx, HDA_SD_CTL) & 0x00FFFFFF;
    ctl &= ~HDA_SDCTL_RUN;
    hda_sd_write32(idx, HDA_SD_CTL, ctl);

    hda.streaming = false;
    hda.playing = false;
    hda.stream_buf = (0);
    hda.stream_buf_size = 0U;
    hda.stream_half_size = 0U;
    hda.stream_last_lpib = 0U;
    hda.stream_hw_pos = 0ULL;
    hda.stream_sw_pos = 0ULL;
    SPINLOCK_UNLOCK(&hda.bus_lock, flags);

    dbg_printf("HDA BUS: stopped\r\n");
}

static i32 _hda_client_open_impl(u32 sample_rate, u16 bits, u16 channels,
                                 u32 buf_frames, bool is_legacy)
{
    (void)buf_frames;
    if (!hda.initialized)
    {
        return -1;
    }
    if (bits != 16 || (channels != 1 && channels != 2) ||
        sample_rate < 4000U || sample_rate > 192000U)
    {
        return -4;
    }

    task_t *me = task_current();
    u32 tid = me ? (u32)me->id : 0U;

    /* If reopening a legacy stream on the same task, cleanly replace the prior one. */
    if (is_legacy)
    {
        for (u32 i = 0U; i < HDA_MAX_CLIENTS; i++)
        {
            if (hda.clients[i].active && hda.clients[i].is_legacy &&
                hda.clients[i].owner_task_id == tid)
            {
                hda_client_close((i32)(i + 1U));
                break;
            }
        }
    }

    u32 ring_bytes = HDA_CLIENT_RING_FRAMES * 4U;
    u32 ring_pages = (ring_bytes + 4095U) / 4096U;
    i16 *ring_pcm = (i16 *)hda_dma_alloc(ring_pages);
    if (!ring_pcm)
    {
        return -3;
    }

    i32 slot = -1;
    uint64_t flags;
    SPINLOCK_LOCK(&hda.bus_lock, flags);
    for (u32 i = 0U; i < HDA_MAX_CLIENTS; i++)
    {
        if (!hda.clients[i].active)
        {
            slot = (i32)i;
            hda_client_t *c = &hda.clients[i];
            memset(c, 0, sizeof(*c));
            c->active = true;
            c->is_legacy = is_legacy;
            c->owner_task_id = tid;
            c->sample_rate = sample_rate;
            c->bits = bits;
            c->channels = channels;
            c->frame_size = (u32)channels * 2U;
            c->gain_q8 = 256U;
            c->ring_pcm = ring_pcm;
            c->ring_pages = ring_pages;
            c->read_fp = 0ULL;
            c->write_frames = 0ULL;
            c->step_fp = ((u64)sample_rate << 16) / (u64)HDA_BUS_RATE;
            if (c->step_fp == 0ULL)
            {
                c->step_fp = 1ULL;
            }
            hda.active_clients++;
            break;
        }
    }
    SPINLOCK_UNLOCK(&hda.bus_lock, flags);

    if (slot < 0)
    {
        pmm_free_bulk(ring_pcm, ring_pages);
        return -2;
    }

    if (!hda.streaming)
    {
        if (_hda_hw_bus_start() != 0)
        {
            hda_client_close(slot + 1);
            return -3;
        }
    }

    return slot + 1;
}

i32 hda_client_open(u32 sample_rate, u16 bits, u16 channels, u32 buf_frames)
{
    return _hda_client_open_impl(sample_rate, bits, channels, buf_frames, false);
}

i32 hda_client_write(i32 handle, const u8 *data, u32 size)
{
    if (handle <= 0 || handle > HDA_MAX_CLIENTS || !data || size == 0U)
    {
        return -1;
    }

    hda_client_t *c = &hda.clients[handle - 1];
    uint64_t flags;
    SPINLOCK_LOCK(&hda.bus_lock, flags);
    if (!c->active || !c->ring_pcm || c->frame_size == 0U)
    {
        SPINLOCK_UNLOCK(&hda.bus_lock, flags);
        return -1;
    }

    u64 rd_frames = c->read_fp >> 16;
    u64 buffered = (c->write_frames > rd_frames) ? (c->write_frames - rd_frames) : 0ULL;
    u32 max_buf = HDA_CLIENT_RING_FRAMES - 1U;
    if (buffered >= (u64)max_buf)
    {
        _hda_bus_mix_pump_locked(false);
        SPINLOCK_UNLOCK(&hda.bus_lock, flags);
        return 0;
    }

    u32 avail = max_buf - (u32)buffered;
    u32 in_frames = size / c->frame_size;
    u32 to_write = (in_frames < avail) ? in_frames : avail;
    const i16 *src = (const i16 *)data;

    if (c->channels == 2)
    {
        for (u32 f = 0U; f < to_write; f++)
        {
            u32 dst_i = (u32)((c->write_frames + (u64)f) & (HDA_CLIENT_RING_FRAMES - 1U));
            c->ring_pcm[dst_i * 2U] = src[f * 2U];
            c->ring_pcm[dst_i * 2U + 1U] = src[f * 2U + 1U];
        }
    }
    else
    {
        for (u32 f = 0U; f < to_write; f++)
        {
            u32 dst_i = (u32)((c->write_frames + (u64)f) & (HDA_CLIENT_RING_FRAMES - 1U));
            i16 s = src[f];
            c->ring_pcm[dst_i * 2U] = s;
            c->ring_pcm[dst_i * 2U + 1U] = s;
        }
    }

    c->write_frames += (u64)to_write;
    _hda_bus_mix_pump_locked(false);
    u32 written_bytes = to_write * c->frame_size;
    SPINLOCK_UNLOCK(&hda.bus_lock, flags);

    return (i32)written_bytes;
}

i32 hda_client_queued_frames(i32 handle)
{
    if (handle <= 0 || handle > HDA_MAX_CLIENTS)
    {
        return -1;
    }

    hda_client_t *c = &hda.clients[handle - 1];
    uint64_t flags;
    SPINLOCK_LOCK(&hda.bus_lock, flags);
    if (!c->active)
    {
        SPINLOCK_UNLOCK(&hda.bus_lock, flags);
        return -1;
    }

    _hda_bus_mix_pump_locked(false);
    u64 rd_frames = c->read_fp >> 16;
    u64 buffered = (c->write_frames > rd_frames) ? (c->write_frames - rd_frames) : 0ULL;
    SPINLOCK_UNLOCK(&hda.bus_lock, flags);

    return (i32)buffered;
}

i32 hda_client_set_gain(i32 handle, u32 gain_q8)
{
    if (handle <= 0 || handle > HDA_MAX_CLIENTS)
    {
        return -1;
    }
    if (gain_q8 > 512U)
    {
        gain_q8 = 512U;
    }

    uint64_t flags;
    SPINLOCK_LOCK(&hda.bus_lock, flags);
    hda_client_t *c = &hda.clients[handle - 1];
    if (!c->active)
    {
        SPINLOCK_UNLOCK(&hda.bus_lock, flags);
        return -1;
    }
    c->gain_q8 = gain_q8;
    SPINLOCK_UNLOCK(&hda.bus_lock, flags);
    return 0;
}

void hda_client_close(i32 handle)
{
    if (handle <= 0 || handle > HDA_MAX_CLIENTS)
    {
        return;
    }

    i16 *free_pcm = (0);
    u32 free_pages = 0U;
    bool stop_hw = false;

    uint64_t flags;
    SPINLOCK_LOCK(&hda.bus_lock, flags);
    hda_client_t *c = &hda.clients[handle - 1];
    if (c->active)
    {
        free_pcm = c->ring_pcm;
        free_pages = c->ring_pages;
        memset(c, 0, sizeof(*c));
        if (hda.active_clients > 0U)
        {
            hda.active_clients--;
        }
        if (hda.active_clients == 0U && hda.streaming)
        {
            stop_hw = true;
        }
    }
    SPINLOCK_UNLOCK(&hda.bus_lock, flags);

    if (stop_hw)
    {
        _hda_hw_bus_stop();
    }
    if (free_pcm && free_pages > 0U)
    {
        pmm_free_bulk(free_pcm, free_pages);
    }
}

u32 hda_bus_active_clients(void)
{
    return hda.active_clients;
}

u32 hda_bus_mix_block(i16 *out_lr, u32 frames)
{
    if (!out_lr || frames == 0U)
    {
        return 0U;
    }
    uint64_t flags;
    SPINLOCK_LOCK(&hda.bus_lock, flags);
    _hda_bus_mix_frames_locked(out_lr, frames);
    SPINLOCK_UNLOCK(&hda.bus_lock, flags);
    return frames;
}

void hda_detach_for_task(uint32_t task_id)
{
    if (task_id <= 1U)
    {
        return;
    }

    for (u32 i = 0U; i < HDA_MAX_CLIENTS; i++)
    {
        if (hda.clients[i].active && hda.clients[i].owner_task_id == task_id)
        {
            hda_client_close((i32)(i + 1U));
        }
    }
}

static i32 _hda_find_legacy_client(void)
{
    task_t *me = task_current();
    u32 tid = me ? (u32)me->id : 0U;
    for (u32 i = 0U; i < HDA_MAX_CLIENTS; i++)
    {
        if (hda.clients[i].active && hda.clients[i].is_legacy &&
            hda.clients[i].owner_task_id == tid)
        {
            return (i32)(i + 1U);
        }
    }
    return -1;
}

i32 hda_stream_open(u32 sample_rate, u16 bits, u16 channels, u32 buf_frames)
{
    i32 h = _hda_client_open_impl(sample_rate, bits, channels, buf_frames, true);
    if (h > 0)
    {
        dbg_printf("HDA STREAM: opened %uHz %ubit %uch buf=%u frames\r\n",
                   sample_rate, bits, channels, buf_frames);
        return 0;
    }
    return h;
}

i32 hda_stream_write(u8 *data, u32 size)
{
    i32 h = _hda_find_legacy_client();
    if (h <= 0)
    {
        return -1;
    }
    return hda_client_write(h, data, size);
}

i32 hda_stream_queued_frames(void)
{
    i32 h = _hda_find_legacy_client();
    if (h <= 0)
    {
        return -1;
    }
    return hda_client_queued_frames(h);
}

void hda_stream_stop(void)
{
    i32 h = _hda_find_legacy_client();
    if (h > 0)
    {
        hda_client_close(h);
    }
}

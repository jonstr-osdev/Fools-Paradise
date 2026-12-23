#ifndef HDA_H
#define HDA_H

#include "../lang/lang.h"
#include "pci.h"
#include <stdbool.h>

/* ---- global registers (offsets from BAR0 MMIO base) ---- */
#define HDA_REG_GCAP            0x00    /* u16: global capabilities          */
#define HDA_REG_VMIN            0x02    /* u8:  minor version                */
#define HDA_REG_VMAJ            0x03    /* u8:  major version                */
#define HDA_REG_OUTPAY          0x04    /* u16: output payload capability    */
#define HDA_REG_INPAY           0x06    /* u16: input payload capability     */
#define HDA_REG_GCTL            0x08    /* u32: global control               */
#define HDA_REG_WAKEEN          0x0C    /* u16: wake enable                  */
#define HDA_REG_STATESTS        0x0E    /* u16: state change status          */
#define HDA_REG_GSTS            0x10    /* u16: global status                */
#define HDA_REG_INTCTL          0x20    /* u32: interrupt control            */
#define HDA_REG_INTSTS          0x24    /* u32: interrupt status             */
#define HDA_REG_WALCLK          0x30    /* u32: wall clock counter           */
#define HDA_REG_SSYNC           0x38    /* u32: stream synchronization       */

/* CORB registers */
#define HDA_REG_CORBLBASE       0x40    /* u32: CORB lower base address      */
#define HDA_REG_CORBUBASE       0x44    /* u32: CORB upper base address      */
#define HDA_REG_CORBWP          0x48    /* u16: CORB write pointer           */
#define HDA_REG_CORBRP          0x4A    /* u16: CORB read pointer            */
#define HDA_REG_CORBCTL         0x4C    /* u8:  CORB control                 */
#define HDA_REG_CORBSTS         0x4D    /* u8:  CORB status                  */
#define HDA_REG_CORBSIZE        0x4E    /* u8:  CORB size capability/select  */

/* RIRB registers */
#define HDA_REG_RIRBLBASE       0x50    /* u32: RIRB lower base address      */
#define HDA_REG_RIRBUBASE       0x54    /* u32: RIRB upper base address      */
#define HDA_REG_RIRBWP          0x58    /* u16: RIRB write pointer           */
#define HDA_REG_RINTCNT         0x5A    /* u16: response interrupt count     */
#define HDA_REG_RIRBCTL         0x5C    /* u8:  RIRB control                 */
#define HDA_REG_RIRBSTS         0x5D    /* u8:  RIRB status                  */
#define HDA_REG_RIRBSIZE        0x5E    /* u8:  RIRB size capability/select  */

/* Immediate Command interface */
#define HDA_REG_ICW             0x60    /* u32: immediate command write       */
#define HDA_REG_IRR             0x64    /* u32: immediate response read       */
#define HDA_REG_ICS             0x68    /* u16: immediate command status      */

#define HDA_ICS_ICB             (1u << 0)   /* immediate command busy         */
#define HDA_ICS_IRV             (1u << 1)   /* immediate response valid       */

/* DMA position lower base */
#define HDA_REG_DPLBASE         0x70    /* u32: DMA position lower base      */
#define HDA_REG_DPUBASE         0x74    /* u32: DMA position upper base      */

/* ---- stream descriptor registers (base + n*0x20) ---- */
#define HDA_SD_BASE             0x80    /* first output stream descriptor    */
#define HDA_SD_SIZE             0x20    /* stride between descriptors        */

/* offsets within a stream descriptor */
#define HDA_SD_CTL              0x00    /* u24 (3 bytes): stream control      */
#define HDA_SD_STS              0x03    /* u8:  stream status                */
#define HDA_SD_LPIB             0x04    /* u32: link position in buffer      */
#define HDA_SD_CBL              0x08    /* u32: cyclic buffer length (bytes) */
#define HDA_SD_LVI              0x0C    /* u16: last valid index             */
#define HDA_SD_FIFOS            0x10    /* u16: FIFO size                    */
#define HDA_SD_FMT              0x12    /* u16: stream format                */
#define HDA_SD_BDLPL            0x18    /* u32: BDL pointer lower            */
#define HDA_SD_BDLPU            0x1C    /* u32: BDL pointer upper            */

/* ---- GCTL bits ---- */
#define HDA_GCTL_CRST           (1u << 0)   /* controller reset              */
#define HDA_GCTL_FCNTRL         (1u << 1)   /* flush control                 */
#define HDA_GCTL_UNSOL          (1u << 8)   /* accept unsolicited responses  */

/* ---- INTCTL bits ---- */
#define HDA_INTCTL_SIE(n)       (1u << (n)) /* stream n interrupt enable     */
#define HDA_INTCTL_CIE          (1u << 30)  /* controller interrupt enable   */
#define HDA_INTCTL_GIE          (1u << 31)  /* global interrupt enable       */

/* ---- CORBCTL bits ---- */
#define HDA_CORBCTL_MEIE        (1u << 0)   /* memory error interrupt enable */
#define HDA_CORBCTL_RUN         (1u << 1)   /* CORB DMA engine run           */

/* ---- RIRBCTL bits ---- */
#define HDA_RIRBCTL_RINTCTL     (1u << 0)   /* response interrupt control    */
#define HDA_RIRBCTL_RUN         (1u << 1)   /* RIRB DMA engine run           */
#define HDA_RIRBCTL_OIC         (1u << 2)   /* overrun interrupt control     */

/* ---- stream descriptor CTL bits ---- */
#define HDA_SDCTL_SRST          (1u << 0)   /* stream reset                  */
#define HDA_SDCTL_RUN           (1u << 1)   /* stream run                    */
#define HDA_SDCTL_IOCE          (1u << 2)   /* interrupt on completion enable*/
#define HDA_SDCTL_FEIE          (1u << 3)   /* FIFO error interrupt enable   */
#define HDA_SDCTL_DEIE          (1u << 4)   /* descriptor error int enable   */
/* bits 20-23: stream number (shifted left 20 in the 24-bit CTL register)    */
#define HDA_SDCTL_STRM_SHIFT    20
#define HDA_SDCTL_STRM_MASK     (0xFu << HDA_SDCTL_STRM_SHIFT)

/* ---- stream descriptor STS bits ---- */
#define HDA_SDSTS_BCIS          (1u << 2)   /* buffer completion interrupt    */
#define HDA_SDSTS_FIFOE         (1u << 3)   /* FIFO error                    */
#define HDA_SDSTS_DESE          (1u << 4)   /* descriptor error              */
#define HDA_SDSTS_FIFORDY       (1u << 5)   /* FIFO ready                    */

/* ---- codec verb helpers ---- */
#define HDA_VERB_GET_PARAM      0xF0000     /* get parameter                 */
#define HDA_VERB_SET_STREAM     0x70600     /* set stream channel            */
#define HDA_VERB_SET_PIN_CTRL   0x70700     /* set pin widget control        */
#define HDA_VERB_SET_FORMAT     0x20000     /* set converter stream format   */
#define HDA_VERB_SET_AMP_GAIN   0x30000     /* set amplifier gain/mute       */
#define HDA_VERB_SET_POWER      0x70500     /* set power state               */
#define HDA_VERB_GET_CONN_LIST  0xF0200     /* get connection list entry     */
#define HDA_VERB_SET_CONN_SEL   0x70100     /* set connection select         */
#define HDA_VERB_SET_EAPD       0x70C00     /* set EAPD/BTL enable           */
#define HDA_VERB_GET_PIN_SENSE  0xF0900     /* get pin sense                 */

/* ---- codec parameter IDs (payload for GET_PARAM) ---- */
#define HDA_PARAM_VENDOR_ID     0x00
#define HDA_PARAM_REV_ID        0x02
#define HDA_PARAM_SUBNODE_CNT   0x04
#define HDA_PARAM_FN_GROUP_TYPE 0x05
#define HDA_PARAM_AUDIO_CAPS    0x09
#define HDA_PARAM_PIN_CAPS      0x0C
#define HDA_PARAM_CONN_LIST_LEN 0x0E
#define HDA_PARAM_OUT_AMP_CAPS  0x12
#define HDA_PARAM_AUDIO_WIDGET  0x09

/* ---- widget types (bits 23:20 of audio widget caps) ---- */
#define HDA_WIDGET_AUD_OUT      0x00
#define HDA_WIDGET_AUD_IN       0x01
#define HDA_WIDGET_AUD_MIX      0x02
#define HDA_WIDGET_AUD_SEL      0x03
#define HDA_WIDGET_PIN          0x04
#define HDA_WIDGET_POWER        0x05
#define HDA_WIDGET_VOL_KNOB     0x06
#define HDA_WIDGET_BEEP_GEN     0x07

/* ---- pin widget control bits ---- */
#define HDA_PIN_OUT_EN          (1u << 6)

/* ---- amplifier gain flags ---- */
#define HDA_AMP_SET_OUTPUT      (1u << 15)
#define HDA_AMP_SET_LEFT        (1u << 13)
#define HDA_AMP_SET_RIGHT       (1u << 12)
#define HDA_AMP_SET_LR          (HDA_AMP_SET_LEFT | HDA_AMP_SET_RIGHT)
#define HDA_AMP_MUTE            (1u << 7)

/* ---- stream format register encoding ---- */
#define HDA_FMT_BASE_48K       0            /* 48 kHz base                   */
#define HDA_FMT_BASE_44K       (1u << 14)   /* 44.1 kHz base                 */
#define HDA_FMT_MULT(m)        (((m)-1) << 11) /* multiplier (1-4)          */
#define HDA_FMT_DIV(d)         (((d)-1) << 8)  /* divisor (1-8)             */
#define HDA_FMT_BITS_16        (1u << 4)    /* 16-bit samples                */
#define HDA_FMT_BITS_32        (4u << 4)    /* 32-bit samples                */
#define HDA_FMT_CHAN(c)        ((c)-1)      /* channels (1-16)               */

/* ---- BDL (buffer descriptor list) ---- */
#define HDA_BDL_MAX_ENTRIES     256

typedef struct __attribute__((packed)) {
    u64 address;        /* physical address of buffer                        */
    u32 length;         /* buffer length in bytes                            */
    u32 ioc;            /* bit 0: interrupt on completion                    */
} hda_bdl_entry_t;

/* ---- WAV file header ---- */
typedef struct __attribute__((packed)) {
    u32 riff_id;        /* "RIFF" = 0x46464952                              */
    u32 file_size;      /* file size - 8                                     */
    u32 wave_id;        /* "WAVE" = 0x45564157                              */
} wav_riff_header_t;

typedef struct __attribute__((packed)) {
    u32 chunk_id;       /* chunk fourcc                                      */
    u32 chunk_size;     /* chunk data size                                   */
} wav_chunk_header_t;

typedef struct __attribute__((packed)) {
    u16 audio_format;   /* 1 = PCM                                           */
    u16 num_channels;   /* 1 = mono, 2 = stereo                              */
    u32 sample_rate;    /* e.g. 44100, 48000                                 */
    u32 byte_rate;      /* sample_rate * num_channels * bits_per_sample/8     */
    u16 block_align;    /* num_channels * bits_per_sample / 8                 */
    u16 bits_per_sample;/* 8, 16, 24, 32                                     */
} wav_fmt_chunk_t;

/* parsed WAV info */
typedef struct {
    u32 sample_rate;
    u16 channels;
    u16 bits_per_sample;
    u8 *pcm_data;       /* pointer into the WAV buffer at start of PCM data  */
    u32 pcm_size;       /* size of PCM data in bytes                         */
    u16 hda_format;     /* pre-computed HDA stream format register value     */
} wav_info_t;

/* ---- Multi-client software audio bus ---- */
#define HDA_MAX_CLIENTS         16
#define HDA_BUS_RATE            48000U
#define HDA_BUS_DMA_FRAMES      4096U
#define HDA_BUS_BDL_ENTRIES     8U      /* 512 frames = 10.67 ms per IOC IRQ */
#define HDA_BUS_TARGET_LEAD     1536U   /* 32.0 ms DMA cushion (3x IRQ cadence) */
#define HDA_BUS_SILENCE_FLOOR   1024U   /* 21.3 ms silence floor when all clients idle */
#define HDA_BUS_UNDERRUN_GUARD  64U     /* 1.33 ms true HDA FIFO underrun guard */
#define HDA_BUS_RECOVERY_LEAD   256U    /* 5.33 ms recovery jump only on true underrun */
#define HDA_CLIENT_RING_FRAMES  8192U

typedef struct {
    bool     active;
    bool     is_legacy;
    u32      owner_task_id;
    u32      sample_rate;
    u16      bits;
    u16      channels;
    u32      frame_size;
    u32      gain_q8;
    i16     *ring_pcm;        /* HDA_CLIENT_RING_FRAMES stereo S16LE frames */
    u32      ring_pages;      /* PMM page count for ring_pcm */
    u64      read_fp;         /* 16.16 fixed-point source frame cursor */
    u64      write_frames;    /* monotonic source frames written */
    u64      step_fp;         /* ((u64)sample_rate << 16) / HDA_BUS_RATE */
} hda_client_t;

/* ---- controller state ---- */
typedef struct {
    u64             mmio_base;      /* BAR0 virtual (identity-mapped) addr   */
    hda_bdl_entry_t *bdl;           /* BDL for output stream                 */
    u8              codec_addr;     /* address of first responding codec     */
    u16             dac_nid;        /* NID of output DAC widget              */
    u16             pin_nid;        /* NID of output pin widget              */
    u8              out_stream_idx; /* output stream descriptor index        */
    bool            playing;        /* playback in progress                  */
    bool            initialized;    /* driver successfully initialized       */
    u8              irq;            /* PCI interrupt line                    */
    /* streaming state */
    bool            streaming;      /* streaming mode active                 */
    u8             *stream_buf;     /* contiguous DMA buffer (circular)      */
    u32             stream_buf_size;  /* total buffer size in bytes           */
    u32             stream_half_size; /* bytes per BDL entry (buf_size / 2)  */
    u32             stream_frame_size;/* bytes per frame (ch * bits/8)       */
    u32             stream_last_lpib; /* last frame-aligned LPIB [0, buf_size) */
    u64             stream_hw_pos;    /* monotonic bytes consumed by DMA       */
    u64             stream_sw_pos;    /* monotonic bytes written by software   */
    volatile u32    stream_irq_count; /* incremented by IRQ on each IOC      */
    u8             *stream_dma_buf; /* cached contiguous DMA buffer          */
    u32             stream_dma_pages; /* size of cached DMA buffer in pages  */
    u32             stream_rate;    /* sample rate in Hz                     */
    u8              volume_pct;     /* cached master volume (0..100)         */
    bool            muted;          /* cached master mute flag               */
    u8              amp_steps;      /* codec output amp NumSteps (<= 0x7F)   */
    /* multi-client software audio bus */
    volatile u8     bus_lock;       /* cross-CPU IRQ-safe spinlock for bus + DMA state */
    u32             active_clients;
    hda_client_t    clients[HDA_MAX_CLIENTS];
} hda_controller_t;

/* ---- public API ---- */
void hda_init(void);
i32  hda_play_wav(u8 *wav_data, u32 wav_size);
void hda_stop(void);
u8   hda_is_playing(void);
void hda_set_volume(u8 pct);
u8   hda_get_volume(void);
void hda_set_mute(u8 muted);
u8   hda_get_mute(void);

/* streaming API (legacy per-task default stream + multi-client handle API) */
i32  hda_stream_open(u32 sample_rate, u16 bits, u16 channels, u32 buf_frames);
i32  hda_stream_write(u8 *data, u32 size);
i32  hda_stream_queued_frames(void);
void hda_stream_stop(void);

i32  hda_client_open(u32 sample_rate, u16 bits, u16 channels, u32 buf_frames);
i32  hda_client_write(i32 handle, const u8 *data, u32 size);
i32  hda_client_queued_frames(i32 handle);
i32  hda_client_set_gain(i32 handle, u32 gain_q8);
void hda_client_close(i32 handle);
u32  hda_bus_active_clients(void);
u32  hda_bus_mix_block(i16 *out_lr, u32 frames);
void hda_detach_for_task(uint32_t task_id);

#endif /* HDA_H */

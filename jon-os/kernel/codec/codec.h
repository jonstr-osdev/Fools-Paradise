/*************************************************************************************//*
/
/ JON-STR 06-20-2026
/  - Freestanding kernel codec interface (zlib, PNG, JPEG, MP3, OGG Vorbis)
/  - Zero libc dependencies in kernel builds; host-compilable via CODEC_HOST_TEST
/  - Allocates decoded output buffers on calling task heap so MOSL c::free owns them
/
*//*************************************************************************************/

#ifndef CODEC_H
#define CODEC_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* ---- error codes ---- */
#define CODEC_OK                0
#define CODEC_ERR_INVALID      (-1)
#define CODEC_ERR_OOM          (-2)
#define CODEC_ERR_UNSUPPORTED  (-3)
#define CODEC_ERR_CORRUPT      (-4)

/* ---- image & audio safety bounds ---- */
#define CODEC_IMG_MAX_DIM          4096U
#define CODEC_IMG_MAX_PIXELS       (CODEC_IMG_MAX_DIM * CODEC_IMG_MAX_DIM)
#define CODEC_AUDIO_MAX_PCM_BYTES  67108864U
#define CODEC_AUDIO_MIN_RATE       8000U
#define CODEC_AUDIO_MAX_RATE       192000U
#define CODEC_AUDIO_MAX_CHANNELS   2U

/* ---- task-heap allocation abstraction (kernel vs host unit test) ---- */
#ifdef CODEC_HOST_TEST

#include <stdlib.h>
#include <string.h>

#ifdef CODEC_HOST_CUSTOM_ALLOC
void *codec_task_alloc(size_t nbytes);
void *codec_task_calloc(size_t count, size_t size);
void *codec_task_realloc(void *ptr, size_t size);
void  codec_task_free(void *ptr);
#else
static inline void *codec_task_alloc(size_t nbytes)
{
    if (nbytes == 0)
    {
        return (0);
    }
    return malloc(nbytes);
}

static inline void *codec_task_calloc(size_t count, size_t size)
{
    if (count == 0 || size == 0)
    {
        return (0);
    }
    return calloc(count, size);
}

static inline void *codec_task_realloc(void *ptr, size_t size)
{
    return realloc(ptr, size);
}

static inline void codec_task_free(void *ptr)
{
    if (ptr)
    {
        free(ptr);
    }
}
#endif /* CODEC_HOST_CUSTOM_ALLOC */

#else /* freestanding kernel build */

#include "stdlib/string.h"
#include "stdlib/stdlib.h"
#include "task/task.h"
#include "mm/heap.h"

static inline heap_t *_codec_active_heap(void)
{
    task_t *t = task_current();
    if (t)
    {
        return t->alloc_override ? t->alloc_override : task_get_heap(t);
    }
    return kernel_heap_ptr();
}

static inline void *codec_task_alloc(size_t nbytes)
{
    return heap_alloc(_codec_active_heap(), nbytes);
}

static inline void *codec_task_calloc(size_t count, size_t size)
{
    return heap_calloc(_codec_active_heap(), count, size);
}

static inline void *codec_task_realloc(void *ptr, size_t size)
{
    return heap_realloc(_codec_active_heap(), ptr, size);
}

static inline void codec_task_free(void *ptr)
{
    if (ptr)
    {
        heap_free(_codec_active_heap(), ptr);
    }
}

#endif /* CODEC_HOST_TEST */

/* ---- public codec entry points (task context only, never ISR) ---- */

int32_t codec_zlib_inflate(const uint8_t *src, uint32_t src_len,
                           uint8_t *dst, uint32_t dst_cap, uint32_t *out_len);

int32_t codec_decode_png(const uint8_t *data, uint32_t len,
                         uint32_t **out_px, uint32_t *out_w, uint32_t *out_h);

int32_t codec_decode_jpg(const uint8_t *data, uint32_t len,
                         uint32_t **out_px, uint32_t *out_w, uint32_t *out_h);

int32_t codec_decode_mp3(const uint8_t *data, uint32_t len,
                         int16_t **out_pcm, uint32_t *out_frames,
                         uint32_t *out_rate, uint16_t *out_ch);

int32_t codec_decode_ogg(const uint8_t *data, uint32_t len,
                         int16_t **out_pcm, uint32_t *out_frames,
                         uint32_t *out_rate, uint16_t *out_ch);

#endif /* CODEC_H */

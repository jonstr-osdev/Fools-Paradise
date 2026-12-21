#ifndef MEMCPY_SSE2_H
#define MEMCPY_SSE2_H

#include <stdint.h>
#include <stddef.h>

/* SSE2 streaming-store memcpy for write-combining destinations (e.g. MMIO framebuffer).
   Uses movntdq (non-temporal stores) to bypass cache -- assumes destination is
   uncacheable or write-combining memory. Source must be in normal WB memory.
   Both src and dst should be 16-byte aligned for best performance; unaligned
   head/tail bytes are handled with scalar stores. */
void memcpy_sse2(void *dst, const void *src, size_t n);

/* Same streaming-store copy without trailing _mm_sfence(); caller must fence. */
void memcpy_sse2_nofence(void *dst, const void *src, size_t n);

/* Single-pass SSE2 nearest-neighbor scaled 32bpp blit (dst_pitch in bytes, src_stride in pixels).
   Uses streaming movntdq when dst and dst_pitch are 16-byte aligned; caller must sfence. */
void blit_scaled_sse2_nofence(uint8_t *dst, uint32_t dst_pitch,
                              const uint32_t *src, uint32_t src_stride,
                              uint32_t src_w, uint32_t src_h, uint32_t scale);

/* Same as blit_scaled_sse2_nofence with trailing _mm_sfence(). */
void blit_scaled_sse2(uint8_t *dst, uint32_t dst_pitch,
                      const uint32_t *src, uint32_t src_stride,
                      uint32_t src_w, uint32_t src_h, uint32_t scale);

/* Arbitrary nearest-neighbor 32bpp stretch blit (strides in pixels).
   Uses SSE2 fast paths for 1x/2x/3x/4x and row-cached DDA for arbitrary resize/maximize. */
void blit_stretch_u32(uint32_t *dst, uint32_t dst_stride, uint32_t dst_w, uint32_t dst_h,
                      const uint32_t *src, uint32_t src_stride, uint32_t src_w, uint32_t src_h);

#endif /* MEMCPY_SSE2_H */

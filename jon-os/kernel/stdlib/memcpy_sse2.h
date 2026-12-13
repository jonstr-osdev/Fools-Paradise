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

#endif /* MEMCPY_SSE2_H */

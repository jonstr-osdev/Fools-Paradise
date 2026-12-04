#ifndef BGA_H
#define BGA_H

#include <stdint.h>
#include <stdbool.h>

/* Bochs VGA (BGA) DISPI register driver
 *
 * Owns the VBE DISPI I/O port interface for:
 *  - Display invalidation (forces QEMU dirty-page refresh under WHPX)
 *  - Hardware double-buffering via Y_OFFSET page flipping
 *  - Runtime resolution switching
 */

/* Detect BGA, configure double-buffering if VRAM sufficient. Call after
 * compositor_init() and mtrr_set_wc() in kmain. */
void bga_init(uint16_t width, uint16_t height, uint16_t pitch);

/* Poke Y_OFFSET to force QEMU to mark its display dirty. Harmless under TCG,
 * required under WHPX where EPT doesn't track framebuffer MMIO writes. */
void bga_invalidate(void);

/* Swap visible page (0 or 1). Writes Y_OFFSET = page * display_height. */
void bga_flip(int page);

/* Returns true if double-buffering is active (VRAM fits 2 pages). */
bool bga_double_buffered(void);

/* Reprogram resolution. Disables VBE, sets XRES/YRES/BPP/VIRT_HEIGHT,
 * re-enables with LFB bit. Returns new pitch in bytes, or 0 on failure. */
uint16_t bga_set_mode(uint16_t w, uint16_t h, uint16_t bpp);

#endif /* BGA_H */

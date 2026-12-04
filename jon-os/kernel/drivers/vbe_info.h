
#ifndef VBE_INFO_H
#define VBE_INFO_H

#include <stdint.h>

typedef struct {
    uint32_t  fb_addr;      /* boot16.asm writes a 32-bit phys addr */
    uint16_t  width;
    uint16_t  height;
    uint16_t  pitch;
    uint8_t   bpp;
    uint16_t  mode_number;  /* VBE mode number selected by boot16.asm */
} __attribute__((packed)) vbe_info_t;

#endif /* VBE_INFO_H */
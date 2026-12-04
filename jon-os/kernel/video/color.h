/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - Modular 32bpp color system for VESA framebuffer
/  - Format: 0x00RRGGBB (matches VBE 32bpp direct color)
/  - Named palette for console, shell, UI elements
/  - Use COLOR_RGB() to build colors from components
/  - Use COLOR_R/G/B() to extract components
/
*//*************************************************************************************/

#ifndef COLOR_H
#define COLOR_H

#include <stdint.h>

/* ---- 32bpp color type ---- */
typedef uint32_t color_t;

/* ---- pack / unpack ---- */
#define COLOR_RGB(r, g, b)  ((color_t)( \
    (((uint32_t)(r) & 0xFF) << 16) |    \
    (((uint32_t)(g) & 0xFF) <<  8) |    \
    (((uint32_t)(b) & 0xFF) <<  0)))

#define COLOR_R(c)  (((c) >> 16) & 0xFF)
#define COLOR_G(c)  (((c) >>  8) & 0xFF)
#define COLOR_B(c)  (((c) >>  0) & 0xFF)

/* ---- named palette (C64-inspired) ---- */
#define COL_BLACK       COLOR_RGB(0x00, 0x00, 0x00)
#define COL_WHITE       COLOR_RGB(0xFF, 0xFF, 0xFF)
#define COL_RED         COLOR_RGB(0x88, 0x00, 0x00)
#define COL_CYAN        COLOR_RGB(0xAA, 0xFF, 0xEE)
#define COL_PURPLE      COLOR_RGB(0xCC, 0x44, 0xCC)
#define COL_GREEN       COLOR_RGB(0x00, 0xCC, 0x55)
#define COL_BLUE        COLOR_RGB(0x00, 0x00, 0xAA)
#define COL_YELLOW      COLOR_RGB(0xEE, 0xEE, 0x77)
#define COL_ORANGE      COLOR_RGB(0xDD, 0x88, 0x55)
#define COL_BROWN       COLOR_RGB(0x66, 0x44, 0x00)
#define COL_LIGHT_RED   COLOR_RGB(0xFF, 0x77, 0x77)
#define COL_DARK_GREY   COLOR_RGB(0x33, 0x33, 0x33)
#define COL_GREY        COLOR_RGB(0x77, 0x77, 0x77)
#define COL_LIGHT_GREEN COLOR_RGB(0xAA, 0xFF, 0x66)
#define COL_LIGHT_BLUE  COLOR_RGB(0x00, 0x88, 0xFF)
#define COL_LIGHT_GREY  COLOR_RGB(0xBB, 0xBB, 0xBB)

/* ---- theme: shell colors ---- */
#define THEME_BG        COL_BLACK
#define THEME_FG        COL_LIGHT_GREY
#define THEME_BANNER    COL_LIGHT_BLUE
#define THEME_PROMPT    COL_GREEN
#define THEME_INPUT     COL_WHITE
#define THEME_ERROR     COL_LIGHT_RED
#define THEME_HEADING   COL_CYAN
#define THEME_ACCENT    COL_YELLOW

#endif /* COLOR_H */

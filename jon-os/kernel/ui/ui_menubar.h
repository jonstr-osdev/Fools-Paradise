/*************************************************************************************//*
/
/ JON-STR 2026
/  - Reusable menu bar widget for window title-bar-area menus
/  - Extracted from paradise.c (T-015..T-019)
/  - Usage: init bar, add menus with entries, render, handle clicks
/
*//*************************************************************************************/

#ifndef UI_MENUBAR_H
#define UI_MENUBAR_H

#include <stdint.h>
#include "video/canvas.h"
#include "lang/lang.h"

#define MENUBAR_MAX_MENUS    8
#define MENU_MAX_ENTRIES    16
#define MENU_LABEL_LEN      24
#define MENU_SHORTCUT_LEN   16

typedef void (*menu_action_fn)(void *ctx);

typedef struct {
    char           label[MENU_LABEL_LEN];
    char           shortcut[MENU_SHORTCUT_LEN];
    menu_action_fn action;
    void          *action_ctx;
    u8             separator;
    u8             enabled;
} menu_entry_t;

typedef struct {
    char          label[MENU_LABEL_LEN];
    menu_entry_t  entries[MENU_MAX_ENTRIES];
    u8            entry_count;
    u16           x_offset;
    u16           label_width;
} menu_t;

typedef struct {
    menu_t  menus[MENUBAR_MAX_MENUS];
    u8      menu_count;
    i8      open_menu;
    i8      hover_entry;
} menu_bar_t;

void      menubar_init(menu_bar_t *bar);
void      menubar_close(menu_bar_t *bar);
menu_t   *menubar_add_menu(menu_bar_t *bar, const char *label);
void      menu_add_entry(menu_t *m, const char *label, const char *shortcut,
                         menu_action_fn action, void *ctx);
void      menu_add_separator(menu_t *m);
void      menubar_layout(menu_bar_t *bar);
void      menubar_render(menu_bar_t *bar, canvas_t *cvs, u32 vis_cols);
void      menubar_dropdown_render(menu_bar_t *bar, canvas_t *cvs, u32 vis_cols);
int       menubar_click(menu_bar_t *bar, u32 col, u32 row);

#endif /* UI_MENUBAR_H */

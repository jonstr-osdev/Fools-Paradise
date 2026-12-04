/*************************************************************************************//*
/
/ JON-STR 2026
/  - Shared popup menu widget for context actions
/
*//*************************************************************************************/

#ifndef UI_POPUP_H
#define UI_POPUP_H

#include <stdint.h>
#include "event/event.h"
#include "video/canvas.h"

#define UI_POPUP_MAX_ENTRIES  8
#define UI_POPUP_LABEL_LEN   48

typedef void (*ui_popup_action_fn)(void *ctx);

typedef struct {
    char               label[UI_POPUP_LABEL_LEN];
    ui_popup_action_fn action;
    void              *ctx;
    uint8_t            enabled;
} ui_popup_entry_t;

typedef struct {
    ui_popup_entry_t entries[UI_POPUP_MAX_ENTRIES];
    uint8_t          entry_count;
    uint8_t          open;
    int8_t           hover_entry;
    int16_t          x;
    int16_t          y;
    uint16_t         w;
} ui_popup_menu_t;

void ui_popup_init(ui_popup_menu_t *menu);
void ui_popup_clear(ui_popup_menu_t *menu);
void ui_popup_add_entry(ui_popup_menu_t *menu, const char *label,
                        ui_popup_action_fn action, void *ctx,
                        uint8_t enabled);
void ui_popup_open(ui_popup_menu_t *menu, canvas_t *canvas, int16_t x, int16_t y);
void ui_popup_close(ui_popup_menu_t *menu);
void ui_popup_render(ui_popup_menu_t *menu, canvas_t *canvas);
int  ui_popup_handle_event(ui_popup_menu_t *menu, canvas_t *canvas, const event_t *ev);

#endif /* UI_POPUP_H */
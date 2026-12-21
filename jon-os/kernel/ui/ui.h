/*************************************************************************************//*
/
/ JON-STR 2026
/  - UI widget library for modal dialogs
/  - Widgets: label, button, text input, listbox
/  - Panel manages widget list, focus, event routing, and rendering
/  - Default widget rendering uses the shared scaled system font
/  - Native glyph rendering remains an explicit opt-out path only
/
*//*************************************************************************************/

#ifndef UI_H
#define UI_H

#include <stdint.h>
#include "video/font_scale.h"
#include "video/canvas.h"
#include "event/event.h"

/* default UI metrics follow the active scaled system font */
#define UI_GLYPH_W      FONT_CELL_W
#define UI_GLYPH_H      FONT_CELL_H
#define UI_PAD           4
#define UI_ROW_H         (UI_GLYPH_H + UI_PAD)
#define UI_BORDER_WIDTH  1

/* widget types */
typedef enum {
    UI_LABEL,
    UI_BUTTON,
    UI_TEXTINPUT,
    UI_LISTBOX,
    UI_TEXTAREA,
    UI_CHECKBOX,
    UI_SLIDER,
} ui_widget_type_t;

#define UI_SLIDER_HORIZONTAL 0
#define UI_SLIDER_VERTICAL   1

typedef struct ui_widget ui_widget_t;
typedef struct window    window_t;

typedef void (*ui_callback_fn)(ui_widget_t *w, void *ctx);
typedef int  (*ui_modal_event_fn)(const event_t *ev, void *ctx);
typedef void (*ui_modal_draw_fn)(void *ctx);

struct ui_widget {
    ui_widget_type_t type;
    int16_t  x, y;
    uint16_t w, h;
    uint8_t  focused;
    uint8_t  enabled;
    uint8_t  visible;
    uint8_t  focusable;
    ui_widget_t *next;

    union {
        struct {
            char     text[128];
            uint32_t fg;
        } label;

        struct {
            char          text[64];
            uint32_t      fg;
            uint32_t      bg;
            ui_callback_fn on_click;
            void          *ctx;
        } button;

        struct {
            char     buf[256];
            uint16_t cursor;
            uint16_t len;
            uint16_t max_len;
            uint16_t scroll;
            uint16_t readonly_start;
            uint16_t readonly_end;
            uint32_t fg;
            uint32_t bg;
        } textinput;

        struct {
            const char    **items;
            uint16_t       count;
            int16_t        selected;
            uint16_t       scroll;
            uint16_t       visible_rows;
            uint32_t       fg;
            uint32_t       bg;
            uint32_t       sel_fg;
            uint32_t       sel_bg;
            ui_callback_fn on_select;
            void          *ctx;
        } listbox;

        struct {
            const char   *text;
            uint16_t      scroll;
            uint16_t      total_lines;
            uint16_t      visible_rows;
            uint32_t      fg;
            uint32_t      bg;
        } textarea;

        struct {
            char           text[64];
            uint8_t        checked;
            uint32_t       fg;
            uint32_t       bg;
            ui_callback_fn on_toggle;
            void          *ctx;
        } checkbox;

        struct {
            int32_t        min;
            int32_t        max;
            int32_t        value;
            int32_t        step;
            uint8_t        orientation;
            uint8_t        dragging;
            char           label[48];
            char           suffix[16];
            uint32_t       fg;
            uint32_t       bg;
            uint32_t       fill_col;
            ui_callback_fn on_change;
            void          *ctx;
        } slider;
    };
};

/* panel: container for a set of widgets on a canvas */
typedef struct {
    canvas_t    *canvas;
    ui_widget_t *widgets;
    ui_widget_t *focus;
    uint32_t     bg;
} ui_panel_t;

/* ---- panel API ---- */
void ui_panel_init(ui_panel_t *p, canvas_t *canvas, uint32_t bg);
void ui_panel_add(ui_panel_t *p, ui_widget_t *w);
int  ui_panel_handle_event(ui_panel_t *p, const event_t *ev);
void ui_panel_draw(ui_panel_t *p);
void ui_panel_focus_next(ui_panel_t *p);
void ui_panel_focus_prev(ui_panel_t *p);

/* Generic modal event loop for panel-backed dialogs.
 * on_event (optional): return <0 handled+redraw, >0 handled/no-redraw, 0 pass to ui_panel_handle_event.
 * on_draw  (optional): called after ui_panel_draw(panel) and before canvas_present(modal->canvas).
 * Destroys modal and refocuses parent (if non-NULL) before returning. */
void ui_modal_run(window_t *modal, window_t *parent, ui_panel_t *panel,
                  int *done, ui_modal_event_fn on_event,
                  ui_modal_draw_fn on_draw, void *ctx);

/* ---- widget init ---- */
void ui_label_init(ui_widget_t *w, int16_t x, int16_t y,
                   const char *text, uint32_t fg);
void ui_button_init(ui_widget_t *w, int16_t x, int16_t y,
                    uint16_t bw, uint16_t bh, const char *text,
                    ui_callback_fn on_click, void *ctx);
void ui_textinput_init(ui_widget_t *w, int16_t x, int16_t y,
                       uint16_t ti_w, uint16_t max_len);
void ui_listbox_init(ui_widget_t *w, int16_t x, int16_t y,
                     uint16_t lw, uint16_t lh);

/* ---- textinput helpers ---- */
void        ui_textinput_set_text(ui_widget_t *w, const char *text);
const char *ui_textinput_get_text(ui_widget_t *w);
void        ui_textinput_set_readonly_span(ui_widget_t *w, uint16_t start, uint16_t end);

/* ---- listbox helpers ---- */
void    ui_listbox_set_items(ui_widget_t *w, const char **items, uint16_t count);
int16_t ui_listbox_get_selected(ui_widget_t *w);
/* Hit-test listbox item row index at panel-local (mx, my), or -1 if outside/invalid. */
int16_t ui_listbox_row_at(const ui_widget_t *w, int32_t mx, int32_t my);

/* ---- textarea ---- */
void ui_textarea_init(ui_widget_t *w, int16_t x, int16_t y,
                      uint16_t tw, uint16_t th);
void ui_textarea_set_text(ui_widget_t *w, const char *text);

/* ---- label / button mutators ---- */
void ui_label_set_text(ui_widget_t *w, const char *text);
void ui_button_set_text(ui_widget_t *w, const char *text);

/* ---- checkbox ---- */
void    ui_checkbox_init(ui_widget_t *w, int16_t x, int16_t y,
                        const char *text, ui_callback_fn on_toggle, void *ctx);
uint8_t ui_checkbox_is_checked(ui_widget_t *w);
void    ui_checkbox_set_checked(ui_widget_t *w, uint8_t checked);

/* ---- slider (horizontal or vertical) ---- */
void    ui_slider_init(ui_widget_t *w, int16_t x, int16_t y,
                       uint16_t sw, uint16_t sh, uint8_t orientation);
void    ui_slider_set_range(ui_widget_t *w, int32_t min, int32_t max, int32_t step);
void    ui_slider_set_value(ui_widget_t *w, int32_t value);
int32_t ui_slider_get_value(ui_widget_t *w);
void    ui_slider_set_label(ui_widget_t *w, const char *label, const char *suffix);
void    ui_slider_set_callback(ui_widget_t *w, ui_callback_fn on_change, void *ctx);

/* ---- alloc helpers (MOSL cannot sizeof C types) ---- */
ui_widget_t *ui_widget_alloc(void);
void         ui_widget_free(ui_widget_t *w);
ui_panel_t  *ui_panel_alloc(void);
void         ui_panel_free(ui_panel_t *p);

#endif /* UI_H */

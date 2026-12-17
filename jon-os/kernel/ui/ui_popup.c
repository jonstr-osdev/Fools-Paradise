/*************************************************************************************//*
/
/ JON-STR 2026
/  - Shared popup menu widget for context actions
/
*//*************************************************************************************/

#include "ui/ui_popup.h"
#include "ui/ui.h"
#include "drivers/keyboard.h"
#include "video/color.h"
#include "stdlib/string.h"
#include "stdlib/stdlib.h"

#define UI_POPUP_BG         COLOR_RGB(0x22, 0x22, 0x22)
#define UI_POPUP_BORDER     COLOR_RGB(0x66, 0x66, 0x66)
#define UI_POPUP_TEXT       COL_WHITE
#define UI_POPUP_TEXT_DIS   COLOR_RGB(0x77, 0x77, 0x77)
#define UI_POPUP_HOVER_BG   COLOR_RGB(0x33, 0x66, 0xCC)

static int _popup_hit(ui_popup_menu_t *menu, int16_t x, int16_t y)
{
    uint16_t h;

    if (!menu->open)
    {
        return 0;
    }

    h = (uint16_t)(menu->entry_count * UI_ROW_H + UI_PAD);
    return x >= menu->x && x < menu->x + (int16_t)menu->w
        && y >= menu->y && y < menu->y + (int16_t)h;
}

static int16_t _popup_entry_at(ui_popup_menu_t *menu, int16_t x, int16_t y)
{
    uint16_t row;

    if (!_popup_hit(menu, x, y) || y < menu->y + UI_PAD / 2)
    {
        return -1;
    }

    row = (uint16_t)(y - menu->y - UI_PAD / 2) / UI_ROW_H;
    if (row >= menu->entry_count)
    {
        return -1;
    }

    return (int16_t)row;
}

void ui_popup_init(ui_popup_menu_t *menu)
{
    memset(menu, 0, sizeof(*menu));
    menu->hover_entry = -1;
}

void ui_popup_clear(ui_popup_menu_t *menu)
{
    menu->entry_count = 0;
    menu->hover_entry = -1;
    menu->w = 0;
}

void ui_popup_add_entry(ui_popup_menu_t *menu, const char *label,
                        ui_popup_action_fn action, void *ctx,
                        uint8_t enabled)
{
    ui_popup_entry_t *entry;
    uint16_t label_w;

    if (menu->entry_count >= UI_POPUP_MAX_ENTRIES)
    {
        return;
    }

    entry = &menu->entries[menu->entry_count++];
    memset(entry, 0, sizeof(*entry));
    strncpy(entry->label, label ? label : "", UI_POPUP_LABEL_LEN - 1);
    entry->label[UI_POPUP_LABEL_LEN - 1] = '\0';
    entry->action = action;
    entry->ctx = ctx;
    entry->enabled = enabled;

    label_w = (uint16_t)(strlen(entry->label) * UI_GLYPH_W + UI_PAD * 4);
    if (label_w > menu->w)
    {
        menu->w = label_w;
    }
}

void ui_popup_open(ui_popup_menu_t *menu, canvas_t *canvas, int16_t x, int16_t y)
{
    uint16_t h;

    if (menu->entry_count == 0)
    {
        return;
    }

    h = (uint16_t)(menu->entry_count * UI_ROW_H + UI_PAD);
    if (menu->w == 0)
    {
        menu->w = 96;
    }

    if (x + (int16_t)menu->w > (int16_t)canvas->w)
    {
        x = (int16_t)canvas->w - (int16_t)menu->w;
    }
    if (y + (int16_t)h > (int16_t)canvas->h)
    {
        y = (int16_t)canvas->h - (int16_t)h;
    }
    if (x < 0)
    {
        x = 0;
    }
    if (y < 0)
    {
        y = 0;
    }

    menu->x = x;
    menu->y = y;
    menu->open = 1;
    menu->hover_entry = -1;
}

void ui_popup_close(ui_popup_menu_t *menu)
{
    menu->open = 0;
    menu->hover_entry = -1;
}

void ui_popup_render(ui_popup_menu_t *menu, canvas_t *canvas)
{
    uint16_t h;

    if (!menu->open)
    {
        return;
    }

    h = (uint16_t)(menu->entry_count * UI_ROW_H + UI_PAD);
    canvas_fill_rect(canvas, (uint32_t)menu->x, (uint32_t)menu->y,
                     menu->w, h, UI_POPUP_BG);
    canvas_rect(canvas, (uint32_t)menu->x, (uint32_t)menu->y,
                menu->w, h, UI_POPUP_BORDER);

    for (uint16_t i = 0; i < menu->entry_count; i++)
    {
        ui_popup_entry_t *entry = &menu->entries[i];
        uint32_t bg = UI_POPUP_BG;
        uint32_t fg = entry->enabled ? UI_POPUP_TEXT : UI_POPUP_TEXT_DIS;
        uint16_t row_y = (uint16_t)(menu->y + UI_PAD / 2 + i * UI_ROW_H);

        if ((int16_t)i == menu->hover_entry)
        {
            bg = UI_POPUP_HOVER_BG;
            canvas_fill_rect(canvas, (uint32_t)menu->x + UI_BORDER_WIDTH, row_y,
                             menu->w - 2 * UI_BORDER_WIDTH, UI_ROW_H, bg);
        }

        canvas_text_px(canvas, (uint32_t)menu->x + UI_PAD * 2, row_y + UI_PAD / 2,
                   entry->label, fg, bg);
    }
}

int ui_popup_handle_event(ui_popup_menu_t *menu, canvas_t *canvas, const event_t *ev)
{
    int16_t mx;
    int16_t my;
    int16_t idx;

    if (!menu->open)
    {
        return 0;
    }

    if (ev->type == EV_KEY_PRESS)
    {
        if (ev->key.scancode == SC_ESCAPE)
        {
            ui_popup_close(menu);
            return 1;
        }
        if (ev->key.scancode == SC_ENTER && menu->hover_entry >= 0)
        {
            idx = menu->hover_entry;
            if (menu->entries[idx].enabled && menu->entries[idx].action)
            {
                menu->entries[idx].action(menu->entries[idx].ctx);
            }
            ui_popup_close(menu);
            return 1;
        }
    }

    if (ev->type == EV_MOUSE_MOVE)
    {
        mx = (int16_t)(ev->mouse_move.x - canvas->x);
        my = (int16_t)(ev->mouse_move.y - canvas->y);
        menu->hover_entry = _popup_entry_at(menu, mx, my);
        return _popup_hit(menu, mx, my);
    }

    if (ev->type == EV_MOUSE_BUTTON && ev->mouse_button.pressed)
    {
        mx = (int16_t)(ev->mouse_button.x - canvas->x);
        my = (int16_t)(ev->mouse_button.y - canvas->y);
        idx = _popup_entry_at(menu, mx, my);
        if (idx >= 0)
        {
            menu->hover_entry = (int8_t)idx;
            if (menu->entries[idx].enabled && menu->entries[idx].action)
            {
                menu->entries[idx].action(menu->entries[idx].ctx);
            }
            ui_popup_close(menu);
            return 1;
        }

        ui_popup_close(menu);
        return 1;
    }

    return 0;
}

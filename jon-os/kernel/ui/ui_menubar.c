/*************************************************************************************//*
/
/ JON-STR 2026
/  - Reusable menu bar widget -- init, layout, render, click handling
/  - Extracted from paradise.c (T-015..T-019)
/
*//*************************************************************************************/

#include "ui/ui_menubar.h"
#include "video/color.h"
#include "stdlib/string.h"

void menubar_init(menu_bar_t *bar)
{
    bar->menu_count  = 0;
    bar->open_menu   = -1;
    bar->hover_entry = -1;
}

void menubar_close(menu_bar_t *bar)
{
    bar->open_menu   = -1;
    bar->hover_entry = -1;
}

menu_t *menubar_add_menu(menu_bar_t *bar, const char *label)
{
    if (bar->menu_count >= MENUBAR_MAX_MENUS)
    {
        return (0);
    }
    menu_t *m = &bar->menus[bar->menu_count++];
    strncpy(m->label, label, MENU_LABEL_LEN - 1);
    m->label[MENU_LABEL_LEN - 1] = '\0';
    m->entry_count = 0;
    m->x_offset    = 0;
    m->label_width = 0;
    return m;
}

void menu_add_entry(menu_t *m, const char *label, const char *shortcut,
                    menu_action_fn action, void *ctx)
{
    if (m->entry_count >= MENU_MAX_ENTRIES)
    {
        return;
    }
    menu_entry_t *e = &m->entries[m->entry_count++];
    strncpy(e->label, label, MENU_LABEL_LEN - 1);
    e->label[MENU_LABEL_LEN - 1] = '\0';
    if (shortcut)
    {
        strncpy(e->shortcut, shortcut, MENU_SHORTCUT_LEN - 1);
        e->shortcut[MENU_SHORTCUT_LEN - 1] = '\0';
    }
    else
    {
        e->shortcut[0] = '\0';
    }
    e->action     = action;
    e->action_ctx = ctx;
    e->separator  = 0;
    e->enabled    = 1;
}

void menu_add_separator(menu_t *m)
{
    if (m->entry_count > 0)
    {
        m->entries[m->entry_count - 1].separator = 1;
    }
}

void menubar_layout(menu_bar_t *bar)
{
    u16 offset = 2;
    for (u8 i = 0; i < bar->menu_count; i++)
    {
        menu_t *m = &bar->menus[i];
        m->x_offset    = offset;
        m->label_width = (u16)strlen(m->label);
        offset += m->label_width + 2;
    }
}

void menubar_render(menu_bar_t *bar, canvas_t *cvs, u32 vis_cols)
{
    color_t bar_bg  = 0xFF3C3C3C;
    color_t text_fg = COL_WHITE;
    color_t hi_bg   = 0xFF555555;

    for (u32 c = 0; c < vis_cols; c++)
    {
        canvas_glyph(cvs, c, 0, ' ', text_fg, bar_bg);
    }

    for (u8 i = 0; i < bar->menu_count; i++)
    {
        menu_t *m = &bar->menus[i];
        color_t bg = (i == (u8)bar->open_menu) ? hi_bg : bar_bg;
        u32 col = m->x_offset;
        for (u32 j = 0; j < m->label_width && m->label[j]; j++)
        {
            if (col < vis_cols)
            {
                canvas_glyph(cvs, col, 0, (u8)m->label[j], text_fg, bg);
            }
            col++;
        }
    }
}

void menubar_dropdown_render(menu_bar_t *bar, canvas_t *cvs, u32 vis_cols)
{
    if (bar->open_menu < 0)
    {
        return;
    }
    menu_t *m = &bar->menus[bar->open_menu];

    u32 dd_w = 0;
    for (u8 i = 0; i < m->entry_count; i++)
    {
        u32 lw    = strlen(m->entries[i].label);
        u32 sw    = strlen(m->entries[i].shortcut);
        u32 total = lw + sw + 4;
        if (total > dd_w)
        {
            dd_w = total;
        }
    }
    if (dd_w < 12)
    {
        dd_w = 12;
    }

    color_t dd_bg      = 0xFF2A2A2A;
    color_t hover_bg   = 0xFF555555;
    color_t text_fg    = COL_WHITE;
    color_t text_dis   = 0xFF666666;
    color_t sc_fg      = 0xFFAAAAAA;
    color_t sep_fg     = 0xFF555555;

    u32 draw_row = 1;
    for (u8 i = 0; i < m->entry_count; i++)
    {
        color_t fg = m->entries[i].enabled ? text_fg : text_dis;
        color_t bg = ((i8)i == bar->hover_entry) ? hover_bg : dd_bg;

        u32 x0 = m->x_offset;
        for (u32 c = 0; c < dd_w && x0 + c < vis_cols; c++)
        {
            canvas_glyph(cvs, x0 + c, draw_row, ' ', fg, bg);
        }

        u32 col = x0 + 1;
        const char *label = m->entries[i].label;
        while (*label && col < x0 + dd_w && col < vis_cols)
        {
            canvas_glyph(cvs, col, draw_row, (u8)*label, fg, bg);
            col++;
            label++;
        }

        u32 sc_len = strlen(m->entries[i].shortcut);
        if (sc_len > 0)
        {
            color_t sfg = m->entries[i].enabled ? sc_fg : text_dis;
            u32 sc_start = x0 + dd_w - sc_len - 1;
            const char *sc = m->entries[i].shortcut;
            col = sc_start;
            while (*sc && col < x0 + dd_w && col < vis_cols)
            {
                canvas_glyph(cvs, col, draw_row, (u8)*sc, sfg, bg);
                col++;
                sc++;
            }
        }

        draw_row++;

        if (m->entries[i].separator)
        {
            for (u32 c = 0; c < dd_w && x0 + c < vis_cols; c++)
            {
                canvas_glyph(cvs, x0 + c, draw_row, '-', sep_fg, dd_bg);
            }
            draw_row++;
        }
    }
}

int menubar_click(menu_bar_t *bar, u32 col, u32 row)
{
    if (row == 0)
    {
        i8 clicked = -1;
        for (u8 i = 0; i < bar->menu_count; i++)
        {
            menu_t *m = &bar->menus[i];
            if (col >= m->x_offset && col < m->x_offset + m->label_width)
            {
                clicked = (i8)i;
                break;
            }
        }
        if (clicked >= 0)
        {
            if (bar->open_menu == clicked)
            {
                menubar_close(bar);
            }
            else
            {
                bar->open_menu   = clicked;
                bar->hover_entry = -1;
            }
        }
        else
        {
            menubar_close(bar);
        }
        return 1;
    }

    if (bar->open_menu < 0)
    {
        return 0;
    }

    menu_t *m = &bar->menus[bar->open_menu];

    /* check if click is within dropdown area */
    u32 dd_w = 0;
    u32 dd_h = 0;
    for (u8 i = 0; i < m->entry_count; i++)
    {
        u32 ew = strlen(m->entries[i].label) + strlen(m->entries[i].shortcut) + 4;
        if (ew > dd_w)
        {
            dd_w = ew;
        }
        dd_h++;
        if (m->entries[i].separator)
        {
            dd_h++;
        }
    }
    if (dd_w < 12)
    {
        dd_w = 12;
    }

    if (row >= 1 && row <= dd_h
        && col >= m->x_offset && col < m->x_offset + dd_w)
    {
        u32 dr = 1;
        for (u8 i = 0; i < m->entry_count; i++)
        {
            if (dr == row)
            {
                if (m->entries[i].enabled && m->entries[i].action)
                {
                    m->entries[i].action(m->entries[i].action_ctx);
                }
                menubar_close(bar);
                return 1;
            }
            dr++;
            if (m->entries[i].separator)
            {
                dr++;
            }
        }
        menubar_close(bar);
        return 1;
    }

    /* click outside dropdown */
    menubar_close(bar);
    return 0;
}

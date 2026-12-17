/*************************************************************************************//*
/
/ JON-STR 2026
/  - Shared FPFS file browser modal
/
*//*************************************************************************************/

#include "ui/ui_file_browser.h"
#include "ui/ui.h"
#include "ui/ui_popup.h"
#include "video/win_api.h"
#include "video/wm.h"
#include "task/task.h"
#include "arch/pit.h"
#include "fs/fpfs.h"
#include "stdlib/stdio.h"
#include "stdlib/string.h"
#include "stdlib/stdlib.h"
#include "drivers/keyboard.h"

#define FILE_BROWSER_MAX_ITEMS   128
#define FILE_BROWSER_LABEL_MAX    96
#define FILE_BROWSER_STATUS_MAX  128
#define FILE_BROWSER_LIST_ROWS    15
#define FILE_BROWSER_MARGIN       (3 * UI_PAD)
#define FILE_BROWSER_GAP          (2 * UI_PAD)
#define FILE_BROWSER_BUTTON_H     (UI_GLYPH_H + 2 * UI_PAD + 2 * UI_BORDER_WIDTH)
#define FILE_BROWSER_BUTTON_HPAD  (UI_GLYPH_W)
#define FILE_BROWSER_DBLCLICK_US 350000ULL
#define FILE_BROWSER_MODAL_W_MIN  (60 * UI_GLYPH_W + 2 * FILE_BROWSER_MARGIN)
#define FILE_BROWSER_CLIENT_H_OPEN(rows) (FILE_BROWSER_MARGIN + UI_GLYPH_H + FILE_BROWSER_GAP + \
                                          ((rows) * UI_ROW_H + 2 * UI_BORDER_WIDTH) + \
                                          3 * FILE_BROWSER_GAP + UI_GLYPH_H + \
                                          2 * FILE_BROWSER_BUTTON_H + \
                                          FILE_BROWSER_MARGIN)
#define FILE_BROWSER_CLIENT_H_SAVE(rows) (FILE_BROWSER_CLIENT_H_OPEN(rows) + 2 * FILE_BROWSER_GAP + \
                                          UI_GLYPH_H + FILE_BROWSER_BUTTON_H)

typedef struct {
    char    name[FPFS_NAME_LEN + 1];
    uint8_t is_dir;
    uint8_t is_parent;
} file_browser_entry_t;

typedef struct {
    file_browser_config_t cfg;
    window_t             *modal;
    ui_panel_t            panel;
    ui_widget_t           path_label;
    ui_widget_t           listbox;
    ui_widget_t           folder_label;
    ui_widget_t           folder_input;
    ui_widget_t           folder_button;
    ui_widget_t           name_label;
    ui_widget_t           name_input;
    ui_widget_t           status_label;
    ui_widget_t           up_button;
    ui_widget_t           ok_button;
    ui_widget_t           cancel_button;
    ui_popup_menu_t       popup;
    file_browser_entry_t  entries[FILE_BROWSER_MAX_ITEMS];
    char                  labels[FILE_BROWSER_MAX_ITEMS][FILE_BROWSER_LABEL_MAX];
    const char           *label_ptrs[FILE_BROWSER_MAX_ITEMS];
    char                  current_path[FILE_BROWSER_PATH_MAX];
    char                  selected_path[FILE_BROWSER_PATH_MAX];
    char                  status[FILE_BROWSER_STATUS_MAX];
    uint16_t              entry_count;
    uint8_t               done;
    uint8_t               accepted;
    uint8_t               popup_action_fired;
    int16_t               last_click_idx;
    uint64_t              last_click_us;
} file_browser_state_t;

typedef struct {
    file_browser_state_t *browser;
    const char           *path;
    uint8_t               is_dir;
    file_browser_action_t action;
} file_browser_popup_action_t;

static uint32_t _dir_secs(const fpfs_dirent_t *dir)
{
    uint32_t secs = dir->size / FPFS_SECTOR_SIZE;

    return secs ? secs : FPFS_ROOT_DIR_SECS;
}

static int _path_is_root(const char *path)
{
    return !path[0] || (path[0] == '/' && path[1] == '\0');
}

static void _set_status(file_browser_state_t *browser, const char *text)
{
    strncpy(browser->status, text ? text : "", FILE_BROWSER_STATUS_MAX - 1);
    browser->status[FILE_BROWSER_STATUS_MAX - 1] = '\0';
    strncpy(browser->status_label.label.text, browser->status,
            sizeof(browser->status_label.label.text) - 1);
    browser->status_label.label.text[sizeof(browser->status_label.label.text) - 1] = '\0';
}

static void _set_path_label(file_browser_state_t *browser)
{
    const char *path = browser->current_path[0] ? browser->current_path : ".";

    snprintf(browser->path_label.label.text,
             sizeof(browser->path_label.label.text),
             "Path: %s", path);
}

static void _build_child_path(const char *base, const char *name,
                              char *out, uint32_t out_cap)
{
    if (!name || !name[0])
    {
        out[0] = '\0';
        return;
    }

    if (!base || !base[0])
    {
        snprintf(out, out_cap, "/%s", name);
        return;
    }

    if (strcmp(base, "/") == 0)
    {
        snprintf(out, out_cap, "/%s", name);
        return;
    }

    snprintf(out, out_cap, "%s/%s", base, name);
}

static void _path_parent(const char *path, char *out, uint32_t out_cap)
{
    const char *slash = (0);
    uint32_t len;

    if (!path || !path[0])
    {
        out[0] = '\0';
        return;
    }

    if (strcmp(path, "/") == 0)
    {
        out[0] = '/';
        out[1] = '\0';
        return;
    }

    for (const char *p = path; *p; p++)
    {
        if (*p == '/')
        {
            slash = p;
        }
    }
    if (!slash)
    {
        out[0] = '\0';
        return;
    }

    len = (uint32_t)(slash - path);
    if (len == 0)
    {
        out[0] = '/';
        out[1] = '\0';
        return;
    }

    if (len >= out_cap)
    {
        len = out_cap - 1;
    }

    memcpy(out, path, len);
    out[len] = '\0';
}

static int _resolve_current_dir(file_browser_state_t *browser,
                                uint32_t *dir_lba, uint32_t *dir_secs)
{
    task_t *task = task_current();
    fpfs_dirent_t ent;

    if (!browser->current_path[0])
    {
        *dir_lba = task->cwd_lba;
        *dir_secs = task->cwd_secs;
        return 0;
    }

    if (strcmp(browser->current_path, "/") == 0)
    {
        const fpfs_super_t *sb = fpfs_get_super();

        *dir_lba = sb ? sb->root_dir_lba : FPFS_ROOT_DIR_LBA;
        *dir_secs = sb ? sb->root_dir_secs : FPFS_ROOT_DIR_SECS;
        return 0;
    }

    if (fpfs_resolve_path(browser->current_path, task->cwd_lba, task->cwd_secs, &ent) < 0)
    {
        return -1;
    }

    if (!(ent.flags & FPFS_FLAG_DIR))
    {
        return -1;
    }

    *dir_lba = ent.start_lba;
    *dir_secs = _dir_secs(&ent);
    return 0;
}

static void _sync_name_from_selection(file_browser_state_t *browser)
{
    int16_t idx = ui_listbox_get_selected(&browser->listbox);

    if (browser->cfg.mode != FILE_BROWSER_MODE_SAVE || idx < 0 || idx >= browser->entry_count)
    {
        return;
    }

    if (browser->entries[idx].is_parent || browser->entries[idx].is_dir)
    {
        return;
    }

    ui_textinput_set_text(&browser->name_input, browser->entries[idx].name);
}

static void _sort_entries(file_browser_entry_t *entries, uint16_t count)
{
    for (uint16_t i = 0; i < count; i++)
    {
        for (uint16_t j = i + 1; j < count; j++)
        {
            int swap = 0;

            if (entries[i].is_dir != entries[j].is_dir)
            {
                swap = entries[j].is_dir > entries[i].is_dir;
            }
            else if (strcmp(entries[i].name, entries[j].name) > 0)
            {
                swap = 1;
            }

            if (swap)
            {
                file_browser_entry_t tmp = entries[i];
                entries[i] = entries[j];
                entries[j] = tmp;
            }
        }
    }
}

static void _reload_entries(file_browser_state_t *browser)
{
    fpfs_dirent_t dirents[FILE_BROWSER_MAX_ITEMS];
    uint32_t dir_lba;
    uint32_t dir_secs;
    int count;
    uint16_t out = 0;
    uint16_t sort_start;

    browser->entry_count = 0;
    browser->last_click_idx = -1;
    memset(browser->entries, 0, sizeof(browser->entries));
    ui_popup_close(&browser->popup);

    if (_resolve_current_dir(browser, &dir_lba, &dir_secs) < 0)
    {
        _set_status(browser, "Directory not found");
        ui_listbox_set_items(&browser->listbox, browser->label_ptrs, 0);
        return;
    }

    count = fpfs_readdir(dir_lba, dir_secs, dirents, FILE_BROWSER_MAX_ITEMS);
    if (count < 0)
    {
        _set_status(browser, "Unable to read directory");
        ui_listbox_set_items(&browser->listbox, browser->label_ptrs, 0);
        return;
    }

    if (!_path_is_root(browser->current_path))
    {
        strncpy(browser->entries[out].name, "..", sizeof(browser->entries[out].name) - 1);
        browser->entries[out].is_dir = 1;
        browser->entries[out].is_parent = 1;
        out++;
    }

    for (int i = 0; i < count && out < FILE_BROWSER_MAX_ITEMS; i++)
    {
        if (!(dirents[i].flags & FPFS_FLAG_VALID) || (dirents[i].flags & FPFS_FLAG_DELETED))
        {
            continue;
        }

        strncpy(browser->entries[out].name, dirents[i].name,
                sizeof(browser->entries[out].name) - 1);
        browser->entries[out].name[sizeof(browser->entries[out].name) - 1] = '\0';
        browser->entries[out].is_dir = (dirents[i].flags & FPFS_FLAG_DIR) ? 1 : 0;
        out++;
    }

    sort_start = _path_is_root(browser->current_path) ? 0 : 1;
    if (out > sort_start + 1)
    {
        _sort_entries(&browser->entries[sort_start], (uint16_t)(out - sort_start));
    }

    browser->entry_count = out;
    for (uint16_t i = 0; i < out; i++)
    {
        if (browser->entries[i].is_parent)
        {
            snprintf(browser->labels[i], sizeof(browser->labels[i]), "[..]");
        }
        else if (browser->entries[i].is_dir)
        {
            snprintf(browser->labels[i], sizeof(browser->labels[i]), "[D] %s",
                     browser->entries[i].name);
        }
        else
        {
            snprintf(browser->labels[i], sizeof(browser->labels[i]), "    %s",
                     browser->entries[i].name);
        }
        browser->label_ptrs[i] = browser->labels[i];
    }

    ui_listbox_set_items(&browser->listbox, browser->label_ptrs, out);
    if (out > 0)
    {
        browser->listbox.listbox.selected = 0;
    }
    _set_path_label(browser);
    _set_status(browser, "");
    /* NOTE: do not auto-fill the filename here -- on a fresh Save As this
       pre-filled the first file in the directory (and let Enter overwrite
       it). The name only follows the selection once the user picks a row. */
}

static uint16_t _btn_w(const char *text)
{
    return (uint16_t)(strlen(text) * UI_GLYPH_W + 2 * FILE_BROWSER_BUTTON_HPAD + 2 * UI_BORDER_WIDTH);
}

static void _layout_browser(file_browser_state_t *browser)
{
    int16_t margin = FILE_BROWSER_MARGIN;
    int16_t gap = FILE_BROWSER_GAP;
    int16_t buttons_y;
    int16_t right_x;
    int16_t listbox_y;
    int16_t form_bottom;
    uint16_t canvas_w = browser->modal->canvas->w;
    uint16_t canvas_h = browser->modal->canvas->h;

    buttons_y = (int16_t)canvas_h - margin - FILE_BROWSER_BUTTON_H;
    right_x = (int16_t)canvas_w - margin;
    listbox_y = margin + UI_GLYPH_H + gap;

    browser->path_label.x = margin;
    browser->path_label.y = margin;

    browser->up_button.x = margin;
    browser->up_button.y = buttons_y;
    browser->up_button.w = _btn_w(browser->up_button.button.text);
    browser->up_button.h = FILE_BROWSER_BUTTON_H;

    browser->cancel_button.w = _btn_w(browser->cancel_button.button.text);
    browser->cancel_button.h = FILE_BROWSER_BUTTON_H;
    browser->cancel_button.x = right_x - (int16_t)browser->cancel_button.w;
    browser->cancel_button.y = buttons_y;

    browser->ok_button.w = _btn_w(browser->ok_button.button.text);
    browser->ok_button.h = FILE_BROWSER_BUTTON_H;
    browser->ok_button.x = browser->cancel_button.x - gap - (int16_t)browser->ok_button.w;
    browser->ok_button.y = buttons_y;

    browser->status_label.x = browser->up_button.x + (int16_t)browser->up_button.w + gap;
    browser->status_label.y = buttons_y + (FILE_BROWSER_BUTTON_H - UI_GLYPH_H) / 2;

    browser->listbox.x = margin;
    browser->listbox.y = listbox_y;
    browser->listbox.w = canvas_w - margin * 2;

    form_bottom = buttons_y - gap;
    if (browser->cfg.mode == FILE_BROWSER_MODE_SAVE)
    {
        int16_t input_y = form_bottom - (int16_t)browser->name_input.h;
        int16_t label_y = input_y - gap - UI_GLYPH_H;

        browser->name_label.x = margin;
        browser->name_label.y = label_y;
        browser->name_input.x = margin;
        browser->name_input.y = input_y;
        browser->name_input.w = canvas_w - margin * 2;
        form_bottom = label_y - gap;
    }

    browser->folder_input.y = form_bottom - (int16_t)browser->folder_input.h;
    browser->folder_label.x = margin;
    browser->folder_label.y = browser->folder_input.y - gap - UI_GLYPH_H;
    browser->folder_input.x = margin;
    browser->folder_button.w = _btn_w(browser->folder_button.button.text);
    browser->folder_button.h = FILE_BROWSER_BUTTON_H;
    browser->folder_button.x = (int16_t)canvas_w - margin - (int16_t)browser->folder_button.w;
    browser->folder_button.y = browser->folder_input.y;
    browser->folder_input.w = browser->folder_button.x - gap - margin;
    browser->listbox.h = (uint16_t)(browser->folder_label.y - gap - listbox_y);

    browser->listbox.listbox.visible_rows = (browser->listbox.h - 2 * UI_BORDER_WIDTH) / UI_ROW_H;
}

static void _enter_selected(file_browser_state_t *browser)
{
    int16_t idx = ui_listbox_get_selected(&browser->listbox);
    char next_path[FILE_BROWSER_PATH_MAX];

    if (idx < 0 || idx >= browser->entry_count)
    {
        return;
    }

    if (browser->entries[idx].is_parent)
    {
        _path_parent(browser->current_path, next_path, sizeof(next_path));
        strncpy(browser->current_path, next_path, sizeof(browser->current_path) - 1);
        browser->current_path[sizeof(browser->current_path) - 1] = '\0';
        _reload_entries(browser);
        return;
    }

    if (!browser->entries[idx].is_dir)
    {
        return;
    }

    _build_child_path(browser->current_path, browser->entries[idx].name,
                      next_path, sizeof(next_path));
    strncpy(browser->current_path, next_path, sizeof(browser->current_path) - 1);
    browser->current_path[sizeof(browser->current_path) - 1] = '\0';
    _reload_entries(browser);
}

static void _finish_accept(file_browser_state_t *browser, const char *path)
{
    browser->accepted = 1;
    browser->done = 1;
    strncpy(browser->selected_path, path, sizeof(browser->selected_path) - 1);
    browser->selected_path[sizeof(browser->selected_path) - 1] = '\0';
    if (browser->modal)
    {
        win_modal_result(browser->modal, 1);
    }
}

static void _accept_current(file_browser_state_t *browser)
{
    int16_t idx = ui_listbox_get_selected(&browser->listbox);
    char path[FILE_BROWSER_PATH_MAX];
    const char *name;

    if (browser->cfg.mode == FILE_BROWSER_MODE_SAVE)
    {
        name = ui_textinput_get_text(&browser->name_input);
        if (!name || !name[0])
        {
            _set_status(browser, "Enter a filename");
            return;
        }

        _build_child_path(browser->current_path, name, path, sizeof(path));
        _finish_accept(browser, path);
        return;
    }

    if (idx < 0 || idx >= browser->entry_count)
    {
        _set_status(browser, "Select a file or directory");
        return;
    }

    if (browser->entries[idx].is_parent || browser->entries[idx].is_dir)
    {
        _enter_selected(browser);
        return;
    }

    _build_child_path(browser->current_path, browser->entries[idx].name,
                      path, sizeof(path));
    _finish_accept(browser, path);
}

static void _on_up(ui_widget_t *w, void *ctx)
{
    file_browser_state_t *browser = (file_browser_state_t *)ctx;
    char parent[FILE_BROWSER_PATH_MAX];

    (void)w;

    _path_parent(browser->current_path, parent, sizeof(parent));
    strncpy(browser->current_path, parent, sizeof(browser->current_path) - 1);
    browser->current_path[sizeof(browser->current_path) - 1] = '\0';
    _reload_entries(browser);
}

static void _on_ok(ui_widget_t *w, void *ctx)
{
    file_browser_state_t *browser = (file_browser_state_t *)ctx;

    (void)w;
    _accept_current(browser);
}

static void _on_cancel(ui_widget_t *w, void *ctx)
{
    file_browser_state_t *browser = (file_browser_state_t *)ctx;

    (void)w;
    browser->done = 1;
    if (browser->modal)
    {
        win_modal_result(browser->modal, 0);
    }
}

static void _on_create_folder(ui_widget_t *w, void *ctx)
{
    file_browser_state_t *browser = (file_browser_state_t *)ctx;
    const char *name = ui_textinput_get_text(&browser->folder_input);
    uint32_t dir_lba;
    uint32_t dir_secs;

    (void)w;

    if (!name || !name[0])
    {
        _set_status(browser, "Enter a folder name");
        return;
    }
    if (_resolve_current_dir(browser, &dir_lba, &dir_secs) < 0)
    {
        _set_status(browser, "Directory not found");
        return;
    }
    if (fpfs_mkdir(dir_lba, dir_secs, name) < 0)
    {
        _set_status(browser, "Exists or read-only");
        return;
    }

    ui_textinput_set_text(&browser->folder_input, "");
    _reload_entries(browser);
    _set_status(browser, "Folder created");
}

static void _on_select(ui_widget_t *w, void *ctx)
{
    file_browser_state_t *browser = (file_browser_state_t *)ctx;

    (void)w;
    _sync_name_from_selection(browser);
}

static void _popup_invoke(void *ctx)
{
    file_browser_popup_action_t *popup_action = (file_browser_popup_action_t *)ctx;

    ui_popup_close(&popup_action->browser->popup);
    popup_action->browser->popup_action_fired = 1;
    popup_action->browser->done = 1;
    if (popup_action->browser->modal)
    {
        win_modal_result(popup_action->browser->modal, 0);
    }

    if (popup_action->action.action)
    {
        popup_action->action.action(popup_action->path,
                                    popup_action->is_dir,
                                    popup_action->action.ctx);
    }
}

static void _open_context_menu(file_browser_state_t *browser, int16_t x, int16_t y)
{
    static file_browser_popup_action_t popup_actions[FILE_BROWSER_MAX_CONTEXT_ACTIONS];
    int16_t idx = ui_listbox_get_selected(&browser->listbox);
    uint16_t popup_count = 0;

    if (idx < 0 || idx >= browser->entry_count)
    {
        return;
    }
    if (browser->entries[idx].is_parent)
    {
        return;
    }

    _build_child_path(browser->current_path, browser->entries[idx].name,
                      browser->selected_path, sizeof(browser->selected_path));

    browser->popup_action_fired = 0;
    ui_popup_clear(&browser->popup);
    for (uint16_t i = 0; i < browser->cfg.context_action_count
         && i < FILE_BROWSER_MAX_CONTEXT_ACTIONS; i++)
    {
        const file_browser_action_t *action = &browser->cfg.context_actions[i];
        uint8_t enabled = browser->entries[idx].is_dir ? action->allow_dirs : action->allow_files;

        if (!enabled)
        {
            continue;
        }

        popup_actions[popup_count].browser = browser;
        popup_actions[popup_count].path = browser->selected_path;
        popup_actions[popup_count].is_dir = browser->entries[idx].is_dir;
        popup_actions[popup_count].action = *action;
        ui_popup_add_entry(&browser->popup, action->label,
                           _popup_invoke, &popup_actions[popup_count], 1);
        popup_count++;
    }

    if (popup_count == 0)
    {
        return;
    }

    ui_popup_open(&browser->popup, browser->modal->canvas, x, y);
}

static int _listbox_hit(file_browser_state_t *browser, int16_t x, int16_t y)
{
    return x >= browser->listbox.x && x < browser->listbox.x + browser->listbox.w
        && y >= browser->listbox.y && y < browser->listbox.y + browser->listbox.h;
}

static int16_t _listbox_index_at(file_browser_state_t *browser, int16_t x, int16_t y)
{
    int16_t rel;
    uint16_t row;
    uint16_t idx;

    if (!_listbox_hit(browser, x, y))
    {
        return -1;
    }

    rel = y - browser->listbox.y - 1;
    if (rel < 0)
    {
        return -1;
    }

    row = (uint16_t)rel / UI_ROW_H;
    if (browser->listbox.listbox.visible_rows > 0
        && row >= browser->listbox.listbox.visible_rows)
    {
        return -1;
    }
    idx = browser->listbox.listbox.scroll + row;
    if (idx >= browser->listbox.listbox.count)
    {
        return -1;
    }

    return (int16_t)idx;
}

static void _browser_redraw(file_browser_state_t *browser)
{
    ui_panel_draw(&browser->panel);
    ui_popup_render(&browser->popup, browser->modal->canvas);
    canvas_present(browser->modal->canvas);
}

int ui_file_browser_modal(const file_browser_config_t *cfg,
                          file_browser_result_t *result)
{
    file_browser_state_t browser;
    task_t *self = task_current();

    memset(&browser, 0, sizeof(browser));
    memset(result, 0, sizeof(*result));
    if (cfg)
    {
        browser.cfg = *cfg;
    }

    if (browser.cfg.initial_path)
    {
        strncpy(browser.current_path, browser.cfg.initial_path,
                sizeof(browser.current_path) - 1);
        browser.current_path[sizeof(browser.current_path) - 1] = '\0';
    }

    const char *ok_text = (browser.cfg.mode == FILE_BROWSER_MODE_SAVE) ? "Save" : "Open";
    uint16_t btns_min = 2 * FILE_BROWSER_MARGIN + _btn_w("Up") + FILE_BROWSER_GAP
                      + _btn_w(ok_text) + FILE_BROWSER_GAP + _btn_w("Cancel");
    uint16_t modal_w = btns_min > FILE_BROWSER_MODAL_W_MIN
                     ? btns_min : FILE_BROWSER_MODAL_W_MIN;
    uint16_t max_w = (wm_get_width() > 40) ? (uint16_t)(wm_get_width() - 40) : modal_w;
    if (modal_w > max_w)
    {
        modal_w = max_w;
    }

    uint16_t list_rows = FILE_BROWSER_LIST_ROWS;
    uint16_t max_client_h = (wm_get_height() > TITLE_BAR_H + 40)
                          ? (uint16_t)(wm_get_height() - TITLE_BAR_H - 40)
                          : 320;
    uint16_t client_h = (browser.cfg.mode == FILE_BROWSER_MODE_SAVE)
                      ? (uint16_t)FILE_BROWSER_CLIENT_H_SAVE(list_rows)
                      : (uint16_t)FILE_BROWSER_CLIENT_H_OPEN(list_rows);
    while (client_h > max_client_h && list_rows > 5)
    {
        list_rows--;
        client_h = (browser.cfg.mode == FILE_BROWSER_MODE_SAVE)
                 ? (uint16_t)FILE_BROWSER_CLIENT_H_SAVE(list_rows)
                 : (uint16_t)FILE_BROWSER_CLIENT_H_OPEN(list_rows);
    }

    browser.modal = win_create_modal(modal_w, client_h,
                                     browser.cfg.title ? browser.cfg.title : "File Browser");
    if (!browser.modal || !browser.modal->canvas)
    {
        if (browser.modal)
        {
            win_modal_result(browser.modal, 0);
        }
        return 0;
    }

    ui_panel_init(&browser.panel, browser.modal->canvas, 0xFF2D2D2D);
    ui_popup_init(&browser.popup);
    browser.last_click_idx = -1;

    uint16_t margin = FILE_BROWSER_MARGIN;
    uint16_t gap = FILE_BROWSER_GAP;
    uint16_t content_w = browser.modal->canvas->w - 2 * margin;
    int16_t cur_y = (int16_t)margin;

    ui_label_init(&browser.path_label, (int16_t)margin, cur_y, "Path:", 0xFFCCCCCC);
    ui_panel_add(&browser.panel, &browser.path_label);
    cur_y += UI_GLYPH_H + (int16_t)gap;

    uint16_t list_h = (uint16_t)(list_rows * UI_ROW_H + 2 * UI_BORDER_WIDTH);
    ui_listbox_init(&browser.listbox, (int16_t)margin, cur_y, content_w, list_h);
    browser.listbox.listbox.on_select = _on_select;
    browser.listbox.listbox.ctx = &browser;
    ui_panel_add(&browser.panel, &browser.listbox);
    cur_y += (int16_t)list_h + (int16_t)gap;

    ui_label_init(&browser.folder_label, (int16_t)margin, cur_y,
                  "New folder:", 0xFFCCCCCC);
    ui_panel_add(&browser.panel, &browser.folder_label);
    cur_y += UI_GLYPH_H + (int16_t)gap;

    uint16_t create_w = _btn_w("Create");
    ui_textinput_init(&browser.folder_input, (int16_t)margin, cur_y,
                      content_w - create_w - gap, FPFS_NAME_LEN);
    ui_panel_add(&browser.panel, &browser.folder_input);

    ui_button_init(&browser.folder_button,
                   (int16_t)(margin + content_w - create_w), cur_y,
                   create_w, FILE_BROWSER_BUTTON_H, "Create",
                   _on_create_folder, &browser);
    ui_panel_add(&browser.panel, &browser.folder_button);
    cur_y += FILE_BROWSER_BUTTON_H + (int16_t)gap;

    if (browser.cfg.mode == FILE_BROWSER_MODE_SAVE)
    {
        ui_label_init(&browser.name_label, (int16_t)margin, cur_y, "Filename:", 0xFFCCCCCC);
        ui_panel_add(&browser.panel, &browser.name_label);
        cur_y += UI_GLYPH_H + (int16_t)gap;

        ui_textinput_init(&browser.name_input, (int16_t)margin, cur_y, content_w, FILE_BROWSER_NAME_MAX - 1);
        if (browser.cfg.name_hint && browser.cfg.name_hint[0])
        {
            ui_textinput_set_text(&browser.name_input, browser.cfg.name_hint);
        }
        ui_panel_add(&browser.panel, &browser.name_input);
        cur_y += FILE_BROWSER_BUTTON_H + (int16_t)gap;
    }

    ui_label_init(&browser.status_label, (int16_t)margin, cur_y, "", 0xFFBBBBBB);
    ui_panel_add(&browser.panel, &browser.status_label);

    ui_button_init(&browser.up_button,
                   (int16_t)margin,
                   cur_y,
                   _btn_w("Up"),
                   FILE_BROWSER_BUTTON_H,
                   "Up",
                   _on_up,
                   &browser);
    ui_panel_add(&browser.panel, &browser.up_button);

    uint16_t cancel_w = _btn_w("Cancel");
    uint16_t ok_w = _btn_w(browser.cfg.mode == FILE_BROWSER_MODE_SAVE ? "Save" : "Open");
    int16_t right_x = (int16_t)(browser.modal->canvas->w - margin);

    ui_button_init(&browser.cancel_button,
                   right_x - (int16_t)cancel_w,
                   cur_y,
                   cancel_w,
                   FILE_BROWSER_BUTTON_H,
                   "Cancel",
                   _on_cancel,
                   &browser);
    ui_panel_add(&browser.panel, &browser.cancel_button);

    ui_button_init(&browser.ok_button,
                   browser.cancel_button.x - (int16_t)gap - (int16_t)ok_w,
                   cur_y,
                   ok_w,
                   FILE_BROWSER_BUTTON_H,
                   browser.cfg.mode == FILE_BROWSER_MODE_SAVE ? "Save" : "Open",
                   _on_ok,
                   &browser);
    ui_panel_add(&browser.panel, &browser.ok_button);

    _layout_browser(&browser);
    if (browser.cfg.mode == FILE_BROWSER_MODE_SAVE)
    {
        /* typing should land in the filename box, not the file list */
        browser.listbox.focused = 0;
        browser.panel.focus = &browser.name_input;
        browser.name_input.focused = 1;
    }
    _reload_entries(&browser);
    _browser_redraw(&browser);

    while (!browser.done)
    {
        event_t ev;

        if (browser.modal->modal_done)
        {
            break;
        }

        ev = event_poll(&self->events);
        if (ev.type == EV_NONE)
        {
            task_sleep();
            continue;
        }

        if (ui_popup_handle_event(&browser.popup, browser.modal->canvas, &ev))
        {
            if (browser.popup_action_fired || browser.done)
            {
                continue;
            }
            _browser_redraw(&browser);
            continue;
        }

        if (ev.type == EV_KEY_PRESS)
        {
            if (ev.key.scancode == SC_ESCAPE)
            {
                browser.done = 1;
                win_modal_result(browser.modal, 0);
                continue;
            }

            if (ev.key.scancode == SC_ENTER
                && browser.panel.focus == &browser.folder_input)
            {
                _on_create_folder(&browser.folder_button, &browser);
                _browser_redraw(&browser);
                continue;
            }

            if (ev.key.scancode == SC_ENTER
                && (browser.panel.focus == &browser.listbox
                    || (browser.cfg.mode == FILE_BROWSER_MODE_SAVE
                        && browser.panel.focus == &browser.name_input)))
            {
                _accept_current(&browser);
                _browser_redraw(&browser);
                continue;
            }
        }

        if (ev.type == EV_MOUSE_BUTTON && ev.mouse_button.pressed)
        {
            int16_t cx = (int16_t)(ev.mouse_button.x - browser.modal->canvas->x);
            int16_t cy = (int16_t)(ev.mouse_button.y - browser.modal->canvas->y);
            int16_t clicked_idx = _listbox_index_at(&browser, cx, cy);

            if (ev.mouse_button.button == 1 && _listbox_hit(&browser, cx, cy))
            {
                ui_panel_handle_event(&browser.panel, &ev);
                _sync_name_from_selection(&browser);
                browser.last_click_idx = -1;
                _open_context_menu(&browser, cx, cy);
                _browser_redraw(&browser);
                continue;
            }

            if (ev.mouse_button.button == 0 && clicked_idx >= 0)
            {
                uint64_t now = pit_timestamp_us();

                if (ui_panel_handle_event(&browser.panel, &ev))
                {
                    _sync_name_from_selection(&browser);
                }

                if (clicked_idx == browser.last_click_idx
                    && (now - browser.last_click_us) <= FILE_BROWSER_DBLCLICK_US)
                {
                    if (browser.entries[clicked_idx].is_dir || browser.entries[clicked_idx].is_parent)
                    {
                        _enter_selected(&browser);
                    }
                    browser.last_click_idx = -1;
                }
                else
                {
                    browser.last_click_idx = clicked_idx;
                    browser.last_click_us = now;
                }

                _browser_redraw(&browser);
                continue;
            }
        }

        if (ui_panel_handle_event(&browser.panel, &ev))
        {
            _browser_redraw(&browser);
            continue;
        }
    }

    if (browser.accepted)
    {
        result->accepted = 1;
        strncpy(result->path, browser.selected_path, sizeof(result->path) - 1);
        result->path[sizeof(result->path) - 1] = '\0';
    }

    return result->accepted ? 1 : 0;
}

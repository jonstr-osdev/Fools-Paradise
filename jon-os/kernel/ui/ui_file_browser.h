/*************************************************************************************//*
/
/ JON-STR 2026
/  - Shared FPFS file browser modal
/
*//*************************************************************************************/

#ifndef UI_FILE_BROWSER_H
#define UI_FILE_BROWSER_H

#include <stdint.h>

#define FILE_BROWSER_PATH_MAX            256
#define FILE_BROWSER_NAME_MAX             64
#define FILE_BROWSER_MAX_CONTEXT_ACTIONS   8

typedef enum {
    FILE_BROWSER_MODE_OPEN = 0,
    FILE_BROWSER_MODE_SAVE = 1,
} file_browser_mode_t;

typedef void (*file_browser_action_fn)(const char *path, uint8_t is_dir, void *ctx);

typedef struct {
    const char             *label;
    file_browser_action_fn  action;
    void                   *ctx;
    uint8_t                 allow_files;
    uint8_t                 allow_dirs;
} file_browser_action_t;

typedef struct {
    const char                 *title;
    const char                 *initial_path;
    const char                 *name_hint;
    file_browser_mode_t         mode;
    const file_browser_action_t *context_actions;
    uint16_t                    context_action_count;
} file_browser_config_t;

typedef struct {
    uint8_t accepted;
    char    path[FILE_BROWSER_PATH_MAX];
} file_browser_result_t;

int ui_file_browser_modal(const file_browser_config_t *cfg,
                          file_browser_result_t *result);

#endif /* UI_FILE_BROWSER_H */
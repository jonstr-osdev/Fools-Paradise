/*************************************************************************************//*
/
/ JON-STR 03-08-2026
/  - Interactive shell
/  - Command input, history, inline cursor editing
/  - Ported from bootable-barebones shell.c -- VGA text mode stripped,
/    uses framebuffer console (console.h) instead
/  - Fixed: history up-arrow bug (unsigned underflow comparison)
/
*//*************************************************************************************/

#include "shell/shell.h"
#include "drivers/keyboard.h"
#include "event/event.h"
#include "task/task.h"
#include "video/console.h"
#include "shell/commands.h"
#include "stdlib/string.h"
#include "stdlib/stdlib.h"
#include "video/color.h"

#define SCROLL_LINES    3           /* lines per mouse wheel tick */

static char     shell_command[CMD_MAX_LEN];
static size_t   shell_command_index = 0;
static int      prompt_suppressed = 0;
static int      needs_prompt_refresh = 0;

/* ---- command history ring ---- */

#define CMD_CACHE_MAX 5

static char     cmd_cache[CMD_CACHE_MAX][CMD_MAX_LEN];
static size_t   cmd_cache_count =  0;        /* -- how many stored so far */
static size_t   cmd_cache_write =  0;        /* -- next write slot        */
static int32_t  history_index   = -1;        /* -- -1 = not browsing      */


/* ---- helpers ---- */

static void shell_prompt(void)
{
    con_puts_color(SHELL_PROMPT, THEME_PROMPT);
    con_set_fg(THEME_INPUT);
}

static void shell_redraw_line(void)
{
    size_t prompt_len = strlen(SHELL_PROMPT);

    /* set cursor to start-of-prompt */
    con_set_cursor(0, con_get_cy());

    /* clear entire row */
    con_clear_row_from(0);

    /* reprint prompt + command buffer */
    con_set_cursor(0, con_get_cy());
    shell_prompt();
    con_set_fg(THEME_INPUT);
    con_redraw_row_from(prompt_len, shell_command, strlen(shell_command));

    /* position cursor at edit point */
    con_set_cursor(prompt_len + shell_command_index, con_get_cy());
}

/* called after task output has been written to restore the shell line */
void shell_refresh_prompt(void)
{
    if (!needs_prompt_refresh)
    {
        return;
    }
    needs_prompt_refresh = 0;

    con_putchar('\n');
    shell_prompt();
    con_set_fg(THEME_INPUT);

    if (shell_command_index > 0)
    {
        con_puts(shell_command);
    }
}

void shell_suppress_prompt(void)
{
    prompt_suppressed = 1;
    needs_prompt_refresh = 1;
}

static void shell_store_history(void)
{
    if (shell_command[0] == '\0')
    {
        return;                                 /* -- don't store empty */
    }

    memcpy(cmd_cache[cmd_cache_write], shell_command, CMD_MAX_LEN);
    cmd_cache_write = (cmd_cache_write + 1) % CMD_CACHE_MAX;
    if (cmd_cache_count < CMD_CACHE_MAX)
    {
        cmd_cache_count++;
    }
}


/* ---- public API ---- */

void shell_init(void)
{
    memset(shell_command, 0, CMD_MAX_LEN);
    shell_command_index = 0;
    shell_prompt();
}

void shell_handle_input(void)
{
    event_t ev = event_poll(&task_current()->events);
    while (ev.type != EV_NONE)
    {
        /* only handle key-press events for shell input */
        if (ev.type == EV_MOUSE_SCROLL)
        {
            int8_t delta = ev.mouse_scroll.delta;
            if (delta > 0)
            {
                con_scroll_fwd(SCROLL_LINES);
            }
            else if (delta < 0)
            {
                con_scroll_back(SCROLL_LINES);
            }

            ev = event_poll(&task_current()->events);
            continue;
        }

        if (ev.type != EV_KEY_PRESS)
        {
            ev = event_poll(&task_current()->events);
            continue;
        }

        uint8_t scancode = ev.key.scancode;
        char    ascii    = ev.key.ascii;

        switch (scancode)
        {

        case SC_ENTER:
            con_putchar('\n');

            shell_store_history();
            cmd_execute(shell_command);

            memset(shell_command, 0, CMD_MAX_LEN);
            shell_command_index = 0;
            history_index = -1;

            if (!prompt_suppressed)
            {
                shell_prompt();
            }
            prompt_suppressed = 0;
            break;

        case SC_BACKSPACE:
            if (shell_command_index > 0) 
            {
                shell_command_index--;
                /* shift tail left by one */
                memmove(&shell_command[shell_command_index],
                        &shell_command[shell_command_index + 1],
                        strlen(shell_command) - shell_command_index);
                shell_redraw_line();
            }
            break;

        case SC_UP_ARROW:
            if (cmd_cache_count > 0) 
            {
                if (history_index == -1)
                {
                    history_index = (int)cmd_cache_write - 1;
                }
                else 
                {
                    history_index--;
                }

                if (history_index < 0)
                {
                    history_index = (int)cmd_cache_count - 1;
                }

                memset(shell_command, 0, CMD_MAX_LEN);
                strcpy(shell_command, cmd_cache[history_index]);
                shell_command_index = strlen(shell_command);
                shell_redraw_line();
            }
            break;

        case SC_DOWN_ARROW:
            if (cmd_cache_count > 0 && history_index != -1) 
            {
                history_index++;
                if (history_index >= (int)cmd_cache_count)
                {
                    history_index = 0;
                }

                memset(shell_command, 0, CMD_MAX_LEN);
                strcpy(shell_command, cmd_cache[history_index]);
                shell_command_index = strlen(shell_command);
                shell_redraw_line();
            }
            break;

        case SC_LEFT_ARROW:
            if (shell_command_index > 0) 
            {
                shell_command_index--;
                size_t prompt_len = strlen(SHELL_PROMPT);
                con_set_cursor(prompt_len + shell_command_index, con_get_cy());
            }
            break;

        case SC_RIGHT_ARROW:
            if (shell_command_index < strlen(shell_command)) 
            {
                shell_command_index++;
                size_t prompt_len = strlen(SHELL_PROMPT);
                con_set_cursor(prompt_len + shell_command_index, con_get_cy());
            }
            break;

        case SC_ESCAPE:
            break;

        case SC_HOME:
            if (shell_command_index > 0)
            {
                shell_command_index = 0;
                con_set_cursor(strlen(SHELL_PROMPT), con_get_cy());
            }
            break;

        case SC_END:
            {
                size_t len = strlen(shell_command);
                if (shell_command_index < len)
                {
                    shell_command_index = len;
                    con_set_cursor(strlen(SHELL_PROMPT) + len, con_get_cy());
                }
            }
            break;

        default:
            if (ascii != 0 && strlen(shell_command) < CMD_MAX_LEN - 1)
            {
                size_t len = strlen(shell_command);
                /* shift tail right to make room */
                for (size_t i = len + 1; i > shell_command_index; i--)
                {
                    shell_command[i] = shell_command[i - 1];
                }

                shell_command[shell_command_index] = ascii;
                shell_command_index++;
                shell_redraw_line();
            }
            break;
        }

        ev = event_poll(&task_current()->events);
    }
}

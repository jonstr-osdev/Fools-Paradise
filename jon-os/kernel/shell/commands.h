/*************************************************************************************//*
/
/ JON-STR 03-08-2026
/  - Shell command table & handlers
/  - Ported from bootable-barebones commands.c
/  - VGA-specific commands (vga, poke) removed
/
*//*************************************************************************************/

#ifndef COMMANDS_H
#define COMMANDS_H

#define CMD_MAX_LEN 256

typedef void (*cmd_handler_t)(const char *args);

typedef struct {
    const char    *name;
    cmd_handler_t  handler;
    const char    *help;
} cmd_t;

void cmd_execute(const char *input);

#endif /* COMMANDS_H */

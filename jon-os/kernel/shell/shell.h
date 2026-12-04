/*************************************************************************************//*
/
/ JON-STR 03-08-2026
/  - Interactive shell header
/
*//*************************************************************************************/

#ifndef SHELL_H
#define SHELL_H

#define SHELL_PROMPT "  ->:"

void shell_init(void);
void shell_handle_input(void);
void shell_refresh_prompt(void);
void shell_suppress_prompt(void);

#endif /* SHELL_H */

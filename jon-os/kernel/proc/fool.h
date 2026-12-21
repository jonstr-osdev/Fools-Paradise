/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - Fool -- the bootstrap process
/  - First task spawned by the kernel. Owns the shell, symbol table,
/    and is responsible for launching Paradise (the JIT/language env).
/  - Named after the Tarot fool -- the one who steps off the cliff.
/
*//*************************************************************************************/

#ifndef FOOL_H
#define FOOL_H

#include "lang/lang.h"

#define FOOL_MOSL_INTEROP_FUN    HTT_FUN
#define FOOL_MOSL_INTEROP_GLOBAL HTT_GLBL_VAR
#define FOOL_MOSL_INTEROP_DEFINE HTT_GLBL_VAR
#define MSG_FOOL_EXEC            300

void fool_entry(void);

void *fool_get_mosl_interop(const char *name, u64 type);

int fool_queue_repl_line(const char *line);
int fool_exec(const char *line);

#endif /* FOOL_H */

#ifndef EXPORT_H
#define EXPORT_H

#include <stdint.h>

/* ---- MOSL export record -- linker-collected in .mosl_exports section ---- */

typedef struct {
    const char *name;           /* symbol name visible to MOSL            */
    uint64_t    addr;           /* function / variable address            */
    const char *sig;            /* human-readable signature, or (0)       */
    uint8_t     type;           /* 0 = SYM_FUNC, 1 = SYM_VAR             */
} mosl_export_t;

/* export function under its C name, with MOSL signature */
#define MOSL_EXPORT_SIG(fn, sig_str) \
    static const mosl_export_t __mosl_export_##fn \
    __attribute__((used, section(".mosl_exports"))) = { \
        #fn, (uint64_t)(fn), sig_str, 0 \
    }

/* export function under its C name, no signature */
#define MOSL_EXPORT(fn) MOSL_EXPORT_SIG(fn, (0))

/* export function under a custom name (for shell wrappers etc.) */
#define MOSL_EXPORT_NAMED(export_name, fn, sig_str) \
    static const mosl_export_t __mosl_export_##fn \
    __attribute__((used, section(".mosl_exports"))) = { \
        export_name, (uint64_t)(fn), sig_str, 0 \
    }

/* linker-defined section boundaries (defined in linker.ld) */
extern const mosl_export_t __mosl_exports_start[];
extern const mosl_export_t __mosl_exports_end[];

#endif /* EXPORT_H */

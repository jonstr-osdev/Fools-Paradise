/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - Global symbol table -- TempleOS style
/  - Each task owns a sym_table_t. Child tables chain to parent via ->parent.
/  - Lookup walks: child → parent → grandparent → ... → NULL (not found).
/  - Hash table with separate chaining, FNV-1a 64-bit hash.
/
*//*************************************************************************************/

#ifndef SYM_H
#define SYM_H

#include <stdint.h>
#include <stdbool.h>

#define SYM_NAME_MAX       64
#define SYM_SIG_MAX        96          /* signature string max */
#define SYM_HASH_BUCKETS   64           /* must be power of 2 */

/* symbol types */
typedef enum {
    SYM_FUNC = 0,
    SYM_VAR,
    SYM_CONST
} sym_type_t;

/* single symbol entry (lives in a hash chain) */
typedef struct symbol {
    char            name[SYM_NAME_MAX];
    char            sig[SYM_SIG_MAX];   /* human-readable signature */
    uint64_t        addr;
    sym_type_t      type;
    uint32_t        size;               /* 0 = unknown */
    uint32_t        seq;                /* registration order (for Forget) */
    struct symbol  *chain;              /* next in same bucket */
} symbol_t;

/* per-task symbol table */
typedef struct sym_table {
    symbol_t       *buckets[SYM_HASH_BUCKETS];
    struct sym_table *parent;           /* parent task's table (NULL for root) */
    uint32_t        count;              /* symbols in THIS table only */
    uint32_t        next_seq;           /* monotonic seq counter (for Forget) */
} sym_table_t;

/* ---- API ---- */

/* create a new empty table, optionally chained to a parent */
sym_table_t *sym_table_new(sym_table_t *parent);

/* register a symbol in the given table (overwrites if name already exists in THIS table) */
void sym_register(sym_table_t *tbl, const char *name, uint64_t addr, sym_type_t type, uint32_t size);

/* lookup -- walks child → parent → ... → NULL */
symbol_t *sym_lookup(sym_table_t *tbl, const char *name);

/* remove a symbol from THIS table only (does not walk parent) */
bool sym_forget(sym_table_t *tbl, const char *name);

/* lookup in THIS table only (no parent walk) */
symbol_t *sym_lookup_local(sym_table_t *tbl, const char *name);

/* set the signature string on a symbol (by name, in THIS table only) */
void sym_set_sig(sym_table_t *tbl, const char *name, const char *sig);

/* human-readable type string ("func", "var", "const") */
const char *sym_type_str(sym_type_t t);

/* dump all symbols in this table (debug) */
void sym_dump(sym_table_t *tbl);

/* dump this table + all parent tables */
void sym_dump_all(sym_table_t *tbl);

/* count symbols in this table + all parents */
int sym_count_all(sym_table_t *tbl);

/* prefix match -- collect symbols whose name starts with `prefix` (walks parent chain).
   fills `out` with up to `max` symbol pointers, returns number found. */
int sym_prefix_match(sym_table_t *tbl, const char *prefix, symbol_t **out, int max);

#endif /* SYM_H */

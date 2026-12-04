/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - Global symbol table -- TempleOS style
/  - Hash table with separate chaining, FNV-1a 64-bit hash
/  - Lookup walks child → parent → grandparent → ... → NULL
/
*//*************************************************************************************/

#include "sym/sym.h"
#include "stdlib/stdlib.h"
#include "stdlib/string.h"
#include "stdlib/stdio.h"
#include "video/console.h"
#include "video/color.h"
#include "dbg.h"

/* ---- FNV-1a 64-bit hash ---- */

static uint64_t fnv1a(const char *s)
{
    uint64_t h = 0xcbf29ce484222325ULL;
    while (*s)
    {
        h ^= (uint8_t)*s++;
        h *= 0x100000001b3ULL;
    }
    return h;
}

static uint32_t bucket_index(const char *name)
{
    return (uint32_t)(fnv1a(name) & (SYM_HASH_BUCKETS - 1));
}


/* ---- create / destroy ---- */

sym_table_t *sym_table_new(sym_table_t *parent)
{
    sym_table_t *tbl = (sym_table_t *)malloc(sizeof(sym_table_t));
    if (!tbl) return NULL;

    memset(tbl, 0, sizeof(sym_table_t));
    tbl->parent = parent;
    return tbl;
}


/* ---- register ---- */

void sym_register(sym_table_t *tbl, const char *name, uint64_t addr,
                  sym_type_t type, uint32_t size)
{
    /* check if it already exists in THIS table -- overwrite if so */
    uint32_t idx = bucket_index(name);
    symbol_t *s = tbl->buckets[idx];
    while (s)
    {
        if (strcmp(s->name, name) == 0)
        {
            s->addr = addr;
            s->type = type;
            s->size = size;
            s->seq  = tbl->next_seq++;
            s->sig[0] = '\0';
            return;
        }
        s = s->chain;
    }

    /* new entry */
    symbol_t *sym = (symbol_t *)malloc(sizeof(symbol_t));
    if (!sym) return;

    memset(sym, 0, sizeof(symbol_t));
    strncpy(sym->name, name, SYM_NAME_MAX - 1);
    sym->addr  = addr;
    sym->type  = type;
    sym->size  = size;
    sym->seq   = tbl->next_seq++;
    sym->chain = tbl->buckets[idx];
    tbl->buckets[idx] = sym;
    tbl->count++;
}


/* ---- lookup (walks parent chain) ---- */

symbol_t *sym_lookup(sym_table_t *tbl, const char *name)
{
    sym_table_t *cur = tbl;
    while (cur)
    {
        symbol_t *s = sym_lookup_local(cur, name);
        if (s) return s;
        cur = cur->parent;
    }
    return NULL;
}

symbol_t *sym_lookup_local(sym_table_t *tbl, const char *name)
{
    uint32_t idx = bucket_index(name);
    symbol_t *s = tbl->buckets[idx];
    while (s)
    {
        if (strcmp(s->name, name) == 0)
            return s;
        s = s->chain;
    }
    return NULL;
}


/* ---- forget (remove by name from THIS table only) ---- */

bool sym_forget(sym_table_t *tbl, const char *name)
{
    if (!tbl || !name)
    {
        return false;
    }

    uint32_t idx = bucket_index(name);
    symbol_t *prev = (symbol_t *)0;
    symbol_t *s = tbl->buckets[idx];
    while (s)
    {
        if (strcmp(s->name, name) == 0)
        {
            if (prev)
            {
                prev->chain = s->chain;
            }
            else
            {
                tbl->buckets[idx] = s->chain;
            }
            free(s);
            tbl->count--;
            return true;
        }
        prev = s;
        s = s->chain;
    }
    return false;
}


/* ---- set signature ---- */

void sym_set_sig(sym_table_t *tbl, const char *name, const char *sig)
{
    symbol_t *s = sym_lookup_local(tbl, name);
    if (!s)
    {
        return;
    }
    if (sig)
    {
        strncpy(s->sig, sig, SYM_SIG_MAX - 1);
        s->sig[SYM_SIG_MAX - 1] = '\0';
    }
    else
    {
        s->sig[0] = '\0';
    }
}


/* ---- debug dump ---- */

static const char *type_str(sym_type_t t)
{
    switch (t)
    {
        case SYM_FUNC:  return "func";
        case SYM_VAR:   return "var";
        case SYM_CONST: return "const";
        default:        return "?";
    }
}

const char *sym_type_str(sym_type_t t)
{
    return type_str(t);
}

void sym_dump(sym_table_t *tbl)
{
    if (!tbl) return;

    for (uint32_t i = 0; i < SYM_HASH_BUCKETS; i++)
    {
        symbol_t *s = tbl->buckets[i];
        while (s)
        {
            cprintf(THEME_ACCENT, "  %016lx", s->addr);
            printf(" %-5s %s", type_str(s->type), s->name);
            if (s->sig[0])
            {
                cprintf(COL_DARK_GREY, "  %s", s->sig);
            }
            printf("\n");
            s = s->chain;
        }
    }
}

void sym_dump_all(sym_table_t *tbl)
{
    int depth = 0;
    sym_table_t *cur = tbl;
    while (cur)
    {
        if (depth == 0)
        {
            cprintf(THEME_HEADING, "~ Symbols (local) ~  [%u entries]\n", cur->count);
        }
        else
        {
            cprintf(THEME_HEADING, "~ Symbols (parent %d) ~  [%u entries]\n", depth, cur->count);
        }

        sym_dump(cur);
        cur = cur->parent;
        depth++;
    }
}

int sym_count_all(sym_table_t *tbl)
{
    int n = 0;
    sym_table_t *cur = tbl;
    while (cur)
    {
        n += (int)cur->count;
        cur = cur->parent;
    }
    return n;
}


/* ---- prefix match (autocomplete backend) ---- */

int sym_prefix_match(sym_table_t *tbl, const char *prefix, symbol_t **out, int max)
{
    if (!tbl || !prefix || !out || max <= 0)
    {
        return 0;
    }

    int plen = (int)strlen(prefix);
    int found = 0;
    sym_table_t *cur = tbl;

    while (cur && found < max)
    {
        for (uint32_t i = 0; i < SYM_HASH_BUCKETS && found < max; i++)
        {
            symbol_t *s = cur->buckets[i];
            while (s && found < max)
            {
                if (strncmp(s->name, prefix, plen) == 0)
                {
                    /* deduplicate: skip if a child table already has this name */
                    int dup = 0;
                    for (int j = 0; j < found; j++)
                    {
                        if (strcmp(out[j]->name, s->name) == 0)
                        {
                            dup = 1;
                            break;
                        }
                    }
                    if (!dup)
                    {
                        out[found++] = s;
                    }
                }
                s = s->chain;
            }
        }
        cur = cur->parent;
    }

    return found;
}

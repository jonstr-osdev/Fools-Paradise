/*************************************************************************************//*
/
/ JON-STR 03-13-2026
/  - Compiler hash table -- FNV-1a, chained buckets, parent chain walk
/  - ONE table holds everything: types, functions, variables, keywords, defines
/
*//*************************************************************************************/

#include "lang/lang.h"
#include "include/export.h"
#include "task/task.h"
#include "mm/heap.h"
#include "stdlib/stdlib.h"
#include "stdlib/string.h"
#include "stdlib/stdio.h"
#include "video/console.h"
#include "video/color.h"

/* ==== FNV-1a 64-bit hash ==== */

static u64 hash_str(const char *s)
{
    u64 h = 0xcbf29ce484222325ULL;
    while (*s)
    {
        h ^= (u8)*s++;
        h *= 0x100000001b3ULL;
    }
    return h;
}

/* ==== Table create / destroy ==== */

hash_table_t *hash_table_new(u64 bucket_count, hash_table_t *parent)
{
    hash_table_t *ht = (hash_table_t *)malloc(sizeof(hash_table_t));
    if (!ht)
    {
        return (0);
    }
    memset(ht, 0, sizeof(hash_table_t));
    ht->next_seq = 1;
    ht->mask = bucket_count - 1;
    ht->parent = parent;
    if (bucket_count >= 2 && (bucket_count & (bucket_count - 1)) == 0)
    {
        ht->flags = HTF_RESIZABLE;
    }
    ht->buckets = (hash_entry_t **)malloc(bucket_count * sizeof(hash_entry_t *));
    if (!ht->buckets)
    {
        free(ht);
        return (0);
    }
    memset(ht->buckets, 0, bucket_count * sizeof(hash_entry_t *));
    return ht;
}

void hash_table_del(hash_table_t *ht)
{
    if (!ht)
    {
        return;
    }
    if (ht->buckets)
    {
        u64 bucket_count = ht->mask + 1;
        for (u64 i = 0; i < bucket_count; i++)
        {
            hash_entry_t *e = ht->buckets[i];
            while (e)
            {
                hash_entry_t *next = e->next;
                if (e->str)
                {
                    free(e->str);
                }
                free(e);
                e = next;
            }
        }
        free(ht->buckets);
    }
    while (ht->retired)
    {
        hash_entry_t *e = ht->retired;
        ht->retired = e->next;
        free(e->str);
        free(e);
    }
    free(ht);
}

/* ==== Dynamic Rehash (preserves entry pointers & chain shadowing order) ==== */

static void _hash_rehash(hash_table_t *ht)
{
    if (!ht || !ht->buckets || !(ht->flags & HTF_RESIZABLE) || ht->mask == 0ULL)
    {
        return;
    }

    u64 old_cap = ht->mask + 1;
    if (old_cap >= 65536ULL)
    {
        return;
    }

    u64 new_cap = old_cap * 2ULL;
    u64 new_mask = new_cap - 1ULL;
    size_t bytes = (size_t)(new_cap * sizeof(hash_entry_t *));

    hash_entry_t **new_buckets = ht->owner_heap
        ? (hash_entry_t **)heap_alloc((heap_t *)ht->owner_heap, bytes)
        : (hash_entry_t **)malloc(bytes);
    if (!new_buckets)
    {
        return;
    }
    memset(new_buckets, 0, bytes);

    for (u64 i = 0; i < old_cap; i++)
    {
        hash_entry_t *e = ht->buckets[i];
        while (e)
        {
            hash_entry_t *next = e->next;
            e->next = (0);
            u64 nidx = hash_str(e->str) & new_mask;
            hash_entry_t **tail = &new_buckets[nidx];
            while (*tail)
            {
                tail = &(*tail)->next;
            }
            *tail = e;
            e = next;
        }
    }

    hash_entry_t **old_buckets = ht->buckets;
    ht->buckets = new_buckets;
    ht->mask = new_mask;

    if (ht->owner_heap)
    {
        heap_free((heap_t *)ht->owner_heap, old_buckets);
    }
    else
    {
        free(old_buckets);
    }
}

/* ==== Insert ==== */

void hash_add(void *entry, hash_table_t *ht)
{
    hash_entry_t *e = (hash_entry_t *)entry;
    if (!e || !e->str || !ht || !ht->buckets)
    {
        return;
    }

    /* Auto-resize when load factor exceeds 0.75 (only heap-backed resizable tables) */
    if ((ht->flags & HTF_RESIZABLE) && ht->mask > 0ULL &&
        ((u64)(ht->count + 1) * 4ULL) > ((ht->mask + 1ULL) * 3ULL))
    {
        _hash_rehash(ht);
    }

    u64 idx = hash_str(e->str) & ht->mask;
    e->next = ht->buckets[idx];
    e->seq = ht->next_seq++;
    ht->buckets[idx] = e;
    ht->count++;
}

/* ==== Find (walks parent chain) ==== */

static void *_find_in_table(const char *name, hash_table_t *ht, u64 type_mask)
{
    if (!name || !ht || !ht->buckets)
    {
        return (0);
    }
    u64 idx = hash_str(name) & ht->mask;
    hash_entry_t *e = ht->buckets[idx];
    while (e)
    {
        if ((e->type & type_mask) && strcmp(e->str, name) == 0)
        {
            return e;
        }
        e = e->next;
    }
    return (0);
}

void *hash_find(const char *name, hash_table_t *ht, u64 type_mask)
{
    if (!name)
    {
        return (0);
    }
    hash_table_t *cur = ht;
    while (cur)
    {
        void *result = _find_in_table(name, cur, type_mask);
        if (result)
        {
            return result;
        }
        cur = cur->parent;
    }
    return (0);
}

void *hash_find_local(const char *name, hash_table_t *ht, u64 type_mask)
{
    return _find_in_table(name, ht, type_mask);
}

/* Generated instructions contain addresses of fields inside these entries.
 * Remove the name from future lookup, but keep the old binding valid for
 * existing code until the owning table/task is destroyed. */
static void retire_entry(hash_table_t *ht, hash_entry_t **link)
{
    hash_entry_t *e = *link;
    *link = e->next;
    ht->count--;
    e->next = ht->retired;
    ht->retired = e;
}

static void remove_local(const char *name, hash_table_t *ht, bool macro_only)
{
    if (!name || !ht || !ht->buckets) { return; }
    hash_entry_t **pp = &ht->buckets[hash_str(name) & ht->mask];
    while (*pp)
    {
        hash_entry_t *e = *pp;
        bool protected = (e->type & (HTT_KEYWORD | HTT_INTERNAL_TYPE)) ||
                         ((e->type & HTT_FUN) && (((hash_fun_t *)e)->flags & Ff_C_IMPORT));
        if (!protected && (!macro_only || (e->type & HTT_MACRO)) &&
            strcmp(e->str, name) == 0)
        {
            retire_entry(ht, pp);
        }
        else
        {
            pp = &e->next;
        }
    }
}

void hash_remove(const char *name, hash_table_t *ht)
{
    remove_local(name, ht, false);
}

void hash_undef(const char *name, hash_table_t *ht)
{
    remove_local(name, ht, true);
}

void hash_unlink_entry(hash_entry_t *target, hash_table_t *ht)
{
    if (!target || !target->str || !ht || !ht->buckets)
    {
        return;
    }
    u64 idx = hash_str(target->str) & ht->mask;
    hash_entry_t **pp = &ht->buckets[idx];
    while (*pp)
    {
        if (*pp == target)
        {
            *pp = target->next;
            target->next = (0);
            ht->count--;
            return;
        }
        pp = &(*pp)->next;
    }
}

/* ==== Reverse lookup (address -> function / name) ==== */

hash_fun_t *hash_find_fun_by_addr(hash_table_t *ht, u64 addr)
{
    if (addr == 0)
    {
        return (0);
    }
    for (hash_table_t *cur = ht; cur; cur = cur->parent)
    {
        if (!cur->buckets)
        {
            continue;
        }
        u64 bucket_count = cur->mask + 1;
        for (u64 i = 0; i < bucket_count; i++)
        {
            for (hash_entry_t *e = cur->buckets[i]; e; e = e->next)
            {
                if ((e->type & HTT_FUN) && !(((hash_fun_t *)e)->flags & Cf_EXTERN))
                {
                    hash_fun_t *hf = (hash_fun_t *)e;
                    u64 start = (u64)(uintptr_t)hf->exe_addr;
                    if (start && hf->code_size > 0 && addr >= start && addr < start + hf->code_size)
                    {
                        return hf;
                    }
                }
            }
        }
    }
    return (0);
}

const char *hash_reverse_lookup(void *addr, hash_table_t *ht)
{
    hash_fun_t *hf = hash_find_fun_by_addr(ht, (u64)(uintptr_t)addr);
    return hf ? hf->str : (0);
}

/* ==== Forget (seq >= threshold) ==== */

void hash_forget(hash_table_t *ht, u32 min_seq)
{
    u64 bucket_count = ht->mask + 1;
    for (u64 i = 0; i < bucket_count; i++)
    {
        hash_entry_t **pp = &ht->buckets[i];
        while (*pp)
        {
            if ((*pp)->seq >= min_seq)
            {
                retire_entry(ht, pp);
            }
            else
            {
                pp = &(*pp)->next;
            }
        }
    }
}

static bool _sig_is_ident_start(char c)
{
    return (c >= 'a' && c <= 'z') ||
           (c >= 'A' && c <= 'Z') ||
           c == '_';
}

static bool _sig_is_ident_char(char c)
{
    return _sig_is_ident_start(c) || (c >= '0' && c <= '9');
}

static const char *_sig_skip_ws(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
    {
        p++;
    }
    return p;
}

static hash_class_t *_sig_named_type(const char *name, u32 len)
{
    char buf[32];

    if (len == 0 || len >= sizeof(buf))
    {
        return (0);
    }

    memcpy(buf, name, len);
    buf[len] = '\0';

    if (strcmp(buf, "U0") == 0)
    {
        return type_from_name("void");
    }

    if (strcmp(buf, "ptr") == 0)
    {
        return type_ptr_to(type_from_name("void"));
    }

    if (strcmp(buf, "str") == 0)
    {
        return type_ptr_to(type_from_name("u8"));
    }

    return type_from_name(buf);
}

static hash_class_t *_sig_parse_type(const char **pp)
{
    const char *p = _sig_skip_ws(*pp);
    const char *start = p;
    hash_class_t *cls;

    if (!_sig_is_ident_start(*p))
    {
        return (0);
    }

    while (_sig_is_ident_char(*p))
    {
        p++;
    }

    cls = _sig_named_type(start, (u32)(p - start));
    if (!cls)
    {
        *pp = p;
        return (0);
    }

    p = _sig_skip_ws(p);
    while (*p == '*')
    {
        cls = type_ptr_to(cls);
        p++;
        p = _sig_skip_ws(p);
    }

    if (_sig_is_ident_start(*p))
    {
        while (_sig_is_ident_char(*p))
        {
            p++;
        }
    }

    *pp = _sig_skip_ws(p);
    return cls;
}

static const char _sig_empty_str[1] = { 0 };

static member_lst_t *_sig_append_param(hash_fun_t *hf, hash_class_t *cls)
{
    member_lst_t *ml;
    member_lst_t *tail;

    if (!hf || !cls)
    {
        return (0);
    }

    ml = (member_lst_t *)calloc(1, sizeof(member_lst_t));
    if (!ml)
    {
        return (0);
    }

    ml->member_class = cls;
    ml->size = 8;
    ml->flags = MLF_PARAM;

    if (!hf->member_lst)
    {
        hf->member_lst = ml;
    }
    else
    {
        tail = hf->member_lst;
        while (tail->next)
        {
            tail = tail->next;
        }
        tail->next = ml;
    }

    hf->arg_cnt++;
    return ml;
}

static void _import_sig_params(hash_fun_t *hf, const char *sig)
{
    const char *p = sig;
    const char *arrow;

    if (!hf || !sig)
    {
        return;
    }

    p = sig;
    while (*p && *p != '(')
    {
        p++;
    }
    if (*p != '(')
    {
        p = (0);
    }
    if (p)
    {
        p++;
        for (;;)
        {
            hash_class_t *param_class;

            p = _sig_skip_ws(p);
            if (*p == '\0' || *p == ')')
            {
                break;
            }

            if (p[0] == '.' && p[1] == '.' && p[2] == '.')
            {
                hf->flags |= Ff_DOT_DOT_DOT;
                p += 3;
                break;
            }

            param_class = _sig_parse_type(&p);
            if (param_class)
            {
                member_lst_t *pm = _sig_append_param(hf, param_class);

                /* optional default: '= ""' (empty string) or '= <int>' */
                const char *q = _sig_skip_ws(p);
                if (pm && *q == '=')
                {
                    q = _sig_skip_ws(q + 1);
                    if (q[0] == '"' && q[1] == '"')
                    {
                        pm->dft_val = (i64)(uintptr_t)_sig_empty_str;
                        pm->flags |= MLF_DFT_AVAILABLE;
                        q += 2;
                    }
                    else
                    {
                        bool neg = false;
                        i64 v = 0;
                        if (*q == '-')
                        {
                            neg = true;
                            q++;
                        }
                        while (*q >= '0' && *q <= '9')
                        {
                            v = v * 10 + (*q - '0');
                            q++;
                        }
                        pm->dft_val = neg ? -v : v;
                        pm->flags |= MLF_DFT_AVAILABLE;
                    }
                    p = q;
                }
            }

            p = _sig_skip_ws(p);
            if (*p == ',')
            {
                p++;
                continue;
            }

            if (*p == ')')
            {
                break;
            }

            while (*p && *p != ',' && *p != ')')
            {
                p++;
            }
        }
    }

    arrow = sig;
    while (arrow[0] && !(arrow[0] == '-' && arrow[1] == '>'))
    {
        arrow++;
    }
    if (!(arrow[0] == '-' && arrow[1] == '>'))
    {
        arrow = (0);
    }
    if (arrow)
    {
        hash_class_t *ret_class;

        arrow += 2;
        ret_class = _sig_parse_type(&arrow);
        if (!ret_class)
        {
            ret_class = type_from_name("void");
        }
        hf->return_class = ret_class;
    }
}

/* ==== Import C-registered symbols from .mosl_exports section ==== */

u32 hash_import_exports(hash_table_t *ht)
{
    if (!ht)
    {
        return 0;
    }

    u32 count = 0;
    for (const mosl_export_t *e = __mosl_exports_start; e < __mosl_exports_end; e++)
    {
        if (!e->name)
        {
            continue;
        }
        if (e->type == 0)
        {
            hash_fun_t *hf = (hash_fun_t *)malloc(sizeof(hash_fun_t));
            if (!hf)
            {
                continue;
            }
            memset(hf, 0, sizeof(hash_fun_t));
            hf->str = kstrdup(e->name);
            hf->type = HTT_FUN;
            hf->flags = Ff_C_IMPORT;
            hf->exe_addr = (void *)(uintptr_t)e->addr;
            if (e->sig && e->sig[0])
            {
                _import_sig_params(hf, e->sig);
            }
            else
            {
                hf->flags |= Ff_NO_SIG;
            }
            hash_add(hf, ht);
            count++;
        }
        else if (e->type == 1)
        {
            hash_glbl_var_t *hv = (hash_glbl_var_t *)malloc(sizeof(hash_glbl_var_t));
            if (!hv)
            {
                continue;
            }
            memset(hv, 0, sizeof(hash_glbl_var_t));
            hv->str = kstrdup(e->name);
            hv->type = HTT_GLBL_VAR;
            hv->data_addr = (void *)(uintptr_t)e->addr;
            hash_add(hv, ht);
            count++;
        }
    }
    return count;
}

u64 hash_lookup_export_addr(const char *name)
{
    if (!name)
    {
        return 0;
    }
    for (const mosl_export_t *e = __mosl_exports_start; e < __mosl_exports_end; e++)
    {
        if (e->type == 0 && e->name && strcmp(e->name, name) == 0)
        {
            return e->addr;
        }
    }
    return 0;
}

#define HASH_SYM_MASK (HTT_FUN | HTT_GLBL_VAR | HTT_CLASS | HTT_DEFINE_STR)

static bool _hash_is_active_sym(hash_table_t *head, hash_entry_t *e)
{
    if (!e || !(e->type & HASH_SYM_MASK) || !e->str)
    {
        return false;
    }
    return hash_find(e->str, head, HASH_SYM_MASK) == e;
}

int hash_prefix_match(hash_table_t *ht, const char *prefix,
                      hash_entry_t **out, int max)
{
    if (!ht || !out || max <= 0)
    {
        return 0;
    }
    if (!prefix)
    {
        prefix = "";
    }

    size_t plen = strlen(prefix);
    int n = 0;
    for (hash_table_t *cur = ht; cur; cur = cur->parent)
    {
        u64 bucket_count = cur->mask + 1;
        for (u64 i = 0; i < bucket_count; i++)
        {
            for (hash_entry_t *e = cur->buckets[i]; e; e = e->next)
            {
                if (!_hash_is_active_sym(ht, e) ||
                    (plen > 0 && strncmp(e->str, prefix, plen) != 0))
                {
                    continue;
                }
                /* Keep top-max lexicographically smallest matches sorted */
                if (n == max && strcmp(e->str, out[n - 1]->str) >= 0)
                {
                    continue;
                }
                int pos = (n < max) ? n++ : (max - 1);
                while (pos > 0 && strcmp(out[pos - 1]->str, e->str) > 0)
                {
                    out[pos] = out[pos - 1];
                    pos--;
                }
                out[pos] = e;
            }
        }
    }
    return n;
}

static void _hash_print_entry(hash_entry_t *e)
{
    u64 addr = 0;
    const char *kind = "?";
    char sig[160];
    sig[0] = '\0';

    if (e->type & HTT_FUN)
    {
        hash_fun_t *hf = (hash_fun_t *)e;
        addr = (u64)(uintptr_t)hf->exe_addr;
        kind = "func";
        sig_render(hf, sig, sizeof(sig));
    }
    else if (e->type & HTT_GLBL_VAR)
    {
        hash_glbl_var_t *hv = (hash_glbl_var_t *)e;
        addr = (u64)(uintptr_t)hv->data_addr;
        kind = (e->type & HTT_CONST_VAL) ? "const" : "var";
    }
    else if (e->type & HTT_CLASS)
    {
        kind = "type";
        addr = (u64)((hash_class_t *)e)->size;
    }
    else if (e->type & HTT_DEFINE_STR)
    {
        kind = "def";
    }

    cprintf(THEME_ACCENT, "  %016lx", (unsigned long)addr);
    printf(" %-5s %s", kind, e->str);
    if (sig[0])
    {
        printf("  %s", sig);
    }
    printf("\n");
}

void hash_dump_matching(hash_table_t *ht, const char *query)
{
    if (!ht)
    {
        return;
    }

    bool has_q = (query && query[0] != '\0');
    if (has_q)
    {
        hash_entry_t *exact = (hash_entry_t *)hash_find(query, ht, HASH_SYM_MASK);
        if (exact)
        {
            _hash_print_entry(exact);
            return;
        }
    }

    size_t qlen = has_q ? strlen(query) : 0;
    int total = 0;
    for (hash_table_t *cur = ht; cur; cur = cur->parent)
    {
        u64 bucket_count = cur->mask + 1;
        for (u64 i = 0; i < bucket_count; i++)
        {
            for (hash_entry_t *e = cur->buckets[i]; e; e = e->next)
            {
                if (_hash_is_active_sym(ht, e) &&
                    (!has_q || strncmp(e->str, query, qlen) == 0))
                {
                    _hash_print_entry(e);
                    total++;
                }
            }
        }
    }

    if (has_q && total == 0)
    {
        cprintf(THEME_ERROR, "No symbols matching: %s\n", query);
        return;
    }
    if (has_q)
    {
        printf("  (%d matches)\n", total);
    }
    else
    {
        printf("  (%d symbols total)\n", total);
    }
}

/* ==================================================================== */
/* sig_render -- build a MOSL signature string from hash_fun_t type info */
/* Format: "(param_type, param_type, ...) -> ret_type"                  */
/* ==================================================================== */

static void _sig_append_type(hash_class_t *cls, char *buf, u32 *pos, u32 max)
{
    if (!cls || !cls->str)
    {
        u32 p = *pos;
        const char *s = "void";
        while (*s && p < max - 1)
        {
            buf[p++] = *s++;
        }
        *pos = p;
        return;
    }

    u32 p = *pos;
    const char *name = cls->str;
    while (*name && p < max - 1)
    {
        buf[p++] = *name++;
    }
    for (u32 i = 0; i < cls->ptr_stars_cnt && p < max - 1; i++)
    {
        buf[p++] = '*';
    }
    *pos = p;
}

void sig_render(hash_fun_t *hf, char *buf, u32 buf_size)
{
    if (!hf || !buf || buf_size == 0)
    {
        return;
    }

    if (hf->flags & Ff_NO_SIG)
    {
        snprintf(buf, buf_size, "(untyped C)");
        return;
    }

    u32 pos = 0;
    u32 max = buf_size;

    if (pos + 1 < max)
    {
        buf[pos++] = '(';
    }

    member_lst_t *p = hf->member_lst;
    bool first = true;
    while (p)
    {
        if (!first && pos + 3 < max)
        {
            buf[pos++] = ',';
            buf[pos++] = ' ';
        }
        first = false;
        _sig_append_type(p->member_class, buf, &pos, max);
        if (p->str && p->str[0] && pos + 2 < max)
        {
            buf[pos++] = ' ';
            const char *nm = p->str;
            while (*nm && pos + 1 < max)
            {
                buf[pos++] = *nm++;
            }
        }
        p = p->next;
    }

    if (hf->flags & Ff_DOT_DOT_DOT)
    {
        if (!first && pos + 3 < max)
        {
            buf[pos++] = ',';
            buf[pos++] = ' ';
        }
        if (pos + 4 < max)
        {
            buf[pos++] = '.';
            buf[pos++] = '.';
            buf[pos++] = '.';
        }
    }

    if (pos + 1 < max)
    {
        buf[pos++] = ')';
    }

    const char *arrow = " -> ";
    while (*arrow && pos + 1 < max)
    {
        buf[pos++] = *arrow++;
    }

    _sig_append_type(hf->return_class, buf, &pos, max);

    buf[pos] = '\0';
}

int lang_list_symbols(const char *prefix, hash_entry_t **out, int max)
{
    task_t *cur = task_current();
    hash_table_t *ht = (cur && cur->ht)
                     ? (hash_table_t *)cur->ht
                     : lang_get_root_ht();

    if (!ht || !out || max <= 0)
    {
        return 0;
    }

    return hash_prefix_match(ht, prefix ? prefix : "", out, max);
}

u64 lang_describe_symbol(const hash_entry_t *e, const char **name_out,
                         char *sig_buf, u32 sig_cap,
                         const char **doc_out, const char **file_out, u32 *line_out)
{
    const char *doc = "";

    if (!e)
    {
        return 0;
    }

    if (name_out)
    {
        *name_out = e->str ? e->str : "";
    }
    if (file_out)
    {
        *file_out = e->src_file ? e->src_file : "";
    }
    if (line_out)
    {
        *line_out = e->src_line;
    }

    if (sig_buf && sig_cap > 0)
    {
        sig_buf[0] = '\0';
    }

    if (e->type & HTT_FUN)
    {
        const hash_fun_t *hf = (const hash_fun_t *)e;
        doc = hf->doc ? hf->doc : "";
        if (sig_buf && sig_cap > 0)
        {
            sig_render((hash_fun_t *)hf, sig_buf, sig_cap);
        }
    }
    else if (e->type & HTT_GLBL_VAR)
    {
        const hash_glbl_var_t *gv = (const hash_glbl_var_t *)e;
        doc = gv->doc ? gv->doc : "";
        if (sig_buf && sig_cap > 0)
        {
            snprintf(sig_buf, sig_cap, "%s",
                     (gv->var_class && gv->var_class->str) ? gv->var_class->str : "var");
        }
    }
    else if (e->type & HTT_CLASS)
    {
        const hash_class_t *hc = (const hash_class_t *)e;
        doc = hc->doc ? hc->doc : "";
        if (sig_buf && sig_cap > 0)
        {
            snprintf(sig_buf, sig_cap, "class (%lld bytes, %u fields)",
                     (long long)hc->size, hc->member_cnt);
        }
    }

    if (doc_out)
    {
        *doc_out = doc;
    }

    return e->type;
}

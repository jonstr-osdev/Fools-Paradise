/*************************************************************************************//*
/
/ JON-STR 03-13-2026
/  - Primitive type singletons, keyword registration, type query functions
/  - All primitives and keywords are hash_class_t entries in the compiler hash table
/
*//*************************************************************************************/

#include "lang/lang.h"
#include "stdlib/stdlib.h"
#include "stdlib/string.h"

/* ---- module-level pointer to the global hash table (set by type_init) ---- */
static hash_table_t *_ht;

/* ==================================================================== */
/* Primitive type singletons -- static, never freed                      */
/* ==================================================================== */

#define PRIM_CLASS(name, sz, rt) \
    { .str = (name), .type = HTT_INTERNAL_TYPE, .size = (sz), .raw_type = (rt) }

static hash_class_t _prims[] = {
    PRIM_CLASS("void", 0, RT_VOID),
    PRIM_CLASS("bool", 1, RT_BOOL),
    PRIM_CLASS("u8",   1, RT_U8),
    PRIM_CLASS("u16",  2, RT_U16),
    PRIM_CLASS("u32",  4, RT_U32),
    PRIM_CLASS("u64",  8, RT_U64),
    PRIM_CLASS("i8",   1, RT_I8),
    PRIM_CLASS("i16",  2, RT_I16),
    PRIM_CLASS("i32",  4, RT_I32),
    PRIM_CLASS("i64",  8, RT_I64),
    PRIM_CLASS("f32",  4, RT_F32),
    PRIM_CLASS("f64",  8, RT_F64),
};

#define PRIM_COUNT (sizeof(_prims) / sizeof(_prims[0]))

/* Pre-cached depth-1 pointer types for static primitives (zero heap / zero UAF) */
static hash_class_t _prim_ptrs[PRIM_COUNT];

/* ==================================================================== */
/* Shared canonical x86-64 name tables (used by assembler & disasm)      */
/* ==================================================================== */

const char *const g_x86_reg64_names[16] = {
    "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
    "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15"
};

const char *const g_x86_reg32_names[16] = {
    "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi",
    "r8d", "r9d", "r10d","r11d","r12d","r13d","r14d","r15d"
};

const char *const g_x86_cc_names[16] = {
    "o",  "no", "b",  "ae", "e",  "ne", "be", "a",
    "s",  "ns", "p",  "np", "l",  "ge", "le", "g"
};

const char *const g_x86_alu_names[8] = {
    "add", "or", "adc", "sbb", "and", "sub", "xor", "cmp"
};

/* ==================================================================== */
/* type_init -- register all primitive types into the hash table         */
/* ==================================================================== */

void type_init(hash_table_t *ht)
{
    _ht = ht;

    for (u32 i = 0; i < PRIM_COUNT; i++)
    {
        hash_add(&_prims[i], ht);

        memset(&_prim_ptrs[i], 0, sizeof(hash_class_t));
        _prim_ptrs[i].str           = _prims[i].str;
        _prim_ptrs[i].type          = HTT_CLASS;
        _prim_ptrs[i].size          = 8;
        _prim_ptrs[i].raw_type      = _prims[i].raw_type;
        _prim_ptrs[i].base_class    = &_prims[i];
        _prim_ptrs[i].ptr_stars_cnt = 1;
    }
}

/* ==================================================================== */
/* keyword_init -- register all MOSL keywords as HTT_KEYWORD entries     */
/* ==================================================================== */

typedef struct {
    const char *name;
    u32         tok;
} kw_entry_t;

static const kw_entry_t _keywords[] = {
    { "return",   TOK_KW_RETURN   },
    { "if",       TOK_KW_IF       },
    { "else",     TOK_KW_ELSE     },
    { "while",    TOK_KW_WHILE    },
    { "for",      TOK_KW_FOR      },
    { "do",       TOK_KW_DO       },
    { "switch",   TOK_KW_SWITCH   },
    { "case",     TOK_KW_CASE     },
    { "default",  TOK_KW_DEFAULT  },
    { "break",    TOK_KW_BREAK    },
    { "continue", TOK_KW_CONTINUE },
    { "goto",     TOK_KW_GOTO     },
    { "struct",   TOK_KW_STRUCT   },
    { "union",    TOK_KW_UNION    },
    { "enum",     TOK_KW_ENUM     },
    { "asm",      TOK_KW_ASM      },
    { "unsafe",   TOK_KW_UNSAFE   },
    { "true",     TOK_KW_TRUE     },
    { "false",    TOK_KW_FALSE    },
    { "nullptr",  TOK_KW_NULLPTR  },
    { "const",    TOK_KW_CONST    },
    { "sizeof",   TOK_KW_SIZEOF   },
    { "extern",   TOK_KW_EXTERN   },
    { "typedef",  TOK_KW_TYPEDEF  },
    { "static",   TOK_KW_STATIC   },
    { "volatile", TOK_KW_VOLATILE },
    { "inline",   TOK_KW_INLINE   },
    { "NULL",     TOK_KW_NULL     },
    { "null",     TOK_KW_NULL     },
    { "void",     TOK_KW_VOID     },
    { "u8",       TOK_KW_U8       },
    { "u16",      TOK_KW_U16      },
    { "u32",      TOK_KW_U32      },
    { "u64",      TOK_KW_U64      },
    { "i8",       TOK_KW_I8       },
    { "i16",      TOK_KW_I16      },
    { "i32",      TOK_KW_I32      },
    { "i64",      TOK_KW_I64      },
    { "f32",      TOK_KW_F32      },
    { "f64",      TOK_KW_F64      },
    { "bool",     TOK_KW_BOOL     },
    { "__va_arg",   TOK_KW_VA_ARG   },
    { "va_arg",     TOK_KW_VA_ARG   },
    { "__va_start", TOK_KW_VA_START },
    { "va_start",   TOK_KW_VA_START },
    { "__blob",     TOK_KW_BLOB     },
    { "namespace", TOK_KW_NAMESPACE },
    { "using",     TOK_KW_USING     },
};

static hash_entry_t _kw_entries[sizeof(_keywords) / sizeof(_keywords[0])];

void keyword_init(hash_table_t *ht)
{
    u32 count = sizeof(_keywords) / sizeof(_keywords[0]);
    for (u32 i = 0; i < count; i++)
    {
        _kw_entries[i].next = (0);
        _kw_entries[i].str = (char *)_keywords[i].name;
        _kw_entries[i].type = HTT_KEYWORD | ((u64)_keywords[i].tok << 16);
        _kw_entries[i].seq = 0;
        hash_add(&_kw_entries[i], ht);
    }
}

/* ==================================================================== */
/* Type query functions                                                 */
/* ==================================================================== */

bool type_is_integer(hash_class_t *c)
{
    if (!c)
    {
        return false;
    }

    if (c->ptr_stars_cnt > 0)
    {
        return false;
    }

    return c->raw_type >= RT_I8 && c->raw_type <= RT_U64;
}

bool type_is_float(hash_class_t *c)
{
    if (!c)
    {
        return false;
    }

    if (c->ptr_stars_cnt > 0)
    {
        return false;
    }

    return c->raw_type == RT_F64 || c->raw_type == RT_F32;
}

bool type_is_signed(hash_class_t *c)
{
    if (!c)
    {
        return false;
    }

    if (c->ptr_stars_cnt > 0)
    {
        return false;
    }

    return c->raw_type == RT_I8  || c->raw_type == RT_I16 ||
           c->raw_type == RT_I32 || c->raw_type == RT_I64;
}

bool type_is_unsigned(hash_class_t *c)
{
    if (!c)
    {
        return false;
    }

    if (c->ptr_stars_cnt > 0)
    {
        return false;
    }

    return c->raw_type == RT_U8  || c->raw_type == RT_U16 ||
           c->raw_type == RT_U32 || c->raw_type == RT_U64;
}

bool type_is_bool(hash_class_t *c)
{
    if (!c)
    {
        return false;
    }
    return c->raw_type == RT_BOOL;
}

i32 type_int_rank(hash_class_t *c)
{
    if (!c)
    {
        return -1;
    }
    switch (c->raw_type)
    {
    case RT_BOOL:                return 0;
    case RT_I8:  case RT_U8:    return 1;
    case RT_I16: case RT_U16:   return 2;
    case RT_I32: case RT_U32:   return 3;
    case RT_I64: case RT_U64:   return 4;
    default:                     return -1;
    }
}

bool type_eq(hash_class_t *a, hash_class_t *b)
{
    if (a == b)
    {
        return true;
    }
    if (!a || !b)
    {
        return false;
    }
    if (a->raw_type != b->raw_type)
    {
        return false;
    }
    if (a->ptr_stars_cnt != b->ptr_stars_cnt)
    {
        return false;
    }
    if (a->ptr_stars_cnt > 0 && a->base_class && b->base_class)
    {
        return type_eq(a->base_class, b->base_class);
    }
    return true;
}

bool type_assignable(hash_class_t *dst, hash_class_t *src)
{
    if (type_eq(dst, src))
    {
        return true;
    }
    if (type_is_bool(dst) || type_is_bool(src))
    {
        return false;
    }
    if (type_is_integer(dst) && type_is_integer(src))
    {
        return type_int_rank(dst) >= type_int_rank(src);
    }
    return false;
}

hash_class_t *type_common(hash_class_t *a, hash_class_t *b)
{
    if (!a || !b)
    {
        return a ? a : b;
    }
    if (type_eq(a, b))
    {
        return a;
    }
    if ((type_is_float(a) && (type_is_float(b) || type_is_integer(b))) ||
        (type_is_float(b) && (type_is_float(a) || type_is_integer(a))))
    {
        if ((a->ptr_stars_cnt == 0 && a->raw_type == RT_F64)
            || (b->ptr_stars_cnt == 0 && b->raw_type == RT_F64))
        {
            return type_from_name("f64");
        }
        return type_from_name("f32");
    }
    if (type_is_integer(a) && type_is_integer(b))
    {
        i32 ra = type_int_rank(a);
        i32 rb = type_int_rank(b);
        if (ra == rb && type_is_unsigned(a) != type_is_unsigned(b))
        {
            return type_is_unsigned(a) ? a : b;
        }
        return ra >= rb ? a : b;
    }
    return a;
}

hash_class_t *type_from_name(const char *name)
{
    if (!name || !_ht)
    {
        return (0);
    }
    return (hash_class_t *)hash_find(name, _ht,
                                     HTT_INTERNAL_TYPE | HTT_CLASS);
}

hash_class_t *type_ptr_to(hash_class_t *base)
{
    if (!base)
    {
        return (0);
    }
    if (base->type == HTT_INTERNAL_TYPE && base->ptr_stars_cnt == 0)
    {
        for (u32 i = 0; i < PRIM_COUNT; i++)
        {
            if (base == &_prims[i])
            {
                return &_prim_ptrs[i];
            }
        }
    }
    hash_class_t *ptr = (hash_class_t *)malloc(sizeof(hash_class_t));
    if (!ptr)
    {
        return (0);
    }
    memset(ptr, 0, sizeof(hash_class_t));
    ptr->str = base->str;
    ptr->type = HTT_CLASS;
    ptr->size = 8;
    ptr->raw_type = base->raw_type;
    ptr->base_class = base;
    ptr->ptr_stars_cnt = base->ptr_stars_cnt + 1;
    return ptr;
}

member_lst_t *type_find_member(hash_class_t *cls, const char *name)
{
    if (!cls || !name)
    {
        return (0);
    }
    for (member_lst_t *m = cls->member_lst; m; m = m->next)
    {
        if (m->str && strcmp(m->str, name) == 0)
        {
            return m;
        }
    }
    return (0);
}

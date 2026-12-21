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

static hash_class_t _prim_void = {
    .next = (0), .str = "void", .type = HTT_INTERNAL_TYPE, .seq = 0,
    .flags = 0, .size = 0, .member_lst = (0), .member_cnt = 0,
    .base_class = (0), .ptr_stars_cnt = 0, .raw_type = RT_VOID
};

static hash_class_t _prim_bool = {
    .next = (0), .str = "bool", .type = HTT_INTERNAL_TYPE, .seq = 0,
    .flags = 0, .size = 1, .member_lst = (0), .member_cnt = 0,
    .base_class = (0), .ptr_stars_cnt = 0, .raw_type = RT_BOOL
};

static hash_class_t _prim_u8 = {
    .next = (0), .str = "u8", .type = HTT_INTERNAL_TYPE, .seq = 0,
    .flags = 0, .size = 1, .member_lst = (0), .member_cnt = 0,
    .base_class = (0), .ptr_stars_cnt = 0, .raw_type = RT_U8
};

static hash_class_t _prim_u16 = {
    .next = (0), .str = "u16", .type = HTT_INTERNAL_TYPE, .seq = 0,
    .flags = 0, .size = 2, .member_lst = (0), .member_cnt = 0,
    .base_class = (0), .ptr_stars_cnt = 0, .raw_type = RT_U16
};

static hash_class_t _prim_u32 = {
    .next = (0), .str = "u32", .type = HTT_INTERNAL_TYPE, .seq = 0,
    .flags = 0, .size = 4, .member_lst = (0), .member_cnt = 0,
    .base_class = (0), .ptr_stars_cnt = 0, .raw_type = RT_U32
};

static hash_class_t _prim_u64 = {
    .next = (0), .str = "u64", .type = HTT_INTERNAL_TYPE, .seq = 0,
    .flags = 0, .size = 8, .member_lst = (0), .member_cnt = 0,
    .base_class = (0), .ptr_stars_cnt = 0, .raw_type = RT_U64
};

static hash_class_t _prim_i8 = {
    .next = (0), .str = "i8", .type = HTT_INTERNAL_TYPE, .seq = 0,
    .flags = 0, .size = 1, .member_lst = (0), .member_cnt = 0,
    .base_class = (0), .ptr_stars_cnt = 0, .raw_type = RT_I8
};

static hash_class_t _prim_i16 = {
    .next = (0), .str = "i16", .type = HTT_INTERNAL_TYPE, .seq = 0,
    .flags = 0, .size = 2, .member_lst = (0), .member_cnt = 0,
    .base_class = (0), .ptr_stars_cnt = 0, .raw_type = RT_I16
};

static hash_class_t _prim_i32 = {
    .next = (0), .str = "i32", .type = HTT_INTERNAL_TYPE, .seq = 0,
    .flags = 0, .size = 4, .member_lst = (0), .member_cnt = 0,
    .base_class = (0), .ptr_stars_cnt = 0, .raw_type = RT_I32
};

static hash_class_t _prim_i64 = {
    .next = (0), .str = "i64", .type = HTT_INTERNAL_TYPE, .seq = 0,
    .flags = 0, .size = 8, .member_lst = (0), .member_cnt = 0,
    .base_class = (0), .ptr_stars_cnt = 0, .raw_type = RT_I64
};

static hash_class_t _prim_f32 = {
    .next = (0), .str = "f32", .type = HTT_INTERNAL_TYPE, .seq = 0,
    .flags = 0, .size = 4, .member_lst = (0), .member_cnt = 0,
    .base_class = (0), .ptr_stars_cnt = 0, .raw_type = RT_F32
};

static hash_class_t _prim_f64 = {
    .next = (0), .str = "f64", .type = HTT_INTERNAL_TYPE, .seq = 0,
    .flags = 0, .size = 8, .member_lst = (0), .member_cnt = 0,
    .base_class = (0), .ptr_stars_cnt = 0, .raw_type = RT_F64
};

/* ==================================================================== */
/* type_init -- register all primitive types into the hash table         */
/* ==================================================================== */

void type_init(hash_table_t *ht)
{
    _ht = ht;

    static hash_class_t *prims[] = {
        &_prim_void, &_prim_bool,
        &_prim_u8, &_prim_u16, &_prim_u32, &_prim_u64,
        &_prim_i8, &_prim_i16, &_prim_i32, &_prim_i64,
        &_prim_f32, &_prim_f64
    };

    for (u32 i = 0; i < sizeof(prims) / sizeof(prims[0]); i++)
    {
        hash_add(prims[i], ht);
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

/*************************************************************************************//*
/
/ JON-STR 06-2026
/  - Inline x86-64 assembler for asm { ... } blocks
/  - Adapted from .agent-workspace/lang/lang_asm.c
/  - Assembled bytes emitted directly into JIT code buffer via IC_ASM
/
*//*************************************************************************************/

#include "lang/lang.h"
#include "stdlib/stdlib.h"
#include "stdlib/string.h"

/* ------------------------------------------------------------------ */
/* Mini-buffer                                                        */
/* ------------------------------------------------------------------ */
#define ASM_MAX_LABELS 64
#define ASM_MAX_FIXUPS 64

typedef struct { char name[64]; int offset; } asm_label_t;
typedef struct { char name[64]; int patch_off; int instr_end; } asm_fixup_t;

typedef struct {
    u8           *buf;
    int           len;
    int           cap;
    asm_label_t   labels[ASM_MAX_LABELS];
    int           label_count;
    asm_fixup_t   fixups[ASM_MAX_FIXUPS];
    int           fixup_count;
    int           oom;
} asmb_t;

static void ab_init(asmb_t *a)
{
    a->cap = 256;
    a->buf = (u8 *)malloc((size_t)a->cap);
    a->len = 0;
    a->label_count = 0;
    a->fixup_count = 0;
    a->oom = 0;
    if (!a->buf)
    {
        a->oom = 1;
    }
}

static void ab_emit(asmb_t *a, u8 b)
{
    if (a->oom)
    {
        return;
    }
    if (a->len >= a->cap)
    {
        u8 *nb = (u8 *)realloc(a->buf, (size_t)a->cap * 2);
        if (!nb)
        {
            a->oom = 1;
            return;
        }
        a->buf = nb;
        a->cap *= 2;
    }
    a->buf[a->len++] = b;
}

static void ab_emit32(asmb_t *a, u32 v)
{
    ab_emit(a, (u8)(v & 0xFF));
    ab_emit(a, (u8)((v >> 8) & 0xFF));
    ab_emit(a, (u8)((v >> 16) & 0xFF));
    ab_emit(a, (u8)((v >> 24) & 0xFF));
}

static void ab_emit64(asmb_t *a, u64 v)
{
    ab_emit32(a, (u32)(v & 0xFFFFFFFF));
    ab_emit32(a, (u32)(v >> 32));
}

static void ab_add_label(asmb_t *a, const char *name, int name_len)
{
    if (a->label_count >= ASM_MAX_LABELS)
    {
        return;
    }
    asm_label_t *lb = &a->labels[a->label_count++];
    if (name_len > 63)
    {
        name_len = 63;
    }
    memcpy(lb->name, name, (size_t)name_len);
    lb->name[name_len] = '\0';
    lb->offset = a->len;
}

static void ab_emit_fixup(asmb_t *a, const char *label)
{
    if (a->fixup_count >= ASM_MAX_FIXUPS)
    {
        return;
    }
    asm_fixup_t *f = &a->fixups[a->fixup_count++];
    int nlen = (int)strlen(label);
    if (nlen > 63)
    {
        nlen = 63;
    }
    memcpy(f->name, label, (size_t)nlen);
    f->name[nlen] = '\0';
    f->patch_off = a->len;
    ab_emit32(a, 0);  /* placeholder rel32 */
    f->instr_end = a->len;
}

static bool ab_resolve(asmb_t *a, compiler_ctx_t *cc)
{
    for (int i = 0; i < a->fixup_count; i++)
    {
        asm_fixup_t *f = &a->fixups[i];
        bool found = false;
        for (int j = 0; j < a->label_count; j++)
        {
            if (strcmp(a->labels[j].name, f->name) == 0)
            {
                i32 rel = (i32)(a->labels[j].offset - f->instr_end);
                memcpy(&a->buf[f->patch_off], &rel, sizeof(rel));
                found = true;
                break;
            }
        }
        if (!found)
        {
            lang_error(cc, "asm: undefined label '%s'", f->name);
            return false;
        }
    }
    return true;
}

/* Conditional-jump opcode table: returns 2nd byte of 0F 8x encoding, or -1 */
static int parse_jcc(const char *mnem)
{
    if (strcmp(mnem, "jo")   == 0) { return 0x80; }
    if (strcmp(mnem, "jno")  == 0) { return 0x81; }
    if (strcmp(mnem, "jb")   == 0 || strcmp(mnem, "jc")   == 0 ||
        strcmp(mnem, "jnae") == 0) { return 0x82; }
    if (strcmp(mnem, "jnb")  == 0 || strcmp(mnem, "jnc")  == 0 ||
        strcmp(mnem, "jae")  == 0) { return 0x83; }
    if (strcmp(mnem, "je")   == 0 || strcmp(mnem, "jz")   == 0) { return 0x84; }
    if (strcmp(mnem, "jne")  == 0 || strcmp(mnem, "jnz")  == 0) { return 0x85; }
    if (strcmp(mnem, "jbe")  == 0 || strcmp(mnem, "jna")  == 0) { return 0x86; }
    if (strcmp(mnem, "ja")   == 0 || strcmp(mnem, "jnbe") == 0) { return 0x87; }
    if (strcmp(mnem, "js")   == 0) { return 0x88; }
    if (strcmp(mnem, "jns")  == 0) { return 0x89; }
    if (strcmp(mnem, "jp")   == 0) { return 0x8A; }
    if (strcmp(mnem, "jnp")  == 0) { return 0x8B; }
    if (strcmp(mnem, "jl")   == 0 || strcmp(mnem, "jnge") == 0) { return 0x8C; }
    if (strcmp(mnem, "jge")  == 0 || strcmp(mnem, "jnl")  == 0) { return 0x8D; }
    if (strcmp(mnem, "jle")  == 0 || strcmp(mnem, "jng")  == 0) { return 0x8E; }
    if (strcmp(mnem, "jg")   == 0 || strcmp(mnem, "jnle") == 0) { return 0x8F; }
    return -1;
}

/* ------------------------------------------------------------------ */
/* Tokenizer (whitespace-separated tokens per line)                   */
/* ------------------------------------------------------------------ */
static inline bool _is_ws(char c)     { return c == ' ' || c == '\t' || c == '\r'; }
static inline bool _is_digit(char c)  { return c >= '0' && c <= '9'; }
static inline bool _is_xdigit(char c) { return _is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
static inline char _to_lower(char c)  { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

typedef struct {
    const char *src;
    int         pos;
    int         end;
    char        tok[64];
    int         tok_len;
} asm_lex_t;

static void alex_init(asm_lex_t *l, const char *src, int len)
{
    l->src = src; l->pos = 0; l->end = len;
    l->tok[0] = 0; l->tok_len = 0;
}

static void skip_ws(asm_lex_t *l)
{
    while (l->pos < l->end && _is_ws(l->src[l->pos]))
    {
        l->pos++;
    }
}

static void skip_to_eol(asm_lex_t *l)
{
    while (l->pos < l->end && l->src[l->pos] != '\n')
    {
        l->pos++;
    }
    if (l->pos < l->end)
    {
        l->pos++;
    }
}

static void advance_line(asm_lex_t *l)
{
    while (l->pos < l->end && l->src[l->pos] != '\n')
    {
        l->pos++;
    }
    if (l->pos < l->end)
    {
        l->pos++;
    }
}

/* Read next token (mnemonic, register, number, comma, etc) */
static bool next_tok(asm_lex_t *l)
{
    skip_ws(l);

    if (l->pos >= l->end || l->src[l->pos] == '\n' || l->src[l->pos] == ';')
    {
        l->tok[0] = 0;
        l->tok_len = 0;
        return false;
    }

    if (l->pos + 1 < l->end && l->src[l->pos] == '/' && l->src[l->pos + 1] == '/')
    {
        l->tok[0] = 0;
        l->tok_len = 0;
        return false;
    }

    l->tok_len = 0;
    char c = l->src[l->pos];

    if (c == ',')
    {
        l->tok[0] = ','; l->tok[1] = 0; l->tok_len = 1;
        l->pos++;
        return true;
    }

    /* Memory operand: capture everything from '[' to ']' as one token */
    if (c == '[')
    {
        l->tok[l->tok_len++] = '[';
        l->pos++;
        while (l->pos < l->end && l->src[l->pos] != ']' && l->src[l->pos] != '\n' && l->tok_len < 62)
        {
            char ch = l->src[l->pos++];
            if (ch != ' ' && ch != '\t')
            {
                l->tok[l->tok_len++] = _to_lower(ch);
            }
        }
        if (l->pos < l->end && l->src[l->pos] == ']')
        {
            l->tok[l->tok_len++] = ']';
            l->pos++;
        }
        l->tok[l->tok_len] = 0;
        return l->tok_len > 0;
    }

    while (l->pos < l->end && !_is_ws(l->src[l->pos]) && l->src[l->pos] != ','
           && l->src[l->pos] != '\n' && l->src[l->pos] != ';' && l->tok_len < 63)
    {
        l->tok[l->tok_len++] = _to_lower(l->src[l->pos++]);
    }

    l->tok[l->tok_len] = 0;
    return l->tok_len > 0;
}

/* ------------------------------------------------------------------ */
/* Register lookup                                                    */
/* ------------------------------------------------------------------ */
static int parse_reg64(const char *s)
{
    static const struct { const char *name; int num; } regs[] = {
        {"rax",0}, {"rcx",1}, {"rdx",2}, {"rbx",3},
        {"rsp",4}, {"rbp",5}, {"rsi",6}, {"rdi",7},
        {"r8",8},  {"r9",9},  {"r10",10},{"r11",11},
        {"r12",12},{"r13",13},{"r14",14},{"r15",15},
    };
    for (int i = 0; i < 16; i++)
    {
        if (strcmp(s, regs[i].name) == 0)
        {
            return regs[i].num;
        }
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* Number parsing                                                     */
/* ------------------------------------------------------------------ */
static bool parse_imm(const char *s, i64 *out)
{
    if (!s || !s[0])
    {
        return false;
    }

    bool neg = false;
    if (s[0] == '-')
    {
        neg = true; s++;
    }

    i64 val = 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
    {
        s += 2;
        while (_is_xdigit(*s))
        {
            int d = _is_digit(*s) ? *s - '0' : (_to_lower(*s) - 'a' + 10);
            val = val * 16 + d; s++;
        }
    }
    else if (s[0] == '0' && s[1] == 'b')
    {
        s += 2;
        while (*s == '0' || *s == '1')
        {
            val = val * 2 + (*s - '0'); s++;
        }
    }
    else
    {
        while (_is_digit(*s))
        {
            val = val * 10 + (*s - '0'); s++;
        }
    }

    if (*s != 0)
    {
        return false;
    }

    *out = neg ? -val : val;
    return true;
}

/* ------------------------------------------------------------------ */
/* Encoding helpers                                                   */
/* ------------------------------------------------------------------ */
static inline u8 rex_w(bool r, bool b)
{
    return (u8)(0x48 | (r ? 4 : 0) | (b ? 1 : 0));
}

static void emit_rr(asmb_t *a, u8 op, int dst, int src)
{
    ab_emit(a, rex_w(src >= 8, dst >= 8));
    ab_emit(a, op);
    ab_emit(a, (u8)(0xC0 | ((src & 7) << 3) | (dst & 7)));
}

/* ------------------------------------------------------------------ */
/* Memory operand parser                                              */
/* Parses: [reg], [reg+disp], [reg-disp], [var], [var+disp], [var-disp] */
/* ------------------------------------------------------------------ */
typedef struct {
    int   base;
    i32   disp;
    bool  has_disp;
} mem_op_t;

/* Resolve a name as a local/param variable, producing [RBP+offset] */
static bool _resolve_var(compiler_ctx_t *cc, const char *name, mem_op_t *out)
{
    if (!cc)
    {
        return false;
    }
    for (member_lst_t *v = cc->local_vars; v; v = v->next)
    {
        if (v->str && strcmp(v->str, name) == 0 && !(v->flags & MLF_STATIC))
        {
            out->base = 5; /* RBP */
            out->disp = (i32)v->offset;
            out->has_disp = true;
            return true;
        }
    }
    return false;
}

/* Try register first, then variable lookup */
static bool _try_base(compiler_ctx_t *cc, const char *name, mem_op_t *out)
{
    int reg = parse_reg64(name);
    if (reg >= 0)
    {
        out->base = reg;
        return true;
    }
    return _resolve_var(cc, name, out);
}

/* Consume optional size keyword (qword/dword/word/byte), return size or 0 */
static int consume_size_kw(asm_lex_t *l)
{
    if (strcmp(l->tok, "qword") == 0) { next_tok(l); return 8; }
    if (strcmp(l->tok, "dword") == 0) { next_tok(l); return 4; }
    if (strcmp(l->tok, "word") == 0)  { next_tok(l); return 2; }
    if (strcmp(l->tok, "byte") == 0)  { next_tok(l); return 1; }
    return 0;
}

static bool parse_mem(compiler_ctx_t *cc, const char *tok, mem_op_t *out)
{
    out->base = -1; out->disp = 0; out->has_disp = false;
    if (tok[0] != '[')
    {
        return false;
    }
    int len = (int)strlen(tok);
    if (len < 3 || tok[len - 1] != ']')
    {
        return false;
    }

    char inner[64];
    int ilen = len - 2;
    if (ilen >= 64)
    {
        return false;
    }
    memcpy(inner, tok + 1, (size_t)ilen);
    inner[ilen] = '\0';

    char *plus = 0;
    char *minus = 0;
    for (int i = 0; i < ilen; i++)
    {
        if (inner[i] == '+') { plus = &inner[i]; break; }
        if (inner[i] == '-' && i > 0) { minus = &inner[i]; break; }
    }

    if (plus)
    {
        *plus = '\0';
        if (!_try_base(cc, inner, out))
        {
            return false;
        }
        i64 d;
        if (!parse_imm(plus + 1, &d))
        {
            return false;
        }
        out->disp += (i32)d;
        out->has_disp = true;
    }
    else if (minus)
    {
        *minus = '\0';
        if (!_try_base(cc, inner, out))
        {
            return false;
        }
        i64 d;
        if (!parse_imm(minus + 1, &d))
        {
            return false;
        }
        out->disp -= (i32)d;
        out->has_disp = true;
    }
    else
    {
        if (!_try_base(cc, inner, out))
        {
            return false;
        }
    }
    return true;
}

/* Emit REX.W + opcode + ModRM + optional SIB + displacement for [base+disp] */
static void emit_mem_op(asmb_t *a, u8 opcode, int reg_field, mem_op_t *m,
                        const u8 *prefix, int prefix_len)
{
    int base = m->base;
    i32 disp = m->disp;
    bool need_sib = ((base & 7) == 4); /* RSP/R12 need SIB */

    u8 rx = (u8)(0x48 | ((reg_field >= 8) ? 4 : 0) | ((base >= 8) ? 1 : 0));
    ab_emit(a, rx);

    for (int i = 0; i < prefix_len; i++)
    {
        ab_emit(a, prefix[i]);
    }

    ab_emit(a, opcode);

    if (disp == 0 && (base & 7) != 5)
    {
        if (need_sib)
        {
            ab_emit(a, (u8)(0x00 | ((reg_field & 7) << 3) | 4));
            ab_emit(a, 0x24);
        }
        else
        {
            ab_emit(a, (u8)(0x00 | ((reg_field & 7) << 3) | (base & 7)));
        }
    }
    else if (disp >= -128 && disp <= 127)
    {
        if (need_sib)
        {
            ab_emit(a, (u8)(0x44 | ((reg_field & 7) << 3)));
            ab_emit(a, 0x24);
        }
        else
        {
            ab_emit(a, (u8)(0x40 | ((reg_field & 7) << 3) | (base & 7)));
        }
        ab_emit(a, (u8)(i8)disp);
    }
    else
    {
        if (need_sib)
        {
            ab_emit(a, (u8)(0x84 | ((reg_field & 7) << 3)));
            ab_emit(a, 0x24);
        }
        else
        {
            ab_emit(a, (u8)(0x80 | ((reg_field & 7) << 3) | (base & 7)));
        }
        ab_emit32(a, (u32)disp);
    }
}

/* ------------------------------------------------------------------ */
/* Assemble one instruction line                                      */
/* ------------------------------------------------------------------ */
static bool asm_one(asm_lex_t *l, asmb_t *a, compiler_ctx_t *cc)
{
    if (!next_tok(l))
    {
        return true;
    }

    /* Check for label (tok ending with ':') */
    if (l->tok_len > 1 && l->tok[l->tok_len - 1] == ':')
    {
        ab_add_label(a, l->tok, l->tok_len - 1);
        return true;
    }

    char mnem[64];
    memcpy(mnem, l->tok, (size_t)(l->tok_len + 1));

    /* --- Zero-operand instructions --- */
    if (strcmp(mnem, "nop") == 0)     { ab_emit(a, 0x90); return true; }
    if (strcmp(mnem, "ret") == 0)     { ab_emit(a, 0xC3); return true; }
    if (strcmp(mnem, "hlt") == 0)     { ab_emit(a, 0xF4); return true; }
    if (strcmp(mnem, "cli") == 0)     { ab_emit(a, 0xFA); return true; }
    if (strcmp(mnem, "sti") == 0)     { ab_emit(a, 0xFB); return true; }
    if (strcmp(mnem, "pushf") == 0)   { ab_emit(a, 0x9C); return true; }
    if (strcmp(mnem, "popf") == 0)    { ab_emit(a, 0x9D); return true; }
    if (strcmp(mnem, "cld") == 0)     { ab_emit(a, 0xFC); return true; }
    if (strcmp(mnem, "std") == 0)     { ab_emit(a, 0xFD); return true; }
    if (strcmp(mnem, "cqo") == 0)     { ab_emit(a, 0x48); ab_emit(a, 0x99); return true; }
    if (strcmp(mnem, "syscall") == 0) { ab_emit(a, 0x0F); ab_emit(a, 0x05); return true; }
    if (strcmp(mnem, "pause") == 0)   { ab_emit(a, 0xF3); ab_emit(a, 0x90); return true; }
    if (strcmp(mnem, "iretq") == 0 || strcmp(mnem, "iret") == 0)
    {
        ab_emit(a, 0x48); ab_emit(a, 0xCF); return true;
    }
    if (strcmp(mnem, "rdmsr") == 0) { ab_emit(a, 0x0F); ab_emit(a, 0x32); return true; }
    if (strcmp(mnem, "wrmsr") == 0) { ab_emit(a, 0x0F); ab_emit(a, 0x30); return true; }
    if (strcmp(mnem, "rdtsc") == 0) { ab_emit(a, 0x0F); ab_emit(a, 0x31); return true; }
    if (strcmp(mnem, "swapgs") == 0)
    {
        ab_emit(a, 0x0F); ab_emit(a, 0x01); ab_emit(a, 0xF8); return true;
    }

    /* --- db (raw bytes) --- */
    if (strcmp(mnem, "db") == 0)
    {
        while (next_tok(l))
        {
            if (l->tok[0] == ',')
            {
                continue;
            }
            i64 val;
            if (parse_imm(l->tok, &val))
            {
                ab_emit(a, (u8)val);
            }
        }
        return true;
    }

    /* --- int imm8 --- */
    if (strcmp(mnem, "int") == 0)
    {
        if (!next_tok(l)) { return false; }
        i64 val;
        if (!parse_imm(l->tok, &val)) { return false; }
        ab_emit(a, 0xCD); ab_emit(a, (u8)val);
        return true;
    }

    /* --- push/pop reg --- */
    if (strcmp(mnem, "push") == 0)
    {
        if (!next_tok(l)) { return false; }
        int r = parse_reg64(l->tok);
        if (r < 0) { return false; }
        if (r >= 8) { ab_emit(a, 0x41); }
        ab_emit(a, (u8)(0x50 + (r & 7)));
        return true;
    }

    if (strcmp(mnem, "pop") == 0)
    {
        if (!next_tok(l)) { return false; }
        int r = parse_reg64(l->tok);
        if (r < 0) { return false; }
        if (r >= 8) { ab_emit(a, 0x41); }
        ab_emit(a, (u8)(0x58 + (r & 7)));
        return true;
    }

    /* --- in / out --- */
    if (strcmp(mnem, "in") == 0)
    {
        if (!next_tok(l)) { return false; }
        if (strcmp(l->tok, "al") == 0)  { next_tok(l); next_tok(l); ab_emit(a, 0xEC); return true; }
        if (strcmp(l->tok, "eax") == 0) { next_tok(l); next_tok(l); ab_emit(a, 0xED); return true; }
        return false;
    }

    if (strcmp(mnem, "out") == 0)
    {
        if (!next_tok(l)) { return false; }
        if (strcmp(l->tok, "dx") == 0)
        {
            next_tok(l); next_tok(l);
            if (strcmp(l->tok, "al") == 0)  { ab_emit(a, 0xEE); return true; }
            if (strcmp(l->tok, "eax") == 0) { ab_emit(a, 0xEF); return true; }
        }
        return false;
    }

    /* --- Two-operand ALU: add/sub/and/or/xor/cmp --- */
    typedef struct { const char *name; u8 rr_op; u8 imm_ext; } alu_t;
    static const alu_t alu_ops[] = {
        { "add", 0x01, 0 }, { "or",  0x09, 1 }, { "and", 0x21, 4 },
        { "sub", 0x29, 5 }, { "xor", 0x31, 6 }, { "cmp", 0x39, 7 },
    };

    /* mov */
    if (strcmp(mnem, "mov") == 0)
    {
        if (!next_tok(l)) { return false; }
        consume_size_kw(l);

        mem_op_t m;
        if (parse_mem(cc, l->tok, &m))
        {
            next_tok(l); /* comma */
            if (!next_tok(l)) { return false; }
            int src = parse_reg64(l->tok);
            if (src < 0) { return false; }
            emit_mem_op(a, 0x89, src, &m, 0, 0);
            return true;
        }

        int dst = parse_reg64(l->tok);
        if (dst < 0) { return false; }
        next_tok(l); /* comma */
        if (!next_tok(l)) { return false; }
        consume_size_kw(l);

        if (parse_mem(cc, l->tok, &m))
        {
            emit_mem_op(a, 0x8B, dst, &m, 0, 0);
            return true;
        }

        int src = parse_reg64(l->tok);
        if (src >= 0)
        {
            emit_rr(a, 0x89, dst, src);
        }
        else
        {
            i64 val;
            if (!parse_imm(l->tok, &val)) { return false; }
            if (val >= -2147483648LL && val <= 2147483647LL)
            {
                ab_emit(a, rex_w(false, dst >= 8));
                ab_emit(a, 0xC7);
                ab_emit(a, (u8)(0xC0 | (dst & 7)));
                ab_emit32(a, (u32)(i32)val);
            }
            else
            {
                ab_emit(a, rex_w(false, dst >= 8));
                ab_emit(a, (u8)(0xB8 + (dst & 7)));
                ab_emit64(a, (u64)val);
            }
        }
        return true;
    }

    /* xchg reg, reg */
    if (strcmp(mnem, "xchg") == 0)
    {
        if (!next_tok(l)) { return false; }
        int dst = parse_reg64(l->tok);
        if (dst < 0) { return false; }
        next_tok(l);
        if (!next_tok(l)) { return false; }
        int src = parse_reg64(l->tok);
        if (src < 0) { return false; }
        emit_rr(a, 0x87, dst, src);
        return true;
    }

    /* ALU ops */
    for (int i = 0; i < 6; i++)
    {
        if (strcmp(mnem, alu_ops[i].name) != 0)
        {
            continue;
        }

        if (!next_tok(l)) { return false; }
        consume_size_kw(l);

        mem_op_t m;
        if (parse_mem(cc, l->tok, &m))
        {
            next_tok(l);
            if (!next_tok(l)) { return false; }
            int src = parse_reg64(l->tok);
            if (src >= 0)
            {
                emit_mem_op(a, alu_ops[i].rr_op, src, &m, 0, 0);
            }
            else
            {
                i64 val;
                if (!parse_imm(l->tok, &val)) { return false; }
                if (val >= -128 && val <= 127)
                {
                    emit_mem_op(a, 0x83, alu_ops[i].imm_ext, &m, 0, 0);
                    ab_emit(a, (u8)(i8)val);
                }
                else
                {
                    emit_mem_op(a, 0x81, alu_ops[i].imm_ext, &m, 0, 0);
                    ab_emit32(a, (u32)(i32)val);
                }
            }
            return true;
        }

        int dst = parse_reg64(l->tok);
        if (dst < 0) { return false; }
        next_tok(l);
        if (!next_tok(l)) { return false; }
        consume_size_kw(l);

        if (parse_mem(cc, l->tok, &m))
        {
            emit_mem_op(a, alu_ops[i].rr_op + 2, dst, &m, 0, 0);
            return true;
        }

        int src = parse_reg64(l->tok);
        if (src >= 0)
        {
            emit_rr(a, alu_ops[i].rr_op, dst, src);
        }
        else
        {
            i64 val;
            if (!parse_imm(l->tok, &val)) { return false; }
            if (val >= -128 && val <= 127)
            {
                ab_emit(a, rex_w(false, dst >= 8));
                ab_emit(a, 0x83);
                ab_emit(a, (u8)(0xC0 | (alu_ops[i].imm_ext << 3) | (dst & 7)));
                ab_emit(a, (u8)(i8)val);
            }
            else
            {
                ab_emit(a, rex_w(false, dst >= 8));
                ab_emit(a, 0x81);
                ab_emit(a, (u8)(0xC0 | (alu_ops[i].imm_ext << 3) | (dst & 7)));
                ab_emit32(a, (u32)(i32)val);
            }
        }
        return true;
    }

    /* --- One-operand: inc/dec/neg/not/idiv/div --- */
    typedef struct { const char *name; u8 op; u8 ext; } unary_t;
    static const unary_t unary_ops[] = {
        { "inc",  0xFF, 0 }, { "dec",  0xFF, 1 },
        { "not",  0xF7, 2 }, { "neg",  0xF7, 3 },
        { "div",  0xF7, 6 }, { "idiv", 0xF7, 7 },
    };

    for (int i = 0; i < 6; i++)
    {
        if (strcmp(mnem, unary_ops[i].name) != 0)
        {
            continue;
        }
        if (!next_tok(l)) { return false; }
        consume_size_kw(l);
        mem_op_t um;
        if (parse_mem(cc, l->tok, &um))
        {
            emit_mem_op(a, unary_ops[i].op, unary_ops[i].ext, &um, 0, 0);
            return true;
        }
        int r = parse_reg64(l->tok);
        if (r < 0) { return false; }
        ab_emit(a, rex_w(false, r >= 8));
        ab_emit(a, unary_ops[i].op);
        ab_emit(a, (u8)(0xC0 | (unary_ops[i].ext << 3) | (r & 7)));
        return true;
    }

    /* --- imul reg, reg / imul reg, [mem] --- */
    if (strcmp(mnem, "imul") == 0)
    {
        if (!next_tok(l)) { return false; }
        int dst = parse_reg64(l->tok);
        if (dst < 0) { return false; }
        next_tok(l);
        if (!next_tok(l)) { return false; }
        consume_size_kw(l);
        mem_op_t m;
        if (parse_mem(cc, l->tok, &m))
        {
            u8 pfx = 0x0F;
            emit_mem_op(a, 0xAF, dst, &m, &pfx, 1);
            return true;
        }
        int src = parse_reg64(l->tok);
        if (src < 0) { return false; }
        ab_emit(a, rex_w(dst >= 8, src >= 8));
        ab_emit(a, 0x0F); ab_emit(a, 0xAF);
        ab_emit(a, (u8)(0xC0 | ((dst & 7) << 3) | (src & 7)));
        return true;
    }

    /* --- shl / shr / sar [mem]/reg, imm8 / cl --- */
    if (strcmp(mnem, "shl") == 0 || strcmp(mnem, "shr") == 0 || strcmp(mnem, "sar") == 0)
    {
        u8 ext = (strcmp(mnem, "shl") == 0) ? 4 : (strcmp(mnem, "shr") == 0) ? 5 : 7;
        if (!next_tok(l)) { return false; }
        consume_size_kw(l);
        mem_op_t m;
        if (parse_mem(cc, l->tok, &m))
        {
            next_tok(l);
            if (!next_tok(l)) { return false; }
            if (strcmp(l->tok, "cl") == 0)
            {
                emit_mem_op(a, 0xD3, ext, &m, 0, 0);
            }
            else
            {
                i64 val;
                if (!parse_imm(l->tok, &val)) { return false; }
                emit_mem_op(a, 0xC1, ext, &m, 0, 0);
                ab_emit(a, (u8)val);
            }
            return true;
        }
        int r = parse_reg64(l->tok);
        if (r < 0) { return false; }
        next_tok(l);
        if (!next_tok(l)) { return false; }

        if (strcmp(l->tok, "cl") == 0)
        {
            ab_emit(a, rex_w(false, r >= 8));
            ab_emit(a, 0xD3);
            ab_emit(a, (u8)(0xC0 | (ext << 3) | (r & 7)));
        }
        else
        {
            i64 val;
            if (!parse_imm(l->tok, &val)) { return false; }
            ab_emit(a, rex_w(false, r >= 8));
            ab_emit(a, 0xC1);
            ab_emit(a, (u8)(0xC0 | (ext << 3) | (r & 7)));
            ab_emit(a, (u8)val);
        }
        return true;
    }

    /* --- lea reg, [mem] --- */
    if (strcmp(mnem, "lea") == 0)
    {
        if (!next_tok(l)) { return false; }
        int dst = parse_reg64(l->tok);
        if (dst < 0) { return false; }
        next_tok(l);
        if (!next_tok(l)) { return false; }
        consume_size_kw(l);
        mem_op_t m;
        if (!parse_mem(cc, l->tok, &m)) { return false; }
        emit_mem_op(a, 0x8D, dst, &m, 0, 0);
        return true;
    }

    /* --- test [mem]/reg, imm / test reg, reg --- */
    if (strcmp(mnem, "test") == 0)
    {
        if (!next_tok(l)) { return false; }
        consume_size_kw(l);
        mem_op_t m;
        if (parse_mem(cc, l->tok, &m))
        {
            next_tok(l);
            if (!next_tok(l)) { return false; }
            i64 val;
            if (!parse_imm(l->tok, &val)) { return false; }
            emit_mem_op(a, 0xF7, 0, &m, 0, 0);
            ab_emit32(a, (u32)(i32)val);
            return true;
        }
        int dst = parse_reg64(l->tok);
        if (dst < 0) { return false; }
        next_tok(l);
        if (!next_tok(l)) { return false; }
        int src = parse_reg64(l->tok);
        if (src >= 0)
        {
            emit_rr(a, 0x85, dst, src);
        }
        else
        {
            i64 val;
            if (!parse_imm(l->tok, &val)) { return false; }
            ab_emit(a, rex_w(false, dst >= 8));
            ab_emit(a, 0xF7);
            ab_emit(a, (u8)(0xC0 | (0 << 3) | (dst & 7)));
            ab_emit32(a, (u32)(i32)val);
        }
        return true;
    }

    /* --- movzx / movsx / movsxd --- */
    if (strcmp(mnem, "movzx") == 0 || strcmp(mnem, "movsx") == 0 || strcmp(mnem, "movsxd") == 0)
    {
        bool is_zx = (strcmp(mnem, "movzx") == 0);
        if (!next_tok(l)) { return false; }
        int dst = parse_reg64(l->tok);
        if (dst < 0) { return false; }
        next_tok(l);
        if (!next_tok(l)) { return false; }

        int size = 0;
        if (strcmp(l->tok, "byte") == 0)       { size = 1; if (!next_tok(l)) { return false; } }
        else if (strcmp(l->tok, "word") == 0)   { size = 2; if (!next_tok(l)) { return false; } }
        else if (strcmp(l->tok, "dword") == 0)  { size = 4; if (!next_tok(l)) { return false; } }
        else                                    { size = 1; }

        mem_op_t m;
        if (parse_mem(cc, l->tok, &m))
        {
            u8 pfx = 0x0F;
            if (is_zx)
            {
                u8 op = (size == 2) ? 0xB7 : 0xB6;
                emit_mem_op(a, op, dst, &m, &pfx, 1);
            }
            else if (size == 4)
            {
                emit_mem_op(a, 0x63, dst, &m, 0, 0);
            }
            else
            {
                u8 op = (size == 2) ? 0xBF : 0xBE;
                emit_mem_op(a, op, dst, &m, &pfx, 1);
            }
        }
        else
        {
            int src = parse_reg64(l->tok);
            if (src < 0) { return false; }
            if (is_zx)
            {
                u8 op = (size == 2) ? 0xB7 : 0xB6;
                ab_emit(a, rex_w(dst >= 8, src >= 8));
                ab_emit(a, 0x0F); ab_emit(a, op);
                ab_emit(a, (u8)(0xC0 | ((dst & 7) << 3) | (src & 7)));
            }
            else if (size == 4)
            {
                ab_emit(a, rex_w(dst >= 8, src >= 8));
                ab_emit(a, 0x63);
                ab_emit(a, (u8)(0xC0 | ((dst & 7) << 3) | (src & 7)));
            }
            else
            {
                u8 op = (size == 2) ? 0xBF : 0xBE;
                ab_emit(a, rex_w(dst >= 8, src >= 8));
                ab_emit(a, 0x0F); ab_emit(a, op);
                ab_emit(a, (u8)(0xC0 | ((dst & 7) << 3) | (src & 7)));
            }
        }
        return true;
    }

    /* --- call reg / call label --- */
    if (strcmp(mnem, "call") == 0)
    {
        if (!next_tok(l)) { return false; }
        int r = parse_reg64(l->tok);
        if (r >= 0)
        {
            if (r >= 8) { ab_emit(a, 0x41); }
            ab_emit(a, 0xFF);
            ab_emit(a, (u8)(0xD0 | (r & 7)));
            return true;
        }
        ab_emit(a, 0xE8);
        ab_emit_fixup(a, l->tok);
        return true;
    }

    /* --- jmp reg / jmp label --- */
    if (strcmp(mnem, "jmp") == 0)
    {
        if (!next_tok(l)) { return false; }
        int r = parse_reg64(l->tok);
        if (r >= 0)
        {
            if (r >= 8) { ab_emit(a, 0x41); }
            ab_emit(a, 0xFF);
            ab_emit(a, (u8)(0xE0 | (r & 7)));
            return true;
        }
        ab_emit(a, 0xE9);
        ab_emit_fixup(a, l->tok);
        return true;
    }

    /* --- jcc label (conditional jumps) --- */
    {
        int jcc = parse_jcc(mnem);
        if (jcc >= 0)
        {
            if (!next_tok(l)) { return false; }
            ab_emit(a, 0x0F);
            ab_emit(a, (u8)jcc);
            ab_emit_fixup(a, l->tok);
            return true;
        }
    }

    /* --- lock prefix --- */
    if (strcmp(mnem, "lock") == 0)
    {
        ab_emit(a, 0xF0);
        return asm_one(l, a, cc);
    }

    /* --- cmpxchg [mem], reg  or  cmpxchg reg, reg --- */
    if (strcmp(mnem, "cmpxchg") == 0)
    {
        if (!next_tok(l)) { return false; }
        mem_op_t m;
        if (parse_mem(cc, l->tok, &m))
        {
            next_tok(l);
            if (!next_tok(l)) { return false; }
            int src = parse_reg64(l->tok);
            if (src < 0) { return false; }
            u8 pfx = 0x0F;
            emit_mem_op(a, 0xB1, src, &m, &pfx, 1);
            return true;
        }
        int dst = parse_reg64(l->tok);
        if (dst < 0) { return false; }
        next_tok(l);
        if (!next_tok(l)) { return false; }
        int src = parse_reg64(l->tok);
        if (src < 0) { return false; }
        ab_emit(a, rex_w(src >= 8, dst >= 8));
        ab_emit(a, 0x0F); ab_emit(a, 0xB1);
        ab_emit(a, (u8)(0xC0 | ((src & 7) << 3) | (dst & 7)));
        return true;
    }

    /* --- xadd [mem], reg  or  xadd reg, reg --- */
    if (strcmp(mnem, "xadd") == 0)
    {
        if (!next_tok(l)) { return false; }
        mem_op_t m;
        if (parse_mem(cc, l->tok, &m))
        {
            next_tok(l);
            if (!next_tok(l)) { return false; }
            int src = parse_reg64(l->tok);
            if (src < 0) { return false; }
            u8 pfx = 0x0F;
            emit_mem_op(a, 0xC1, src, &m, &pfx, 1);
            return true;
        }
        int dst = parse_reg64(l->tok);
        if (dst < 0) { return false; }
        next_tok(l);
        if (!next_tok(l)) { return false; }
        int src = parse_reg64(l->tok);
        if (src < 0) { return false; }
        ab_emit(a, rex_w(src >= 8, dst >= 8));
        ab_emit(a, 0x0F); ab_emit(a, 0xC1);
        ab_emit(a, (u8)(0xC0 | ((src & 7) << 3) | (dst & 7)));
        return true;
    }

    lang_error(cc, "asm: unknown instruction '%s'", mnem);
    return false;
}

/* ------------------------------------------------------------------ */
/* Public API                                                         */
/* ------------------------------------------------------------------ */
int lang_asm_assemble(compiler_ctx_t *cc, const char *src, int src_len, u8 **out)
{
    asmb_t a;
    ab_init(&a);

    asm_lex_t l;
    alex_init(&l, src, src_len);

    while (l.pos < l.end)
    {
        skip_ws(&l);
        if (l.pos >= l.end)
        {
            break;
        }
        if (l.src[l.pos] == '\n')
        {
            l.pos++;
            continue;
        }
        if (l.src[l.pos] == ';')
        {
            skip_to_eol(&l);
            continue;
        }
        if (l.pos + 1 < l.end && l.src[l.pos] == '/' && l.src[l.pos + 1] == '/')
        {
            skip_to_eol(&l);
            continue;
        }

        if (!asm_one(&l, &a, cc))
        {
            lang_error(cc, "asm: failed to assemble line");
            free(a.buf);
            *out = 0;
            return -1;
        }

        advance_line(&l);
    }

    if (a.oom)
    {
        lang_error(cc, "asm: out of memory");
        free(a.buf);
        *out = 0;
        return -1;
    }

    if (!ab_resolve(&a, cc))
    {
        free(a.buf);
        *out = 0;
        return -1;
    }

    *out = a.buf;
    return a.len;
}

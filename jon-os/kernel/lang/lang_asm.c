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

static int parse_reg32(const char *s)
{
    static const struct { const char *name; int num; } regs[] = {
        {"eax",0},  {"ecx",1},  {"edx",2},  {"ebx",3},
        {"esp",4},  {"ebp",5},  {"esi",6},  {"edi",7},
        {"r8d",8},  {"r9d",9},  {"r10d",10},{"r11d",11},
        {"r12d",12},{"r13d",13},{"r14d",14},{"r15d",15},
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

static int parse_xmm(const char *s)
{
    if (s[0] != 'x' || s[1] != 'm' || s[2] != 'm' || !_is_digit(s[3]))
    {
        return -1;
    }
    int n = s[3] - '0';
    if (s[4] == '\0')
    {
        return n;
    }
    if (_is_digit(s[4]) && s[5] == '\0')
    {
        n = n * 10 + (s[4] - '0');
        return (n >= 0 && n <= 15) ? n : -1;
    }
    return -1;
}

static int parse_ymm(const char *s)
{
    if (s[0] != 'y' || s[1] != 'm' || s[2] != 'm' || !_is_digit(s[3]))
    {
        return -1;
    }
    int n = s[3] - '0';
    if (s[4] == '\0')
    {
        return n;
    }
    if (_is_digit(s[4]) && s[5] == '\0')
    {
        n = n * 10 + (s[4] - '0');
        return (n >= 0 && n <= 15) ? n : -1;
    }
    return -1;
}

static int parse_vreg(const char *s, bool *is_ymm)
{
    int r = parse_ymm(s);
    if (r >= 0)
    {
        *is_ymm = true;
        return r;
    }
    r = parse_xmm(s);
    if (r >= 0)
    {
        *is_ymm = false;
        return r;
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
/* Parses: [reg], [reg+disp], [var+disp], [base+idx*scale+disp],      */
/*         and VSIB [base+xmm/ymm*scale+disp]                         */
/* ------------------------------------------------------------------ */
typedef struct {
    int   base;
    int   idx;
    u8    scale;
    bool  vsib_xmm;
    bool  vsib_ymm;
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
            out->disp += (i32)v->offset;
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

/* Consume optional size keyword (qword/dword/word/byte/xmmword/ymmword/ptr) */
static int consume_size_kw(asm_lex_t *l)
{
    int sz = 0;
    for (;;)
    {
        if (strcmp(l->tok, "ymmword") == 0)
        {
            sz = 32;
            next_tok(l);
        }
        else if (strcmp(l->tok, "xmmword") == 0 || strcmp(l->tok, "oword") == 0)
        {
            sz = 16;
            next_tok(l);
        }
        else if (strcmp(l->tok, "qword") == 0)
        {
            sz = 8;
            next_tok(l);
        }
        else if (strcmp(l->tok, "dword") == 0)
        {
            sz = 4;
            next_tok(l);
        }
        else if (strcmp(l->tok, "word") == 0)
        {
            sz = 2;
            next_tok(l);
        }
        else if (strcmp(l->tok, "byte") == 0)
        {
            sz = 1;
            next_tok(l);
        }
        else if (strcmp(l->tok, "ptr") == 0)
        {
            next_tok(l);
        }
        else
        {
            break;
        }
    }
    return sz;
}

static bool _parse_index_reg(const char *name, mem_op_t *out)
{
    int r = parse_ymm(name);
    if (r >= 0)
    {
        out->idx = r;
        out->vsib_ymm = true;
        return true;
    }
    r = parse_xmm(name);
    if (r >= 0)
    {
        out->idx = r;
        out->vsib_xmm = true;
        return true;
    }
    r = parse_reg64(name);
    if (r >= 0 && r != 4)
    {
        out->idx = r;
        return true;
    }
    return false;
}

static bool parse_mem(compiler_ctx_t *cc, const char *tok, mem_op_t *out)
{
    out->base = -1;
    out->idx = -1;
    out->scale = 1;
    out->vsib_xmm = false;
    out->vsib_ymm = false;
    out->disp = 0;
    out->has_disp = false;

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

    int p = 0;
    while (p < ilen)
    {
        int sign = 1;
        if (inner[p] == '+')
        {
            p++;
        }
        else if (inner[p] == '-')
        {
            sign = -1;
            p++;
        }

        int start = p;
        while (p < ilen && inner[p] != '+' && inner[p] != '-')
        {
            p++;
        }
        int tlen = p - start;
        if (tlen <= 0)
        {
            return false;
        }

        char term[64];
        memcpy(term, inner + start, (size_t)tlen);
        term[tlen] = '\0';

        char *star = (0);
        for (int i = 0; i < tlen; i++)
        {
            if (term[i] == '*')
            {
                star = &term[i];
                break;
            }
        }

        if (star)
        {
            if (sign < 0 || out->idx >= 0)
            {
                return false;
            }
            *star = '\0';
            i64 sc = 0;
            if (!parse_imm(star + 1, &sc) || (sc != 1 && sc != 2 && sc != 4 && sc != 8))
            {
                return false;
            }
            if (!_parse_index_reg(term, out))
            {
                return false;
            }
            out->scale = (u8)sc;
        }
        else
        {
            i64 d = 0;
            if (parse_imm(term, &d))
            {
                out->disp += (i32)(sign * d);
                out->has_disp = true;
            }
            else if (sign > 0 && out->base < 0 && _try_base(cc, term, out))
            {
                /* base set */
            }
            else if (sign > 0 && out->idx < 0 && _parse_index_reg(term, out))
            {
                out->scale = 1;
            }
            else
            {
                return false;
            }
        }
    }

    return out->base >= 0;
}

static void emit_modrm_mem(asmb_t *a, int reg_field, const mem_op_t *m)
{
    int base = m->base;
    int idx = m->idx;
    i32 disp = m->disp;
    bool use_sib = (idx >= 0) || ((base & 7) == 4);

    u8 mod;
    if (disp == 0 && (base & 7) != 5)
    {
        mod = 0x00;
    }
    else if (disp >= -128 && disp <= 127)
    {
        mod = 0x40;
    }
    else
    {
        mod = 0x80;
    }

    if (use_sib)
    {
        u8 ss = (m->scale == 8) ? 3 : (m->scale == 4) ? 2 : (m->scale == 2) ? 1 : 0;
        u8 ix = (idx >= 0) ? (u8)(idx & 7) : 4;
        ab_emit(a, (u8)(mod | ((reg_field & 7) << 3) | 4));
        ab_emit(a, (u8)((ss << 6) | (ix << 3) | (base & 7)));
    }
    else
    {
        ab_emit(a, (u8)(mod | ((reg_field & 7) << 3) | (base & 7)));
    }

    if (mod == 0x40)
    {
        ab_emit(a, (u8)(i8)disp);
    }
    else if (mod == 0x80)
    {
        ab_emit32(a, (u32)disp);
    }
}

/* Emit REX.W + opcode + ModRM + optional SIB + displacement */
static void emit_mem_op(asmb_t *a, u8 opcode, int reg_field, mem_op_t *m,
                        const u8 *prefix, int prefix_len)
{
    u8 rx = (u8)(0x48 | ((reg_field >= 8) ? 4 : 0)
                      | ((m->idx >= 8) ? 2 : 0)
                      | ((m->base >= 8) ? 1 : 0));
    ab_emit(a, rx);

    for (int i = 0; i < prefix_len; i++)
    {
        ab_emit(a, prefix[i]);
    }

    ab_emit(a, opcode);
    emit_modrm_mem(a, reg_field, m);
}

/* ------------------------------------------------------------------ */
/* SSE2 / SSE4.1 / AVX / AVX2 / FMA3 encoding helpers                 */
/* ------------------------------------------------------------------ */

/* pp: 0=none, 1=66, 2=F3, 3=F2; map: 1=0F, 2=0F38, 3=0F3A */
static void emit_sse_pfx(asmb_t *a, u8 pp, u8 map, int W,
                         int reg, int x_idx, int rm_b, u8 op)
{
    if (pp == 1)
    {
        ab_emit(a, 0x66);
    }
    else if (pp == 2)
    {
        ab_emit(a, 0xF3);
    }
    else if (pp == 3)
    {
        ab_emit(a, 0xF2);
    }
    if (W || reg >= 8 || x_idx >= 8 || rm_b >= 8)
    {
        u8 rx = (u8)(0x40 | (W ? 8 : 0)
                          | ((reg >= 8) ? 4 : 0)
                          | ((x_idx >= 8) ? 2 : 0)
                          | ((rm_b >= 8) ? 1 : 0));
        ab_emit(a, rx);
    }
    ab_emit(a, 0x0F);
    if (map == 2)
    {
        ab_emit(a, 0x38);
    }
    else if (map == 3)
    {
        ab_emit(a, 0x3A);
    }
    ab_emit(a, op);
}

static void emit_sse_rr(asmb_t *a, u8 pp, u8 map, int W, u8 op, int reg, int rm)
{
    emit_sse_pfx(a, pp, map, W, reg, -1, rm, op);
    ab_emit(a, (u8)(0xC0 | ((reg & 7) << 3) | (rm & 7)));
}

static void emit_sse_rm(asmb_t *a, u8 pp, u8 map, int W, u8 op, int reg, const mem_op_t *m)
{
    emit_sse_pfx(a, pp, map, W, reg, m->idx, m->base, op);
    emit_modrm_mem(a, reg, m);
}

static void emit_vex3(asmb_t *a, u8 map, u8 pp, int W, int L,
                      int reg, int vvvv, int x_idx, int rm_b)
{
    u8 R = (reg >= 8) ? 0 : 1;
    u8 X = (x_idx >= 8) ? 0 : 1;
    u8 B = (rm_b >= 8) ? 0 : 1;
    u8 b1 = (u8)((R << 7) | (X << 6) | (B << 5) | (map & 0x1F));
    u8 b2 = (u8)(((W & 1) << 7) | (((~vvvv) & 0x0F) << 3) | ((L & 1) << 2) | (pp & 3));
    ab_emit(a, 0xC4);
    ab_emit(a, b1);
    ab_emit(a, b2);
}

static void emit_vex_rr(asmb_t *a, u8 map, u8 pp, int W, int L, u8 op,
                        int reg, int vvvv, int rm)
{
    emit_vex3(a, map, pp, W, L, reg, vvvv, -1, rm);
    ab_emit(a, op);
    ab_emit(a, (u8)(0xC0 | ((reg & 7) << 3) | (rm & 7)));
}

static void emit_vex_rm(asmb_t *a, u8 map, u8 pp, int W, int L, u8 op,
                        int reg, int vvvv, const mem_op_t *m)
{
    emit_vex3(a, map, pp, W, L, reg, vvvv, m->idx, m->base);
    ab_emit(a, op);
    emit_modrm_mem(a, reg, m);
}

static bool _expect_comma_next(asm_lex_t *l)
{
    if (!next_tok(l) || l->tok[0] != ',')
    {
        return false;
    }
    return next_tok(l);
}

static bool _asm_simd(const char *mnem, asm_lex_t *l, asmb_t *a, compiler_ctx_t *cc, bool *matched)
{
    *matched = false;

    /* Zero-operand SIMD / fence instructions */
    if (strcmp(mnem, "sfence") == 0)
    {
        *matched = true;
        ab_emit(a, 0x0F);
        ab_emit(a, 0xAE);
        ab_emit(a, 0xF8);
        return true;
    }
    if (strcmp(mnem, "lfence") == 0)
    {
        *matched = true;
        ab_emit(a, 0x0F);
        ab_emit(a, 0xAE);
        ab_emit(a, 0xE8);
        return true;
    }
    if (strcmp(mnem, "mfence") == 0)
    {
        *matched = true;
        ab_emit(a, 0x0F);
        ab_emit(a, 0xAE);
        ab_emit(a, 0xF0);
        return true;
    }
    if (strcmp(mnem, "vzeroupper") == 0)
    {
        *matched = true;
        ab_emit(a, 0xC5);
        ab_emit(a, 0xF8);
        ab_emit(a, 0x77);
        return true;
    }
    if (strcmp(mnem, "vzeroall") == 0)
    {
        *matched = true;
        ab_emit(a, 0xC5);
        ab_emit(a, 0xFC);
        ab_emit(a, 0x77);
        return true;
    }

    /* ---- movd / movq / vmovd / vmovq ---- */
    if (strcmp(mnem, "movd") == 0 || strcmp(mnem, "movq") == 0
        || strcmp(mnem, "vmovd") == 0 || strcmp(mnem, "vmovq") == 0)
    {
        *matched = true;
        bool is_vex = (mnem[0] == 'v');
        bool is_q   = (mnem[strlen(mnem) - 1] == 'q');
        if (!next_tok(l))
        {
            return false;
        }
        consume_size_kw(l);

        mem_op_t m;
        if (parse_mem(cc, l->tok, &m))
        {
            if (!_expect_comma_next(l))
            {
                return false;
            }
            int sx = parse_xmm(l->tok);
            if (sx < 0)
            {
                return false;
            }
            u8 op = is_q ? 0xD6 : 0x7E;
            if (is_vex)
            {
                emit_vex_rm(a, 1, 1, 0, 0, op, sx, 0, &m);
            }
            else
            {
                emit_sse_rm(a, 1, 1, 0, op, sx, &m);
            }
            return true;
        }
        int dx = parse_xmm(l->tok);
        if (dx >= 0)
        {
            if (!_expect_comma_next(l))
            {
                return false;
            }
            consume_size_kw(l);
            if (parse_mem(cc, l->tok, &m))
            {
                if (is_q)
                {
                    if (is_vex)
                    {
                        emit_vex_rm(a, 1, 2, 0, 0, 0x7E, dx, 0, &m);
                    }
                    else
                    {
                        emit_sse_rm(a, 2, 1, 0, 0x7E, dx, &m);
                    }
                }
                else
                {
                    if (is_vex)
                    {
                        emit_vex_rm(a, 1, 1, 0, 0, 0x6E, dx, 0, &m);
                    }
                    else
                    {
                        emit_sse_rm(a, 1, 1, 0, 0x6E, dx, &m);
                    }
                }
                return true;
            }
            int sx = parse_xmm(l->tok);
            if (sx >= 0 && is_q)
            {
                if (is_vex)
                {
                    emit_vex_rr(a, 1, 2, 0, 0, 0x7E, dx, 0, sx);
                }
                else
                {
                    emit_sse_rr(a, 2, 1, 0, 0x7E, dx, sx);
                }
                return true;
            }
            int g = parse_reg32(l->tok);
            if (g < 0)
            {
                g = parse_reg64(l->tok);
            }
            if (g < 0)
            {
                return false;
            }
            int W = is_q ? 1 : 0;
            if (is_vex)
            {
                emit_vex_rr(a, 1, 1, W, 0, 0x6E, dx, 0, g);
            }
            else
            {
                emit_sse_rr(a, 1, 1, W, 0x6E, dx, g);
            }
            return true;
        }
        int dg = parse_reg32(l->tok);
        if (dg < 0)
        {
            dg = parse_reg64(l->tok);
        }
        if (dg < 0)
        {
            return false;
        }
        if (!_expect_comma_next(l))
        {
            return false;
        }
        int sx = parse_xmm(l->tok);
        if (sx < 0)
        {
            return false;
        }
        int W = is_q ? 1 : 0;
        if (is_vex)
        {
            emit_vex_rr(a, 1, 1, W, 0, 0x7E, sx, 0, dg);
        }
        else
        {
            emit_sse_rr(a, 1, 1, W, 0x7E, sx, dg);
        }
        return true;
    }

    /* ---- movmskps / vmovmskps r32|r64, xmm|ymm ---- */
    if (strcmp(mnem, "movmskps") == 0 || strcmp(mnem, "vmovmskps") == 0)
    {
        *matched = true;
        bool is_vex = (mnem[0] == 'v');
        if (!next_tok(l))
        {
            return false;
        }
        int dg = parse_reg32(l->tok);
        if (dg < 0)
        {
            dg = parse_reg64(l->tok);
        }
        if (dg < 0 || !_expect_comma_next(l))
        {
            return false;
        }
        bool is_ymm = false;
        int sv = parse_vreg(l->tok, &is_ymm);
        if (sv < 0 || (!is_vex && is_ymm))
        {
            return false;
        }
        if (is_vex)
        {
            emit_vex_rr(a, 1, 0, 0, is_ymm ? 1 : 0, 0x50, dg, 0, sv);
        }
        else
        {
            emit_sse_rr(a, 0, 1, 0, 0x50, dg, sv);
        }
        return true;
    }

    /* ---- SSE2 / AVX load-store moves (2-op) ---- */
    {
        typedef struct { const char *name; bool vex; u8 pp; u8 ld; u8 st; } mv_t;
        static const mv_t mvs[] = {
            { "movups",   false, 0, 0x10, 0x11 },
            { "movaps",   false, 0, 0x28, 0x29 },
            { "movdqu",   false, 2, 0x6F, 0x7F },
            { "movdqa",   false, 1, 0x6F, 0x7F },
            { "movntdq",  false, 1, 0x00, 0xE7 },
            { "movntps",  false, 0, 0x00, 0x2B },
            { "movss",    false, 2, 0x10, 0x11 },
            { "movsd",    false, 3, 0x10, 0x11 },
            { "vmovups",  true,  0, 0x10, 0x11 },
            { "vmovaps",  true,  0, 0x28, 0x29 },
            { "vmovdqu",  true,  2, 0x6F, 0x7F },
            { "vmovdqa",  true,  1, 0x6F, 0x7F },
            { "vmovntdq", true,  1, 0x00, 0xE7 },
            { "vmovntps", true,  0, 0x00, 0x2B },
            { "vmovss",   true,  2, 0x10, 0x11 },
            { "vmovsd",   true,  3, 0x10, 0x11 },
        };
        for (u32 i = 0; i < sizeof(mvs) / sizeof(mvs[0]); i++)
        {
            if (strcmp(mnem, mvs[i].name) != 0)
            {
                continue;
            }
            *matched = true;
            if (!next_tok(l))
            {
                return false;
            }
            consume_size_kw(l);
            mem_op_t m;
            if (parse_mem(cc, l->tok, &m))
            {
                if (!_expect_comma_next(l))
                {
                    return false;
                }
                bool is_ymm = false;
                int sv = parse_vreg(l->tok, &is_ymm);
                if (sv < 0 || (!mvs[i].vex && is_ymm))
                {
                    return false;
                }
                if (mvs[i].vex)
                {
                    emit_vex_rm(a, 1, mvs[i].pp, 0, is_ymm ? 1 : 0, mvs[i].st, sv, 0, &m);
                }
                else
                {
                    emit_sse_rm(a, mvs[i].pp, 1, 0, mvs[i].st, sv, &m);
                }
                return true;
            }
            if (mvs[i].ld == 0)
            {
                return false;
            }
            bool d_ymm = false;
            int dv = parse_vreg(l->tok, &d_ymm);
            if (dv < 0 || (!mvs[i].vex && d_ymm) || !_expect_comma_next(l))
            {
                return false;
            }
            consume_size_kw(l);
            if (parse_mem(cc, l->tok, &m))
            {
                if (mvs[i].vex)
                {
                    emit_vex_rm(a, 1, mvs[i].pp, 0, d_ymm ? 1 : 0, mvs[i].ld, dv, 0, &m);
                }
                else
                {
                    emit_sse_rm(a, mvs[i].pp, 1, 0, mvs[i].ld, dv, &m);
                }
                return true;
            }
            bool s_ymm = false;
            int sv = parse_vreg(l->tok, &s_ymm);
            if (sv < 0 || s_ymm != d_ymm)
            {
                return false;
            }
            /* 3-op vmovss/vmovsd xmm, xmm, xmm */
            if (mvs[i].vex && (strcmp(mnem, "vmovss") == 0 || strcmp(mnem, "vmovsd") == 0))
            {
                if (!d_ymm && next_tok(l) && l->tok[0] == ',')
                {
                    if (!next_tok(l))
                    {
                        return false;
                    }
                    int s2 = parse_xmm(l->tok);
                    if (s2 < 0)
                    {
                        return false;
                    }
                    emit_vex_rr(a, 1, mvs[i].pp, 0, 0, mvs[i].ld, dv, sv, s2);
                    return true;
                }
                emit_vex_rr(a, 1, mvs[i].pp, 0, 0, mvs[i].ld, dv, dv, sv);
                return true;
            }
            if (mvs[i].vex)
            {
                emit_vex_rr(a, 1, mvs[i].pp, 0, d_ymm ? 1 : 0, mvs[i].ld, dv, 0, sv);
            }
            else
            {
                emit_sse_rr(a, mvs[i].pp, 1, 0, mvs[i].ld, dv, sv);
            }
            return true;
        }
    }

    /* ---- VEX 2-op broadcast / unary / convert (vreg, vreg/m) ---- */
    {
        typedef struct { const char *name; u8 map; u8 pp; u8 op; bool allow_xmm_for_ymm; } vu_t;
        static const vu_t vus[] = {
            { "vbroadcastss", 2, 1, 0x18, true  },
            { "vpbroadcastd", 2, 1, 0x58, true  },
            { "vsqrtps",      1, 0, 0x51, false },
            { "vrsqrtps",     1, 0, 0x52, false },
            { "vrcpps",       1, 0, 0x53, false },
            { "vcvtdq2ps",    1, 0, 0x5B, false },
            { "vcvttps2dq",   1, 2, 0x5B, false },
            { "vcvtps2dq",    1, 1, 0x5B, false },
        };
        for (u32 i = 0; i < sizeof(vus) / sizeof(vus[0]); i++)
        {
            if (strcmp(mnem, vus[i].name) != 0)
            {
                continue;
            }
            *matched = true;
            if (!next_tok(l))
            {
                return false;
            }
            bool d_ymm = false;
            int dv = parse_vreg(l->tok, &d_ymm);
            if (dv < 0 || !_expect_comma_next(l))
            {
                return false;
            }
            consume_size_kw(l);
            mem_op_t m;
            if (parse_mem(cc, l->tok, &m))
            {
                emit_vex_rm(a, vus[i].map, vus[i].pp, 0, d_ymm ? 1 : 0, vus[i].op, dv, 0, &m);
                return true;
            }
            bool s_ymm = false;
            int sv = parse_vreg(l->tok, &s_ymm);
            if (sv < 0)
            {
                return false;
            }
            if (!vus[i].allow_xmm_for_ymm && s_ymm != d_ymm)
            {
                return false;
            }
            if (vus[i].allow_xmm_for_ymm && s_ymm)
            {
                return false;
            }
            emit_vex_rr(a, vus[i].map, vus[i].pp, 0, d_ymm ? 1 : 0, vus[i].op, dv, 0, sv);
            return true;
        }
    }

    /* ---- VEX 2-op + imm8: vroundps, vpshufd, vpermilps ---- */
    {
        typedef struct { const char *name; u8 map; u8 pp; u8 op; } vui_t;
        static const vui_t vuis[] = {
            { "vroundps",  3, 1, 0x08 },
            { "vpshufd",   1, 1, 0x70 },
            { "vpermilps", 3, 1, 0x04 },
        };
        for (u32 i = 0; i < sizeof(vuis) / sizeof(vuis[0]); i++)
        {
            if (strcmp(mnem, vuis[i].name) != 0)
            {
                continue;
            }
            *matched = true;
            if (!next_tok(l))
            {
                return false;
            }
            bool d_ymm = false;
            int dv = parse_vreg(l->tok, &d_ymm);
            if (dv < 0 || !_expect_comma_next(l))
            {
                return false;
            }
            consume_size_kw(l);
            mem_op_t m;
            bool is_mem = parse_mem(cc, l->tok, &m);
            int sv = -1;
            if (!is_mem)
            {
                bool s_ymm = false;
                sv = parse_vreg(l->tok, &s_ymm);
                if (sv < 0 || s_ymm != d_ymm)
                {
                    return false;
                }
            }
            if (!_expect_comma_next(l))
            {
                return false;
            }
            i64 imm = 0;
            if (!parse_imm(l->tok, &imm))
            {
                return false;
            }
            if (is_mem)
            {
                emit_vex_rm(a, vuis[i].map, vuis[i].pp, 0, d_ymm ? 1 : 0, vuis[i].op, dv, 0, &m);
            }
            else
            {
                emit_vex_rr(a, vuis[i].map, vuis[i].pp, 0, d_ymm ? 1 : 0, vuis[i].op, dv, 0, sv);
            }
            ab_emit(a, (u8)imm);
            return true;
        }
    }

    /* ---- vextractf128 xmm|m128, ymm, imm8 ---- */
    if (strcmp(mnem, "vextractf128") == 0)
    {
        *matched = true;
        if (!next_tok(l))
        {
            return false;
        }
        consume_size_kw(l);
        mem_op_t m;
        bool is_mem = parse_mem(cc, l->tok, &m);
        int dx = -1;
        if (!is_mem)
        {
            dx = parse_xmm(l->tok);
            if (dx < 0)
            {
                return false;
            }
        }
        if (!_expect_comma_next(l))
        {
            return false;
        }
        int sy = parse_ymm(l->tok);
        if (sy < 0 || !_expect_comma_next(l))
        {
            return false;
        }
        i64 imm = 0;
        if (!parse_imm(l->tok, &imm))
        {
            return false;
        }
        if (is_mem)
        {
            emit_vex_rm(a, 3, 1, 0, 1, 0x19, sy, 0, &m);
        }
        else
        {
            emit_vex_rr(a, 3, 1, 0, 1, 0x19, sy, 0, dx);
        }
        ab_emit(a, (u8)imm);
        return true;
    }

    /* ---- vinsertf128 ymm, ymm, xmm|m128, imm8 ---- */
    if (strcmp(mnem, "vinsertf128") == 0)
    {
        *matched = true;
        if (!next_tok(l))
        {
            return false;
        }
        int dy = parse_ymm(l->tok);
        if (dy < 0 || !_expect_comma_next(l))
        {
            return false;
        }
        int s1 = parse_ymm(l->tok);
        if (s1 < 0 || !_expect_comma_next(l))
        {
            return false;
        }
        consume_size_kw(l);
        mem_op_t m;
        bool is_mem = parse_mem(cc, l->tok, &m);
        int s2 = -1;
        if (!is_mem)
        {
            s2 = parse_xmm(l->tok);
            if (s2 < 0)
            {
                return false;
            }
        }
        if (!_expect_comma_next(l))
        {
            return false;
        }
        i64 imm = 0;
        if (!parse_imm(l->tok, &imm))
        {
            return false;
        }
        if (is_mem)
        {
            emit_vex_rm(a, 3, 1, 0, 1, 0x18, dy, s1, &m);
        }
        else
        {
            emit_vex_rr(a, 3, 1, 0, 1, 0x18, dy, s1, s2);
        }
        ab_emit(a, (u8)imm);
        return true;
    }

    /* ---- vpgatherdd vreg, [base+vreg*scale+disp], vreg ---- */
    if (strcmp(mnem, "vpgatherdd") == 0)
    {
        *matched = true;
        if (!next_tok(l))
        {
            return false;
        }
        bool d_ymm = false;
        int dv = parse_vreg(l->tok, &d_ymm);
        if (dv < 0 || !_expect_comma_next(l))
        {
            return false;
        }
        consume_size_kw(l);
        mem_op_t m;
        if (!parse_mem(cc, l->tok, &m))
        {
            return false;
        }
        if (d_ymm ? !m.vsib_ymm : !m.vsib_xmm)
        {
            return false;
        }
        if (!_expect_comma_next(l))
        {
            return false;
        }
        bool m_ymm = false;
        int mv = parse_vreg(l->tok, &m_ymm);
        if (mv < 0 || m_ymm != d_ymm)
        {
            return false;
        }
        if (dv == m.idx || dv == mv || m.idx == mv)
        {
            lang_error(cc, "asm: vpgatherdd requires 3 distinct vector registers");
            return false;
        }
        emit_vex_rm(a, 2, 1, 0, d_ymm ? 1 : 0, 0x90, dv, mv, &m);
        return true;
    }

    /* ---- VEX shifts: vpslld / vpsrld / vpsrad (imm8 OR xmm/m128 count) ---- */
    if (strcmp(mnem, "vpslld") == 0 || strcmp(mnem, "vpsrld") == 0 || strcmp(mnem, "vpsrad") == 0)
    {
        *matched = true;
        u8 ext = (mnem[3] == 'l') ? 6 : (mnem[4] == 'l') ? 2 : 4;
        u8 rop = (mnem[3] == 'l') ? 0xF2 : (mnem[4] == 'l') ? 0xD2 : 0xE2;
        if (!next_tok(l))
        {
            return false;
        }
        bool d_ymm = false;
        int dv = parse_vreg(l->tok, &d_ymm);
        if (dv < 0 || !_expect_comma_next(l))
        {
            return false;
        }
        bool s_ymm = false;
        int sv = parse_vreg(l->tok, &s_ymm);
        if (sv < 0 || s_ymm != d_ymm || !_expect_comma_next(l))
        {
            return false;
        }
        consume_size_kw(l);
        mem_op_t m;
        if (parse_mem(cc, l->tok, &m))
        {
            emit_vex_rm(a, 1, 1, 0, d_ymm ? 1 : 0, rop, dv, sv, &m);
            return true;
        }
        int cx = parse_xmm(l->tok);
        if (cx >= 0)
        {
            emit_vex_rr(a, 1, 1, 0, d_ymm ? 1 : 0, rop, dv, sv, cx);
            return true;
        }
        i64 imm = 0;
        if (!parse_imm(l->tok, &imm))
        {
            return false;
        }
        /* NDD form: vvvv = dst, reg = ext, rm = src */
        emit_vex_rr(a, 1, 1, 0, d_ymm ? 1 : 0, 0x72, (int)ext, dv, sv);
        ab_emit(a, (u8)imm);
        return true;
    }

    /* ---- VEX 4-op blend: vblendvps / vpblendvb (vreg, vreg, vreg/m, vreg) ---- */
    if (strcmp(mnem, "vblendvps") == 0 || strcmp(mnem, "vpblendvb") == 0)
    {
        *matched = true;
        u8 op = (mnem[1] == 'b') ? 0x4A : 0x4C;
        if (!next_tok(l))
        {
            return false;
        }
        bool d_ymm = false;
        int dv = parse_vreg(l->tok, &d_ymm);
        if (dv < 0 || !_expect_comma_next(l))
        {
            return false;
        }
        bool s1_ymm = false;
        int s1 = parse_vreg(l->tok, &s1_ymm);
        if (s1 < 0 || s1_ymm != d_ymm || !_expect_comma_next(l))
        {
            return false;
        }
        consume_size_kw(l);
        mem_op_t m;
        bool is_mem = parse_mem(cc, l->tok, &m);
        int s2 = -1;
        if (!is_mem)
        {
            bool s2_ymm = false;
            s2 = parse_vreg(l->tok, &s2_ymm);
            if (s2 < 0 || s2_ymm != d_ymm)
            {
                return false;
            }
        }
        if (!_expect_comma_next(l))
        {
            return false;
        }
        bool m_ymm = false;
        int mv = parse_vreg(l->tok, &m_ymm);
        if (mv < 0 || m_ymm != d_ymm)
        {
            return false;
        }
        if (is_mem)
        {
            emit_vex_rm(a, 3, 1, 0, d_ymm ? 1 : 0, op, dv, s1, &m);
        }
        else
        {
            emit_vex_rr(a, 3, 1, 0, d_ymm ? 1 : 0, op, dv, s1, s2);
        }
        ab_emit(a, (u8)(mv << 4));
        return true;
    }

    /* ---- VEX 3-op + imm8: vcmpps, vshufps, vperm2f128 ---- */
    {
        typedef struct { const char *name; u8 map; u8 pp; u8 op; bool ymm_only; } v3i_t;
        static const v3i_t v3is[] = {
            { "vcmpps",     1, 0, 0xC2, false },
            { "vshufps",    1, 0, 0xC6, false },
            { "vperm2f128", 3, 1, 0x06, true  },
        };
        for (u32 i = 0; i < sizeof(v3is) / sizeof(v3is[0]); i++)
        {
            if (strcmp(mnem, v3is[i].name) != 0)
            {
                continue;
            }
            *matched = true;
            if (!next_tok(l))
            {
                return false;
            }
            bool d_ymm = false;
            int dv = parse_vreg(l->tok, &d_ymm);
            if (dv < 0 || (v3is[i].ymm_only && !d_ymm) || !_expect_comma_next(l))
            {
                return false;
            }
            bool s1_ymm = false;
            int s1 = parse_vreg(l->tok, &s1_ymm);
            if (s1 < 0 || s1_ymm != d_ymm || !_expect_comma_next(l))
            {
                return false;
            }
            consume_size_kw(l);
            mem_op_t m;
            bool is_mem = parse_mem(cc, l->tok, &m);
            int s2 = -1;
            if (!is_mem)
            {
                bool s2_ymm = false;
                s2 = parse_vreg(l->tok, &s2_ymm);
                if (s2 < 0 || s2_ymm != d_ymm)
                {
                    return false;
                }
            }
            if (!_expect_comma_next(l))
            {
                return false;
            }
            i64 imm = 0;
            if (!parse_imm(l->tok, &imm))
            {
                return false;
            }
            if (is_mem)
            {
                emit_vex_rm(a, v3is[i].map, v3is[i].pp, 0, d_ymm ? 1 : 0, v3is[i].op, dv, s1, &m);
            }
            else
            {
                emit_vex_rr(a, v3is[i].map, v3is[i].pp, 0, d_ymm ? 1 : 0, v3is[i].op, dv, s1, s2);
            }
            ab_emit(a, (u8)imm);
            return true;
        }
    }

    /* ---- VEX 3-op ALU / FMA3 (vreg, vreg, vreg/m) ---- */
    {
        typedef struct { const char *name; u8 map; u8 pp; u8 op; } v3_t;
        static const v3_t v3s[] = {
            { "vaddps",      1, 0, 0x58 }, { "vsubps",      1, 0, 0x5C },
            { "vmulps",      1, 0, 0x59 }, { "vdivps",      1, 0, 0x5E },
            { "vminps",      1, 0, 0x5D }, { "vmaxps",      1, 0, 0x5F },
            { "vandps",      1, 0, 0x54 }, { "vandnps",     1, 0, 0x55 },
            { "vorps",       1, 0, 0x56 }, { "vxorps",      1, 0, 0x57 },
            { "vunpcklps",   1, 0, 0x14 }, { "vunpckhps",   1, 0, 0x15 },
            { "vmovhlps",    1, 0, 0x12 }, { "vmovlhps",    1, 0, 0x16 },
            { "vpaddd",      1, 1, 0xFE }, { "vpsubd",      1, 1, 0xFA },
            { "vpmulld",     2, 1, 0x40 }, { "vpminsd",     2, 1, 0x39 },
            { "vpmaxsd",     2, 1, 0x3D }, { "vpcmpgtd",    1, 1, 0x66 },
            { "vpcmpeqd",    1, 1, 0x76 }, { "vpand",       1, 1, 0xDB },
            { "vpandn",      1, 1, 0xDF }, { "vpor",        1, 1, 0xEB },
            { "vpxor",       1, 1, 0xEF }, { "vpunpckldq",  1, 1, 0x62 },
            { "vpunpckhdq",  1, 1, 0x6A }, { "vpackusdw",   2, 1, 0x2B },
            { "vpackuswb",   1, 1, 0x67 }, { "vpsllvd",     2, 1, 0x47 },
            { "vpsrlvd",     2, 1, 0x45 }, { "vpsravd",     2, 1, 0x46 },
            { "vfmadd132ps", 2, 1, 0x98 }, { "vfmadd213ps", 2, 1, 0xA8 },
            { "vfmadd231ps", 2, 1, 0xB8 }, { "vfmsub132ps", 2, 1, 0x9A },
            { "vfmsub213ps", 2, 1, 0xAA }, { "vfmsub231ps", 2, 1, 0xBA },
            { "vfnmadd132ps",2, 1, 0x9C }, { "vfnmadd213ps",2, 1, 0xAC },
            { "vfnmadd231ps",2, 1, 0xBC },
        };
        for (u32 i = 0; i < sizeof(v3s) / sizeof(v3s[0]); i++)
        {
            if (strcmp(mnem, v3s[i].name) != 0)
            {
                continue;
            }
            *matched = true;
            if (!next_tok(l))
            {
                return false;
            }
            bool d_ymm = false;
            int dv = parse_vreg(l->tok, &d_ymm);
            if (dv < 0 || !_expect_comma_next(l))
            {
                return false;
            }
            bool s1_ymm = false;
            int s1 = parse_vreg(l->tok, &s1_ymm);
            if (s1 < 0 || s1_ymm != d_ymm || !_expect_comma_next(l))
            {
                return false;
            }
            consume_size_kw(l);
            mem_op_t m;
            if (parse_mem(cc, l->tok, &m))
            {
                emit_vex_rm(a, v3s[i].map, v3s[i].pp, 0, d_ymm ? 1 : 0, v3s[i].op, dv, s1, &m);
                return true;
            }
            bool s2_ymm = false;
            int s2 = parse_vreg(l->tok, &s2_ymm);
            if (s2 < 0 || s2_ymm != d_ymm)
            {
                return false;
            }
            emit_vex_rr(a, v3s[i].map, v3s[i].pp, 0, d_ymm ? 1 : 0, v3s[i].op, dv, s1, s2);
            return true;
        }
    }

    /* ---- Legacy SSE2 shifts: pslld / psrld / psrad (imm8 OR xmm/m) ---- */
    if (strcmp(mnem, "pslld") == 0 || strcmp(mnem, "psrld") == 0 || strcmp(mnem, "psrad") == 0)
    {
        *matched = true;
        u8 ext = (mnem[2] == 'l') ? 6 : (mnem[3] == 'l') ? 2 : 4;
        u8 rop = (mnem[2] == 'l') ? 0xF2 : (mnem[3] == 'l') ? 0xD2 : 0xE2;
        if (!next_tok(l))
        {
            return false;
        }
        int dx = parse_xmm(l->tok);
        if (dx < 0 || !_expect_comma_next(l))
        {
            return false;
        }
        consume_size_kw(l);
        mem_op_t m;
        if (parse_mem(cc, l->tok, &m))
        {
            emit_sse_rm(a, 1, 1, 0, rop, dx, &m);
            return true;
        }
        int sx = parse_xmm(l->tok);
        if (sx >= 0)
        {
            emit_sse_rr(a, 1, 1, 0, rop, dx, sx);
            return true;
        }
        i64 imm = 0;
        if (!parse_imm(l->tok, &imm))
        {
            return false;
        }
        emit_sse_rr(a, 1, 1, 0, 0x72, (int)ext, dx);
        ab_emit(a, (u8)imm);
        return true;
    }

    /* ---- Legacy SSE2/4.1 2-op + imm8: cmpps, shufps, pshufd, roundps ---- */
    {
        typedef struct { const char *name; u8 pp; u8 map; u8 op; } s2i_t;
        static const s2i_t s2is[] = {
            { "cmpps",   0, 1, 0xC2 },
            { "shufps",  0, 1, 0xC6 },
            { "pshufd",  1, 1, 0x70 },
            { "roundps", 1, 3, 0x08 },
        };
        for (u32 i = 0; i < sizeof(s2is) / sizeof(s2is[0]); i++)
        {
            if (strcmp(mnem, s2is[i].name) != 0)
            {
                continue;
            }
            *matched = true;
            if (!next_tok(l))
            {
                return false;
            }
            int dx = parse_xmm(l->tok);
            if (dx < 0 || !_expect_comma_next(l))
            {
                return false;
            }
            consume_size_kw(l);
            mem_op_t m;
            bool is_mem = parse_mem(cc, l->tok, &m);
            int sx = -1;
            if (!is_mem)
            {
                sx = parse_xmm(l->tok);
                if (sx < 0)
                {
                    return false;
                }
            }
            if (!_expect_comma_next(l))
            {
                return false;
            }
            i64 imm = 0;
            if (!parse_imm(l->tok, &imm))
            {
                return false;
            }
            if (is_mem)
            {
                emit_sse_rm(a, s2is[i].pp, s2is[i].map, 0, s2is[i].op, dx, &m);
            }
            else
            {
                emit_sse_rr(a, s2is[i].pp, s2is[i].map, 0, s2is[i].op, dx, sx);
            }
            ab_emit(a, (u8)imm);
            return true;
        }
    }

    /* ---- Legacy SSE2 / SSE4.1 2-op ALU / convert (xmm, xmm/m) ---- */
    {
        typedef struct { const char *name; u8 pp; u8 map; u8 op; } s2_t;
        static const s2_t s2s[] = {
            { "addps",     0, 1, 0x58 }, { "subps",     0, 1, 0x5C },
            { "mulps",     0, 1, 0x59 }, { "divps",     0, 1, 0x5E },
            { "addss",     2, 1, 0x58 }, { "subss",     2, 1, 0x5C },
            { "mulss",     2, 1, 0x59 }, { "divss",     2, 1, 0x5E },
            { "sqrtps",    0, 1, 0x51 }, { "rsqrtps",   0, 1, 0x52 },
            { "rcpps",     0, 1, 0x53 }, { "minps",     0, 1, 0x5D },
            { "maxps",     0, 1, 0x5F }, { "andps",     0, 1, 0x54 },
            { "andnps",    0, 1, 0x55 }, { "orps",      0, 1, 0x56 },
            { "xorps",     0, 1, 0x57 }, { "movhlps",   0, 1, 0x12 },
            { "movlhps",   0, 1, 0x16 }, { "unpcklps",  0, 1, 0x14 },
            { "unpckhps",  0, 1, 0x15 }, { "paddd",     1, 1, 0xFE },
            { "psubd",     1, 1, 0xFA }, { "pmulld",    1, 2, 0x40 },
            { "pminsd",    1, 2, 0x39 }, { "pmaxsd",    1, 2, 0x3D },
            { "pcmpgtd",   1, 1, 0x66 }, { "pcmpeqd",   1, 1, 0x76 },
            { "pand",      1, 1, 0xDB }, { "pandn",     1, 1, 0xDF },
            { "por",       1, 1, 0xEB }, { "pxor",      1, 1, 0xEF },
            { "punpckldq", 1, 1, 0x62 }, { "punpckhdq", 1, 1, 0x6A },
            { "packusdw",  1, 2, 0x2B }, { "packuswb",  1, 1, 0x67 },
            { "cvtdq2ps",  0, 1, 0x5B }, { "cvttps2dq", 2, 1, 0x5B },
            { "cvtps2dq",  1, 1, 0x5B },
        };
        for (u32 i = 0; i < sizeof(s2s) / sizeof(s2s[0]); i++)
        {
            if (strcmp(mnem, s2s[i].name) != 0)
            {
                continue;
            }
            *matched = true;
            if (!next_tok(l))
            {
                return false;
            }
            int dx = parse_xmm(l->tok);
            if (dx < 0 || !_expect_comma_next(l))
            {
                return false;
            }
            consume_size_kw(l);
            mem_op_t m;
            if (parse_mem(cc, l->tok, &m))
            {
                emit_sse_rm(a, s2s[i].pp, s2s[i].map, 0, s2s[i].op, dx, &m);
                return true;
            }
            int sx = parse_xmm(l->tok);
            if (sx < 0)
            {
                return false;
            }
            emit_sse_rr(a, s2s[i].pp, s2s[i].map, 0, s2s[i].op, dx, sx);
            return true;
        }
    }

    return false;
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

    /* --- SIMD (SSE2 / SSE4.1 / AVX / AVX2 / FMA3) --- */
    {
        bool simd_matched = false;
        bool simd_ok = _asm_simd(mnem, l, a, cc, &simd_matched);
        if (simd_matched)
        {
            return simd_ok;
        }
    }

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
            int src32 = parse_reg32(l->tok);
            if (src32 >= 0)
            {
                if (src32 >= 8 || m.idx >= 8 || m.base >= 8)
                {
                    ab_emit(a, (u8)(0x40 | ((src32 >= 8) ? 4 : 0)
                                         | ((m.idx >= 8) ? 2 : 0)
                                         | ((m.base >= 8) ? 1 : 0)));
                }
                ab_emit(a, 0x89);
                emit_modrm_mem(a, src32, &m);
                return true;
            }
            int src = parse_reg64(l->tok);
            if (src < 0) { return false; }
            emit_mem_op(a, 0x89, src, &m, 0, 0);
            return true;
        }

        int dst32 = parse_reg32(l->tok);
        if (dst32 >= 0)
        {
            next_tok(l); /* comma */
            if (!next_tok(l))
            {
                return false;
            }
            consume_size_kw(l);
            if (parse_mem(cc, l->tok, &m))
            {
                if (dst32 >= 8 || m.idx >= 8 || m.base >= 8)
                {
                    ab_emit(a, (u8)(0x40 | ((dst32 >= 8) ? 4 : 0)
                                         | ((m.idx >= 8) ? 2 : 0)
                                         | ((m.base >= 8) ? 1 : 0)));
                }
                ab_emit(a, 0x8B);
                emit_modrm_mem(a, dst32, &m);
                return true;
            }
            int src32 = parse_reg32(l->tok);
            if (src32 >= 0)
            {
                if (src32 >= 8 || dst32 >= 8)
                {
                    ab_emit(a, (u8)(0x40 | ((src32 >= 8) ? 4 : 0) | ((dst32 >= 8) ? 1 : 0)));
                }
                ab_emit(a, 0x89);
                ab_emit(a, (u8)(0xC0 | ((src32 & 7) << 3) | (dst32 & 7)));
                return true;
            }
            i64 val = 0;
            if (!parse_imm(l->tok, &val))
            {
                return false;
            }
            if (dst32 >= 8)
            {
                ab_emit(a, 0x41);
            }
            ab_emit(a, (u8)(0xB8 + (dst32 & 7)));
            ab_emit32(a, (u32)val);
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

        int dst32 = parse_reg32(l->tok);
        if (dst32 >= 0)
        {
            next_tok(l);
            if (!next_tok(l))
            {
                return false;
            }
            consume_size_kw(l);
            if (parse_mem(cc, l->tok, &m))
            {
                if (dst32 >= 8 || m.idx >= 8 || m.base >= 8)
                {
                    ab_emit(a, (u8)(0x40 | ((dst32 >= 8) ? 4 : 0)
                                         | ((m.idx >= 8) ? 2 : 0)
                                         | ((m.base >= 8) ? 1 : 0)));
                }
                ab_emit(a, alu_ops[i].rr_op + 2);
                emit_modrm_mem(a, dst32, &m);
                return true;
            }
            int src32 = parse_reg32(l->tok);
            if (src32 >= 0)
            {
                if (src32 >= 8 || dst32 >= 8)
                {
                    ab_emit(a, (u8)(0x40 | ((src32 >= 8) ? 4 : 0) | ((dst32 >= 8) ? 1 : 0)));
                }
                ab_emit(a, alu_ops[i].rr_op);
                ab_emit(a, (u8)(0xC0 | ((src32 & 7) << 3) | (dst32 & 7)));
                return true;
            }
            i64 val;
            if (!parse_imm(l->tok, &val))
            {
                return false;
            }
            if (dst32 >= 8)
            {
                ab_emit(a, 0x41);
            }
            if (val >= -128 && val <= 127)
            {
                ab_emit(a, 0x83);
                ab_emit(a, (u8)(0xC0 | (alu_ops[i].imm_ext << 3) | (dst32 & 7)));
                ab_emit(a, (u8)(i8)val);
            }
            else
            {
                ab_emit(a, 0x81);
                ab_emit(a, (u8)(0xC0 | (alu_ops[i].imm_ext << 3) | (dst32 & 7)));
                ab_emit32(a, (u32)(i32)val);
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
        int dst32 = parse_reg32(l->tok);
        if (dst32 >= 0)
        {
            next_tok(l);
            if (!next_tok(l))
            {
                return false;
            }
            int src32 = parse_reg32(l->tok);
            if (src32 >= 0)
            {
                if (src32 >= 8 || dst32 >= 8)
                {
                    ab_emit(a, (u8)(0x40 | ((src32 >= 8) ? 4 : 0) | ((dst32 >= 8) ? 1 : 0)));
                }
                ab_emit(a, 0x85);
                ab_emit(a, (u8)(0xC0 | ((src32 & 7) << 3) | (dst32 & 7)));
            }
            else
            {
                i64 val;
                if (!parse_imm(l->tok, &val))
                {
                    return false;
                }
                if (dst32 >= 8)
                {
                    ab_emit(a, 0x41);
                }
                ab_emit(a, 0xF7);
                ab_emit(a, (u8)(0xC0 | (dst32 & 7)));
                ab_emit32(a, (u32)(i32)val);
            }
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

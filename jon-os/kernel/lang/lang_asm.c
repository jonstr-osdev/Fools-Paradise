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

/* ------------------------------------------------------------------ */
/* Tokenizer (whitespace-separated tokens per line)                   */
/* ------------------------------------------------------------------ */
static inline bool _is_ws(char c)     { return c == ' ' || c == '\t' || c == '\r'; }
static inline bool _is_digit(char c)  { return c >= '0' && c <= '9'; }
static inline bool _is_xdigit(char c) { return _is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
static inline char _to_lower(char c)  { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

static bool _strieq(const char *a, const char *b)
{
    while (*a && *b)
    {
        if (_to_lower(*a) != _to_lower(*b))
        {
            return false;
        }
        a++;
        b++;
    }
    return *a == *b;
}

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
/* Register & condition-code lookup (shared tables from lang.h)       */
/* ------------------------------------------------------------------ */
static int parse_name_tbl(const char *s, const char *const *tbl, int count)
{
    for (int i = 0; i < count; i++)
    {
        if (_strieq(s, tbl[i]))
        {
            return i;
        }
    }
    return -1;
}

static int parse_reg64(const char *s)
{
    return parse_name_tbl(s, g_x86_reg64_names, 16);
}

static int parse_reg32(const char *s)
{
    return parse_name_tbl(s, g_x86_reg32_names, 16);
}

static int parse_gpr(const char *s, bool *is64)
{
    int r = parse_reg64(s);
    if (r >= 0)
    {
        *is64 = true;
        return r;
    }
    r = parse_reg32(s);
    if (r >= 0)
    {
        *is64 = false;
        return r;
    }
    return -1;
}

/* Conditional-jump opcode table: returns 2nd byte of 0F 8x encoding, or -1 */
static int parse_jcc(const char *mnem)
{
    if (_to_lower(mnem[0]) != 'j')
    {
        return -1;
    }
    const char *cc = mnem + 1;
    int idx = parse_name_tbl(cc, g_x86_cc_names, 16);
    if (idx >= 0)
    {
        return 0x80 + idx;
    }
    static const struct { const char *alias; u8 op; } cc_aliases[] = {
        { "c",   0x82 }, { "nae", 0x82 },
        { "nb",  0x83 }, { "nc",  0x83 },
        { "z",   0x84 }, { "nz",  0x85 },
        { "na",  0x86 }, { "nbe", 0x87 },
        { "nge", 0x8C }, { "nl",  0x8D },
        { "ng",  0x8E }, { "nle", 0x8F },
    };
    for (u32 i = 0; i < sizeof(cc_aliases) / sizeof(cc_aliases[0]); i++)
    {
        if (_strieq(cc, cc_aliases[i].alias))
        {
            return cc_aliases[i].op;
        }
    }
    return -1;
}

static int parse_vec_reg(const char *s, char pfx)
{
    if (_to_lower(s[0]) != pfx || _to_lower(s[1]) != 'm'
        || _to_lower(s[2]) != 'm' || !_is_digit(s[3]))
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
    int r = parse_vec_reg(s, 'y');
    if (r >= 0)
    {
        *is_ymm = true;
        return r;
    }
    r = parse_vec_reg(s, 'x');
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

static void emit_rex_opt(asmb_t *a, bool w, bool r, bool x, bool b)
{
    if (w || r || x || b)
    {
        ab_emit(a, (u8)(0x40 | (w ? 8 : 0) | (r ? 4 : 0) | (x ? 2 : 0) | (b ? 1 : 0)));
    }
}

static void emit_rr_w(asmb_t *a, bool is64, u8 op, int dst, int src)
{
    emit_rex_opt(a, is64, src >= 8, false, dst >= 8);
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
    int r = parse_vec_reg(name, 'y');
    if (r >= 0)
    {
        out->idx = r;
        out->vsib_ymm = true;
        return true;
    }
    r = parse_vec_reg(name, 'x');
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

/* Emit optional REX + prefix + opcode + ModRM + optional SIB + displacement */
static void emit_mem_op_w(asmb_t *a, bool is64, u8 opcode, int reg_field,
                          const mem_op_t *m, const u8 *prefix, int prefix_len)
{
    emit_rex_opt(a, is64, reg_field >= 8, m->idx >= 8, m->base >= 8);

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

static void emit_simd_rr(asmb_t *a, bool is_vex, u8 map, u8 pp, int W, int L,
                         u8 op, int reg, int vvvv, int rm)
{
    if (is_vex)
    {
        emit_vex_rr(a, map, pp, W, L, op, reg, vvvv, rm);
    }
    else
    {
        emit_sse_rr(a, pp, map, W, op, reg, rm);
    }
}

static void emit_simd_rm(asmb_t *a, bool is_vex, u8 map, u8 pp, int W, int L,
                         u8 op, int reg, int vvvv, const mem_op_t *m)
{
    if (is_vex)
    {
        emit_vex_rm(a, map, pp, W, L, op, reg, vvvv, m);
    }
    else
    {
        emit_sse_rm(a, pp, map, W, op, reg, m);
    }
}

static bool _expect_comma_next(asm_lex_t *l)
{
    if (!next_tok(l) || l->tok[0] != ',')
    {
        return false;
    }
    return next_tok(l);
}

#define SIMD_VEX_ONLY   0x01
#define SIMD_SSE_ONLY   0x02
#define SIMD_UNARY      0x04
#define SIMD_IMM8       0x08
#define SIMD_YMM_ONLY   0x10
#define SIMD_XMM_SRC    0x20

typedef struct {
    const char *base_mnem;
    u8          pp;
    u8          mm;
    u8          opc;
    u8          flags;
} simd_desc_t;

static bool _asm_simd(const char *mnem, asm_lex_t *l, asmb_t *a, compiler_ctx_t *cc, bool *matched)
{
    *matched = false;
    bool is_vex = (mnem[0] == 'v');
    const char *base = is_vex ? (mnem + 1) : mnem;

    /* ---- movd / movq / vmovd / vmovq ---- */
    if (strcmp(base, "movd") == 0 || strcmp(base, "movq") == 0)
    {
        *matched = true;
        bool is_q = (base[3] == 'q');
        int W = is_q ? 1 : 0;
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
            int sx = parse_vec_reg(l->tok, 'x');
            if (sx < 0)
            {
                return false;
            }
            u8 op = is_q ? 0xD6 : 0x7E;
            emit_simd_rm(a, is_vex, 1, 1, 0, 0, op, sx, 0, &m);
            return true;
        }
        int dx = parse_vec_reg(l->tok, 'x');
        if (dx >= 0)
        {
            if (!_expect_comma_next(l))
            {
                return false;
            }
            consume_size_kw(l);
            if (parse_mem(cc, l->tok, &m))
            {
                emit_simd_rm(a, is_vex, 1, is_q ? 2 : 1, 0, 0,
                             is_q ? 0x7E : 0x6E, dx, 0, &m);
                return true;
            }
            int sx = parse_vec_reg(l->tok, 'x');
            if (sx >= 0 && is_q)
            {
                emit_simd_rr(a, is_vex, 1, 2, 0, 0, 0x7E, dx, 0, sx);
                return true;
            }
            bool g64 = false;
            int g = parse_gpr(l->tok, &g64);
            if (g < 0)
            {
                return false;
            }
            emit_simd_rr(a, is_vex, 1, 1, W, 0, 0x6E, dx, 0, g);
            return true;
        }
        bool dg64 = false;
        int dg = parse_gpr(l->tok, &dg64);
        if (dg < 0 || !_expect_comma_next(l))
        {
            return false;
        }
        int sx = parse_vec_reg(l->tok, 'x');
        if (sx < 0)
        {
            return false;
        }
        emit_simd_rr(a, is_vex, 1, 1, W, 0, 0x7E, sx, 0, dg);
        return true;
    }

    /* ---- movmskps / vmovmskps r32|r64, xmm|ymm ---- */
    if (strcmp(base, "movmskps") == 0)
    {
        *matched = true;
        if (!next_tok(l))
        {
            return false;
        }
        bool dg64 = false;
        int dg = parse_gpr(l->tok, &dg64);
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
        emit_simd_rr(a, is_vex, 1, 0, 0, is_ymm ? 1 : 0, 0x50, dg, 0, sv);
        return true;
    }

    /* ---- SSE2 / AVX load-store moves ---- */
    {
        typedef struct { const char *name; u8 pp; u8 ld; u8 st; } mv_t;
        static const mv_t mvs[] = {
            { "movups",  0, 0x10, 0x11 },
            { "movaps",  0, 0x28, 0x29 },
            { "movdqu",  2, 0x6F, 0x7F },
            { "movdqa",  1, 0x6F, 0x7F },
            { "movntdq", 1, 0x00, 0xE7 },
            { "movntps", 0, 0x00, 0x2B },
            { "movss",   2, 0x10, 0x11 },
            { "movsd",   3, 0x10, 0x11 },
        };
        for (u32 i = 0; i < sizeof(mvs) / sizeof(mvs[0]); i++)
        {
            if (strcmp(base, mvs[i].name) != 0)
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
                if (sv < 0 || (!is_vex && is_ymm))
                {
                    return false;
                }
                emit_simd_rm(a, is_vex, 1, mvs[i].pp, 0, is_ymm ? 1 : 0, mvs[i].st, sv, 0, &m);
                return true;
            }
            if (mvs[i].ld == 0)
            {
                return false;
            }
            bool d_ymm = false;
            int dv = parse_vreg(l->tok, &d_ymm);
            if (dv < 0 || (!is_vex && d_ymm) || !_expect_comma_next(l))
            {
                return false;
            }
            consume_size_kw(l);
            if (parse_mem(cc, l->tok, &m))
            {
                emit_simd_rm(a, is_vex, 1, mvs[i].pp, 0, d_ymm ? 1 : 0, mvs[i].ld, dv, 0, &m);
                return true;
            }
            bool s_ymm = false;
            int sv = parse_vreg(l->tok, &s_ymm);
            if (sv < 0 || s_ymm != d_ymm)
            {
                return false;
            }
            /* 3-op vmovss/vmovsd xmm, xmm, xmm */
            if (is_vex && (strcmp(base, "movss") == 0 || strcmp(base, "movsd") == 0))
            {
                if (!d_ymm && next_tok(l) && l->tok[0] == ',')
                {
                    if (!next_tok(l))
                    {
                        return false;
                    }
                    int s2 = parse_vec_reg(l->tok, 'x');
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
            emit_simd_rr(a, is_vex, 1, mvs[i].pp, 0, d_ymm ? 1 : 0, mvs[i].ld, dv, 0, sv);
            return true;
        }
    }

    /* ---- SSE2 / VEX packed dword shifts: (v)pslld / (v)psrld / (v)psrad ---- */
    if (strcmp(base, "pslld") == 0 || strcmp(base, "psrld") == 0 || strcmp(base, "psrad") == 0)
    {
        *matched = true;
        u8 ext = (base[2] == 'l') ? 6 : (base[3] == 'l') ? 2 : 4;
        u8 rop = (base[2] == 'l') ? 0xF2 : (base[3] == 'l') ? 0xD2 : 0xE2;
        if (!next_tok(l))
        {
            return false;
        }
        bool d_ymm = false;
        int dv = parse_vreg(l->tok, &d_ymm);
        if (dv < 0 || (!is_vex && d_ymm) || !_expect_comma_next(l))
        {
            return false;
        }
        int sv = dv;
        if (is_vex)
        {
            bool s_ymm = false;
            sv = parse_vreg(l->tok, &s_ymm);
            if (sv < 0 || s_ymm != d_ymm || !_expect_comma_next(l))
            {
                return false;
            }
        }
        consume_size_kw(l);
        mem_op_t m;
        if (parse_mem(cc, l->tok, &m))
        {
            emit_simd_rm(a, is_vex, 1, 1, 0, d_ymm ? 1 : 0, rop, dv, sv, &m);
            return true;
        }
        int cx = parse_vec_reg(l->tok, 'x');
        if (cx >= 0)
        {
            emit_simd_rr(a, is_vex, 1, 1, 0, d_ymm ? 1 : 0, rop, dv, sv, cx);
            return true;
        }
        i64 imm = 0;
        if (!parse_imm(l->tok, &imm))
        {
            return false;
        }
        emit_simd_rr(a, is_vex, 1, 1, 0, d_ymm ? 1 : 0, 0x72, (int)ext, dv, sv);
        ab_emit(a, (u8)imm);
        return true;
    }

    /* ---- Special VEX-only forms with bespoke operand layouts ---- */
    if (is_vex)
    {
        /* vextractf128 xmm|m128, ymm, imm8 */
        if (strcmp(base, "extractf128") == 0)
        {
            *matched = true;
            if (!next_tok(l)) { return false; }
            consume_size_kw(l);
            mem_op_t m;
            bool is_mem = parse_mem(cc, l->tok, &m);
            int dx = -1;
            if (!is_mem)
            {
                dx = parse_vec_reg(l->tok, 'x');
                if (dx < 0) { return false; }
            }
            if (!_expect_comma_next(l)) { return false; }
            int sy = parse_vec_reg(l->tok, 'y');
            if (sy < 0 || !_expect_comma_next(l)) { return false; }
            i64 imm = 0;
            if (!parse_imm(l->tok, &imm)) { return false; }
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

        /* vinsertf128 ymm, ymm, xmm|m128, imm8 */
        if (strcmp(base, "insertf128") == 0)
        {
            *matched = true;
            if (!next_tok(l)) { return false; }
            int dy = parse_vec_reg(l->tok, 'y');
            if (dy < 0 || !_expect_comma_next(l)) { return false; }
            int s1 = parse_vec_reg(l->tok, 'y');
            if (s1 < 0 || !_expect_comma_next(l)) { return false; }
            consume_size_kw(l);
            mem_op_t m;
            bool is_mem = parse_mem(cc, l->tok, &m);
            int s2 = -1;
            if (!is_mem)
            {
                s2 = parse_vec_reg(l->tok, 'x');
                if (s2 < 0) { return false; }
            }
            if (!_expect_comma_next(l)) { return false; }
            i64 imm = 0;
            if (!parse_imm(l->tok, &imm)) { return false; }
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

        /* vpgatherdd vreg, [base+vreg*scale+disp], vreg */
        if (strcmp(base, "pgatherdd") == 0)
        {
            *matched = true;
            if (!next_tok(l)) { return false; }
            bool d_ymm = false;
            int dv = parse_vreg(l->tok, &d_ymm);
            if (dv < 0 || !_expect_comma_next(l)) { return false; }
            consume_size_kw(l);
            mem_op_t m;
            if (!parse_mem(cc, l->tok, &m)) { return false; }
            if (d_ymm ? !m.vsib_ymm : !m.vsib_xmm) { return false; }
            if (!_expect_comma_next(l)) { return false; }
            bool m_ymm = false;
            int mv = parse_vreg(l->tok, &m_ymm);
            if (mv < 0 || m_ymm != d_ymm) { return false; }
            if (dv == m.idx || dv == mv || m.idx == mv)
            {
                lang_error(cc, "asm: vpgatherdd requires 3 distinct vector registers");
                return false;
            }
            emit_vex_rm(a, 2, 1, 0, d_ymm ? 1 : 0, 0x90, dv, mv, &m);
            return true;
        }

        /* vblendvps / vpblendvb vreg, vreg, vreg/m, vreg */
        if (strcmp(base, "blendvps") == 0 || strcmp(base, "pblendvb") == 0)
        {
            *matched = true;
            u8 op = (base[0] == 'b') ? 0x4A : 0x4C;
            if (!next_tok(l)) { return false; }
            bool d_ymm = false;
            int dv = parse_vreg(l->tok, &d_ymm);
            if (dv < 0 || !_expect_comma_next(l)) { return false; }
            bool s1_ymm = false;
            int s1 = parse_vreg(l->tok, &s1_ymm);
            if (s1 < 0 || s1_ymm != d_ymm || !_expect_comma_next(l)) { return false; }
            consume_size_kw(l);
            mem_op_t m;
            bool is_mem = parse_mem(cc, l->tok, &m);
            int s2 = -1;
            if (!is_mem)
            {
                bool s2_ymm = false;
                s2 = parse_vreg(l->tok, &s2_ymm);
                if (s2 < 0 || s2_ymm != d_ymm) { return false; }
            }
            if (!_expect_comma_next(l)) { return false; }
            bool m_ymm = false;
            int mv = parse_vreg(l->tok, &m_ymm);
            if (mv < 0 || m_ymm != d_ymm) { return false; }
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
    }

    /* ---- Unified SSE2 / SSE4.1 / AVX / AVX2 / FMA3 descriptor table ---- */
    static const simd_desc_t simd_descs[] = {
        /* Broadcast / unary / convert (2-op in both SSE and VEX) */
        { "broadcastss", 1, 2, 0x18, SIMD_VEX_ONLY | SIMD_UNARY | SIMD_XMM_SRC },
        { "pbroadcastd", 1, 2, 0x58, SIMD_VEX_ONLY | SIMD_UNARY | SIMD_XMM_SRC },
        { "sqrtps",      0, 1, 0x51, SIMD_UNARY },
        { "rsqrtps",     0, 1, 0x52, SIMD_UNARY },
        { "rcpps",       0, 1, 0x53, SIMD_UNARY },
        { "cvtdq2ps",    0, 1, 0x5B, SIMD_UNARY },
        { "cvttps2dq",   2, 1, 0x5B, SIMD_UNARY },
        { "cvtps2dq",    1, 1, 0x5B, SIMD_UNARY },

        /* Unary + imm8 */
        { "roundps",     1, 3, 0x08, SIMD_UNARY | SIMD_IMM8 },
        { "pshufd",      1, 1, 0x70, SIMD_UNARY | SIMD_IMM8 },
        { "permilps",    1, 3, 0x04, SIMD_VEX_ONLY | SIMD_UNARY | SIMD_IMM8 },

        /* Binary (2-op SSE, 3-op VEX) + imm8 */
        { "cmpps",       0, 1, 0xC2, SIMD_IMM8 },
        { "shufps",      0, 1, 0xC6, SIMD_IMM8 },
        { "perm2f128",   1, 3, 0x06, SIMD_VEX_ONLY | SIMD_IMM8 | SIMD_YMM_ONLY },

        /* Binary ALU (2-op SSE, 3-op VEX) */
        { "addps",       0, 1, 0x58, 0 }, { "subps",       0, 1, 0x5C, 0 },
        { "mulps",       0, 1, 0x59, 0 }, { "divps",       0, 1, 0x5E, 0 },
        { "minps",       0, 1, 0x5D, 0 }, { "maxps",       0, 1, 0x5F, 0 },
        { "andps",       0, 1, 0x54, 0 }, { "andnps",      0, 1, 0x55, 0 },
        { "orps",        0, 1, 0x56, 0 }, { "xorps",       0, 1, 0x57, 0 },
        { "unpcklps",    0, 1, 0x14, 0 }, { "unpckhps",    0, 1, 0x15, 0 },
        { "movhlps",     0, 1, 0x12, 0 }, { "movlhps",     0, 1, 0x16, 0 },
        { "paddd",       1, 1, 0xFE, 0 }, { "psubd",       1, 1, 0xFA, 0 },
        { "pmulld",      1, 2, 0x40, 0 }, { "pminsd",      1, 2, 0x39, 0 },
        { "pmaxsd",      1, 2, 0x3D, 0 }, { "pcmpgtd",     1, 1, 0x66, 0 },
        { "pcmpeqd",     1, 1, 0x76, 0 }, { "pand",        1, 1, 0xDB, 0 },
        { "pandn",       1, 1, 0xDF, 0 }, { "por",         1, 1, 0xEB, 0 },
        { "pxor",        1, 1, 0xEF, 0 }, { "punpckldq",   1, 1, 0x62, 0 },
        { "punpckhdq",   1, 1, 0x6A, 0 }, { "packusdw",    1, 2, 0x2B, 0 },
        { "packuswb",    1, 1, 0x67, 0 },

        /* AVX2 variable shifts & FMA3 (VEX-only 3-op) */
        { "psllvd",      1, 2, 0x47, SIMD_VEX_ONLY },
        { "psrlvd",      1, 2, 0x45, SIMD_VEX_ONLY },
        { "psravd",      1, 2, 0x46, SIMD_VEX_ONLY },
        { "fmadd132ps",  1, 2, 0x98, SIMD_VEX_ONLY },
        { "fmadd213ps",  1, 2, 0xA8, SIMD_VEX_ONLY },
        { "fmadd231ps",  1, 2, 0xB8, SIMD_VEX_ONLY },
        { "fmsub132ps",  1, 2, 0x9A, SIMD_VEX_ONLY },
        { "fmsub213ps",  1, 2, 0xAA, SIMD_VEX_ONLY },
        { "fmsub231ps",  1, 2, 0xBA, SIMD_VEX_ONLY },
        { "fnmadd132ps", 1, 2, 0x9C, SIMD_VEX_ONLY },
        { "fnmadd213ps", 1, 2, 0xAC, SIMD_VEX_ONLY },
        { "fnmadd231ps", 1, 2, 0xBC, SIMD_VEX_ONLY },

        /* Legacy scalar single-precision SSE (SSE-only 2-op) */
        { "addss",       2, 1, 0x58, SIMD_SSE_ONLY },
        { "subss",       2, 1, 0x5C, SIMD_SSE_ONLY },
        { "mulss",       2, 1, 0x59, SIMD_SSE_ONLY },
        { "divss",       2, 1, 0x5E, SIMD_SSE_ONLY },
    };

    for (u32 i = 0; i < sizeof(simd_descs) / sizeof(simd_descs[0]); i++)
    {
        const simd_desc_t *d = &simd_descs[i];
        if (strcmp(base, d->base_mnem) != 0)
        {
            continue;
        }
        if (((d->flags & SIMD_VEX_ONLY) && !is_vex)
            || ((d->flags & SIMD_SSE_ONLY) && is_vex))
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
        if (dv < 0 || (!is_vex && d_ymm)
            || ((d->flags & SIMD_YMM_ONLY) && !d_ymm)
            || !_expect_comma_next(l))
        {
            return false;
        }
        int s1 = 0;
        if (is_vex && !(d->flags & SIMD_UNARY))
        {
            bool s1_ymm = false;
            s1 = parse_vreg(l->tok, &s1_ymm);
            if (s1 < 0 || s1_ymm != d_ymm || !_expect_comma_next(l))
            {
                return false;
            }
        }
        consume_size_kw(l);
        mem_op_t m;
        bool is_mem = parse_mem(cc, l->tok, &m);
        int s2 = -1;
        if (!is_mem)
        {
            bool s2_ymm = false;
            s2 = parse_vreg(l->tok, &s2_ymm);
            if (s2 < 0)
            {
                return false;
            }
            if ((d->flags & SIMD_XMM_SRC) ? s2_ymm : (s2_ymm != d_ymm))
            {
                return false;
            }
        }
        i64 imm = 0;
        if (d->flags & SIMD_IMM8)
        {
            if (!_expect_comma_next(l) || !parse_imm(l->tok, &imm))
            {
                return false;
            }
        }
        if (is_mem)
        {
            emit_simd_rm(a, is_vex, d->mm, d->pp, 0, d_ymm ? 1 : 0, d->opc, dv, s1, &m);
        }
        else
        {
            emit_simd_rr(a, is_vex, d->mm, d->pp, 0, d_ymm ? 1 : 0, d->opc, dv, s1, s2);
        }
        if (d->flags & SIMD_IMM8)
        {
            ab_emit(a, (u8)imm);
        }
        return true;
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

    /* --- Zero-operand instructions (scalar + SIMD / fence) --- */
    {
        static const struct { const char *mnem; u8 len; u8 bytes[3]; } zero_ops[] = {
            { "sfence",     3, { 0x0F, 0xAE, 0xF8 } },
            { "lfence",     3, { 0x0F, 0xAE, 0xE8 } },
            { "mfence",     3, { 0x0F, 0xAE, 0xF0 } },
            { "vzeroupper", 3, { 0xC5, 0xF8, 0x77 } },
            { "vzeroall",   3, { 0xC5, 0xFC, 0x77 } },
            { "nop",        1, { 0x90 } },
            { "ret",        1, { 0xC3 } },
            { "hlt",        1, { 0xF4 } },
            { "cli",        1, { 0xFA } },
            { "sti",        1, { 0xFB } },
            { "pushf",      1, { 0x9C } },
            { "popf",       1, { 0x9D } },
            { "cld",        1, { 0xFC } },
            { "std",        1, { 0xFD } },
            { "cqo",        2, { 0x48, 0x99 } },
            { "syscall",    2, { 0x0F, 0x05 } },
            { "pause",      2, { 0xF3, 0x90 } },
            { "iretq",      2, { 0x48, 0xCF } },
            { "iret",       2, { 0x48, 0xCF } },
            { "rdmsr",      2, { 0x0F, 0x32 } },
            { "wrmsr",      2, { 0x0F, 0x30 } },
            { "rdtsc",      2, { 0x0F, 0x31 } },
            { "swapgs",     3, { 0x0F, 0x01, 0xF8 } },
        };
        for (u32 i = 0; i < sizeof(zero_ops) / sizeof(zero_ops[0]); i++)
        {
            if (strcmp(mnem, zero_ops[i].mnem) == 0)
            {
                for (u8 b = 0; b < zero_ops[i].len; b++)
                {
                    ab_emit(a, zero_ops[i].bytes[b]);
                }
                return true;
            }
        }
    }

    /* --- SIMD (SSE2 / SSE4.1 / AVX / AVX2 / FMA3) --- */
    {
        bool simd_matched = false;
        bool simd_ok = _asm_simd(mnem, l, a, cc, &simd_matched);
        if (simd_matched)
        {
            return simd_ok;
        }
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
    if (strcmp(mnem, "push") == 0 || strcmp(mnem, "pop") == 0)
    {
        u8 base_op = (mnem[1] == 'u') ? 0x50 : 0x58;
        if (!next_tok(l)) { return false; }
        int r = parse_reg64(l->tok);
        if (r < 0) { return false; }
        if (r >= 8) { ab_emit(a, 0x41); }
        ab_emit(a, (u8)(base_op + (r & 7)));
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
            bool is64 = false;
            int src = parse_gpr(l->tok, &is64);
            if (src < 0) { return false; }
            emit_mem_op_w(a, is64, 0x89, src, &m, 0, 0);
            return true;
        }

        bool is64 = false;
        int dst = parse_gpr(l->tok, &is64);
        if (dst < 0) { return false; }
        next_tok(l); /* comma */
        if (!next_tok(l)) { return false; }
        consume_size_kw(l);

        if (parse_mem(cc, l->tok, &m))
        {
            emit_mem_op_w(a, is64, 0x8B, dst, &m, 0, 0);
            return true;
        }

        bool src64 = false;
        int src = parse_gpr(l->tok, &src64);
        if (src >= 0)
        {
            if (src64 != is64) { return false; }
            emit_rr_w(a, is64, 0x89, dst, src);
            return true;
        }

        i64 val;
        if (!parse_imm(l->tok, &val)) { return false; }
        if (!is64)
        {
            emit_rex_opt(a, false, false, false, dst >= 8);
            ab_emit(a, (u8)(0xB8 + (dst & 7)));
            ab_emit32(a, (u32)val);
        }
        else if (val >= -2147483648LL && val <= 2147483647LL)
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
        emit_rr_w(a, true, 0x87, dst, src);
        return true;
    }

    /* --- Two-operand ALU: add/or/adc/sbb/and/sub/xor/cmp (shared g_x86_alu_names) --- */
    {
        int alu = parse_name_tbl(mnem, g_x86_alu_names, 8);
        if (alu >= 0)
        {
            u8 rr_op = (u8)((alu << 3) | 1);
            u8 imm_ext = (u8)alu;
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
                    emit_mem_op_w(a, true, rr_op, src, &m, 0, 0);
                }
                else
                {
                    i64 val;
                    if (!parse_imm(l->tok, &val)) { return false; }
                    if (val >= -128 && val <= 127)
                    {
                        emit_mem_op_w(a, true, 0x83, imm_ext, &m, 0, 0);
                        ab_emit(a, (u8)(i8)val);
                    }
                    else
                    {
                        emit_mem_op_w(a, true, 0x81, imm_ext, &m, 0, 0);
                        ab_emit32(a, (u32)(i32)val);
                    }
                }
                return true;
            }

            bool is64 = false;
            int dst = parse_gpr(l->tok, &is64);
            if (dst < 0) { return false; }
            next_tok(l);
            if (!next_tok(l)) { return false; }
            consume_size_kw(l);

            if (parse_mem(cc, l->tok, &m))
            {
                emit_mem_op_w(a, is64, (u8)(rr_op + 2), dst, &m, 0, 0);
                return true;
            }

            bool src64 = false;
            int src = parse_gpr(l->tok, &src64);
            if (src >= 0)
            {
                if (src64 != is64) { return false; }
                emit_rr_w(a, is64, rr_op, dst, src);
                return true;
            }

            i64 val;
            if (!parse_imm(l->tok, &val)) { return false; }
            emit_rex_opt(a, is64, false, false, dst >= 8);
            if (val >= -128 && val <= 127)
            {
                ab_emit(a, 0x83);
                ab_emit(a, (u8)(0xC0 | (imm_ext << 3) | (dst & 7)));
                ab_emit(a, (u8)(i8)val);
            }
            else
            {
                ab_emit(a, 0x81);
                ab_emit(a, (u8)(0xC0 | (imm_ext << 3) | (dst & 7)));
                ab_emit32(a, (u32)(i32)val);
            }
            return true;
        }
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
            emit_mem_op_w(a, true, unary_ops[i].op, unary_ops[i].ext, &um, 0, 0);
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
            emit_mem_op_w(a, true, 0xAF, dst, &m, &pfx, 1);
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
                emit_mem_op_w(a, true, 0xD3, ext, &m, 0, 0);
            }
            else
            {
                i64 val;
                if (!parse_imm(l->tok, &val)) { return false; }
                emit_mem_op_w(a, true, 0xC1, ext, &m, 0, 0);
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
        emit_mem_op_w(a, true, 0x8D, dst, &m, 0, 0);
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
            emit_mem_op_w(a, true, 0xF7, 0, &m, 0, 0);
            ab_emit32(a, (u32)(i32)val);
            return true;
        }
        bool is64 = false;
        int dst = parse_gpr(l->tok, &is64);
        if (dst < 0) { return false; }
        next_tok(l);
        if (!next_tok(l)) { return false; }
        bool src64 = false;
        int src = parse_gpr(l->tok, &src64);
        if (src >= 0)
        {
            if (src64 != is64) { return false; }
            emit_rr_w(a, is64, 0x85, dst, src);
        }
        else
        {
            i64 val;
            if (!parse_imm(l->tok, &val)) { return false; }
            emit_rex_opt(a, is64, false, false, dst >= 8);
            ab_emit(a, 0xF7);
            ab_emit(a, (u8)(0xC0 | (dst & 7)));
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

        int size = 1;
        if (strcmp(l->tok, "byte") == 0)       { size = 1; if (!next_tok(l)) { return false; } }
        else if (strcmp(l->tok, "word") == 0)   { size = 2; if (!next_tok(l)) { return false; } }
        else if (strcmp(l->tok, "dword") == 0)  { size = 4; if (!next_tok(l)) { return false; } }

        bool has_0f = is_zx || (size != 4);
        u8 op = is_zx ? ((size == 2) ? 0xB7 : 0xB6)
                      : ((size == 4) ? 0x63 : ((size == 2) ? 0xBF : 0xBE));
        u8 pfx = 0x0F;

        mem_op_t m;
        if (parse_mem(cc, l->tok, &m))
        {
            emit_mem_op_w(a, true, op, dst, &m, &pfx, has_0f ? 1 : 0);
        }
        else
        {
            int src = parse_reg64(l->tok);
            if (src < 0) { return false; }
            ab_emit(a, rex_w(dst >= 8, src >= 8));
            if (has_0f) { ab_emit(a, 0x0F); }
            ab_emit(a, op);
            ab_emit(a, (u8)(0xC0 | ((dst & 7) << 3) | (src & 7)));
        }
        return true;
    }

    /* --- call / jmp reg or label --- */
    if (strcmp(mnem, "call") == 0 || strcmp(mnem, "jmp") == 0)
    {
        bool is_call = (mnem[0] == 'c');
        if (!next_tok(l)) { return false; }
        int r = parse_reg64(l->tok);
        if (r >= 0)
        {
            if (r >= 8) { ab_emit(a, 0x41); }
            ab_emit(a, 0xFF);
            ab_emit(a, (u8)((is_call ? 0xD0 : 0xE0) | (r & 7)));
            return true;
        }
        ab_emit(a, is_call ? 0xE8 : 0xE9);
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

    /* --- cmpxchg / xadd [mem]|reg, reg --- */
    if (strcmp(mnem, "cmpxchg") == 0 || strcmp(mnem, "xadd") == 0)
    {
        u8 op = (mnem[0] == 'c') ? 0xB1 : 0xC1;
        if (!next_tok(l)) { return false; }
        mem_op_t m;
        if (parse_mem(cc, l->tok, &m))
        {
            next_tok(l);
            if (!next_tok(l)) { return false; }
            int src = parse_reg64(l->tok);
            if (src < 0) { return false; }
            u8 pfx = 0x0F;
            emit_mem_op_w(a, true, op, src, &m, &pfx, 1);
            return true;
        }
        int dst = parse_reg64(l->tok);
        if (dst < 0) { return false; }
        next_tok(l);
        if (!next_tok(l)) { return false; }
        int src = parse_reg64(l->tok);
        if (src < 0) { return false; }
        ab_emit(a, rex_w(src >= 8, dst >= 8));
        ab_emit(a, 0x0F); ab_emit(a, op);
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

        skip_to_eol(&l);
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

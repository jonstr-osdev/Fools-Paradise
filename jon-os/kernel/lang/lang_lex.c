/*************************************************************************************//*
/
/ JON-STR 03-13-2026
/  - Single-pass lexer with include stack -- TempleOS Lex() model
/  - lex() sets cc->token, cc->token_val, cc->cur_str, cc->hash_entry
/  - Keywords resolved via hash_find(HTT_KEYWORD) -- no linear scan
/
*//*************************************************************************************/

#include "lang/lang.h"
#include "stdlib/stdlib.h"
#include "stdlib/string.h"
#include "fs/fpfs.h"
#include "task/task.h"

/* ==== inline ctype (freestanding -- no libc) ==== */

static inline bool _is_alpha(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

static inline bool _is_digit(char c)
{
    return c >= '0' && c <= '9';
}

static inline bool _is_alnum(char c)
{
    return _is_alpha(c) || _is_digit(c);
}

static inline bool _is_xdigit(char c)
{
    return _is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static inline int _hex_val(char c)
{
    if (c >= '0' && c <= '9')
    {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f')
    {
        return c - 'a' + 10;
    }
    return c - 'A' + 10;
}

/* ==== Character helpers ==== */

static inline char _peek(compiler_ctx_t *cc)
{
    return *cc->pos;
}

static inline char _advance(compiler_ctx_t *cc)
{
    char c = *cc->pos++;
    if (c == '\n')
    {
        cc->line_num++;
    }
    return c;
}

/* ==== Include stack ==== */

bool lex_include_str(compiler_ctx_t *cc, const char *filename, char *src)
{
    if (!src)
    {
        return false;
    }
    include_stk_t *frame = (include_stk_t *)malloc(sizeof(include_stk_t));
    if (!frame)
    {
        return false;
    }
    frame->src      = cc->src;
    frame->pos      = cc->pos;
    frame->filename = cc->filename;
    frame->line_num = cc->line_num;
    frame->own_src  = cc->own_src;
    frame->next     = cc->include_stk;
    cc->include_stk = frame;

    char *start = src;
    /* Skip UTF-8 BOM if present without shifting base pointer needed by free() */
    if ((u8)start[0] == 0xEF && (u8)start[1] == 0xBB && (u8)start[2] == 0xBF)
    {
        start += 3;
    }

    cc->src      = src;
    cc->pos      = start;
    cc->filename = (char *)filename;
    cc->line_num = 1;
    cc->own_src  = false;
    return true;
}

static bool _lex_file_pop(compiler_ctx_t *cc)
{
    include_stk_t *frame = cc->include_stk;
    if (!frame)
    {
        return false;
    }
    if (cc->own_src && cc->src)
    {
        free(cc->src);
    }
    cc->src         = frame->src;
    cc->pos         = frame->pos;
    cc->filename    = frame->filename;
    cc->line_num    = frame->line_num;
    cc->own_src     = frame->own_src;
    cc->include_stk = frame->next;
    free(frame);
    return true;
}

static void _build_include_path(compiler_ctx_t *cc, const char *fname,
                                char *out, u32 out_sz)
{
    u32 out_i = 0;

    if (!fname || out_sz == 0)
    {
        return;
    }

    if (fname[0] == '/')
    {
        strncpy(out, fname, out_sz - 1);
        out[out_sz - 1] = '\0';
        return;
    }

    i32 last_slash = -1;
    if (cc->filename)
    {
        for (u32 i = 0; cc->filename[i]; i++)
        {
            if (cc->filename[i] == '/')
            {
                last_slash = (i32)i;
            }
        }

        if (last_slash >= 0)
        {
            for (i32 i = 0; i <= last_slash && out_i < out_sz - 1; i++)
            {
                out[out_i++] = cc->filename[i];
            }
        }
    }

    /* Interactive prompts ("<fool>") and CWD-launched files have no '/';
       resolve relative includes against task_current()->cwd_path. */
    if (last_slash < 0)
    {
        task_t *tsk = task_current();
        if (tsk && tsk->cwd_path[0])
        {
            const char *cwd = tsk->cwd_path;
            while (*cwd && out_i < out_sz - 1)
            {
                out[out_i++] = *cwd++;
            }
            if (out_i > 0 && out[out_i - 1] != '/' && out_i < out_sz - 1)
            {
                out[out_i++] = '/';
            }
        }
    }

    for (u32 i = 0; fname[i] && out_i < out_sz - 1; i++)
    {
        out[out_i++] = fname[i];
    }

    out[out_i] = '\0';
}

static void _push_include_file(compiler_ctx_t *cc, const char *fname)
{
    char path[256];
    fpfs_dirent_t ent;
    const fpfs_super_t *sb;

    _build_include_path(cc, fname, path, sizeof(path));

    sb = fpfs_get_super();
    if (!sb)
    {
        lang_error(cc, "#include: FPFS not mounted");
        return;
    }

    if (fpfs_resolve_path(path, sb->root_dir_lba, sb->root_dir_secs, &ent) < 0)
    {
        lang_error(cc, "#include: file not found: %s", path);
        return;
    }

    if (ent.flags & FPFS_FLAG_DIR)
    {
        lang_error(cc, "#include: path is a directory: %s", path);
        return;
    }

    char *fbuf = (char *)malloc(ent.size + 1);
    if (!fbuf)
    {
        lang_error(cc, "#include: out of memory: %s", path);
        return;
    }

    if (fpfs_read(&ent, fbuf, ent.size) < 0)
    {
        free(fbuf);
        lang_error(cc, "#include: read failed: %s", path);
        return;
    }

    fbuf[ent.size] = '\0';

    u32 plen = (u32)strlen(path);
    char *saved_name = (char *)malloc(plen + 1);
    if (!saved_name)
    {
        free(fbuf);
        lang_error(cc, "#include: out of memory: %s", path);
        return;
    }
    memcpy(saved_name, path, plen + 1);

    if (!lex_include_str(cc, saved_name, fbuf))
    {
        free(saved_name);
        free(fbuf);
        lang_error(cc, "#include: out of memory: %s", path);
        return;
    }
    cc->own_src = true;
}

/* ==== Whitespace and comment skipping ==== */

static void _skip_ws(compiler_ctx_t *cc)
{
    for (;;)
    {
        char c = _peek(cc);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
        {
            if (c == '\n')
            {
                /* Non-doc line break clears accumulated doc comment */
                if (cc->doc_buf_len > 0)
                {
                    /* Only clear if next non-ws char is not '/' (another comment) */
                    char *peek_pos = cc->pos + 1;
                    while (*peek_pos == ' ' || *peek_pos == '\t' || *peek_pos == '\r')
                    {
                        peek_pos++;
                    }
                    if (*peek_pos == '\n' || *peek_pos == '\0')
                    {
                        cc->doc_buf_len = 0;
                    }
                }
            }
            _advance(cc);
            continue;
        }
        if (c == '/' && cc->pos[1] == '/')
        {
            /* Check for //# doc comment */
            if (cc->pos[2] == '#')
            {
                cc->pos += 3;
                /* Skip optional leading space */
                if (*cc->pos == ' ')
                {
                    cc->pos++;
                }
                /* Append this line to doc_buf */
                if (cc->doc_buf_len > 0 && cc->doc_buf_len < sizeof(cc->doc_buf) - 1)
                {
                    cc->doc_buf[cc->doc_buf_len++] = '\n';
                }
                while (*cc->pos && *cc->pos != '\n')
                {
                    if (cc->doc_buf_len < sizeof(cc->doc_buf) - 1)
                    {
                        cc->doc_buf[cc->doc_buf_len++] = *cc->pos;
                    }
                    cc->pos++;
                }
                continue;
            }
            /* Regular // comment */
            cc->pos += 2;
            while (*cc->pos && *cc->pos != '\n')
            {
                cc->pos++;
            }
            continue;
        }
        if (c == '/' && cc->pos[1] == '*')
        {
            cc->pos += 2;
            while (*cc->pos)
            {
                if (cc->pos[0] == '*' && cc->pos[1] == '/')
                {
                    cc->pos += 2;
                    break;
                }
                if (*cc->pos == '\n')
                {
                    cc->line_num++;
                }
                cc->pos++;
            }
            continue;
        }
        break;
    }
}

/* ==== String escape processing ==== */

static char _escape_char(char c)
{
    switch (c)
    {
    case 'n':  return '\n';
    case 't':  return '\t';
    case 'r':  return '\r';
    case 'b':  return '\b';
    case 'a':  return '\a';
    case 'f':  return '\f';
    case 'v':  return '\v';
    case '\\': return '\\';
    case '\'': return '\'';
    case '"':  return '"';
    case '0':  return '\0';
    default:   return c;
    }
}

/* ==== Float fractional part (after dot consumed) ==== */

static void _lex_float_frac(compiler_ctx_t *cc, f64 fval)
{
    f64 frac = 0.1;
    while (_is_digit(_peek(cc)))
    {
        fval += (_peek(cc) - '0') * frac;
        frac *= 0.1;
        cc->pos++;
    }
    if (_peek(cc) == 'e' || _peek(cc) == 'E')
    {
        cc->pos++;
        int exp_sign = 1;
        if (_peek(cc) == '+' || _peek(cc) == '-')
        {
            if (_peek(cc) == '-')
            {
                exp_sign = -1;
            }
            cc->pos++;
        }
        int exp_val = 0;
        while (_is_digit(_peek(cc)))
        {
            exp_val = exp_val * 10 + (_peek(cc) - '0');
            cc->pos++;
        }
        f64 mul = 1.0;
        for (int i = 0; i < exp_val; i++)
        {
            mul *= 10.0;
        }
        if (exp_sign < 0)
        {
            fval /= mul;
        }
        else
        {
            fval *= mul;
        }
    }
    bool is_f32 = false;
    if (_peek(cc) == 'f' || _peek(cc) == 'F')
    {
        is_f32 = true;
        cc->pos++;
    }
    if (is_f32)
    {
        union { f32 f; u32 u; } uf;
        uf.f = (f32)fval;
        cc->token = TOK_FLOAT32_LIT;
        cc->token_val.int_val = (i64)(u64)uf.u;
    }
    else
    {
        cc->token = TOK_FLOAT_LIT;
        cc->token_val.float_val = fval;
    }
}

/* ==== Number parsing ==== */

static void _lex_number(compiler_ctx_t *cc)
{
    char c = _peek(cc);
    u64 val = 0;

    /* hex */
    if (c == '0' && (cc->pos[1] == 'x' || cc->pos[1] == 'X'))
    {
        cc->pos += 2;
        while (_is_xdigit(_peek(cc)) || _peek(cc) == '_')
        {
            if (_peek(cc) != '_')
            {
                val = val * 16 + (u64)_hex_val(_peek(cc));
            }
            cc->pos++;
        }
        cc->token = TOK_INT_LIT;
        cc->token_val.int_val = (i64)val;
        return;
    }

    /* binary */
    if (c == '0' && (cc->pos[1] == 'b' || cc->pos[1] == 'B'))
    {
        cc->pos += 2;
        while (_peek(cc) == '0' || _peek(cc) == '1' || _peek(cc) == '_')
        {
            if (_peek(cc) != '_')
            {
                val = val * 2 + (u64)(_peek(cc) - '0');
            }
            cc->pos++;
        }
        cc->token = TOK_INT_LIT;
        cc->token_val.int_val = (i64)val;
        return;
    }

    /* decimal */
    while (_is_digit(_peek(cc)) || _peek(cc) == '_')
    {
        if (_peek(cc) != '_')
        {
            val = val * 10 + (u64)(_peek(cc) - '0');
        }
        cc->pos++;
    }

    /* float: digits followed by '.' (but not '..') or exponent 'e'/'E' */
    if (_peek(cc) == '.' && cc->pos[1] != '.')
    {
        cc->pos++;
        _lex_float_frac(cc, (f64)val);
        return;
    }
    if (_peek(cc) == 'e' || _peek(cc) == 'E')
    {
        _lex_float_frac(cc, (f64)val);
        return;
    }

    /* skip type suffix (u8, i64, etc.) */
    if (_peek(cc) == 'u' || _peek(cc) == 'i')
    {
        cc->pos++;
        while (_is_digit(_peek(cc)))
        {
            cc->pos++;
        }
    }

    cc->token = TOK_INT_LIT;
    cc->token_val.int_val = (i64)val;
}

/* ==== String literal ==== */

static void _lex_string(compiler_ctx_t *cc)
{
    cc->pos++;  /* skip opening " */
    char *buf = cc->cur_str_buf;
    u32 len = 0;
    u32 max = sizeof(cc->cur_str_buf) - 1;

    while (*cc->pos && *cc->pos != '"')
    {
        if (*cc->pos == '\n')
        {
            lang_error(cc, "unterminated string literal");
            cc->token = TOK_ERROR;
            return;
        }
        if (*cc->pos == '\\' && cc->pos[1])
        {
            cc->pos++;
            if (*cc->pos == 'x' && _is_xdigit(cc->pos[1]))
            {
                cc->pos++;
                int v = _hex_val(*cc->pos++);
                if (_is_xdigit(*cc->pos))
                {
                    v = v * 16 + _hex_val(*cc->pos++);
                }
                if (len < max)
                {
                    buf[len++] = (char)v;
                }
            }
            else
            {
                if (len < max)
                {
                    buf[len++] = _escape_char(*cc->pos);
                }
                cc->pos++;
            }
        }
        else
        {
            if (len < max)
            {
                buf[len++] = *cc->pos;
            }
            cc->pos++;
        }
    }

    if (*cc->pos == '"')
    {
        cc->pos++;  /* skip closing " */
    }

    buf[len] = '\0';
    cc->cur_str = buf;
    cc->token = TOK_STR_LIT;
}

/* ==== Char literal ==== */

static void _lex_char(compiler_ctx_t *cc)
{
    cc->pos++;  /* skip opening ' */
    i64 val = 0;

    if (*cc->pos == '\\' && cc->pos[1])
    {
        cc->pos++;
        if (*cc->pos == 'x' && _is_xdigit(cc->pos[1]))
        {
            cc->pos++;
            val = _hex_val(*cc->pos++);
            if (_is_xdigit(*cc->pos))
            {
                val = val * 16 + _hex_val(*cc->pos++);
            }
        }
        else
        {
            val = _escape_char(*cc->pos++);
        }
    }
    else if (*cc->pos)
    {
        val = *cc->pos++;
    }

    if (*cc->pos == '\'')
    {
        cc->pos++;
    }
    else
    {
        lang_error(cc, "unterminated character literal");
    }

    cc->token = TOK_CHAR_LIT;
    cc->token_val.int_val = val;
}

/* ==== Preprocessor conditional helpers ==== */

/* Skip forward to matching #else or #endif, respecting nesting.
 * Returns true if stopped at #else, false if hit #endif or EOF. */
static bool _skip_cond_block(compiler_ctx_t *cc)
{
    u32 depth = 1;
    while (*cc->pos)
    {
        if (*cc->pos == '\n')
        {
            cc->line_num++;
        }
        if (*cc->pos != '#')
        {
            cc->pos++;
            continue;
        }
        cc->pos++;
        while (*cc->pos == ' ' || *cc->pos == '\t')
        {
            cc->pos++;
        }
        char *ds = cc->pos;
        while (_is_alpha(*cc->pos))
        {
            cc->pos++;
        }
        u32 dl = (u32)(cc->pos - ds);
        if ((dl == 5 && memcmp(ds, "ifdef", 5) == 0) ||
            (dl == 6 && memcmp(ds, "ifndef", 6) == 0) ||
            (dl == 2 && memcmp(ds, "if", 2) == 0))
        {
            depth++;
        }
        else if (dl == 5 && memcmp(ds, "endif", 5) == 0)
        {
            depth--;
            if (depth == 0)
            {
                while (*cc->pos && *cc->pos != '\n')
                {
                    cc->pos++;
                }
                return false;
            }
        }
        else if (dl == 4 && memcmp(ds, "else", 4) == 0 && depth == 1)
        {
            while (*cc->pos && *cc->pos != '\n')
            {
                cc->pos++;
            }
            return true;
        }
    }
    return false;
}

/* Skip forward to matching #endif only */
static void _skip_to_endif(compiler_ctx_t *cc)
{
    u32 depth = 1;
    while (*cc->pos)
    {
        if (*cc->pos == '\n')
        {
            cc->line_num++;
        }
        if (*cc->pos != '#')
        {
            cc->pos++;
            continue;
        }
        cc->pos++;
        while (*cc->pos == ' ' || *cc->pos == '\t')
        {
            cc->pos++;
        }
        char *ds = cc->pos;
        while (_is_alpha(*cc->pos))
        {
            cc->pos++;
        }
        u32 dl = (u32)(cc->pos - ds);
        if ((dl == 5 && memcmp(ds, "ifdef", 5) == 0) ||
            (dl == 6 && memcmp(ds, "ifndef", 6) == 0) ||
            (dl == 2 && memcmp(ds, "if", 2) == 0))
        {
            depth++;
        }
        else if (dl == 5 && memcmp(ds, "endif", 5) == 0)
        {
            depth--;
            if (depth == 0)
            {
                while (*cc->pos && *cc->pos != '\n')
                {
                    cc->pos++;
                }
                return;
            }
        }
    }
}

/* ==== Preprocessor ==== */

static bool _pp_is_defined(compiler_ctx_t *cc, const char *name)
{
    return hash_find(name, cc->global_syms, 0xFFFFFFFF) != (0);
}

static void _lex_preproc(compiler_ctx_t *cc)
{
    cc->pos++;  /* skip '#' */
    _skip_ws(cc);

    /* read directive name */
    char *dstart = cc->pos;
    while (_is_alpha(_peek(cc)))
    {
        cc->pos++;
    }
    u32 dlen = (u32)(cc->pos - dstart);

    if (dlen == 7 && memcmp(dstart, "include", 7) == 0)
    {
        _skip_ws(cc);
        if (_peek(cc) == '"')
        {
            cc->pos++;
            char fname[128];
            u32 fi = 0;
            while (*cc->pos && *cc->pos != '"' && fi < sizeof(fname) - 1)
            {
                fname[fi++] = *cc->pos++;
            }
            fname[fi] = '\0';
            if (*cc->pos == '"')
            {
                cc->pos++;
                _push_include_file(cc, fname);
            }
            else
            {
                lang_error(cc, "unterminated #include filename");
            }
        }
        else
        {
            lang_error(cc, "#include expects \"filename\"");
        }
        lex(cc);
        return;
    }

    if (dlen == 6 && memcmp(dstart, "define", 6) == 0)
    {
        _skip_ws(cc);

        /* Read macro name */
        char mname[256];
        u32 ni = 0;
        while (_is_alnum(_peek(cc)) || _peek(cc) == '_')
        {
            if (ni < 255)
            {
                mname[ni++] = *cc->pos;
            }
            cc->pos++;
        }
        mname[ni] = '\0';

        /* Skip spaces/tabs ONLY -- NOT newlines (newline terminates the directive) */
        while (*cc->pos == ' ' || *cc->pos == '\t')
        {
            cc->pos++;
        }

        /* Reject C-style '=' -- #define uses space, not assignment */
        if (*cc->pos == '=')
        {
            lang_error(cc, "#define %s: unexpected '=' -- use '#define NAME value', not '#define NAME = value'", mname);
            while (*cc->pos && *cc->pos != '\n' && *cc->pos != '\r')
            {
                cc->pos++;
            }
            lex(cc);
            return;
        }

        /* Read rest of line as value text */
        char vbuf[256];
        u32 vi = 0;
        while (*cc->pos && *cc->pos != '\n' && *cc->pos != '\r' && vi < 255)
        {
            vbuf[vi++] = *cc->pos++;
        }
        vbuf[vi] = '\0';

        /* Trim trailing whitespace */
        while (vi > 0 && (vbuf[vi - 1] == ' ' || vbuf[vi - 1] == '\t'))
        {
            vbuf[--vi] = '\0';
        }

        /* Evaluate value expression via JIT (handles literals AND expressions) */
        i64 val = 0;
        hash_class_t *expr_class = (0);
        if (vi > 0)
        {
            char *saved_pos = cc->pos;
            include_stk_t *saved_stk = cc->include_stk;
            void *saved_heap = cc->code_heap;
            char *(*saved_pmt)(void *) = cc->pmt_fn;
            bool saved_pmt_eof = cc->pmt_eof;
            cc->pos = vbuf;
            cc->include_stk = (0);
            cc->code_heap = (0);
            cc->pmt_fn = (0);
            cc->pmt_eof = false;

            lex(cc);
            i64 code_sz = 0;
            void *code = lex_expression_to_bin(cc, &code_sz);
            if (code && code_sz > 0)
            {
                expr_class = cc->last_expr_class;
                typedef i64 (*eval_fn)(void);
                val = ((eval_fn)code)();
                free(code);
            }

            cc->pmt_fn = saved_pmt;
            cc->pmt_eof = saved_pmt_eof;
            cc->code_heap = saved_heap;
            cc->include_stk = saved_stk;
            cc->pos = saved_pos;
        }

        /* Register as global variable with constant value */
        hash_glbl_var_t *gv = (hash_glbl_var_t *)calloc(1, sizeof(hash_glbl_var_t));
        if (gv)
        {
            size_t nlen = ni + 1;
            gv->str = (char *)malloc(nlen);
            if (gv->str)
            {
                memcpy(gv->str, mname, nlen);
            }
            gv->var_class = expr_class ? expr_class : type_from_name("i64");
            gv->type = HTT_GLBL_VAR;
            if (gv->var_class && gv->var_class->ptr_stars_cnt == 0
                && gv->var_class->raw_type != RT_F64
                && gv->var_class->raw_type != RT_F32
                && gv->var_class->raw_type != RT_STRUCT)
            {
                gv->type = HTT_GLBL_VAR | HTT_CONST_VAL;
            }
            gv->data_addr = calloc(1, sizeof(i64));
            if (gv->data_addr)
            {
                *((i64 *)gv->data_addr) = val;
            }
            gv->type |= HTT_MACRO;
            hash_add((void *)gv, cc->global_syms);
        }

        lex(cc);
        return;
    }

    if (dlen == 5 && memcmp(dstart, "ifdef", 5) == 0)
    {
        _skip_ws(cc);
        char name[256];
        u32 ni = 0;
        while (_is_alnum(_peek(cc)) || _peek(cc) == '_')
        {
            if (ni < 255)
            {
                name[ni++] = *cc->pos;
            }
            cc->pos++;
        }
        name[ni] = '\0';
        bool defined = _pp_is_defined(cc, name);
        if (!defined)
        {
            _skip_cond_block(cc);
        }
        lex(cc);
        return;
    }

    if (dlen == 6 && memcmp(dstart, "ifndef", 6) == 0)
    {
        _skip_ws(cc);
        char name[256];
        u32 ni = 0;
        while (_is_alnum(_peek(cc)) || _peek(cc) == '_')
        {
            if (ni < 255)
            {
                name[ni++] = *cc->pos;
            }
            cc->pos++;
        }
        name[ni] = '\0';
        /* Top-level file include guards in child tasks (e.g. Paradise F4/F5 on a
           preloaded library) should only check the child's own local table so
           editing and running the file itself actually compiles it. */
        bool defined;
        if (!cc->include_stk && !cc->pmt_fn && cc->line_num <= 5 &&
            cc->global_syms && cc->global_syms->parent)
        {
            defined = hash_find_local(name, cc->global_syms, 0xFFFFFFFF) != (0);
        }
        else
        {
            defined = _pp_is_defined(cc, name);
        }
        if (defined)
        {
            _skip_cond_block(cc);
        }
        lex(cc);
        return;
    }

    if (dlen == 4 && memcmp(dstart, "else", 4) == 0)
    {
        _skip_to_endif(cc);
        lex(cc);
        return;
    }

    if (dlen == 5 && memcmp(dstart, "endif", 5) == 0)
    {
        lex(cc);
        return;
    }

    if (dlen == 5 && memcmp(dstart, "undef", 5) == 0)
    {
        _skip_ws(cc);
        char name[256];
        u32 ni = 0;
        while (_is_alnum(_peek(cc)) || _peek(cc) == '_')
        {
            if (ni < 255)
            {
                name[ni++] = *cc->pos;
            }
            cc->pos++;
        }
        name[ni] = '\0';
        hash_undef(name, cc->global_syms);
        lex(cc);
        return;
    }

    if (dlen == 2 && memcmp(dstart, "if", 2) == 0)
    {
        _skip_ws(cc);

        /* Copy rest of line into temp buffer, resolving defined(X) → 1/0 */
        char *line_start = cc->pos;
        char *line_end = line_start;
        while (*line_end && *line_end != '\n' && *line_end != '\r')
        {
            line_end++;
        }
        i64 line_len = line_end - line_start;
        char *buf = (char *)malloc((size_t)(line_len + 16));
        if (!buf)
        {
            while (*cc->pos && *cc->pos != '\n')
            {
                cc->pos++;
            }
            lex(cc);
            return;
        }
        char *dst = buf;
        char *src = line_start;
        while (src < line_end)
        {
            if (line_end - src >= 7 && memcmp(src, "defined", 7) == 0
                && (src + 7 >= line_end || !(_is_alnum(src[7]) || src[7] == '_')))
            {
                src += 7;
                while (src < line_end && (*src == ' ' || *src == '\t'))
                {
                    src++;
                }
                bool paren = false;
                if (src < line_end && *src == '(')
                {
                    src++;
                    paren = true;
                }
                while (src < line_end && (*src == ' ' || *src == '\t'))
                {
                    src++;
                }
                char dname[256];
                u32 di = 0;
                while (src < line_end && (_is_alnum(*src) || *src == '_'))
                {
                    if (di < 255)
                    {
                        dname[di++] = *src;
                    }
                    src++;
                }
                dname[di] = '\0';
                if (paren)
                {
                    while (src < line_end && (*src == ' ' || *src == '\t'))
                    {
                        src++;
                    }
                    if (src < line_end && *src == ')')
                    {
                        src++;
                    }
                }
                bool exists = _pp_is_defined(cc, dname);
                *dst++ = exists ? '1' : '0';
            }
            else
            {
                *dst++ = *src++;
            }
        }
        *dst = '\0';

        /* Temporarily redirect lexer to temp buffer */
        include_stk_t *saved_stk = cc->include_stk;
        void *saved_heap = cc->code_heap;
        char *(*saved_pmt)(void *) = cc->pmt_fn;
        bool saved_pmt_eof = cc->pmt_eof;
        cc->pos = buf;
        cc->include_stk = (0);
        cc->code_heap = (0);
        cc->pmt_fn = (0);
        cc->pmt_eof = false;

        lex(cc);
        i64 code_sz = 0;
        void *code = lex_expression_to_bin(cc, &code_sz);
        i64 result = 0;
        if (code && code_sz > 0)
        {
            typedef i64 (*eval_fn)(void);
            result = ((eval_fn)code)();
            free(code);
        }

        cc->pmt_fn = saved_pmt;
        cc->pmt_eof = saved_pmt_eof;
        cc->code_heap = saved_heap;
        cc->include_stk = saved_stk;
        cc->pos = line_end;
        free(buf);

        if (!result)
        {
            _skip_cond_block(cc);
        }
        lex(cc);
        return;
    }

    /* skip unknown directives to end of line */
    lang_warn(cc, "preprocessor directive not yet implemented");
    while (*cc->pos && *cc->pos != '\n')
    {
        cc->pos++;
    }
    lex(cc);
}

/* ==== Identifier / keyword ==== */

static void _lex_ident(compiler_ctx_t *cc)
{
    char *start = cc->pos;
    while (_is_alnum(_peek(cc)) || _peek(cc) == '_')
    {
        cc->pos++;
    }
    u32 len = (u32)(cc->pos - start);
    if (len >= sizeof(cc->cur_str_buf))
    {
        len = sizeof(cc->cur_str_buf) - 1;
    }
    memcpy(cc->cur_str_buf, start, len);
    cc->cur_str_buf[len] = '\0';
    cc->cur_str = cc->cur_str_buf;

    /* keyword lookup via hash table */
    hash_entry_t *he = (hash_entry_t *)hash_find(cc->cur_str_buf,
                                                  cc->global_syms,
                                                  HTT_KEYWORD);
    if (he)
    {
        cc->hash_entry = he;
        /* keyword token ID stored in bits 16..31 of type field */
        cc->token = (tok_kind_t)((he->type >> 16) & 0xFFFF);
        return;
    }

    /* check for type / function / variable / define in hash table */
    he = (hash_entry_t *)_ns_find(cc, cc->cur_str_buf,
                                  HTT_INTERNAL_TYPE | HTT_CLASS | HTT_FUN |
                                  HTT_GLBL_VAR | HTT_DEFINE_STR);
    cc->hash_entry = he;
    cc->token = TOK_IDENT;
}

/* ==== Main lex() ==== */

void lex(compiler_ctx_t *cc)
{
    cc->hash_entry = (0);

    for (;;)
    {
        _skip_ws(cc);

        if (*cc->pos == '\0')
        {
            /* Never pop an #include frame during speculative lookahead (no_pmt > 0),
               otherwise restoring save_pos would dangle into a freed source buffer. */
            if (cc->no_pmt == 0 && _lex_file_pop(cc))
            {
                continue;
            }
            if (cc->pmt_fn)
            {
                if (cc->error_cnt > 0 || cc->no_pmt > 0)
                {
                    cc->token = TOK_EOF;
                    return;
                }
                char *buf = cc->pmt_fn(cc->pmt_userdata);
                if (cc->pmt_cancelled)
                {
                    if (buf)
                    {
                        free(buf);
                    }
                    cc->pmt_cancelled = false;
                    cc->error_cnt++;
                    cc->token = TOK_EOF;
                    return;
                }
                if (!buf)
                {
                    cc->pmt_eof = true;
                    cc->token = TOK_EOF;
                    return;
                }
                if (cc->pmt_buf)
                {
                    free(cc->pmt_buf);
                }
                cc->pmt_buf = buf;
                cc->src = buf;
                cc->pos = buf;
                cc->line_num = 1;
                continue;
            }
            cc->pmt_eof = true;
            cc->token = TOK_EOF;
            return;
        }

        char c = _peek(cc);

        /* Identifiers and keywords */
        if (_is_alpha(c) || c == '_')
        {
            _lex_ident(cc);
            return;
        }

        /* Number literals */
        if (_is_digit(c))
        {
            _lex_number(cc);
            return;
        }

        /* String literals */
        if (c == '"')
        {
            _lex_string(cc);
            return;
        }

        /* Char literals */
        if (c == '\'')
        {
            _lex_char(cc);
            return;
        }

        /* Preprocessor directives */
        if (c == '#')
        {
            _lex_preproc(cc);
            return;
        }

        /* Operators and punctuation */
        _advance(cc);

        switch (c)
        {
        case '(': cc->token = TOK_LPAREN;    return;
        case ')': cc->token = TOK_RPAREN;    return;
        case '{': cc->token = TOK_LBRACE;    return;
        case '}': cc->token = TOK_RBRACE;    return;
        case '[': cc->token = TOK_LBRACKET;  return;
        case ']': cc->token = TOK_RBRACKET;  return;
        case ';': cc->token = TOK_SEMICOLON; return;
        case ',': cc->token = TOK_COMMA;     return;
        case ':':
            if (_peek(cc) == ':')
            {
                _advance(cc);
                cc->token = TOK_SCOPE;
                return;
            }
            cc->token = TOK_COLON;
            return;
        case '?': cc->token = TOK_QUESTION;  return;
        case '~': cc->token = TOK_TILDE;     return;

        case '.':
            if (_peek(cc) == '.')
            {
                _advance(cc);
                if (_peek(cc) == '.')
                {
                    _advance(cc);
                    cc->token = TOK_ELLIPSIS;
                    return;
                }
                cc->token = TOK_DOTDOT;
                return;
            }
            if (_is_digit(_peek(cc)))
            {
                _lex_float_frac(cc, 0.0);
                return;
            }
            cc->token = TOK_DOT;
            return;

        case '+':
            if (_peek(cc) == '+')
            {
                _advance(cc);
                cc->token = TOK_PLUSPLUS;
                return;
            }
            if (_peek(cc) == '=')
            {
                _advance(cc);
                cc->token = TOK_PLUS_ASSIGN;
                return;
            }
            cc->token = TOK_PLUS;
            return;

        case '-':
            if (_peek(cc) == '-')
            {
                _advance(cc);
                cc->token = TOK_MINUSMINUS;
                return;
            }
            if (_peek(cc) == '>')
            {
                _advance(cc);
                cc->token = TOK_ARROW;
                return;
            }
            if (_peek(cc) == '=')
            {
                _advance(cc);
                cc->token = TOK_MINUS_ASSIGN;
                return;
            }
            cc->token = TOK_MINUS;
            return;

        case '*':
            if (_peek(cc) == '=')
            {
                _advance(cc);
                cc->token = TOK_STAR_ASSIGN;
                return;
            }
            cc->token = TOK_STAR;
            return;

        case '/':
            if (_peek(cc) == '=')
            {
                _advance(cc);
                cc->token = TOK_SLASH_ASSIGN;
                return;
            }
            cc->token = TOK_SLASH;
            return;

        case '%':
            if (_peek(cc) == '=')
            {
                _advance(cc);
                cc->token = TOK_PERCENT_ASSIGN;
                return;
            }
            cc->token = TOK_PERCENT;
            return;

        case '&':
            if (_peek(cc) == '&')
            {
                _advance(cc);
                cc->token = TOK_AND;
                return;
            }
            if (_peek(cc) == '=')
            {
                _advance(cc);
                cc->token = TOK_AMP_ASSIGN;
                return;
            }
            cc->token = TOK_AMP;
            return;

        case '|':
            if (_peek(cc) == '|')
            {
                _advance(cc);
                cc->token = TOK_OR;
                return;
            }
            if (_peek(cc) == '=')
            {
                _advance(cc);
                cc->token = TOK_PIPE_ASSIGN;
                return;
            }
            cc->token = TOK_PIPE;
            return;

        case '^':
            if (_peek(cc) == '=')
            {
                _advance(cc);
                cc->token = TOK_CARET_ASSIGN;
                return;
            }
            cc->token = TOK_CARET;
            return;

        case '!':
            if (_peek(cc) == '=')
            {
                _advance(cc);
                cc->token = TOK_NE;
                return;
            }
            cc->token = TOK_BANG;
            return;

        case '=':
            if (_peek(cc) == '=')
            {
                _advance(cc);
                cc->token = TOK_EQ;
                return;
            }
            cc->token = TOK_ASSIGN;
            return;

        case '<':
            if (_peek(cc) == '<')
            {
                _advance(cc);
                if (_peek(cc) == '=')
                {
                    _advance(cc);
                    cc->token = TOK_SHL_ASSIGN;
                    return;
                }
                cc->token = TOK_SHL;
                return;
            }
            if (_peek(cc) == '=')
            {
                _advance(cc);
                cc->token = TOK_LE;
                return;
            }
            cc->token = TOK_LT;
            return;

        case '>':
            if (_peek(cc) == '>')
            {
                _advance(cc);
                if (_peek(cc) == '=')
                {
                    _advance(cc);
                    cc->token = TOK_SHR_ASSIGN;
                    return;
                }
                cc->token = TOK_SHR;
                return;
            }
            if (_peek(cc) == '=')
            {
                _advance(cc);
                cc->token = TOK_GE;
                return;
            }
            cc->token = TOK_GT;
            return;

        default:
            lang_error(cc, "unexpected character '%c' (0x%x)", c, (u32)(u8)c);
            cc->token = TOK_ERROR;
            return;
        }
    }
}

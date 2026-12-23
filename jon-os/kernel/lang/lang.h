/*************************************************************************************//*
/
/ JON-STR 03-13-2026
/  - "Parse. Emit. Execute. Repeat."
/  - TempleOS-style single-pass JIT compiler -- master header
/
*//*************************************************************************************/

#ifndef LANG_H
#define LANG_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdarg.h>
#include "sys/hook.h"

/* ---- integer shorthands (compiler subsystem) ---- */
typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t   i8;
typedef int16_t  i16;
typedef int32_t  i32;
typedef int64_t  i64;
typedef float    f32;
typedef double   f64;

/* ---- forward declarations ---- */
typedef struct compiler_ctx  compiler_ctx_t;
typedef struct ic_node       ic_node_t;
typedef struct hash_entry    hash_entry_t;
typedef struct hash_class    hash_class_t;
typedef struct hash_fun      hash_fun_t;
typedef struct hash_glbl_var hash_glbl_var_t;
typedef struct hash_table    hash_table_t;
typedef struct member_lst    member_lst_t;
typedef struct include_stk   include_stk_t;
typedef struct code_misc     code_misc_t;
typedef struct ic_ctx_stk    ic_ctx_stk_t;
typedef struct array_dim     array_dim_t;
typedef struct jit_module    jit_module_t;

/* ==== Token enum ==== */

typedef enum {
    TOK_EOF = 0,
    TOK_ERROR,

    /* Literals */
    TOK_INT_LIT,
    TOK_FLOAT_LIT,
    TOK_FLOAT32_LIT,
    TOK_STR_LIT,
    TOK_CHAR_LIT,

    /* Identifiers and keywords */
    TOK_IDENT,
    TOK_KW_RETURN,
    TOK_KW_IF,
    TOK_KW_ELSE,
    TOK_KW_WHILE,
    TOK_KW_FOR,
    TOK_KW_DO,
    TOK_KW_SWITCH,
    TOK_KW_CASE,
    TOK_KW_DEFAULT,
    TOK_KW_BREAK,
    TOK_KW_CONTINUE,
    TOK_KW_GOTO,
    TOK_KW_STRUCT,
    TOK_KW_UNION,
    TOK_KW_ENUM,
    TOK_KW_ASM,
    TOK_KW_UNSAFE,
    TOK_KW_TRUE,
    TOK_KW_FALSE,
    TOK_KW_NULLPTR,
    TOK_KW_CONST,
    TOK_KW_SIZEOF,
    TOK_KW_EXTERN,
    TOK_KW_TYPEDEF,
    TOK_KW_STATIC,
    TOK_KW_VOLATILE,
    TOK_KW_INLINE,
    TOK_KW_NULL,
    TOK_KW_NAMESPACE,
    TOK_KW_USING,

    /* Type keywords */
    TOK_KW_VOID,
    TOK_KW_U8,
    TOK_KW_U16,
    TOK_KW_U32,
    TOK_KW_U64,
    TOK_KW_I8,
    TOK_KW_I16,
    TOK_KW_I32,
    TOK_KW_I64,
    TOK_KW_F32,
    TOK_KW_F64,
    TOK_KW_BOOL,

    /* Punctuation */
    TOK_LPAREN,
    TOK_RPAREN,
    TOK_LBRACE,
    TOK_RBRACE,
    TOK_LBRACKET,
    TOK_RBRACKET,
    TOK_SEMICOLON,
    TOK_COMMA,
    TOK_DOT,
    TOK_DOTDOT,
    TOK_COLON,
    TOK_SCOPE,

    /* Operators */
    TOK_PLUS,
    TOK_MINUS,
    TOK_STAR,
    TOK_SLASH,
    TOK_PERCENT,
    TOK_AMP,
    TOK_PIPE,
    TOK_CARET,
    TOK_TILDE,
    TOK_BANG,
    TOK_LT,
    TOK_GT,
    TOK_LE,
    TOK_GE,
    TOK_EQ,
    TOK_NE,
    TOK_AND,
    TOK_OR,
    TOK_SHL,
    TOK_SHR,
    TOK_ASSIGN,
    TOK_PLUS_ASSIGN,
    TOK_MINUS_ASSIGN,
    TOK_STAR_ASSIGN,
    TOK_SLASH_ASSIGN,
    TOK_PERCENT_ASSIGN,
    TOK_AMP_ASSIGN,
    TOK_PIPE_ASSIGN,
    TOK_CARET_ASSIGN,
    TOK_SHL_ASSIGN,
    TOK_SHR_ASSIGN,
    TOK_QUESTION,
    TOK_HASH,
    TOK_ARROW,
    TOK_PLUSPLUS,
    TOK_MINUSMINUS,
    TOK_ELLIPSIS,
    TOK_KW_VA_ARG,
    TOK_KW_VA_START,
    TOK_KW_BLOB,

    TOK_COUNT
} tok_kind_t;

/* ==== IC opcode enum ==== */

typedef enum {
    IC_END = 0,

    /* Function frame */
    IC_ENTER,
    IC_LEAVE,
    IC_RET,
    IC_RETURN_VAL,
    IC_RETURN_VAL2,
    IC_SRET_COPY,

    /* Load/Store */
    IC_IMM_I64,
    IC_IMM_F64,
    IC_IMM_F32,
    IC_STR_CONST,
    IC_LOAD_LOCAL,
    IC_LOAD_GLOBAL,
    IC_STORE_LOCAL,
    IC_STORE_GLOBAL,
    IC_LEA_LOCAL,
    IC_LEA_GLOBAL,

    /* Arithmetic */
    IC_ADD,
    IC_SUB,
    IC_MUL,
    IC_DIV,
    IC_MOD,
    IC_SHL,
    IC_SHR,
    IC_AND,
    IC_OR,
    IC_XOR,
    IC_NOT,
    IC_NEG,
    IC_LNOT,

    /* Comparison */
    IC_EQ,
    IC_NE,
    IC_LT,
    IC_GT,
    IC_LE,
    IC_GE,
    IC_AND_AND,
    IC_OR_OR,

    /* Assignment */
    IC_ASSIGN,
    IC_ADD_EQU,
    IC_SUB_EQU,
    IC_MUL_EQU,
    IC_DIV_EQU,
    IC_MOD_EQU,
    IC_AND_EQU,
    IC_OR_EQU,
    IC_XOR_EQU,
    IC_SHL_EQU,
    IC_SHR_EQU,

    /* Unary modify */
    IC_PP_,
    IC_MM_,
    IC__PP,
    IC__MM,
    IC_LOCAL_PP_,
    IC_LOCAL_MM_,
    IC_LOCAL__PP,
    IC_LOCAL__MM,

    /* Dereference / Address */
    IC_DEREF,
    IC_ADDR,
    IC_SIZEOF,

    /* Control flow */
    IC_JMP,
    IC_JZ,
    IC_JNZ,
    IC_LABEL,

    /* Function calls */
    IC_CALL,
    IC_CALL_C,
    IC_CALL_INDIRECT,
    IC_CALL_INDIRECT2,
    IC_CALL_EXTERN,
    IC_PUSH_ARG,
    IC_LOAD_ARG,

    /* Type operations */
    IC_TYPECAST,
    IC_NOP1,

    /* Stack manipulation */
    IC_DUP,
    IC_POP,

    /* Inline assembly */
    IC_ASM,

    /* Variadic support */
    IC_VA_START,
    IC_VA_ARG,
    IC_VA_LIST_PTR,

    /* Member access */
    IC_MEMBER,

    /* Expression end (TempleOS IC_END_EXP) -- marks result unused */
    IC_END_EXP,

    /* Computed jump table for dense switch */
    IC_SWITCH_TABLE,

    IC_OPCODE_COUNT
} ic_opcode_t;

/* ==== Raw type enum ==== */

typedef enum {
    RT_VOID = 0,
    RT_I8,
    RT_U8,
    RT_I16,
    RT_U16,
    RT_I32,
    RT_U32,
    RT_I64,
    RT_U64,
    RT_F32,
    RT_F64,
    RT_BOOL,
    RT_STRUCT,
} raw_type_t;

/* ==== Hash table type flags (HTT_*) -- matches TempleOS KernelA.HH ==== */

#define HTT_DEFINE_STR    0x0004
#define HTT_GLBL_VAR     0x0008
#define HTT_CLASS         0x0010
#define HTT_INTERNAL_TYPE 0x0020
#define HTT_FUN           0x0040
#define HTT_KEYWORD       0x0200
#define HTT_CONST_VAL     0x0400
#define HTT_MACRO         0x0800    /* introduced by #define */

/* ==== IC flags ==== */

#define ICF_RES_NOT_USED  0x0001
#define ICF_RES_TO_INT    0x0002
#define ICF_POP_CMP       0x0004
#define ICF_LBL_PLACED    0x0008

/* ==== Compiler context flags ==== */

#define CCF_HAS_RETURN    0x0001
#define CCF_UNSAFE        0x0002
#define CCF_DEBUG         0x0004
#define CCF_LIVE          0x0008
#define CCF_HOTPATCH      0x0010

/* ==== Parser cmp_flags (TempleOS PrsStmt model) ==== */

#define CMPF_PRS_SEMICOLON 0x0001

/* ==== Function / storage prefix flags ==== */

#define Cf_EXTERN         0x0001    /* forward declaration (body not yet compiled) */
#define Ff_DOT_DOT_DOT   0x0002    /* variadic function (...) */
#define Ff_C_IMPORT      0x0004    /* imported kernel C symbol (SysV C ABI) */
#define Ff_INLINEABLE    0x0008    /* small leaf function eligible for call-site inlining */
#define Ff_NO_SIG        0x0010    /* C import without explicit signature */
#define Ff_FORCE_INLINE  0x0020    /* 'inline' keyword -- higher cap, allowed under CCF_LIVE */

/* ==== Member list flags ==== */

#define MLF_DFT_AVAILABLE 0x0001
#define MLF_STATIC        0x0002
#define MLF_FUN           0x0004
#define MLF_PARAM         0x0008
#define MLF_DFT_OWNED     0x0010

/* ==== Code misc types ==== */

#define CMT_LABEL         0
#define CMT_GOTO_LABEL    1
#define CMT_CASE_LABEL    2

/* ==== Array dimension ==== */

#define ARRAY_MAX_DIMS  8

struct array_dim {
    u32 sizes[ARRAY_MAX_DIMS];
    u32 cnt;
};

/* ==== Debug metadata (WP-1: preserved after codegen for debugger) ==== */

typedef struct debug_var {
    char         *name;
    hash_class_t *var_class;
    i64           rbp_offset;
    i64           size;
    u32           flags;          /* MLF_PARAM, MLF_STATIC, etc. */
    void         *static_data;    /* non-NULL when MLF_STATIC */
    array_dim_t   dim;            /* array dimensions (dim.cnt > 0 for arrays) */
    u32           decl_line;      /* 1-based declaration line */
    u32           scope_end_line; /* 1-based closing '}' line (0 = end of function) */
} debug_var_t;

typedef struct debug_info {
    debug_var_t  *vars;
    u32           var_count;
    u32           first_line;
    u32           last_line;
} debug_info_t;

/* ==== Debug probe map (WP-2: PC-to-source mapping) ==== */

typedef struct debug_probe {
    u32  source_line;
    u32  func_seq;
} debug_probe_t;

typedef struct probe_map {
    debug_probe_t *probes;
    u32            count;
    u32            capacity;
} probe_map_t;

/* ==== Statement map (R1: INT3 breakpoints -- metadata only, no code emission) ==== */

typedef struct stmt_entry {
    u64  code_addr;
    u32  source_line;
    u32  func_seq;
    u8   retired;
} stmt_entry_t;

typedef struct stmt_map {
    stmt_entry_t *entries;
    u32           count;
    u32           capacity;
} stmt_map_t;

/* ==== Source location ==== */

typedef struct {
    const char *file;
    u32         line;
    u32         col;
} lang_loc_t;

/* ==== Token value union ==== */

typedef union {
    i64   int_val;
    f64   float_val;
    char *str_val;
} token_val_t;

/* ==== Include stack (lexer) ==== */

struct include_stk {
    include_stk_t *next;
    char          *src;
    char          *pos;
    char          *filename;
    u32            line_num;
    u32            src_len;
    bool           own_src;
};

/* ==== IC node -- doubly-linked list, NOT an AST ==== */

struct ic_node {
    ic_node_t    *next;
    ic_node_t    *prev;
    u16           ic_code;
    u16           ic_precedence;
    i64           ic_data;
    hash_class_t *ic_class;
    u32           ic_flags;
    u32           ic_line;
};

/* ==== Switch jump table descriptor (stored in IC_SWITCH_TABLE ic_data) ==== */

typedef struct {
    i64           min_val;        /* smallest case value */
    u32           table_size;     /* max_val - min_val + 1 */
    ic_node_t    *default_label;  /* default label (or lb_end if no default) */
    ic_node_t   **labels;         /* [table_size] label ptrs indexed by (val - min_val) */
    i32           table_code_off; /* codebuf offset of table entries (set by codegen) */
    i32           default_patch;  /* codebuf patch offset for ja-default (set by codegen) */
} switch_table_t;

/* ==== IC context stack (for ic_push / ic_pop) ==== */

struct ic_ctx_stk {
    ic_ctx_stk_t *next;
    ic_node_t     head;
};

/* ==== Code misc (labels, gotos, case labels) ==== */

struct code_misc {
    code_misc_t *next;
    u32          type;
    i64          addr;
    i64          val;
    char        *str;
};

/*
 * ==== Hash table symbol structs ====
 *
 * All share the same prefix at offset 0: {next, str, type, seq}
 * so casting any derivative to hash_entry_t* is safe for generic
 * hash table operations (add, find, iterate, forget).
 */

struct hash_entry {
    hash_entry_t *next;
    char         *str;
    u64           type;
    u32           seq;
    u32           src_line;   /* source line of definition (0 = unknown) */
    const char   *src_file;   /* source filename (NULL = C import / unknown) */
};

struct hash_fun {
    hash_entry_t *next;     /* same offset as hash_entry_t */
    char         *str;
    u64           type;     /* HTT_FUN | flags */
    u32           seq;
    u32           src_line;
    const char   *src_file;
    u32           flags;    /* Cf_EXTERN, Ff_DOT_DOT_DOT */
    void         *exe_addr;
    u32           code_size;    /* size of emitted x86-64 machine code in bytes */
    hash_class_t *return_class;
    member_lst_t *member_lst;
    u32           arg_cnt;
    i64           size;     /* local frame size (bytes below RBP) */
    u32           use_cnt;
    i32           va_save_off;  /* frame offset of 48-byte register save area */
    i32           va_pos_off;   /* frame offset of __va_pos counter */
    debug_info_t *dbg;          /* debug metadata -- locals info (only if CCF_DEBUG) */
    char         *doc;          /* //#  doc comment (NULL = none) */
    u32          *label_offsets; /* code offsets of IC_LABEL targets (for disasm) */
    u32           label_count;  /* number of entries in label_offsets */
    ic_node_t    *inline_body;  /* saved IC body nodes for call-site inlining */
    u16           inline_body_cnt; /* number of saved body IC nodes */
    i64           inline_frame; /* callee frame size (bytes below RBP) */
    u32          *reloc_offsets; /* AOT: code offsets of embedded absolute addresses */
    u32           reloc_count;  /* AOT: number of reloc entries */
};

struct hash_glbl_var {
    hash_entry_t *next;
    char         *str;
    u64           type;     /* HTT_GLBL_VAR */
    u32           seq;
    u32           src_line;
    const char   *src_file;
    hash_class_t *var_class;
    void         *data_addr;
    u32           dim_cnt;
    char         *doc;          /* //# doc comment (NULL = none) */
};

struct hash_class {
    hash_entry_t *next;
    char         *str;
    u64           type;     /* HTT_CLASS | HTT_INTERNAL_TYPE */
    u32           seq;
    u32           src_line;
    const char   *src_file;
    u32           flags;    /* Cf_EXTERN (forward decl) */
    i64           size;
    member_lst_t *member_lst;
    u32           member_cnt;
    hash_class_t *base_class;
    u32           ptr_stars_cnt;
    u8            raw_type;
    char         *doc;          /* //# doc comment (NULL = none) */
};

/* ==== Member list (params, locals, struct fields) ==== */

struct member_lst {
    member_lst_t *next;
    char         *str;
    hash_class_t *member_class;
    i64           offset;
    i64           size;
    i64           dft_val;      /* default value (raw i64, eagerly evaluated) */
    u32           flags;        /* MLF_DFT_AVAILABLE, MLF_STATIC, MLF_FUN */
    u32           use_cnt;
    void         *static_data;
    hash_fun_t   *fun_ptr;
    array_dim_t   dim;
    u32           decl_line;
    u32           scope_end_line;
};

/* ==== Hash table ==== */

#define HTF_RESIZABLE   0x0001u

struct hash_table {
    hash_entry_t **buckets;
    hash_entry_t  *retired;     /* still referenced by existing JIT code */
    u64            mask;        /* bucket_count - 1 (power of 2) */
    u32            count;
    u32            next_seq;
    hash_table_t  *parent;      /* parent table for lookup chain (NULL = root) */
    void          *owner_heap;  /* optional heap_t * owning buckets for safe rehash */
    u32            flags;       /* HTF_* flags (stack-staged tables leave 0) */
};

/* ==== Compiler context ==== */

#define CUR_STR_BUF_SIZE  256

struct compiler_ctx {
    /* Lexer state */
    tok_kind_t      token;
    token_val_t     token_val;
    char           *cur_str;
    hash_entry_t   *hash_entry;
    char           *src;
    char           *pos;
    char           *filename;
    include_stk_t  *include_stk;
    u32             line_num;
    char            cur_str_buf[CUR_STR_BUF_SIZE];

    /* IC emission */
    ic_node_t       ic_head;
    ic_ctx_stk_t   *ic_stk;

    /* Symbol table -- ONE hash table for everything */
    hash_table_t   *global_syms;
    hash_fun_t     *cur_fun;
    member_lst_t   *local_vars;
    i64             frame_min_offset;  /* lowest stack offset allocated for locals */
    i32             sret_buf_offset;   /* rbp offset of hidden sret pointer save slot (0 = not sret) */

    /* Compilation state */
    code_misc_t    *lb_leave;
    code_misc_t    *goto_labels;
    ic_node_t      *lb_break;
    ic_node_t      *lb_continue;
    void           *active_switch;
    u32             flags;
    u32             lock_cnt;
    bool            want_lvalue;
    bool            no_bare_call;      /* suppress bare call inside '&fn' */
    bool            own_src;           /* cc->src heap-allocated by #include */
    u8              in_do_body;        /* parsing direct body of do ... while */
    u32             brace_depth;       /* nested function/block/switch brace depth */
    u32             no_pmt;            /* suppress pmt_fn during lookahead peeks */
    hash_class_t   *last_expr_class;   /* type of last primary expr (for [] elem size) */
    i64             cur_deref_size;    /* elem size from last [] (for assign codegen) */
    array_dim_t     cur_arr_dim;       /* multi-dim array being indexed */
    u32             cur_arr_dim_idx;   /* next dimension to index */
    i64             cur_arr_elem_sz;   /* base element size of current array */

    /* Code heap */
    void           *code_heap;

    /* PMT -- prompt mode (TempleOS CCF_PMT equivalent) */
    char          *(*pmt_fn)(void *userdata);
    void           *pmt_userdata;
    char           *pmt_buf;
    bool            pmt_eof;
    bool            pmt_cancelled;

    /* Auto-print -- set by parser when last compiled chunk was expression */
    bool            last_was_expr;
    bool            last_call_void;

    /* Diagnostics */
    u32             error_cnt;
    u32             total_error_cnt;
    u32             warning_cnt;
    bool            abort_on_error;

    /* Live compile progress & telemetry state */
    u32             src_len;
    u32             include_depth;
    u32             prog_files_done;
    u32             prog_funcs_done;
    u32             prog_stmts_done;
    u32             prog_code_bytes;
    u64             prog_completed_bytes;
    u64             prog_start_us;
    u64             prog_last_emit_us;
    u64             prog_last_yield_us;
    u64             prog_est_total_bytes;
    bool            prog_active;
    char            prog_root_file[64];
    char            prog_cur_sym[48];

    /* Suppress stmt_map recording during sub-expression compilation */
    bool            no_stmt_record;

    /* Suppress call-site inlining (set inside lex_expression_to_bin) */
    bool            no_inline;

    /* extern / inline keywords -- set before calling prs_fun */
    bool            extern_prefix;
    bool            inline_prefix;

    /* Doc comment buffer -- accumulated //# lines before next declaration */
#define DOC_BUF_SIZE      512
    char            doc_buf[DOC_BUF_SIZE];
    u32             doc_buf_len;

    /* Debug -- probe map (built during codegen when CCF_DEBUG) */
    probe_map_t    *probe_map;

    /* Debug -- statement map (R1: INT3 breakpoints, zero code emission) */
    stmt_map_t     *stmt_map;

    /* Namespace -- current namespace name (empty = global scope) */
#define NAMESPACE_MAX_LEN  64
    char            current_namespace[NAMESPACE_MAX_LEN];

    /* 'using' directive -- namespace to search on unqualified lookup failure */
    char            using_namespace[NAMESPACE_MAX_LEN];

    /* AOT reloc recording (populated during coc_compile, transferred to hash_fun_t) */
    u32            *_reloc_buf;
    u32             _reloc_cnt;
    u32             _reloc_cap;

    /* Debug scoped locals, top-level metadata, target task & hot-patch */
    member_lst_t   *dbg_locals;
    debug_info_t   *top_level_dbg;
    u32             last_end_line;
    void           *target_task;
    jit_module_t   *target_module;
    hash_fun_t     *hotpatched_fun;
    u64             hotpatched_old_addr;
    u32             hotpatched_old_size;
};

/* ==== Lexer lookahead mark (save/restore snapshot) ==== */

typedef struct {
    char           *pos;
    u32             line_num;
    tok_kind_t      token;
    token_val_t     token_val;
    hash_entry_t   *hash_entry;
    char           *cur_str;
    u32             doc_buf_len;
    bool            pmt_eof;
    char            cur_str_buf[CUR_STR_BUF_SIZE];
} lex_mark_t;

/* ==== JIT abort (Ctrl+Shift+C in Fool / non-debug paths) ==== */
#include "stdlib/ksetjmp.h"
extern jmp_buf_t g_jit_abort_buf;
extern volatile int g_jit_abort_active;
extern void *g_jit_abort_task;

/* ==== Public API ==== */

/* Compile-file flags (lang_compile_file) */
#define LANG_CF_SILENT    0u
#define LANG_CF_VERBOSE   (1u << 0)
#define LANG_CF_BANNER    (1u << 1)

/* Core */
void             lang_init(void);
hash_table_t    *lang_get_root_ht(void);
void             lang_set_base_ht(hash_table_t *ht);
hash_table_t    *lang_get_base_ht(void);
hash_table_t    *lang_get_task_ht(void);
i32              compiler_entry(void *task, char *source, char *filename);
i32              lang_compile_file(const char *path, u32 cf_flags);
i32              lang_get_progress(lang_progress_t *out);
i32              lang_get_last_progress(lang_progress_t *out);
void             lang_prog_include_push(compiler_ctx_t *cc, u32 new_src_len);
void             lang_prog_include_pop(compiler_ctx_t *cc, const char *popped_file, u32 finished_src_len);
void             lang_prog_fun_done(compiler_ctx_t *cc, const char *sym, i64 code_size);
void             lang_prog_stmt_done(compiler_ctx_t *cc, i64 code_size);
void             lang_prog_maybe_yield(compiler_ctx_t *cc);
compiler_ctx_t  *compiler_ctx_new(char *source, u32 flags, char *filename);
compiler_ctx_t  *compiler_ctx_new_for_task(void *target_task, char *source, u32 flags, char *filename);
compiler_ctx_t  *compiler_ctx_new_for_module(jit_module_t *mod, char *source, u32 flags, char *filename);

/* Unloadable JIT Module Arena (game scripts + plugins) */
jit_module_t    *jit_module_create(const char *name, hash_table_t *parent_ht);
jit_module_t    *jit_module_create_kernel(const char *name, hash_table_t *parent_ht);
i32              jit_module_compile_file(jit_module_t *mod, const char *path, u32 cf_flags);
i32              jit_module_compile_buf(jit_module_t *mod, const char *src, const char *filename, u32 cc_flags);
i32              jit_module_hotpatch(jit_module_t *mod, const char *slice, const char *filename, u32 start_line);
void            *jit_module_find_fn(jit_module_t *mod, const char *name);
void            *jit_module_find_var(jit_module_t *mod, const char *name);
hash_table_t    *jit_module_get_ht(jit_module_t *mod);
const char      *jit_module_last_error(jit_module_t *mod);
void             jit_module_retire_code(jit_module_t *mod, void *retired_node);
void             jit_module_destroy(jit_module_t *mod);
void             jit_module_detach_for_task(uint32_t task_id);
i64              jit_call0(void *fn);
i64              jit_call1(void *fn, u64 a0);
i64              jit_call2(void *fn, u64 a0, u64 a1);
i64              jit_call3(void *fn, u64 a0, u64 a1, u64 a2);
i64              jit_call4(void *fn, u64 a0, u64 a1, u64 a2, u64 a3);
void             compiler_ctx_reset(compiler_ctx_t *cc);
void             compiler_ctx_del(compiler_ctx_t *cc);
void             lang_free_jit_code(compiler_ctx_t *cc, void *code);
void             lang_free_member_list(member_lst_t *lst);
void             lang_free_debug_info(debug_info_t *di);
void             exec_cmd_line(compiler_ctx_t *cc);
bool             prs_is_func_def(compiler_ctx_t *cc);
void            *lex_stmt_to_bin(compiler_ctx_t *cc, i64 *out_size);
void            *lex_expression_to_bin(compiler_ctx_t *cc, i64 *out_size);
void             lang_forget(const char *name);

/* Lexer */
void             lex(compiler_ctx_t *cc);
void             lex_after_stmt(compiler_ctx_t *cc);
bool             lex_include_str(compiler_ctx_t *cc, const char *filename, char *src);
void             lex_save(const compiler_ctx_t *cc, lex_mark_t *m);
void             lex_restore(compiler_ctx_t *cc, const lex_mark_t *m);

/* IC */
void             ic_add(compiler_ctx_t *cc, u16 opcode, i64 data, hash_class_t *cls);
void             ic_init(compiler_ctx_t *cc);
void             ic_push(compiler_ctx_t *cc);
void             ic_pop(compiler_ctx_t *cc);
void             ic_peephole(compiler_ctx_t *cc);

/* Codegen */
void            *coc_compile(compiler_ctx_t *cc, i64 *out_size, void *misc, i64 *out_type);

/* Hash table */
hash_table_t    *hash_table_new(u64 bucket_count, hash_table_t *parent);
void             hash_table_del(hash_table_t *ht);
void             hash_add(void *entry, hash_table_t *ht);
void            *hash_find(const char *name, hash_table_t *ht, u64 type_mask);
void            *hash_find_local(const char *name, hash_table_t *ht, u64 type_mask);
const char      *hash_reverse_lookup(void *addr, hash_table_t *ht);
hash_fun_t      *hash_find_fun_by_addr(hash_table_t *ht, u64 addr);
void            *_ns_find(compiler_ctx_t *cc, const char *name, u64 type_mask);
void             hash_remove(const char *name, hash_table_t *ht);
void             hash_undef(const char *name, hash_table_t *ht);
void             hash_unlink_entry(hash_entry_t *target, hash_table_t *ht);
void             hash_forget(hash_table_t *ht, u32 min_seq);
u32              hash_import_exports(hash_table_t *ht);
u64              hash_lookup_export_addr(const char *name);
int              hash_prefix_match(hash_table_t *ht, const char *prefix,
                                   hash_entry_t **out, int max);
void             hash_dump_matching(hash_table_t *ht, const char *query);
void             sig_render(hash_fun_t *hf, char *buf, u32 buf_size);
int              lang_list_symbols(const char *prefix, hash_entry_t **out, int max);
u64              lang_describe_symbol(const hash_entry_t *e, const char **name_out,
                                      char *sig_buf, u32 sig_cap,
                                      const char **doc_out, const char **file_out,
                                      u32 *line_out);

/* Diagnostics */
void             lang_error(compiler_ctx_t *cc, const char *fmt, ...);
void             lang_warn(compiler_ctx_t *cc, const char *fmt, ...);

/* Types */
void             type_init(hash_table_t *ht);
void             keyword_init(hash_table_t *ht);
hash_class_t    *type_from_name(const char *name);
bool             type_is_integer(hash_class_t *c);
bool             type_is_float(hash_class_t *c);
bool             type_is_signed(hash_class_t *c);
bool             type_is_unsigned(hash_class_t *c);
bool             type_is_bool(hash_class_t *c);
i32              type_int_rank(hash_class_t *c);
bool             type_eq(hash_class_t *a, hash_class_t *b);
hash_class_t    *type_common(hash_class_t *a, hash_class_t *b);
bool             type_assignable(hash_class_t *dst, hash_class_t *src);
hash_class_t    *type_ptr_to(hash_class_t *base);
member_lst_t    *type_find_member(hash_class_t *cls, const char *name);

/* Shared canonical x86-64 name tables (defined in lang_types.c) */
extern const char *const g_x86_reg64_names[16];
extern const char *const g_x86_reg32_names[16];
extern const char *const g_x86_cc_names[16];
extern const char *const g_x86_alu_names[8];

/* Inline assembler */
int              lang_asm_assemble(compiler_ctx_t *cc, const char *src, int src_len, u8 **out);

/* Parsing (cross-file internal API) */
void             prs_stmt(compiler_ctx_t *cc);
void             prs_expression(compiler_ctx_t *cc, i64 precedence);
void             prs_fun(compiler_ctx_t *cc);
void             prs_fun_call(compiler_ctx_t *cc);
void             prs_glbl_var_lst(compiler_ctx_t *cc);
void             prs_class(compiler_ctx_t *cc);
void             prs_enum(compiler_ctx_t *cc);
void             prs_namespace(compiler_ctx_t *cc);
void             prs_retire_scoped_locals(compiler_ctx_t *cc, member_lst_t *saved_locals, u32 end_line);
debug_info_t    *prs_build_debug_info(member_lst_t *locals, u32 first_line, u32 last_line);
hash_class_t    *prs_type_spec(compiler_ctx_t *cc);
void             prs_emit_implicit_numeric_cast(compiler_ctx_t *cc, hash_class_t *dst_type);
void             prs_copy_struct_arg(compiler_ctx_t *cc);

#endif /* LANG_H */

/*************************************************************************************//*
/
/ JON-STR 2026
/  - Unified Kernel Hook Bus & Compiler Progress ABI
/  - Flat .bss 256-slot registry, zero heap churn, O(1) inactive fast path
/  - Shared directly by C (Lang, Fool, Paradise, Plug, Task) and MOSL (/lib/hook.mosl,
/    TopBar, Sea Runtime, CLI scripts)
/
*//*************************************************************************************/

#ifndef SYS_HOOK_H
#define SYS_HOOK_H

#include <stdint.h>
#include <stdbool.h>

/* ---- Registry Capacity & Limits ---- */

#define HOOK_MAX_SLOTS      256u
#define HOOK_MAX_ID         128u
#define HOOK_MAX_DISPATCH   32u
#define HOOK_MAX_DEPTH      4u
#define HOOK_TAG_MAX        24u

/* ---- Callback Return Codes ---- */

#define HOOK_CONTINUE       0
#define HOOK_STOP           1
#define HOOK_DENY           (-1)

/* ---- Subscription Flags ---- */

#define HOOK_F_NONE         0u
#define HOOK_F_TASK_LOCAL   (1u << 0)  /* only fires when emitter task_id == target_task_id */
#define HOOK_F_ONCE         (1u << 1)  /* auto-removed right before firing once             */
#define HOOK_F_SINGLETON    (1u << 2)  /* replaces any prior subscribers on the same id     */

/* ---- Hook ID Ranges (0..127) ---- */

#define HOOK_NONE               0u

/* Compiler lifecycle (1..15) */
#define HOOK_LANG_BEGIN         1u  /* payload: lang_progress_t * */
#define HOOK_LANG_INCLUDE_PUSH  2u  /* payload: lang_progress_t * */
#define HOOK_LANG_INCLUDE_POP   3u  /* payload: lang_progress_t * */
#define HOOK_LANG_FUN_DONE      4u  /* payload: lang_progress_t * */
#define HOOK_LANG_PROGRESS      5u  /* payload: lang_progress_t * (throttled + transitions) */
#define HOOK_LANG_DIAG          6u  /* payload: lang_diag_ev_t *  */
#define HOOK_LANG_PRE_EXEC      7u  /* payload: compiler_ctx_t *  */
#define HOOK_LANG_END           8u  /* payload: lang_progress_t * */

/* Plugin lifecycle (16..23) */
#define HOOK_PLUG_LOAD_BEGIN    16u /* payload: plug_desc_t *     */
#define HOOK_PLUG_LOAD_END      17u /* payload: plug_desc_t *     */
#define HOOK_PLUG_REGISTER      18u /* payload: plug_desc_t *     */

/* Task lifecycle (24..31) */
#define HOOK_TASK_CREATE        24u /* payload: hook_task_ev_t *  */
#define HOOK_TASK_EXIT          25u /* payload: hook_task_ev_t *  */
#define HOOK_TASK_CRASH         26u /* payload: hook_task_ev_t *  */

/* Hardware / Driver lifecycle (32..47) */
#define HOOK_USB_CONNECT        32u /* payload: NULL              */
#define HOOK_USB_DISCONNECT     33u /* payload: NULL              */

/* Sea Engine cross-task game lifecycle (48..63) */
#define HOOK_SEA_INIT           48u
#define HOOK_SEA_UPDATE         49u
#define HOOK_SEA_FIXED_UPDATE   50u
#define HOOK_SEA_HUD            51u
#define HOOK_SEA_SHUTDOWN       52u
#define HOOK_SEA_INPUT_BEGIN    53u
#define HOOK_SEA_INPUT_EVENT    54u

/* User / MOSL-defined custom hooks (64..127) */
#define HOOK_USER_BASE          64u

/* ---- Compiler Progress Phases ---- */

#define LANG_PHASE_IDLE         0u
#define LANG_PHASE_BEGIN        1u
#define LANG_PHASE_INCLUDE      2u
#define LANG_PHASE_PARSE        3u
#define LANG_PHASE_CODEGEN      4u
#define LANG_PHASE_EXEC         5u
#define LANG_PHASE_DONE         6u

/* ---- Shared C / MOSL ABI Structs (zero floats for -mno-sse safety) ---- */

typedef int32_t (*hook_fn_t)(uint32_t hook_id, void *payload, void *ctx);

typedef struct hook_info {
    uint32_t handle;          /* 0  */
    uint32_t hook_id;         /* 4  */
    uint32_t owner_task_id;   /* 8  */
    uint32_t target_task_id;  /* 12 */
    uint32_t flags;           /* 16 */
    int32_t  priority;        /* 20 */
    uint64_t fn_addr;         /* 24 */
    uint64_t ctx_addr;        /* 32 */
    char     tag[HOOK_TAG_MAX]; /* 40..63 */
} hook_info_t;
_Static_assert(sizeof(hook_info_t) == 64, "hook_info_t ABI");

typedef struct lang_progress {
    uint32_t active;           /* 0:  1 while compiling, 0 when idle/done          */
    uint32_t task_id;          /* 4:  compiling task ID                            */
    uint32_t phase;            /* 8:  LANG_PHASE_*                                 */
    uint32_t include_depth;    /* 12: current #include nesting depth               */
    uint32_t line_num;         /* 16: current 1-based line in cur_file             */
    uint32_t cur_byte;         /* 20: byte cursor in cur_file                      */
    uint32_t cur_total;        /* 24: byte length of cur_file                      */
    uint32_t pct_permille;     /* 28: 0..1000 (overall MRU est if >0, else file)   */
    uint32_t pct_is_est;       /* 32: 1 if pct_permille uses cached global total   */
    uint32_t files_done;       /* 36: completed files/includes count               */
    uint32_t funcs_done;       /* 40: compiled functions count                     */
    uint32_t stmts_done;       /* 44: top-level statements count                   */
    uint32_t code_bytes;       /* 48: total x86-64 JIT bytes emitted               */
    uint32_t errors;           /* 52: total errors so far                          */
    uint32_t warnings;         /* 56: total warnings so far                        */
    uint32_t rc;               /* 60: final result (0=ok, 1=error/aborted)         */
    uint64_t bytes_done;       /* 64: cumulative source bytes processed            */
    uint64_t est_total_bytes;  /* 72: MRU cached total bytes for root_file         */
    uint64_t elapsed_us;       /* 80: microseconds since compile began             */
    char     root_file[64];    /* 88: root filename                                */
    char     cur_file[64];     /* 152: active file (or #include)                   */
    char     cur_sym[48];      /* 216: last compiled function/symbol name          */
} lang_progress_t;
_Static_assert(sizeof(lang_progress_t) == 264, "lang_progress_t ABI");

typedef struct lang_diag_ev {
    void       *cc;            /* 0:  compiler_ctx_t *                             */
    const char *filename;      /* 8:  source filename                              */
    const char *message;       /* 16: formatted diagnostic text                    */
    uint32_t    line_num;      /* 24: 1-based source line                          */
    uint32_t    is_warn;       /* 28: 0 = error, 1 = warning                       */
} lang_diag_ev_t;
_Static_assert(sizeof(lang_diag_ev_t) == 32, "lang_diag_ev_t ABI");

typedef struct hook_task_ev {
    uint32_t task_id;          /* 0  */
    uint32_t parent_id;        /* 4  */
    uint64_t crash_rip;        /* 8  */
    uint32_t crash_vec;        /* 16 */
    uint32_t _pad;             /* 20 */
    char     name[32];         /* 24..55 */
} hook_task_ev_t;
_Static_assert(sizeof(hook_task_ev_t) == 56, "hook_task_ev_t ABI");

/* ---- O(1) Inactive Fast-Path Check ---- */

extern volatile uint16_t g_hook_counts[HOOK_MAX_ID];

static inline bool hook_active(uint32_t hook_id)
{
    return (hook_id > 0u && hook_id < HOOK_MAX_ID && g_hook_counts[hook_id] != 0u);
}

/* ---- Kernel & MOSL API ---- */

void        hook_init(void);
void        hook_detach_for_task(uint64_t task_id);
void        hook_abort_task(uint32_t task_id);

uint32_t    hook_on(uint32_t hook_id, hook_fn_t fn, void *ctx, uint32_t flags, int32_t priority);
uint32_t    hook_on_tagged(uint32_t hook_id, hook_fn_t fn, void *ctx, uint32_t flags,
                           int32_t priority, const char *tag);
int32_t     hook_off(uint32_t handle);
uint32_t    hook_clear_id(uint32_t hook_id);
int32_t     hook_emit(uint32_t hook_id, void *payload);

uint32_t    hook_count(uint32_t hook_id);
int32_t     hook_get_info(uint32_t index, hook_info_t *out);
int32_t     hook_find_first(uint32_t hook_id, hook_info_t *out);
const char *hook_id_name(uint32_t hook_id);
int32_t     hook_resolve_fn(uint32_t owner_task_id, uint64_t fn_addr, char *out, uint32_t cap);

#endif /* SYS_HOOK_H */

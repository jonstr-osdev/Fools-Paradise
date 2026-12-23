/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - Cooperative multitasking -- TempleOS style
/  - All tasks run Ring 0, flat identity-mapped memory, no protection
/  - Round-robin scheduler, voluntary yield
/
*//*************************************************************************************/

#ifndef TASK_H
#define TASK_H

#include <stdbool.h>
#include <stdint.h>
#include "event/event.h"
#include "mm/heap.h"
#include "mm/code_heap.h"

typedef struct hash_table hash_table_t; /* forward decl (lang/lang.h) */
typedef struct canvas canvas_t;         /* forward decl (video/canvas.h) */
typedef struct window window_t;         /* forward decl (video/wm.h) */
struct debug_info;                      /* forward decl (lang/lang.h) */

#define TASK_STACK_SIZE     (1 * 1024 * 1024)   /* 1 MB per task stack */
#define TASK_NAME_MAX       32
#define TASK_CWD_PATH_MAX   256

/* ---- task IPC message codes ---- */
#define MSG_TASK_CRASHED        200

typedef enum {
    TASK_READY = 1,
    TASK_RUNNING,
    TASK_SLEEPING,
    TASK_DEBUG_STOPPED,
    TASK_CRASHED
} task_state_t;

/* ---- output channel indices ---- */
#define TASK_CHAN_OUT  0                  /* standard output */
#define TASK_CHAN_ERR  1                  /* error / warning output */
#define TASK_CHAN_DBG  2                  /* debug output */
#define TASK_CHAN_COUNT 3

typedef void (*task_emit_fn)(char c);

typedef struct {
    task_emit_fn   emit;                /* sink function ((0) = console default) */
    uint8_t        fg;                  /* foreground color palette index */
} task_sink_t;

/* ---- launch arguments ---- */
#define TASK_CMDLINE_MAX  256

/* ---- hardware quiesce, DMA tracking, and retired JIT metadata ---- */
#define TASK_MAX_HW_QUIESCE     16
#define TASK_MAX_DMA_REGIONS    32

#define HW_QUIESCE_MMIO32       0
#define HW_QUIESCE_MMIO16       1
#define HW_QUIESCE_MMIO8        2
#define HW_QUIESCE_PIO8         3
#define HW_QUIESCE_PIO16        4
#define HW_QUIESCE_PIO32        5

typedef struct {
    uint64_t addr;
    uint32_t val;
    uint8_t  mode;
    uint8_t  _pad[3];
} task_hw_quiesce_t;

typedef struct {
    void    *addr;
    uint64_t pages;
} task_dma_region_t;

typedef struct retired_code_node {
    struct retired_code_node *next;
    void                     *code_ptr;
    uint32_t                  code_size;
    uint32_t                  func_seq;
    struct debug_info        *dbg;
} retired_code_node_t;

#define TASK_FPU_AREA_SIZE  1024

typedef struct task {
    /* --- asm-visible (offset 0 and 8) --- */
    uint64_t       rsp;                 /* saved stack pointer (offset 0 for asm) */
    uint8_t       *fpu_state;           /* 64-byte aligned ptr into fpu_raw (offset 8 for asm) */
    uint8_t        fpu_raw[TASK_FPU_AREA_SIZE + 64]; /* backing store for FXSAVE/XSAVE */

    /* --- identity --- */
    uint8_t       *stack_base;          /* bottom of allocated stack (NULL for boot task) */
    uint32_t       stack_size;
    char           name[TASK_NAME_MAX];
    task_state_t   state;
    uint32_t       id;

    /* --- scheduler ring (doubly-linked circular) --- */
    struct task   *next;                /* next in scheduler ring */
    struct task   *prev;                /* prev in scheduler ring */

    /* --- ownership tree --- */
    struct task   *parent;              /* who spawned me ((0) for kernel task) */
    struct task   *first_child;         /* head of my child list */
    struct task   *next_sibling;        /* next child in parent's child list */
    struct task   *prev_sibling;        /* prev child in parent's child list */

    /* --- per-task subsystem state --- */
    void          *proc_data;           /* opaque subsystem-specific data */

    /* --- existing fields (unchanged) --- */
    hash_table_t  *ht;                  /* per-task compiler hash table (parent chain) */
    heap_t         heap;                /* per-task K&R heap (isolates allocs between tasks) */
    code_heap_t    code_heap;           /* per-task JIT code bump allocator */

    /* --- output channels (replaces put_char / output_fg) --- */
    task_sink_t    sink[TASK_CHAN_COUNT]; /* [OUT, ERR, DBG] */
    uint32_t       doc_book;
    uint8_t        active_chan;          /* which channel printf routes through */
    bool           console_detached;     /* true after task_detach_console() */

    /* --- launch arguments --- */
    char           cmdline[TASK_CMDLINE_MAX]; /* launch command line */
    int32_t        argc;                /* parsed arg count */
#define TASK_MAX_ARGS     16
    char          *argv[TASK_MAX_ARGS];  /* pointers into cmdline */

    canvas_t      *canvas_list;         /* head of per-task owned canvas chain (next_owned) */
    window_t      *window;              /* primary window (set by win_create API) */
    event_queue_t  events;              /* per-task event ring buffer */
    uint32_t       cwd_lba;             /* current working directory LBA (partition-relative) */
    uint32_t       cwd_secs;            /* sectors in CWD region */
    char           cwd_path[TASK_CWD_PATH_MAX]; /* printable CWD path (e.g. "/Home") */
    uint64_t       sleep_deadline_us;   /* timer-backed sleep target, 0 when inactive */
    uint32_t       sleep_cookie;        /* invalidates stale sleep callbacks */

    /* --- per-task runtime accounting (incremented by APIC timer handler) --- */
    uint64_t       runtime_ticks;       /* timer ticks while this task was running */
    uint64_t       spin_ticks;          /* timer ticks spent in yield-spin */
    uint8_t        spinning;            /* 1 during yield-spin in task_sleep_us */

    /* --- phase 2/3 live hot-patch & hardware driver substrate --- */
    heap_t              *alloc_override;
    uint8_t              hotpatch_hold;
    task_hw_quiesce_t    hw_quiesce[TASK_MAX_HW_QUIESCE];
    uint8_t              hw_quiesce_count;
    task_dma_region_t    dma_regions[TASK_MAX_DMA_REGIONS];
    uint8_t              dma_region_count;
    retired_code_node_t *retired_code;
    uint32_t             win_sink_batch_depth;
    struct task         *pending_free_next;
    uint64_t             crash_rip;
    uint8_t              crash_vec;
    uint32_t             save_mount; /* temporary FPFS write privilege for one save */
    uint32_t             project_scope_mount;    /* FPFS project write scope mount gen */
    uint32_t             project_scope_dir_lba;  /* FPFS project subtree root LBA */
    uint32_t             project_scope_dir_secs; /* FPFS project subtree root sectors */
    char                 run_path[128]; /* active run() script path for plug_is_standalone */
    uint8_t              plug_loading;  /* 1 while plug_ensure_loaded() compiles a plugin */
    uint8_t              plug_reloading;/* 1 while plug_reload() recompiles a plugin */
    void                *plug_loading_mod; /* active jit_module_t during plugin load */
} task_t;
_Static_assert(__builtin_offsetof(task_t, rsp) == 0, "task_t.rsp must be at offset 0 for context_switch");
_Static_assert(__builtin_offsetof(task_t, fpu_state) == 8, "task_t.fpu_state must be at offset 8 for context_switch");

typedef struct
{
    volatile uint8_t busy;
} yield_lock_t;

void     yield_lock_acquire(yield_lock_t *l);
void     yield_lock_release(yield_lock_t *l);

void     task_init(void);
int      task_create_with_path(const char *name, void (*entry)(void), const char *path);
int      task_create(const char *name, void (*entry)(void));
int      task_yield(void);
int      task_has_ready_other(void);

extern volatile int g_jit_poll;
extern volatile int g_jit_resched;
void     task_set_jit_poll(int val);
void     task_sleep(void);
void     task_sleep_us(uint64_t us);
void     task_sleep_until(uint64_t deadline_us);
void     task_check_sleepers(void);
int      task_wake_timer_add(uint32_t interval_ms, int oneshot);
void     task_wake(task_t *t);
void     task_debug_wake(task_t *t);
void     task_exit(void);
void     task_kill(uint32_t target_id);
void     task_crash(void);
task_t  *task_current(void);
heap_t  *task_get_heap(task_t *t);
int      task_count(void);
task_t  *task_find(uint32_t id);
task_t  *task_find_child(task_t *parent, const char *name);
task_t  *task_get_root(void);
void     task_set_cmdline(task_t *t, const char *cmdline);
int32_t  task_argc(void);
const char *task_argv(int32_t i);
event_queue_t *task_events(void);
uint32_t task_self_id(void);
bool     task_is_alive(uint32_t id);
void     task_detach_console(void);
bool     task_is_default_sink(task_emit_fn fn);
task_emit_fn task_default_sink(task_t *t);
void    *task_dma_alloc_pages(uint64_t count);
void     task_dma_free_pages(void *addr);
int      task_register_hw_quiesce(uint64_t addr, uint32_t val, uint8_t mode);
void     task_clear_hw_quiesce(uint64_t addr);

#endif /* TASK_H */

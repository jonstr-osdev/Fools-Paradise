/*************************************************************************************//*
/
/ JON-STR 03-2026
/  - Source-level JIT debugger -- types and API
/  - Probe-based cooperative debugging (no INT3, no hardware breakpoints)
/  - Paradise owns the UI; F5-child is the debug target
/
*//*************************************************************************************/

#ifndef DEBUGGER_H
#define DEBUGGER_H

#include <stdint.h>
#include <stdbool.h>
#include "arch/idt.h"
#include "lang/lang.h"

#define DBG_MAX_BREAKPOINTS 32

typedef enum {
    DBG_STOP_NONE = 0,
    DBG_STOP_BREAKPOINT,
    DBG_STOP_STEP,
    DBG_STOP_USER_BREAK,
    DBG_STOP_EXCEPTION,
    DBG_STOP_EXIT
} dbg_stop_reason_t;

typedef enum {
    DBG_STEP_NONE = 0,
    DBG_STEP_INTO,
    DBG_STEP_OVER,
    DBG_STEP_OUT,
    DBG_STEP_LINE
} dbg_step_mode_t;

typedef struct {
    u32  line;
    bool enabled;
    u64  planted_addr;
    u8   saved_byte;
    bool is_planted;
    bool needs_replant;
} dbg_breakpoint_t;

typedef struct {
    dbg_breakpoint_t *bp;          /* non-NULL for non-target passthrough step-off */
    u32               task_id;
    u64               stepped_rip;
    bool              saved_if;
} dbg_stepoff_t;

typedef struct dbg_run_state {
    /* stepping & call stack tracking */
    u64           stopped_probe;
    u32           step_saved_depth;
    u32           step_saved_line;
    u32           frame_depth;

    /* fast step-over / step-out temporary return breakpoint */
    u64           step_resume_addr;
    u8            step_resume_byte;
    bool          step_resume_planted;
    bool          step_resume_replant;
    u64           step_caller_rbp;

    /* INT3 step-off state (non-target passthrough vs target replant) */
    dbg_stepoff_t passthrough;
    dbg_stepoff_t replant;
} dbg_run_state_t;

typedef struct debug_session {
    /* persistent across child resets */
    dbg_breakpoint_t breakpoints[DBG_MAX_BREAKPOINTS];
    u32              bp_count;
    /* monotonic counter incremented on each stop -- used by UI for change detection */
    u32              stop_generation;

    /* ---- child-run state (zeroed from target_task_id onward on reset) ---- */
    /* target */
    u32              target_task_id;
    probe_map_t     *probe_map;
    stmt_map_t      *stmt_map;

    /* stop state */
    dbg_stop_reason_t stop_reason;
    u64              stopped_addr;
    u64              stopped_rbp;
    u32              stopped_line;
    registers_t     *trap_frame;

    /* stepping */
    dbg_step_mode_t  step_mode;

    /* top-level locals (no hash_fun_t -- captured by pre_exec hook) */
    debug_info_t    *top_level_dbg;

    /* stop-at-first-line: temporary BP planted at first stmt_map entry */
    bool             stop_at_first;
    u64              first_stop_addr;
    u8               first_stop_byte;

    /* top-level JIT code range (for return-address / in-JIT validation) */
    u64              top_code_base;
    u64              top_code_limit;

    /* debugger-private per-run state */
    dbg_run_state_t  run;
} debug_session_t;

/* session lifecycle */
debug_session_t *dbg_session_create(u32 task_id, probe_map_t *pm);
void             dbg_session_reset_child(debug_session_t *s, bool child_alive);
void             dbg_session_destroy(debug_session_t *s);
void             dbg_replant_passthrough_for_task(uint32_t task_id);

/* breakpoints -- line-based (stmt_map lookup) */
void dbg_bp_add(debug_session_t *s, u32 line);
void dbg_bp_remove(debug_session_t *s, u32 line);
void dbg_plant_pending_bps(debug_session_t *s);
dbg_breakpoint_t *dbg_bp_find_by_addr(debug_session_t *s, u64 addr);
void dbg_unplant_range(debug_session_t *s, u64 base, u64 len);

/* breakpoints -- legacy API */
void dbg_add_breakpoint(debug_session_t *s, u32 line);
void dbg_remove_breakpoint(debug_session_t *s, u32 line);
void dbg_toggle_breakpoint(debug_session_t *s, u32 line);
void dbg_disable_toggle(debug_session_t *s, u32 line);
bool dbg_has_breakpoint(debug_session_t *s, u32 line);
bool dbg_has_breakpoint_disabled(debug_session_t *s, u32 line);

/* stepping commands -- set mode, then caller wakes child */
void dbg_continue(debug_session_t *s);
void dbg_step_into(debug_session_t *s);
void dbg_step_over(debug_session_t *s);
void dbg_step_out(debug_session_t *s);

/* depth tracking -- called from JIT-compiled code at IC_ENTER / IC_LEAVE */
void _dbg_enter(void);
void _dbg_leave(void);

/* locals inspection */
debug_info_t *dbg_get_func_debug_info(debug_session_t *s);
i64           dbg_read_local_i64(debug_session_t *s, i64 rbp_offset);
u64           dbg_read_local_f64_bits(debug_session_t *s, i64 rbp_offset);
void         *dbg_read_local_ptr(debug_session_t *s, i64 rbp_offset);

/* active session -- global pointer, one debugger at a time */
extern debug_session_t *g_dbg_session;

/* INT3 byte-patch plant/unplant */
void dbg_bp_plant(dbg_breakpoint_t *bp);
void dbg_bp_unplant(dbg_breakpoint_t *bp);

/* exception handlers -- called from isr_dispatch */
void dbg_bp_handler(registers_t *r);
void dbg_db_handler(registers_t *r);

/* returns the control task (parent of debug target) during an active session,
   or (0) if no session is active / target not found */
struct task *dbg_get_control_task(void);

/* resolve a JIT instruction address to its nearest source line (0 if unknown) */
u32 dbg_find_line_for_addr(debug_session_t *s, u64 addr);

#endif /* DEBUGGER_H */

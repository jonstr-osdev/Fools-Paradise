/*************************************************************************************//*
/
/ JON-STR 03-2026
/  - Source-level JIT debugger -- probe handler, session, stepping, locals
/  - Probe-based cooperative debugging: compiler emits call _dbg_probe(id, rbp)
/  - Paradise controls via debug_session_t + task_sleep/task_wake
/
*//*************************************************************************************/

#include "dbg/debugger.h"
#include "task/task.h"
#include "event/event.h"
#include "video/wm.h"
#include "stdlib/stdlib.h"
#include "stdlib/string.h"
#include "drivers/keyboard.h"
#include "arch/asm.h"
#include "dbg.h"

/* one active debug session at a time */
debug_session_t *g_dbg_session = (0);

/* ==================================================================== */
/*  Session lifecycle                                                    */
/* ==================================================================== */

debug_session_t *dbg_session_create(u32 task_id, probe_map_t *pm)
{
    debug_session_t *s = (debug_session_t *)malloc(sizeof(debug_session_t));
    if (!s)
    {
        return (0);
    }
    memset(s, 0, sizeof(debug_session_t));
    s->target_task_id = task_id;
    s->probe_map = pm;
    return s;
}

void dbg_session_destroy(debug_session_t *s)
{
    if (!s)
    {
        return;
    }
    /* unplant all breakpoints before freeing */
    for (u32 i = 0; i < s->bp_count; i++)
    {
        if (s->breakpoints[i].is_planted)
        {
            dbg_bp_unplant(&s->breakpoints[i]);
        }
    }
    if (s->top_level_dbg)
    {
        if (s->top_level_dbg->vars)
        {
            for (u32 i = 0; i < s->top_level_dbg->var_count; i++)
            {
                free(s->top_level_dbg->vars[i].name);
            }
            free(s->top_level_dbg->vars);
        }
        free(s->top_level_dbg);
    }
    if (g_dbg_session == s)
    {
        g_dbg_session = (0);
    }
    free(s);
}

/* ==================================================================== */
/*  Breakpoints                                                          */
/* ==================================================================== */

void dbg_add_breakpoint(debug_session_t *s, u32 line)
{
    if (s->bp_count >= DBG_MAX_BREAKPOINTS)
    {
        dbg_printf("DBG:BP_ADD full count=%u line=%u\n", s->bp_count, line);
        return;
    }
    /* check if already set */
    for (u32 i = 0; i < s->bp_count; i++)
    {
        if (s->breakpoints[i].line == line)
        {
            s->breakpoints[i].enabled = true;
            dbg_printf("DBG:BP_ADD re-enable line=%u\n", line);
            return;
        }
    }
    s->breakpoints[s->bp_count].line = line;
    s->breakpoints[s->bp_count].enabled = true;
    s->bp_count++;
    dbg_printf("DBG:BP_ADD line=%u count=%u\n", line, s->bp_count);
}

void dbg_remove_breakpoint(debug_session_t *s, u32 line)
{
    for (u32 i = 0; i < s->bp_count; i++)
    {
        if (s->breakpoints[i].line == line)
        {
            if (s->breakpoints[i].is_planted)
            {
                dbg_bp_unplant(&s->breakpoints[i]);
            }
            /* compact array */
            for (u32 j = i; j < s->bp_count - 1; j++)
            {
                s->breakpoints[j] = s->breakpoints[j + 1];
            }
            s->bp_count--;
            dbg_printf("DBG:BP_REM line=%u count=%u\n", line, s->bp_count);
            return;
        }
    }
}

void dbg_toggle_breakpoint(debug_session_t *s, u32 line)
{
    for (u32 i = 0; i < s->bp_count; i++)
    {
        if (s->breakpoints[i].line == line)
        {
            dbg_remove_breakpoint(s, line);
            return;
        }
    }
    dbg_add_breakpoint(s, line);
}

void dbg_disable_toggle(debug_session_t *s, u32 line)
{
    for (u32 i = 0; i < s->bp_count; i++)
    {
        if (s->breakpoints[i].line == line)
        {
            s->breakpoints[i].enabled = !s->breakpoints[i].enabled;
            return;
        }
    }
}

bool dbg_has_breakpoint(debug_session_t *s, u32 line)
{
    if (!s)
    {
        return false;
    }
    for (u32 i = 0; i < s->bp_count; i++)
    {
        if (s->breakpoints[i].line == line && s->breakpoints[i].enabled)
        {
            return true;
        }
    }
    return false;
}

bool dbg_has_breakpoint_disabled(debug_session_t *s, u32 line)
{
    if (!s)
    {
        return false;
    }
    for (u32 i = 0; i < s->bp_count; i++)
    {
        if (s->breakpoints[i].line == line && !s->breakpoints[i].enabled)
        {
            return true;
        }
    }
    return false;
}

/* ==================================================================== */
/*  INT3 byte-patch plant / unplant                                      */
/* ==================================================================== */

/* stmt_map lookup: find entry by code address (binary search) */
static stmt_entry_t *_stmt_find_by_addr(stmt_map_t *sm, u64 addr)
{
    if (!sm || sm->count == 0)
    {
        return (0);
    }
    u32 lo = 0;
    u32 hi = sm->count;
    while (lo < hi)
    {
        u32 mid = lo + (hi - lo) / 2;
        if (sm->entries[mid].code_addr < addr)
        {
            lo = mid + 1;
        }
        else if (sm->entries[mid].code_addr > addr)
        {
            hi = mid;
        }
        else
        {
            return &sm->entries[mid];
        }
    }
    return (0);
}

/* stmt_map lookup: find first entry at or after addr (binary search) */
static stmt_entry_t *_stmt_find_nearest_after(stmt_map_t *sm, u64 addr)
{
    if (!sm || sm->count == 0)
    {
        return (0);
    }
    u32 lo = 0;
    u32 hi = sm->count;
    while (lo < hi)
    {
        u32 mid = lo + (hi - lo) / 2;
        if (sm->entries[mid].code_addr < addr)
        {
            lo = mid + 1;
        }
        else
        {
            hi = mid;
        }
    }
    if (lo < sm->count)
    {
        return &sm->entries[lo];
    }
    return (0);
}

/* stmt_map lookup: find first entry for a source line (linear scan) */
static stmt_entry_t *_stmt_find_by_line(stmt_map_t *sm, u32 line)
{
    if (!sm)
    {
        return (0);
    }
    for (u32 i = 0; i < sm->count; i++)
    {
        if (sm->entries[i].source_line == line)
        {
            return &sm->entries[i];
        }
    }
    return (0);
}

void dbg_bp_plant(dbg_breakpoint_t *bp)
{
    if (!bp->planted_addr || bp->is_planted)
    {
        return;
    }
    bp->saved_byte = *(volatile u8 *)bp->planted_addr;
    *(volatile u8 *)bp->planted_addr = 0xCC;
    bp->is_planted = true;
}

void dbg_bp_unplant(dbg_breakpoint_t *bp)
{
    if (!bp->planted_addr || !bp->is_planted)
    {
        return;
    }
    *(volatile u8 *)bp->planted_addr = bp->saved_byte;
    bp->is_planted = false;
}

/* ==================================================================== */
/*  Breakpoint management (R1: line-based via stmt_map)                  */
/* ==================================================================== */

void dbg_bp_add(debug_session_t *s, u32 line)
{
    if (s->bp_count >= DBG_MAX_BREAKPOINTS)
    {
        return;
    }

    /* already have a BP on this line? */
    for (u32 i = 0; i < s->bp_count; i++)
    {
        if (s->breakpoints[i].line == line)
        {
            s->breakpoints[i].enabled = true;
            return;
        }
    }

    /* look up code address from stmt_map */
    stmt_entry_t *se = _stmt_find_by_line(s->stmt_map, line);
    u64 addr = se ? se->code_addr : 0;

    dbg_breakpoint_t *bp = &s->breakpoints[s->bp_count];
    bp->line = line;
    bp->enabled = true;
    bp->planted_addr = addr;
    bp->saved_byte = 0;
    bp->is_planted = false;
    bp->needs_replant = false;
    s->bp_count++;

    /* plant immediately if we have an address */
    if (addr)
    {
        dbg_bp_plant(bp);
    }
}

void dbg_bp_remove(debug_session_t *s, u32 line)
{
    for (u32 i = 0; i < s->bp_count; i++)
    {
        if (s->breakpoints[i].line == line)
        {
            if (s->breakpoints[i].is_planted)
            {
                dbg_bp_unplant(&s->breakpoints[i]);
            }
            for (u32 j = i; j < s->bp_count - 1; j++)
            {
                s->breakpoints[j] = s->breakpoints[j + 1];
            }
            s->bp_count--;
            return;
        }
    }
}

dbg_breakpoint_t *dbg_bp_find_by_addr(debug_session_t *s, u64 addr)
{
    for (u32 i = 0; i < s->bp_count; i++)
    {
        if (s->breakpoints[i].planted_addr == addr && s->breakpoints[i].is_planted)
        {
            return &s->breakpoints[i];
        }
    }
    return (0);
}

void dbg_unplant_range(debug_session_t *s, u64 base, u64 len)
{
    for (u32 i = 0; i < s->bp_count; i++)
    {
        dbg_breakpoint_t *bp = &s->breakpoints[i];
        if (bp->is_planted && bp->planted_addr >= base && bp->planted_addr < base + len)
        {
            dbg_bp_unplant(bp);
        }
    }
}

/* ==================================================================== */
/*  TF helpers (W-0014)                                                  */
/* ==================================================================== */

static void dbg_set_tf(registers_t *r)
{
    r->rflags |= (1ULL << 8);
}

static void dbg_clear_tf(registers_t *r)
{
    r->rflags &= ~(1ULL << 8);
}

/* ==================================================================== */
/*  Stepping commands (R1: INT3 + TF)                                    */
/* ==================================================================== */

void dbg_continue(debug_session_t *s)
{
    dbg_printf("DBG:CONTINUE from line=%u depth=%u\n", s->stopped_line, s->frame_depth);
    s->stop_reason = DBG_STOP_NONE;
    s->step_mode = DBG_STEP_NONE;

    /* if a BP needs replanting, set TF so #DB fires after one instruction */
    if (s->trap_frame)
    {
        for (u32 i = 0; i < s->bp_count; i++)
        {
            if (s->breakpoints[i].needs_replant)
            {
                dbg_set_tf(s->trap_frame);
                break;
            }
        }
    }

    s->trap_frame = (0);
    task_t *target = task_find(s->target_task_id);
    if (target)
    {
        task_debug_wake(target);
        if (target->window)
        {
            wm_focus(target->window);
        }
    }
}

void dbg_step_into(debug_session_t *s)
{
    dbg_printf("DBG:STEP_INTO from line=%u depth=%u\n", s->stopped_line, s->frame_depth);
    s->step_mode = DBG_STEP_INTO;
    s->step_saved_depth = s->frame_depth;
    s->step_saved_line = s->stopped_line;
    s->stop_reason = DBG_STOP_NONE;

    if (s->trap_frame)
    {
        dbg_set_tf(s->trap_frame);
    }
    s->trap_frame = (0);
    task_t *target = task_find(s->target_task_id);
    if (target)
    {
        task_debug_wake(target);
    }
}

void dbg_step_over(debug_session_t *s)
{
    dbg_printf("DBG:STEP_OVER from line=%u depth=%u\n", s->stopped_line, s->frame_depth);
    s->step_mode = DBG_STEP_OVER;
    s->step_saved_depth = s->frame_depth;
    s->step_saved_line = s->stopped_line;
    s->stop_reason = DBG_STOP_NONE;

    if (s->trap_frame)
    {
        dbg_set_tf(s->trap_frame);
    }
    s->trap_frame = (0);
    task_t *target = task_find(s->target_task_id);
    if (target)
    {
        task_debug_wake(target);
    }
}

void dbg_step_out(debug_session_t *s)
{
    dbg_printf("DBG:STEP_OUT from line=%u depth=%u\n", s->stopped_line, s->frame_depth);
    s->step_mode = DBG_STEP_OUT;
    s->step_saved_depth = s->frame_depth;
    s->step_saved_line = s->stopped_line;
    s->stop_reason = DBG_STOP_NONE;

    if (s->trap_frame)
    {
        dbg_set_tf(s->trap_frame);
    }
    s->trap_frame = (0);
    task_t *target = task_find(s->target_task_id);
    if (target)
    {
        task_debug_wake(target);
    }
}

/* ==================================================================== */
/*  Control task lookup                                                  */
/* ==================================================================== */

task_t *dbg_get_control_task(void)
{
    debug_session_t *s = g_dbg_session;
    if (!s)
    {
        return (0);
    }
    task_t *target = task_find(s->target_task_id);
    if (!target)
    {
        return (0);
    }
    return target->parent;
}

/* ==================================================================== */
/*  Depth tracking -- called from JIT code at IC_ENTER / IC_LEAVE       */
/* ==================================================================== */

void _dbg_enter(void)
{
    debug_session_t *s = g_dbg_session;
    if (s)
    {
        s->frame_depth++;
    }
}

void _dbg_leave(void)
{
    debug_session_t *s = g_dbg_session;
    if (s && s->frame_depth > 0)
    {
        s->frame_depth--;
    }
}

/* ==================================================================== */
/*  Locals inspection                                                    */
/* ==================================================================== */

debug_info_t *dbg_get_func_debug_info(debug_session_t *s)
{
    if (!s)
    {
        return (0);
    }

    /* determine func_seq from whichever stop path was used:
       - INT3 / #DB handlers set stopped_addr -- look up via stmt_map
       - probe handler sets stopped_probe     -- look up via probe_map */
    u32 seq = 0;
    bool found_seq = false;

    if (s->stopped_addr && s->stmt_map)
    {
        stmt_entry_t *se = _stmt_find_by_addr(s->stmt_map, s->stopped_addr);
        if (se)
        {
            seq = se->func_seq;
            found_seq = true;
        }
    }

    if (!found_seq && s->probe_map && s->stopped_probe < s->probe_map->count)
    {
        seq = s->probe_map->probes[s->stopped_probe].func_seq;
        found_seq = true;
    }

    if (!found_seq)
    {
        dbg_printf("DBG:FUNC_DBG NO_SEQ addr=0x%llx probe=%llu\n",
                   (unsigned long long)s->stopped_addr,
                   (unsigned long long)s->stopped_probe);
        return (0);
    }

    /* seq 0 = top-level code -- return pre-captured snapshot */
    if (seq == 0)
    {
        dbg_printf("DBG:FUNC_DBG seq=0 top_level_dbg=%p\n", s->top_level_dbg);
        return s->top_level_dbg;
    }

    /* find the hash_fun_t whose seq matches */
    task_t *target = task_find(s->target_task_id);
    if (!target || !target->ht)
    {
        return (0);
    }

    hash_table_t *ht = target->ht;
    for (u64 i = 0; i <= ht->mask; i++)
    {
        hash_entry_t *e = ht->buckets[i];
        while (e)
        {
            if ((e->type & HTT_FUN) && e->seq == seq)
            {
                hash_fun_t *hf = (hash_fun_t *)e;
                dbg_printf("DBG:FUNC_DBG seq=%u dbg=%p vars=%u\n",
                           seq, hf->dbg,
                           hf->dbg ? hf->dbg->var_count : 0);
                return hf->dbg;
            }
            e = e->next;
        }
    }

    dbg_printf("DBG:FUNC_DBG seq=%u NOT_FOUND\n", seq);
    return (0);
}

i64 dbg_read_local_i64(debug_session_t *s, i64 rbp_offset)
{
    u64 addr = s->stopped_rbp + (u64)rbp_offset;
    return *(volatile i64 *)addr;
}

u64 dbg_read_local_f64_bits(debug_session_t *s, i64 rbp_offset)
{
    u64 addr = s->stopped_rbp + (u64)rbp_offset;
    return *(volatile u64 *)addr;
}

void *dbg_read_local_ptr(debug_session_t *s, i64 rbp_offset)
{
    u64 addr = s->stopped_rbp + (u64)rbp_offset;
    return (void *)*(volatile u64 *)addr;
}

/* ==================================================================== */
/*  Exception handlers -- called from isr_dispatch                       */
/* ==================================================================== */

static bool _jit_poll_service(void)
{
    uint64_t flags = cpu_save_cli();
    bool serviced = (g_jit_poll != 0);
    bool do_resched = (g_jit_resched != 0);
    g_jit_poll = 0;
    g_jit_resched = 0;
    cpu_restore_flags(flags);

    if (do_resched)
    {
        task_yield();
        serviced = true;
    }
    return serviced;
}

/* W-0012: full 7-step BP stop flow */
void dbg_bp_handler(registers_t *r)
{
    u64 addr = r->rip - 1;
    debug_session_t *s = g_dbg_session;

    if (!s)
    {
        /* no debug session -- check if Ctrl+Shift+C abort requested */
        if (g_jit_break)
        {
            g_jit_poll = 0;
            if (!g_jit_abort_active)
            {
                g_jit_break = 0;
            }
            else if (g_jit_abort_task == (void *)task_current())
            {
                g_jit_break = 0;
                k_longjmp(&g_jit_abort_buf, 1);
                /* unreachable */
            }
        }

        _jit_poll_service();
        return;
    }

    /* find the breakpoint that fired */
    dbg_breakpoint_t *bp = dbg_bp_find_by_addr(s, addr);
    if (!bp)
    {
        /* stop-at-first-line: temporary BP at first stmt_map entry */
        if (s->first_stop_addr && addr == s->first_stop_addr)
        {
            /* restore original byte and rewind RIP */
            *(volatile u8 *)addr = s->first_stop_byte;
            s->first_stop_addr = 0;
            r->rip = addr;

            u32 line = 0;
            stmt_entry_t *se = _stmt_find_by_addr(s->stmt_map, addr);
            if (se)
            {
                line = se->source_line;
            }
            s->trap_frame = r;
            s->stop_reason = DBG_STOP_STEP;
            s->stopped_addr = addr;
            s->stopped_line = line;
            s->stopped_rbp = r->rbp;
            s->step_mode = DBG_STEP_NONE;
            s->stop_generation++;

            dbg_printf("DBG:#BP FIRST_STOP addr=0x%llx line=%u gen=%u\n",
                       (unsigned long long)addr, line, s->stop_generation);

            task_t *self = task_current();
            self->state = TASK_DEBUG_STOPPED;
            if (self->parent)
            {
                event_set_focused(self->parent);
            }
            task_yield();
            return;
        }

        /* no planted BP here -- check for inline break-check INT3 */
        if (g_jit_break)
        {
            g_jit_break = 0;
            g_jit_poll = 0;
            /* do NOT rewind RIP -- inline INT3 is permanent code */
            u32 line = 0;
            stmt_entry_t *se = _stmt_find_nearest_after(s->stmt_map, addr);
            if (se)
            {
                line = se->source_line;
            }
            s->trap_frame = r;
            s->stop_reason = DBG_STOP_USER_BREAK;
            s->stopped_addr = addr;
            s->stopped_line = line;
            s->stopped_rbp = r->rbp;
            s->step_mode = DBG_STEP_NONE;
            s->stop_generation++;

            dbg_printf("DBG:#BP BREAK addr=0x%llx line=%u gen=%u\n",
                       (unsigned long long)addr, line, s->stop_generation);

            task_t *self = task_current();
            self->state = TASK_DEBUG_STOPPED;
            if (self->parent)
            {
                event_set_focused(self->parent);
            }
            task_yield();
            return;
        }
        bool serviced = _jit_poll_service();
        if (!serviced)
        {
            dbg_printf("DBG:#BP stray addr=0x%llx\n", (unsigned long long)addr);
        }
        return;
    }

    /* (1-3) unplant, rewind rip */
    dbg_bp_unplant(bp);
    r->rip = addr;
    bp->needs_replant = true;

    /* (4) look up source line from stmt_map */
    u32 line = bp->line;
    stmt_entry_t *se = _stmt_find_by_addr(s->stmt_map, addr);
    if (se)
    {
        line = se->source_line;
    }

    /* (5) record stop state */
    s->trap_frame = r;
    s->stop_reason = DBG_STOP_BREAKPOINT;
    s->stopped_addr = addr;
    s->stopped_line = line;
    s->stopped_rbp = r->rbp;
    s->step_mode = DBG_STEP_NONE;
    s->stop_generation++;

    dbg_printf("DBG:#BP addr=0x%llx line=%u gen=%u\n",
               (unsigned long long)addr, line, s->stop_generation);

    /* (6) debug-stop: immune to event_post_focused / task_wake */
    task_t *self = task_current();
    self->state = TASK_DEBUG_STOPPED;
    if (self->parent)
    {
        event_set_focused(self->parent);
    }
    task_yield();
}

/* W-0015: full #DB handler -- TF stepping + replant */
void dbg_db_handler(registers_t *r)
{
    debug_session_t *s = g_dbg_session;

    /* (1) always clear TF first */
    dbg_clear_tf(r);

    if (!s)
    {
        return;
    }

    /* (2) replant any breakpoints that were unplanted for step-past */
    for (u32 i = 0; i < s->bp_count; i++)
    {
        if (s->breakpoints[i].needs_replant && s->breakpoints[i].enabled)
        {
            dbg_bp_plant(&s->breakpoints[i]);
            s->breakpoints[i].needs_replant = false;
        }
    }

    /* (3) if not stepping, we're done (was just a replant #DB) */
    if (s->step_mode == DBG_STEP_NONE)
    {
        return;
    }

    /* (4) look up current rip in stmt_map */
    stmt_entry_t *se = _stmt_find_by_addr(s->stmt_map, r->rip);
    if (!se)
    {
        /* not at a statement boundary -- re-enable TF and continue */
        dbg_set_tf(r);
        return;
    }

    /* (5) evaluate step condition */
    bool stop = false;
    switch (s->step_mode)
    {
        case DBG_STEP_INTO:
            if (se->source_line != s->step_saved_line
                || s->frame_depth != s->step_saved_depth)
            {
                stop = true;
            }
            break;
        case DBG_STEP_OVER:
            if (s->frame_depth <= s->step_saved_depth
                && se->source_line != s->step_saved_line)
            {
                stop = true;
            }
            break;
        case DBG_STEP_OUT:
            if (s->frame_depth < s->step_saved_depth)
            {
                stop = true;
            }
            break;
        default:
            break;
    }

    if (!stop)
    {
        /* condition not met -- re-enable TF and continue */
        dbg_set_tf(r);
        return;
    }

    /* (6) stop: record state and sleep */
    s->trap_frame = r;
    s->stop_reason = DBG_STOP_STEP;
    s->stopped_addr = r->rip;
    s->stopped_line = se->source_line;
    s->stopped_rbp = r->rbp;
    s->step_mode = DBG_STEP_NONE;
    s->stop_generation++;

    dbg_printf("DBG:#DB STEP addr=0x%llx line=%u depth=%u gen=%u\n",
               (unsigned long long)r->rip, se->source_line,
               s->frame_depth, s->stop_generation);

    /* debug-stop: immune to event_post_focused / task_wake */
    task_t *self = task_current();
    self->state = TASK_DEBUG_STOPPED;
    if (self->parent)
    {
        event_set_focused(self->parent);
    }
    task_yield();
}

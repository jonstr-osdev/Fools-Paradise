/*************************************************************************************//*
/
/ JON-STR 03-2026
/  - Source-level JIT debugger -- INT3/TF stepping, breakpoints, locals
/  - Target-task isolation + IF=0 trap-gate step-off + fast step-over/out
/  - Paradise owns the UI; F5-child is the debug target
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
#include "arch/smp.h"
#include "mm/pmm.h"
#include "mm/code_heap.h"
#include "dbg.h"

/* one active debug session at a time */
debug_session_t *g_dbg_session = (0);

/* ==================================================================== */
/*  Target isolation & address validation helpers                       */
/* ==================================================================== */

static bool _is_target_task(debug_session_t *s)
{
    task_t *t = task_current();
    return s && t && s->target_task_id != 0 && (u32)t->id == s->target_task_id;
}

static bool _target_alive(debug_session_t *s)
{
    return s && s->target_task_id != 0 && task_find(s->target_task_id) != (0);
}

static bool _addr_is_ram(u64 addr, u64 size)
{
    return addr >= 0x100000ULL && pmm_is_ram_range(addr, size);
}

static bool _addr_in_target_jit(debug_session_t *s, task_t *target, u64 addr)
{
    if (!s || !target)
    {
        return false;
    }
    if (code_heap_contains(&target->code_heap, addr))
    {
        return true;
    }
    return (s->top_code_limit > s->top_code_base
            && addr >= s->top_code_base
            && addr < s->top_code_limit);
}

/* ==================================================================== */
/*  Fast step-resume temporary return trap                              */
/* ==================================================================== */

static void _step_resume_clear(debug_session_t *s)
{
    if (!s)
    {
        return;
    }
    if (s->step_resume_planted && s->step_resume_addr && _target_alive(s))
    {
        if (_addr_is_ram(s->step_resume_addr, 1))
        {
            *(volatile u8 *)s->step_resume_addr = s->step_resume_byte;
        }
    }
    s->step_resume_addr = 0;
    s->step_resume_byte = 0;
    s->step_resume_planted = false;
    s->step_resume_replant = false;
    s->step_caller_rbp = 0;
}

static bool _step_resume_plant(debug_session_t *s, u64 ret_addr, u64 caller_rbp)
{
    if (!s || !_target_alive(s))
    {
        return false;
    }
    task_t *target = task_find(s->target_task_id);
    if (!target)
    {
        return false;
    }
    if (ret_addr < 0x100000ULL || !pmm_is_ram_range(ret_addr, 1))
    {
        return false;
    }
    if (!_addr_in_target_jit(s, target, ret_addr))
    {
        return false;
    }

    /* If an enabled user BP already covers ret_addr, keep it intact without overwriting 0xCC */
    for (u32 i = 0; i < s->bp_count; i++)
    {
        dbg_breakpoint_t *bp = &s->breakpoints[i];
        if (bp->enabled && bp->planted_addr == ret_addr
            && (bp->is_planted || bp->needs_replant))
        {
            _step_resume_clear(s);
            s->step_resume_addr = ret_addr;
            s->step_caller_rbp = caller_rbp;
            return true;
        }
    }

    if (*(volatile u8 *)ret_addr == 0xCC)
    {
        return false;
    }

    _step_resume_clear(s);
    s->step_resume_addr = ret_addr;
    s->step_resume_byte = *(volatile u8 *)ret_addr;
    *(volatile u8 *)ret_addr = 0xCC;
    s->step_resume_planted = true;
    s->step_resume_replant = false;
    s->step_caller_rbp = caller_rbp;
    return true;
}

/* ==================================================================== */
/*  Session lifecycle                                                   */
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

void dbg_session_reset_child(debug_session_t *s, bool child_alive)
{
    if (!s)
    {
        return;
    }

    bool can_write_child = (child_alive && _target_alive(s));
    if (can_write_child)
    {
        _step_resume_clear(s);
        for (u32 i = 0; i < s->bp_count; i++)
        {
            if (s->breakpoints[i].is_planted)
            {
                dbg_bp_unplant(&s->breakpoints[i]);
            }
        }
        if (s->first_stop_addr && _addr_is_ram(s->first_stop_addr, 1))
        {
            *(volatile u8 *)s->first_stop_addr = s->first_stop_byte;
        }
    }

    /* Preserve BP (line, enabled) and bp_count; clear live patch addresses */
    for (u32 i = 0; i < s->bp_count; i++)
    {
        s->breakpoints[i].planted_addr = 0;
        s->breakpoints[i].saved_byte = 0;
        s->breakpoints[i].is_planted = false;
        s->breakpoints[i].needs_replant = false;
    }

    /* Zero child-heap pointers without calling free() from parent heap */
    s->stmt_map = (0);
    s->probe_map = (0);
    s->top_level_dbg = (0);

    s->target_task_id = 0;
    s->stop_reason = DBG_STOP_NONE;
    s->stopped_probe = 0;
    s->stopped_addr = 0;
    s->stopped_rbp = 0;
    s->stopped_line = 0;
    s->trap_frame = (0);

    s->step_mode = DBG_STEP_NONE;
    s->step_saved_depth = 0;
    s->step_saved_line = 0;
    s->frame_depth = 0;

    s->stop_at_first = false;
    s->first_stop_addr = 0;
    s->first_stop_byte = 0;

    s->top_code_base = 0;
    s->top_code_limit = 0;

    s->step_resume_addr = 0;
    s->step_resume_byte = 0;
    s->step_resume_planted = false;
    s->step_resume_replant = false;
    s->step_caller_rbp = 0;

    s->passthrough_bp = (0);
    s->passthrough_task_id = 0;
    s->passthrough_stepped_rip = 0;
    s->passthrough_saved_if = false;

    s->replant_task_id = 0;
    s->replant_stepped_rip = 0;
    s->replant_saved_if = false;

    if (g_dbg_session == s)
    {
        g_dbg_session = (0);
    }
}

void dbg_session_destroy(debug_session_t *s)
{
    if (!s)
    {
        return;
    }
    dbg_session_reset_child(s, _target_alive(s));
    free(s);
}

void dbg_replant_passthrough_for_task(uint32_t task_id)
{
    debug_session_t *s = g_dbg_session;
    if (!s || task_id == 0)
    {
        return;
    }

    uint64_t flags = cpu_save_cli();
    if (s->passthrough_bp && s->passthrough_task_id == task_id)
    {
        if (_target_alive(s) && s->passthrough_bp->enabled)
        {
            dbg_bp_plant(s->passthrough_bp);
        }
        s->passthrough_bp = (0);
        s->passthrough_task_id = 0;
        s->passthrough_stepped_rip = 0;
        s->passthrough_saved_if = false;
    }
    cpu_restore_flags(flags);
}

/* ==================================================================== */
/*  stmt_map lookups                                                    */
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

/* stmt_map lookup: find first live entry for an exact source line */
static stmt_entry_t *_stmt_find_by_line(stmt_map_t *sm, u32 line)
{
    if (!sm)
    {
        return (0);
    }
    for (u32 i = 0; i < sm->count; i++)
    {
        stmt_entry_t *e = &sm->entries[i];
        if (e->retired != 0)
        {
            continue;
        }
        if (e->source_line == line)
        {
            return e;
        }
    }
    return (0);
}

/* stmt_map lookup: find live entry with smallest source_line >= line */
static stmt_entry_t *_stmt_find_snap(stmt_map_t *sm, u32 line)
{
    stmt_entry_t *exact = _stmt_find_by_line(sm, line);
    if (exact)
    {
        return exact;
    }
    if (!sm)
    {
        return (0);
    }
    stmt_entry_t *snap = (0);
    for (u32 i = 0; i < sm->count; i++)
    {
        stmt_entry_t *e = &sm->entries[i];
        if (e->retired != 0)
        {
            continue;
        }
        if (e->source_line > line)
        {
            if (!snap || e->source_line < snap->source_line)
            {
                snap = e;
            }
        }
    }
    return snap;
}

/* ==================================================================== */
/*  INT3 byte-patch plant / unplant & unified live breakpoints          */
/* ==================================================================== */

void dbg_bp_plant(dbg_breakpoint_t *bp)
{
    if (!bp || !bp->planted_addr || bp->is_planted)
    {
        return;
    }
    if (!_addr_is_ram(bp->planted_addr, 1))
    {
        return;
    }
    bp->saved_byte = *(volatile u8 *)bp->planted_addr;
    *(volatile u8 *)bp->planted_addr = 0xCC;
    bp->is_planted = true;
}

void dbg_bp_unplant(dbg_breakpoint_t *bp)
{
    if (!bp || !bp->planted_addr || !bp->is_planted)
    {
        return;
    }
    if (!_addr_is_ram(bp->planted_addr, 1))
    {
        bp->is_planted = false;
        return;
    }
    *(volatile u8 *)bp->planted_addr = bp->saved_byte;
    bp->is_planted = false;
}

static void _bp_bind_and_plant(debug_session_t *s, dbg_breakpoint_t *bp)
{
    if (!s || !bp || !bp->enabled)
    {
        return;
    }
    if (bp->is_planted)
    {
        return;
    }
    if (!s->stmt_map || !_target_alive(s))
    {
        return;
    }

    if (!bp->planted_addr)
    {
        stmt_entry_t *se = _stmt_find_snap(s->stmt_map, bp->line);
        if (!se)
        {
            dbg_printf("DBG:BP_NO_MATCH line=%u\n", bp->line);
            return;
        }
        bp->planted_addr = se->code_addr;
    }

    u64 addr = bp->planted_addr;
    if (!_addr_is_ram(addr, 1))
    {
        bp->planted_addr = 0;
        return;
    }

    if (s->first_stop_addr && addr == s->first_stop_addr)
    {
        *(volatile u8 *)addr = s->first_stop_byte;
        s->first_stop_addr = 0;
        s->first_stop_byte = 0;
    }
    if (s->step_resume_planted && addr == s->step_resume_addr)
    {
        _step_resume_clear(s);
    }

    if (s->stop_reason != DBG_STOP_NONE && addr == s->stopped_addr)
    {
        bp->saved_byte = *(volatile u8 *)addr;
        bp->is_planted = false;
        bp->needs_replant = true;
        return;
    }

    /* Avoid overwriting an existing planted BP snapped to the same address */
    dbg_breakpoint_t *existing = dbg_bp_find_by_addr(s, addr);
    if (existing && existing != bp)
    {
        bp->saved_byte = existing->saved_byte;
        bp->is_planted = false;
        bp->needs_replant = false;
        return;
    }

    dbg_bp_plant(bp);
    dbg_printf("DBG:BP_PLANTED line=%u addr=0x%llx\n",
               bp->line, (unsigned long long)bp->planted_addr);
}

void dbg_plant_pending_bps(debug_session_t *s)
{
    if (!s || !s->stmt_map || !_target_alive(s))
    {
        return;
    }
    for (u32 i = 0; i < s->bp_count; i++)
    {
        dbg_breakpoint_t *bp = &s->breakpoints[i];
        if (bp->enabled && !bp->is_planted)
        {
            _bp_bind_and_plant(s, bp);
        }
    }
}

void dbg_bp_add(debug_session_t *s, u32 line)
{
    if (!s)
    {
        return;
    }

    /* already have a BP on this line? */
    for (u32 i = 0; i < s->bp_count; i++)
    {
        if (s->breakpoints[i].line == line)
        {
            s->breakpoints[i].enabled = true;
            _bp_bind_and_plant(s, &s->breakpoints[i]);
            dbg_printf("DBG:BP_ADD re-enable line=%u\n", line);
            return;
        }
    }

    if (s->bp_count >= DBG_MAX_BREAKPOINTS)
    {
        dbg_printf("DBG:BP_ADD full count=%u line=%u\n", s->bp_count, line);
        return;
    }

    dbg_breakpoint_t *bp = &s->breakpoints[s->bp_count];
    memset(bp, 0, sizeof(*bp));
    bp->line = line;
    bp->enabled = true;
    s->bp_count++;

    _bp_bind_and_plant(s, bp);
    dbg_printf("DBG:BP_ADD line=%u count=%u\n", line, s->bp_count);
}

void dbg_bp_remove(debug_session_t *s, u32 line)
{
    if (!s)
    {
        return;
    }
    for (u32 i = 0; i < s->bp_count; i++)
    {
        if (s->breakpoints[i].line == line)
        {
            if (s->breakpoints[i].is_planted && _target_alive(s))
            {
                dbg_bp_unplant(&s->breakpoints[i]);
            }
            if (s->passthrough_bp == &s->breakpoints[i])
            {
                s->passthrough_bp = (0);
                s->passthrough_task_id = 0;
            }
            else if (s->passthrough_bp > &s->breakpoints[i] &&
                     s->passthrough_bp < &s->breakpoints[s->bp_count])
            {
                s->passthrough_bp--;
            }
            for (u32 j = i; j < s->bp_count - 1; j++)
            {
                s->breakpoints[j] = s->breakpoints[j + 1];
            }
            s->bp_count--;
            memset(&s->breakpoints[s->bp_count], 0, sizeof(dbg_breakpoint_t));
            dbg_plant_pending_bps(s);
            dbg_printf("DBG:BP_REM line=%u count=%u\n", line, s->bp_count);
            return;
        }
    }
}

dbg_breakpoint_t *dbg_bp_find_by_addr(debug_session_t *s, u64 addr)
{
    if (!s)
    {
        return (0);
    }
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
    if (!s || len == 0 || !_target_alive(s))
    {
        return;
    }
    for (u32 i = 0; i < s->bp_count; i++)
    {
        dbg_breakpoint_t *bp = &s->breakpoints[i];
        if (bp->is_planted && bp->planted_addr >= base && (bp->planted_addr - base) < len)
        {
            dbg_bp_unplant(bp);
        }
    }
}

/* ==================================================================== */
/*  Legacy BP API wrappers                                              */
/* ==================================================================== */

void dbg_add_breakpoint(debug_session_t *s, u32 line)
{
    dbg_bp_add(s, line);
}

void dbg_remove_breakpoint(debug_session_t *s, u32 line)
{
    dbg_bp_remove(s, line);
}

void dbg_toggle_breakpoint(debug_session_t *s, u32 line)
{
    if (!s)
    {
        return;
    }
    for (u32 i = 0; i < s->bp_count; i++)
    {
        if (s->breakpoints[i].line == line)
        {
            dbg_bp_remove(s, line);
            return;
        }
    }
    dbg_bp_add(s, line);
}

void dbg_disable_toggle(debug_session_t *s, u32 line)
{
    if (!s)
    {
        return;
    }
    for (u32 i = 0; i < s->bp_count; i++)
    {
        if (s->breakpoints[i].line == line)
        {
            dbg_breakpoint_t *bp = &s->breakpoints[i];
            bp->enabled = !bp->enabled;
            if (bp->enabled)
            {
                _bp_bind_and_plant(s, bp);
            }
            else
            {
                if (bp->is_planted && _target_alive(s))
                {
                    dbg_bp_unplant(bp);
                }
                bp->is_planted = false;
                bp->needs_replant = false;
                dbg_plant_pending_bps(s);
            }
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
/*  TF / IF / pushf step-off helpers                                    */
/* ==================================================================== */

static void dbg_set_tf(registers_t *r)
{
    r->rflags |= (1ULL << 8);
}

static void dbg_clear_tf(registers_t *r)
{
    r->rflags &= ~(1ULL << 8);
}

static bool _has_pending_replant(debug_session_t *s)
{
    if (!s)
    {
        return false;
    }
    if (s->step_resume_replant)
    {
        return true;
    }
    for (u32 i = 0; i < s->bp_count; i++)
    {
        if (s->breakpoints[i].needs_replant && s->breakpoints[i].enabled)
        {
            return true;
        }
    }
    return false;
}

static void _arm_replant_tf(debug_session_t *s, registers_t *r)
{
    if (!s || !r)
    {
        return;
    }
    s->replant_task_id = s->target_task_id;
    s->replant_stepped_rip = r->rip;
    s->replant_saved_if = (r->rflags & 0x200ULL) != 0;
    r->rflags = (r->rflags & ~0x200ULL) | 0x100ULL;
}

static int _scan_opcode(u64 rip, bool *out_has_66)
{
    if (out_has_66)
    {
        *out_has_66 = false;
    }
    if (!rip)
    {
        return -1;
    }
    u64 ip = rip;
    for (u32 i = 0; i < 15; i++)
    {
        if (!_addr_is_ram(ip, 1))
        {
            return -1;
        }
        u8 b = *(volatile u8 *)ip;
        if (b == 0x66)
        {
            if (out_has_66)
            {
                *out_has_66 = true;
            }
            ip++;
            continue;
        }
        if (b == 0x26 || b == 0x2E || b == 0x36 || b == 0x3E
            || b == 0x64 || b == 0x65 || b == 0x67
            || b == 0xF0 || b == 0xF2 || b == 0xF3
            || (b >= 0x40 && b <= 0x4F))
        {
            ip++;
            continue;
        }
        return (int)b;
    }
    return -1;
}

static void _fixup_stepped_pushf(u64 stepped_rip, registers_t *r, bool saved_if)
{
    if (!r || !stepped_rip)
    {
        return;
    }
    bool has_66 = false;
    int op = _scan_opcode(stepped_rip, &has_66);
    if (op != 0x9C)
    {
        return;
    }

    if (has_66)
    {
        if (!_addr_is_ram(r->rsp, sizeof(u16)))
        {
            return;
        }
        u16 f = *(volatile u16 *)r->rsp;
        f &= (u16)~0x0100U;
        if (saved_if)
        {
            f |= (u16)0x0200U;
        }
        else
        {
            f &= (u16)~0x0200U;
        }
        *(volatile u16 *)r->rsp = f;
    }
    else
    {
        if (!_addr_is_ram(r->rsp, sizeof(u64)))
        {
            return;
        }
        u64 f = *(volatile u64 *)r->rsp;
        f &= ~0x0100ULL;
        if (saved_if)
        {
            f |= 0x0200ULL;
        }
        else
        {
            f &= ~0x0200ULL;
        }
        *(volatile u64 *)r->rsp = f;
    }
}

static void _restore_stepped_if(u64 stepped_rip, registers_t *r, bool saved_if)
{
    if (!r)
    {
        return;
    }
    int op = _scan_opcode(stepped_rip, (0));
    /* Preserve IF if the single-stepped instruction itself modified IF */
    if (op == 0xFA || op == 0xFB || op == 0x9D)
    {
        return;
    }
    if (saved_if)
    {
        r->rflags |= 0x200ULL;
    }
    else
    {
        r->rflags &= ~0x200ULL;
    }
}

/* ==================================================================== */
/*  Stepping commands (R1: INT3 + TF)                                   */
/* ==================================================================== */

static void _wake_target(debug_session_t *s, bool focus)
{
    task_t *target = (s && s->target_task_id != 0) ? task_find(s->target_task_id) : (0);
    if (target)
    {
        task_debug_wake(target);
        if (focus && target->window)
        {
            wm_focus(target->window);
        }
    }
}

void dbg_continue(debug_session_t *s)
{
    if (!s)
    {
        return;
    }
    dbg_printf("DBG:CONTINUE from line=%u depth=%u\n", s->stopped_line, s->frame_depth);
    _step_resume_clear(s);
    s->stop_reason = DBG_STOP_NONE;
    s->step_mode = DBG_STEP_NONE;

    if (s->trap_frame)
    {
        if (_has_pending_replant(s))
        {
            _arm_replant_tf(s, s->trap_frame);
        }
        else
        {
            dbg_clear_tf(s->trap_frame);
        }
    }

    s->trap_frame = (0);
    _wake_target(s, true);
}

void dbg_step_into(debug_session_t *s)
{
    if (!s)
    {
        return;
    }
    dbg_printf("DBG:STEP_INTO from line=%u depth=%u\n", s->stopped_line, s->frame_depth);
    _step_resume_clear(s);
    s->step_mode = DBG_STEP_INTO;
    s->step_saved_depth = s->frame_depth;
    s->step_saved_line = s->stopped_line;
    s->stop_reason = DBG_STOP_NONE;

    if (s->trap_frame)
    {
        if (_has_pending_replant(s))
        {
            _arm_replant_tf(s, s->trap_frame);
        }
        else
        {
            dbg_set_tf(s->trap_frame);
        }
    }

    s->trap_frame = (0);
    _wake_target(s, false);
}

void dbg_step_over(debug_session_t *s)
{
    if (!s)
    {
        return;
    }
    dbg_printf("DBG:STEP_OVER from line=%u depth=%u\n", s->stopped_line, s->frame_depth);
    _step_resume_clear(s);
    s->step_mode = DBG_STEP_OVER;
    s->step_saved_depth = s->frame_depth;
    s->step_saved_line = s->stopped_line;
    s->stop_reason = DBG_STOP_NONE;

    if (s->trap_frame)
    {
        if (_has_pending_replant(s))
        {
            _arm_replant_tf(s, s->trap_frame);
        }
        else
        {
            dbg_set_tf(s->trap_frame);
        }
    }

    s->trap_frame = (0);
    _wake_target(s, false);
}

void dbg_step_out(debug_session_t *s)
{
    if (!s)
    {
        return;
    }
    dbg_printf("DBG:STEP_OUT from line=%u depth=%u\n", s->stopped_line, s->frame_depth);
    _step_resume_clear(s);
    s->step_mode = DBG_STEP_OUT;
    s->step_saved_depth = s->frame_depth;
    s->step_saved_line = s->stopped_line;
    s->stop_reason = DBG_STOP_NONE;

    if (s->trap_frame)
    {
        bool planted = false;
        if (s->frame_depth > 0 && _addr_is_ram(s->stopped_rbp, 16))
        {
            u64 caller_rbp = *(volatile u64 *)s->stopped_rbp;
            u64 ret_addr = *(volatile u64 *)(s->stopped_rbp + 8);
            planted = _step_resume_plant(s, ret_addr, caller_rbp);
        }

        if (planted)
        {
            if (_has_pending_replant(s))
            {
                _arm_replant_tf(s, s->trap_frame);
            }
            else
            {
                dbg_clear_tf(s->trap_frame);
            }
        }
        else if (s->frame_depth == 0)
        {
            s->step_mode = DBG_STEP_NONE;
            if (_has_pending_replant(s))
            {
                _arm_replant_tf(s, s->trap_frame);
            }
            else
            {
                dbg_clear_tf(s->trap_frame);
            }
        }
        else
        {
            if (_has_pending_replant(s))
            {
                _arm_replant_tf(s, s->trap_frame);
            }
            else
            {
                dbg_set_tf(s->trap_frame);
            }
        }
    }

    s->trap_frame = (0);
    _wake_target(s, false);
}

/* ==================================================================== */
/*  Control task lookup                                                 */
/* ==================================================================== */

task_t *dbg_get_control_task(void)
{
    debug_session_t *s = g_dbg_session;
    if (!s || s->target_task_id == 0)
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

u32 dbg_find_line_for_addr(debug_session_t *s, u64 addr)
{
    if (!s || !s->stmt_map || addr == 0)
    {
        return 0;
    }
    stmt_entry_t *best = (0);
    for (u32 i = 0; i < s->stmt_map->count; i++)
    {
        stmt_entry_t *e = &s->stmt_map->entries[i];
        if (e->retired != 0 || e->code_addr == 0 || e->code_addr > addr)
        {
            continue;
        }
        if (!best || e->code_addr >= best->code_addr)
        {
            best = e;
        }
    }
    return best ? best->source_line : 0;
}

/* ==================================================================== */
/*  Depth tracking -- called from JIT code at IC_ENTER / IC_LEAVE       */
/* ==================================================================== */

void _dbg_enter(void)
{
    debug_session_t *s = g_dbg_session;
    if (!_is_target_task(s))
    {
        return;
    }
    s->frame_depth++;
}

void _dbg_leave(void)
{
    debug_session_t *s = g_dbg_session;
    if (!_is_target_task(s))
    {
        return;
    }
    if (s->frame_depth > 0)
    {
        s->frame_depth--;
    }
}

/* ==================================================================== */
/*  Locals inspection                                                   */
/* ==================================================================== */

debug_info_t *dbg_get_func_debug_info(debug_session_t *s)
{
    if (!s)
    {
        return (0);
    }

    if (s->target_task_id != 0 && s->stopped_addr != 0)
    {
        task_t *target = task_find(s->target_task_id);
        if (target)
        {
            for (retired_code_node_t *rc = target->retired_code; rc; rc = rc->next)
            {
                if (rc->code_ptr
                    && s->stopped_addr >= (u64)rc->code_ptr
                    && s->stopped_addr < (u64)rc->code_ptr + rc->code_size)
                {
                    dbg_printf("DBG:FUNC_DBG retired seq=%u dbg=%p vars=%u\n",
                               rc->func_seq, rc->dbg,
                               rc->dbg ? rc->dbg->var_count : 0);
                    return (debug_info_t *)rc->dbg;
                }
            }
        }
    }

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

    if (s->target_task_id == 0)
    {
        return (0);
    }
    task_t *target = task_find(s->target_task_id);
    if (!target || !target->ht)
    {
        return (0);
    }

    for (hash_table_t *ht = target->ht; ht; ht = ht->parent)
    {
        if (!ht->buckets)
        {
            continue;
        }
        for (u64 i = 0; i <= ht->mask; i++)
        {
            hash_entry_t *e = ht->buckets[i];
            while (e)
            {
                if ((e->type & HTT_FUN) && e->seq == seq)
                {
                    hash_fun_t *hf = (hash_fun_t *)e;
                    u64 fn_start = (u64)hf->exe_addr;
                    if (fn_start && hf->code_size > 0 &&
                        s->stopped_addr >= fn_start &&
                        s->stopped_addr < fn_start + hf->code_size)
                    {
                        dbg_printf("DBG:FUNC_DBG seq=%u dbg=%p vars=%u\n",
                                   seq, hf->dbg,
                                   hf->dbg ? hf->dbg->var_count : 0);
                        return hf->dbg;
                    }
                }
                e = e->next;
            }
        }
    }

    dbg_printf("DBG:FUNC_DBG seq=%u NOT_FOUND\n", seq);
    return (0);
}

i64 dbg_read_local_i64(debug_session_t *s, i64 rbp_offset)
{
    if (!s || !s->stopped_rbp)
    {
        return 0;
    }
    u64 addr = s->stopped_rbp + (u64)rbp_offset;
    if (!_addr_is_ram(addr, sizeof(i64)))
    {
        return 0;
    }
    return *(volatile i64 *)addr;
}

u64 dbg_read_local_f64_bits(debug_session_t *s, i64 rbp_offset)
{
    if (!s || !s->stopped_rbp)
    {
        return 0;
    }
    u64 addr = s->stopped_rbp + (u64)rbp_offset;
    if (!_addr_is_ram(addr, sizeof(u64)))
    {
        return 0;
    }
    return *(volatile u64 *)addr;
}

void *dbg_read_local_ptr(debug_session_t *s, i64 rbp_offset)
{
    if (!s || !s->stopped_rbp)
    {
        return (0);
    }
    u64 addr = s->stopped_rbp + (u64)rbp_offset;
    if (!_addr_is_ram(addr, sizeof(u64)))
    {
        return (0);
    }
    return (void *)*(volatile u64 *)addr;
}

/* ==================================================================== */
/*  Exception handlers -- called from isr_dispatch                      */
/* ==================================================================== */

static bool _jit_poll_service(void)
{
    uint64_t flags = cpu_save_cli();
    bool serviced = (g_jit_poll != 0);
    bool do_resched = (g_jit_resched != 0);
    task_set_jit_poll(0);
    g_jit_resched = 0;
    cpu_restore_flags(flags);

    if (do_resched)
    {
        task_yield();
        serviced = true;
    }
    return serviced;
}

static bool _stop_condition_met(debug_session_t *s, stmt_entry_t *se)
{
    if (!s || !se)
    {
        return false;
    }
    switch (s->step_mode)
    {
        case DBG_STEP_INTO:
            return (se->source_line != s->step_saved_line
                    || s->frame_depth != s->step_saved_depth);
        case DBG_STEP_OVER:
            return (s->frame_depth <= s->step_saved_depth
                    && se->source_line != s->step_saved_line);
        case DBG_STEP_OUT:
            return (s->frame_depth < s->step_saved_depth);
        default:
            return false;
    }
}

static bool _addr_in_uninstrumented_jit_fn(debug_session_t *s, task_t *target, u64 addr)
{
    if (!s || !target || !target->ht || !s->stmt_map)
    {
        return false;
    }
    for (hash_table_t *ht = target->ht; ht; ht = ht->parent)
    {
        if (!ht->buckets)
        {
            continue;
        }
        for (u64 i = 0; i <= ht->mask; i++)
        {
            hash_entry_t *e = ht->buckets[i];
            while (e)
            {
                if (e->type & HTT_FUN)
                {
                    hash_fun_t *hf = (hash_fun_t *)e;
                    u64 lo = (u64)(uintptr_t)hf->exe_addr;
                    u64 hi = lo + (u64)hf->code_size;
                    if (lo != 0 && hf->code_size > 0 && addr >= lo && addr < hi)
                    {
                        stmt_entry_t *se = _stmt_find_nearest_after(s->stmt_map, lo);
                        return (!se || se->code_addr >= hi);
                    }
                }
                e = e->next;
            }
        }
    }
    return false;
}

static bool _try_fast_return_from_frame(debug_session_t *s, registers_t *r)
{
    bool want_fast_ret =
        (s->step_mode == DBG_STEP_OVER && s->frame_depth > s->step_saved_depth)
        || (s->step_mode == DBG_STEP_OUT && s->frame_depth >= s->step_saved_depth)
        || (s->step_mode == DBG_STEP_INTO && s->frame_depth > s->step_saved_depth
            && _addr_in_uninstrumented_jit_fn(s, task_current(), r->rip));
    if (want_fast_ret)
    {
        if (_addr_is_ram(r->rbp, 16))
        {
            u64 caller_rbp = *(volatile u64 *)r->rbp;
            u64 ret_addr = *(volatile u64 *)(r->rbp + 8);
            if (_step_resume_plant(s, ret_addr, caller_rbp))
            {
                return true;
            }
        }
    }
    return false;
}

static void _enter_debug_stop(debug_session_t *s, registers_t *r,
                              dbg_stop_reason_t reason, u64 addr, u32 line)
{
    _step_resume_clear(s);

    if (reason == DBG_STOP_STEP)
    {
        dbg_breakpoint_t *bp = dbg_bp_find_by_addr(s, addr);
        if (bp)
        {
            dbg_bp_unplant(bp);
            bp->needs_replant = true;
        }
    }

    s->trap_frame = r;
    s->stop_reason = reason;
    s->stopped_addr = addr;
    s->stopped_line = line;
    s->stopped_rbp = r->rbp;
    s->step_mode = DBG_STEP_NONE;
    s->stop_generation++;

    task_t *self = task_current();
    self->state = TASK_DEBUG_STOPPED;
    if (self->parent)
    {
        event_set_focused(self->parent);
        task_wake(self->parent);
    }
    task_yield();
}

void dbg_bp_handler(registers_t *r)
{
    /* APs execute submitted jobs directly without BSP scheduler/debugger;
     * ignore g_jit_poll int3 traps on APs so BSP retains poll/resched flags. */
    if (g_smp_ready)
    {
        cpu_t *cpu = smp_this_cpu();
        if (cpu && cpu->cpu_index != 0)
        {
            return;
        }
    }

    u64 addr = r->rip - 1;
    debug_session_t *s = g_dbg_session;

    if (!s || !_is_target_task(s))
    {
        if (s)
        {
            dbg_breakpoint_t *bp = dbg_bp_find_by_addr(s, addr);
            task_t *cur = task_current();
            if (bp && cur)
            {
                dbg_bp_unplant(bp);
                r->rip = addr;
                s->passthrough_bp = bp;
                s->passthrough_task_id = (u32)cur->id;
                s->passthrough_stepped_rip = addr;
                s->passthrough_saved_if = (r->rflags & 0x200ULL) != 0;
                r->rflags = (r->rflags & ~0x200ULL) | 0x100ULL;
                return;
            }
        }

        /* non-target or no session -- check if Ctrl+Shift+C abort requested */
        if (g_jit_break)
        {
            task_set_jit_poll(0);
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

    /* 1. User breakpoint */
    dbg_breakpoint_t *bp = dbg_bp_find_by_addr(s, addr);
    if (bp)
    {
        dbg_bp_unplant(bp);
        r->rip = addr;
        bp->needs_replant = true;

        u32 line = bp->line;
        stmt_entry_t *se = _stmt_find_by_addr(s->stmt_map, addr);
        if (se)
        {
            line = se->source_line;
        }

        dbg_printf("DBG:#BP addr=0x%llx line=%u gen=%u\n",
                   (unsigned long long)addr, line, s->stop_generation + 1);
        _enter_debug_stop(s, r, DBG_STOP_BREAKPOINT, addr, line);
        return;
    }

    /* 2. Fast step-resume temporary breakpoint */
    if (s->step_resume_planted && addr == s->step_resume_addr)
    {
        if (s->step_caller_rbp != 0 && r->rbp != s->step_caller_rbp)
        {
            /* Recursive invocation returned to caller site: step 1 insn IF=0, TF=1 and replant */
            if (_addr_is_ram(addr, 1))
            {
                *(volatile u8 *)addr = s->step_resume_byte;
            }
            r->rip = addr;
            s->step_resume_planted = false;
            s->step_resume_replant = true;
            _arm_replant_tf(s, r);
            return;
        }

        _step_resume_clear(s);
        r->rip = addr;
        stmt_entry_t *se = _stmt_find_by_addr(s->stmt_map, addr);
        if (se && _stop_condition_met(s, se))
        {
            dbg_printf("DBG:#BP STEP_RESUME addr=0x%llx line=%u depth=%u gen=%u\n",
                       (unsigned long long)addr, se->source_line,
                       s->frame_depth, s->stop_generation + 1);
            _enter_debug_stop(s, r, DBG_STOP_STEP, addr, se->source_line);
            return;
        }
        if (s->step_mode != DBG_STEP_NONE)
        {
            dbg_set_tf(r);
        }
        return;
    }

    /* 3. Stop-at-first-line temporary BP */
    if (s->first_stop_addr && addr == s->first_stop_addr)
    {
        if (_addr_is_ram(addr, 1))
        {
            *(volatile u8 *)addr = s->first_stop_byte;
        }
        s->first_stop_addr = 0;
        s->first_stop_byte = 0;
        r->rip = addr;

        u32 line = 0;
        stmt_entry_t *se = _stmt_find_by_addr(s->stmt_map, addr);
        if (se)
        {
            line = se->source_line;
        }

        dbg_printf("DBG:#BP FIRST_STOP addr=0x%llx line=%u gen=%u\n",
                   (unsigned long long)addr, line, s->stop_generation + 1);
        _enter_debug_stop(s, r, DBG_STOP_STEP, addr, line);
        return;
    }

    /* 4. Inline break-check INT3 */
    if (g_jit_break)
    {
        g_jit_break = 0;
        task_set_jit_poll(0);
        /* do NOT rewind RIP -- inline INT3 is permanent code */
        u32 line = 0;
        stmt_entry_t *se = _stmt_find_nearest_after(s->stmt_map, addr);
        if (se)
        {
            line = se->source_line;
        }

        dbg_printf("DBG:#BP BREAK addr=0x%llx line=%u gen=%u\n",
                   (unsigned long long)addr, line, s->stop_generation + 1);
        _enter_debug_stop(s, r, DBG_STOP_USER_BREAK, addr, line);
        return;
    }

    bool serviced = _jit_poll_service();
    if (!serviced)
    {
        dbg_printf("DBG:#BP stray addr=0x%llx\n", (unsigned long long)addr);
    }
}

void dbg_db_handler(registers_t *r)
{
    debug_session_t *s = g_dbg_session;

    /* (1) always clear TF first */
    dbg_clear_tf(r);

    /* (2) non-target passthrough step-off completion */
    if (s && s->passthrough_bp && task_current()
        && (u32)task_current()->id == s->passthrough_task_id)
    {
        _fixup_stepped_pushf(s->passthrough_stepped_rip, r, s->passthrough_saved_if);
        _restore_stepped_if(s->passthrough_stepped_rip, r, s->passthrough_saved_if);
        if (_target_alive(s) && s->passthrough_bp->enabled)
        {
            dbg_bp_plant(s->passthrough_bp);
        }
        s->passthrough_bp = (0);
        s->passthrough_task_id = 0;
        s->passthrough_stepped_rip = 0;
        s->passthrough_saved_if = false;
        return;
    }

    if (!s || !_is_target_task(s))
    {
        return;
    }

    /* (3) target replant step-off IF/pushf restoration */
    if (s->replant_task_id != 0 && s->replant_task_id == s->target_task_id)
    {
        _fixup_stepped_pushf(s->replant_stepped_rip, r, s->replant_saved_if);
        _restore_stepped_if(s->replant_stepped_rip, r, s->replant_saved_if);
        s->replant_task_id = 0;
        s->replant_stepped_rip = 0;
        s->replant_saved_if = false;
    }

    /* (4) replant user BPs and recursive step_resume_replant */
    for (u32 i = 0; i < s->bp_count; i++)
    {
        if (s->breakpoints[i].needs_replant)
        {
            if (s->breakpoints[i].enabled)
            {
                dbg_bp_plant(&s->breakpoints[i]);
            }
            s->breakpoints[i].needs_replant = false;
        }
    }

    if (s->step_resume_replant)
    {
        if (s->step_resume_addr && _addr_is_ram(s->step_resume_addr, 1))
        {
            dbg_breakpoint_t *existing = dbg_bp_find_by_addr(s, s->step_resume_addr);
            if (!existing && *(volatile u8 *)s->step_resume_addr != 0xCC)
            {
                s->step_resume_byte = *(volatile u8 *)s->step_resume_addr;
                *(volatile u8 *)s->step_resume_addr = 0xCC;
                s->step_resume_planted = true;
            }
        }
        s->step_resume_replant = false;
    }

    /* (5) if not stepping, we're done (was a replant #DB) */
    if (s->step_mode == DBG_STEP_NONE)
    {
        _step_resume_clear(s);
        return;
    }

    /* (6) fast step-resume trap already armed: run at native speed with TF=0 */
    if (s->step_resume_planted || s->step_resume_addr != 0)
    {
        return;
    }

    /* (7) look up current rip in stmt_map */
    stmt_entry_t *se = _stmt_find_by_addr(s->stmt_map, r->rip);
    if (!se)
    {
        task_t *target = task_current();
        bool in_jit = _addr_in_target_jit(s, target, r->rip);

        if (s->frame_depth == 0)
        {
            if (!in_jit)
            {
                if (s->step_mode == DBG_STEP_OUT)
                {
                    s->step_mode = DBG_STEP_NONE;
                }
                /* Keep DBG_STEP_OVER / DBG_STEP_INTO with TF=0 so _pre_exec_plant_bps
                   arms first_stop_addr on the next top-level statement. */
                return;
            }
        }
        else
        {
            if (!in_jit)
            {
                if (_addr_is_ram(r->rsp, sizeof(u64)))
                {
                    u64 ret_addr = *(volatile u64 *)r->rsp;
                    if (_step_resume_plant(s, ret_addr, r->rbp))
                    {
                        return;
                    }
                }
            }
            else if (_try_fast_return_from_frame(s, r))
            {
                return;
            }
        }

        /* not at a statement boundary -- re-enable TF and continue */
        dbg_set_tf(r);
        return;
    }

    /* (8) evaluate step condition */
    if (!_stop_condition_met(s, se))
    {
        if (_try_fast_return_from_frame(s, r))
        {
            return;
        }
        /* condition not met -- re-enable TF and continue */
        dbg_set_tf(r);
        return;
    }

    /* (9) stop: record state and sleep */
    dbg_printf("DBG:#DB STEP addr=0x%llx line=%u depth=%u gen=%u\n",
               (unsigned long long)r->rip, se->source_line,
               s->frame_depth, s->stop_generation + 1);
    _enter_debug_stop(s, r, DBG_STOP_STEP, r->rip, se->source_line);
}

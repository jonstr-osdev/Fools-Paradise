/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - Cooperative multitasking -- scheduler + task management
/  - TempleOS style: Ring 0, flat memory, no protection
/  - Round-robin through doubly-linked circular ring
/  - Ownership tree with cascade kill
/  - Dynamic heap-allocated task_t structs
/  - task_yield() = voluntary context switch
/
*//*************************************************************************************/

#include "task/task.h"
#include "fs/fpfs.h"
#include "lang/lang.h"
#include "mm/code_heap.h"
#include "stdlib/stdlib.h"
#include "stdlib/string.h"
#include "video/canvas.h"
#include "video/compositor.h"
#include "video/wm.h"
#include "arch/pit.h"
#include "arch/asm.h"
#include "arch/smp.h"
#include "arch/idt.h"
#include "arch/io.h"
#include "mm/pmm.h"
#include "drivers/keyboard.h"
#include "drivers/hda.h"
#include "dbg/debugger.h"
#include "dbg.h"
#include "../sys/plug.h"
#include "../sys/hook.h"

/* asm routines (context_switch.asm) */
extern void context_switch(task_t *old_task, task_t *new_task);
extern void task_trampoline(void);

static task_t    kernel_task;
static task_t   *current;
static uint32_t  next_id = 0;

volatile int g_jit_poll = 0;
volatile int g_jit_resched = 0;

void task_set_jit_poll(int val)
{
    int norm = val ? 1 : 0;
    g_jit_poll = norm;
    smp_set_bsp_jit_poll((uint32_t)norm);
}

/* deferred free for task_exit (see spec section 16.4) */
static task_t *_pending_free = (0);

static task_t *_find_next_ready_task(task_t *start)
{
    task_t *t = start;
    task_t *idle = (0);

    do
    {
        if (t->state == TASK_READY && t->hotpatch_hold == 0)
        {
            if (t->id != 0)
            {
                return t;
            }
            idle = t;
        }

        t = t->next;
    } while (t != start);

    return idle;
}

int task_has_ready_other(void)
{
    if (!current || !current->next)
    {
        return 0;
    }
    for (task_t *t = current->next; t != current; t = t->next)
    {
        if (t->state == TASK_READY && t->hotpatch_hold == 0 && t->id != 0)
        {
            return 1;
        }
    }
    return 0;
}

static void _sleep_timer_cb(void *ctx)
{
    uint64_t packed = (uint64_t)(uintptr_t)ctx;
    uint32_t task_id = (uint32_t)(packed >> 32);
    uint32_t cookie = (uint32_t)(packed & 0xFFFFFFFFu);
    task_t *t = task_find(task_id);

    if (!t)
    {
        return;
    }
    if (t->sleep_deadline_us == 0 || t->sleep_cookie != cookie)
    {
        return;
    }

    task_wake(t);
}

static void _wake_task_timer_cb(void *ctx)
{
    uint32_t tid = (uint32_t)(uintptr_t)ctx;
    task_t *t = task_find(tid);

    if (t)
    {
        task_wake(t);
    }
}

static void _free_pending(void)
{
    uint64_t flags = cpu_save_cli();
    task_t *dead = _pending_free;
    _pending_free = (0);
    cpu_restore_flags(flags);

    while (dead)
    {
        task_t *next = dead->pending_free_next;
        dead->pending_free_next = (0);
        dbg_serial("TASK:FREE id=");
        dbg_hex32(dead->id);
        dbg_serial("\r\n");
        /* Destroy dying task's heap (including its stack) ONLY after we have
         * switched off its stack onto another task. */
        heap_destroy(&dead->heap);
        heap_free(&kernel_task.heap, dead);
        dead = next;
    }
}

/* ---- ownership tree: link child into parent's child list ---- */

static void _tree_link(task_t *child, task_t *parent)
{
    child->parent = parent;
    child->doc_book = parent ? parent->doc_book : 0;
    child->next_sibling = parent->first_child;
    child->prev_sibling = (0);
    if (parent->first_child)
    {
        parent->first_child->prev_sibling = child;
    }
    parent->first_child = child;
}

/* ---- ownership tree: unlink child from parent's child list ---- */

static void _tree_unlink(task_t *t)
{
    if (t->prev_sibling)
    {
        t->prev_sibling->next_sibling = t->next_sibling;
    }
    else
    {
        if (t->parent)
        {
            t->parent->first_child = t->next_sibling;
        }
    }
    if (t->next_sibling)
    {
        t->next_sibling->prev_sibling = t->prev_sibling;
    }
    t->parent = (0);
    t->next_sibling = (0);
    t->prev_sibling = (0);
}

/* ---- scheduler ring: unlink ---- */

static void _ring_unlink(task_t *t)
{
    t->prev->next = t->next;
    t->next->prev = t->prev;
    t->next = (0);
    t->prev = (0);
}

/* ---- destroy a task's windows and canvases ---- */

static void _destroy_visuals(task_t *t)
{
    wm_destroy_for_task(t->id);

    while (t->canvas_list)
    {
        canvas_t *c = t->canvas_list;
        t->canvas_list = c->next_owned;
        c->next_owned = (0);
        compositor_remove(c);
        /* no canvas_destroy -- heap_destroy bulk-frees all task memory */
    }
}

/* ---- shared per-task teardown (called before heap_destroy) ---- */

static void _teardown_task_resources(task_t *t)
{
    if (!t)
    {
        return;
    }

    /* (0) clear dangling JIT abort state if this task owned it */
    {
        uint64_t fl = cpu_save_cli();
        if (g_jit_abort_task == (void *)t)
        {
            g_jit_abort_active = 0;
            g_jit_abort_task = (0);
            g_jit_break = 0;
        }
        cpu_restore_flags(fl);
    }

    /* (1) replant any stranded passthrough breakpoint owned by this task */
    dbg_replant_passthrough_for_task(t->id);

    /* (2) detach all IRQ bindings and C handlers owned by this task */
    irq_detach_for_task(t->id);

    /* (3) remove any software timers owned by this task */
    timer_remove_for_task(t->id);

    /* (3b) detach any plugin vtables, hooks, audio bus clients & task-owned JIT modules */
    plug_detach_for_task(t->id);
    hook_detach_for_task(t->id);
    hda_detach_for_task(t->id);
    jit_module_detach_for_task(t->id);

    /* clear topbar event target if this task owned it */
    if (event_get_topbar_task() == t)
    {
        event_set_topbar_task((0));
    }

    /* (4) execute registered hardware quiesce writes before freeing DMA */
    for (uint8_t i = 0; i < t->hw_quiesce_count; i++)
    {
        uint64_t addr = t->hw_quiesce[i].addr;
        uint32_t val  = t->hw_quiesce[i].val;
        uint8_t  mode = t->hw_quiesce[i].mode;

        if (addr == 0)
        {
            continue;
        }

        switch (mode)
        {
            case HW_QUIESCE_MMIO32:
                *(volatile uint32_t *)(uintptr_t)addr = val;
                break;
            case HW_QUIESCE_MMIO16:
                *(volatile uint16_t *)(uintptr_t)addr = (uint16_t)val;
                break;
            case HW_QUIESCE_MMIO8:
                *(volatile uint8_t *)(uintptr_t)addr = (uint8_t)val;
                break;
            case HW_QUIESCE_PIO8:
                outb((uint16_t)addr, (uint8_t)val);
                break;
            case HW_QUIESCE_PIO16:
                outw((uint16_t)addr, (uint16_t)val);
                break;
            case HW_QUIESCE_PIO32:
                outd((uint16_t)addr, val);
                break;
            default:
                break;
        }
    }
    t->hw_quiesce_count = 0;

    fpfs_writer_abandon(t);

    /* (5) destroy WM windows and canvases before heap_destroy */
    _destroy_visuals(t);

    /* (6) free tracked low-32 DMA page regions back to PMM */
    for (uint8_t i = 0; i < t->dma_region_count; i++)
    {
        if (t->dma_regions[i].addr && t->dma_regions[i].pages > 0)
        {
            pmm_free_bulk(t->dma_regions[i].addr, t->dma_regions[i].pages);
            t->dma_regions[i].addr  = (0);
            t->dma_regions[i].pages = 0;
        }
    }
    t->dma_region_count = 0;
}

static void _cascade_kill(task_t *t);

static void _task_reap_children_and_teardown(task_t *t, const char *log_tag)
{
    int cascade_n = 0;
    while (t->first_child)
    {
        _cascade_kill(t->first_child);
        cascade_n++;
    }

    if (log_tag)
    {
        dbg_serial(log_tag);
        dbg_hex32(t->id);
        dbg_serial(" cascade=");
        dbg_hex32(cascade_n);
        dbg_serial("\r\n");
    }

    _teardown_task_resources(t);
}

static void _task_unlink_and_destroy(task_t *t)
{
    uint64_t flags = cpu_save_cli();
    _tree_unlink(t);
    _ring_unlink(t);
    cpu_restore_flags(flags);

    heap_destroy(&t->heap);
    heap_free(&kernel_task.heap, t);
}

/* ---- cascade kill all children of a task ---- */

static void _cascade_kill(task_t *t)
{
    _task_reap_children_and_teardown(t, (0));
    _task_unlink_and_destroy(t);
    heap_validate(&kernel_task.heap, "cascade_kill");
}

static void _init_fpu_state(task_t *t)
{
    /* init 64-byte aligned fpu_state to valid default FPU/SSE/XSAVE state */
    t->fpu_state = (uint8_t *)(((uintptr_t)t->fpu_raw + 63ULL) & ~63ULL);
    *(uint16_t *)&t->fpu_state[0]   = 0x037F;   /* FCW: all x87 exceptions masked */
    *(uint32_t *)&t->fpu_state[24]  = 0x1F80;   /* MXCSR: all SSE exceptions masked */
    *(uint64_t *)&t->fpu_state[512] = 0x3ULL;   /* XSTATE_BV: x87+SSE active, AVX clean */
}

void yield_lock_acquire(yield_lock_t *l)
{
    for (;;)
    {
        uint64_t flags = cpu_save_cli();
        if (!__atomic_test_and_set(&l->busy, __ATOMIC_ACQUIRE))
        {
            cpu_restore_flags(flags);
            return;
        }
        cpu_restore_flags(flags);
        if (!task_yield())
        {
            __asm__ volatile("pause");
        }
    }
}

void yield_lock_release(yield_lock_t *l)
{
    uint64_t flags = cpu_save_cli();
    __atomic_clear(&l->busy, __ATOMIC_RELEASE);
    cpu_restore_flags(flags);
}

void task_init(void)
{
    memset(&kernel_task, 0, sizeof(task_t));

    task_t *t  = &kernel_task;
    _init_fpu_state(t);
    t->id      = next_id++;
    t->state   = TASK_RUNNING;
    strncpy(t->name, "kernel", TASK_NAME_MAX - 1);
    t->stack_base = NULL;               /* boot stack -- not allocated by us */
    t->stack_size = 0;

    /* self-ring */
    t->next = t;
    t->prev = t;

    /* ownership tree root */
    t->parent       = (0);
    t->first_child  = (0);
    t->next_sibling = (0);
    t->prev_sibling = (0);
    t->proc_data    = (0);

    /* transfer the boot heap (all pre-task mallocs) to the kernel task.
       after this, malloc/free route through task_current()->heap. */
    {
        heap_t *boot = kernel_heap_ptr();
        t->heap = *boot;
        /* fix the sentinel's self-reference: base.next may point to &boot->base
           (the static sentinel). Traverse the circular list and patch any
           pointer to the old sentinel so it points to the new one. */
        if (t->heap.freep == &boot->base)
        {
            t->heap.freep = &t->heap.base;
        }
        heap_header_t *p = &t->heap.base;
        do
        {
            if (p->next == &boot->base)
            {
                p->next = &t->heap.base;
            }
            p = p->next;
        } while (p != &t->heap.base);

        /* invalidate the static boot heap so nothing accidentally uses it */
        boot->freep = (0);
        boot->owned.count = 0;
        boot->owned.next = (0);
    }

    t->ht = lang_get_root_ht();          /* kernel task: root compiler table, no parent */
    event_queue_init(&t->events);

    current = t;
    if (g_smp_ready)
    {
        smp_set_current(t);
    }

    /* init kernel task's code heap (must be after current=t so malloc routes here) */
    if (code_heap_init(&t->code_heap, CODE_HEAP_DEFAULT_SIZE) != 0)
    {
        dbg_serial("TASK:FATAL code_heap_init failed\r\n");
        return;
    }

    dbg_serial("TASK:OK\r\n");
}


/* ---- create a new task ---- */

int task_create(const char *name, void (*entry)(void))
{
    return task_create_with_path(name, entry, (0));
}

int task_create_with_path(const char *name, void (*entry)(void), const char *path)
{
    if (path && strlen(path) >= TASK_CMDLINE_MAX) { return -1; }
    _free_pending();

    /* allocate task_t from kernel heap */
    task_t *t = (task_t *)heap_alloc(&kernel_task.heap, sizeof(task_t));
    if (!t)
    {
        return -1;
    }
    memset(t, 0, sizeof(task_t));

    t->id    = next_id++;
    t->state = TASK_READY;

    /* init the child's private heap -- all allocations for this task go here */
    heap_init(&t->heap);

    /* init the child's code heap from its own heap */
    void *code_buf = heap_alloc(&t->heap, CODE_HEAP_DEFAULT_SIZE);
    if (!code_buf || code_heap_init_buf(&t->code_heap, code_buf, CODE_HEAP_DEFAULT_SIZE) != 0)
    {
        goto fail;
    }
    t->code_heap.backing_heap = &t->heap;

    /* allocate stack from the child's own heap */
    uint32_t stack_size = TASK_STACK_SIZE;
    void *stack = heap_alloc(&t->heap, stack_size);
    if (!stack)
    {
        goto fail;
    }
    t->stack_base = (uint8_t *)stack;
    t->stack_size = stack_size;
    strncpy(t->name, name, TASK_NAME_MAX - 1);

    /* per-task compiler hash table -- parent chain enables symbol inheritance. */
    {
        u64 nbuckets = 256;
        hash_entry_t **bkts = (hash_entry_t **)heap_alloc(&t->heap,
                                                          nbuckets * sizeof(hash_entry_t *));
        hash_table_t *ht = (hash_table_t *)heap_alloc(&t->heap, sizeof(hash_table_t));
        if (!bkts || !ht)
        {
            goto fail;
        }
        memset(bkts, 0, nbuckets * sizeof(hash_entry_t *));
        memset(ht, 0, sizeof(hash_table_t));
        ht->buckets = bkts;
        ht->mask = nbuckets - 1;
        ht->next_seq = 1;
        ht->parent = current->ht;
        ht->owner_heap = &t->heap;
        ht->flags = HTF_RESIZABLE;
        t->ht = ht;
    }

    /* inherit parent's output sinks (child sees same routing by default) */
    for (int i = 0; i < TASK_CHAN_COUNT; i++)
    {
        t->sink[i] = current->sink[i];
    }
    t->active_chan = 0;
    t->console_detached = current->console_detached;
    t->proc_data = (0);
    t->argc = 0;
    /* Install the entire path, including spaces, before the task can run. */
    strcpy(t->cmdline, path ? path : "");
    event_queue_init(&t->events);

    /* inherit parent's CWD */
    t->cwd_lba  = current->cwd_lba;
    t->cwd_secs = current->cwd_secs;
    strncpy(t->cwd_path, current->cwd_path, TASK_CWD_PATH_MAX - 1);

    /*
     * Build initial stack frame for context_switch.
     * context_switch pops: r15, r14, r13, r12, rbp, rbx, RFLAGS, then ret.
     * We set r12 = entry function; ret goes to task_trampoline which
     * calls r12, then calls task_exit() on return.
     *
     * Stack layout (high -> low):
     *   task_trampoline   <- return address for 'ret'
     *   0x202             <- RFLAGS (IF=1)
     *   0                 <- rbx
     *   0                 <- rbp
     *   entry             <- r12 (entry function)
     *   0                 <- r13
     *   0                 <- r14
     *   0                 <- r15  <- rsp starts here
     */
    uint64_t stack_top = (uint64_t)stack + stack_size;
    uint64_t *sp = (uint64_t *)stack_top;

    *(--sp) = (uint64_t)task_trampoline;    /* return address         */
    *(--sp) = 0x202;                        /* RFLAGS (IF=1)          */
    *(--sp) = 0;                            /* rbx                    */
    *(--sp) = 0;                            /* rbp                    */
    *(--sp) = (uint64_t)entry;              /* r12 = entry function   */
    *(--sp) = 0;                            /* r13                    */
    *(--sp) = 0;                            /* r14                    */
    *(--sp) = 0;                            /* r15                    */

    t->rsp = (uint64_t)sp;

    _init_fpu_state(t);

    /* insert into scheduler ring after current task */
    uint64_t flags = cpu_save_cli();
    t->next = current->next;
    t->prev = current;
    current->next->prev = t;
    current->next = t;

    /* link into ownership tree */
    _tree_link(t, current);
    cpu_restore_flags(flags);

    dbg_serial("TASK:CREATE id=");
    dbg_hex32(t->id);
    dbg_serial(" parent=");
    dbg_hex32(current->id);
    dbg_serial(" '");
    dbg_serial(name);
    dbg_serial("'\r\n");

    if (hook_active(HOOK_TASK_CREATE))
    {
        hook_task_ev_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.task_id   = t->id;
        ev.parent_id = current ? current->id : 0u;
        strncpy(ev.name, t->name, sizeof(ev.name) - 1);
        hook_emit(HOOK_TASK_CREATE, &ev);
    }

    return (int)t->id;

fail:
    heap_destroy(&t->heap);
    heap_free(&kernel_task.heap, t);
    return -1;
}


/* ---- cooperative yield: switch to next ready task ---- */
/* returns 1 if we actually context-switched away and back, 0 if no switch */

int task_yield(void)
{
    task_t *prev;
    task_t *next;

    if (!current)
    {
        return 0;
    }

    _free_pending();

    uint64_t flags = cpu_save_cli();
    if (g_jit_resched)
    {
        g_jit_resched = 0;
        if (!g_jit_break)
        {
            task_set_jit_poll(0);
        }
    }
    prev = current;
    next = _find_next_ready_task(prev->next);
    if (!next || next == prev || (next->id == 0 && prev->state == TASK_RUNNING && prev->id != 0))
    {
        if (next == prev)
        {
            prev->state = TASK_RUNNING;
        }
        cpu_restore_flags(flags);
        return 0;
    }

    /* switch */
    if (prev->state == TASK_RUNNING)
    {
        prev->state = TASK_READY;
    }

    next->state = TASK_RUNNING;
    current     = next;
    if (g_smp_ready)
    {
        smp_set_current(next);
    }

    context_switch(prev, next);
    cpu_restore_flags(flags);

    return 1;                           /* we were switched away and now back */
}


/* ---- sleep: remove self from scheduling until woken ---- */

void task_sleep(void)
{
    current->state = TASK_SLEEPING;
    task_yield();                       /* yield checks state != RUNNING, won't override */
}

event_queue_t *task_events(void)
{
    return &current->events;
}

void task_check_sleepers(void)
{
    uint64_t now = pit_timestamp_us();
    /* Wake deadline-sleeping tasks 1.5 ms ahead of deadline using calibrated TSC
       wall-clock time (matching the 2 ms LAPIC tick cadence) so 60 FPS frame budgets
       stay tight without pegging vCPU 0 in a 4-5 ms pause spin loop every frame. */
    const uint64_t guard_us = 1500ULL;
    task_t *t = kernel_task.next;
    while (t && t != &kernel_task)
    {
        if (t->state == TASK_SLEEPING && t->sleep_deadline_us != 0)
        {
            if (now + guard_us >= t->sleep_deadline_us)
            {
                t->state = TASK_READY;
            }
        }
        t = t->next;
    }
}

void task_sleep_us(uint64_t us)
{
    uint64_t deadline;
    uint32_t ms;
    uint32_t cookie;
    uint64_t packed;

    if (us == 0)
    {
        return;
    }

    deadline = pit_timestamp_us() + us;
    unsigned long hz = pit_get_hz();
    uint64_t tick_us = hz ? (1000000ULL / hz) : 10000ULL;
    const uint64_t guard_us = 1500ULL;
    uint32_t ticks = (us > tick_us + guard_us) ? (uint32_t)((us - guard_us) / tick_us) : 0;
    if (ticks == 0 && us > guard_us + 500ULL)
    {
        ticks = 1;
    }

    current->sleep_deadline_us = deadline;
    cookie = current->sleep_cookie + 1;
    current->sleep_cookie = cookie;

    if (ticks > 0)
    {
        ms = (uint32_t)(((uint64_t)ticks * 1000ULL + hz - 1ULL) / hz);
        if (ms == 0)
        {
            ms = 1;
        }
        packed = ((uint64_t)current->id << 32) | cookie;

        uint64_t flags = cpu_save_cli();
        if (timer_add(_sleep_timer_cb, (void *)(uintptr_t)packed, ms, 1) >= 0)
        {
            current->state = TASK_SLEEPING;
            cpu_restore_flags(flags);
            task_yield();
            current->state = TASK_RUNNING;
            timer_remove_ctx(_sleep_timer_cb, (void *)(uintptr_t)packed);
        }
        else
        {
            cpu_restore_flags(flags);
            dbg_serial("SLEEP_US: timer_add failed, yield-spin id=");
            dbg_hex32(current->id);
            dbg_serial("\r\n");
        }
    }

    current->spinning = 1;
    while (pit_timestamp_us() < deadline)
    {
        if (task_has_ready_other())
        {
            task_yield();
        }
        else
        {
            __asm__ volatile("pause");
        }
    }
    current->spinning = 0;

    current->sleep_deadline_us = 0;
    current->sleep_cookie++;
}

void task_sleep_until(uint64_t deadline_us)
{
    uint64_t now = pit_timestamp_us();

    if (deadline_us <= now)
    {
        return;
    }

    task_sleep_us(deadline_us - now);
}

int task_wake_timer_add(uint32_t interval_ms, int oneshot)
{
    task_t *self = task_current();

    if (!self)
    {
        return -1;
    }

    return timer_add(_wake_task_timer_cb, (void *)(uintptr_t)self->id,
                     interval_ms, oneshot);
}

void task_wake(task_t *t)
{
    if (t && t->state == TASK_SLEEPING)
    {
        t->state = TASK_READY;
    }
}

void task_debug_wake(task_t *t)
{
    if (t && t->state == TASK_DEBUG_STOPPED)
    {
        t->state = TASK_READY;
    }
}


/* ---- crash: mark current task as crashed, yield, reap via task_exit ---- */

void task_crash(void)
{
    task_t *t = current;

    dbg_serial("TASK:CRASH id=");
    dbg_hex32(t->id);
    dbg_serial(" name=");
    dbg_serial(t->name);
    dbg_serial("\r\n");

    /* notify parent via event so debugger / Paradise can detect it */
    if (t->parent)
    {
        uint64_t crash_info = ((uint64_t)t->crash_vec << 56)
                            | (t->crash_rip & 0x00FFFFFFFFFFFFFFULL);
        msg_post(t->parent, MSG_TASK_CRASHED, (i64)t->id, (i64)crash_info);
    }

    if (hook_active(HOOK_TASK_CRASH))
    {
        hook_task_ev_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.task_id   = t->id;
        ev.parent_id = t->parent ? t->parent->id : 0u;
        ev.crash_rip = t->crash_rip;
        ev.crash_vec = t->crash_vec;
        strncpy(ev.name, t->name, sizeof(ev.name) - 1);
        hook_emit(HOOK_TASK_CRASH, &ev);
    }

    /* reuse task_exit -- it handles cascade kill, visual teardown, heap destroy */
    task_exit();
}


/* ---- exit current task ---- */

void task_exit(void)
{
    _free_pending();

    task_t *dying = current;

    if (hook_active(HOOK_TASK_EXIT))
    {
        hook_task_ev_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.task_id   = dying->id;
        ev.parent_id = dying->parent ? dying->parent->id : 0u;
        ev.crash_rip = dying->crash_rip;
        ev.crash_vec = dying->crash_vec;
        strncpy(ev.name, dying->name, sizeof(ev.name) - 1);
        hook_emit(HOOK_TASK_EXIT, &ev);
    }

    _task_reap_children_and_teardown(dying, "TASK:EXIT id=");

    uint64_t flags = cpu_save_cli();

    /* find next READY task BEFORE unlinking */
    task_t *next = dying->next;
    task_t *start = dying->next;
    do
    {
        if ((next->state == TASK_READY || next->state == TASK_RUNNING)
            && next->hotpatch_hold == 0)
        {
            break;
        }
        next = next->next;
    } while (next != start);

    /* unlink from ownership tree and scheduler ring */
    _tree_unlink(dying);
    _ring_unlink(dying);

    /* defer BOTH heap_destroy (which owns our live stack!) and struct free
     * until after context_switch leaves this stack. */
    dying->pending_free_next = _pending_free;
    _pending_free = dying;

    next->state = TASK_RUNNING;
    current     = next;
    if (g_smp_ready)
    {
        smp_set_current(next);
    }

    /* switch -- saves dying task's state (discarded), restores next task */
    context_switch(dying, next);
    cpu_restore_flags(flags);

    /* never reached */
    for (;;)
    {
        cpu_hlt();
    }
}


/* ---- forcibly kill another task from the caller's context ---- */

void task_kill(uint32_t target_id)
{
    _free_pending();

    task_t *target = task_find(target_id);
    if (!target || target == current || target->id == 0)
    {
        return;
    }

    if (hook_active(HOOK_TASK_EXIT))
    {
        hook_task_ev_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.task_id   = target->id;
        ev.parent_id = target->parent ? target->parent->id : 0u;
        strncpy(ev.name, target->name, sizeof(ev.name) - 1);
        hook_emit(HOOK_TASK_EXIT, &ev);
    }

    _task_reap_children_and_teardown(target, "TASK:KILL id=");
    _task_unlink_and_destroy(target);
    heap_validate(&current->heap, "task_kill-caller");
}


/* ---- queries ---- */

task_t *task_current(void)
{
    if (__atomic_load_n(&g_smp_ready, __ATOMIC_ACQUIRE))
    {
        return smp_current();
    }
    return current;
}

heap_t *task_get_heap(task_t *t)
{
    return &t->heap;
}

int task_count(void)
{
    int n = 1;   /* count the kernel task itself */
    task_t *t = kernel_task.next;
    while (t != &kernel_task)
    {
        n++;
        t = t->next;
    }
    return n;
}

task_t *task_find(uint32_t id)
{
    task_t *t = &kernel_task;
    do
    {
        if (t->id == id)
        {
            return t;
        }
        t = t->next;
    } while (t != &kernel_task);
    return (0);
}

task_t *task_find_child(task_t *parent, const char *name)
{
    if (!parent)
    {
        return (0);
    }
    task_t *c = parent->first_child;
    while (c)
    {
        if (strcmp(c->name, name) == 0)
        {
            return c;
        }
        c = c->next_sibling;
    }
    return (0);
}

task_t *task_get_root(void)
{
    return &kernel_task;
}


/* ---- launch arguments ---- */

void task_set_cmdline(task_t *t, const char *cmdline)
{
    if (!t || !cmdline)
    {
        return;
    }
    strncpy(t->cmdline, cmdline, TASK_CMDLINE_MAX - 1);
    t->cmdline[TASK_CMDLINE_MAX - 1] = '\0';

    /* parse argv in-place -- tokenize on spaces */
    t->argc = 0;
    char *p = t->cmdline;
    while (*p && t->argc < TASK_MAX_ARGS)
    {
        while (*p == ' ')
        {
            *p++ = '\0';
        }
        if (!*p)
        {
            break;
        }
        t->argv[t->argc++] = p;
        while (*p && *p != ' ')
        {
            p++;
        }
    }
}

int32_t task_argc(void)
{
    task_t *t = task_current();
    return t ? t->argc : 0;
}

const char *task_argv(int32_t i)
{
    task_t *t = task_current();
    if (!t || i < 0 || i >= t->argc)
    {
        return "";
    }
    return t->argv[i];
}

uint32_t task_self_id(void)
{
    task_t *t = task_current();
    return t ? t->id : 0;
}

static void _serial_sink_emit(char c)
{
    if (c == '\n')
    {
        dbg_char('\r');
    }
    dbg_char(c);
}

bool task_is_alive(uint32_t id)
{
    if (id == 0)
    {
        return false;
    }

    uint64_t flags = cpu_save_cli();
    task_t *t = task_find(id);
    bool alive = (t != (0) && t->state != TASK_CRASHED);
    cpu_restore_flags(flags);
    return alive;
}

void task_detach_console(void)
{
    task_t *t = task_current();
    if (!t)
    {
        return;
    }

    t->console_detached = true;
    t->sink[TASK_CHAN_OUT].emit = _serial_sink_emit;
    t->sink[TASK_CHAN_ERR].emit = _serial_sink_emit;
}

bool task_is_default_sink(task_emit_fn fn)
{
    return (fn == (0) || fn == _serial_sink_emit);
}

task_emit_fn task_default_sink(task_t *t)
{
    return (t && t->console_detached) ? _serial_sink_emit : (0);
}

void *task_dma_alloc_pages(uint64_t count)
{
    if (count == 0 || count > (0x100000000ULL / PAGE_SIZE))
    {
        return (0);
    }

    task_t *t = task_current();
    if (!t)
    {
        return (0);
    }

    uint64_t flags = cpu_save_cli();
    uint8_t count_cur = t->dma_region_count;
    cpu_restore_flags(flags);
    if (count_cur >= TASK_MAX_DMA_REGIONS)
    {
        return (0);
    }

    void *mem = pmm_alloc_pages_low32(count);
    if (!mem)
    {
        return (0);
    }

    memset(mem, 0, (size_t)(count * PAGE_SIZE));

    flags = cpu_save_cli();
    if (t->dma_region_count >= TASK_MAX_DMA_REGIONS)
    {
        cpu_restore_flags(flags);
        pmm_free_bulk(mem, count);
        return (0);
    }
    t->dma_regions[t->dma_region_count].addr  = mem;
    t->dma_regions[t->dma_region_count].pages = count;
    t->dma_region_count++;
    cpu_restore_flags(flags);

    return mem;
}

void task_dma_free_pages(void *addr)
{
    if (!addr)
    {
        return;
    }

    task_t *t = task_current();
    if (!t)
    {
        return;
    }

    uint64_t flags = cpu_save_cli();
    for (uint8_t i = 0; i < t->dma_region_count; i++)
    {
        if (t->dma_regions[i].addr == addr)
        {
            uint64_t pages = t->dma_regions[i].pages;
            uint8_t last   = (uint8_t)(t->dma_region_count - 1);
            t->dma_regions[i] = t->dma_regions[last];
            t->dma_regions[last].addr  = (0);
            t->dma_regions[last].pages = 0;
            t->dma_region_count = last;
            cpu_restore_flags(flags);
            pmm_free_bulk(addr, pages);
            return;
        }
    }
    cpu_restore_flags(flags);
}

int task_register_hw_quiesce(uint64_t addr, uint32_t val, uint8_t mode)
{
    task_t *t = task_current();
    if (!t || addr == 0 || mode > HW_QUIESCE_PIO32)
    {
        return -1;
    }

    uint64_t flags = cpu_save_cli();
    for (uint8_t i = 0; i < t->hw_quiesce_count; i++)
    {
        if (t->hw_quiesce[i].addr == addr
            && t->hw_quiesce[i].val == val
            && t->hw_quiesce[i].mode == mode)
        {
            cpu_restore_flags(flags);
            return 0;
        }
    }

    if (t->hw_quiesce_count >= TASK_MAX_HW_QUIESCE)
    {
        cpu_restore_flags(flags);
        return -1;
    }

    t->hw_quiesce[t->hw_quiesce_count++] =
        (task_hw_quiesce_t){ .addr = addr, .val = val, .mode = mode };
    cpu_restore_flags(flags);
    return 0;
}

void task_clear_hw_quiesce(uint64_t addr)
{
    task_t *t = task_current();
    if (!t || addr == 0)
    {
        return;
    }

    uint64_t flags = cpu_save_cli();
    uint8_t w = 0;
    for (uint8_t r = 0; r < t->hw_quiesce_count; r++)
    {
        if (t->hw_quiesce[r].addr != addr)
        {
            t->hw_quiesce[w++] = t->hw_quiesce[r];
        }
    }
    if (w < t->hw_quiesce_count)
    {
        memset(&t->hw_quiesce[w], 0,
               (size_t)(t->hw_quiesce_count - w) * sizeof(task_hw_quiesce_t));
    }
    t->hw_quiesce_count = w;
    cpu_restore_flags(flags);
}

/*************************************************************************************//*
/
/ JON-STR 2026
/  - Unified Kernel Hook Bus (256 flat .bss slots, zero heap fragmentation)
/  - Automatic ephemeral task teardown cleanup via hook_detach_for_task()
/  - Lock-free dispatch snapshot, per-hook recursion guard, priority ordering
/
*//*************************************************************************************/

#include "sys/hook.h"
#include "include/export.h"
#include "task/task.h"
#include "lang/lang.h"
#include "stdlib/string.h"
#include "stdlib/stdio.h"
#include "dbg.h"

typedef struct {
    uint8_t   used;
    uint8_t   _pad[3];
    uint32_t  handle;
    uint32_t  hook_id;
    uint32_t  owner_task_id;
    uint32_t  target_task_id;
    uint32_t  flags;
    int32_t   priority;
    uint32_t  seq;
    hook_fn_t fn;
    void     *ctx;
    char      tag[HOOK_TAG_MAX];
} hook_slot_t;

typedef struct {
    hook_fn_t fn;
    void     *ctx;
    int32_t   priority;
    uint32_t  seq;
} hook_dispatch_item_t;

#define HOOK_MAX_FRAMES 64u

typedef struct {
    uint8_t  used;
    uint8_t  _pad[3];
    uint32_t task_id;
    uint32_t hook_id;
} hook_frame_t;

static hook_slot_t      _hook_slots[HOOK_MAX_SLOTS];
static hook_frame_t     _hook_frames[HOOK_MAX_FRAMES];
static yield_lock_t     _hook_lock = { 0 };
static uint32_t         _hook_next_handle = 1u;
static uint32_t         _hook_next_seq = 1u;
static volatile uint32_t _hook_depth[HOOK_MAX_ID];

volatile uint16_t       g_hook_counts[HOOK_MAX_ID];

/* ---- Internal Helpers ---- */

static void _copy_str(char *dst, uint32_t cap, const char *src)
{
    if (!dst || cap == 0u)
    {
        return;
    }
    if (!src)
    {
        dst[0] = '\0';
        return;
    }
    uint32_t i = 0u;
    while (i + 1u < cap && src[i] != '\0')
    {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static void _clear_slot_locked(hook_slot_t *s)
{
    if (!s || !s->used)
    {
        return;
    }
    uint32_t hid = s->hook_id;
    if (hid > 0u && hid < HOOK_MAX_ID && g_hook_counts[hid] > 0u)
    {
        g_hook_counts[hid]--;
    }
    memset(s, 0, sizeof(*s));
}

static bool _purge_if_stale_locked(hook_slot_t *s)
{
    if (!s || !s->used)
    {
        return false;
    }
    if (s->owner_task_id > 1u && !task_is_alive(s->owner_task_id))
    {
        _clear_slot_locked(s);
        return true;
    }
    if ((s->flags & HOOK_F_TASK_LOCAL) &&
        s->target_task_id > 1u &&
        !task_is_alive(s->target_task_id))
    {
        _clear_slot_locked(s);
        return true;
    }
    return false;
}

static void _fill_info(const hook_slot_t *s, hook_info_t *out)
{
    memset(out, 0, sizeof(*out));
    out->handle         = s->handle;
    out->hook_id        = s->hook_id;
    out->owner_task_id  = s->owner_task_id;
    out->target_task_id = s->target_task_id;
    out->flags          = s->flags;
    out->priority       = s->priority;
    out->fn_addr        = (uint64_t)(uintptr_t)s->fn;
    out->ctx_addr       = (uint64_t)(uintptr_t)s->ctx;
    _copy_str(out->tag, sizeof(out->tag), s->tag);
}

/* ---- Lifecycle ---- */

void hook_init(void)
{
    memset(_hook_slots, 0, sizeof(_hook_slots));
    memset(_hook_frames, 0, sizeof(_hook_frames));
    memset((void *)g_hook_counts, 0, sizeof(g_hook_counts));
    memset((void *)_hook_depth, 0, sizeof(_hook_depth));
    _hook_next_handle = 1u;
    _hook_next_seq = 1u;
    dbg_printf("HOOK: bus ready (%u slots, %u ids)\r\n", HOOK_MAX_SLOTS, HOOK_MAX_ID);
}

static void _hook_abort_task_locked(uint32_t task_id)
{
    for (uint32_t i = 0u; i < HOOK_MAX_FRAMES; i++)
    {
        if (_hook_frames[i].used && _hook_frames[i].task_id == task_id)
        {
            uint32_t hid = _hook_frames[i].hook_id;
            _hook_frames[i].used = 0u;
            if (hid > 0u && hid < HOOK_MAX_ID && _hook_depth[hid] > 0u)
            {
                _hook_depth[hid]--;
            }
        }
    }
}

void hook_abort_task(uint32_t task_id)
{
    yield_lock_acquire(&_hook_lock);
    _hook_abort_task_locked(task_id);
    yield_lock_release(&_hook_lock);
}

void hook_detach_for_task(uint64_t task_id)
{
    if (task_id <= 1u)
    {
        return;
    }

    yield_lock_acquire(&_hook_lock);
    _hook_abort_task_locked((uint32_t)task_id);
    for (uint32_t i = 0u; i < HOOK_MAX_SLOTS; i++)
    {
        hook_slot_t *s = &_hook_slots[i];
        if (!s->used)
        {
            continue;
        }
        if ((uint64_t)s->owner_task_id == task_id ||
            ((s->flags & HOOK_F_TASK_LOCAL) && (uint64_t)s->target_task_id == task_id))
        {
            _clear_slot_locked(s);
        }
    }
    yield_lock_release(&_hook_lock);
}

/* ---- Registration & Removal ---- */

uint32_t hook_on_tagged(uint32_t hook_id, hook_fn_t fn, void *ctx,
                        uint32_t flags, int32_t priority, const char *tag)
{
    if (hook_id == HOOK_NONE || hook_id >= HOOK_MAX_ID || !fn)
    {
        return 0u;
    }

    task_t *me = task_current();
    uint32_t self_id = me ? me->id : 0u;

    yield_lock_acquire(&_hook_lock);

    if (flags & HOOK_F_SINGLETON)
    {
        for (uint32_t i = 0u; i < HOOK_MAX_SLOTS; i++)
        {
            hook_slot_t *s = &_hook_slots[i];
            if (s->used && s->hook_id == hook_id)
            {
                if (!(flags & HOOK_F_TASK_LOCAL) || s->target_task_id == self_id)
                {
                    _clear_slot_locked(s);
                }
            }
        }
    }

    int32_t free_idx = -1;
    for (uint32_t i = 0u; i < HOOK_MAX_SLOTS; i++)
    {
        if (_hook_slots[i].used)
        {
            _purge_if_stale_locked(&_hook_slots[i]);
        }
        if (!_hook_slots[i].used && free_idx < 0)
        {
            free_idx = (int32_t)i;
        }
    }

    if (free_idx < 0)
    {
        yield_lock_release(&_hook_lock);
        return 0u;
    }

    uint32_t handle = _hook_next_handle++;
    if (_hook_next_handle == 0u)
    {
        _hook_next_handle = 1u;
    }
    uint32_t seq = _hook_next_seq++;
    if (_hook_next_seq == 0u)
    {
        _hook_next_seq = 1u;
    }

    hook_slot_t *s = &_hook_slots[free_idx];
    memset(s, 0, sizeof(*s));
    s->used           = 1u;
    s->handle         = handle;
    s->hook_id        = hook_id;
    s->owner_task_id  = self_id;
    s->target_task_id = (flags & HOOK_F_TASK_LOCAL) ? self_id : 0u;
    s->flags          = flags;
    s->priority       = priority;
    s->seq            = seq;
    s->fn             = fn;
    s->ctx            = ctx;
    _copy_str(s->tag, sizeof(s->tag), tag);

    g_hook_counts[hook_id]++;

    yield_lock_release(&_hook_lock);
    return handle;
}

uint32_t hook_on(uint32_t hook_id, hook_fn_t fn, void *ctx, uint32_t flags, int32_t priority)
{
    return hook_on_tagged(hook_id, fn, ctx, flags, priority, (0));
}

int32_t hook_off(uint32_t handle)
{
    if (handle == 0u)
    {
        return -1;
    }

    yield_lock_acquire(&_hook_lock);
    for (uint32_t i = 0u; i < HOOK_MAX_SLOTS; i++)
    {
        if (_hook_slots[i].used && _hook_slots[i].handle == handle)
        {
            _clear_slot_locked(&_hook_slots[i]);
            yield_lock_release(&_hook_lock);
            return 0;
        }
    }
    yield_lock_release(&_hook_lock);
    return -1;
}

uint32_t hook_clear_id(uint32_t hook_id)
{
    if (hook_id == HOOK_NONE || hook_id >= HOOK_MAX_ID)
    {
        return 0u;
    }

    uint32_t removed = 0u;
    yield_lock_acquire(&_hook_lock);
    for (uint32_t i = 0u; i < HOOK_MAX_SLOTS; i++)
    {
        if (_hook_slots[i].used && _hook_slots[i].hook_id == hook_id)
        {
            _clear_slot_locked(&_hook_slots[i]);
            removed++;
        }
    }
    yield_lock_release(&_hook_lock);
    return removed;
}

/* ---- Dispatch (Lock-Free Snapshot + Priority Order + Recursion Guard) ---- */

int32_t hook_emit(uint32_t hook_id, void *payload)
{
    if (!hook_active(hook_id))
    {
        return HOOK_CONTINUE;
    }
    if (_hook_depth[hook_id] >= HOOK_MAX_DEPTH)
    {
        return HOOK_CONTINUE;
    }

    task_t *me = task_current();
    uint32_t self_id = me ? me->id : 0u;

    hook_dispatch_item_t batch[HOOK_MAX_DISPATCH];
    uint32_t count = 0u;

    yield_lock_acquire(&_hook_lock);
    for (uint32_t i = 0u; i < HOOK_MAX_SLOTS; i++)
    {
        hook_slot_t *s = &_hook_slots[i];
        if (!s->used || s->hook_id != hook_id)
        {
            continue;
        }
        if (_purge_if_stale_locked(s))
        {
            continue;
        }
        if ((s->flags & HOOK_F_TASK_LOCAL) && s->target_task_id != self_id)
        {
            continue;
        }
        if (count < HOOK_MAX_DISPATCH)
        {
            batch[count].fn       = s->fn;
            batch[count].ctx      = s->ctx;
            batch[count].priority = s->priority;
            batch[count].seq      = s->seq;
            count++;
            if (s->flags & HOOK_F_ONCE)
            {
                _clear_slot_locked(s);
            }
        }
    }
    yield_lock_release(&_hook_lock);

    if (count == 0u)
    {
        return HOOK_CONTINUE;
    }

    /* Stable insertion sort: higher priority first, earlier seq breaks ties */
    for (uint32_t i = 1u; i < count; i++)
    {
        hook_dispatch_item_t key = batch[i];
        uint32_t j = i;
        while (j > 0u)
        {
            hook_dispatch_item_t *prev = &batch[j - 1u];
            bool higher = (key.priority > prev->priority) ||
                          (key.priority == prev->priority && key.seq < prev->seq);
            if (!higher)
            {
                break;
            }
            batch[j] = *prev;
            j--;
        }
        batch[j] = key;
    }

    int32_t frame_idx = -1;
    yield_lock_acquire(&_hook_lock);
    _hook_depth[hook_id]++;
    for (uint32_t fi = 0u; fi < HOOK_MAX_FRAMES; fi++)
    {
        if (!_hook_frames[fi].used)
        {
            _hook_frames[fi].used    = 1u;
            _hook_frames[fi].task_id = self_id;
            _hook_frames[fi].hook_id = hook_id;
            frame_idx = (int32_t)fi;
            break;
        }
    }
    yield_lock_release(&_hook_lock);

    int32_t rc = HOOK_CONTINUE;
    for (uint32_t i = 0u; i < count; i++)
    {
        if (batch[i].fn)
        {
            int32_t r = batch[i].fn(hook_id, payload, batch[i].ctx);
            if (r != HOOK_CONTINUE)
            {
                rc = r;
                break;
            }
        }
    }

    yield_lock_acquire(&_hook_lock);
    if (frame_idx >= 0)
    {
        if (_hook_frames[frame_idx].used)
        {
            _hook_frames[frame_idx].used = 0u;
            if (_hook_depth[hook_id] > 0u)
            {
                _hook_depth[hook_id]--;
            }
        }
    }
    else if (_hook_depth[hook_id] > 0u)
    {
        _hook_depth[hook_id]--;
    }
    yield_lock_release(&_hook_lock);

    return rc;
}

/* ---- Inspection & Introspection ---- */

uint32_t hook_count(uint32_t hook_id)
{
    uint32_t n = 0u;
    yield_lock_acquire(&_hook_lock);
    for (uint32_t i = 0u; i < HOOK_MAX_SLOTS; i++)
    {
        hook_slot_t *s = &_hook_slots[i];
        if (!s->used)
        {
            continue;
        }
        if (_purge_if_stale_locked(s))
        {
            continue;
        }
        if (hook_id == 0u || s->hook_id == hook_id)
        {
            n++;
        }
    }
    yield_lock_release(&_hook_lock);
    return n;
}

int32_t hook_get_info(uint32_t index, hook_info_t *out)
{
    if (!out)
    {
        return 0;
    }

    uint32_t seen = 0u;
    yield_lock_acquire(&_hook_lock);
    for (uint32_t i = 0u; i < HOOK_MAX_SLOTS; i++)
    {
        hook_slot_t *s = &_hook_slots[i];
        if (!s->used)
        {
            continue;
        }
        if (_purge_if_stale_locked(s))
        {
            continue;
        }
        if (seen == index)
        {
            _fill_info(s, out);
            yield_lock_release(&_hook_lock);
            return 1;
        }
        seen++;
    }
    yield_lock_release(&_hook_lock);
    return 0;
}

int32_t hook_find_first(uint32_t hook_id, hook_info_t *out)
{
    if (hook_id == HOOK_NONE || hook_id >= HOOK_MAX_ID || !out)
    {
        return 0;
    }

    hook_slot_t *best = (0);
    yield_lock_acquire(&_hook_lock);
    for (uint32_t i = 0u; i < HOOK_MAX_SLOTS; i++)
    {
        hook_slot_t *s = &_hook_slots[i];
        if (!s->used || s->hook_id != hook_id)
        {
            continue;
        }
        if (_purge_if_stale_locked(s))
        {
            continue;
        }
        if (!best ||
            s->priority > best->priority ||
            (s->priority == best->priority && s->seq < best->seq))
        {
            best = s;
        }
    }
    if (best)
    {
        _fill_info(best, out);
        yield_lock_release(&_hook_lock);
        return 1;
    }
    yield_lock_release(&_hook_lock);
    return 0;
}

const char *hook_id_name(uint32_t hook_id)
{
    switch (hook_id)
    {
    case HOOK_LANG_BEGIN:        return "HOOK_LANG_BEGIN";
    case HOOK_LANG_INCLUDE_PUSH: return "HOOK_LANG_INCLUDE_PUSH";
    case HOOK_LANG_INCLUDE_POP:  return "HOOK_LANG_INCLUDE_POP";
    case HOOK_LANG_FUN_DONE:     return "HOOK_LANG_FUN_DONE";
    case HOOK_LANG_PROGRESS:     return "HOOK_LANG_PROGRESS";
    case HOOK_LANG_DIAG:         return "HOOK_LANG_DIAG";
    case HOOK_LANG_PRE_EXEC:     return "HOOK_LANG_PRE_EXEC";
    case HOOK_LANG_END:          return "HOOK_LANG_END";
    case HOOK_PLUG_LOAD_BEGIN:   return "HOOK_PLUG_LOAD_BEGIN";
    case HOOK_PLUG_LOAD_END:     return "HOOK_PLUG_LOAD_END";
    case HOOK_PLUG_REGISTER:     return "HOOK_PLUG_REGISTER";
    case HOOK_TASK_CREATE:       return "HOOK_TASK_CREATE";
    case HOOK_TASK_EXIT:         return "HOOK_TASK_EXIT";
    case HOOK_TASK_CRASH:        return "HOOK_TASK_CRASH";
    case HOOK_USB_CONNECT:       return "HOOK_USB_CONNECT";
    case HOOK_USB_DISCONNECT:    return "HOOK_USB_DISCONNECT";
    case HOOK_SEA_INIT:          return "HOOK_SEA_INIT";
    case HOOK_SEA_UPDATE:        return "HOOK_SEA_UPDATE";
    case HOOK_SEA_FIXED_UPDATE:  return "HOOK_SEA_FIXED_UPDATE";
    case HOOK_SEA_HUD:           return "HOOK_SEA_HUD";
    case HOOK_SEA_SHUTDOWN:      return "HOOK_SEA_SHUTDOWN";
    case HOOK_SEA_INPUT_BEGIN:   return "HOOK_SEA_INPUT_BEGIN";
    case HOOK_SEA_INPUT_EVENT:   return "HOOK_SEA_INPUT_EVENT";
    default:
        return (hook_id >= HOOK_USER_BASE && hook_id < HOOK_MAX_ID) ? "HOOK_USER" : "HOOK_UNKNOWN";
    }
}

int32_t hook_resolve_fn(uint32_t owner_task_id, uint64_t fn_addr, char *out, uint32_t cap)
{
    if (!out || cap == 0u)
    {
        return 0;
    }
    out[0] = '\0';
    if (fn_addr == 0u)
    {
        return 0;
    }

    void *ptr = (void *)(uintptr_t)fn_addr;
    const char *sym = (0);

    task_t *owner = owner_task_id ? task_find(owner_task_id) : task_current();
    if (owner && owner->ht)
    {
        sym = hash_reverse_lookup(ptr, owner->ht);
    }
    if (!sym)
    {
        task_t *fool = task_find(1u);
        if (fool && fool->ht)
        {
            sym = hash_reverse_lookup(ptr, fool->ht);
        }
    }
    if (!sym)
    {
        hash_table_t *root = lang_get_root_ht();
        if (root)
        {
            sym = hash_reverse_lookup(ptr, root);
        }
    }

    if (sym && sym[0])
    {
        _copy_str(out, cap, sym);
        return 1;
    }

    snprintf(out, cap, "0x%llx", (unsigned long long)fn_addr);
    return 0;
}

/* ---- Self-contained MOSL Exports ---- */

MOSL_EXPORT_SIG(hook_on,         "(u32 hook_id, ptr fn, ptr ctx = 0, u32 flags = 0, i32 priority = 0) -> u32");
MOSL_EXPORT_SIG(hook_on_tagged,  "(u32 hook_id, ptr fn, ptr ctx, u32 flags, i32 priority, str tag) -> u32");
MOSL_EXPORT_SIG(hook_off,        "(u32 handle) -> i32");
MOSL_EXPORT_SIG(hook_clear_id,   "(u32 hook_id) -> u32");
MOSL_EXPORT_SIG(hook_emit,       "(u32 hook_id, ptr payload = 0) -> i32");
MOSL_EXPORT_SIG(hook_count,      "(u32 hook_id = 0) -> u32");
MOSL_EXPORT_SIG(hook_get_info,   "(u32 index, ptr out) -> i32");
MOSL_EXPORT_SIG(hook_find_first, "(u32 hook_id, ptr out) -> i32");
MOSL_EXPORT_SIG(hook_id_name,    "(u32 hook_id) -> str");
MOSL_EXPORT_SIG(hook_resolve_fn, "(u32 owner_task_id, u64 fn_addr, ptr out, u32 cap) -> i32");

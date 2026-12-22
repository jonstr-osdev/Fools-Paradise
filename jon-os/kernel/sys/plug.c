/*************************************************************************************//*
/
/ JON-STR 2026
/  - Unified 1024-slot Kernel Plugin Registry
/  - Flat .bss table, zero heap fragmentation, live hot-reload by name, lazy MOSL load
/  - Registers built-in "browse" plugin around ui_file_browser_modal + lazy stubs
/
*//*************************************************************************************/

#include "sys/plug.h"
#include "sys/hook.h"
#include "lang/lang.h"
#include "include/export.h"
#include "task/task.h"
#include "arch/pit.h"
#include "drivers/hda.h"
#include "drivers/keyboard.h"
#include "video/win_api.h"
#include "video/wm.h"
#include "video/canvas.h"
#include "ui/ui_file_browser.h"
#include "stdlib/string.h"
#include "stdlib/stdlib.h"
#include "stdlib/stdio.h"
#include "dbg.h"

static plug_desc_t    _plug_slots[PLUG_MAX_SLOTS];
static yield_lock_t   _plug_lock = { 0 };

/* ---- Helpers ---- */

static void _copy_str(char *dst, uint32_t cap, const char *src)
{
    if (!dst || cap == 0)
    {
        return;
    }
    if (!src)
    {
        dst[0] = '\0';
        return;
    }
    uint32_t i = 0;
    while (i + 1 < cap && src[i] != '\0')
    {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static bool _vt_has_code(const plug_vt_t *vt)
{
    if (!vt)
    {
        return false;
    }
    return vt->open != (0) || vt->invoke != (0) || vt->process_audio != (0) ||
           vt->render != (0) || vt->cmd != (0);
}

static bool _is_registry_slot(const plug_desc_t *desc)
{
    uintptr_t base = (uintptr_t)&_plug_slots[0];
    uintptr_t end  = (uintptr_t)&_plug_slots[PLUG_MAX_SLOTS];
    uintptr_t ptr  = (uintptr_t)desc;
    return ptr >= base && ptr < end && ((ptr - base) % sizeof(plug_desc_t)) == 0;
}

static void _plug_purge_if_stale_locked(plug_desc_t *d)
{
    if (!d || !(d->flags & PLUG_SLOT_USED))
    {
        return;
    }
    if ((d->flags & PLUG_SLOT_LOADED) &&
        d->owner_task_id > 1u &&
        !task_is_alive(d->owner_task_id))
    {
        memset(&d->vt, 0, sizeof(d->vt));
        d->flags &= ~PLUG_SLOT_LOADED;
        d->owner_task_id = 0u;
    }
}

static char _ascii_lower(char c)
{
    if (c >= 'A' && c <= 'Z')
    {
        return (char)(c + ('a' - 'A'));
    }
    return c;
}

static bool _ext_list_matches(const char *ext_list, const char *ext)
{
    if (!ext || !ext[0])
    {
        return true;
    }
    if (!ext_list || !ext_list[0])
    {
        return false;
    }

    const char *p = ext_list;
    while (*p)
    {
        while (*p == ',' || *p == ';' || *p == ' ')
        {
            p++;
        }
        if (!*p)
        {
            break;
        }
        const char *tok_start = p;
        const char *q = ext;
        bool match = true;
        while (*p && *p != ',' && *p != ';' && *p != ' ')
        {
            if (!*q || _ascii_lower(*p) != _ascii_lower(*q))
            {
                match = false;
            }
            p++;
            if (*q)
            {
                q++;
            }
        }
        if ((p - tok_start) == 1 && tok_start[0] == '*')
        {
            return true;
        }
        if (match && *q == '\0')
        {
            return true;
        }
    }
    return false;
}

static const char *_skip_leading_slash(const char *p)
{
    if (!p)
    {
        return "";
    }
    while (*p == '/')
    {
        p++;
    }
    return p;
}

/* Parse a Plan-9 key=value option from "k=v;k2=v2" (or comma-separated). */
int32_t plug_arg_str(const char *args, const char *key, char *out, uint32_t out_cap)
{
    if (!args || !key || !key[0] || !out || out_cap == 0)
    {
        return 0;
    }
    out[0] = '\0';

    size_t klen = strlen(key);
    const char *p = args;
    while (*p)
    {
        while (*p == ';' || *p == ' ' || *p == '\t')
        {
            p++;
        }
        if (!*p)
        {
            break;
        }
        const char *seg = p;
        while (*p && *p != ';')
        {
            p++;
        }
        const char *seg_end = p;

        if ((size_t)(seg_end - seg) > klen &&
            strncmp(seg, key, klen) == 0 &&
            seg[klen] == '=')
        {
            const char *val = seg + klen + 1;
            uint32_t n = (uint32_t)(seg_end - val);
            if (n >= out_cap)
            {
                n = out_cap - 1;
            }
            memcpy(out, val, n);
            out[n] = '\0';
            return 1;
        }
    }
    return 0;
}

/* ---- Built-in "browse" plugin wrapping ui_file_browser_modal ---- */

static int32_t _browse_invoke(void *target, uint32_t kind, plug_host_t *host,
                              const plug_cfg_t *cfg, void *out)
{
    (void)host;

    file_browser_config_t fb_cfg;
    file_browser_result_t fb_res;
    char title_buf[64];
    char dir_buf[FILE_BROWSER_PATH_MAX];
    char hint_buf[FILE_BROWSER_NAME_MAX];
    char mode_buf[16];

    memset(&fb_cfg, 0, sizeof(fb_cfg));
    memset(&fb_res, 0, sizeof(fb_res));
    title_buf[0] = '\0';
    dir_buf[0] = '\0';
    hint_buf[0] = '\0';
    mode_buf[0] = '\0';

    if (cfg && cfg->ext_magic == PLUG_EXT_BROWSE && cfg->ext)
    {
        memcpy(&fb_cfg, cfg->ext, sizeof(fb_cfg));
    }
    else
    {
        fb_cfg.title = "Browse Files";
        fb_cfg.initial_path = (kind == PLUG_ASSET_PATH && target) ? (const char *)target : "";
        fb_cfg.mode = FILE_BROWSER_MODE_OPEN;

        if (cfg && cfg->args)
        {
            if (plug_arg_str(cfg->args, "title", title_buf, sizeof(title_buf)))
            {
                fb_cfg.title = title_buf;
            }
            if (plug_arg_str(cfg->args, "dir", dir_buf, sizeof(dir_buf)))
            {
                fb_cfg.initial_path = dir_buf;
            }
            if (plug_arg_str(cfg->args, "hint", hint_buf, sizeof(hint_buf)))
            {
                fb_cfg.name_hint = hint_buf;
            }
            if (plug_arg_str(cfg->args, "mode", mode_buf, sizeof(mode_buf)))
            {
                if (strcmp(mode_buf, "save") == 0)
                {
                    fb_cfg.mode = FILE_BROWSER_MODE_SAVE;
                }
            }
        }
    }

    int ok = ui_file_browser_modal(&fb_cfg, &fb_res);
    if (ok && fb_res.accepted)
    {
        if (out)
        {
            _copy_str((char *)out, FILE_BROWSER_PATH_MAX, fb_res.path);
        }
        return 1;
    }
    return 0;
}

static void _register_lazy_stub(const char *name, const char *label,
                                const char *ext_list, const char *source_path,
                                uint32_t role, uint32_t asset_kinds, uint32_t caps,
                                uint16_t pref_w, uint16_t pref_h)
{
    plug_desc_t d;
    memset(&d, 0, sizeof(d));
    _copy_str(d.name, sizeof(d.name), name);
    _copy_str(d.label, sizeof(d.label), label);
    _copy_str(d.ext_list, sizeof(d.ext_list), ext_list);
    _copy_str(d.source_path, sizeof(d.source_path), source_path);
    d.role = role;
    d.asset_kinds = asset_kinds;
    d.caps = caps;
    d.version = 1;
    d.pref_w = pref_w;
    d.pref_h = pref_h;
    plug_register(&d);
}

/* ---- Registry Lifecycle & Lookup ---- */

void plug_init(void)
{
    memset(_plug_slots, 0, sizeof(_plug_slots));

    /* Built-in kernel file browser plugin */
    {
        plug_desc_t d;
        memset(&d, 0, sizeof(d));
        _copy_str(d.name, sizeof(d.name), "browse");
        _copy_str(d.label, sizeof(d.label), "File Browser");
        _copy_str(d.ext_list, sizeof(d.ext_list), "*");
        d.role = PLUG_ROLE_PICK;
        d.asset_kinds = PLUG_KIND_BIT(PLUG_ASSET_PATH);
        d.caps = PLUG_CAP_MODAL | PLUG_CAP_HEADLESS;
        d.version = 1;
        d.pref_w = 560;
        d.pref_h = 400;
        d.vt.invoke = _browse_invoke;
        plug_register(&d);
    }

    /* Lazy-loadable MOSL tool & synth plugins (0ms boot cost; compiled on first use) */
    _register_lazy_stub("sprite_editor", "Sprite / Texture Editor",
                        ".bmp,.spr", "/tools/tex_editor.mosl",
                        PLUG_ROLE_EDIT,
                        PLUG_KIND_BIT(PLUG_ASSET_TEX) | PLUG_KIND_BIT(PLUG_ASSET_SPRITE) | PLUG_KIND_BIT(PLUG_ASSET_PATH),
                        PLUG_CAP_WINDOW | PLUG_CAP_MODAL | PLUG_CAP_INLINE | PLUG_CAP_LIVE_EDIT,
                        820, 620);

    _register_lazy_stub("model_editor", "Voxel + PS1 Model Editor",
                        ".obj,.vox", "/tools/model_editor.mosl",
                        PLUG_ROLE_EDIT,
                        PLUG_KIND_BIT(PLUG_ASSET_MESH) | PLUG_KIND_BIT(PLUG_ASSET_PATH),
                        PLUG_CAP_WINDOW | PLUG_CAP_MODAL | PLUG_CAP_INLINE | PLUG_CAP_LIVE_EDIT,
                        960, 660);

    _register_lazy_stub("wav_editor", "WAV Audio Editor",
                        ".wav", "/tools/wav_editor.mosl",
                        PLUG_ROLE_EDIT,
                        PLUG_KIND_BIT(PLUG_ASSET_SOUND) | PLUG_KIND_BIT(PLUG_ASSET_PATH),
                        PLUG_CAP_WINDOW | PLUG_CAP_MODAL | PLUG_CAP_INLINE | PLUG_CAP_LIVE_EDIT,
                        860, 500);

    _register_lazy_stub("gb_synth", "Game Boy Synth",
                        ".gbp", "/tools/gb_synth_plug.mosl",
                        PLUG_ROLE_SYNTH,
                        PLUG_KIND_BIT(PLUG_ASSET_SOUND),
                        PLUG_CAP_WINDOW | PLUG_CAP_MODAL | PLUG_CAP_INLINE | PLUG_CAP_AUDIO | PLUG_CAP_LIVE_EDIT,
                        720, 400);

    _register_lazy_stub("fx_bitcrush", "Bitcrusher FX",
                        "", "/tools/fx_bitcrush.mosl",
                        PLUG_ROLE_AUDIO_FX,
                        PLUG_KIND_BIT(PLUG_ASSET_SOUND),
                        PLUG_CAP_WINDOW | PLUG_CAP_INLINE | PLUG_CAP_AUDIO | PLUG_CAP_LIVE_EDIT,
                        420, 200);

    _register_lazy_stub("asset_studio", "Sea Asset Studio",
                        ".obj,.bmp,.wav,.spr", "/tools/asset_studio.mosl",
                        PLUG_ROLE_STUDIO,
                        PLUG_KIND_BIT(PLUG_ASSET_ASSETS) | PLUG_KIND_BIT(PLUG_ASSET_MESH) |
                        PLUG_KIND_BIT(PLUG_ASSET_TEX) | PLUG_KIND_BIT(PLUG_ASSET_SOUND),
                        PLUG_CAP_WINDOW | PLUG_CAP_MODAL | PLUG_CAP_LIVE_EDIT,
                        1160, 720);

    dbg_printf("PLUG: registry ready (%u slots)\r\n", PLUG_MAX_SLOTS);
}

void plug_detach_for_task(uint64_t task_id)
{
    if (task_id <= 1u)
    {
        return;
    }

    yield_lock_acquire(&_plug_lock);
    for (int32_t i = 0; i < PLUG_MAX_SLOTS; i++)
    {
        plug_desc_t *d = &_plug_slots[i];
        if ((d->flags & PLUG_SLOT_USED) &&
            d->owner_task_id != 0u &&
            (uint64_t)d->owner_task_id == task_id)
        {
            memset(&d->vt, 0, sizeof(d->vt));
            d->flags &= ~PLUG_SLOT_LOADED;
            d->owner_task_id = 0u;
        }
    }
    yield_lock_release(&_plug_lock);
}

int32_t plug_register(const plug_desc_t *desc)
{
    if (!desc)
    {
        return -1;
    }

    char name[PLUG_NAME_MAX];
    _copy_str(name, sizeof(name), desc->name);
    if (!name[0])
    {
        return -1;
    }

    bool incoming_loaded = _vt_has_code(&desc->vt);
    task_t *me = task_current();
    bool is_ephemeral = (me && me->id > 1u);

    yield_lock_acquire(&_plug_lock);

    int32_t target_idx = -1;
    for (int32_t i = 0; i < PLUG_MAX_SLOTS; i++)
    {
        if ((_plug_slots[i].flags & PLUG_SLOT_USED) &&
            strcmp(_plug_slots[i].name, name) == 0)
        {
            target_idx = i;
            break;
        }
        if (target_idx < 0 && !(_plug_slots[i].flags & PLUG_SLOT_USED))
        {
            target_idx = i;
        }
    }

    if (target_idx < 0)
    {
        yield_lock_release(&_plug_lock);
        return -1;
    }

    plug_desc_t *slot = &_plug_slots[target_idx];
    uint8_t was_used = (slot->flags & PLUG_SLOT_USED) != 0;
    if (was_used)
    {
        _plug_purge_if_stale_locked(slot);
        if (slot->flags & PLUG_SLOT_LOADED)
        {
            if (!incoming_loaded || (slot->owner_task_id == 0u && is_ephemeral))
            {
                yield_lock_release(&_plug_lock);
                return target_idx;
            }
        }
    }

    char prev_path[PLUG_PATH_MAX];
    prev_path[0] = '\0';
    if (was_used && slot->source_path[0])
    {
        _copy_str(prev_path, sizeof(prev_path), slot->source_path);
    }

    memcpy(slot, desc, sizeof(plug_desc_t));
    _copy_str(slot->name, sizeof(slot->name), name);
    slot->label[PLUG_LABEL_MAX - 1] = '\0';
    slot->ext_list[PLUG_EXT_MAX - 1] = '\0';
    slot->source_path[PLUG_PATH_MAX - 1] = '\0';
    if (!slot->source_path[0] && prev_path[0])
    {
        _copy_str(slot->source_path, sizeof(slot->source_path), prev_path);
    }

    bool loaded = _vt_has_code(&slot->vt);
    slot->flags = PLUG_SLOT_USED | (loaded ? PLUG_SLOT_LOADED : 0u);
    if (loaded)
    {
        slot->owner_task_id = is_ephemeral ? me->id : 0u;
    }
    else
    {
        slot->owner_task_id = 0u;
    }

    yield_lock_release(&_plug_lock);
    if (hook_active(HOOK_PLUG_REGISTER))
    {
        hook_emit(HOOK_PLUG_REGISTER, slot);
    }
    return target_idx;
}

int32_t plug_unregister(const char *name)
{
    if (!name || !name[0])
    {
        return -1;
    }

    yield_lock_acquire(&_plug_lock);
    for (int32_t i = 0; i < PLUG_MAX_SLOTS; i++)
    {
        if ((_plug_slots[i].flags & PLUG_SLOT_USED) &&
            strcmp(_plug_slots[i].name, name) == 0)
        {
            memset(&_plug_slots[i], 0, sizeof(plug_desc_t));
            yield_lock_release(&_plug_lock);
            return 0;
        }
    }
    yield_lock_release(&_plug_lock);
    return -1;
}

plug_desc_t *plug_find(const char *name)
{
    if (!name || !name[0])
    {
        return (0);
    }

    yield_lock_acquire(&_plug_lock);
    for (int32_t i = 0; i < PLUG_MAX_SLOTS; i++)
    {
        if ((_plug_slots[i].flags & PLUG_SLOT_USED) &&
            strcmp(_plug_slots[i].name, name) == 0)
        {
            plug_desc_t *out = &_plug_slots[i];
            _plug_purge_if_stale_locked(out);
            yield_lock_release(&_plug_lock);
            return out;
        }
    }
    yield_lock_release(&_plug_lock);
    return (0);
}

plug_desc_t *plug_find_for(uint32_t role, uint32_t asset_kind, const char *ext)
{
    if (asset_kind >= 32u)
    {
        return (0);
    }
    uint32_t kbit = (asset_kind > 0u) ? PLUG_KIND_BIT(asset_kind) : 0u;

    yield_lock_acquire(&_plug_lock);
    for (int32_t i = 0; i < PLUG_MAX_SLOTS; i++)
    {
        plug_desc_t *d = &_plug_slots[i];
        if (!(d->flags & PLUG_SLOT_USED))
        {
            continue;
        }
        _plug_purge_if_stale_locked(d);
        if (role != PLUG_ROLE_NONE && d->role != role)
        {
            continue;
        }
        if (kbit && !(d->asset_kinds & kbit))
        {
            continue;
        }
        if (ext && ext[0] && !_ext_list_matches(d->ext_list, ext))
        {
            continue;
        }
        yield_lock_release(&_plug_lock);
        return d;
    }
    yield_lock_release(&_plug_lock);
    return (0);
}

uint32_t plug_count(void)
{
    uint32_t n = 0;
    yield_lock_acquire(&_plug_lock);
    for (int32_t i = 0; i < PLUG_MAX_SLOTS; i++)
    {
        if (_plug_slots[i].flags & PLUG_SLOT_USED)
        {
            n++;
        }
    }
    yield_lock_release(&_plug_lock);
    return n;
}

plug_desc_t *plug_get(uint32_t index)
{
    uint32_t seen = 0;
    yield_lock_acquire(&_plug_lock);
    for (int32_t i = 0; i < PLUG_MAX_SLOTS; i++)
    {
        if (_plug_slots[i].flags & PLUG_SLOT_USED)
        {
            if (seen == index)
            {
                plug_desc_t *out = &_plug_slots[i];
                _plug_purge_if_stale_locked(out);
                yield_lock_release(&_plug_lock);
                return out;
            }
            seen++;
        }
    }
    yield_lock_release(&_plug_lock);
    return (0);
}

int32_t plug_ensure_loaded(plug_desc_t *desc)
{
    if (!desc)
    {
        return -1;
    }

    char path[PLUG_PATH_MAX];

    yield_lock_acquire(&_plug_lock);
    if (!_is_registry_slot(desc) || !(desc->flags & PLUG_SLOT_USED))
    {
        yield_lock_release(&_plug_lock);
        return -1;
    }

    /* If the task that compiled this MOSL plugin has exited, its JIT code heap
       was freed -- clear the stale vtable and cleanly reload on the caller. */
    _plug_purge_if_stale_locked(desc);

    if ((desc->flags & PLUG_SLOT_LOADED) && _vt_has_code(&desc->vt))
    {
        yield_lock_release(&_plug_lock);
        return 0;
    }

    if (!desc->source_path[0])
    {
        yield_lock_release(&_plug_lock);
        return -1;
    }

    _copy_str(path, sizeof(path), desc->source_path);
    yield_lock_release(&_plug_lock);

    if (hook_active(HOOK_PLUG_LOAD_BEGIN))
    {
        hook_emit(HOOK_PLUG_LOAD_BEGIN, desc);
    }

    task_t *me = task_current();
    uint8_t prev_loading = me ? me->plug_loading : 0;
    if (me)
    {
        me->plug_loading = 1;
    }
    int rc = lang_compile_file(path, LANG_CF_SILENT);
    if (me)
    {
        me->plug_loading = prev_loading;
    }

    if (hook_active(HOOK_PLUG_LOAD_END))
    {
        hook_emit(HOOK_PLUG_LOAD_END, desc);
    }

    if (rc != 0)
    {
        return -1;
    }

    yield_lock_acquire(&_plug_lock);
    _plug_purge_if_stale_locked(desc);
    bool ok = (desc->flags & PLUG_SLOT_USED) &&
              (desc->flags & PLUG_SLOT_LOADED) &&
              _vt_has_code(&desc->vt);
    yield_lock_release(&_plug_lock);
    return ok ? 0 : -1;
}

int32_t plug_is_standalone(const char *source_path)
{
    task_t *me = task_current();
    if (!me || me->plug_loading || !me->run_path[0] || !source_path || !source_path[0])
    {
        return 0;
    }
    const char *a = _skip_leading_slash(me->run_path);
    const char *b = _skip_leading_slash(source_path);
    return strcmp(a, b) == 0 ? 1 : 0;
}

int32_t plug_invoke_by_name(const char *name, void *target, uint32_t kind,
                            plug_host_t *host, const plug_cfg_t *cfg, void *out)
{
    plug_desc_t *desc = plug_find(name);
    if (!desc || desc->role == PLUG_ROLE_NONE || plug_ensure_loaded(desc) != 0 ||
        desc->role == PLUG_ROLE_NONE)
    {
        return -1;
    }
    if (desc->vt.invoke)
    {
        return desc->vt.invoke(target, kind, host, cfg, out);
    }
    if (desc->vt.open && desc->vt.render)
    {
        return plug_run_modal_c(desc, target, kind, cfg, desc->label[0] ? desc->label : desc->name);
    }
    return -1;
}

/* ---- C-Side Modal Runner (lets Paradise / Fool host any MOSL plugin modal!) ---- */

typedef struct {
    int dirty;
    int modified;
    int committed;
    int closed;
} plug_c_modal_state_t;

static void _c_host_dirty(void *ctx)
{
    ((plug_c_modal_state_t *)ctx)->dirty = 1;
}

static void _c_host_change(void *ctx)
{
    plug_c_modal_state_t *st = (plug_c_modal_state_t *)ctx;
    st->modified = 1;
    st->dirty = 1;
}

static void _c_host_commit(void *ctx)
{
    plug_c_modal_state_t *st = (plug_c_modal_state_t *)ctx;
    st->committed = 1;
    st->closed = 1;
}

static void _c_host_close(void *ctx)
{
    ((plug_c_modal_state_t *)ctx)->closed = 1;
}

static int32_t _c_host_invoke(void *ctx, const char *name, void *target,
                              uint32_t kind, const plug_cfg_t *cfg, void *out)
{
    (void)ctx;
    return plug_invoke_by_name(name, target, kind, (0), cfg, out);
}

int32_t plug_run_modal_c(plug_desc_t *desc, void *target, uint32_t kind,
                         const plug_cfg_t *cfg, const char *title)
{
    if (!desc || plug_ensure_loaded(desc) != 0 || !desc->vt.open || !desc->vt.render)
    {
        return -1;
    }

    uint16_t w = desc->pref_w ? desc->pref_w : 760;
    uint16_t h = desc->pref_h ? desc->pref_h : 540;
    const char *win_title = (title && title[0]) ? title
                          : (desc->label[0] ? desc->label : desc->name);

    window_t *parent = win_current();
    window_t *modal = win_create_modal(w, h, win_title);
    if (!modal || !modal->canvas)
    {
        if (modal)
        {
            win_modal_result(modal, 0);
        }
        if (parent)
        {
            win_focus(parent);
        }
        return -1;
    }
    uint32_t modal_id = modal->id;

    plug_c_modal_state_t st;
    memset(&st, 0, sizeof(st));
    st.dirty = 1;

    plug_host_t host;
    host.ctx = &st;
    host.mark_dirty = _c_host_dirty;
    host.on_change = _c_host_change;
    host.on_commit = _c_host_commit;
    host.on_close = _c_host_close;
    host.invoke = _c_host_invoke;

    plug_cfg_t local_cfg;
    if (cfg)
    {
        local_cfg = *cfg;
    }
    else
    {
        memset(&local_cfg, 0, sizeof(local_cfg));
        local_cfg.size = sizeof(plug_cfg_t);
    }
    local_cfg.mode = PLUG_MODE_MODAL;

    void *inst = desc->vt.open(target, kind, &host, &local_cfg);
    if (!inst)
    {
        win_modal_result(modal, 0);
        if (parent)
        {
            win_focus(parent);
        }
        return -1;
    }

    bool audio_on = false;
    int16_t audio_buf[512 * 2];
    if ((desc->caps & PLUG_CAP_AUDIO) && desc->vt.process_audio)
    {
        if (hda_stream_open(48000, 16, 2, 4096) == 0)
        {
            audio_on = true;
        }
    }

    uint64_t last_us = pit_timestamp_us();
    task_t *self = task_current();

    while (!st.closed && modal && !modal->modal_done && !win_should_close(modal))
    {
        event_t ev = event_poll(&self->events);
        while (ev.type != EV_NONE)
        {
            if (ev.type == EV_MSG)
            {
                if (ev.msg.code == MSG_WM_WINDOW_DESTROYED && (uint32_t)ev.msg.arg1 == modal_id)
                {
                    st.closed = 1;
                    modal = (0);
                    break;
                }
                if (ev.msg.code == MSG_WM_WINDOW_RESIZED)
                {
                    st.dirty = 1;
                    ev = event_poll(&self->events);
                    continue;
                }
            }

            event_t tev = ev;
            if (modal && modal->canvas)
            {
                if (tev.type == EV_MOUSE_BUTTON)
                {
                    tev.mouse_button.x = (int16_t)((int32_t)tev.mouse_button.x - (int32_t)modal->canvas->x);
                    tev.mouse_button.y = (int16_t)((int32_t)tev.mouse_button.y - (int32_t)modal->canvas->y);
                }
                else if (tev.type == EV_MOUSE_MOVE)
                {
                    tev.mouse_move.x -= (int32_t)modal->canvas->x;
                    tev.mouse_move.y -= (int32_t)modal->canvas->y;
                }
            }

            uint32_t res = desc->vt.event ? desc->vt.event(inst, &tev) : 0u;
            if (res & PLUG_EV_DIRTY)
            {
                st.dirty = 1;
            }
            if (res & PLUG_EV_MODIFIED)
            {
                st.modified = 1;
                st.dirty = 1;
            }
            if (res & PLUG_EV_COMMIT)
            {
                st.committed = 1;
                st.closed = 1;
                break;
            }
            if (res & PLUG_EV_CLOSE)
            {
                st.closed = 1;
                break;
            }
            if (!(res & PLUG_EV_CONSUMED) &&
                ev.type == EV_KEY_PRESS && ev.key.scancode == SC_ESCAPE)
            {
                st.closed = 1;
                break;
            }
            if (!modal || modal->modal_done || win_should_close(modal))
            {
                st.closed = 1;
                break;
            }
            ev = event_poll(&self->events);
        }

        uint64_t now_us = pit_timestamp_us();
        uint64_t dt_us = now_us - last_us;
        last_us = now_us;

        if (desc->vt.tick && !st.closed)
        {
            uint32_t tres = desc->vt.tick(inst, dt_us);
            if (tres & (PLUG_EV_DIRTY | PLUG_EV_MODIFIED))
            {
                st.dirty = 1;
            }
            if (tres & PLUG_EV_MODIFIED)
            {
                st.modified = 1;
            }
            if (tres & PLUG_EV_COMMIT)
            {
                st.committed = 1;
                st.closed = 1;
            }
            if (tres & PLUG_EV_CLOSE)
            {
                st.closed = 1;
            }
        }

        if (audio_on && !st.closed)
        {
            int32_t q = hda_stream_queued_frames();
            if (q >= 0 && q < 2048)
            {
                memset(audio_buf, 0, sizeof(audio_buf));
                desc->vt.process_audio(inst, audio_buf, 512, 48000);
                hda_stream_write((uint8_t *)audio_buf, (uint32_t)sizeof(audio_buf));
            }
        }

        if (st.dirty && !st.closed && modal && modal->canvas)
        {
            st.dirty = 0;
            desc->vt.render(inst, modal->canvas);
            canvas_present(modal->canvas);
        }

        if (!st.closed)
        {
            task_sleep_us(audio_on ? 4000 : 10000);
        }
    }

    if (audio_on)
    {
        hda_stream_stop();
    }
    if (desc->vt.close)
    {
        desc->vt.close(inst);
    }
    if (modal)
    {
        win_modal_result(modal, st.committed ? 1 : 0);
    }
    else
    {
        win_destroy_id(modal_id);
    }
    if (parent)
    {
        win_focus(parent);
    }
    return st.committed ? 1 : 0;
}

/* ---- Typed C/MOSL vtable & host trampolines ---- */

void *plug_call_open(plug_desc_t *desc, void *target, uint32_t kind,
                     plug_host_t *host, const plug_cfg_t *cfg)
{
    if (!desc)
    {
        return (0);
    }
    if ((desc->flags & PLUG_SLOT_USED) &&
        !(desc->owner_task_id == 0u && (desc->flags & PLUG_SLOT_LOADED) && _vt_has_code(&desc->vt)))
    {
        if (plug_ensure_loaded(desc) != 0)
        {
            return (0);
        }
    }
    return desc->vt.open ? desc->vt.open(target, kind, host, cfg) : (0);
}

void plug_call_close(plug_desc_t *desc, void *inst)
{
    if (desc && desc->vt.close && inst)
    {
        desc->vt.close(inst);
    }
}

int32_t plug_call_invoke(plug_desc_t *desc, void *target, uint32_t kind,
                         plug_host_t *host, const plug_cfg_t *cfg, void *out)
{
    if (!desc)
    {
        return -1;
    }
    if ((desc->flags & PLUG_SLOT_USED) &&
        !(desc->owner_task_id == 0u && (desc->flags & PLUG_SLOT_LOADED) && _vt_has_code(&desc->vt)))
    {
        if (plug_ensure_loaded(desc) != 0)
        {
            return -1;
        }
    }
    return desc->vt.invoke ? desc->vt.invoke(target, kind, host, cfg, out) : -1;
}

uint32_t plug_call_event(plug_desc_t *desc, void *inst, event_t *ev)
{
    return (desc && desc->vt.event && inst && ev) ? desc->vt.event(inst, ev) : 0u;
}

uint32_t plug_call_tick(plug_desc_t *desc, void *inst, uint64_t dt_us)
{
    return (desc && desc->vt.tick && inst) ? desc->vt.tick(inst, dt_us) : 0u;
}

void plug_call_render(plug_desc_t *desc, void *inst, canvas_t *sub)
{
    if (desc && desc->vt.render && inst && sub)
    {
        desc->vt.render(inst, sub);
    }
}

uint32_t plug_call_audio(plug_desc_t *desc, void *inst, int16_t *io_lr,
                         uint32_t frames, uint32_t rate)
{
    return (desc && desc->vt.process_audio && inst && io_lr && frames > 0)
        ? desc->vt.process_audio(inst, io_lr, frames, rate) : 0u;
}

int32_t plug_call_cmd(plug_desc_t *desc, void *inst, uint32_t op, void *arg)
{
    return (desc && desc->vt.cmd && inst) ? desc->vt.cmd(inst, op, arg) : -1;
}

void plug_host_dirty(plug_host_t *host)
{
    if (host && host->mark_dirty)
    {
        host->mark_dirty(host->ctx);
    }
}

void plug_host_change(plug_host_t *host)
{
    if (host && host->on_change)
    {
        host->on_change(host->ctx);
    }
}

void plug_host_commit(plug_host_t *host)
{
    if (host && host->on_commit)
    {
        host->on_commit(host->ctx);
    }
}

void plug_host_close(plug_host_t *host)
{
    if (host && host->on_close)
    {
        host->on_close(host->ctx);
    }
}

int32_t plug_host_invoke(plug_host_t *host, const char *name, void *target,
                         uint32_t kind, const plug_cfg_t *cfg, void *out)
{
    if (host && host->invoke)
    {
        return host->invoke(host->ctx, name, target, kind, cfg, out);
    }
    return plug_invoke_by_name(name, target, kind, (0), cfg, out);
}

/* ---- Self-contained MOSL Exports (no edits needed in export_table.c) ---- */

MOSL_EXPORT_SIG(plug_register,       "(ptr desc) -> i32");
MOSL_EXPORT_SIG(plug_unregister,     "(str name) -> i32");
MOSL_EXPORT_SIG(plug_find,           "(str name) -> ptr");
MOSL_EXPORT_SIG(plug_find_for,       "(u32 role, u32 asset_kind, str ext) -> ptr");
MOSL_EXPORT_SIG(plug_count,          "() -> u32");
MOSL_EXPORT_SIG(plug_get,            "(u32 index) -> ptr");
MOSL_EXPORT_SIG(plug_ensure_loaded,  "(ptr desc) -> i32");
MOSL_EXPORT_SIG(plug_is_standalone,  "(str source_path) -> i32");
MOSL_EXPORT_SIG(plug_arg_str,        "(str args, str key, ptr out, u32 out_cap) -> i32");
MOSL_EXPORT_SIG(plug_invoke_by_name, "(str name, ptr target, u32 kind, ptr host, ptr cfg, ptr out) -> i32");
MOSL_EXPORT_SIG(plug_run_modal_c,    "(ptr desc, ptr target, u32 kind, ptr cfg, str title) -> i32");
MOSL_EXPORT_SIG(plug_call_open,      "(ptr desc, ptr target, u32 kind, ptr host, ptr cfg) -> ptr");
MOSL_EXPORT_SIG(plug_call_close,     "(ptr desc, ptr inst) -> U0");
MOSL_EXPORT_SIG(plug_call_invoke,    "(ptr desc, ptr target, u32 kind, ptr host, ptr cfg, ptr out) -> i32");
MOSL_EXPORT_SIG(plug_call_event,     "(ptr desc, ptr inst, ptr ev) -> u32");
MOSL_EXPORT_SIG(plug_call_tick,      "(ptr desc, ptr inst, u64 dt_us) -> u32");
MOSL_EXPORT_SIG(plug_call_render,    "(ptr desc, ptr inst, ptr sub) -> U0");
MOSL_EXPORT_SIG(plug_call_audio,     "(ptr desc, ptr inst, ptr io_lr, u32 frames, u32 rate) -> u32");
MOSL_EXPORT_SIG(plug_call_cmd,       "(ptr desc, ptr inst, u32 op, ptr arg) -> i32");
MOSL_EXPORT_SIG(plug_host_dirty,     "(ptr host) -> U0");
MOSL_EXPORT_SIG(plug_host_change,    "(ptr host) -> U0");
MOSL_EXPORT_SIG(plug_host_commit,    "(ptr host) -> U0");
MOSL_EXPORT_SIG(plug_host_close,     "(ptr host) -> U0");
MOSL_EXPORT_SIG(plug_host_invoke,    "(ptr host, str name, ptr target, u32 kind, ptr cfg, ptr out) -> i32");

/*************************************************************************************//*
/
/ JON-STR 2026
/  - Unified 1024-slot Kernel Plugin Registry & Host ABI
/  - Shared directly by C (Fool, Paradise, TopBar) and MOSL (Sea, Asset Studio,
/    Sprite/Model/Wav Editors, Synths, Audio FX, CLI scripts)
/
*//*************************************************************************************/

#ifndef SYS_PLUG_H
#define SYS_PLUG_H

#include <stdint.h>
#include <stdbool.h>
#include "event/event.h"
#include "video/canvas.h"

/* ---- Registry Capacity & Limits ---- */

#define PLUG_MAX_SLOTS      1024
#define PLUG_NAME_MAX       48
#define PLUG_LABEL_MAX      48
#define PLUG_EXT_MAX        64
#define PLUG_PATH_MAX       128

/* ---- Plugin Roles ---- */

#define PLUG_ROLE_NONE      0u
#define PLUG_ROLE_EDIT      1u  /* Interactive asset editor (sprite, model, wav) */
#define PLUG_ROLE_VIEW      2u  /* Read-only viewer / inspector                  */
#define PLUG_ROLE_PICK      3u  /* Picker dialog (file browser, color picker)    */
#define PLUG_ROLE_FILTER    4u  /* Headless transform / batch operation          */
#define PLUG_ROLE_SYNTH     5u  /* Real-time / offline instrument generator      */
#define PLUG_ROLE_AUDIO_FX  6u  /* Real-time / offline stereo DSP effect         */
#define PLUG_ROLE_WIDGET    7u  /* TopBar / HUD widget                           */
#define PLUG_ROLE_STUDIO    8u  /* Composite multi-asset host (Asset Studio)     */

/* ---- Asset Kinds (aligned 1:1 with /lib/aot/assets.mosl + Stage 2-5 studios) ---- */

#define PLUG_ASSET_NONE      0u
#define PLUG_ASSET_TEX       1u  /* gfx::tex_t *             */
#define PLUG_ASSET_SPRITE    2u  /* gfx::sprite_t *          */
#define PLUG_ASSET_MESH      3u  /* sea::mesh_t *            */
#define PLUG_ASSET_SOUND     4u  /* aot_sound_t *            */
#define PLUG_ASSET_TEXT      5u  /* u8 *                     */
#define PLUG_ASSET_PATH      6u  /* FPFS path char *         */
#define PLUG_ASSET_ASSETS    7u  /* asset_mgr_t *            */
#define PLUG_ASSET_WORLD     8u  /* sea::world_t *           */
#define PLUG_ASSET_TERRAIN   9u  /* sea::terrain_t *         */
#define PLUG_ASSET_BUILDING  10u /* sea::building_recipe_t * */
#define PLUG_ASSET_PALETTE   11u /* palette_set_t *          */
#define PLUG_ASSET_KIT_DB    12u /* kit_db_t *               */
#define PLUG_ASSET_NARRATIVE 13u /* narrative_db_t *         */
#define PLUG_ASSET_CUTSCENE  14u /* sea::cutscene_t *        */
#define PLUG_ASSET_SCENE     15u /* sea::scene_t *           */
#define PLUG_ASSET_PROJECT   16u /* sea::project_t *         */

#define PLUG_KIND_BIT(k)    (1u << (k))

/* ---- Host Presentation Modes ---- */

#define PLUG_MODE_WINDOW    0u
#define PLUG_MODE_PANEL     1u
#define PLUG_MODE_INLINE    2u
#define PLUG_MODE_MODAL     3u
#define PLUG_MODE_HEADLESS  4u

/* ---- Universal Config Flags (plug_cfg_t.flags) ---- */

#define PLUG_F_READONLY     (1u << 0)
#define PLUG_F_COMPACT      (1u << 1)
#define PLUG_F_NO_MENUBAR   (1u << 2)
#define PLUG_F_LIVE_APPLY   (1u << 3)
#define PLUG_F_ALLOW_RESIZE (1u << 4)

/* ---- Plugin Capabilities (plug_desc_t.caps) ---- */

#define PLUG_CAP_INLINE     (1u << 0)
#define PLUG_CAP_MODAL      (1u << 1)
#define PLUG_CAP_WINDOW     (1u << 2)
#define PLUG_CAP_HEADLESS   (1u << 3)
#define PLUG_CAP_AUDIO      (1u << 4)
#define PLUG_CAP_LIVE_EDIT  (1u << 5)
#define PLUG_CAP_PANEL      (1u << 6)

/* ---- Event / Tick Return Flags ---- */

#define PLUG_EV_NONE        0u
#define PLUG_EV_CONSUMED    (1u << 0)
#define PLUG_EV_DIRTY       (1u << 1)
#define PLUG_EV_MODIFIED    (1u << 2)
#define PLUG_EV_COMMIT      (1u << 3)
#define PLUG_EV_CLOSE       (1u << 4)

/* ---- Slot Internal Flags ---- */

#define PLUG_SLOT_USED      (1u << 0)
#define PLUG_SLOT_LOADED    (1u << 1)

/* ---- Standard Commands (vt.cmd) ---- */

#define PLUG_CMD_UNDO          1u
#define PLUG_CMD_REDO          2u
#define PLUG_CMD_SAVE          3u
#define PLUG_CMD_NOTE_ON       4u  /* arg = plug_note_t *      */
#define PLUG_CMD_NOTE_OFF      5u  /* arg = plug_note_t *      */
#define PLUG_CMD_PARAM_COUNT   6u  /* returns count            */
#define PLUG_CMD_PARAM_INFO    7u  /* arg = plug_param_t *     */
#define PLUG_CMD_GET_PARAM     8u  /* arg = plug_param_t *     */
#define PLUG_CMD_SET_PARAM     9u  /* arg = plug_param_t *     */
#define PLUG_CMD_BAKE          10u /* arg = plug_bake_t *      */
#define PLUG_CMD_GET_TITLE     11u /* arg = char[64]           */
#define PLUG_CMD_IS_DIRTY      12u /* returns 1 if dirty       */
#define PLUG_CMD_RESIZE        13u /* arg = u32[2] { w, h }    */
#define PLUG_CMD_SAVE_STATE    14u /* arg = u8 * / ctx         */
#define PLUG_CMD_LOAD_STATE    15u /* arg = u8 * / ctx         */
#define PLUG_CMD_RELOAD_DATA   16u /* reload from disk / ctx   */
#define PLUG_CMD_GET_SELECTION 17u /* arg = ptr out            */
#define PLUG_CMD_SET_SELECTION 18u /* arg = ptr in             */
#define PLUG_CMD_GOTO_LINE     19u /* arg = u32 * (1-based)    */
#define PLUG_CMD_OPEN_PATH     20u /* arg = const char *path   */
#define PLUG_CMD_HOTPATCH      21u /* arg = jit_module_t *     */

/* ---- Typed Config Extension 4CC Magics ---- */

#define PLUG_EXT_BROWSE     0x53575242u /* 'BRWS' */
#define PLUG_EXT_SPRITE     0x52505350u /* 'PSPR' */
#define PLUG_EXT_MODEL      0x4C444D50u /* 'PMDL' */
#define PLUG_EXT_WAV        0x56415750u /* 'PWAV' */
#define PLUG_EXT_SYNTH      0x4E595350u /* 'PSYN' */
#define PLUG_EXT_SEA_CTX    0x58434553u /* 'SECX' */
#define PLUG_EXT_CODE_CTX   0x58434443u /* 'CDCX' */

/* ---- Shared C / MOSL ABI Structs ---- */

typedef struct plug_cfg {
    uint32_t    size;       /* sizeof(plug_cfg_t) == 32                        */
    uint32_t    mode;       /* PLUG_MODE_*                                     */
    uint32_t    flags;      /* PLUG_F_*                                        */
    uint32_t    ext_magic;  /* 0 or PLUG_EXT_* 4CC                             */
    const char *args;       /* optional Plan-9 "k=v;k2=v2" option string       */
    void       *ext;        /* optional typed extension struct                 */
} plug_cfg_t;
_Static_assert(sizeof(plug_cfg_t) == 32, "plug_cfg_t ABI");

typedef struct plug_host {
    void *ctx;
    void (*mark_dirty)(void *ctx);
    void (*on_change)(void *ctx);
    void (*on_commit)(void *ctx);
    void (*on_close)(void *ctx);
    int32_t (*invoke)(void *ctx, const char *name, void *target,
                      uint32_t kind, const plug_cfg_t *cfg, void *out);
} plug_host_t;
_Static_assert(sizeof(plug_host_t) == 48, "plug_host_t ABI");

typedef struct plug_vt {
    void    *(*open)(void *target, uint32_t kind, plug_host_t *host, const plug_cfg_t *cfg);
    void     (*close)(void *inst);
    int32_t  (*invoke)(void *target, uint32_t kind, plug_host_t *host, const plug_cfg_t *cfg, void *out);
    uint32_t (*event)(void *inst, event_t *ev);
    uint32_t (*tick)(void *inst, uint64_t dt_us);
    void     (*render)(void *inst, canvas_t *sub);
    uint32_t (*process_audio)(void *inst, int16_t *io_lr, uint32_t frames, uint32_t rate);
    int32_t  (*cmd)(void *inst, uint32_t op, void *arg);
} plug_vt_t;
_Static_assert(sizeof(plug_vt_t) == 64, "plug_vt_t ABI");

typedef struct plug_desc {
    char      name[PLUG_NAME_MAX];         /* 48  */
    char      label[PLUG_LABEL_MAX];       /* 48  */
    char      ext_list[PLUG_EXT_MAX];      /* 64  */
    char      source_path[PLUG_PATH_MAX];  /* 128 */
    uint32_t  role;                        /* 4   */
    uint32_t  asset_kinds;                 /* 4   */
    uint32_t  caps;                        /* 4   */
    uint32_t  version;                     /* 4   */
    uint16_t  pref_w;                      /* 2   */
    uint16_t  pref_h;                      /* 2   */
    uint32_t  owner_task_id;               /* 4   */
    uint32_t  flags;                       /* 4   */
    uint32_t  _pad;                        /* 4   */
    plug_vt_t vt;                          /* 64  */
} plug_desc_t;
_Static_assert(sizeof(plug_desc_t) == 384, "plug_desc_t ABI");

typedef struct plug_param {
    uint32_t id;
    uint32_t flags;
    char     name[24];
    uint32_t min_f32;   /* IEEE-754 f32 bits (matches MOSL f32 without kernel SSE) */
    uint32_t max_f32;
    uint32_t val_f32;
    uint32_t step_f32;
} plug_param_t;
_Static_assert(sizeof(plug_param_t) == 48, "plug_param_t ABI");

typedef struct plug_note {
    uint8_t  channel;
    uint8_t  note;
    uint8_t  velocity;
    uint8_t  reserved;
    uint32_t freq_f32;  /* IEEE-754 f32 bits */
    uint32_t duration_ms;
    uint32_t _pad;
} plug_note_t;
_Static_assert(sizeof(plug_note_t) == 16, "plug_note_t ABI");

typedef struct plug_bake {
    void    *dst;
    uint32_t dst_kind;
    uint32_t rate;
    uint32_t duration_ms;
    uint8_t  note;
    uint8_t  velocity;
    uint16_t _pad;
    uint64_t _rsv;
} plug_bake_t;
_Static_assert(sizeof(plug_bake_t) == 32, "plug_bake_t ABI");

typedef struct plug_code_ctx {
    void    *jit_mod;      /* jit_module_t * (autocomplete + Ctrl+Enter hotpatch) */
    void    *ht_override;  /* optional hash_table_t * if jit_mod == NULL */
    uint32_t initial_line; /* 1-based line to jump to on open (0 = top) */
    uint32_t flags;        /* bit 0: read-only */
} plug_code_ctx_t;
_Static_assert(sizeof(plug_code_ctx_t) == 24, "plug_code_ctx_t ABI");

/* ---- Kernel API ---- */

void         plug_init(void);
void         plug_detach_for_task(uint64_t task_id);
int32_t      plug_register(const plug_desc_t *desc);
int32_t      plug_unregister(const char *name);
plug_desc_t *plug_find(const char *name);
plug_desc_t *plug_find_for(uint32_t role, uint32_t asset_kind, const char *ext);
uint32_t     plug_enum_for(uint32_t role, uint32_t asset_kind, const char *ext,
                           plug_desc_t **out, uint32_t cap);
uint32_t     plug_count(void);
plug_desc_t *plug_get(uint32_t index);
int32_t      plug_ensure_loaded(plug_desc_t *desc);
int32_t      plug_reload(const char *name);
uint32_t     plug_active_refs(const char *name);
int32_t      plug_discover_dir(const char *dir_path);
int32_t      plug_is_standalone(const char *source_path);
int32_t      plug_arg_str(const char *args, const char *key, char *out, uint32_t out_cap);
int32_t      plug_invoke_by_name(const char *name, void *target, uint32_t kind,
                                 plug_host_t *host, const plug_cfg_t *cfg, void *out);
int32_t      plug_run_modal_c(plug_desc_t *desc, void *target, uint32_t kind,
                              const plug_cfg_t *cfg, const char *title);

/* ---- Typed C/MOSL vtable & host call trampolines ---- */

void        *plug_call_open(plug_desc_t *desc, void *target, uint32_t kind,
                            plug_host_t *host, const plug_cfg_t *cfg);
void         plug_call_close(plug_desc_t *desc, void *inst);
int32_t      plug_call_invoke(plug_desc_t *desc, void *target, uint32_t kind,
                              plug_host_t *host, const plug_cfg_t *cfg, void *out);
uint32_t     plug_call_event(plug_desc_t *desc, void *inst, event_t *ev);
uint32_t     plug_call_tick(plug_desc_t *desc, void *inst, uint64_t dt_us);
void         plug_call_render(plug_desc_t *desc, void *inst, canvas_t *sub);
uint32_t     plug_call_audio(plug_desc_t *desc, void *inst, int16_t *io_lr,
                             uint32_t frames, uint32_t rate);
int32_t      plug_call_cmd(plug_desc_t *desc, void *inst, uint32_t op, void *arg);

void         plug_host_dirty(plug_host_t *host);
void         plug_host_change(plug_host_t *host);
void         plug_host_commit(plug_host_t *host);
void         plug_host_close(plug_host_t *host);
int32_t      plug_host_invoke(plug_host_t *host, const char *name, void *target,
                              uint32_t kind, const plug_cfg_t *cfg, void *out);

#endif /* SYS_PLUG_H */

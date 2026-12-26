# Paper Plains V5 — Engineering Decisions Log

## Session 1 Decisions

### D1.1 — Preserve Recent Antigravity Overhaul Work
- **Decision:** Retain all intended improvements in the working tree (`usb_msc.c` fast-poll, `mixer_fade_stop`, `KIT_INV_MAX_SLOTS=24`, 150 HP metal shutters, `world_io.mosl` rect-pad/water fallback, `player.mosl` indoor snap & buoyancy clamping, V3 +Z creature normalization & clips, 4-light GPU parity & VBO invalidation, amortized chunk/nav streaming, `bgm_v2` preinit reverb & ducking, `pp_breaches` persistence, `world.seaworld` & `director.json` tunings, `test_paper_plains_overhaul.mosl`) and fix bugs discovered within or alongside them rather than reverting.

### D1.2 — Canonical Data Truth & Fallback Synchronization
- **Decision:** Treat `data/*.json` and `world.seaworld` as canonical tuning values. Synchronized hardcoded fallbacks in `survival.mosl`, `entities.mosl`, `anomalies.mosl`, `shelter.mosl`, and `world.mosl` to match canonical data (Lucidity `drain_per_sec = 0.032`, all 9 `director.json` spawn rules & Eclipse `palette_id = 3`, all 9 `bestiary.json` entries, `radio.json` AM 1040 bearing `(160, 1.8, -340)`, `PP_ITEM_HOUSE_KEY = KIT_CAT_KEY (8)`, `world.seaworld` pads/splines/Creek volume, `cutscenes.json` XZ origin shift, `game.seaproj` 6 missing bestiary meshes, and 24-slot Hiking Pack strings).

### D1.3 — Backward-Compatible `SEA_SAVE 1` Ground Loot Persistence
- **Decision:** Persist dynamic ground drops via optional `pp_gdrops` blob (`pp_gdrop_save_t` array) plus `pp_gdrop_n` and `pp_drop_seq` KVs inside existing `SEA_SAVE 1` documents (`world_save_pickups` / `world_load_pickups`), preserving full `item_inst_t` state (`item_id`, `qty`, `cond_pct`, `loaded_ammo`, `loaded_grade`, `jammed`, `power_pct`, `world_pos`, `yaw`, `label`).
- **Compatibility:** Older saves lacking `pp_gdrops`/`pp_gdrop_n` load cleanly with 0 dynamic drops.
- **Anti-Bloat:** Dynamic ground drops (`is_ground_drop == 1`) never write `PP_PICKUP_DELTA_KEY` tombstones into `pw->cm.deltas`; picking them up frees their slot cleanly while static/building pickups (`is_ground_drop == 0`) continue using `PP_PICKUP_DELTA_KEY`.
- **Pool Resilience:** Raised `PP_MAX_PICKUPS` from `96` to `256` with graceful eviction (preferring oldest hibernated unloaded-chunk ground drop, then oldest ground drop) and chunk load/unload hibernation so pool exhaustion cannot break drops.

### D1.4 — Sleep Time, Resource Accounting & Save Confirmation Rules
- **Decision:**
  - `shelter_attempt_sleep` and `shelter_attempt_field_sleep` never claim `"Progress saved!"`; `paper_plains.mosl` emits save confirmation strictly after checking `story_save_fpfs(...) == true`, or a loud failure warning on `false`.
  - Peaceful sleep computes exact elapsed hours `adv / 60.0f` (no `+1440` jump for `04:01–05:59 AM`, no 16h cap). Resting metabolic drain is `1.15/hr` Hunger and `1.55/hr` Thirst (~0.65× awake idle). Active Bleeding blocks sleep (`PP_SLEEP_BLOCKED`); Hunger or Thirst hitting `0` suppresses overnight HP heal and logs honest starvation/dehydration damage.
  - Timed buffs expire across elapsed real-equivalent seconds; lit flares extinguish/despawn; active flashlight/radio batteries drain; Director `noise_heat` clears and expired weather/cooldowns advance.
  - Night breaches clamp wake time forward past `01:30 AM` (preventing +23.5h wrap), charge proportional pre-breach vitals/batteries, format actual `hh:mm AM`, and record `sh->last_breach_survived_day` on breach survival so sleeping again later the same night finishes peacefully instead of looping.
  - Field sleep passes `(sea::fort_slot_t *)(0), 0` to `shelter_resolve_sleep` (eliminating Origin House slot bleed) and aligns security tiers (`<25 / <55 / <85`) with `/lib/sea/kit/shelter.mosl`.

### D1.5 — Permadeath, Meta-Progression & Non-Destructive Reload
- **Decision:**
  - Paper-Thin (`PP_MODE_PAPER_THIN`) seals/deletes `PP_RUN_SAVE_PATH` on **all** endings (death, abduction, and victory endings 3–6) so a finished permadeath run cannot be re-loaded to farm endings. Survival (`PP_MODE_SURVIVAL`) deletes the run save on Death and Abduction. Deletion failures set `st->permadeath_seal_failed` and surface an explicit UI warning.
  - Day-7 Paper-Thin unlock requires legitimate non-death, non-debug-tainted survival (`st->debug_tainted` persisted via `pp_taint`).
  - `story_read_run_doc` and `story_has_valid_save_fpfs` pre-validate all four required Layer 2 blobs (`kit_inv`, `kit_vitals`, `kit_dir`, `kit_radio`) before mutating or tearing down any live world state. Both Title Continue and Ending Reload share `_pp_reset_and_load_run`.
  - Origin doors `doors[0/1]` sync their `eff_open` state with `pw->front_door_open` / `pw->bed_door_open` on GUID-delta save so direct flag updates (e.g. Beat 6 / tests) never desync on reload.

### D1.6 — Engine Performance Infrastructure for V5 Scaling
- **Decision:** Landed foundational Layer 1 engine improvements needed before adding V5 terrain/mountains and dense forests:
  - Compact `comp_owner_h[SEA_COMP_KIND_COUNT]` reverse maps on `sea::world_t` so volume, surface, and interactable queries iterate compact pools instead of scanning ~2,000+ entities.
  - O(1) open-addressed hash table on `sea::chunk_delta_store_t` (`0.30 µs/lookup` across 500 deltas).
  - `SEA_ENT_SKINNED` flag skipping static entities in `skel_tick_world`.
  - Reusable grow-only scratch buffers in `nav_grid_t` (`hband`) and `renderer_t` (`sw_shadow_tris`), eliminating per-frame `malloc/free` churn.
  - `gfx::tex_set_free_hook` wired to `gfx3d::invalidate_tex_global` + O(1) `_cache_tex_slot` lookup in `pipeline.mosl`.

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

---

## Session 2 Decisions

### D2.1 — Opt-In Macro-Terrain & Corridor-Safe Mountain Geography
- **Decision:** Embed `sea::terrain_mountain_cfg_t` directly in `sea::terrain_t` with `enabled = 0` by default (zero behavior/perf impact on non-Paper Plains SEA projects) and persist via optional `"mountains"` JSON block in `world_io.mosl`.
- **Geography Layout:** Paper Plains combines 6 sculpted multi-peak flanking massifs (`Juniper South Ridge (-40, 740)`, `Pinecrest West (-760, -80)`, `NNW Sentinel (-440, -820)`, `East Basin Spine (940, 120)`, `NNE Sawtooth (480, -1180)`, `Deep Valley Divide (-1520, -1680)`) with a continuous 360° outer boundary mountain ring (`outer_inner_r = 4080m`, `240–380m` peaks) and gentle outer valley foothills (`basin_safe_r = 320m`).
- **Route & Landmark Preservation:** `terrain_mountain_height` executes before pads, rect pads, and splines so all 7 story landmarks, East Juniper, Highway North, Creek channel, and all 11 anomaly locations remain completely flat, accessible, and unobstructed; `biomes_road_mask` smoothly fades procedural highways to `0` across `4m -> 14m` mountain elevation so roads never cut canyons into peaks.

### D2.2 — Shared Elevation/Slope Coloration & Distant Terrain LOD Architecture
- **Decision:** Keep active streamed chunk radius locked at `radius = 2` (`5×5` 32m chunks = `±80m`). Render distant terrain out to `4.72 km` using a pre-allocated, zero-per-frame-allocation concentric square clipmap (`sea::terrain_lod_t` in `lib/sea/biomes.mosl`: 15 rings × 28 segments/side = `3,136` fixed triangles, rebuilt in-place only on chunk boundary crossing and aligned to `chunks_global_to_local` on origin rebase).
- **Seam & Fog Integration:** Inner rings at `56m` (`-1.45m`) and `76m` (`-0.32m`) form a 4m overlap collar beneath active outer chunks, eliminating sky slivers even on 60° cliffs while outer rings (`>= 110m`) match `terrain_height_at` within 2mm. Both chunks and distant LOD call the exact same `biomes_eval_terrain_color` (biome -> pine timberline -> scree -> blue-slate granite -> snow/chalk summits). `DistantTerrainLOD` uses `SEA_MAT_F_NO_FOG` (passed explicitly to `entity_set_pbr` so flags are preserved) with mood/weather-aware valley mist, 80–180m handoff veil, layered aerial perspective, and horizon-tinted Rayleigh sky airlight so backlit morning cliffs remain pastel/legible while Night/Eclipse silhouettes stay dark. Paper Plains raises `cam.far_z` to `5600.0f` (safe across inverse-Z CPU-SW and Gen9 depth).

### D2.3 — Opt-In Steep-Slope Resistance, BMX & Creature Navigation
- **Decision:** Add `bool strict_slope_limit` (`false` by default) to `sea::player_t`. When enabled (Paper Plains foot & BMX), Step 4 horizontal sub-steps project uphill movement & velocity onto the cliff tangent whenever terrain slope exceeds `max_slope_cos` (`0.72` on foot, `0.78` on BMX plus uphill grade resistance) across full jump height (`+1.85m`), while Step 6 denies jump footing (`on_ground = false`) and applies downhill slide. Entity floor colliders (`ground_ent_h != 0`) and indoor `suppress_terrain_snap` bypass slope blocking so stairs/porches/interiors stay identical.
- **Creatures & Props:** `_ppe_slope_walkable` blocks uphill cliff climbing in `_ppe_move_slide` with lateral tangent sliding and guards roaming spawns (`ny >= 0.74`). `_ppw_footprint_slope_ok` and chunk prop guards keep procedural buildings, streetlights, utility poles, and vehicles off mountain flanks, and keep trees off sheer rock faces (`ny < 0.70`).

### D2.4 — Backward-Compatible Legacy Save Ground Safety
- **Decision:** `world_clamp_outdoor_gpos` lifts loaded outdoor player, BMX, ground drops, and deployables above live `terrain_height_at` (and steps player/BMX downhill off unclimable slopes `ny < 0.72`) while leaving interior positions (`world_is_inside_house`) untouched.

---

## Session 3 Decisions

### D3.1 — Incremental Double-Buffered Distant Terrain LOD
- **Decision:** Upgraded `sea::terrain_lod_t` in `lib/sea/biomes.mosl` from synchronous 66–96 ms chunk-crossing rebuilds to a pre-allocated double-buffered incremental builder (`mesh_back` + back color/height/dist arrays, 1 ring or 2 quad bands per frame, deferred whenever `chunks_update` loaded a chunk on the same frame, O(1) atomic pointer swap on completion). Synchronous `terrain_lod_rebuild` runs only at startup, explicit test calls, or `>= 6`-chunk (`192 m`) teleports.
- **Outcome:** Eliminated synchronous chunk-crossing LOD frame stalls (`max_us` fell from `96.7 ms` pre-Session-3 to `24.2 ms` in dense 21-chunk forest traversal under QEMU TCG, `0` per-frame heap churn).

### D3.2 — Chunk-Batched 7-Layer Forest Architecture & Bounded LRU Record Cache
- **Decision:** Author all wilderness forests in `projects/paper_plains/forest.mosl` using independent RNG seeds (`PP_WORLD_SEED ^ 0x464F524553543033` / `0x554E444552425255`) so procedural buildings, loot, encounters, and world seeds remain untouched.
- **Batching & Budgets:** Merge every wooded chunk's multi-tier trunks, buttressed roots, drooping bough skirts (with downward-facing canopy undersides), snags, fallen logs, mossy boulders, shrubs, ferns, and ground tufts into 1 static chunk mesh (`<= 1400` tris, typical dense Pine Hills `~644` tris) + 1 tiny wind-sway shrub accent mesh (`<= 160` tris, typical `~24` tris) owned directly by `sea::chunk_slot_t` (`veg_mesh_h`/`veg_ent_h`/`sway_mesh_h`/`sway_ent_h`) for automatic leak-free unload cleanup. Spawn lightweight invisible `SEA_LAYER_WORLD` trunk/boulder AABBs (`<= 16`/chunk, 0 draw calls) so large trunks provide accurate movement collision, firearm cover, creature LOS obstruction, and `nav_grid_t` obstacles while overhanging foliage stays completely non-blocking.
- **Single Source of Truth:** A bounded 32-slot LRU chunk tree-record cache (`pp_forest_cache_t`, 0 steady-state allocs) feeds chunk mesh emission, physical canopy queries, and legacy save trunk clearance deterministically.

### D3.3 — Physical Canopy Sky Cover Replacing Blanket Pine Hills Exemption
- **Decision:** Removed `if (bid == PP_BIOME_PINES) return true;` in `world_is_under_sky_cover` and replaced it with `forest_eval_canopy_cover(pw, gpos) >= 0.55f`, evaluated directly from deterministic generated mature/old-growth/landmark crowns across the player chunk and neighbor crown margin (`11.5 m`).
- **Gameplay Consequence:** Dense overhanging conifer crowns genuinely break Triangle-Skimmer aerial surveillance/beams while open clearings inside Pine Hills remain exposed; building roofs, Highway Overpass, and `SEA_VOL_SKY_COVER` volumes remain intact; coverage is identical across chunk unload/reload, origin rebasing, and save/reload.
- **Audio Distinction:** Split `app_update_biome_ambience` and night indoor dread cues (`sfx_upstairs_creak`/`sfx_window_tap`/`sfx_knock_door_slow`) to check `world_is_inside_house` rather than `world_is_under_sky_cover`, preventing outdoor trees from triggering house creaks while keeping `sfx_pine_wind_loop` at full woodland gain outdoors with occasional natural wind lulls and sparse distant 3D timber/branch creaks.

### D3.4 — Pastel PSX Forest Palette & Readable Night Canopy Floor
- **Decision:** Tuned procedural bark (`rgb(138..176, 102..136, 78..102)`), spruce/pine foliage (`rgb(66..128, 116..178, 90..138)` with `0.80×` underside ceilings), and ferns (`rgb(102..168, 158..170, 106..114)`) specifically for Paper Plains' 24-color PSX Bayer palettes so backlit trunks and overhead boughs preserve warm redwood and deep spruce tones instead of crushing to solid navy. Enforced readable canopy ambient floors (`0.36` day, `0.26` night with `sun_strength >= 0.28` moonlit fill) and subtle depression mist (`fog_end >= 48 m`) so nighttime forests remain eerie yet navigable.

---

## Session 4 Decisions

### D4.1 — Opt-In Organic Hydrological Basins & Road-Free Hydrology Layout
- **Decision:** Added fixed-capacity `terrain_basin_t` (`SEA_TERRAIN_MAX_BASINS = 16`, `0` heap allocs, `basin_count == 0` by default) to `sea::terrain_t` with multi-lobe angular cove + 2D contour noise warping (`terrain_basin_eval`), gentle walkable wading shelves (`0 -> 0.82 m`), deep sculpted basins (`max_depth`), and sealed natural earthen shoreline collars (`>= surface_y + 0.66 m`) evaluated before splines so tributary brooks carve cleanly across rims.
- **Placement:** Positioned **Glasspine Lake** `(-280, 294)`, **Alder Pond** `(-108, -286)`, and **Cedar Hollow Pond** `(98, 286)` inside macro-highway-free cells (`spacing = 192 m`) clear of all 7 landmarks, East Juniper, anomalies, and the `OVH_CHUNK_PERF` route; extended **Juniper Creek** upstream to `(-296, 52)` and added **Pinecrest Brook** (`SEA_TERRAIN_MODE_FLATTEN` at `-0.95 m`) feeding Glasspine Lake's western cove. Added smaller-area tie-breaking in `water_sample_at` so narrow tributaries entering lake AABBs retain distinct flow and body identity.

### D4.2 — Luminous Pastel-PSX Water Shading, Seam-Free Alpha Rasterization & Distant Lake LOD
- **Decision:** Fixed the Session 3 dark-navy water crush by lifting `t_water_creek`'s pixel luminance in `manifest.mosl` into a luminous neutral-aqua ripple modulation map, storing quantized triangle depths (`tri_depth_q[128]`) inside `water_tracked_t`, and driving `e->emission` + per-triangle Fresnel sky reflections, sun/moon shimmer, animated shoreline foam, feathered shallow shore alpha (`28..op_lo`, invariant `<= 132` for wave pinning), and storm/rain tinting in `water_update_surface_fx`.
- **Rasterizer Fix:** Added a strict half-open top-left pixel-center fill rule (`[xa, xb)`, `[y0, y2)`) for `SEA_BLEND_ALPHA` / `SEA_BLEND_ADDITIVE` triangles in `lib/sea/raster.mosl` (leaving opaque/cutout triangles unchanged), eliminating 1-pixel double-blended diagonal wireframe seams across translucent water meshes.
- **Distant Lakes:** Kept `terrain_lod_t.mesh` vertices at exact `terrain_height_at` (`0.000 mm` error, preserving Session 2's strict 2 mm terrain LOD invariant) and added a dedicated lightweight `DistantLakeLOD` (`lake_mesh` + `lake_ent_h`, 20-segment organic cove fans per basin = 60 tris total, built once, zero per-frame allocs, auto-hidden inside active chunk streaming radius so live shallow beds stay transparent with 0 z-fighting).

### D4.3 — Incremental Water Wave/FX Budgets & Zombie Tracked-Slot Cleanup
- **Decision:** Converted both `water_update_time` wave meshing (`<= 3` chunks per `33 ms` slice) and `water_update_surface_fx` (`<= 3` chunks per `45 ms` slice when sky is steady; immediate full refresh on sky/mood changes) to round-robin cursors (`wave_cursor`, `fx_cursor`), eliminating 12+ ms multi-chunk bursts around 12–14 chunk lakes.
- **Engine Bug Fix:** Fixed a pre-existing SEA bug where `water_update_time` checked `entity_get(w, tr->ent_h) == NULL` even though `entity_get` returns the non-null nil sentinel for despawned handles; gating on `entity_valid(w, tr->ent_h)` (plus pruning on `water_spawn_chunk`) guarantees departed water chunks untrack cleanly across unlimited exploration and rebasing.

### D4.4 — First-Person Aquatic Movement, Breath/O2, Wetness & World Integrity
- **Decision:** Extended `sea::player_t` with column-depth swim hysteresis (`col_dep > 1.00 m && wdep > 0.50 m` prevents resurfacing gravity bounce while sloping banks exit smoothly into wading -> dry ground), bridge/pier dry safety (`on_ground && ground_ent_h != 0 && feet_pos.y >= surface_y - 0.14 m`), non-collapsing underwater crouch diving, progressive shallow-to-waist wading drag + sprint lockout above `0.72 m`, smooth shoreline exit assist, and `swim_stamina_factor` exhaustion penalties.
- **Survival & Safety:** Added `PP_DMG_SRC_DROWN`, underwater `oxygen` (drowning strictly at `O2 == 0`, `+28/s` surface recovery), `wetness` (`WET`/`SOAKED`), feathered 3-band underwater HUD vignette + underwater sky-horizon color matching, BMX deep-water auto-dismount with dry-shoreline recovery, ground creature deep-water avoidance (`> 0.85 m`), and deterministic shoreline relocation in `world_clamp_outdoor_gpos` (`avoid_water = true`) for legacy saves submerged by newly added lakes/ponds while keeping valid dry/indoor saves untouched.

### D4.5 — Authoritative Session 5 Fishing Foundation (No Fishing Mechanics Yet)
- **Decision:** Implemented shared, rebase-safe water query primitives in `lib/sea/water.mosl` (`water_info_t`, `water_query_info`, `water_shore_proximity`, `water_raycast_surface`) and Paper Plains wrappers (`world_query_water`, `world_raycast_water`, `world_water_shore_near`) returning exact surface elevation, water depth, bottom elevation, body ID/kind/name, flow vector/speed, binary-refined shoreline distance/direction, unobstructed raycast water-surface intersection, and freshwater classification from the exact same water data used by rendering and physics.

# Paper Plains V5 — Known Issues & Defect Tracker

## Session 1 Resolved Defects
All 18 Critical & High defects identified during the Session 1 audit have been fixed and verified in headless QEMU tests:
- [x] Pause Save & Quit error handling & bleeding lock (`paper_plains.mosl`, `game_module.mosl`)
- [x] Sleep `"Progress saved!"` confirmation integrity (`shelter.mosl`, `paper_plains.mosl`)
- [x] Sleep time/resource accounting (+24h pre-dawn skip, 16h clamp, bleeding/starvation/dehydration, buff expiration, battery drain, flare extinguish, Director weather/noise, breach wake clamp & same-night anti-loop, field-sleep slot isolation)
- [x] Permadeath progression correctness (Day-7 death/taint unlock guard, Paper-Thin victory + death sealing, Survival abduction + death sealing, deletion failure warning, non-destructive `_pp_reset_and_load_run`)
- [x] Dynamic ground loot persistence (`survival_drop_slot` physical world drop, full `item_inst_t` ammo/grade/jam/power metadata, backward-compatible `pp_gdrops` blob + `pp_drop_seq`, zero tombstone bloat, displaced worn gear preservation)
- [x] Pickup/Destructible/Door pool exhaustion (`PP_MAX_PICKUPS` 96->256 with eviction & chunk hibernation, `.seabld` pass-5 chunk tracking, `broken_ent_h` cleanup, door dedup)
- [x] `audio3d_play_entity_named` 5× signature crash hazard in `entities.mosl`
- [x] Duplicate `[T]` Radio toggle in `paper_plains.mosl`
- [x] Field Sleeping Bag breach ending on frame 1 (`is_breach_wave` tracking)
- [x] `save_io.mosl` short-read/malformed-blob/root-delete & `world_io.mosl` short-read fixes
- [x] `[B]` pry-lock guard, Origin front-door barricade refund, Kitchen barricade rotated AABB & mesh/shutter swap
- [x] Moving 3D audio loop tracking (`wind_sfx_h`, `heartbeat_sfx_h`, `radio_static_h`), `music.mosl` immediate stop + `mixer.mosl` dead fading voice cleanup, Payphone idempotency, Red Seam camera rebase, interact LOS checks
- [x] Config/fallback parity across `items.json`, `vitals.json`, `director.json`, `bestiary.json`, `radio.json`, `shelter.json`, `world.seaworld`, `cutscenes.json`, `game.seaproj`, `main.mosl`, `manifest.mosl`, `debug_ui.mosl`
- [x] Engine/game perf & memory hot spots (compact component queries, O(1) delta hash index, `SEA_ENT_SKINNED`, zero-churn `nav_build_from_world_rows` & `_sw_pass_shadow`, `tex_free` invalidation hook, `pp4` pass-3 bitset & cached model check)
- [x] Existing test defects (`test_paper_plains_v2.mosl` `v2_p3` failure, `test_paper_plains_overhaul.mosl` `_summary()` guard & bool arg, `survival_shutdown` cleanup in `anomalies` & `endings` tests)

## Session 2 Resolved Items (Caught During Visual & Perf Verification)
- [x] `entity_set_pbr` default `mat_flags = 0` overwriting `SEA_MAT_F_NO_FOG` on `DistantTerrainLOD` (caught via QEMU screenshot inspection; fixed by passing `SEA_MAT_F_NO_FOG` explicitly)
- [x] Procedural Suburbia streetlights/utility poles & steep-slope trees spawning on mountain walls (fixed via slope/elevation guards in `_ppw_on_spawn_chunk`)
- [x] 1-pixel sky sliver at `80m` steep-cliff chunk corners (fixed via 4m overlap collar at `R[0]=56m, R[1]=76m`)
- [x] Backlit morning cliff dark crush & `80m` chunk-to-LOD fog jump (fixed via horizon-tinted Rayleigh sky airlight + `80–180m` handoff veil)

## Session 3 Resolved Items (Caught During Perf Audit & Visual Inspection)
- [x] Synchronous 66–96 ms `terrain_lod_rebuild` chunk-crossing spikes in `world_update` (measured at `96.7 ms` max pre-Session-3; resolved via double-buffered incremental 1-ring/2-band LOD deferred off chunk-load frames, cutting dense-forest peak `world_update` to `24.2 ms` TCG)
- [x] Blanket `PP_BIOME_PINES` sky-cover exemption in `world_is_under_sky_cover` (removed; replaced with real deterministic crown coverage `forest_eval_canopy_cover >= 0.55f`)
- [x] Outdoor forest canopy triggering indoor house night dread SFX (`sfx_upstairs_creak`/`sfx_window_tap`) and hushing outdoor wind (fixed by switching those checks to `world_is_inside_house`)
- [x] Backlit forest trunk/foliage dark-navy crush and overly dark night interior under 24-color PSX Bayer palettes (caught on initial QEMU screenshots; fixed by lifting pastel bark/spruce/fern base colors, raising night ambient/moonlight readability floor, and tuning clearing noise threshold `0.64–0.74` so clearings open cleanly to the sky)
- [x] Forest chunk-generation overhead (`OVH_CHUNK_PERF` initially `avg_us=8293, max_us=17367`; closeout profiling & optimization cut `forest_spawn_avg` 6.25× from `7,379 µs -> 1,180 µs`, bringing `OVH_CHUNK_PERF` to `avg_us=4832, max_us=12748` and `V5_S3_PERF` dense-forest `world_update` to `avg_us=4169, max_us=15366, sp16=0`)
- [x] Unconditional `_check(true, ...)` wind sway check in `test_paper_plains_v5_s3.mosl` (replaced with real assertions verifying foliage oscillation over time, bounded grounded displacement, invariant trunk mesh/collider positions, and safe asset-pool & entity unloading)

## Session 4 Resolved Items (Caught During Testing, Profiling & Visual Inspection)
- [x] Dark slate-navy daytime water crush (`06_creek_woodland.png` in S3): resolved by lifting `t_water_creek` pixel luminance in `manifest.mosl`, driving `e->emission` + view-angle Fresnel sky reflections in `water_update_surface_fx`, brightening shallow pebbled beds in `biomes.mosl`, and feathering ultra-shallow shoreline alpha (`28..op_lo`)
- [x] 1-pixel double-blended diagonal wireframe seams on translucent water meshes (caught on pass-2 QEMU screenshots): fixed in `lib/sea/raster.mosl` via strict half-open top-left pixel-center fill rule (`[xa, xb)`, `[y0, y2)`) for `SEA_BLEND_ALPHA` / `SEA_BLEND_ADDITIVE` triangles
- [x] Use-after-free of `wm->tri_count` after `assets_push_mesh` in `water_spawn_chunk` (`lib/sea/water.mosl`): caught by `test_paper_plains_v5_s4.mosl` S4.7; fixed by capturing `wm_tris` prior to adoption
- [x] Pre-existing SEA water-tracking slot leak (`entity_get(w, stale_handle)` returns non-null nil sentinel instead of `NULL`, preventing unloaded water chunks from ever untracking): caught by `test_paper_plains_v5_s4.mosl` S4.8; fixed by checking `entity_valid(w, tr->ent_h)` in `water_update_time`, `water_update_surface_fx`, and `water_spawn_chunk`
- [x] Broad `water_zone` activation on flat dry suburban/plains quads (`cell_h < +0.10 m`) & `lo < -0.03 m` building exclusion in `_ppw_footprint_slope_ok`: fixed via `terrain_near_creek_spline` + altitude gating in `biomes_eval_terrain_color` and water/basin/creek-scoped exclusion in `_ppw_footprint_slope_ok`
- [x] Multi-chunk water wave/FX frame bursts around 12–14 chunk lakes (`max_us` dropped from `111.9 ms` -> `16.9–24.4 ms` TCG): fixed via round-robin `wave_cursor` (`<= 3` chunks / 33 ms) and `fx_cursor` (`<= 3` chunks / 45 ms)
- [x] Distant LOD terrain vertex height deviation (`v5_s2` 2 mm terrain agreement) & underwater sky horizon seam: replaced terrain-vertex Y-clamping with dedicated 60-tri organic `DistantLakeLOD` (`lake_mesh` / `lake_ent_h`, auto-hidden inside active streaming range) and matched underwater sky zenith/horizon colors to underwater fog in `paper_plains.mosl`
- [x] Flat `m_wheat_card` reed billboards & boxy single-strip underwater HUD vignette (caught on pass-1 QEMU screenshots): removed flat wheat-card lakeside billboards in favor of batched 3D low-poly reeds/driftwood/cobbles and upgraded underwater HUD vignette to 3 feathered concentric bands

---

## Remaining Notes & Minor Caveats
1. **`.gitignore` ignores `*.md`:** The repository `.gitignore` line 8 (`*.md`) ignores `docs/paper-plains-v5/*.md` by default. Use `git add -f docs/paper-plains-v5/` when committing new markdown files.
2. **Pre-existing untracked asset packs in repo root:** The repo root contains pre-existing untracked `paper_plains_*_pack/` and `.zip` folders from earlier asset pipeline runs; Sessions 1–2 did not modify or remove them.
3. **Bare-metal GPU/Audio hardware validation:** Sessions 1–4 verified headless QEMU (TCG software + `sim3d` validation), host tests, and real QEMU rendered screenshots (4 in S2, 6 in S3, 8 in S4); bare-metal Intel HD 520 visual & HDA hardware audio passes remain scheduled for Session 8.
4. **Creek/lake water visual contrast (`06_creek_woodland.png`):** **RESOLVED in Session 4** (`01_lake_mountains.png`, `02_shallow_creek_bed.png`, `03_forested_shoreline.png`, `04a_lake_pier.png`, `04b_creek_footbridge.png`, `05_lake_dusk_night.png`, `06_underwater_fp.png`, `07_water_adverse_weather.png` all verified clean & seam-free in QEMU).
5. **`OVH_CHUNK_PERF` 1-step uncached GLB disk read (`avg_us=9051, max_us=167079` vs S3 `4832 / 12748`):** Pure `chunks_update` across the exact 64 steps is **10% faster than Session 3** (`avg_us=4590, max_us=9570` via `s3_chunk_prof.mosl`), and dense-forest `world_update` (`V5_S3_PERF`) remains `avg_us=4703, max_us=15824, sp16=0`. The single `167 ms` spike inside `test_paper_plains_overhaul.mosl` occurs inside `juniper_update()` when 1 procedural `.glb` facade is read via QEMU ATA PIO disk because expanded Juniper Creek now excludes 1 creek-bank lot during `PP-OVH.2` pre-warming (live gameplay via `world_update()` already defers uncached GLB reads on chunk-load frames via `pw->last_loaded_chunks > 0`).

---

## Scheduled Roadmap Scope (Not Yet Started — By Design)
- **Session 5:** Playable first-person fishing, cooking & renewable survival resources
- **Session 6:** Deepened alien intelligence, perception, encounter pacing & persistent regional activity
- **Session 7:** Expanded physical base building, safehouses, storage, injuries, clothing, weather & long-term progression
- **Session 8:** Final animation/UI polish, optimization, visual QEMU showcase & full regression sign-off

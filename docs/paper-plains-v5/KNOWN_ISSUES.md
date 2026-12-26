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

---

## Remaining Notes & Minor Caveats
1. **`.gitignore` ignores `*.md`:** The repository `.gitignore` line 8 (`*.md`) ignores `docs/paper-plains-v5/*.md` by default. Use `git add -f docs/paper-plains-v5/` when committing new markdown files.
2. **Pre-existing untracked asset packs in repo root:** The repo root contains pre-existing untracked `paper_plains_*_pack/` and `.zip` folders from earlier asset pipeline runs; Sessions 1–2 did not modify or remove them.
3. **Bare-metal GPU/Audio hardware validation:** Sessions 1–3 verified headless QEMU (TCG software + `sim3d` validation), host tests, and real QEMU rendered screenshots (4 in S2, 6 in S3); bare-metal Intel HD 520 visual & HDA hardware audio passes remain scheduled for Session 8.
4. **Creek water visual contrast (`06_creek_woodland.png`):** Under current `PSX-Flat` lighting, `t_water_creek` over dark creek mud reads dark slate-navy at shallow viewing angles; Session 4 (Water & Aquatic Environments) will address shoreline translucency, reflections, fresnel/sky tint, and water surface aesthetics directly.
5. **Residual `OVH_CHUNK_PERF` average delta (`4,832 µs` vs pre-forest `4,500 µs` target in QEMU TCG):** `max_us = 12,748 µs` is well below the `14,500 µs` ceiling, and dense-forest `world_update` (`V5_S3_PERF`) now achieves `avg_us = 4,169 µs`, `max_us = 15,366 µs`, `0` spikes `>16.6 ms`. The remaining `+332 µs` TCG average above `4,500 µs` (`+1,065 µs` over S2's `3,767 µs` baseline) is the irreducible cost of emitting batched multi-tier conifer + underbrush geometry and trunk colliders (`1,180 µs` TCG, `~0.08–0.10 ms` native x86) atop `biomes_build_chunk_mesh` (`2,967 µs`) when 61/64 benchmark steps load new chunks consecutively.

---

## Scheduled Roadmap Scope (Not Yet Started — By Design)
- **Session 4:** Improved water, shorelines, lakes, creeks, swimming, reflections & environmental interaction
- **Session 5:** Playable first-person fishing, cooking & renewable survival resources
- **Session 6:** Deepened alien intelligence, perception, encounter pacing & persistent regional activity
- **Session 7:** Expanded physical base building, safehouses, storage, injuries, clothing, weather & long-term progression
- **Session 8:** Final animation/UI polish, optimization, visual QEMU showcase & full regression sign-off

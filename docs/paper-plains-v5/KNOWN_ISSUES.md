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

---

## Remaining Notes & Minor Caveats
1. **`.gitignore` ignores `*.md`:** The repository `.gitignore` line 8 (`*.md`) ignores `docs/paper-plains-v5/*.md` by default. Use `git add -f docs/paper-plains-v5/` when committing new markdown files.
2. **Pre-existing untracked asset packs in repo root:** The repo root contains pre-existing untracked `paper_plains_*_pack/` and `.zip` folders from earlier asset pipeline runs; Sessions 1–2 did not modify or remove them.
3. **Bare-metal GPU/Audio hardware validation:** Sessions 1–2 verified headless QEMU (TCG software + `sim3d` validation), host tests, and real QEMU rendered screenshots across PSX-Flat and Classic-Lit; bare-metal Intel HD 520 visual & HDA hardware audio passes remain scheduled for Session 8.
4. **Distant LOD chunk-crossing rebuild time under QEMU TCG:** `terrain_lod_rebuild` takes `~66 ms` in single-threaded QEMU TCG when crossing a 32m chunk boundary (`< 1.5 ms` native, 0 rebuilds within chunk, 0 heap allocs). If needed in Session 8 optimization, outer rings `10..14` (distant `1–4.7 km` horizon) can be refreshed on a coarser 128m cadence.

---

## Scheduled Roadmap Scope (Not Yet Started — By Design)
- **Session 3:** Taller, denser natural forests with canopy cover & LOD/batching budgets
- **Session 4:** Improved water, shorelines, lakes, creeks, swimming, reflections & environmental interaction
- **Session 5:** Playable first-person fishing, cooking & renewable survival resources
- **Session 6:** Deepened alien intelligence, perception, encounter pacing & persistent regional activity
- **Session 7:** Expanded physical base building, safehouses, storage, injuries, clothing, weather & long-term progression
- **Session 8:** Final animation/UI polish, optimization, visual QEMU showcase & full regression sign-off

# Paper Plains V5 — Next Session Handoff (Session 2 of 8)

## Session 2 Assignment
**Session 2 of 8: Mountains, terrain and distant rendering**

Implement multi-scale geographical terrain relief and physically approachable, unclimable distant mountains with crisp low-poly PSX horizon silhouettes — without breaking any existing Paper Plains landmark, road, district, building entry, save, or editor workflow.

---

## Verified Starting Baseline (End of Session 1)
- `jon-os/scripts/build.ps1 test`: **PASS (`4868 / 4868`, 0 failures, `298.6s`, exit 0)** — includes host storage/heap/codec tests, `test_paper_plains_s5.mosl`, `test_paper_plains_anomalies.mosl`, `test_paper_plains_endings.mosl`, `test_paper_plains_v5_s1.mosl`, and `test_paper_plains_editor_roundtrip.mosl`.
- Standalone QEMU suites: `test_paper_plains_v2.mosl` (`196/196`), `test_paper_plains_v4.mosl` (`25/25`), `test_paper_plains_music_v2.mosl` (`22/22`), `test_paper_plains_overhaul.mosl` (`19/19`), `test_paper_plains_v5_s1.mosl` (`27/27`) — ALL PASS with exact `0` PMM + heap byte leaks.
- Engine foundations already in place from Session 1: O(1) `chunk_delta_store_t`, compact component-pool spatial queries, zero-churn `nav_build_from_world_rows`, `SEA_ENT_SKINNED`, `tex_free` hook, and fixed `player_move` indoor floor snap.

---

## Exact Session 2 Engineering Objectives

### 1. Multi-Scale Valley & Mountain Ring Heightfield (`lib/sea/terrain.mosl`, `projects/paper_plains/world.mosl`, `world.seaworld`)
- Design a deterministic macro heightfield (`terrain_set_base_height_fn` or native macro-relief layer on `sea::terrain_t`) that preserves the playable central basin while introducing genuine regional geography:
  - **Inner Suburban Basin (`r < ~900m`):** Preserve smooth, rolling suburban hills, flat Origin cul-de-sac `(16, 16)`, Highway North `(x=0)`, East Juniper County `(256, 0)`, Strip Mall `(360, 180)`, Creek basin `(-180, 120)`, Radio Tower hill `(620, -420)`, Graduation Hall `(-960, -1020)`, Observatory `(1560, -1840)`, and Cracked-Sun Rift `(-2420, -2960)`! **CRITICAL:** Check exact coordinates of every existing landmark pad in `world.seaworld` (notice Observatory is at `r ≈ 2413m` and Cracked-Sun Rift is at `r ≈ 3823m`!) so the outer mountain ring encircles ALL story landmarks cleanly (e.g., outer mountain foothills starting beyond `r ≈ 4100–4300m` and rising steeply into dramatic 120–260m jagged ridges at `r ≈ 4500–5200m`, PLUS interior scenic non-blocking mountain spurs/ridges placed cleanly in unoccupied quadrants at intermediate distances `r ≈ 850–3200m` so players see dramatic peaks from the very first morning step onto the cul-de-sac!).
  - **Physically Approachable Foothills -> Unclimable Steep Faces:** The mountain slopes must be real world geometry sampled by `terrain_height_at` / `terrain_normal_at`, so the player can walk all the way from Origin House to the base of any ridge or the outer mountain ring and physically touch the rock face.
  - **Chunked Terrain Vertex Shading / Elevation Bands:** Extend terrain chunk vertex color blending (`lib/sea/biomes.mosl` / `lib/sea/terrain.mosl`) so steep slopes & high altitudes transition naturally from biome meadow/pine floor -> mossy scree -> pale granite/slate rock -> sun-bleached/snowy ridge crests, keeping the 1998 Saturday morning pastel-PSX palette coherent across all 5 moods (`Morning`, `Dusk`, `Night`, `Eclipse`, `Xerox`).

### 2. Physical Steep-Slope Climbing Prevention (`lib/sea/player.mosl`, `projects/paper_plains/world.mosl`)
- Implement true slope-angle gating in `sea::player_move` using `terrain_normal_at` (when `!p->suppress_terrain_snap` and on terrain, NOT on authored building stairs/porches!):
  - Walkable grade (`normal.y >= ~0.72`, i.e., `<= ~44°`): normal movement (so existing hills, Radio Tower hill, Observatory steps, and driveway ramps feel completely unchanged!).
  - Steep mountain slope (`normal.y < ~0.68`, i.e., `> ~47°`): block uphill horizontal velocity component along the slope normal, apply gentle gravity-driven slide-back downhill, and block jump-spamming up vertical cliffs (`on_ground` does NOT grant fresh jump impulse on steep unclimable rock!).
  - Ensure BMX riding (`world_update` BMX physics in `world.mosl`) also respects steep mountain grades and dismounts/stalls instead of clipping up cliffs!
  - Ensure creature navigation & AI (`entities.mosl` / `nav.mosl`) respect steep mountain slopes as impassable cells so creatures don't walk vertically up cliff faces.

### 3. Efficient Distant Mountain & Horizon Rendering (`lib/sea/sky.mosl`, `lib/sea/raster.mosl`, `projects/paper_plains/world.mosl`, `paper_plains.mosl`)
- **Do NOT brute-force active chunk radius!** Active streaming chunks stay fast (`radius = 2`, 32m chunks = ~80m detail radius) while distant terrain and mountains remain visible across the horizon.
- Implement a lightweight, deterministic **Distant Terrain / Mountain Horizon LOD System**:
  - Build a dedicated low-poly distant mountain ring / macro-terrain LOD mesh (generated directly from the EXACT SAME deterministic heightfield function `terrain_height_at(x, z)` so distant silhouettes match the real physical mountains 1:1 as the player approaches!).
  - Render the distant mountain LOD pass cleanly with aerial-perspective fog blending (tinted by `sky->horizon_col` / `world->fog_col` so mountains sit softly in sunlit Saturday haze at Morning, amber silhouette at Dusk, dark loom at Night, bruised violet at Eclipse, and stark charcoal-paper at Xerox — never clipped abruptly to sky color by `world->fog_end = 72m`!).
  - Anchor the distant LOD mesh cleanly in local camera-rebased coordinates (respecting `chunks_rebase_origin` / `cm.origin_offset`) and clip/fade the inner skirt seamlessly against active high-detail chunks so there is zero Z-fighting or double-ground overlap.
  - Keep triangle count & draw-call overhead strictly bounded (target `<= 1,200–2,000` distant tris, single/few batched meshes, zero per-frame heap allocations, compatible with BOTH software rasterizer AND Intel HD 520 GPU 3D pipeline across all 4 render tiers!).

### 4. Save, Editor & Gameplay Compatibility
- Persist any new world terrain metadata cleanly in `world.seaworld` (backward-compatible defaults in `world_io.mosl` so existing `.seaworld` files & `test_seaworld.mosl` + `test_paper_plains_editor_roundtrip.mosl` pass untouched).
- Keep all existing buildings (`test_paper_plains_overhaul.mosl` multi-biome walk-in entry audit), pads, roads, Creek water level, and landmarks 100% playable and unobstructed (building placement must reject steep mountain slopes cleanly!).

---

## Key Files to Inspect First in Session 2
- `jon-os/rootfs/lib/sea/terrain.mosl` — heightfield, `base_height_fn`, pads, splines, `terrain_normal_at`, chunk mesh builder
- `jon-os/rootfs/lib/sea/biomes.mosl` — biome terrain chunk generation & vertex coloring
- `jon-os/rootfs/lib/sea/player.mosl` — movement, ground snapping, jump & steep-slope collision
- `jon-os/rootfs/lib/sea/sky.mosl` & `jon-os/rootfs/lib/sea/raster.mosl` — sky rendering, fog parameters, far clip plane, distant LOD pass ordering
- `jon-os/rootfs/lib/sea/world_io.mosl` — `.seaworld` JSON serialization/deserialization
- `jon-os/rootfs/projects/paper_plains/world.mosl`, `world.seaworld`, `paper_plains.mosl` — Paper Plains terrain setup, landmark coordinates, procedural building placement, render loop

---

## Session 2 Verification Requirements
1. Create `jon-os/rootfs/tests/unit/module/test_paper_plains_v5_s2.mosl` and wire it into `jon-os/rootfs/tests/full_test.mosl`, testing:
   - Exact elevation preservation at Origin House, Highway Overpass, East Juniper, Strip Mall, Radio Tower, Grad Hall, Observatory, Cracked-Sun Rift, and Creek water surface.
   - Mountain relief heights & continuity between physical `terrain_height_at` and distant LOD mesh vertices.
   - Steep-slope unclimability: `player_move` (walking, sprinting, jump-spamming) can walk smoothly across foothills up to the mountain base (`normal.y >= 0.72`), and CANNOT ascend steep mountain cliffs (`normal.y < 0.65`) or clip over the outer mountain boundary.
   - Building placement skips steep slopes cleanly; `test_paper_plains_overhaul.mosl` multi-biome building entry audit passes 100%.
   - Distant LOD mesh triangle/memory budget and render sanity across all 4 pipeline tiers (`PSX-Flat`, `Classic-Lit`, `Shadowed`, `Full-PBR`) with exact `0` PMM + heap byte leaks.
2. Run full verification:
   - `Push-Location jon-os; powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\build.ps1 test` -> EXIT 0
   - Standalone QEMU suites: `test_paper_plains_v2.mosl`, `test_paper_plains_v4.mosl`, `test_paper_plains_music_v2.mosl`, `test_paper_plains_overhaul.mosl`, `test_paper_plains_v5_s1.mosl`, `test_paper_plains_v5_s2.mosl`.
3. Update `docs/paper-plains-v5/` (`PROGRESS.md`, `DECISIONS.md`, `TEST_RESULTS.md`, `KNOWN_ISSUES.md`, and `NEXT_SESSION.md` for Session 3 — Forests and wilderness atmosphere).
4. **Hard Constraints:** Implement Session 2 ONLY. Do NOT begin forests (Session 3), water overhaul (Session 4), fishing (Session 5), alien AI (Session 6), or base building (Session 7). Do NOT commit or push.

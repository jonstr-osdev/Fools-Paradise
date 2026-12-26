# Paper Plains V5 — Session 4 Handoff Instructions

## Session 4 Mission
**Water and Aquatic Environments (Session 4 of 8)**

Transform Paper Plains' creeks, ponds, alpine lakes, and flooded lowlands into genuinely atmospheric, visually inviting, physically responsive aquatic environments — with realistic shoreline transitions, depth-based coloration, lightweight sky/horizon reflections, animated ripples/flow, smooth wading/swimming/buoyancy/stamina & breath mechanics, water collection/wetness/environmental interaction, and zero regressions to Session 1–3 mountains, forests, saves, or streaming performance.

---

## Mandatory Pre-Read
1. `docs/paper-plains-v5/DESIGN_PRINCIPLES.md`
2. `docs/paper-plains-v5/DECISIONS.md` (especially `D1.6`, `D2.1`, `D2.2`, `D3.1`, `D3.2`)
3. `docs/paper-plains-v5/TEST_RESULTS.md` & `docs/paper-plains-v5/KNOWN_ISSUES.md` (note item #4 on creek water contrast under PSX-Flat!)
4. Inspect existing water, terrain carving, player swimming, and survival hooks before editing:
   - `jon-os/rootfs/lib/sea/water.mosl` (`water_sys_t`, `water_vol_t`, `water_sample_at`, `water_spawn_chunk`, `water_update_time`, `water_bind_physics`)
   - `jon-os/rootfs/lib/sea/player.mosl` (existing `water_depth`, buoyancy, wading/swimming physics, speed drag)
   - `jon-os/rootfs/lib/sea/biomes.mosl` (`biomes_set_water_tint`, `biomes_eval_terrain_color`, distant LOD water/basin rendering)
   - `jon-os/rootfs/lib/sea/world_io.mosl` (water volumes & table serialization for SEA Editor round-trip)
   - `jon-os/rootfs/projects/paper_plains/world.seaworld`, `world.mosl` (`PP_CREEK_WATER_Y`, `Creek_Channel`, `PP_BIOME_CREEK`, piers, footbridges), `forest.mosl` (water exclusion predicate `forest_point_allowed`), `survival.mosl`, `paper_plains.mosl` (footsteps/splashes, BMX water dismount, sky/fog/underwater tint)

---

## Exact Session 4 Objectives

### 1. Expanded & Coherent Hydrological Geography (Lakes, Ponds & Flowing Creeks)
- Extend the carved `Creek_Channel` and add deterministic/authored natural **wilderness lakes / valley ponds** (e.g., an accessible scenic Pine Valley Lake / Creek Basin tarn nestled near the foothills & woods, ready for Session 5 fishing without starting fishing yet!) integrated cleanly into `world.seaworld` + fallback parity in `world.mosl`.
- Keep all Session 1–3 guarantees intact: zero flooding of Origin House, East Juniper, Highway North, all 7 story landmarks, procedural buildings (check `_ppw_plan_chunk_building` water guard!), anomalies, or dry forest trails; update `forest_point_allowed` if new lakes/ponds sit outside `Creek_Channel` so trees never spawn submerged underwater!
- Improve shoreline terrain transitions: natural wet sand/pebble/muddy bank tinting (`biomes_eval_terrain_color`), smooth gentle shoreline banks where players can wade in/out comfortably (no sheer vertical bathtub walls), and crisp alignment with existing piers (`creek_pier_module`) and arched footbridges (`creek_footbridge`).

### 2. Visually Upgraded Pastel-PSX Water Surface & Lightweight Reflections
- Fix the dark slate-navy water appearance observed in Session 3 (`06_creek_woodland.png`):
  - Implement **depth-based water coloration & translucency** (clear pale-teal/emerald shallows showing pebbled creek/lake bed -> richer pastel cerulean/slate-teal deep basins) that harmonizes across all **5 visual moods** (`Morning`, `Dusk`, `Night`, `Eclipse`, `Xerox`) and all **4 render tiers** (`PSX-Flat`, `Classic-Lit`, `Shadowed`, `Full-PBR`).
  - Add lightweight **sky/horizon reflection & sun-glint shimmer** (analytic sky-color Fresnel blend + gentle animated ripple facets / scrolling flow UV along creeks, zero expensive planar reflection render passes!).
  - Add subtle **shoreline foam / ripple band** along shallow water edges (`depth < 0.25 m`) and ensure distant lakes/ponds read cleanly in `terrain_lod_t` without z-fighting or seam popping.

### 3. Physical Swimming, Wading, Buoyancy, Underwater & Environmental Interaction
- Polish first-person aquatic movement in `lib/sea/player.mosl` (keep opt-in/backward-compatible for non-Paper Plains SEA projects):
  - Smooth progressive drag from shallow wading (`0.15–0.65 m`) -> waist-deep wading (`0.65–1.15 m`) -> full swimming (`>= 1.15 m`) with responsive surface treading, diving/surfacing (`Space` / `Ctrl` or pitch), and smooth exit onto dry banks without snagging.
  - Add **swimming stamina consumption & underwater breath/oxygen meter** (clean HUD indicator only when submerged/swimming, safe drowning damage only if oxygen reaches zero, rapid recovery upon surfacing).
  - Add crisp **underwater audiovisual transition** when camera dips below `surface_y` (tinted aquatic fog/vignette, muffled ambient audio, water entry/exit splashes & swim stroke foley using existing audio/particle systems).
- Add practical wilderness water interactions:
  - **Refill / Drink / Wash** interaction at clean shoreline water (e.g., filling empty bottles/canteens or drinking directly with realistic raw-water risk vs boiling — keeping fishing/cooking out of scope for Session 5!).
  - **Wetness / chill state** when wading deep or swimming (dries naturally over time, faster indoors/near heat, gently interacts with survival stamina/chill without nagging HUD bloat).
  - Verify **BMX dismount in deep water**, **creature wading/avoidance**, **dropped loot / deployables** behavior near water, and **legacy save safety** (never load a player trapped underwater beneath a new lake!).

### 4. Performance, Memory & Compatibility Discipline
- Zero per-frame water mesh allocations; keep chunk water meshes bounded and auto-freed on chunk unload (`chunk_slot_t`).
- Maintain `chunk_radius = 2`, preserve Session 3's incremental LOD and forest streaming budgets (`avg_us <= 6000`, `max_us <= 26000` TCG), and maintain strict `delta_bytes == 0` PMM + heap cleanup.
- Preserve `SEA_SAVE 1` backward compatibility and `world.seaworld` SEA Editor round-tripping (`test_paper_plains_editor_roundtrip.mosl`).

---

## Verification Checklist for Session 4
1. **New Session 4 Regression Suite (`jon-os/rootfs/tests/unit/module/test_paper_plains_v5_s4.mosl`, wired into `full_test.mosl`):**
   - Water volume / table serialization round-trip in `world_io.mosl` and zero impact on default non-water SEA scenes.
   - Creek & lake depth continuity, smooth walkable shorelines, zero submerged landmarks/buildings/roads/forest trunks.
   - Progressive wading drag, full swimming buoyancy, surface exit onto banks, underwater breath/stamina mechanics, BMX deep-water dismount, and wetness/water-refill interaction.
   - Multi-tier (`PSX-Flat`, `Classic-Lit`, `Shadowed`, `Full-PBR`) and 5-mood water rendering + underwater view rendering checks.
   - Streaming performance across water-heavy chunks, repeated origin rebasing, and exact `delta_bytes == 0` PMM + heap leak check.
2. **Real QEMU Visual Verification (Capture & Inspect Screenshots):**
   1. Creek-side woodland in Morning (`PSX-Flat` + Bayer) showing shallow-to-deep water tint, shoreline pebbles/foam, reflections & clear footbridge/piers.
   2. Scenic Wilderness Lake framed by Session 3 pines and Session 2 mountain peaks (Morning & Dusk).
   3. Wading / shoreline perspective showing translucent shallows and smooth bank transition.
   4. Underwater / submerged camera view showing aquatic tint & readability.
3. **Full Regression & Baseline Comparison:**
   - `.\scripts\build.ps1 test` -> `0` failures (exit 0).
   - Standalone QEMU suites: `v2`, `v4`, `music_v2`, `overhaul`, `v5_s1`, `v5_s2`, `v5_s3`, `v5_s4` -> ALL PASS with `delta_bytes=0`.
   - Compare streaming perf against Session 3 (`V5_S3_PERF: avg_us=4169, max_us=15366, sp16=0`; `OVH_CHUNK_PERF: avg_us=4832, max_us=12748`).

---

## Strict Scope Boundaries
- Implement **Session 4 ONLY**.
- Do **NOT** begin Session 5 fishing/cooking, Session 6 alien AI expansion, or Session 7 base building.
- Single agent only (unless user specifies otherwise). Do **NOT** weaken existing tests or increase `chunk_radius`.
- Update `PROGRESS.md`, `DECISIONS.md`, `TEST_RESULTS.md`, `KNOWN_ISSUES.md`, and write Session 5 instructions into `NEXT_SESSION.md` upon completion.
- Do **NOT** commit or push unless explicitly instructed by the user.

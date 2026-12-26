# Paper Plains V5 — Session 3 Handoff Instructions

## Session 3 Mission
**Forests and Wilderness Atmosphere (Session 3 of 8)**

Transform Paper Plains' wooded biomes (`Overgrown Pine Hills`, `Flooded Creek Lowlands`, mountain foothill timberlines, and suburban wilderness borders) from sparse individual trees into **dramatically taller, denser, natural low-poly forests** with multi-tier canopies, dappled overhead cover, fallen logs/underbrush/rocks, clearings/forest trails, and physical trunk cover — while preserving the 1998 pastel PSX aesthetic, smooth performance on target hardware (Intel HD 520 & CPU-SW), and zero regressions to Session 1–2 systems.

---

## Mandatory Pre-Read
1. `docs/paper-plains-v5/DESIGN_PRINCIPLES.md`
2. `docs/paper-plains-v5/DECISIONS.md` (especially `D1.6`, `D2.1`, `D2.2`, `D2.3`)
3. `docs/paper-plains-v5/TEST_RESULTS.md` (Session 1 & 2 perf/memory baselines)
4. Inspect existing vegetation, chunk spawning, rendering & LOD hooks before editing:
   - `jon-os/rootfs/projects/paper_plains/world.mosl` (`_ppw_on_spawn_chunk`, `PP_BIOME_PINES`, `PP_BIOME_CREEK`, `PP_BIOME_SUBURBIA`, `_ppw_plan_chunk_building`)
   - `jon-os/rootfs/projects/paper_plains/manifest.mosl` & `models.mosl` (existing tree/pine/sapling/fallen-log/boulder/foliage assets: `m_pine_tall`, `m_v4_pine_cluster_dense`, `m_v4_pine_sapling`, `m_v4_fallen_moss_log`, `m_v4_granite_boulder_a`, `m_dead_tree`, `m_tree`)
   - `jon-os/rootfs/lib/sea/chunks.mosl`, `lib/sea/biomes.mosl`, `lib/sea/mesh.mosl`, `lib/sea/scene.mosl`, `lib/sea/raster.mosl`

---

## Exact Session 3 Objectives

### 1. Taller, Natural Multi-Tier Forest Generation (Deterministic & Biome-Aware)
- Scale and diversify forest silhouettes dramatically (tall mature Pacific-Northwest pines `10m–20m+` overhead canopy, mid-story conifers `6m–11m`, saplings, dead snags, mossy fallen logs, ferns/underbrush cards, and granite boulders) so stepping into `Overgrown Pine Hills` or mountain foothill timberlines genuinely feels like entering a deep, enveloping wilderness forest.
- Use deterministic spatial clustering (seeded Poisson/jittered groves + low-frequency clearing/trail mask) so forests have **natural groves, dense stands, sunlit clearings, and traversable game trails**, rather than uniform random scatter.
- Respect all existing clearance constraints:
  - Never block roads (`biomes_road_mask`), `Highway_North`, `Creek_Channel` water surface, East Juniper (`SEA_VOL_PROCGEN_EXCLUDE`), all 7 story landmark pads, procedural building footprints/front doors/stoops (`_ppw_plan_chunk_building`), or anomaly locations.
  - Honor Session 2 slope & elevation rules: lush timberline stands climb walkable mountain foothills (`ny >= 0.72`, mountain height `<= 52m`), thinning organically into stunted alpine snags/boulders and stopping cleanly before sheer unclimable rock walls (`ny < 0.70`).

### 2. Chunk-Batched / Instanced Geometry & LOD Performance Budget (Do NOT Brute-Force!)
- **DO NOT** spawn 40+ individual `sea::entity_t` objects per chunk (which would explode `w->ents`, frustum culling, physics broadphase, and draw calls!).
- Instead, build a clean, opt-in **chunk-batched static foliage mesh builder** (e.g., merging a chunk's tree trunks/canopies or underbrush/logs into 1–2 merged chunk meshes attached to `chunk_slot_t` for automatic chunk unload cleanup!) while registering lightweight trunk colliders (or compact solid trunk entities only for large trees where physical bullet/movement cover matters).
- Enforce strict per-chunk triangle, entity, and collider budgets so `OVH_CHUNK_PERF` (`avg_us <= 4500`, `max_us <= 14500` in QEMU TCG) and entity counts stay lean and never regress streaming smoothness!
- Keep `chunk_radius = 2` untouched; optionally add lightweight distant forest tree-line silhouettes or subtle conifer color/height blending on the foothill rim without inflating `terrain_lod_t` rebuild time or memory.

### 3. Physical Trunk Cover, Canopy Atmosphere & Gameplay Integration
- Large tree trunks provide genuine physical movement and line-of-sight/firearm cover (`SEA_LAYER_WORLD` trunk AABBs with tight trunk radius `~0.32–0.45m` so players and creatures can weave naturally between trunks without snagging on foliage canopies!).
- Preserve `nav_grid_t` walkability through forest clearings and between trees so creatures navigate naturally around trunks instead of getting trapped.
- Keep forest lighting, canopy silhouettes, and dappled atmosphere coherent across all **4 render tiers** (`PSX-Flat`, `Classic-Lit`, `Shadowed`, `Full-PBR`) and all **5 visual moods** (`Morning`, `Dusk`, `Night`, `Eclipse`, `Xerox`).
- Preserve existing wood-chopping/destructible behavior, creature LOS/pathing, BMX traversal along roads/trails, and all Session 1–2 fixes.

---

## Verification Checklist for Session 3
1. **New Session 3 Regression Suite (`jon-os/rootfs/tests/unit/module/test_paper_plains_v5_s3.mosl`, wired into `full_test.mosl`):**
   - Forest density, tree height/scale (`>= 10m` tall canopy in Pine Hills / foothills), and deterministic grove/clearing generation.
   - Zero overlap with Origin House, East Juniper, Highway North, procedural building footprints/doorways, Creek water, or steep unclimable mountain cliffs (`ny < 0.70`).
   - Physical trunk collision & cover (tight trunk collider blocks walking straight through trunk, open space between trunks remains walkable & nav-pathable).
   - Bounded entity/triangle count per forest chunk (batching verification, zero brute-force entity explosion) and chunk load/unload cleanup with exact `0` PMM + heap byte leaks.
   - Multi-tier (`PSX-Flat`, `Classic-Lit`, `Shadowed`, `Full-PBR`) and 5-mood forest rendering checks.
2. **Real QEMU Visual Verification:**
   - Capture & inspect rendered QEMU screenshots (using the fast `fb_blit_scaled_direct` + QEMU `screendump` scratch harness) of:
     1. Deep `Overgrown Pine Hills` forest interior (tall canopy, trunks, underbrush, fallen logs, clearings) in `PSX-Flat` + Bayer Morning.
     2. Mountain foothill timberline transitioning cleanly from dense forest into bare steep granite cliffs & alpine peaks (`Classic-Lit`).
     3. Forest atmosphere at Dusk/Night verifying readability & dread.
     4. Origin House / Cul-de-Sac verifying suburban neighborhood & mountain vistas remain clean and unobstructed.
3. **Full Regression & Baseline Comparison:**
   - `.\scripts\build.ps1 test` -> `0` failures (exit 0).
   - Standalone QEMU suites: `test_paper_plains_v2.mosl`, `test_paper_plains_v4.mosl`, `test_paper_plains_music_v2.mosl`, `test_paper_plains_overhaul.mosl`, `test_paper_plains_v5_s1.mosl`, `test_paper_plains_v5_s2.mosl`, `test_paper_plains_v5_s3.mosl` -> ALL PASS with `delta_bytes=0`.
   - Compare `OVH_CHUNK_PERF` and forest chunk build time against Session 2 baseline (`avg_us=3767`, `max_us=9016`).

---

## Strict Scope Boundaries
- Implement **Session 3 ONLY**.
- Do **NOT** begin Session 4 water/lake overhaul, Session 5 fishing/cooking, Session 6 alien AI expansion, or Session 7 base building.
- Do **NOT** weaken existing tests or increase `chunk_radius`.
- Update `PROGRESS.md`, `DECISIONS.md`, `TEST_RESULTS.md`, `KNOWN_ISSUES.md`, and write Session 4 instructions into `NEXT_SESSION.md` upon completion.
- Do **NOT** commit or push unless explicitly instructed by the user.

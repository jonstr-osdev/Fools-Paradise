# Paper Plains V5 — Wilderness & Survival Overhaul Master Plan

## North Star
**DayZ meets Rust meets Alien Invasion**, preserving Paper Plains' low-poly, PSX-inspired, surreal suburban **1998 Saturday morning** identity, handmade aesthetic, lore, characters, audio direction, narrative endings, game modes, standalone launcher (`main.mosl`), SEA Editor compatibility (`game_module.mosl`), and JonOS/SEA engine architecture.

## Baseline
- **Repository:** `OpSysSandbox` (`jon-os` kernel, MOSL runtime, `lib/sea` 3D engine & Survival Kit, `projects/paper_plains`)
- **Recovery Baseline:** Latest committed/pushed baseline plus recent Antigravity overhaul work (V3 +Z creature normalization & hit/death clips, 4-light GPU parity & VBO invalidation, amortized chunk/nav streaming, `bgm_v2` preinit reverb & ducking, `KIT_INV_MAX_SLOTS=24`, metal shutters 150 HP, recessed East Juniper interior pad, `test_paper_plains_overhaul.mosl`).
- **Target Hardware Constraint:** Runs on JonOS (x86_64 bare-metal ThinkPad T470 / Intel HD 520 + QEMU TCG/WHPX). Every system uses bounded memory, deterministic generation, LOD/batching/streaming, and strict zero-leak verification.

## Eight-Session Roadmap (Fixed)

| Session | Focus | Primary Objectives |
| :--- | :--- | :--- |
| **1** | **Core stability, persistence and baseline** | Audit & fix save/quit error handling, sleep save confirmation integrity, dynamic ground loot persistence, pickup pool exhaustion, config/fallback parity, sleep time & resource accounting, permadeath progression correctness, existing critical gameplay/perf/memory defects, and existing test failures. Establish regression tests & performance baselines. |
| **2** | **Mountains, terrain and distant rendering** | Implement multi-scale geographical relief and physically approachable but unclimable distant mountain ring/ridges (steep slope gating, smooth macro heightfield, horizon/distant LOD silhouettes & fog integration) without breaking Origin House, Highway, East Juniper, or existing landmarks. |
| **3** | **Forests and wilderness atmosphere** | Implement dramatically taller, denser, natural low-poly forests with multi-tier canopy, underbrush, physical trunk cover, clearings/trails, and efficient LOD/billboard/batching budgets suitable for HD 520 & software rasterizer. |
| **4** | **Water and aquatic environments** | Upgrade lakes, creeks, ponds, and shorelines with continuous banks, wading/swimming physics & buoyancy, water surface reflections/ripples, audio/splash feedback, and clean environmental interaction (drinking, filling, visibility). |
| **5** | **Fishing and survival economy** | Implement playable first-person fishing (rod, cast/bite/reel loop, shoreline/water detection, catch tables), cooking & preservation over campfires/stoves, and renewable wilderness survival loops balanced against scavenging. |
| **6** | **Alien intelligence and atmospheric horror** | Upgrade creature perception (sight/hearing/light/scent), tactical hunting/stalking/retreat AI, encounter pacing & persistent regional alien activity, spatial audio dread, and environmental storytelling. |
| **7** | **Base building and long-term survival** | Expand physical base building, fortification, field safehouses, persistent storage/ownership, deeper injuries/clothing/weather/environmental effects, and long-term sandbox progression. |
| **8** | **Final integration, optimization and polish** | Polish first-person animation, controls, inventory, feedback, and UI usability; optimize rendering, streaming, memory, AI, and physics; complete full integration, visual QEMU inspection, and regression sign-off. |

## Cross-Session Invariants
1. **No engine replacement:** Build directly on JonOS, MOSL, and `/lib/sea/`.
2. **Save compatibility:** Preserve existing `SEA_SAVE 1` run saves and Remembrance Journal files wherever feasible; provide clean backward-compatible defaults/migration when adding fields or blobs.
3. **Standalone & Editor parity:** Both `/projects/paper_plains/main.mosl` and `/projects/paper_plains/game_module.mosl` (SEA Editor PIE & roundtrip) must remain working and verified.
4. **Evidence-backed verification:** No feature or fix is marked complete until built and exercised in real tests (`build.ps1 test` and headless/visual QEMU runs).
5. **Zero-leak discipline:** Strict `0` PMM page leaks and `0` heap byte leaks across init -> play -> save/load -> shutdown lifecycles.

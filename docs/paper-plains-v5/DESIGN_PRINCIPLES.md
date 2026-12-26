# Paper Plains V5 — Design & Engineering Principles

## Artistic & Experiential Pillars
1. **1998 Saturday Morning Liminality:** Sun-bleached suburban normalcy fractured by quiet, geometric extraterrestrial intrusion. Keep the low-poly handmade PSX charm, 3-family x 5-mood Bayer dither palettes, and diegetic cues (paper map, radio dial, sticky notes, tape-chopped `bgm_v2`).
2. **Physical Consistency Over Menus:** Systems live in the world. Loot sits on tables and drops physically to the ground; fortifications nail onto real window frames and doors; mountains are real terrain you can walk up to and feel the impassable grade; forests provide real trunk cover and canopy shade.
3. **Tactile Survival Tension:** Scarcity, preparation, and consequence matter — honest save confirmation, real overnight time/resource accounting, irreversible permadeath when chosen, and clear cause-and-effect feedback without HUD clutter.
4. **Preserve Identity & Lore:** Retain existing story beats (6-Beat Cold Open), landmarks (Origin House, Overpass, Radio Tower, Strip Mall, Graduation Hall, Observatory, Cracked-Sun Rift, East Juniper), all 6 endings, Remembrance Journal, Boy/Girl customization, and game modes (Story, Survival, Paper-Thin).

## Architectural & Engineering Standards
1. **Single Source of Truth for Data:** JSON/data files (`data/*.json`, `world.seaworld`) are canonical. Hardcoded fallbacks must stay strictly synchronized with JSON defaults and exist only as resilience nets, never diverging tunings.
2. **Atomic, Honest Persistence:** Never report a save succeeded before `fpfs_save_path_if` returns `0`. Validate save payloads *before* tearing down live world state. Never quit on a failed Save & Quit. Keep all new save blobs optional on read so older `SEA_SAVE 1` files load cleanly.
3. **Bounded Pools & Streaming Discipline:** Every dynamic runtime pool (ground pickups, destructibles, doors, procedural plots, entities, particles) must enforce deterministic reclamation/eviction, zero orphaned entity handles across chunk unloads, and zero unbounded save-delta growth.
4. **Hardware-First Performance:** Budget for Intel HD 520 and software rasterization: amortized chunk/nav builds, capped per-frame disk I/O, low draw-call batching, distance LOD/impostors, and zero steady-state heap/PMM churn in hot update loops.
5. **Regression-First Delivery:** Every bug fix or subsystem milestone adds deterministic headless QEMU assertions covering normal paths, failure/edge paths, save/load round-trips, and zero-leak checks.
6. **Keep Scope Disciplined:** No feature bloat, no placeholder stubs, no unrelated OS churn, and no unverified runtime claims.

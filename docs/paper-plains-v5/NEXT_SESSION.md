# Paper Plains V5 — Session 5 Handoff Instructions

## Session 5 Mission
**Fishing and Survival Economy (Session 5 of 8)**

Implement genuinely playable, atmospheric, tactile first-person wilderness fishing, field/stove cooking, clean water purification, and renewable natural foraging/survival resources — built directly on Session 4's authoritative hydrology and fishing-foundation query APIs, preserving Paper Plains' 1998 pastel low-poly PSX aesthetic and DayZ-meets-Rust survival tension (making quiet mornings by Glasspine Lake peaceful and rewarding, while night/storm fishing carries real environmental and extraterrestrial risk).

---

## Mandatory Pre-Read
1. `docs/paper-plains-v5/DESIGN_PRINCIPLES.md`
2. `docs/paper-plains-v5/DECISIONS.md` (especially `D1.3`, `D1.4`, `D4.1`, `D4.4`, `D4.5`)
3. `docs/paper-plains-v5/TEST_RESULTS.md` & `docs/paper-plains-v5/KNOWN_ISSUES.md`
4. Inspect Session 4's authoritative water query APIs & survival/inventory/crafting/save pipelines before editing:
   - `jon-os/rootfs/lib/sea/water.mosl`: `water_info_t`, `water_query_info`, `water_shore_proximity`, `water_raycast_surface`, `water_emit_ripple`, `water_emit_splash`
   - `jon-os/rootfs/projects/paper_plains/world.mosl`: `world_query_water`, `world_raycast_water`, `world_water_shore_near`, Glasspine Lake (`body_id=2`, NE pier `(-242, 272)`), Alder Pond (`body_id=3`), Cedar Hollow Pond (`body_id=4`), Juniper Creek (`body_id=1`, footbridge `(-176, 114)`), Pinecrest Brook (`body_id=5`), `world_save_pickups` / `world_load_pickups`
   - `jon-os/rootfs/projects/paper_plains/survival.mosl` & `data/items.json`: item DB (`PP_ITEM_*`), recipe DB (`PP_REC_*`, `KIT_STATION_POCKET`, `KIT_STATION_STOVE`, `KIT_STATION_BENCH`), consumables, condition/durability, first-person viewmodel rendering (`survival_render_viewmodel`), HUD & inventory
   - `jon-os/rootfs/projects/paper_plains/paper_plains.mosl`: `[E]` interaction dispatch, mouse LMB/RMB tool actions, audio3d foley, particle emitters
   - `jon-os/rootfs/projects/paper_plains/story.mosl`: `SEA_SAVE 1` persistence & backward compatibility

---

## Exact Session 5 Objectives

### 1. First-Person Fishing Mechanics & Tactile Feedback
- Add a craftable & lootable **Fishing Rod** (`PP_ITEM_FISHING_ROD`, `KIT_EQUIP_UTILITY` or `KIT_EQUIP_MELEE` with condition wear & repairability) plus optional natural **Bait** (e.g., dug grubs/worms or scrap bait improving bite rate & trophy species odds, while unbaited casting still works at a slower cadence).
- Build a clean first-person fishing state machine (e.g., `projects/paper_plains/fishing.mosl`) driven **strictly** by Session 4's authoritative `world_raycast_water` & `world_query_water` queries (never hardcoded lake coordinates):
  - **Cast:** Charge cast distance (`LMB` hold/release) -> validate landing point via `world_raycast_surface` / `water_query_info` (`is_freshwater`, `depth >= 0.35 m`, unobstructed line). Reject casts onto dry ground, roads, roofs, or behind terrain with clear feedback; spawn visible 3D bobber + lightweight tensioned fishing line + splash ripple (`water_emit_ripple`).
  - **Wait & Bite:** Species pool, bite cadence, and size/weight scale deterministically from authoritative `water_info_t` (`body_kind` Creek/Brook vs Pond vs deep Glasspine Lake, `depth`, `flow_speed`, time of day / Dawn-Morning bonus, rain/weather, and bait). Occasional realistic nibble ripples before a full bite (`bobber dip + water splash + distinct audio cue`).
  - **Hook & Reel:** React to bite (`LMB` / `E`) to set hook; lightweight tension/reel-in minigame where pulling while fish thrashes spikes line tension (risking snap/lost fish + rod wear) and reeling during lulls brings the catch cleanly to hand, adding caught fish to inventory (or spawning a persistent 3D ground drop if backpack is full!).
  - **Clean Cancellation & Safety:** Moving too far from the bobber, switching weapons, entering deep swimming, taking damage, or opening pause cancels cleanly and despawns bobber/line entities with **0 leaked entities or meshes**.
  - **First-Person Presentation:** Render a crisp low-poly PSX fishing rod viewmodel in hand (casting swing, steady hold, bent tip under tension) consistent with existing `survival_render_viewmodel` styling.

### 2. Regional Freshwater Fish Species, Cooking, Campfire & Water Economy
- Add distinct regional freshwater species fitting 1998 Pacific Northwest / Paper Plains lore (synced in BOTH `survival.mosl` and `data/items.json`!):
  - e.g., **Creek Trout** (Juniper Creek / Pinecrest Brook), **Pond Sunfish / Perch** (Alder Pond / Cedar Hollow Pond), **Glasspine Bass / Lake Pike** (deep Glasspine Lake), plus rare eerie **Pale / Translucent Anomaly Fish** caught during Dusk/Night/Eclipse or near high-weirdness water (edible for hunger/hydration or Lucidity trade-off, fitting the surreal 1998 sci-fi horror tone!).
- Implement **Raw vs Cooked Fish** + **Fire / Cooking Progression**:
  - Eating raw fish provides emergency calories with realistic minor sickness/stamina/lucidity downside; cooking raw fish on **existing house stoves** (`KIT_STATION_STOVE`) OR a new deployable **Campfire / Field Firepit** (built from renewable wood/sticks/cloth/flint or matches, emitting warm light that dries `wetness` fast AND draws nighttime attention/noise risk!) produces nourishing **Grilled / Smoked Fish** with strong hunger + stamina + warmth/well-fed buffs.
- Implement **Renewable Water & Natural Foraging Loop**:
  - Support filling/boiling **Dirty/Lake Water** -> **Clean/Boiled Water** (or refilling empty bottles at any authoritative freshwater shoreline via `world_water_shore_near`, preserving quick shoreline drinking with honest raw-water tradeoff vs boiled purity).
  - Add modest renewable wilderness foraging (e.g., **Kindling / Sticks** from woodland floors, **Wild Berries / Edible Mushrooms** or **Bait Grubs** near damp banks, and **Campfire Fuel**) so long-term wilderness survival away from suburbs is genuinely self-sustaining without trivializing scarcity or cluttering HUD/inventory.
- Ensure **zero bloat**: reuse existing `sea::kit_inv_t`, `item_db_t`, `recipe_def_t`, `deployables`, and `pp_gdrops` persistence so all new rods, bait, fish, cooked meals, bottles, and campfires drop, stack, save, reload, and migrate cleanly with existing `SEA_SAVE 1` saves!

### 3. Audio, Atmosphere & Risk Integration
- Use existing audio assets/pitch shifts for casting swish, bobber plop, nibble ripple, reel clicks, splash landing, campfire crackle, and sizzling cooking — keeping daytime fishing serene while night/dusk fishing emits subtle localized noise/light (`noise_heat`) that can draw curious wanderers or overhead skimmers if the player ignores shelter/canopy cover.

### 4. Performance, Memory & Compatibility Discipline
- Maintain `chunk_radius = 2`, `0` per-frame heap allocations during fishing/campfire idle or reeling, bounded campfire/bobber entity counts, and strict `delta_bytes == 0` PMM + heap cleanup across all suites.
- Preserve Session 1–4 streaming baselines (`V5_S3_PERF: avg_us ~4700, max_us ~15800, sp16=0`; `V5_S4_PERF: avg_us ~9000, max_us ~24400`; pure 64-step chunks `avg_us ~4590`).
- Keep `data/items.json`, `survival.mosl`, `world.seaworld`, and `SEA_SAVE 1` backward-compatible (older saves without new items/campfires load cleanly).

---

## Verification Checklist for Session 5
1. **New Session 5 Regression Suite (`jon-os/rootfs/tests/unit/module/test_paper_plains_v5_s5.mosl`, wired into `full_test.mosl`):**
   - Item/recipe DB & `data/items.json` parity for rods, bait, raw/cooked fish species, water bottles, kindling & campfire recipes.
   - Authoritative cast validation across dry ground (rejected), unobstructed Glasspine Lake / NE pier / Juniper Creek / Alder Pond (accepted), and terrain-blocked casts (rejected).
   - Full cast -> wait -> bite -> hook -> tension/reel -> catch lifecycle (plus line-snap on over-tension, cancellation/cleanup on weapon swap/swim/damage, full-pack ground-drop fallback, and species differentiation by water body kind & depth).
   - Stove & deployable Campfire cooking (raw -> cooked fish, water boiling, wetness drying acceleration near lit campfire, fuel burnout, and `SEA_SAVE 1` save/reload round-trip + legacy save compatibility).
   - Renewable wilderness foraging/economy sustainability test (multi-day wilderness survival loop without suburban looting) and exact `delta_bytes == 0` PMM + heap leak check.
2. **Real QEMU Visual Verification (Capture & Inspect Screenshots):**
   1. First-person Fishing Rod cast from Glasspine Lake NE pier (`(-242, 272)`) showing rod viewmodel, line, floating bobber & ripples in Morning.
   2. Active fish bite / reeling tension state on Juniper Creek or Glasspine Lake with clean minimal tension feedback.
   3. Lit wilderness Campfire by the forested shoreline at Dusk/Night drying wetness & illuminating pines/water.
   4. Inventory / Crafting screen showing caught fish, rod condition, and stove/campfire cooking recipes cleanly formatted.
3. **Full Regression & Baseline Comparison:**
   - `.\scripts\build.ps1 test` -> `0` failures (exit 0).
   - Standalone solo QEMU suites: `v5_s5`, `v5_s4`, `v5_s3`, `v5_s2`, `v5_s1`, `overhaul`, `v2`, `v4`, `music_v2` -> ALL PASS with `delta_bytes = 0`.

---

## Strict Scope Boundaries
- Implement **Session 5 ONLY**.
- Do **NOT** begin Session 6 alien AI expansion, Session 7 base-building overhaul, or Session 8 final optimization pass.
- Single agent only (unless user instructs otherwise). Do **NOT** weaken existing tests or manipulate benchmarks.
- Update `PROGRESS.md`, `DECISIONS.md`, `TEST_RESULTS.md`, `KNOWN_ISSUES.md`, and write Session 6 instructions into `NEXT_SESSION.md` upon completion.
- Do **NOT** commit or push unless explicitly instructed by the user.

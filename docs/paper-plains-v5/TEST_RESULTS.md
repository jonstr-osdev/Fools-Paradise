# Paper Plains V5 — Test Results & Performance Baselines

## Session 1 Baseline (Before Session 1 Fixes — 2026-12-26)

| Suite / Command | Result | Assertions | Duration | Notes / Metrics |
| :--- | :---: | :---: | :---: | :--- |
| `.\scripts\build.ps1 test` (Host + `full_test.mosl`) | **PASS** | `4841 / 4841` | `4m 28s` | Host `fpfs_storage`, `heap_growth`, `codec`, `fs_image_script_test` passed; `kernel.bin` = 833,880 B; `disk.img` = 154,039,296 B |
| `test_paper_plains_v2.mosl` (standalone QEMU) | **FAIL** | Aborted at `v2_p3` | `47.3s` | Failed: `v2_p3: neighbor house hinged doors registered dynamically` (stale unloaded `proc_plots[]` + `q=1/3` center bug). `manifest_load` ~10.1s TCG. |
| `test_paper_plains_v4.mosl` (standalone QEMU) | **PASS** | `25 / 25` | `43.4s` | `V4_MEM: delta_bytes=0`, `HEAP_VALIDATE OK (0x4AEE nodes)` |
| `test_paper_plains_music_v2.mosl` (standalone QEMU) | **PASS** | `22 / 22` | `55.6s` | `MUS_V2_MEM: delta_bytes=0` |
| `test_paper_plains_overhaul.mosl` (standalone QEMU) | **PASS** | `19 / 19` | `93.6s` | `OVH_CHUNK_PERF: steps=64 avg_us=3586 max_us=8880`; `OVH_MEM: delta=0` |

---

## Session 1 Post-Fix Verification (Final Code State — 2026-12-26)

All commands below were executed **after the final code edit**:

| Suite / Command | Result | Assertions | Duration | Notes / Verified Metrics |
| :--- | :---: | :---: | :---: | :--- |
| `.\scripts\build.ps1 test` (Host + `full_test.mosl` incl. `test_paper_plains_v5_s1.mosl` & `test_paper_plains_editor_roundtrip.mosl`) | **PASS** | `4868 / 4868` | `298.6s` (`4m 59s`) | Exit `0`; all 4 host tests + full QEMU suite passed; `kernel.bin` = 833,880 B; `disk.img` = 154,136,576 B (66 dirs, 951 files) |
| `test_paper_plains_v5_s1.mosl` (standalone QEMU, solo) | **PASS** | `27 / 27` | `36.9s` | `V5_S1_MEM: delta_bytes=0`; `V5_S1_PERF: delta_2000_us=594` (0.30 µs/lookup), `comp_3000_us=9914` (3.30 µs/query), `nav_rebuild_us=58446` (0 steady-state heap churn) |
| `test_paper_plains_overhaul.mosl` (standalone QEMU, solo) | **PASS** | `19 / 19` | `81.0s` | **13.5% faster end-to-end vs baseline (`93.6s`)**; `OVH_CHUNK_PERF: steps=64 avg_us=3960 max_us=14348`; `OVH_MEM: delta=0` |
| `test_paper_plains_v2.mosl` (standalone QEMU) | **PASS** | `196 / 196` | `64.1s` (3-way parallel) / `42.1s` (solo) | **Fixed baseline failure** (`v2_p3` now passes); `V2_MEM: delta_bytes=0`; `HEAP_VALIDATE OK` |
| `test_paper_plains_v4.mosl` (standalone QEMU) | **PASS** | `25 / 25` | `66.3s` (3-way parallel) / `47.1s` (solo) | `V4_MEM: delta_bytes=0`; `HEAP_VALIDATE OK` |
| `test_paper_plains_music_v2.mosl` (standalone QEMU) | **PASS** | `22 / 22` | `71.8s` (3-way parallel) / `58.2s` (solo) | `MUS_V2_MEM: delta_bytes=0` |

## Session 1 Performance Baseline Reference (QEMU TCG, `-smp 2`, `-m 4G`)
- **Hash-indexed `chunk_delta_store_t` (`delta_store_get`, 500 stored deltas):** `594 µs` for 2,000 lookups (`0.30 µs / lookup`)
- **Compact component-pool spatial queries (`world_query_volume` + `world_query_surface` + `world_find_nearest_interactable`):** `9,914 µs` for 3,000 queries (`3.30 µs / query`)
- **Nav grid rebuild (`world_rebuild_nav`, 48×48 grid):** `58,446 µs` (`58.4 ms`), `0` bytes steady-state heap/PMM allocation churn (`hband` reused)
- **Chunk-boundary walk (`test_paper_plains_overhaul`, 64 steps):** `avg_us=3960` (`3.96 ms`), `max_us=14348` (`14.35 ms`), total suite `81.0s`, `delta=0` bytes
- **Memory leak check across all 5 Paper Plains QEMU suites:** Exact `0` PMM + heap byte delta on every suite (`v5_s1`, `v2`, `v4`, `music_v2`, `overhaul`)

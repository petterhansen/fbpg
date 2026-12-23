# Mode 5: Human / Tileable Layout Plan

> The original plan, kept as a design record. Its figures are from 2026-12-21; `improvement-checklist.md` has the current state.

## Goal

Design a new deterministic layout mode (`GlobalSettings::layoutMode == 5`) that combines the lessons learned from Mode 4 (Synthesizer) with the ergonomics of hand-built Factorio blueprints:

- **100% throughput first** — eliminate single-stage inserter starvation before placement (e.g., `item-rocket-control-unit@0.5` where Mode 4 delivered `0.367/s` / 73% because `kr-glass` sand inserters moved `6.00/s` vs `7.50/s` needed).
- **Readable & expandable** — consistent flow direction (inputs West/South, outputs East), straight fixed-pitch bus corridors, no interwoven spaghetti, and clean perimeter I/O labels.
- **Upgrade-planner friendly** — single belt tier per line by default (no multi-tier underground belt weaving unless explicitly enabled).
- **Tileable** — repeatable strip/cell geometry with uniform pitch and aligned ports so players can stamp copies straight down.
- **Fast & deterministic** — target bus-mode speed (~**20s** for 1,249 realistic targets, vs ~**483s** for Mode 4) with area and entity counts close to Mode 2 / Mode 4.

---

## Baseline Comparison

From the 1,249-target `--realistic` sweep (`996d388`):

| Mode | Area | Entities | Layout time | Slow belts | Result |
| :--- | :---: | :---: | :---: | :---: | :--- |
| Mode 0 (Spacious) | `69.2M` | `7.33M` | `17s` | `1` | `921 ok, 0 FAIL` |
| Mode 1 (Compact) | `20.7M` | `5.01M` | `19s` | `1` | `921 ok, 0 FAIL` |
| Mode 2 (Dense) | `18.6M` | `4.00M` | `17s` | `3` | `921 ok, 0 FAIL` |
| Mode 4 (Synthesizer) | `15.8M` | `3.74M` | `483s` | `1` | `921 ok, 0 FAIL` |
| **Mode 5 (Target)** | **≤ `17.0M`** | **≤ `3.9M`** | **≤ `25s`** | **`0`** | **`921 ok, 0 FAIL`, ≥95% in-game** |

---

## Core Design

### 1. Inserter-Guaranteed Sizing (Up Front)
Before placing any machines for a stage:
1. Compute required per-item input and output rates per machine using the exact inserter speeds measured by `tools/ingame_inserter_probe.py` (respecting `settings.inserterResearch` and `settings.defaultInserter`).
2. Check available free slots on the chosen template (standard row, mirrored pair, or direct-insertion cell).
3. If inserters cannot keep up:
   - First try **doubling inserters** or upgrading to the paired long-handed inserter (same pattern already used in `PipelineLayout.cpp`).
   - Next **add machines** (keeping the headroom guard from `d28f166` to avoid oscillation) until every machine's effective rate reaches 100% of plan.
   - Surface a concise note only when the player explicitly capped both machine count and inserter research.

### 2. Clean Modular Templates (No SA / No Multi-Pass Rip-Up)
Reuse existing placement and orientation primitives inside deterministic row templates:
- **Standard 2-row mirrored block** (already proven in Mode 2, `PipelineLayout.cpp`): two machine columns facing a shared center belt/pipe corridor, with outer input belts capped to belt capacity.
- **Direct-insertion cell motifs** (reused from Mode 4's cell detector, `SynthLayout.cpp`): automatically pair tightly coupled producer→consumer ratios (e.g., copper cable → electronic circuit, iron gear → assembler) inside a single aligned row segment.
- **Fluid manifold rows** (reused from `fluid-ports.json` + `mirror`/rotation rules): rotate and mirror fluid machines so identical fluid ports face straight East–West pipe manifolds, leaving one clear tile in front of every port and inserting pumps (via `DataProcessor::selectPumpForRate()`) only when a network exceeds 320 tiles.
- **Auto-split parallel strips**: when a stage exceeds one belt's capacity (or one fluid pump's capacity), split it into neat parallel strips fed from a single balanced header.

### 3. Single-Tier Belt & Crossing Discipline
- **No belt weaving by default**: use `settings.defaultBelt` (or the lowest tier from `DataProcessor::getBeltSpeed()` that carries the line's throughput, capped at `settings.maxBelt`). Players can upgrade the whole blueprint with one upgrade planner.
- **Orthogonal crossings only**: underground belts only cross perpendicular bus tracks.
- **Explicit lane discipline**: when two items share one belt, feed each via dedicated side-loading or a splitter rather than relying on fragile timing.

### 4. Tileability & Readability
- **Uniform row pitch** aligned to the electric pole supply grid (`fluid-ports.json` `poles`), so stamping a second copy shares power cleanly.
- **Consistent I/O edges**: raw inputs enter cleanly on the West/South perimeter; final outputs exit cleanly on the East perimeter with `OUT: <item> <rate>/s` display-panel labels.
- **Tile metadata**: include repeat/pitch hints in the blueprint label/badge (e.g., `Human 2×4, pitch 18`).

---

## Implementation Files

| File | Responsibility |
| :--- | :--- |
| `DataProcessor.h` | Document `layoutMode == 5` in `GlobalSettings::layoutMode`. |
| `HumanLayout.cpp` *(new)* | Entry point `DataProcessor::humanLayout(...)`: inserter-guaranteed sizing, row/cell template selection, fluid manifold alignment, strip splitting, and perimeter I/O labeling. |
| `PipelineLayout.cpp` | Dispatch `settings.layoutMode == 5` to `humanLayout(...)` right alongside `layoutMode == 4` (line ~314). Keep `layoutMode == 5` decoupled from Modes 0–3 branches. |
| `MainWindow.cpp` | Add `"Human (Tileable)"` (`data = 5`) to `m_settingsModeCombo` and keep `m_rerollButton` Mode-4-only. |
| `CMakeLists.txt` | Add `HumanLayout.cpp` to `FactorioBlueprintGenerator`, `layout_check`, and `overlay_shot` targets. |

*(Zero hardcoded `kr-`/`se-` names — use the prototype-driven helpers added in `930efce`–`00f5cd7`.)*

---

## Phased Rollout

### Phase A — Solid-Only Tileable Rows + Inserter-Guaranteed Sizing
- Add `HumanLayout.cpp` wired to `layoutMode == 5` and GUI combo entry.
- Implement inserter-guaranteed pre-sizing and mirrored 2-row solid templates with single-tier belts and perimeter I/O labels.
- **Gate:** `python tools/run_checks.py --quick --modes 5` passes (`0 FAIL, 0 slow belts`), and `tools/ingame_test.py item-electronic-circuit --mode 5` hits **≥ 95%** of plan.

### Phase B — Direct-Insertion Motifs + Aligned Fluid Manifolds
- Reuse Mode 4's producer→consumer cell detector inside straight row segments.
- Add `mirror`/rotation alignment for fluid machines on East–West pipe manifolds, with 320-tile pump splitting (`selectPumpForRate()`).
- **Gate:** `tools/ingame_test.py item-rocket-control-unit --mode 5 --warmup 3600` hits **≥ 95%** of `0.5/s` (fixing the `0.367/s` inserter bottleneck seen in Mode 4).

### Phase C — Full Validation, Performance & Tileability Polish
- Run `python tools/run_checks.py --realistic --modes 5` (target: `921 ok, 0 FAIL, 0 slow belts`, runtime ≤ `25s`, area ≤ Mode 2).
- Verify stamping 2× copies side-by-side shares power poles and keeps clean I/O alignment.
- Test on `Surface::Space` (`FBPG_SURFACE=space`) and stripped vanilla-only `data.json`.
- Update `README.md` with Mode 5 preview via `overlay_shot.exe`.

---

## Open Decisions
1. **Default belt policy in Mode 5**: strictly single-tier (`defaultBelt` upgraded to lowest tier carrying the flow), or allow higher-tier belts on just the main bus while keeping feeder lanes on `defaultBelt`?
2. **Beacon support**: keep Mode 5 beacon-compatible from Phase A (reserving optional 3-tile beacon lanes when `settings.useBeacons` is enabled), or add beacons in Phase C?
3. **Mode 5 fallback**: if a very exotic multi-fluid recipe cannot fit the manifold template, fall back cleanly to Mode 2 (with a clear badge) or Mode 4?

---

## Status (2026-12-23)

- Rocket control unit @0.5: a stack of 2 copies makes 105% of its plan in game (89% on 2026-12-21). Causes fixed since: lanes shared by two item columns, machines planned at 100% load, and direct feeds sized for one consumer.
- Realistic targets: 921 ok, 0 FAIL, 845 tileable with rails for every input and output, 2 fallbacks.
- Mode 5 is larger than planned: rails and pipe rows cost area, and the macro grid is rarely used because lines with fluids are excluded (checklist item 16).

## Status (2026-12-21)

Implemented Phases A–C baseline (`be9a8e6` + follow-up commit):

- **Inserter-sizing bug fixed** (`PipelineLayout.cpp:846` & `861`): use `std::min(bestNormal, bestLong)` and raise the machine-scaling cap from `4×` to `8×` so near-side yellow inserters are never overestimated and `electronic-circuit` scales cleanly to `9` machines instead of falling back to `2`.
- **Mode 5 (`HumanLayout.cpp`)**: single belt tier across the blueprint, fixed `pitch = 2` bus corridors, direct-insertion chains, `OUT:` display-panel labels at final product exits, and automatic Mode 2 fallback on errors, overlaps, or unreached belts.
- **Measurements (`--realistic`, 1,249 targets):**
  - `mode 5`: `921 ok, 0 FAIL, 328 skip`, **19s** layout time, `2` slow belts, area `23,346,936`, `4,720,754` entities.
- **In-game tests:**
  - `item-electronic-circuit@1.0`: **`1.133/s` (113% — `PASS`)**, `142` entities.
  - `item-rocket-control-unit@0.5` (`3600s` warmup): **`0.444/s` (89%)**, `3,542` entities, **0 inserter warnings** (up from `0.367/s` / `73%` in Mode 4 and `0.411/s` / `82%` in Mode 5 Phase A).
  - Remaining 11% gap: `copper-plate`, `copper-cable`, and `kr-electronic-components` all planned at exactly `1.00` duty cycle (zero headroom against backpressure jitter).

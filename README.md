# FBPG — Factorio Blueprint Generator

A C++/Qt6 desktop application and CLI validator for planning Factorio 2.0 production chains (vanilla + Space Exploration / Krastorio 2 data) and synthesizing import-ready `0eN...` blueprint strings and Blueprint Books.

---

## Layout Comparison

Generated directly by `overlay_shot.exe item-advanced-circuit 1` with the live load overlay enabled:

| Mode 2 — Dense Bus | Mode 4 — 2D Synthesizer |
| :---: | :---: |
| ![Mode 2 dense bus layout for Advanced Circuits with load overlay](docs/images/load-overlay-mode2.png) | ![Mode 4 2D synthesized layout for Advanced Circuits with load overlay](docs/images/load-overlay-mode4.png) |

---

## Architecture

```mermaid
flowchart LR
    subgraph Data["Game Data"]
        D["data.json & fluid-ports.json"]
        M["sprite-manifest.json (metadata)"]
        G["Local Factorio data/ & mods/*.zip"]
    end

    subgraph Core["Planning & Solving"]
        P["ProductionPlanner.cpp"]
        LP["LpSolver.cpp (Two-Phase Simplex)"]
        IMP["PlannerImport.cpp (FP / Helmod / YAFC)"]
    end

    subgraph Layout["Layout Engines"]
        BUS["Mode 0–3: Pipeline / Fold / TrainStation"]
        SYN["Mode 4: SynthLayout + GridRouter"]
        HUM["Mode 5: HumanLayout"]
        PWR["PowerPlant.cpp"]
    end

    subgraph Output["Validation & UI"]
        LA["LoadAnalysis.cpp"]
        BP["0eN... Blueprint / Book String"]
        GUI["Qt6 BlueprintView + SpriteLoader"]
        CLI["layout_check.exe + validate_layout.py"]
    end

    D --> P
    IMP --> P
    P --> LP
    LP --> BUS
    LP --> SYN
    LP --> HUM
    P --> PWR
    BUS --> LA
    SYN --> LA
    HUM --> LA
    BUS --> BP
    SYN --> BP
    HUM --> BP
    PWR --> BP
    LA --> GUI
    M --> GUI
    G --> GUI
    BP --> CLI
```

---

## Key Features

### Production Planning
- **Tree & LP Balancing ([ProductionPlanner.cpp](ProductionPlanner.cpp), [LpSolver.cpp](LpSolver.cpp))**:
  - Tree cost-based recipe selection with configurable **Max depth** and **Alternative lines** explorer.
    Items below Max depth become inputs but are still priced by their full chain, so a deep
    chain never looks cheap.
  - Resources are raw inputs: the items a resource entity yields (measured in game, see
    `tools/ingame_resource_probe.py`), never their mining-depot recipes. On a planet,
    resources that do not generate on Nauvis (methane ice, vulcanite, iridium, other core
    fragments…) cost like imports, so a local route wins whenever one exists.
  - Optional **Two-Phase Simplex LP solver** to balance multi-output by-products (e.g., oil cracking) and profitable recipe loops (e.g., Biomatter, Kovarex).
- **Multi-Target Factory / Mall Planner**: Queue multiple target items and rates together so upstream intermediates are shared across one unified blueprint.
- **Flexible Rate Units**: Specify target throughput in `items / s`, `items / min`, `belts` (multiples of Default Belt speed), or `machines`.
- **Plan Import ([PlannerImport.cpp](PlannerImport.cpp))**: Import production plans from Factory Planner, Helmod, or YAFC (including per-recipe machine and module assignments).

### Layout Engines
- **Mode 0–3 Bus & Pipeline Layouts ([PipelineLayout.cpp](PipelineLayout.cpp), [FoldLayout.cpp](FoldLayout.cpp))**:
  - Column-based machine blocks, half-belt lane sharing, automatic inserter tiering & doubling, square folding, and optional train unloading/loading stations ([TrainStation.cpp](TrainStation.cpp)).
  - **Dual-Sided Bus** placement (North & South of a central bus) and electric pole coverage.
- **Mode 4: 2D Synthesizer ([SynthLayout.cpp](SynthLayout.cpp), [GridRouter.h](GridRouter.h))**:
  - Simulated Annealing 2D macro placement with direct-insertion detection and free-slot inserter headroom checks to prevent oscillation at target throughput.
  - **Machine orientation**: fluid machines are rotated and mirrored (every machine accepts the blueprint `mirror` flag, measured in game) so their fluid connections face the pipes they need; any connection of a fluid box can be used, and the others stay closed to other fluids.
  - Negotiated-congestion A* Steiner belt routing with rip-up and retry, multi-tier underground belt weaving (capped at **Max Researched Belt**), 1x2 splitter branching, and self-loop belt sharing.
  - 4-neighbor A* fluid routing with pipe-to-ground hops, tunnel collision prevention and a reserved free tile in front of every machine fluid port.
  - **Pipeline extent**: Factorio 2.x carries no fluid in a pipe network whose bounding box is more than 320 tiles on either axis (measured; length and throughput do not matter). Networks that are too large are split with pumps (K2 steel pump above 1200/s).
  - **Hierarchical 2D** clustering for large multi-stage chains with a skyline tower-guard penalty, negotiated inter-cluster routing (several passes with history costs and rip-up), and an interactive **Optimize 2D…** search that starts from normal layouts and keeps shrinking the best ones within a set effort.
  - **Perimeter I/O escape**: final product exits are labeled, buried raw inputs and final outputs are extended along the shortest clear ray, and landlocked cluster I/O runs a best-effort A* escape to the outer perimeter.
- **Mode 5: Human / Tileable ([HumanLayout.cpp](HumanLayout.cpp))**:
  - Straight, readable lines on a single belt tier, with about 4% spare machine capacity.
  - Most blueprints stack: raw items and fluids, products and by-products run on vertical rails, and the badge says how many copies fit before a rail is full and which item limits it. Fluid rails get a pump per copy, so a stack is not bound by the 320-tile pipeline extent.
  - Costs area: use mode 4 for the smallest footprint, mode 5 to read, extend or stack a line.

```mermaid
flowchart TD
    A["Production Plan"] --> B{"Single cluster?"}
    B -- Yes --> C["SA Macro Placement\n(rotate / mirror / direct insert)"]
    B -- No --> D["Cluster Decomposition\n+ Skyline Packer (tower guard)"]
    D --> C
    C --> E["Negotiated A* Belt & Fluid Routing\n(ripping up congested nets)"]
    E --> F["Pipeline Extent Check\n(split > 320-tile networks with pumps)"]
    F --> G["Inter-Cluster Routing\n(multi-pass history costs)"]
    G --> H["Perimeter I/O Labeling,\nClear-Ray Extension & A* Escape"]
    H --> I["0eN... Blueprint String"]
```

### Interactive Canvas & Local Game Sprites
- **Load & Bottleneck Overlay ([BlueprintView.cpp](BlueprintView.cpp), [LoadAnalysis.cpp](LoadAnalysis.cpp))**:
  - Live belt/pipe load-to-capacity coloring (`0% → 75% → 100%`), flashing hatched markers for overloaded segments, machine utilization bars, and a clickable bottleneck list (`L` hotkey).
  - Clean full-viewport background grid rendering (`FullViewportUpdate` + `CacheNone`, non-antialiased grid lines) to prevent pixel-blitting drift when panning at fractional zoom or DPI scaling.
- **Manifest-Driven Factorio Sprites ([SpriteLoader.cpp](SpriteLoader.cpp), [tools/extract_sprites.py](tools/extract_sprites.py))**:
  - Toggle **Game sprites** (`G` hotkey) to render multi-layer entity sprites loaded locally from your Factorio install (`base/graphics/entity`) and installed mod `.zip` archives (`%APPDATA%\Factorio\mods`) via a built-in ZIP + zlib reader—no copyrighted PNGs are committed to this repository.
  - Supports 16-mask pipe auto-tiling, pipe-to-ground surface masking, belt curves, underground belt hoods + base belt layers, and rotated inserter hands.
  - Override search locations with `FBPG_FACTORIO_DATA` and `FBPG_FACTORIO_MODS`.
  - Controls: scroll wheel to zoom, left-drag or middle-drag to pan, `F` / `Home` / double-click to fit.

### Modules, Beacons, Power & Export
- **Machine Modules & Beacons**:
  - Modes: `Off`, `Auto` (fixes throughput shortfalls), `Always`, and `Smart Prod + Speed` (Productivity modules in eligible stages, Speed modules elsewhere).
  - Configurable Beacon type, Beacon modules, and Beaconed column/2D placement.
- **Power Plant Generator ([PowerPlant.cpp](PowerPlant.cpp), [PowerPlantSearch.cpp](PowerPlantSearch.cpp))**:
  - Searches for the plant that reaches the target on the least room: **Steam**, **Nuclear**, **Solar + Accumulators**, **Gas Power Station (K2)**, **Biomethanol** (water and air to power, K2 + SE), or **Automatic**, which takes the smallest of them. One click matches the factory's draw.
  - Nuclear: number and width of the heat pipe arms follow from the heat they lose on the way; a decider per reactor adds fuel only when the plant runs cool, so part load needs little fuel.
  - Biomethanol: tries every mix of speed, efficiency and productivity modules up to the chosen level, with or without beacons, and counts the net output.
- **BOM & Power Tab + Blueprint Book Export**:
  - Live Bill of Materials, estimated power draw (MW), and 0°/90°/180°/270° blueprint rotation.
  - Bundle multiple production lines, power plants, and variants into a Factorio 2.0 **Blueprint Book** string.

---

## Building from Source

### Prerequisites
- C++17 compiler (MSVC / GCC / Clang)
- CMake >= 3.16
- Qt6 (`Core`, `Gui`, `Widgets`)
- `nlohmann/json` (`v3.11.3`) and `zlib` (`v1.3.1`) are fetched automatically via CMake `FetchContent`.

### Configure & Build (Windows / Release)
```powershell
cmake -B build
cmake --build build --config Release --target FactorioBlueprintGenerator layout_check overlay_shot
```

Executables are written to `build/Release/`:
- `FactorioBlueprintGenerator.exe` — Qt6 desktop GUI.
- `layout_check.exe` — headless layout generator & validator CLI.
- `overlay_shot.exe` — renders a schematic preview with the load overlay directly to a PNG.

Both `FactorioBlueprintGenerator` and `layout_check` look for game data (`data.json`, `fluid-ports.json`, `icons.png`) in `FBPG_DATA_DIR`, then in a `game-json` folder next to the executable or in a parent folder, then in the working directory.

### Regenerating the Sprite Manifest
*Settings → Sync with Factorio…* reads items, recipes, machines and sprites from your installed game and mods into `game-json-synced` next to the executable. The shipped data is kept; a button in *Settings* switches between the two. `layout_check` uses the shipped data. The converter has its own test: build the `sync_test` target and run `build\Release\sync_test.exe`.

If your installed mod set changes, regenerate the metadata-only manifest (`game-json/sprite-manifest.json`, 215 entities across vanilla + K2 + SE) from a Factorio `data-raw-dump.json`:

```powershell
python tools/extract_sprites.py path\to\data-raw-dump.json game-json/sprite-manifest.json
```

---

## Headless Validation & Testing

Run the layout validator against `game-json/data.json`:

```powershell
# Quick validation suite across Mode 4
python tools/run_checks.py --quick --modes 4

# With beacons enabled
$env:FBPG_BEACONS="1"; python tools/run_checks.py --quick --modes 4

# Every target at the rate a player would build it for (tools/realistic_targets.py:
# rocket capacity / 200 per second, 100/s for fluids, lowered until the plan fits in
# about 300 machines), instead of 1/s each
python tools/run_checks.py --realistic --modes "0 1 2 4 5"

# Mode 5: stack two copies of each tileable blueprint (or "max", as many as the badge says) and check them
$env:FBPG_MODE="5"; .\build\Release\layout_check.exe item-concrete | python tools/stack_copies.py 2 | python tools/validate_layout.py game-json/data.json

# Single target inspection (e.g., Electric Furnace or LP-balanced Biomatter)
$env:FBPG_MODE="4"; .\build\Release\layout_check.exe item-electric-furnace | python tools/validate_layout.py game-json/data.json --stats
$env:FBPG_LP="1"; $env:FBPG_MODE="4"; .\build\Release\layout_check.exe item-kr-biomass | python tools/validate_layout.py game-json/data.json --stats

# Render a load-overlay preview PNG
.\build\Release\overlay_shot.exe item-advanced-circuit 1 docs\images\load-overlay-mode4.png 4
```

`run_checks.py` exits with 1 when a layout fails or when more layouts than recorded in
`tools/fallback_baseline.json` fell back to a simpler mode.

### In-game tests

`tools/ingame_test.py TARGET --mode M` builds a layout in a headless Factorio (its own
setup in `tools/ingame/run`) and measures delivered output, every machine's state, the
inserters of machines below plan, and belt contents (`--json` keeps them). Mode 4 lines
fill long belts first: judge a shortfall with a long `--warmup` (e.g. 10800) before
calling it a layout fault. With `--mode 5 --copies N` it stacks N copies of a tileable
blueprint; `FBPG_INGAME_RUN` picks another run folder, so tests can run side by side.

`tools/ingame_batch.py` measures the fixed list `tools/ingame_targets.txt` in modes 4 and 5,
three games at a time, and compares it with `tools/ingame_baseline.json`: it exits with 1 when a
target lost rate. Meant for a long unattended run; `--only 10` is a short one, and a run with the
same `--out` file goes on where it stopped.

`tools/ingame_inserter_probe.py` measures real inserter speeds.
`tools/ingame_resource_probe.py` records every resource's products and which ones Nauvis
generates (`resource_products`, `nauvis_resources`, `offworld_items` in
`game-json/fluid-ports.json`); rerun it after changing the mod set.

Test-only switches read by `layout_check` (and so by `ingame_test.py`):
`FBPG_RATE` (target items/s, default 1; `TARGET@RATE` sets one target's rate), `FBPG_PLAN_ONLY` (print plan sizes, no layout), `FBPG_INSERTER` (default inserter),
`FBPG_PREFER` (comma list of machines to use wherever they can make the recipe, e.g.
`electric-furnace,assembling-machine-3`), `FBPG_INSERTER_RESEARCH` (0-7), `FBPG_FUEL` (boiler fuel item, default `item-solid-fuel`; the validator reads it too).

---

## Project Structure
- `main.cpp`, `MainWindow.*`, `BlueprintView.*`, `MachineGraphicsItem.*` — Qt6 GUI, interactive blueprint canvas, load overlay, Settings, Power Plant, and BOM/Blueprint Book tabs.
- `SpriteLoader.*` — Local Factorio `data/` and mod `.zip` PNG loader driven by `game-json/sprite-manifest.json`.
- `DataProcessor.*`, `ProductionPlanner.cpp`, `LpSolver.*`, `PlannerImport.*` — Recipe/entity index (`game-json/data.json`, `game-json/fluid-ports.json`), tree planner, Two-Phase Simplex LP solver, external plan import, and Blueprint/Book compression.
- `LoadAnalysis.*` — Belt, pipe, and machine utilization estimator feeding the load overlay and bottleneck list.
- `PipelineLayout.cpp`, `FoldLayout.cpp`, `TrainStation.cpp` — Bus/pipeline/folded layout generators and train station builders.
- `SynthLayout.cpp`, `GridRouter.h` — Mode 4 2D Simulated Annealing + negotiated-congestion A* belt/pipe synthesizer, hierarchical cluster router, and perimeter I/O escape.
- `HumanLayout.cpp` — Mode 5 readable, tileable layouts: rails, repeat count, and a macro grid for lines without fluids.
- `PowerPlant.cpp` — Steam, Solar and Gas power plants, and the choice between all kinds.
- `PowerPlantSearch.cpp` — search for the smallest Nuclear and Biomethanol plants.
- `docs/routing-plan.md` — Routing overhaul design notes, measurements, and follow-up status.
- `tools/` — `layout_check`, `overlay_shot`, `validate_layout.py`, `run_checks.py`, `ingame_test.py`, `ingame_batch.py`, `sync_test`, `extract_sprites.py`, `extract_fluid_ports.py`, and in-game probe scripts.

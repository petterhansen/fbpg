# NoBrainer — Fork Plan & Base FBPG Auto-Data Extractor

## Vision

**FBPG** remains the core planning, LP-solving, and multi-mode blueprint synthesis engine (Modes 0–5, local sprites/icons, portable packaging, headless validation).

**NoBrainer** forks FBPG into a streamlined *"automate automation"* companion app that removes manual configuration and rate-guessing:
- **Zero-config sync** with the user's local Factorio install & active mods (built directly in base FBPG first).
- **Goal-driven progression** (*"60 SPM Blue Science"*, *"Bootstrap Mall"*, *"Upgrade to Express Belts"*) outputting ordered, tileable Factorio 2.0 **Blueprint Books** + matched Power Plants + shopping-list BOMs.
- **3 plain intents** instead of 6 layout modes and dozens of knobs: **Compact** (Mode 4), **Tileable** (Mode 5), **Train-Fed** (Mode 2 + Train Stations).

---

## Part 1 — Base FBPG Addition: Pure-C++ Auto-Data Extractor

Shipped directly in base FBPG so the **13 MB portable app** works out-of-the-box for *any* Factorio player (vanilla, K2, SE, Pyanodons, AngelBobs, etc.) with **no Python required**:

### Architecture (`FactorioSync.h` / `FactorioSync.cpp`)
1. **Locate Factorio automatically:**
   - Searches `FBPG_FACTORIO_EXE`, Steam libraries (`E:\SteamLibrary\...`, `C:\Program Files (x86)\Steam\...`, `D:\...`), GOG/standalone installs, or lets the user browse for `factorio.exe`.
   - Auto-detects `%APPDATA%\Factorio\mods` (or `FBPG_FACTORIO_MODS`).
2. **Safe side-by-side dump (works even if Factorio is running):**
   - Creates a temporary `config.ini` with `write-data=<tempDir>` so it never touches the user's real saves/config.
   - Runs `factorio.exe --config <tempIni> --mod-directory <modsDir> --dump-data` asynchronously via `QProcess` with a live progress dialog.
3. **Pure-C++ `data-raw-dump.json` converter (`nlohmann/json`):**
   - **`game-json/data.json`:** items, fluids, fuels, belts (`speed * 480`), inserters (`rotation_speed * 360 * 60`), machines (crafting speed, size, module slots, energy usage/type, fuel categories, `entityType`), beacons (effectivity, range, slots, profile), modules (speed/prod/consumption/pollution effects), and recipes (`time`, `in`, `out`, `producers`, `disallowedEffects`).
   - **`game-json/fluid-ports.json`:** machine `fluid_boxes` connection geometry, `recipes` fluid order & `in_box`/`out_box` pins, `pumps` (`pumping_speed * 60`), `poles`, `electric`, `heat_powered`, `belt_speeds`, `belt_loaders`, `underground_max`, and `collision_mask.layers` surface rules (`space_only`, `space_blocked`, `space_pipe*`, `space_belt`, `space_scaffold`), plus `resource_products` from `resource` prototypes.
   - **`game-json/sprite-manifest.json`:** multi-layer entity sprites + all item/fluid/recipe icon paths (`icons`).
4. **Hot-reload in GUI:**
   - Settings tab gets a **"Sync with Factorio…"** button. Once finished, writes the 3 JSON files to `game-json/` next to the `.exe` and hot-reloads `DataProcessor` + `SpriteLoader` immediately.

---

## Part 2 — NoBrainer Fork Roadmap (after Part 1 lands in FBPG)

### Fork Setup
- Fork/branch `nobrainer` from FBPG `main` once the Auto-Data Extractor is verified on both vanilla Factorio 2.0 and K2+SE.

### Phase 1 — Streamlined Intent UI & Tech Profile
- Default **NoBrainer** landing view with 3 intent cards: **Compact** (Mode 4), **Tileable** (Mode 5), **Train-Fed** (Mode 2 + Trains).
- Auto-enable LP balancing for cyclic/by-product recipes and smart module selection.
- Tech-tier preset selector (Early / Mid / Late / Endgame) or import directly from a tiny optional Factorio companion mod (`/nobrainer-export` writing unlocked recipes, belts, inserters, machines, and inserter research level).

### Phase 2 — Goal & Progression Blueprint Book Wizard
- Pick a milestone (**Red/Green/Blue/Purple/Yellow/Space Science at N SPM**, or **Bootstrap Mall**).
- Automatically decomposes the chain into logical, build-ordered Blueprint Book entries (Smelting → Intermediates → Science → Matched Power Plant), each verified (`0 FAIL`, `0 overlaps`) with a combined shopping-list BOM.

### Phase 3 — One-Click Upgrade & Scaling
- **"Scale 2×"** / **"Upgrade Tier"** buttons that re-synthesize an existing book for newly researched belts/assemblers/modules while preserving tileability and `snap-to-grid`.

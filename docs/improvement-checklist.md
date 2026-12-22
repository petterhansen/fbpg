# Improvement checklist

Review of `27c86fb` (2026-12-22, items 1–4, 9 and 25 fixed since), focused on the 34 commits after `1b3ccfc`.

- **Measured**: reproduced by a run. **Read**: follows from the code, not reproduced. **Suspected**: needs a test first.
- "Sample" is a fixed set of 139 targets, of which 103 give a layout. "Full" is 1,249 targets at realistic rates.
- In-game figures use a 600 s warm-up and a 180 s measurement.

## P0: broken now

- [x] **1. Mode 4 fell back to dense about ten times as often as before** (measured, fixed)
  - Full check, fallbacks: 12 at `1b3ccfc`, **116** at `27c86fb`, **12** after the fix. 919 ok, 0 FAIL.
  - Cause 1: the tight packing for *Optimize 2D* (tuned in a benchmark against `factorio_blueprint_optimizer_v2`) also applied to normal layouts, which have three attempts instead of hundreds. It now applies only to *Optimize 2D*.
  - Cause 2: the `OUT:` label was placed before all belts and pipes were down; when one of them needed that tile, the whole attempt was rejected. It is now placed last.
  - *Optimize 2D* on 7 targets with a 6 s budget: same size or smaller on all of them (advanced circuit -12%, rocket fuel -4%).
  - Left over: 4% more entities than `1b3ccfc`, and 802 s for the full check against about 540 s (in-game tests ran beside it). Suspected cause: lines of 37–60 machines now try one large block before splitting into clusters.

- [x] **2. "Sync with Factorio…" wrote wrong game data** (measured, fixed)
  - Causes: result probabilities, fuel categories, heat-powered boilers and off-world resources were read wrongly or not at all; boiler steam, burnt results, belt loaders and in-game probe results were missing; hidden migration recipes were included. Belts, underground belts, pipes and beacons had no sprites.
  - Now a sync with the same mods gives the shipped plan for 1,231 of 1,249 targets. The other 18 follow recipes that differ in the current mods (engine unit, piercing shotgun shell, mining drone).
  - Deliberate differences: arcosphere recipes with a 50/50 outcome count 0.5 of each instead of a separate "-alt" recipe; technologies, rocket launches and mining are left out because the planner does not use them.
  - Names come from Factorio's own English locale (`--dump-prototype-locale`).
  - Test: `sync_test` (`tools/sync_test.cpp`) converts a small dump and checks every rule above.

- [x] **3. A sync silently changed what the app and every check load** (measured, fixed)
  - Synced data now goes to `game-json-synced` next to the program. The shipped `game-json` is never overwritten, and `layout_check` never picks up synced data.
  - `run_checks.py`, `realistic_targets.py` and `ingame_test.py` pass the repo's `game-json` to `layout_check` unless `FBPG_DATA_DIR` is set, and the first and last print the folder.
  - The Settings tab shows the data in use and has a button to switch between shipped and synced data.
  - Left over: a `game-json` folder written by an older sync next to the exe (such as `build/Release/game-json`) still counts as shipped data. Delete it.

- [x] **4. The game data could be replaced while a layout was using it** (read, fixed)
  - New data and a new boiler fuel now go into another `DataProcessor` held by `shared_ptr`; running searches and layouts keep the one they started with. The fuel setting had the same fault.
  - The whole layout chain is `const`, so the compiler rules out layouts changing shared data.

## P1: wrong results or misleading output

- [ ] **5. Most mode 5 "Tileable" blueprints have no output rail** (measured)
  - 81 of 90 tileable layouts in the sample have no `OUT:` label or collector rail.
  - Cause: in 76 of them the final product has no connection entry. `PipelineLayout.cpp:3360` adds one only when the recipe consumes its own product. In the other 5 the product is a fluid or the way east is blocked, and `HumanLayout.cpp:511` skips it without a warning.
  - Fix: always record the final product's connection, and drop the "Tileable" badge when a product has no rail.
  - Verify: every tileable layout has one rail per solid product; stack two copies in game.

- [ ] **6. "Tileable" ignores fluid inputs** (measured)
  - 73 of the 90 need an external fluid that no rail carries, so each copy needs its own pipe.
  - Fix: add a pass-through pipe column with the 320-tile extent rule, or say "fluids per copy" in the badge.

- [ ] **7. The repeat count can be too high** (measured, rare)
  - Concrete claims 30 copies; its stone rail carries 21. `HumanLayout.cpp:729` uses the largest single flow, not the total on each rail.
  - Fix: divide belt speed by the summed flow of each rail and take the smallest result.

- [ ] **8. Mode 4 layouts still miss their rate in game** (measured)

  | Target | Mode 4 | Mode 5 |
  |---|---|---|
  | Rocket control unit @0.5 | 77% | **106%** |
  | Rocket fuel @1 | 103% | not run |
  | Electric motor @2 | 103% | 103% |
  | Advanced circuit @1 | 99% (Optimize 2D) | 124% |
  | Processing unit @1 | 89% | **103%** |
  | Electric furnace @0.2 | 0%, or 67% after 3,600 s warm-up | not run |
  | Electronic circuit @2 | 100% | not run |

  - Mode 4 figures are from after the fix in item 1; rocket control unit and electronic circuit are from before it.
  - Electric furnace is an old fault (same result at `1b3ccfc`): glass and stone tablet machines starve. Check how the shared stone belt is divided first.
  - As dense fallbacks, rocket fuel reached 54% and electric motor 89%. Both print a warning about slow inserters, yet the layout is still offered as valid.
  - Fix: add machines until the inserters keep up, as `c140ba6` did for 2D blocks, and remove the 8x cap in `PipelineLayout.cpp:861`. If a shortfall remains, state the expected rate in the badge.
  - Also try mode 5's 4% machine headroom (`dutyCap` 0.96) in mode 4. That it explains the difference is **suspected**, not shown.

- [x] **9. Sync reported success after failures** (read, fixed)
  - Every write is checked. The new data is written beside the old, loaded as a test, then swapped in with one backup (`game-json-synced.bak`). Any failure is reported and leaves the data in use as it was.

- [ ] **10. "Optimize 2D" is limited by clock time but promises repeatable results** (measured)
  - The tooltip says the same settings always give the same layout. The parallel search stops on elapsed time and shares its best area between threads. Two runs of automation science pack @1 with the same build gave 754 and 780 tiles.
  - Fix: give each attempt a fixed step budget, exchange the best area only between fixed rounds, and break ties by attempt number. Otherwise correct the tooltip.

## P2: tests and tools

- [ ] **11. The in-game harness fails tileable blueprints by mistake** (measured)
  - Snap-to-grid appears to shift the blueprint off the cleared area. Three mode 5 targets measured 0% with unbuilt entities; with the snap fields removed they reached 103–124%.
  - Fix: remove `snap-to-grid` in `make_job`, and test tiling separately.

- [ ] **12. The harness crashes on machines without a recipe** (measured)
  - `ingame_test.py:294` raises `KeyError: 'recipe'` for a furnace that never received an item (seen on rocket fuel). Lines 283 and 313 have the same pattern.
  - Fix: use `mr.get("recipe")`.

- [ ] **13. No regression gate for fallbacks** (measured: item 1 passed as "0 FAIL")
  - `run_checks.py` does not count badges.
  - Fix: print 2D / hierarchical / fallback counts per mode, store a baseline, and fail when fallbacks rise. The sample takes about 80 s.

- [ ] **14. In-game coverage is a handful of targets**
  - The static validator misses throughput faults such as those in item 8.
  - Fix: an overnight batch of 50–100 targets for modes 4 and 5, stored as JSON and compared between commits. About 1 minute each.

- [ ] **15. No automated tests or CI**
  - Fix: a GitHub Actions build plus the quick sample for modes 0, 1, 2 and 5, and unit tests for `LpSolver`, `PlannerImport` and the sync converter.

## P3: density and speed

- [ ] **16. Mode 5 rarely uses its grid layout** (measured)
  - 5 of 103 sample layouts. 82 were excluded because the line contains a fluid (`HumanLayout.cpp:773`), 11 have fewer than 4 stages, 5 failed for other reasons.
  - Mode 5 needs 42% more area than mode 2 on the sample (2.80M against 1.97M tiles).
  - Fix: allow fluid stages inside a macro first, then route fluids between macros. Log why the other 5 fail.

- [ ] **17. Remaining mode 4 routing failures** (measured)
  - Now again 12 fallbacks: 5 failed between clusters, 4 used up all attempts, 3 could not route an export. Space elevator is new on the list.
  - Wide beacon 2 ran out of search budget on a 123x1731 layout, so try squarer cluster packing first.

- [ ] **18. Perimeter escape search allocates the whole board on every call** (read; cost not profiled)
  - `escapeBeltToPerimeter` (`SynthLayout.cpp`) builds two arrays of width x height x 8 for a search of at most 15,000 steps.
  - Fix: reuse buffers with a generation stamp, as `ad62a55` did for the pipe search.

- [ ] **19. Inter-cluster pipe routes are scanned linearly** (read; cost not profiled)
  - `hierPipeRoutes` (`SynthLayout.cpp`). Fix: index it by fluid. Profile first.

- [ ] **20. Inserter speed model** (measured earlier)
  - The model uses 0.84 items/s for the basic inserter; the game gave 0.86–0.92 depending on the set-up.
  - Fix: use measured rates per set-up. This would remove some extra machines.

## P4: maintenance

- [ ] **21. Very large functions**: `synthLayoutCore` about 3,250 lines, `generateLayout` 2,990, `synthLayout` 1,700. Item 1 came from one shared path serving two purposes. Split by stage (placement, pins, routing, output), with a settings struct per search profile.
- [ ] **22. Two converters for the same data**: Python tools and `FactorioSync.cpp` already disagree (item 2). Keep one, or test both against the same fixture.
- [ ] **23. Remaining fixed mod names**: `PowerPlant.cpp` still uses `kr-` machines and recipes, so those plants need Krastorio 2. Read them from data or hide the option.
- [ ] **24. `pumpCapacity` in `LoadAnalysis.cpp:14`** always returns 1200 and has no callers. Remove it.
- [x] **25. Sprites after a sync**: `BlueprintView` loaded its sprite list once, so new sprites needed a restart. It now reloads whenever the game data changes.
- [ ] **26. Licence files**: the repo has no licence file, and the portable zip names the LGPL for Qt without including its text. Add both.
- [ ] **27. Outdated docs**: the README's layout list ends at mode 4, and `human-mode-plan.md` still gives 89% for the rocket control unit. Update both.

## Checked and fine

- Mode 5: 103 of 103 sample layouts valid, no fallback, 11 s.
- Normal mode 4 gives identical blueprints on repeated runs.
- Blank data card and interstellar data are now skipped on planets. That is correct: their machines can only be placed in space.

## Suggested order

1. Item 13, so the regression fixed in item 1 cannot return unnoticed.
2. Items 3, 2, 4 and 9: make sync safe, or hide the button until it is.
3. Items 11 and 12, then 5, 6 and 7: mode 5 tiling with a harness that can test it.
4. Item 8, supported by item 14.

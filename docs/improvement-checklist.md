# Improvement checklist

Review of `27c86fb` (2026-12-22, items 1–7, 9, 11–13 and 25 fixed since), focused on the 34 commits after `1b3ccfc`.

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

- [x] **5. Most mode 5 "Tileable" blueprints had no output rail** (measured, fixed)
  - 81 of 90 tileable layouts in the sample had none. The final product ran down to the bus edge in one column per machine block and was not recorded.
  - Now products leave on one belt at the right edge and feed a collector rail; leftover fluids get a pipe rail. A layout is called tileable only when everything it needs and makes has a rail.
  - Found on the way, in every mode: when the target itself is a fluid, flare stacks burned it. In the sample: chlorine, light oil, contaminated space water, imersium sulfide and molten copper. Fixed.
  - Full check: 921 ok, 0 FAIL; 879 of 921 are tileable. The rails cost area: mode 5 is now 20% larger than before.

- [x] **6. "Tileable" ignored fluid inputs** (measured, fixed)
  - Each external fluid now has a pipe rail with one pump per copy, so the 320-tile limit applies to one copy, not to the stack. Wide lines also get pumps between the rail and the machines.

- [x] **7. The repeat count could be too high** (measured, fixed)
  - The count is now the smallest over all rails of capacity divided by the flow one copy puts on it, and the badge names the limiting item. Product rails count as half a belt, because they are loaded from one side.
  - Concrete @1: 7 copies, limited by the product rail (it claimed 15 before); @0.5: 15 instead of 30.
  - In game, stacks at the claimed maximum: concrete 7 copies 107%, advanced circuit 5 copies 108%, processing unit 3 copies 104%, rocket control unit 2 copies 105%. Fluid targets: chlorine 3 copies 120%, light oil 2 copies 206% (more machines than needed).
  - `tools/stack_copies.py` stacks copies for the validator: 884 stacks of two, 0 FAIL.

- [ ] **8. Mode 4 layouts miss their rate in game** (measured, mostly fixed)

  | Target | Before | Now |
  |---|---|---|
  | Processing unit @1 | 87% | 100% |
  | Greenhouse @0.1 | 75% | 92% (makes 100%) |
  | Electric furnace @0.2 | 46% | 79% after 30 min, 92% after 4 h of game time |
  | Rocket control unit @0.5 | 68% after 15 min | 93% after 30 min, 100% after 1 h |
  | Speed module 2 @0.2 | not run | 92% after 30 min |

  - Fixed: direct feeds were planned with the first consumer's need for all of them; a belt's dead end could point back into its own trunk, which then side-loaded onto one lane; a branch could leave the trunk before the last producer joined it; a merge splitter could put items on another item's belt; parts of a split step were handed to consumers without looking at the rates.
  - The validator counts "starved machines": machines whose belts cannot bring enough even though the producers could make it. Realistic targets in mode 4: 46 of 921 layouts, now 10. A split step now gets as many parts as its consumers need, and parts that feed one consumer merge into one belt; parts loaded on the same lane join from the side, onto the other one (a splitter keeps the lanes: two parts made 45/s instead of 64/s).
  - Machines without power, the largest cause and never reported as a fault: 125 of 921 mode 4 layouts had 4,753 machines and inserters out of every pole's reach, and 62 had poles that were not joined. Columns were filled with spare inserters until no tile was left for a pole. One slot stays free now, and all of them are powered and joined. The validator fails a layout otherwise.
  - Parts of a split fluid step were recorded as fluids that leave the layout, so the in-game test drained them.
  - In game, mode 4: steel plate capsules @0.5 14% -> 101%, holmium chloride capsules @0.5 0% -> 101% after 1 h (0% was partly the test's own drain), beryllium sulfate capsules @2 30% -> 100%, vitalic epoxy @0.1 30% -> 63-67% after 90 min.
  - Iridium ingot @0.1 delivered nothing: the vulcanite handed back by the machines joined the input belt on the lane of the other ingredient and blocked it. It now joins on its own lane: 100%.
  - Methane ice capsules @2: one capsule takes 200 ice. The count of extra machines for slow inserters was capped at 8 times, one step needed 8.3 times and so got none. The cap now follows from the recipe: 12% -> 99% after 4 h.
  - Vitalic epoxy @0.1 is not broken, only slow to fill: 67% after 90 min, 100% after 4 h of game time. Superior solar panel equipment @0.02: 93% after 4 h.
  - A pipe between two blocks could take the last free tile for a pole (compact beacon 2: 4 inserters without power). Such tiles are now kept clear and the routes laid again.
  - Left over: 10 layouts with starved machines (3 of them single 2D blocks where a machine beside a direct feed is short).
  - Slow start: machines planned at 100% load fill the belts slowly. Mode 5 plans 4% headroom (`dutyCap` 0.96); mode 4 does not, to stay dense.
  - Not looked into: advanced splitter @0.1 in mode 5 reaches 25% after 25 min.

- [x] **9. Sync reported success after failures** (read, fixed)
  - Every write is checked. The new data is written beside the old, loaded as a test, then swapped in with one backup (`game-json-synced.bak`). Any failure is reported and leaves the data in use as it was.

- [x] **10. "Optimize 2D" was limited by clock time but promised repeatable results** (measured, fixed)
  - The search now runs in rounds of eight attempts, takes its box targets only from finished rounds and stops after a number of search steps. Repeated runs give the same blueprint, also on a busy PC (three targets tested). Automation science pack @1 with an unlimited number of attempts came out 3% larger than one run of the old search; the other two were equal.

- [x] **28. Lines stopped when a by-product had nowhere to go** (measured, fixed)
  - 282 of 921 realistic lines use a recipe with solid by-products or one that hands back part of an ingredient. All of it went onto the product belt or stayed in the machine, and the line stopped.
  - By-products: filter inserters put them on a belt of their own, which leaves at the top right with a label naming the items and rates. Mode 5 gives it a rail, so copies still stack. Recipes with more than four solid inputs share the product's belt and sort it with a filter splitter above the machines.
  - Returned ingredients (9 of 10 iridium plates, crushed vulcanite, ion exchange beads): they go back over the top of the machines and enter the input belt through a splitter that lets them in before new items. Where there is no room for that they leave with the by-products, with a warning.
  - Mode 4 lays out such steps densely instead of in 2D.
  - A recipe that needs its own product cannot start by itself. The layout now says how many to put into each machine.
  - The static validator fails a machine whose solid output has no exit or lands on another item's belt.
  - In game: imersium plate @0.5 0% → 118%, impulse rifle ammo @0.5 0% → 117%, enriched vulcanite @1 120%, vulcanite block @1 105%, vitamelange extract @0.5 115%, canister @0.5 110%, iridium powder @2 108% (mode 5); imersium plate 102%, vulcanite block 105%, rifle ammo 100% (mode 4).
  - Cost: 846 instead of 879 of 921 mode 5 lines stack, mostly because their by-products need more than one lane.

- [x] **29. Two mode 5 lines missed their rate in game** (measured, fixed)
  - Impulse rifle ammo was item 28.
  - Speed module 2 @0.2: 71% → 104% (mode 5), 46% → 112% (mode 2). Two causes. The machine estimate assumed the lightest ingredient beside the output, but the layout put copper cable there; the lightest one now really goes there. And K2 loaders fill the near lane of a belt, inserters the far one, but the lane planning only knew inserters: two cable columns shared one lane.

- [x] **30. Boilers and core fragment crushers were left for the player to pipe** (measured, fixed)
  - 115 of 921 realistic lines warned that steam, and 113 that pyroflux, must be connected by hand. Now one line does (decompressing steam from the big turbine): water runs through a column of turned boilers, and ports on the bottom of a machine get a pipe row between the machines when no rotation fits without one.
  - Found on the way: fluid was passed from machine to machine through plain outputs or inputs, which the game does not connect. Only one machine of the column was joined, e.g. one of three molten iron furnaces. About 10% of the sampled layouts had this, in every mode tested, and the validator did not see it. `fluid-ports.json` now marks the boxes that do pass fluid (`through`: boilers, greenhouse, casting machine and others); layouts, load analysis, validator and sync use it.
  - In game: iron ingot @1 40% -> 108% (mode 5), 101% (mode 4); centrifuge @0.05 83% -> 108%; steam @600 106% (mode 5), 100% (mode 4); iridium ingot @0.1 92% after 25 min (11 of 12 items, one short measurement).
  - Pyroflux stays with core fragments: they are mined on Nauvis, the `se-pyroflux` recipe needs vulcanite from another planet.

- [x] **31. Fluid by-products could stop a mode 4 line** (measured, fixed)
  - The 2D layout put a by-product into the pipe that the fluid's own makers or the supply keep full (50 cases, half of them petroleum gas). It gave unused by-products no way out at all, not even a label (57 cases, mostly light oil and oxygen). The refinery or electrolyser then stopped. This hit 69 of 921 realistic mode 4 lines. The dense layouts of the other modes always gave by-products a pipe of their own.
  - The in-game test hid the second fault: it drains a fluid that feeds nothing by itself.
  - Now such a by-product has a pipe of its own that ends in flare stacks, placed and piped like machines. With no flare stack for the fluid, or more than 12 needed, a labelled pipe leads out and the layout warns.
  - The by-product is burned rather than used: two sources on one full pipe can still block each other, so counting it in the plan would not have been enough. The LP solver's plans, which count on by-products, keep sharing where the makers alone fall short.
  - The validator now fails a by-product that shares a full pipe, has no way out, or has too few flare stacks. The in-game test no longer drains by-products that go to flare stacks.
  - Area mining drill @0.02 after 4 h of game time: 0% before, 130% now. After 90 min: lubricant @20 175%, biofuel @10 103%.
  - Checked: all 921 realistic mode 4 lines pass and the total area is unchanged; the 602 without fluid by-products are identical to before. Quick sample in every mode, and 50 affected lines in mode 5. The full mode 5 run was left out.

- [x] **32. Direct feeds were sized for the average load** (measured, fixed)
  - Express transport belt @0.5 ran at 85% in mode 4: steel furnaces had no coke. One coke oven fed its two neighbours directly and ran at 57%, so the other had to run at 143%. Its wood came straight from a single greenhouse that was sized for 100%.
  - In a sample of 138 realistic lines, 16 had a direct feed that could not deliver, nearly always wood.
  - Now direct feeds are planned from the product back to the raw items, and each machine counts with what it really has to make.
  - In game after 90 min, before and after: express transport belt 85% to 106%, locomotive 90% to 103%, strongbox 104% and 101%. Storehouse storage got worse, 91% to 84%; item 33 brought it to 101%.
  - Checked: 302 of the 921 realistic mode 4 lines plus the quick sample in modes 3 and 4, no failures, no fallbacks, area -0.2%. The full run was left out.

- [x] **33. A machine near the start of a belt ran short in mode 4** (measured, fixed)
  - Storehouse storage @0.05: one of three storehouses took its steel from the very tile where the first of 18 furnaces drops it. The belt brought it only that one furnace's steel.
  - The belt now comes to such tiles after all other producers. Placing it after just enough producers was not sufficient (89%): much of the steel runs past the inserter to the others.
  - In game after 90 min: storehouse storage 84% to 101%, storehouse buffer 101%, steel chest 108%.
  - The validator now counts with each machine's real load and with what its inserters can move. It finds these cases (14 of 302 lines before, 6 now) and no longer reports the wood shortages that did not exist. `LoadAnalysis` in the app still gives every machine of a recipe the same load.
  - Checked: the same 302 realistic mode 4 lines and the quick sample in modes 3 and 4, no failures, no fallbacks, area unchanged. The full run was left out.

- [x] **34. Mode 4 lines that make nothing or too little** (measured in game, mostly fixed)
  - The main cause was not belts but by-product fluids. A by-product was handed straight to the neighbour block, which takes less than is made; it filled up and stopped the machines. Two flare recipes also made stone that the game data left out, and clogged. Together 21 of the 302 realistic layouts were affected.
  - Now such a fluid leaves by its own pipe, and the validator fails a by-product network whose consumers take less than is made. None of the 302 fails.
  - Inserters: moving pipes or handing over by chest could take rows the inserters needed, and by-products of many machines all landed on one belt lane. Both fixed.
  - In game, before and after: holmium ingot 0% to 100%, holmium solenoid 0% to 103%, big heat exchanger 0% to 107%, shield projector 0% to 100% (after 2 hours, 67% after 40 minutes), beryllium plate 0% to 60% (99% with item 38), delivery cannon package iron ingot 0% to 77-83%. Pyroflux makes 99% (not measured before). Package coke made 99% all along, a false alarm of the validator.
  - Left: item 37, and copper plate in the antimatter reactor (0.32 of 0.84/s by the validator, not measured in game).

- [x] **35. *Optimize 2D* could be worse than the normal layout, and larger than that of a rival tool** (measured, fixed)
  - Compared with `factorio_blueprint_optimizer_v2` on eleven of its vanilla jobs. When no tight attempt could be routed the search ended with the dense layout: circuits @12 took 3024 tiles instead of 1120 and made 70% in the game.
  - The search now starts with the attempts of a normal layout, then goes on from the best layouts so far: it squeezes out a row or column or moves a machine, keeps the other inserters where they were and routes again. It also tries two and three inserters an item instead of more machines, shortens the way a belt takes past its machines, and leads the product to the edge.
  - Faults the game showed on the way: a long inserter could get more than it can move (acid 89%), and more than half a belt's items could land on one lane (circuits @30 80%). A layout with an overfull lane now loses against any without.
  - The dialog no longer asks for a number of attempts; the search effort is the limit.
  - Result with about the same computing time (search effort 112 s on 8 threads against 5 minutes on 3): all eleven make 100% or more in the game. Area against the rival's: circuits -29%, -32% and -40%, acid -50%, plastic +4%, red science +5%, +17% and +19%, green science +3%, +14% and +16%; all together -12%.
  - The rival's box includes a ring for its ports, so one tile more on each side of ours is the stricter comparison: then the circuits and acid are still smaller, plastic and the science jobs 22% to 42% larger, all together +3%.
  - Modded lines with a search effort of 8 s: electrolysis plant @0.1 6080 to 1386 tiles, automation core @1 1638 to 476, steam engine @0.05 756 to 308. In game 104%, 114% and 130%. Lines too large for one block, laid out in clusters, gain nothing or little.
  - Checked: the normal layouts of the 302 realistic mode 4 lines of item 33 are identical to those before; quick sample in modes 3 and 4 without failures. The full run was left out.

- [x] **36. Normal mode 4 did not look at belt lanes** (counted, fixed)
  - The attempts of a 2D block are now counted as in item 35: one with more on a lane than it carries is only taken if no other attempt does better.
  - It changes none of the 302 realistic layouts. On vanilla circuits @12 it turned down two attempts, with the same layout in the end. Belts between blocks and dense layouts are not counted.

- [ ] **37. Alike machines on one belt share the work unevenly** (measured)
  - Delivery cannon package iron ingot @0.1 stays at 77% even after 2.5 hours. Three glass furnaces share a belt: two are backed up, the third makes nearly all the glass. It sits before the greenhouse on the sand belt and takes its sand, so wood, coke and steel run short.
  - The plan gives each machine the same share. Fix: plan the inserters and feeds of a shared belt for the share a machine can really get, or feed the last consumer first.

- [x] **38. Beryllium plate @20 made 60%** (measured, fixed)
  - An output too fast for inserters gets a loader, one a machine. The rule that adds machines until their inserters keep up counted as if several loaders fitted: 25/s a machine passed as two loaders, but one moves 15/s.
  - It now counts one loader a machine. In game: beryllium plate 60% to 99%, delivery cannon package space elevator cable 57% to 100%.
  - Eight of the 302 realistic mode 4 layouts change, two of them get 6% and 9% smaller, none more than 3% larger. The other modes had the same fault, except mode 5.
  - The validator does not see this fault: the layout's own warning ("inserters for ... move ~15.0/s per machine") was the only sign.

- [ ] **39. Square fold breaks some belts in mode 1**
  - Nexus @0.05 and shield projector @0.01 with the square fold: sand and iridium plate never reach some machines, says the validator. Older than item 34; the usual checks do not run with the fold.

## P2: tests and tools

- [x] **11. The in-game harness failed tileable blueprints by mistake** (measured, fixed)
  - `make_job` removes the snap fields. `--copies N` stacks a tileable blueprint and expects N times the rate.
  - `FBPG_INGAME_RUN` picks another run folder, so several tests can run side by side.

- [x] **12. The harness crashed on machines without a recipe** (measured, fixed)
  - Such machines are now listed as "(no recipe yet)". Missing sources were also never reported as a failure, because the check sat in the loop over drains.

- [x] **13. No regression gate for fallbacks** (measured, fixed)
  - `run_checks.py` prints the badge counts per mode and exits with 1 on a FAIL or when fallbacks rise above `tools/fallback_baseline.json`. `--update-baseline` accepts new counts.
  - The mode 4 count for `--realistic` (12) comes from the full check after item 1; it was not run again.

- [x] **14. In-game coverage is a handful of targets** (fixed)
  - `tools/ingame_batch.py` measures the fixed list `tools/ingame_targets.txt` (40 targets, modes 4 and 5) with several games side by side, keeps the results as JSON, goes on after an interruption and compares with `tools/ingame_baseline.json`. A target that is short is measured again after a longer warm-up: low-rate lines need more than 15 minutes to fill their belts.
  - The in-game test now also fails inserters without power.
  - First baseline (2026-12-23), after up to 90 minutes of warm-up: mode 4 delivers at least 95% on 34 of 40 targets, mode 5 on 32 of 40. Short ones to look into:
    - (Mode 4 measured again on 2026-12-24, see below.) Iridium ingot @0.1 in mode 4 and vitalic epoxy @0.1 in mode 5 deliver nothing. Both make enriched vulcanite, whose recipe needs some of itself; its machines stand still for lack of an ingredient although the test puts the starting amount in. Probably the starting amount leaves the machines and does not come back; not confirmed.
    - Methane ice capsules @2: 12% in both modes. One capsule takes 200 ice, inserters bring 4.8/s of the 40/s each machine needs. The layout warns, but does not add machines as it does for other steps.
    - Mode 4: superior solar panel equipment 56%, vitalic epoxy 67%, electric furnace 83%, rocket control unit 94%.
    - Mode 5: mining drill area 56%, vulcanite ion exchange beads 75%, steel gate 78%, beryllium sulfate capsules 85%, cargo pod 89%, holmium chloride capsules 89%. At rates of 0.05/s and less one item is 7% or more of the measurement.
  - Mode 4 on 2026-12-24, slow lines measured for up to 100 items and after up to 4 h of game time: 38 of 40 deliver at least 95%. Short: area mining drill 0% (item 31, fixed since: 130%), superior solar panel equipment 93%. A target that is fine after 15 min is not looked at again, so a line that stops later can still be missed.

- [ ] **15. No automated tests or CI**
  - Fix: a GitHub Actions build plus the quick sample for modes 0, 1, 2 and 5, and unit tests for `LpSolver`, `PlannerImport` and the sync converter.

## P3: density and speed

- [ ] **16. Mode 5 rarely uses its grid layout** (measured)
  - 5 of 103 sample layouts. 82 were excluded because the line contains a fluid (`HumanLayout.cpp:773`), 11 have fewer than 4 stages, 5 failed for other reasons.
  - Mode 5 needs 42% more area than mode 2 on the sample (2.80M against 1.97M tiles).
  - Fix: allow fluid stages inside a macro first, then route fluids between macros. Log why the other 5 fail.

- [x] **17. Remaining mode 4 routing failures** (measured, fixed)
  - Now again 12 fallbacks: 5 failed between clusters, 4 used up all attempts, 3 could not route an export. Space elevator is new on the list.
  - Update: 11 fallbacks. The routing search may take more steps on a large board; it used to stop after 400,000 with a free way left. Seven of the lines end with a belt nobody takes; the four examined have a recipe with 8 solid inputs, of which only 6 fit on belts, so the block has no port for the other two.
  - Now 1 fallback, and mode 4 takes 5% less area on the realistic targets (18.61M against 19.62M tiles). Steps with more than 6 solid inputs get a 2D block of their own, with every second inserter a long one; they stay out of direct-feed rows, their input belts start clear of the machine, and routing between blocks may take 16 rounds instead of 6.
  - Left: decompressing steam @20, an internal recipe of the big turbine.

- [x] **18. Perimeter escape search was slow** (measured, fixed)
  - 480 searches in the sample took 7.0 s, now 0.025 s, with identical blueprints. The arrays it allocated were a small part; the free-tile test went through every entity of the layout for each tile. It now looks at a grid.

- [x] **19. Large mode 4 layouts are slow** (two to four times faster)
  - The linear scan of pipe routes was not the cost: pipes take 0.2 to 0.5 s of a routing round, belts 5 to 15 s. Building the 2D blocks took 21 to 28 s.
  - The blocks are now computed side by side, with identical blueprints: productivity module 6 took 97 s in a timing build with a second run beside it, now 69 s.
  - Second round, again with identical blueprints on all 417 realistic targets and six Optimize 2D runs. Alone on the machine: antimatter reactor 95 s, now 24 s; efficiency module 9 25 s, now 13 s; heat shielding package 6.9 s, now 4.6 s.
    - A route whose goal is walled in used to flood the whole board, once per routing pass (16 times 3.8M steps for one pipe). A short search back from the goal now finds that out first.
    - The variant from dense blocks was computed after the 2D one, sometimes twice. It now runs beside the routing, once.
    - Alike blocks are laid out once, and free cores run a block's next attempts ahead.
  - Left: long belt searches between blocks that do have a way, and the largest single block, which decides how long the blocks take.

- [ ] **20. Inserter speed model** (measured)
  - Without capacity research the model fits: 0.86/s for the basic inserter against 0.87 to 0.92 in the game, and at most 4% too high for any other. Using the lowest measured rate would change next to nothing.
  - With research it is far too high for bulk and superior inserters: at level 2 it plans 11.25/s for the superior inserter, the probe gave 5.8 to 9.3; at level 7 41/s against 1.3 to 13.8. The probe uses yellow belts (7.5/s a lane), which explains part of it, not chest to chest.
  - Fix: probe again on the fastest belts, then use the measured rates per level. Only matters with the research setting above 0.

## P4: maintenance

- [ ] **21. Very large functions**: `synthLayoutCore` about 3,250 lines, `generateLayout` 2,990, `synthLayout` 1,700. Item 1 came from one shared path serving two purposes. Split by stage (placement, pins, routing, output), with a settings struct per search profile.
- [ ] **22. Two converters for the same data**: Python tools and `FactorioSync.cpp` already disagree (item 2). Keep one, or test both against the same fixture.
- [ ] **23. Remaining fixed mod names**: `PowerPlant.cpp` still uses `kr-` machines and recipes, so those plants need Krastorio 2. Read them from data or hide the option.
- [x] **24. `pumpCapacity` in `LoadAnalysis.cpp`** always returned 1200 and had no callers. Removed.
- [x] **25. Sprites after a sync**: `BlueprintView` loaded its sprite list once, so new sprites needed a restart. It now reloads whenever the game data changes.
- [ ] **26. Licence files**: the repo has no licence file, and the portable zip names the LGPL for Qt without including its text. Add both.
- [x] **27. Outdated docs**: the README's layout list ended at mode 4, and `human-mode-plan.md` still gave 89% for the rocket control unit. Both updated.

## Checked and fine

- Mode 5: 103 of 103 sample layouts valid, no fallback, 11 s.
- Normal mode 4 gives identical blueprints on repeated runs.
- Blank data card and interstellar data are now skipped on planets. That is correct: their machines can only be placed in space.

## Suggested order

1. Item 37: a mode 4 line that still makes too little in the game.
2. Item 20: probe researched inserters on fast belts.

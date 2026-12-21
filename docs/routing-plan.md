# Routing overhaul plan

Goal: fix every confirmed router defect in the shared grid router, the fold
layout and mode 4 (synthesizer), and give mode 4 the tricks a human uses:
rotating and mirroring machines, using secondary fluid connections and
splitting long pipes with pumps.

Every phase ends with the same measurement before the next one starts:

- `layout_check` + `validate_layout.py` over all targets for modes 0–4, fold
  and trains (8 jobs, memory watchdog): no new failures, no load mismatches.
- Mode 4 badge counts (2D / hierarchical / fallback, with fallback reasons)
  against the committed baseline: 266 / 189 / 383.
- In-game checks wherever a phase relies on game behaviour (pipes, pumps,
  mirroring).

## Phase 1: correctness fixes

1. Hierarchical pipe-to-ground reconstruction renames `entities.back()`
   even when the previous path tile was skipped as occupied: convert the
   entity that actually sits on the previous tile, or place one.
2. Mode 4 assigns fluids to boxes without the recipe's `in_box`/`out_box`
   pins (basic oil processing, used pollution filter): use the same pinned
   assignment as the pipeline layout and the validator.
3. Router board: loaders mark the tile they feed and the tile they take from.
4. Fold layout places a plain `pump` regardless of rate: use the K2 steel
   pump when the line needs more than a pump moves, as the pipeline layout does.
5. Belt router underground hops: check the landing tile against the
   segment's own path, check same-tier undergrounds before the entrance and
   past the exit, and include the net's own tunnels.
6. Belt weaving tries every other tier at least as fast, not only the first.
7. Pipe-to-ground hops on one path must not overlap each other (intra- and
   inter-cluster).

## Phase 2: fluid physics

1. Precise fluid adjacency on the router board: a pipe conflicts with a
   machine only on the machine's actual connection tiles for the fluid it
   carries. Pumps connect only along their axis, heat pipes are not fluid,
   dry machines, beacons and substations are not fluid. Remove the blanket
   "multi-tile = fluid" marking and the inter-cluster `999999` blocking.
2. Pipeline extent (measured: a network whose bounding box exceeds 320 tiles
   on an axis carries no fluid; pumps split networks): drop the 260/310
   stand-in; after routing, compute each connected pipe network's box,
   including in-cluster pipes and every branch, and insert pumps to split
   networks that are too large. Fall back only if no pump fits.
3. Fluid throughput: measure in game whether a 2.x segment's throughput
   depends on its size; enforce what is measured (FluidNet::totalRate),
   splitting lines or adding pumps where a net needs more.

## Phase 3: router convergence

1. Intra-cluster negotiated routing keeps going when a net fails: raise the
   history cost on the tiles that blocked it and retry, instead of aborting
   the whole attempt.
2. Belts reserve an escape for fluid ports instead of only paying a penalty.
3. Inter-cluster routing becomes negotiated: several passes with rip-up and
   reroute, history costs, ordering by difficulty instead of alphabet.
4. Inter-cluster belts may weave with other tiers like intra-cluster belts.

## Phase 4: machine orientation

1. Measure in game how rotation and mirroring move fluid connections for
   every machine with fluid boxes (refinery, chemical plant, assemblers, K2
   and SE machines), and which ones accept mirroring.
2. Blueprint output and the validator understand `mirror`.
3. Mode 4 annealing gets rotate and mirror moves; footprints, pins and
   fluid connections follow the orientation.
4. Fluid boxes with several connections: use any connection, block the
   unused ones only for other fluids.

## Phase 5: wrap-up

Full check of all modes, in-game runs of a sample of mode 4 layouts with
pumps, mirrored machines and long pipes, then README update.

## Status (2026-12-12)

All five phases are implemented. Measurements against the committed baseline:

- Mode 4 over all targets: 2D 288 (266), hierarchical 342 (189), dense
  fallback 208 (383). Validation: 838 ok, 0 failures. Of the layouts that are
  2D in both, entity counts dropped by a median of 3.5 %.
- Remaining fallback reasons: inter-cluster route failure 137, all three
  attempts failed 61, missing export 6, pipeline extent 2, pump rate 1,
  unrouted export 1.
- Modes 0–3, fold and trains: 838 ok, 0 failures each; slow-belt counts
  unchanged except fold (174 against 173).
- In game (`tools/ingame_test.py --mode 4`): lubricant, sulfuric acid and K2
  fuel (mirrored machines) reach their planned rate. The harness now drains
  fluid targets and by-products instead of feeding them.

Fixes found while measuring:

- A hierarchical import port's approach tile could be taken by the
  cluster's own pipes; it is now reserved inside the cluster.
- Inter-cluster pipes could pass next to another fluid's cluster port
  before that port was connected, joining two fluids.
- A branch belt split off another export's belt now takes that export's tier.
- A fluid whose producing recipe a dense cluster leaves for hand piping is
  an external input for later clusters instead of a missing export.
- A cluster split its export into one net per consumer bucket; the export
  demand is now a consumer of its own, so only the nets carrying it export.
  When consumer clusters take fewer belts than the export needs, the extra
  belts stay with a warning (no layout of those consumers takes more).

Open: large hierarchical layouts (hundreds of machines) stay far below plan
in game, as they did before this work.

## Follow-up improvements (since 2026-12-12)

- **Inserter headroom (`d28f166`)**: keep inserter headroom in free machine slots to prevent oscillation (`item-cargo-wagon` mode 2 research 2, 600s warmup: `0.922/s FAIL -> 0.994/s PASS`).
- **Skyline tower guard (`f386d19`)**: penalize tall aspect ratios (`nH > 3 * nW`) in the cluster skyline packer (Mode 4 quick suite: 15/15 ok, 0 FAIL, 0 slow belts, 0 fallbacks).
- **Perimeter I/O ergonomics (`3dff49e`, `a5d7e59`, `d732aac`)**: label Mode 4 final product exits, extend final outputs and buried raw inputs along the shortest clear ray, and run best-effort A* perimeter escape for landlocked cluster I/O.


"""Validate generated production-line blueprints.

Reads JSON lines from check.exe (stdin), decodes each blueprint and checks:
  * no two entities share a tile
  * following the belts (incl. undergrounds and splitters) from each item's
    source reaches exactly that item's consumer belts, and no other item's
  * every inserter picks up from / drops into the right thing, with the right item
  * belts carrying more than their tier can (flow per tile: the smaller of what
    producers upstream supply and consumers downstream take, at planned load).
    Reported; fails only if the layout does not warn that one belt is too few
  * fluids: every pipe network carries one fluid, every used machine port is
    on a network with a source of its fluid (producer port or external input),
    and no unused port is connected (needs fluid-ports.json next to data.json)
  * power: a pole reaches every machine and inserter, and all poles are joined
    (from the layout's own warnings)
  * train stations (FBPG_TRAINS=1, "stations" in the line): rails and stops on
    the 2x2 rail grid, wagons on the rails, inserters wagon -> chest -> belt
    (loading: belt -> chest -> wagon) with the group's item, pumps from wagons
    into pipes, every input fed from a station and every feed reaching its row
  * surface (record "surface", Space Exploration): on a planet no space-only
    machine; in space every entity may be placed in space and stands on
    se-space-platform-scaffold tiles
Usage: python validate.py data.json [--verbose] < lines
"""
import base64, json, sys, zlib, math
from collections import deque

DIRS = {0: (0, -1), 4: (1, 0), 8: (0, 1), 12: (-1, 0)}
UG_MAX = 5  # default; per-tier maxima from fluid-ports.json

data = json.load(open(sys.argv[1], encoding="utf-8"))
verbose = "--verbose" in sys.argv
stats = "--stats" in sys.argv
sizes = {}
beacons = {}
for it in data["items"]:
    n = it["id"].split("-", 1)[1] if it["id"].startswith(("item-", "entity-")) else it["id"]
    if "machine" in it and "size" in it["machine"]:
        sizes[n] = it["machine"]["size"]
    if "beacon" in it and "size" in it["beacon"]:
        sizes[n] = it["beacon"]["size"]
        beacons[n] = it["beacon"]
recipes = {r["id"]: r for r in data["recipes"]}
item_names = {it["id"]: it.get("name", it["id"]) for it in data["items"]}
speeds = {}  # machine -> crafting speed
belt_speed = {}  # belt name -> items/s (both lanes)
# inserter name -> items/s without research; bulk ones and researched stacks are not limited here
inserter_speed = {it["id"].split("-", 1)[1]: it["inserter"]["speed"] / 360 for it in data["items"]
                  if "inserter" in it and it["inserter"].get("category") != "bulk"}
for it in data["items"]:
    n = it["id"].split("-", 1)[1] if it["id"].startswith(("item-", "entity-")) else it["id"]
    if "machine" in it: speeds[n] = it["machine"].get("speed", 1)
    if "belt" in it: belt_speed[n] = it["belt"]["speed"]

def tier_speed(name):
    """items/s of the belt tier an underground or splitter belongs to."""
    for part in ("underground-belt", "splitter"):
        if part in name: name = name.replace(part, "transport-belt")
    return belt_speed.get(name, 15)
import os
_fp = os.path.join(os.path.dirname(sys.argv[1]), "fluid-ports.json")
fports = json.load(open(_fp, encoding="utf-8")) if os.path.exists(_fp) else {"machines": {}, "recipes": {}}

# Burner fuel, as DataProcessor::setBurnerFuel adds it: a recipe only burner machines
# run (heat-powered ones aside) burns fuel per craft like an ingredient.
_fuel = os.environ.get("FBPG_FUEL", "item-solid-fuel")
_fuels = {it["id"]: it["fuel"] for it in data["items"] if isinstance(it.get("fuel"), dict)}
_mach = {it["id"]: it["machine"] for it in data["items"] if "machine" in it}
_heat = set(fports.get("heat_powered", []))
if _fuel in _fuels and _fuels[_fuel].get("value"):
    for r in recipes.values():
        prods = [_mach[m] for m in r.get("producers", [])
                 if m in _mach and m.split("-", 1)[1] not in _heat]
        if not prods or any(m.get("type") != "burner" for m in prods): continue
        best = max(prods, key=lambda m: m.get("speed", 1))
        if not best.get("usage") or _fuels[_fuel].get("category") not in best.get("fuelCategories", []): continue
        r["in"] = dict(r.get("in", {}))
        r["in"][_fuel] = r["in"].get(_fuel, 0) + best["usage"] * r.get("time", 1) / best.get("speed", 1) / (_fuels[_fuel]["value"] * 1000)
# Flare stacks: furnaces that burn one fluid each second (fluid -> {entity: units/s}).
FLARES = {}
for r in recipes.values():
    if r.get("out") or len(r.get("in", {})) != 1 or not next(iter(r["in"])).startswith("fluid-"): continue
    for m in r.get("producers", []):
        if _mach.get(m, {}).get("entityType") == "furnace":
            (f, n), = r["in"].items()
            FLARES.setdefault(m.split("-", 1)[1], {})[f] = n / r.get("time", 1) * _mach[m].get("speed", 1)

def fluid_plan(rec):
    """From the planned stages: fluid by-products per recipe (units/s) that must not share a
    pipe with the fluid's own makers or its supply, and what each recipe takes of a fluid;
    None for records without stages.
    Those the plan needs to cover the demand, and the target itself, may share."""
    if "stages" not in rec: return None
    made, used, by, taken, takes = {}, {}, {}, set(), {}
    for s in rec["stages"]:
        r = recipes.get(s["recipe"])
        if not r: continue
        net = lambda f: r.get("out", {}).get(f, 0) - r.get("in", {}).get(f, 0)
        taken.update(f for f in r.get("in", {}) if f != s["item"])
        if net(s["item"]) <= 0: continue
        crafts = s["rate"] / net(s["item"])  # productivity included
        for f in set(r.get("in", {})) | set(r.get("out", {})):
            if not f.startswith("fluid-"): continue
            if f == s["item"]: made[f] = made.get(f, 0) + s["rate"]
            elif net(f) > 0: by[(s["recipe"], f)] = by.get((s["recipe"], f), 0) + crafts * net(f)
            elif net(f) < 0:
                need = -crafts * net(f) / (1 + max(0, s.get("productivity", 0)))
                used[f] = used.get(f, 0) + need
                takes[(s["recipe"], f)] = takes.get((s["recipe"], f), 0) + need
    products = {s["item"] for s in rec["stages"]} - taken
    return {k: v for k, v in by.items() if k[1] not in products and not (k[1] in made and made[k[1]] < used.get(k[1], 0) * (1 - 1e-6))}, takes

PTG_MAX = fports.get("pipe_to_ground_max", 10)
PTG_MAXES = {fports.get("space_pipe_to_ground", "se-space-pipe-to-ground"): fports.get("space_pipe_to_ground_max", 6)}
PIPE_EXTENT = 320
UG_MAXES = fports.get("underground_max", {})

def boxes_for(machine, recipe_id):
    """The machine's fluid boxes for this recipe: as the game sets them up
    (recipe_boxes: only used boxes, spare ones joined) or the prototype's."""
    rb = fports.get("recipe_boxes", {}).get(machine, {})
    b = rb.get(recipe_id) or (rb.get(recipe_id[:-4]) if recipe_id.endswith("-alt") else None)
    if b is not None: return b, True
    m = fports["machines"].get(machine)
    return (m["boxes"], False) if m else (None, False)

def passes_through(machine, box):
    """Whether the box passes fluid from one connection to another. Plain inputs (outputs)
    do not, and do not connect to each other either."""
    return any(b.get("through") for b in fports["machines"][machine]["boxes"] for c in b["conns"] if c in box["conns"])

def box_fluids(machine, recipe_id):
    """fluid per box index (None if unused), as the game assigns them."""
    m = fports["machines"].get(machine)
    if not m: return None
    boxes, game = boxes_for(machine, recipe_id)
    rp = fports["recipes"].get(recipe_id) or fports["recipes"].get(recipe_id[:-4] if recipe_id.endswith("-alt") else "")
    if rp is None:
        r = recipes.get(recipe_id, {})
        rp = {"in": [strip(k) for k in r.get("in", {}) if k.startswith("fluid-")],
              "out": [strip(k) for k in r.get("out", {}) if k.startswith("fluid-")]}
    res = [None] * len(boxes)
    for lst, types, pins in ((rp["in"], ("input", "input-output"), {} if game else rp.get("in_box", {})),
                             (rp["out"], ("output", "input-output"), {} if game else rp.get("out_box", {}))):
        side = "in" if lst is rp["in"] else "out"
        for f, want in pins.items():
            idx = [i for i, b in enumerate(boxes) if b["type"] in types]
            if want - 1 < len(idx): res[idx[want - 1]] = (side, f)
        for f in lst:
            if f in pins: continue
            done = False
            for pas in (0, 1):
                for i, b in enumerate(boxes):
                    if done or res[i] is not None or b["type"] not in types: continue
                    flt = b.get("filter")
                    if (pas == 0 and flt == f) or (pas == 1 and not flt):
                        res[i] = ("in" if lst is rp["in"] else "out", f); done = True
    return res

def strip(i):
    for p in ("item-", "entity-", "fluid-"):
        if i.startswith(p):
            return i[len(p):]
    return i

POLES = fports.get("poles", {})
ELECTRIC = set(fports.get("electric", [])) | {"pump", "kr-steel-pump"} | set(beacons.keys())

def kind(name):
    if name in POLES: return "pole"
    if name in beacons: return "beacon"
    if name == "straight-rail": return "rail"
    if name == "train-stop": return "stop"
    if name == "display-panel": return "label"
    if name in ("pump", "kr-steel-pump"): return "pump"
    if "pipe-to-ground" in name: return "ptg"
    if name.endswith("pipe") or name == "pipe": return "pipe"
    if "underground-belt" in name: return "ug"
    if "splitter" in name: return "splitter"
    if "transport-belt" in name: return "belt"
    if "inserter" in name or "loader" in name: return "inserter"  # loaders: see below
    if name.endswith("-chest"): return "chest"
    return "machine"

# SE placement rules, as DataProcessor::canPlaceOn (see the comment there for the SE source files).
etype = {strip(it["id"]): it["machine"].get("entityType", "") for it in data["items"] if "machine" in it}
SPACE_OK = {"se-casting-machine", "se-recycling-facility", "se-fuel-refinery", "se-lifesupport-facility",
            "se-delivery-cannon", "se-delivery-cannon-weapon", "se-energy-transmitter-emitter",
            "se-energy-transmitter-injector", "se-big-turbine", "se-compact-beacon", "se-wide-beacon",
            "kr-fuel-refinery", "kr-electrolysis-plant", "kr-matter-plant", "kr-matter-associator", "kr-fusion-reactor",
            "kr-stabilizer-charging-station", "kr-advanced-lab", "kr-singularity-lab", "kr-singularity-beacon",
            "kr-research-server", "kr-quantum-computer", "kr-se-loader", "kr-se-deep-space-loader-black", "recycler"}

boiler_recipe = {}
for _r in recipes.values():
    for _m in _r.get("producers", []):
        _n = strip(_m)
        if etype.get(_n) == "boiler": boiler_recipe.setdefault(_n, _r["id"])

def placeable(name, surface):
    n = name.split("-_-")[0]
    for suf in ("-grounded", "-spaced"):
        if n.endswith(suf): n = n[:-len(suf)]
    if surface != "space":
        return not ((n.startswith("se-space-") and n != "se-space-elevator") or
                    n in ("kr-research-server", "kr-quantum-computer", "se-fluid-burner-generator"))
    if n.startswith(("se-space", "se-deep-space")) or "storage-tank" in n or "valve" in n or n == "beacon" or n in SPACE_OK:
        return True
    if any(p in n for p in ("transport-belt", "underground-belt", "splitter", "loader")) or ("pipe" in n and "heat-pipe" not in n):
        return False
    return etype.get(n, "") not in ("assembling-machine", "furnace", "lab", "beacon", "offshore-pump")

def validate(line):
    rec = json.loads(line)
    if "skip" in rec:
        return rec["target"], "skip", []
    bp = json.loads(zlib.decompress(base64.b64decode(rec["bp"][1:])))["blueprint"]
    ents = bp["entities"]
    problems = []
    tiles = {}
    for e in ents:  # a boiler has no recipe in game: it does the one thing it can
        if "recipe" not in e and etype.get(e["name"]) == "boiler" and e["name"] in boiler_recipe:
            e["recipe"] = boiler_recipe[e["name"]]
    for e in ents:
        k = kind(e["name"]); d = e.get("direction", 0)
        # An unloading loader faces its belt; as an inserter it points at its pickup.
        if "loader" in e["name"] and e.get("type") == "output": d = (d + 8) % 16
        x, y = e["position"]["x"], e["position"]["y"]
        if k == "splitter":
            occ = [(math.floor(x), math.floor(y) - 1), (math.floor(x), math.floor(y))] if d in (4, 12) else \
                  [(math.floor(x) - 1, math.floor(y)), (math.floor(x), math.floor(y))]
        elif k == "pump":  # 1x2 along its direction
            occ = [(math.floor(x - 1), math.floor(y)), (math.floor(x), math.floor(y))] if d in (4, 12) else                   [(math.floor(x), math.floor(y - 1)), (math.floor(x), math.floor(y))]
        elif k in ("rail", "stop"):  # 2x2 on the rail grid
            occ = [(math.floor(x - 1) + i, math.floor(y - 1) + j) for i in range(2) for j in range(2)]
        elif k == "pole":
            sz = POLES[e["name"]]["size"]
            occ = [(math.floor(x - sz / 2) + i, math.floor(y - sz / 2) + j) for i in range(sz) for j in range(sz)]
        elif k in ("machine", "beacon"):
            w, h = sizes.get(e["name"], [3, 3])
            if k == "machine" and d in (4, 12): w, h = h, w
            occ = [(math.floor(x - w / 2) + i, math.floor(y - h / 2) + j) for i in range(w) for j in range(h)]
        else:
            occ = [(math.floor(x), math.floor(y))]
        e["_k"], e["_d"], e["_occ"] = k, d, occ
        for t in occ:
            if t in tiles:
                problems.append(f"overlap at {t}: {tiles[t]['name']} / {e['name']}")
            tiles[t] = e

    surface = rec.get("surface", "planet")
    for n in sorted({e["name"] for e in ents if not placeable(e["name"], surface)}):
        problems.append(f"{n} cannot be placed on surface {surface}")
    if surface == "space":
        floor = {(t["position"]["x"], t["position"]["y"]) for t in bp.get("tiles", []) if t["name"] == "se-space-platform-scaffold"}
        off = [t for t in tiles if t not in floor]
        if off: problems.append(f"{len(off)} entity tiles without scaffolding, e.g. {off[0]}")

    def step(t, d):
        dx, dy = DIRS[d]; return (t[0] + dx, t[1] + dy)

    def accepts(t, d):
        e = tiles.get(t)
        if not e: return False
        if e["_k"] == "belt": return e["_d"] != (d + 8) % 16  # not head-on
        if e["_k"] == "ug": return e.get("type") == "input" and e["_d"] == d
        if e["_k"] == "splitter": return e["_d"] == d
        return False

    def trace(src, item=None):
        seen = set(); q = deque([src])
        while q:
            t = q.popleft()
            if t in seen or t not in tiles: continue
            e = tiles[t]; seen.add(t); d = e["_d"]
            if e["_k"] == "belt":
                n = step(t, d)
                if accepts(n, d): q.append(n)
            elif e["_k"] == "ug" and e.get("type") == "input":
                cur = t
                for _ in range(UG_MAXES.get(e["name"], UG_MAX)):
                    cur = step(cur, d); o = tiles.get(cur)
                    if o and o["_k"] == "ug" and o["_d"] == d and o["name"] == e["name"]:  # the game pairs same-tier ends only
                        if o.get("type") == "output": q.append(cur)
                        break
            elif e["_k"] == "ug":
                n = step(t, d)
                if accepts(n, d): q.append(n)
            elif e["_k"] == "splitter":
                seen.update(e["_occ"]); outs = e["_occ"]
                if item and "filter" in e:  # the item leaves on one side only; the first tile has the smaller x or y
                    left = (item == "item-" + e["filter"]["name"]) == (e["output_priority"] == "left")
                    outs = [outs[0 if left == (d in (0, 4)) else 1]]
                for o in outs:
                    n = step(o, d)
                    if accepts(n, d): q.append(n)
        return seen

    item_at = {}   # tile -> set of items
    all_targets = {}  # tile -> set of items meant to arrive there
    fluid_conns = [c for c in rec["connections"] if c["item"].startswith("fluid-")]
    rec["connections"] = [c for c in rec["connections"] if not c["item"].startswith("fluid-")]
    for c in rec["connections"]:
        for to in c["to"]: all_targets.setdefault(tuple(to), set()).add(c["item"])
    leaks = []  # (item, items meant there, tile): checked once the lane merges are known
    for c in rec["connections"]:
        reach = trace(tuple(c["from"]), c["item"])
        for t in reach: item_at.setdefault(t, set()).add(c["item"])
        for to in c["to"]:
            if tuple(to) not in reach:
                problems.append(f"{c['item']} from {c['from']} never reaches {to}")
        for t, its in all_targets.items():
            if c["item"] not in its and t in reach:
                leaks.append((c["item"], its, t))
    # Lane merges: two items may share belts only downstream of their declared
    # merge tile, which must be fed from both sides and not from behind.
    allowed = {}
    for m in rec.get("merges", []):
        mt = tuple(m["tile"]); pair = frozenset((m["a"], m["b"]))
        e = tiles.get(mt)
        if not e or e["_k"] != "belt" or e["_d"] != 4:
            problems.append(f"merge tile {mt} is not an east belt"); continue
        north, south, west = tiles.get((mt[0], mt[1] - 1)), tiles.get((mt[0], mt[1] + 1)), tiles.get((mt[0] - 1, mt[1]))
        if not north or north["_k"] != "belt" or north["_d"] != 8 or not south or south["_k"] != "belt" or south["_d"] != 0:
            problems.append(f"merge tile {mt} is not side-fed from north and south")
        if west and west["_k"] in ("belt", "ug", "splitter") and west["_d"] == 4:
            problems.append(f"merge tile {mt} is also fed from behind")
        if item_at.get((mt[0], mt[1] - 1)) != {m["a"]} and item_at.get((mt[0], mt[1] - 1)) != {m["b"]} or            item_at.get((mt[0], mt[1] + 1)) not in ({m["a"]}, {m["b"]}) or item_at.get((mt[0], mt[1] - 1)) == item_at.get((mt[0], mt[1] + 1)):
            problems.append(f"merge tile {mt}: sides carry {item_at.get((mt[0], mt[1] - 1))} / {item_at.get((mt[0], mt[1] + 1))}")
        for t in trace(mt): allowed.setdefault(t, set()).add(pair)
    # An item reaching another item's inserter is fine on a merged belt: both
    # lanes feed the same machines, which take both items.
    for item, its, t in leaks:
        if not any(item in pair and its <= pair for pair in allowed.get(t, set())):
            problems.append(f"{item} leaks into {sorted(its)}'s belt at {t}")
    by_at = {}  # by-products share one belt that leaves the layout
    for c in rec["connections"]:
        if c.get("byproduct") or c.get("returned"):
            for t in trace(tuple(c["from"]), c["item"]): by_at.setdefault(t, set()).add(c["item"])
    for t, its in item_at.items():
        if len(its) > 1 and frozenset(its) not in allowed.get(t, set()) and by_at.get(t) != its:
            problems.append(f"belts mix {sorted(its)} at {t}")
    # A solid product nothing takes out stops its machine, and one put on another
    # item's belt stops that belt. An inserter moves its filter's items, or any.
    exits = {}
    for e in ents:
        if e["_k"] != "inserter": continue
        reach = 2 if "long" in e["name"] else 1
        dx, dy = DIRS[e["_d"]]; t = e["_occ"][0]
        src, dst = tiles.get((t[0] + dx * reach, t[1] + dy * reach)), (t[0] - dx * reach, t[1] - dy * reach)
        if not src or src["_k"] != "machine" or dst not in tiles: continue
        exits.setdefault(id(src), []).append((["item-" + f["name"] for f in e.get("filters", [])], e.get("filter_mode") == "blacklist", dst))
    jams = set()
    for e in ents:
        if e["_k"] != "machine" or not e.get("recipe"): continue
        r = recipes.get(e["recipe"], {}); ins, outs = r.get("in", {}), r.get("out", {})
        for it, n in outs.items():
            if not it.startswith("item-"): continue
            ways = [dst for named, black, dst in exits.get(id(e), []) if not named or (it in named) != black]
            if not ways: jams.add(f"{e['recipe']}: nothing takes {it} out of the machine")
            for dst in ways:
                on = item_at.get(dst, set())
                if on and it not in on: jams.add(f"{e['recipe']}: {it} put on the belt of {sorted(on)}")
    problems += sorted(jams)
    # Output columns of the final product (not in any connection): label from inserters below.

    # ---- train stations: wagon tile -> feed
    stations = rec.get("stations", [])
    wagon_at = {}
    for i, st in enumerate(stations):
        for wx, wy, ww, wh in st["wagons"]:
            for i2 in range(ww):
                for j2 in range(wh):
                    t = (wx + i2, wy + j2); wagon_at[t] = i
                    if t not in tiles or tiles[t]["_k"] != "rail": problems.append(f"wagon tile {t} of {st['item']} is not on a rail")
    for e in ents:
        if e["_k"] == "rail":
            t = e["_occ"][0]
            if t[0] % 2 or t[1] % 2 or e["_d"] not in (0, 4): problems.append(f"rail at {t} is off the 2x2 rail grid")
        elif e["_k"] == "stop":  # right of the track in travel direction (East: south of it)
            t = e["_occ"][0]
            if t[0] % 2 or t[1] % 2: problems.append(f"train stop at {t} is off the rail grid")
            rail = tiles.get((t[0], t[1] - 2))
            if e["_d"] != 4 or not rail or rail["_k"] != "rail" or rail["_d"] != 4: problems.append(f"train stop at {t} is not right of an east-bound track")

    # ---- fluids
    parent = {}
    def find(a):
        while parent.setdefault(a, a) != a:
            parent[a] = parent[parent[a]]; a = parent[a]
        return a
    def union(a, b): parent[find(a)] = find(b)
    def pipe_side(t, d):  # does the pipe-like at t connect above ground on side d?
        e = tiles.get(t)
        if not e: return False
        if e["_k"] == "pipe": return True
        if e["_k"] == "ptg": return e["_d"] == d
        return False
    for t, e in tiles.items():
        if e["_k"] not in ("pipe", "ptg"): continue
        find(("t", t))
        for d in (4, 8):  # East and South: each neighbour pair once
            if pipe_side(t, d) and pipe_side(step(t, d), (d + 8) % 16): union(("t", t), ("t", step(t, d)))
        if e["_k"] == "ptg":
            ud = (e["_d"] + 8) % 16; cur = t
            for _ in range(PTG_MAXES.get(e["name"], PTG_MAX)):
                cur = step(cur, ud); o = tiles.get(cur)
                if o and o["_k"] == "ptg" and o["_d"] in (ud, e["_d"]):  # perpendicular ones lie on another axis
                    if o["_d"] == ud: union(("t", t), ("t", cur))
                    break
    # Factorio 2.0: a pipe network (pumps split them; machines too) must fit
    # in a 320x320 box, or it carries no fluid ("pipeline overextended").
    ext = {}
    for t, e in tiles.items():
        if e["_k"] not in ("pipe", "ptg"): continue
        r = find(("t", t)); b = ext.get(r)
        ext[r] = [t[0], t[1], t[0], t[1]] if b is None else [min(b[0], t[0]), min(b[1], t[1]), max(b[2], t[0]), max(b[3], t[1])]
    for r, b in ext.items():
        side = max(b[2] - b[0], b[3] - b[1]) + 1
        if side > PIPE_EXTENT and not any("pump" in w for w in rec["warnings"]): problems.append(f"pipe network from {tuple(b[:2])} to {tuple(b[2:])} spans {side} tiles, over the {PIPE_EXTENT} limit")
    # Pumps pass fluid on (one way): join what is behind to what is in front.
    for e in ents:
        if e["_k"] != "pump": continue
        a, b = sorted(e["_occ"])
        dx, dy = DIRS[e["_d"]]
        back, front = (a, b) if (b[0] - a[0], b[1] - a[1]) == (dx, dy) else (b, a)
        bt, ft = (back[0] - dx, back[1] - dy), (front[0] + dx, front[1] + dy)
        if bt in wagon_at:  # unloads a fluid wagon
            if not stations[wagon_at[bt]]["fluid"]: problems.append(f"pump at {a} pumps from a cargo wagon")
            if not pipe_side(ft, (e["_d"] + 8) % 16): problems.append(f"pump at {a}: no pipe in front")
        elif pipe_side(bt, e["_d"]) and pipe_side(ft, (e["_d"] + 8) % 16): union(("t", bt), ("t", ft))
        elif not pipe_side(bt, e["_d"]) or not pipe_side(ft, (e["_d"] + 8) % 16):
            problems.append(f"pump at {a}: not between two pipes")
    ports = []  # (nodes, (kind, fluid), machine): a node per connection, one for all if the box passes fluid through
    for e in ents:
        if e["_k"] != "machine" or "recipe" not in e: continue
        if e["recipe"] in rec.get("unpiped", []): continue  # declared manual
        bf = box_fluids(e["name"], e["recipe"])
        r = recipes.get(e["recipe"], {})
        uses_fluid = any(k.startswith("fluid-") for k in list(r.get("in", {})) + list(r.get("out", {})))
        if bf is None or not uses_fluid: continue
        m = fports["machines"][e["name"]]
        x, y = e["position"]["x"], e["position"]["y"]
        for i, b in enumerate(boxes_for(e["name"], e["recipe"])[0]):
            thr = passes_through(e["name"], b)
            flow = "both" if thr else (bf[i][0] if bf[i] else b.get("type", "input")[:3].replace("inp", "in"))
            nodes = []
            for ci, (cx, cy, cd) in enumerate(b["conns"]):
                node = ("box", e["entity_number"], i, 0 if thr else ci)
                find(node)
                if node not in nodes: nodes.append(node)
                if e.get("mirror"): cx, cd = -cx, {4: 12, 12: 4}.get(cd, cd)  # mirrored first, then rotated
                for _ in range(e["_d"] // 4): cx, cy, cd = -cy, cx, (cd + 4) % 16
                tile = (math.floor(x + cx), math.floor(y + cy))
                tgt = step(tile, cd)
                if pipe_side(tgt, (cd + 8) % 16): union(node, ("t", tgt))
                o = tiles.get(tgt)
                if o and o["_k"] == "machine" and o is not e and "_ports" in o:
                    for (otile, od, onode, oflow) in o["_ports"]:
                        if otile == tgt and od == (cd + 8) % 16 and (flow != oflow or flow == "both"): union(node, onode)
                e.setdefault("_ports", []).append((tile, cd, node, flow))
            ports.append((nodes, bf[i], e))
    fluids_of = {}
    for nodes, f, e in ports:
        for node in nodes:
            if f: fluids_of.setdefault(find(node), set()).add(f[1])
    for c in fluid_conns:
        if c["external"]:
            if tuple(c["from"]) not in tiles: problems.append(f"external {c['item']} starts at an empty tile {c['from']}"); continue
            fluids_of.setdefault(find(("t", tuple(c["from"]))), set()).add(strip(c["item"]))
    sources = {}
    for nodes, f, e in ports:
        for node in nodes:
            if f and f[0] == "out": sources.setdefault(find(node), set()).add(f[1])
    for c in fluid_conns:
        if c["external"] and tuple(c["from"]) in tiles: sources.setdefault(find(("t", tuple(c["from"]))), set()).add(strip(c["item"]))
    for root, fl in fluids_of.items():
        if len(fl) > 1:
            where = sorted({(e["name"], e["position"]["x"], e["position"]["y"]) for nodes, f, e in ports if f and any(find(n) == root for n in nodes)})
            problems.append(f"pipes mix fluids {sorted(fl)} at {where[:4]}")
    piped = set(t for t, e in tiles.items() if e["_k"] in ("pipe", "ptg"))
    # A by-product needs a way out: flare stacks that burn all of it, or a labelled pipe end.
    # In a pipe that makers or a supply keep full it gets stuck, and its machines stop.
    apart, takes = fluid_plan(rec) or ({}, {})
    if apart:
        count, inflow, eaters, makers, burn = {}, {}, {}, set(), {}
        for nodes, f, e in ports:
            if f: count[(f[0], e["recipe"], "fluid-" + f[1])] = count.get((f[0], e["recipe"], "fluid-" + f[1]), 0) + 1
        for nodes, f, e in ports:
            if not f: continue
            key = (e["recipe"], "fluid-" + f[1])
            for root in {find(n) for n in nodes}:
                if f[0] == "in": eaters[root] = eaters.get(root, 0) + takes.get(key, 0) / count[("in", *key)]
                elif key in apart: inflow.setdefault((root, key[1]), []).append(apart[key] / count[("out", *key)])
                else: makers.add(root)
        for c in fluid_conns:
            if c["external"] and c["to"] and tuple(c["from"]) in tiles: makers.add(find(("t", tuple(c["from"]))))
        for e in ents:
            if e["name"] not in FLARES: continue
            x, y = e["position"]["x"], e["position"]["y"]
            for b in fports["machines"][e["name"]]["boxes"]:
                for cx, cy, cd in b["conns"]:
                    if e.get("mirror"): cx, cd = -cx, {4: 12, 12: 4}.get(cd, cd)
                    for _ in range(e.get("direction", 0) // 4): cx, cy, cd = -cy, cx, (cd + 4) % 16
                    tgt = step((math.floor(x + cx), math.floor(y + cy)), cd)
                    if pipe_side(tgt, (cd + 8) % 16): burn.setdefault(find(("t", tgt)), []).append(e["name"])
        ends = set()  # networks with a label at a pipe
        for e in ents:
            if e["name"] != "display-panel": continue
            for d in DIRS:
                t = step((math.floor(e["position"]["x"]), math.floor(e["position"]["y"])), d)
                if t in piped: ends.add(find(("t", t)))
        pipe_roots = {find(("t", t)) for t in piped}
        for (root, fl), rates in inflow.items():
            rate = sum(rates)
            if root not in pipe_roots: continue  # a spare connection of the box
            if root in makers: problems.append(f"by-product {strip(fl)} shares a pipe that is kept full: its machines will stop")
            elif root in burn:
                can = sum(FLARES[n].get(fl, 0) for n in burn[root])
                if can < rate * (1 - 1e-6): problems.append(f"by-product {strip(fl)}: flare stacks burn {can:.1f}/s of {rate:.1f}/s")
            elif root not in ends and eaters.get(root, 0) < rate * (1 - 1e-6):
                problems.append(f"by-product {strip(fl)} has no way out for {rate - eaters.get(root, 0):.2f}/s of {rate:.2f}/s: its machines will stop")
    for nodes, f, e in ports:
        roots = [find(n) for n in nodes]
        if f is None:
            # unused box: must not touch a network carrying fluid
            for root in (r for r in roots if r in fluids_of): problems.append(f"unused fluid box of {e['name']} at {e['_occ'][0]} is connected to {sorted(fluids_of[root])}")
            continue
        if f[0] == "in" and not any(f[1] in sources.get(root, set()) for root in roots):
            problems.append(f"{e['name']} ({e['recipe']}) at {e['_occ'][0]}: input {f[1]} has no source")
    for st in stations:
        if st["fluid"] and not st["loading"]:
            f, t = tuple(st["from"]), tuple(st["to"])
            if f not in piped or t not in piped or find(("t", f)) != find(("t", t)):
                problems.append(f"station pipe for {st['item']} does not reach its row at {t}")
    # an output port alone on its network counts as 'goes nowhere'
    net_size = {}
    for t in piped: net_size[find(("t", t))] = net_size.get(find(("t", t)), 0) + 1
    for nodes, f, e in ports:
        if f and f[0] == "out" and not any(net_size.get(find(n), 0) for n in nodes):
            problems.append(f"{e['name']} ({e['recipe']}) at {e['_occ'][0]}: output {f[1]} not piped")

    # ---- power: every electric entity inside a pole's supply area, one wired network
    poles = [e for e in ents if e["_k"] == "pole"]
    if ELECTRIC and any(e["name"] in ELECTRIC for e in ents) and not any("Power:" in w for w in rec["warnings"]):
        CELL = 32  # poles bucketed by position; supply areas and entities are far smaller
        grid = {}
        for p in poles:
            grid.setdefault((int(p["position"]["x"] // CELL), int(p["position"]["y"] // CELL)), []).append(
                (p["position"]["x"], p["position"]["y"], POLES[p["name"]]["supply"]))
        for e in ents:
            if e["name"] not in ELECTRIC: continue
            xs = [t[0] for t in e["_occ"]]; ys = [t[1] for t in e["_occ"]]
            x0, x1, y0, y1 = min(xs) + 0.2, max(xs) + 0.8, min(ys) + 0.2, max(ys) + 0.8
            cx, cy = int(x0 // CELL), int(y0 // CELL)
            near = [q for i in (-1, 0, 1) for j in (-1, 0, 1) for q in grid.get((cx + i, cy + j), ())]
            if not any(x0 < px + sp and x1 > px - sp and y0 < py + sp and y1 > py - sp for px, py, sp in near):
                problems.append(f"{e['name']} at {e['_occ'][0]} has no power")
        num = {p["entity_number"]: p for p in poles}
        par = {n: n for n in num}
        def pf(a):
            while par[a] != a: par[a] = par[par[a]]; a = par[a]
            return a
        for a, ca, b, cb in bp.get("wires", []):
            if a not in num or b not in num or ca != 5 or cb != 5:
                problems.append(f"bad wire {a}-{b}"); continue
            pa, pb = num[a], num[b]
            d = math.hypot(pa["position"]["x"] - pb["position"]["x"], pa["position"]["y"] - pb["position"]["y"])
            if d > min(POLES[pa["name"]]["wire"], POLES[pb["name"]]["wire"]) + 1e-9:
                problems.append(f"wire {a}-{b} too long ({d:.1f})")
            par[pf(a)] = pf(b)
        if len({pf(n) for n in num}) > 1:
            problems.append(f"poles form {len({pf(n) for n in num})} separate networks")

    chest_in, chest_out = {}, []  # chest handoffs: what goes in; (inserter, chest, consumer) taking out
    unload_chest, load_chest, chest_to_belt, chest_to_wagon = {}, {}, [], []  # stations
    for e in ents:
        if e["_k"] not in ("inserter",): continue
        reach = 2 if "long" in e["name"] else 1
        dx, dy = DIRS[e["_d"]]
        t = e["_occ"][0]
        pick = (t[0] + dx * reach, t[1] + dy * reach); drop = (t[0] - dx * reach, t[1] - dy * reach)
        pe, de = tiles.get(pick), tiles.get(drop)
        if pick in wagon_at or drop in wagon_at:  # station inserters next to a wagon
            st = stations[wagon_at.get(pick, wagon_at.get(drop))]
            if pick in wagon_at and not st["loading"] and de and de["_k"] == "chest": unload_chest[drop] = st["item"]
            elif drop in wagon_at and st["loading"] and pe and pe["_k"] == "chest": chest_to_wagon.append((t, pick, st["item"]))
            else: problems.append(f"{e['name']} at {t}: wrong way round for a {'loading' if st['loading'] else 'unloading'} station")
            continue
        if not pe or not de:
            problems.append(f"{e['name']} at {t}: nothing at {'pickup' if not pe else 'drop'}"); continue
        if stations and pe["_k"] == "chest" and de["_k"] in ("belt", "ug"):
            chest_to_belt.append((t, pick, drop)); continue
        if stations and pe["_k"] in ("belt", "ug") and de["_k"] == "chest":
            its = item_at.get(pick, set())
            if not its: problems.append(f"loading inserter at {t}: belt at {pick} carries nothing")
            load_chest.setdefault(drop, set()).update(its)
            continue
        if pe["_k"] == "machine" and de["_k"] == "chest":
            r = recipes.get(pe.get("recipe", ""), {})
            chest_in.setdefault(drop, set()).update(r.get("out", {}))
        elif pe["_k"] == "chest" and de["_k"] == "machine":
            chest_out.append((t, pick, de))
        elif pe["_k"] in ("belt", "ug") and de["_k"] == "machine":
            r = recipes.get(de.get("recipe", ""), {})
            ings = set(r.get("in", {}))
            its = item_at.get(pick)
            if not its: problems.append(f"input inserter at {t}: belt at {pick} carries nothing")
            elif not its <= ings: problems.append(f"input inserter at {t}: {sorted(its - ings)} not an ingredient of {de.get('recipe')}")
        elif pe["_k"] == "machine" and de["_k"] == "belt":
            r = recipes.get(pe.get("recipe", ""), {})
            its = item_at.get(drop)
            if its and not its <= set(r.get("out", {})):
                problems.append(f"output inserter at {t}: drops onto {sorted(its)} belt, recipe makes {list(r.get('out', {}))}")
        elif pe["_k"] == "machine" and de["_k"] == "machine":
            pr = recipes.get(pe.get("recipe", ""), {})
            dr = recipes.get(de.get("recipe", ""), {})
            if not (set(pr.get("out", {})) & set(dr.get("in", {}))):
                problems.append(f"direct inserter at {t}: {pe.get('recipe')} makes no ingredient of {de.get('recipe')}")
        else:
            problems.append(f"{e['name']} at {t}: picks from {pe['_k']} and drops into {de['_k']}")
    # A chest must be filled by a machine making an ingredient of the machine it feeds.
    for t, c, de in chest_out:
        ings = set(recipes.get(de.get("recipe", ""), {}).get("in", {}))
        if not chest_in.get(c): problems.append(f"chest at {c}: nothing fills it (inserter at {t})")
        elif not chest_in[c] & ings: problems.append(f"chest at {c}: holds {sorted(chest_in[c])}, {de.get('recipe')} needs none of it")
    for c in chest_in:
        if not any(cc == c for _, cc, _ in chest_out): problems.append(f"chest at {c}: filled but never emptied")
    for t, c, drop in chest_to_belt:  # unloading: the wagon's item onto the group's belt
        it = unload_chest.get(c)
        if it is None: problems.append(f"chest at {c}: not filled from a wagon (inserter at {t})")
        elif item_at.get(drop) != {it}: problems.append(f"unloading inserter at {t}: {it} onto a belt carrying {sorted(item_at.get(drop, ()))}")
    for t, c, item in chest_to_wagon:  # loading: the chest holds the group's item
        its = load_chest.get(c)
        if its != {item}: problems.append(f"loading inserter at {t}: chest at {c} holds {sorted(its or ())}, wagon takes {item}")
    if stations:
        unload_from = {tuple(st["from"]) for st in stations if not st["loading"]}
        for c in rec["connections"] + fluid_conns:
            # a warning names an unrouted input (ASCII only: pipes on Windows mangle the rest)
            ascii_ = lambda t: "".join(ch for ch in t if ord(ch) < 128)
            named = ascii_(f" for {item_names.get(c['item'], c['item'])};")
            fx, fy = c["from"]
            fed = tiles.get((fx - 1, fy))  # fold: imported rows are fed by a transfer from the left
            if fed and fed["_k"] in ("belt", "ug", "pipe", "ptg"): continue
            if c["external"] and tuple(c["from"]) not in unload_from and \
               not any(w.startswith("Train station") and named in ascii_(w) for w in rec["warnings"]):
                problems.append(f"input {c['item']} at {c['from']} is not fed from a station")
        for st in stations:
            if not st["fluid"] and tuple(st["to"]) not in trace(tuple(st["from"])):
                problems.append(f"station belt for {st['item']} from {st['from']} never reaches {st['to']}")
    slow = throughput(tiles, ents, item_at, rec, step, accepts)
    if "tile_loads" in rec:  # layout_check with FBPG_LOADS=1: the C++ port (LoadAnalysis) must agree
        cpp = {(x, y): (f, c) for x, y, f, c in rec["tile_loads"]}
        py = rec["_flow"]
        for n in set(cpp) | set(py):
            if n not in cpp or n not in py:
                problems.append(f"load: belt node {n} only in {'C++' if n in cpp else 'Python'}"); continue
            f, c = cpp[n]; pf, pc = py[n]
            if abs(f - pf) > 1e-6 * max(1, abs(pf)) or abs(c - pc) > 1e-9:
                problems.append(f"load: {n} C++ {f:.6g}/{c:g} vs Python {pf:.6g}/{pc:g}")
        if rec.get("pipe_segments", len(ext)) != len(ext):
            problems.append(f"load: C++ finds {rec['pipe_segments']} pipe segments, Python {len(ext)}")
    if slow and not any("fastest belt" in w for w in rec["warnings"]):
        problems.append("belt over capacity with no warning that the line needs more than one belt can carry")
    # Machines out of every pole's reach stand still, and so does what they feed.
    problems += [w for w in rec["warnings"] if w.startswith(("Power: no room", "Power: could not connect"))]
    return rec["target"], ("ok" if not problems else "FAIL"), problems + [f"slow: {w}" for w in slow] + [f"starved: {w}" for w in rec.get("_starved", [])[:5]] + [f"warning: {w}" for w in rec["warnings"]]


def real_loads(tiles, ents, rec, crafts):
    """Machines that hand their item straight to others make only what those take, and the
    ones of the same recipe on belts make up the rest: id -> share of the average load.
    Also a function giving the most crafts/s a machine's inserters allow."""
    into, outof, links, on_belt = {}, {}, {}, set()
    for e in ents:
        if e["_k"] != "inserter": continue
        reach = 2 if "long" in e["name"] else 1
        dx, dy = DIRS[e["_d"]]; t = e["_occ"][0]
        pe, de = tiles.get((t[0] + dx * reach, t[1] + dy * reach)), tiles.get((t[0] - dx * reach, t[1] - dy * reach))
        if not pe or not de: continue
        rate = inserter_speed.get(e["name"], math.inf) if os.environ.get("FBPG_INSERTER_RESEARCH", "0") == "0" else math.inf
        if de["_k"] == "machine": into.setdefault(id(de), []).append((rate, pe))
        if pe["_k"] == "machine":
            outof[id(pe)] = outof.get(id(pe), 0) + rate
            if de["_k"] == "machine": links.setdefault(id(pe), []).append(de)
            else: on_belt.add(id(pe))
    def reachable(m):
        r = recipes.get(m.get("recipe", ""), {})
        ins, outs = r.get("in", {}), r.get("out", {})
        made = sum(n for i, n in outs.items() if not i.startswith("fluid-"))
        best = outof.get(id(m), math.inf) / made if made else math.inf
        solid = sum(n for i, n in ins.items() if not i.startswith("fluid-"))
        if solid and id(m) in into: best = min(best, sum(rate for rate, _ in into[id(m)]) / solid)
        return best
    run = {}
    for s in reversed(rec.get("stages", [])):
        r, it = recipes.get(s["recipe"], {}), s["item"]
        ms = [e for e in ents if e["_k"] == "machine" and e.get("recipe") == s["recipe"]]
        made = r.get("out", {}).get(it, 0) - r.get("in", {}).get(it, 0)
        if not ms or made <= 0 or it.startswith("fluid-"): continue
        feeds = {}  # consumer -> how many of these machines feed it
        for m in ms:
            for c in links.get(id(m), []):
                if it in recipes.get(c.get("recipe", ""), {}).get("in", {}): feeds[id(c)] = feeds.get(id(c), 0) + 1
        avg = crafts(ms[0]) * made
        if avg <= 0: continue
        given, rest = {}, []
        for m in ms:
            cs = [c for c in links.get(id(m), []) if id(c) in feeds]
            if not cs or id(m) in on_belt: rest.append(m); continue
            given[id(m)] = sum(recipes[c["recipe"]]["in"][it] * crafts(c) * run.get(id(c), 1.0) / feeds[id(c)] for c in cs)
        for m in ms:
            if id(m) in given: run[id(m)] = given[id(m)] / avg
            elif given: run[id(m)] = max(0.0, avg * len(ms) - sum(given.values())) / len(rest) / avg
    return run, reachable


def throughput(tiles, ents, item_at, rec, step, accepts):
    """Belts carrying more than their tier can, in the steady state: items flow
    forward from the producers; a tile carries what flows into it, at most what
    is still wanted downstream of it; a splitter shares what passes it evenly
    between its outputs, an output that wants less (it backs up) leaving the rest
    to the other. What a tile is wanted for is the demand downstream of it less
    what other belts bring in there: found by alternating the two passes, starting
    from all the demand downstream."""
    def nid(t):  # a splitter is one node
        e = tiles[t]
        return tuple(e["_occ"][0]) if e["_k"] == "splitter" else t
    succ, pred = {}, {}
    for t, e in tiles.items():
        if e["_k"] not in ("belt", "ug", "splitter"): continue
        n = nid(t)
        if n in succ: continue
        out = []
        d = e["_d"]
        if e["_k"] == "ug" and e.get("type") == "input":
            cur = t
            for _ in range(UG_MAXES.get(e["name"], UG_MAX)):
                cur = step(cur, d); o = tiles.get(cur)
                if o and o["_k"] == "ug" and o["_d"] == d and o["name"] == e["name"]:
                    if o.get("type") == "output": out.append(cur)
                    break
        else:
            for o in (e["_occ"] if e["_k"] == "splitter" else [t]):
                nx = step(o, d)
                if accepts(nx, d): out.append(nid(nx))
        succ[n] = out
        for m in out: pred.setdefault(m, []).append(n)

    # Machines run only as much as the plan needs: a step needing 0.6
    # machines has one machine at 60%.
    built = {}
    for e in ents:
        if e["_k"] == "machine" and e.get("recipe"): built[e["recipe"]] = built.get(e["recipe"], 0) + 1
    load = rec.get("load", {})
    def crafts(m):  # crafts per second of a machine entity
        r = recipes.get(m.get("recipe", ""), {})
        if not r.get("time"): return 0
        use = min(1.0, load[m["recipe"]] / built[m["recipe"]]) if m["recipe"] in load and built.get(m["recipe"]) else 1.0
        return use * speeds.get(m["name"], 1) / r["time"]
    demand, supply, most = {}, {}, {}  # item -> node -> items/s put in or taken out there; most: machines at full speed
    takers, givers, givers_most = {}, {}, {}
    real, takers_real = {}, {}  # what the machines take at the load they really have
    run, reachable = real_loads(tiles, ents, rec, crafts)
    for e in ents:
        if e["_k"] != "inserter": continue
        reach = 2 if "long" in e["name"] else 1
        dx, dy = DIRS[e["_d"]]; t = e["_occ"][0]
        pick = (t[0] + dx * reach, t[1] + dy * reach); drop = (t[0] - dx * reach, t[1] - dy * reach)
        pe, de = tiles.get(pick), tiles.get(drop)
        if not pe or not de: continue
        if pe["_k"] in ("belt", "ug", "splitter") and de["_k"] == "machine":
            r = recipes.get(de.get("recipe", ""), {})
            ings, outs = r.get("in", {}), r.get("out", {})
            for it in item_at.get(pick, ()):  # net use: some recipes hand part of an ingredient back
                if it in ings:
                    takers.setdefault((id(de), it), []).append((nid(pick), max(0, ings[it] - outs.get(it, 0)) * crafts(de)))
                    takers_real.setdefault((id(de), it), []).append((nid(pick), max(0, ings[it] - outs.get(it, 0)) * crafts(de) * run.get(id(de), 1.0)))
        elif pe["_k"] == "machine" and de["_k"] in ("belt", "ug", "splitter"):
            r = recipes.get(pe.get("recipe", ""), {})
            ings, outs = r.get("in", {}), r.get("out", {})
            for it in item_at.get(drop, ()):
                if it in outs:
                    net = max(0, outs[it] - ings.get(it, 0))
                    givers.setdefault((id(pe), it), []).append((nid(drop), net * crafts(pe)))
                    givers_most.setdefault((id(pe), it), []).append((nid(drop), net * min(speeds.get(pe["name"], 1) / (r.get("time") or 1), reachable(pe))))
    for table, acc in ((takers, demand), (givers, supply), (givers_most, most), (takers_real, real)):
        for (_, it), lst in table.items():  # a machine's rate is shared by its inserters for that item
            for n, rate in lst:
                acc.setdefault(it, {}); acc[it][n] = acc[it].get(n, 0) + rate / len(lst)
    for c in rec["connections"]:
        if c.get("external") and tuple(c["from"]) in tiles and tiles[tuple(c["from"])]["_k"] in ("belt", "ug", "splitter"):
            for acc in (supply, most): acc.setdefault(c["item"], {})[nid(tuple(c["from"]))] = float("inf")

    def accumulate(local, nodes, edges):
        """local[n] plus everything flowing in along edges (within nodes), in topological order."""
        indeg = {n: 0 for n in nodes}
        for n in nodes:
            for m in edges.get(n, []):
                if m in indeg: indeg[m] += 1
        tot = {n: local.get(n, 0) for n in nodes}
        q = deque(n for n in nodes if indeg[n] == 0)
        while q:
            n = q.popleft()
            for m in edges.get(n, []):
                if m not in indeg: continue
                tot[m] += tot[n]; indeg[m] -= 1
                if indeg[m] == 0: q.append(m)
        return tot
    by_item = {}
    for t, its in item_at.items():
        if t in tiles and tiles[t]["_k"] in ("belt", "ug", "splitter"):
            for it in its: by_item.setdefault(it, set()).add(nid(t))
    def steady(local, take, nodes):
        # A belt loop is cut where it closes back into the node items enter it at:
        # items travel forward from where they are put on to where they are taken,
        # and what nobody takes backs up instead of going round again. Depth-first
        # from the nodes nothing feeds, then those with supply, then the rest, each
        # by (x, y); an edge back into a node still being searched closes a loop
        # (LoadAnalysis.cpp does the same).
        allm = {n: sorted(m for m in succ.get(n, []) if m in nodes) for n in nodes}
        fed = {m for ms in allm.values() for m in ms}
        rank = lambda n: (0 if n not in fed else 1 if local.get(n, 0) > 0 else 2, n)
        fwd, back, state = {}, {}, {}
        for r in sorted(nodes, key=rank):
            if state.get(r): continue
            state[r] = 1; stack = [[r, 0]]
            while stack:
                top = stack[-1]; n, k = top
                if k == len(allm[n]): state[n] = 2; stack.pop(); continue
                m = allm[n][k]; top[1] += 1
                st = state.get(m, 0)
                if st == 1: continue  # closes a loop: cut
                fwd.setdefault(n, []).append(m); back.setdefault(m, []).append(n)
                if st == 0: state[m] = 1; stack.append([m, 0])
        indeg = {n: 0 for n in nodes}
        for ms in fwd.values():
            for m in ms: indeg[m] += 1
        order, q = [], deque(n for n in nodes if indeg[n] == 0)
        while q:
            n = q.popleft(); order.append(n)
            for m in fwd.get(n, []):
                indeg[m] -= 1
                if indeg[m] == 0: q.append(m)
        guess = accumulate(take, nodes, back)  # first guess: all the demand downstream
        # The passes run over numbers (places in the order) instead of tiles: they
        # visit every tile up to 50 times.
        at = {n: i for i, n in enumerate(order)}
        nexts = [[at[m] for m in fwd.get(n, [])] for n in order]
        put = [local.get(n, 0) for n in order]
        takes = [take.get(n, 0) for n in order]
        want = [guess[n] for n in order]
        steps = range(len(order))
        for _ in range(50):
            inflow = put[:]
            out = [0] * len(order)
            edge = [()] * len(order)  # what goes to each of nexts
            for i in steps:
                f = inflow[i] if inflow[i] <= want[i] else want[i]
                out[i] = f
                ms = nexts[i]
                if not ms: continue
                rest = f - min(f, takes[i])
                if len(ms) == 1:
                    m = ms[0]
                    give = min(want[m], rest)
                    inflow[m] += give; edge[i] = (give,)
                    continue
                gives = [0] * len(ms)
                nxt = sorted(range(len(ms)), key=lambda k: want[ms[k]])
                for k, j in enumerate(nxt):  # even shares; one wanting less leaves the rest to the others
                    give = min(want[ms[j]], rest / (len(nxt) - k)); rest -= give
                    inflow[ms[j]] += give; gives[j] = give
                edge[i] = gives
            new = [0] * len(order)
            for i in reversed(steps):
                w = 0
                for m, g in zip(nexts[i], edge[i]): w += max(0.0, new[m] - (inflow[m] - g))
                new[i] = takes[i] + w
            done = all(abs(x - y) <= 1e-9 * max(1.0, y) for x, y in zip(new, want))
            want = new
            if done: break
        return dict(zip(order, out))
    # Machines whose belts cannot bring what they need although the producers could
    # make it (a branch before the last producer): the most that can flow from the
    # producers, at full speed, to the machines along the belts' directions. Full
    # belts back up and pass items on, so in time a line gets there.
    def unmet(give, take, nodes):
        left = {n: r for n, r in give.items() if n in nodes}
        used = {}  # (n, m) -> flow
        rest = {}
        fwd, back = {}, {}
        for n in nodes:
            fwd[n] = {m for m in succ.get(n, []) if m in nodes}
            for m in fwd[n]: back.setdefault(m, []).append(n)
        # Belts have no limit here, so a tile with one way in and one way out where
        # nothing is put on or taken off changes nothing: leave those out, or the search
        # walks every tile of a large layout again and again.
        through = {n for n in nodes if n not in give and n not in take and len(fwd[n]) == 1 and len(back.get(n, ())) == 1}
        links, back = {}, {}
        for n in nodes:
            if n in through: continue
            links[n] = set()
            for m in fwd[n]:
                while m in through: m, = fwd[m]
                if m != n: links[n].add(m)
            for m in links[n]: back.setdefault(m, []).append(n)
        for n in sorted(take):
            if n not in nodes: continue
            need = take[n]
            more = True
            while need > 1e-6 and more:  # search upstream from the machine for spare supply
                came, q, more = {n: None}, deque([n]), False
                while q and need > 1e-6:
                    m = q.popleft()
                    if left.get(m, 0) > 1e-9:
                        path, k = [], m
                        while came[k] is not None: path.append((k, came[k])); k = came[k]
                        amt = min(need, left[m])
                        for a, b in path:
                            if b not in links[a]: amt = min(amt, used[(b, a)])
                        if amt > 1e-9:  # else an earlier find of this search used up the way
                            for a, b in path:
                                if b in links[a]: used[(a, b)] = used.get((a, b), 0) + amt
                                else: used[(b, a)] -= amt
                            left[m] -= amt; need -= amt; more = True
                    for p in back.get(m, ()):
                        if p not in came: came[p] = m; q.append(p)
                    for p in links[m]:  # take back what m sent on to p
                        if p not in came and used.get((m, p), 0) > 1e-9: came[p] = m; q.append(p)
            if need > 0.05 * take[n]: rest[n] = need
        return rest
    rec["_starved"] = []
    for it, nodes in by_item.items():
        take = real.get(it, {})
        if not take or not most.get(it): continue
        for n, r in sorted(unmet(most[it], take, nodes).items()):
            rec["_starved"].append(f"{it} at {n}: gets ~{take[n] - r:.2f}/s, needs {take[n]:.2f}/s")
    flow = {}
    for it, nodes in by_item.items():
        f = steady(supply.get(it, {}), demand.get(it, {}), nodes)
        for n in nodes: flow[n] = flow.get(n, 0) + f.get(n, 0)
    slow = []
    rec["_flow"] = {}  # node -> (flow, capacity), compared with the C++ loads
    for n, f in flow.items():
        e = tiles[n]
        cap = tier_speed(e["name"]) * (2 if e["_k"] == "splitter" else 1)
        rec["_flow"][n] = (f, cap)
        if f > cap * 1.001: slow.append((f / cap, n, e["name"], f, cap))
    slow.sort(reverse=True)
    return [f"{name} at {n} ({', '.join(sorted(item_at.get(n, ())))}) carries ~{f:.1f}/s, holds {cap:g}/s"
            for _, n, name, f, cap in slow[:5]] +            ([f"... {len(slow) - 5} more tiles over capacity"] if len(slow) > 5 else [])

def size_stats(line):
    rec = json.loads(line)
    if "bp" not in rec: return None
    ents = json.loads(zlib.decompress(base64.b64decode(rec["bp"][1:])))["blueprint"]["entities"]
    xs = [e["position"]["x"] for e in ents]; ys = [e["position"]["y"] for e in ents]
    h = max(ys) - min(ys) + 1
    return (max(xs) - min(xs) + 1) * h, h, len(ents)

def work(line):
    out = validate(line)
    return out + ((size_stats(line) if stats else None),)

if __name__ == "__main__":
    # Layouts are checked in parallel (--jobs N, default: all cores); results
    # keep input order. --stats adds total area / max height / entity count.
    import multiprocessing
    jobs = multiprocessing.cpu_count()
    for i, a in enumerate(sys.argv):
        if a == "--jobs" and i + 1 < len(sys.argv): jobs = int(sys.argv[i + 1])
    lines = [l.strip() for l in sys.stdin if l.strip()]
    counts = {"ok": 0, "FAIL": 0, "skip": 0}
    fails = []
    slow_layouts = []  # belts over capacity (reported, not failed)
    starved_layouts = []  # machines their belt cannot supply (reported, not failed)
    area = maxh = ents = n = 0
    # Biggest layouts first so no worker is left with a huge one at the end;
    # results are put back in input order.
    order = sorted(range(len(lines)), key=lambda i: -len(lines[i]))
    results = [None] * len(lines)
    with multiprocessing.Pool(jobs) as pool:
        for i, res in zip(order, pool.imap(work, [lines[i] for i in order], chunksize=1)):
            results[i] = res
    if True:
        for target, status, notes, st in results:
            counts[status] += 1
            if status == "FAIL": fails.append((target, notes))
            if any(n_.startswith("slow:") for n_ in notes): slow_layouts.append(target)
            if any(n_.startswith("starved:") for n_ in notes): starved_layouts.append(target)
            if st:
                area += st[0]; maxh = max(maxh, st[1]); ents += st[2]; n += 1
            if verbose:
                print(target, status); [print("   ", n_) for n_ in notes]
    print(counts)
    print(f"slow belts in {len(slow_layouts)} layouts")
    print(f"starved machines in {len(starved_layouts)} layouts")
    if stats: print(f"layouts {n} area {int(area)} max height {maxh} entities {ents}")
    for target, notes in fails[:15]:
        print("FAIL", target); [print("   ", n_) for n_ in [n_ for n_ in notes if not n_.startswith("warning")][:6]]
    sys.exit(1 if fails else 0)

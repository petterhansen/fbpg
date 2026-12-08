"""Validate generated production-line blueprints.

Reads JSON lines from check.exe (stdin), decodes each blueprint and checks:
  * no two entities share a tile
  * following the belts (incl. undergrounds and splitters) from each item's
    source reaches exactly that item's consumer belts, and no other item's
  * every inserter picks up from / drops into the right thing, with the right item
Usage: python validate.py data.json [--verbose] < lines
"""
import base64, json, sys, zlib, math
from collections import deque

DIRS = {0: (0, -1), 4: (1, 0), 8: (0, 1), 12: (-1, 0)}
UG_MAX = 5  # yellow underground: up to 4 tiles between ends

data = json.load(open(sys.argv[1], encoding="utf-8"))
verbose = "--verbose" in sys.argv
sizes = {}
for it in data["items"]:
    if "machine" in it and "size" in it["machine"]:
        sizes[it["id"].split("-", 1)[1] if it["id"].startswith(("item-", "entity-")) else it["id"]] = it["machine"]["size"]
recipes = {r["id"]: r for r in data["recipes"]}

def strip(i):
    for p in ("item-", "entity-", "fluid-"):
        if i.startswith(p):
            return i[len(p):]
    return i

def kind(name):
    if "underground-belt" in name: return "ug"
    if "splitter" in name: return "splitter"
    if "transport-belt" in name: return "belt"
    if "inserter" in name: return "inserter"
    return "machine"

def validate(line):
    rec = json.loads(line)
    if "skip" in rec:
        return rec["target"], "skip", []
    bp = json.loads(zlib.decompress(base64.b64decode(rec["bp"][1:])))["blueprint"]
    ents = bp["entities"]
    problems = []
    tiles = {}
    for e in ents:
        k = kind(e["name"]); d = e.get("direction", 0)
        x, y = e["position"]["x"], e["position"]["y"]
        if k == "splitter":
            occ = [(math.floor(x), math.floor(y) - 1), (math.floor(x), math.floor(y))] if d in (4, 12) else \
                  [(math.floor(x) - 1, math.floor(y)), (math.floor(x), math.floor(y))]
        elif k == "machine":
            w, h = sizes.get(e["name"], [3, 3])
            occ = [(math.floor(x - w / 2) + i, math.floor(y - h / 2) + j) for i in range(w) for j in range(h)]
        else:
            occ = [(math.floor(x), math.floor(y))]
        e["_k"], e["_d"], e["_occ"] = k, d, occ
        for t in occ:
            if t in tiles:
                problems.append(f"overlap at {t}: {tiles[t]['name']} / {e['name']}")
            tiles[t] = e

    def step(t, d):
        dx, dy = DIRS[d]; return (t[0] + dx, t[1] + dy)

    def accepts(t, d):
        e = tiles.get(t)
        if not e: return False
        if e["_k"] == "belt": return e["_d"] != (d + 8) % 16  # not head-on
        if e["_k"] == "ug": return e.get("type") == "input" and e["_d"] == d
        if e["_k"] == "splitter": return e["_d"] == d
        return False

    def trace(src):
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
                for _ in range(UG_MAX):
                    cur = step(cur, d); o = tiles.get(cur)
                    if o and o["_k"] == "ug" and o["_d"] == d:
                        if o.get("type") == "output": q.append(cur)
                        break
            elif e["_k"] == "ug":
                n = step(t, d)
                if accepts(n, d): q.append(n)
            elif e["_k"] == "splitter":
                for o in e["_occ"]:
                    seen.add(o)
                    n = step(o, d)
                    if accepts(n, d): q.append(n)
        return seen

    item_at = {}   # tile -> set of items
    all_targets = {}  # tile -> set of items meant to arrive there
    for c in rec["connections"]:
        for to in c["to"]: all_targets.setdefault(tuple(to), set()).add(c["item"])
    for c in rec["connections"]:
        reach = trace(tuple(c["from"]))
        for t in reach: item_at.setdefault(t, set()).add(c["item"])
        for to in c["to"]:
            if tuple(to) not in reach:
                problems.append(f"{c['item']} from {c['from']} never reaches {to}")
        for t, its in all_targets.items():
            if c["item"] not in its and t in reach:
                problems.append(f"{c['item']} leaks into {sorted(its)}'s belt at {t}")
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
    for t, its in item_at.items():
        if len(its) > 1 and frozenset(its) not in allowed.get(t, set()):
            problems.append(f"belts mix {sorted(its)} at {t}")
    # Output columns of the final product (not in any connection): label from inserters below.

    for e in ents:
        if e["_k"] != "inserter": continue
        reach = 2 if "long" in e["name"] else 1
        dx, dy = DIRS[e["_d"]]
        t = e["_occ"][0]
        pick = (t[0] + dx * reach, t[1] + dy * reach); drop = (t[0] - dx * reach, t[1] - dy * reach)
        pe, de = tiles.get(pick), tiles.get(drop)
        if not pe or not de:
            problems.append(f"{e['name']} at {t}: nothing at {'pickup' if not pe else 'drop'}"); continue
        if pe["_k"] == "belt" and de["_k"] == "machine":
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
        else:
            problems.append(f"{e['name']} at {t}: picks from {pe['_k']} and drops into {de['_k']}")
    return rec["target"], ("ok" if not problems else "FAIL"), problems + [f"warning: {w}" for w in rec["warnings"]]

counts = {"ok": 0, "FAIL": 0, "skip": 0}
fails = []
for line in sys.stdin:
    line = line.strip()
    if not line: continue
    target, status, notes = validate(line)
    counts[status] += 1
    if status == "FAIL": fails.append((target, notes))
    if verbose:
        print(target, status); [print("   ", n) for n in notes]
print(counts)
for target, notes in fails[:15]:
    print("FAIL", target); [print("   ", n) for n in [n for n in notes if not n.startswith("warning")][:6]]

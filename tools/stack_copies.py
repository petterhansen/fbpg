"""Stack copies of tileable (mode 5) blueprints the way a player would.

    layout_check.exe TARGET... | python tools/stack_copies.py N | python tools/validate_layout.py game-json/data.json

Reads layout_check records, puts N copies one tile height below each other and writes
them as one layout: inputs enter the first copy only, as many as asked for but never
more than the badge allows. N = max stacks what the badge claims (at most 6).
Layouts that are not tileable are left out.
"""
import base64, copy, json, math, os, re, sys, zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DATA_DIR = os.environ.get("FBPG_DATA_DIR") or os.path.join(ROOT, "game-json")
POLES = json.load(open(os.path.join(DATA_DIR, "fluid-ports.json"), encoding="utf-8"))["poles"]


def decode(code): return json.loads(zlib.decompress(base64.b64decode(code[1:])))
def encode(data): return "0" + base64.b64encode(zlib.compress(json.dumps(data).encode(), 1)).decode()


def claimed(rec):
    m = re.search(r"max (\d+)", rec.get("badge", ""))
    return int(m.group(1)) if m else 0


def stack(rec, want):
    if not rec.get("bp") or not claimed(rec): return None
    data = decode(rec["bp"]); bp = data["blueprint"]
    h = bp.pop("snap-to-grid")["y"]; bp.pop("absolute-snapping", None)
    n = min(claimed(rec), 6 if want == "max" else int(want))
    ents, wires = bp["entities"], bp.get("wires", [])
    bp["entities"], bp["wires"] = [], []
    out = dict(rec, connections=[], merges=[], copies=n)
    out["load"] = {k: v * n for k, v in rec["load"].items()}
    first = {}  # inputs by the tile where they enter: later copies only add what they feed
    top = max(e["entity_number"] for e in ents)
    poles = [e for e in ents if e["name"] in POLES]
    for i in range(n):
        for e in ents:
            e = copy.deepcopy(e); e["entity_number"] += i * top; e["position"]["y"] += i * h
            bp["entities"].append(e)
        bp["wires"] += [[a + i * top, b, c + i * top, d] for a, b, c, d in wires]
        if i:  # the game wires a new copy to the poles of the one above it (measured)
            pairs = [(math.dist((a["position"]["x"], a["position"]["y"]), (b["position"]["x"], b["position"]["y"] + h)), a, b)
                     for a in poles for b in poles]
            d, a, b = min(pairs, key=lambda p: p[0])
            if d <= min(POLES[a["name"]]["wire"], POLES[b["name"]]["wire"]):
                bp["wires"].append([a["entity_number"] + (i - 1) * top, 5, b["entity_number"] + i * top, 5])
        for m in rec["merges"]: out["merges"].append(dict(m, tile=[m["tile"][0], m["tile"][1] + i * h]))
        for c in rec["connections"]:
            to = [[x, y + i * h] for x, y in c["to"]]
            key = (c["item"], *c["from"])
            if c["external"] and i: first[key]["to"] += to; continue
            c = dict(c, to=to, **{"from": [c["from"][0], c["from"][1] + i * h]})
            if c["external"]:
                if key in first: first[key]["to"] += to; continue
                first[key] = c
            out["connections"].append(c)
    out["bp"] = encode(data)
    return out


if __name__ == "__main__":
    want = sys.argv[1] if len(sys.argv) > 1 else "2"
    sys.stdin.reconfigure(encoding="utf-8", errors="replace")
    for line in sys.stdin:
        r = stack(json.loads(line), want) if line.strip() else None
        if r: print(json.dumps(r))

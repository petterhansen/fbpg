"""Ask the game which fluid box each recipe's fluids go to, per machine.

    python tools/ingame_fluidbox_probe.py out.json

Runs the fluidbox-probe mod in the same separate Factorio setup as
ingame_test.py (tools/ingame/run) and copies its result to out.json:
[{machine, recipe, boxes: [{slot, index, type, filter}]}], index being the
fluid box's position in the machine's prototype (1-based).
"""
import json, os, shutil, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ingame_test as T

T.TEST_MOD = os.path.join(T.HERE, "fluidbox-probe")
cfg, mgs, _ = T.prepare_run_dir({}, [])
save = os.path.join(T.RUN, "saves", "fbpg-probe.zip")
os.makedirs(os.path.dirname(save), exist_ok=True)
if os.path.exists(save): os.remove(save)
res = os.path.join(T.RUN, "script-output", "fbpg-fluidboxes.json")
if os.path.exists(res): os.remove(res)
p, _ = T.factorio(cfg, ["--create", save, "--map-gen-settings", mgs], 900, "probe-create.log")
p, _ = T.factorio(cfg, ["--benchmark", save, "--benchmark-ticks", "5", "--benchmark-runs", "1"], 900, "probe-run.log")
if not os.path.exists(res): sys.exit("no result; see tools/ingame/run/probe-run.log")
shutil.copy(res, sys.argv[1])
print(len(json.load(open(res, encoding="utf-8"))), "machine/recipe pairs")

# Store as fluid-ports.json "recipe_boxes": machine -> recipe -> boxes, in the
# machines[...].boxes form (connections relative to the centre, facing North,
# 16-way direction out of the machine). Factorio gives a recipe only the boxes
# it uses and joins spare input (output) boxes into one, so these replace the
# prototype's boxes for that recipe.
import itertools
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FP = os.path.join(ROOT, "game-json", "fluid-ports.json")
fp = json.load(open(FP, encoding="utf-8"))
probe = json.load(open(res, encoding="utf-8"))
out, skipped = {}, 0
for r in probe:
    m = fp["machines"].get(r["machine"])
    if not m: continue
    proto = {(c[0], c[1]): c[2] for b in m["boxes"] for c in b["conns"]}
    pos = [(c[0], c[1]) for b in r["boxes"] for c in (b["conns"] or [])]
    off = next(((ox, oy) for ox, oy in itertools.product((0, 0.5, -0.5), repeat=2)
                if all((p[0] - ox, p[1] - oy) in proto for p in pos)), None)
    if off is None: skipped += 1; continue
    boxes = []
    for b in r["boxes"]:
        num = lambda v: int(v) if float(v).is_integer() else v
        conns = [[num(c[0] - off[0]), num(c[1] - off[1]), proto[(c[0] - off[0], c[1] - off[1])]] for c in (b["conns"] or [])]
        kinds = {c[2] for c in (b["conns"] or [])}
        boxes.append({"type": kinds.pop() if len(kinds) == 1 else "input-output", "filter": b["filter"], "conns": conns})
    out.setdefault(r["machine"], {})[r["recipe"]] = boxes
fp["recipe_boxes"] = out
json.dump(fp, open(FP, "w", encoding="utf-8"), separators=(",", ":"))
print(sum(len(v) for v in out.values()), "recipe box sets written to", FP, "; unmatched", skipped)

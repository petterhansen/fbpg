"""Ask the game which resources generate on Nauvis.

    python tools/ingame_resource_probe.py

Runs the resource-probe mod in the same separate Factorio setup as
ingame_test.py (tools/ingame/run), on a map with default map generation, and
stores in game-json/fluid-ports.json:

  "nauvis_resources":  resources that generate on Nauvis
  "resource_products": every item or fluid mined from a resource entity
  "offworld_items":    the ones mined only from resources Nauvis does not
                       have (methane ice, vulcanite, ...), including other
                       planets' core fragments

The planner takes resource products as raw inputs (data.json has drill
recipes only for some of them; for the rest it lists only AAI mining depot
recipes, one drone for 65535 ore, which would make them look free), and
costs offworld items like imports on a planet surface, so a local route
wins whenever there is one.
"""
import json, os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ingame_test as T

T.TEST_MOD = os.path.join(T.HERE, "resource-probe")
cfg, _, _ = T.prepare_run_dir({}, [])
mgs = os.path.join(T.RUN, "map-gen-settings-default.json")
json.dump({}, open(mgs, "w"))  # default map generation: every resource as on a new Nauvis
save = os.path.join(T.RUN, "saves", "fbpg-resource-probe.zip")
os.makedirs(os.path.dirname(save), exist_ok=True)
if os.path.exists(save): os.remove(save)
res = os.path.join(T.RUN, "script-output", "fbpg-resources.json")
if os.path.exists(res): os.remove(res)
T.factorio(cfg, ["--create", save, "--map-gen-settings", mgs], 900, "resource-probe-create.log")
T.factorio(cfg, ["--benchmark", save, "--benchmark-ticks", "10", "--benchmark-runs", "1"], 900, "resource-probe-run.log")
if not os.path.exists(res): sys.exit("no result; see tools/ingame/run/resource-probe-run.log")
probe = json.load(open(res, encoding="utf-8"))
for f in (res, save, mgs): os.remove(f)

nauvis = set(probe["nauvis_autoplace"])
fragment = probe.get("nauvis_core_fragment")
local, offworld = set(), set()
for r in probe["resources"]:
    if r["category"] == "se-core-mining":
        here = fragment is not None and any(p == "item-" + fragment for p in r["products"])
    else:
        here = r["name"] in nauvis
    (local if here else offworld).update(r["products"])
offworld -= local  # mined somewhere on Nauvis as well

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FP = os.path.join(ROOT, "game-json", "fluid-ports.json")
fp = json.load(open(FP, encoding="utf-8"))
fp["nauvis_resources"] = sorted(r["name"] for r in probe["resources"] if r["name"] in nauvis)
fp["resource_products"] = sorted(local | offworld)
fp["offworld_items"] = sorted(offworld)
json.dump(fp, open(FP, "w", encoding="utf-8"), separators=(",", ":"))
print("Nauvis:", ", ".join(fp["nauvis_resources"]))
print("offworld:", ", ".join(fp["offworld_items"]))

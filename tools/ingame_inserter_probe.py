"""Measure inserter throughput (items/s) in the real game, per set-up and
inserter capacity research level, to check the layouts' inserter rates.

    python tools/ingame_inserter_probe.py [LEVEL ...]     (default 0 2 7)

Set-ups: chest to chest, backed-up full belt (both lanes) to chest, backed-up
one-lane belt to chest, chest onto a moving belt. Iron plates, yellow belts
(so a lane caps belt pickups at 7.5/s). Runs in the same separate Factorio
setup as ingame_test.py (tools/ingame/run).

Measured (game 2.1.25, K2 2.1.4), research 0 / 2, chest to chest:
inserter 0.92 / 1.80, long-handed 1.20 / 2.37, fast 2.80 / 5.00 -- the
layouts' speed/360 x (1 + capacity bonus) within ~5%; belt set-ups within ~10%.
"""
import json, os, shutil, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ingame_test as T

SRC = os.path.join(T.HERE, "inserter-probe")
GEN = os.path.join(T.RUN, "inserter-probe-gen")  # the mod with the level filled in
CASES = ["chest>chest", "belt2>chest", "belt1>chest", "chest>belt"]

def run(level):
    shutil.rmtree(GEN, ignore_errors=True)
    os.makedirs(GEN)
    shutil.copy(os.path.join(SRC, "info.json"), GEN)
    tmpl = open(os.path.join(SRC, "control.lua.in"), encoding="utf-8").read()
    open(os.path.join(GEN, "control.lua"), "w", encoding="utf-8").write(tmpl.replace("__LEVEL__", str(level)))
    T.TEST_MOD = GEN
    cfg, mgs, _ = T.prepare_run_dir({}, [])
    save = os.path.join(T.RUN, "saves", "fbpg-probe.zip")
    os.makedirs(os.path.dirname(save), exist_ok=True)
    if os.path.exists(save): os.remove(save)
    res = os.path.join(T.RUN, "script-output", f"fbpg-inserter-{level}.json")
    if os.path.exists(res): os.remove(res)
    T.factorio(cfg, ["--create", save, "--map-gen-settings", mgs], 900, "probe-create.log")
    T.factorio(cfg, ["--benchmark", save, "--benchmark-ticks", "4510", "--benchmark-runs", "1"], 900, "probe-run.log")
    if not os.path.exists(res): sys.exit("no result; see tools/ingame/run/probe-run.log")
    return json.load(open(res, encoding="utf-8"))

for level in [int(a) for a in sys.argv[1:]] or [0, 2, 7]:
    r = run(level)
    print(f"== research {level}" + (f"  (WARNING: {r['unpowered_samples']} unpowered samples)" if r.get("unpowered_samples") else ""))
    tab = {}
    for g in r["rigs"]:
        tab.setdefault(g["kind"], {})[g["case"]] = f"{g['rate']:.2f}" + ("" if g["aimed"] else "?")
    print("  %-26s" % "" + "".join("%13s" % c for c in CASES))
    for k, v in tab.items(): print("  %-26s" % k + "".join("%13s" % v.get(c, "-") for c in CASES))

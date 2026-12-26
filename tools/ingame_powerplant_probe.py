"""Build a generated power plant in real Factorio and measure its output.

    python tools/ingame_powerplant_probe.py nuclear 500 [--minutes 20] [--json out.json]

Types: steam, nuclear, solar, gas, biomethanol. Uses the
same separate Factorio setup as ingame_test.py. FBPG_INGAME_RUN picks another
run folder, so several can run side by side.
"""
import argparse, json, math, os, subprocess, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ingame_test as T

TYPES = ["steam", "nuclear", "solar", "gas", "biomethanol"]
ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument("type", choices=TYPES)
ap.add_argument("mw", type=float)
ap.add_argument("--minutes", type=int, default=20)
ap.add_argument("--load", type=float, help="consumers of this many MW instead of taking all it makes")
ap.add_argument("--warm", type=float, help="start reactors, heat pipes and exchangers at this temperature")
ap.add_argument("--vanilla", action="store_true", help="without mods; FBPG_DATA_DIR must hold vanilla data")
ap.add_argument("--json")
a = ap.parse_args()
if a.vanilla: T.resolve_mods = lambda extra: {}

env = dict(os.environ, PATH=T.QT_BIN + os.pathsep + os.environ.get("PATH", ""))
rec = json.loads(subprocess.run([T.EXE, "--power", str(TYPES.index(a.type)), str(a.mw)], capture_output=True, text=True,
                                encoding="utf-8", env=env, check=True).stdout)
if rec.get("error"): sys.exit(rec["error"])
xs = [e["x"] for e in rec["entities"]]; ys = [e["y"] for e in rec["entities"]]
half = int(max(max(xs) - min(xs), max(ys) - min(ys)) / 2) + 32
job = {"blueprint": rec["bp"], "half": half, "ticks": a.minutes * 3600 + 10}
rest = [e for e in rec["entities"] if e["name"] != "offshore-pump"]  # pumps are placed from the first of these
left, top = min(e["x"] for e in rest), min(e["y"] for e in rest)
job["pumps"] = [{"x": e["x"] - left, "y": e["y"] - top, "dir": e["dir"]} for e in rec["entities"] if e["name"] == "offshore-pump"]
if a.warm: job["warm"] = a.warm
if a.load: job["load"] = a.load


T.TEST_MOD = os.path.join(T.HERE, "powerplant-probe")
cfg, mgs, _ = T.prepare_run_dir(job, [])
save = os.path.join(T.RUN, "saves", "fbpg-powerplant.zip")
res = os.path.join(T.RUN, "script-output", "fbpg-powerplant.json")
os.makedirs(os.path.dirname(save), exist_ok=True)
for f in (save, res):
    if os.path.exists(f): os.remove(f)
p, _ = T.factorio(cfg, ["--create", save, "--map-gen-settings", mgs], 900, "power-create.log")
p, _ = T.factorio(cfg, ["--benchmark", save, "--benchmark-ticks", str(job["ticks"] + 5), "--benchmark-runs", "1"], 3600, "power-run.log")
if not os.path.exists(res): sys.exit("no result; see power-run.log in " + T.RUN + "\n" + "\n".join(p.stdout.splitlines()[-12:]))
r = json.load(open(res, encoding="utf-8"))
if a.json: json.dump(r, open(a.json, "w"), indent=1)
net, gross = r["net"] or [0], r["gross"] or [0]
print(f"{a.type} {a.mw:g} MW: promised {rec['mw']:.1f}, net {net[-1]:.1f} MW ({net[-1] / max(rec['mw'], 1e-9):.0%}), generators {gross[-1]:.1f} MW; "
      f"import {r['import']}, {r['built']}/{len(rec['entities'])} built, {r['networks']} network(s), overlaps {rec['overlaps']}, {max(xs) - min(xs) + 1:.0f}x{max(ys) - min(ys) + 1:.0f}")
print("  net by minute:", " ".join(f"{x:.0f}" for x in net))
if a.load: print("  generators:", " ".join(f"{x:.0f}" for x in gross))
if r["uses"]: print("  MW used:", " ".join(f"{k} {v:.3f}" for k, v in sorted(r["uses"].items(), key=lambda x: -x[1]) if v > 0.001))
if r["heat"]: print("  reactor degrees (now/hottest) and used cells:", " ".join(f"{h[0]}/{h[1]}/{h[2]}" for h in r["heat"]))
print("  status:", r["status"])
if r["failed"]: print("  not built:", r["failed"][:6])
for w in rec["warnings"]: print("  warning:", w)

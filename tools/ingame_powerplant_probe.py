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
ap.add_argument("--json")
a = ap.parse_args()

env = dict(os.environ, PATH=T.QT_BIN + os.pathsep + os.environ.get("PATH", ""))
rec = json.loads(subprocess.run([T.EXE, "--power", str(TYPES.index(a.type)), str(a.mw)], capture_output=True, text=True,
                                encoding="utf-8", env=env, check=True).stdout)
if rec.get("error"): sys.exit(rec["error"])
xs = [e["x"] for e in rec["entities"]]; ys = [e["y"] for e in rec["entities"]]
dx, dy = -2 * round((min(xs) + max(xs)) / 4), -2 * round((min(ys) + max(ys)) / 4)
half = int(max(max(xs) - min(xs), max(ys) - min(ys)) / 2) + 24
job = {"entities": rec["entities"], "dx": dx, "dy": dy, "half": half, "ticks": a.minutes * 3600 + 10}

if a.type == "gas": job["gas"] = [0.5, 5.5]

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
mw = r["mw_by_minute"] or [0]
print(f"{a.type} {a.mw:g} MW: promised {rec['mw']:.1f}, made {mw[-1]:.1f} MW ({mw[-1] / max(rec['mw'], 1e-9):.0%}); "
      f"{r['built']}/{len(rec['entities'])} built, {r['networks']} network(s), overlaps {rec['overlaps']}")
print("  by minute:", " ".join(f"{x:.0f}" for x in mw))
print("  status:", r["status"])
if r["failed"]: print("  not built:", r["failed"][:6])
for w in rec["warnings"]: print("  warning:", w)

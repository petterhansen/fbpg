"""Measure many targets in real Factorio and compare them with an earlier batch.

    python tools/ingame_batch.py                        # tools/ingame_targets.txt, modes 4 and 5
    python tools/ingame_batch.py --modes 5 --jobs 2     # one mode, two games at a time
    python tools/ingame_batch.py --only 10              # an even pick of 10 targets
    python tools/ingame_batch.py --out DIR/run.json     # keep going there after an interruption
    python tools/ingame_batch.py --update-baseline      # accept what was measured

The static validator cannot see every throughput fault; this does, at about one
to five minutes per target and game. A line fills its belts first, slowly when its
rate is low: one that is short after --warmup is measured again after --long, and
only that counts. Each target runs through ingame_test.py in
one of --jobs run folders (tools/ingame/run/batch1, ...). layout_check.exe is copied
first, so a rebuild during a long batch does not mix two builds.

Results are written after every target: delivered / made in percent of the plan.
A target already in --out is not run again. Compared with tools/ingame_baseline.json,
exits with 1 when a target lost more than --tolerance points or has a new fault.
"""
import argparse, collections, json, os, queue, shutil, subprocess, sys, threading, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOLS = os.path.join(ROOT, "tools")
EXE = os.path.join(ROOT, "build", "Release", "layout_check.exe")
BASELINE = os.path.join(TOOLS, "ingame_baseline.json")


def measure(target, mode, run, exe, warmup, seconds, timeout):
    raw, log = os.path.join(run, "batch-raw.json"), os.path.join(run, "batch-report.txt")
    if os.path.exists(raw): os.remove(raw)
    env = dict(os.environ, FBPG_INGAME_RUN=run, FBPG_LAYOUT_CHECK=exe, PYTHONUTF8="1")
    cmd = [sys.executable, os.path.join(TOOLS, "ingame_test.py"), target, "--mode", str(mode),
           "--warmup", str(warmup), "--measure", str(seconds), "--json", raw]
    t0 = time.time()
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace", env=env, timeout=timeout)
    except subprocess.TimeoutExpired:
        return {"error": f"no result after {timeout} s"}
    with open(log, "w", encoding="utf-8") as f: f.write(p.stdout + p.stderr)
    if not os.path.exists(raw): return {"error": (p.stderr.strip().splitlines() or ["no result"])[-1]}
    recs = json.load(open(raw))
    if not recs: return {"skip": True}
    r = recs[0]["result"]
    if "error" in r: return {"error": r["error"]}
    # Everything but a low rate, which the percentages say.
    faults = [l.split("FAIL: ", 1)[1] for l in p.stdout.splitlines() if "FAIL: " in l and "is below 95%" not in l]
    made, got = r["made_per_s"], r["delivered_per_s"]
    name = target.split("@")[0].split("-", 1)[1]
    if any(x["fluid"] == name and x["how"] == "infinity-pipe" for x in r.get("drains", [])): got = made
    plan = r["planned"]
    return {"delivered": round(100 * got / plan), "made": round(100 * made / plan), "faults": faults[:5], "warmup": warmup, "wall_s": round(time.time() - t0)}


def short(r, long):
    return r.get("delivered", 100) < 95 and r.get("warmup", 0) < long


def compare(results, base, tolerance):
    """Lines for every target that got worse or better, and whether any got worse."""
    worse, better = [], []
    for k, r in results.items():
        b = base.get(k)
        if b is None or "skip" in r: continue
        if "error" in r: worse.append(f"{k}: {r['error']}"); continue
        new = [f for f in r["faults"] if not b["faults"]]
        if r["delivered"] < min(b["delivered"], 100) - tolerance: worse.append(f"{k}: {b['delivered']}% -> {r['delivered']}%")
        elif new: worse.append(f"{k}: {new[0]}")
        elif b["delivered"] < 95 and r["delivered"] > b["delivered"] + tolerance: better.append(f"{k}: {b['delivered']}% -> {r['delivered']}%")
    return worse, better


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("targets", nargs="*", help="TARGET@RATE; default: tools/ingame_targets.txt")
    ap.add_argument("--modes", default="4 5")
    ap.add_argument("--jobs", type=int, default=3, help="games at a time (each needs about 3 GB of memory)")
    ap.add_argument("--only", type=int, help="an even pick of this many targets")
    ap.add_argument("--warmup", type=float, default=900)
    ap.add_argument("--long", type=float, nargs="*", default=[5400, 14400],
                    help="game seconds before the second, third... look at a target that is short")
    ap.add_argument("--measure", type=float, default=180)
    ap.add_argument("--timeout", type=float, default=3600, help="seconds of real time per target")
    ap.add_argument("--tolerance", type=int, default=8, help="points a target may lose against the baseline")
    ap.add_argument("--run-dir", default=os.path.join(TOOLS, "ingame", "run"))
    ap.add_argument("--out", help="results file (default: RUN_DIR/batch-COMMIT.json)")
    ap.add_argument("--update-baseline", action="store_true")
    a = ap.parse_args()
    targets = a.targets or [l.strip() for l in open(os.path.join(TOOLS, "ingame_targets.txt")) if l.strip() and not l.startswith("#")]
    if a.only and a.only < len(targets): targets = [targets[i * len(targets) // a.only] for i in range(a.only)]
    os.makedirs(a.run_dir, exist_ok=True)
    commit = subprocess.run(["git", "describe", "--always", "--dirty"], capture_output=True, text=True, cwd=ROOT).stdout.strip() or "unknown"
    out = a.out or os.path.join(a.run_dir, f"batch-{commit}.json")
    results = json.load(open(out)) if os.path.exists(out) else {}
    exe = os.path.join(a.run_dir, "layout_check_batch.exe")
    shutil.copy2(EXE, exe)

    todo = queue.Queue()
    # By target first, so an interrupted batch has both modes of what it did.
    for t in targets:
        for m in a.modes.replace(",", " ").split():
            if f"{t} m{m}" not in results or short(results[f"{t} m{m}"], max(a.long, default=0)): todo.put((t, int(m)))
    total, lock, done = todo.qsize(), threading.Lock(), []
    print(f"{total} measurements, {a.jobs} at a time -> {out}", flush=True)

    def worker(n):
        run = os.path.join(a.run_dir, f"batch{n}")
        os.makedirs(run, exist_ok=True)
        while True:
            try: t, m = todo.get_nowait()
            except queue.Empty: return
            try:
                # One item more or less must not decide: measure long enough for 100 of them.
                seconds = max(a.measure, min(1500, 100 / float(t.split("@")[1])) if "@" in t else 0)
                r = results.get(f"{t} m{m}") or measure(t, m, run, exe, a.warmup, seconds, a.timeout)
                for w in sorted(a.long):
                    if short(r, w): r = measure(t, m, run, exe, w, seconds, a.timeout)
            except Exception as e: r = {"error": repr(e)}
            with lock:
                results[f"{t} m{m}"] = r
                done.append(t)
                with open(out + ".new", "w") as f: json.dump(results, f, indent=1, sort_keys=True)
                os.replace(out + ".new", out)
                say = r.get("error") or ("skipped" if "skip" in r else f"{r['delivered']}% (made {r['made']}%)" + "".join("; " + f for f in r["faults"]))
                print(f"[{len(done)}/{total}] {t} m{m}: {say}", flush=True)

    ts = [threading.Thread(target=worker, args=(i + 1,)) for i in range(a.jobs)]
    for t in ts: t.start()
    for t in ts: t.join()
    os.remove(exe)

    per = collections.defaultdict(collections.Counter)
    for k, r in results.items():
        per[k.rsplit(" m", 1)[1]]["error" if "error" in r else "skipped" if "skip" in r else "fault" if r["faults"] else
                                  "at rate" if r["delivered"] >= 95 else "below rate"] += 1
    for m, c in sorted(per.items()): print(f"mode {m}: " + ", ".join(f"{k} {n}" for k, n in c.most_common()))
    low = sorted((r["delivered"], k) for k, r in results.items() if r.get("delivered", 100) < 95)
    for p, k in low: print(f"  {p:3d}%  {k}")
    base = json.load(open(BASELINE)) if os.path.exists(BASELINE) else {}
    if a.update_baseline:
        for k, r in results.items():
            if "delivered" in r: base[k] = {f: r[f] for f in ("delivered", "made", "faults", "warmup") if f in r}
        with open(BASELINE, "w") as f: f.write("{\n" + ",\n".join(f" {json.dumps(k)}: {json.dumps(v)}" for k, v in sorted(base.items())) + "\n}\n")
        print(f"baseline: {len(base)} entries")
        return
    worse, better = compare(results, base, a.tolerance)
    for l in better: print("better: " + l)
    for l in worse: print("WORSE: " + l)
    sys.exit(bool(worse))


if __name__ == "__main__":
    main()

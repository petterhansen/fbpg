"""Targets at the rates a player would build a line for, instead of 1/s each.

    python tools/realistic_targets.py            # prints TARGET@RATE lines
    python tools/realistic_targets.py --stats    # also the rate and plan-size spread (stderr)

layout_check takes TARGET@RATE; tools/run_checks.py --realistic uses this set.

A line's rate follows the item's weight (game-json/data.json "rocketCapacity",
items per rocket: it grows as an item gets cheaper), so gears and circuits get
several per second and buildings a few per minute: rocket capacity / 200 per
second, 100/s for fluids. If that plan needs more machines than a hand-built
line (MAX_MACHINES), the rate drops until it fits. Rates are rounded down to
1-2-5 steps. Targets that exceed the budget even at MIN_RATE keep MIN_RATE, so
they still show up as too large.
"""
import json, math, os, subprocess, sys
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXE = os.path.join(ROOT, "build", "Release", "layout_check.exe")
# layout_check and the validator must read the same data: the repository's, unless FBPG_DATA_DIR says otherwise.
DATA_DIR = os.environ.setdefault("FBPG_DATA_DIR", os.path.join(ROOT, "game-json"))
DATA = os.path.join(DATA_DIR, "data.json")

WEIGHT_DIVISOR = 200   # rocket capacity / this = items/s
FLUID_RATE = 100.0     # units/s
DEFAULT_RATE = 1.0     # items without a rocket capacity
MAX_MACHINES = 300     # a large hand-built line
MIN_RATE = 0.01        # 0.6/min
MAX_RATE = 20.0


def nice_floor(x):
    """Largest 1-2-5 step (…, 0.1, 0.2, 0.5, 1, 2, 5, …) not above x."""
    e = math.floor(math.log10(x))
    for m in (5, 2, 1):
        if m * 10 ** e <= x * (1 + 1e-9): return round(m * 10 ** e, 6)
    return round(10 ** e, 6)


def plan_sizes(args, jobs):
    """Machine count of each TARGET@RATE plan (None when it cannot be planned)."""
    env = dict(os.environ, FBPG_PLAN_ONLY="1")
    chunks = [args[i::jobs] for i in range(jobs) if args[i::jobs]]
    run = lambda ch: subprocess.run([EXE] + ch, capture_output=True, text=True, env=env, check=True).stdout
    with ThreadPoolExecutor(len(chunks)) as pool: out = "".join(pool.map(run, chunks))
    res = {}
    for line in out.splitlines():
        d = json.loads(line)
        res[d["target"]] = d.get("machines")
    return res


def targets(jobs=os.cpu_count()):
    items = {i["id"]: i for i in json.load(open(DATA, encoding="utf-8"))["items"]}
    ids = subprocess.run([EXE, "--list"], capture_output=True, text=True, check=True).stdout.split()
    rate = {}
    for t in ids:
        cap = items.get(t, {}).get("rocketCapacity")
        r = FLUID_RATE if t.startswith("fluid-") else cap / WEIGHT_DIVISOR if cap else DEFAULT_RATE
        rate[t] = nice_floor(min(MAX_RATE, max(MIN_RATE, r)))
    # Machines grow about linearly with the rate: scale down once, then step
    # down until the plan fits (rounding up per stage makes small plans coarse).
    for _ in range(8):
        size = plan_sizes([f"{t}@{rate[t]:g}" for t in ids], jobs)
        over = [t for t in ids if size.get(t) and size[t] > MAX_MACHINES and rate[t] > MIN_RATE]
        if not over: break
        for t in over:
            r = rate[t] * MAX_MACHINES / size[t]
            r = nice_floor(max(MIN_RATE, r))
            rate[t] = r if r < rate[t] else nice_floor(max(MIN_RATE, rate[t] * 0.99))
    return [(t, rate[t], size.get(t)) for t in ids]


if __name__ == "__main__":
    res = targets()
    for t, r, _ in res: print(f"{t}@{r:g}")
    if "--stats" in sys.argv:
        planned = [(r, m) for _, r, m in res if m is not None]
        ms = sorted(m for _, m in planned)
        print(f"{len(res)} targets, {len(planned)} planned; machines median {ms[len(ms) // 2]}, "
              f"max {ms[-1]}, over {MAX_MACHINES}: {sum(m > MAX_MACHINES for m in ms)}", file=sys.stderr)
        for lo, hi in ((0, 0.05), (0.05, 0.5), (0.5, 5), (5, 1e9)):
            print(f"  rate {lo:g}-{hi:g}/s: {sum(lo <= r < hi for r, _ in planned)}", file=sys.stderr)

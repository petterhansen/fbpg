"""Lay out and validate many targets in parallel.

    python tools/run_checks.py                 # all targets, modes 0 1 2
    python tools/run_checks.py --modes 2       # dense only
    python tools/run_checks.py --quick         # the fixed sample (tools/quick_targets.txt)
    python tools/run_checks.py --realistic     # each target at a player's rate (tools/realistic_targets.py)
    python tools/run_checks.py --save DIR      # also keep each mode's layouts as DIR/mN.jsonl

Targets are split across layout_check processes (one per core); their output is
merged in target order and checked by validate_layout.py (also parallel), which
prints pass/fail counts and size totals per mode.
"""
import os, subprocess, sys, time
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXE = os.path.join(ROOT, "build", "Release", "layout_check.exe")
# layout_check and the validator must read the same data: the repository's, unless FBPG_DATA_DIR says otherwise.
DATA_DIR = os.environ.setdefault("FBPG_DATA_DIR", os.path.join(ROOT, "game-json"))
DATA = os.path.join(DATA_DIR, "data.json")
VALIDATE = os.path.join(ROOT, "tools", "validate_layout.py")

def arg(name, default=None):
    return sys.argv[sys.argv.index(name) + 1] if name in sys.argv else default

modes = [int(m) for m in arg("--modes", "0 1 2").replace(",", " ").split()]
jobs = int(arg("--jobs", os.cpu_count()))
save = arg("--save")
if "--quick" in sys.argv:
    targets = [l.strip() for l in open(os.path.join(ROOT, "tools", "quick_targets.txt")) if l.strip() and not l.startswith("#")]
elif "--realistic" in sys.argv:
    sys.path.insert(0, os.path.join(ROOT, "tools"))
    import realistic_targets
    targets = [f"{t}@{r:g}" for t, r, _ in realistic_targets.targets(jobs)]
else:
    targets = subprocess.run([EXE, "--list"], capture_output=True, text=True, check=True).stdout.split()

def layout(mode):
    env = dict(os.environ, FBPG_MODE=str(mode))
    chunks = [targets[i::jobs] for i in range(jobs) if targets[i::jobs]]
    def run(chunk):
        return subprocess.run([EXE] + chunk, capture_output=True, text=True, env=env, check=True).stdout.splitlines()
    with ThreadPoolExecutor(len(chunks)) as pool:
        outs = list(pool.map(run, chunks))
    lines = []  # back to target order: round-robin chunks
    for i in range(len(targets)):
        lines.append(outs[i % len(chunks)][i // len(chunks)])
    return lines

print("game data:", DATA_DIR)
for mode in modes:
    t0 = time.time()
    lines = layout(mode)
    t1 = time.time()
    text = "\n".join(lines) + "\n"
    if save:
        os.makedirs(save, exist_ok=True)
        open(os.path.join(save, f"m{mode}.jsonl"), "w", encoding="utf-8").write(text)
    res = subprocess.run([sys.executable, VALIDATE, DATA, "--stats", "--jobs", str(jobs)] + (["--verbose"] if "--verbose" in sys.argv else []),
                         input=text, capture_output=True, text=True)
    t2 = time.time()
    print(f"== mode {mode}: {len(lines)} targets, layout {t1 - t0:.0f}s, check {t2 - t1:.0f}s")
    print(res.stdout.rstrip())
    if res.returncode: print(res.stderr.rstrip())

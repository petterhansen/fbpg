"""Build a generated blueprint in real Factorio and measure it.

    python tools/ingame_test.py item-electronic-circuit
    python tools/ingame_test.py item-plastic-bar --mode 2 --fold
    python tools/ingame_test.py --sample            # 10 targets from tools/quick_targets.txt
    python tools/ingame_test.py T --warmup 600 --measure 180 --json out.json

Steps: layout_check.exe makes the blueprint; a headless game (own write-data
dir tools/ingame/run, own config.ini, own mod folder with only Space
Exploration, Krastorio 2, their dependencies and the fbpg-test mod) creates a
map, builds it on lab tiles, feeds every external input (script-fed belts,
infinity pipes), powers it with an electric-energy-interface, runs warmup +
measure seconds and writes script-output/fbpg-result.json. Pass: the target
arrives at >= 95% of the planned rate, everything was built, all poles powered.

Nothing in %APPDATA%/Factorio is written: mods are linked or copied from there.
"""
import argparse, base64, json, math, os, re, shutil, subprocess, sys, time, zipfile, zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# FBPG_LAYOUT_CHECK: another layout_check.exe, e.g. a copy that a rebuild does not touch.
EXE = os.environ.get("FBPG_LAYOUT_CHECK") or os.path.join(ROOT, "build", "Release", "layout_check.exe")
# The repository's data, not a synced copy next to the exe, unless FBPG_DATA_DIR says otherwise.
DATA_DIR = os.environ.setdefault("FBPG_DATA_DIR", os.path.join(ROOT, "game-json"))
QT_BIN = os.environ.get("FBPG_QT_BIN", r"C:\Users\s3dfe_tfsli9q\6.10.3\msvc2022_64\bin")
FACTORIO = os.environ.get("FBPG_FACTORIO", r"E:\SteamLibrary\steamapps\common\Factorio\bin\x64\factorio.exe")
USER_MODS = os.path.join(os.environ.get("APPDATA", ""), "Factorio", "mods")
HERE = os.path.join(ROOT, "tools", "ingame")
# FBPG_INGAME_RUN: another folder, so several tests can run side by side.
RUN = os.environ.get("FBPG_INGAME_RUN") or os.path.join(HERE, "run")
MODS = os.path.join(RUN, "mods")
TEST_MOD = os.path.join(HERE, "fbpg-test")
ROOT_MODS = ["space-exploration", "Krastorio2"]
BUILTIN = {"base", "core", "elevated-rails", "quality", "space-age"}
PLANNED_RATE = float(os.environ.get("FBPG_RATE", "1.0"))  # layout_check reads the same variable
PIPE_EXTENT = 320   # Factorio default pipeline extent (utility-constants)


# ---- layout -----------------------------------------------------------------

def run_layout(target, mode, fold, research=None):
    env = dict(os.environ, FBPG_MODE=str(mode))
    if research is not None: env["FBPG_INSERTER_RESEARCH"] = str(research)
    env["PATH"] = QT_BIN + os.pathsep + env.get("PATH", "")
    if fold: env["FBPG_FOLD"] = "1"
    else: env.pop("FBPG_FOLD", None)
    out = subprocess.run([EXE, target], capture_output=True, text=True, env=env, check=True).stdout
    return json.loads(out.strip().splitlines()[0])


def strip(i):
    for p in ("item-", "entity-", "fluid-"):
        if i.startswith(p): return i[len(p):]
    return i


def make_job(rec, warmup, measure, copies=1):
    data = json.loads(zlib.decompress(base64.b64decode(rec["bp"][1:])))
    bp = data["blueprint"]
    # Built by position, not on the tile grid, which would move it off the cleared area.
    grid = bp.pop("snap-to-grid", None)
    bp.pop("absolute-snapping", None)
    if copies > 1 and not grid: raise SystemExit(f"{rec['target']}: not a tileable blueprint, cannot stack {copies} copies")
    code = "0" + base64.b64encode(zlib.compress(json.dumps(data, separators=(",", ":")).encode(), 9)).decode()
    ents = bp["entities"]
    xs = [e["position"]["x"] for e in ents]; ys = [e["position"]["y"] for e in ents]
    # Anchors to find the blueprint after building: machines first, then the rest, spread out.
    big = [e for e in ents if e["name"] not in ("transport-belt", "pipe", "display-panel")]
    pick = big[:: max(1, len(big) // 40)][:40] or ents[:40]
    anchors = [{"name": e["name"], "x": e["position"]["x"], "y": e["position"]["y"]} for e in pick]
    sources = [{"name": strip(c["item"]), "type": "fluid" if c["item"].startswith("fluid-") else "item",
                "x": c["from"][0], "y": c["from"][1]} for c in rec["connections"]
               if c["external"] and (c["to"] or not c["item"].startswith("fluid-"))]
    # A fluid connection that feeds nothing is a drain (the target, a by-product).
    # In a stack they leave below the last copy.
    drains = [{"name": strip(c["item"]), "x": c["from"][0], "y": c["from"][1] + (copies - 1) * (grid["y"] if grid else 0)}
              for c in rec["connections"] if c["item"].startswith("fluid-") and not c["to"]]
    # By-products leave on belts of their own, also items the line uses elsewhere.
    byproduct_ends = [{"x": x, "y": y + (copies - 1) * (grid["y"] if grid else 0)}
                      for x, y in sorted({tuple(t) for c in rec["connections"] if c.get("byproduct") and not c["item"].startswith("fluid-") for t in c["to"]})]
    return {"byproduct_ends": byproduct_ends, "bp": code, "target": strip(rec["target"]), "planned": rec.get("rate", PLANNED_RATE) * copies,
            "copies": copies, "tile_h": grid["y"] if grid else 0,
            "bbox": [math.floor(min(xs)), math.floor(min(ys)), math.ceil(max(xs)), math.ceil(max(ys)) + (copies - 1) * (grid["y"] if grid else 0)],
            "anchors": anchors, "sources": sources, "drains": drains, "warmup": int(warmup * 60), "measure": int(measure * 60),
            "entity_count": len(ents), "names": {e["name"]: True for e in ents}}


def lua_value(v):
    if isinstance(v, bool): return "true" if v else "false"
    if isinstance(v, (int, float)): return repr(v)
    if isinstance(v, str): return json.dumps(v)  # JSON string escapes are valid Lua
    if isinstance(v, list): return "{" + ",".join(lua_value(x) for x in v) + "}"
    if isinstance(v, dict): return "{" + ",".join(f"[{json.dumps(k)}]={lua_value(x)}" for k, x in v.items()) + "}"
    raise TypeError(v)


# ---- mods -------------------------------------------------------------------

def version_key(v): return tuple(int(x) for x in v.split("."))


def game_version():
    info = os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(FACTORIO))), "data", "base", "info.json")
    return json.load(open(info, encoding="utf-8"))["version"]


def read_info(path):
    with zipfile.ZipFile(path) as z:
        name = next(n for n in z.namelist() if n.count("/") == 1 and n.endswith("/info.json"))
        return json.loads(z.read(name))


def user_mod_zips(gv):
    """mod name -> (version, zip path, info) of the newest zip for this game's major.minor."""
    want = ".".join(gv.split(".")[:2])
    best = {}
    for f in os.listdir(USER_MODS):
        if not f.endswith(".zip"): continue
        try: info = read_info(os.path.join(USER_MODS, f))
        except Exception: continue
        if info.get("factorio_version") != want: continue
        n, v = info["name"], info["version"]
        if n not in best or version_key(v) > version_key(best[n][0]):
            best[n] = (v, os.path.join(USER_MODS, f), info)
    return best


def dep_names(info):
    """required dependencies: no prefix, '~' (no load order) and '+'."""
    out = []
    for d in info.get("dependencies", []):
        d = d.strip()
        if d.startswith(("?", "(?)", "!")): continue
        d = d.lstrip("~+ ").strip()
        out.append(re.split(r"\s*[<>=]", d)[0].strip())
    return out


def resolve_mods(extra):
    gv = game_version()
    avail = user_mod_zips(gv)
    need, todo, missing = {}, list(ROOT_MODS) + list(extra), []
    while todo:
        n = todo.pop()
        if n in need or n in BUILTIN: continue
        if n not in avail: missing.append(n); continue
        need[n] = avail[n]
        todo.extend(dep_names(avail[n][2]))
    if missing: raise SystemExit(f"mods missing or unreadable in {USER_MODS} for Factorio {gv}: {missing}")
    return need


def link_or_copy(src, dst):
    if os.path.exists(dst): return
    try: os.symlink(src, dst)
    except OSError: shutil.copy2(src, dst)


def prepare_run_dir(job, extra):
    os.makedirs(MODS, exist_ok=True)
    need = resolve_mods(extra)
    keep = {os.path.basename(p) for _, p, _ in need.values()}
    for f in os.listdir(MODS):  # drop zips of mods no longer wanted
        if f.endswith(".zip") and f not in keep: os.remove(os.path.join(MODS, f))
    for _, p, _ in need.values(): link_or_copy(p, os.path.join(MODS, os.path.basename(p)))
    s = os.path.join(USER_MODS, "mod-settings.dat")
    if os.path.exists(s): shutil.copy2(s, os.path.join(MODS, "mod-settings.dat"))
    mods = [{"name": "base", "enabled": True}] + [{"name": n, "enabled": True} for n in sorted(need)] + \
           [{"name": "fbpg-test", "enabled": True}]
    json.dump({"mods": mods}, open(os.path.join(MODS, "mod-list.json"), "w"), indent=1)
    dst = os.path.join(MODS, "fbpg-test")
    if os.path.exists(dst): shutil.rmtree(dst)
    shutil.copytree(TEST_MOD, dst)
    with open(os.path.join(dst, "job.lua"), "w", encoding="utf-8") as f:
        f.write("return " + lua_value({k: v for k, v in job.items() if k != "entity_count"}) + "\n")
    os.makedirs(os.path.join(RUN, "config"), exist_ok=True)
    cfg = os.path.join(RUN, "config", "config.ini")
    with open(cfg, "w") as f:
        f.write("[path]\nread-data=__PATH__executable__/../../data\n")
        f.write("write-data=" + RUN.replace("\\", "/") + "\n")
    mgs = os.path.join(RUN, "map-gen-settings.json")
    json.dump({"autoplace_controls": {"enemy-base": {"frequency": 0, "size": 0, "richness": 0}}}, open(mgs, "w"))
    return cfg, mgs, sorted(need)


# ---- game -------------------------------------------------------------------

def factorio(cfg, args, timeout, log_name):
    cmd = [FACTORIO, "--config", cfg, "--mod-directory", MODS, "--disable-audio"] + args
    t0 = time.time()
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout, errors="replace")
    with open(os.path.join(RUN, log_name), "w", encoding="utf-8") as f:
        f.write(" ".join(cmd) + "\n\n" + p.stdout + "\n" + p.stderr)
    return p, time.time() - t0


def run_game(job, extra):
    cfg, mgs, mods = prepare_run_dir(job, extra)
    result = os.path.join(RUN, "script-output", "fbpg-result.json")
    if os.path.exists(result): os.remove(result)
    save = os.path.join(RUN, "saves", "fbpg-test.zip")
    os.makedirs(os.path.dirname(save), exist_ok=True)
    if os.path.exists(save): os.remove(save)
    p, t_create = factorio(cfg, ["--create", save, "--map-gen-settings", mgs], 900, "create.log")
    if p.returncode or not os.path.exists(save):
        return {"error": "map creation failed (see tools/ingame/run/create.log)", "log": tail(p)}
    ticks = 60 + job["warmup"] + job["measure"] + 60
    p, t_run = factorio(cfg, ["--benchmark", save, "--benchmark-ticks", str(ticks), "--benchmark-runs", "1"],
                        3600, "benchmark.log")
    if not os.path.exists(result):
        return {"error": "no result file (see tools/ingame/run/benchmark.log)", "log": tail(p)}
    r = json.load(open(result, encoding="utf-8"))
    # Lua empty tables come out as {}; these are lists.
    for k in ("build_failed", "sources", "drains", "machine_report", "pump_report", "deaths", "fluid_segments", "unknown_entities"):
        if r.get(k) == {}: r[k] = []
    if r.get("power", {}).get("interfaces") == {}: r["power"]["interfaces"] = []
    r["timing"] = {"create_s": round(t_create), "run_s": round(t_run)}
    return r


def tail(p, n=25):
    return "\n".join((p.stdout + "\n" + p.stderr).strip().splitlines()[-n:])


# ---- report -----------------------------------------------------------------

BAD = {"no_power", "low_power", "no_recipe", "not_connected"}


def report(target, mode, fold, rec, job, r):
    lines = [f"== {target}  mode {mode}{' fold' if fold else ''}"]
    problems = []
    if "error" in r:
        lines.append("  ERROR: " + r["error"])
        if "Unknown" in r["error"]:
            lines.append("  (a recipe or entity from a mod outside SE + K2; try --user-mods)")
        if r.get("log"): lines += ["    " + l for l in r["log"].splitlines()]
        return lines, False
    planned = r.get("planned", PLANNED_RATE)
    lines.append(f"  entities {job['entity_count']}, machines {r['machines']}, "
                 f"anchors matched {r['anchors_matched']}/{r['anchors']}, "
                 f"game time {r['measure_seconds']:.0f}s measured after {job['warmup'] / 60:.0f}s warmup"
                 f" (wall: create {r['timing']['create_s']}s, run {r['timing']['run_s']}s)")
    d, m = r["delivered_per_s"], r["made_per_s"]
    # A fluid target leaves through a drain at the end of its pipe: what is made gets out.
    if any(x["fluid"] == job["target"] and x["how"] == "infinity-pipe" for x in r.get("drains", [])): d = m
    lines.append(f"  target {job['target']}: delivered {d:.3f}/s, made {m:.3f}/s, planned {planned:.3f}/s"
                 f"  ({100 * d / planned:.0f}%)")
    if d < 0.95 * planned: problems.append(f"output {d:.3f}/s is below 95% of planned {planned}/s")
    if r.get("unknown_entities"):
        problems.append("entities unknown to the game (blueprint import errors): " + ", ".join(r["unknown_entities"]))
    elif r.get("import_errors"):
        problems.append("blueprint imported with errors")
    if r["build_failed"]:
        problems.append(f"{len(r['build_failed'])} entities could not be built")
        for b in r["build_failed"][:10]: lines.append(f"    not built: {b['name']} at ({b['pos']['x']}, {b['pos']['y']})")
    pw = r["power"]
    lines.append(f"  power: {pw['poles']} poles in {pw['networks']} network(s)")
    if pw["networks"] > 1: problems.append(f"poles form {pw['networks']} separate electric networks")
    if pw["unpowered_networks"]: problems.append(f"{pw['unpowered_networks']} network(s) could not be powered")
    if pw["poles"] == 0: problems.append("no electric poles")
    for s in r["sources"]:
        lines.append(f"  source {s['item']} at ({s['pos']['x']}, {s['pos']['y']}): {s['how']}")
        if s["how"].startswith("MISSING"): problems.append(f"source {s['item']}: {s['how']}")
    for d in r.get("drains", []):
        lines.append(f"  drain {d['fluid']} at ({d['pos']['x']}, {d['pos']['y']}): {d['how']}")
        if d["how"].startswith("MISSING"): problems.append(f"drain {d['fluid']}: {d['how']}")
    if r.get("seeded"):
        lines.append("  put into machines to start them: " + ", ".join(f"{k} {v}" for k, v in r["seeded"].items()))
    if r.get("sink_totals"):
        lines.append("  drained at belt ends: " + ", ".join(f"{k} {v}" for k, v in r["sink_totals"].items()))
    # Per recipe: planned load vs measured utilization, main non-working states.
    load = rec.get("load", {})
    by = {}
    for mr in r["machine_report"]:
        by.setdefault(mr.get("recipe") or "(none)", []).append(mr)
    lines.append(f"  {'recipe':40s} {'n':>3s} {'plan':>5s} {'got':>5s}  states")
    for rid, ms in sorted(by.items()):
        n = len(ms)
        got = sum(x.get("utilization", 0) for x in ms) / n
        plan = load.get(rid, load.get(rid + "-alt"))
        if plan is not None: plan *= job["copies"]
        pl = (plan / n) if plan is not None else None
        states = {}
        for x in ms:
            for k, v in x["status"].items(): states[k] = states.get(k, 0) + v
        tot = sum(states.values()) or 1
        st = ", ".join(f"{k} {100 * v / tot:.0f}%" for k, v in sorted(states.items(), key=lambda kv: -kv[1]) if v / tot >= 0.02)
        flag = ""
        if pl is not None and got < 0.9 * min(pl, 1.0): flag = "  <-- below plan"
        lines.append(f"  {rid[:40]:40s} {n:3d} {('%.2f' % pl) if pl is not None else '  ?':>5s} {got:5.2f}  {st}{flag}")
        for x in ms:
            bad = {k: v for k, v in x["status"].items() if k in BAD}
            if bad: problems.append(f"{x['name']} at ({x['pos']['x']}, {x['pos']['y']}): {bad}")
    dark = [ir for ir in r.get("inserter_report") or [] if ir["status"].get("no_power")]
    if dark: problems.append(f"{len(dark)} inserters without power, first at ({dark[0]['pos']['x']}, {dark[0]['pos']['y']})")
    # Machines well below plan: what their inserters spend the time doing.
    inside = lambda p, bx: bx and bx[0]["x"] <= p["x"] <= bx[1]["x"] and bx[0]["y"] <= p["y"] <= bx[1]["y"]
    slow = sorted((mr for mr in r["machine_report"] if mr.get("box") and mr.get("utilization", 1) < 0.9 * min(
        (load.get(mr.get("recipe") or "", 0) * job["copies"] / max(1, len(by.get(mr.get("recipe") or "", [1])))) or 0, 1.0)),
        key=lambda mr: mr.get("utilization", 0))[:4]
    for mr in slow:
        lines.append(f"  inserters of {mr.get('recipe') or mr['name']} at ({mr['pos']['x']}, {mr['pos']['y']}), working {100 * mr.get('utilization', 0):.0f}%:")
        for ir in r.get("inserter_report", []):
            role = "in " if inside(ir["drop"], mr["box"]) else "out" if inside(ir["pickup"], mr["box"]) else None
            if not role: continue
            tot = sum(ir["status"].values()) or 1
            st = ", ".join(f"{k} {100 * v / tot:.0f}%" for k, v in sorted(ir["status"].items(), key=lambda kv: -kv[1]) if v / tot >= 0.02)
            lines.append(f"    {role} {ir['name']:28s} at ({ir['pos']['x']}, {ir['pos']['y']}): {st}")
    stuck = {}  # recipe -> [count, first machine, what it lacks]
    for mr in r["machine_report"]:
        s = mr["status"]; tot = sum(s.values()) or 1
        starve = sum(v for k, v in s.items() if "shortage" in k or k == "no_ingredients" or k == "no_input_fluid")
        if mr.get("utilization", 0) < 0.05 and starve / tot > 0.9:
            e = stuck.setdefault(mr.get("recipe") or mr["name"] + " (no recipe yet)", [0, mr["pos"], set()])
            e[0] += 1
            if isinstance(mr.get("short"), list): e[2].update(mr["short"])
    if stuck:
        lines.append(f"  machines that never ran (starved), by recipe:")
        for rid, (n, pos, short) in stuck.items():
            lines.append(f"    {rid} x{n}, first at ({pos['x']}, {pos['y']})"
                         + (f", lacks {', '.join(sorted(short))}" if short else ""))
    shown = 0
    for mr in r["machine_report"]:  # fluid-starved machines: what each fluid box is hooked to
        if not isinstance(mr.get("boxes"), list) or shown >= 6: continue
        shown += 1
        lines.append(f"  fluid boxes of {mr.get('recipe') or '(no recipe)'} ({mr['name']}) at ({mr['pos']['x']}, {mr['pos']['y']}), lacks {mr.get('short')}:")
        for b in mr["boxes"]:
            conns = ", ".join(f"({c['at']['x']}, {c['at']['y']})->{c.get('to') or '-'}" for c in (b.get("conns") or []))
            lines.append(f"    {b.get('filter') or b.get('fluid') or '?'}: {b.get('amount', 0):.0f} [{conns}]")
    for p in r.get("pump_report", []):
        s = p["status"]; tot = sum(s.values()) or 1
        if s.get("working", 0) / tot < 0.5:
            lines.append(f"  pump at ({p['pos']['x']}, {p['pos']['y']}) mostly not working: {s}")
    segs = r.get("fluid_segments")
    if isinstance(segs, list):
        # Pipe segments only (machine boxes are separate segments): empty = nothing ever arrived or all used up.
        empty = [s for s in segs if s.get("machines", 0) == 0 and not s.get("amount")]
        long = [s for s in segs if s.get("extent", 0) > PIPE_EXTENT]
        lines.append(f"  fluid segments: {len(segs)}, empty at the end: {len(empty)},"
                     f" longest extent {max([s.get('extent', 0) for s in segs] or [0]):.0f}")
        for s in empty[:8]: lines.append(f"    empty segment at ({s['at']['x']}, {s['at']['y']}), {s['entities']} entities")
        for s in long:
            problems.append(f"fluid segment at ({s['at']['x']}, {s['at']['y']}) ({s.get('fluid')}) spans {s['extent']:.0f} tiles > {PIPE_EXTENT}")
    over = [mr for mr in r["machine_report"] + r.get("pump_report", []) if mr["status"].get("pipeline_overextended")]
    for mr in over: problems.append(f"pipeline overextended at ({mr['pos']['x']}, {mr['pos']['y']})")
    for dd in r.get("deaths", []):
        problems.append(f"{dd['name']} at ({dd['pos']['x']}, {dd['pos']['y']}) died at tick {dd['tick']}"
                        f" ({dd.get('cause') or dd.get('damage') or '?'})")
    if rec.get("warnings"): lines.append("  layout warnings: " + "; ".join(rec["warnings"]))
    ok = not problems
    for p in problems: lines.append("  FAIL: " + p)
    lines.append("  PASS" if ok else "  FAIL")
    return lines, ok


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("targets", nargs="*")
    ap.add_argument("--mode", type=int, default=1)
    ap.add_argument("--fold", action="store_true")
    ap.add_argument("--sample", action="store_true", help="10 targets from tools/quick_targets.txt")
    # Long belt nets fill before their far machines see an item: at 120 s rocket
    # fuel and processing units (mode 4) measured 0.7 and 0 of plan, at 600 s both pass.
    ap.add_argument("--warmup", type=float, default=600, help="game seconds before measuring")
    ap.add_argument("--measure", type=float, default=180, help="game seconds measured")
    ap.add_argument("--extra-mod", action="append", default=[], help="also load this mod (and its dependencies)")
    ap.add_argument("--inserter-bonus", type=int, default=0,
                    help="inserter stack size bonus from research (0 = none, 2 = fully researched)")
    ap.add_argument("--inserter-research", type=int, choices=range(8),
                    help="inserter capacity bonus research level 0-7 for the layout and the game (overrides --inserter-bonus)")
    ap.add_argument("--user-mods", action="store_true",
                    help="also load every mod enabled in the user's mod-list.json (data.json may need them)")
    ap.add_argument("--max-entities", type=int, default=60000, help="--sample: skip layouts bigger than this")
    ap.add_argument("--copies", type=int, default=1,
                    help="mode 5: stack this many copies of a tileable blueprint and expect that many times the rate")
    ap.add_argument("--json", help="write all raw results here")
    a = ap.parse_args()
    if a.user_mods:
        ml = json.load(open(os.path.join(USER_MODS, "mod-list.json"), encoding="utf-8"))["mods"]
        a.extra_mod += [m["name"] for m in ml if m["enabled"] and m["name"] not in BUILTIN]
    targets = list(a.targets)
    sample = []
    if a.sample:
        sample = [l.strip() for l in open(os.path.join(ROOT, "tools", "quick_targets.txt")) if l.strip() and not l.startswith("#")]
    if not targets and not sample: ap.error("give a target or --sample")
    if not os.path.exists(FACTORIO): raise SystemExit("Factorio not found: " + FACTORIO)
    print("game data:", DATA_DIR)
    results, passed, sampled = [], 0, 0
    for t in targets + sample:
        if t not in targets and sampled >= 10: break
        rec = run_layout(t, a.mode, a.fold, a.inserter_research)
        if "skip" in rec:
            print(f"== {t}: layout skipped: {rec['skip']}"); continue
        if t not in targets:
            n = len(json.loads(zlib.decompress(base64.b64decode(rec["bp"][1:])))["blueprint"]["entities"])
            if n > a.max_entities:
                print(f"== {t}: skipped, {n} entities > --max-entities {a.max_entities}"); continue
            sampled += 1
        job = make_job(rec, a.warmup, a.measure, a.copies)
        job["inserter_bonus"] = a.inserter_bonus
        if a.inserter_research is not None: job["inserter_research"] = a.inserter_research
        r = run_game(job, a.extra_mod)
        lines, ok = report(t, a.mode, a.fold, rec, job, r)
        print("\n".join(lines), flush=True)
        passed += ok
        results.append({"target": t, "mode": a.mode, "fold": a.fold, "pass": ok, "result": r})
    print(f"\n{passed}/{len(results)} passed")
    if a.json: json.dump(results, open(a.json, "w"), indent=1)
    sys.exit(0 if passed == len(results) else 1)


if __name__ == "__main__":
    main()

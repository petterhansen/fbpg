"""Extract machine pipe connections from a Factorio prototype dump.

FactorioLab's data.json has no fluid connection points, so the layout reads
them from this smaller file instead. Make the dump with the same mods enabled
(Factorio may stay running if you point it at a separate write-data folder):

    factorio.exe --config <ini with write-data=<dir>> --mod-directory %APPDATA%/Factorio/mods --dump-data
    python tools/extract_fluid_ports.py <dir>/script-output/data-raw-dump.json game-json/fluid-ports.json

Output:
  machines: name -> {boxes: [{type, filter?, conns: [[x, y, dir], ...]}], off_when_no_fluid}
            (normal connections only; x/y relative to the entity centre, facing North;
             dir in the 16-way scheme, pointing out of the machine)
  recipes:  name -> {in: [fluid, ...], out: [fluid, ...]} in recipe order (fluid recipes only),
            plus in_box / out_box: fluid -> 1-based box index among input (output) boxes
            when the recipe pins it (fluidbox_index)
  pipe, pipe_to_ground, pipe_to_ground_max: entities used for routing
  space_pipe, space_pipe_to_ground, space_pipe_to_ground_max: the same in space (SE)
  underground_max: underground belt name -> max_distance
  poles:    name -> {size, supply, wire} for grid-placed electric poles that supply power
  electric: names of crafting machines and inserters that need electric power
  heat_powered: machines that run on heat (a heat exchanger needs a reactor): never planned
  Boilers (output-to-separate-pipe) are listed under machines too, with a water box and a
  steam box and their target_temperature; recipes carry temps: fluid -> [min, max] when an
  ingredient limits its temperature.
"""
import json, sys

src, dst = sys.argv[1], sys.argv[2]
d = json.load(open(src, encoding="utf-8"))

machines = {}
for kind in ("assembling-machine", "furnace"):
    for name, e in d.get(kind, {}).items():
        boxes = []
        for fb in e.get("fluid_boxes", []) or []:
            conns = []
            for pc in fb.get("pipe_connections", []) or []:
                if pc.get("connection_type", "normal") != "normal" or "position" not in pc:
                    continue
                conns.append([pc["position"][0], pc["position"][1], pc.get("direction", 0)])
            box = {"type": fb.get("production_type", "input"), "conns": conns}
            if fb.get("filter"):
                box["filter"] = fb["filter"]
            boxes.append(box)
        if boxes:
            machines[name] = {"boxes": boxes, "off_when_no_fluid": bool(e.get("fluid_boxes_off_when_no_fluid_recipe", False))}

# Boilers: a water box (its connections pass water through) and a steam box.
for name, e in d.get("boiler", {}).items():
    if e.get("mode", "output-to-separate-pipe") != "output-to-separate-pipe":
        continue
    boxes = []
    for key in ("fluid_box", "output_fluid_box"):
        fb = e.get(key) or {}
        conns = [[pc["position"][0], pc["position"][1], pc.get("direction", 0)]
                 for pc in fb.get("pipe_connections", []) or []
                 if pc.get("connection_type", "normal") == "normal" and "position" in pc]
        if not conns:
            continue
        box = {"type": "input" if key == "fluid_box" else "output", "conns": conns}
        if fb.get("filter"):
            box["filter"] = fb["filter"]
        boxes.append(box)
    if len(boxes) == 2:
        machines[name] = {"boxes": boxes, "off_when_no_fluid": False, "target_temperature": e.get("target_temperature")}

# Machines that run on heat (heat pipes from a reactor): a production line has none.
heat_powered = sorted(n for kind in ("assembling-machine", "furnace", "boiler")
                      for n, e in d.get(kind, {}).items() if (e.get("energy_source") or {}).get("type") == "heat")

recipes = {}
for name, r in d.get("recipe", {}).items():
    ins = [i["name"] for i in r.get("ingredients", []) or [] if i.get("type") == "fluid"]
    outs = [p["name"] for p in r.get("results", []) or [] if p.get("type") == "fluid"]
    if ins or outs:
        recipes[name] = {"in": ins, "out": outs}
        # Temperature limits a recipe puts on its fluid ingredients (steam: which boiler).
        temps = {i["name"]: [i.get("minimum_temperature"), i.get("maximum_temperature")]
                 for i in r.get("ingredients", []) or []
                 if i.get("type") == "fluid" and ("minimum_temperature" in i or "maximum_temperature" in i)}
        if temps:
            recipes[name]["temps"] = temps
        for key, lst in (("in_box", r.get("ingredients")), ("out_box", r.get("results"))):
            pinned = {i["name"]: i["fluidbox_index"] for i in lst or [] if i.get("type") == "fluid" and "fluidbox_index" in i}
            if pinned:
                recipes[name][key] = pinned

def ptg_reach(name, default):
    ptg = d.get("pipe-to-ground", {}).get(name, {})
    for pc in ptg.get("fluid_box", {}).get("pipe_connections", []):
        if pc.get("connection_type") == "underground":
            return pc.get("max_underground_distance", default)
    return default
ptg_max = ptg_reach("pipe-to-ground", 10)

poles = {}
for name, e in d.get("electric-pole", {}).items():
    flags = e.get("flags", [])
    if "placeable-off-grid" in flags or "not-blueprintable" in flags or not e.get("supply_area_distance"):
        continue
    cb = e.get("collision_box", [[-0.15, -0.15], [0.15, 0.15]])
    size = max(1, round(cb[1][0] - cb[0][0] + 0.4))
    poles[name] = {"size": size, "supply": e["supply_area_distance"], "wire": e.get("maximum_wire_distance", 7.5)}

electric = sorted(n for kind in ("assembling-machine", "furnace", "inserter", "loader-1x1", "mining-drill", "lab", "beacon", "rocket-silo", "pump")
                  for n, e in d.get(kind, {}).items() if (e.get("energy_source") or {}).get("type") == "electric")

pumps = {n: round(e.get("pumping_speed", 0) * 60, 4)
         for n, e in d.get("pump", {}).items() if e.get("pumping_speed", 0) > 0}

belt_speeds = {n: round(e.get("speed", 0) * 480, 4)
               for n, e in d.get("transport-belt", {}).items() if e.get("speed", 0) > 0}

# Map each transport belt to a matching 1x1 loader by speed (preferring same prefix).
loaders = [(n, round(e.get("speed", 0) * 480, 4))
           for n, e in d.get("loader-1x1", {}).items()
           if e.get("speed", 0) > 0 and "deep-space" not in n]
belt_loaders = {}
for bname, bspd in belt_speeds.items():
    stem = bname.replace("transport-belt", "loader")
    if any(ln == stem for ln, _ in loaders):
        belt_loaders[bname] = stem
        continue
    matches = [ln for ln, lspd in loaders if abs(lspd - bspd) < 1e-6 and ("space" in bname) == ("se-" in ln or "space" in ln)]
    if not matches:
        matches = [ln for ln, lspd in loaders if abs(lspd - bspd) < 1e-6]
    if matches:
        # Prefer kr- prefix match over generic loader-1x1 if both exist.
        kr_matches = [ln for ln in matches if ln.startswith("kr-")]
        belt_loaders[bname] = sorted(kr_matches or matches)[0]

import os
existing = json.load(open(dst, encoding="utf-8")) if os.path.exists(dst) else {}
out = dict(existing)
out.update({
    "machines": machines,
    "recipes": recipes,
    "pipe": "pipe",
    "pipe_to_ground": "pipe-to-ground",
    "pipe_to_ground_max": ptg_max,
    "space_pipe": "se-space-pipe",  # SE: plain pipes cannot be placed in space
    "space_pipe_to_ground": "se-space-pipe-to-ground",
    "space_pipe_to_ground_max": ptg_reach("se-space-pipe-to-ground", 6),
    "poles": poles,
    "electric": electric,
    "heat_powered": heat_powered,
    "pumps": pumps,
    "belt_speeds": belt_speeds,
    "belt_loaders": belt_loaders,
    "underground_max": {n: e.get("max_distance", 5) for n, e in d.get("underground-belt", {}).items()},
})
json.dump(out, open(dst, "w", encoding="utf-8"), separators=(",", ":"))
print(f"{len(machines)} machines with fluid boxes, {len(recipes)} fluid recipes, {len(pumps)} pumps, {len(belt_loaders)} belt loaders, pipe-to-ground max {ptg_max}")

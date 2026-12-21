"""Extract multi-layer entity sprite specs from a Factorio data-raw-dump.json.

Produces game-json/sprite-manifest.json containing metadata ONLY (no PNG assets):
  __modname__/path, source crop rect (x, y, w, h), scale, and tile shift [dx, dy].

Usage:
    python tools/extract_sprites.py <data-raw-dump.json> game-json/sprite-manifest.json
"""
import json
import sys


def clean_layer(spec):
    """Return a single normalized sprite layer dict, or None if skipped/invalid."""
    if not isinstance(spec, dict):
        return None
    if spec.get("draw_as_shadow") or spec.get("draw_as_glow") or spec.get("draw_as_light"):
        return None
    fn = spec.get("filename")
    if not fn or not isinstance(fn, str):
        return None
    w = spec.get("width")
    h = spec.get("height")
    if not w or not h:
        # Fallback to size array/int if used
        sz = spec.get("size")
        if isinstance(sz, list) and len(sz) == 2:
            w, h = sz[0], sz[1]
        elif isinstance(sz, (int, float)):
            w, h = int(sz), int(sz)
        else:
            return None
    pos = spec.get("position")
    x = int(spec.get("x", pos[0] if isinstance(pos, list) and len(pos) >= 2 else 0))
    y = int(spec.get("y", pos[1] if isinstance(pos, list) and len(pos) >= 2 else 0))
    shift = spec.get("shift", [0, 0])
    if isinstance(shift, dict):
        shift = [shift.get("x", 0), shift.get("y", 0)]
    elif not (isinstance(shift, list) and len(shift) >= 2):
        shift = [0, 0]
    scale = float(spec.get("scale", 1.0))
    out = {
        "file": fn,
        "x": x,
        "y": y,
        "w": int(w),
        "h": int(h),
        "scale": round(scale, 4),
        "shift": [round(float(shift[0]), 4), round(float(shift[1]), 4)],
    }
    return out


def extract_layers(node, direction=None):
    """Extract a list of draw-ordered non-shadow layers from a Factorio sprite/animation node."""
    if not isinstance(node, dict):
        return []
    if direction and direction in node and isinstance(node[direction], dict):
        return extract_layers(node[direction], None)
    if "layers" in node and isinstance(node["layers"], list):
        out = []
        for sub in node["layers"]:
            out.extend(extract_layers(sub, None))
        return out
    if "sheet" in node and isinstance(node["sheet"], dict):
        return extract_layers(node["sheet"], None)
    if "sheets" in node and isinstance(node["sheets"], list):
        out = []
        for sub in node["sheets"]:
            out.extend(extract_layers(sub, None))
        return out
    if "filename" in node:
        lay = clean_layer(node)
        return [lay] if lay else []
    # If node has north/east/south/west without explicit direction, pick north.
    for d in ("north", "east", "south", "west"):
        if d in node and isinstance(node[d], dict):
            return extract_layers(node[d], None)
    return []


def extract_belt(e):
    bas = e.get("belt_animation_set") or {}
    anim = bas.get("animation_set")
    lay = clean_layer(anim)
    if not lay:
        return None
    h = lay["h"]
    # Factorio belt_animation_set indices (1-based row numbers; default = Factorio 2.0 20-row sheet).
    dir_map = {
        "east": bas.get("east_index", 1),
        "west": bas.get("west_index", 2),
        "north": bas.get("north_index", 3),
        "south": bas.get("south_index", 4),
        "east_to_north": bas.get("east_to_north_index", 5),
        "north_to_east": bas.get("north_to_east_index", 6),
        "west_to_north": bas.get("west_to_north_index", 7),
        "north_to_west": bas.get("north_to_west_index", 8),
        "south_to_east": bas.get("south_to_east_index", 9),
        "east_to_south": bas.get("east_to_south_index", 10),
        "south_to_west": bas.get("south_to_west_index", 11),
        "west_to_south": bas.get("west_to_south_index", 12),
    }
    out = {}
    for dname, idx1 in dir_map.items():
        lcopy = dict(lay)
        lcopy["x"] = 0
        lcopy["y"] = max(0, int(idx1) - 1) * h
        out[dname] = [lcopy]
    return out


def extract_underground(e):
    st = e.get("structure") or {}
    bas = e.get("belt_animation_set") or {}
    belt_lay = clean_layer(bas.get("animation_set"))
    belt_idx = {
        "east": bas.get("east_index", 1),
        "west": bas.get("west_index", 2),
        "north": bas.get("north_index", 3),
        "south": bas.get("south_index", 4),
    }
    out = {}
    # Factorio underground-belt-structure.png sheet order:
    # Row 0 = direction_out: col 0:S, 1:W, 2:N, 3:E (curved back faces away from exit).
    # Row 1 = direction_in:  col 0:N, 1:E, 2:S, 3:W (flat opening faces the incoming belt).
    for prefix, key, cols in (
        ("in_", "direction_in", ("north", "east", "south", "west")),
        ("out_", "direction_out", ("south", "west", "north", "east")),
    ):
        node = st.get(key)
        lays = extract_layers(node, None)
        if not lays:
            continue
        lay = lays[0]
        for ci, dname in enumerate(cols):
            layers = []
            if belt_lay:
                bl = dict(belt_lay)
                bl["x"] = 0
                bl["y"] = max(0, int(belt_idx[dname]) - 1) * belt_lay["h"]
                layers.append(bl)
            lcopy = dict(lay)
            lcopy["x"] = ci * lay["w"]
            lcopy["y"] = lay["y"]
            layers.append(lcopy)
            out[prefix + dname] = layers
    return out if out else None


def extract_splitter(e):
    st = e.get("structure") or {}
    out = {}
    for dname in ("north", "east", "south", "west"):
        lays = extract_layers(st, dname)
        if lays:
            out[dname] = lays
    return out if out else None


PIPE_KEYS = {
    0: "straight_vertical_single",
    1: "ending_up",
    2: "ending_right",
    4: "ending_down",
    8: "ending_left",
    5: "straight_vertical",
    10: "straight_horizontal",
    3: "corner_up_right",
    9: "corner_up_left",
    6: "corner_down_right",
    12: "corner_down_left",
    11: "t_up",
    14: "t_down",
    7: "t_right",
    13: "t_left",
    15: "cross",
}


def extract_pipe(e):
    pics = e.get("pictures") or {}
    out = {}
    for mask, pkey in PIPE_KEYS.items():
        lays = extract_layers(pics.get(pkey), None)
        if lays:
            out[f"m{mask}"] = lays
    return out if out else None


def extract_ptg(e):
    pics = e.get("pictures") or {}
    out = {}
    for dname, alt in (("north", "up"), ("east", "right"), ("south", "down"), ("west", "left")):
        lays = extract_layers(pics.get(dname) or pics.get(alt), None)
        if lays:
            out[dname] = lays
    return out if out else None


def extract_inserter(e):
    out = {}
    plat = extract_layers(e.get("platform_picture"), None)
    if plat:
        out["default"] = plat
    hands = []
    for k in ("hand_base_picture", "hand_open_picture"):
        lay = clean_layer(e.get(k))
        if lay:
            hands.append(lay)
    if hands:
        out["hand"] = hands
    return out if out else None


def extract_machine(e):
    out = {}
    # 1. graphics_set.animation / idle_animation
    gs = e.get("graphics_set") or {}
    for key in ("animation", "idle_animation"):
        anim = gs.get(key)
        if isinstance(anim, dict):
            if any(d in anim for d in ("north", "east", "south", "west")):
                for d in ("north", "east", "south", "west"):
                    lays = extract_layers(anim, d)
                    if lays:
                        out[d] = lays
                if out:
                    return out
            lays = extract_layers(anim, None)
            if lays:
                out["default"] = lays
                return out
    # 2. graphics_set.animation_list (e.g. beacon)
    if isinstance(gs.get("animation_list"), list):
        lays = []
        for entry in gs["animation_list"]:
            if isinstance(entry, dict) and isinstance(entry.get("animation"), dict):
                lays.extend(extract_layers(entry["animation"], None))
        if lays:
            out["default"] = lays
            return out
    # 3. Direct animation / pictures / picture / structure
    for key in ("animation", "pictures", "picture", "platform_picture", "structure"):
        node = e.get(key)
        if not isinstance(node, dict):
            continue
        if any(d in node for d in ("north", "east", "south", "west")):
            for d in ("north", "east", "south", "west"):
                lays = extract_layers(node, d)
                if lays:
                    out[d] = lays
            if out:
                return out
        lays = extract_layers(node, None)
        if lays:
            out["default"] = lays
            return out
    return None


def main():
    if len(sys.argv) < 3:
        sys.exit("Usage: python tools/extract_sprites.py <data-raw-dump.json> <out-manifest.json>")
    src, dst = sys.argv[1], sys.argv[2]
    d = json.load(open(src, encoding="utf-8"))

    entities = {}
    for kind in (
        "assembling-machine", "furnace", "boiler", "generator",
        "solar-panel", "accumulator", "reactor", "beacon",
        "container", "logistic-container", "electric-pole",
        "pipe", "pipe-to-ground", "pump", "inserter",
        "transport-belt", "underground-belt", "splitter",
        "loader", "loader-1x1", "display-panel",
    ):
        for name, e in d.get(kind, {}).items():
            if kind == "transport-belt":
                spec = extract_belt(e)
            elif kind == "underground-belt":
                spec = extract_underground(e)
            elif kind == "splitter":
                spec = extract_splitter(e)
            elif kind == "pipe":
                spec = extract_pipe(e)
            elif kind == "pipe-to-ground":
                spec = extract_ptg(e)
            elif kind == "inserter":
                spec = extract_inserter(e)
            else:
                spec = extract_machine(e)
            if spec:
                entities[name] = spec

    def extract_icon(e):
        if isinstance(e.get("icon"), str):
            return {"file": e["icon"], "size": int(e.get("icon_size", 64))}
        icons_list = e.get("icons")
        if isinstance(icons_list, list) and icons_list and isinstance(icons_list[0], dict):
            fn = icons_list[0].get("icon")
            if isinstance(fn, str):
                sz = int(icons_list[0].get("icon_size", e.get("icon_size", 64)))
                return {"file": fn, "size": sz}
        return None

    icons = {}
    for kind in (
        "item", "tool", "ammo", "capsule", "gun", "armor", "module",
        "rail-planner", "item-with-entity-data", "repair-tool", "spidertron-remote",
    ):
        for name, e in d.get(kind, {}).items():
            ic = extract_icon(e)
            if ic:
                icons["item-" + name] = ic
    for name, e in d.get("fluid", {}).items():
        ic = extract_icon(e)
        if ic:
            icons["fluid-" + name] = ic
    for name, e in d.get("recipe", {}).items():
        ic = extract_icon(e)
        if ic:
            icons[name] = ic

    with open(dst, "w", encoding="utf-8") as f:
        json.dump({"entities": entities, "icons": icons}, f, separators=(",", ":"))
    print(f"Wrote {len(entities)} entity sprite specs and {len(icons)} icon specs to {dst}")


if __name__ == "__main__":
    main()

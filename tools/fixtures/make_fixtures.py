"""Builds the planner-import test fixtures (tools/fixtures/*.txt, *.yafc).

These are plans constructed here (SE + K2 recipes from game-json/data.json),
encoded the way each planner encodes its exports:

  Factory Planner  util/porter.lua: helpers.encode_string(helpers.table_to_json(t))
                   = base64(zlib(JSON)); table layout from backend/data/*.lua pack()
                   and backend/migrations (FP 2.0.x vs 2.1.x field names).
  Helmod           core/Converter.lua: helpers.encode_string(serpent.dump(model))
                   = base64(zlib(Lua)); serpent.dump is ported below (serpent 0.303,
                   compact, sparse, name "_", shared tables as "_.a=_.b" after the body).
  YAFC (CE)        Yafc.Model/Serialization/ShareString.cs:
                   base64(raw deflate("YAFC\\n<type>\\n<version>\\n\\n\\n" + JSON));
                   project files (.yafc) are the plain JSON of the Project.

Genuine strings (not made here) are in fp_genuine_*.txt: copied verbatim from
Factory Planner's repository (github.com/ClaudeMetz/FactoryPlanner, MIT):
  fp_genuine_dev_basic.txt        modfiles/backend/init.lua, dev_export_string
  fp_genuine_screenshot_floor.txt screenshots/automation/scenario/script.lua, line 42

Run: python tools/fixtures/make_fixtures.py
"""
import base64, json, os, re, zlib

HERE = os.path.dirname(os.path.abspath(__file__))


def write(name, text):
    with open(os.path.join(HERE, name), "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


def factorio_encode(text):  # helpers.encode_string
    return base64.b64encode(zlib.compress(text.encode("utf-8"), 9)).decode()


# ---------------------------------------------------------------------------
# Factory Planner
# ---------------------------------------------------------------------------

def proto(name, data_type, **extra):
    return dict(name=name, data_type=data_type, simplified=True, **extra)


def quality():
    return proto("normal", "qualities")


def fp_modules(mods):
    return {"class": "ModuleSet", "modules": [
        {"class": "Module", "proto": proto(n, "modules", category=n.rsplit("-module", 1)[0]), "quality_proto": quality(), "amount": a}
        for n, a in mods]}


def fp_line(recipe, machine, category="crafting", mods=(), beacon=None, v21=False):
    line = {"class": "Line",
            "recipe": {"class": "Recipe", "proto": proto(recipe, "recipes"), "temperatures": {}},
            "done": False, "active": True,
            "machine": {"class": "Machine", "proto": proto(machine, "machines", category=category),
                        "quality_proto": quality(), "module_set": fp_modules(mods)},
            "comment": ""}
    if not v21:  # FP 2.0.x: percentage, production_type, force_limit
        line["percentage"] = 100
        line["recipe"]["production_type"] = "produce"
        line["machine"]["force_limit"] = True
    if beacon:
        name, amount, bmods = beacon
        line["beacon"] = {"class": "Beacon", "proto": proto(name, "beacons"), "quality_proto": quality(),
                          "amount": amount, "module_set": fp_modules(bmods)}
        if v21:
            line["beacon"]["amount_per_machine"] = amount
    return line


# FP 2.0.x layout (Factorio 2.0): "products" of class TLProduct with defined_by/required_amount (per second).
fp20 = {
    "export_modset": {"base": "2.0.77", "factoryplanner": "2.0.45", "Krastorio2": "2.0.5", "space-exploration": "0.7.20"},
    "factories": [{
        "class": "Factory", "name": "[img=item/advanced-circuit] Red circuits", "matrix_free_items": {}, "blueprints": {},
        "notes": "", "productivity_boni": {},
        "products": [{"class": "TLProduct", "proto": proto("advanced-circuit", "items", category="item"),
                      "defined_by": "amount", "required_amount": 1.5}],
        "top_floor": {"class": "Floor", "level": 1, "lines": [
            fp_line("advanced-circuit", "assembling-machine-3", mods=[("productivity-module-2", 4)],
                    beacon=("beacon", 4, [("speed-module-2", 2)])),
            fp_line("electronic-circuit", "assembling-machine-2"),
            {"class": "Floor", "level": 2, "lines": [
                fp_line("copper-cable", "assembling-machine-2", mods=[("speed-module", 2)]),
                fp_line("copper-plate", "steel-furnace", category="smelting"),
                fp_line("impostor-copper-ore", "electric-mining-drill", category="basic-solid"),
            ]},
            fp_line("stone-tablet", "assembling-machine-1"),
        ]},
    }],
}
write("fp20_advanced_circuit.txt", factorio_encode(json.dumps(fp20, separators=(",", ":"))))

# FP 2.1.x layout: "items" with "definition" (belts / machines), solver on the floor.
fp21 = {
    "export_modset": {"base": "2.0.77", "factoryplanner": "2.1.22"},
    "factories": [
        {"class": "Factory", "name": "Gears on a belt", "blueprint_strings": {}, "notes": "", "productivity_boni": {},
         "items": [
             {"class": "FactoryItem", "proto": proto("iron-gear-wheel", "items", type="item"), "category": "product",
              "definition": {"type": "belts", "belt_count": 0.5, "belt_proto": proto("transport-belt", "belts"), "belt_stack": 1},
              "active": True},
             {"class": "FactoryItem", "proto": proto("iron-ore", "items", type="item"), "category": "ingredient",
              "definition": {"type": "amount", "amount": 0}, "active": True}],
         "top_floor": {"class": "Floor", "level": 1, "solver": "sequential", "gaussian_free_items": {}, "simplex_item_weights": {},
                       "lines": [fp_line("iron-gear-wheel", "assembling-machine-2", v21=True),
                                 fp_line("iron-plate", "stone-furnace", category="smelting", v21=True)]}},
        {"class": "Factory", "name": "Four circuit assemblers", "blueprint_strings": {}, "notes": "", "productivity_boni": {},
         "items": [{"class": "FactoryItem", "proto": proto("electronic-circuit", "items", type="item"), "category": "product",
                    "definition": {"type": "machines", "machine_count": 4}, "active": True}],
         "top_floor": {"class": "Floor", "level": 1, "solver": "sequential", "gaussian_free_items": {}, "simplex_item_weights": {},
                       "lines": [fp_line("electronic-circuit", "assembling-machine-3", v21=True),
                                 fp_line("copper-cable", "assembling-machine-3", v21=True)]}},
    ],
}
write("fp21_belts_and_machines.txt", factorio_encode(json.dumps(fp21, separators=(",", ":"))))

# A plan for another mod set: the import must list what is missing.
fp_missing = json.loads(json.dumps(fp20))
fp_missing["factories"][0]["top_floor"]["lines"][1]["recipe"]["proto"]["name"] = "holmium-plate"
fp_missing["factories"][0]["products"][0]["proto"]["name"] = "quantum-processor"
write("fp20_missing_recipe.txt", factorio_encode(json.dumps(fp_missing, separators=(",", ":"))))

# ---------------------------------------------------------------------------
# Helmod (serpent.dump port)
# ---------------------------------------------------------------------------

LUA_KEYWORDS = set("and break do else elseif end false for function goto if in local nil not or repeat return then true until while".split())


def lua_str(s):
    out = '"'
    for ch in s:
        if ch in '"\\':
            out += "\\" + ch
        elif ch == "\n":
            out += "\\n"
        elif ord(ch) < 32:
            out += "\\%d" % ord(ch)
        else:
            out += ch
    return out + '"'


def safestr(v):
    if isinstance(v, bool):
        return "true" if v else "false"
    if isinstance(v, int):
        return str(v)
    if isinstance(v, float):
        return "%.17g" % v
    return lua_str(v)


def serpent_dump(root):
    seen, sref = {}, ["local __={}"]

    def safename(path, name):
        n = "" if name is None else name
        plain = isinstance(n, str) and re.match(r"^[A-Za-z_][A-Za-z0-9_]*$", n) and n not in LUA_KEYWORDS
        safe = n if plain else "[" + safestr(n) + "]"
        return (path or "") + ("." if plain and path else "") + safe, safe

    def val2str(t, name, insref=None, path=None, plainindex=False):
        spath, sname = safename(path, name)
        if plainindex:
            tag = "" if isinstance(name, int) else name + "="
        else:
            tag = sname + "=" if name is not None else ""
        if isinstance(t, (dict, list)):
            if id(t) in seen:
                sref.append(spath + "=" + seen[id(t)])
                return tag + "nil"
            seen[id(t)] = insref or spath
            items = list(enumerate(t, 1)) if isinstance(t, list) else list(t.items())
            if not items:
                return tag + "{}"
            maxn = len(t) if isinstance(t, list) else 0
            out = [val2str(v, k, None, seen[id(t)], i < maxn) for i, (k, v) in enumerate(items)]
            return tag + "{" + ",".join(out) + "}"
        return tag + safestr(t)

    body = val2str(root, "_")
    tail = ";".join(sref) + ";" if len(sref) > 1 else ""
    return "do local " + body + ";" + tail + "return _;end"


def hm_recipe(rid, index, name, factory, modules=(), beacon=None, rtype="recipe"):
    r = {"class": "Recipe", "id": rid, "index": index, "name": name, "type": rtype, "count": 0, "production": 1,
         "factory": {"class": "Factory", "name": factory, "type": "entity", "amount": 0, "energy": 0, "speed": 0, "limit": 0,
                     "quality": "normal", "modules": [{"name": n, "quality": "normal", "amount": a} for n, a in modules]},
         "beacons": []}
    if beacon:
        n, amount, mods = beacon
        r["beacons"].append({"class": "Beacon", "name": n, "type": "entity", "amount": amount, "energy": 0, "combo": 4,
                             "per_factory": 1, "per_factory_constant": 0, "limit": 0, "quality": "normal",
                             "modules": [{"name": m, "quality": "normal", "amount": a} for m, a in mods]})
    return r


sub_block = {"class": "Block", "id": "block_2", "index": 2, "name": "kr-quartz", "type": "recipe", "owner": "player",
             "count": 1, "power": 0, "pollution": 0, "infos": {}, "ingredients": {}, "products": {},
             "children": {
                 "R3": hm_recipe("R3", 1, "kr-quartz", "kr-filtration-plant"),
                 "R4": hm_recipe("R4", 2, "kr-sand", "se-pulveriser"),
                 "R5": hm_recipe("R5", 3, "stone", "electric-mining-drill", rtype="resource"),
             }}
block_root = {"class": "Block", "id": "block_1", "index": 0, "name": "model_2", "owner": "player", "count": 1, "power": 0,
              "pollution": 0, "infos": {}, "ingredients": {},
              "products": {"kr-silicon": {"name": "kr-silicon", "type": "item", "count": 120, "state": 1, "input": 120}},
              "children": {
                  "R1": hm_recipe("R1", 1, "kr-silicon", "electric-furnace", modules=[("speed-module-2", 2)],
                                  beacon=("beacon", 2, [("speed-module", 2)])),
                  "block_2": sub_block,
              }}
helmod_model = {"class": "Model", "id": "model_2", "owner": "player", "time": 60, "version": 1, "index": 0,
                "block_root": block_root, "blocks": {"block_2": sub_block},  # shared table, as in Helmod
                "ingredients": {}, "resources": {}, "parameters": {"effects": {"speed": 0, "productivity": 0, "consumption": 0,
                                                                                "pollution": 0, "quality": 0}},
                "block_id": 2, "recipe_id": 5}
lua = serpent_dump(helmod_model)
assert "_.blocks.block_2=" in lua or "_.block_root.children.block_2=" in lua
write("helmod_silicon.txt", factorio_encode(lua))

# ---------------------------------------------------------------------------
# YAFC
# ---------------------------------------------------------------------------

def q(type_dot_name):  # "!Recipe.x!normal"
    return "!" + type_dot_name + "!normal"


def yafc_row(recipe, entity, mods=(), beacon=None, subgroup=None, old=False, enabled=True):
    ref = (lambda s: s) if old else q
    row = {"recipe": ref("Recipe." + recipe) if not recipe.startswith("Mechanics.") else ref(recipe),
           "entity": ref("Entity." + entity), "fuel": None, "fixedBuildings": 0, "enabled": enabled, "tag": 0,
           "modules": None, "subgroup": subgroup, "variants": []}
    if mods or beacon:
        row["modules"] = {"beacon": ref("Entity." + beacon[0]) if beacon else None,
                          "list": [{"module": ref("Item." + n), "fixedCount": c} for n, c in mods],
                          "beaconList": [{"module": ref("Item." + n), "fixedCount": c} for n, c in (beacon[1] if beacon else [])]}
    return row


def yafc_table(rows, links):
    return {"expanded": True, "links": links, "recipes": rows, "modules": None}


plastic_page = {
    "icon": q("Item.plastic-bar"), "name": "Plastic", "guid": "5f0c4a0e2b6a4c1a9a0c0f6f1d2e3a4b",
    "contentType": "Yafc.Model.ProductionTable",
    "content": yafc_table(
        [yafc_row("plastic-bar", "chemical-plant", mods=[("speed-module-2", 3)]),
         yafc_row("basic-oil-processing", "oil-refinery",
                  subgroup=yafc_table([yafc_row("Mechanics.pumping.crude-oil", "pumpjack")], [])),
         yafc_row("coal-liquefaction", "oil-refinery", enabled=False)],
        [{"goods": q("Item.plastic-bar"), "amount": 2.5, "algorithm": 0},
         {"goods": q("Fluid.petroleum-gas"), "amount": 0, "algorithm": 0}]),
}
share = "YAFC\nProjectPage\n2.21.0\n\n\n" + json.dumps(plastic_page, separators=(",", ":"))
comp = zlib.compressobj(9, zlib.DEFLATED, -15)
write("yafc_page_plastic.txt", base64.b64encode(comp.compress(share.encode()) + comp.flush()).decode())

# Project file: a summary page (ignored) and a page in the older "Recipe.x" form.
gear_page = {"icon": "Item.iron-gear-wheel", "name": "Gears", "guid": "0b7e2a9c6d1f4e3a8c5b2d0e9f1a7c3b",
             "contentType": "Yafc.Model.ProductionTable",
             "content": yafc_table([yafc_row("iron-gear-wheel", "assembling-machine-2", old=True),
                                    yafc_row("iron-plate", "steel-furnace", old=True)],
                                   [{"goods": "Item.iron-gear-wheel", "amount": 5, "algorithm": 0}])}
project = {"settings": {"milestones": [], "itemFlags": {}, "miningProductivity": 0},
           "preferences": {"time": 60, "itemUnit": 0, "fluidUnit": 0},
           "yafcVersion": "2.21.0",
           "pages": [{"name": "Summary", "guid": "1a2b3c4d5e6f40718293a4b5c6d7e8f9", "contentType": "Yafc.Model.Summary",
                      "content": {}}, gear_page, plastic_page],
           "displayPages": []}
write("yafc_project.yafc", json.dumps(project, indent=2))
print("fixtures written to", HERE)

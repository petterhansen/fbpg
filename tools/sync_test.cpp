// Test of the Factorio data converter (FactorioSync.cpp) on a small hand-made dump:
//   cmake --build build --config Release --target sync_test
//   build\Release\sync_test.exe
#include "FactorioSync.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <nlohmann/json.hpp>
#include <cmath>
#include <iostream>

using json = nlohmann::json;

namespace {
int failures = 0;

void check(bool ok, const std::string& what) {
    if (ok) return;
    ++failures;
    std::cout << "FAIL " << what << '\n';
}

void same(const json& got, const json& want, const std::string& what) {
    const bool ok = got.is_number() && want.is_number() ? std::abs(got.get<double>() - want.get<double>()) < 1e-6 : got == want;
    check(ok, what + ": got " + got.dump() + ", want " + want.dump());
}

void write(const QString& path, const std::string& text) {
    QFile f(path);
    check(f.open(QIODevice::WriteOnly) && f.write(text.data(), qint64(text.size())) == qint64(text.size()), "test setup: " + path.toStdString());
}

json read(const QString& path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return nullptr;
    return json::parse(f.readAll().toStdString(), nullptr, false);
}

json byId(const json& list, const std::string& id) {
    for (const auto& e : list)
        if (e["id"] == id) return e;
    return nullptr;
}

const char* kDump = R"JSON({
  "item-group": {"g": {"order": "a"}},
  "item-subgroup": {"s": {"group": "g", "order": "a"}},
  "item": {
    "ore": {"stack_size": 50, "subgroup": "s", "order": "z"},
    "assembler-b": {"stack_size": 50, "subgroup": "s", "order": "b", "place_result": "assembler-b"},
    "assembler-a": {"stack_size": 50, "subgroup": "s", "order": "a", "place_result": "assembler-a"},
    "boiler": {"stack_size": 50, "place_result": "boiler"},
    "heat-exchanger": {"stack_size": 50, "place_result": "heat-exchanger"},
    "offshore-pump": {"stack_size": 50, "place_result": "offshore-pump"},
    "steam-turbine": {"stack_size": 50, "place_result": "steam-turbine"},
    "solar-panel": {"stack_size": 50, "place_result": "solar-panel"},
    "nuclear-reactor": {"stack_size": 50, "place_result": "nuclear-reactor"},
    "fast-inserter": {"stack_size": 50, "place_result": "fast-inserter"},
    "cell": {"stack_size": 50, "fuel_value": "8GJ", "fuel_categories": ["antimatter"], "burnt_result": "ore"},
    "parameter-0": {"stack_size": 50, "parameter": true}
  },
  "fluid": {
    "water": {"heat_capacity": "2kJ", "default_temperature": 15},
    "steam": {"heat_capacity": "0.2kJ", "default_temperature": 15}
  },
  "assembling-machine": {
    "assembler-a": {"crafting_speed": 0.5, "crafting_categories": ["crafting"], "energy_usage": "75kW", "energy_source": {"type": "electric"},
                    "fluid_boxes": [{"production_type": "input", "pipe_connections": [{"position": [0, -1], "direction": 0, "flow_direction": "input"}]}]},
    "assembler-b": {"crafting_speed": 1, "crafting_categories": ["crafting"], "energy_source": {"type": "electric", "fuel_categories": ["chemical"]}},
    "assembler-a-grounded": {"crafting_speed": 1, "crafting_categories": ["crafting"], "placeable_by": {"item": "assembler-a", "count": 1}}
  },
  "boiler": {
    "boiler": {"energy_consumption": "1.8MW", "target_temperature": 165, "energy_source": {"type": "burner", "fuel_categories": ["chemical"]},
               "fluid_box": {"filter": "water", "pipe_connections": [{"position": [-1, 0.5], "direction": 12, "flow_direction": "input-output"}]},
               "output_fluid_box": {"filter": "steam", "pipe_connections": [{"position": [0, -0.5], "direction": 0, "flow_direction": "output"}]}},
    "heat-exchanger": {"energy_consumption": "10MW", "target_temperature": 500, "energy_source": {"type": "heat"},
               "fluid_box": {"filter": "water"}, "output_fluid_box": {"filter": "steam"}}
  },
  "offshore-pump": {"offshore-pump": {"pumping_speed": 20}},
  "generator": {"steam-turbine": {"fluid_usage_per_tick": 1, "maximum_temperature": 500, "energy_source": {"type": "electric"}, "fluid_box": {"filter": "steam"}}},
  "solar-panel": {"solar-panel": {"production": "60kW", "energy_source": {"type": "electric"}}},
  "reactor": {"nuclear-reactor": {"consumption": "40MW", "neighbour_bonus": 0.25, "energy_source": {"type": "burner", "fuel_categories": ["nuclear"]}}},
  "inserter": {"fast-inserter": {"rotation_speed": 0.04}},
  "electric-pole": {"small": {"supply_area_distance": 2.5}, "wire-only": {"supply_area_distance": 0}},
  "transport-belt": {"transport-belt": {"speed": 0.03125, "belt_animation_set": {"east_index": 3, "animation_set": {"filename": "belt.png", "width": 128, "height": 64}}}, "kr-fast": {"speed": 0.0625}},
  "pipe": {"pipe": {"pictures": {"cross": {"filename": "cross.png", "size": 128}}}},
  "underground-belt": {"underground-belt": {"structure": {"direction_in": {"sheet": {"filename": "ug.png", "width": 192, "height": 192, "y": 192}}}}},
  "beacon": {"beacon": {"graphics_set": {"animation_list": [
    {"animation": {"layers": [{"filename": "base.png", "width": 10, "height": 20, "shift": [0.5, -1]}, {"filename": "shadow.png", "width": 9, "height": 9, "draw_as_shadow": true}]}}]}}},
  "loader-1x1": {"loader": {"speed": 0.03125}, "loader-1x1": {"speed": 0.0625}, "kr-loader": {"speed": 0.0625}},
  "resource": {
    "ore": {"minable": {"result": "ore"}},
    "far": {"minable": {"results": [{"type": "item", "name": "cell"}, {"type": "item", "name": "ore"}]}}
  },
  "planet": {"nauvis": {"map_gen_settings": {"autoplace_settings": {"entity": {"settings": {"ore": {}}}}}}},
  "technology": {
    "t": {"effects": [{"type": "unlock-recipe", "recipe": "unlocked"}]},
    "off": {"enabled": false, "effects": [{"type": "unlock-recipe", "recipe": "unreachable"}]}
  },
  "recipe": {
    "chances": {"ingredients": [{"type": "item", "name": "ore", "amount": 2}, {"type": "fluid", "name": "water", "amount": 2.5}], "results": [
      {"type": "item", "name": "ore", "amount": 19.2},
      {"type": "item", "name": "ore", "amount": 4, "independent_probability": 0.25},
      {"type": "item", "name": "cell", "amount": 1, "shared_probability": {"min": 0.7, "max": 0.95}},
      {"type": "fluid", "name": "steam", "amount_min": 1, "amount_max": 2}]},
    "old-chance": {"ingredients": {}, "allow_productivity": true, "results": [{"type": "item", "name": "ore", "amount": 1, "probability": 0.5}]},
    "hidden-but-usable": {"hidden": true, "ingredients": {}, "results": [{"type": "item", "name": "ore", "amount": 1}]},
    "unlocked": {"enabled": false, "ingredients": {}, "results": [{"type": "item", "name": "ore", "amount": 1}]},
    "unreachable": {"enabled": false, "ingredients": {}, "results": [{"type": "item", "name": "ore", "amount": 1}]},
    "disabled": {"enabled": false, "ingredients": {}, "results": [{"type": "item", "name": "ore", "amount": 1}]},
    "parameter-0": {"parameter": true, "ingredients": {}, "results": [{"type": "item", "name": "ore", "amount": 1}]},
    "of-parameter": {"ingredients": [{"type": "item", "name": "parameter-0", "amount": 1}], "results": [{"type": "item", "name": "ore", "amount": 1}]},
    "no-machine": {"categories": ["by-magic"], "ingredients": {}, "results": [{"type": "item", "name": "ore", "amount": 1}]}
  }
})JSON";

void testConvert(const QString& dir) {
    const QString ref = dir + "/ref", out = dir + "/out";
    QDir().mkpath(ref);
    write(dir + "/dump.json", kDump);
    write(dir + "/item-locale.json", R"({"names": {"ore": "Shiny ore"}})");
    write(ref + "/data.json", R"({"items": [{"id": "item-ore", "name": "Old name"}, {"id": "item-cell", "name": "Power cell"}], "recipes": []})");
    // The probed boxes of assembler-a still fit; those of assembler-b belong to a machine that changed.
    write(ref + "/fluid-ports.json", R"({
      "machines": {"assembler-a": {"boxes": [{"type": "input", "conns": [[0, -1, 0]]}]}, "assembler-b": {"boxes": [{"type": "input", "conns": [[5, 5, 0]]}]}},
      "recipes": {"chances": {"in": ["water"], "out": ["steam"]}, "old-chance": {"in": ["water"], "out": []}},
      "recipe_boxes": {"assembler-a": {"chances": ["probed"], "old-chance": ["stale"]}, "assembler-b": {"chances": ["stale"]}}})");
    QString err, summary;
    check(FactorioSync::convertRawDump(dir + "/dump.json", ref, out, err, summary), "convert: " + err.toStdString());

    const json data = read(out + "/data.json"), ports = read(out + "/fluid-ports.json");
    if (!data.is_object() || !ports.is_object()) { check(false, "no output files"); return; }
    const json &items = data["items"], &recipes = data["recipes"];

    const json chances = byId(recipes, "chances");
    same(chances["out"]["item-ore"], 20, "same item listed twice adds up, whole amounts");
    same(chances["out"]["item-cell"], 0.25, "shared probability is the slice of the roll");
    same(chances["out"]["fluid-steam"], 1.5, "average of a range");
    same(chances["in"], {{"item-ore", 2.0}, {"fluid-water", 2.5}}, "ingredients");
    same(chances["producers"], {"item-assembler-a", "entity-assembler-a-grounded", "item-assembler-b"}, "producers in menu order, itemless ones as entity-");
    same(chances["disallowedEffects"], json::array({"productivity"}), "productivity needs permission");
    check(!byId(recipes, "old-chance").contains("disallowedEffects"), "allow_productivity");
    same(byId(recipes, "old-chance")["out"]["item-ore"], 0.5, "probability as written before 2.1");
    for (const char* id : {"hidden-but-usable", "unlocked", "boiler-steam", "offshore-pump-water"})
        check(!byId(recipes, id).is_null(), std::string("recipe expected: ") + id);
    for (const char* id : {"unreachable", "disabled", "parameter-0", "of-parameter", "no-machine"})
        check(byId(recipes, id).is_null(), std::string("recipe not expected: ") + id);
    same(byId(recipes, "boiler-steam")["out"]["fluid-steam"], 10, "steam per water");

    same(byId(items, "item-ore")["name"], "Shiny ore", "name from the locale dump");
    same(byId(items, "item-cell")["name"], "Power cell", "name from the shipped data");
    same(byId(items, "item-assembler-b")["name"], "Assembler b", "name from the id");
    same(byId(items, "item-cell")["fuel"], {{"value", 8000.0}, {"category", "antimatter"}, {"result", "item-ore"}}, "fuel");
    same(byId(items, "item-fast-inserter")["inserter"]["speed"], 900, "inserters turn in whole ticks");
    same(byId(items, "item-offshore-pump")["machine"]["speed"], 1200, "offshore pump speed");
    same(byId(items, "item-boiler")["machine"]["speed"], 6, "1.8 MW boiler: 60 steam/s");
    same(std::round(byId(items, "item-steam-turbine")["powerKW"].get<double>()), 5820, "turbine output from its steam");
    same(byId(items, "item-solar-panel")["powerKW"], 60, "solar panel output");
    same(byId(items, "item-nuclear-reactor")["neighbourBonus"], 0.25, "reactor neighbour bonus");
    same(byId(items, "item-boiler")["machine"]["type"], "burner", "boiler burns fuel");
    check(!byId(items, "item-assembler-b")["machine"].contains("fuelCategories"), "electric machines burn nothing");
    check(byId(items, "item-parameter-0").is_null(), "parameter items are left out");
    check(!byId(items, "entity-assembler-a-grounded").is_null(), "itemless machine is listed");

    same(ports["heat_powered"], json::array({"heat-exchanger"}), "heat-powered machines");
    same(ports["belt_loaders"], {{"transport-belt", "loader"}, {"kr-fast", "kr-loader"}}, "belt loaders");
    same(ports["nauvis_resources"], json::array({"ore"}), "resources on Nauvis");
    same(ports["offworld_items"], json::array({"item-cell"}), "items found only elsewhere");
    same(ports["resource_products"], {"item-cell", "item-ore"}, "resource products");
    same(ports["recipe_boxes"], {{"assembler-a", {{"chances", {"probed"}}}}}, "probe results kept only where they still apply");
    const json& boiler = ports["machines"]["boiler"]["boxes"];
    check(boiler[0].value("through", false) && !boiler[1].contains("through"), "only input-output connections pass fluid through");
    check(ports["poles"].contains("small") && !ports["poles"].contains("wire-only"), "poles without supply area are left out");

    const json sprites = read(out + "/sprite-manifest.json")["entities"];
    same(sprites["transport-belt"]["east"][0]["y"], 128, "belt sheet row given by the prototype");
    same(sprites["transport-belt"]["west"][0]["y"], 64, "belt sheet row by default");
    same(sprites["pipe"]["m15"][0]["file"], "cross.png", "pipe shapes");
    same(sprites["underground-belt"]["in_south"][0]["x"], 384, "underground entrance column");
    same(sprites["beacon"]["default"], json::array({{{"file", "base.png"}, {"x", 0}, {"y", 0}, {"w", 10}, {"h", 20}, {"scale", 1.0}, {"shift", {0.5, -1.0}}}}),
         "beacon layers without shadows");
}

void testFailures(const QString& dir) {
    QString err, summary;
    write(dir + "/cut.json", std::string(kDump).substr(0, 900));
    check(!FactorioSync::convertRawDump(dir + "/cut.json", {}, dir + "/bad", err, summary) && !err.isEmpty(), "truncated dump is an error");
    err.clear();
    write(dir + "/empty.json", "{}");
    check(!FactorioSync::convertRawDump(dir + "/empty.json", {}, dir + "/bad", err, summary) && !err.isEmpty(), "dump without recipes is an error");
    err.clear();
    write(dir + "/odd.json", R"({"item": {"a": {"stack_size": "many"}}})");
    check(!FactorioSync::convertRawDump(dir + "/odd.json", {}, dir + "/bad", err, summary) && !err.isEmpty(), "unexpected types are an error, not a crash");
    err.clear();
    QDir().mkpath(dir + "/blocked/data.json"); // a folder where the file should go
    check(!FactorioSync::convertRawDump(dir + "/dump.json", {}, dir + "/blocked", err, summary) && !err.isEmpty(), "failed write is an error");
}

void testInstall(const QString& dir) {
    const QString target = dir + "/live";
    auto make = [&](const QString& path, const char* text) { QDir().mkpath(path); write(path + "/f.json", text); };
    QString err;
    for (const char* v : {"1", "2", "3"}) {
        make(dir + "/next", v);
        check(FactorioSync::installDataDir(dir + "/next", target, err), "install: " + err.toStdString());
        same(read(target + "/f.json"), json::parse(v), "installed version");
    }
    same(read(target + ".bak/f.json"), 2, "one backup, of the previous version");
    check(!FactorioSync::installDataDir(dir + "/missing", target, err) && !err.isEmpty(), "missing source is an error");
    same(read(target + "/f.json"), 3, "failed install leaves the live data in place");
}
} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QTemporaryDir tmp;
    // Non-ASCII on purpose: user names end up in these paths.
    const QString dir = tmp.path() + QString::fromUtf8("/Prüfung");
    QDir().mkpath(dir);
    testConvert(dir);
    testFailures(dir);
    testInstall(dir);
    std::cout << (failures ? std::to_string(failures) + " failed" : std::string("all passed")) << '\n';
    return failures ? 1 : 0;
}

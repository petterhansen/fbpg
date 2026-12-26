#include "FactorioSync.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QProcessEnvironment>
#include <QSaveFile>
#include <QTemporaryDir>
#include <QTextStream>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using json = nlohmann::json;

namespace {

// Parse Factorio energy strings like "150kW", "2.5MW", "4MJ", "500J" -> kW or MJ.
double parseEnergyKW(const json& v) {
    if (v.is_number()) return v.get<double>() / 1000.0;
    if (!v.is_string()) return 0.0;
    std::string s = v.get<std::string>();
    if (s.empty()) return 0.0;
    size_t idx = 0;
    double val = 0.0;
    try { val = std::stod(s, &idx); } catch (...) { return 0.0; }
    std::string unit = s.substr(idx);
    if (unit == "W" || unit == "J") return val / 1000.0;
    if (unit == "kW" || unit == "kJ") return val;
    if (unit == "MW" || unit == "MJ") return val * 1000.0;
    if (unit == "GW" || unit == "GJ") return val * 1e6;
    if (unit == "TW" || unit == "TJ") return val * 1e9;
    return val;
}

double parseFuelMJ(const json& v) {
    return parseEnergyKW(v) / 1000.0; // kJ -> MJ
}

std::string prettifyName(const std::string& raw) {
    std::string s = raw;
    for (const char* p : {"kr-", "se-"}) {
        if (s.rfind(p, 0) == 0) { s = s.substr(std::strlen(p)); break; }
    }
    for (char& c : s) if (c == '-' || c == '_') c = ' ';
    if (!s.empty() && s[0] >= 'a' && s[0] <= 'z') s[0] = static_cast<char>(s[0] - 'a' + 'A');
    return s;
}

std::pair<int, int> boxSize(const json& e, int defW = 3, int defH = 3) {
    if (!e.contains("collision_box") || !e["collision_box"].is_array() || e["collision_box"].size() < 2)
        return {defW, defH};
    const auto& cb = e["collision_box"];
    if (!cb[0].is_array() || !cb[1].is_array() || cb[0].size() < 2 || cb[1].size() < 2)
        return {defW, defH};
    double w = cb[1][0].get<double>() - cb[0][0].get<double>();
    double h = cb[1][1].get<double>() - cb[0][1].get<double>();
    return {std::max(1, static_cast<int>(std::ceil(w - 1e-6))),
            std::max(1, static_cast<int>(std::ceil(h - 1e-6)))};
}

// Lua tables arrive as arrays, or as {} when empty.
const json& listOf(const json& e, const char* key) {
    static const json empty = json::array();
    return e.contains(key) && e[key].is_array() ? e[key] : empty;
}

const json& tableOf(const json& e, const char* key) {
    static const json empty = json::object();
    return e.contains(key) && e[key].is_object() ? e[key] : empty;
}

bool flagOf(const json& e, const char* key, bool def = false) {
    return e.contains(key) && e[key].is_boolean() ? e[key].get<bool>() : def;
}

std::string stringOf(const json& e, const char* key, const char* def = "") {
    return e.contains(key) && e[key].is_string() ? e[key].get<std::string>() : def;
}

double numOf(const json& e, const char* key, double def) {
    return e.contains(key) && e[key].is_number() ? e[key].get<double>() : def;
}

// Entity sprites. Mirrors tools/extract_sprites.py: both write the same manifest.
constexpr const char* kDirs[] = {"north", "east", "south", "west"};

json cleanLayer(const json& lay) {
    if (!lay.is_object()) return nullptr;
    if (flagOf(lay, "draw_as_shadow") || flagOf(lay, "draw_as_glow") || flagOf(lay, "draw_as_light")) return nullptr;
    std::string fn = stringOf(lay, "filename");
    if (fn.empty() && !listOf(lay, "filenames").empty() && lay["filenames"][0].is_string()) fn = lay["filenames"][0].get<std::string>();
    if (fn.empty() && !listOf(lay, "stripes").empty()) fn = stringOf(lay["stripes"][0], "filename");
    if (fn.empty()) return nullptr;
    // A pair written as [x, y] or {x=, y=}.
    auto pairOf = [&](const char* key) -> std::pair<double, double> {
        const json& l = listOf(lay, key);
        if (l.size() >= 2 && l[0].is_number() && l[1].is_number()) return {l[0].get<double>(), l[1].get<double>()};
        return {numOf(tableOf(lay, key), "x", 0.0), numOf(tableOf(lay, key), "y", 0.0)};
    };
    double w = numOf(lay, "width", 0.0), h = numOf(lay, "height", 0.0);
    if (w <= 0.0 || h <= 0.0) std::tie(w, h) = pairOf("size");
    if (w <= 0.0 || h <= 0.0) w = h = numOf(lay, "size", 0.0);
    if (w <= 0.0 || h <= 0.0) return nullptr;
    const auto position = pairOf("position"), shift = pairOf("shift");
    auto round4 = [](double v) { return std::round(v * 1e4) / 1e4; };
    return {
        {"file", fn},
        {"x", static_cast<int>(numOf(lay, "x", position.first))},
        {"y", static_cast<int>(numOf(lay, "y", position.second))},
        {"w", static_cast<int>(w)},
        {"h", static_cast<int>(h)},
        {"scale", round4(numOf(lay, "scale", 1.0))},
        {"shift", {round4(shift.first), round4(shift.second)}}
    };
}

json extractLayers(const json& node, const std::string& dir = "") {
    json out = json::array();
    if (!node.is_object()) return out;
    if (!dir.empty() && node.contains(dir) && node[dir].is_object()) return extractLayers(node[dir]);
    if (node.contains("sheet") && node["sheet"].is_object() && !node.contains("layers")) return extractLayers(node["sheet"]);
    for (const char* key : {"layers", "sheets"})
        if (node.contains(key) && node[key].is_array()) {
            for (const auto& sub : node[key])
                for (auto& lay : extractLayers(sub)) out.push_back(std::move(lay));
            return out;
        }
    if (node.contains("filename") || node.contains("filenames") || node.contains("stripes")) {
        if (json lay = cleanLayer(node); !lay.is_null()) out.push_back(std::move(lay));
        return out;
    }
    for (const char* d : kDirs)
        if (node.contains(d) && node[d].is_object()) return extractLayers(node[d]);
    return out;
}

// Adds each direction of a sprite node to `spec`, or "default" if it has none.
bool addDirections(json& spec, const json& node) {
    if (!node.is_object()) return false;
    for (const char* d : kDirs)
        if (node.contains(d))
            if (json lays = extractLayers(node, d); !lays.empty()) spec[d] = std::move(lays);
    if (!spec.empty()) return true;
    if (json lays = extractLayers(node); !lays.empty()) spec["default"] = std::move(lays);
    return !spec.empty();
}

// The belt sheet has one row per direction and curve; these are the 1-based rows.
json beltRow(const json& e, const json& sheet, const char* name, int defaultRow) {
    json lay = sheet;
    lay["x"] = 0;
    const int row = static_cast<int>(numOf(tableOf(e, "belt_animation_set"), (std::string(name) + "_index").c_str(), defaultRow));
    lay["y"] = std::max(0, row - 1) * sheet["h"].get<int>();
    return lay;
}

json beltSpec(const json& e) {
    json spec = json::object();
    const json sheet = cleanLayer(tableOf(tableOf(e, "belt_animation_set"), "animation_set"));
    if (sheet.is_null()) return spec;
    int row = 0;
    for (const char* name : {"east", "west", "north", "south", "east_to_north", "north_to_east", "west_to_north",
                             "north_to_west", "south_to_east", "east_to_south", "south_to_west", "west_to_south"})
        spec[name] = json::array({beltRow(e, sheet, name, ++row)});
    return spec;
}

json undergroundSpec(const json& e) {
    json spec = json::object();
    const json sheet = cleanLayer(tableOf(tableOf(e, "belt_animation_set"), "animation_set"));
    const std::map<std::string, int> beltRows = {{"east", 1}, {"west", 2}, {"north", 3}, {"south", 4}};
    // Column order in underground-belt-structure.png: entrances N E S W, exits S W N E.
    const std::pair<const char*, std::vector<const char*>> ends[] = {
        {"direction_in", {"north", "east", "south", "west"}}, {"direction_out", {"south", "west", "north", "east"}}};
    for (const auto& [key, columns] : ends) {
        const json lays = extractLayers(tableOf(tableOf(e, "structure"), key));
        if (lays.empty()) continue;
        for (size_t col = 0; col < columns.size(); ++col) {
            json out = json::array();
            if (!sheet.is_null()) out.push_back(beltRow(e, sheet, columns[col], beltRows.at(columns[col])));
            json end = lays[0];
            end["x"] = static_cast<int>(col) * end["w"].get<int>();
            out.push_back(std::move(end));
            spec[std::string(key).substr(10) + "_" + columns[col]] = std::move(out);
        }
    }
    return spec;
}

// "m<mask>" per set of connected sides: 1 north, 2 east, 4 south, 8 west.
json pipeSpec(const json& e) {
    static const std::pair<int, const char*> shapes[] = {
        {0, "straight_vertical_single"}, {1, "ending_up"}, {2, "ending_right"}, {4, "ending_down"}, {8, "ending_left"},
        {5, "straight_vertical"}, {10, "straight_horizontal"}, {3, "corner_up_right"}, {9, "corner_up_left"},
        {6, "corner_down_right"}, {12, "corner_down_left"}, {11, "t_up"}, {14, "t_down"}, {7, "t_right"}, {13, "t_left"}, {15, "cross"}};
    json spec = json::object();
    for (const auto& [mask, key] : shapes)
        if (json lays = extractLayers(tableOf(tableOf(e, "pictures"), key)); !lays.empty())
            spec["m" + std::to_string(mask)] = std::move(lays);
    return spec;
}

json pipeToGroundSpec(const json& e) {
    json spec = json::object();
    const json& pics = tableOf(e, "pictures");
    for (const auto& [dir, alt] : {std::pair{"north", "up"}, std::pair{"east", "right"}, std::pair{"south", "down"}, std::pair{"west", "left"}})
        if (json lays = extractLayers(tableOf(pics, pics.contains(dir) ? dir : alt)); !lays.empty()) spec[dir] = std::move(lays);
    return spec;
}

json inserterSpec(const json& e) {
    json spec = json::object();
    if (json platform = extractLayers(tableOf(e, "platform_picture")); !platform.empty()) spec["default"] = std::move(platform);
    json hand = json::array();
    for (const char* key : {"hand_base_picture", "hand_open_picture"})
        if (json lay = cleanLayer(tableOf(e, key)); !lay.is_null()) hand.push_back(std::move(lay));
    if (!hand.empty()) spec["hand"] = std::move(hand);
    return spec;
}

json machineSpec(const json& e) {
    json spec = json::object();
    const json& gs = tableOf(e, "graphics_set");
    for (const char* key : {"animation", "idle_animation"})
        if (addDirections(spec, tableOf(gs, key))) return spec;
    json parts = json::array(); // beacons
    for (const auto& entry : listOf(gs, "animation_list"))
        for (auto& lay : extractLayers(tableOf(entry, "animation"))) parts.push_back(std::move(lay));
    if (!parts.empty()) return {{"default", std::move(parts)}};
    for (const char* key : {"animation", "pictures", "picture", "platform_picture", "structure"})
        if (addDirections(spec, tableOf(e, key))) return spec;
    return spec;
}

json entitySprites(const std::string& kind, const json& e) {
    if (kind == "transport-belt") return beltSpec(e);
    if (kind == "underground-belt") return undergroundSpec(e);
    if (kind == "pipe") return pipeSpec(e);
    if (kind == "pipe-to-ground") return pipeToGroundSpec(e);
    if (kind == "inserter") return inserterSpec(e);
    if (kind == "splitter") {
        json spec = json::object();
        for (const char* d : kDirs)
            if (json lays = extractLayers(tableOf(e, "structure"), d); !lays.empty()) spec[d] = std::move(lays);
        return spec;
    }
    return machineSpec(e);
}

json extractIcon(const json& e) {
    if (e.contains("icon") && e["icon"].is_string())
        return {{"file", e["icon"].get<std::string>()}, {"size", e.value("icon_size", 64)}};
    if (e.contains("icons") && e["icons"].is_array() && !e["icons"].empty() && e["icons"][0].is_object()) {
        const auto& first = e["icons"][0];
        if (first.contains("icon") && first["icon"].is_string())
            return {{"file", first["icon"].get<std::string>()}, {"size", first.value("icon_size", e.value("icon_size", 64))}};
    }
    return nullptr;
}

// Reads a JSON file through Qt, so paths with non-ASCII characters work. Discarded on failure.
json readJson(const QString& path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return json(json::value_t::discarded);
    const QByteArray bytes = f.readAll();
    return json::parse(bytes.begin(), bytes.end(), nullptr, false);
}

// Writes the whole file or leaves the old one in place.
bool writeJson(const QString& path, const json& j, QString& errOut) {
    const std::string text = j.dump();
    QSaveFile f(path);
    if (f.open(QIODevice::WriteOnly) && f.write(text.data(), qint64(text.size())) == qint64(text.size()) && f.commit())
        return true;
    errOut = "Cannot write " + path + ": " + f.errorString();
    return false;
}

std::string prefixedId(const json& entry) {
    return (stringOf(entry, "type", "item") == "fluid" ? "fluid-" : "item-") + stringOf(entry, "name");
}

// Average amount one craft yields. Item amounts are whole numbers in the game
// (19.2 is read as 19); a result can roll on its own (independent_probability,
// plain probability before 2.1) or own a slice of one shared roll.
double expectedAmount(const json& res) {
    const bool item = stringOf(res, "type", "item") != "fluid";
    auto whole = [&](double v) { return item ? std::floor(v + 1e-9) : v; };
    double amt = res.contains("amount") ? whole(numOf(res, "amount", 1.0))
                                        : 0.5 * (whole(numOf(res, "amount_min", 1.0)) + whole(numOf(res, "amount_max", 1.0)));
    amt += numOf(res, "extra_count_fraction", 0.0);
    amt *= numOf(res, "independent_probability", numOf(res, "probability", 1.0));
    if (res.contains("shared_probability") && res["shared_probability"].is_object()) {
        const json& sp = res["shared_probability"];
        amt *= std::max(0.0, numOf(sp, "max", 1.0) - numOf(sp, "min", 0.0));
    }
    return amt;
}

// Items per minute at stack size 1: an inserter turns a whole number of ticks per half turn.
double inserterSpeed(double rotationSpeed) {
    const double halfTurn = std::max(1.0, std::floor(0.5 / rotationSpeed + 1e-6));
    return 21600.0 / (2.0 * halfTurn);
}

} // namespace

namespace FactorioSync {

QString findFactorioExe() {
    QStringList cands;
    QString env = qEnvironmentVariable("FBPG_FACTORIO_EXE");
    if (!env.isEmpty()) cands << env;
    QString dataEnv = qEnvironmentVariable("FBPG_FACTORIO_DATA");
    if (!dataEnv.isEmpty()) cands << QDir(dataEnv + "/../bin/x64/factorio.exe").canonicalPath();
    cands << "E:/SteamLibrary/steamapps/common/Factorio/bin/x64/factorio.exe"
          << "D:/SteamLibrary/steamapps/common/Factorio/bin/x64/factorio.exe"
          << "C:/Program Files (x86)/Steam/steamapps/common/Factorio/bin/x64/factorio.exe"
          << "C:/Program Files/Steam/steamapps/common/Factorio/bin/x64/factorio.exe"
          << "C:/Program Files/Factorio/bin/x64/factorio.exe";
    for (const QString& p : cands) {
        if (!p.isEmpty() && QFileInfo::exists(p)) return p;
    }
    return {};
}

QString findFactorioModsDir() {
    QString env = qEnvironmentVariable("FBPG_FACTORIO_MODS");
    if (!env.isEmpty() && QDir(env).exists()) return env;
    QString appData = qEnvironmentVariable("APPDATA");
    if (!appData.isEmpty() && QDir(appData + "/Factorio/mods").exists())
        return appData + "/Factorio/mods";
    return {};
}

static bool convert(const QString& rawDumpPath, const QString& referenceDir, const QString& outGameJsonDir,
                    QString& errOut, QString& summaryOut) {
    const json d = readJson(rawDumpPath);
    if (d.is_discarded() || !d.is_object()) {
        errOut = "Cannot read the Factorio data dump: " + rawDumpPath;
        return false;
    }

    QDir outDir(outGameJsonDir);
    if (!outDir.exists() && !outDir.mkpath(".")) {
        errOut = "Cannot create output directory: " + outGameJsonDir;
        return false;
    }

    // The shipped data fills in what a dump cannot tell: results of in-game probes and,
    // when there is no locale dump, display names.
    json refData = json::object(), refPorts = json::object();
    if (!referenceDir.isEmpty()) {
        refData = readJson(QDir(referenceDir).filePath("data.json"));
        refPorts = readJson(QDir(referenceDir).filePath("fluid-ports.json"));
        if (!refData.is_object()) refData = json::object();
        if (!refPorts.is_object()) refPorts = json::object();
    }
    std::unordered_map<std::string, std::string> refItemNames, refRecipeNames;
    for (const auto& i : listOf(refData, "items")) refItemNames[stringOf(i, "id")] = stringOf(i, "name");
    for (const auto& r : listOf(refData, "recipes")) refRecipeNames[stringOf(r, "id")] = stringOf(r, "name");
    const QDir dumpDir = QFileInfo(rawDumpPath).dir();
    auto localeNames = [&](const char* kind) {
        const json l = readJson(dumpDir.filePath(QString(kind) + "-locale.json"));
        return l.is_object() ? json(tableOf(l, "names")) : json(json::object());
    };
    const json itemLocale = localeNames("item"), fluidLocale = localeNames("fluid"),
               recipeLocale = localeNames("recipe"), entityLocale = localeNames("entity");
    auto displayName = [](const json& locale, const std::string& name,
                          const std::unordered_map<std::string, std::string>& ref, const std::string& refId) {
        std::string s = stringOf(locale, name.c_str());
        if (!s.empty()) return s;
        auto it = ref.find(refId);
        return it != ref.end() && !it->second.empty() ? it->second : prettifyName(name);
    };

    // -------------------------------------------------------------------------
    // 1. Build data.json (items, fluids, machines, belts, inserters, modules, beacons, recipes)
    // -------------------------------------------------------------------------
    std::unordered_map<std::string, json> entityByName;
    std::unordered_map<std::string, std::string> entityTypeByName;

    static const char* const kItemKinds[] = {"item", "tool", "ammo", "capsule", "gun", "armor", "module",
                                             "rail-planner", "item-with-entity-data", "repair-tool", "spidertron-remote"};
    std::unordered_map<std::string, const json*> itemByName;
    for (const char* k : kItemKinds)
        for (const auto& [name, proto] : tableOf(d, k).items())
            if (proto.is_object()) itemByName.emplace(name, &proto);

    // The game's own menu order: group, subgroup, prototype order, name.
    using SortKey = std::tuple<std::string, std::string, std::string, std::string>;
    auto sortKey = [&](const std::string& name, const json& proto) -> SortKey {
        const json& sub = tableOf(tableOf(d, "item-subgroup"), stringOf(proto, "subgroup", "other").c_str());
        const json& group = tableOf(tableOf(d, "item-group"), stringOf(sub, "group", "other").c_str());
        return {stringOf(group, "order"), stringOf(sub, "order"), stringOf(proto, "order"), name};
    };

    // A machine without an item of its own (the grounded form of a space machine) is "entity-<name>".
    auto machineId = [&](const std::string& name) { return (itemByName.count(name) ? "item-" : "entity-") + name; };
    struct Producer { SortKey key; bool variant; std::string id; };
    std::unordered_map<std::string, std::vector<Producer>> catToProducers;
    std::unordered_set<std::string> fixedRecipes;

    auto indexEntityKind = [&](const char* kind) {
        for (const auto& [name, e] : tableOf(d, kind).items()) {
            if (!e.is_object()) continue;
            entityByName[name] = e;
            entityTypeByName[name] = kind;
            if (const std::string fixed = stringOf(e, "fixed_recipe"); !fixed.empty()) fixedRecipes.insert(fixed);
            // Sorted like the item that places it.
            std::string placer = name;
            if (!itemByName.count(placer)) placer = stringOf(tableOf(e, "placeable_by"), "item");
            auto item = itemByName.find(placer);
            const SortKey key = item != itemByName.end() ? sortKey(placer, *item->second) : SortKey{"~", "", "", name};
            for (const auto& cat : listOf(e, "crafting_categories"))
                if (cat.is_string()) catToProducers[cat.get<std::string>()].push_back({key, placer != name, machineId(name)});
        }
    };
    for (const char* k : {"assembling-machine", "furnace", "rocket-silo", "lab", "mining-drill",
                          "boiler", "generator", "burner-generator", "solar-panel", "accumulator", "reactor", "heat-pipe", "beacon",
                          "transport-belt", "underground-belt", "splitter", "loader", "loader-1x1",
                          "inserter", "pipe", "pipe-to-ground", "pump", "offshore-pump",
                          "electric-pole", "container", "logistic-container", "storage-tank"}) {
        indexEntityKind(k);
    }

    // Boilers turn 1 water into this much steam; how fast depends on their power.
    auto heatCapacityKJ = [&](const std::string& fluid) {
        return parseEnergyKW(tableOf(tableOf(d, "fluid"), fluid.c_str()).value("heat_capacity", json("1kJ")));
    };
    const double steamPerWater = heatCapacityKJ("steam") > 0.0 ? heatCapacityKJ("water") / heatCapacityKJ("steam") : 10.0;
    auto boilsWater = [&](const json& e) {
        return stringOf(e, "mode", "output-to-separate-pipe") == "output-to-separate-pipe" &&
               stringOf(tableOf(e, "fluid_box"), "filter") == "water" &&
               stringOf(tableOf(e, "output_fluid_box"), "filter") == "steam";
    };

    auto machineJson = [&](const json& ent, const std::string& et) {
        auto [w, h] = boxSize(ent, 3, 3);
        const json& es = tableOf(ent, "energy_source");
        const std::string source = stringOf(es, "type");
        double speed = numOf(ent, "crafting_speed", 1.0);
        const char* power = "energy_usage";
        if (et == "mining-drill") speed = numOf(ent, "mining_speed", 1.0);
        else if (et == "lab") speed = numOf(ent, "researching_speed", 1.0);
        else if (et == "offshore-pump") speed = numOf(ent, "pumping_speed", 1.0) * 60.0;
        else if (et == "rocket-silo" && ent.contains("active_energy_usage")) power = "active_energy_usage";
        else if (et == "boiler") power = "energy_consumption";
        else if (et == "reactor") power = "consumption";
        else if (et == "burner-generator") power = "max_power_output";
        const double usage = ent.contains(power) ? parseEnergyKW(ent[power]) : 0.0;
        if (et == "boiler" && boilsWater(ent)) {
            const double degrees = numOf(ent, "target_temperature", 165.0) -
                                   numOf(tableOf(tableOf(d, "fluid"), "steam"), "default_temperature", 15.0);
            const double perCraft = steamPerWater * degrees * heatCapacityKJ("steam");
            if (perCraft > 0.0) speed = usage / perCraft;
        }
        json m = {{"speed", speed}, {"size", {w, h}}, {"entityType", et}};
        if (const int moduleSlots = static_cast<int>(numOf(ent, "module_slots", 0.0)); moduleSlots > 0) m["modules"] = moduleSlots;
        if (usage > 0.0) m["usage"] = usage;
        if (!source.empty() && source != "heat" && source != "void") m["type"] = source;
        const json& burner = et == "burner-generator" ? tableOf(ent, "burner") : es;
        if (stringOf(burner, "type", "burner") == "burner") {
            if (!listOf(burner, "fuel_categories").empty()) m["fuelCategories"] = burner["fuel_categories"];
            else if (source == "burner") m["fuelCategories"] = json::array({stringOf(burner, "fuel_category", "chemical")});
        }
        return m;
    };
    // Peak electric output of a generator or solar panel.
    auto generatorKW = [&](const json& ent, const std::string& et) {
        if (et == "solar-panel") return ent.contains("production") ? parseEnergyKW(ent["production"]) : 0.0;
        if (et != "generator") return 0.0;
        if (ent.contains("max_power_output")) return parseEnergyKW(ent["max_power_output"]);
        if (flagOf(ent, "burns_fluid")) return 0.0; // depends on the fluid
        const std::string fluid = stringOf(tableOf(ent, "fluid_box"), "filter", "steam");
        const double degrees = numOf(ent, "maximum_temperature", 0.0) - numOf(tableOf(tableOf(d, "fluid"), fluid.c_str()), "default_temperature", 15.0);
        return std::max(0.0, numOf(ent, "fluid_usage_per_tick", 0.0) * 60.0 * degrees * heatCapacityKJ(fluid.c_str()) * numOf(ent, "effectivity", 1.0));
    };
    auto isMachineKind = [](const std::string& et) {
        for (const char* k : {"assembling-machine", "furnace", "rocket-silo", "boiler", "mining-drill", "lab", "generator",
                              "burner-generator", "reactor", "offshore-pump"})
            if (et == k) return true;
        return false;
    };

    json itemsArr = json::array();
    auto emitItem = [&](const std::string& rawName, const json& proto) {
        json itObj;
        itObj["id"] = "item-" + rawName;
        itObj["name"] = displayName(itemLocale, rawName, refItemNames, "item-" + rawName);
        itObj["stack"] = proto.value("stack_size", 50);
        if (proto.contains("fuel_value")) {
            const double mj = parseFuelMJ(proto["fuel_value"]);
            if (mj > 0.0) {
                const json& cats = listOf(proto, "fuel_categories");
                json fuel = {{"value", mj},
                             {"category", !cats.empty() && cats[0].is_string() ? cats[0].get<std::string>()
                                                                               : stringOf(proto, "fuel_category", "chemical")}};
                if (const std::string burnt = stringOf(proto, "burnt_result"); !burnt.empty()) fuel["result"] = "item-" + burnt;
                itObj["fuel"] = std::move(fuel);
            }
        }
        if (proto.contains("effect") && proto["effect"].is_object()) {
            json mod = json::object();
            for (const char* k : {"speed", "productivity", "consumption", "pollution", "quality"})
                if (proto["effect"].contains(k) && proto["effect"][k].is_number()) mod[k] = proto["effect"][k];
            if (!mod.empty()) itObj["module"] = std::move(mod);
        }
        const std::string place = stringOf(proto, "place_result");
        if (!place.empty() && entityByName.count(place)) {
            const json& ent = entityByName[place];
            const std::string& et = entityTypeByName[place];
            if (et == "transport-belt") {
                itObj["belt"] = {{"speed", std::round(ent.value("speed", 0.0) * 480.0 * 1000.0) / 1000.0}};
            } else if (et == "inserter") {
                json ins = {{"speed", inserterSpeed(numOf(ent, "rotation_speed", 0.014))}, {"stack", 0}};
                if (flagOf(ent, "bulk")) ins["category"] = "bulk";
                itObj["inserter"] = std::move(ins);
            } else if (et == "beacon") {
                auto [w, h] = boxSize(ent, 3, 3);
                json bc = {
                    {"effectivity", ent.value("distribution_effectivity", 0.5)},
                    {"modules", ent.value("module_slots", 2)},
                    {"range", static_cast<int>(std::round(ent.value("supply_area_distance", 3.0)))},
                    {"size", {w, h}}
                };
                if (ent.contains("profile") && ent["profile"].is_array()) bc["profile"] = ent["profile"];
                itObj["beacon"] = std::move(bc);
            } else if (isMachineKind(et)) {
                itObj["machine"] = machineJson(ent, et);
            }
            // What power plants are planned with.
            if (const double kw = generatorKW(ent, et); kw > 0.0) itObj["powerKW"] = kw;
            if (et == "reactor") itObj["neighbourBonus"] = numOf(ent, "neighbour_bonus", 1.0);
            // Heat stores: MJ per degree, and the least temperature a machine works at.
            const json& heat = tableOf(ent, et == "boiler" ? "energy_source" : "heat_buffer");
            if (heat.contains("specific_heat")) {
                itObj["heatMJ"] = parseEnergyKW(heat["specific_heat"]) / 1000.0;
                if (heat.contains("min_working_temperature")) itObj["heatMin"] = heat["min_working_temperature"];
            }
        }
        itemsArr.push_back(std::move(itObj));
    };

    std::vector<std::pair<SortKey, std::string>> order;
    for (const auto& [name, proto] : itemByName)
        if (!flagOf(*proto, "parameter")) order.push_back({sortKey(name, *proto), name});
    std::sort(order.begin(), order.end());
    for (const auto& [key, name] : order) emitItem(name, *itemByName[name]);
    for (const char* kind : {"assembling-machine", "furnace", "rocket-silo", "boiler"})
        for (const auto& [name, e] : tableOf(d, kind).items())
            if (e.is_object() && !itemByName.count(name))
                itemsArr.push_back({{"id", "entity-" + name},
                                    {"name", displayName(entityLocale, name, refItemNames, "entity-" + name)},
                                    {"machine", machineJson(e, kind)}});
    for (const auto& [name, proto] : tableOf(d, "fluid").items())
        if (proto.is_object() && !flagOf(proto, "parameter") && name != "fluid-unknown")
            itemsArr.push_back({{"id", "fluid-" + name}, {"name", displayName(fluidLocale, name, refItemNames, "fluid-" + name)}});

    // Recipes a player can reach: enabled from the start, unlocked by a technology that is
    // itself reachable, or built into a machine.
    std::unordered_set<std::string> unlocked = fixedRecipes;
    for (const auto& [name, t] : tableOf(d, "technology").items())
        if (t.is_object() && flagOf(t, "enabled", true))
            for (const auto& e : listOf(t, "effects"))
                if (stringOf(e, "type") == "unlock-recipe") unlocked.insert(stringOf(e, "recipe"));

    json recipesArr = json::array();
    for (const auto& [name, r] : tableOf(d, "recipe").items()) {
        if (!r.is_object() || flagOf(r, "parameter")) continue;
        if (!flagOf(r, "enabled", true) && !unlocked.count(name)) continue;
        json inMap = json::object(), outMap = json::object();
        bool parameter = false;
        auto add = [&](json& map, const json& entry, double amount) {
            if (stringOf(entry, "name").empty()) return;
            const std::string id = prefixedId(entry);
            if (flagOf(tableOf(tableOf(d, stringOf(entry, "type", "item").c_str()), stringOf(entry, "name").c_str()), "parameter"))
                parameter = true;
            // The same item can be listed more than once (a sure part and a lucky part).
            if (amount > 0.0) map[id] = numOf(map, id.c_str(), 0.0) + amount;
        };
        for (const auto& ing : listOf(r, "ingredients")) add(inMap, ing, numOf(ing, "amount", 1.0));
        for (const auto& res : listOf(r, "results")) add(outMap, res, expectedAmount(res));
        if (parameter || (inMap.empty() && outMap.empty())) continue;

        std::vector<std::string> cats;
        for (const auto& c : listOf(r, "categories"))
            if (c.is_string()) cats.push_back(c.get<std::string>());
        if (cats.empty()) cats.push_back(stringOf(r, "category", "crafting"));
        for (const auto& c : listOf(r, "additional_categories"))
            if (c.is_string()) cats.push_back(c.get<std::string>());
        std::vector<Producer> made;
        for (const auto& cat : cats)
            if (auto pit = catToProducers.find(cat); pit != catToProducers.end())
                made.insert(made.end(), pit->second.begin(), pit->second.end());
        std::sort(made.begin(), made.end(), [](const Producer& a, const Producer& b) {
            return std::tie(a.key, a.variant, a.id) < std::tie(b.key, b.variant, b.id);
        });
        json prods = json::array();
        for (const auto& p : made)
            if (std::find(prods.begin(), prods.end(), p.id) == prods.end()) prods.push_back(p.id);
        if (prods.empty()) continue; // nothing can make it

        json disallowed = json::array();
        for (const char* effect : {"consumption", "speed", "productivity", "pollution", "quality"})
            if (!flagOf(r, (std::string("allow_") + effect).c_str(), std::strcmp(effect, "productivity") != 0)) disallowed.push_back(effect);
        json ro = {{"id", name},
                   {"name", displayName(recipeLocale, name, refRecipeNames, name)},
                   {"time", numOf(r, "energy_required", 0.5)},
                   {"in", std::move(inMap)},
                   {"out", std::move(outMap)},
                   {"producers", std::move(prods)}};
        if (!disallowed.empty()) ro["disallowedEffects"] = std::move(disallowed);
        recipesArr.push_back(std::move(ro));
    }

    // Boiling and pumping are not recipes in the game; the planner needs them as such.
    std::vector<Producer> boilers;
    for (const auto& [name, e] : tableOf(d, "boiler").items())
        if (e.is_object() && boilsWater(e) && itemByName.count(name))
            boilers.push_back({sortKey(name, *itemByName[name]), false, "item-" + name});
    std::sort(boilers.begin(), boilers.end(), [](const Producer& a, const Producer& b) { return a.key < b.key; });
    if (!boilers.empty()) {
        json prods = json::array();
        for (const auto& b : boilers) prods.push_back(b.id);
        recipesArr.push_back({{"id", "boiler-steam"}, {"name", "Boil Water"}, {"time", 1},
                              {"in", {{"fluid-water", 1}}}, {"out", {{"fluid-steam", steamPerWater}}}, {"producers", prods}});
    }
    if (itemByName.count("offshore-pump") && tableOf(d, "fluid").contains("water"))
        recipesArr.push_back({{"id", "offshore-pump-water"}, {"name", "Offshore pump Water"}, {"time", 1},
                              {"in", json::object()}, {"out", {{"fluid-water", 1}}}, {"producers", {"item-offshore-pump"}}});
    if (itemsArr.empty() || recipesArr.empty()) {
        errOut = "The Factorio data dump contains no items or recipes.";
        return false;
    }

    json dataJson = {
        {"version", {{"Factorio", "synced"}}},
        {"items", itemsArr},
        {"recipes", recipesArr},
        {"icons", json::array()}
    };
    if (!writeJson(outDir.filePath("data.json"), dataJson, errOut)) return false;

    // -------------------------------------------------------------------------
    // 2. Build fluid-ports.json (fluid boxes, pumps, poles, electric, surface rules, resources)
    // -------------------------------------------------------------------------
    // Connections of a box with flow_direction "input-output" pass fluid on through the
    // machine; plain inputs (outputs) do not even connect to each other.
    auto passesThrough = [](const json& fb) {
        if (fb.contains("pipe_connections") && fb["pipe_connections"].is_array())
            for (const auto& pc : fb["pipe_connections"])
                if (pc.is_object() && pc.value("connection_type", "normal") == "normal" &&
                    pc.value("flow_direction", "input-output") == "input-output") return true;
        return false;
    };
    json fpMachines = json::object();
    for (const char* kind : {"assembling-machine", "furnace"}) {
        if (!d.contains(kind) || !d[kind].is_object()) continue;
        for (auto it = d[kind].begin(); it != d[kind].end(); ++it) {
            const auto& e = it.value();
            if (!e.is_object() || !e.contains("fluid_boxes") || !e["fluid_boxes"].is_array()) continue;
            json boxes = json::array();
            for (const auto& fb : e["fluid_boxes"]) {
                if (!fb.is_object()) continue;
                json conns = json::array();
                if (fb.contains("pipe_connections") && fb["pipe_connections"].is_array()) {
                    for (const auto& pc : fb["pipe_connections"]) {
                        if (!pc.is_object() || pc.value("connection_type", "normal") != "normal" || !pc.contains("position")) continue;
                        conns.push_back({pc["position"][0], pc["position"][1], pc.value("direction", 0)});
                    }
                }
                json box = {{"type", fb.value("production_type", "input")}, {"conns", conns}};
                if (fb.contains("filter") && fb["filter"].is_string()) box["filter"] = fb["filter"];
                if (passesThrough(fb)) box["through"] = true;
                boxes.push_back(std::move(box));
            }
            if (!boxes.empty())
                fpMachines[it.key()] = {{"boxes", boxes}, {"off_when_no_fluid", e.value("fluid_boxes_off_when_no_fluid_recipe", false)}};
        }
    }
    if (d.contains("boiler") && d["boiler"].is_object()) {
        for (auto it = d["boiler"].begin(); it != d["boiler"].end(); ++it) {
            const auto& e = it.value();
            if (!e.is_object() || e.value("mode", "output-to-separate-pipe") != "output-to-separate-pipe") continue;
            json boxes = json::array();
            for (const char* key : {"fluid_box", "output_fluid_box"}) {
                if (!e.contains(key) || !e[key].is_object()) continue;
                const auto& fb = e[key];
                json conns = json::array();
                if (fb.contains("pipe_connections") && fb["pipe_connections"].is_array()) {
                    for (const auto& pc : fb["pipe_connections"]) {
                        if (!pc.is_object() || pc.value("connection_type", "normal") != "normal" || !pc.contains("position")) continue;
                        conns.push_back({pc["position"][0], pc["position"][1], pc.value("direction", 0)});
                    }
                }
                if (conns.empty()) continue;
                json box = {{"type", std::string(key) == "fluid_box" ? "input" : "output"}, {"conns", conns}};
                if (fb.contains("filter") && fb["filter"].is_string()) box["filter"] = fb["filter"];
                if (passesThrough(fb)) box["through"] = true;
                boxes.push_back(std::move(box));
            }
            if (boxes.size() == 2)
                fpMachines[it.key()] = {{"boxes", boxes}, {"off_when_no_fluid", false}, {"target_temperature", e.value("target_temperature", 165)}};
        }
    }

    json fpRecipes = json::object();
    if (d.contains("recipe") && d["recipe"].is_object()) {
        for (auto it = d["recipe"].begin(); it != d["recipe"].end(); ++it) {
            const auto& r = it.value();
            if (!r.is_object()) continue;
            json ins = json::array(), outs = json::array(), inBox = json::object(), outBox = json::object(), temps = json::object();
            if (r.contains("ingredients") && r["ingredients"].is_array()) {
                for (const auto& i : r["ingredients"]) {
                    if (!i.is_object() || i.value("type", "item") != "fluid" || !i.contains("name")) continue;
                    std::string fn = i["name"].get<std::string>();
                    ins.push_back(fn);
                    if (i.contains("fluidbox_index")) inBox[fn] = i["fluidbox_index"];
                    if (i.contains("minimum_temperature") || i.contains("maximum_temperature"))
                        temps[fn] = {i.contains("minimum_temperature") ? i["minimum_temperature"] : json(nullptr),
                                     i.contains("maximum_temperature") ? i["maximum_temperature"] : json(nullptr)};
                }
            }
            if (r.contains("results") && r["results"].is_array()) {
                for (const auto& p : r["results"]) {
                    if (!p.is_object() || p.value("type", "item") != "fluid" || !p.contains("name")) continue;
                    std::string fn = p["name"].get<std::string>();
                    outs.push_back(fn);
                    if (p.contains("fluidbox_index")) outBox[fn] = p["fluidbox_index"];
                }
            }
            if (!ins.empty() || !outs.empty()) {
                json entry = {{"in", ins}, {"out", outs}};
                if (!temps.empty()) entry["temps"] = temps;
                if (!inBox.empty()) entry["in_box"] = inBox;
                if (!outBox.empty()) entry["out_box"] = outBox;
                fpRecipes[it.key()] = std::move(entry);
            }
        }
    }

    auto ptgReach = [&](const std::string& name, int def) {
        if (!d.contains("pipe-to-ground") || !d["pipe-to-ground"].contains(name)) return def;
        const auto& ptg = d["pipe-to-ground"][name];
        if (ptg.contains("fluid_box") && ptg["fluid_box"].contains("pipe_connections")) {
            for (const auto& pc : ptg["fluid_box"]["pipe_connections"]) {
                if (pc.is_object() && pc.value("connection_type", "") == "underground")
                    return pc.value("max_underground_distance", def);
            }
        }
        return def;
    };

    json polesObj = json::object();
    if (d.contains("electric-pole") && d["electric-pole"].is_object()) {
        for (auto it = d["electric-pole"].begin(); it != d["electric-pole"].end(); ++it) {
            const auto& e = it.value();
            if (!e.is_object() || numOf(e, "supply_area_distance", 0.0) <= 0.0) continue;
            bool skip = false;
            if (e.contains("flags") && e["flags"].is_array()) {
                for (const auto& fl : e["flags"])
                    if (fl == "placeable-off-grid" || fl == "not-blueprintable") skip = true;
            }
            if (skip) continue;
            auto [w, h] = boxSize(e, 1, 1);
            polesObj[it.key()] = {{"size", std::max(w, h)}, {"supply", e["supply_area_distance"]}, {"wire", e.value("maximum_wire_distance", 7.5)}};
        }
    }

    std::set<std::string> electricSet, heatSet, spaceOnlySet, spaceBlockedSet, resProducts;
    for (const char* kind : {"assembling-machine", "furnace", "inserter", "loader-1x1", "mining-drill", "lab", "beacon", "rocket-silo", "pump", "boiler"}) {
        if (!d.contains(kind) || !d[kind].is_object()) continue;
        for (auto it = d[kind].begin(); it != d[kind].end(); ++it) {
            if (!it.value().is_object() || !it.value().contains("energy_source") || !it.value()["energy_source"].is_object()) continue;
            std::string et = it.value()["energy_source"].value("type", "");
            if (et == "electric" && std::strcmp(kind, "boiler") != 0) electricSet.insert(it.key());
            if (et == "heat") heatSet.insert(it.key());
        }
    }
    for (const char* kind : {"assembling-machine", "furnace", "lab", "beacon", "offshore-pump",
                             "transport-belt", "underground-belt", "splitter", "loader", "loader-1x1",
                             "pipe", "pipe-to-ground", "storage-tank", "pump", "inserter",
                             "mining-drill", "rocket-silo", "generator", "boiler"}) {
        if (!d.contains(kind) || !d[kind].is_object()) continue;
        for (auto it = d[kind].begin(); it != d[kind].end(); ++it) {
            const std::string& n = it.key();
            if (n.find("-_-") != std::string::npos) continue;
            if (n.size() > 9 && n.compare(n.size() - 9, 9, "-grounded") == 0) continue;
            if (n.size() > 7 && n.compare(n.size() - 7, 7, "-spaced") == 0) continue;
            if (!it.value().is_object() || !it.value().contains("collision_mask")) continue;
            const auto& cm = it.value()["collision_mask"];
            if (!cm.is_object() || !cm.contains("layers") || !cm["layers"].is_object()) continue;
            if (cm["layers"].contains("ground_tile")) spaceOnlySet.insert(n);
            if (cm["layers"].contains("space_tile")) spaceBlockedSet.insert(n);
        }
    }
    // Resources that generate on Nauvis; products found only elsewhere cost like imports.
    // Which core fragment Nauvis yields is decided at run time: the in-game probe knows.
    const json& onNauvis = tableOf(tableOf(tableOf(tableOf(tableOf(d, "planet"), "nauvis"), "map_gen_settings"),
                                           "autoplace_settings"), "entity");
    std::set<std::string> nauvisResources, localProducts, offworld;
    auto inRef = [&](const char* key, const std::string& id) {
        const json& l = listOf(refPorts, key);
        return std::find(l.begin(), l.end(), id) != l.end();
    };
    for (const auto& [name, r] : tableOf(d, "resource").items()) {
        if (!r.is_object()) continue;
        const json& mn = tableOf(r, "minable");
        std::vector<std::string> products;
        if (const std::string one = stringOf(mn, "result"); !one.empty()) products.push_back("item-" + one);
        for (const auto& res : listOf(mn, "results"))
            if (!stringOf(res, "name").empty()) products.push_back(prefixedId(res));
        const bool here = onNauvis.empty() || tableOf(onNauvis, "settings").contains(name);
        if (here) nauvisResources.insert(name);
        for (const auto& id : products) {
            resProducts.insert(id);
            const bool localFragment = stringOf(r, "category") == "se-core-mining" && inRef("resource_products", id) && !inRef("offworld_items", id);
            (here || localFragment ? localProducts : offworld).insert(id);
        }
    }
    for (const auto& id : localProducts) offworld.erase(id);

    json pumpsObj = json::object(), beltSpeeds = json::object(), ugMaxObj = json::object();
    if (d.contains("pump") && d["pump"].is_object()) {
        for (auto it = d["pump"].begin(); it != d["pump"].end(); ++it) {
            double ps = it.value().value("pumping_speed", 0.0) * 60.0;
            if (ps > 0.0) pumpsObj[it.key()] = std::round(ps * 1000.0) / 1000.0;
        }
    }
    if (d.contains("transport-belt") && d["transport-belt"].is_object()) {
        for (auto it = d["transport-belt"].begin(); it != d["transport-belt"].end(); ++it) {
            double bs = it.value().value("speed", 0.0) * 480.0;
            if (bs > 0.0) beltSpeeds[it.key()] = std::round(bs * 1000.0) / 1000.0;
        }
    }
    if (d.contains("underground-belt") && d["underground-belt"].is_object()) {
        for (auto it = d["underground-belt"].begin(); it != d["underground-belt"].end(); ++it)
            ugMaxObj[it.key()] = it.value().value("max_distance", 5);
    }

    // The 1x1 loader for each belt: same name stem, else same speed (Krastorio's first).
    json beltLoaders = json::object();
    std::vector<std::pair<std::string, double>> loaders;
    for (const auto& [name, e] : tableOf(d, "loader-1x1").items())
        if (const double sp = numOf(e, "speed", 0.0) * 480.0; sp > 0.0 && name.find("deep-space") == std::string::npos)
            loaders.push_back({name, sp});
    for (const auto& [belt, speed] : beltSpeeds.items()) {
        std::string stem = belt;
        if (const size_t at = stem.find("transport-belt"); at != std::string::npos) stem.replace(at, 14, "loader");
        const bool spaceBeltName = belt.find("space") != std::string::npos;
        std::string best;
        int bestRank = 0;
        for (const auto& [name, sp] : loaders) {
            int rank = 0;
            if (name == stem) rank = 5;
            else if (std::abs(sp - speed.get<double>()) < 1e-3) {
                const bool spaceLoader = name.find("se-") != std::string::npos || name.find("space") != std::string::npos;
                rank = 1 + (spaceLoader == spaceBeltName ? 2 : 0) + (name.rfind("kr-", 0) == 0 ? 1 : 0);
            }
            if (rank > bestRank) { bestRank = rank; best = name; }
        }
        if (!best.empty()) beltLoaders[belt] = best;
    }

    std::string spacePipe, spacePtg, spaceBelt, spaceScaffold;
    if (!spaceBlockedSet.empty()) {
        auto firstSpace = [&](const char* kind) -> std::string {
            if (!d.contains(kind) || !d[kind].is_object()) return "";
            std::vector<std::string> cs;
            for (auto it = d[kind].begin(); it != d[kind].end(); ++it)
                if (it.key() != kind && !spaceBlockedSet.count(it.key())) cs.push_back(it.key());
            std::sort(cs.begin(), cs.end());
            return cs.empty() ? "" : cs[0];
        };
        spacePipe = firstSpace("pipe");
        spacePtg = firstSpace("pipe-to-ground");
        std::vector<std::pair<double, std::string>> sb;
        for (auto it = beltSpeeds.begin(); it != beltSpeeds.end(); ++it)
            if (!spaceBlockedSet.count(it.key())) sb.push_back({it.value().get<double>(), it.key()});
        std::sort(sb.begin(), sb.end());
        if (!sb.empty()) spaceBelt = sb[0].second;
        if (d.contains("tile") && d["tile"].is_object()) {
            for (auto it = d["tile"].begin(); it != d["tile"].end(); ++it)
                if (it.key().find("space-platform-scaffold") != std::string::npos) { spaceScaffold = it.key(); break; }
        }
    }

    json fpJson = {
        {"machines", fpMachines},
        {"recipes", fpRecipes},
        {"pipe", "pipe"},
        {"pipe_to_ground", "pipe-to-ground"},
        {"pipe_to_ground_max", ptgReach("pipe-to-ground", 10)},
        {"space_pipe", spacePipe},
        {"space_pipe_to_ground", spacePtg},
        {"space_pipe_to_ground_max", spacePtg.empty() ? 6 : ptgReach(spacePtg, 6)},
        {"space_belt", spaceBelt},
        {"space_scaffold", spaceScaffold},
        {"space_only", std::vector<std::string>(spaceOnlySet.begin(), spaceOnlySet.end())},
        {"space_blocked", std::vector<std::string>(spaceBlockedSet.begin(), spaceBlockedSet.end())},
        {"poles", polesObj},
        {"electric", std::vector<std::string>(electricSet.begin(), electricSet.end())},
        {"heat_powered", std::vector<std::string>(heatSet.begin(), heatSet.end())},
        {"pumps", pumpsObj},
        {"belt_speeds", beltSpeeds},
        {"belt_loaders", beltLoaders},
        {"nauvis_resources", std::vector<std::string>(nauvisResources.begin(), nauvisResources.end())},
        {"offworld_items", std::vector<std::string>(offworld.begin(), offworld.end())},
        {"underground_max", ugMaxObj},
        {"resource_products", std::vector<std::string>(resProducts.begin(), resProducts.end())}
    };
    // Which box each fluid uses per machine and recipe was probed in game. It still
    // holds where neither the machine's boxes nor the recipe's fluids have changed.
    json recipeBoxes = json::object();
    for (const auto& [machine, recipes] : tableOf(refPorts, "recipe_boxes").items()) {
        if (tableOf(tableOf(refPorts, "machines"), machine.c_str()).value("boxes", json()) !=
            tableOf(fpMachines, machine.c_str()).value("boxes", json(false))) continue;
        for (const auto& [recipe, boxes] : recipes.items())
            if (fpRecipes.contains(recipe) && tableOf(refPorts, "recipes").contains(recipe) &&
                fpRecipes[recipe] == refPorts["recipes"][recipe])
                recipeBoxes[machine][recipe] = boxes;
    }
    fpJson["recipe_boxes"] = std::move(recipeBoxes);
    if (!writeJson(outDir.filePath("fluid-ports.json"), fpJson, errOut)) return false;

    // -------------------------------------------------------------------------
    // 3. Build sprite-manifest.json (entity sprites + item/fluid/recipe icons)
    // -------------------------------------------------------------------------
    json spEntities = json::object(), spIcons = json::object();
    for (const char* kind : {"assembling-machine", "furnace", "boiler", "generator", "solar-panel",
                             "accumulator", "reactor", "beacon", "container", "logistic-container",
                             "electric-pole", "pipe", "pipe-to-ground", "pump", "inserter",
                             "transport-belt", "underground-belt", "splitter", "loader", "loader-1x1", "display-panel"})
        for (const auto& [name, e] : tableOf(d, kind).items())
            if (json spec = e.is_object() ? entitySprites(kind, e) : json(); !spec.empty()) spEntities[name] = std::move(spec);
    for (const char* kind : {"item", "tool", "ammo", "capsule", "gun", "armor", "module",
                             "rail-planner", "item-with-entity-data", "repair-tool", "spidertron-remote"}) {
        if (!d.contains(kind) || !d[kind].is_object()) continue;
        for (auto it = d[kind].begin(); it != d[kind].end(); ++it) {
            json ic = extractIcon(it.value());
            if (!ic.is_null()) spIcons["item-" + it.key()] = std::move(ic);
        }
    }
    if (d.contains("fluid") && d["fluid"].is_object()) {
        for (auto it = d["fluid"].begin(); it != d["fluid"].end(); ++it) {
            json ic = extractIcon(it.value());
            if (!ic.is_null()) spIcons["fluid-" + it.key()] = std::move(ic);
        }
    }
    if (d.contains("recipe") && d["recipe"].is_object()) {
        for (auto it = d["recipe"].begin(); it != d["recipe"].end(); ++it) {
            json ic = extractIcon(it.value());
            if (!ic.is_null()) spIcons[it.key()] = std::move(ic);
        }
    }

    json spJson = {{"entities", spEntities}, {"icons", spIcons}};
    if (!writeJson(outDir.filePath("sprite-manifest.json"), spJson, errOut)) return false;

    summaryOut = QString("Synced %1 items, %2 recipes, %3 fluid machines, %4 sprites, %5 icons.")
                     .arg(itemsArr.size())
                     .arg(recipesArr.size())
                     .arg(fpMachines.size())
                     .arg(spEntities.size())
                     .arg(spIcons.size());
    return true;
}

bool convertRawDump(const QString& rawDumpPath, const QString& referenceDir, const QString& outGameJsonDir,
                    QString& errOut, QString& summaryOut) {
    try {
        return convert(rawDumpPath, referenceDir, outGameJsonDir, errOut, summaryOut);
    } catch (const std::exception& e) {
        errOut = QString("Unexpected content in the Factorio data dump: ") + e.what();
        return false;
    }
}

bool installDataDir(const QString& newDir, const QString& targetDir, QString& errOut) {
    const QString backup = targetDir + ".bak";
    QDir dir;
    if (QFileInfo::exists(targetDir)) {
        if (QFileInfo::exists(backup) && !QDir(backup).removeRecursively()) {
            errOut = "Cannot remove the old backup: " + backup;
            return false;
        }
        if (!dir.rename(targetDir, backup)) {
            errOut = "Cannot replace " + targetDir;
            return false;
        }
    }
    if (dir.rename(newDir, targetDir)) return true;
    errOut = "Cannot move the new data to " + targetDir;
    if (QFileInfo::exists(backup)) dir.rename(backup, targetDir);
    return false;
}

bool syncFromFactorio(const QString& factorioExe, const QString& modsDir, const QString& referenceDir,
                      const QString& outGameJsonDir, QString& errOut, QString& summaryOut) {
    if (factorioExe.isEmpty() || !QFileInfo::exists(factorioExe)) {
        errOut = "Factorio executable not found: " + factorioExe;
        return false;
    }
    QTemporaryDir tmp;
    if (!tmp.isValid()) {
        errOut = "Failed to create temporary directory for Factorio dump.";
        return false;
    }
    const QString iniPath = tmp.filePath("config.ini");
    {
        QFile f(iniPath);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Text)) {
            errOut = "Failed to write temporary config.ini.";
            return false;
        }
        QTextStream ts(&f);
        ts << "[path]\n"
           << "read-data=__PATH__executable__/../../data\n"
           << "write-data=" << QDir::toNativeSeparators(tmp.path()) << "\n"
           << "[general]\n"
           << "locale=en\n";
    }

    QStringList args;
    args << "--config" << iniPath;
    if (!modsDir.isEmpty() && QDir(modsDir).exists())
        args << "--mod-directory" << modsDir;

    auto dump = [&](const char* option) {
        QProcess proc;
        proc.setStandardOutputFile(QProcess::nullDevice()); // it also writes a log file
        proc.setStandardErrorFile(QProcess::nullDevice());
        proc.start(factorioExe, QStringList(args) << option);
        if (!proc.waitForStarted(15000)) {
            errOut = "Failed to start Factorio: " + proc.errorString();
            return false;
        }
        if (!proc.waitForFinished(300000)) {
            proc.kill();
            proc.waitForFinished(5000);
            errOut = QString("Factorio %1 timed out after 300 s.").arg(option);
            return false;
        }
        if (proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0) {
            errOut = QString("Factorio %1 failed (exit code %2).").arg(option).arg(proc.exitCode());
            return false;
        }
        return true;
    };
    if (!dump("--dump-data")) return false;
    const QString rawPath = tmp.filePath("script-output/data-raw-dump.json");
    if (!QFileInfo::exists(rawPath)) {
        errOut = "Factorio finished without producing data-raw-dump.json.";
        return false;
    }
    // Display names. Without them the shipped names and prettified ids do.
    if (!dump("--dump-prototype-locale")) errOut.clear();
    return convertRawDump(rawPath, referenceDir, outGameJsonDir, errOut, summaryOut);
}

} // namespace FactorioSync

#include "FactorioSync.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QTextStream>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cmath>
#include <fstream>
#include <map>
#include <set>
#include <string>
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

// Sprite layer extractor (mirrors tools/extract_sprites.py)
json cleanLayer(const json& lay) {
    if (!lay.is_object()) return nullptr;
    if (lay.value("draw_as_shadow", false) || lay.value("draw_as_glow", false) || lay.value("draw_as_light", false))
        return nullptr;
    std::string fn = lay.value("filename", "");
    if (fn.empty() && lay.contains("filenames") && lay["filenames"].is_array() && !lay["filenames"].empty() && lay["filenames"][0].is_string())
        fn = lay["filenames"][0].get<std::string>();
    if (fn.empty() && lay.contains("stripes") && lay["stripes"].is_array() && !lay["stripes"].empty() && lay["stripes"][0].is_object())
        fn = lay["stripes"][0].value("filename", "");
    if (fn.empty()) return nullptr;
    int w = lay.value("width", 0);
    int h = lay.value("height", 0);
    if (w <= 0 || h <= 0) return nullptr;
    double sx = 0.0, sy = 0.0;
    if (lay.contains("shift") && lay["shift"].is_array() && lay["shift"].size() >= 2) {
        sx = lay["shift"][0].get<double>();
        sy = lay["shift"][1].get<double>();
    }
    return {
        {"file", fn},
        {"x", lay.value("x", 0)},
        {"y", lay.value("y", 0)},
        {"w", w},
        {"h", h},
        {"scale", lay.value("scale", 1.0)},
        {"shift", {sx, sy}}
    };
}

json extractLayers(const json& node, const std::string& dir = "") {
    if (!node.is_object()) return json::array();
    const json* cur = &node;
    if (!dir.empty() && cur->contains(dir) && (*cur)[dir].is_object()) cur = &(*cur)[dir];
    if (cur->contains("sheet") && (*cur)["sheet"].is_object()) cur = &(*cur)["sheet"];
    json out = json::array();
    if (cur->contains("layers") && (*cur)["layers"].is_array()) {
        for (const auto& l : (*cur)["layers"]) {
            json cl = cleanLayer(l);
            if (!cl.is_null()) out.push_back(std::move(cl));
        }
        return out;
    }
    json cl = cleanLayer(*cur);
    if (!cl.is_null()) out.push_back(std::move(cl));
    return out;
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

bool convertRawDump(const QString& rawDumpPath, const QString& outGameJsonDir,
                    QString& errOut, QString& summaryOut) {
    std::ifstream in(rawDumpPath.toStdString());
    if (!in.is_open()) {
        errOut = "Cannot open raw dump: " + rawDumpPath;
        return false;
    }
    json d = json::parse(in, nullptr, false);
    if (d.is_discarded() || !d.is_object()) {
        errOut = "Failed to parse JSON in: " + rawDumpPath;
        return false;
    }

    QDir outDir(outGameJsonDir);
    if (!outDir.exists() && !outDir.mkpath(".")) {
        errOut = "Cannot create output directory: " + outGameJsonDir;
        return false;
    }

    // -------------------------------------------------------------------------
    // 1. Build data.json (items, fluids, machines, belts, inserters, modules, beacons, recipes)
    // -------------------------------------------------------------------------
    std::unordered_map<std::string, json> entityByName;
    std::unordered_map<std::string, std::string> entityTypeByName;
    std::unordered_map<std::string, std::vector<std::string>> catToProducers;

    auto indexEntityKind = [&](const char* kind) {
        if (!d.contains(kind) || !d[kind].is_object()) return;
        for (auto it = d[kind].begin(); it != d[kind].end(); ++it) {
            if (!it.value().is_object()) continue;
            entityByName[it.key()] = it.value();
            entityTypeByName[it.key()] = kind;
            if (it.value().contains("crafting_categories") && it.value()["crafting_categories"].is_array()) {
                for (const auto& cat : it.value()["crafting_categories"]) {
                    if (cat.is_string())
                        catToProducers[cat.get<std::string>()].push_back("item-" + it.key());
                }
            }
        }
    };
    for (const char* k : {"assembling-machine", "furnace", "rocket-silo", "lab", "mining-drill",
                          "boiler", "generator", "solar-panel", "accumulator", "reactor", "beacon",
                          "transport-belt", "underground-belt", "splitter", "loader", "loader-1x1",
                          "inserter", "pipe", "pipe-to-ground", "pump", "offshore-pump",
                          "electric-pole", "container", "logistic-container", "storage-tank"}) {
        indexEntityKind(k);
    }

    json itemsArr = json::array();
    std::unordered_set<std::string> emittedItems;
    auto emitItem = [&](const std::string& rawName, const json& proto, bool isFluid) {
        std::string id = (isFluid ? "fluid-" : "item-") + rawName;
        if (!emittedItems.insert(id).second) return;
        json itObj;
        itObj["id"] = id;
        itObj["name"] = prettifyName(rawName);
        if (!isFluid) {
            itObj["stack"] = proto.value("stack_size", 50);
            if (proto.contains("fuel_value")) {
                double mj = parseFuelMJ(proto["fuel_value"]);
                if (mj > 0.0) {
                    itObj["fuel"] = {
                        {"value", mj},
                        {"category", proto.value("fuel_category", "chemical")}
                    };
                }
            }
            if (proto.contains("effect") && proto["effect"].is_object()) {
                const auto& ef = proto["effect"];
                json mod = json::object();
                if (ef.contains("speed") && ef["speed"].is_number()) mod["speed"] = ef["speed"];
                if (ef.contains("productivity") && ef["productivity"].is_number()) mod["productivity"] = ef["productivity"];
                if (ef.contains("consumption") && ef["consumption"].is_number()) mod["consumption"] = ef["consumption"];
                if (ef.contains("pollution") && ef["pollution"].is_number()) mod["pollution"] = ef["pollution"];
                if (!mod.empty()) itObj["module"] = std::move(mod);
            }
            std::string place = proto.value("place_result", "");
            if (!place.empty() && entityByName.count(place)) {
                const json& ent = entityByName[place];
                const std::string& et = entityTypeByName[place];
                if (et == "transport-belt") {
                    itObj["belt"] = {{"speed", std::round(ent.value("speed", 0.0) * 480.0 * 1000.0) / 1000.0}};
                } else if (et == "inserter") {
                    double rot = ent.value("rotation_speed", 0.014) * 360.0 * 60.0;
                    json ins = {{"speed", rot}, {"stack", ent.value("stack", false) ? 1 : 0}};
                    if (ent.value("bulk", false) || rawName.find("bulk") != std::string::npos || rawName.find("stack") != std::string::npos)
                        ins["category"] = "bulk";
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
                } else if (et == "assembling-machine" || et == "furnace" || et == "rocket-silo" ||
                           et == "boiler" || et == "mining-drill" || et == "lab" || et == "generator") {
                    auto [w, h] = boxSize(ent, 3, 3);
                    const json es = ent.contains("energy_source") && ent["energy_source"].is_object()
                                        ? ent["energy_source"] : json::object();
                    json m = {
                        {"speed", ent.value("crafting_speed", 1.0)},
                        {"modules", ent.value("module_slots", 0)},
                        {"type", es.value("type", "electric")},
                        {"usage", parseEnergyKW(ent.contains("energy_usage") ? ent["energy_usage"] : ent.value("energy_consumption", json("0kW")))},
                        {"size", {w, h}},
                        {"entityType", et}
                    };
                    if (es.contains("fuel_categories") && es["fuel_categories"].is_array())
                        m["fuelCategories"] = es["fuel_categories"];
                    itObj["machine"] = std::move(m);
                }
            }
        }
        itemsArr.push_back(std::move(itObj));
    };

    for (const char* k : {"item", "tool", "ammo", "capsule", "gun", "armor", "module",
                          "rail-planner", "item-with-entity-data", "repair-tool", "spidertron-remote"}) {
        if (!d.contains(k) || !d[k].is_object()) continue;
        for (auto it = d[k].begin(); it != d[k].end(); ++it)
            if (it.value().is_object()) emitItem(it.key(), it.value(), false);
    }
    if (d.contains("fluid") && d["fluid"].is_object()) {
        for (auto it = d["fluid"].begin(); it != d["fluid"].end(); ++it)
            if (it.value().is_object()) emitItem(it.key(), it.value(), true);
    }

    json recipesArr = json::array();
    if (d.contains("recipe") && d["recipe"].is_object()) {
        for (auto it = d["recipe"].begin(); it != d["recipe"].end(); ++it) {
            if (!it.value().is_object()) continue;
            const json& r = it.value();
            json ro;
            ro["id"] = it.key();
            ro["name"] = prettifyName(it.key());
            ro["time"] = r.value("energy_required", 0.5);
            json inMap = json::object(), outMap = json::object();
            if (r.contains("ingredients") && r["ingredients"].is_array()) {
                for (const auto& ing : r["ingredients"]) {
                    if (!ing.is_object() || !ing.contains("name")) continue;
                    std::string pfx = ing.value("type", "item") == "fluid" ? "fluid-" : "item-";
                    double amt = ing.value("amount", 1.0);
                    inMap[pfx + ing["name"].get<std::string>()] = amt;
                }
            }
            if (r.contains("results") && r["results"].is_array()) {
                for (const auto& res : r["results"]) {
                    if (!res.is_object() || !res.contains("name")) continue;
                    std::string pfx = res.value("type", "item") == "fluid" ? "fluid-" : "item-";
                    double amt = res.contains("amount")
                                     ? res["amount"].get<double>()
                                     : 0.5 * (res.value("amount_min", 1.0) + res.value("amount_max", 1.0));
                    amt *= res.value("probability", 1.0);
                    if (amt > 0.0) outMap[pfx + res["name"].get<std::string>()] = amt;
                }
            }
            ro["in"] = std::move(inMap);
            ro["out"] = std::move(outMap);
            std::vector<std::string> cats;
            if (r.contains("categories") && r["categories"].is_array()) {
                for (const auto& c : r["categories"])
                    if (c.is_string()) cats.push_back(c.get<std::string>());
            }
            if (cats.empty()) cats.push_back(r.value("category", "crafting"));
            if (r.contains("additional_categories") && r["additional_categories"].is_array()) {
                for (const auto& c : r["additional_categories"])
                    if (c.is_string()) cats.push_back(c.get<std::string>());
            }
            json prods = json::array();
            std::unordered_set<std::string> seenProds;
            for (const auto& cat : cats) {
                auto pit = catToProducers.find(cat);
                if (pit == catToProducers.end()) continue;
                for (const auto& pr : pit->second) {
                    if (seenProds.insert(pr).second) prods.push_back(pr);
                }
            }
            if (!prods.empty()) ro["producers"] = std::move(prods);
            if (!r.value("allow_productivity", false))
                ro["disallowedEffects"] = json::array({"productivity"});
            recipesArr.push_back(std::move(ro));
        }
    }

    json dataJson = {
        {"version", {{"Factorio", "synced"}}},
        {"items", itemsArr},
        {"recipes", recipesArr},
        {"icons", json::array()}
    };
    {
        std::ofstream out((outDir.filePath("data.json")).toStdString());
        out << dataJson.dump();
    }

    // -------------------------------------------------------------------------
    // 2. Build fluid-ports.json (fluid boxes, pumps, poles, electric, surface rules, resources)
    // -------------------------------------------------------------------------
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
            if (!e.is_object() || !e.contains("supply_area_distance")) continue;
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
    for (const char* kind : {"assembling-machine", "furnace", "inserter", "loader-1x1", "mining-drill", "lab", "beacon", "rocket-silo", "pump"}) {
        if (!d.contains(kind) || !d[kind].is_object()) continue;
        for (auto it = d[kind].begin(); it != d[kind].end(); ++it) {
            if (!it.value().is_object() || !it.value().contains("energy_source") || !it.value()["energy_source"].is_object()) continue;
            std::string et = it.value()["energy_source"].value("type", "");
            if (et == "electric") electricSet.insert(it.key());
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
    if (d.contains("resource") && d["resource"].is_object()) {
        for (auto it = d["resource"].begin(); it != d["resource"].end(); ++it) {
            if (!it.value().is_object() || !it.value().contains("minable") || !it.value()["minable"].is_object()) continue;
            const auto& mn = it.value()["minable"];
            if (mn.contains("result") && mn["result"].is_string())
                resProducts.insert("item-" + mn["result"].get<std::string>());
            if (mn.contains("results") && mn["results"].is_array()) {
                for (const auto& res : mn["results"]) {
                    if (!res.is_object() || !res.contains("name")) continue;
                    std::string pfx = res.value("type", "item") == "fluid" ? "fluid-" : "item-";
                    resProducts.insert(pfx + res["name"].get<std::string>());
                }
            }
        }
    }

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
        {"underground_max", ugMaxObj},
        {"resource_products", std::vector<std::string>(resProducts.begin(), resProducts.end())}
    };
    {
        std::ofstream out((outDir.filePath("fluid-ports.json")).toStdString());
        out << fpJson.dump();
    }

    // -------------------------------------------------------------------------
    // 3. Build sprite-manifest.json (entity sprites + item/fluid/recipe icons)
    // -------------------------------------------------------------------------
    json spEntities = json::object(), spIcons = json::object();
    for (const char* kind : {"assembling-machine", "furnace", "boiler", "generator", "solar-panel",
                             "accumulator", "reactor", "beacon", "container", "logistic-container",
                             "electric-pole", "pipe", "pipe-to-ground", "pump", "inserter",
                             "transport-belt", "underground-belt", "splitter", "loader", "loader-1x1"}) {
        if (!d.contains(kind) || !d[kind].is_object()) continue;
        for (auto it = d[kind].begin(); it != d[kind].end(); ++it) {
            const auto& e = it.value();
            if (!e.is_object()) continue;
            json spec = json::object();
            if (std::string(kind) == "transport-belt") {
                if (e.contains("belt_animation_set") && e["belt_animation_set"].is_object()) {
                    const auto& bas = e["belt_animation_set"];
                    json lay = cleanLayer(bas.value("animation_set", json::object()));
                    if (!lay.is_null()) {
                        const std::pair<const char*, const char*> dirs[] = {
                            {"east", "east_index"}, {"west", "west_index"}, {"north", "north_index"}, {"south", "south_index"}};
                        for (auto [dn, ik] : dirs) {
                            json lc = lay;
                            lc["x"] = 0;
                            lc["y"] = std::max(0, bas.value(ik, 1) - 1) * lay["h"].get<int>();
                            spec[dn] = json::array({lc});
                        }
                    }
                }
            } else if (std::string(kind) == "inserter") {
                json plat = extractLayers(e.value("platform_picture", json::object()));
                if (!plat.empty()) spec["default"] = plat;
                json hand = json::array();
                for (const char* hk : {"hand_base_picture", "hand_open_picture"}) {
                    if (e.contains(hk)) {
                        json hl = cleanLayer(e[hk]);
                        if (!hl.is_null()) hand.push_back(std::move(hl));
                    }
                }
                if (!hand.empty()) spec["hand"] = std::move(hand);
            } else {
                const json* node = nullptr;
                for (const char* key : {"graphics_set", "structure", "pictures", "picture", "animation", "animations"}) {
                    if (e.contains(key) && e[key].is_object()) {
                        node = &e[key];
                        if (node->contains("animation") && (*node)["animation"].is_object()) node = &(*node)["animation"];
                        break;
                    }
                }
                if (node) {
                    for (const char* dn : {"north", "east", "south", "west"}) {
                        json ls = extractLayers(*node, dn);
                        if (!ls.empty()) spec[dn] = std::move(ls);
                    }
                    if (spec.empty()) {
                        json ls = extractLayers(*node);
                        if (!ls.empty()) spec["default"] = std::move(ls);
                    }
                }
            }
            if (!spec.empty()) spEntities[it.key()] = std::move(spec);
        }
    }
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
    {
        std::ofstream out((outDir.filePath("sprite-manifest.json")).toStdString());
        out << spJson.dump();
    }

    summaryOut = QString("Synced %1 items, %2 recipes, %3 fluid machines, %4 sprites, %5 icons.")
                     .arg(itemsArr.size())
                     .arg(recipesArr.size())
                     .arg(fpMachines.size())
                     .arg(spEntities.size())
                     .arg(spIcons.size());
    return true;
}

bool syncFromFactorio(const QString& factorioExe, const QString& modsDir,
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
           << "write-data=" << QDir::toNativeSeparators(tmp.path()) << "\n";
    }

    QStringList args;
    args << "--config" << iniPath;
    if (!modsDir.isEmpty() && QDir(modsDir).exists())
        args << "--mod-directory" << modsDir;
    args << "--dump-data";

    QProcess proc;
    proc.start(factorioExe, args);
    if (!proc.waitForStarted(15000)) {
        errOut = "Failed to start Factorio: " + proc.errorString();
        return false;
    }
    if (!proc.waitForFinished(180000)) {
        proc.kill();
        errOut = "Factorio --dump-data timed out after 180s.";
        return false;
    }
    const QString rawPath = tmp.filePath("script-output/data-raw-dump.json");
    if (!QFileInfo::exists(rawPath)) {
        errOut = "Factorio finished without producing data-raw-dump.json (exit " +
                 QString::number(proc.exitCode()) + ").";
        return false;
    }
    return convertRawDump(rawPath, outGameJsonDir, errOut, summaryOut);
}

} // namespace FactorioSync

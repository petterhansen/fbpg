#include "DataProcessor.h"
#include <filesystem>
#include <cmath>
#include <zlib.h>
#include <QByteArray>
#include <iostream>
#include <fstream>
#include <algorithm>
#include <cstring>
#include <climits>

using json = nlohmann::json;

std::string DataProcessor::stripPrefix(const std::string& id) const {
    if (id.rfind("item-", 0) == 0) return id.substr(5);
    if (id.rfind("entity-", 0) == 0) return id.substr(7);
    if (id.rfind("fluid-", 0) == 0) return id.substr(6);
    return id;
}

std::vector<std::string> DataProcessor::getAvailablePoles() const {
    std::vector<std::string> out;
    if (m_fluidPorts.contains("poles"))
        for (auto el = m_fluidPorts["poles"].begin(); el != m_fluidPorts["poles"].end(); ++el)
            if (m_itemNames.count("item-" + el.key())) out.push_back(el.key());
    return out;
}

std::string DataProcessor::findDataDir(const std::string& start) {
    namespace fs = std::filesystem;
    std::error_code ec;
    auto has = [&](const fs::path& d) { return fs::is_regular_file(d / "data.json", ec); };
    auto slash = [](const fs::path& d) { return (d / "").generic_string(); };
    if (const char* env = std::getenv("FBPG_DATA_DIR"); env && *env)
        return has(env) ? slash(env) : std::string();
    std::vector<fs::path> starts;
    if (!start.empty()) starts.push_back(fs::absolute(start, ec));
    starts.push_back(fs::current_path(ec));
    for (fs::path dir : starts)
        for (int up = 0; up < 6 && !dir.empty(); ++up) {
            if (has(dir / "game-json")) return slash(dir / "game-json");
            if (!dir.has_parent_path() || dir.parent_path() == dir) break;
            dir = dir.parent_path();
        }
    return {};
}

bool DataProcessor::loadData(const std::string& filePath) {
    try {
        std::ifstream file(filePath);
        if (!file.is_open()) return false;
        
        m_data = json::parse(file);

        // Pipe connection points come from a separate file next to data.json
        // (made by tools/extract_fluid_ports.py); without it fluids stay manual.
        m_fluidPorts = json::object();
        {
            std::string dir = filePath.substr(0, filePath.find_last_of("/\\") + 1);
            std::ifstream ports(dir + "fluid-ports.json");
            if (ports.is_open()) {
                try { m_fluidPorts = json::parse(ports); } catch (...) { m_fluidPorts = json::object(); }
            }
        }
        m_offworldItems.clear();
        if (m_fluidPorts.contains("offworld_items") && m_fluidPorts["offworld_items"].is_array())
            for (const auto& id : m_fluidPorts["offworld_items"])
                if (id.is_string()) m_offworldItems.insert(id.get<std::string>());
        
        m_recipes.clear();
        m_machines.clear();
        m_modules.clear();
        m_beacons.clear();
        m_icons.clear();
        m_itemIconRef.clear();
        m_itemNames.clear();
        m_availableBelts.clear();
        m_availableInserters.clear();
        m_availableAssemblers.clear();
        m_availableBeacons.clear();
        m_availableModules.clear();

        if (m_data.contains("icons") && m_data["icons"].is_array()) {
            for (const auto& icon : m_data["icons"]) {
                if (icon.contains("id") && icon.contains("x") && icon.contains("y")) {
                    IconCoords c;
                    c.x = icon["x"].get<int>();
                    c.y = icon["y"].get<int>();
                    m_icons[icon["id"].get<std::string>()] = c;
                }
            }
        }

        if (m_data.contains("items") && m_data["items"].is_array()) {
            for (const auto& item : m_data["items"]) {
                if (item.contains("id")) {
                    std::string id = item["id"].get<std::string>();
                    m_itemNames[id] = item.value("name", stripPrefix(id));
                    if (item.contains("icon") && item["icon"].is_string()) m_itemIconRef[id] = item["icon"].get<std::string>();
                    if (id.find("transport-belt") != std::string::npos) {
                        m_availableBelts.push_back(stripPrefix(id));
                    }
                    if (id.find("inserter") != std::string::npos) {
                        m_availableInserters.push_back(stripPrefix(id));
                    }
                    if (id.find("assembling-machine") != std::string::npos || id.find("furnace") != std::string::npos) {
                        m_availableAssemblers.push_back(stripPrefix(id));
                    }
                    if (item.contains("icon") && item.contains("row") && item.contains("col")) {
                        // The icon field is sometimes a string, but the items have row/col
                        IconCoords coords;
                        coords.x = item.value("col", 0);
                        coords.y = item.value("row", 0);
                        m_icons[stripPrefix(id)] = coords;
                    }
                }
            }
        }
        
        if (m_data.contains("recipes") && m_data["recipes"].is_array()) {
            for (const auto& recipe : m_data["recipes"]) {
                if (recipe.contains("id")) {
                    std::string id = recipe["id"].get<std::string>();
                    m_recipes[id] = recipe;
                }
            }
        }

        if (m_data.contains("items") && m_data["items"].is_array()) {
            for (const auto& item : m_data["items"]) {
                if (item.contains("id") && item.contains("machine")) {
                    std::string id = item["id"].get<std::string>();
                    MachineInfo mi;
                    mi.id = id;
                    mi.blueprintName = stripPrefix(id);
                    if (item.contains("category")) mi.category = item["category"].get<std::string>();
                    
                    std::string iconRef = id;
                    if (item.contains("icon")) iconRef = item["icon"].get<std::string>();
                    if (m_icons.find(iconRef) != m_icons.end()) mi.iconCoords = m_icons[iconRef];

                    const auto& m = item["machine"];
                    if (m.contains("speed")) mi.speed = m["speed"].get<double>();
                    mi.moduleSlots = m.value("modules", 0);
                    mi.entityType = m.value("entityType", std::string());
                    mi.energyType = m.value("type", std::string());
                    mi.usageKW = m.value("usage", 0.0);
                    if (m.contains("fuelCategories") && m["fuelCategories"].is_array())
                        for (const auto& c : m["fuelCategories"]) if (c.is_string()) mi.fuelCategories.push_back(c.get<std::string>());
                    if (m.contains("size") && m["size"].is_array() && m["size"].size() == 2) {
                        mi.width = m["size"][0].get<double>();
                        mi.height = m["size"][1].get<double>();
                    }
                    m_machines[id] = mi;
                }
                if (item.contains("id") && item.contains("module") && item["module"].is_object()) {
                    std::string id = item["id"].get<std::string>();
                    const auto& mod = item["module"];
                    ModuleInfo mi;
                    mi.id = id;
                    mi.blueprintName = stripPrefix(id);
                    mi.speed = mod.value("speed", 0.0);
                    mi.productivity = mod.value("productivity", 0.0);
                    mi.consumption = mod.value("consumption", 0.0);
                    mi.pollution = mod.value("pollution", 0.0);
                    m_modules[id] = mi;
                    m_availableModules.push_back(id);
                }
                if (item.contains("id") && item.contains("beacon") && item["beacon"].is_object()) {
                    std::string id = item["id"].get<std::string>();
                    const auto& bc = item["beacon"];
                    BeaconInfo bi;
                    bi.id = id;
                    bi.blueprintName = stripPrefix(id);
                    bi.effectivity = bc.value("effectivity", 0.5);
                    bi.moduleSlots = bc.value("modules", 2);
                    bi.range = bc.value("range", 3);
                    if (bc.contains("size") && bc["size"].is_array() && bc["size"].size() == 2) {
                        bi.width = bc["size"][0].get<int>();
                        bi.height = bc["size"][1].get<int>();
                    }
                    if (bc.contains("profile") && bc["profile"].is_array()) {
                        for (const auto& pv : bc["profile"])
                            if (pv.is_number()) bi.profile.push_back(pv.get<double>());
                    }
                    m_beacons[id] = bi;
                    m_availableBeacons.push_back(id);
                }
            }
        }
        
        m_fuels.clear();
        for (const auto& item : m_data["items"])
            if (item.contains("id") && item.contains("fuel") && item["fuel"].is_object())
                m_fuels[item["id"].get<std::string>()] = {item["fuel"].value("value", 0.0), item["fuel"].value("category", std::string())};
        m_recipesBase = m_recipes;
        setBurnerFuel(m_burnerFuel);
        return true;
    } catch (const std::exception& e) {
        std::cerr << "JSON Parse error: " << e.what() << std::endl;
        return false;
    }
}

// ---------------------------------------------------------------------------
// Space Exploration surface rules
//
// data.json has no surface data, so these follow SE 0.7.64's prototypes:
//  - prototypes/phase-3/space-collision.lua: the types in block_from_space
//    (assembling-machine, furnace, lab, belts, pipes, ...) collide with the
//    space tile layer, so they cannot stand on space tiles (scaffolding
//    included), except names starting "se-space"/"se-deep-space", names with
//    "storage-tank"/"valve", "beacon" and prototypes with se_allow_in_space.
//  - se_allow_in_space is set in prototypes/phase-1/entity/*.lua,
//    combined/*.lua and compatibility/krastorio2/entity/collisions.lua and
//    assemblers.lua (list below).
//  - The se-space-* machines (and kr-research-server, kr-quantum-computer)
//    collide with ground_tile (their collision_mask in phase-1/entity/*.lua),
//    so they cannot be placed on a planet. Their "-grounded" copies only work
//    on a landed spaceship's floor and lose the space-* recipe categories.
//  - "-spaced" / "-grounded" / "-_-waterless" entities are hidden swaps that
//    control.lua makes when the base entity is built; blueprints use the base.
//  - Space tiles: build on se-space-platform-scaffold (phase-1/tile/scaffold.lua).
// ---------------------------------------------------------------------------
namespace {
bool startsWith(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }
bool has(const std::string& s, const char* p) { return s.find(p) != std::string::npos; }

std::string baseEntity(std::string n) {
    size_t p = n.find("-_-");
    if (p != std::string::npos) n.resize(p);
    for (const char* suffix : {"-grounded", "-spaced"}) {
        size_t len = std::strlen(suffix);
        if (n.size() > len && n.compare(n.size() - len, len, suffix) == 0) n.resize(n.size() - len);
    }
    return n;
}

// Collision mask has ground_tile: space only.
bool spaceOnly(const std::string& n) {
    if (n == "se-space-elevator") return false; // built on planets
    return startsWith(n, "se-space-") || n == "kr-research-server" || n == "kr-quantum-computer" ||
           n == "se-fluid-burner-generator";
}

// se_allow_in_space machines of blocked types (see the files named above).
const std::unordered_set<std::string> kAllowedInSpace = {
    "se-casting-machine", "se-recycling-facility", "se-fuel-refinery", "se-lifesupport-facility",
    "se-delivery-cannon", "se-delivery-cannon-weapon", "se-energy-transmitter-emitter",
    "se-energy-transmitter-injector", "se-big-turbine", "se-compact-beacon", "se-wide-beacon",
    "kr-fuel-refinery", "kr-electrolysis-plant", "kr-matter-plant", "kr-matter-associator", "kr-fusion-reactor",
    "kr-stabilizer-charging-station", "kr-advanced-lab", "kr-singularity-lab", "kr-singularity-beacon",
    "kr-research-server", "kr-quantum-computer", "kr-se-loader", "kr-se-deep-space-loader-black", "recycler"};
} // namespace

bool DataProcessor::canPlaceOn(const std::string& entityName, Surface surface) const {
    const std::string n = baseEntity(entityName);
    if (surface == Surface::Planet) return !spaceOnly(n);
    if (startsWith(n, "se-space") || startsWith(n, "se-deep-space") || has(n, "storage-tank") || has(n, "valve") ||
        n == "beacon" || kAllowedInSpace.count(n))
        return true;
    // Logistics in block_from_space; chests, inserters, poles and pumps are fine.
    if (has(n, "transport-belt") || has(n, "underground-belt") || has(n, "splitter") || has(n, "loader") ||
        (has(n, "pipe") && !has(n, "heat-pipe")))
        return false;
    for (const char* prefix : {"item-", "entity-"}) {
        auto it = m_machines.find(prefix + n);
        if (it == m_machines.end()) continue;
        const std::string& t = it->second.entityType;
        return !(t == "assembling-machine" || t == "furnace" || t == "lab" || t == "beacon" || t == "offshore-pump");
    }
    return true;
}

bool DataProcessor::machineUsableOn(const std::string& machineId, Surface surface) const {
    // entity-* machines are hidden swap variants or wrecks: nothing places them.
    return startsWith(machineId, "item-") && canPlaceOn(stripPrefix(machineId), surface);
}

DataProcessor::PipeNames DataProcessor::pipesFor(Surface surface) const {
    PipeNames p;
    if (surface == Surface::Space) {
        // Space pipe: max_underground_distance = pipe_span + 1 = 6 (SE combined/pipe.lua).
        p.pipe = m_fluidPorts.value("space_pipe", std::string("se-space-pipe"));
        p.toGround = m_fluidPorts.value("space_pipe_to_ground", std::string("se-space-pipe-to-ground"));
        p.toGroundMax = m_fluidPorts.value("space_pipe_to_ground_max", 6);
    } else {
        p.pipe = m_fluidPorts.value("pipe", std::string("pipe"));
        p.toGround = m_fluidPorts.value("pipe_to_ground", std::string("pipe-to-ground"));
        p.toGroundMax = m_fluidPorts.value("pipe_to_ground_max", 10);
    }
    return p;
}

bool DataProcessor::isPumpEntity(const std::string& entityName) const {
    if (m_fluidPorts.contains("pumps") && m_fluidPorts["pumps"].is_object())
        return m_fluidPorts["pumps"].contains(entityName);
    return entityName == "pump" || entityName == "kr-steel-pump";
}

double DataProcessor::pumpRateOf(const std::string& entityName) const {
    if (m_fluidPorts.contains("pumps") && m_fluidPorts["pumps"].is_object()) {
        const auto& p = m_fluidPorts["pumps"];
        if (p.contains(entityName) && p[entityName].is_number())
            return p[entityName].get<double>();
    }
    return entityName == "kr-steel-pump" ? 2400.0 : 1200.0;
}

std::string DataProcessor::selectPumpForRate(double rate, bool requireCapacity) const {
    std::string bestName;
    double bestRate = 1e30;
    std::string fastestName;
    double fastestRate = -1.0;
    if (m_fluidPorts.contains("pumps") && m_fluidPorts["pumps"].is_object()) {
        for (const auto& [name, val] : m_fluidPorts["pumps"].items()) {
            if (!val.is_number() || name.find("ship-") == 0) continue;
            if (!m_itemNames.empty() && !m_itemNames.count("item-" + name)) continue;
            double r = val.get<double>();
            if (r > fastestRate || (r == fastestRate && name < fastestName)) {
                fastestRate = r;
                fastestName = name;
            }
            if (r + 1e-6 >= rate && (r < bestRate || (r == bestRate && name < bestName))) {
                bestRate = r;
                bestName = name;
            }
        }
    }
    if (!bestName.empty()) return bestName;
    if (requireCapacity && fastestRate >= 0.0 && rate > fastestRate + 1e-6) return "";
    if (!fastestName.empty()) return fastestName;
    return "pump";
}

std::string DataProcessor::loaderForBelt(const std::string& beltName) const {
    if (m_fluidPorts.contains("belt_loaders") && m_fluidPorts["belt_loaders"].is_object()) {
        const auto& bl = m_fluidPorts["belt_loaders"];
        if (bl.contains(beltName) && bl[beltName].is_string()) {
            std::string name = bl[beltName].get<std::string>();
            if (m_itemNames.empty() || m_itemNames.count("item-" + name)) return name;
        }
    }
    return "";
}

std::vector<std::string> DataProcessor::getAllRecipeIds() const {
    std::vector<std::string> result;
    for (const auto& pair : m_recipes) {
        result.push_back(pair.first);
    }
    return result;
}

bool DataProcessor::isHeatPowered(const std::string& machineId) const {
    if (!m_fluidPorts.contains("heat_powered")) return false;
    const std::string bp = stripPrefix(machineId);
    for (const auto& n : m_fluidPorts["heat_powered"]) if (n.is_string() && n.get<std::string>() == bp) return true;
    return false;
}

std::vector<std::string> DataProcessor::fuelItems() const {
    std::unordered_set<std::string> burns; // categories some burner machine takes
    for (const auto& [id, mi] : m_machines)
        if (mi.energyType == "burner") burns.insert(mi.fuelCategories.begin(), mi.fuelCategories.end());
    std::vector<std::string> out;
    for (const auto& [id, f] : m_fuels) if (f.first > 0.0 && burns.count(f.second)) out.push_back(id);
    std::sort(out.begin(), out.end(), [&](const std::string& a, const std::string& b) { return getItemName(a) < getItemName(b); });
    return out;
}

bool DataProcessor::setBurnerFuel(const std::string& fuelItemId) {
    auto fit = m_fuels.find(fuelItemId);
    if (fit == m_fuels.end() || fit->second.first <= 0.0) return false;
    m_burnerFuel = fuelItemId;
    m_recipes = m_recipesBase;
    for (auto& [rid, recipe] : m_recipes) {
        // The machines that can run it, heat-powered ones aside: all burners?
        const MachineInfo* fastest = nullptr;
        bool any = false, allBurner = true;
        for (const auto& id : getProducersForRecipe(rid)) {
            if (isHeatPowered(id)) continue;
            const MachineInfo& mi = m_machines.at(id);
            any = true;
            if (mi.energyType != "burner") { allBurner = false; break; }
            if (!fastest || mi.speed > fastest->speed) fastest = &mi;
        }
        if (!any || !allBurner || !fastest || fastest->usageKW <= 0.0 || fastest->speed <= 0.0) continue;
        if (std::find(fastest->fuelCategories.begin(), fastest->fuelCategories.end(), fit->second.second) == fastest->fuelCategories.end()) continue;
        const double time = recipe.contains("time") && recipe["time"].is_number() ? recipe["time"].get<double>() : 1.0;
        const double perCraft = fastest->usageKW * time / fastest->speed / (fit->second.first * 1000.0);
        if (!recipe.contains("in") || !recipe["in"].is_object()) recipe["in"] = json::object();
        const double had = recipe["in"].contains(fuelItemId) && recipe["in"][fuelItemId].is_number() ? recipe["in"][fuelItemId].get<double>() : 0.0;
        recipe["in"][fuelItemId] = had + perCraft;
        recipe["burnerFuel"] = fuelItemId;
    }
    buildRecipeIndex(); // needs recipes and machines
    return true;
}

std::vector<std::string> DataProcessor::getProducersForRecipe(const std::string& recipeId) const {
    std::vector<std::string> producers;
    auto it = m_recipes.find(recipeId);
    if (it != m_recipes.end()) {
        const auto& recipe = it->second;
        if (recipe.contains("producers") && recipe["producers"].is_array()) {
            for (const auto& prod : recipe["producers"]) {
                std::string prodId = prod.get<std::string>();
                if (m_machines.find(prodId) != m_machines.end()) {
                    producers.push_back(prodId);
                }
            }
        }
    }
    return producers;
}

bool DataProcessor::getMachineInfo(const std::string& machineId, MachineInfo& outInfo) const {
    auto mit = m_machines.find(machineId);
    if (mit != m_machines.end()) {
        outInfo = mit->second;
        return true;
    }
    return false;
}

bool DataProcessor::getBeaconInfo(const std::string& beaconId, BeaconInfo& outInfo) const {
    auto it = m_beacons.find(beaconId);
    if (it != m_beacons.end()) {
        outInfo = it->second;
        return true;
    }
    it = m_beacons.find("item-" + beaconId);
    if (it != m_beacons.end()) {
        outInfo = it->second;
        return true;
    }
    return false;
}

bool DataProcessor::getModuleInfo(const std::string& moduleId, ModuleInfo& outInfo) const {
    auto it = m_modules.find(moduleId);
    if (it != m_modules.end()) {
        outInfo = it->second;
        return true;
    }
    it = m_modules.find("item-" + moduleId);
    if (it != m_modules.end()) {
        outInfo = it->second;
        return true;
    }
    return false;
}

bool DataProcessor::recipeAllowsProductivity(const std::string& recipeId) const {
    auto it = m_recipes.find(recipeId);
    if (it == m_recipes.end()) return false;
    const auto& r = it->second;
    if (r.contains("disallowedEffects") && r["disallowedEffects"].is_array()) {
        for (const auto& ef : r["disallowedEffects"])
            if (ef.is_string() && ef.get<std::string>() == "productivity") return false;
    }
    return true;
}

double DataProcessor::getBeltSpeed(const std::string& beltName) const {
    if (beltName.empty() || !m_data.contains("items") || !m_data["items"].is_array()) return 0.0;
    std::string target = stripPrefix(beltName);
    for (const auto& item : m_data["items"]) {
        if (!item.contains("belt") || !item["belt"].contains("speed")) continue;
        if (stripPrefix(item.value("id", "")) == target) return item["belt"]["speed"].get<double>();
    }
    return 0.0;
}

void DataProcessor::computeModuleBonuses(const std::string& machineId, const StageModules& mods,
                                         double& outSpeedMult, double& outProdBonus,
                                         const std::string& recipeId) const {
    MachineInfo mi;
    int modSlots = getMachineInfo(machineId, mi) ? mi.moduleSlots : 0;
    bool allowProd = recipeId.empty() || recipeAllowsProductivity(recipeId);
    double totalSpeed = 0.0;
    double totalProd = 0.0;

    int used = 0;
    for (const auto& [modId, count] : mods.modules) {
        if (count <= 0 || used >= modSlots) continue;
        ModuleInfo m;
        if (!getModuleInfo(modId, m)) continue;
        if (m.productivity > 0.0 && !allowProd) continue;
        int take = std::min(count, modSlots - used);
        used += take;
        totalSpeed += m.speed * take;
        totalProd += m.productivity * take;
    }

    if (!mods.beacon.empty() && mods.beaconCount > 0.0 && modSlots > 0) {
        BeaconInfo bi;
        if (getBeaconInfo(mods.beacon, bi)) {
            double bSpeed = 0.0;
            int bUsed = 0;
            for (const auto& [modId, count] : mods.beaconModules) {
                if (count <= 0 || bUsed >= bi.moduleSlots) continue;
                ModuleInfo m;
                if (!getModuleInfo(modId, m)) continue;
                int take = std::min(count, bi.moduleSlots - bUsed);
                bUsed += take;
                bSpeed += m.speed * take;
            }
            double effCount = mods.beaconCount;
            if (bi.profile.size() >= 2 && bi.profile[1] == 0.0) {
                effCount = std::min(effCount, 1.0); // SE single-beacon overload limit
            } else if (!bi.profile.empty()) {
                size_t idx = std::min(bi.profile.size() - 1, static_cast<size_t>(std::max(1.0, std::round(effCount)) - 1.0));
                effCount *= bi.profile[idx];
            }
            totalSpeed += bSpeed * bi.effectivity * effCount;
        }
    }

    outSpeedMult = std::max(0.2, 1.0 + totalSpeed);
    outProdBonus = std::max(0.0, totalProd);
}

int DataProcessor::computeStageMachines(const ProductionStage& stage, const nlohmann::json& recipe, const std::unordered_map<std::string, std::string>& machineSelections, const GlobalSettings& settings, MachineInfo& outMachine) const {
    std::string selectedMachine = settings.defaultAssembler.empty() ? "assembling-machine-3" : settings.defaultAssembler;
    auto selIt = machineSelections.find(stage.recipeId);
    if (selIt != machineSelections.end() && !selIt->second.empty()) {
        selectedMachine = selIt->second;
    } else if (!stage.machineId.empty()) {
        selectedMachine = stage.machineId; // what the planner costed
    } else if (!stage.availableMachines.empty()) {
        selectedMachine = stage.availableMachines[0];
    }

    outMachine = MachineInfo();
    if (!getMachineInfo(selectedMachine, outMachine)) {
        outMachine.blueprintName = stripPrefix(selectedMachine);
    }

    // Net yield of the item this stage makes (output minus any consumed back).
    double recipeYield = netYield(recipe, stage.itemId);
    double recipeTime = recipe.value("time", 0.5);
    if (recipeYield <= 0 || recipeTime <= 0 || outMachine.speed <= 0) return 0;

    double prodMult = 1.0 + std::max(0.0, stage.productivityBonus);
    double speedMult = stage.speedMultiplier > 0.0 ? stage.speedMultiplier : 1.0;
    double raw = stage.targetRate / ((recipeYield * prodMult / recipeTime) * outMachine.speed * speedMult);
    if (!std::isfinite(raw) || raw > 1e9) return INT32_MAX;
    return static_cast<int>(std::ceil(raw));
}

// generateBlueprint lives in PipelineLayout.cpp

std::string DataProcessor::compressAndEncode(const nlohmann::json& blueprintJson) const {
    std::string jsonStr = blueprintJson.dump();
    
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (deflateInit(&zs, Z_DEFAULT_COMPRESSION) != Z_OK) return "";
    
    zs.next_in = (Bytef*)jsonStr.data();
    zs.avail_in = jsonStr.size();
    
    int ret;
    char outbuffer[32768];
    std::string outstring;
    
    do {
        zs.next_out = reinterpret_cast<Bytef*>(outbuffer);
        zs.avail_out = sizeof(outbuffer);
        ret = deflate(&zs, Z_FINISH);
        if (outstring.size() < zs.total_out) {
            outstring.append(outbuffer, zs.total_out - outstring.size());
        }
    } while (ret == Z_OK);
    
    deflateEnd(&zs);
    if (ret != Z_STREAM_END) return ""; 
    
    QByteArray compressedData(outstring.data(), outstring.size());
    QByteArray base64Data = compressedData.toBase64();
    return "0" + std::string(base64Data.constData(), base64Data.size());
}

std::string DataProcessor::encodeBlueprintBook(const std::vector<std::pair<std::string, std::string>>& entries,
                                               const std::string& bookLabel) const {
    if (entries.empty()) return "";
    json blueprintsArr = json::array();
    uint64_t version = 562949956894720ULL;
    bool gotVersion = false;
    int index = 0;

    for (const auto& [label, bpStr] : entries) {
        if (bpStr.size() < 2 || bpStr[0] != '0') continue;
        QByteArray b64 = QByteArray::fromRawData(bpStr.data() + 1, static_cast<qsizetype>(bpStr.size() - 1));
        QByteArray raw = QByteArray::fromBase64(b64);
        if (raw.isEmpty()) continue;

        z_stream zs;
        memset(&zs, 0, sizeof(zs));
        if (inflateInit(&zs) != Z_OK) continue;
        zs.next_in = reinterpret_cast<Bytef*>(raw.data());
        zs.avail_in = static_cast<uInt>(raw.size());
        char outbuf[32768];
        std::string inflated;
        int ret;
        do {
            zs.next_out = reinterpret_cast<Bytef*>(outbuf);
            zs.avail_out = sizeof(outbuf);
            ret = inflate(&zs, 0);
            if (inflated.size() < zs.total_out)
                inflated.append(outbuf, zs.total_out - inflated.size());
        } while (ret == Z_OK);
        inflateEnd(&zs);
        if (ret != Z_STREAM_END) continue;

        json parsed = json::parse(inflated, nullptr, false);
        if (parsed.is_discarded() || !parsed.contains("blueprint") || !parsed["blueprint"].is_object()) continue;
        if (!gotVersion && parsed["blueprint"].contains("version") && parsed["blueprint"]["version"].is_number_unsigned()) {
            version = parsed["blueprint"]["version"].get<uint64_t>();
            gotVersion = true;
        }
        if (!label.empty()) parsed["blueprint"]["label"] = label;
        parsed["index"] = index++;
        blueprintsArr.push_back(std::move(parsed));
    }
    if (blueprintsArr.empty()) return "";

    json book = {
        {"blueprint_book", {
            {"item", "blueprint-book"},
            {"label", bookLabel.empty() ? "FBPG Blueprint Book" : bookLabel},
            {"blueprints", std::move(blueprintsArr)},
            {"active_index", 0},
            {"version", version}
        }}
    };
    return compressAndEncode(book);
}

std::vector<std::pair<int, int>> DataProcessor::fluidPortTargets(const BlueprintEntity& e) const {
    std::vector<std::pair<int, int>> out;
    if (e.recipe.empty() || !m_fluidPorts.contains("machines") || !m_fluidPorts["machines"].contains(e.name)) return out;
    auto rit = m_recipes.find(e.recipe);
    if (rit == m_recipes.end()) return out;
    bool usesFluid = false;
    for (const char* side : {"in", "out"})
        if (rit->second.contains(side) && rit->second[side].is_object())
            for (auto it = rit->second[side].begin(); it != rit->second[side].end(); ++it)
                if (it.key().rfind("fluid-", 0) == 0) usesFluid = true;
    if (!usesFluid) return out;
    const nlohmann::json* boxes = &m_fluidPorts["machines"][e.name]["boxes"];
    if (m_fluidPorts.contains("recipe_boxes") && m_fluidPorts["recipe_boxes"].contains(e.name)) {
        const auto& rb = m_fluidPorts["recipe_boxes"][e.name];
        const std::string& r = e.recipe;
        if (rb.contains(r)) boxes = &rb[r];
        else if (r.size() > 4 && r.compare(r.size() - 4, 4, "-alt") == 0 && rb.contains(r.substr(0, r.size() - 4)))
            boxes = &rb[r.substr(0, r.size() - 4)];
    }
    for (const auto& b : *boxes)
        for (const auto& c : b["conns"]) {
            double cx = c[0].get<double>(), cy = c[1].get<double>();
            int cd = c[2].get<int>();
            if (e.mirror) { cx = -cx; if (cd == Direction::East || cd == Direction::West) cd = (cd + 8) % 16; }
            for (int r = 0; r < e.direction / 4; ++r) { double t = cx; cx = -cy; cy = t; cd = (cd + 4) % 16; }
            int tx = static_cast<int>(std::floor(e.x + cx)), ty = static_cast<int>(std::floor(e.y + cy));
            tx += cd == Direction::East ? 1 : cd == Direction::West ? -1 : 0;
            ty += cd == Direction::South ? 1 : cd == Direction::North ? -1 : 0;
            out.push_back({tx, ty});
        }
    return out;
}

#include "DataProcessor.h"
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
        
        m_recipes.clear();
        m_machines.clear();
        m_icons.clear();
        m_itemIconRef.clear();
        m_itemNames.clear();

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
                    if (m.contains("size") && m["size"].is_array() && m["size"].size() == 2) {
                        mi.width = m["size"][0].get<double>();
                        mi.height = m["size"][1].get<double>();
                    }
                    m_machines[id] = mi;
                }
            }
        }
        
        buildRecipeIndex(); // needs recipes and machines
        return true;
    } catch (const std::exception& e) {
        std::cerr << "JSON Parse error: " << e.what() << std::endl;
        return false;
    }
}

std::vector<std::string> DataProcessor::getAllRecipeIds() const {
    std::vector<std::string> result;
    for (const auto& pair : m_recipes) {
        result.push_back(pair.first);
    }
    return result;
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

    double raw = stage.targetRate / ((recipeYield / recipeTime) * outMachine.speed);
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

#include "DataProcessor.h"
#include <cmath>
#include <zlib.h>
#include <QByteArray>
#include <iostream>
#include <fstream>

using json = nlohmann::json;

DataProcessor::DataProcessor() {
}

std::string DataProcessor::stripPrefix(const std::string& id) const {
    if (id.rfind("item-", 0) == 0) return id.substr(5);
    if (id.rfind("entity-", 0) == 0) return id.substr(7);
    if (id.rfind("fluid-", 0) == 0) return id.substr(6);
    return id;
}

bool DataProcessor::loadData(const std::string& filePath) {
    try {
        std::ifstream file(filePath);
        if (!file.is_open()) return false;
        
        m_data = json::parse(file);
        
        m_recipes.clear();
        m_machines.clear();

        if (m_data.contains("recipes") && m_data["recipes"].is_array()) {
            for (const auto& recipe : m_data["recipes"]) {
                if (recipe.contains("id")) {
                    m_recipes[recipe["id"].get<std::string>()] = recipe;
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
        
        return true;
    } catch (const std::exception& e) {
        std::cerr << "JSON Parse error: " << e.what() << std::endl;
        return false;
    }
}

std::vector<std::string> DataProcessor::getAvailableRecipes() const {
    std::vector<std::string> recipes;
    for (const auto& pair : m_recipes) {
        recipes.push_back(pair.first);
    }
    return recipes;
}

std::string DataProcessor::generateBlueprint(const std::string& recipeId, double targetRate, int& outMachinesNeeded, double& outWidth, double& outHeight) {
    outMachinesNeeded = 0;
    outWidth = 3.0;
    outHeight = 3.0;

    auto it = m_recipes.find(recipeId);
    if (it == m_recipes.end()) {
        return "";
    }

    const auto& recipe = it->second;
    
    // Get yield
    double recipeYield = 1.0; 
    if (recipe.contains("out") && recipe["out"].is_object()) {
        // Just take the first output as the primary yield
        for (auto el = recipe["out"].begin(); el != recipe["out"].end(); ++el) {
            recipeYield = el.value().get<double>();
            break;
        }
    }
    
    double recipeTime = recipe.value("time", 0.5); 
    
    // Pick the first available producer machine, default to assembling-machine-3 if none
    MachineInfo machine;
    machine.blueprintName = "assembling-machine-3";
    
    if (recipe.contains("producers") && recipe["producers"].is_array() && !recipe["producers"].empty()) {
        // We'll just pick the first producer that has machine data
        for (const auto& prod : recipe["producers"]) {
            std::string prodId = prod.get<std::string>();
            auto mit = m_machines.find(prodId);
            if (mit != m_machines.end()) {
                machine = mit->second;
                break;
            }
        }
    }
    
    // Items per second = (Yield / Time) * Speed * Machines
    double machinesNeededRaw = targetRate / ((recipeYield / recipeTime) * machine.speed);
    int machinesNeeded = static_cast<int>(std::ceil(machinesNeededRaw));
    if (machinesNeeded <= 0) return "";

    outMachinesNeeded = machinesNeeded;
    outWidth = machine.width;
    outHeight = machine.height;
    
    // Spatial Packing
    // Linear bus-style. 10 machines max per row. 2-tile gap vertically.
    // Odd sizes naturally sit on half tiles. Integer coords represent top-left in some coordinates, 
    // but the center in blueprint is what we care about. Center logic: width/2.0
    
    double gapX = 1.0; 
    double gapY = 2.0;

    std::vector<BlueprintEntity> entities;
    for (int i = 0; i < machinesNeeded; ++i) {
        int row = i / 10;
        int col = i % 10;
        
        double x = (col * (machine.width + gapX)) + (machine.width / 2.0);
        double y = (row * (machine.height + gapY)) + (machine.height / 2.0);
        
        entities.push_back({i + 1, machine.blueprintName, x, y});
    }
    
    // Create JSON blueprint
    json bp;
    bp["blueprint"]["item"] = "blueprint";
    bp["blueprint"]["label"] = "Generated: " + recipeId;
    bp["blueprint"]["entities"] = json::array();
    
    for (const auto& ent : entities) {
        json e;
        e["entity_number"] = ent.entity_number;
        e["name"] = ent.name;
        e["position"]["x"] = ent.x;
        e["position"]["y"] = ent.y;
        bp["blueprint"]["entities"].push_back(e);
    }
    
    return compressAndEncode(bp);
}

std::string DataProcessor::compressAndEncode(const nlohmann::json& blueprintJson) const {
    std::string jsonStr = blueprintJson.dump();
    
    // Zlib compress
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (deflateInit(&zs, Z_BEST_COMPRESSION) != Z_OK) {
        return "";
    }
    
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
    
    if (ret != Z_STREAM_END) {
        return ""; // Compression failed
    }
    
    // Base64 encode using Qt
    QByteArray compressedData(outstring.data(), outstring.size());
    QByteArray base64Data = compressedData.toBase64();
    
    // Prepend version byte "0"
    std::string finalBlueprint = "0" + std::string(base64Data.constData(), base64Data.size());
    return finalBlueprint;
}

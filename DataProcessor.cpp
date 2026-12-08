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

bool DataProcessor::loadData(const std::string& filePath) {
    try {
        std::ifstream file(filePath);
        if (!file.is_open()) return false;
        
        m_data = json::parse(file);
        
        m_recipes.clear();
        m_machines.clear();
        m_icons.clear();
        m_itemToRecipe.clear();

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

        m_itemToAllRecipes.clear();
        if (m_data.contains("items") && m_data["items"].is_array()) {
            for (const auto& item : m_data["items"]) {
                if (item.contains("id")) {
                    std::string id = item["id"].get<std::string>();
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
                    
                    if (recipe.contains("out") && recipe["out"].is_object()) {
                        for (auto el = recipe["out"].begin(); el != recipe["out"].end(); ++el) {
                            m_itemToAllRecipes[el.key()].push_back(id);
                        }
                    } else if (recipe.contains("out") && recipe["out"].is_string()) {
                        m_itemToAllRecipes[recipe["out"].get<std::string>()].push_back(id);
                    } else if (!recipe.contains("out")) {
                        m_itemToAllRecipes[id].push_back(id);
                    }
                }
            }
            
            // Simplest Recipe Priority with Blacklisting
            std::vector<std::string> blacklistedKeywords = {"crush", "recycle", "barrel", "empty", "void", "scrap", "faulty"};
            
            for (const auto& pair : m_itemToAllRecipes) {
                std::string itemId = pair.first;
                std::string bestRecipe = "";
                int minIngredients = 999999;
                
                for (const auto& rId : pair.second) {
                    const auto& r = m_recipes[rId];
                    int ingCount = 0;
                    if (r.contains("in") && r["in"].is_object()) {
                        ingCount = r["in"].size();
                    }
                    
                    // Apply penalty if recipe contains blacklisted keywords
                    for (const auto& kw : blacklistedKeywords) {
                        if (rId.find(kw) != std::string::npos) {
                            ingCount += 1000; // Heavy penalty
                            break;
                        }
                    }
                    if (ingCount < minIngredients) {
                        minIngredients = ingCount;
                        bestRecipe = rId;
                    } else if (ingCount == minIngredients) {
                        // Tie breaker: prefer recipes whose ID exactly matches the item ID
                        if (rId == itemId) {
                            bestRecipe = rId;
                        }
                    }
                }
                m_itemToRecipe[itemId] = bestRecipe;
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

void DataProcessor::computeDependenciesRecursively(const std::string& itemId, double requiredRate, std::unordered_map<std::string, double>& itemRates, std::unordered_set<std::string>& currentPath, const std::unordered_map<std::string, std::string>& recipeOverrides) const {
    if (currentPath.find(itemId) != currentPath.end()) {
        return; // Circular dependency detected, stop recursion
    }
    
    currentPath.insert(itemId);
    itemRates[itemId] += requiredRate;
    
    std::string targetRecipeId;
    auto ovIt = recipeOverrides.find(itemId);
    if (ovIt != recipeOverrides.end()) {
        targetRecipeId = ovIt->second;
    } else {
        auto rit = m_itemToRecipe.find(itemId);
        if (rit == m_itemToRecipe.end()) {
            currentPath.erase(itemId);
            return; 
        }
        targetRecipeId = rit->second;
    }

    auto it = m_recipes.find(targetRecipeId);
    if (it == m_recipes.end()) {
        currentPath.erase(itemId);
        return;
    }
    const auto& recipe = it->second;

    // Raw Resource check (Fix 1)
    if (!recipe.contains("in") || (recipe["in"].is_object() && recipe["in"].empty())) {
        // Do not recurse for raw resources.
        currentPath.erase(itemId);
        return;
    }
    double recipeYield = 1.0;
    if (recipe.contains("out") && recipe["out"].is_object() && recipe["out"].contains(itemId)) {
        recipeYield = recipe["out"][itemId].get<double>();
    } else if (recipe.contains("out") && recipe["out"].is_number()) {
        recipeYield = recipe["out"].get<double>();
    }
    
    double cyclesPerSec = requiredRate / recipeYield;
    if (recipe.contains("in") && recipe["in"].is_object()) {
        for (auto el = recipe["in"].begin(); el != recipe["in"].end(); ++el) {
            double ingRate = cyclesPerSec * el.value().get<double>();
            computeDependenciesRecursively(el.key(), ingRate, itemRates, currentPath, recipeOverrides);
        }
    }
    currentPath.erase(itemId);
}

std::vector<ProductionStage> DataProcessor::getDependencyStages(const std::string& finalRecipeId, double finalRate, const std::unordered_map<std::string, std::string>& recipeOverrides) const {
    std::vector<ProductionStage> stages;
    auto it = m_recipes.find(finalRecipeId);
    if (it == m_recipes.end()) return stages;
    
    const auto& recipe = it->second;
    std::string primaryOutput = finalRecipeId;
    if (recipe.contains("out") && recipe["out"].is_object()) {
        primaryOutput = recipe["out"].begin().key();
    } else if (recipe.contains("out") && recipe["out"].is_string()) {
        primaryOutput = recipe["out"].get<std::string>();
    }
    
    std::unordered_map<std::string, double> itemRates;
    std::unordered_set<std::string> currentPath;
    computeDependenciesRecursively(primaryOutput, finalRate, itemRates, currentPath, recipeOverrides);
    
    for (const auto& pair : itemRates) {
        std::string itemId = pair.first;
        double rate = pair.second;
        
        std::string recId;
        auto ovIt = recipeOverrides.find(itemId);
        if (ovIt != recipeOverrides.end()) {
            recId = ovIt->second;
        } else {
            auto rit = m_itemToRecipe.find(itemId);
            if (rit != m_itemToRecipe.end()) {
                recId = rit->second;
            }
        }
        
        if (!recId.empty()) {
            auto recIt = m_recipes.find(recId);
            if (recIt != m_recipes.end()) {
                const auto& r = recIt->second;
                // Exclude raw resources from being added as a stage
                if (!r.contains("in") || (r["in"].is_object() && r["in"].empty())) {
                    continue;
                }
            }
            
            ProductionStage stage;
            stage.itemId = itemId;
            stage.recipeId = recId;
            stage.targetRate = rate;
            
            auto allRecIt = m_itemToAllRecipes.find(itemId);
            if (allRecIt != m_itemToAllRecipes.end()) {
                stage.availableRecipes = allRecIt->second;
            }
            
            stage.availableMachines = getProducersForRecipe(recId);
            
            if (!stage.availableMachines.empty()) {
                stages.push_back(stage);
            }
        }
    }
    
    // Reverse sort stages so raw resources appear first.
    // In actual implementation, a true topological sort is better, but this approximates depth based on string length or arbitrary map order.
    // To ensure exact topological sorting, we rely on the left-to-right processing. We just need to ensure raw is first.
    // Since itemRates was populated depth-first, we can just sort by number of available machines (heuristically furnaces have fewer than assemblers)
    // Or we can just sort by recipe string. For now, we sort arbitrarily but consistently.
    std::sort(stages.begin(), stages.end(), [](const ProductionStage& a, const ProductionStage& b) {
        return a.recipeId > b.recipeId;
    });
    
    return stages;
}

int DataProcessor::computeStageMachines(const ProductionStage& stage, const nlohmann::json& recipe, const std::unordered_map<std::string, std::string>& machineSelections, const GlobalSettings& settings, MachineInfo& outMachine) const {
    std::string selectedMachine = settings.defaultAssembler.empty() ? "assembling-machine-3" : settings.defaultAssembler;
    auto selIt = machineSelections.find(stage.recipeId);
    if (selIt != machineSelections.end() && !selIt->second.empty()) {
        selectedMachine = selIt->second;
    } else if (!stage.availableMachines.empty()) {
        selectedMachine = stage.availableMachines[0];
    }

    outMachine = MachineInfo();
    if (!getMachineInfo(selectedMachine, outMachine)) {
        outMachine.blueprintName = stripPrefix(selectedMachine);
    }

    // Use the yield of the item this stage makes, not just the first output.
    double recipeYield = 1.0;
    if (recipe.contains("out") && recipe["out"].is_object()) {
        if (recipe["out"].contains(stage.itemId)) {
            recipeYield = recipe["out"][stage.itemId].get<double>();
        } else if (!recipe["out"].empty()) {
            recipeYield = recipe["out"].begin().value().get<double>();
        }
    } else if (recipe.contains("out") && recipe["out"].is_number()) {
        recipeYield = recipe["out"].get<double>();
    }
    double recipeTime = recipe.value("time", 0.5);
    if (recipeYield <= 0 || recipeTime <= 0 || outMachine.speed <= 0) return 0;

    double raw = stage.targetRate / ((recipeYield / recipeTime) * outMachine.speed);
    if (!std::isfinite(raw) || raw > 1e9) return INT32_MAX;
    return static_cast<int>(std::ceil(raw));
}

LayoutInfo DataProcessor::generateBlueprint(const std::vector<ProductionStage>& stages, const std::unordered_map<std::string, std::string>& machineSelections, const GlobalSettings& settings) {
    LayoutInfo info;
    std::vector<BlueprintEntity> entities;
    int entityCounter = 1;
    
    // Size check before building anything: large chains (e.g. atomic-bomb at
    // 10/s) need tens of thousands of machines and millions of entities,
    // which freezes the UI. Report the size instead of laying it out.
    {
        long long totalMachines = 0;
        for (const auto& stage : stages) {
            auto rit = m_recipes.find(stage.recipeId);
            if (rit == m_recipes.end()) continue;
            MachineInfo m;
            totalMachines += std::max(0, computeStageMachines(stage, rit->second, machineSelections, settings, m));
        }
        if (totalMachines > kMaxLayoutMachines) {
            info.error = "This chain needs " + std::to_string(totalMachines) +
                         " machines, more than the layout limit of " + std::to_string(kMaxLayoutMachines) +
                         ". Lower the target rate or pick faster machines.";
            return info;
        }
    }

    double gapX = 5.0;
    double currentX = 0.0;
    
    for (const auto& stage : stages) {
        auto rit = m_recipes.find(stage.recipeId);
        if (rit == m_recipes.end()) continue;
        const auto& recipe = rit->second;
        
        MachineInfo machine;
        int machinesNeeded = computeStageMachines(stage, recipe, machineSelections, settings, machine);
        if (machinesNeeded <= 0) continue;
        
        std::vector<std::string> inputs;
        if (recipe.contains("in") && recipe["in"].is_object()) {
            for (auto el = recipe["in"].begin(); el != recipe["in"].end(); ++el) {
                inputs.push_back(stripPrefix(el.key()));
            }
        }
        
        int numInputBelts = std::max(1, static_cast<int>(std::ceil(inputs.size() / 2.0)));
        if (inputs.empty()) numInputBelts = 0; // e.g. raw resources, though they should be skipped
        int numOutputBelts = 1;
        
        StageLayoutInfo sli;
        sli.machine = machine;
        sli.machinesNeeded = machinesNeeded;
        info.stages.push_back(sli);
        
        double gapY = 1.0; // 1 tile gap vertically between machines
        
        // Calculate X offsets
        double beltsStartX = currentX;
        double inInsX = beltsStartX + numInputBelts + 0.5;
        double machineX = inInsX + 0.5 + (machine.width / 2.0);
        double outInsX = machineX + (machine.width / 2.0) + 0.5;
        double outBeltStartX = outInsX + 0.5;
        
        double totalBlockWidth = numInputBelts + 1.0 + machine.width + 1.0 + numOutputBelts;
        
        double maxY = 0;
        
        // 1. Place Machines & Inserters
        for (int i = 0; i < machinesNeeded; ++i) {
            double rowY = i * (machine.height + gapY) + (machine.height / 2.0) + 1.0; // Start at Y=1.0 to leave room for combinators at Y=0
            
            BlueprintEntity ent;
            ent.entity_number = entityCounter++;
            ent.name = machine.blueprintName;
            ent.x = machineX;
            ent.y = rowY;
            
            ent.recipe = stripPrefix(stage.recipeId);
            entities.push_back(ent);
            
            // Input inserters (1 per input belt)
            for (int b = 0; b < numInputBelts; ++b) {
                BlueprintEntity inIns;
                inIns.entity_number = entityCounter++;
                inIns.name = settings.defaultInserter.empty() ? "inserter" : settings.defaultInserter;
                inIns.x = inInsX;
                inIns.y = rowY;
                inIns.direction = Direction::East; // pulling from left to right
                
                // If it needs to reach further than 1 tile, set pickup_position
                // Distance to the belt is `(inInsX) - (beltsStartX + b + 0.5)`.
                // beltsStartX + numInputBelts + 0.5 - (beltsStartX + b + 0.5) = numInputBelts - b
                double distance = static_cast<double>(numInputBelts - b);
                if (distance > 1.0) {
                    inIns.pickup_x = -distance;
                    inIns.pickup_y = 0.0;
                }
                
                entities.push_back(inIns);
            }
            
            // Output inserter
            BlueprintEntity outIns;
            outIns.entity_number = entityCounter++;
            outIns.name = settings.defaultInserter.empty() ? "inserter" : settings.defaultInserter;
            outIns.x = outInsX;
            outIns.y = rowY;
            outIns.direction = Direction::East; // pulling from left to right
            entities.push_back(outIns);
            
            maxY = std::max(maxY, rowY + (machine.height / 2.0));
        }
        
        int beltRows = static_cast<int>(std::ceil(maxY)) + 1;
        
        // 2. Place Input Belts & Combinators
        for (int b = 0; b < numInputBelts; ++b) {
            double bX = beltsStartX + b + 0.5;
            
            // Combinator at the top
            BlueprintEntity comb;
            comb.entity_number = entityCounter++;
            comb.name = "constant-combinator";
            comb.x = bX;
            comb.y = 0.5;
            comb.direction = Direction::East;
            
            // Determine the 1 or 2 ingredients for this belt
            int ing1Idx = b * 2;
            int ing2Idx = b * 2 + 1;
            int fIdx = 1;
            
            if (ing1Idx < inputs.size()) {
                comb.filters.push_back({inputs[ing1Idx], 1, fIdx++});
                comb.beltIngredients.push_back(inputs[ing1Idx]);
                auto it = m_icons.find(inputs[ing1Idx]);
                if (it != m_icons.end()) comb.beltIcons.push_back(it->second);
            }
            if (ing2Idx < inputs.size()) {
                comb.filters.push_back({inputs[ing2Idx], 1, fIdx++});
                comb.beltIngredients.push_back(inputs[ing2Idx]);
                auto it = m_icons.find(inputs[ing2Idx]);
                if (it != m_icons.end()) comb.beltIcons.push_back(it->second);
            }
            entities.push_back(comb);
            
            // Continuous Belts
            for (int y = 1; y <= beltRows; ++y) {
                BlueprintEntity belt;
                belt.entity_number = entityCounter++;
                belt.name = settings.defaultBelt.empty() ? "transport-belt" : settings.defaultBelt;
                belt.x = bX;
                belt.y = y + 0.5;
                belt.direction = Direction::South;
                if (y == 1) {
                    belt.beltIngredients = comb.beltIngredients; // For viewport rendering
                    belt.beltIcons = comb.beltIcons;
                }
                entities.push_back(belt);
            }
        }
        
        // 3. Place Output Belts & Combinators
        for (int b = 0; b < numOutputBelts; ++b) {
            double bX = outBeltStartX + b + 0.5;
            
            BlueprintEntity comb;
            comb.entity_number = entityCounter++;
            comb.name = "constant-combinator";
            comb.x = bX;
            comb.y = 0.5;
            comb.direction = Direction::East;
            comb.filters.push_back({stripPrefix(stage.itemId), 1, 1});
            comb.beltIngredients.push_back(stripPrefix(stage.itemId));
            auto it = m_icons.find(stripPrefix(stage.itemId));
            if (it != m_icons.end()) comb.beltIcons.push_back(it->second);
            entities.push_back(comb);
            
            for (int y = 1; y <= beltRows; ++y) {
                BlueprintEntity belt;
                belt.entity_number = entityCounter++;
                belt.name = settings.defaultBelt.empty() ? "transport-belt" : settings.defaultBelt;
                belt.x = bX;
                belt.y = y + 0.5;
                belt.direction = Direction::South;
                if (y == 1) {
                    belt.beltIngredients = comb.beltIngredients; // For viewport rendering
                    belt.beltIcons = comb.beltIcons;
                }
                entities.push_back(belt);
            }
        }
        
        currentX += totalBlockWidth + gapX;
    }
    
    json bp;
    bp["blueprint"]["item"] = "blueprint";
    bp["blueprint"]["label"] = "Multi-Stage Layout";
    bp["blueprint"]["version"] = kBlueprintVersion;
    bp["blueprint"]["entities"] = json::array();
    
    for (const auto& ent : entities) {
        if (ent.name == "constant-combinator") continue; // Fix 1: Don't export combinators

        json e;
        e["entity_number"] = ent.entity_number;
        e["name"] = ent.name;
        e["position"]["x"] = ent.x;
        e["position"]["y"] = ent.y;
        if (ent.direction != 0) e["direction"] = ent.direction;
        if (!ent.recipe.empty()) e["recipe"] = ent.recipe;
        
        if (ent.pickup_x != 0 || ent.pickup_y != 0) {
            e["pickup_position"]["x"] = ent.pickup_x;
            e["pickup_position"]["y"] = ent.pickup_y;
        }
        
        if (!ent.filters.empty()) {
            json control_behavior;
            json filtersArray = json::array();
            for (const auto& f : ent.filters) {
                json filterObj;
                filterObj["signal"]["type"] = "item";
                filterObj["signal"]["name"] = f.name;
                filterObj["count"] = f.count;
                filterObj["index"] = f.index;
                filtersArray.push_back(filterObj);
            }
            control_behavior["filters"] = filtersArray;
            e["control_behavior"] = control_behavior;
        }
        
        bp["blueprint"]["entities"].push_back(e);
    }
    
    info.entities = entities;
    info.blueprintString = compressAndEncode(bp);
    return info;
}

std::string DataProcessor::compressAndEncode(const nlohmann::json& blueprintJson) const {
    std::string jsonStr = blueprintJson.dump();
    
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (deflateInit(&zs, Z_BEST_COMPRESSION) != Z_OK) return "";
    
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

#pragma once

#include <string>
#include <vector>
#include <unordered_map>
#include <nlohmann/json.hpp>

struct BlueprintEntity {
    int entity_number;
    std::string name;
    double x;
    double y;
};

// Represents a parsed machine from data.json
struct MachineInfo {
    std::string id;
    std::string blueprintName; // Stripped "item-" or "entity-"
    double speed = 1.0;
    double width = 3.0;
    double height = 3.0;
};

class DataProcessor {
public:
    DataProcessor();
    
    // Load and parse data.json
    bool loadData(const std::string& filePath);

    // Calculate required machines and generate layout
    // Returns the blueprint string
    std::string generateBlueprint(const std::string& recipeId, double targetRate, int& outMachinesNeeded, double& outWidth, double& outHeight);

    // Get list of available recipes
    std::vector<std::string> getAvailableRecipes() const;

private:
    nlohmann::json m_data;
    
    // Quick lookup maps
    std::unordered_map<std::string, nlohmann::json> m_recipes;
    std::unordered_map<std::string, MachineInfo> m_machines;
    
    std::string compressAndEncode(const nlohmann::json& blueprintJson) const;
    std::string stripPrefix(const std::string& id) const;
};

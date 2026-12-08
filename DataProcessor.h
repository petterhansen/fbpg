#pragma once

#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <nlohmann/json.hpp>

struct IconCoords {
    int x = 0;
    int y = 0;
};

// Factorio 2.0 uses a 16-way direction scheme (1.x used 8-way: E=2, S=4, W=6).
namespace Direction {
    constexpr int North = 0;
    constexpr int East  = 4;
    constexpr int South = 8;
    constexpr int West  = 12;
}

// Blueprint "version": four 16-bit fields major.minor.patch.dev packed into
// one 64-bit integer. Matches the 2.0.77 data.json, so the game reads the
// directions above as 2.0 values rather than migrating them from 1.x.
constexpr long long kBlueprintVersion =
    (2LL << 48) | (0LL << 32) | (77LL << 16) | 0LL;

struct BlueprintEntity {
    int entity_number;
    std::string name;
    double x;
    double y;
    int direction = 0; // A Direction:: value (Factorio 2.0 16-way scheme)
    std::string recipe; // For assemblers
    
    // For adjustable inserters
    double pickup_x = 0;
    double pickup_y = 0;
    
    // For combinators
    struct Filter {
        std::string name;
        int count;
        int index;
    };
    std::vector<Filter> filters;
    
    // For UI Rendering
    std::vector<std::string> beltIngredients;
    std::vector<IconCoords> beltIcons;
};

// Represents a parsed machine from data.json
struct MachineInfo {
    std::string id;
    std::string blueprintName; // Stripped "item-" or "entity-"
    std::string category;
    double speed = 1.0;
    double width = 3.0;
    double height = 3.0;
    IconCoords iconCoords;
};

struct ProductionStage {
    std::string itemId;
    std::string recipeId;
    double targetRate = 0.0;
    std::vector<std::string> availableRecipes;
    std::vector<std::string> availableMachines;
};

struct StageLayoutInfo {
    MachineInfo machine;
    int machinesNeeded = 0;
};

// Represents parsed layout info returned to the UI
// Above this many machines in one layout, generateBlueprint refuses and sets
// LayoutInfo::error instead (layouts grow to millions of entities otherwise).
constexpr int kMaxLayoutMachines = 2000;

struct LayoutInfo {
    std::string error; // Non-empty when no layout was generated
    std::string blueprintString;
    std::vector<StageLayoutInfo> stages;
    std::vector<BlueprintEntity> entities;
};

struct GlobalSettings {
    std::string defaultBelt;
    std::string defaultInserter;
    std::string defaultAssembler;
};

class DataProcessor {
public:
    DataProcessor() = default;
    
    // Load data from JSON and build internal maps
    bool loadData(const std::string& filePath);
    
    // Get dependency tree flattened into a topological sort
    std::vector<ProductionStage> getDependencyStages(const std::string& finalRecipeId, double finalRate, const std::unordered_map<std::string, std::string>& recipeOverrides) const;
    
    // Calculate required machines and generate layout using column strategy
    LayoutInfo generateBlueprint(const std::vector<ProductionStage>& stages, const std::unordered_map<std::string, std::string>& machineSelections, const GlobalSettings& settings);
    
    // Return a list of all recipe IDs
    std::vector<std::string> getAllRecipeIds() const;
    
    std::vector<std::string> getAvailableBelts() const { return m_availableBelts; }
    std::vector<std::string> getAvailableInserters() const { return m_availableInserters; }
    std::vector<std::string> getAvailableAssemblers() const { return m_availableAssemblers; }

    // Get producers for a given recipe
    std::vector<std::string> getProducersForRecipe(const std::string& recipeId) const;

    // Get the machine info
    bool getMachineInfo(const std::string& machineId, MachineInfo& outInfo) const;

private:
    nlohmann::json m_data;
    
    // Quick lookup maps
    std::unordered_map<std::string, nlohmann::json> m_recipes;
    std::unordered_map<std::string, std::string> m_itemToRecipe; // Default recipe mapping
    std::unordered_map<std::string, std::vector<std::string>> m_itemToAllRecipes; // All valid recipes
    std::unordered_map<std::string, MachineInfo> m_machines;
    std::unordered_map<std::string, IconCoords> m_icons;
    
    std::vector<std::string> m_availableBelts;
    std::vector<std::string> m_availableInserters;
    std::vector<std::string> m_availableAssemblers;
    
    std::string compressAndEncode(const nlohmann::json& blueprintJson) const;
    std::string stripPrefix(const std::string& id) const;
    int computeStageMachines(const ProductionStage& stage, const nlohmann::json& recipe, const std::unordered_map<std::string, std::string>& machineSelections, const GlobalSettings& settings, MachineInfo& outMachine) const;
    void computeDependenciesRecursively(const std::string& itemId, double requiredRate, std::unordered_map<std::string, double>& itemRates, std::unordered_set<std::string>& currentPath, const std::unordered_map<std::string, std::string>& recipeOverrides) const;
};

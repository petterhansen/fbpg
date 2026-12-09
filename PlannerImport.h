#pragma once
// Import a production plan from other planners: Factory Planner and Helmod
// export strings, YAFC share strings and project files. The plan is turned
// into planner options (forced recipes and machines, supplied items), so the
// normal planner and layout run on it.

#include "DataProcessor.h"
#include <string>
#include <unordered_map>
#include <vector>

struct ImportedModule {
    std::string name; // prototype name as in the source (e.g. "speed-module-3")
    double count = 0;
};

// One recipe line of the source plan, with names as the source wrote them.
struct ImportedLine {
    std::string recipe;  // recipe prototype name
    std::string machine; // crafting entity name ("" when not given)
    std::vector<ImportedModule> modules;
    std::string beacon;  // beacon entity name ("" when none)
    double beaconCount = 0; // beacons per machine (FP, Helmod); YAFC stores none (0)
    std::vector<ImportedModule> beaconModules;
    bool skip = false;   // mining, pumping, power, ...: not something to build here
    bool enabled = true;
};

// A wanted output. Exactly one of the amounts is used, in this order.
struct ImportedTarget {
    std::string name;       // item or fluid prototype name
    bool fluid = false;
    double rate = 0;        // per second
    double machines = 0;    // FP "machines" definition: count of the machine making it
    double belts = 0;       // FP "belts" definition: full belts of beltName
    std::string beltName;
};

struct ImportedPlan {
    std::string name; // factory / page / block name
    std::vector<ImportedTarget> targets;
    std::vector<ImportedLine> lines; // source order (top of the plan first)
};

struct ImportResult {
    std::string format; // "Factory Planner", "Helmod", "YAFC"
    std::string error;  // non-empty: nothing usable
    std::vector<ImportedPlan> plans;
};

// Detects the format and parses it. Accepts the exchange string, or the
// decoded JSON / Lua text, or a YAFC project file's contents.
ImportResult parsePlannerExport(const std::string& text);

// Modules of one recipe, mapped to data.json ids. Stored for later use
// (beacons / modules are not laid out yet).
struct ImportedModules {
    std::vector<std::pair<std::string, double>> modules; // item id, count
    std::string beacon;                                   // machine id
    double beaconCount = 0;
    std::vector<std::pair<std::string, double>> beaconModules;
};

// A plan mapped onto data.json, ready for DataProcessor::planProduction.
struct PlannerSetup {
    bool valid = false;
    std::string error;            // missing items / recipes, no target, ...
    std::string targetItem;       // data id
    double rate = 0;              // per second
    PlannerOptions options;       // recipeChoices, machineChoices, suppliedItems, maxDepth
    std::unordered_map<std::string, ImportedModules> modules; // recipe id -> modules
    std::vector<std::string> notes; // what was skipped or changed
};

// Lists the targets of a plan that FBPG can build (data ids).
std::vector<std::string> importTargets(const ImportedPlan& plan, const DataProcessor& data);

// Maps the plan onto the data for one of its targets ("" = the first).
// preferredMachine is passed through to the planner options.
PlannerSetup applyImportedPlan(const ImportedPlan& plan, const DataProcessor& data, const std::string& targetItem = "",
                               const std::string& preferredMachine = "");

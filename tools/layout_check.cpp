#include <cstdlib>
// Layout test driver: plans each target item at 1/s, generates its blueprint
// and prints one JSON line per item for tools/validate_layout.py.
//   layout_check.exe all | python tools/validate_layout.py game-json/data.json
//   layout_check.exe item-electronic-circuit | python tools/validate_layout.py game-json/data.json --verbose
//   layout_check.exe --list   (all target ids; tools/run_checks.py runs them in parallel)

#include "DataProcessor.h"
#include <iostream>
using json = nlohmann::json;
int main(int argc, char** argv) {
    DataProcessor p;
    if (!p.loadData("E:/Projects/FBPG/game-json/data.json")) return 1;
    PlannerOptions o; o.preferredMachine = "assembling-machine-3";
    double rate = 1.0;
    std::vector<std::string> targets;
    if (argc > 1 && std::string(argv[1]) == "--list") { // target ids, one per line (for tools/run_checks.py)
        for (const auto& t : p.getTargetItems()) std::cout << t << '\n';
        return 0;
    }
    if (argc > 1 && std::string(argv[1]) == "all") targets = p.getTargetItems();
    else for (int i = 1; i < argc; ++i) targets.push_back(argv[i]);
    GlobalSettings g{"transport-belt", "inserter", "assembling-machine-3"};
    if (const char* mode = std::getenv("FBPG_MODE")) g.layoutMode = std::atoi(mode); // 0 spacious, 1 compact, 2 dense
    g.squareFold = std::getenv("FBPG_FOLD") != nullptr;
    g.trainStations = std::getenv("FBPG_TRAINS") != nullptr; // train stations for inputs and product
    for (auto& t : targets) {
        if (std::getenv("FBPG_STACK_DUMP")) std::cerr << "TARGET " << t << std::endl;
        auto plan = p.planProduction(t, rate, o);
        json out; out["target"] = t;
        if (!plan.valid) { out["skip"] = plan.error; std::cout << out.dump() << "\n"; continue; }
        std::unordered_map<std::string, std::string> sel;
        for (auto& s : plan.stages) sel[s.recipeId] = s.machineId;
        auto info = p.generateBlueprint(plan.stages, sel, g);
        if (!info.error.empty()) { out["skip"] = info.error; std::cout << out.dump() << "\n"; continue; }
        out["bp"] = info.blueprintString;
        out["overlaps"] = info.overlaps;
        out["warnings"] = info.warnings;
        out["connections"] = json::array();
        for (auto& c : info.connections) {
            json j; j["item"] = c.itemId; j["external"] = c.external; j["from"] = {c.from.first, c.from.second};
            j["to"] = json::array(); for (auto& tt : c.to) j["to"].push_back({tt.first, tt.second});
            out["connections"].push_back(j);
        }
        out["unpiped"] = info.unpipedRecipes;
        out["load"] = json::object(); // recipe -> planned machines (fractional), for throughput checks
        for (auto& s : plan.stages) out["load"][s.recipeId] = s.machinesExact;
        out["merges"] = json::array();
        for (auto& m : info.merges) out["merges"].push_back({{"tile", {m.tile.first, m.tile.second}}, {"a", m.itemA}, {"b", m.itemB}});
        if (g.trainStations) {
            out["stations"] = json::array();
            for (auto& f : info.stationFeeds)
                out["stations"].push_back({{"item", f.item}, {"fluid", f.fluid}, {"loading", f.loading}, {"rate", f.rate},
                                           {"from", {f.from.first, f.from.second}}, {"to", {f.to.first, f.to.second}}, {"wagons", f.wagons}});
        }
        std::cout << out.dump() << "\n";
    }
}

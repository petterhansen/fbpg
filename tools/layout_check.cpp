#include <filesystem>
#include <algorithm>
#include <cstdlib>
// Layout test driver: plans each target item at 1/s, generates its blueprint
// and prints one JSON line per item for tools/validate_layout.py.
//   layout_check.exe all | python tools/validate_layout.py game-json/data.json
//   layout_check.exe item-electronic-circuit | python tools/validate_layout.py game-json/data.json --verbose
//   layout_check.exe --list   (all target ids; tools/run_checks.py runs them in parallel)
//   layout_check.exe item-roboport@0.05   (a target at its own rate; FBPG_RATE sets the default, 1/s)
//   FBPG_PLAN_ONLY=1: print each plan's machine and stage counts, no layout
//   FBPG_SURFACE=space: plan and lay out for space (SE rules, scaffolding tiles)
//   FBPG_LOADS=1 adds the C++ belt loads (LoadAnalysis); validate_layout.py compares them with its own

//   layout_check.exe --import FILE [TARGET]   (parse a planner export, print the plan)

#include "DataProcessor.h"
#include "LoadAnalysis.h"
#include "PlannerImport.h"
#include <fstream>
#include <iostream>
#include <sstream>
using json = nlohmann::json;

// Prints every plan of the export and the stages planned for its first (or the given) target.
static int importCheck(const DataProcessor& p, const char* file, const std::string& wanted) {
    std::ifstream in(file, std::ios::binary);
    if (!in) { std::cout << "cannot open " << file << "\n"; return 2; }
    std::stringstream ss; ss << in.rdbuf();
    ImportResult r = parsePlannerExport(ss.str());
    std::cout << "format: " << (r.format.empty() ? "?" : r.format) << "\n";
    if (!r.error.empty()) { std::cout << "error: " << r.error << "\n"; return 1; }
    int failures = 0;
    for (const auto& plan : r.plans) {
        std::cout << "\nplan: " << plan.name << " (" << plan.lines.size() << " lines)\n";
        for (const auto& t : plan.targets)
            std::cout << "  target " << t.name << (t.fluid ? " (fluid)" : "") << " rate " << t.rate << " machines " << t.machines
                      << " belts " << t.belts << (t.beltName.empty() ? "" : " " + t.beltName) << "\n";
        for (const auto& l : plan.lines) {
            std::cout << "  line " << l.recipe << " @ " << (l.machine.empty() ? "-" : l.machine) << (l.skip ? " [skip]" : "")
                      << (l.enabled ? "" : " [off]");
            for (const auto& m : l.modules) std::cout << " " << m.name << "x" << m.count;
            if (!l.beacon.empty()) {
                std::cout << " | " << l.beacon << "x" << l.beaconCount;
                for (const auto& m : l.beaconModules) std::cout << " " << m.name << "x" << m.count;
            }
            std::cout << "\n";
        }
        PlannerSetup s = applyImportedPlan(plan, p, wanted, "assembling-machine-3");
        for (const auto& n : s.notes) std::cout << "  note: " << n << "\n";
        if (!s.valid) { std::cout << "  error: " << s.error << "\n"; ++failures; continue; }
        ProductionPlan pl = p.planProduction(s.targetItem, s.rate, s.options);
        std::cout << "  planned " << s.targetItem << " at " << s.rate << " /s: " << pl.stages.size() << " stages, "
                  << pl.totalMachines << " machines\n";
        for (const auto& st : pl.stages)
            std::cout << "    stage " << st.itemId << " <- " << st.recipeId << " @ " << st.machineId << " rate " << st.targetRate
                      << " machines " << st.machinesExact << "\n";
        for (const auto& i : pl.inputs) std::cout << "    input " << i.itemId << " " << i.rate << "\n";
    }
    return failures ? 1 : 0;
}
int main(int argc, char** argv) {
    DataProcessor p;
    const std::string dataDir = DataProcessor::findDataDir(std::filesystem::absolute(argv[0]).parent_path().string());
    if (dataDir.empty() || !p.loadData(dataDir + "data.json")) { std::cerr << "no game-json/data.json found\n"; return 1; }
    PlannerOptions o; o.preferredMachine = "assembling-machine-3";
    if (const char* fuel = std::getenv("FBPG_FUEL")) // test only: boiler fuel item id
        if (!p.setBurnerFuel(fuel)) { std::cerr << "unknown fuel " << fuel << "\n"; return 1; }
    double rate = 1.0;
    std::vector<std::string> targets;
    if (argc > 1 && std::string(argv[1]) == "--list") { // target ids, one per line (for tools/run_checks.py)
        for (const auto& t : p.getTargetItems()) std::cout << t << '\n';
        return 0;
    }
    if (argc > 2 && std::string(argv[1]) == "--import") return importCheck(p, argv[2], argc > 3 ? argv[3] : "");
    if (argc > 3 && std::string(argv[1]) == "--power") { // a power plant: type (PowerPlantType), MW (for tools/ingame_powerplant_probe.py)
        GlobalSettings g{"fast-transport-belt", "", "fast-inserter", "assembling-machine-3", "substation"};
        if (const char* pole = std::getenv("FBPG_POLE")) g.defaultPole = pole; // test only
        if (const char* level = std::getenv("FBPG_MODULES")) g.plantModuleLevel = std::atoi(level);
        if (std::getenv("FBPG_NO_BEACONS")) g.plantBeacons = false;
        const LayoutInfo info = p.generatePowerPlant(static_cast<PowerPlantType>(std::atoi(argv[2])), std::atof(argv[3]), g);
        json out = {{"error", info.error}, {"bp", info.blueprintString}, {"mw", info.estimatedPowerMW}, {"badge", info.layoutBadge},
                    {"warnings", info.warnings}, {"overlaps", info.overlaps}, {"entities", json::array()}};
        for (const auto& e : info.entities) {
            json je = {{"name", e.name}, {"x", e.x}, {"y", e.y}, {"dir", e.direction}};
            if (!e.recipe.empty()) je["recipe"] = e.recipe;
            out["entities"].push_back(std::move(je));
        }
        std::cout << out.dump() << "\n";
        return 0;
    }
    if (argc > 1 && std::string(argv[1]) == "all") targets = p.getTargetItems();
    else for (int i = 1; i < argc; ++i) targets.push_back(argv[i]);
    GlobalSettings g;
    g.defaultBelt = "transport-belt";
    g.defaultInserter = "inserter";
    if (const char* ins = std::getenv("FBPG_INSERTER")) g.defaultInserter = ins; // test only
    if (const char* r = std::getenv("FBPG_RATE")) rate = std::atof(r); // test only: target items/s
    g.defaultAssembler = "assembling-machine-3";
    if (const char* mb = std::getenv("FBPG_MAX_BELT")) {
        g.maxBelt = mb;
        o.maxBeltSpeed = p.getBeltSpeed(mb);
    }
    if (const char* mm = std::getenv("FBPG_MACHINE_MODULES")) {
        o.machineModuleMode = std::string(mm) == "always" ? MachineModuleMode::Always : MachineModuleMode::AutoShortfall;
        o.defaultMachineModule = "item-productivity-module-3";
    }
    if (std::getenv("FBPG_LP")) o.useLpSolver = true;
    if (const char* mode = std::getenv("FBPG_MODE")) g.layoutMode = std::atoi(mode); // 0 spacious, 1 compact, 2 dense
    if (const char* opt = std::getenv("FBPG_SYNTH_OPT")) {
        g.synthKeepBest = true;
        g.synthTimeBudget = std::max(1.0, std::atof(opt));
        g.synthMaxAttempts = 20000;
    }
    g.squareFold = std::getenv("FBPG_FOLD") != nullptr;
    if (const char* r = std::getenv("FBPG_INSERTER_RESEARCH")) g.inserterResearch = std::atoi(r); // 0-7
    g.trainStations = std::getenv("FBPG_TRAINS") != nullptr; // train stations for inputs and product
    if (std::getenv("FBPG_BEACONS")) {
        o.useBeacons = g.useBeacons = true;
        o.defaultBeacon = g.defaultBeacon = "item-beacon";
        o.defaultBeaconModule = g.defaultBeaconModule = "item-speed-module-3";
    }
    const char* surface = std::getenv("FBPG_SURFACE"); // "space" or planet (default)
    if (surface && std::string(surface) == "space") o.surface = g.surface = Surface::Space;
    for (auto& arg : targets) {
        // TARGET@RATE overrides FBPG_RATE for that target (tools/realistic_targets.py)
        const size_t at = arg.find('@');
        const std::string t = arg.substr(0, at);
        const double tRate = at == std::string::npos ? rate : std::atof(arg.c_str() + at + 1);
        if (std::getenv("FBPG_STACK_DUMP")) std::cerr << "TARGET " << t << std::endl;
        auto plan = p.planProduction(t, tRate, o);
        json out; out["target"] = t;
        out["rate"] = tRate;
        if (std::getenv("FBPG_PLAN_ONLY")) { // test only: the plan's size, no layout
            if (!plan.valid) out["skip"] = plan.error;
            else { out["machines"] = plan.totalMachines; out["stages"] = plan.stages.size(); }
            std::cout << out.dump() << "\n";
            continue;
        }
        out["surface"] = g.surface == Surface::Space ? "space" : "planet";
        if (!plan.valid) { out["skip"] = plan.error; std::cout << out.dump() << "\n"; continue; }
        std::unordered_map<std::string, std::string> sel;
        for (auto& s : plan.stages) sel[s.recipeId] = s.machineId;
        if (const char* pref = std::getenv("FBPG_PREFER")) { // test only: comma list of machines to use where they can
            std::string list = pref;
            for (auto& s : plan.stages) {
                for (size_t i = 0; i <= list.size();) {
                    size_t j = list.find(',', i); if (j == std::string::npos) j = list.size();
                    const std::string m = list.substr(i, j - i); i = j + 1;
                    std::string id;
                    for (const auto& a : s.availableMachines) if (a == m || a == "item-" + m) id = a;
                    if (id.empty()) continue;
                    sel[s.recipeId] = id;
                    MachineInfo was, now; // planned load follows the machine used
                    if (id != s.machineId && p.getMachineInfo(s.machineId, was) && p.getMachineInfo(id, now) && now.speed > 0)
                        s.machinesExact *= was.speed / now.speed;
                    break;
                }
            }
        }
        auto info = p.generateBlueprint(plan.stages, sel, g);
        if (!info.error.empty()) { out["skip"] = info.error; std::cout << out.dump() << "\n"; continue; }
        out["bp"] = info.blueprintString;
        out["overlaps"] = info.overlaps;
        out["warnings"] = info.warnings;
        if (!info.layoutBadge.empty()) out["badge"] = info.layoutBadge;
        out["plan_warnings"] = plan.warnings;
        out["connections"] = json::array();
        for (auto& c : info.connections) {
            json j; j["item"] = c.itemId; j["external"] = c.external; j["from"] = {c.from.first, c.from.second};
            j["to"] = json::array(); for (auto& tt : c.to) j["to"].push_back({tt.first, tt.second});
            if (c.byproduct) j["byproduct"] = true;
            if (c.returned) j["returned"] = true;
            out["connections"].push_back(j);
        }
        out["unpiped"] = info.unpipedRecipes;
        out["stages"] = json::array(); // recipe, item, items/s
        for (auto& s : plan.stages) out["stages"].push_back({{"recipe", s.recipeId}, {"item", s.itemId}, {"rate", s.targetRate}, {"productivity", s.productivityBonus}});
        out["load"] = json::object(); // recipe -> planned machines (fractional), for throughput checks
        for (auto& s : plan.stages) out["load"][s.recipeId] = s.machinesExact;
        if (std::getenv("FBPG_LOADS")) {
            auto rep = analyzeLoad(info, plan.stages, p);
            out["tile_loads"] = json::array(); // [x, y, flow, capacity] per belt node
            for (const auto& b : rep.belts) out["tile_loads"].push_back({b.x, b.y, b.flow, b.cap});
            out["pipe_segments"] = rep.pipeSegments;
        }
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

#include <filesystem>
// Renders the preview with the load overlay on to a PNG (to check the look).
//   overlay_shot.exe item-advanced-circuit 2 out.png [mode]
#include <QApplication>
#include <QCoreApplication>
#include <QPixmap>
#include <cstdlib>
#include <iostream>
#include "BlueprintView.h"
#include "DataProcessor.h"
#include "LoadAnalysis.h"

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    if (argc < 4) { std::cerr << "usage: overlay_shot target rate out.png [mode]\n"; return 2; }
    DataProcessor p;
    const std::string dataDir = DataProcessor::findDataDir(std::filesystem::absolute(argv[0]).parent_path().string());
    if (dataDir.empty() || !p.loadData(dataDir + "data.json")) { std::cerr << "no game-json/data.json found\n"; return 1; }
    PlannerOptions o;
    o.preferredMachine = "assembling-machine-3";
    auto plan = p.planProduction(argv[1], std::atof(argv[2]), o);
    if (!plan.valid) { std::cerr << plan.error << "\n"; return 1; }
    std::unordered_map<std::string, std::string> sel;
    for (auto& s : plan.stages) sel[s.recipeId] = s.machineId;
    GlobalSettings g{"transport-belt", "inserter", "assembling-machine-3", "substation"};
    g.layoutMode = argc > 4 ? std::atoi(argv[4]) : 1;
    auto info = p.generateBlueprint(plan.stages, sel, g);
    if (!info.error.empty()) { std::cerr << info.error << "\n"; return 1; }

    BlueprintView v;
    v.loadSpritesheet(QString::fromStdString(dataDir + "icons.png"));
    v.setIconLookup([&](const std::string& recipe, IconCoords& c) {
        for (const auto& s : plan.stages)
            if (s.recipeId == recipe) return p.getItemIcon(s.itemId, c);
        return p.getItemIcon(recipe, c);
    });
    v.setNameLookup([&](const std::string& id) {
        for (const auto& s : plan.stages)
            if (s.recipeId == id) return QString::fromStdString(p.getItemName(s.itemId));
        return QString::fromStdString(p.getItemName(id));
    });
    v.setLoadAnalyzer([&](const LayoutInfo& l) { return analyzeLoad(l, plan.stages, p); });
    v.resize(1600, 1000);
    v.show();
    QCoreApplication::processEvents();
    v.setGridAndEntities(info, true);
    v.setLoadOverlay(true);
    for (int i = 0; i < 5; ++i) QCoreApplication::processEvents();
    if (!v.grab().save(argv[3])) return 1;
    std::cout << argv[3] << "\n";
    return 0;
}

// Mode 5: Human / Tileable layout (GlobalSettings::layoutMode == 5).
//
// Combines readability, single-tier upgrade-planner-friendly belts,
// deterministic mirrored rows, and clean 2-tile-pitch corridors.
// See docs/human-mode-plan.md for Phase A / B / C roadmap.

#include "DataProcessor.h"
#include "GridRouter.h"
#include "LoadAnalysis.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

bool isSolidItemId(const std::string& id) {
    return id.rfind("fluid-", 0) != 0;
}

} // namespace

LayoutInfo DataProcessor::humanLayout(const std::vector<ProductionStage>& stages,
                                      const std::unordered_map<std::string, std::string>& machineSelections,
                                      const GlobalSettings& settings) {
    // 1. Estimate peak solid belt flow across all stage outputs and recipe inputs
    //    so we can pick ONE clean belt tier for the whole blueprint (upgrade-planner friendly).
    double peakSolidRate = 0.0;
    for (const auto& st : stages) {
        if (isSolidItemId(st.itemId)) peakSolidRate = std::max(peakSolidRate, st.targetRate);
        auto rit = m_recipes.find(st.recipeId);
        if (rit == m_recipes.end() || !rit->second.contains("in") || !rit->second["in"].is_object()) continue;
        double made = 0.0;
        if (rit->second.contains("out") && rit->second["out"].is_object() && rit->second["out"].contains(st.itemId))
            made = rit->second["out"][st.itemId].get<double>();
        if (made <= 0.0) continue;
        const double craftsPerSec = st.targetRate / made;
        for (const auto& [inId, qty] : rit->second["in"].items()) {
            if (!isSolidItemId(inId) || !qty.is_number()) continue;
            peakSolidRate = std::max(peakSolidRate, craftsPerSec * qty.get<double>());
        }
    }

    // 2. Choose single belt tier: start from defaultBelt, upgrade only if needed to carry
    //    peakSolidRate without slow belts, capped at settings.maxBelt.
    const bool space = settings.surface == Surface::Space;
    const std::string defaultBelt = settings.defaultBelt.empty() ? "transport-belt" : settings.defaultBelt;
    const double maxBeltSpeed = !settings.maxBelt.empty() ? getBeltSpeed(settings.maxBelt) : 0.0;
    const double defaultSpeed = getBeltSpeed(defaultBelt);

    struct BeltCand { std::string name; double speed; };
    std::vector<BeltCand> cands;
    if (m_data.contains("items") && m_data["items"].is_array()) {
        const std::string spaceBelt = spaceBeltName();
        for (const auto& it : m_data["items"]) {
            if (!it.contains("belt") || !it["belt"].contains("speed")) continue;
            std::string name = stripPrefix(it.value("id", ""));
            if (name.find("transport-belt") == std::string::npos) continue;
            double speed = it["belt"]["speed"].get<double>();
            if (space) {
                if ((spaceBelt.empty() || name != spaceBelt) && !(name == defaultBelt && canPlaceOn(name, Surface::Space)))
                    continue;
            } else {
                if (name.find("space") != std::string::npos) continue;
                if (maxBeltSpeed > 0.0 && speed > maxBeltSpeed + 1e-9) continue;
            }
            cands.push_back({name, speed});
        }
    }
    std::sort(cands.begin(), cands.end(), [](const BeltCand& a, const BeltCand& b) {
        return a.speed != b.speed ? a.speed < b.speed : a.name < b.name;
    });

    std::string chosenBelt = defaultBelt;
    if (!cands.empty()) {
        const double minNeed = std::max(defaultSpeed, peakSolidRate);
        bool picked = false;
        for (const auto& c : cands) {
            if (c.speed + 1e-9 >= minNeed) {
                chosenBelt = c.name;
                picked = true;
                break;
            }
        }
        if (!picked) chosenBelt = cands.back().name;
    }

    // 3. Configure deterministic, readable layout parameters:
    //    - layoutMode = 2 (dense mirrored pairs with automatic inserter doubling/scaling)
    //    - Single-tier belt: both defaultBelt and maxBelt set to chosenBelt
    //    - Fixed 2-tile bus pitch (no cramped pitch-1 underground-heavy hopping)
    //    - Direct-insertion chains enabled for compact, human-readable motifs
    //    - Beacons preserved when settings.useBeacons is enabled
    GlobalSettings hs = settings;
    hs.layoutMode = 2;
    hs.defaultBelt = chosenBelt;
    hs.maxBelt = chosenBelt;
    hs.squareFold = false;

    LayoutInfo info = generateLayout(stages, machineSelections, hs, /*useChains=*/true, /*busPitch=*/2, /*finish=*/false, nullptr);
    if (!info.error.empty() || info.overlaps > 0 || !analyzeLoad(info, stages, *this).unreached.empty()) {
        // Fallback cleanly to Mode 2 (fast, readable) if pitch-2 single-tier hit an overlap/unreached belt.
        GlobalSettings fb = settings;
        fb.layoutMode = 2;
        info = layoutBest(stages, machineSelections, fb, nullptr, true);
        info.layoutFallback = true;
        info.layoutBadge = "Human (fallback: Mode 2)";
        return info;
    }

    // 4. Add readable OUT: display-panel labels at final product exits (if free).
    {
        std::unordered_set<std::string> prodSet(info.products.begin(), info.products.end());
        std::set<std::pair<int, int>> occupied, labeled;
        for (size_t i = 0; i < info.footprints.size(); ++i) {
            const auto& fp = info.footprints[i];
            for (int dx = 0; dx < fp[2]; ++dx)
                for (int dy = 0; dy < fp[3]; ++dy) occupied.insert({fp[0] + dx, fp[1] + dy});
            if (i < info.entities.size() && info.entities[i].name == "display-panel")
                labeled.insert({fp[0], fp[1]});
        }
        std::set<std::pair<int, int>> handled;
        for (const auto& c : info.connections) {
            if (c.external || !prodSet.count(c.itemId) || c.to.empty()) continue;
            int tx = c.to.back().first, ty = c.to.back().second;
            if (!handled.insert({tx, ty}).second) continue;
            bool already = false;
            for (int d : {Direction::East, Direction::South, Direction::North, Direction::West})
                if (labeled.count({tx + fbpg::dxOf(d), ty + fbpg::dyOf(d)})) already = true;
            if (already) continue;
            double prodRate = 0.0;
            for (const auto& st : stages)
                if (st.itemId == c.itemId) prodRate += st.targetRate;
            for (int d : {Direction::East, Direction::South, Direction::North, Direction::West}) {
                int lx = tx + fbpg::dxOf(d), ly = ty + fbpg::dyOf(d);
                if (occupied.count({lx, ly})) continue;
                BlueprintEntity lbl;
                lbl.entity_number = static_cast<int>(info.entities.size()) + 1;
                lbl.name = "display-panel";
                lbl.x = lx + 0.5;
                lbl.y = ly + 0.5;
                lbl.direction = Direction::North;
                char buf[96];
                std::snprintf(buf, sizeof(buf), "OUT: %s %.1f/s", getItemName(c.itemId).c_str(), prodRate);
                lbl.text = buf;
                lbl.iconName = stripPrefix(c.itemId);
                lbl.iconType = isSolidItemId(c.itemId) ? "item" : "fluid";
                info.entities.push_back(std::move(lbl));
                info.footprints.push_back({lx, ly, 1, 1});
                occupied.insert({lx, ly});
                labeled.insert({lx, ly});
                break;
            }
        }
    }

    // 5. Finalize (poles, blueprint string) and stamp badge clearly with belt tier and tile pitch.
    finishLayout(info, hs);
    info.layoutFallback = false;
    info.layoutBadge = "Human · " + chosenBelt + " · pitch 2";
    return info;
}

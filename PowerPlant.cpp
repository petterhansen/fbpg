#include "DataProcessor.h"
#include "GridRouter.h"
#include <algorithm>
#include <cmath>
#include <sstream>

namespace {

std::pair<double, double> plantSize(const LayoutInfo& info) {
    int x0 = 1 << 30, y0 = 1 << 30, x1 = -(1 << 30), y1 = -(1 << 30);
    for (const auto& f : info.footprints) {
        x0 = std::min(x0, f[0]); y0 = std::min(y0, f[1]);
        x1 = std::max(x1, f[0] + f[2]); y1 = std::max(y1, f[1] + f[3]);
    }
    return {x1 - x0, y1 - y0};
}

std::string number(double v) {
    std::ostringstream s;
    s.precision(v < 10 ? 2 : 0);
    s << std::fixed << v;
    return s.str();
}

} // namespace

LayoutInfo DataProcessor::generatePowerPlant(PowerPlantType type, double targetMW, const GlobalSettings& settings) const {
    if (type == PowerPlantType::Best) {
        LayoutInfo best;
        double bestArea = 0;
        for (PowerPlantType t : {PowerPlantType::SteamBoilers, PowerPlantType::Nuclear2xN, PowerPlantType::SolarAccum, PowerPlantType::GasPower,
                                 PowerPlantType::BiomethanolLoop}) {
            if (t == PowerPlantType::SolarAccum && targetMW > 100) continue; // thousands of panels, never the smallest
            LayoutInfo one = generatePowerPlant(t, targetMW, settings);
            const auto [w, h] = plantSize(one);
            if (one.error.empty() && one.estimatedPowerMW > targetMW * 0.999 && (bestArea == 0 || w * h < bestArea)) {
                bestArea = w * h;
                best = std::move(one);
            }
        }
        if (bestArea == 0) best.error = "No power plant reaches this output.";
        return best;
    }
    LayoutInfo info;
    std::string fuel;
    targetMW = std::max(0.5, targetMW);

    auto addEnt = [&](const std::string& name, double cx, double cy, int dir, int tx, int ty, int tw, int th) {
        BlueprintEntity e;
        e.entity_number = static_cast<int>(info.entities.size()) + 1;
        e.name = name;
        e.x = cx;
        e.y = cy;
        e.direction = dir;
        info.entities.push_back(std::move(e));
        info.footprints.push_back({tx, ty, tw, th});
    };

    // A field of the item, or of its machine; the fallback is vanilla's value.
    auto lookup = [&](const std::string& itemId, const char* field, double fallback) {
        if (m_data.contains("items") && m_data["items"].is_array())
            for (const auto& it : m_data["items"]) {
                if (it.value("id", "") != itemId) continue;
                if (it.contains(field) && it[field].is_number()) return it[field].get<double>();
                if (it.contains("machine") && it["machine"].contains(field) && it["machine"][field].is_number())
                    return it["machine"][field].get<double>();
            }
        return fallback;
    };
    auto lookupUsageMW = [&](const std::string& itemId, double fallbackMW) { return lookup(itemId, "usage", fallbackMW * 1000.0) / 1000.0; };
    auto lookupOutputMW = [&](const std::string& itemId, double fallbackMW) { return lookup(itemId, "powerKW", fallbackMW * 1000.0) / 1000.0; };

    // Offshore pump and two pipes that feed the tile right of (x, y); with
    // `mirrored` the tile left of it, from the East. The pump faces the water,
    // its outlet is at its back.
    auto addPump = [&](int x, int y, bool mirrored = false) {
        const int s = mirrored ? 1 : -1;
        addEnt("pipe", x + 0.5, y + 0.5, Direction::North, x, y, 1, 1);
        addEnt("pipe", x + s + 0.5, y + 0.5, Direction::North, x + s, y, 1, 1);
        addEnt("offshore-pump", x + 2 * s + 0.5, y + 0.5, mirrored ? Direction::East : Direction::West, mirrored ? x + 2 : x - 3, y, 2, 1);
    };

    if (type == PowerPlantType::SteamBoilers) {
        // Boiler (3x2) and two steam engines (3x5) in line, on both sides of a shared belt.
        const double boilerMW = lookupUsageMW("item-boiler", 1.8);
        const int totalBoilers = std::max(1, static_cast<int>(std::ceil(targetMW / boilerMW - 1e-9)));
        const std::string belt = settings.defaultBelt.empty() ? "transport-belt" : settings.defaultBelt;
        const std::string ins = settings.defaultInserter.empty() ? "inserter" : settings.defaultInserter;
        // One pump feeds a row, one belt of coal (4 MJ) two of them.
        const double pumpRate = lookup("item-offshore-pump", "speed", 1200.0), water = lookup("item-boiler", "speed", 60.0);
        const double beltRate = itemNumber("item-" + belt, "belt", "speed", 15.0);
        const int maxPerRow = std::max(1, static_cast<int>(std::min(pumpRate / water, beltRate * 4.0 / boilerMW / 2.0)));
        // Rows of 13 tiles, belts between pairs, poles behind every row: the smallest rectangle wins.
        auto heightOf = [](int rows) { return rows * 13 + (rows + 1) / 2 + rows / 2 + 1; };
        int rows = 0;
        double bestArea = 0;
        for (int n = (totalBoilers + maxPerRow - 1) / maxPerRow; n <= totalBoilers && n * 14 <= 300; ++n) {
            const double w = 3.0 * ((totalBoilers + n - 1) / n) + 4, h = heightOf(n);
            const double area = w * h * (1.0 + 0.02 * std::max(w / h, h / w)); // near-square on a tie
            if (!rows || area < bestArea) { rows = n; bestArea = area; }
        }
        if (!rows) rows = (totalBoilers + maxPerRow - 1) / maxPerRow;

        int left = totalBoilers;
        for (int r = 0; r < rows; ++r) {
            const int count = (left + rows - r - 1) / (rows - r);
            left -= count;
            const bool up = r % 2 == 0;
            const int beltY = r / 2 * 28 + 13; // the pair's belt
            auto rowOf = [&](int from, int h) { return up ? beltY - from - h + 1 : beltY + from; }; // tiles away from it
            const int dir = up ? Direction::North : Direction::South;
            addPump(-1, rowOf(2, 1)); // into the West water port of the row's first boiler
            if (up) { // the first row of a pair is never the shorter one
                addEnt("display-panel", -2.5, beltY + 0.5, Direction::North, -3, beltY, 1, 1);
                info.entities.back().text = "Coal / Fuel";
                info.entities.back().iconName = "coal";
                info.entities.back().iconType = "item";
                for (int bx = -2; bx < count * 3; ++bx)
                    addEnt(belt, bx + 0.5, beltY + 0.5, Direction::East, bx, beltY, 1, 1);
            }
            for (int i = 0; i < count; ++i) {
                const int x = i * 3;
                addEnt(ins, x + 1.5, rowOf(1, 1) + 0.5, up ? Direction::South : Direction::North, x + 1, rowOf(1, 1), 1, 1);
                addEnt("boiler", x + 1.5, rowOf(2, 2) + 1.0, dir, x, rowOf(2, 2), 3, 2);
                addEnt("steam-engine", x + 1.5, rowOf(4, 5) + 2.5, dir, x, rowOf(4, 5), 3, 5);
                addEnt("steam-engine", x + 1.5, rowOf(9, 5) + 2.5, dir, x, rowOf(9, 5), 3, 5);
            }
        }
        info.estimatedPowerMW = totalBoilers * boilerMW;
        info.layoutBadge = "Steam " + std::to_string(totalBoilers) + "B/" + std::to_string(totalBoilers * 2) + "E";
        fuel = "Burns " + number(info.estimatedPowerMW / 4.0) + " coal per second at full load";
    } else if (type == PowerPlantType::Nuclear2xN) {
        if (!bestNuclear(info, targetMW, settings)) return info;
        const double cellMJ = itemNumber("item-uranium-fuel-cell", "fuel", "value", 8000.0);
        const auto reactors = std::count_if(info.entities.begin(), info.entities.end(), [](const auto& e) { return e.name == "nuclear-reactor"; });
        fuel = "Burns " + number(reactors * lookupUsageMW("item-nuclear-reactor", 40.0) / cellMJ * 3600.0) + " fuel cells per hour at full load";
    } else if (type == PowerPlantType::SolarAccum) {
        // 18x17 substation-centered block: 24 solar panels (3x3) + 20 accumulators (2x2) + 1 substation.
        // A panel makes 70% of its peak on average over a day: 24 * 42 kW = 1.008 MW per block with vanilla's 60 kW.
        const double blockMW = 24.0 * 0.7 * lookupOutputMW("item-solar-panel", 0.06);
        const int blocksNeeded = std::max(1, static_cast<int>(std::ceil(targetMW / blockMW)));
        const int cols = std::max(1, static_cast<int>(std::ceil(std::sqrt(static_cast<double>(blocksNeeded)))));
        for (int bi = 0; bi < blocksNeeded; ++bi) {
            int ox = (bi % cols) * 18;
            int oy = (bi / cols) * 17;
            // Rows 0..2 and 3..5: 6 solar panels each
            for (int ry : {0, 3})
                for (int sx = 0; sx < 18; sx += 3)
                    addEnt("solar-panel", ox + sx + 1.5, oy + ry + 1.5, Direction::North, ox + sx, oy + ry, 3, 3);
            // Rows 6..11: 4 solar on each flank, 8 accumulators + 1 substation in center 6x6
            for (int ry : {6, 9})
                for (int sx : {0, 3, 12, 15})
                    addEnt("solar-panel", ox + sx + 1.5, oy + ry + 1.5, Direction::North, ox + sx, oy + ry, 3, 3);
            for (int ay : {6, 8, 10}) {
                for (int ax : {6, 8, 10}) {
                    if (ax == 8 && ay == 8) {
                        addEnt("substation", ox + 9.0, oy + 9.0, Direction::North, ox + 8, oy + 8, 2, 2);
                    } else {
                        addEnt("accumulator", ox + ax + 1.0, oy + ay + 1.0, Direction::North, ox + ax, oy + ay, 2, 2);
                    }
                }
            }
            // Row 12..13: 9 accumulators
            for (int ax = 0; ax < 18; ax += 2)
                addEnt("accumulator", ox + ax + 1.0, oy + 13.0, Direction::North, ox + ax, oy + 12, 2, 2);
            // Row 14..16: 4 solar + 3 accumulators
            for (int sx : {0, 3, 12, 15})
                addEnt("solar-panel", ox + sx + 1.5, oy + 15.5, Direction::North, ox + sx, oy + 14, 3, 3);
            for (int ax : {6, 8, 10})
                addEnt("accumulator", ox + ax + 1.0, oy + 15.0, Direction::North, ox + ax, oy + 14, 2, 2);
        }
        info.estimatedPowerMW = blocksNeeded * blockMW;
        info.layoutBadge = "Solar " + std::to_string(blocksNeeded * 24) + "S/" + std::to_string(blocksNeeded * 20) + "A";
    } else if (type == PowerPlantType::GasPower) {
        // Gas Power Station (5x5, e.g. Krastorio2 kr-gas-power-station)
        const double gasMW = lookupOutputMW("item-kr-gas-power-station", 4.5);
        if (!hasItem("item-kr-gas-power-station")) { info.error = "Gas power stations need Krastorio 2."; return info; }
        const int count = std::max(1, static_cast<int>(std::ceil(targetMW / gasMW - 1e-9)));
        // The stations pass the fuel on to each other; a row for poles within every pair.
        auto heightOf = [](int rows) { return rows * 5 + (rows + 1) / 2; };
        int rows = 1;
        double bestArea = 0;
        for (int n = 1; n <= count && n <= 50; ++n) {
            const double w = (count + n - 1) / n * 5 + 2, h = heightOf(n);
            const double area = w * h * (1.0 + 0.02 * std::max(w / h, h / w));
            if (n == 1 || area < bestArea) { rows = n; bestArea = area; }
        }
        const int cols = (count + rows - 1) / rows;
        addEnt("display-panel", -1.5, 2.5, Direction::North, -2, 2, 1, 1);
        info.entities.back().text = "Gas / Fuel";
        info.entities.back().iconName = "petroleum-gas";
        info.entities.back().iconType = "fluid";
        addEnt("pipe", -0.5, 2.5, Direction::North, -1, 2, 1, 1);
        for (int i = 0; i < count; ++i) {
            const int row = i / cols, x = i % cols * 5, y = row * 5 + (row + 1) / 2;
            if (row % 2) addEnt("pipe", x + 2.5, y - 0.5, Direction::North, x + 2, y - 1, 1, 1);
            addEnt("kr-gas-power-station", x + 2.5, y + 2.5, Direction::North, x, y, 5, 5);
        }
        info.estimatedPowerMW = count * gasMW;
        info.layoutBadge = "Gas Power (" + std::to_string(count) + " stations)";
    } else {
        if (!bestBiomethanol(info, targetMW, settings)) return info;
    }

    // A pump asks for water three tiles across, on the two tiles ahead of it.
    for (const auto& e : info.entities) {
        if (e.name != "offshore-pump") continue;
        const int s = e.direction == Direction::East ? 1 : -1;
        for (int ahead = 1; ahead <= 2; ++ahead)
            for (int side = -1; side <= 1; ++side)
                info.waterTiles.insert({static_cast<int>(std::floor(e.x)) + s * ahead, static_cast<int>(std::floor(e.y)) + side});
    }

    GlobalSettings fin = settings;
    fin.trainStations = false;
    fin.useBeacons = false;
    // Generators need a pole too; so do the pumps where they are electric (Krastorio 2).
    info.poweredEntities = {"steam-engine", "steam-turbine", "kr-gas-power-station", "kr-greenhouse", "kr-fuel-refinery",
                            "kr-atmospheric-condenser", "se-electric-boiler", "long-handed-inserter", "decider-combinator"};
    if (type != PowerPlantType::SolarAccum && hasItem("item-medium-electric-pole")) { // their gaps are made for it
        fin.defaultPole = "medium-electric-pole";
        info.poleMargin = 1; // behind the outer generators
    }
    if (lookup("item-offshore-pump", "usage", 0.0) > 0.0) info.poweredEntities.push_back("offshore-pump");
    finishLayout(info, fin);
    const auto [w, h] = plantSize(info);
    info.warnings.insert(info.warnings.begin(), number(info.estimatedPowerMW) + " MW on " + std::to_string(static_cast<int>(w)) + "x" + std::to_string(static_cast<int>(h)) + " tiles, " +
                                                    number(info.estimatedPowerMW * 1000.0 / (w * h)) + " kW per tile" + (fuel.empty() ? "" : ". " + fuel));
    return info;
}

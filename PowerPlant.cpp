#include "DataProcessor.h"
#include "GridRouter.h"
#include <algorithm>
#include <cmath>
#include <sstream>

LayoutInfo DataProcessor::generatePowerPlant(PowerPlantType type, double targetMW, const GlobalSettings& settings) const {
    LayoutInfo info;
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
        // Boiler (3x2) -> 2x Steam Engine (3x5) inline facing South.
        const double boilerMW = lookupUsageMW("item-boiler", 1.8);
        const int totalBoilers = std::max(1, static_cast<int>(std::ceil(targetMW / boilerMW)));
        const int perRow = 10; // 1 offshore pump per 10 boilers
        const int rows = (totalBoilers + perRow - 1) / perRow;
        const std::string belt = settings.defaultBelt.empty() ? "transport-belt" : settings.defaultBelt;
        const std::string ins = settings.defaultInserter.empty() ? "inserter" : settings.defaultInserter;

        for (int r = 0; r < rows; ++r) {
            int count = std::min(perRow, totalBoilers - r * perRow);
            int y0 = r * 15;
            addPump(-1, y0); // into the West water port of the row's first boiler
            // Coal belt along y0 - 2
            addEnt("display-panel", -2.5, y0 - 1.5, Direction::North, -3, y0 - 2, 1, 1);
            info.entities.back().text = "Coal / Fuel";
            info.entities.back().iconName = "coal";
            info.entities.back().iconType = "item";
            for (int bx = -2; bx < count * 3; ++bx) {
                addEnt(belt, bx + 0.5, y0 - 1.5, Direction::East, bx, y0 - 2, 1, 1);
            }
            for (int i = 0; i < count; ++i) {
                int x = i * 3;
                addEnt(ins, x + 1.5, y0 - 0.5, Direction::North, x + 1, y0 - 1, 1, 1); // picks up North at y0-2, drops South into boiler
                addEnt("boiler", x + 1.5, y0 + 1.0, Direction::South, x, y0, 3, 2);
                addEnt("steam-engine", x + 1.5, y0 + 4.5, Direction::South, x, y0 + 2, 3, 5);
                addEnt("steam-engine", x + 1.5, y0 + 9.5, Direction::South, x, y0 + 7, 3, 5);
            }
        }
        info.estimatedPowerMW = totalBoilers * boilerMW;
        info.layoutBadge = "Steam " + std::to_string(totalBoilers) + "B/" + std::to_string(totalBoilers * 2) + "E";
    } else if (type == PowerPlantType::Nuclear2xN) {
        // 2xN reactors, exchangers North and South of them along a heat pipe,
        // each with its own column of turbines.
        const double reactorMW = lookupUsageMW("item-nuclear-reactor", 40.0);
        const double exchMW = lookupUsageMW("item-heat-exchanger", 10.0);
        const double turbMW = lookupOutputMW("item-steam-turbine", 5.82);
        const double bonus = lookup("item-nuclear-reactor", "neighbourBonus", 1.0);
        const double pumpRate = lookup("item-offshore-pump", "speed", 1200.0);
        const double exchWater = lookup("item-heat-exchanger", "speed", 10.31);
        // Every pair of neighbours (N across, N-1 along each row) gives both its bonus.
        auto plantMW = [&](int n) { return reactorMW * (2 * n + bonus * 2 * (3 * n - 2)); };
        auto exchangers = [&](int n) { return std::max(2, static_cast<int>(std::ceil(plantMW(n) / exchMW - 1e-6))); };
        // Each side has room for two pumps, one at each end of its exchangers.
        auto watered = [&](int n) { return (exchangers(n) + 1) / 2 * exchWater <= 2.0 * pumpRate; };
        int N = 1;
        while (plantMW(N) < targetMW - 1e-6 && N < 12 && watered(N + 1)) ++N;
        const double totalMW = plantMW(N);
        const int numExch = exchangers(N);
        const int turbPer = std::max(1, static_cast<int>(std::ceil(exchMW / turbMW - 0.02)));

        for (int i = 0; i < N; ++i) {
            int rx = i * 5;
            addEnt("nuclear-reactor", rx + 2.5, 2.5, Direction::North, rx, 0, 5, 5);
            addEnt("nuclear-reactor", rx + 2.5, 7.5, Direction::North, rx, 5, 5, 5);
        }
        for (int side = 0; side < 2; ++side) {
            const bool north = side == 0;
            const int count = north ? (numExch + 1) / 2 : numExch / 2;
            // The bank is centred on the reactors: heat has the shortest way.
            const int x0 = static_cast<int>(std::floor((N * 5 - count * 3) / 2.0)), x1 = x0 + count * 3;
            for (int x = std::min(0, x0); x < std::max(N * 5, x1); ++x)
                addEnt("heat-pipe", x + 0.5, north ? -0.5 : 10.5, Direction::North, x, north ? -1 : 10, 1, 1);
            const int dir = north ? Direction::North : Direction::South;
            for (int i = 0; i < count; ++i) {
                const int x = x0 + i * 3;
                // y counts away from the reactors, from the heat pipe on.
                auto place = [&](const std::string& name, int y, int w, int h, int dx) {
                    const int ty = north ? -1 - y - h : 11 + y;
                    addEnt(name, x + dx + w / 2.0, ty + h / 2.0, dir, x + dx, ty, w, h);
                };
                place("heat-exchanger", 0, 3, 2, 0);
                int y = 2;
                for (int t = 0; t < turbPer; ++t) {
                    if (t % 2 == 1) { // two rows for poles; every turbine is beside such a gap or the end
                        place("pipe", y, 1, 1, 1);
                        place("pipe", y + 1, 1, 1, 1);
                        y += 2;
                    }
                    place("steam-turbine", y, 3, 5, 0);
                    y += 5;
                }
            }
            // The exchangers pass the water on to each other.
            const int py = north ? -2 : 11;
            addPump(x0 - 1, py);
            if (count * exchWater > pumpRate) addPump(x1, py, true);
        }
        if (totalMW < targetMW - 1e-6)
            info.warnings.push_back("The largest plant here makes " + std::to_string(static_cast<int>(std::round(totalMW))) + " MW; build several");
        info.estimatedPowerMW = totalMW;
        info.layoutBadge = "Nuclear 2×" + std::to_string(N) + " (" + std::to_string(static_cast<int>(std::round(totalMW))) + " MW)";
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
        const int count = std::max(1, static_cast<int>(std::ceil(targetMW / gasMW)));
        const int cols = (count + 1) / 2;
        addEnt("display-panel", -1.5, 5.5, Direction::North, -2, 5, 1, 1);
        info.entities.back().text = "Gas / Fuel";
        info.entities.back().iconName = "petroleum-gas";
        info.entities.back().iconType = "fluid";
        for (int i = 0; i < cols; ++i) {
            int x = i * 5;
            for (int px = 0; px < 5; ++px)
                addEnt("pipe", x + px + 0.5, 5.5, Direction::North, x + px, 5, 1, 1);
            addEnt("kr-gas-power-station", x + 2.5, 2.5, Direction::South, x, 0, 5, 5);
            if (i + cols < count)
                addEnt("kr-gas-power-station", x + 2.5, 8.5, Direction::North, x, 6, 5, 5);
        }
        info.estimatedPowerMW = count * gasMW;
        info.layoutBadge = "Gas Power (" + std::to_string(count) + " stations)";
    } else {
        // Self-sustaining Biomethanol Loop (Water + Air -> Wood + Oxygen + Steam -> Biomethanol -> Gas Power)
        const double refMW = lookupUsageMW("item-kr-fuel-refinery", 2.5);
        const double condMW = lookupUsageMW("item-kr-atmospheric-condenser", 2.5);
        const double ghMW = lookupUsageMW("item-kr-greenhouse", 0.35);
        const double stationMW = lookupOutputMW("item-kr-gas-power-station", 4.5);
        // Per refinery (20 biomethanol/s): ~15 MW gross from 3.33 stations, ~9.0 MW producer draw -> ~6.0 MW net
        const double grossPerRef = (20.0 / 6.0) * stationMW;
        const double drawPerRef = refMW + (10.0 / (30.0 * 1.5 / 7.0)) * condMW + ((5.0 / 6.0 + 0.4) / (20.0 / 120.0)) * ghMW;
        const double netPerRef = grossPerRef - drawPerRef;
        if (netPerRef <= 0.05) {
            info.error = "Biomethanol loop is not net-positive in this game data.";
            return info;
        }
        const int nRef = std::max(1, static_cast<int>(std::ceil(targetMW / netPerRef)));
        const int nCond = std::max(1, static_cast<int>(std::ceil(nRef * 10.0 / (30.0 * 1.5 / 7.0))));
        const int nBoil = std::max(1, static_cast<int>(std::ceil(nRef * 20.0 / 60.0)));
        const int nGh = std::max(1, static_cast<int>(std::ceil((nRef * (5.0 / 6.0) + nBoil * 1.2) / (20.0 / 120.0))));
        const int nStat = std::max(1, static_cast<int>(std::ceil(nRef * (20.0 / 6.0))));
        const std::string belt = settings.defaultBelt.empty() ? "fast-transport-belt" : settings.defaultBelt;
        const std::string ins = settings.defaultInserter.empty() ? "fast-inserter" : settings.defaultInserter;

        const int maxSpanX = std::max({nGh * 7, nRef * 4 + nCond * 6 + nBoil * 4 + 4, nStat * 5});
        // Row 0 (y = 0..6): Greenhouses (7x7) dropping wood onto belt at y = 8
        addPump(-1, 3);
        for (int i = 0; i < nGh; ++i) {
            int x = i * 7;
            addEnt("kr-greenhouse", x + 3.5, 3.5, Direction::North, x, 0, 7, 7);
            info.entities.back().recipe = "wood";
            addEnt(ins, x + 3.5, 7.5, Direction::North, x + 3, 7, 1, 1); // drops South onto y=8
        }
        for (int x = 0; x < maxSpanX; ++x)
            addEnt(belt, x + 0.5, 8.5, Direction::East, x, 8, 1, 1);

        // Row 1 (y = 10..15): Boilers (y=10..11), Fuel Refineries (y=10..12), Condensers (y=10..14)
        int cx = 0;
        addPump(-1, 10);
        for (int i = 0; i < nBoil; ++i) {
            addEnt(ins, cx + 1.5, 9.5, Direction::North, cx + 1, 9, 1, 1);
            addEnt("boiler", cx + 1.5, 11.0, Direction::South, cx, 10, 3, 2);
            cx += 3;
        }
        cx += 1;
        // Steam + Oxygen + Biomethanol pipe lanes at y=13, y=14, y=15
        for (int i = 0; i < nRef; ++i) {
            addEnt(ins, cx + 1.5, 9.5, Direction::North, cx + 1, 9, 1, 1);
            addEnt("kr-fuel-refinery", cx + 1.5, 11.5, Direction::South, cx, 10, 3, 3);
            info.entities.back().recipe = "kr-biomethanol";
            cx += 4;
        }
        for (int i = 0; i < nCond; ++i) {
            addEnt("kr-atmospheric-condenser", cx + 2.5, 12.5, Direction::South, cx, 10, 5, 5);
            info.entities.back().recipe = "kr-oxygen";
            cx += 6;
        }
        for (int x = 0; x < std::max(cx, nStat * 5); ++x)
            addEnt("pipe", x + 0.5, 16.5, Direction::North, x, 16, 1, 1);

        // Row 2 (y = 17..21): Gas Power Stations (5x5)
        for (int i = 0; i < nStat; ++i) {
            addEnt("kr-gas-power-station", i * 5 + 2.5, 19.5, Direction::North, i * 5, 17, 5, 5);
        }
        const double netMW = nStat * stationMW - (nRef * refMW + nCond * condMW + nGh * ghMW);
        info.estimatedPowerMW = std::max(0.0, netMW);
        info.layoutBadge = "Biomethanol +" + std::to_string(static_cast<int>(std::round(info.estimatedPowerMW))) + " MW net";
        info.warnings.push_back("Biomethanol loop: the pipes between greenhouses, boilers, condensers, refineries and power stations are not laid; connect them by hand");
    }

    GlobalSettings fin = settings;
    fin.trainStations = false;
    fin.useBeacons = false;
    // Generators need a pole too; so do the pumps where they are electric (Krastorio 2).
    info.poweredEntities = {"steam-engine", "steam-turbine", "kr-gas-power-station"};
    if (lookup("item-offshore-pump", "usage", 0.0) > 0.0) info.poweredEntities.push_back("offshore-pump");
    finishLayout(info, fin);
    return info;
}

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

    auto lookupUsageMW = [&](const std::string& itemId, double fallbackMW) {
        if (m_data.contains("items") && m_data["items"].is_array()) {
            for (const auto& it : m_data["items"]) {
                if (it.value("id", "") == itemId && it.contains("machine")) {
                    double kw = it["machine"].value("usage", 0.0);
                    if (kw > 0.0) return kw / 1000.0;
                }
            }
        }
        return fallbackMW;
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
            // Offshore pump + pipe feeding West water port of row's first boiler
            addEnt("offshore-pump", -2.5, y0 + 1.0, Direction::East, -3, y0, 1, 2);
            addEnt("pipe", -1.5, y0 + 0.5, Direction::North, -2, y0, 1, 1);
            addEnt("pipe", -0.5, y0 + 0.5, Direction::North, -1, y0, 1, 1);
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
        // 2xN Nuclear Reactor array with neighbor bonus: total effective multiplier = (8*N - 4).
        const double baseReactorMW = lookupUsageMW("item-nuclear-reactor", 40.0);
        const double exchMW = lookupUsageMW("item-heat-exchanger", 10.0);
        int N = 1;
        while ((8 * N - 4) * baseReactorMW < targetMW - 1e-6 && N < 12) ++N;
        const double totalMW = (8 * N - 4) * baseReactorMW;
        const int numExch = std::max(2, static_cast<int>(std::ceil(totalMW / exchMW)));
        const int numTurb = std::max(4, static_cast<int>(std::ceil(totalMW / 5.82)));

        // Place 2xN reactors (5x5 each) at x = 0..5*N, y = 0..10
        for (int i = 0; i < N; ++i) {
            int rx = i * 5;
            addEnt("nuclear-reactor", rx + 2.5, 2.5, Direction::North, rx, 0, 5, 5);
            addEnt("nuclear-reactor", rx + 2.5, 7.5, Direction::North, rx, 5, 5, 5);
        }
        // Place heat-exchangers + steam-turbines symmetrically North (y < 0) and South (y >= 10)
        const int halfExch = (numExch + 1) / 2;
        const int perBank = std::max(N * 2, (halfExch + 1) / 2);
        const int bankSpanW = std::max(N * 5, perBank * 3);
        // Horizontal heat-pipe bus North (y = -1) and South (y = 10)
        for (int x = 0; x < bankSpanW; ++x) {
            addEnt("heat-pipe", x + 0.5, -0.5, Direction::North, x, -1, 1, 1);
            addEnt("heat-pipe", x + 0.5, 10.5, Direction::North, x, 10, 1, 1);
        }
        int exPlaced = 0;
        int tbPlaced = 0;
        for (int side = 0; side < 2; ++side) {
            int count = (side == 0) ? halfExch : (numExch - halfExch);
            for (int i = 0; i < count; ++i) {
                int x = i * 3;
                if (side == 0) {
                    addEnt("heat-exchanger", x + 1.5, -2.0, Direction::North, x, -3, 3, 2);
                    addEnt("steam-turbine", x + 1.5, -5.5, Direction::North, x, -8, 3, 5);
                    if (tbPlaced + 1 < numTurb) {
                        addEnt("steam-turbine", x + 1.5, -10.5, Direction::North, x, -13, 3, 5);
                        ++tbPlaced;
                    }
                } else {
                    addEnt("heat-exchanger", x + 1.5, 12.0, Direction::South, x, 11, 3, 2);
                    addEnt("steam-turbine", x + 1.5, 15.5, Direction::South, x, 13, 3, 5);
                    if (tbPlaced + 1 < numTurb) {
                        addEnt("steam-turbine", x + 1.5, 20.5, Direction::South, x, 18, 3, 5);
                        ++tbPlaced;
                    }
                }
                ++exPlaced;
            }
            if (count > 0) {
                int py = (side == 0) ? -2 : 11;
                addEnt("offshore-pump", -2.5, py + 1.0, Direction::East, -3, py, 1, 2);
                addEnt("pipe", -1.5, py + 0.5, Direction::North, -2, py, 1, 1);
                addEnt("pipe", -0.5, py + 0.5, Direction::North, -1, py, 1, 1);
            }
        }
        info.estimatedPowerMW = totalMW;
        info.layoutBadge = "Nuclear 2×" + std::to_string(N) + " (" + std::to_string(static_cast<int>(std::round(totalMW))) + " MW)";
    } else if (type == PowerPlantType::SolarAccum) {
        // 18x17 substation-centered block: 24 solar panels (3x3) + 20 accumulators (2x2) + 1 substation.
        // 24 panels * 42 kW average = 1.008 MW continuous per block (ratio 20/24 = 0.833 vs ideal 0.84).
        const double blockMW = 24.0 * 0.042;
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
        const double gasMW = lookupUsageMW("item-kr-gas-power-station", 4.5);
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
        const double stationMW = lookupUsageMW("item-kr-gas-power-station", 4.5);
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
        addEnt("offshore-pump", -2.5, 3.0, Direction::East, -3, 2, 1, 2);
        addEnt("pipe", -1.5, 3.5, Direction::North, -2, 3, 1, 1);
        addEnt("pipe", -0.5, 3.5, Direction::North, -1, 3, 1, 1);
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
        addEnt("offshore-pump", -2.5, 11.0, Direction::East, -3, 10, 1, 2);
        addEnt("pipe", -1.5, 10.5, Direction::North, -2, 10, 1, 1);
        addEnt("pipe", -0.5, 10.5, Direction::North, -1, 10, 1, 1);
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
    }

    GlobalSettings fin = settings;
    fin.trainStations = false;
    fin.useBeacons = false;
    finishLayout(info, fin);
    return info;
}

#include "DataProcessor.h"
#include "GridRouter.h"
#include <algorithm>
#include <cmath>
#include <functional>
#include <nlohmann/json.hpp>

// The power plants worth searching for: every combination that reaches the target
// is measured by its area, and only the smallest is built.
//
// Numbers marked "measured" come from Factorio itself (tools/ingame_powerplant_probe.py).

using json = nlohmann::json;

namespace {

// Entities by tile box; the size is the one before rotation.
struct Canvas {
    LayoutInfo& info;

    int add(const std::string& name, int tx, int ty, int w, int h, int dir = Direction::North) {
        BlueprintEntity e;
        e.entity_number = static_cast<int>(info.entities.size()) + 1;
        e.name = name;
        e.x = tx + w / 2.0;
        e.y = ty + h / 2.0;
        e.direction = dir;
        info.entities.push_back(std::move(e));
        info.footprints.push_back({tx, ty, w, h});
        return static_cast<int>(info.entities.size()) - 1;
    }
    BlueprintEntity& at(int i) { return info.entities[i]; }
    void pipe(int x, int y) { add("pipe", x, y, 1, 1); }
    // A pipe-to-ground whose open end faces `open`.
    void ptg(int x, int y, int open) { add("pipe-to-ground", x, y, 1, 1, open); }
    // Straight run between two tiles that are pipes already, underground where it can be:
    // it must not touch what lies beside it.
    void buried(int x0, int y0, int x1, int y1, int maxDist) {
        const int dx = (x1 > x0) - (x1 < x0), dy = (y1 > y0) - (y1 < y0);
        const int back = dx > 0 ? Direction::West : dx < 0 ? Direction::East : dy > 0 ? Direction::North : Direction::South;
        const int ahead = dx > 0 ? Direction::East : dx < 0 ? Direction::West : dy > 0 ? Direction::South : Direction::North;
        int gap = std::max(std::abs(x1 - x0), std::abs(y1 - y0)) - 1; // tiles to fill
        int x = x0 + dx, y = y0 + dy;
        while (gap > 0) {
            if (gap == 1) { pipe(x, y); return; }
            int len = std::min(gap, maxDist + 1);
            if (gap - len == 1) --len; // never leave a single tile
            ptg(x, y, back);
            ptg(x + dx * (len - 1), y + dy * (len - 1), ahead);
            x += dx * len;
            y += dy * len;
            gap -= len;
        }
    }
    void label(int x, int y, const std::string& text, const std::string& icon, const std::string& type) {
        BlueprintEntity& e = at(add("display-panel", x, y, 1, 1));
        e.text = text;
        e.iconName = icon;
        e.iconType = type;
    }
};

std::string undergroundOf(const std::string& belt) {
    const size_t p = belt.find("transport-belt");
    return p == std::string::npos ? "underground-belt" : belt.substr(0, p) + "underground-belt";
}

int ceilDiv(double a, double b) { return static_cast<int>(std::ceil(a / b - 1e-9)); }

} // namespace

double DataProcessor::itemNumber(const std::string& itemId, const char* group, const char* field, double fallback) const {
    if (m_data.contains("items") && m_data["items"].is_array())
        for (const auto& it : m_data["items"]) {
            if (it.value("id", "") != itemId) continue;
            const json* from = &it;
            if (*group) {
                if (!it.contains(group) || !it[group].is_object()) return fallback;
                from = &it[group];
            }
            return from->contains(field) && (*from)[field].is_number() ? (*from)[field].get<double>() : fallback;
        }
    return fallback;
}

bool DataProcessor::hasItem(const std::string& itemId) const {
    if (m_data.contains("items") && m_data["items"].is_array())
        for (const auto& it : m_data["items"])
            if (it.value("id", "") == itemId) return true;
    return false;
}

// ---------------------------------------------------------------------------
// Biomethanol: water + air -> wood, oxygen, steam -> biomethanol -> power
// ---------------------------------------------------------------------------
//
// From North to South: rows of greenhouses around belt lanes, power stations,
// fuel refineries with their steam and oxygen lines, condensers. Water comes
// down the East side, wood down the West side. Electric boilers make the steam:
// burning wood for it takes almost as many greenhouses as the refineries do.

bool DataProcessor::bestBiomethanol(LayoutInfo& info, double targetMW, const GlobalSettings& settings) const {
    for (const char* need : {"item-kr-greenhouse", "item-kr-fuel-refinery", "item-kr-atmospheric-condenser", "item-kr-gas-power-station"})
        if (!hasItem(need)) { info.error = "The biomethanol plant needs Krastorio 2."; return false; }
    if (!hasItem("item-se-electric-boiler")) {
        info.error = "The biomethanol plant needs the electric boiler of Space Exploration.";
        return false;
    }
    const std::string belt = settings.defaultBelt.empty() ? "fast-transport-belt" : settings.defaultBelt;
    const std::string under = undergroundOf(belt);
    const std::string ins = settings.defaultInserter.empty() ? "fast-inserter" : settings.defaultInserter;
    const int pipeMax = 10;

    // Per craft of biomethanol (6 s at speed 1): 5 wood, 60 oxygen, 120 steam -> 120 at 0.75 MJ.
    constexpr double kCraftS = 6.0, kWood = 5.0, kOxygen = 60.0, kSteam = 120.0, kFuelMJ = 90.0;
    constexpr double kWoodPerS = 20.0 / 120.0, kOxygenPerS = 30.0 / 7.0, kSteamPerS = 100.0;
    struct Machine { double mw, drain, speed; };
    auto machine = [&](const char* id, double kw, double speed) {
        const double usage = itemNumber(id, "machine", "usage", kw);
        return Machine{usage / 1000.0, itemNumber(id, "machine", "drain", usage / 30.0) / 1000.0, itemNumber(id, "machine", "speed", speed)};
    };
    const Machine green = machine("item-kr-greenhouse", 350, 1), refinery = machine("item-kr-fuel-refinery", 2500, 1),
                  condenser = machine("item-kr-atmospheric-condenser", 2500, 1.5), boiler = machine("item-se-electric-boiler", 5000, 1);
    constexpr double kInserterMW = 0.0055; // measured, for a fast one at this pace
    const double stationMW = itemNumber("item-kr-gas-power-station", "", "powerKW", 4500) / 1000.0;
    const double pumpRate = itemNumber("item-offshore-pump", "machine", "speed", 1200);
    const double laneRate = itemNumber("item-" + belt, "belt", "speed", 30) / 2.0; // the lanes all join from one side

    // Module sets: what fills a machine, and what fills the one beacon that may reach it
    // (a second one stops the machine: Space Exploration's overload).
    const int level = std::clamp(settings.plantModuleLevel, 0, 3);
    auto moduleId = [&](const char* kind) {
        for (int l = level; l > 0; --l) {
            const std::string id = std::string(kind) + "-module" + (l > 1 ? "-" + std::to_string(l) : "");
            if (hasItem("item-" + id)) return id;
        }
        return std::string();
    };
    const std::string speedM = moduleId("speed"), effM = moduleId("efficiency"), prodM = moduleId("productivity");
    auto mod = [&](const std::string& id, const char* f) { return id.empty() ? 0.0 : itemNumber("item-" + id, "module", f, 0.0); };
    const double sSpeed = mod(speedM, "speed"), sUse = mod(speedM, "consumption"), eUse = mod(effM, "consumption"),
                 pProd = mod(prodM, "productivity"), pUse = mod(prodM, "consumption"), pSpeed = mod(prodM, "speed");
    const int beaconSlots = static_cast<int>(itemNumber("item-beacon", "beacon", "modules", 0));
    const double beaconEff = itemNumber("item-beacon", "beacon", "effectivity", 0.5);
    const double beaconMW = itemNumber("item-beacon", "beacon", "usage", 100) / 1000.0;
    const bool beacons = settings.plantBeacons && level > 0 && beaconSlots > 0 && itemNumber("item-beacon", "beacon", "range", 3) == 3;

    struct Fill { int speed = 0, prod = 0, eff = 0, bSpeed = -1; double rate = 1, use = 1, bonus = 0; };
    auto fills = [&](int slots, bool prod, bool eff, bool beaconed) {
        std::vector<Fill> out;
        for (int s = 0; s <= (speedM.empty() ? 0 : slots); ++s)
            for (int p = 0; p <= (prod && !prodM.empty() ? slots - s : 0); ++p)
                for (int b = -1; b <= (beaconed ? beaconSlots : -1); ++b) {
                    Fill f;
                    f.speed = s; f.prod = p; f.bSpeed = b;
                    f.eff = eff && !effM.empty() ? slots - s - p : 0;
                    const double bs = b < 0 ? 0 : b * beaconEff, be = b < 0 || !eff ? 0 : (beaconSlots - b) * beaconEff;
                    f.rate = 1 + s * sSpeed + p * pSpeed + bs * sSpeed;
                    f.use = std::max(0.2, 1 + s * sUse + p * pUse + f.eff * eUse + bs * sUse + be * eUse);
                    f.bonus = p * pProd;
                    out.push_back(f);
                }
        return out;
    };
    const auto greens = fills(3, false, true, beacons), refs = fills(3, true, true, beacons), conds = fills(2, false, false, false);

    struct Plan {
        Fill g, r, c;
        int m = 0, pairs = 0, nG = 0, nR = 0, nC = 0, nB = 0, nS = 0, stationRows = 0;
        double net = 0, use = 0, area = 1e18, water = 0, modules = 0;
        int width = 0, height = 0;
    };
    auto stationBlock = [](int rows) { return rows * 5 + (rows - 1) / 2; }; // a row for poles between every two
    Plan best;
    auto search = [&](double want) {
        for (const Fill& r : refs)
            for (const Fill& g : greens)
                for (const Fill& c : conds) {
                    for (int nR = 3; nR <= 120; nR += 3) {
                        const double crafts = nR * refinery.speed * r.rate / kCraftS;
                        const double wood = crafts * kWood;
                        if (wood > laneRate * 0.95) break;
                        Plan p;
                        p.g = g; p.r = r; p.c = c; p.nR = nR;
                        const double dG = wood / (kWoodPerS * green.speed * g.rate), dC = crafts * kOxygen / (kOxygenPerS * condenser.speed * c.rate),
                                     dB = crafts * kSteam / kSteamPerS;
                        p.nG = ceilDiv(dG, 1);
                        p.nC = ceilDiv(dC, 1);
                        p.nB = ceilDiv(dB, 1);
                        const double gross = crafts * kFuelMJ * (1 + r.bonus);
                        p.nS = ceilDiv(gross, stationMW);
                        const int beaconCount = (g.bSpeed >= 0 ? ceilDiv(p.nG, 4) : 0) + (r.bSpeed >= 0 ? nR / 3 : 0);
                        p.use = dG * green.mw * g.use + p.nG * green.drain + nR * (refinery.mw * r.use + refinery.drain) +
                                dC * condenser.mw * c.use + p.nC * condenser.drain + dB * boiler.mw + p.nB * boiler.drain + beaconCount * beaconMW + (p.nG + nR) * kInserterMW;
                        p.net = gross - p.use;
                        if (p.net < want) {
                            if (p.net <= 0) break;
                            continue;
                        }
                        p.water = wood * 40.0 + dB * 10.0;
                        if (p.water > 2 * pumpRate) break;
                        p.modules = p.nG * 3 + nR * 3 + beaconCount * beaconSlots + p.nC * (c.speed);
                        for (int m = 1; m <= 18; ++m) {
                            const int W = 14 * m;
                            if (nR / 3 * 11 + 3 * p.nB > W || p.nC > 2 * (W / 5)) continue;
                            p.m = m;
                            p.pairs = ceilDiv(p.nG, 4 * m);
                            p.stationRows = ceilDiv(p.nS, W / 5);
                            p.width = W + 4;
                            p.height = 17 * p.pairs + 1 + stationBlock(p.stationRows) + 16 + (p.nC > W / 5 ? 6 : 0);
                            if (p.height > 300) continue;
                            p.area = p.width * p.height + 0.05 * p.modules; // fewer modules decide a tie
                            if (p.area < best.area) best = p;
                        }
                        break; // more refineries only make it larger
                    }
                }
    };
    // One belt of wood and two pumps limit a plant: larger ones are several side by side.
    int copies = 0;
    Plan chosen;
    for (int k = 1, found = 0; k <= 64 && found < 3; ++k) {
        best = Plan{};
        search(targetMW / k);
        if (best.area > 1e17) continue;
        ++found;
        if (!copies || best.area * k < chosen.area * copies) { chosen = best; copies = k; }
    }
    best = chosen;
    if (!copies) {
        info.error = "No biomethanol plant for this output with these modules gives more power than it takes.";
        return false;
    }

    const Plan& p = best;
    const int W = 14 * p.m;
    Canvas c{info};
    auto fill = [&](int e, const Fill& f) {
        auto& items = c.at(e).items;
        if (f.speed) items.push_back({speedM, f.speed});
        if (f.prod) items.push_back({prodM, f.prod});
        if (f.eff) items.push_back({effM, f.eff});
    };
    auto beacon = [&](int x, int y, const Fill& f) {
        auto& items = c.at(c.add("beacon", x, y, 3, 3)).items;
        if (f.bSpeed > 0) items.push_back({speedM, f.bSpeed});
        if (beaconSlots - f.bSpeed > 0 && !effM.empty()) items.push_back({effM, beaconSlots - f.bSpeed});
    };
    auto beltTo = [&](int x, int y, int dir) { c.add(belt, x, y, 1, 1, dir); };
    auto beltUnder = [&](int x0, int x1, int y, int dir) {
        c.at(c.add(under, x0, y, 1, 1, dir)).undergroundType = "input";
        c.at(c.add(under, x1, y, 1, 1, dir)).undergroundType = "output";
    };
    for (int copy = 0; copy < copies; ++copy) {
        const int top = copy * (p.height + 3); // below each other, all with their water in the East
        const int refTop = top + 17 * p.pairs + 1 + stationBlock(p.stationRows); // the refineries' product line
        const int woodRow = refTop + 5;

        // ---- Greenhouses: filled from the East, where the water comes down ----
        std::vector<int> ports; // rows where the water line feeds a greenhouse
        int left = p.nG;
        for (int pair = 0; pair < p.pairs; ++pair) {
            const int y = top + 17 * pair;
            std::vector<char> beaconAt(p.m, 0);
            int first = W; // the lane starts at the first inserter from the East
            for (int col = 2 * p.m - 1; col >= 0 && left > 0; --col)
                for (int lower = 0; lower < 2 && left > 0; ++lower, --left) {
                    const int x = 7 * col, gy = y + (lower ? 10 : 0);
                    const int e = c.add("kr-greenhouse", x, gy, 7, 7);
                    c.at(e).recipe = "wood";
                    fill(e, p.g);
                    c.add(ins, x + 3, y + (lower ? 9 : 7), 1, 1, lower ? Direction::South : Direction::North);
                    if (col == 2 * p.m - 1) ports.push_back(gy + 3);
                    if (first == W) first = x + 3;
                    beaconAt[col / 2] = 1;
                }
            for (int x = first; x >= 0; --x) {
                const int cell = x % 14;
                if (p.g.bSpeed >= 0 && beaconAt[x / 14] && cell == 8) {
                    beltUnder(x, x - 4, y + 8, Direction::West);
                    beacon(x - 3, y + 7, p.g);
                    x -= 4;
                } else {
                    beltTo(x, y + 8, Direction::West);
                }
            }
            if (p.g.bSpeed >= 0 && beaconAt[first / 14] && first % 14 < 8) beacon(first / 14 * 14 + 5, y + 7, p.g);
        }
        for (int y = top + 8; y < woodRow; ++y) beltTo(-1, y, Direction::South);

        // ---- Water ----
        ports.push_back(woodRow); // the boilers' row
        auto pumpAt = [&](int y) { // it reaches two tiles East of the line; the shore is there
            const int e = c.add("offshore-pump", W + 1, y, 2, 1, Direction::East);
            c.at(e).x -= 0.5;
        };
        pumpAt(ports[0]);
        for (size_t i = 0; i < ports.size(); ++i) {
            c.pipe(W, ports[i]);
            if (i) c.buried(W, ports[i - 1], W, ports[i], pipeMax);
        }
        if (p.water > pumpRate) pumpAt(woodRow);

        // ---- Power stations: they pass the fuel on to each other ----
        {
            int stations = p.nS, y = refTop;
            for (int row = 0; row < p.stationRows; ++row) {
                if (row && row % 2 == 0) {
                    --y; // poles, and a pipe to every station
                    for (int i = 0; i < std::min(stations, W / 5); ++i) c.pipe(5 * i + 2, y);
                }
                y -= 5;
                for (int i = 0; i < W / 5 && stations > 0; ++i, --stations) c.add("kr-gas-power-station", 5 * i, y, 5, 5);
            }
        }

        // ---- Refineries, three to a beacon, with their backs to the wood ----
        const int groups = p.nR / 3;
        const bool rb = p.r.bSpeed >= 0;
        beltTo(-1, woodRow, Direction::East);
        const int steamRow = refTop + 7, oxyRow = refTop + 10;
        for (int g = 0; g < groups; ++g) {
            const int x = 11 * g;
            struct Slot { int x; bool mirror; };
            for (const Slot s : {Slot{x, false}, Slot{x + 5, true}, Slot{x + 8, false}}) {
                const int e = c.add("kr-fuel-refinery", s.x, refTop + 1, 3, 3, Direction::South);
                c.at(e).recipe = "kr-biomethanol";
                c.at(e).mirror = s.mirror;
                fill(e, p.r);
                c.add(ins, s.x + 1, refTop + 4, 1, 1, Direction::South);
                const int steamX = s.x + (s.mirror ? 2 : 0), oxyX = s.x + (s.mirror ? 0 : 2);
                c.ptg(steamX, refTop + 4, Direction::North);
                c.ptg(steamX, steamRow - 1, Direction::South);
                c.ptg(oxyX, refTop + 4, Direction::North);
                c.ptg(oxyX, oxyRow - 1, Direction::South);
            }
            if (rb) beacon(x + 3, woodRow, p.r);
            for (int k = 0; k < 11; ++k) {
                if (rb && k == 2) { beltUnder(x + 2, x + 6, woodRow, Direction::East); k = 6; }
                else if (k < 10 || g + 1 < groups) beltTo(x + k, woodRow, Direction::East);
            }
            for (int k = 0; k < 11; ++k) {
                if (rb && k == 1) {
                    c.ptg(x + 1, steamRow, Direction::West);
                    c.ptg(x + 6, steamRow, Direction::East);
                    k = 6;
                } else {
                    c.pipe(x + k, steamRow);
                }
            }
        }
        // Product line: from the first station or outlet to the last.
        for (int x = 2; x <= std::max(11 * groups - 1, 7); ++x) c.pipe(x, refTop);
        // Boilers at the East end, on the water line.
        for (int b = 0; b < p.nB; ++b)
            c.at(c.add("se-electric-boiler", W - 3 * (b + 1), woodRow, 3, 2, Direction::South)).recipe = "se-electric-boiling-steam-165";
        for (int x = 11 * groups; x <= W - 2; ++x) c.pipe(x, steamRow);

        // ---- Condensers ----
        const int perRow = W / 5, upper = std::min(p.nC, perRow), lower = p.nC - upper;
        for (int i = 0; i < p.nC; ++i) {
            const bool up = i < upper;
            const int e = c.add("kr-atmospheric-condenser", 5 * (up ? i : i - upper), up ? oxyRow + 1 : oxyRow + 7, 5, 5);
            c.at(e).recipe = "kr-oxygen";
            if (p.c.speed) c.at(e).items.push_back({speedM, p.c.speed});
        }
        for (int x = lower ? -1 : 1; x <= std::max(11 * groups - 1, 5 * upper - 4); ++x) c.pipe(x, oxyRow);
        if (lower) {
            c.pipe(-1, oxyRow + 6);
            c.buried(-1, oxyRow, -1, oxyRow + 6, pipeMax);
            c.pipe(0, oxyRow + 6);
            for (int i = 0; i < lower; ++i) { // room for poles between the pipes
                c.pipe(5 * i + 1, oxyRow + 6);
                if (i + 1 < lower) {
                    c.ptg(5 * i + 2, oxyRow + 6, Direction::West);
                    c.ptg(5 * i + 5, oxyRow + 6, Direction::East);
                }
            }
        }
    }

    auto describe = [&](const char* name, const Fill& f, bool effToo) {
        std::string s = name;
        s += ":";
        if (f.speed) s += " " + std::to_string(f.speed) + "x speed";
        if (f.prod) s += " " + std::to_string(f.prod) + "x productivity";
        if (f.eff) s += " " + std::to_string(f.eff) + "x efficiency";
        if (!f.speed && !f.prod && !f.eff) s += " no modules";
        if (f.bSpeed >= 0) {
            s += ", beacon with";
            if (f.bSpeed) s += " " + std::to_string(f.bSpeed) + "x speed";
            if (beaconSlots - f.bSpeed && effToo) s += " " + std::to_string(beaconSlots - f.bSpeed) + "x efficiency";
        }
        return s;
    };
    info.warnings.push_back("Modules. " + describe("Greenhouses", p.g, true) + "; " + describe("refineries", p.r, true) + "; " + describe("condensers", p.c, false));
    info.warnings.push_back("Water on the East side; needs about " + std::to_string(static_cast<int>(std::ceil(p.use * copies))) +
                            " MW from the grid for its first two minutes and runs itself afterwards");
    info.estimatedPowerMW = p.net * copies;
    info.layoutBadge = "Biomethanol +" + std::to_string(static_cast<int>(std::round(info.estimatedPowerMW))) + " MW net";
    return true;
}

// ---------------------------------------------------------------------------
// Nuclear: 2xN reactors in a column, arms of heat pipes to both sides
// ---------------------------------------------------------------------------
//
// Each arm has exchangers on both sides, each with its own column of turbines.
// The heat an arm loses on its way decides how wide it has to be. Fuel goes in
// only when the reactors run cool, all at the same moment: reactors, pipes and
// exchangers store most of the heat of one round, so part load needs little fuel.

bool DataProcessor::bestNuclear(LayoutInfo& info, double targetMW, const GlobalSettings& settings) const {
    const double reactorMW = itemNumber("item-nuclear-reactor", "machine", "usage", 40000) / 1000.0;
    const double bonus = itemNumber("item-nuclear-reactor", "", "neighbourBonus", 1.0);
    const double exchMW = itemNumber("item-heat-exchanger", "machine", "usage", 10000) / 1000.0;
    const double turbMW = itemNumber("item-steam-turbine", "", "powerKW", 5820) / 1000.0;
    const double pumpRate = itemNumber("item-offshore-pump", "machine", "speed", 1200);
    const double exchWater = itemNumber("item-heat-exchanger", "machine", "speed", 10.31);
    const double cellGJ = itemNumber("item-uranium-fuel-cell", "fuel", "value", 8000) / 1000.0;
    const double heatMin = itemNumber("item-heat-exchanger", "", "heatMin", 500);
    const double capReactor = itemNumber("item-nuclear-reactor", "", "heatMJ", 10), capPipe = itemNumber("item-heat-pipe", "", "heatMJ", 1),
                 capExch = itemNumber("item-heat-exchanger", "", "heatMJ", 1);
    // Measured: a heat pipe of 6 MJ per degree loses 13.3 degrees per tile and GW.
    const double drop = 13.3 * 6.0 / capPipe;
    constexpr double kMaxHeat = 1000.0;

    const std::string belt = settings.defaultBelt.empty() ? "fast-transport-belt" : settings.defaultBelt;
    const std::string under = undergroundOf(belt);
    const std::string ins = settings.defaultInserter.empty() ? "fast-inserter" : settings.defaultInserter;
    const int turbPer = std::max(1, ceilDiv(exchMW / turbMW - 0.02, 1));

    // Turbines need a pole each: rows of one tile for medium poles, after the first turbine
    // and then after every second. An odd one out is powered from beyond the end.
    std::vector<char> gapAfter(turbPer, 0);
    for (int t = 0; t + 1 < turbPer; t += 2) gapAfter[t] = 1;
    const bool openEnd = turbPer % 2 == 1;
    const int depth = 2 + turbPer * 5 + static_cast<int>(std::count(gapAfter.begin(), gapAfter.end(), 1));

    auto plantMW = [&](int n) { return reactorMW * (2 * n + bonus * 2 * (3 * n - 2)); };
    int N = 1;
    while (plantMW(N) < targetMW - 1e-6 && N < 40) ++N;

    struct Plan {
        int N = 0, arms = 0, w = 0, exch = 0, on = 0, first = 0, step = 0, bank = 0;
        bool flat = false; // reactors side by side, one line of exchangers along each side
        double area = 1e18;
    };
    Plan best;
    // `lossGW`/`tiles`: the heat into one arm half and its length.
    auto controls = [&](Plan& p, double fall, double pipes) {
        const double store = (2 * p.N * capReactor + pipes * capPipe + p.exch * capExch) / 1000.0; // GJ per degree
        const double rise = 2 * p.N * cellGJ * (plantMW(p.N) / (2 * p.N * reactorMW)) / store;     // one cell in each reactor
        const int on = static_cast<int>(std::floor((kMaxHeat - rise - 5) / 10.0)) * 10;
        p.on = std::min(on, 950);
        return p.on >= heatMin + fall + 15;
    };
    auto trySize = [&](int n) {
        const double mw = plantMW(n), gw = mw / 1000.0;
        const int exch = ceilDiv(mw, exchMW);
        for (int w = 1; w <= 6; ++w) {
            if (n <= 2) {
                Plan p;
                p.flat = true; p.N = n; p.w = w; p.exch = exch; p.bank = ceilDiv(exch, 2);
                const double half = std::max(0.0, (p.bank * 3 - 5.0 * n) / 2.0);
                const double flow = gw / 2 * half / std::max(1.0, p.bank * 3.0);
                if (controls(p, drop * flow * half / 2 / w, 2.0 * w * std::max(5 * n, p.bank * 3))) {
                    p.area = (p.bank * 3 + 6.0) * (10 + 2 * (w + depth + openEnd));
                    if (p.area < best.area) best = p;
                }
            }
            for (int arms = 1; arms <= 6; ++arms) {
                Plan p;
                p.N = n; p.arms = arms; p.w = w; p.exch = exch;
                p.bank = ceilDiv(exch, 4 * arms);
                const double len = p.bank * 3.0;
                if (2 * (len + 14) + 10 > 316) continue; // one water or heat network spans 320 tiles at most
                const int spacing = 2 * depth + openEnd + w;
                p.step = arms > 1 ? ceilDiv(spacing, 5) * 5 : 0;
                p.first = static_cast<int>(std::floor((5.0 * n - p.step * (arms - 1)) / 10.0 + 0.5)) * 5;
                const int height = p.step * (arms - 1) + w + 2 * (depth + openEnd);
                const int above = p.first - w / 2 - depth - openEnd;
                const int below = std::max(above + height, 5 * n);
                const double outside = std::max({0.0, -(p.first + 3.0), p.first + p.step * (arms - 1) - 3.0 - 5.0 * n});
                const double armGW = gw / arms / 2;
                const double fall = drop * armGW * (len / 2 + 4) / w + drop * armGW * 2 * outside / 10 + drop * armGW / 4 * 3;
                if (!controls(p, fall, arms * 2 * w * (len + 4) + outside * 20)) continue;
                p.area = (2 * (len + 9 + 3)) * (below - std::min(above, 0));
                if (p.area < best.area) best = p;
            }
        }
    };
    trySize(N);
    while (best.area > 1e17 && N > 1) trySize(--N);
    if (best.area > 1e17) { info.error = "No reactor layout keeps its heat exchangers hot enough."; return false; }

    const Plan& p = best;
    const double totalMW = plantMW(p.N);
    Canvas c{info};
    int left = p.exch;
    // A line of exchangers beside a heat pipe, North (dir -1) or South of row `y`, which is the
    // row the exchangers' back stands in; the water comes in
    // at the end of the heat pipe, `length` tiles along.
    auto bank = [&](int x0, int count, int y, int side, bool pumpEast, int length) {
        const int dir = side < 0 ? Direction::North : Direction::South;
        for (int i = 0; i < count; ++i) {
            const int x = x0 + 3 * i;
            int d = 0;
            auto place = [&](const char* name, int w, int h, int dx) {
                c.add(name, x + dx, side < 0 ? y - d - h + 1 : y + d, w, h, dir);
                d += h;
            };
            place("heat-exchanger", 3, 2, 0);
            for (int t = 0; t < turbPer; ++t) {
                place("steam-turbine", 3, 5, 0);
                if (gapAfter[t]) place("pipe", 1, 1, 1);
            }
        }
        if (!count) return;
        const int px = pumpEast ? x0 + length : x0 + 3 * count - 1 - length;
        for (int x = pumpEast ? x0 + 3 * count : px; x <= (pumpEast ? px : x0 - 1); ++x) c.pipe(x, y);
        // Pumps are wider than a tile: a pipe between every two.
        const int pumps = ceilDiv(count * exchWater, pumpRate);
        for (int k = 1; k <= 2 * (pumps - 1); ++k) c.pipe(px, y + side * k);
        for (int k = 0; k < pumps; ++k) {
            const int py = y + side * 2 * k;
            const int e = c.add("offshore-pump", pumpEast ? px + 1 : px - 2, py, 2, 1, pumpEast ? Direction::East : Direction::West);
            c.at(e).x = pumpEast ? px + 1.5 : px - 0.5;
        }
    };

    // ---- Fuel: one long-handed inserter in, one inserter out, a decider for each reactor ----
    int master = -1;
    std::vector<int> deciders;
    std::vector<int> fuelInserters;
    auto wire = [&](int a, int ca, int b, int cb) {
        // The game drops a longer wire without a word, and the reactors behind it burn on.
        if (std::hypot(c.at(a).x - c.at(b).x, c.at(a).y - c.at(b).y) > 9.0)
            info.warnings.push_back("A circuit wire of the fuel control is too long; connect it by hand");
        info.circuitWires.push_back({a, ca, b, cb});
    };
    auto reactor = [&](int x, int y) {
        const int e = c.add("nuclear-reactor", x, y, 5, 5);
        c.at(e).control = R"({"read_fuel":true,"read_temperature":true,"temperature_signal":{"type":"virtual","name":"signal-T"}})";
        return e;
    };
    // Inserter column at x, belts beyond it on the side `out` (+1 East).
    auto feed = [&](int re, int x, int out, int inRow, int outRow, int dx, int dy) {
        const int toward = out > 0 ? Direction::East : Direction::West, away = out > 0 ? Direction::West : Direction::East;
        const int i = c.add("long-handed-inserter", x, inRow, 1, 1, toward);
        c.at(i).control = R"({"circuit_enabled":true,"circuit_condition":{"first_signal":{"type":"virtual","name":"signal-check"},"constant":0,"comparator":">"}})";
        c.at(i).stackSize = 1;
        c.add(ins, x, outRow, 1, 1, away);
        const int d = c.add("decider-combinator", dx, dy, 1, 2);
        c.at(d).control =
            R"({"decider_conditions":{"conditions":[{"first_signal":{"type":"virtual","name":"signal-T"},"first_signal_networks":{"red":false,"green":true},"constant":)" +
            std::to_string(p.on) +
            R"(,"comparator":"<"},{"first_signal":{"name":"uranium-fuel-cell"},"first_signal_networks":{"red":true,"green":false},"constant":0,"comparator":"=","compare_type":"and"}],)"
            R"("outputs":[{"signal":{"type":"virtual","name":"signal-check"},"copy_count_from_input":false}]}})";
        // Circuit connectors: 1 red and 2 green, a combinator's output 3 red and 4 green.
        wire(re, 1, d, 1);
        wire(d, 3, i, 1);
        if (master < 0) { master = re; wire(re, 2, d, 2); }
        else if (deciders.size() && c.at(deciders.back()).x == c.at(d).x) wire(deciders.back(), 2, d, 2);
        else wire(i, 2, d, 2); // the other side's first: linkSides brings the signal
        deciders.push_back(d);
        fuelInserters.push_back(i);
    };
    // Both sides follow one reactor's temperature. A wire cannot cross the reactors in one go:
    // it stops at a panel among them. `second`: the other side's first inserter.
    auto linkSides = [&](int x, int y, size_t second) {
        c.label(x, y, "Links the fuel control of both sides", "signal-T", "virtual");
        const int panel = static_cast<int>(info.entities.size()) - 1;
        wire(deciders[0], 2, fuelInserters[0], 2);
        wire(fuelInserters[0], 2, panel, 2);
        wire(panel, 2, fuelInserters[second], 2);
    };
    auto run = [&](int x0, int y0, int x1, int y1, int dir) {
        const int dx = (x1 > x0) - (x1 < x0), dy = (y1 > y0) - (y1 < y0);
        for (int x = x0, y = y0;; x += dx, y += dy) {
            c.add(belt, x, y, 1, 1, dir);
            if (x == x1 && y == y1) break;
        }
    };

    if (p.flat) {
        const int width = 5 * p.N;
        std::vector<int> re;
        for (int i = 0; i < p.N; ++i)
            for (int row = 0; row < 2; ++row) re.push_back(reactor(5 * i, 5 * row));
        int xl = 0, xr = width, panelX = 0;
        // Not where an exchanger takes its heat.
        auto linkX = [&](int x0) { return panelX = (5 - x0) % 3 == 1 ? 6 : 5; };
        for (int side = -1; side <= 1; side += 2) {
            const int count = side < 0 ? p.bank : left - p.bank;
            const int x0 = static_cast<int>(std::floor((width - 3 * count) / 2.0)), x1 = x0 + 3 * count;
            for (int k = 0; k < p.w; ++k)
                for (int x = std::min(0, x0); x < std::max(width, x1); ++x) {
                    if (p.N == 2 && side < 0 && k == 0 && x == linkX(x0)) continue; // the panel's place
                    c.add("heat-pipe", x, side < 0 ? -1 - k : 10 + k, 1, 1);
                }
            bank(x0, count, side < 0 ? -1 - p.w : 10 + p.w, side, true, 3 * count);
            xl = std::min(xl, x0);
            xr = std::max(xr, x1);
        }
        for (int s = 0; s < p.N; ++s) { // N = 1: East only
            const bool east = s == 0;
            const int out = east ? 1 : -1, x = east ? width : -1, end = east ? xr + 2 : xl - 1;
            const int a = east ? re[2 * (p.N - 1)] : re[0], b = east ? re[2 * (p.N - 1) + 1] : re[1];
            feed(a, x, out, 1, 2, x + 3 * out, 2);
            feed(b, x, out, 6, 7, x + 3 * out, 5);
            const int inward = east ? Direction::West : Direction::East, outward = east ? Direction::East : Direction::West;
            run(end, 1, x + 3 * out, 1, inward);
            run(x + 2 * out, 1, x + 2 * out, 6, Direction::South);
            run(x + out, 2, x + out, 7, Direction::South);
            run(x + out, 8, end, 8, outward);
            c.label(end + out, 1, "Uranium fuel cells", "uranium-fuel-cell", "item");
            c.label(end + out, 8, "Used fuel cells", "depleted-uranium-fuel-cell", "item");
        }
        if (p.N == 2) linkSides(panelX, -1, 2);
    } else {
        const int H = 5 * p.N;
        std::vector<std::array<int, 2>> armRows; // first row and one past the last
        for (int i = 0; i < p.arms; ++i) {
            const int at = p.first + i * p.step - (p.w + 1) / 2;
            armRows.push_back({at, at + p.w});
        }
        auto inArm = [&](int y, int margin) {
            for (const auto& a : armRows)
                if (y >= a[0] - margin && y < a[1] + margin) return true;
            return false;
        };
        const int top = std::min(0, armRows.front()[0] - depth - openEnd), bottom = std::max(H, armRows.back()[1] + depth + openEnd);
        std::vector<std::array<int, 2>> re;
        for (int i = 0; i < p.N; ++i) {
            const int west = reactor(-5, 5 * i), east = reactor(0, 5 * i);
            re.push_back({west, east});
        }
        // Heat: arms, and the way to them where they lie beyond the reactors.
        const int trunkTop = std::min(0, armRows.front()[0]), trunkBottom = std::max(H, armRows.back()[1]);
        for (int y = trunkTop; y < trunkBottom; ++y) {
            if (y >= 0 && y < H) continue;
            for (int x = -5; x < 5; ++x)
                if (x || y != -1) c.add("heat-pipe", x, y, 1, 1);
        }
        const int per = left / (4 * p.arms), extra = left % (4 * p.arms);
        int n = 0;
        for (int a = 0; a < p.arms; ++a)
            for (int east = 0; east < 2; ++east) {
                const int up = per + (n++ < extra ? 1 : 0), down = per + (n++ < extra ? 1 : 0), len = 3 * std::max(up, down);
                for (int y = armRows[a][0]; y < armRows[a][1]; ++y)
                    for (int k = 0; k < 4 + len; ++k) c.add("heat-pipe", east ? 5 + k : -6 - k, y, 1, 1);
                // The reactors' whole side beside the arm takes part.
                const int mid = p.first + a * p.step;
                for (int y = mid - 3; y < mid + 3; ++y)
                    if (y >= 0 && y < H && (y < armRows[a][0] || y >= armRows[a][1])) c.add("heat-pipe", east ? 5 : -6, y, 1, 1);
                bank(east ? 9 : -9 - 3 * up, up, armRows[a][0] - 1, -1, east, len);
                bank(east ? 9 : -9 - 3 * down, down, armRows[a][1], 1, east, len);
            }
        for (int east = 0; east < 2; ++east) {
            const int out = east ? 1 : -1, x = east ? 5 : -6;
            for (int i = 0; i < p.N; ++i) {
                // Two rows at the end away from the arm.
                bool armAbove = false;
                for (int a = 0; a < p.arms; ++a) armAbove |= p.first + a * p.step == 5 * i;
                const int row = 5 * i + (armAbove ? 3 : 0);
                int dy = row; // the decider beside the belts, clear of the arms
                if (inArm(dy, 0) || inArm(dy + 1, 0)) dy = armAbove ? row + 1 : row - 1;
                feed(re[i][east], x, out, row, row + 1, x + 3 * out, dy);
            }
            // Fuel runs in from the North, used cells out to the South.
            for (int lane = 1; lane <= 2; ++lane) {
                const int bx = x + lane * out, from = lane == 2 ? top : 0, to = lane == 2 ? H - 1 : bottom - 1;
                for (int y = from; y <= to; ++y) {
                    bool dive = false;
                    for (const auto& a : armRows)
                        if (y == a[0] - 1 && a[1] <= to) {
                            c.at(c.add(under, bx, y, 1, 1, Direction::South)).undergroundType = "input";
                            c.at(c.add(under, bx, a[1], 1, 1, Direction::South)).undergroundType = "output";
                            y = a[1];
                            dive = true;
                            break;
                        }
                    if (!dive && !inArm(y, 0)) c.add(belt, bx, y, 1, 1, Direction::South);
                }
            }
            c.label(x + 2 * out, top - 1, "Uranium fuel cells", "uranium-fuel-cell", "item");
            c.label(x + out, bottom, "Used fuel cells", "depleted-uranium-fuel-cell", "item");
        }
        linkSides(0, -1, p.N);
    }

    if (itemNumber("item-heat-pipe", "", "heatMJ", 0) == 0)
        info.warnings.push_back("The game data lacks heat values, vanilla's are assumed: sync with Factorio again");
    if (totalMW < targetMW - 1e-6)
        info.warnings.push_back("The largest plant here makes " + std::to_string(static_cast<int>(std::round(totalMW))) + " MW; build several");
    info.warnings.push_back("Water at the outer ends; pumps and inserters need power from the grid to start");
    info.warnings.push_back("Fuel goes in below " + std::to_string(p.on) + " degrees only, one cell per reactor at a time, so part load needs little fuel");
    info.estimatedPowerMW = totalMW;
    info.layoutBadge = "Nuclear 2×" + std::to_string(p.N) + " (" + std::to_string(static_cast<int>(std::round(totalMW))) + " MW)";
    return true;
}

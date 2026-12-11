// Mode 4: 2D Place-and-Route Synthesizer (GlobalSettings::layoutMode == 4).
//
// Replaces the 1D bus and rigid vertical column templates with:
//   1. 2D Simulated Annealing macro placement (minimizing Area + HPWL - DirectInsertion)
//   2. Direct machine-to-machine insertion (1-tile inserters, zero belts/chests)
//   3. Shared perimeter pin assignment (multiple machines tapping the same belt tile)
//   4. 2D Negotiated-Congestion A* (PathFinder) belt routing with multi-tier belt weaving
//
// Falls back cleanly to Mode 2 (Dense) for oversized (> kMaxSynthMachines) builds
// or when a layout cannot be routed cleanly within the time budget.
#include "DataProcessor.h"
#include "GridRouter.h"
#include "LoadAnalysis.h"
#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <map>
#include <queue>
#include <random>
#include <set>
#include <unordered_map>
#include <unordered_set>

using json = nlohmann::json;

namespace {
using fbpg::dxOf;
using fbpg::dyOf;
using fbpg::turnL;
using fbpg::turnR;
using fbpg::opposite;
using fbpg::dirIndex;
using fbpg::kDirs;
using fbpg::strHas;

constexpr int kMaxSynthMachines = 150;

bool isFluid(const std::string& id) { return id.rfind("fluid-", 0) == 0; }

struct SynthTier {
    std::string belt, underground;
    double speed = 15.0;
    int ugMax = 5;
};

struct FluidPin {
    int macroIdx = -1;
    std::string fluid;
    bool isInput = true;
    int portX = 0, portY = 0; // tile outside machine where pipe connects
    int intoDir = 0;          // direction from port tile into machine (for ptg)
};

struct FluidNet {
    int id = 0;
    std::string fluid;
    bool external = false;
    double totalRate = 0.0;
    std::vector<std::pair<int, int>> sources;
    std::vector<std::pair<int, int>> sinks;
    int extX = 0, extY = 0;
    bool hasExt = false;
    int expX = 0, expY = 0;
    bool hasExp = false;
};

struct Macro {
    int id = 0;
    const ProductionStage* stage = nullptr;
    const json* recipe = nullptr;
    MachineInfo machine;
    int w = 3, h = 3;
    int x = 0, y = 0;
    int dir = Direction::North;
    double outRate = 0.0;
    double remOut = 0.0;
    std::map<std::string, double> inRate;
    std::map<std::string, double> remIn;
    std::vector<std::pair<std::string, int>> modItems;
    bool hasFluids = false;
    // Per fluid box (in unrotated machine coordinates): (cx, cy, dir) connections and assigned fluid
    struct BoxConn { double cx, cy; int dir; };
    struct Box { std::vector<BoxConn> conns; std::string fluid; bool isInput = false; bool used = false; };
    std::vector<Box> fluidBoxes;
};

struct DirectEdge {
    int prod = -1;
    int cons = -1;
    std::string item;
    double rate = 0.0;
};

struct Pin {
    int macroIdx = -1;
    bool isOutput = false;
    int insX = 0, insY = 0, insDir = 0;
    std::string insName;
    int beltX = 0, beltY = 0;
    double rate = 0.0;
};

struct Net {
    int id = 0;
    std::string item;
    bool external = false;
    double totalRate = 0.0;
    SynthTier tier;
    std::vector<int> prodPins; // indices into pins
    std::vector<int> consPins; // indices into pins
    int extX = 0, extY = 0;
    bool hasExt = false;
    int expX = 0, expY = 0;
    bool hasExp = false;
    // Half-belt dual-lane merge: when itemB is non-empty, (extX, extY) is an East-facing
    // merge tile fed from North (item) and South (itemB).
    std::string itemB;
    double rateA = 0.0, rateB = 0.0;
    std::vector<int> consPinsA, consPinsB;
};

struct RoutedTile {
    std::string name;
    int x = 0, y = 0, dir = 0;
    std::string ugType;
    bool isPin = false;
};

// Check if two axis-aligned rects overlap (with optional padding).
bool rectsOverlap(int x1, int y1, int w1, int h1, int x2, int y2, int w2, int h2, int pad = 0) {
    return x1 < x2 + w2 + pad && x1 + w1 + pad > x2 && y1 < y2 + h2 + pad && y1 + h1 + pad > y2;
}

// Overlap span on perpendicular axis when two rects are separated by exact gap g (1 for direct insertion).
// Returns direction from A to B (East/West/North/South) or -1 if not separated by exact gap g.
int adjacentDir(const Macro& a, const Macro& b, int gap, int& ov0, int& ov1) {
    // B East of A
    if (b.x == a.x + a.w + gap) {
        ov0 = std::max(a.y, b.y); ov1 = std::min(a.y + a.h, b.y + b.h);
        if (ov1 > ov0) return Direction::East;
    }
    // B West of A
    if (a.x == b.x + b.w + gap) {
        ov0 = std::max(a.y, b.y); ov1 = std::min(a.y + a.h, b.y + b.h);
        if (ov1 > ov0) return Direction::West;
    }
    // B South of A
    if (b.y == a.y + a.h + gap) {
        ov0 = std::max(a.x, b.x); ov1 = std::min(a.x + a.w, b.x + b.w);
        if (ov1 > ov0) return Direction::South;
    }
    // B North of A
    if (a.y == b.y + b.h + gap) {
        ov0 = std::max(a.x, b.x); ov1 = std::min(a.x + a.w, b.x + b.w);
        if (ov1 > ov0) return Direction::North;
    }
    return -1;
}

} // namespace

LayoutInfo DataProcessor::synthLayoutCore(const std::vector<ProductionStage>& stages,
                                          const std::unordered_map<std::string, std::string>& machineSelections,
                                          const GlobalSettings& settings, const StripIO* io, bool finish, int attempt) {
    const bool synthDbg = std::getenv("FBPG_SYNTH_DEBUG") != nullptr;
    const auto startTime = std::chrono::steady_clock::now();
    const double maxSeconds = std::getenv("FBPG_SYNTH_BUDGET") ? std::atof(std::getenv("FBPG_SYNTH_BUDGET")) : settings.synthTimeBudget;
    auto elapsed = [&]() {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - startTime).count();
    };
    if (attempt < 0) {
        const int maxAtt = std::max(1, settings.synthMaxAttempts);
        LayoutInfo bestRes;
        double bestArea = 1e18;
        size_t bestEnts = SIZE_MAX;
        int bestAtt = -1;
        for (int att = 0; att < maxAtt && elapsed() < maxSeconds * 0.9; ++att) {
            GlobalSettings sub = settings;
            sub.synthTimeBudget = std::max(1.0, maxSeconds - elapsed());
            LayoutInfo res = synthLayoutCore(stages, machineSelections, sub, io, finish, att);
            // Every belt route must arrive, as the game pairs underground belts.
            if (res.error.empty() && !res.entities.empty() && res.overlaps == 0 && !res.layoutFallback &&
                analyzeLoad(res, stages, *this).unreached.empty()) {
                int x0 = INT_MAX, y0 = INT_MAX, x1 = INT_MIN, y1 = INT_MIN;
                for (const auto& f : res.footprints) {
                    x0 = std::min(x0, f[0]); y0 = std::min(y0, f[1]);
                    x1 = std::max(x1, f[0] + f[2]); y1 = std::max(y1, f[1] + f[3]);
                }
                double area = (!res.footprints.empty()) ? static_cast<double>(x1 - x0) * (y1 - y0) : 1e18;
                if (area < bestArea - 0.5 || (std::abs(area - bestArea) <= 0.5 && res.entities.size() < bestEnts)) {
                    bestArea = area;
                    bestEnts = res.entities.size();
                    bestRes = std::move(res);
                    bestAtt = att;
                }
                if (!settings.synthKeepBest) return bestRes;
            }
        }
        if (bestAtt >= 0) {
            if (settings.synthKeepBest)
                bestRes.layoutBadge = "2D Optimized (best of " + std::to_string(maxAtt) + ", #" + std::to_string(bestAtt + 1) + ")";
            return bestRes;
        }
        if (!finish) return LayoutInfo{};
        GlobalSettings fb = settings;
        fb.layoutMode = 2;
        LayoutInfo fbInfo = fb.squareFold ? foldLayout(stages, machineSelections, fb)
                                          : layoutBest(stages, machineSelections, fb, nullptr, true);
        fbInfo.layoutFallback = true;
        fbInfo.layoutBadge = "Dense fallback (all " + std::to_string(maxAtt) + " attempts)";
        return fbInfo;
    }

    auto fallbackDense = [&](const char* why = "") -> LayoutInfo {
        if (synthDbg && why && *why) std::cerr << "SYNTH_FALLBACK(att=" << attempt << "): " << why << std::endl;
        LayoutInfo fail;
        fail.layoutFallback = true;
        return fail;
    };

    if (stages.empty()) return fallbackDense();

    // ---- Belt tiers (respecting surface and maxBelt) ---------------------------
    auto exists = [this](const std::string& name) { return m_itemNames.count("item-" + name) > 0; };
    const bool space = settings.surface == Surface::Space;
    const std::string defaultBelt = settings.defaultBelt.empty() ? "transport-belt" : settings.defaultBelt;
    const double maxBeltSpeed = !settings.maxBelt.empty() ? getBeltSpeed(settings.maxBelt) : 0.0;
    std::map<std::string, int> ugMaxMap;
    if (m_fluidPorts.contains("underground_max"))
        for (auto el = m_fluidPorts["underground_max"].begin(); el != m_fluidPorts["underground_max"].end(); ++el)
            ugMaxMap[el.key()] = el.value().get<int>();

    std::vector<SynthTier> tiers;
    double defaultBeltSpeed = 15.0;
    if (m_data.contains("items") && m_data["items"].is_array()) {
        for (const auto& item : m_data["items"]) {
            if (!item.contains("belt") || !item["belt"].contains("speed")) continue;
            std::string name = stripPrefix(item.value("id", ""));
            double speed = item["belt"]["speed"].get<double>();
            if (name == defaultBelt) defaultBeltSpeed = speed;
            if (name.find("transport-belt") == std::string::npos) continue;
            if (space) {
                if (name != "se-space-transport-belt" && !(name == defaultBelt && canPlaceOn(name, Surface::Space))) continue;
            } else {
                if (name.find("space") != std::string::npos) continue;
                if (maxBeltSpeed > 0.0 && speed > maxBeltSpeed + 1e-9) continue;
            }
            std::string ug = name;
            size_t pos = ug.find("transport-belt");
            ug.replace(pos, std::string("transport-belt").size(), "underground-belt");
            if (!exists(ug)) continue;
            int umax = ugMaxMap.count(ug) ? ugMaxMap[ug] : 5;
            tiers.push_back({name, ug, speed, umax});
        }
    }
    std::sort(tiers.begin(), tiers.end(), [](const SynthTier& a, const SynthTier& b) { return a.speed < b.speed; });
    if (tiers.empty()) tiers.push_back(space ? SynthTier{"se-space-transport-belt", "se-space-underground-belt", 45.0, 5}
                                             : SynthTier{"transport-belt", "underground-belt", 15.0, 5});
    defaultBeltSpeed = std::min(defaultBeltSpeed, tiers.back().speed);
    auto pickTier = [&](double need) -> SynthTier {
        for (const auto& t : tiers)
            if (t.speed + 1e-9 >= defaultBeltSpeed && t.speed + 1e-9 >= need) return t;
        return tiers.back();
    };

    // Inserter rates
    const std::string inserterName = settings.defaultInserter.empty() ? "inserter" : settings.defaultInserter;
    auto inserterRate = [&](const std::string& name) {
        static const int normalBonus[8] = {0, 0, 1, 1, 1, 1, 1, 2};
        static const int bulkBonus[8] = {0, 1, 2, 3, 4, 6, 8, 10};
        const int level = std::clamp(settings.inserterResearch, 0, 7);
        double rate = 0.8;
        bool bulk = false;
        if (m_data.contains("items")) {
            for (const auto& item : m_data["items"]) {
                if (item.value("id", "") == "item-" + name && item.contains("inserter")) {
                    rate = item["inserter"].value("speed", 288.0) / 360.0;
                    bulk = item["inserter"].value("category", "") == "bulk";
                    break;
                }
            }
        }
        return rate * (1 + (bulk ? bulkBonus[level] : normalBonus[level]));
    };
    const double baseInsRate = inserterRate(inserterName);
    auto bestInserterFor = [&](double need, std::string& outName) -> double {
        outName = inserterName;
        double rate = baseInsRate;
        if (need <= rate + 1e-6) return rate;
        for (const char* cand : {"fast-inserter", "bulk-inserter", "kr-superior-inserter"}) {
            if (!exists(cand)) continue;
            double r = inserterRate(cand);
            if (r > rate) {
                outName = cand;
                rate = r;
                if (need <= rate + 1e-6) break;
            }
        }
        return rate;
    };

    // ---- 1. Expand stages into individual 2D Macro instances -------------------
    std::vector<Macro> macros;
    std::unordered_set<std::string> producedItems;
    for (const auto& stage : stages) {
        auto rit = m_recipes.find(stage.recipeId);
        if (rit == m_recipes.end()) continue;
        const json& recipe = rit->second;

        MachineInfo mi;
        int count = computeStageMachines(stage, recipe, machineSelections, settings, mi);
        if (count <= 0) continue;
        if (static_cast<int>(macros.size()) + count > kMaxSynthMachines) return fallbackDense("max_machines");

        // Milestone B: parse fluid boxes if this recipe uses any fluids.
        bool stageHasFluid = isFluid(stage.itemId);
        for (const char* side : {"in", "out"}) {
            if (!recipe.contains(side) || !recipe[side].is_object()) continue;
            for (auto el = recipe[side].begin(); el != recipe[side].end(); ++el)
                if (isFluid(el.key())) stageHasFluid = true;
        }
        std::vector<Macro::Box> parsedBoxes;
        if (stageHasFluid) {
            if (!m_fluidPorts.contains("machines") || !m_fluidPorts["machines"].contains(mi.blueprintName))
                return fallbackDense();
            const json* boxesJson = nullptr;
            bool fromRecipeBoxes = false;
            if (m_fluidPorts.contains("recipe_boxes") && m_fluidPorts["recipe_boxes"].contains(mi.blueprintName)) {
                const auto& rb = m_fluidPorts["recipe_boxes"][mi.blueprintName];
                if (rb.contains(stage.recipeId)) { boxesJson = &rb[stage.recipeId]; fromRecipeBoxes = true; }
                else if (stage.recipeId.size() > 4 && stage.recipeId.substr(stage.recipeId.size() - 4) == "-alt" &&
                         rb.contains(stage.recipeId.substr(0, stage.recipeId.size() - 4))) {
                    boxesJson = &rb[stage.recipeId.substr(0, stage.recipeId.size() - 4)];
                    fromRecipeBoxes = true;
                }
            }
            if (!boxesJson) boxesJson = &m_fluidPorts["machines"][mi.blueprintName]["boxes"];
            for (const auto& bj : *boxesJson) {
                Macro::Box mb;
                for (const auto& cj : bj["conns"])
                    mb.conns.push_back({cj[0].get<double>(), cj[1].get<double>(), cj[2].get<int>()});
                parsedBoxes.push_back(std::move(mb));
            }
            // Assign fluids to boxes in recipe order (matching validate_layout.py::box_fluids).
            std::vector<std::string> inFluids, outFluids;
            if (m_fluidPorts.contains("recipes") && m_fluidPorts["recipes"].contains(stage.recipeId)) {
                const auto& rp = m_fluidPorts["recipes"][stage.recipeId];
                for (const auto& f : rp["in"]) inFluids.push_back("fluid-" + f.get<std::string>());
                for (const auto& f : rp["out"]) outFluids.push_back("fluid-" + f.get<std::string>());
            } else {
                if (recipe.contains("in") && recipe["in"].is_object())
                    for (auto el = recipe["in"].begin(); el != recipe["in"].end(); ++el)
                        if (isFluid(el.key())) inFluids.push_back(el.key());
                if (recipe.contains("out") && recipe["out"].is_object())
                    for (auto el = recipe["out"].begin(); el != recipe["out"].end(); ++el)
                        if (isFluid(el.key())) outFluids.push_back(el.key());
            }
            auto assignSide = [&](const std::vector<std::string>& flist, bool isIn) {
                for (const auto& fl : flist) {
                    std::string bare = stripPrefix(fl);
                    bool done = false;
                    for (int pass = 0; pass < 2 && !done; ++pass) {
                        for (size_t bi = 0; bi < boxesJson->size() && !done; ++bi) {
                            if (parsedBoxes[bi].used) continue;
                            std::string bt = (*boxesJson)[bi].value("type", "");
                            if (isIn ? (bt != "input" && bt != "input-output") : (bt != "output" && bt != "input-output")) continue;
                            std::string flt = (*boxesJson)[bi].value("filter", "");
                            if ((pass == 0 && flt == bare) || (pass == 1 && flt.empty())) {
                                parsedBoxes[bi].used = true;
                                parsedBoxes[bi].fluid = fl;
                                parsedBoxes[bi].isInput = isIn;
                                done = true;
                            }
                        }
                    }
                    if (!done) return false;
                }
                return true;
            };
            if (!assignSide(inFluids, true) || !assignSide(outFluids, false)) return fallbackDense();
        }

        double yield = netYield(recipe, stage.itemId);
        double prodMult = 1.0 + std::max(0.0, stage.productivityBonus);
        double totalCrafts = yield > 0 ? stage.targetRate / (yield * prodMult) : 0.0;
        auto numVal = [](const json& v) { return v.is_number() ? v.get<double>() : 0.0; };
        double grossOutQty = (recipe.contains("out") && recipe["out"].contains(stage.itemId))
                                 ? numVal(recipe["out"][stage.itemId]) * prodMult : yield * prodMult;
        double perOut = (totalCrafts > 0 ? totalCrafts * grossOutQty : stage.targetRate) / count;

        std::map<std::string, double> perIn;
        if (recipe.contains("in") && recipe["in"].is_object()) {
            for (auto el = recipe["in"].begin(); el != recipe["in"].end(); ++el) {
                if (isFluid(el.key())) continue;
                double consumed = (el.key() == stage.itemId) ? numVal(el.value()) : -netYield(recipe, el.key());
                if (consumed <= 0) continue;
                perIn[el.key()] = (totalCrafts * consumed) / count;
            }
        }
        // High-rate items (> 1 belt) are split into parallel 2D nets in step 3.

        std::vector<std::pair<std::string, int>> modItems;
        if (mi.moduleSlots > 0 && !stage.modules.modules.empty()) {
            bool allowProd = recipeAllowsProductivity(stage.recipeId);
            int used = 0;
            for (const auto& [modId, cnt] : stage.modules.modules) {
                if (cnt <= 0 || used >= mi.moduleSlots) continue;
                ModuleInfo mm;
                if (getModuleInfo(modId, mm) && mm.productivity > 0.0 && !allowProd) continue;
                int take = std::min(cnt, mi.moduleSlots - used);
                used += take;
                modItems.push_back({stripPrefix(modId), take});
            }
        }

        producedItems.insert(stage.itemId);
        int mw = std::max(2, static_cast<int>(std::ceil(mi.width)));
        int mh = std::max(2, static_cast<int>(std::ceil(mi.height)));
        for (int k = 0; k < count; ++k) {
            Macro m;
            m.id = static_cast<int>(macros.size());
            m.stage = &stage;
            m.recipe = &recipe;
            m.machine = mi;
            m.w = mw;
            m.h = mh;
            m.outRate = perOut;
            m.remOut = perOut;
            m.inRate = perIn;
            m.remIn = perIn;
            m.modItems = modItems;
            m.hasFluids = stageHasFluid;
            m.fluidBoxes = parsedBoxes;
            if (isFluid(stage.itemId)) { m.outRate = 0.0; m.remOut = 0.0; }
            macros.push_back(std::move(m));
        }
    }
    if (macros.empty()) return fallbackDense();

    const int N = static_cast<int>(macros.size());

    // Build hypernet connectivity for SA energy evaluation.
    struct SaNet {
        std::string item;
        double weight = 1.0;
        std::vector<int> prods;
        std::vector<int> cons;
    };
    std::map<std::string, SaNet> saNetMap;
    for (int i = 0; i < N; ++i) {
        const std::string& outIt = macros[i].stage->itemId;
        saNetMap[outIt].item = outIt;
        saNetMap[outIt].prods.push_back(i);
        saNetMap[outIt].weight += macros[i].outRate;
        for (const auto& [inIt, r] : macros[i].inRate) {
            saNetMap[inIt].item = inIt;
            saNetMap[inIt].cons.push_back(i);
            saNetMap[inIt].weight += r;
        }
    }
    std::vector<SaNet> saNets;
    for (auto& [k, v] : saNetMap)
        if (!v.cons.empty()) saNets.push_back(std::move(v));

    // Producer->consumer compatibility matrix for fast direct-insertion checks in SA.
    std::vector<std::vector<int>> prodToCons(N), consToProd(N);
    std::vector<std::unordered_set<int>> pairedSet(N);
    std::vector<int> ioPinCount(N, 0);
    for (int i = 0; i < N; ++i) {
        ioPinCount[i] = (macros[i].outRate > 1e-6 ? 1 : 0) + static_cast<int>(macros[i].inRate.size());
    }
    for (const auto& net : saNets) {
        if (isFluid(net.item)) continue;
        for (int p : net.prods)
            for (int c : net.cons) {
                if (p == c) continue;
                prodToCons[p].push_back(c);
                consToProd[c].push_back(p);
                // Only allow 1-tile direct-insertion gap when both machines have room for their other pins.
                if (ioPinCount[p] <= 3 && ioPinCount[c] <= 3 && !macros[p].hasFluids && !macros[c].hasFluids) {
                    pairedSet[p].insert(c);
                    pairedSet[c].insert(p);
                }
            }
    }

    // ---- 2. Milestone C: Beacon-First 2D Tiling (when useBeacons is active) ----
    struct PinnedBeacon { int x, y, w, h, range; bool singleOnly; BeaconInfo bi; std::vector<std::pair<std::string, int>> mods; };
    std::vector<PinnedBeacon> pinnedBeacons;
    if (settings.useBeacons) {
        std::string bId = settings.defaultBeacon.empty() ? "item-beacon" : settings.defaultBeacon;
        BeaconInfo bi;
        if (getBeaconInfo(bId, bi) && canPlaceOn(bi.blueprintName, settings.surface)) {
            std::string mId = settings.defaultBeaconModule.empty() ? "item-speed-module-3" : settings.defaultBeaconModule;
            std::vector<std::pair<std::string, int>> bMods;
            ModuleInfo bm;
            if (getModuleInfo(mId, bm)) bMods.push_back({bm.blueprintName, bi.moduleSlots});
            bool singleOnly = (bi.profile.size() >= 2 && bi.profile[1] == 0.0);
            int totalMachArea = 0;
            for (const auto& m : macros) if (m.machine.moduleSlots > 0) totalMachArea += (m.w + 2) * (m.h + 2);
            if (totalMachArea > 0) {
                int pitchX = bi.width + 2 * bi.range + (singleOnly ? 2 : 0);
                int pitchY = bi.height + 2 * bi.range + (singleOnly ? 2 : 0);
                int side = std::max(1, static_cast<int>(std::ceil(std::sqrt(static_cast<double>(totalMachArea)))));
                int bxCount = std::max(1, (side + pitchX - 1) / pitchX);
                int byCount = std::max(1, (side + pitchY - 1) / pitchY);
                for (int gx = 0; gx < bxCount; ++gx) {
                    for (int gy = 0; gy < byCount; ++gy) {
                        int bx = gx * pitchX + bi.range;
                        int by = gy * pitchY + bi.range;
                        pinnedBeacons.push_back({bx, by, bi.width, bi.height, bi.range, singleOnly, bi, bMods});
                    }
                }
            }
        }
    }

    // ---- 2b. 2D Simulated Annealing Placement ----------------------------------
    // Initial compact grid placement with 2-tile routing channels (avoiding pinned beacons).
    auto validPlacement = [&](int idx, int nx, int ny) {
        const Macro& a = macros[idx];
        for (const auto& pb : pinnedBeacons) {
            if (rectsOverlap(nx, ny, a.w, a.h, pb.x, pb.y, pb.w, pb.h, 1)) return false;
        }
        for (int j = 0; j < N; ++j) {
            if (j == idx) continue;
            const Macro& b = macros[j];
            // Direct-insertion pairs may sit 1 tile apart; unrelated machines keep a 2-tile (or 3-tile for >40 machines) routing corridor.
            int basePad = ((attempt % 4 == 2) || N > 40) ? 3 : 2;
            int pad = ((attempt % 4 != 2) && pairedSet[idx].count(j)) ? 1 : basePad;
            if (rectsOverlap(nx, ny, a.w, a.h, b.x, b.y, b.w, b.h, pad)) return false;
        }
        return true;
    };

    {
        int cols = std::max(1, static_cast<int>(std::ceil(std::sqrt(static_cast<double>(N)))));
        int curX = 0, curY = 0, rowH = 0, col = 0;
        for (int i = 0; i < N; ++i) {
            // Find first non-overlapping spot starting from grid cursor.
            int tx = curX, ty = curY;
            while (!validPlacement(i, tx, ty)) { tx += macros[i].w + 2; }
            macros[i].x = tx;
            macros[i].y = ty;
            curX = tx + macros[i].w + 2;
            rowH = std::max(rowH, macros[i].h);
            if (++col >= cols) {
                col = 0;
                curX = 0;
                curY += rowH + 2;
                rowH = 0;
            }
        }
    }

    auto evalEnergy = [&]() {
        int x0 = INT_MAX, y0 = INT_MAX, x1 = INT_MIN, y1 = INT_MIN;
        for (const auto& m : macros) {
            x0 = std::min(x0, m.x); y0 = std::min(y0, m.y);
            x1 = std::max(x1, m.x + m.w); y1 = std::max(y1, m.y + m.h);
        }
        double area = static_cast<double>(x1 - x0) * (y1 - y0);
        double hpwl = 0.0;
        for (const auto& net : saNets) {
            int nx0 = INT_MAX, ny0 = INT_MAX, nx1 = INT_MIN, ny1 = INT_MIN;
            for (int p : net.prods) {
                int cx = macros[p].x + macros[p].w / 2, cy = macros[p].y + macros[p].h / 2;
                nx0 = std::min(nx0, cx); ny0 = std::min(ny0, cy);
                nx1 = std::max(nx1, cx); ny1 = std::max(ny1, cy);
            }
            for (int c : net.cons) {
                int cx = macros[c].x + macros[c].w / 2, cy = macros[c].y + macros[c].h / 2;
                nx0 = std::min(nx0, cx); ny0 = std::min(ny0, cy);
                nx1 = std::max(nx1, cx); ny1 = std::max(ny1, cy);
            }
            if (nx0 <= nx1) hpwl += std::min(20.0, net.weight) * ((nx1 - nx0) + (ny1 - ny0));
        }
        // Bonus for 1-tile-adjacent producer->consumer pairs (direct insertion!).
        int directPairs = 0;
        for (int p = 0; p < N; ++p) {
            for (int c : prodToCons[p]) {
                int o0, o1;
                if (adjacentDir(macros[p], macros[c], 1, o0, o1) >= 0) ++directPairs;
            }
        }
        // Beacon-first coverage energy (Milestone C).
        double beaconPen = 0.0;
        if (!pinnedBeacons.empty()) {
            for (const auto& m : macros) {
                if (m.machine.moduleSlots <= 0) continue;
                int hits = 0;
                int minDist = INT_MAX;
                for (const auto& pb : pinnedBeacons) {
                    bool cov = m.x < pb.x + pb.w + pb.range && m.x + m.w > pb.x - pb.range &&
                               m.y < pb.y + pb.h + pb.range && m.y + m.h > pb.y - pb.range;
                    if (cov) ++hits;
                    int d = std::abs((m.x + m.w / 2) - (pb.x + pb.w / 2)) + std::abs((m.y + m.h / 2) - (pb.y + pb.h / 2));
                    minDist = std::min(minDist, d);
                }
                if (hits == 0) beaconPen += 120.0 + 4.0 * minDist;
                else if (hits > 1 && pinnedBeacons[0].singleOnly) beaconPen += 400.0 * (hits - 1);
            }
        }
        return 1.2 * area + 2.5 * hpwl - 45.0 * directPairs + beaconPen;
    };

    {
        std::mt19937_64 rng(0xFB042026ULL + static_cast<uint64_t>(attempt + settings.synthSeedOffset * 3) * 0x9E3779B97F4A7C15ULL);
        double curE = evalEnergy();
        std::vector<std::pair<int, int>> bestPos(N);
        for (int i = 0; i < N; ++i) bestPos[i] = {macros[i].x, macros[i].y};
        double bestE = curE;

        const int iters = std::min(50000, std::max(4000, 2000 * N));
        const double T0 = 60.0, T1 = 0.08;
        const double saBudget = std::min(2.5, maxSeconds * 0.25);

        for (int it = 0; it < iters; ++it) {
            if ((it & 1023) == 0 && elapsed() > saBudget) break;
            double frac = static_cast<double>(it) / iters;
            double T = T0 * std::pow(T1 / T0, frac);

            int moveType = static_cast<int>(rng() % 10);
            if (moveType < 2 && N >= 2) {
                // Swap two same-sized machines.
                int a = static_cast<int>(rng() % N);
                int b = static_cast<int>(rng() % N);
                if (a == b || macros[a].w != macros[b].w || macros[a].h != macros[b].h) continue;
                std::swap(macros[a].x, macros[b].x);
                std::swap(macros[a].y, macros[b].y);
                double nE = evalEnergy();
                double dE = nE - curE;
                if (dE <= 0.0 || std::uniform_real_distribution<double>(0.0, 1.0)(rng) < std::exp(-dE / T)) {
                    curE = nE;
                    if (curE < bestE) {
                        bestE = curE;
                        for (int i = 0; i < N; ++i) bestPos[i] = {macros[i].x, macros[i].y};
                    }
                } else {
                    std::swap(macros[a].x, macros[b].x);
                    std::swap(macros[a].y, macros[b].y);
                }
            } else if (moveType < 5) {
                // Pull-adjacent move: snap a producer 1 tile next to one of its consumers.
                int p = static_cast<int>(rng() % N);
                if (prodToCons[p].empty()) continue;
                int c = prodToCons[p][rng() % prodToCons[p].size()];
                int side = static_cast<int>(rng() % 4);
                int nx = macros[c].x, ny = macros[c].y;
                if (side == 0) nx = macros[c].x - macros[p].w - 1;
                else if (side == 1) nx = macros[c].x + macros[c].w + 1;
                else if (side == 2) ny = macros[c].y - macros[p].h - 1;
                else ny = macros[c].y + macros[c].h + 1;
                if (!validPlacement(p, nx, ny)) continue;
                int ox = macros[p].x, oy = macros[p].y;
                macros[p].x = nx; macros[p].y = ny;
                double nE = evalEnergy();
                double dE = nE - curE;
                if (dE <= 0.0 || std::uniform_real_distribution<double>(0.0, 1.0)(rng) < std::exp(-dE / T)) {
                    curE = nE;
                    if (curE < bestE) {
                        bestE = curE;
                        for (int i = 0; i < N; ++i) bestPos[i] = {macros[i].x, macros[i].y};
                    }
                } else {
                    macros[p].x = ox; macros[p].y = oy;
                }
            } else {
                // Random shift scaled by temperature.
                int i = static_cast<int>(rng() % N);
                int step = std::max(1, static_cast<int>(std::round(8.0 * (1.0 - 0.85 * frac))));
                int dx = static_cast<int>(rng() % (2 * step + 1)) - step;
                int dy = static_cast<int>(rng() % (2 * step + 1)) - step;
                if (dx == 0 && dy == 0) continue;
                int nx = macros[i].x + dx, ny = macros[i].y + dy;
                if (!validPlacement(i, nx, ny)) continue;
                int ox = macros[i].x, oy = macros[i].y;
                macros[i].x = nx; macros[i].y = ny;
                double nE = evalEnergy();
                double dE = nE - curE;
                if (dE <= 0.0 || std::uniform_real_distribution<double>(0.0, 1.0)(rng) < std::exp(-dE / T)) {
                    curE = nE;
                    if (curE < bestE) {
                        bestE = curE;
                        for (int k = 0; k < N; ++k) bestPos[k] = {macros[k].x, macros[k].y};
                    }
                } else {
                    macros[i].x = ox; macros[i].y = oy;
                }
            }
        }
        for (int i = 0; i < N; ++i) { macros[i].x = bestPos[i].first; macros[i].y = bestPos[i].second; }
    }

    // Filter pinned beacons to only those actually covering >= 1 module-capable machine, and normalize coords.
    std::vector<PinnedBeacon> activeBeacons;
    for (const auto& pb : pinnedBeacons) {
        int covered = 0;
        bool overload = false;
        for (const auto& m : macros) {
            if (m.x < pb.x + pb.w + pb.range && m.x + m.w > pb.x - pb.range &&
                m.y < pb.y + pb.h + pb.range && m.y + m.h > pb.y - pb.range) {
                if (m.machine.moduleSlots > 0) ++covered;
            }
        }
        if (covered > 0 && !overload) activeBeacons.push_back(pb);
    }

    int minX = INT_MAX, minY = INT_MAX, maxX = INT_MIN, maxY = INT_MIN;
    for (const auto& m : macros) {
        minX = std::min(minX, m.x); minY = std::min(minY, m.y);
        maxX = std::max(maxX, m.x + m.w); maxY = std::max(maxY, m.y + m.h);
    }
    for (const auto& pb : activeBeacons) {
        minX = std::min(minX, pb.x); minY = std::min(minY, pb.y);
        maxX = std::max(maxX, pb.x + pb.w); maxY = std::max(maxY, pb.y + pb.h);
    }
    for (auto& m : macros) { m.x -= minX; m.y -= minY; }
    for (auto& pb : activeBeacons) { pb.x -= minX; pb.y -= minY; }
    maxX -= minX; maxY -= minY;

    // ---- 3. Build Grid, Direct Insertion, and Perimeter Pins -------------------
    const int margin = 10;
    const int bx0 = -margin, by0 = -margin, bx1 = maxX + margin, by1 = maxY + margin;
    const int bw = bx1 - bx0 + 1, bh = by1 - by0 + 1;
    auto inB = [&](int x, int y) { return x >= bx0 && y >= by0 && x <= bx1 && y <= by1; };
    auto idxB = [&](int x, int y) { return (y - by0) * bw + (x - bx0); };

    // Static occupancy: 1 = machine, 2 = inserter, 3 = label
    std::vector<unsigned char> staticOcc(static_cast<size_t>(bw) * bh, 0);
    // Pin reservation: -1 = none, >= 0 = netId that owns this surface belt pin
    std::vector<int> pinOwner(static_cast<size_t>(bw) * bh, -1);
    std::vector<char> pinIsDrop(static_cast<size_t>(bw) * bh, 0);

    for (const auto& m : macros)
        for (int dx = 0; dx < m.w; ++dx)
            for (int dy = 0; dy < m.h; ++dy)
                staticOcc[idxB(m.x + dx, m.y + dy)] = 1;
    for (const auto& pb : activeBeacons)
        for (int dx = 0; dx < pb.w; ++dx)
            for (int dy = 0; dy < pb.h; ++dy)
                staticOcc[idxB(pb.x + dx, pb.y + dy)] = 1;

    // Milestone B: collect fluid port connection tiles (and block unused fluid ports from pipes).
    std::vector<char> pipeForbidden(static_cast<size_t>(bw) * bh, 0);
    std::map<std::string, int> fluidNetByItem;
    std::vector<FluidNet> fluidNets;
    auto getFluidNet = [&](const std::string& f) {
        auto it = fluidNetByItem.find(f);
        if (it != fluidNetByItem.end()) return it->second;
        int id = static_cast<int>(fluidNets.size());
        fluidNetByItem[f] = id;
        FluidNet fn;
        fn.id = id;
        fn.fluid = f;
        fn.external = !producedItems.count(f);
        fluidNets.push_back(std::move(fn));
        return id;
    };
    std::vector<int> fluidPinOwner(static_cast<size_t>(bw) * bh, -1); // >=0: fluidNet id
    for (int i = 0; i < N; ++i) {
        const Macro& m = macros[i];
        if (!m.hasFluids) continue;
        double mx = m.x + m.w / 2.0, my = m.y + m.h / 2.0;
        for (const auto& box : m.fluidBoxes) {
            bool firstConn = true;
            for (const auto& c : box.conns) {
                double cx = c.cx, cy = c.cy;
                int cd = c.dir;
                for (int r = 0; r < m.dir / 4; ++r) { double t = cx; cx = -cy; cy = t; cd = (cd + 4) % 16; }
                int tx = static_cast<int>(std::floor(mx + cx)) + dxOf(cd);
                int ty = static_cast<int>(std::floor(my + cy)) + dyOf(cd);
                if (!inB(tx, ty)) return fallbackDense();
                if (!box.used || !firstConn) {
                    pipeForbidden[idxB(tx, ty)] = 1;
                } else {
                    if (staticOcc[idxB(tx, ty)] != 0) return fallbackDense("fluid_port_occupied");
                    int fid = getFluidNet(box.fluid);
                    if (fluidPinOwner[idxB(tx, ty)] >= 0 && fluidPinOwner[idxB(tx, ty)] != fid) return fallbackDense("fluid_port_conflict");
                    fluidPinOwner[idxB(tx, ty)] = fid;
                    staticOcc[idxB(tx, ty)] = 4; // reserve for fluid pipe terminal (belts cannot use)
                    if (box.isInput) fluidNets[fid].sinks.push_back({tx, ty});
                    else fluidNets[fid].sources.push_back({tx, ty});
                    firstConn = false; // one connection per box is enough; forbid secondary ports from other fluids
                }
            }
        }
    }

    std::vector<BlueprintEntity> placedIns;
    std::vector<std::array<int, 4>> placedInsFp;

    // Direct insertion pass: couple 1-tile-adjacent (P, C) pairs directly.
    // A linked producer serves only its direct consumers (never also a belt,
    // whose inserter would race them for the producer's output), and a linked
    // consumer gets the item from that producer only. A linked producer's spare
    // output is written off, so a link is made only while the other producers
    // can still cover everything else.
    std::map<std::string, double> sumOut, sumIn;
    for (int i = 0; i < N; ++i) {
        sumOut[macros[i].stage->itemId] += macros[i].remOut;
        for (const auto& [it, r] : macros[i].remIn) sumIn[it] += r;
    }
    std::vector<char> dedicated(N, 0);
    for (int p = 0; p < N; ++p) {
        if (macros[p].remOut <= 1e-6) continue;
        const std::string& item = macros[p].stage->itemId;
        for (int c : prodToCons[p]) {
            if (macros[p].remOut <= 1e-6) break;
            auto it = macros[c].remIn.find(item);
            if (it == macros[c].remIn.end() || it->second <= 1e-6) continue;
            int ov0 = 0, ov1 = 0;
            int d = adjacentDir(macros[p], macros[c], 1, ov0, ov1);
            if (d < 0) continue;

            // In-game a consumer takes from whichever source is quickest and a
            // producer whose only outlets are direct links blocks when they are
            // full, so a planned split between sources does not hold (furnaces sat
            // blocked while gear machines starved). Link only as the consumer's
            // single source of the item, covering all its demand.
            const double need = it->second;
            if (macros[p].remOut + 1e-6 < need) continue;
            if (sumOut[item] - macros[p].remOut + 1e-6 < sumIn[item] - need) continue;
            std::string insN;
            double perIns = bestInserterFor(need, insN);
            int wantIns = std::max(1, static_cast<int>(std::ceil(need / perIns - 1e-9)));
            {
                int freeSlots = 0;
                for (int pos = ov0; pos < ov1; ++pos) {
                    int ix = 0, iy = 0;
                    if (d == Direction::East) { ix = macros[p].x + macros[p].w; iy = pos; }
                    else if (d == Direction::West) { ix = macros[p].x - 1; iy = pos; }
                    else if (d == Direction::South) { ix = pos; iy = macros[p].y + macros[p].h; }
                    else { ix = pos; iy = macros[p].y - 1; }
                    if (inB(ix, iy) && staticOcc[idxB(ix, iy)] == 0) ++freeSlots;
                }
                if (freeSlots < wantIns) continue;
            }
            int placed = 0;
            for (int pos = ov0; pos < ov1 && placed < wantIns; ++pos) {
                int ix = 0, iy = 0;
                if (d == Direction::East) { ix = macros[p].x + macros[p].w; iy = pos; }
                else if (d == Direction::West) { ix = macros[p].x - 1; iy = pos; }
                else if (d == Direction::South) { ix = pos; iy = macros[p].y + macros[p].h; }
                else { ix = pos; iy = macros[p].y - 1; }
                if (!inB(ix, iy) || staticOcc[idxB(ix, iy)] != 0) continue;
                staticOcc[idxB(ix, iy)] = 2;
                BlueprintEntity e;
                e.name = insN;
                e.x = ix + 0.5;
                e.y = iy + 0.5;
                e.direction = opposite(d); // inserter points at pickup (P)
                placedIns.push_back(e);
                placedInsFp.push_back({ix, iy, 1, 1});
                ++placed;
            }
            if (placed > 0) { // placed == wantIns: the free slots were counted above
                macros[p].remOut -= need;
                it->second = 0.0;
                sumOut[item] -= need;
                sumIn[item] -= need;
                dedicated[p] = 1;
            }
        }
    }
    for (int p = 0; p < N; ++p)
        if (dedicated[p]) macros[p].remOut = 0.0; // no belt outlet: its spare output is written off

    // Build remaining belt nets, splitting any item exceeding 1 belt's capacity
    // into parallel 2D sub-nets so high-throughput builds work at any belt tier.
    std::vector<Net> nets;
    std::vector<Pin> pins;
    auto findPinForMacro = [&](int mi, int netId, bool isOutput, double rate) -> bool {
        const Macro& m = macros[mi];
        std::string insN;
        bestInserterFor(rate, insN);

        int selfProdBx = -1, selfProdBy = -1;
        if (!isOutput) {
            for (int pid : nets[netId].prodPins) {
                if (pins[pid].macroIdx == mi) {
                    selfProdBx = pins[pid].beltX;
                    selfProdBy = pins[pid].beltY;
                    break;
                }
            }
        }

        // Candidate perimeter spots: (score, insX, insY, insDir, beltX, beltY, useLong)
        struct Cand { int score, ix, iy, idir, bx, by; bool useLong; };
        std::vector<Cand> cands;
        auto trySpot = [&](int ix, int iy, int outDir, int reach) {
            int bx = ix + reach * dxOf(outDir), by = iy + reach * dyOf(outDir);
            if (!inB(ix, iy) || !inB(bx, by)) return;
            if (staticOcc[idxB(ix, iy)] != 0 || staticOcc[idxB(bx, by)] != 0) return;
            if (pinOwner[idxB(ix, iy)] >= 0) return; // never place an inserter onto another net's belt pin!
            int owner = pinOwner[idxB(bx, by)];
            if (owner >= 0 && owner != netId) return; // belongs to a different net
            // Never place a belt pin in a 1-tile slot pinched between two machines.
            bool pinchH = inB(bx - 1, by) && staticOcc[idxB(bx - 1, by)] == 1 && inB(bx + 1, by) && staticOcc[idxB(bx + 1, by)] == 1;
            bool pinchV = inB(bx, by - 1) && staticOcc[idxB(bx, by - 1)] == 1 && inB(bx, by + 1) && staticOcc[idxB(bx, by + 1)] == 1;
            if (pinchH || pinchV) return;
            int freeN = 0, openN = 0;
            auto isOpenEscape = [&](int sx, int sy) {
                // Quick bounded BFS (up to 6 tiles) avoiding (bx,by) and (ix,iy) to detect dead-end pockets.
                std::pair<int, int> q[8];
                int qh = 0, qt = 0;
                q[qt++] = {sx, sy};
                while (qh < qt && qt < 6) {
                    auto [cx, cy] = q[qh++];
                    for (int dj = 0; dj < 4 && qt < 6; ++dj) {
                        int qx = cx + dxOf(kDirs[dj]), qy = cy + dyOf(kDirs[dj]);
                        if (!inB(qx, qy)) continue;
                        if ((qx == bx && qy == by) || (qx == ix && qy == iy)) continue;
                        if (staticOcc[idxB(qx, qy)] != 0) continue;
                        if (pinOwner[idxB(qx, qy)] >= 0 && pinOwner[idxB(qx, qy)] != netId) continue;
                        bool seen = false;
                        for (int k = 0; k < qt; ++k) if (q[k].first == qx && q[k].second == qy) { seen = true; break; }
                        if (!seen) q[qt++] = {qx, qy};
                    }
                }
                return qt >= 5;
            };
            for (int di = 0; di < 4; ++di) {
                int nx = bx + dxOf(kDirs[di]), ny = by + dyOf(kDirs[di]);
                if (inB(nx, ny) && staticOcc[idxB(nx, ny)] == 0 && (pinOwner[idxB(nx, ny)] < 0 || pinOwner[idxB(nx, ny)] == netId)) {
                    ++freeN;
                    if (isOpenEscape(nx, ny)) ++openN;
                }
            }
            if (freeN < 2) return; // pin must have both an entry and an exit
            // Also ensure placing ix,iy (and bx,by) does not reduce any adjacent existing pin's free neighbors below 2.
            for (auto [cx, cy] : {std::pair<int,int>{ix, iy}, std::pair<int,int>{bx, by}}) {
                for (int di = 0; di < 4; ++di) {
                    int px = cx + dxOf(kDirs[di]), py = cy + dyOf(kDirs[di]);
                    if (!inB(px, py) || pinOwner[idxB(px, py)] < 0 || pinOwner[idxB(px, py)] == netId) continue;
                    int pOwner = pinOwner[idxB(px, py)];
                    int pFree = 0;
                    for (int dj = 0; dj < 4; ++dj) {
                        int qx = px + dxOf(kDirs[dj]), qy = py + dyOf(kDirs[dj]);
                        if (!inB(qx, qy)) continue;
                        if (qx == ix && qy == iy) continue;
                        if (owner < 0 && qx == bx && qy == by) continue;
                        if (staticOcc[idxB(qx, qy)] == 0 && (pinOwner[idxB(qx, qy)] < 0 || pinOwner[idxB(qx, qy)] == pOwner))
                            ++pFree;
                    }
                    if (pFree < 2) return;
                }
            }
            int selfBonus = 0;
            if (selfProdBx >= 0) {
                int md = std::abs(bx - selfProdBx) + std::abs(by - selfProdBy);
                if (md == 0) selfBonus = -1000;
                else if (md == 1) selfBonus = -500;
                else if (md == 2) selfBonus = -150;
            }
            int score = (reach > 1 ? 60 : 0) + (owner == netId ? -50 : 0) + selfBonus + (openN < 2 ? 400 : 0) - openN * 12 - freeN * 4;
            int idir = isOutput ? opposite(outDir) : outDir; // inserter points at pickup
            cands.push_back({score, ix, iy, idir, bx, by, reach > 1});
        };
        for (int reach : {1, 2}) {
            for (int dy = 0; dy < m.h; ++dy) {
                trySpot(m.x - 1, m.y + dy, Direction::West, reach);
                trySpot(m.x + m.w, m.y + dy, Direction::East, reach);
            }
            for (int dx = 0; dx < m.w; ++dx) {
                trySpot(m.x + dx, m.y - 1, Direction::North, reach);
                trySpot(m.x + dx, m.y + m.h, Direction::South, reach);
            }
        }
        if (cands.empty()) return false;
        std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) {
            if (a.score != b.score) return a.score < b.score;
            return std::tie(a.bx, a.by) < std::tie(b.bx, b.by);
        });
        const Cand& best = cands.front();
        if (best.useLong) insN = "long-handed-inserter";
        staticOcc[idxB(best.ix, best.iy)] = 2;
        pinOwner[idxB(best.bx, best.by)] = netId;
        if (isOutput) pinIsDrop[idxB(best.bx, best.by)] = 1;

        Pin pin;
        pin.macroIdx = mi;
        pin.isOutput = isOutput;
        pin.insX = best.ix; pin.insY = best.iy; pin.insDir = best.idir;
        pin.insName = insN;
        pin.beltX = best.bx; pin.beltY = best.by;
        pin.rate = rate;
        int pid = static_cast<int>(pins.size());
        pins.push_back(pin);
        if (isOutput) nets[netId].prodPins.push_back(pid);
        else nets[netId].consPins.push_back(pid);
        nets[netId].totalRate += rate;
        return true;
    };

    {
        struct ItemReq {
            std::vector<std::pair<int, double>> prods; // (macroIdx, rate)
            std::vector<std::pair<int, double>> cons;  // (macroIdx, rate)
        };
        std::map<std::string, ItemReq> byItem;
        for (int i = 0; i < N; ++i) {
            if (macros[i].remOut > 1e-6) byItem[macros[i].stage->itemId].prods.push_back({i, macros[i].remOut});
            for (const auto& [inIt, r] : macros[i].remIn)
                if (r > 1e-6) byItem[inIt].cons.push_back({i, r});
        }

        const double cap = tiers.back().speed * 0.95;
        const double halfCap = defaultBeltSpeed * 0.45;
        std::set<std::string> pairedHalfItems;
        // Half-belt dual-lane pairing for low-rate external raw inputs (cuts belt nets & inserters).
        {
            struct ExtCand { std::string item; double rate; int avgY; std::set<int> consSet; };
            std::vector<ExtCand> cands;
            for (const auto& [item, req] : byItem) {
                if (producedItems.count(item) || req.cons.empty()) continue;
                if (io && (io->imports.count(item) || io->exports.count(item))) continue;
                double tot = 0.0;
                int sumY = 0;
                std::set<int> cs;
                for (const auto& [mi, r] : req.cons) { tot += r; sumY += macros[mi].y; cs.insert(mi); }
                if (tot <= halfCap + 1e-9) cands.push_back({item, tot, sumY / static_cast<int>(req.cons.size()), std::move(cs)});
            }
            std::vector<bool> used(cands.size(), false);
            for (size_t i = 0; i < cands.size(); ++i) {
                if (used[i]) continue;
                int bestJ = -1, bestScore = INT_MIN;
                for (size_t j = i + 1; j < cands.size(); ++j) {
                    if (used[j]) continue;
                    if (cands[i].consSet != cands[j].consSet) continue; // only share half-belt when consumers use both items
                    int sc = -std::abs(cands[i].avgY - cands[j].avgY);
                    if (sc > bestScore) { bestScore = sc; bestJ = static_cast<int>(j); }
                }
                if (bestJ < 0) continue;
                used[i] = used[bestJ] = true;
                const std::string& itemA = cands[i].item;
                const std::string& itemB = cands[bestJ].item;
                pairedHalfItems.insert(itemA);
                pairedHalfItems.insert(itemB);
                int nid = static_cast<int>(nets.size());
                Net n;
                n.id = nid; n.item = itemA; n.itemB = itemB; n.external = true;
                n.rateA = cands[i].rate; n.rateB = cands[bestJ].rate;
                nets.push_back(std::move(n));
                std::map<int, double> mapA, mapB;
                for (const auto& [mi, r] : byItem[itemA].cons) mapA[mi] += r;
                for (const auto& [mi, r] : byItem[itemB].cons) mapB[mi] += r;
                std::set<int> allM;
                for (const auto& [mi, _] : mapA) allM.insert(mi);
                for (const auto& [mi, _] : mapB) allM.insert(mi);
                for (int mi : allM) {
                    double rA = mapA.count(mi) ? mapA[mi] : 0.0;
                    double rB = mapB.count(mi) ? mapB[mi] : 0.0;
                    if (rA > 1e-6 && rB > 1e-6 && rA + rB <= baseInsRate + 1e-9) {
                        size_t before = pins.size();
                        if (!findPinForMacro(mi, nid, false, rA + rB)) return fallbackDense("find_half_pin");
                        int pid = static_cast<int>(before);
                        nets[nid].consPinsA.push_back(pid);
                        nets[nid].consPinsB.push_back(pid);
                    } else {
                        if (rA > 1e-6) {
                            size_t before = pins.size();
                            if (!findPinForMacro(mi, nid, false, rA)) return fallbackDense("find_half_pin");
                            nets[nid].consPinsA.push_back(static_cast<int>(before));
                        }
                        if (rB > 1e-6) {
                            size_t before = pins.size();
                            if (!findPinForMacro(mi, nid, false, rB)) return fallbackDense("find_half_pin");
                            nets[nid].consPinsB.push_back(static_cast<int>(before));
                        }
                    }
                }
            }
        }

        for (auto& [item, req] : byItem) {
            if (pairedHalfItems.count(item)) continue;
            bool ext = !producedItems.count(item);
            if (req.cons.empty()) {
                // Target / unconsumed output: split into buckets <= cap.
                std::vector<std::vector<std::pair<int, double>>> pBuckets(1);
                double cur = 0.0;
                for (const auto& pr : req.prods) {
                    if (!pBuckets.back().empty() && cur + pr.second > cap + 1e-9) {
                        pBuckets.emplace_back();
                        cur = 0.0;
                    }
                    pBuckets.back().push_back(pr);
                    cur += pr.second;
                }
                for (const auto& pb : pBuckets) {
                    int nid = static_cast<int>(nets.size());
                    nets.push_back({nid, item, ext, 0.0, {}, {}, {}, 0, 0, false});
                    for (const auto& pr : pb)
                        if (!findPinForMacro(pr.first, nid, true, pr.second)) return fallbackDense("find_out_pin");
                }
                continue;
            }

            // Partition consumers into buckets of demand <= cap.
            struct Bucket {
                std::vector<std::pair<int, double>> prods, cons;
                double demand = 0.0, supply = 0.0;
            };
            std::vector<Bucket> buckets(1);
            for (const auto& cr : req.cons) {
                if (!buckets.back().cons.empty() && buckets.back().demand + cr.second > cap + 1e-9)
                    buckets.emplace_back();
                buckets.back().cons.push_back(cr);
                buckets.back().demand += cr.second;
            }
            if (!ext && !req.prods.empty()) {
                // Distribute producer macros across buckets so each bucket has supply >= demand.
                size_t pi = 0;
                for (size_t bi = 0; bi < buckets.size(); ++bi) {
                    while (pi < req.prods.size() && (buckets[bi].supply + 1e-6 < buckets[bi].demand || buckets[bi].prods.empty())) {
                        buckets[bi].prods.push_back(req.prods[pi]);
                        buckets[bi].supply += req.prods[pi].second;
                        ++pi;
                    }
                }
                while (pi < req.prods.size()) {
                    buckets.back().prods.push_back(req.prods[pi]);
                    buckets.back().supply += req.prods[pi].second;
                    ++pi;
                }
            }
            for (const auto& bk : buckets) {
                int nid = static_cast<int>(nets.size());
                nets.push_back({nid, item, ext || bk.prods.empty(), 0.0, {}, {}, {}, 0, 0, false});
                for (const auto& pr : bk.prods)
                    if (!findPinForMacro(pr.first, nid, true, pr.second)) return fallbackDense("find_out_pin");
                for (const auto& cr : bk.cons)
                    if (!findPinForMacro(cr.first, nid, false, cr.second)) return fallbackDense("find_in_pin");
            }
        }
    }

    // Assign external source tiles on the West edge and export tiles on the East edge.
    int extYCursor = 0;
    int expYCursor = 0;
    for (auto& net : nets) {
        net.tier = !net.itemB.empty() ? pickTier(std::max(net.rateA, net.rateB) * 2.0)
                                      : pickTier(net.external ? net.totalRate : net.totalRate * 2.0);
        if (net.external && !net.consPins.empty() && !net.itemB.empty()) {
            // 3-tile vertical T-merge on West margin: (ex,ey-1) South -> (ex,ey) East <- (ex,ey+1) North
            int avgY = 0;
            for (int pid : net.consPins) avgY += pins[pid].beltY;
            avgY /= static_cast<int>(net.consPins.size());
            int ex = -3;
            int ey = std::max(by0 + 3, std::min(by1 - 3, avgY));
            auto slotFree = [&](int y) {
                for (int dy = -1; dy <= 1; ++dy) {
                    if (!inB(ex, y + dy) || !inB(ex - 1, y + dy)) return false;
                    if (staticOcc[idxB(ex, y + dy)] != 0 || pinOwner[idxB(ex, y + dy)] >= 0) return false;
                    if (staticOcc[idxB(ex - 1, y + dy)] != 0 || pinOwner[idxB(ex - 1, y + dy)] >= 0) return false;
                }
                return true;
            };
            int guard = 0;
            while (guard++ < bh && !slotFree(ey)) {
                ey = (ey + 3 <= by1 - 3) ? ey + 3 : by0 + 3 + (extYCursor++ % std::max(1, bh - 6));
            }
            if (!slotFree(ey)) return fallbackDense("half_ext_pin");
            pinOwner[idxB(ex, ey)] = net.id;
            staticOcc[idxB(ex, ey - 1)] = 3;
            staticOcc[idxB(ex, ey + 1)] = 3;
            staticOcc[idxB(ex - 1, ey - 1)] = 3;
            staticOcc[idxB(ex - 1, ey)] = 3;
            staticOcc[idxB(ex - 1, ey + 1)] = 3;
            net.extX = ex;
            net.extY = ey;
            net.hasExt = true;
        } else if (net.external && !net.consPins.empty()) {
            // Place external source on West margin, aligned near its consumers' average Y.
            int avgY = 0;
            for (int pid : net.consPins) avgY += pins[pid].beltY;
            avgY /= static_cast<int>(net.consPins.size());
            int ex = -3;
            int ey = std::max(by0 + 2, std::min(by1 - 2, avgY));
            int guard = 0;
            while (guard++ < bh && inB(ex, ey) && (staticOcc[idxB(ex, ey)] != 0 || pinOwner[idxB(ex, ey)] >= 0 ||
                                                   staticOcc[idxB(ex - 1, ey)] != 0 || pinOwner[idxB(ex - 1, ey)] >= 0)) {
                ey = (ey + 2 <= by1 - 2) ? ey + 2 : by0 + 2 + (extYCursor++ % std::max(1, bh - 4));
            }
            if (!inB(ex, ey) || staticOcc[idxB(ex, ey)] != 0 || pinOwner[idxB(ex, ey)] >= 0) return fallbackDense("ext_pin");
            pinOwner[idxB(ex, ey)] = net.id;
            staticOcc[idxB(ex - 1, ey)] = 3; // reserve tile for display-panel label or hierarchical import port
            net.extX = ex;
            net.extY = ey;
            net.hasExt = true;
        }
        if (io && io->exports.count(net.item) && !net.prodPins.empty()) {
            int avgY = 0;
            for (int pid : net.prodPins) avgY += pins[pid].beltY;
            avgY /= static_cast<int>(net.prodPins.size());
            int ox = maxX + 2;
            int oy = std::max(by0 + 2, std::min(by1 - 2, avgY));
            int guard = 0;
            while (guard++ < bh && inB(ox, oy) && (staticOcc[idxB(ox, oy)] != 0 || pinOwner[idxB(ox, oy)] >= 0 ||
                                                   (inB(ox + 1, oy) && (staticOcc[idxB(ox + 1, oy)] != 0 || pinOwner[idxB(ox + 1, oy)] >= 0)))) {
                oy = (oy + 2 <= by1 - 2) ? oy + 2 : by0 + 2 + (expYCursor++ % std::max(1, bh - 4));
            }
            if (!inB(ox, oy) || staticOcc[idxB(ox, oy)] != 0 || pinOwner[idxB(ox, oy)] >= 0) return fallbackDense("exp_pin");
            pinOwner[idxB(ox, oy)] = net.id;
            if (inB(ox + 1, oy)) staticOcc[idxB(ox + 1, oy)] = 3; // reserve tile for hierarchical export port
            net.expX = ox;
            net.expY = oy;
            net.hasExp = true;
        }
    }

    // ---- 4. 2D Negotiated-Congestion A* (PathFinder) Belt Router ---------------
    // Each net routes a directed belt chain visiting all its unique belt tiles:
    //   [extSource] -> unique(prodPins) -> unique(consPins)
    // Multi-tier belt weaving: an underground hop of tier T may pass over any
    // obstacle or underground belt of a DIFFERENT tier name!
    const int nNets = static_cast<int>(nets.size());
    struct RoutedSplitter { std::string name; int x, y, x2, y2, dir; };
    std::vector<std::vector<RoutedTile>> netRoutes(nNets);
    std::vector<std::vector<RoutedSplitter>> netSplitters(nNets);
    std::vector<std::vector<std::pair<int, int>>> netWaypoints(nNets);
    auto pinFreeDeg = [&](int x, int y, int ni) {
        int deg = 0;
        for (int di = 0; di < 4; ++di) {
            int nx = x + dxOf(kDirs[di]), ny = y + dyOf(kDirs[di]);
            if (inB(nx, ny) && staticOcc[idxB(nx, ny)] == 0 && (pinOwner[idxB(nx, ny)] < 0 || pinOwner[idxB(nx, ny)] == ni))
                ++deg;
        }
        return deg;
    };
    for (int ni = 0; ni < nNets; ++ni) {
        const Net& net = nets[ni];
        std::set<std::pair<int, int>> seen;
        auto addWp = [&](int x, int y) {
            if (seen.insert({x, y}).second) netWaypoints[ni].push_back({x, y});
        };
        if (net.hasExt) addWp(net.extX, net.extY);
        // Leaf-aware nearest-neighbor ordering: start tight prodPins first, defer tight consPins to the end.
        auto appendNearest = [&](const std::vector<int>& plist, bool deferTight) {
            std::vector<std::pair<int, int>> rem;
            for (int pid : plist) rem.push_back({pins[pid].beltX, pins[pid].beltY});
            while (!rem.empty()) {
                int best = 0;
                int bestScore = INT_MAX;
                for (size_t k = 0; k < rem.size(); ++k) {
                    int deg = pinFreeDeg(rem[k].first, rem[k].second, ni);
                    int d = 0;
                    if (!netWaypoints[ni].empty()) {
                        auto [cx, cy] = netWaypoints[ni].back();
                        d = std::abs(rem[k].first - cx) + std::abs(rem[k].second - cy);
                    }
                    int sc = d;
                    if (deferTight && deg <= 2) sc += 200;       // put tight consumer pins last as leaves
                    if (!deferTight && netWaypoints[ni].empty()) sc = deg * 50; // start tightest producer pin first
                    if (sc < bestScore) { bestScore = sc; best = static_cast<int>(k); }
                }
                addWp(rem[best].first, rem[best].second);
                rem.erase(rem.begin() + best);
            }
        };
        bool hasSelfLoop = false;
        {
            std::set<int> prodMacros;
            for (int pid : net.prodPins) prodMacros.insert(pins[pid].macroIdx);
            for (int pid : net.consPins) {
                if (prodMacros.count(pins[pid].macroIdx)) { hasSelfLoop = true; break; }
            }
        }
        if (hasSelfLoop) {
            // Self-loop net (e.g. Biomatter / Kovarex): visit each machine's prodPin then its paired consPin
            // so the belt visits each machine once instead of traversing the factory twice.
            std::map<int, std::vector<int>> consByMacro;
            std::set<int> visitedCons;
            for (int pid : net.consPins) consByMacro[pins[pid].macroIdx].push_back(pid);
            std::vector<int> remProd = net.prodPins;
            while (!remProd.empty()) {
                int best = 0, bestScore = INT_MAX;
                for (size_t k = 0; k < remProd.size(); ++k) {
                    int pid = remProd[k];
                    int deg = pinFreeDeg(pins[pid].beltX, pins[pid].beltY, ni);
                    int d = 0;
                    if (!netWaypoints[ni].empty()) {
                        auto [cx, cy] = netWaypoints[ni].back();
                        d = std::abs(pins[pid].beltX - cx) + std::abs(pins[pid].beltY - cy);
                    }
                    int sc = netWaypoints[ni].empty() ? (deg * 50) : d;
                    if (sc < bestScore) { bestScore = sc; best = static_cast<int>(k); }
                }
                int pid = remProd[best];
                remProd.erase(remProd.begin() + best);
                addWp(pins[pid].beltX, pins[pid].beltY);
                auto it = consByMacro.find(pins[pid].macroIdx);
                if (it != consByMacro.end()) {
                    for (int cpid : it->second) {
                        addWp(pins[cpid].beltX, pins[cpid].beltY);
                        visitedCons.insert(cpid);
                    }
                }
            }
            std::vector<int> remCons;
            for (int pid : net.consPins) if (!visitedCons.count(pid)) remCons.push_back(pid);
            appendNearest(remCons, !net.hasExp);
        } else {
            appendNearest(net.prodPins, false);
            appendNearest(net.consPins, !net.hasExp);
        }
        if (net.hasExp) addWp(net.expX, net.expY);
    }

    // Congestion tables for negotiated-congestion rip-up and reroute.
    const size_t gridSize = static_cast<size_t>(bw) * bh;
    std::vector<int> occCount(gridSize, 0);
    std::vector<int> histCost(gridSize, 0);
    std::vector<int> tileNet(gridSize, -1);       // net owning tile (if occCount == 1)
    std::vector<int> tileUgTier(gridSize, -1);    // tier index of underground belt at tile (-1 if none)
    std::vector<int> tileUgDir(gridSize, -1);     // direction of underground belt at tile
    std::vector<int> fedByNet(gridSize, -1);      // if a belt points into this tile, which net (-2 = multiple)

    auto rebuildBoardMaps = [&](int skipNet) {
        std::fill(occCount.begin(), occCount.end(), 0);
        std::fill(tileNet.begin(), tileNet.end(), -1);
        std::fill(tileUgTier.begin(), tileUgTier.end(), -1);
        std::fill(tileUgDir.begin(), tileUgDir.end(), -1);
        std::fill(fedByNet.begin(), fedByNet.end(), -1);
        for (int ni = 0; ni < nNets; ++ni) {
            if (ni == skipNet) continue;
            for (const auto& rt : netRoutes[ni]) {
                if (!inB(rt.x, rt.y) || rt.ugType == "split_replaced") continue;
                int id = idxB(rt.x, rt.y);
                occCount[id]++;
                tileNet[id] = ni;
                if (!rt.ugType.empty()) {
                    int tIdx = -1;
                    for (size_t ti = 0; ti < tiers.size(); ++ti)
                        if (tiers[ti].underground == rt.name) { tIdx = static_cast<int>(ti); break; }
                    tileUgTier[id] = tIdx;
                    tileUgDir[id] = rt.dir;
                }
                if (rt.ugType != "input") {
                    int fx = rt.x + dxOf(rt.dir), fy = rt.y + dyOf(rt.dir);
                    if (inB(fx, fy)) {
                        int fid = idxB(fx, fy);
                        if (fedByNet[fid] == -1 || fedByNet[fid] == ni) fedByNet[fid] = ni;
                        else fedByNet[fid] = -2;
                    }
                }
            }
            for (const auto& sp : netSplitters[ni]) {
                for (auto [sx, sy] : {std::pair<int,int>{sp.x, sp.y}, std::pair<int,int>{sp.x2, sp.y2}}) {
                    if (!inB(sx, sy)) continue;
                    int id = idxB(sx, sy);
                    occCount[id]++;
                    tileNet[id] = ni;
                    int fx = sx + dxOf(sp.dir), fy = sy + dyOf(sp.dir);
                    if (inB(fx, fy)) {
                        int fid = idxB(fx, fy);
                        if (fedByNet[fid] == -1 || fedByNet[fid] == ni) fedByNet[fid] = ni;
                        else fedByNet[fid] = -2;
                    }
                }
            }
        }
    };

    // Route a single directed segment (sx, sy) -> (gx, gy) for net `ni` using A* with underground hops.
    auto routeSegment = [&](int ni, int iter, int sx, int sy, int gx, int gy,
                            const std::set<std::pair<int, int>>& selfUsed,
                            std::vector<RoutedTile>& outSeg, int& outStartDir, int& outEndDir) -> bool {
        const SynthTier& tier = nets[ni].tier;
        int myTierIdx = 0;
        for (size_t ti = 0; ti < tiers.size(); ++ti)
            if (tiers[ti].belt == tier.belt) myTierIdx = static_cast<int>(ti);

        // Pick an alternate researched tier (>= tier.speed) for belt weaving if needed.
        int weaveTierIdx = -1;
        for (size_t ti = 0; ti < tiers.size(); ++ti)
            if (static_cast<int>(ti) != myTierIdx && tiers[ti].speed + 1e-9 >= tier.speed) { weaveTierIdx = static_cast<int>(ti); break; }

        const int nStates = bw * bh * 8;
        std::vector<int> gCost(nStates, INT_MAX / 4);
        std::vector<int> parentState(nStates, -1);
        std::vector<int> parentHopTier(nStates, -1); // -1 = normal step, >=0 = underground hop of tier idx
        auto sid = [&](int x, int y, int di, int h) { return (((y - by0) * bw + (x - bx0)) * 4 + di) * 2 + h; };

        auto tileHardBlocked = [&](int x, int y, bool allowGoal) {
            if (!inB(x, y)) return true;
            int id = idxB(x, y);
            if (staticOcc[id] != 0) return true;
            if (pinOwner[id] >= 0 && pinOwner[id] != ni) return true;
            if (!allowGoal && selfUsed.count({x, y}) && !(x == sx && y == sy)) return true;
            return false;
        };

        auto stepCost = [&](int x, int y) {
            int id = idxB(x, y);
            int c = 10 + histCost[id] * 16 + occCount[id] * (50 + iter * 80);
            if (fedByNet[id] != -1 && fedByNet[id] != ni) c += 80 + iter * 60;
            if (!(x == gx && y == gy)) {
                bool nearPin = false, nearFluid = false;
                for (int di = 0; di < 4; ++di) {
                    int px = x + dxOf(kDirs[di]), py = y + dyOf(kDirs[di]);
                    if (!inB(px, py)) continue;
                    if ((px == sx && py == sy) || (px == gx && py == gy)) continue;
                    if (pinOwner[idxB(px, py)] >= 0) nearPin = true;
                    if (fluidPinOwner[idxB(px, py)] >= 0) nearFluid = true;
                }
                if (nearPin) c += 35;
                if (nearFluid) c += 60;
            }
            return c;
        };

        using QItem = std::pair<int, int>;
        std::priority_queue<QItem, std::vector<QItem>, std::greater<QItem>> pq;
        for (int di = 0; di < 4; ++di) {
            int s = sid(sx, sy, di, 0);
            gCost[s] = 0;
            int h = 10 * (std::abs(gx - sx) + std::abs(gy - sy));
            pq.push({h, s});
        }

        int bestGoalState = -1;
        int expanded = 0;
        const int kMaxExpand = std::max(40000, bw * bh * 8);

        while (!pq.empty() && expanded < kMaxExpand) {
            auto [f, s] = pq.top();
            pq.pop();
            int isH = s & 1;
            int di = (s >> 1) & 3;
            int cell = s >> 3;
            int x = bx0 + (cell % bw);
            int y = by0 + (cell / bw);
            if (x == gx && y == gy) { bestGoalState = s; break; }
            if (f - 10 * (std::abs(gx - x) + std::abs(gy - y)) > gCost[s]) continue;
            ++expanded;

            int curD = kDirs[di];
            // 1. Normal 1-tile belt step in direction curD (or turning L/R at (x, y)).
            // After landing from an underground hop (isH == 1), must exit straight in curD!
            for (int ndi = 0; ndi < 4; ++ndi) {
                int nd = kDirs[ndi];
                if (isH && nd != curD) continue;
                if (!nets[ni].itemB.empty() && nets[ni].hasExt && x == nets[ni].extX && y == nets[ni].extY && nd != Direction::East) continue;
                if (nd == opposite(curD) && !(x == sx && y == sy)) continue;
                int nx = x + dxOf(nd), ny = y + dyOf(nd);
                bool isGoal = (nx == gx && ny == gy);
                if (tileHardBlocked(nx, ny, isGoal)) continue;
                {
                    bool onPath = false;
                    int p = s;
                    for (int st = 0; st < 32 && p >= 0; ++st, p = parentState[p]) {
                        int pc = p >> 3;
                        int px = bx0 + (pc % bw), py = by0 + (pc / bw);
                        if (px == nx && py == ny) { onPath = true; break; }
                    }
                    if (onPath) continue;
                }
                // Do not let a belt feed into another net's occupied tile if avoidable.
                int turnPen = (nd == curD) ? 0 : 4;
                int ng = gCost[s] + stepCost(nx, ny) + turnPen;
                int ns = sid(nx, ny, ndi, 0);
                if (ng < gCost[ns]) {
                    gCost[ns] = ng;
                    parentState[ns] = s;
                    parentHopTier[ns] = -1;
                    int h = 10 * (std::abs(gx - nx) + std::abs(gy - ny));
                    pq.push({ng + h, ns});
                }
            }

            // 2. Underground hop starting from (x, y) in direction curD (cannot start on a drop/pickup pin or right after another underground hop).
            if (!isH && !(x == sx && y == sy) && !pinIsDrop[idxB(x, y)] && pinOwner[idxB(x, y)] != ni) {
                int tryTiers[2] = {myTierIdx, weaveTierIdx};
                for (int ti : tryTiers) {
                    if (ti < 0) continue;
                    const SynthTier& ut = tiers[ti];
                    for (int k = 2; k <= ut.ugMax; ++k) {
                        int ex = x + k * dxOf(curD), ey = y + k * dyOf(curD);
                        if (!inB(ex, ey)) break;
                        // Check intermediate tile (k-1) for same-tier underground interference (belt weaving allowed for different tiers!).
                        int mx = x + (k - 1) * dxOf(curD), my = y + (k - 1) * dyOf(curD);
                        int mid = idxB(mx, my);
                        if (tileUgTier[mid] == ti && (tileUgDir[mid] == curD || tileUgDir[mid] == opposite(curD))) break;
                        // Cannot land directly on goal pin (must land at least 1 tile before goal so goal is a surface belt).
                        if (ex == gx && ey == gy) continue;
                        if (tileHardBlocked(ex, ey, false)) continue;
                        if (pinOwner[idxB(ex, ey)] == ni) continue;
                        int ugPen = 24 + (ti != myTierIdx ? 15 : 0);
                        int ng = gCost[s] + stepCost(ex, ey) + ugPen;
                        int ns = sid(ex, ey, di, 1);
                        if (ng < gCost[ns]) {
                            gCost[ns] = ng;
                            parentState[ns] = s;
                            parentHopTier[ns] = ti;
                            int h = 10 * (std::abs(gx - ex) + std::abs(gy - ey));
                            pq.push({ng + h, ns});
                        }
                    }
                }
            }
        }

        if (bestGoalState < 0) return false;

        // Reconstruct path from bestGoalState back to (sx, sy).
        struct Step { int x, y, dir, hopTier; };
        std::vector<Step> rev;
        int cur = bestGoalState;
        while (cur >= 0) {
            int di = (cur >> 1) & 3;
            int cell = cur >> 3;
            int x = bx0 + (cell % bw);
            int y = by0 + (cell / bw);
            rev.push_back({x, y, kDirs[di], parentHopTier[cur]});
            cur = parentState[cur];
        }
        std::reverse(rev.begin(), rev.end());
        if (rev.size() < 2) return false;

        outStartDir = rev[1].dir;
        outEndDir = rev.back().dir;
        for (size_t i = 0; i < rev.size(); ++i) {
            bool isStart = (i == 0);
            bool isEnd = (i + 1 == rev.size());
            int tileDir = isEnd ? rev[i].dir : rev[i + 1].dir;
            int nextHop = isEnd ? -1 : rev[i + 1].hopTier;
            int prevHop = rev[i].hopTier;
            RoutedTile rt;
            rt.x = rev[i].x;
            rt.y = rev[i].y;
            rt.dir = tileDir;
            rt.isPin = isStart || isEnd;
            if (nextHop >= 0) {
                rt.name = tiers[nextHop].underground;
                rt.ugType = "input";
                rt.dir = rev[i + 1].dir;
            } else if (prevHop >= 0) {
                rt.name = tiers[prevHop].underground;
                rt.ugType = "output";
                rt.dir = rev[i].dir;
            } else {
                rt.name = tier.belt;
            }
            outSeg.push_back(rt);
        }
        return true;
    };

    // Helper: pick a safe non-leaking facing direction for the terminal tile of a net.
    auto safeTerminalDir = [&](int ni, int x, int y, int prefDir) {
        int order[4] = {prefDir, turnR(prefDir), turnL(prefDir), opposite(prefDir)};
        for (int d : order) {
            int fx = x + dxOf(d), fy = y + dyOf(d);
            if (!inB(fx, fy)) return d;
            int fid = idxB(fx, fy);
            if (staticOcc[fid] == 1) return d; // pointing into a machine wall is completely safe
            if (occCount[fid] == 0 && (pinOwner[fid] < 0 || pinOwner[fid] == ni)) return d;
        }
        return prefDir;
    };

    // Route all nets with negotiated-congestion rip-up and reroute.
    bool routedAll = false;
    constexpr int kMaxRipup = 25;
    for (int iter = 0; iter < kMaxRipup && elapsed() < maxSeconds; ++iter) {
        bool allBuilt = true;
        for (int nStep = 0; nStep < nNets; ++nStep) {
            int ni = (nStep + iter * 3) % nNets;
            const auto& wps = netWaypoints[ni];
            if (wps.empty()) continue;
            if (wps.size() == 1) {
                // Single-pin net (e.g. unconsumed final product stub): one surface belt tile.
                rebuildBoardMaps(ni);
                int d = safeTerminalDir(ni, wps[0].first, wps[0].second, Direction::East);
                netRoutes[ni] = {{nets[ni].tier.belt, wps[0].first, wps[0].second, d, "", true}};
                continue;
            }
            rebuildBoardMaps(ni);
            std::vector<RoutedTile> fullRoute;
            std::vector<RoutedSplitter> curSplitters;
            std::set<std::pair<int, int>> selfUsed;
            const size_t prodEndIdx = (nets[ni].hasExt ? 1 : 0) + nets[ni].prodPins.size();
            bool ok = true;
            for (size_t wi = 0; wi + 1 < wps.size(); ++wi) {
                std::vector<RoutedTile> seg;
                int sDir = 0, eDir = 0;
                bool branched = false;
                if (!routeSegment(ni, iter, wps[wi].first, wps[wi].second, wps[wi + 1].first, wps[wi + 1].second,
                                  selfUsed, seg, sDir, eDir)) {
                    // Steiner splitter fallback: if chaining from wps[wi] is boxed in (consumer segment),
                    // branch with a 1x2 splitter from a free straight tile earlier in fullRoute!
                    if (wi + 1 >= prodEndIdx && !fullRoute.empty()) {
                        for (size_t ri = 1; ri + 1 < fullRoute.size() && !branched; ++ri) {
                            const RoutedTile& rt = fullRoute[ri];
                            if (!rt.ugType.empty() || rt.isPin) continue;
                            if (fullRoute[ri - 1].ugType == "input" || fullRoute[ri - 1].dir != rt.dir) continue;
                            int perps[2] = {
                                (rt.dir == Direction::East || rt.dir == Direction::West) ? Direction::South : Direction::East,
                                (rt.dir == Direction::East || rt.dir == Direction::West) ? Direction::North : Direction::West
                            };
                            for (int perpDir : perps) {
                                int sx2 = rt.x + dxOf(perpDir), sy2 = rt.y + dyOf(perpDir);
                                int ox = sx2 + dxOf(rt.dir), oy = sy2 + dyOf(rt.dir);
                                if (!inB(sx2, sy2) || !inB(ox, oy)) continue;
                                if (staticOcc[idxB(sx2, sy2)] != 0 || pinOwner[idxB(sx2, sy2)] >= 0 || selfUsed.count({sx2, sy2})) continue;
                                if (staticOcc[idxB(ox, oy)] != 0 || (pinOwner[idxB(ox, oy)] >= 0 && pinOwner[idxB(ox, oy)] != ni) || selfUsed.count({ox, oy})) continue;
                                std::set<std::pair<int, int>> tmpUsed = selfUsed;
                                tmpUsed.insert({sx2, sy2});
                                seg.clear();
                                if (routeSegment(ni, iter, ox, oy, wps[wi + 1].first, wps[wi + 1].second, tmpUsed, seg, sDir, eDir)) {
                                    std::string splName = nets[ni].tier.belt;
                                    size_t p = splName.find("transport-belt");
                                    if (p != std::string::npos) splName.replace(p, std::string("transport-belt").size(), "splitter");
                                    curSplitters.push_back({splName, rt.x, rt.y, sx2, sy2, rt.dir});
                                    fullRoute[ri].ugType = "split_replaced";
                                    selfUsed.insert({sx2, sy2});
                                    if (!fullRoute.empty() && fullRoute.back().ugType.empty()) {
                                        fullRoute.back().dir = safeTerminalDir(ni, fullRoute.back().x, fullRoute.back().y, fullRoute.back().dir);
                                    }
                                    branched = true;
                                    break;
                                }
                            }
                        }
                    }
                    if (!branched) {
                    if (synthDbg) {
                        std::cerr << "SYNTH_SEG_FAIL iter=" << iter << " net=" << nets[ni].item
                                  << " (" << wps[wi].first << "," << wps[wi].second << ")->("
                                  << wps[wi + 1].first << "," << wps[wi + 1].second << ") bw=" << bw << " bh=" << bh << "\n";
                        for (int py = wps[wi].second - 4; py <= wps[wi].second + 4; ++py) {
                            for (int px = wps[wi].first - 4; px <= wps[wi + 1].first + 4; ++px) {
                                if (px == wps[wi].first && py == wps[wi].second) std::cerr << 'S';
                                else if (px == wps[wi + 1].first && py == wps[wi + 1].second) std::cerr << 'G';
                                else if (!inB(px, py)) std::cerr << '#';
                                else if (staticOcc[idxB(px, py)] == 1) std::cerr << 'M';
                                else if (staticOcc[idxB(px, py)] == 2) std::cerr << 'I';
                                else if (staticOcc[idxB(px, py)] == 4) std::cerr << 'F';
                                else if (selfUsed.count({px, py})) std::cerr << '*';
                                else if (pinOwner[idxB(px, py)] >= 0) std::cerr << 'P';
                                else std::cerr << '.';
                            }
                            std::cerr << '\n';
                        }
                    }
                    ok = false;
                    break;
                    }
                }
                if (wi > 0 && !branched && !fullRoute.empty()) {
                    // Merge junction tile: update previous segment's last tile direction to match next segment's start.
                    fullRoute.back().dir = seg.front().dir;
                    if (!seg.front().ugType.empty()) {
                        fullRoute.back().name = seg.front().name;
                        fullRoute.back().ugType = seg.front().ugType;
                    }
                    for (size_t k = 1; k < seg.size(); ++k) {
                        fullRoute.push_back(seg[k]);
                        selfUsed.insert({seg[k].x, seg[k].y});
                    }
                } else {
                    for (const auto& rt : seg) {
                        fullRoute.push_back(rt);
                        selfUsed.insert({rt.x, rt.y});
                    }
                }
            }
            if (!ok) { allBuilt = false; break; }
            if (!fullRoute.empty() && fullRoute.back().ugType.empty()) {
                fullRoute.back().dir = nets[ni].hasExp ? Direction::East
                                     : safeTerminalDir(ni, fullRoute.back().x, fullRoute.back().y, fullRoute.back().dir);
            }
            netRoutes[ni] = std::move(fullRoute);
            netSplitters[ni] = std::move(curSplitters);
        }
        if (!allBuilt) break;

        // Check for any tile overlaps, cross-net belt feeding, or same-tier underground interference.
        rebuildBoardMaps(-1);
        int conflicts = 0;
        for (int ni = 0; ni < nNets; ++ni) {
            const auto& route = netRoutes[ni];
            for (size_t ri = 0; ri < route.size(); ++ri) {
                const auto& rt = route[ri];
                if (rt.ugType == "split_replaced") continue;
                int id = idxB(rt.x, rt.y);
                if (occCount[id] > 1) {
                    histCost[id] += 5;
                    ++conflicts;
                }
                if (rt.ugType != "input") {
                    int fx = rt.x + dxOf(rt.dir), fy = rt.y + dyOf(rt.dir);
                    if (inB(fx, fy)) {
                        int fid = idxB(fx, fy);
                        if (occCount[fid] > 0 && tileNet[fid] != ni) {
                            histCost[id] += 5;
                            histCost[fid] += 5;
                            ++conflicts;
                        }
                    }
                }
                // Check same-tier underground interference across every underground hop span.
                if (rt.ugType == "input" && ri + 1 < route.size() && route[ri + 1].ugType == "output") {
                    const auto& outRt = route[ri + 1];
                    int myTier = -1;
                    for (size_t ti = 0; ti < tiers.size(); ++ti)
                        if (tiers[ti].underground == rt.name) myTier = static_cast<int>(ti);
                    int dx = dxOf(rt.dir), dy = dyOf(rt.dir);
                    int dist = std::abs(outRt.x - rt.x) + std::abs(outRt.y - rt.y);
                    for (int k = 1; k < dist; ++k) {
                        int mx = rt.x + k * dx, my = rt.y + k * dy;
                        if (!inB(mx, my)) continue;
                        int mid = idxB(mx, my);
                        if (tileUgTier[mid] == myTier && (tileUgDir[mid] == rt.dir || tileUgDir[mid] == opposite(rt.dir))) {
                            histCost[id] += 8;
                            histCost[mid] += 8;
                            ++conflicts;
                        }
                    }
                }
            }
        }
        if (synthDbg) std::cerr << "SYNTH_ITER " << iter << " conflicts=" << conflicts << " elapsed=" << elapsed() << "s\n";
        if (conflicts == 0) { routedAll = true; break; }
    }

    if (!routedAll) return fallbackDense("routedAll_false");

    // Fast exact belt-reachability self-check (mirrors validate_layout.py):
    // guarantees zero broken underground chains or cross-net leaks.
    {
        std::map<std::pair<int, int>, const RoutedTile*> beltAt;
        std::map<std::pair<int, int>, const RoutedSplitter*> splAt;
        std::map<std::pair<int, int>, int> ownerAt;
        for (int ni = 0; ni < nNets; ++ni) {
            for (const auto& rt : netRoutes[ni]) {
                if (rt.ugType == "split_replaced") continue;
                if (beltAt.count({rt.x, rt.y}) || splAt.count({rt.x, rt.y})) return fallbackDense("belt_overlap");
                beltAt[{rt.x, rt.y}] = &rt;
                ownerAt[{rt.x, rt.y}] = ni;
            }
            for (const auto& sp : netSplitters[ni]) {
                for (auto pt : {std::pair<int,int>{sp.x, sp.y}, std::pair<int,int>{sp.x2, sp.y2}}) {
                    if (beltAt.count(pt) || splAt.count(pt)) return fallbackDense("belt_overlap");
                    splAt[pt] = &sp;
                    ownerAt[pt] = ni;
                }
            }
        }
        auto ugMaxOf = [&](const std::string& nm) {
            for (const auto& t : tiers) if (t.underground == nm) return t.ugMax;
            return 5;
        };
        for (int ni = 0; ni < nNets; ++ni) {
            if (netWaypoints[ni].empty() || nets[ni].consPins.empty()) continue;
            std::set<std::pair<int, int>> vis;
            std::queue<std::pair<int, int>> q;
            q.push(netWaypoints[ni].front());
            while (!q.empty()) {
                auto cur = q.front(); q.pop();
                if (!vis.insert(cur).second) continue;
                auto sit = splAt.find(cur);
                if (sit != splAt.end()) {
                    if (ownerAt[cur] != ni) return fallbackDense("cross_net_leak");
                    const RoutedSplitter* sp = sit->second;
                    int dx = dxOf(sp->dir), dy = dyOf(sp->dir);
                    for (auto pt : {std::pair<int,int>{sp->x, sp->y}, std::pair<int,int>{sp->x2, sp->y2}}) {
                        std::pair<int, int> nxt = {pt.first + dx, pt.second + dy};
                        if (beltAt.count(nxt) || splAt.count(nxt)) q.push(nxt);
                    }
                    continue;
                }
                auto it = beltAt.find(cur);
                if (it == beltAt.end()) continue;
                const RoutedTile* rt = it->second;
                if (ownerAt[cur] != ni) return fallbackDense("cross_net_leak"); // cross-net leak!
                int dx = dxOf(rt->dir), dy = dyOf(rt->dir);
                if (rt->ugType == "input") {
                    int lim = ugMaxOf(rt->name);
                    for (int k = 1; k <= lim; ++k) {
                        std::pair<int, int> nxt = {cur.first + k * dx, cur.second + k * dy};
                        auto nit = beltAt.find(nxt);
                        if (nit != beltAt.end() && nit->second->name == rt->name && nit->second->dir == rt->dir) {
                            if (nit->second->ugType == "output") q.push(nxt);
                            break;
                        }
                    }
                } else {
                    std::pair<int, int> nxt = {cur.first + dx, cur.second + dy};
                    auto nit = beltAt.find(nxt);
                    if (nit != beltAt.end()) {
                        const RoutedTile* nt = nit->second;
                        if (nt->ugType.empty() || (nt->ugType == "input" && nt->dir == rt->dir)) q.push(nxt);
                    } else if (splAt.count(nxt)) {
                        q.push(nxt);
                    }
                }
            }
            for (int pid : nets[ni].consPins)
                if (!vis.count({pins[pid].beltX, pins[pid].beltY})) return fallbackDense("belt_reach_fail");
        }
    }

    // ---- 4b. Milestone B: 2D Fluid Pipe Routing (with pipe-to-ground hops) -----
    struct RoutedPipe { std::string name; int x, y, dir; };
    std::vector<std::vector<RoutedPipe>> fluidRoutes(fluidNets.size());
    if (!fluidNets.empty()) {
        const PipeNames pipes = pipesFor(settings.surface);
        // Mark all placed belts as occupied for pipe routing (pipes can hop over them with pipe-to-ground!).
        std::vector<unsigned char> pipeOcc = staticOcc;
        for (int ni = 0; ni < nNets; ++ni) {
            for (const auto& rt : netRoutes[ni])
                if (rt.ugType != "split_replaced" && inB(rt.x, rt.y)) pipeOcc[idxB(rt.x, rt.y)] = 5;
            for (const auto& sp : netSplitters[ni]) {
                if (inB(sp.x, sp.y)) pipeOcc[idxB(sp.x, sp.y)] = 5;
                if (inB(sp.x2, sp.y2)) pipeOcc[idxB(sp.x2, sp.y2)] = 5;
            }
        }

        // Assign external fluid sources on the West edge.
        for (auto& fn : fluidNets) {
            if (fn.external && !fn.sinks.empty()) {
                int avgY = 0;
                for (const auto& s : fn.sinks) avgY += s.second;
                avgY /= static_cast<int>(fn.sinks.size());
                int ex = -3, ey = std::max(by0 + 2, std::min(by1 - 2, avgY));
                int guard = 0;
                while (guard++ < bh && (!inB(ex, ey) || pipeOcc[idxB(ex, ey)] != 0 || pipeOcc[idxB(ex - 1, ey)] != 0 ||
                                        (inB(ex, ey - 1) && fluidPinOwner[idxB(ex, ey - 1)] >= 0) ||
                                        (inB(ex, ey + 1) && fluidPinOwner[idxB(ex, ey + 1)] >= 0))) {
                    ey = (ey + 2 <= by1 - 2) ? ey + 2 : by0 + 2 + (extYCursor++ % std::max(1, bh - 4));
                }
                if (!inB(ex, ey) || pipeOcc[idxB(ex, ey)] != 0) return fallbackDense();
                fn.extX = ex; fn.extY = ey; fn.hasExt = true;
                fn.sources.push_back({ex, ey});
                pipeOcc[idxB(ex, ey)] = 4;
                if (!io || !io->imports.count(fn.fluid)) pipeOcc[idxB(ex - 1, ey)] = 3;
                fluidPinOwner[idxB(ex, ey)] = fn.id;
            }
            if (io && io->exports.count(fn.fluid) && !fn.sources.empty()) {
                int avgY = 0;
                for (const auto& s : fn.sources) avgY += s.second;
                avgY /= static_cast<int>(fn.sources.size());
                int ox = std::max(maxX + 2, bx1 - 3), oy = std::max(by0 + 2, std::min(by1 - 2, avgY));
                int guard = 0;
                while (guard++ < bh && (!inB(ox, oy) || pipeOcc[idxB(ox, oy)] != 0 ||
                                        (inB(ox, oy - 1) && fluidPinOwner[idxB(ox, oy - 1)] >= 0) ||
                                        (inB(ox, oy + 1) && fluidPinOwner[idxB(ox, oy + 1)] >= 0))) {
                    oy = (oy + 2 <= by1 - 2) ? oy + 2 : by0 + 2 + (expYCursor++ % std::max(1, bh - 4));
                }
                if (!inB(ox, oy) || pipeOcc[idxB(ox, oy)] != 0) return fallbackDense("fluid_exp_pin");
                fn.expX = ox; fn.expY = oy; fn.hasExp = true;
                fn.sinks.push_back({ox, oy});
                pipeOcc[idxB(ox, oy)] = 4;
                if (inB(ox + 1, oy)) {
                    pipeOcc[idxB(ox + 1, oy)] = 3;
                    staticOcc[idxB(ox + 1, oy)] = 3;
                }
                if (inB(ox + 2, oy)) {
                    pipeOcc[idxB(ox + 2, oy)] = 3;
                    staticOcc[idxB(ox + 2, oy)] = 3;
                }
                fluidPinOwner[idxB(ox, oy)] = fn.id;
            }
        }

        std::vector<int> tileFluid(gridSize, -1);     // fluidNet id owning this surface pipe/ptg
        std::vector<int> ptgDirAt(gridSize, -1);      // direction of ptg at tile (-1 if none)
        std::vector<int> ptgTunnel[2] = {std::vector<int>(gridSize, -1), std::vector<int>(gridSize, -1)}; // 0=H, 1=V
        auto pipeSafeAt = [&](int fid, int x, int y) {
            if (!inB(x, y)) return false;
            int id = idxB(x, y);
            if (pipeForbidden[id]) return false;
            if (pipeOcc[id] != 0 && !(pipeOcc[id] == 4 && fluidPinOwner[id] == fid)) return false;
            if (tileFluid[id] >= 0 && tileFluid[id] != fid) return false;
            // Must not orthogonally touch a different fluid's surface pipe!
            for (int di = 0; di < 4; ++di) {
                int nx = x + dxOf(kDirs[di]), ny = y + dyOf(kDirs[di]);
                if (!inB(nx, ny)) continue;
                int nid = idxB(nx, ny);
                if (fluidPinOwner[nid] >= 0 && fluidPinOwner[nid] != fid) return false;
                if (tileFluid[nid] >= 0 && tileFluid[nid] != fid) {
                    // Only safe if the neighbour is a ptg not opening toward (x, y).
                    if (ptgDirAt[nid] < 0 || ptgDirAt[nid] == opposite(kDirs[di])) return false;
                }
            }
            return true;
        };

        for (auto& fn : fluidNets) {
            std::vector<std::pair<int, int>> terms;
            for (const auto& s : fn.sources) terms.push_back(s);
            for (const auto& t : fn.sinks) terms.push_back(t);
            if (terms.empty()) continue;

            std::set<std::pair<int, int>> treeTiles;
            auto addPipe = [&](int x, int y, const std::string& nm, int d) {
                int id = idxB(x, y);
                if (treeTiles.insert({x, y}).second) {
                    fluidRoutes[fn.id].push_back({nm, x, y, d});
                    tileFluid[id] = fn.id;
                    if (nm == pipes.toGround) ptgDirAt[id] = d;
                    pipeOcc[id] = 4;
                }
            };
            addPipe(terms[0].first, terms[0].second, pipes.pipe, Direction::North);

            for (size_t ti = 1; ti < terms.size(); ++ti) {
                auto [gx, gy] = terms[ti];
                if (treeTiles.count({gx, gy})) continue;

                // 4-neighbor A* from any tile in treeTiles to (gx, gy), with pipe-to-ground hops.
                // State = id * 5 + ds (ds == 0: surface pipe; ds == 1..4: landed from ptg hop in kDirs[ds-1]).
                std::vector<int> gCost(gridSize * 5, INT_MAX / 4);
                std::vector<int> parent(gridSize * 5, -1);
                using QItem = std::pair<int, int>;
                std::priority_queue<QItem, std::vector<QItem>, std::greater<QItem>> pq;
                for (const auto& [tx, ty] : treeTiles) {
                    int id = idxB(tx, ty);
                    // Only branch from surface pipes (not ptg ends unless opening).
                    if (ptgDirAt[id] >= 0) continue;
                    int st = id * 5;
                    gCost[st] = 0;
                    pq.push({10 * (std::abs(gx - tx) + std::abs(gy - ty)), st});
                }

                int goalSt = idxB(gx, gy) * 5;
                bool found = false;
                int exp = 0;
                while (!pq.empty() && exp < 100000) {
                    auto [f, st] = pq.top(); pq.pop();
                    if (st == goalSt) { found = true; break; }
                    int id = st / 5, ds = st % 5;
                    int x = bx0 + (id % bw), y = by0 + (id / bw);
                    if (f - 10 * (std::abs(gx - x) + std::abs(gy - y)) > gCost[st]) continue;
                    ++exp;

                    // 1-tile surface pipe step (after landing from a ptg hop, must exit straight in kDirs[ds-1]!)
                    for (int di = 0; di < 4; ++di) {
                        int d = kDirs[di];
                        if (ds > 0 && d != kDirs[ds - 1]) continue;
                        int nx = x + dxOf(d), ny = y + dyOf(d);
                        if (!pipeSafeAt(fn.id, nx, ny)) continue;
                        {
                            bool onPath = false;
                            int p = st;
                            for (int s = 0; s < 24 && p >= 0; ++s, p = parent[p]) {
                                int pid2 = p / 5;
                                if (bx0 + (pid2 % bw) == nx && by0 + (pid2 / bw) == ny) { onPath = true; break; }
                            }
                            if (onPath) continue;
                        }
                        int nst = idxB(nx, ny) * 5;
                        int ng = gCost[st] + 10;
                        if (ng < gCost[nst]) {
                            gCost[nst] = ng;
                            parent[nst] = st;
                            pq.push({ng + 10 * (std::abs(gx - nx) + std::abs(gy - ny)), nst});
                        }
                    }
                    // pipe-to-ground hop: straight along entry direction (never on a terminal, fluid port, or after another ptg)
                    if (!treeTiles.count({x, y}) && fluidPinOwner[id] < 0 && ds == 0 && parent[st] >= 0) {
                        int pid = parent[st] / 5;
                        int px = bx0 + (pid % bw), py = by0 + (pid / bw);
                        int entryDx = x - px, entryDy = y - py;
                        int d = entryDx == 1 ? Direction::East : entryDx == -1 ? Direction::West
                              : entryDy == 1 ? Direction::South : entryDy == -1 ? Direction::North : -1;
                        if (d >= 0) {
                            int dIdx = dirIndex(d);
                            int axis = (d == Direction::East || d == Direction::West) ? 0 : 1;
                            if (ptgTunnel[axis][id] < 0)
                            for (int k = 2; k <= pipes.toGroundMax; ++k) {
                                int ex = x + k * dxOf(d), ey = y + k * dyOf(d);
                                if (!inB(ex, ey)) break;
                                int mx = x + (k - 1) * dxOf(d), my = y + (k - 1) * dyOf(d);
                                int mid = idxB(mx, my);
                                if (ptgTunnel[axis][mid] >= 0 || (ptgDirAt[mid] >= 0 && (ptgDirAt[mid] == d || ptgDirAt[mid] == opposite(d)))) break;
                                if (ex == gx && ey == gy || fluidPinOwner[idxB(ex, ey)] >= 0) continue; // keep terminals & fluid ports as surface pipes
                                if (!pipeSafeAt(fn.id, ex, ey)) continue;
                                if (ptgTunnel[axis][idxB(ex, ey)] >= 0) continue;
                                {
                                    bool onPath = false;
                                    int p = st;
                                    for (int s = 0; s < 24 && p >= 0; ++s, p = parent[p]) {
                                        int pid2 = p / 5;
                                        if (bx0 + (pid2 % bw) == ex && by0 + (pid2 / bw) == ey) { onPath = true; break; }
                                    }
                                    if (onPath) continue;
                                }
                                int est = idxB(ex, ey) * 5 + (dIdx + 1);
                                int ng = gCost[st] + 10 * k + 18;
                                if (ng < gCost[est]) {
                                    gCost[est] = ng;
                                    parent[est] = st;
                                    pq.push({ng + 10 * (std::abs(gx - ex) + std::abs(gy - ey)), est});
                                }
                            }
                        }
                    }
                }
                if (!found) return fallbackDense("fluid_route_fail");

                // Reconstruct fluid path
                std::vector<int> path;
                for (int cur = goalSt; cur >= 0; cur = parent[cur]) path.push_back(cur);
                std::reverse(path.begin(), path.end());
                for (size_t k = 1; k < path.size(); ++k) {
                    int id = path[k] / 5, ds = path[k] % 5;
                    int pid = path[k - 1] / 5;
                    int x = bx0 + (id % bw), y = by0 + (id / bw);
                    int px = bx0 + (pid % bw), py = by0 + (pid / bw);
                    if (ds > 0) {
                        int d = kDirs[ds - 1];
                        // Replace start tile (px, py) with ptg pointing back (opposite(d))
                        for (auto& rp : fluidRoutes[fn.id])
                            if (rp.x == px && rp.y == py) { rp.name = pipes.toGround; rp.dir = opposite(d); ptgDirAt[pid] = opposite(d); }
                        addPipe(x, y, pipes.toGround, d); // end ptg opens forward in direction d
                        int axis = (d == Direction::East || d == Direction::West) ? 0 : 1;
                        int sdx = (x > px) ? 1 : (x < px ? -1 : 0);
                        int sdy = (y > py) ? 1 : (y < py ? -1 : 0);
                        for (int tx = px, ty = py; ; tx += sdx, ty += sdy) {
                            ptgTunnel[axis][idxB(tx, ty)] = fn.id;
                            if (tx == x && ty == y) break;
                        }
                    } else {
                        addPipe(x, y, pipes.pipe, Direction::North);
                    }
                }
            }
        }
    }

    // ---- 5. Emit Entities, Connections, and finishLayout -----------------------
    LayoutInfo info;
    info.products = lineProducts(stages);
    for (const auto& st : stages) {
        if (!st.modules.modules.empty() || !st.modules.beacon.empty())
            info.stageModules[st.recipeId] = st.modules;
        StageLayoutInfo sli;
        auto rit = m_recipes.find(st.recipeId);
        if (rit != m_recipes.end()) {
            sli.machinesNeeded = computeStageMachines(st, rit->second, machineSelections, settings, sli.machine);
            info.stages.push_back(sli);
        }
    }

    auto emit = [&](const BlueprintEntity& e, int tx, int ty, int tw, int th) {
        BlueprintEntity copy = e;
        copy.entity_number = static_cast<int>(info.entities.size()) + 1;
        info.entities.push_back(std::move(copy));
        info.footprints.push_back({tx, ty, tw, th});
    };

    // Machines
    for (const auto& m : macros) {
        BlueprintEntity e;
        e.name = m.machine.blueprintName;
        e.x = m.x + m.w / 2.0;
        e.y = m.y + m.h / 2.0;
        e.direction = m.dir;
        e.recipe = m.stage->recipeId;
        e.items = m.modItems;
        emit(e, m.x, m.y, m.w, m.h);
    }

    // Pinned Beacons (Milestone C)
    for (const auto& pb : activeBeacons) {
        BlueprintEntity e;
        e.name = pb.bi.blueprintName;
        e.x = pb.x + pb.w / 2.0;
        e.y = pb.y + pb.h / 2.0;
        e.direction = Direction::North;
        e.items = pb.mods;
        emit(e, pb.x, pb.y, pb.w, pb.h);
    }

    // Direct inserters
    for (size_t i = 0; i < placedIns.size(); ++i)
        emit(placedIns[i], placedInsFp[i][0], placedInsFp[i][1], placedInsFp[i][2], placedInsFp[i][3]);

    // Belt inserters
    for (const auto& pin : pins) {
        BlueprintEntity e;
        e.name = pin.insName;
        e.x = pin.insX + 0.5;
        e.y = pin.insY + 0.5;
        e.direction = pin.insDir;
        emit(e, pin.insX, pin.insY, 1, 1);
    }

    // Routed belts, undergrounds, external display panels, and LayoutConnections
    for (int ni = 0; ni < nNets; ++ni) {
        const Net& net = nets[ni];
        for (const auto& rt : netRoutes[ni]) {
            if (rt.ugType == "split_replaced") continue;
            BlueprintEntity e;
            e.name = rt.name;
            e.x = rt.x + 0.5;
            e.y = rt.y + 0.5;
            e.direction = rt.dir;
            e.undergroundType = rt.ugType;
            emit(e, rt.x, rt.y, 1, 1);
        }
        for (const auto& sp : netSplitters[ni]) {
            BlueprintEntity e;
            e.name = sp.name;
            e.x = (sp.x + sp.x2) / 2.0 + 0.5;
            e.y = (sp.y + sp.y2) / 2.0 + 0.5;
            e.direction = sp.dir;
            emit(e, std::min(sp.x, sp.x2), std::min(sp.y, sp.y2), sp.x == sp.x2 ? 1 : 2, sp.y == sp.y2 ? 1 : 2);
        }
        if (net.hasExt && !net.itemB.empty()) {
            // Emit T-merge feeder belts (North -> South, South -> North) + labels + LayoutMerge
            auto emitFeeder = [&](int fx, int fy, int fdir, const std::string& it, double rate) {
                BlueprintEntity fb;
                fb.name = net.tier.belt; fb.x = fx + 0.5; fb.y = fy + 0.5; fb.direction = fdir;
                emit(fb, fx, fy, 1, 1);
                BlueprintEntity lbl;
                lbl.name = "display-panel"; lbl.x = (fx - 1) + 0.5; lbl.y = fy + 0.5; lbl.direction = Direction::North;
                char buf[64];
                snprintf(buf, sizeof(buf), "%s %.1f/s", getItemName(it).c_str(), rate);
                lbl.text = buf; lbl.iconName = stripPrefix(it); lbl.iconType = "item";
                emit(lbl, fx - 1, fy, 1, 1);
            };
            emitFeeder(net.extX, net.extY - 1, Direction::South, net.item, net.rateA);
            emitFeeder(net.extX, net.extY + 1, Direction::North, net.itemB, net.rateB);
            info.merges.push_back({{net.extX, net.extY}, net.item, net.itemB});
        } else if (net.hasExt) {
            if (io && io->imports.count(net.item)) {
                info.ports.push_back({net.item, false, true, net.extX - 1, net.extY, net.tier.belt, net.tier.underground});
            } else {
                BlueprintEntity lbl;
                lbl.name = "display-panel";
                lbl.x = (net.extX - 1) + 0.5;
                lbl.y = net.extY + 0.5;
                lbl.direction = Direction::North;
                char buf[64];
                snprintf(buf, sizeof(buf), "%s %.1f/s", getItemName(net.item).c_str(), net.totalRate);
                lbl.text = buf;
                lbl.iconName = stripPrefix(net.item);
                lbl.iconType = "item";
                emit(lbl, net.extX - 1, net.extY, 1, 1);
            }
        }
        if (net.hasExp) {
            info.ports.push_back({net.item, false, false, net.expX + 1, net.expY, net.tier.belt, net.tier.underground});
        }
        if (!net.itemB.empty() && net.hasExt) {
            LayoutConnection cA{net.item, true, {net.extX, net.extY - 1}, {}};
            for (int pid : net.consPinsA) cA.to.push_back({pins[pid].beltX, pins[pid].beltY});
            info.connections.push_back(std::move(cA));
            LayoutConnection cB{net.itemB, true, {net.extX, net.extY + 1}, {}};
            for (int pid : net.consPinsB) cB.to.push_back({pins[pid].beltX, pins[pid].beltY});
            info.connections.push_back(std::move(cB));
        } else if (!netWaypoints[ni].empty() && (!net.consPins.empty() || net.hasExt || net.hasExp)) {
            LayoutConnection conn;
            conn.itemId = net.item;
            conn.external = net.external;
            conn.from = netWaypoints[ni].front();
            for (int pid : net.consPins) conn.to.push_back({pins[pid].beltX, pins[pid].beltY});
            if (net.hasExp) conn.to.push_back({net.expX, net.expY});
            info.connections.push_back(std::move(conn));
        }
    }

    // Routed fluid pipes, labels, and fluid connections (Milestone B)
    for (size_t fi = 0; fi < fluidNets.size(); ++fi) {
        const FluidNet& fn = fluidNets[fi];
        for (const auto& rp : fluidRoutes[fi]) {
            BlueprintEntity e;
            e.name = rp.name;
            e.x = rp.x + 0.5;
            e.y = rp.y + 0.5;
            e.direction = rp.dir;
            emit(e, rp.x, rp.y, 1, 1);
        }
        if (fn.hasExt) {
            if (io && io->imports.count(fn.fluid)) {
                info.ports.push_back({fn.fluid, true, true, fn.extX - 1, fn.extY, "", ""});
            } else {
                BlueprintEntity lbl;
                lbl.name = "display-panel";
                lbl.x = (fn.extX - 1) + 0.5;
                lbl.y = fn.extY + 0.5;
                lbl.direction = Direction::North;
                lbl.text = getItemName(fn.fluid);
                lbl.iconName = stripPrefix(fn.fluid);
                lbl.iconType = "fluid";
                emit(lbl, fn.extX - 1, fn.extY, 1, 1);
            }
        }
        if (fn.hasExp) {
            info.ports.push_back({fn.fluid, true, false, fn.expX + 1, fn.expY, "", ""});
        }
        if (!fn.sources.empty()) {
            LayoutConnection conn;
            conn.itemId = fn.fluid;
            conn.external = fn.external;
            conn.from = fn.sources.front();
            for (const auto& t : fn.sinks) conn.to.push_back(t);
            info.connections.push_back(std::move(conn));
        }
    }

    if (finish) {
        GlobalSettings finSettings = settings;
        if (!activeBeacons.empty()) finSettings.useBeacons = false; // already placed by beacon-first tiling
        finishLayout(info, finSettings);
        if (info.overlaps > 0) return fallbackDense("finish_overlaps");
    }
    info.layoutBadge = (attempt == 0) ? "2D Synthesized"
                                      : ("2D Synthesized (retry " + std::to_string(attempt) + ")");
    return info;
}

LayoutInfo DataProcessor::synthLayout(const std::vector<ProductionStage>& stages,
                                      const std::unordered_map<std::string, std::string>& machineSelections,
                                      const GlobalSettings& settings) {
    const bool synthDbg = std::getenv("FBPG_SYNTH_DEBUG") != nullptr;
    auto fallbackDense = [&](const char* why = "") {
        if (synthDbg && why && *why) std::cerr << "HIER_FALLBACK: " << why << std::endl;
        GlobalSettings fb = settings;
        fb.layoutMode = 2;
        LayoutInfo fbInfo = fb.squareFold ? foldLayout(stages, machineSelections, fb)
                                          : layoutBest(stages, machineSelections, fb, nullptr, true);
        fbInfo.layoutFallback = true;
        fbInfo.layoutBadge = std::string("Dense fallback") + (why && *why ? " (" + std::string(why) + ")" : "");
        return fbInfo;
    };
    if (stages.empty()) return fallbackDense();

    long long totalMachines = 0;
    std::vector<int> stageCounts(stages.size(), 0);
    for (size_t i = 0; i < stages.size(); ++i) {
        auto rit = m_recipes.find(stages[i].recipeId);
        if (rit == m_recipes.end()) continue;
        MachineInfo mi;
        int c = computeStageMachines(stages[i], rit->second, machineSelections, settings, mi);
        stageCounts[i] = std::max(0, c);
        totalMachines += stageCounts[i];
    }
    if (totalMachines > kMaxLayoutMachines) return fallbackDense();
    if (totalMachines <= 36) return synthLayoutCore(stages, machineSelections, settings, nullptr, true);

    // ---- Hierarchical 2D Cluster Synthesis (for 37..2000 machine chains) -----
    constexpr int kMaxClusterMach = 28;
    std::vector<std::vector<ProductionStage>> clusters;
    std::vector<int> clusterOfStage(stages.size(), 0);
    {
        int curMach = 0;
        clusters.emplace_back();
        for (size_t i = 0; i < stages.size(); ++i) {
            if (!clusters.back().empty() && curMach + stageCounts[i] > kMaxClusterMach) {
                clusters.emplace_back();
                curMach = 0;
            }
            clusterOfStage[i] = static_cast<int>(clusters.size()) - 1;
            clusters.back().push_back(stages[i]);
            curMach += stageCounts[i];
        }
    }
    if (clusters.size() <= 1) return synthLayoutCore(stages, machineSelections, settings, nullptr, true);

    const int nClust = static_cast<int>(clusters.size());
    // Compute StripIO for each cluster (what it must import from earlier clusters
    // and export to later clusters).
    std::vector<StripIO> ios(nClust);
    std::unordered_map<std::string, int> producerCluster;
    for (int ci = 0; ci < nClust; ++ci) {
        for (const auto& st : clusters[ci]) producerCluster[st.itemId] = ci;
    }
    for (int ci = 0; ci < nClust; ++ci) {
        ios[ci].bottom = (ci == 0);
        for (const auto& st : clusters[ci]) {
            auto rit = m_recipes.find(st.recipeId);
            if (rit == m_recipes.end() || !rit->second.contains("in")) continue;
            for (auto el = rit->second["in"].begin(); el != rit->second["in"].end(); ++el) {
                const std::string& ing = el.key();
                auto pit = producerCluster.find(ing);
                if (pit != producerCluster.end() && pit->second < ci) {
                    ios[ci].imports.insert(ing);
                    ios[pit->second].exports.insert(ing);
                }
            }
        }
        for (const auto& imp : ios[ci].imports) ios[ci].importOrder.push_back(imp);
    }

    // Synthesize each cluster (2D Mode 4 first, per-cluster Mode 2 fallback if too tall/dense).
    struct ClusterBlock {
        LayoutInfo info;
        int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        int offX = 0, offY = 0;
        int w() const { return x1 - x0; }
        int h() const { return y1 - y0; }
    };
    std::vector<ClusterBlock> blocks(nClust);
    GlobalSettings denseCluster = settings;
    denseCluster.layoutMode = 2;
    denseCluster.squareFold = false;
    denseCluster.trainStations = false;

    double totalArea = 0.0;
    int maxBlockW = 0;
    int synthClusters2D = 0;
    for (int ci = 0; ci < nClust; ++ci) {
        LayoutInfo li = synthLayoutCore(clusters[ci], machineSelections, settings, &ios[ci], false);
        if (!li.error.empty() || li.entities.empty() || li.overlaps > 0) {
            li = layoutBest(clusters[ci], machineSelections, denseCluster, &ios[ci], false);
        } else {
            ++synthClusters2D;
        }
        if (!li.error.empty() || li.entities.empty() || li.overlaps > 0) return fallbackDense("cluster_build_fail");

        ClusterBlock cb;
        cb.x0 = INT_MAX; cb.y0 = INT_MAX; cb.x1 = INT_MIN; cb.y1 = INT_MIN;
        for (const auto& f : li.footprints) {
            cb.x0 = std::min(cb.x0, f[0]); cb.y0 = std::min(cb.y0, f[1]);
            cb.x1 = std::max(cb.x1, f[0] + f[2]); cb.y1 = std::max(cb.y1, f[1] + f[3]);
        }
        for (const auto& p : li.ports) {
            cb.x0 = std::min(cb.x0, p.x); cb.y0 = std::min(cb.y0, p.y);
            cb.x1 = std::max(cb.x1, p.x + 1); cb.y1 = std::max(cb.y1, p.y + 1);
        }
        cb.info = std::move(li);
        totalArea += static_cast<double>(cb.w()) * cb.h();
        maxBlockW = std::max(maxBlockW, cb.w());
        blocks[ci] = std::move(cb);
    }

    // ---- 2D Skyline Floorplanning of Cluster Blocks --------------------------
    const int kCorridor = (nClust >= 4) ? 8 : 6;
    struct PlacedRect { int x, y, w, h; };
    std::vector<int> topoOrder(nClust), areaOrder(nClust);
    std::iota(topoOrder.begin(), topoOrder.end(), 0);
    std::iota(areaOrder.begin(), areaOrder.end(), 0);
    std::sort(areaOrder.begin(), areaOrder.end(), [&](int a, int b) {
        int aa = blocks[a].w() * blocks[a].h(), ab = blocks[b].w() * blocks[b].h();
        if (aa != ab) return aa > ab;
        return blocks[a].h() > blocks[b].h();
    });

    double bestScore = 1e18;
    std::vector<std::pair<int, int>> bestPos(nClust);
    const double mults[] = {1.05, 1.35, 1.75, 2.25, 3.0};
    for (const auto& ord : {topoOrder, areaOrder}) {
        for (double mult : mults) {
            int limitW = std::max(maxBlockW, static_cast<int>(std::ceil(std::sqrt(totalArea * mult))));
            std::vector<PlacedRect> placed;
            std::vector<std::pair<int, int>> pos(nClust);
            int maxX = 0, maxY = 0;
            for (int ci : ord) {
                int bw = blocks[ci].w(), bh = blocks[ci].h();
                std::vector<int> candX = {0}, candY = {0};
                for (const auto& r : placed) {
                    candX.push_back(r.x + r.w + kCorridor);
                    candY.push_back(r.y + r.h + kCorridor);
                }
                std::sort(candX.begin(), candX.end());
                candX.erase(std::unique(candX.begin(), candX.end()), candX.end());
                std::sort(candY.begin(), candY.end());
                candY.erase(std::unique(candY.begin(), candY.end()), candY.end());

                int bx = 0, by = INT_MAX;
                int bestLocalArea = INT_MAX;
                for (int cy : candY) {
                    for (int cx : candX) {
                        if (cx > 0 && cx + bw > limitW) continue;
                        bool ov = false;
                        for (const auto& r : placed) {
                            if (cx < r.x + r.w + kCorridor && cx + bw + kCorridor > r.x &&
                                cy < r.y + r.h + kCorridor && cy + bh + kCorridor > r.y) {
                                ov = true;
                                break;
                            }
                        }
                        if (ov) continue;
                        int nW = std::max(maxX, cx + bw);
                        int nH = std::max(maxY, cy + bh);
                        int nArea = nW * nH;
                        if (nArea < bestLocalArea || (nArea == bestLocalArea && (cy < by || (cy == by && cx < bx)))) {
                            bestLocalArea = nArea;
                            bx = cx; by = cy;
                        }
                    }
                }
                placed.push_back({bx, by, bw, bh});
                pos[ci] = {bx, by};
                maxX = std::max(maxX, bx + bw);
                maxY = std::max(maxY, by + bh);
            }
            double area = static_cast<double>(maxX) * maxY;
            if (area < bestScore) {
                bestScore = area;
                bestPos = std::move(pos);
            }
        }
    }
    for (int ci = 0; ci < nClust; ++ci) {
        blocks[ci].offX = bestPos[ci].first - blocks[ci].x0;
        blocks[ci].offY = bestPos[ci].second - blocks[ci].y0;
    }

    // Merge shifted entities, footprints, and local connections; collect global ports.
    LayoutInfo combined;
    combined.products = lineProducts(stages);
    struct GlobalPort {
        int cluster = 0;
        LayoutPort port;
    };
    std::vector<GlobalPort> exportsList, importsList;
    std::map<std::pair<int, std::string>, int> exportConnIdx; // (cluster, item) -> index in combined.connections

    int bx0 = INT_MAX, by0 = INT_MAX, bx1 = INT_MIN, by1 = INT_MIN;
    for (int ci = 0; ci < nClust; ++ci) {
        const auto& cb = blocks[ci];
        int dx = cb.offX, dy = cb.offY;
        for (const auto& s : cb.info.stages) combined.stages.push_back(s);
        for (const auto& [rid, sm] : cb.info.stageModules) combined.stageModules[rid] = sm;
        for (const auto& w : cb.info.warnings) combined.warnings.push_back(w);
        for (const auto& u : cb.info.unpipedRecipes) combined.unpipedRecipes.push_back(u);
        for (auto e : cb.info.entities) {
            e.x += dx; e.y += dy;
            combined.entities.push_back(std::move(e));
        }
        for (auto f : cb.info.footprints) {
            f[0] += dx; f[1] += dy;
            bx0 = std::min(bx0, f[0]); by0 = std::min(by0, f[1]);
            bx1 = std::max(bx1, f[0] + f[2]); by1 = std::max(by1, f[1] + f[3]);
            combined.footprints.push_back(f);
        }
        for (auto m : cb.info.merges) {
            m.tile.first += dx; m.tile.second += dy;
            combined.merges.push_back(m);
        }
        for (auto c : cb.info.connections) {
            c.from.first += dx; c.from.second += dy;
            for (auto& t : c.to) { t.first += dx; t.second += dy; }
            if (c.external && ios[ci].imports.count(c.itemId)) {
                // Will be merged into the producing cluster's connection below.
                continue;
            }
            int idx = static_cast<int>(combined.connections.size());
            if (!c.external && ios[ci].exports.count(c.itemId)) {
                exportConnIdx[{ci, c.itemId}] = idx;
            }
            combined.connections.push_back(std::move(c));
        }
        for (auto p : cb.info.ports) {
            p.x += dx; p.y += dy;
            bx0 = std::min(bx0, p.x); by0 = std::min(by0, p.y);
            bx1 = std::max(bx1, p.x + 1); by1 = std::max(by1, p.y + 1);
            if (p.import) importsList.push_back({ci, p});
            else exportsList.push_back({ci, p});
        }
    }

    // A consumer cluster's import connection starts on the tile after its import
    // port; its targets join the connection of the export that the router feeds
    // that port from (an item may leave a cluster on several belts), once routed.
    // An export's connection ends on the tile before its export port.
    std::map<std::pair<int, int>, int> connOfExport; // export port -> combined.connections index
    for (const auto& gp : exportsList)
        for (size_t k = 0; k < combined.connections.size(); ++k) {
            const auto& c = combined.connections[k];
            if (c.external || c.itemId != gp.port.item) continue;
            for (const auto& t : c.to)
                if (t.first == gp.port.x - 1 && t.second == gp.port.y) connOfExport[{gp.port.x, gp.port.y}] = static_cast<int>(k);
        }
    std::map<std::pair<int, int>, std::pair<int, int>> sourceOfImport; // import port -> export port feeding it

    // ---- Inter-Cluster PathFinder Routing (Belts & Pipes) --------------------
    const int margin = 10;
    bx0 -= margin; by0 -= margin; bx1 += margin; by1 += margin;
    fbpg::RouterBoard board;
    board.init(bx0, by0, bx1, by1);
    for (size_t i = 0; i < combined.entities.size(); ++i) {
        board.addEntity(combined.entities[i], combined.footprints[i]);
    }

    std::map<std::string, int> ugMaxMap;
    if (m_fluidPorts.contains("underground_max"))
        for (auto el = m_fluidPorts["underground_max"].begin(); el != m_fluidPorts["underground_max"].end(); ++el)
            ugMaxMap[el.key()] = el.value().get<int>();
    const PipeNames pipes = pipesFor(settings.surface);

    // Pair each import port with its producing export port(s) (supports multi-belt exports).
    std::map<std::string, std::vector<GlobalPort>> expByItem;
    for (const auto& gp : exportsList) expByItem[gp.port.item].push_back(gp);

    // Group imports by item so multi-consumer items can share/chain or route sequentially.
    std::map<std::string, std::vector<GlobalPort>> impsByItem;
    for (const auto& gp : importsList) impsByItem[gp.port.item].push_back(gp);

    auto findDirAt = [&](int x, int y, int fallback) {
        for (size_t i = 0; i < combined.footprints.size(); ++i) {
            const auto& f = combined.footprints[i];
            if (x >= f[0] && x < f[0] + f[2] && y >= f[1] && y < f[1] + f[3])
                return combined.entities[i].direction;
        }
        return fallback;
    };

    std::set<std::pair<int, int>> allPortTiles;
    std::map<std::pair<int, int>, std::string> reservedApproach;
    for (const auto& gp : exportsList) {
        allPortTiles.insert({gp.port.x, gp.port.y});
        int d = findDirAt(gp.port.x, gp.port.y, Direction::East);
        reservedApproach.try_emplace({gp.port.x + fbpg::dxOf(d), gp.port.y + fbpg::dyOf(d)}, gp.port.item);
    }
    for (const auto& gp : importsList) {
        allPortTiles.insert({gp.port.x, gp.port.y});
        reservedApproach.try_emplace({gp.port.x - 1, gp.port.y}, gp.port.item);
    }

    const size_t hierGridSize = static_cast<size_t>(board.w) * board.h;
    std::vector<int> hierPipeFluid(hierGridSize, -1); // fluid id owning surface pipe/ptg
    std::vector<int> hierPipeTunnel[2] = {std::vector<int>(hierGridSize, -1), std::vector<int>(hierGridSize, -1)}; // 0=H, 1=V
    std::vector<int> hierTunnelUg[2] = {std::vector<int>(hierGridSize, -1), std::vector<int>(hierGridSize, -1)}; // 0=H, 1=V
    int curFluidId = 0;
    for (size_t id = 0; id < hierGridSize; ++id) {
        if (board.flags[id] & fbpg::RouterBoard::Fluidish) {
            hierPipeFluid[id] = 999999; // cluster internal pipe or machine fluidbox (do not touch orthogonally)
        }
    }
    // Pre-mark existing cluster pipe-to-ground tunnels so inter-cluster pipes never intercept them.
    {
        const int ptgId = board.nameId(pipes.toGround);
        for (int y = board.y0; y < board.y0 + board.h; ++y) {
            for (int x = board.x0; x < board.x0 + board.w; ++x) {
                int id = board.at(x, y);
                if (board.ugName[id] != ptgId) continue;
                int d = board.ugDir[id];
                int opp = fbpg::opposite(d);
                int ux = fbpg::dxOf(opp), uy = fbpg::dyOf(opp);
                int axis = (d == Direction::East || d == Direction::West) ? 0 : 1;
                if (ux < 0 || uy < 0) continue; // scan once from each pair's East/South-facing partner
                for (int k = 1; k <= pipes.toGroundMax; ++k) {
                    int tx = x + k * ux, ty = y + k * uy;
                    if (!board.in(tx, ty)) break;
                    int tid = board.at(tx, ty);
                    if (board.ugName[tid] == ptgId) {
                        if (board.ugDir[tid] == opp) {
                            for (int s = 0; s <= k; ++s)
                                hierPipeTunnel[axis][board.at(x + s * ux, y + s * uy)] = 999999;
                        }
                        break;
                    }
                }
            }
        }
    }
    // Same for the clusters' underground belt tunnels: a same-tier underground end
    // placed inside one would pair with the tunnel's entrance in the game and
    // take over that belt. Marked with the tier, so other tiers may still cross.
    {
        std::map<int, std::string> nameOfId;
        for (const auto& [n, id] : board.names) nameOfId[id] = n;
        for (int y = board.y0; y < board.y0 + board.h; ++y) {
            for (int x = board.x0; x < board.x0 + board.w; ++x) {
                const int id = board.at(x, y);
                if (board.ugName[id] < 0 || !board.ugIn[id]) continue; // tunnel entrances
                const std::string& nm = nameOfId[board.ugName[id]];
                if (!fbpg::strHas(nm, "underground-belt")) continue;
                const int d = board.ugDir[id], ux = fbpg::dxOf(d), uy = fbpg::dyOf(d);
                const int axis = (d == Direction::East || d == Direction::West) ? 0 : 1;
                const int maxLen = ugMaxMap.count(nm) ? ugMaxMap[nm] : 5;
                for (int k = 1; k <= maxLen; ++k) {
                    const int tx = x + k * ux, ty = y + k * uy;
                    if (!board.in(tx, ty)) break;
                    const int tid = board.at(tx, ty);
                    if (board.ugName[tid] != board.ugName[id] || board.ugDir[tid] != d) continue;
                    if (!board.ugIn[tid]) // its exit: the tunnel spans entrance..exit
                        for (int s = 0; s <= k; ++s) hierTunnelUg[axis][board.at(x + s * ux, y + s * uy)] = board.ugName[id];
                    break;
                }
            }
        }
    }

    for (const auto& [item, imps] : impsByItem) {
        auto eit = expByItem.find(item);
        if (eit == expByItem.end() || eit->second.empty()) {
            if (synthDbg) std::cerr << "HIER_MISSING_EXP: " << item << std::endl;
            return fallbackDense("missing_exp");
        }
        const auto& exps = eit->second;
        int myFluidId = exps[0].port.fluid ? (++curFluidId) : -1;

        // Route from export port(s) to each import port ip (allowing N/S/W direct entry turning East into ip).
        // When there are more consumers than export ports, route the farthest consumer first so the trunk
        // has plenty of straight tiles for 1x2 splitter branches.
        std::vector<GlobalPort> sortedImps = imps;
        if (!exps[0].port.fluid && sortedImps.size() > exps.size()) {
            const LayoutPort& ep0 = exps[0].port;
            std::stable_sort(sortedImps.begin(), sortedImps.end(), [&](const GlobalPort& a, const GlobalPort& b) {
                int da = std::abs(a.port.x - ep0.x) + std::abs(a.port.y - ep0.y);
                int db = std::abs(b.port.x - ep0.x) + std::abs(b.port.y - ep0.y);
                return da > db;
            });
        }
        struct BeltNode { int x, y, dir; size_t entIdx; int src; }; // src: index in exps of the belt's export
        std::vector<BeltNode> placedStraight;
        for (size_t ii = 0; ii < sortedImps.size(); ++ii) {
            const LayoutPort& ep = exps[std::min(ii, exps.size() - 1)].port;
            const LayoutPort& ip = sortedImps[ii].port;
            int curSrc = static_cast<int>(std::min(ii, exps.size() - 1));
            int sx = ep.x, sy = ep.y, startDir = findDirAt(ep.x, ep.y, Direction::East);
            bool startOccupied = (board.f(sx, sy) & fbpg::RouterBoard::Occupied) != 0;
            if (ii >= exps.size() && !ep.fluid) {
                bool branched = false;
                for (size_t bi = 0; bi < placedStraight.size() && !branched; ++bi) {
                    const BeltNode& bn = placedStraight[bi];
                    int perps[2] = {
                        (bn.dir == Direction::East || bn.dir == Direction::West) ? Direction::South : Direction::East,
                        (bn.dir == Direction::East || bn.dir == Direction::West) ? Direction::North : Direction::West
                    };
                    for (int perpDir : perps) {
                        int sx2 = bn.x + fbpg::dxOf(perpDir), sy2 = bn.y + fbpg::dyOf(perpDir);
                        int outX = sx2 + fbpg::dxOf(bn.dir), outY = sy2 + fbpg::dyOf(bn.dir);
                        if (!board.in(sx2, sy2) || !board.in(outX, outY)) continue;
                        if (board.f(sx2, sy2) != 0 || board.f(outX, outY) != 0) continue;
                        if (allPortTiles.count({sx2, sy2}) || allPortTiles.count({outX, outY})) continue;
                        if (reservedApproach.count({sx2, sy2}) || reservedApproach.count({outX, outY})) continue;
                        // Replace belt at bn.entIdx with a 1x2 splitter.
                        std::string splName = ep.belt.empty() ? "splitter" : ep.belt;
                        size_t p = splName.find("transport-belt");
                        if (p != std::string::npos) splName.replace(p, std::string("transport-belt").size(), "splitter");
                        BlueprintEntity& se = combined.entities[bn.entIdx];
                        se.name = splName;
                        se.x = (bn.x + sx2) / 2.0 + 0.5;
                        se.y = (bn.y + sy2) / 2.0 + 0.5;
                        combined.footprints[bn.entIdx] = {std::min(bn.x, sx2), std::min(bn.y, sy2),
                                                          bn.x == sx2 ? 1 : 2, bn.y == sy2 ? 1 : 2};
                        board.addEntity(se, combined.footprints[bn.entIdx]);
                        sx = outX; sy = outY; startDir = bn.dir;
                        startOccupied = false;
                        curSrc = bn.src;
                        placedStraight.erase(placedStraight.begin() + bi);
                        branched = true;
                        break;
                    }
                }
                if (!branched) {
                    // Fallback: try placing a 1x2 splitter directly on an existing straight surface belt
                    // at/near ep (e.g. when ii==0 went straight into an underground belt with 0 straight tiles).
                    for (size_t ei = 0; ei < combined.entities.size() && !branched; ++ei) {
                        const auto& ce = combined.entities[ei];
                        const auto& cf = combined.footprints[ei];
                        if (cf[2] != 1 || cf[3] != 1) continue;
                        if (cf[0] != ep.x || cf[1] != ep.y) continue;
                        if (!ce.undergroundType.empty() || ce.name.find("transport-belt") == std::string::npos) continue;
                        if (ce.direction != Direction::East) continue;
                        for (int perpDir : {Direction::South, Direction::North}) {
                            int sx2 = ep.x + fbpg::dxOf(perpDir), sy2 = ep.y + fbpg::dyOf(perpDir);
                            int outX = sx2 + 1, outY = sy2;
                            if (!board.in(sx2, sy2) || !board.in(outX, outY)) continue;
                            if (board.f(sx2, sy2) != 0 || board.f(outX, outY) != 0) continue;
                            if (allPortTiles.count({sx2, sy2}) || allPortTiles.count({outX, outY})) continue;
                            if (reservedApproach.count({sx2, sy2}) || reservedApproach.count({outX, outY})) continue;
                            std::string splName = ep.belt.empty() ? "splitter" : ep.belt;
                            size_t p = splName.find("transport-belt");
                            if (p != std::string::npos) splName.replace(p, std::string("transport-belt").size(), "splitter");
                            BlueprintEntity& se = combined.entities[ei];
                            se.name = splName;
                            se.x = (ep.x + sx2) / 2.0 + 0.5;
                            se.y = (ep.y + sy2) / 2.0 + 0.5;
                            combined.footprints[ei] = {std::min(ep.x, sx2), std::min(ep.y, sy2), 1, 2};
                            board.addEntity(se, combined.footprints[ei]);
                            sx = outX; sy = outY; startDir = Direction::East;
                            startOccupied = false;
                            branched = true;
                            break;
                        }
                    }
                }
                if (!branched) {
                    if (synthDbg) {
                        std::cerr << "HIER_NO_SPLITTER: " << item
                                  << " exps=" << exps.size() << " imps=" << imps.size()
                                  << " straight=" << placedStraight.size()
                                  << " ep=(" << ep.x << "," << ep.y << ") ip=(" << ip.x << "," << ip.y << ")\n";
                    }
                    return fallbackDense("no_splitter_branch");
                }
            } else if (ii > 0 && ep.fluid) {
                sx = sortedImps[ii - 1].port.x;
                sy = sortedImps[ii - 1].port.y;
            }
            const int gx = ip.x, gy = ip.y;
            sourceOfImport[{ip.x, ip.y}] = {exps[curSrc].port.x, exps[curSrc].port.y};

            if (ep.fluid) {
                if (std::abs(gx - sx) > 260 || std::abs(gy - sy) > 260 || (bx1 - bx0 > 310))
                    return fallbackDense("fluid_span_limit");
                // 4-neighbor A* with pipe-to-ground hops (state = id * 5 + ds).
                std::vector<int> gCost(hierGridSize * 5, INT_MAX / 4), parent(hierGridSize * 5, -1);
                using QItem = std::pair<int, int>;
                std::priority_queue<QItem, std::vector<QItem>, std::greater<QItem>> pq;
                int sSt = board.at(sx, sy) * 5;
                gCost[sSt] = 0;
                pq.push({10 * (std::abs(gx - sx) + std::abs(gy - sy)), sSt});
                int goalSt = board.at(gx, gy) * 5;
                bool found = false;
                int exp = 0;
                while (!pq.empty() && exp < 400000) {
                    auto [f, st] = pq.top(); pq.pop();
                    if (st == goalSt) { found = true; break; }
                    int id = st / 5, ds = st % 5;
                    int x = board.x0 + (id % board.w), y = board.y0 + (id / board.w);
                    if (f - 10 * (std::abs(gx - x) + std::abs(gy - y)) > gCost[st]) continue;
                    ++exp;
                    auto okPipe = [&](int px, int py) {
                        if (!board.in(px, py)) return false;
                        bool isEnd = (px == sx && py == sy) || (px == gx && py == gy);
                        if (!isEnd && allPortTiles.count({px, py})) return false;
                        if (!isEnd) {
                            auto rit = reservedApproach.find({px, py});
                            if (rit != reservedApproach.end() && rit->second != item) return false;
                        }
                        if (board.f(px, py) & fbpg::RouterBoard::Occupied) return false;
                        for (int di = 0; di < 4; ++di) {
                            int nx = px + fbpg::dxOf(fbpg::kDirs[di]), ny = py + fbpg::dyOf(fbpg::kDirs[di]);
                            if (!board.in(nx, ny)) continue;
                            int nid = board.at(nx, ny);
                            if (hierPipeFluid[nid] >= 0 && hierPipeFluid[nid] != myFluidId) {
                                bool neighIsEnd = (nx == sx && ny == sy) || (nx == gx && ny == gy);
                                if ((isEnd || neighIsEnd) && hierPipeFluid[nid] == 999999) continue; // connect to own cluster port pipe
                                int ugd = board.ugDir[nid];
                                if (board.ugName[nid] < 0 || ugd == fbpg::opposite(fbpg::kDirs[di])) return false;
                            }
                        }
                        return true;
                    };
                    for (int di = 0; di < 4; ++di) {
                        int d = fbpg::kDirs[di];
                        if (ds > 0 && d != fbpg::kDirs[ds - 1]) continue;
                        int nx = x + fbpg::dxOf(d), ny = y + fbpg::dyOf(d);
                        if (!okPipe(nx, ny)) continue;
                        {
                            bool onPath = false;
                            int p = st;
                            for (int s = 0; s < 24 && p >= 0; ++s, p = parent[p]) {
                                int pid2 = p / 5;
                                if (board.x0 + (pid2 % board.w) == nx && board.y0 + (pid2 / board.w) == ny) { onPath = true; break; }
                            }
                            if (onPath) continue;
                        }
                        int nst = board.at(nx, ny) * 5;
                        int ng = gCost[st] + 10;
                        if (ng < gCost[nst]) {
                            gCost[nst] = ng; parent[nst] = st;
                            pq.push({ng + 10 * (std::abs(gx - nx) + std::abs(gy - ny)), nst});
                        }
                    }
                    if (!(x == sx && y == sy) && ds == 0 && parent[st] >= 0) {
                        int pid = parent[st] / 5;
                        int px = board.x0 + (pid % board.w), py = board.y0 + (pid / board.w);
                        int d = (x - px == 1) ? Direction::East : (x - px == -1) ? Direction::West
                              : (y - py == 1) ? Direction::South : Direction::North;
                        int dIdx = fbpg::dirIndex(d);
                        int axis = (d == Direction::East || d == Direction::West) ? 0 : 1;
                        if (hierPipeTunnel[axis][board.at(x, y)] < 0)
                        for (int k = 2; k <= pipes.toGroundMax; ++k) {
                            int ex = x + k * fbpg::dxOf(d), ey = y + k * fbpg::dyOf(d);
                            if (!board.in(ex, ey)) break;
                            int mx = x + (k - 1) * fbpg::dxOf(d), my = y + (k - 1) * fbpg::dyOf(d);
                            int mid = board.at(mx, my);
                            if (hierPipeTunnel[axis][mid] >= 0 ||
                                (board.ugName[mid] == board.nameId(pipes.toGround) &&
                                 (board.ugDir[mid] == d || board.ugDir[mid] == fbpg::opposite(d)))) break;
                            if (ex == gx && ey == gy) continue;
                            if (!okPipe(ex, ey)) continue;
                            if (hierPipeTunnel[axis][board.at(ex, ey)] >= 0) continue;
                            {
                                bool onPath = false;
                                int p = st;
                                for (int s = 0; s < 24 && p >= 0; ++s, p = parent[p]) {
                                    int pid2 = p / 5;
                                    if (board.x0 + (pid2 % board.w) == ex && board.y0 + (pid2 / board.w) == ey) { onPath = true; break; }
                                }
                                if (onPath) continue;
                            }
                            int est = board.at(ex, ey) * 5 + (dIdx + 1);
                            int ng = gCost[st] + 10 * k + 18;
                            if (ng < gCost[est]) {
                                gCost[est] = ng; parent[est] = st;
                                pq.push({ng + 10 * (std::abs(gx - ex) + std::abs(gy - ey)), est});
                            }
                        }
                    }
                }
                if (!found) {
                    if (synthDbg) {
                        std::cerr << "HIER_ROUTE_FAIL: " << (ep.fluid ? "pipe " : "belt ") << item
                                  << " (" << sx << "," << sy << ")->(" << gx << "," << gy << ") exp=" << exp
                                  << " gf=" << int(board.f(gx, gy)) << " wf=" << int(board.f(gx - 1, gy))
                                  << " sf=" << int(board.f(sx + 1, sy)) << " bw=" << board.w << " bh=" << board.h;
                        if (reservedApproach.count({gx - 1, gy}))
                            std::cerr << " resW=" << reservedApproach[{gx - 1, gy}];
                        std::cerr << "\n";
                        auto dumpWin = [&](const char* lbl, int cx, int cy) {
                            std::cerr << "  " << lbl << " (" << cx << "," << cy << "):\n";
                            for (int dy = -4; dy <= 4; ++dy) {
                                std::cerr << "    ";
                                for (int dx = -4; dx <= 4; ++dx) {
                                    int px = cx + dx, py = cy + dy;
                                    if (dx == 0 && dy == 0) std::cerr << (lbl[0] == 'S' ? 'S' : 'G');
                                    else if (!board.in(px, py)) std::cerr << '#';
                                    else if (allPortTiles.count({px, py})) std::cerr << 'P';
                                    else if (reservedApproach.count({px, py})) std::cerr << 'R';
                                    else if (board.f(px, py) & fbpg::RouterBoard::Occupied) std::cerr << 'X';
                                    else if (board.f(px, py) != 0) std::cerr << '?';
                                    else std::cerr << '.';
                                }
                                std::cerr << "\n";
                            }
                        };
                        dumpWin("START", sx, sy);
                        dumpWin("GOAL", gx, gy);
                    }
                    return fallbackDense("inter_cluster_route_fail");
                }
                std::vector<int> path;
                for (int cur = goalSt; cur >= 0; cur = parent[cur]) path.push_back(cur);
                std::reverse(path.begin(), path.end());
                for (size_t k = 0; k < path.size(); ++k) {
                    int id = path[k] / 5, ds = path[k] % 5;
                    int x = board.x0 + (id % board.w), y = board.y0 + (id / board.w);
                    if (board.f(x, y) & fbpg::RouterBoard::Occupied) continue;
                    BlueprintEntity pe;
                    pe.name = pipes.pipe; pe.x = x + 0.5; pe.y = y + 0.5; pe.direction = Direction::North;
                    if (ds > 0) {
                        int d = fbpg::kDirs[ds - 1];
                        pe.name = pipes.toGround; pe.direction = d;
                        // Also convert previous tile to ptg
                        if (!combined.entities.empty() && k > 0) {
                            int pid = path[k - 1] / 5;
                            int px = board.x0 + (pid % board.w), py = board.y0 + (pid / board.w);
                            combined.entities.back().name = pipes.toGround;
                            combined.entities.back().direction = fbpg::opposite(d);
                            board.ugName[pid] = board.nameId(pipes.toGround);
                            board.ugDir[pid] = fbpg::opposite(d);
                            int axis = (d == Direction::East || d == Direction::West) ? 0 : 1;
                            int sdx = (x > px) ? 1 : (x < px ? -1 : 0);
                            int sdy = (y > py) ? 1 : (y < py ? -1 : 0);
                            for (int tx = px, ty = py; ; tx += sdx, ty += sdy) {
                                hierPipeTunnel[axis][board.at(tx, ty)] = myFluidId;
                                if (tx == x && ty == y) break;
                            }
                        }
                    }
                    combined.entities.push_back(pe);
                    combined.footprints.push_back({x, y, 1, 1});
                    board.addEntity(pe, {x, y, 1, 1});
                    hierPipeFluid[id] = myFluidId;
                }
            } else {
                // Belt A* from (sx, sy) facing East to (gx, gy) facing East.
                const std::string& beltName = ep.belt.empty() ? "transport-belt" : ep.belt;
                const std::string& ugName = ep.underground.empty() ? "underground-belt" : ep.underground;
                int ugMax = ugMaxMap.count(ugName) ? ugMaxMap[ugName] : 5;
                int ugId = board.nameId(ugName);
                const int nStates = board.w * board.h * 8;
                std::vector<int> gCost(nStates, INT_MAX / 4), parent(nStates, -1);
                auto sid = [&](int x, int y, int di, int h) { return (((y - board.y0) * board.w + (x - board.x0)) * 4 + di) * 2 + h; };
                using QItem = std::pair<int, int>;
                std::priority_queue<QItem, std::vector<QItem>, std::greater<QItem>> pq;
                int s0 = sid(sx, sy, fbpg::dirIndex(startDir), 0);
                gCost[s0] = 0;
                pq.push({10 * (std::abs(gx - sx) + std::abs(gy - sy)), s0});
                int bestGoalS = -1;
                bool found = false;
                int exp = 0;
                while (!pq.empty() && exp < 400000) {
                    auto [f, s] = pq.top(); pq.pop();
                    int isH = s & 1, di = (s >> 1) & 3, cell = s >> 3;
                    int x = board.x0 + (cell % board.w), y = board.y0 + (cell / board.w);
                    if (x == gx && y == gy && !isH && fbpg::kDirs[di] != Direction::West) {
                        bestGoalS = s; found = true; break;
                    }
                    if (f - 10 * (std::abs(gx - x) + std::abs(gy - y)) > gCost[s]) continue;
                    ++exp;
                    int curD = fbpg::kDirs[di];
                    for (int ndi = 0; ndi < 4; ++ndi) {
                        int nd = fbpg::kDirs[ndi];
                        if (isH && nd != curD) continue;
                        if (startOccupied && x == sx && y == sy && nd != startDir) continue;
                        if (nd == fbpg::opposite(curD)) continue;
                        int nx = x + fbpg::dxOf(nd), ny = y + fbpg::dyOf(nd);
                        if (!board.in(nx, ny)) continue;
                        bool isEnd = (nx == gx && ny == gy);
                        if (!isEnd && allPortTiles.count({nx, ny})) continue;
                        if (!isEnd) {
                            auto rit = reservedApproach.find({nx, ny});
                            if (rit != reservedApproach.end() && rit->second != item) continue;
                        }
                        if (board.f(nx, ny) & (fbpg::RouterBoard::Occupied | fbpg::RouterBoard::FedInto | fbpg::RouterBoard::Grabbed))
                            continue;
                        if (nx == gx && ny == gy && nd == Direction::West) continue;
                        {
                            bool onPath = false;
                            int p = s;
                            for (int st = 0; st < 32 && p >= 0; ++st, p = parent[p]) {
                                int pc = p >> 3;
                                int px = board.x0 + (pc % board.w), py = board.y0 + (pc / board.w);
                                if (px == nx && py == ny) { onPath = true; break; }
                            }
                            if (onPath) continue;
                        }
                        int ng = gCost[s] + 10 + (nd != curD ? 4 : 0);
                        int ns = sid(nx, ny, ndi, 0);
                        if (ng < gCost[ns]) {
                            gCost[ns] = ng; parent[ns] = s;
                            pq.push({ng + 10 * (std::abs(gx - nx) + std::abs(gy - ny)), ns});
                        }
                    }
                    if (!isH && !(x == sx && y == sy)) {
                        int axis = (curD == Direction::East || curD == Direction::West) ? 0 : 1;
                        if (hierTunnelUg[axis][board.at(x, y)] != ugId)
                        for (int k = 2; k <= ugMax; ++k) {
                            int ex = x + k * fbpg::dxOf(curD), ey = y + k * fbpg::dyOf(curD);
                            if (!board.in(ex, ey)) break;
                            int mx = x + (k - 1) * fbpg::dxOf(curD), my = y + (k - 1) * fbpg::dyOf(curD);
                            int mid = board.at(mx, my);
                            if (hierTunnelUg[axis][mid] == ugId ||
                                (board.ugName[mid] == ugId && (board.ugDir[mid] == curD || board.ugDir[mid] == fbpg::opposite(curD))))
                                break;
                            if (ex == gx && ey == gy) continue;
                            if (allPortTiles.count({ex, ey})) continue;
                            {
                                auto rit = reservedApproach.find({ex, ey});
                                if (rit != reservedApproach.end() && rit->second != item) continue;
                            }
                            if (board.f(ex, ey) & (fbpg::RouterBoard::Occupied | fbpg::RouterBoard::FedInto | fbpg::RouterBoard::Grabbed))
                                continue;
                            if (hierTunnelUg[axis][board.at(ex, ey)] == ugId) continue;
                            {
                                bool onPath = false;
                                int p = s;
                                for (int st = 0; st < 32 && p >= 0; ++st, p = parent[p]) {
                                    int pc = p >> 3;
                                    int px = board.x0 + (pc % board.w), py = board.y0 + (pc / board.w);
                                    if (px == ex && py == ey) { onPath = true; break; }
                                }
                                if (onPath) continue;
                            }
                            int ng = gCost[s] + 10 * k + 18;
                            int ns = sid(ex, ey, di, 1);
                            if (ng < gCost[ns]) {
                                gCost[ns] = ng; parent[ns] = s;
                                pq.push({ng + 10 * (std::abs(gx - ex) + std::abs(gy - ey)), ns});
                            }
                        }
                    }
                }
                if (!found) {
                    if (synthDbg) {
                        std::cerr << "HIER_ROUTE_FAIL: " << (ep.fluid ? "pipe " : "belt ") << item
                                  << " (" << sx << "," << sy << ")->(" << gx << "," << gy << ") exp=" << exp
                                  << " gf=" << int(board.f(gx, gy)) << " wf=" << int(board.f(gx - 1, gy))
                                  << " sf=" << int(board.f(sx + 1, sy)) << " bw=" << board.w << " bh=" << board.h;
                        if (reservedApproach.count({gx - 1, gy}))
                            std::cerr << " resW=" << reservedApproach[{gx - 1, gy}];
                        std::cerr << "\n  gW=(" << gCost[sid(gx-1,gy,0,0)] << "," << gCost[sid(gx-1,gy,1,0)]
                                  << "," << gCost[sid(gx-1,gy,2,0)] << "," << gCost[sid(gx-1,gy,3,0)] << ")"
                                  << " pqEmpty=" << pq.empty() << "\n";
                        auto dumpWin = [&](const char* lbl, int cx, int cy) {
                            std::cerr << "  " << lbl << " (" << cx << "," << cy << "):\n";
                            for (int dy = -4; dy <= 4; ++dy) {
                                std::cerr << "    ";
                                for (int dx = -4; dx <= 4; ++dx) {
                                    int px = cx + dx, py = cy + dy;
                                    if (dx == 0 && dy == 0) std::cerr << (lbl[0] == 'S' ? 'S' : 'G');
                                    else if (!board.in(px, py)) std::cerr << '#';
                                    else if (allPortTiles.count({px, py})) std::cerr << 'P';
                                    else if (reservedApproach.count({px, py})) std::cerr << 'R';
                                    else if (board.f(px, py) & fbpg::RouterBoard::Occupied) std::cerr << 'X';
                                    else if (board.f(px, py) != 0) std::cerr << '?';
                                    else std::cerr << '.';
                                }
                                std::cerr << "\n";
                            }
                        };
                        dumpWin("START", sx, sy);
                        dumpWin("GOAL", gx, gy);
                    }
                    return fallbackDense("inter_cluster_route_fail");
                }
                struct Step { int x, y, dir, h; };
                std::vector<Step> rev;
                for (int cur = bestGoalS; cur >= 0; cur = parent[cur]) {
                    int isH = cur & 1, di = (cur >> 1) & 3, cell = cur >> 3;
                    rev.push_back({board.x0 + (cell % board.w), board.y0 + (cell / board.w), fbpg::kDirs[di], isH});
                }
                std::reverse(rev.begin(), rev.end());
                for (size_t k = 0; k < rev.size(); ++k) {
                    if (board.f(rev[k].x, rev[k].y) & fbpg::RouterBoard::Occupied) continue;
                    bool isEnd = (k + 1 == rev.size());
                    int d = isEnd ? Direction::East : rev[k + 1].dir;
                    BlueprintEntity be;
                    be.x = rev[k].x + 0.5; be.y = rev[k].y + 0.5; be.direction = d;
                    if (!isEnd && rev[k + 1].h) {
                        be.name = ugName; be.undergroundType = "input"; be.direction = rev[k + 1].dir;
                    } else if (rev[k].h) {
                        be.name = ugName; be.undergroundType = "output"; be.direction = rev[k].dir;
                        int axis = (rev[k].dir == Direction::East || rev[k].dir == Direction::West) ? 0 : 1;
                        int x0 = rev[k - 1].x, y0 = rev[k - 1].y, x1 = rev[k].x, y1 = rev[k].y;
                        int sdx = (x1 > x0) ? 1 : (x1 < x0 ? -1 : 0);
                        int sdy = (y1 > y0) ? 1 : (y1 < y0 ? -1 : 0);
                        for (int tx = x0, ty = y0; ; tx += sdx, ty += sdy) {
                            hierTunnelUg[axis][board.at(tx, ty)] = ugId;
                            if (tx == x1 && ty == y1) break;
                        }
                    } else {
                        be.name = beltName;
                    }
                    size_t idx = combined.entities.size();
                    combined.entities.push_back(be);
                    combined.footprints.push_back({rev[k].x, rev[k].y, 1, 1});
                    board.addEntity(be, {rev[k].x, rev[k].y, 1, 1});
                    if (be.undergroundType.empty() && k + 1 < rev.size() && rev[k].dir == d) {
                        placedStraight.push_back({rev[k].x, rev[k].y, d, idx, curSrc});
                    }
                }
            }
        }
    }

    // An export belt no import is routed from would strand its machines' output:
    // the cluster split gave the item more belts out than in.
    {
        std::set<std::pair<int, int>> used;
        for (const auto& [ip, ep] : sourceOfImport) used.insert(ep);
        for (const auto& gp : exportsList)
            if (!gp.port.fluid && !used.count({gp.port.x, gp.port.y})) return fallbackDense("export_unrouted");
    }
    // Consumer clusters' targets join the connection of the export feeding their port.
    for (int ci = 0; ci < nClust; ++ci) {
        const auto& cb = blocks[ci];
        const int dx = cb.offX, dy = cb.offY;
        for (const auto& c : cb.info.connections) {
            if (!c.external || !ios[ci].imports.count(c.itemId)) continue;
            int target = -1;
            auto src = sourceOfImport.find({c.from.first + dx - 1, c.from.second + dy});
            if (src != sourceOfImport.end()) {
                auto k = connOfExport.find(src->second);
                if (k != connOfExport.end()) target = k->second;
            }
            if (target < 0) { // fluids (one network) or no recorded route: the producer's connection
                auto pit = producerCluster.find(c.itemId);
                if (pit == producerCluster.end()) continue;
                auto ec = exportConnIdx.find({pit->second, c.itemId});
                if (ec == exportConnIdx.end()) continue;
                target = ec->second;
            }
            for (const auto& t : c.to) combined.connections[target].to.push_back({t.first + dx, t.second + dy});
        }
    }

    finishLayout(combined, settings);
    if (combined.overlaps > 0) return fallbackDense("combined_overlaps");
    // The router can join a route onto a belt it cannot actually feed: check every
    // route arrives, as the game pairs underground belts.
    if (!analyzeLoad(combined, stages, *this).unreached.empty()) return fallbackDense("inter_cluster_unconnected");
    combined.layoutBadge = "Hierarchical 2D (" + std::to_string(synthClusters2D) + "/" + std::to_string(nClust) + " clusters 2D)";
    return combined;
}

// Mode 5: Human / Tileable layout (GlobalSettings::layoutMode == 5).
//
// Builds readable, modular, upgrade-planner-friendly blueprints:
//  - Single belt tier across the whole blueprint (lowest tier carrying peak flow).
//  - Groups tightly coupled solid producer->consumer pairs into self-contained
//    rectangular modules, packs them into a near-square shelf grid with clean
//    corridor highways, and connects modules with straight orthogonal routes
//    (strong turn penalty, single-tier underground hops at crossings only).
//  - Falls back cleanly to a single pitch-2 line (or Mode 2) for tiny lines or
//    when a dense multi-fluid graph cannot be routed orthogonally.
// See docs/human-mode-plan.md for design details.

#include "DataProcessor.h"
#include "GridRouter.h"
#include "LoadAnalysis.h"
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <map>
#include <queue>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

bool isSolidItemId(const std::string& id) {
    return id.rfind("fluid-", 0) != 0;
}

std::string ugForBelt(std::string belt) {
    const std::string from = "transport-belt";
    size_t pos = belt.find(from);
    if (pos != std::string::npos) belt.replace(pos, from.size(), "underground-belt");
    return belt;
}

struct ModBox {
    std::vector<ProductionStage> stages;
    LayoutInfo layout;
    int minX = 0, minY = 0, maxX = 0, maxY = 0; // local bounds (half-open on max)
    int ox = 0, oy = 0;                         // placed translation
    int w() const { return maxX - minX; }
    int h() const { return maxY - minY; }
};

void computeBounds(ModBox& m) {
    if (m.layout.footprints.empty()) { m.minX = m.minY = 0; m.maxX = m.maxY = 1; return; }
    m.minX = m.minY = INT_MAX;
    m.maxX = m.maxY = INT_MIN;
    for (const auto& fp : m.layout.footprints) {
        m.minX = std::min(m.minX, fp[0]);
        m.minY = std::min(m.minY, fp[1]);
        m.maxX = std::max(m.maxX, fp[0] + fp[2]);
        m.maxY = std::max(m.maxY, fp[1] + fp[3]);
    }
}

void addOutLabels(LayoutInfo& info, const std::vector<ProductionStage>& stages,
                  const std::function<std::string(const std::string&)>& getName) {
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
            std::snprintf(buf, sizeof(buf), "OUT: %s %.1f/s", getName(c.itemId).c_str(), prodRate);
            lbl.text = buf;
            size_t dash = c.itemId.find('-');
            lbl.iconName = dash != std::string::npos ? c.itemId.substr(dash + 1) : c.itemId;
            lbl.iconType = isSolidItemId(c.itemId) ? "item" : "fluid";
            info.entities.push_back(std::move(lbl));
            info.footprints.push_back({lx, ly, 1, 1});
            occupied.insert({lx, ly});
            labeled.insert({lx, ly});
            break;
        }
    }
}

struct EscStep { int x, y, dir; bool hop; };

// Orthogonal highway A* with high turn penalty so routes stay straight,
// using single-tier underground belt hops only when crossing occupied tiles.
bool routeOrthogonalBelt(fbpg::RouterBoard& board,
                         std::vector<unsigned>& tunnelH, std::vector<unsigned>& tunnelV,
                         int sx, int sy, int startDir,
                         int gx, int gy, int goalDir,
                         int ugId, int ugMax,
                         std::vector<EscStep>& outSteps) {
    if (!board.in(sx, sy) || !board.in(gx, gy)) return false;
    const int bw = board.w, bh = board.h;
    const int nStates = bw * bh * 8;
    if (nStates <= 0 || nStates > 4'000'000) return false;

    auto sid = [&](int x, int y, int di, int h) {
        return (((y - board.y0) * bw + (x - board.x0)) * 4 + di) * 2 + h;
    };
    auto hCost = [&](int x, int y) {
        return 10 * (std::abs(gx - x) + std::abs(gy - y));
    };
    auto tileOk = [&](int x, int y) {
        if (x == gx && y == gy) return true;
        if (!board.in(x, y)) return false;
        return !(board.f(x, y) & (fbpg::RouterBoard::Occupied | fbpg::RouterBoard::FedInto | fbpg::RouterBoard::Grabbed));
    };

    std::vector<int> gCost(nStates, INT_MAX / 4), parent(nStates, -1);
    using QItem = std::pair<int, int>;
    std::priority_queue<QItem, std::vector<QItem>, std::greater<QItem>> pq;
    int initDi = fbpg::dirIndex(startDir);
    int s0 = sid(sx, sy, initDi, 0);
    gCost[s0] = 0;
    pq.push({hCost(sx, sy), s0});

    int bestGoal = -1;
    int exp = 0;
    constexpr int kMaxExp = 25000;
    while (!pq.empty() && exp < kMaxExp) {
        auto [f, s] = pq.top(); pq.pop();
        int isH = s & 1, di = (s >> 1) & 3, cell = s >> 3;
        int x = board.x0 + (cell % bw), y = board.y0 + (cell / bw);
        int curD = fbpg::kDirs[di];
        if (x == gx && y == gy && !isH) {
            bestGoal = s;
            break;
        }
        if (f - hCost(x, y) > gCost[s]) continue;
        ++exp;

        for (int ndi = 0; ndi < 4; ++ndi) {
            int nd = fbpg::kDirs[ndi];
            if (isH && nd != curD) continue;
            if (nd == fbpg::opposite(curD)) continue;
            int nx = x + fbpg::dxOf(nd), ny = y + fbpg::dyOf(nd);
            if (!tileOk(nx, ny)) continue;
            if (nx == gx && ny == gy && nd != goalDir && goalDir >= 0) continue;
            // High turn penalty (18 vs step 10) keeps routes straight along corridors.
            int ng = gCost[s] + 10 + (nd != curD ? 18 : 0);
            int ns = sid(nx, ny, ndi, 0);
            if (ng < gCost[ns]) {
                gCost[ns] = ng; parent[ns] = s;
                pq.push({ng + hCost(nx, ny), ns});
            }
        }
        if (!isH && !(x == sx && y == sy)) {
            bool horiz = (curD == Direction::East || curD == Direction::West);
            auto& tun = horiz ? tunnelH : tunnelV;
            unsigned bit = (ugId < 31) ? (1u << ugId) : 1u;
            if (!(tun[board.at(x, y)] & bit)) {
                for (int k = 2; k <= ugMax; ++k) {
                    int ex = x + k * fbpg::dxOf(curD), ey = y + k * fbpg::dyOf(curD);
                    if (!board.in(ex, ey)) break;
                    int mx = x + (k - 1) * fbpg::dxOf(curD), my = y + (k - 1) * fbpg::dyOf(curD);
                    int mid = board.at(mx, my);
                    if ((tun[mid] & bit) ||
                        (board.ugName[mid] == ugId && (board.ugDir[mid] == curD || board.ugDir[mid] == fbpg::opposite(curD))))
                        break;
                    if (ex == gx && ey == gy) continue; // arrive on surface belt
                    if (!tileOk(ex, ey)) continue;
                    if (tun[board.at(ex, ey)] & bit) continue;
                    int ng = gCost[s] + 10 * k + 24;
                    int ns = sid(ex, ey, di, 1);
                    if (ng < gCost[ns]) {
                        gCost[ns] = ng; parent[ns] = s;
                        pq.push({ng + hCost(ex, ey), ns});
                    }
                }
            }
        }
    }
    if (bestGoal < 0) return false;

    outSteps.clear();
    for (int cur = bestGoal; cur >= 0; cur = parent[cur]) {
        int isH = cur & 1, di = (cur >> 1) & 3, cell = cur >> 3;
        outSteps.push_back({board.x0 + (cell % bw), board.y0 + (cell / bw), fbpg::kDirs[di], isH != 0});
    }
    std::reverse(outSteps.begin(), outSteps.end());
    std::set<std::pair<int, int>> seen;
    for (const auto& st : outSteps)
        if (!seen.insert({st.x, st.y}).second) return false;
    return outSteps.size() >= 2;
}

} // namespace

LayoutInfo DataProcessor::humanLayout(const std::vector<ProductionStage>& stages,
                                      const std::unordered_map<std::string, std::string>& machineSelections,
                                      const GlobalSettings& settings) {
    // 1. Estimate peak solid belt flow across all stage outputs and recipe inputs
    //    so we pick ONE clean belt tier for the whole blueprint (upgrade-planner friendly).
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
    const std::string chosenUg = ugForBelt(chosenBelt);

    GlobalSettings hs = settings;
    hs.layoutMode = 2;
    hs.defaultBelt = chosenBelt;
    hs.maxBelt = chosenBelt;
    hs.squareFold = false;

    auto getNameFn = [this](const std::string& id) { return getItemName(id); };

    // Single-line pitch-2 fallback / small-line builder.
    auto buildSingleLine = [&]() -> LayoutInfo {
        LayoutInfo info = generateLayout(stages, machineSelections, hs, /*useChains=*/true, /*busPitch=*/2, /*finish=*/false, nullptr);
        if (!info.error.empty() || info.overlaps > 0 || !analyzeLoad(info, stages, *this).unreached.empty()) {
            GlobalSettings fb = settings;
            fb.layoutMode = 2;
            info = layoutBest(stages, machineSelections, fb, nullptr, true);
            info.layoutFallback = true;
            info.layoutBadge = "Human (fallback: Mode 2)";
            return info;
        }
        addOutLabels(info, stages, getNameFn);
        finishLayout(info, hs);
        info.layoutFallback = false;
        info.layoutBadge = "Human · " + chosenBelt + " · pitch 2";
        return info;
    };

    // 3. Modular Block Grid (only for solid-inter-module graphs with >= 4 stages).
    //    Fluid-heavy lines fall through cleanly to the single-line builder for now.
    bool anyFluidStage = false;
    std::unordered_map<std::string, int> prodIdx;
    for (size_t i = 0; i < stages.size(); ++i) {
        prodIdx[stages[i].itemId] = static_cast<int>(i);
        if (!isSolidItemId(stages[i].itemId)) anyFluidStage = true;
        auto rit = m_recipes.find(stages[i].recipeId);
        if (rit != m_recipes.end()) {
            for (const char* side : {"in", "out"}) {
                if (!rit->second.contains(side) || !rit->second[side].is_object()) continue;
                for (auto el = rit->second[side].begin(); el != rit->second[side].end(); ++el)
                    if (!isSolidItemId(el.key())) anyFluidStage = true;
            }
        }
    }

    if (stages.size() >= 4 && !anyFluidStage) {
        // Group each single-consumer solid stage into its consumer's module so
        // direct-insertion pairs stay together inside a clean rectangular block.
        std::vector<int> consumerCount(stages.size(), 0);
        std::vector<int> soleConsumer(stages.size(), -1);
        for (size_t i = 0; i < stages.size(); ++i) {
            auto rit = m_recipes.find(stages[i].recipeId);
            if (rit == m_recipes.end() || !rit->second.contains("in")) continue;
            for (auto el = rit->second["in"].begin(); el != rit->second["in"].end(); ++el) {
                auto pit = prodIdx.find(el.key());
                if (pit == prodIdx.end() || pit->second == static_cast<int>(i)) continue;
                ++consumerCount[pit->second];
                soleConsumer[pit->second] = static_cast<int>(i);
            }
        }

        // Merge only direct leaf pairs (depth 1) so multi-stage trees stay
        // decomposed into several clean, readable rectangular blocks.
        std::vector<int> parent(stages.size());
        std::vector<char> hasMerged(stages.size(), 0);
        for (size_t i = 0; i < stages.size(); ++i) parent[i] = static_cast<int>(i);
        auto find = [&](int x) {
            while (parent[x] != x) { parent[x] = parent[parent[x]]; x = parent[x]; }
            return x;
        };
        for (size_t i = 0; i < stages.size(); ++i) {
            int c = soleConsumer[i];
            if (consumerCount[i] == 1 && c > static_cast<int>(i) && stages[i].machinesExact <= 4.0 &&
                !hasMerged[i] && !hasMerged[c]) {
                parent[find(static_cast<int>(i))] = find(c);
                hasMerged[i] = hasMerged[c] = 1;
            }
        }
        std::map<int, std::vector<ProductionStage>> groups;
        for (size_t i = 0; i < stages.size(); ++i)
            groups[find(static_cast<int>(i))].push_back(stages[i]);

        // Only use grid packing when we actually have >= 2 independent modules.
        if (groups.size() >= 2) {
            std::vector<ModBox> mods;
            mods.reserve(groups.size());
            bool modsOk = true;
            double totalArea = 0.0;
            int maxModW = 0;
            for (auto& [root, mStages] : groups) {
                ModBox mb;
                mb.stages = std::move(mStages);
                mb.layout = generateLayout(mb.stages, machineSelections, hs, /*useChains=*/true, /*busPitch=*/2, /*finish=*/false, nullptr);
                if (!mb.layout.error.empty() || mb.layout.overlaps > 0) { modsOk = false; break; }
                computeBounds(mb);
                totalArea += static_cast<double>(mb.w()) * mb.h();
                maxModW = std::max(maxModW, mb.w());
                mods.push_back(std::move(mb));
            }

            if (modsOk) {
                // Pack modules left-to-right into a near-square shelf grid with clean corridors.
                constexpr int kCorridor = 8;
                const int targetW = std::max(maxModW, static_cast<int>(std::ceil(std::sqrt(totalArea * 1.25))));
                int curX = 0, curY = 0, shelfH = 0;
                for (auto& mb : mods) {
                    if (curX > 0 && curX + mb.w() > targetW) {
                        curX = 0;
                        curY += shelfH + kCorridor;
                        shelfH = 0;
                    }
                    mb.ox = curX - mb.minX;
                    mb.oy = curY - mb.minY;
                    curX += mb.w() + kCorridor;
                    shelfH = std::max(shelfH, mb.h());
                }

                // Which items are produced by each module?
                std::unordered_map<std::string, int> modOfItem;
                for (size_t mi = 0; mi < mods.size(); ++mi)
                    for (const auto& st : mods[mi].stages) modOfItem[st.itemId] = static_cast<int>(mi);

                // Merge module entities into combined layout, keeping track of inter-module ports.
                LayoutInfo combined;
                combined.products = lineProducts(stages);
                struct Port { int mod; std::string item; int x, y; bool isExport; int panelIdx; };
                std::vector<Port> exports, imports;

                for (size_t mi = 0; mi < mods.size(); ++mi) {
                    const auto& mb = mods[mi];
                    std::unordered_set<std::string> modProds;
                    for (const auto& st : mb.stages) modProds.insert(st.itemId);
                    std::vector<int> panelAt;
                    const size_t entBase = combined.entities.size();
                    for (size_t ei = 0; ei < mb.layout.entities.size(); ++ei) {
                        BlueprintEntity e = mb.layout.entities[ei];
                        auto fp = mb.layout.footprints[ei];
                        e.x += mb.ox; e.y += mb.oy;
                        fp[0] += mb.ox; fp[1] += mb.oy;
                        e.entity_number = static_cast<int>(combined.entities.size()) + 1;
                        combined.entities.push_back(std::move(e));
                        combined.footprints.push_back(fp);
                        if (combined.entities.back().name == "display-panel")
                            panelAt.push_back(static_cast<int>(combined.entities.size()) - 1);
                    }
                    auto findPanelNear = [&](int x, int y) {
                        for (int pi : panelAt) {
                            const auto& fp = combined.footprints[pi];
                            if (std::abs(fp[0] - x) + std::abs(fp[1] - y) <= 2) return pi;
                        }
                        return -1;
                    };
                    std::set<std::pair<int, int>> seenExp;
                    std::unordered_set<std::string> exportedItems;
                    for (auto c : mb.layout.connections) {
                        c.from.first += mb.ox; c.from.second += mb.oy;
                        for (auto& t : c.to) { t.first += mb.ox; t.second += mb.oy; }
                        if (c.external && modOfItem.count(c.itemId) && modOfItem[c.itemId] != static_cast<int>(mi)) {
                            int pi = findPanelNear(c.from.first, c.from.second);
                            imports.push_back({static_cast<int>(mi), c.itemId, c.from.first, c.from.second, false, pi});
                            c.external = false;
                        } else if (!c.external && modProds.count(c.itemId) && !c.to.empty()) {
                            auto endPt = c.to.back();
                            if (seenExp.insert(endPt).second) {
                                exports.push_back({static_cast<int>(mi), c.itemId, endPt.first, endPt.second, true, -1});
                                exportedItems.insert(c.itemId);
                            }
                        }
                        combined.connections.push_back(std::move(c));
                    }
                    // Single-stage modules have no internal consumer connection for their
                    // product: pick the rightmost East/South output belt past the machines.
                    for (const auto& st : mb.stages) {
                        if (exportedItems.count(st.itemId) || !isSolidItemId(st.itemId)) continue;
                        int bestX = INT_MIN, bestY = 0;
                        bool found = false;
                        for (size_t ei = 0; ei < mb.layout.entities.size(); ++ei) {
                            const auto& e = mb.layout.entities[ei];
                            if (e.name.find("transport-belt") == std::string::npos) continue;
                            const auto& fp = mb.layout.footprints[ei];
                            int wx = fp[0] + mb.ox, wy = fp[1] + mb.oy;
                            if (!found || wx > bestX || (wx == bestX && wy > bestY)) {
                                bestX = wx; bestY = wy; found = true;
                            }
                        }
                        if (found && seenExp.insert({bestX, bestY}).second) {
                            exports.push_back({static_cast<int>(mi), st.itemId, bestX, bestY, true, -1});
                            exportedItems.insert(st.itemId);
                        }
                    }
                    (void)entBase;
                }

                // Remove obsolete import display-panels (they're internal highways now).
                std::set<int> dropPanels;
                for (const auto& imp : imports)
                    if (imp.panelIdx >= 0) dropPanels.insert(imp.panelIdx);
                if (!dropPanels.empty()) {
                    std::vector<BlueprintEntity> keepE;
                    std::vector<std::array<int, 4>> keepF;
                    for (size_t i = 0; i < combined.entities.size(); ++i) {
                        if (dropPanels.count(static_cast<int>(i))) continue;
                        combined.entities[i].entity_number = static_cast<int>(keepE.size()) + 1;
                        keepE.push_back(std::move(combined.entities[i]));
                        keepF.push_back(combined.footprints[i]);
                    }
                    combined.entities = std::move(keepE);
                    combined.footprints = std::move(keepF);
                }

                // Compute global board bounds with generous outer highway margin.
                int bx0 = INT_MAX, by0 = INT_MAX, bx1 = INT_MIN, by1 = INT_MIN;
                for (const auto& fp : combined.footprints) {
                    bx0 = std::min(bx0, fp[0]); by0 = std::min(by0, fp[1]);
                    bx1 = std::max(bx1, fp[0] + fp[2]); by1 = std::max(by1, fp[1] + fp[3]);
                }
                const int margin = 12;
                fbpg::RouterBoard board;
                board.init(bx0 - margin, by0 - margin, bx1 + margin, by1 + margin);
                for (size_t i = 0; i < combined.entities.size(); ++i)
                    board.addEntity(combined.entities[i], combined.footprints[i]);
                std::vector<unsigned> tunnelH(static_cast<size_t>(board.w) * board.h, 0);
                std::vector<unsigned> tunnelV(static_cast<size_t>(board.w) * board.h, 0);

                int ugMax = 5;
                if (m_fluidPorts.contains("underground_max") && m_fluidPorts["underground_max"].contains(chosenUg))
                    ugMax = m_fluidPorts["underground_max"][chosenUg].get<int>();
                const int ugId = board.nameId(chosenUg);

                // Route each imported port from its upstream module's export port along straight corridors.
                bool allRouted = true;
                for (const auto& imp : imports) {
                    // Find closest export for this item (other module).
                    int bestEi = -1, bestDist = INT_MAX;
                    for (size_t ei = 0; ei < exports.size(); ++ei) {
                        if (exports[ei].item != imp.item || exports[ei].mod == imp.mod) continue;
                        int d = std::abs(exports[ei].x - imp.x) + std::abs(exports[ei].y - imp.y);
                        if (d < bestDist) { bestDist = d; bestEi = static_cast<int>(ei); }
                    }
                    if (bestEi < 0) { allRouted = false; break; }
                    const auto& exp = exports[bestEi];
                    int sx = exp.x + 1, sy = exp.y; // step East off export belt
                    int gx = imp.x - 1, gy = imp.y; // arrive West of import belt, moving East
                    std::vector<EscStep> steps;
                    if (!routeOrthogonalBelt(board, tunnelH, tunnelV, sx, sy, Direction::East, gx, gy, Direction::East,
                                             ugId, ugMax, steps)) {
                        allRouted = false;
                        break;
                    }
                    for (size_t k = 0; k < steps.size(); ++k) {
                        bool isEnd = (k + 1 == steps.size());
                        BlueprintEntity be;
                        be.x = steps[k].x + 0.5;
                        be.y = steps[k].y + 0.5;
                        if (!isEnd && steps[k + 1].hop) {
                            be.name = chosenUg;
                            be.undergroundType = "input";
                            be.direction = steps[k + 1].dir;
                        } else if (steps[k].hop) {
                            be.name = chosenUg;
                            be.undergroundType = "output";
                            be.direction = steps[k].dir;
                            bool horiz = (steps[k].dir == Direction::East || steps[k].dir == Direction::West);
                            auto& tun = horiz ? tunnelH : tunnelV;
                            int x0 = steps[k - 1].x, y0 = steps[k - 1].y, x1 = steps[k].x, y1 = steps[k].y;
                            int sdx = (x1 > x0) ? 1 : (x1 < x0 ? -1 : 0);
                            int sdy = (y1 > y0) ? 1 : (y1 < y0 ? -1 : 0);
                            unsigned bit = (ugId < 31) ? (1u << ugId) : 1u;
                            for (int tx = x0, ty = y0; ; tx += sdx, ty += sdy) {
                                tun[board.at(tx, ty)] |= bit;
                                if (tx == x1 && ty == y1) break;
                            }
                        } else {
                            be.name = chosenBelt;
                            be.direction = isEnd ? Direction::East : steps[k + 1].dir;
                        }
                        be.entity_number = static_cast<int>(combined.entities.size()) + 1;
                        combined.entities.push_back(be);
                        combined.footprints.push_back({steps[k].x, steps[k].y, 1, 1});
                        board.addEntity(be, {steps[k].x, steps[k].y, 1, 1});
                    }
                    // Advance export port cursor so a second consumer doesn't collide on sx, sy.
                    exports[bestEi].x = steps.back().x;
                    exports[bestEi].y = steps.back().y;
                }

                if (allRouted) {
                    addOutLabels(combined, stages, getNameFn);
                    finishLayout(combined, hs);
                    if (combined.overlaps == 0 && analyzeLoad(combined, stages, *this).unreached.empty()) {
                        combined.layoutFallback = false;
                        combined.layoutBadge = "Human Grid · " + std::to_string(mods.size()) + " blocks · " + chosenBelt;
                        return combined;
                    }
                }
            }
        }
    }

    return buildSingleLine();
}

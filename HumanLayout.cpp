// Mode 5: Human / Tileable layout (GlobalSettings::layoutMode == 5).
//
// VLSI-inspired 6-stage deterministic pipeline (docs/mode5-architecture.md):
//   Stage 1: Exact sizing (dutyCap = 0.96, single-lane output belt sizing)
//   Stage 2: Direct-insertion motif matching (disjoint small-ratio solid pairs)
//   Stage 3: Sealed parametric macros with West/East pin stubs & Pareto shape curves
//   Stage 4: Sugiyama topological layering + 4-sweep barycenter + Stockmeyer exact DP
//   Stage 5: Hashimoto-Stevens Left-Edge channel routing (single-tier belts + UG crossings)
//   Stage 6: OUT: display-panel labels, finishLayout, and strict load/overlap verification.

#include "DataProcessor.h"
#include "GridRouter.h"
#include "LoadAnalysis.h"
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <cstdlib>
#include <functional>
#include <map>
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

std::string splitterForBelt(std::string belt) {
    const std::string from = "transport-belt";
    size_t pos = belt.find(from);
    if (pos != std::string::npos) belt.replace(pos, from.size(), "splitter");
    return belt;
}

struct Pin {
    std::string item;
    int x = 0, y = 0; // local macro coords (West wall x == minX, East wall x == maxX-1)
    int panelIdx = -1;
};

struct MacroVariant {
    LayoutInfo layout;
    int minX = 0, minY = 0, maxX = 0, maxY = 0;
    std::vector<Pin> imports; // West boundary pins (external inputs produced by earlier macros)
    std::vector<Pin> exports; // East boundary pins (products of this macro)
    int w() const { return maxX - minX; }
    int h() const { return maxY - minY; }
};

struct Macro {
    std::vector<ProductionStage> stages;
    std::vector<MacroVariant> variants; // Pareto-optimal (w, h) shape curve, sorted by w asc (h desc)
    int layer = 0;
    int chosenVar = 0;
    int ox = 0, oy = 0;
    double bary = 0.0;
    bool isPassThrough = false;
    std::string passItem;
};

void computeBounds(const LayoutInfo& l, int& minX, int& minY, int& maxX, int& maxY) {
    if (l.footprints.empty()) { minX = minY = 0; maxX = maxY = 1; return; }
    minX = minY = INT_MAX;
    maxX = maxY = INT_MIN;
    for (const auto& fp : l.footprints) {
        minX = std::min(minX, fp[0]);
        minY = std::min(minY, fp[1]);
        maxX = std::max(maxX, fp[0] + fp[2]);
        maxY = std::max(maxY, fp[1] + fp[3]);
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

// Seal a macro's import/export pins strictly onto its West (x = minX) and East (x = maxX-1) walls.
bool sealMacroVariant(MacroVariant& v, const std::vector<ProductionStage>& modStages,
                      const std::unordered_map<std::string, int>& modOfItem,
                      const std::unordered_set<std::string>& needExport, int myModIdx,
                      const std::string& beltName) {
    computeBounds(v.layout, v.minX, v.minY, v.maxX, v.maxY);
    std::set<std::pair<int, int>> occ;
    std::vector<int> panelIdxList;
    for (size_t i = 0; i < v.layout.footprints.size(); ++i) {
        const auto& fp = v.layout.footprints[i];
        for (int dx = 0; dx < fp[2]; ++dx)
            for (int dy = 0; dy < fp[3]; ++dy) occ.insert({fp[0] + dx, fp[1] + dy});
        if (v.layout.entities[i].name == "display-panel") panelIdxList.push_back(static_cast<int>(i));
    }
    auto findPanelNear = [&](int x, int y) {
        for (int pi : panelIdxList) {
            const auto& fp = v.layout.footprints[pi];
            if (std::abs(fp[0] - x) + std::abs(fp[1] - y) <= 2) return pi;
        }
        return -1;
    };

    for (const auto& c : v.layout.connections)
        if (c.external && modOfItem.count(c.itemId) && modOfItem.at(c.itemId) != myModIdx)
            v.imports.push_back({c.itemId, c.from.first, c.from.second, findPanelNear(c.from.first, c.from.second)});
    // By-products would need a way out of the block: the single line gives them one.
    for (const auto& p : v.layout.ports)
        if (p.byproduct) return false;
    // Each item others need leaves on its own export row at the right edge.
    std::unordered_set<std::string> exported;
    for (const auto& p : v.layout.ports)
        if (!p.import && !p.fluid && exported.insert(p.item).second) v.exports.push_back({p.item, p.x - 1, p.y, -1});
    for (const auto& st : modStages)
        if (needExport.count(st.itemId) && isSolidItemId(st.itemId) && !exported.count(st.itemId)) return false;

    // Remove temporary display-panels on imported pins so West stubs have clear runways.
    std::set<int> dropPanels;
    for (const auto& imp : v.imports)
        if (imp.panelIdx >= 0) dropPanels.insert(imp.panelIdx);
    if (!dropPanels.empty()) {
        std::vector<BlueprintEntity> keepE;
        std::vector<std::array<int, 4>> keepF;
        for (size_t i = 0; i < v.layout.entities.size(); ++i) {
            if (dropPanels.count(static_cast<int>(i))) {
                const auto& fp = v.layout.footprints[i];
                occ.erase({fp[0], fp[1]});
                continue;
            }
            v.layout.entities[i].entity_number = static_cast<int>(keepE.size()) + 1;
            keepE.push_back(std::move(v.layout.entities[i]));
            keepF.push_back(v.layout.footprints[i]);
        }
        v.layout.entities = std::move(keepE);
        v.layout.footprints = std::move(keepF);
        for (auto& imp : v.imports) imp.panelIdx = -1;
    }

    // Extend every import pin to the West wall (x = minX). If the direct West ray
    // is blocked (e.g. a bottom-entering raw input in PipelineLayout), drop cleanly
    // below the macro to a fresh clear row ry = maxY, enter from West, and turn North.
    for (auto& imp : v.imports) {
        bool straightOk = true;
        for (int x = imp.x - 1; x >= v.minX; --x) {
            if (occ.count({x, imp.y})) { straightOk = false; break; }
        }
        if (straightOk) {
            for (int x = imp.x - 1; x >= v.minX; --x) {
                BlueprintEntity be;
                be.entity_number = static_cast<int>(v.layout.entities.size()) + 1;
                be.name = beltName;
                be.x = x + 0.5;
                be.y = imp.y + 0.5;
                be.direction = Direction::East;
                v.layout.entities.push_back(std::move(be));
                v.layout.footprints.push_back({x, imp.y, 1, 1});
                occ.insert({x, imp.y});
            }
            imp.x = v.minX;
        } else {
            // Check clear vertical drop from imp.y + 1 down to v.maxY
            int ry = v.maxY;
            for (int y = imp.y + 1; y <= ry; ++y)
                if (occ.count({imp.x, y})) return false;
            for (int x = v.minX; x < imp.x; ++x) {
                BlueprintEntity be;
                be.entity_number = static_cast<int>(v.layout.entities.size()) + 1;
                be.name = beltName;
                be.x = x + 0.5;
                be.y = ry + 0.5;
                be.direction = Direction::East;
                v.layout.entities.push_back(std::move(be));
                v.layout.footprints.push_back({x, ry, 1, 1});
                occ.insert({x, ry});
            }
            for (int y = ry; y > imp.y; --y) {
                BlueprintEntity be;
                be.entity_number = static_cast<int>(v.layout.entities.size()) + 1;
                be.name = beltName;
                be.x = imp.x + 0.5;
                be.y = y + 0.5;
                be.direction = Direction::North;
                v.layout.entities.push_back(std::move(be));
                v.layout.footprints.push_back({imp.x, y, 1, 1});
                occ.insert({imp.x, y});
            }
            imp.x = v.minX;
            imp.y = ry;
            v.maxY = ry + 1;
        }
    }
    for (auto& exp : v.exports) {
        // Ensure the export belt itself faces East before extending.
        for (size_t i = 0; i < v.layout.footprints.size(); ++i) {
            if (v.layout.footprints[i][0] == exp.x && v.layout.footprints[i][1] == exp.y &&
                v.layout.entities[i].name.find("transport-belt") != std::string::npos) {
                v.layout.entities[i].direction = Direction::East;
                break;
            }
        }
        for (int x = exp.x + 1; x <= v.maxX - 1; ++x) {
            if (occ.count({x, exp.y})) return false; // buried export cannot reach East wall cleanly
            BlueprintEntity be;
            be.entity_number = static_cast<int>(v.layout.entities.size()) + 1;
            be.name = beltName;
            be.x = x + 0.5;
            be.y = exp.y + 0.5;
            be.direction = Direction::East;
            v.layout.entities.push_back(std::move(be));
            v.layout.footprints.push_back({x, exp.y, 1, 1});
            occ.insert({x, exp.y});
        }
        exp.x = v.maxX - 1;
    }
    computeBounds(v.layout, v.minX, v.minY, v.maxX, v.maxY);
    return true;
}

// Stockmeyer exact DP over a list of layer shape curves combined vertically (V cut),
// where each layer's curve is itself the H-cut combination of its modules' Pareto curves.
struct ShapeChoice {
    int w = 0, h = 0;
    std::vector<int> varIdx; // per-module variant index
};

std::vector<ShapeChoice> prunePareto(std::vector<ShapeChoice> pts) {
    std::sort(pts.begin(), pts.end(), [](const ShapeChoice& a, const ShapeChoice& b) {
        return a.w != b.w ? a.w < b.w : a.h < b.h;
    });
    std::vector<ShapeChoice> out;
    for (auto& p : pts) {
        if (!out.empty() && out.back().h <= p.h) continue; // dominated
        out.push_back(std::move(p));
    }
    return out;
}

// H-cut: stack modules vertically inside one layer with gap gH.
std::vector<ShapeChoice> combineLayerH(const std::vector<Macro>& macros, const std::vector<int>& layerMods, int gH) {
    std::vector<ShapeChoice> cur;
    for (size_t idx = 0; idx < layerMods.size(); ++idx) {
        const auto& m = macros[layerMods[idx]];
        if (idx == 0) {
            for (size_t vi = 0; vi < m.variants.size(); ++vi)
                cur.push_back({m.variants[vi].w(), m.variants[vi].h(), {static_cast<int>(vi)}});
        } else {
            std::vector<ShapeChoice> next;
            for (const auto& a : cur) {
                for (size_t vi = 0; vi < m.variants.size(); ++vi) {
                    ShapeChoice sc;
                    sc.w = std::max(a.w, m.variants[vi].w());
                    sc.h = a.h + gH + m.variants[vi].h();
                    sc.varIdx = a.varIdx;
                    sc.varIdx.push_back(static_cast<int>(vi));
                    next.push_back(std::move(sc));
                }
            }
            cur = prunePareto(std::move(next));
        }
    }
    return cur;
}

// Hashimoto-Stevens Left-Edge channel track packer:
// packs vertical intervals [yMin, yMax] into minimum number of non-overlapping tracks.
struct ChannelNet {
    std::string item;
    int srcY = 0;
    std::vector<int> dstYs;
    int yMin = 0, yMax = 0;
    int track = 0;
};

int assignLeftEdgeTracks(std::vector<ChannelNet>& nets) {
    std::vector<int> order(nets.size());
    for (size_t i = 0; i < nets.size(); ++i) order[i] = static_cast<int>(i);
    std::sort(order.begin(), order.end(), [&](int a, int b) {
        return nets[a].yMin != nets[b].yMin ? nets[a].yMin < nets[b].yMin : nets[a].yMax < nets[b].yMax;
    });
    std::vector<int> trackEnd; // last occupied y on each track
    for (int ni : order) {
        int placed = -1;
        for (size_t t = 0; t < trackEnd.size(); ++t) {
            if (trackEnd[t] + 1 < nets[ni].yMin) { // 1-tile vertical clearance between distinct nets
                placed = static_cast<int>(t);
                trackEnd[t] = nets[ni].yMax;
                break;
            }
        }
        if (placed < 0) {
            placed = static_cast<int>(trackEnd.size());
            trackEnd.push_back(nets[ni].yMax);
        }
        nets[ni].track = placed;
    }
    return static_cast<int>(trackEnd.size());
}

} // namespace

LayoutInfo DataProcessor::humanLayout(const std::vector<ProductionStage>& stages,
                                      const std::unordered_map<std::string, std::string>& machineSelections,
                                      const GlobalSettings& settings) const {
    // -------------------------------------------------------------------------
    // Stage 1: Exact Throughput & Single-Lane-Aware Belt Sizing
    // -------------------------------------------------------------------------
    // A single column of machines dropping onto one side of a belt can fill at
    // most 0.5 * beltSpeed (one lane). Size the single belt tier to carry both
    // total solid flow AND 2x peak single-stage output rate so no single-lane
    // output belt saturates (fixes the 15/17 = 88% copper-cable lane cap on RCU).
    double peakSolidRate = 0.0;
    double peakSingleLaneOut = 0.0;
    double byProductRate = 0.0;
    for (const auto& st : stages) {
        if (isSolidItemId(st.itemId)) {
            peakSolidRate = std::max(peakSolidRate, st.targetRate);
            peakSingleLaneOut = std::max(peakSingleLaneOut, st.targetRate);
        }
        auto rit = m_recipes.find(st.recipeId);
        if (rit == m_recipes.end() || !rit->second.contains("in") || !rit->second["in"].is_object()) continue;
        double made = 0.0;
        if (rit->second.contains("out") && rit->second["out"].is_object() && rit->second["out"].contains(st.itemId))
            made = rit->second["out"][st.itemId].get<double>();
        if (made <= 0.0) continue;
        const double craftsPerSec = st.targetRate / made;
        for (const auto& [outId, qty] : rit->second["out"].items()) // by-products share one lane
            if (outId != st.itemId && isSolidItemId(outId) && qty.is_number())
                byProductRate += craftsPerSec * std::max(0.0, netYield(rit->second, outId));
        for (const auto& [inId, qty] : rit->second["in"].items()) {
            if (!isSolidItemId(inId) || !qty.is_number()) continue;
            peakSolidRate = std::max(peakSolidRate, craftsPerSec * qty.get<double>());
        }
    }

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
        double minNeed = std::max({defaultSpeed, peakSolidRate / 0.95, peakSingleLaneOut * 2.0});
        // Worth a faster belt when there is one: without it the copies do not stack.
        if (2.0 * byProductRate <= cands.back().speed) minNeed = std::max(minNeed, 2.0 * byProductRate);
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
    const std::string chosenSpl = splitterForBelt(chosenBelt);

    GlobalSettings hs = settings;
    hs.layoutMode = 2;
    hs.dutyCap = 0.96; // Stage 1: headroom against 1.00-duty backpressure jitter
    hs.defaultBelt = chosenBelt;
    hs.maxBelt = chosenBelt;
    hs.squareFold = false;

    auto getNameFn = [this](const std::string& id) { return getItemName(id); };
    const double chosenBeltSpeed = getBeltSpeed(chosenBelt);

    // Wrap a validated, unfinalized Mode 5 layout with:
    //  1. Continuous North->South pass-through input rails in the West: belts (2x1 splitters
    //     tap in) and pipes (one pump per copy, so the stack stays under the game's 320-tile
    //     limit for a pipe network)
    //  2. Continuous North->South collector rails in the East for every product and every
    //     fluid that has to leave (with OUT: labels)
    //  3. Seam-aligned electric pole spine so stamped copies at (0, +H) auto-wire power
    //  4. Factorio 2.0 relative snap-to-grid (tileW x tileH) and max repeat count badge.
    // Returns the layout unchanged when something the line needs or makes gets no rail:
    // copies would then not work by stacking alone. pumpRuns: pumps in the pipes between
    // rail and core as well, for lines too wide for one pipe network.
    auto wrapTileable = [&](const LayoutInfo& base, const std::string& prefix, bool pumpRuns) -> LayoutInfo {
        std::string why;
        auto giveUp = [&](const std::string& reason) -> const LayoutInfo& {
            if (std::getenv("FBPG_TILE_DEBUG")) std::fprintf(stderr, "TILE %s no: %s\n", stages.empty() ? "" : stages.back().itemId.c_str(), reason.c_str());
            return base;
        };
        if (settings.trainStations) return giveUp("train stations");
        LayoutInfo tiled = base;
        int coreX0 = 0, coreY0 = 0, coreX1 = 0, coreY1 = 0;
        computeBounds(tiled, coreX0, coreY0, coreX1, coreY1);
        if (tiled.footprints.empty() || coreX1 <= coreX0 || coreY1 <= coreY0) return giveUp("empty");

        std::set<std::pair<int, int>> occ;
        std::map<std::pair<int, int>, int> panelAt;
        for (size_t i = 0; i < tiled.footprints.size(); ++i) {
            const auto& fp = tiled.footprints[i];
            for (int dx = 0; dx < fp[2]; ++dx)
                for (int dy = 0; dy < fp[3]; ++dy) occ.insert({fp[0] + dx, fp[1] + dy});
            if (tiled.entities[i].name == "display-panel") panelAt[{fp[0], fp[1]}] = static_cast<int>(i);
        }

        // What one copy takes from each input (items/s at the tile where it enters).
        std::map<std::pair<int, int>, double> flowAt;
        {
            const LoadReport rep = analyzeLoad(base, stages, *this);
            for (const auto& b : rep.belts) flowAt[{b.x, b.y}] = b.flow;
            for (const auto& p : rep.pipes) flowAt[{p.x, p.y}] = p.flow;
        }

        // Inputs, one entry per place they enter. Belts get a rail each; all entries of
        // a fluid share one.
        struct Entry {
            std::string item;
            bool fluid = false;
            int connIdx = -1, sx = 0, sy = 0; // the core's first tile
            bool fromWest = true;
            double rate = 0.0;
            int rx = 0, tapY = 0;
        };
        std::vector<Entry> ins;
        std::set<int> dropPanels;
        std::set<std::pair<int, int>> seenFrom;
        for (size_t ci = 0; ci < tiled.connections.size(); ++ci) {
            const auto& c = tiled.connections[ci];
            if (!c.external || !seenFrom.insert(c.from).second) continue;
            Entry e;
            e.item = c.itemId;
            e.fluid = !isSolidItemId(c.itemId);
            e.connIdx = static_cast<int>(ci);
            e.sx = c.from.first;
            e.sy = c.from.second;
            e.rate = flowAt.count(c.from) ? flowAt[c.from] : 0.0;
            for (auto at : {std::make_pair(e.sx - 1, e.sy), std::make_pair(e.sx, e.sy + 1)}) {
                auto p = panelAt.find(at);
                if (p == panelAt.end()) continue;
                dropPanels.insert(p->second);
                occ.erase(at);
                break;
            }
            ins.push_back(std::move(e));
        }
        for (auto& e : ins)
            for (int x = e.sx - 1; x >= coreX0 && e.fromWest; --x) e.fromWest = !occ.count({x, e.sy});

        // Outputs: every solid product on its export belt, every fluid left over.
        struct Exit { std::string item; bool fluid = false, down = false, byproduct = false; int tx = 0, ty = 0; double rate = 0.0; int ex = 0, rowY = 0; };
        std::vector<Exit> outs;
        std::set<std::string> solidOut;
        std::string byText; // the label of the by-product belt
        for (const auto& p : tiled.ports) {
            if (p.import) continue;
            Exit x{p.item, p.fluid, p.down, p.byproduct, p.x, p.y, p.rate, 0, p.y};
            if (p.byproduct) {
                x.tx = p.x - 1;
                auto pl = panelAt.find({p.x, p.y});
                if (pl != panelAt.end()) {
                    byText = tiled.entities[pl->second].text;
                    dropPanels.insert(pl->second);
                    occ.erase({p.x, p.y});
                }
                if (2.0 * x.rate > chosenBeltSpeed + 1e-6) return giveUp("by-products over one lane");
            } else if (p.fluid) {
                auto pl = panelAt.find({p.x, p.y});
                if (pl != panelAt.end()) { dropPanels.insert(pl->second); occ.erase({p.x, p.y}); }
            } else {
                if (!solidOut.insert(p.item).second) continue;
                x.tx = p.x - 1; // the belt's last tile
                for (const auto& st : stages) if (st.itemId == p.item) x.rate += st.targetRate;
                if (2.0 * x.rate > chosenBeltSpeed + 1e-6) return giveUp("product over one lane");
            }
            outs.push_back(std::move(x));
        }
        for (const auto& item : tiled.products) {
            if (isSolidItemId(item) ? !solidOut.count(item)
                                    : std::none_of(outs.begin(), outs.end(), [&](const Exit& x) { return x.item == item; }))
                return giveUp("no exit for " + item);
        }
        if (ins.empty() && outs.empty()) return giveUp("nothing to connect");

        if (!dropPanels.empty()) {
            std::vector<BlueprintEntity> keepE;
            std::vector<std::array<int, 4>> keepF;
            for (size_t i = 0; i < tiled.entities.size(); ++i) {
                if (dropPanels.count(static_cast<int>(i))) continue;
                keepE.push_back(std::move(tiled.entities[i]));
                keepF.push_back(tiled.footprints[i]);
            }
            tiled.entities = std::move(keepE);
            tiled.footprints = std::move(keepF);
        }

        // How many copies a rail supplies. Products are side-loaded onto their rail and fill
        // one lane only.
        double copies = 1e9;
        std::string limitItem;
        auto limit = [&](double cap, double rate, const std::string& item) {
            if (rate <= 1e-9 || cap / rate >= copies) return;
            copies = cap / rate;
            limitItem = item;
        };
        for (const auto& e : ins) if (!e.fluid) limit(chosenBeltSpeed, e.rate, e.item);
        for (const auto& x : outs) if (!x.fluid) limit(chosenBeltSpeed / 2.0, x.rate, x.item);
        std::map<std::string, double> fluidIn, fluidOut;
        for (const auto& e : ins) // the load of a network, not of one entry into it
            if (e.fluid) fluidIn[e.item] += e.rate;
        for (const auto& x : outs) if (x.fluid) fluidOut[x.item] += x.rate;
        const double beltCopies = std::max(1.0, std::floor(std::min(copies, 1e4) + 1e-6));
        auto pumpFor = [&](double rate) { return selectPumpForRate(rate * beltCopies); };
        for (const auto* m : {&fluidIn, &fluidOut})
            for (const auto& [item, rate] : *m) limit(std::min(pumpRateOf(pumpFor(rate)), kPipeCapacity), rate, item);

        if (copies < 1.0 - 1e-6) return giveUp("one copy already needs more than a rail of " + limitItem);

        // Rows below the core for what enters or leaves there. Inputs leftmost first and
        // exits rightmost first: then no riser crosses a row of its own group.
        std::vector<Entry*> below;
        for (auto& e : ins) if (!e.fromWest) below.push_back(&e);
        std::sort(below.begin(), below.end(), [](const Entry* a, const Entry* b) { return a->sx < b->sx; });
        std::vector<Exit*> down;
        for (auto& x : outs) if (x.down) down.push_back(&x);
        std::sort(down.begin(), down.end(), [](const Exit* a, const Exit* b) { return a->tx > b->tx; });
        int row = coreY1 + 1;
        for (auto& e : ins) e.tapY = e.sy;
        for (auto* e : below) { e->tapY = row; row += 2; }
        for (auto* x : down) { x->rowY = row; row += 2; }
        // North seam: labels and splitter heads; with fluids also the inlet pipe and its pump.
        const int tileY0 = coreY0 - (fluidIn.empty() ? 2 : 3);
        const int tileY1 = std::max(row + 1, coreY1 + 2) + (fluidOut.empty() ? 0 : 2);
        const int H = tileY1 - tileY0;

        int ugMax = 5;
        if (m_fluidPorts.contains("underground_max") && m_fluidPorts["underground_max"].contains(chosenUg))
            ugMax = m_fluidPorts["underground_max"][chosenUg].get<int>();
        const PipeNames pn = pipesFor(settings.surface);

        // Pole parameters for seam-aligned power spine (match finishLayout's pole selection).
        std::string poleName;
        int poleSize = 1;
        double poleWire = 7.5;
        if (m_fluidPorts.contains("poles") && m_fluidPorts["poles"].is_object()) {
            const auto& poles = m_fluidPorts["poles"];
            for (const std::string& cand : {hs.defaultPole, std::string("substation"),
                                            std::string("medium-electric-pole"), std::string("small-electric-pole")}) {
                if (!cand.empty() && poles.contains(cand)) {
                    poleName = cand;
                    poleSize = poles[cand].value("size", 1);
                    poleWire = poles[cand].value("wire", 7.5);
                    break;
                }
            }
        }
        const int poleGap = poleSize + 1; // dedicated seam-pole column just West of coreX0

        std::set<std::pair<int, int>> pipeTiles; // every pipe-like tile, for the neighbour check
        for (size_t i = 0; i < tiled.entities.size(); ++i)
            if (tiled.entities[i].name.find("pipe") != std::string::npos)
                pipeTiles.insert({tiled.footprints[i][0], tiled.footprints[i][1]});
        auto place = [&](const std::string& name, int x, int y, int w, int h, int dir, const std::string& ugType = "") -> BlueprintEntity& {
            BlueprintEntity be;
            be.name = name;
            be.x = x + w / 2.0;
            be.y = y + h / 2.0;
            be.direction = dir;
            be.undergroundType = ugType;
            tiled.entities.push_back(std::move(be));
            tiled.footprints.push_back({x, y, w, h});
            for (int dx = 0; dx < w; ++dx)
                for (int dy = 0; dy < h; ++dy)
                    if (!occ.insert({x + dx, y + dy}).second)
                        why = name + " on a taken tile at " + std::to_string(x + dx) + ", " + std::to_string(y + dy);
            if (name == pn.pipe || name == pn.toGround) pipeTiles.insert({x, y});
            return tiled.entities.back();
        };
        auto placePanel = [&](int x, int y, const std::string& text, const std::string& itemId) {
            if (occ.count({x, y})) return;
            BlueprintEntity& lbl = place("display-panel", x, y, 1, 1, Direction::North);
            lbl.text = text;
            size_t dash = itemId.find('-');
            lbl.iconName = dash != std::string::npos ? itemId.substr(dash + 1) : itemId;
            lbl.iconType = isSolidItemId(itemId) ? "item" : "fluid";
        };
        auto outText = [&](const std::string& item, double rate) {
            char buf[96];
            std::snprintf(buf, sizeof(buf), "OUT: %s %.1f/s", getItemName(item).c_str(), rate);
            return std::string(buf);
        };

        // Reserve rail columns: belts 3 tiles each (rail, splitter, gap), pipes 2, further out.
        const int poleX = coreX0 - poleGap;
        std::set<int> railCols;
        std::set<std::pair<int, int>> splitterTiles; // of rails still to come
        int west = poleX - 2;
        std::vector<Entry*> beltIns;
        for (auto& e : ins) if (!e.fluid) beltIns.push_back(&e);
        for (size_t i = beltIns.size(); i-- > 0;) { west -= 3; beltIns[i]->rx = west; railCols.insert(west); }
        std::map<std::string, int> fluidInX, fluidOutX;
        for (const auto& [item, rate] : fluidIn) { west -= 2; fluidInX[item] = west; }
        int east = coreX1;
        std::set<int> outCols;
        for (auto& x : outs) if (!x.fluid) { east += 2; x.ex = east; outCols.insert(east); }
        for (const auto& [item, rate] : fluidOut) { east += 2; fluidOutX[item] = east; }

        // Place seam-aligned electric pole spine along poleX (top seam, bottom seam, and intermediate).
        if (!poleName.empty() && poleWire >= 3.0) {
            const int stepY = std::max(poleSize + 1, static_cast<int>(std::floor(poleWire)) - 1);
            std::vector<int> poleYs;
            for (int y = tileY0; y < tileY1 - poleSize; y += stepY) poleYs.push_back(y);
            if (poleYs.empty() || poleYs.back() != tileY1 - poleSize) poleYs.push_back(tileY1 - poleSize);
            for (int py : poleYs) {
                bool isFree = true;
                for (int dx = 0; dx < poleSize; ++dx)
                    for (int dy = 0; dy < poleSize; ++dy)
                        if (occ.count({poleX + dx, py + dy})) isFree = false;
                if (isFree) place(poleName, poleX, py, poleSize, poleSize, Direction::North);
            }
        }

        // Helper: lay straight East belt from x0..x1 at row y, hopping underground over occupied tiles.
        auto layEastHop = [&](int x0, int x1, int y) -> bool {
            for (int x = x0; x <= x1; ++x) {
                auto blocked = [&](int c) { return occ.count({c, y}) || railCols.count(c) || splitterTiles.count({c, y}); };
                if (!blocked(x)) {
                    place(chosenBelt, x, y, 1, 1, Direction::East);
                } else {
                    int inX = x - 1;
                    int outX = x + 1;
                    while (outX <= x1 && blocked(outX)) ++outX;
                    if (inX < x0 || outX > x1 || outX - inX > ugMax) return false;
                    for (size_t i = tiled.entities.size(); i-- > 0;) {
                        if (tiled.footprints[i][0] == inX && tiled.footprints[i][1] == y) {
                            if (tiled.entities[i].name != chosenBelt) return false; // no tile between two hops
                            tiled.entities[i].name = chosenUg;
                            tiled.entities[i].undergroundType = "input";
                            tiled.entities[i].direction = Direction::East;
                            break;
                        }
                    }
                    place(chosenUg, outX, y, 1, 1, Direction::East, "output");
                    x = outX;
                }
            }
            return true;
        };
        // Helper: lay a belt North from y0 up to y1, hopping underground over occupied tiles.
        // Both ends stay plain belt: the first is fed from the side.
        auto layNorthHop = [&](int x, int y0, int y1) -> bool {
            for (int y = y0; y >= y1; --y) {
                if (occ.count({x, y})) return false;
                if (y == y1 || !occ.count({x, y - 1})) {
                    place(chosenBelt, x, y, 1, 1, Direction::North);
                    continue;
                }
                if (y == y0) return false;
                int o = y - 1;
                while (o >= y1 && occ.count({x, o})) --o;
                if (o < y1 || y - o > ugMax) return false;
                place(chosenUg, x, y, 1, 1, Direction::North, "input");
                place(chosenUg, x, o, 1, 1, Direction::North, "output");
                y = o;
            }
            return true;
        };
        // Helper: pipe from a to b (a < b) along a row or column, underground pair after
        // pair: open only at its two ends, passing under whatever else is there.
        constexpr int kShortRun = 24;
        auto layPipeRun = [&](bool horizontal, int fixed, int a, int b, const std::string& pump) -> bool {
            auto taken = [&](int v) { return occ.count(horizontal ? std::make_pair(v, fixed) : std::make_pair(fixed, v)) > 0; };
            struct Piece { int at, len; bool pump; };
            std::vector<Piece> pieces;
            // Fewest pairs covering s..e; false when no chain of free tiles does.
            auto cover = [&](int s, int e, bool keep) -> bool {
                const int n = e - s + 1;
                if (n < 2) return n == 0;
                std::vector<int> cost(n + 1, INT_MAX), from(n + 1, -1); // cost[k]: pairs that cover the first k tiles
                cost[0] = 0;
                for (int k = 0; k < n; ++k) {
                    if (cost[k] == INT_MAX || taken(s + k)) continue;
                    for (int q = k + 1; q < n && q - k <= pn.toGroundMax; ++q)
                        if (!taken(s + q) && cost[k] + 1 < cost[q + 1]) { cost[q + 1] = cost[k] + 1; from[q + 1] = k; }
                }
                if (cost[n] == INT_MAX) return false;
                for (int k = n; k > 0 && keep; k = from[k]) pieces.push_back({s + from[k], k - from[k], false});
                return true;
            };
            int s = a;
            if (horizontal && pumpRuns && b - a + 1 > kShortRun) {
                // One pump beside each end, so neither the rail nor the core has to carry the
                // run in its own network, and more in between on a very long one.
                auto pumpIn = [&](int first, int last) { // the first place from `first` towards `last`
                    const int step = first <= last ? 1 : -1;
                    for (int p = first; p != last + step; p += step) {
                        if (p < s + 2 || p + 1 > b - 2 || taken(p) || taken(p + 1) || !cover(s, p - 1, false)) continue;
                        cover(s, p - 1, true);
                        pieces.push_back({p, 2, true});
                        s = p + 2;
                        return true;
                    }
                    return false;
                };
                if (!pumpIn(a + 2, a + 200)) return false;
                while (b - s > 240)
                    if (!pumpIn(s + 200, s + 40)) return false;
                pumpIn(b - 3, std::max(s + 2, b - kShortRun)); // short of it the last stretch counts to the core
            }
            if (!cover(s, b, true)) return false;
            for (const auto& p : pieces) {
                if (p.pump) { place(pump, p.at, fixed, 2, 1, Direction::East); continue; }
                for (auto [v, first] : {std::make_pair(p.at, true), std::make_pair(p.at + p.len - 1, false)})
                    place(pn.toGround, horizontal ? v : fixed, horizontal ? fixed : v, 1, 1,
                          horizontal ? (first ? Direction::West : Direction::East) : (first ? Direction::North : Direction::South));
            }
            return true;
        };
        std::vector<std::pair<int, int>> elbows; // plain pipes that turn a run: only their own run may touch them
        auto layRail = [&](int x, const std::string& pump, int pumpY) {
            for (int y = tileY0; y < tileY1; ++y) {
                if (y == pumpY) { place(pump, x, y, 1, 2, Direction::South); ++y; }
                else place(pn.pipe, x, y, 1, 1, Direction::North);
            }
        };

        // West belt rails + splitter taps.
        for (const auto* e : beltIns) {
            splitterTiles.insert({e->rx + 1, e->tapY - 1});
            splitterTiles.insert({e->rx + 1, e->tapY});
        }
        for (const auto* e : beltIns) {
            const int rx = e->rx;
            const int splY = e->tapY - 1;
            if (splY < tileY0 || splY + 1 >= tileY1) return giveUp("no row for a splitter");
            for (int y = tileY0; y < tileY1; ++y) {
                if (y == splY) place(chosenSpl, rx, y, 2, 1, Direction::South);
                else place(chosenBelt, rx, y, 1, 1, Direction::South);
            }
            // North seam label inside tile box
            placePanel(rx + 1, tileY0, "IN: " + getItemName(e->item), e->item);
            // Tap right output of splitter (rx+1, tapY) moving East to core input
            place(chosenBelt, rx + 1, e->tapY, 1, 1, Direction::East);
            if (rx + 2 <= e->sx - 1 && !layEastHop(rx + 2, e->sx - 1, e->tapY)) return giveUp("belt tap blocked");
            // Entering from below: turn North into the core's first tile.
            if (!e->fromWest && !layNorthHop(e->sx, e->tapY, e->sy + 1)) return giveUp("belt riser blocked");
            tiled.connections[e->connIdx].from = {rx, tileY0};
        }

        // East belt rails: extend each export belt straight East, side-loading its rail.
        railCols = outCols;
        splitterTiles.clear();
        for (const auto& x : outs) {
            if (x.fluid) continue;
            for (int y = tileY0; y < tileY1; ++y) place(chosenBelt, x.ex, y, 1, 1, Direction::South);
            for (size_t i = 0; i < tiled.footprints.size(); ++i) {
                if (tiled.footprints[i][0] == x.tx && tiled.footprints[i][1] == x.ty &&
                    tiled.entities[i].name.find("transport-belt") != std::string::npos) {
                    tiled.entities[i].direction = Direction::East;
                    break;
                }
            }
            if (x.tx + 1 <= x.ex - 1 && !layEastHop(x.tx + 1, x.ex - 1, x.ty)) return giveUp("product belt blocked");
            if (x.byproduct)
                for (auto& c : tiled.connections)
                    if (c.byproduct && c.itemId.rfind("fluid-", 0) != 0) c.to = {{x.ex, tileY1 - 1}}; // where they leave now
            placePanel(x.ex + 1, tileY1 - 1, x.byproduct ? byText : outText(x.item, x.rate), x.item);
        }

        // Pipe rails, all placed before any tap so the taps pass under them.
        for (const auto& [item, x] : fluidInX) {
            layRail(x, pumpFor(fluidIn[item]), tileY0 + 1);
            placePanel(x + 1, tileY0, "IN: " + getItemName(item), item);
        }
        for (const auto& [item, x] : fluidOutX) {
            layRail(x, pumpFor(fluidOut[item]), tileY1 - 3);
            placePanel(x + 1, tileY1 - 1, outText(item, fluidOut[item]), item);
        }
        for (const auto& e : ins) {
            if (!e.fluid) continue;
            if (e.tapY < tileY0 + 3) return giveUp("fluid enters beside the pump");
            if (!layPipeRun(true, e.tapY, fluidInX[e.item] + 1, e.sx - 1, selectPumpForRate(e.rate))) return giveUp("pipe tap blocked");
            if (!e.fromWest) {
                place(pn.pipe, e.sx, e.tapY, 1, 1, Direction::North);
                elbows.push_back({e.sx, e.tapY});
                if (!layPipeRun(false, e.sx, e.sy + 1, e.tapY - 1, "")) return giveUp("pipe riser blocked");
            }
            tiled.connections[e.connIdx].from = {fluidInX[e.item], tileY0};
        }
        for (const auto& x : outs) {
            if (!x.fluid) continue;
            int startX = x.tx;
            if (x.down) {
                if (!layPipeRun(false, x.tx, x.ty, x.rowY - 1, "")) return giveUp("drain riser blocked");
                place(pn.pipe, x.tx, x.rowY, 1, 1, Direction::North);
                elbows.push_back({x.tx, x.rowY});
                ++startX;
            }
            if (!layPipeRun(true, x.rowY, startX, fluidOutX[x.item] - 1, selectPumpForRate(x.rate))) return giveUp("drain blocked");
        }
        for (const auto& [item, x] : fluidOutX) { // where the fluid leaves, instead of its producers' ports
            auto& cs = tiled.connections;
            cs.erase(std::remove_if(cs.begin(), cs.end(), [&](const LayoutConnection& c) {
                return !c.external && c.itemId == item && c.to.empty(); }), cs.end());
            LayoutConnection c;
            c.itemId = item;
            c.from = {x, tileY1 - 1};
            cs.push_back(std::move(c));
        }
        // A plain pipe joins every pipe beside it: an elbow may touch its run's two only.
        for (const auto& [x, y] : elbows)
            if (pipeTiles.count({x - 1, y}) + pipeTiles.count({x + 1, y}) + pipeTiles.count({x, y - 1}) + pipeTiles.count({x, y + 1}) != 2)
                return giveUp("pipe elbow touches another pipe");
        if (!why.empty()) return giveUp(why);

        int finalX0 = 0, finalY0 = 0, finalX1 = 0, finalY1 = 0;
        computeBounds(tiled, finalX0, finalY0, finalX1, finalY1);
        tiled.ports.clear();
        tiled.tileW = finalX1 - finalX0;
        tiled.tileH = H;
        GlobalSettings upright = hs;
        upright.rotation = 0;
        LayoutInfo check = tiled;
        finishLayout(check, upright);
        if (check.overlaps > 0) return giveUp("overlap");
        computeBounds(check, finalX0, finalY0, finalX1, finalY1);
        if (finalY0 < tileY0 || finalY1 > tileY1) return giveUp("a pole stands outside the tile");
        const LoadReport rep = analyzeLoad(check, stages, *this);
        if (!rep.unreached.empty()) return giveUp("a rail does not arrive");
        // One more tile: the next copy's inlet pipe belongs to this copy's network.
        if ((!fluidIn.empty() || !fluidOut.empty()) && rep.maxPipeExtent + 1 > 320)
            return giveUp("pipe network too long: " + std::to_string(rep.maxPipeExtent));
        const int tileW = finalX1 - finalX0; // poles may have widened it
        if (tileW == tiled.tileW && hs.rotation % 4 == 0) {
            tiled = std::move(check);
        } else {
            tiled.tileW = tileW;
            finishLayout(tiled, hs);
        }

        const int maxRepeat = std::max(1, static_cast<int>(std::floor(copies + 1e-6)));
        tiled.layoutFallback = false;
        tiled.layoutBadge = prefix + " · Tileable H=" + std::to_string(H) + " · max " + std::to_string(maxRepeat) +
                            "×" + (limitItem.empty() ? "" : " (" + getItemName(limitItem) + ")") + " · " + chosenBelt;
        return tiled;
    };

    auto tryWrapVerticalTileable = [&](const LayoutInfo& base, const std::string& prefix) -> LayoutInfo {
        LayoutInfo tiled = wrapTileable(base, prefix, false);
        return tiled.tileH > 0 ? tiled : wrapTileable(base, prefix, true);
    };

    auto buildSingleLine = [&]() -> LayoutInfo {
        // Products leave on one belt at the right edge, where a rail can pick them up.
        StripIO io;
        io.wholeLine = true;
        for (const auto& item : lineProducts(stages)) {
            double rate = 0.0;
            for (const auto& st : stages) if (st.itemId == item) rate += st.targetRate;
            if (isSolidItemId(item) && 2.0 * rate <= chosenBeltSpeed + 1e-6) io.exports.insert(item); // one lane of it
        }
        auto broken = [&](const LayoutInfo& l) {
            return !l.error.empty() || l.overlaps > 0 || !analyzeLoad(l, stages, *this).unreached.empty();
        };
        LayoutInfo info = generateLayout(stages, machineSelections, hs, /*useChains=*/true, /*busPitch=*/2, /*finish=*/false, &io);
        if (broken(info)) {
            if (std::getenv("FBPG_TILE_DEBUG")) {
                std::cerr << "HUMAN_BROKEN error='" << info.error << "' overlaps=" << info.overlaps;
                for (const auto& u : analyzeLoad(info, stages, *this).unreached) std::cerr << " | " << u;
                std::cerr << std::endl;
            }
            GlobalSettings fb = settings;
            fb.layoutMode = 2;
            info = layoutBest(stages, machineSelections, fb, nullptr, true);
            info.layoutFallback = true;
            info.layoutBadge = "Human (fallback: Mode 2)";
            return info;
        }
        LayoutInfo tiled = tryWrapVerticalTileable(info, "Human");
        if (tiled.tileH > 0) return tiled;
        addOutLabels(info, stages, getNameFn);
        finishLayout(info, hs);
        info.layoutFallback = false;
        info.layoutBadge = "Human · " + chosenBelt + " · pitch 2";
        return info;
    };

    // -------------------------------------------------------------------------
    // Stage 2–5: VLSI Standard-Cell Floorplanning + Left-Edge Channel Routing
    // -------------------------------------------------------------------------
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
        // Stage 2: Max-weight disjoint direct-insertion pair matching (depth-1 pairs).
        std::vector<int> consumerCount(stages.size(), 0);
        std::vector<int> soleConsumer(stages.size(), -1);
        std::vector<double> edgeFlow(stages.size(), 0.0);
        for (size_t i = 0; i < stages.size(); ++i) {
            auto rit = m_recipes.find(stages[i].recipeId);
            if (rit == m_recipes.end() || !rit->second.contains("in")) continue;
            for (auto el = rit->second["in"].begin(); el != rit->second["in"].end(); ++el) {
                auto pit = prodIdx.find(el.key());
                if (pit == prodIdx.end() || pit->second == static_cast<int>(i)) continue;
                ++consumerCount[pit->second];
                soleConsumer[pit->second] = static_cast<int>(i);
                edgeFlow[pit->second] = stages[pit->second].targetRate;
            }
        }
        struct CandPair { double weight; int u, v; };
        std::vector<CandPair> pairs;
        for (size_t i = 0; i < stages.size(); ++i) {
            int c = soleConsumer[i];
            if (consumerCount[i] == 1 && c > static_cast<int>(i) && stages[i].machinesExact <= 6.0) {
                double w = edgeFlow[i] + 1.0 / (1.0 + std::abs(stages[i].machinesExact - stages[c].machinesExact));
                pairs.push_back({w, static_cast<int>(i), c});
            }
        }
        std::sort(pairs.begin(), pairs.end(), [](const CandPair& a, const CandPair& b) { return a.weight > b.weight; });
        std::vector<int> parent(stages.size());
        std::vector<char> matched(stages.size(), 0);
        for (size_t i = 0; i < stages.size(); ++i) parent[i] = static_cast<int>(i);
        for (const auto& cp : pairs) {
            if (matched[cp.u] || matched[cp.v]) continue;
            parent[cp.u] = cp.v;
            matched[cp.u] = matched[cp.v] = 1;
        }
        std::map<int, std::vector<ProductionStage>> groups;
        for (size_t i = 0; i < stages.size(); ++i)
            groups[parent[i]].push_back(stages[i]);

        if (groups.size() >= 2) {
            std::vector<Macro> macros;
            std::unordered_map<std::string, int> modOfItem;
            for (auto& [root, mStages] : groups) {
                int mi = static_cast<int>(macros.size());
                for (const auto& st : mStages) modOfItem[st.itemId] = mi;
                Macro m;
                m.stages = std::move(mStages);
                macros.push_back(std::move(m));
            }

            // Which items actually need to be exported out of their macro?
            std::unordered_set<std::string> needExport;
            for (const auto& fp : lineProducts(stages)) needExport.insert(fp);
            for (size_t mi = 0; mi < macros.size(); ++mi) {
                for (const auto& st : macros[mi].stages) {
                    auto rit = m_recipes.find(st.recipeId);
                    if (rit == m_recipes.end() || !rit->second.contains("in")) continue;
                    for (auto el = rit->second["in"].begin(); el != rit->second["in"].end(); ++el) {
                        auto it = modOfItem.find(el.key());
                        if (it != modOfItem.end() && it->second != static_cast<int>(mi))
                            needExport.insert(el.key());
                    }
                }
            }

            // Stage 3: Synthesize sealed parametric macros + Pareto shape curves.
            bool macrosOk = true;
            for (size_t mi = 0; mi < macros.size(); ++mi) {
                std::vector<MacroVariant> vars;
                for (int maxH : {0, 12, 24}) {
                    GlobalSettings ms = hs;
                    ms.maxColumnHeight = maxH;
                    MacroVariant mv;
                    StripIO io;
                    io.wholeLine = true;
                    for (const auto& st : macros[mi].stages)
                        if (needExport.count(st.itemId) && isSolidItemId(st.itemId)) io.exports.insert(st.itemId);
                    mv.layout = generateLayout(macros[mi].stages, machineSelections, ms, /*useChains=*/true, /*busPitch=*/2, /*finish=*/false, &io);
                    if (!mv.layout.error.empty() || mv.layout.overlaps > 0) continue;
                    if (!sealMacroVariant(mv, macros[mi].stages, modOfItem, needExport, static_cast<int>(mi), chosenBelt)) continue;
                    vars.push_back(std::move(mv));
                }
                if (vars.empty()) { macrosOk = false; break; }
                // Prune dominated shapes on (w, h).
                std::sort(vars.begin(), vars.end(), [](const MacroVariant& a, const MacroVariant& b) {
                    return a.w() != b.w() ? a.w() < b.w() : a.h() < b.h();
                });
                for (auto& v : vars) {
                    if (!macros[mi].variants.empty() && macros[mi].variants.back().h() <= v.h()) continue;
                    macros[mi].variants.push_back(std::move(v));
                }
            }

            if (macrosOk) {
                // Stage 4a: Sugiyama longest-path topological layering.
                const int M = static_cast<int>(macros.size());
                std::vector<std::vector<int>> preds(M), succs(M);
                std::vector<std::pair<int, int>> macroEdges;
                for (int mi = 0; mi < M; ++mi) {
                    for (const auto& imp : macros[mi].variants[0].imports) {
                        auto it = modOfItem.find(imp.item);
                        if (it == modOfItem.end() || it->second == mi) continue;
                        int u = it->second;
                        preds[mi].push_back(u);
                        succs[u].push_back(mi);
                        macroEdges.push_back({u, mi});
                    }
                }
                int maxLayer = 0;
                for (int pass = 0; pass < M; ++pass) {
                    for (const auto& [u, v] : macroEdges) {
                        if (macros[v].layer <= macros[u].layer) {
                            macros[v].layer = macros[u].layer + 1;
                            maxLayer = std::max(maxLayer, macros[v].layer);
                        }
                    }
                }
                // Insert 1-tile-tall pass-through dummy macros on intermediate layers
                // for any multi-layer skip edge (u -> v with L(v) > L(u) + 1),
                // turning every DAG into a strictly adjacent-layer graph.
                std::map<std::pair<int, std::string>, int> passMacroAt; // (layer, item) -> macro idx
                auto getPassMacro = [&](int l, const std::string& item) -> int {
                    auto key = std::make_pair(l, item);
                    auto it = passMacroAt.find(key);
                    if (it != passMacroAt.end()) return it->second;
                    int idx = static_cast<int>(macros.size());
                    Macro dm;
                    dm.layer = l;
                    dm.isPassThrough = true;
                    dm.passItem = item;
                    MacroVariant dv;
                    dv.minX = 0; dv.minY = 0; dv.maxX = 1; dv.maxY = 1;
                    dv.imports.push_back({item, 0, 0, -1});
                    dv.exports.push_back({item, 0, 0, -1});
                    dm.variants.push_back(std::move(dv));
                    macros.push_back(std::move(dm));
                    preds.emplace_back();
                    succs.emplace_back();
                    passMacroAt[key] = idx;
                    return idx;
                };
                // Rebuild adjacent-layer preds/succs using pass-through nodes where needed.
                for (int mi = 0; mi < M; ++mi) {
                    for (const auto& imp : macros[mi].variants[0].imports) {
                        auto it = modOfItem.find(imp.item);
                        if (it == modOfItem.end() || it->second == mi) continue;
                        int u = it->second;
                        if (macros[mi].layer <= macros[u].layer + 1) continue;
                        int prev = u;
                        for (int l = macros[u].layer + 1; l < macros[mi].layer; ++l) {
                            int pm = getPassMacro(l, imp.item);
                            preds[pm].push_back(prev);
                            succs[prev].push_back(pm);
                            prev = pm;
                        }
                        preds[mi].push_back(prev);
                        succs[prev].push_back(mi);
                    }
                }
                const int totalM = static_cast<int>(macros.size());

                if (maxLayer >= 1) {
                    std::vector<std::vector<int>> layers(maxLayer + 1);
                    for (int mi = 0; mi < totalM; ++mi) layers[macros[mi].layer].push_back(mi);

                    // Stage 4b: 4-sweep barycenter crossing minimization.
                    for (int sweep = 0; sweep < 4; ++sweep) {
                        bool fwd = (sweep % 2 == 0);
                        for (int l = fwd ? 1 : maxLayer - 1; fwd ? l <= maxLayer : l >= 0; l += (fwd ? 1 : -1)) {
                            int refL = fwd ? l - 1 : l + 1;
                            std::unordered_map<int, int> posInRef;
                            for (size_t i = 0; i < layers[refL].size(); ++i) posInRef[layers[refL][i]] = static_cast<int>(i);
                            for (int mi : layers[l]) {
                                const auto& nbrs = fwd ? preds[mi] : succs[mi];
                                double sum = 0.0; int cnt = 0;
                                for (int nb : nbrs) if (posInRef.count(nb)) { sum += posInRef[nb]; ++cnt; }
                                macros[mi].bary = cnt > 0 ? sum / cnt : 0.0;
                            }
                            std::stable_sort(layers[l].begin(), layers[l].end(), [&](int a, int b) {
                                return macros[a].bary < macros[b].bary;
                            });
                        }
                    }

                    // Stage 4c: Stockmeyer exact shape-curve DP across layers.
                    constexpr int kGapH = 4;
                    constexpr int kEstChanW = 8;
                    std::vector<std::vector<ShapeChoice>> layerCurves(maxLayer + 1);
                    for (int l = 0; l <= maxLayer; ++l)
                        layerCurves[l] = combineLayerH(macros, layers[l], kGapH);

                    struct RootChoice { int w = 0, h = 0; std::vector<int> layerIdx; };
                    std::vector<RootChoice> dp;
                    for (size_t i = 0; i < layerCurves[0].size(); ++i)
                        dp.push_back({layerCurves[0][i].w, layerCurves[0][i].h, {static_cast<int>(i)}});
                    for (int l = 1; l <= maxLayer; ++l) {
                        std::vector<RootChoice> next;
                        for (const auto& a : dp) {
                            for (size_t j = 0; j < layerCurves[l].size(); ++j) {
                                RootChoice rc;
                                rc.w = a.w + kEstChanW + layerCurves[l][j].w;
                                rc.h = std::max(a.h, layerCurves[l][j].h);
                                rc.layerIdx = a.layerIdx;
                                rc.layerIdx.push_back(static_cast<int>(j));
                                next.push_back(std::move(rc));
                            }
                        }
                        std::sort(next.begin(), next.end(), [](const RootChoice& a, const RootChoice& b) {
                            return a.w != b.w ? a.w < b.w : a.h < b.h;
                        });
                        dp.clear();
                        for (auto& r : next) {
                            if (!dp.empty() && dp.back().h <= r.h) continue;
                            dp.push_back(std::move(r));
                        }
                    }

                    // Pick optimal root minimizing Area * (1 + aspect penalty).
                    double bestScore = 1e30;
                    int bestDi = 0;
                    for (size_t i = 0; i < dp.size(); ++i) {
                        double ar = std::max(static_cast<double>(dp[i].w) / std::max(1, dp[i].h),
                                             static_cast<double>(dp[i].h) / std::max(1, dp[i].w));
                        double pen = std::max(0.0, ar - 2.0);
                        double score = static_cast<double>(dp[i].w) * dp[i].h * (1.0 + 0.25 * pen * pen);
                        if (score < bestScore) { bestScore = score; bestDi = static_cast<int>(i); }
                    }
                    for (int l = 0; l <= maxLayer; ++l) {
                        const auto& lc = layerCurves[l][dp[bestDi].layerIdx[l]];
                        for (size_t idx = 0; idx < layers[l].size(); ++idx)
                            macros[layers[l][idx]].chosenVar = lc.varIdx[idx];
                    }

                    // Assign initial Y positions inside each layer, then compute exact Left-Edge
                    // channel widths C_l between layer l and layer l+1.
                    std::vector<int> layerW(maxLayer + 1, 0);
                    for (int l = 0; l <= maxLayer; ++l) {
                        int cy = 0;
                        for (int mi : layers[l]) {
                            const auto& mv = macros[mi].variants[macros[mi].chosenVar];
                            macros[mi].oy = cy - mv.minY;
                            cy += mv.h() + kGapH;
                            layerW[l] = std::max(layerW[l], mv.w());
                        }
                    }

                    // Stage 5: Build Left-Edge channels between adjacent layers.
                    std::vector<std::vector<ChannelNet>> channels(maxLayer);
                    std::vector<int> chanW(maxLayer, 4);
                    bool channelsOk = true;
                    for (int l = 0; l < maxLayer; ++l) {
                        std::unordered_map<std::string, int> expY;
                        for (int mi : layers[l]) {
                            const auto& mv = macros[mi].variants[macros[mi].chosenVar];
                            for (const auto& ep : mv.exports) expY[ep.item] = ep.y + macros[mi].oy;
                        }
                        std::map<std::string, ChannelNet> byItem;
                        for (int mi : layers[l + 1]) {
                            const auto& mv = macros[mi].variants[macros[mi].chosenVar];
                            for (const auto& ip : mv.imports) {
                                auto eit = expY.find(ip.item);
                                if (eit == expY.end()) { channelsOk = false; break; }
                                auto& cn = byItem[ip.item];
                                cn.item = ip.item;
                                cn.srcY = eit->second;
                                cn.dstYs.push_back(ip.y + macros[mi].oy);
                            }
                            if (!channelsOk) break;
                        }
                        if (!channelsOk) break;
                        for (auto& [itName, cn] : byItem) {
                            cn.yMin = cn.yMax = cn.srcY;
                            for (int dy : cn.dstYs) {
                                cn.yMin = std::min(cn.yMin, dy);
                                cn.yMax = std::max(cn.yMax, dy);
                            }
                            channels[l].push_back(std::move(cn));
                        }
                        int nTracks = assignLeftEdgeTracks(channels[l]);
                        // 3 tiles per track (trunk + 2x1 splitter/landing clearance) + 2 boundary tiles.
                        chanW[l] = std::max(5, 2 + nTracks * 3);
                    }

                    if (channelsOk) {
                        // Place each layer at its exact X using exact channel widths chanW[l].
                        std::vector<int> layerX(maxLayer + 1, 0);
                        for (int l = 0; l <= maxLayer; ++l) {
                            if (l > 0) layerX[l] = layerX[l - 1] + layerW[l - 1] + chanW[l - 1];
                            for (int mi : layers[l]) {
                                const auto& mv = macros[mi].variants[macros[mi].chosenVar];
                                // Right-align exports of layer l to layerX[l] + layerW[l], left-align imports to layerX[l].
                                macros[mi].ox = layerX[l] - mv.minX;
                            }
                        }

                        // Assemble combined LayoutInfo.
                        LayoutInfo combined;
                        combined.products = lineProducts(stages);
                        std::set<std::pair<int, int>> occ;
                        auto placeEnt = [&](const std::string& name, int x, int y, int dir, const std::string& ugType = "") {
                            BlueprintEntity be;
                            be.entity_number = static_cast<int>(combined.entities.size()) + 1;
                            be.name = name;
                            be.x = x + 0.5;
                            be.y = y + 0.5;
                            be.direction = dir;
                            be.undergroundType = ugType;
                            combined.entities.push_back(std::move(be));
                            combined.footprints.push_back({x, y, 1, 1});
                            occ.insert({x, y});
                        };

                        for (int mi = 0; mi < totalM; ++mi) {
                            if (macros[mi].isPassThrough) {
                                // Emit straight East-facing belt spanning the full width of this layer.
                                const int l = macros[mi].layer;
                                const int py = macros[mi].oy;
                                for (int x = layerX[l]; x < layerX[l] + layerW[l]; ++x)
                                    placeEnt(chosenBelt, x, py, Direction::East);
                                continue;
                            }
                            const auto& mv = macros[mi].variants[macros[mi].chosenVar];
                            for (size_t ei = 0; ei < mv.layout.entities.size(); ++ei) {
                                BlueprintEntity e = mv.layout.entities[ei];
                                auto fp = mv.layout.footprints[ei];
                                e.x += macros[mi].ox; e.y += macros[mi].oy;
                                fp[0] += macros[mi].ox; fp[1] += macros[mi].oy;
                                e.entity_number = static_cast<int>(combined.entities.size()) + 1;
                                combined.entities.push_back(std::move(e));
                                combined.footprints.push_back(fp);
                                for (int dx = 0; dx < fp[2]; ++dx)
                                    for (int dy = 0; dy < fp[3]; ++dy) occ.insert({fp[0] + dx, fp[1] + dy});
                            }
                            for (const auto& sl : mv.layout.stages)
                                combined.stages.push_back(sl);
                            for (auto c : mv.layout.connections) {
                                c.from.first += macros[mi].ox; c.from.second += macros[mi].oy;
                                for (auto& t : c.to) { t.first += macros[mi].ox; t.second += macros[mi].oy; }
                                if (c.external && modOfItem.count(c.itemId) && modOfItem[c.itemId] != mi)
                                    c.external = false;
                                combined.connections.push_back(std::move(c));
                            }
                            for (const auto& ep : mv.exports) // the line's products: where they leave
                                if (std::find(combined.products.begin(), combined.products.end(), ep.item) != combined.products.end()) {
                                    LayoutPort port;
                                    port.item = ep.item;
                                    port.x = ep.x + macros[mi].ox + 1;
                                    port.y = ep.y + macros[mi].oy;
                                    combined.ports.push_back(port);
                                }
                            for (auto mg : mv.layout.merges) {
                                mg.tile.first += macros[mi].ox;
                                mg.tile.second += macros[mi].oy;
                                combined.merges.push_back(std::move(mg));
                            }
                        }

                        // Emit clean orthogonal channel belts (horizontal stubs + vertical Left-Edge tracks).
                        bool routeOk = true;
                        int ugMax = 5;
                        if (m_fluidPorts.contains("underground_max") && m_fluidPorts["underground_max"].contains(chosenUg))
                            ugMax = m_fluidPorts["underground_max"][chosenUg].get<int>();

                        for (int l = 0; l < maxLayer && routeOk; ++l) {
                            const int chX0 = layerX[l] + layerW[l];
                            const int chX1 = layerX[l + 1] - 1;
                            // Reserve vertical track columns so horizontal stubs hop cleanly underneath them.
                            std::set<std::pair<int, int>> trackTiles;
                            for (auto& cn : channels[l]) {
                                std::sort(cn.dstYs.begin(), cn.dstYs.end());
                                cn.dstYs.erase(std::unique(cn.dstYs.begin(), cn.dstYs.end()), cn.dstYs.end());
                                int tx = chX0 + 1 + cn.track * 3;
                                for (int y = cn.yMin; y <= cn.yMax; ++y) {
                                    trackTiles.insert({tx, y});
                                    if (cn.dstYs.size() > 1) trackTiles.insert({tx + 1, y});
                                }
                            }
                            if (!routeOk) break;

                            auto placeSplitter = [&](int x, int y, int dir) {
                                bool horiz = (dir == Direction::East || dir == Direction::West);
                                int sw = horiz ? 1 : 2, sh = horiz ? 2 : 1;
                                BlueprintEntity be;
                                be.entity_number = static_cast<int>(combined.entities.size()) + 1;
                                be.name = chosenSpl;
                                be.x = x + sw / 2.0;
                                be.y = y + sh / 2.0;
                                be.direction = dir;
                                combined.entities.push_back(std::move(be));
                                combined.footprints.push_back({x, y, sw, sh});
                                for (int dx = 0; dx < sw; ++dx)
                                    for (int dy = 0; dy < sh; ++dy) occ.insert({x + dx, y + dy});
                            };

                            auto layHoriz = [&](int xStart, int xEnd, int y, int ownTx) -> bool {
                                auto blocked = [&](int x) {
                                    if (occ.count({x, y})) return true;
                                    if (x == ownTx || x == ownTx + 1) return false;
                                    return trackTiles.count({x, y}) > 0;
                                };
                                for (int x = xStart; x <= xEnd; ++x) {
                                    if (!blocked(x)) {
                                        placeEnt(chosenBelt, x, y, Direction::East);
                                    } else {
                                        int inX = x - 1;
                                        int outX = x + 1;
                                        while (outX <= xEnd && blocked(outX)) ++outX;
                                        if (inX < xStart || outX > xEnd || outX - inX > ugMax) return false;
                                        for (size_t i = combined.entities.size(); i-- > 0;) {
                                            if (combined.footprints[i][0] == inX && combined.footprints[i][1] == y) {
                                                combined.entities[i].name = chosenUg;
                                                combined.entities[i].undergroundType = "input";
                                                combined.entities[i].direction = Direction::East;
                                                break;
                                            }
                                        }
                                        placeEnt(chosenUg, outX, y, Direction::East, "output");
                                        x = outX;
                                    }
                                }
                                return true;
                            };

                            for (const auto& cn : channels[l]) {
                                int tx = chX0 + 1 + cn.track * 3;
                                // Find actual macro East edge for this export item in layer l.
                                int srcX = chX0 - 1;
                                for (int mi : layers[l]) {
                                    if (macros[mi].isPassThrough && macros[mi].passItem == cn.item) {
                                        srcX = chX0 - 1;
                                        break;
                                    }
                                    const auto& mv = macros[mi].variants[macros[mi].chosenVar];
                                    for (const auto& ep : mv.exports)
                                        if (ep.item == cn.item) srcX = ep.x + macros[mi].ox;
                                }
                                // Stub from srcX+1 to tx-1
                                if (srcX + 1 <= tx - 1 && !layHoriz(srcX + 1, tx - 1, cn.srcY, tx)) { routeOk = false; break; }

                                if (cn.dstYs.size() == 1) {
                                    int dstY = cn.dstYs[0];
                                    if (cn.srcY == dstY) {
                                        placeEnt(chosenBelt, tx, cn.srcY, Direction::East);
                                    } else {
                                        int vDir = (dstY > cn.srcY) ? Direction::South : Direction::North;
                                        int step = (dstY > cn.srcY) ? 1 : -1;
                                        for (int y = cn.srcY; y != dstY; y += step)
                                            placeEnt(chosenBelt, tx, y, vDir);
                                        placeEnt(chosenBelt, tx, dstY, Direction::East);
                                    }
                                    if (tx + 1 <= chX1 && !layHoriz(tx + 1, chX1, dstY, tx)) { routeOk = false; break; }
                                } else {
                                    // Multi-consumer fan-out using inline 2x1 vertical splitters on (tx, tx+1).
                                    // Require monotonic downward or upward trunk from srcY (covers standard layered flow).
                                    bool allDown = (cn.dstYs.front() > cn.srcY);
                                    bool allUp = (cn.dstYs.back() < cn.srcY);
                                    if (!allDown && !allUp) { routeOk = false; break; }
                                    int vDir = allDown ? Direction::South : Direction::North;
                                    int step = allDown ? 1 : -1;
                                    int endY = allDown ? cn.dstYs.back() : cn.dstYs.front();
                                    std::set<int> splYs;
                                    for (int dy : cn.dstYs) {
                                        if (dy == endY) continue;
                                        int sy = dy - step;
                                        if (occ.count({tx, sy}) || occ.count({tx + 1, sy})) { routeOk = false; break; }
                                        splYs.insert(sy);
                                    }
                                    if (!routeOk) break;
                                    for (int y = cn.srcY; y != endY; y += step) {
                                        if (splYs.count(y)) placeSplitter(tx, y, vDir);
                                        else placeEnt(chosenBelt, tx, y, vDir);
                                    }
                                    placeEnt(chosenBelt, tx, endY, Direction::East);
                                    for (int dy : cn.dstYs) {
                                        int startX = tx + 1;
                                        if (dy != endY) {
                                            placeEnt(chosenBelt, tx + 1, dy, Direction::East);
                                            startX = tx + 2;
                                        }
                                        if (startX <= chX1 && !layHoriz(startX, chX1, dy, tx)) { routeOk = false; break; }
                                    }
                                }
                            }
                        }

                        if (routeOk) {
                            LayoutInfo tiled = tryWrapVerticalTileable(combined, "Human Grid (" + std::to_string(M) + "m)");
                            if (tiled.tileH > 0) return tiled;
                            addOutLabels(combined, stages, getNameFn);
                            finishLayout(combined, hs);
                            if (combined.overlaps == 0 && analyzeLoad(combined, stages, *this).unreached.empty()) {
                                combined.layoutFallback = false;
                                combined.layoutBadge = "Human Grid · " + std::to_string(M) + " macros · " +
                                                       std::to_string(maxLayer + 1) + " layers · " + chosenBelt;
                                return combined;
                            }
                        }
                    }
                }
            }
        }
    }

    (void)chosenSpl;
    return buildSingleLine();
}

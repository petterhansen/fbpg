// Connected production line layout.
//
// Stages are placed left to right (producers first), bottom-aligned on the
// bus. Each stage is a vertical column of machines:
//
//   [mixer zones]  x0    x0+1  x0+2   x0+3 .. x0+2+w   x0+3+w  x0+4+w  x0+5+w
//                  [A]   [B]   [insL] [  machine   ]   [insR]  [C]     [Out]
//
//   A, B, C : input belts, flowing North (fed from the bus below). Each carries
//             one item, or two items one per lane ("mixed").
//   Out     : output belt, flowing South (into the bus).
//   insL    : normal inserters from B, long-handed from A
//   insR    : normal inserters from C, long-handed outputs onto Out (over C)
//
// Below all stages is the bus. Every row has a "spare" tile row above it
// (spare(k) = row(k) - 1). Rows flow East:
//   * item rows   - one per solid item; start at the producer's Out belt or,
//                   for raw/supplied items, at the left edge.
//   * mixed rows  - start in a mixer zone left of the consuming stage, where
//                   item X (from a shallower row, coming down) and item Y (from
//                   a deeper row, coming up) side-load onto opposite lanes.
// A row hands items to a consumer through a "tap": a splitter for all but the
// last tap, the belt end for the last one. Up taps branch via the spare tile
// above the row, down taps via the spare tile below it. Where a vertical belt
// crosses a row, the row goes underground (always <= 2 tiles).
//
// Compactness: one column height cap applies to all stages, chosen to minimise
// the estimated bounding box (chooseColumnCap; GlobalSettings::maxColumnHeight
// can lower it). A stage taller than the cap is split into sub-columns placed
// side by side, each a full column as above with its own input taps. Part 0
// owns the mixer zone; the other parts tap the same mixed rows. The first
// part's Out starts the item's row; each further part's Out turns East on the
// spare tile above the row and side-loads onto it one tile later (same lane).
// A split product nobody consumes (the target) gets a collector row (row 0)
// that gathers all parts' outputs and ends two tiles right of the last part.
//
// Fluids are not routed: the data has no pipe connection points.
#include "DataProcessor.h"
#include <algorithm>
#include <climits>
#include <cmath>
#include <map>
#include <set>

using json = nlohmann::json;

namespace {
constexpr int kStageGap = 3;  // free tiles between stages (room for underground ends)
constexpr int kLeftEdge = -3; // x where external input rows start
constexpr int kMaxGroups = 3; // input belts per stage (A, B, C)

bool isFluid(const std::string& itemId) { return itemId.rfind("fluid-", 0) == 0; }

struct Tier {
    std::string belt, underground, splitter;
    double speed = 15.0; // items/s, both lanes
};

struct Block {
    const ProductionStage* stage = nullptr;
    MachineInfo machine;
    int count = 0;
    int w = 3, h = 3;
    double craftsPerSecond = 0.0;            // whole stage
    double outputRate = 0.0;
    std::map<std::string, double> ingredientRate;
    std::vector<std::vector<std::string>> groups; // input belts: 1 or 2 items each
    std::vector<int> groupRow;                    // feeding bus row per group
    std::vector<int> groupColumn;                 // x of the input belt per group
    std::vector<int> zoneT;                       // mixer tap column per mixed group (-1 for singles)
    bool solidOutput = false;
    int zoneStart = 0, x0 = 0, top = 0;
    // A tall stage is split into `parts` side-by-side sub-columns (see
    // splitColumns). Part 0 owns the mixer zone; all parts share its mixed rows.
    int parts = 1, part = 0, totalCount = 0;
    int first = -1; // index of part 0 (after expansion)

    int mixedCount() const {
        int n = 0;
        for (const auto& g : groups) n += (g.size() == 2);
        return n;
    }
    int zoneWidth() const {
        if (part > 0) return 0;
        int nz = mixedCount();
        return 3 * nz + (nz > 0 ? 1 : 0);
    }
    int width(int nParts) const { // incl. mixer zone and all sub-columns, excl. trailing gap
        return zoneWidth() + nParts * (w + 6) + (nParts - 1) * (1 + kStageGap);
    }
    int width() const { return width(parts); }
    int outX() const { return x0 + 5 + w; }
};

// ---- Column height -----------------------------------------------------------
// Machines of a stage stack in a column; a tall stage is split into several
// sub-columns side by side. One height cap H applies to all stages: pick the
// H whose estimated bounding box (stage widths x (tallest column + bus)) is
// smallest. `busHeight` does not depend on H (mixed rows are shared by parts).
int partsFor(const Block& b, int cap) {
    if (cap <= 0) return 1;
    int perColumn = std::max(1, cap / b.h);
    return std::max(1, (b.count + perColumn - 1) / perColumn);
}
int chooseColumnCap(const std::vector<Block>& blocks, int busHeight, int userMax) {
    int minH = 0, maxH = 0;
    for (const auto& b : blocks) {
        minH = std::max(minH, b.h);
        maxH = std::max(maxH, b.count * b.h);
    }
    if (userMax > 0) maxH = std::max(minH, std::min(maxH, userMax));
    long long bestArea = LLONG_MAX;
    int best = maxH;
    for (int cap = minH; cap <= maxH; ++cap) {
        long long width = 0;
        int height = 0;
        for (const auto& b : blocks) {
            int parts = partsFor(b, cap);
            int perColumn = (b.count + parts - 1) / parts;
            width += b.width(parts) + 1 + kStageGap;
            height = std::max(height, perColumn * b.h);
        }
        long long area = width * (height + busHeight);
        if (area < bestArea) { // ties: keep the lower cap
            bestArea = area;
            best = cap;
        }
    }
    return best;
}

struct Tap {
    int x = 0;
    bool up = true;       // up: branch North via spare above; down: South via spare below
    int targetRow = -1;   // mixed row fed by this tap, or -1 for a stage input belt
    int columnTop = 0;    // for stage inputs: y of the top of the input belt
};

struct Row {
    bool mixed = false;
    std::string item;          // item rows
    std::string itemX, itemY;  // mixed rows (X from above, Y from below)
    int start = INT_MIN;       // x of the first tile
    bool external = false;
    bool fromProducer = false;
    bool sink = false;         // collector row of a split product nobody consumes
    int sinkX = INT_MIN;       // sink rows: x of the last tile
    std::vector<int> joins;    // Out columns of further sub-columns side-loading in
    std::vector<Tap> taps;
    double needSpeed = 0.0;    // belt speed this row needs (both-lane equivalent)
    Tier tier;
};

struct Grid {
    std::map<std::pair<int, int>, int> tiles;
    int overlaps = 0;
    void claim(int x, int y, int w, int h, int id) {
        for (int dx = 0; dx < w; ++dx)
            for (int dy = 0; dy < h; ++dy)
                if (!tiles.emplace(std::make_pair(x + dx, y + dy), id).second) ++overlaps;
    }
};

std::string fmt(double v) {
    char buf[32];
    snprintf(buf, sizeof(buf), v < 10 ? "%.2f" : "%.1f", v);
    return buf;
}
} // namespace

LayoutInfo DataProcessor::generateBlueprint(const std::vector<ProductionStage>& stages,
                                            const std::unordered_map<std::string, std::string>& machineSelections,
                                            const GlobalSettings& settings) {
    LayoutInfo info;

    // ---- Belt tiers and inserters ----------------------------------------------
    auto exists = [this](const std::string& name) { return m_itemNames.count("item-" + name) > 0; };
    auto tierFor = [&](const std::string& belt, double speed) -> Tier {
        Tier t;
        t.belt = belt;
        t.speed = speed;
        std::string base = belt;
        size_t pos = base.find("transport-belt");
        auto derive = [&](const char* part, const char* fallback) {
            if (pos == std::string::npos) return std::string(fallback);
            std::string n = base;
            n.replace(pos, std::string("transport-belt").size(), part);
            return exists(n) ? n : std::string(fallback);
        };
        t.underground = derive("underground-belt", "underground-belt");
        t.splitter = derive("splitter", "splitter");
        return t;
    };
    std::vector<Tier> tiers; // planet-usable belts with matching undergrounds and splitters, slowest first
    double beltSpeedOfDefault = 15.0;
    std::string defaultBelt = settings.defaultBelt.empty() ? "transport-belt" : settings.defaultBelt;
    if (m_data.contains("items") && m_data["items"].is_array()) {
        for (const auto& item : m_data["items"]) {
            if (!item.contains("belt") || !item["belt"].contains("speed")) continue;
            std::string name = stripPrefix(item.value("id", ""));
            double speed = item["belt"]["speed"].get<double>();
            if (name == defaultBelt) beltSpeedOfDefault = speed;
            if (name.find("space") != std::string::npos || name.find("transport-belt") == std::string::npos) continue;
            Tier t = tierFor(name, speed);
            if (t.underground.find(name.substr(0, name.find("transport-belt"))) == std::string::npos && name != "transport-belt") continue;
            tiers.push_back(t);
        }
    }
    std::sort(tiers.begin(), tiers.end(), [](const Tier& a, const Tier& b) { return a.speed < b.speed; });
    if (tiers.empty()) tiers.push_back(tierFor("transport-belt", 15.0));
    auto pickTier = [&](double need) -> Tier {
        for (const auto& t : tiers) {
            if (t.speed + 1e-9 >= beltSpeedOfDefault && t.speed + 1e-9 >= need) return t;
        }
        return tiers.back();
    };

    const std::string inserterName = settings.defaultInserter.empty() ? "inserter" : settings.defaultInserter;
    const std::string longInserterName = "long-handed-inserter";
    // Items per second one inserter moves: one item per full swing (no stack
    // bonus research assumed), swing speed in degrees/s from the data.
    auto inserterRate = [&](const std::string& name) {
        double rate = 0.8;
        if (m_data.contains("items")) {
            for (const auto& item : m_data["items"]) {
                if (item.value("id", "") == "item-" + name && item.contains("inserter")) {
                    rate = item["inserter"].value("speed", 288.0) / 360.0;
                    break;
                }
            }
        }
        return rate;
    };
    const double normalRate = inserterRate(inserterName);
    const double longRate = inserterRate(longInserterName);

    // ---- Size check -------------------------------------------------------------
    long long totalMachines = 0;
    for (const auto& stage : stages) {
        auto rit = m_recipes.find(stage.recipeId);
        if (rit == m_recipes.end()) continue;
        MachineInfo m;
        totalMachines += std::max(0, computeStageMachines(stage, rit->second, machineSelections, settings, m));
    }
    if (totalMachines > kMaxLayoutMachines) {
        info.error = "This chain needs " + std::to_string(totalMachines) +
                     " machines, more than the layout limit of " + std::to_string(kMaxLayoutMachines) +
                     ". Lower the target rate or pick faster machines.";
        return info;
    }

    // ---- Blocks -----------------------------------------------------------------
    std::vector<Block> blocks;
    std::set<std::string> warned;
    auto warnOnce = [&](const std::string& w) {
        if (warned.insert(w).second) info.warnings.push_back(w);
    };
    for (const auto& stage : stages) {
        auto rit = m_recipes.find(stage.recipeId);
        if (rit == m_recipes.end()) continue;
        const json& recipe = rit->second;

        Block b;
        b.stage = &stage;
        b.count = computeStageMachines(stage, recipe, machineSelections, settings, b.machine);
        if (b.count <= 0) continue;
        b.w = std::max(2, static_cast<int>(std::ceil(b.machine.width)));
        b.h = std::max(2, static_cast<int>(std::ceil(b.machine.height)));
        double yield = netYield(recipe, stage.itemId);
        b.craftsPerSecond = yield > 0 ? stage.targetRate / yield : 0.0;
        b.outputRate = stage.targetRate;

        std::vector<std::pair<double, std::string>> solids; // (rate, item)
        if (recipe.contains("in") && recipe["in"].is_object()) {
            for (auto el = recipe["in"].begin(); el != recipe["in"].end(); ++el) {
                double consumed = -netYield(recipe, el.key());
                if (consumed <= 0) continue;
                if (isFluid(el.key())) {
                    warnOnce(getItemName(stage.itemId) + ": fluid input " + getItemName(el.key()) +
                             " is not piped (connect it by hand)");
                    continue;
                }
                double rate = b.craftsPerSecond * consumed;
                b.ingredientRate[el.key()] = rate;
                solids.push_back({rate, el.key()});
            }
        }
        // Busiest ingredients get a belt of their own; the rest share belts
        // two to a belt (one per lane).
        std::sort(solids.begin(), solids.end(), [](const auto& a, const auto& c) {
            return a.first != c.first ? a.first > c.first : a.second < c.second;
        });
        if (solids.size() > 2 * kMaxGroups) {
            warnOnce(getItemName(stage.itemId) + ": needs " + std::to_string(solids.size()) +
                     " item ingredients, only 6 can be belted (" + std::to_string(solids.size() - 6) + " left unconnected)");
            solids.resize(2 * kMaxGroups);
        }
        int n = static_cast<int>(solids.size());
        int pairs = std::max(0, n - kMaxGroups);
        int singles = n - 2 * pairs;
        for (int i = 0; i < singles; ++i) b.groups.push_back({solids[i].second});
        for (int i = singles; i < n; i += 2) b.groups.push_back({solids[i].second, solids[i + 1].second});

        b.solidOutput = !isFluid(stage.itemId);
        if (!b.solidOutput) warnOnce(getItemName(stage.itemId) + ": fluid output is not piped (connect it by hand)");
        blocks.push_back(std::move(b));
    }
    if (blocks.empty()) {
        info.error = "Nothing to lay out.";
        return info;
    }

    // ---- Column height: split tall stages into sub-columns --------------------
    {
        std::set<std::string> busItems;
        int busRows = 1; // + one collector row for a split final product
        for (auto& b : blocks) {
            b.totalCount = b.count;
            for (const auto& g : b.groups) {
                for (const auto& i : g) busItems.insert(i);
                busRows += (g.size() == 2);
            }
        }
        busRows += static_cast<int>(busItems.size());
        int cap = chooseColumnCap(blocks, 2 * busRows + 1, settings.maxColumnHeight);
        for (auto& b : blocks) b.parts = partsFor(b, cap);
    }

    // ---- Stage order: shorten bus rows ------------------------------------------
    // Adjacent swaps that keep every producer left of its consumers, accepted
    // when the estimated total bus length drops.
    auto consumes = [](const Block& consumer, const std::string& item) {
        for (const auto& g : consumer.groups)
            for (const auto& i : g)
                if (i == item) return true;
        return false;
    };
    auto estimate = [&](const std::vector<Block>& order) {
        std::unordered_map<std::string, int> producerX, lastUse;
        int x = 0;
        long long cost = 0;
        for (const auto& b : order) {
            for (const auto& g : b.groups)
                for (const auto& i : g) lastUse[i] = x;
            producerX[b.stage->itemId] = x + b.width();
            x += b.width() + 1 + kStageGap;
        }
        for (const auto& [item, last] : lastUse) {
            auto p = producerX.find(item);
            int start = (p != producerX.end() && p->second < last) ? p->second : kLeftEdge;
            cost += last - start;
        }
        return cost;
    };
    {
        long long best = estimate(blocks);
        for (int pass = 0; pass < static_cast<int>(blocks.size()); ++pass) {
            bool improved = false;
            for (size_t i = 0; i + 1 < blocks.size(); ++i) {
                if (consumes(blocks[i + 1], blocks[i].stage->itemId)) continue; // keep producer first
                std::swap(blocks[i], blocks[i + 1]);
                long long c = estimate(blocks);
                if (c < best) {
                    best = c;
                    improved = true;
                } else {
                    std::swap(blocks[i], blocks[i + 1]);
                }
            }
            if (!improved) break;
        }
    }

    // Expand split stages into their sub-columns (contiguous, part 0 first).
    {
        std::vector<Block> expanded;
        for (const auto& b : blocks) {
            int first = static_cast<int>(expanded.size());
            for (int p = 0; p < b.parts; ++p) {
                Block s = b;
                s.count = b.count / b.parts + (p < b.count % b.parts ? 1 : 0);
                double f = static_cast<double>(s.count) / b.count;
                s.craftsPerSecond *= f;
                s.outputRate *= f;
                for (auto& [item, rate] : s.ingredientRate) rate *= f;
                s.parts = 1;
                s.part = p;
                s.first = first;
                expanded.push_back(std::move(s));
            }
        }
        blocks = std::move(expanded);
    }

    // ---- Rows -------------------------------------------------------------------
    // Item order: first use, left to right. Mixed rows go right after the
    // shallower of their two items, so X row < mixed row < Y row.
    std::vector<std::string> itemOrder;
    std::unordered_map<std::string, int> itemPos;
    for (const auto& b : blocks)
        for (const auto& g : b.groups)
            for (const auto& i : g)
                if (!itemPos.count(i)) {
                    itemPos[i] = static_cast<int>(itemOrder.size());
                    itemOrder.push_back(i);
                }

    std::vector<Row> rows;
    std::unordered_map<std::string, int> itemRow;
    // Collector rows first: a split product nobody here consumes (the target)
    // gathers its sub-columns' outputs onto one belt.
    std::unordered_map<std::string, int> producerCount;
    for (const auto& b : blocks)
        if (b.solidOutput) ++producerCount[b.stage->itemId];
    for (const auto& b : blocks) {
        const std::string& item = b.stage->itemId;
        if (b.part != 0 || producerCount[item] < 2 || itemPos.count(item) || itemRow.count(item)) continue;
        Row r;
        r.item = item;
        r.sink = true;
        itemRow[item] = static_cast<int>(rows.size());
        rows.push_back(r);
    }
    struct MixRef { int block, group; };
    std::map<std::string, std::vector<MixRef>> mixesAfter; // X item -> mixed groups
    for (int bi = 0; bi < static_cast<int>(blocks.size()); ++bi) {
        for (int gi = 0; gi < static_cast<int>(blocks[bi].groups.size()); ++gi) {
            auto& g = blocks[bi].groups[gi];
            if (g.size() != 2) continue;
            if (itemPos[g[0]] > itemPos[g[1]]) std::swap(g[0], g[1]); // g[0] = X (shallower)
            if (blocks[bi].part > 0) continue; // parts share part 0's mixed rows
            mixesAfter[g[0]].push_back({bi, gi});
        }
    }
    std::map<std::pair<int, int>, int> mixedRowOf; // (block, group) -> row
    for (const auto& item : itemOrder) {
        Row r;
        r.item = item;
        itemRow[item] = static_cast<int>(rows.size());
        rows.push_back(r);
        for (const auto& ref : mixesAfter[item]) {
            Row m;
            m.mixed = true;
            m.itemX = blocks[ref.block].groups[ref.group][0];
            m.itemY = blocks[ref.block].groups[ref.group][1];
            mixedRowOf[{ref.block, ref.group}] = static_cast<int>(rows.size());
            rows.push_back(m);
        }
    }

    // ---- Horizontal placement ---------------------------------------------------
    int cursor = 0;
    for (int bi = 0; bi < static_cast<int>(blocks.size()); ++bi) {
        Block& b = blocks[bi];
        b.zoneStart = cursor;
        b.x0 = cursor + b.zoneWidth();

        b.groupRow.assign(b.groups.size(), -1);
        b.zoneT.assign(b.groups.size(), -1);
        int zone = 0;
        for (size_t gi = 0; gi < b.groups.size(); ++gi) {
            if (b.groups[gi].size() == 2) {
                b.groupRow[gi] = mixedRowOf[{b.part > 0 ? b.first : bi, static_cast<int>(gi)}];
                if (b.part == 0) b.zoneT[gi] = b.zoneStart + 3 * zone + 1;
                ++zone;
            } else {
                b.groupRow[gi] = itemRow[b.groups[gi][0]];
            }
        }
        // A/B/C by feeding row: B's row must be deeper than A's so A's belt never
        // crosses the splitter or turn that feeds B.
        std::vector<int> order(b.groups.size());
        for (size_t i = 0; i < order.size(); ++i) order[i] = static_cast<int>(i);
        std::sort(order.begin(), order.end(), [&](int p, int q) { return b.groupRow[p] < b.groupRow[q]; });
        b.groupColumn.assign(b.groups.size(), 0);
        if (order.size() == 1) {
            b.groupColumn[order[0]] = b.x0 + 1;
        } else if (order.size() >= 2) {
            b.groupColumn[order[0]] = b.x0;
            b.groupColumn[order[1]] = b.x0 + 1;
            if (order.size() == 3) b.groupColumn[order[2]] = b.x0 + 4 + b.w;
        }
        cursor = b.outX() + 1 + kStageGap;
    }

    int maxHeight = 0;
    for (const auto& b : blocks) maxHeight = std::max(maxHeight, b.count * b.h);
    for (auto& b : blocks) b.top = maxHeight - b.count * b.h; // bottom-aligned
    const int busTop = maxHeight + 1;
    auto rowY = [&](int r) { return busTop + 2 * r + 1; };
    auto spareY = [&](int r) { return busTop + 2 * r; };

    // ---- Taps, sources and throughput ------------------------------------------
    std::unordered_map<std::string, int> producerX;              // first sub-column's Out
    std::unordered_map<std::string, std::vector<int>> producerJoins; // the others
    for (const auto& b : blocks) {
        if (!b.solidOutput) continue;
        if (b.part == 0) producerX[b.stage->itemId] = b.outX();
        else producerJoins[b.stage->itemId].push_back(b.outX());
    }

    for (int bi = 0; bi < static_cast<int>(blocks.size()); ++bi) {
        const Block& b = blocks[bi];
        for (size_t gi = 0; gi < b.groups.size(); ++gi) {
            int r = b.groupRow[gi];
            Tap tap;
            tap.x = b.groupColumn[gi];
            tap.up = true;
            tap.columnTop = b.top;
            rows[r].taps.push_back(tap);

            double laneNeed = 0.0;
            for (const auto& item : b.groups[gi]) laneNeed = std::max(laneNeed, b.ingredientRate.at(item));
            if (b.groups[gi].size() == 2) rows[r].needSpeed += 2.0 * laneNeed; // one lane each
            if (b.groups[gi].size() == 2 && b.part == 0) {
                Row& m = rows[r];
                m.start = b.zoneT[gi];
                Tap fromX;
                fromX.x = m.start;
                fromX.up = false;
                fromX.targetRow = r;
                rows[itemRow[m.itemX]].taps.push_back(fromX);
                Tap fromY;
                fromY.x = m.start;
                fromY.up = true;
                fromY.targetRow = r;
                rows[itemRow[m.itemY]].taps.push_back(fromY);
                info.merges.push_back({{m.start, rowY(r)}, m.itemX, m.itemY});
            }
            for (const auto& item : b.groups[gi]) rows[itemRow[item]].needSpeed += b.ingredientRate.at(item);
        }
    }

    for (int r = 0; r < static_cast<int>(rows.size()); ++r) {
        Row& row = rows[r];
        std::sort(row.taps.begin(), row.taps.end(), [](const Tap& a, const Tap& b) { return a.x < b.x; });
        if (row.mixed) {
            row.tier = pickTier(row.needSpeed);
            continue;
        }
        auto p = producerX.find(row.item);
        if (row.sink) {
            row.start = p->second;
            row.fromProducer = true;
            row.joins = producerJoins[row.item];
            row.sinkX = row.joins.back() + 2;
            for (const auto& b : blocks)
                if (b.stage->itemId == row.item) row.needSpeed += 2.0 * b.outputRate;
        } else if (p != producerX.end() && !row.taps.empty() && p->second < row.taps.front().x) {
            row.start = p->second;
            row.fromProducer = true;
            row.joins = producerJoins[row.item];
            row.needSpeed *= 2.0; // output inserters fill only the far lane
        } else {
            if (p != producerX.end()) {
                warnOnce(getItemName(row.item) + ": produced after a step that needs it (loop); fed from the left edge instead");
            }
            row.start = kLeftEdge;
            row.external = true;
        }
        row.tier = pickTier(row.needSpeed);
        if (row.tier.speed + 1e-9 < row.needSpeed) {
            warnOnce(getItemName(row.item) + ": needs " + fmt(row.needSpeed / (row.fromProducer ? 2.0 : 1.0)) +
                     "/s, more than the fastest belt carries" + (row.fromProducer ? " on one lane" : ""));
        }
    }

    // ---- Vertical belts (for crossings) -----------------------------------------
    struct Span { int x, y0, y1; };
    std::vector<Span> verticals;
    for (int r = 0; r < static_cast<int>(rows.size()); ++r) {
        const Row& row = rows[r];
        if (row.fromProducer) verticals.push_back({row.start, 0, spareY(r)}); // y0 refined later, conservative
        for (int jx : row.joins) verticals.push_back({jx, 0, spareY(r)});
        for (const auto& t : row.taps) {
            if (t.targetRow < 0) verticals.push_back({t.x, t.columnTop, spareY(r)});
            else if (t.up) verticals.push_back({t.x, rowY(t.targetRow) + 1, spareY(r)});
            else verticals.push_back({t.x, spareY(r + 1), spareY(t.targetRow)});
        }
    }
    std::map<int, std::vector<std::pair<int, int>>> vertAt;
    for (const auto& v : verticals) vertAt[v.x].push_back({v.y0, v.y1});
    auto blocked = [&](int x, int r) {
        auto it = vertAt.find(x);
        if (it == vertAt.end()) return false;
        int y = rowY(r);
        for (const auto& [a, c] : it->second)
            if (a <= y && y <= c) return true;
        return false;
    };

    // ---- Entities -------------------------------------------------------------
    std::vector<BlueprintEntity> entities;
    Grid grid;
    auto add = [&](const std::string& name, double cx, double cy, int dir, int tx, int ty, int tw, int th) -> BlueprintEntity& {
        BlueprintEntity e;
        e.entity_number = static_cast<int>(entities.size()) + 1;
        e.name = name;
        e.x = cx;
        e.y = cy;
        e.direction = dir;
        grid.claim(tx, ty, tw, th, e.entity_number);
        entities.push_back(e);
        return entities.back();
    };
    auto add1 = [&](const std::string& name, int tx, int ty, int dir) -> BlueprintEntity& {
        return add(name, tx + 0.5, ty + 0.5, dir, tx, ty, 1, 1);
    };
    auto column = [&](const std::string& belt, int x, int y0, int y1, int dir) {
        for (int y = y0; y <= y1; ++y) add1(belt, x, y, dir);
    };

    // Machines and inserters. Each side of a machine has h inserter slots; the
    // busiest belt on a side gets extra inserters if one is too slow.
    for (const auto& b : blocks) {
        if (b.part == 0) {
            StageLayoutInfo sli;
            sli.machine = b.machine;
            sli.machinesNeeded = b.totalCount;
            info.stages.push_back(sli);
        }

        double perMachineCrafts = b.count > 0 ? b.craftsPerSecond / b.count : 0.0;
        struct Feed { int pickX; std::string name; double rate; double perInserter; int dir; std::string label; };
        std::vector<Feed> left, right;
        for (size_t gi = 0; gi < b.groups.size(); ++gi) {
            double need = 0.0;
            for (const auto& item : b.groups[gi]) need += b.ingredientRate.at(item) / b.count;
            std::string label = getItemName(b.groups[gi][0]) + (b.groups[gi].size() == 2 ? " + " + getItemName(b.groups[gi][1]) : "");
            int col = b.groupColumn[gi];
            if (col == b.x0) left.push_back({col, longInserterName, need, longRate, Direction::West, label});
            else if (col == b.x0 + 1) left.push_back({col, inserterName, need, normalRate, Direction::West, label});
            else right.push_back({col, inserterName, need, normalRate, Direction::East, label});
        }
        if (b.solidOutput) {
            right.push_back({b.outX(), longInserterName, perMachineCrafts * netYield(m_recipes.at(b.stage->recipeId), b.stage->itemId),
                             longRate, Direction::West, getItemName(b.stage->itemId) + " (output)"});
        }
        auto allocate = [&](std::vector<Feed>& feeds) {
            std::vector<int> n(feeds.size(), 1);
            int used = static_cast<int>(feeds.size());
            while (used < b.h) { // give a free slot to the feed that is shortest of capacity
                int worst = -1;
                double worstRatio = 1.0;
                for (size_t i = 0; i < feeds.size(); ++i) {
                    double ratio = feeds[i].rate / (n[i] * feeds[i].perInserter);
                    if (ratio > worstRatio) { worstRatio = ratio; worst = static_cast<int>(i); }
                }
                if (worst < 0) break;
                ++n[worst];
                ++used;
            }
            for (size_t i = 0; i < feeds.size(); ++i) {
                if (feeds[i].rate > n[i] * feeds[i].perInserter * 1.0001) {
                    warnOnce(getItemName(b.stage->itemId) + ": inserters for " + feeds[i].label + " move ~" +
                             fmt(n[i] * feeds[i].perInserter) + "/s per machine, need " + fmt(feeds[i].rate) +
                             "/s (stack bonus research helps)");
                }
            }
            return n;
        };
        std::vector<int> nLeft = allocate(left), nRight = allocate(right);

        for (int i = 0; i < b.count; ++i) {
            int top = b.top + i * b.h;
            BlueprintEntity& m = add(b.machine.blueprintName, b.x0 + 3 + b.w / 2.0, top + b.h / 2.0, Direction::North,
                                     b.x0 + 3, top, b.w, b.h);
            m.recipe = b.stage->recipeId;
            // An inserter's direction points at its pickup side.
            int slot = 0;
            for (size_t f = 0; f < left.size(); ++f)
                for (int k = 0; k < nLeft[f]; ++k) add1(left[f].name, b.x0 + 2, top + slot++, left[f].dir);
            slot = 0;
            for (size_t f = 0; f < right.size(); ++f)
                for (int k = 0; k < nRight[f]; ++k) add1(right[f].name, b.x0 + 3 + b.w, top + slot++, right[f].dir);
        }
    }

    // Rows, their taps and the vertical belts.
    for (int r = 0; r < static_cast<int>(rows.size()); ++r) {
        const Row& row = rows[r];
        if ((row.taps.empty() && !row.sink) || row.start == INT_MIN) continue;
        const Tier& tier = row.tier;

        LayoutConnection conn;
        conn.itemId = row.mixed ? row.itemX + "+" + row.itemY : row.item;
        conn.external = row.external;

        // Source.
        if (row.fromProducer) {
            const Block* producer = nullptr;
            for (const auto& b : blocks)
                if (b.outX() == row.start) producer = &b;
            int top = producer ? producer->top : 0;
            column(tier.belt, row.start, top, spareY(r), Direction::South);
            add1(tier.belt, row.start, rowY(r), Direction::East);
            conn.from = {row.start, top};
            // Further sub-columns: Out turns East on the spare row, then South
            // one tile later, side-loading onto the same lane as the first.
            for (int jx : row.joins) {
                int jtop = 0;
                for (const auto& b : blocks)
                    if (b.outX() == jx) jtop = b.top;
                column(tier.belt, jx, jtop, spareY(r) - 1, Direction::South);
                add1(tier.belt, jx, spareY(r), Direction::East);
                add1(tier.belt, jx + 1, spareY(r), Direction::South);
                if (blocked(jx, r) || blocked(jx + 1, r) || blocked(jx + 2, r))
                    info.warnings.push_back("internal: output join blocked at x=" + std::to_string(jx));
            }
        } else {
            // External rows start at the left edge; mixed rows start at their merge tile.
            add1(tier.belt, row.start, rowY(r), Direction::East);
            conn.from = {row.start, rowY(r)};
        }

        // Taps: branch verticals.
        std::set<int> splitterAt;
        for (size_t i = 0; i < row.taps.size(); ++i) {
            const Tap& t = row.taps[i];
            bool last = (i + 1 == row.taps.size());
            if (!last) splitterAt.insert(t.x - 1);
            if (t.targetRow < 0) {
                column(tier.belt, t.x, t.columnTop, spareY(r), Direction::North);
                if (last) add1(tier.belt, t.x, rowY(r), Direction::North);
                if (!row.mixed) conn.to.push_back({t.x, t.columnTop});
            } else if (t.up) {
                column(tier.belt, t.x, rowY(t.targetRow) + 1, spareY(r), Direction::North);
                if (last) add1(tier.belt, t.x, rowY(r), Direction::North);
            } else {
                column(tier.belt, t.x, spareY(r + 1), spareY(t.targetRow), Direction::South);
                if (last) add1(tier.belt, t.x, rowY(r), Direction::South);
            }
        }
        // The row: from the source to the last tap (collector rows: to sinkX).
        int endX = row.sink ? row.sinkX + 1 : row.taps.back().x;
        for (int x = row.start + 1; x < endX; ++x) {
            bool isSplitter = splitterAt.count(x) > 0;
            if (blocked(x, r)) {
                if (isSplitter) info.warnings.push_back("internal: splitter position blocked at x=" + std::to_string(x));
                continue;
            }
            if (isSplitter) {
                const Tap* t = nullptr;
                for (const auto& tt : row.taps)
                    if (tt.x - 1 == x) t = &tt;
                if (t && t->up) add(tier.splitter, x + 0.5, rowY(r), Direction::East, x, spareY(r), 1, 2);
                else add(tier.splitter, x + 0.5, rowY(r) + 1, Direction::East, x, rowY(r), 1, 2);
                continue;
            }
            bool nextBlocked = blocked(x + 1, r);
            bool prevBlocked = blocked(x - 1, r);
            if (nextBlocked && prevBlocked) {
                info.warnings.push_back("internal: no room for underground belt ends at x=" + std::to_string(x));
                continue;
            }
            if (nextBlocked) add1(tier.underground, x, rowY(r), Direction::East).undergroundType = "input";
            else if (prevBlocked) add1(tier.underground, x, rowY(r), Direction::East).undergroundType = "output";
            else add1(tier.belt, x, rowY(r), Direction::East);
        }
        if (row.sink) conn.to.push_back({row.sinkX, rowY(r)});
        if (!row.mixed) {
            info.connections.push_back(conn);
            for (int jx : row.joins) {
                for (const auto& b : blocks)
                    if (b.outX() == jx) conn.from = {jx, b.top};
                info.connections.push_back(conn);
            }
        }
    }

    // Item connections must list where their items finally arrive, including
    // through mixed rows.
    for (int r = 0; r < static_cast<int>(rows.size()); ++r) {
        const Row& row = rows[r];
        if (!row.mixed) continue;
        for (const auto& t : row.taps) {
            if (t.targetRow >= 0) continue;
            for (auto& c : info.connections) {
                if (c.itemId == row.itemX || c.itemId == row.itemY) c.to.push_back({t.x, t.columnTop});
            }
        }
    }

    // Products nobody downstream uses (the target, loop-fed items) run down to the bus edge.
    for (const auto& b : blocks) {
        if (!b.solidOutput) continue;
        auto it = itemRow.find(b.stage->itemId);
        if (it != itemRow.end() && rows[it->second].fromProducer) continue;
        column(pickTier(b.outputRate * 2.0).belt, b.outX(), b.top, busTop - 1, Direction::South);
    }

    info.overlaps = grid.overlaps;
    if (grid.overlaps > 0) {
        info.warnings.push_back("internal: " + std::to_string(grid.overlaps) + " overlapping tiles in the layout");
    }

    // ---- Blueprint JSON -------------------------------------------------------
    json bp;
    bp["blueprint"]["item"] = "blueprint";
    bp["blueprint"]["label"] = "Production line";
    bp["blueprint"]["version"] = kBlueprintVersion;
    bp["blueprint"]["entities"] = json::array();
    for (const auto& ent : entities) {
        json e;
        e["entity_number"] = ent.entity_number;
        e["name"] = ent.name;
        e["position"]["x"] = ent.x;
        e["position"]["y"] = ent.y;
        if (ent.direction != 0) e["direction"] = ent.direction;
        if (!ent.recipe.empty()) e["recipe"] = ent.recipe;
        if (!ent.undergroundType.empty()) e["type"] = ent.undergroundType;
        bp["blueprint"]["entities"].push_back(e);
    }

    info.entities = std::move(entities);
    info.blueprintString = compressAndEncode(bp);
    return info;
}

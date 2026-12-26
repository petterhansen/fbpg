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
// crosses a row, the row goes underground. Compact and dense put rows on
// adjacent tile rows where they can (the spare tiles then lie on the row above,
// which hops them; a hop too long for the row's undergrounds uses a faster
// tier's), and fall back to the two-tile pitch otherwise.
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
// Layout modes (GlobalSettings::layoutMode): spacious keeps one column per
// stage; compact splits tall stages as above; dense also mirrors every other
// sub-column of a stage without pipes so two columns share their A/B belts:
//   [Out][C][insR][machine][insL][S1][S2][insL][machine][insR][C][Out]
// (the mirrored part takes S2 as its "A" with a long inserter and S1 as "B"),
// and uses a narrower gap between stages.
//
// Fluids: machines with fluid ports are rotated so the ports they use face
// left or right (into the inserter columns). Each port gets a pipe-to-ground
// pair that runs under the belts to a vertical pipe line beside the stage
// (left: x0-3-off(k), right: outX+3+off(k); lines 2 apart in pairs, see
// Block::lineOffset). Compact, dense: the only port on a side without
// inserters runs its line down that inserter column instead, and a side
// without belts drops its empty belt columns. The lines run down into fluid rows at the
// bottom of the bus, which cross other lines underground. Compact and dense:
// external fluids come up from below the bus next to their first consumer and
// unused by-products leave straight down through it, so no fluid row has to
// span the whole layout. Compact and dense also hand a fluid made by one stage
// and used only by the next straight across: the consumer's port runs under
// its belts to the producer's line, which spans just the ports. Pipe connection
// points come from game-json/fluid-ports.json (tools/extract_fluid_ports.py).
//
// Square fold (GlobalSettings::squareFold, FoldLayout.cpp): the stages are cut
// into strips by width and each strip is laid out as above with a StripIO: an
// item made in one strip and used further down leaves its strip at the right
// end of its row (a port) and enters the next strip's matching row at the left
// edge. The strips are stacked with gaps and the transfers between them are
// routed (A*, with undergrounds and pipe-to-grounds); if they cannot be, the
// one-line layout is kept.
#include "DataProcessor.h"
#include "LoadAnalysis.h"
#include <algorithm>
#include <climits>
#include <cmath>
#include <map>
#include <set>
#include <functional>
#include <tuple>
#include <chrono>
#include <limits>
#include <cstdlib>
#include <iostream>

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

struct FluidPort {
    std::string fluid;
    bool input = true;
    int side = 1;        // -1 left of the machine, +1 right of it, 0 below the column
    int localRow = 0;    // tile row within the machine (side 0: tile column)
    int underCol = -1;   // port on the machine's bottom: its tile column; a pipe in the row below runs to the side
    double rate = 0.0;   // whole stage
    int lineX = 0;       // x of the vertical pipe line
    int row = -1;        // bus row
    // Compact, dense: the only port on a side with no inserters there runs its
    // line straight down that inserter column (no pipe-to-ground, no padding).
    bool inColumn = false;
    // Compact, dense: a fluid made by one stage and used only by the next one
    // goes straight across on a short pipe line beside the producer (no bus
    // row). The consumer's port joins the producer's line.
    bool local = false;
};

struct Block {
    const ProductionStage* stage = nullptr;
    const nlohmann::json* recipe = nullptr;
    int direction = 0;                       // machine rotation (16-way)
    std::vector<FluidPort> fluidPorts;
    MachineInfo machine;
    int count = 0;
    int w = 3, h = 3;                        // h includes the pipe row, if any
    int pipeRow = 0;                         // 1: a row below each machine for pipes from its bottom ports
    int bodyH() const { return h - pipeRow; }
    double craftsPerSecond = 0.0;            // whole stage
    double outputRate = 0.0;
    std::map<std::string, double> ingredientRate;
    std::vector<std::vector<std::string>> groups; // input belts: 1 or 2 items each
    std::vector<int> groupRow;                    // feeding bus row per group
    std::vector<int> groupColumn;                 // x of the input belt per group
    std::vector<int> zoneT;                       // mixer tap column per mixed group (-1 for singles)
    bool solidOutput = false;
    // Solid by-products (item, items/s): filter inserters put them on a belt of their own
    // beside Out, which runs North over the machines to a collector belt (see there).
    std::vector<std::pair<std::string, double>> byProducts;
    // Ingredients the recipe hands back in part (item, items/s handed back), e.g. 9 of the
    // 10 iridium plates of a catalysed electrolysis. They leave on the by-product belt too,
    // which here brings them over the top of the machines back to the input belts:
    //   A carries the group North past the machines, B takes it South beside them,
    //   and where A turns into B a splitter lets the returned items in first.
    // Without that priority new items fill B, the returned ones find no room and the
    // machines stop. Group 0 holds these items; one more group may go on C.
    std::vector<std::pair<std::string, double>> returned;
    bool loops() const { return !returned.empty(); }
    bool hasByBelt() const { return loops() || !byProducts.empty(); }
    double grossRate(const std::string& item) const {
        double r = ingredientRate.count(item) ? ingredientRate.at(item) : 0.0;
        for (const auto& p : returned) if (p.first == item) r += p.second;
        return r;
    }
    int zoneStart = 0, x0 = 0, top = 0;
    // Dense mode: mirrored sub-columns pair with the next part, sharing A/B.
    bool pairable = false, mirror = false, pairedWithPrev = false;
    // Chest handoff (compact, dense): a stage whose whole output goes to the
    // next stage hands it over through chests instead of the bus:
    //   [A][B][insL][producer][ins][K][ins][consumer][insR][C][Out]
    // K is the consumer's B column: chests beside each consumer machine (local
    // rows chestRow0..chestRow1) and, when the consumer has a belt there, a
    // belt hopping under the chests (kBelt). Machines of different heights
    // repeat in cells of cellLen rows: perCell machines stacked from the cell
    // top (e.g. one 7-tall furnace beside two 3-tall assemblers); all stages
    // of a chain have the same number of cells. The producer's right belt may
    // be K too (its inserters use the rows between the chests), and stages
    // with pipes chain when their pipes keep off the chest side.
    bool chainNext = false, chainPrev = false, kBelt = false;
    bool kForPrev = false; // K also carries an input of the producer (its inserters share K)
    bool directChain = false; // 1-tile direct insertion (machine -> inserter -> machine, no chest)
    bool stackedOnPrev = false; // Track 2: short stage stacked vertically above blocks[bi-1]
    std::string chainItem; // consumer: the item its chests hold
    int chestRow0 = 0, chestRow1 = -1;
    int perCell = 1, cellLen = 0; // cellLen 0: machines stacked without gaps
    int poleEvery = 0, poleGap = 0; // reserved vertical pocket inside tall/wide columns for poles
    int machineOff(int i) const {
        if (cellLen) return (i / perCell) * cellLen + (i % perCell) * h;
        return poleEvery ? i * h + (i / poleEvery) * poleGap : i * h;
    }
    int spanH() const {
        if (cellLen) return (count / perCell) * cellLen;
        return count > 0 ? machineOff(count - 1) + h : 0;
    }
    int gap = kStageGap;
    // Column `local` of the normal order [A B insL machine.. insR C Out] -> x.
    int X(int local) const { return mirror ? x0 + 5 + w - local : x0 + local; }
    // A tall stage is split into `parts` side-by-side sub-columns (see
    // splitColumns). Part 0 owns the mixer zone; all parts share its mixed rows.
    int parts = 1, part = 0, totalCount = 0;
    int minParts = 1; // sub-columns needed so no input or Out belt carries more than the fastest tier
    int first = -1; // index of part 0 (after expansion)
    bool southSide = false; // mode 3: placed below the bus (belts tap South, Out flows North)

    int mixedCount() const {
        int n = 0;
        for (const auto& g : groups) n += (g.size() == 2);
        return n;
    }
    int portsOn(int side) const {
        int n = 0;
        for (const auto& p : fluidPorts) n += (p.side == side);
        return n;
    }
    int rowsL = 0, rowsR = 0; // rows the inserters of each side need at the machine count chosen
    // Machine rows on a side that inserters can use.
    int freeRows(int side) const {
        int n = bodyH();
        for (const auto& p : fluidPorts) n -= (p.side == side && p.localRow < bodyH());
        return n;
    }
    int padPorts(int side) const {
        int n = 0;
        for (const auto& p : fluidPorts) n += (p.side == side && !p.inColumn && !(p.local && p.input));
        return n;
    }
    // Pipe lines beside a stage: 2 apart within a pair (a pipe-to-ground end
    // between them only opens away from its neighbour), 3 between pairs so
    // rows crossing them underground never need more than 3 tiles.
    static int lineOffset(int k) { return 2 * k + k / 2; }
    int leftPad() const { int n = padPorts(-1); return n ? lineOffset(n - 1) + 4 : 0; }
    int rightPad() const { int n = padPorts(1); return n ? lineOffset(n - 1) + 4 : 0; }
    int zoneWidth() const {
        if (part > 0) return 0;
        int nz = mixedCount();
        return 3 * nz + (nz > 0 ? 1 : 0);
    }
    int width(int nParts) const { // incl. mixer zone and all sub-columns, excl. trailing gap
        int pairs = pairable ? nParts / 2 : 0; // each pair shares two belt columns and drops a gap
        return zoneWidth() + nParts * (leftPad() + w + 6 + (mixedOut ? 2 : 0) + rightPad()) - 2 * pairs + (nParts - 1 - pairs) * (1 + gap);
    }
    int width() const { return width(parts); }
    // Out sits next to the right inserters when C is free (outNear): normal
    // inserters or a loader drop onto it; otherwise long inserters reach over C.
    bool outNear = false;
    bool outByLoader = false; // too fast for inserters: a loader fills Out's near lane, inserters fill the far one
    // With a third input belt no column is left for the by-products: they share the belt
    // the output inserters reach, which runs North, and a sorter above the machines sends
    // the product round to an Out column of its own, two further out.
    bool mixedOut = false;
    int dropX() const { return X(outNear ? 4 + w : 5 + w); }
    int outX() const { return mixedOut ? X(7 + w) : dropX(); }
    bool byFar() const { return solidOutput || groups.size() == 3 || (loops() && groups.size() == 2); }
    int byX() const { return X(byFar() ? 5 + w : 4 + w); }
    double byRate() const {
        double r = 0.0;
        for (const auto& p : byProducts) r += p.second;
        for (const auto& p : returned) r += p.second;
        return r;
    }
    // Of three groups the one with the least to move goes on C, whose inserters share
    // their side with the output's.
    int groupOnC() const {
        int best = -1;
        double least = 0.0;
        for (int g = 0; g < static_cast<int>(groups.size()) && groups.size() == 3; ++g) {
            double r = 0.0;
            for (const auto& i : groups[g]) r += grossRate(i);
            if (best < 0 || r <= least) { best = g; least = r; }
        }
        return best;
    }
    int leftFeeds() const { return loops() ? 1 : std::min(static_cast<int>(groups.size()), 2); }
    int rightFeeds() const { return (groups.size() == 3 || (loops() && groups.size() == 2) ? 1 : 0) + (solidOutput ? 1 : 0) + (hasByBelt() && !mixedOut ? 1 : 0); }
    // Compact, dense: a side with no belts drops its empty belt columns
    // (left: A and B overlap the gap before the stage; right: C and Out).
    bool trimLeft = false, trimRight = false;
    int rightEnd() const { return mixedOut ? X(7 + w) : trimRight ? X(3 + w) : X(5 + w); } // last column before the right pipe lines
};

// ---- Column height -----------------------------------------------------------
// Machines of a stage stack in a column; a tall stage is split into several
// sub-columns side by side. One height cap H applies to all stages: pick the
// H whose estimated bounding box (stage widths x (tallest column + bus)) is
// smallest. `busHeight` does not depend on H (mixed rows are shared by parts).
int partsFor(const Block& b, int cap) {
    if (cap <= 0) return b.minParts;
    int perColumn = std::max(1, cap / b.h);
    return std::max(b.minParts, (b.count + perColumn - 1) / perColumn);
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
            width += b.width(parts) + 1 + b.gap;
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
    double rate = 0.0;    // items/s drawn by this tap
    int blockIdx = -1;    // consuming block index (-1 for mixed-row feed)
    int groupIdx = -1;    // consuming group index in blocks[blockIdx]
};

struct Row {
    bool mixed = false;
    bool fluid = false;        // pipe row
    bool drain = false;        // fluid nobody in the line uses: runs to the right edge
    int lineTop = 0;           // producer rows: top of the producer's pipe line
    std::vector<std::pair<int, int>> fluidJoins; // further producer lines (sub-columns): x, top
    std::string item;          // item rows
    std::string itemX, itemY;  // mixed rows (X from above, Y from below)
    int start = INT_MIN;       // x of the first tile
    bool external = false;
    bool fromProducer = false;
    bool fromBelow = false;    // external input enters from below the bus at `start` (dense: belts; compact, dense: fluids)
    bool drainDown = false;    // drain row that runs straight down through the bus instead of to the right edge
    bool exportRight = false;  // fold: runs on to the right edge, where a later strip picks it up
    double exportNorth = 0.0, exportSouth = 0.0; // items/s on each lane where it leaves
    bool imported = false;     // fold: arrives at the left edge from an earlier strip (no label)
    bool sink = false;         // collector row of a split product nobody consumes
    int sinkX = INT_MIN;       // sink rows: x of the last tile
    std::vector<int> joins;    // Out columns of further sub-columns side-loading in
    std::vector<char> joinSouth; // per join: drops under the row and side-loads from below (South lane)
    int overflowTo = -1;       // split rows: the next row, which takes what this one's taps leave
    int overflowX = INT_MIN;   // ... turning into it at this x (right of the last tap)
    bool overflowUp = false;   // ... which lies above (the rest side-loads onto its South lane), else below
    std::vector<Tap> taps;
    double needSpeed = 0.0;    // belt speed this row needs (both-lane equivalent)
    double rate = 0.0;         // items/s consumed from this row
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

// Compact and dense layouts are generated with and without chest handoffs;
// handing over through chests saves columns but reorders stages, which can
// pack the bus worse. The smaller bounding box wins (FBPG_NOCHAIN=1 or
// FBPG_CHAIN=1 forces one).
//
// Compact and dense also try bus rows on adjacent tile rows (pitch 1, rows
// hopping each other's taps underground) and keep the two-tile pitch where a
// crossing cannot be resolved (FBPG_PITCH2=1 forces the two-tile pitch).
LayoutInfo DataProcessor::generateBlueprint(const std::vector<ProductionStage>& stages,
                                            const std::unordered_map<std::string, std::string>& machineSelections,
                                            const GlobalSettings& settings) const {
    LayoutInfo l = settings.layoutMode == 4 ? synthLayout(stages, machineSelections, settings)
                 : settings.layoutMode == 5 ? humanLayout(stages, machineSelections, settings)
                 : settings.squareFold      ? foldLayout(stages, machineSelections, settings)
                                            : layoutBest(stages, machineSelections, settings, nullptr, true);
    if (l.error.empty()) {
        const auto lost = analyzeLoad(l, stages, *this).unreached;
        for (size_t i = 0; i < lost.size() && i < 5; ++i) l.warnings.push_back("Belt not connected: " + lost[i]);
        if (lost.size() > 5) l.warnings.push_back(std::to_string(lost.size() - 5) + " more belts not connected");
    }
    return l;
}

LayoutInfo DataProcessor::layoutBest(const std::vector<ProductionStage>& stages,
                                     const std::unordered_map<std::string, std::string>& machineSelections,
                                     const GlobalSettings& settings, const StripIO* io, bool finish) const {
    auto done = [&](LayoutInfo l) {
        if (finish && l.error.empty()) finishLayout(l, settings);
        return l;
    };
    // Stacked stages whose bus rows cannot be ordered are laid out again unstacked.
    auto generate = [&](const GlobalSettings& s0, bool chains, int pitch) {
        GlobalSettings s = s0;
        for (int round = 0;; ++round) {
            LayoutInfo l = generateLayout(stages, machineSelections, s, chains, pitch, false, io);
            bool again = false;
            for (const auto& w : l.warnings)
                if (w.rfind("internal: unstack ", 0) == 0) again |= s.noStack.insert(w.substr(18)).second;
            if (!again || round >= 8) return l;
        }
    };
    auto clean = [](const LayoutInfo& l) {
        if (!l.error.empty() || l.overlaps) return false;
        for (const auto& w : l.warnings)
            if (w.rfind("internal:", 0) == 0) return false;
        return true;
    };
    // Compact and dense try the one-tile bus pitch first; mode 3 (stacked) that
    // leaves inconsistencies is laid out as dense instead.
    auto buildFor = [&](const GlobalSettings& s, bool chains) {
        if (s.layoutMode >= 1 && s.layoutMode != 3 && !std::getenv("FBPG_PITCH2")) {
            LayoutInfo tight = generate(s, chains, 1);
            if (std::getenv("FBPG_PITCH_DEBUG")) {
                if (tight.overlaps) std::cerr << "PITCH1 overlaps " << tight.overlaps << std::endl;
                else if (tight.error.empty())
                    for (const auto& w : tight.warnings)
                        if (w.rfind("internal:", 0) == 0) { std::cerr << "PITCH1 " << w << std::endl; break; }
            }
            if (clean(tight)) return tight;
        }
        return generate(s, chains, 2);
    };
    auto build = [&](bool chains) {
        LayoutInfo res = buildFor(settings, chains);
        if (settings.layoutMode == 3 && !clean(res)) {
            GlobalSettings fb = settings;
            fb.layoutMode = 2;
            return buildFor(fb, chains);
        }
        return res;
    };
    if (settings.layoutMode <= 0 || std::getenv("FBPG_NOCHAIN")) return done(build(false));
    LayoutInfo with = build(true);
    if (std::getenv("FBPG_CHAIN") || !with.error.empty()) return done(with);
    LayoutInfo without = build(false);
    auto area = [](const LayoutInfo& l) {
        if (!l.error.empty() || l.entities.empty()) return std::numeric_limits<double>::max();
        double x0 = 1e18, x1 = -1e18, y0 = 1e18, y1 = -1e18;
        for (const auto& e : l.entities) {
            x0 = std::min(x0, e.x); x1 = std::max(x1, e.x);
            y0 = std::min(y0, e.y); y1 = std::max(y1, e.y);
        }
        return (x1 - x0 + 1) * (y1 - y0 + 1);
    };
    return done(area(without) < area(with) ? without : with);
}

LayoutInfo DataProcessor::generateLayout(const std::vector<ProductionStage>& stages,
                                         const std::unordered_map<std::string, std::string>& machineSelections,
                                         const GlobalSettings& settings, bool useChains, int busPitch, bool finish, const StripIO* io) const {
    LayoutInfo info;
    info.products = lineProducts(stages);
    // FBPG_TIMING=1 prints phase times to stderr.
    const bool timing = std::getenv("FBPG_TIMING") != nullptr;
    auto t0 = std::chrono::steady_clock::now();
    auto lap = [&](const char* what) {
        if (!timing) return;
        auto now = std::chrono::steady_clock::now();
        std::cerr << what << " " << std::chrono::duration<double>(now - t0).count() << "s\n";
        t0 = now;
    };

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
    std::vector<Tier> tiers; // belts for the surface with matching undergrounds and splitters, slowest first
    double beltSpeedOfDefault = 15.0;
    std::string defaultBelt = settings.defaultBelt.empty() ? "transport-belt" : settings.defaultBelt;
    const double maxBeltSpeed = !settings.maxBelt.empty() ? getBeltSpeed(settings.maxBelt) : 0.0;
    // Space: only space belts can be placed; deep space belts only when picked as the default.
    const bool space = settings.surface == Surface::Space;
    const std::string spaceBelt = spaceBeltName();
    auto onSurface = [&](const std::string& name) {
        if (!space) return name.find("space") == std::string::npos;
        return (!spaceBelt.empty() && name == spaceBelt) || (name == defaultBelt && canPlaceOn(name, Surface::Space));
    };
    if (m_data.contains("items") && m_data["items"].is_array()) {
        for (const auto& item : m_data["items"]) {
            if (!item.contains("belt") || !item["belt"].contains("speed")) continue;
            std::string name = stripPrefix(item.value("id", ""));
            double speed = item["belt"]["speed"].get<double>();
            if (name == defaultBelt) beltSpeedOfDefault = speed;
            if (!onSurface(name) || name.find("transport-belt") == std::string::npos) continue;
            if (!space && maxBeltSpeed > 0.0 && speed > maxBeltSpeed + 1e-9) continue;
            Tier t = tierFor(name, speed);
            if (t.underground.find(name.substr(0, name.find("transport-belt"))) == std::string::npos && name != "transport-belt") continue;
            tiers.push_back(t);
        }
    }
    std::sort(tiers.begin(), tiers.end(), [](const Tier& a, const Tier& b) { return a.speed < b.speed; });
    if (tiers.empty()) tiers.push_back(space && !spaceBelt.empty() ? tierFor(spaceBelt, getBeltSpeed(spaceBelt)) : tierFor("transport-belt", 15.0));
    beltSpeedOfDefault = std::min(beltSpeedOfDefault, tiers.back().speed);
    auto pickTier = [&](double need) -> Tier {
        for (const auto& t : tiers) {
            if (t.speed + 1e-9 >= beltSpeedOfDefault && t.speed + 1e-9 >= need) return t;
        }
        return tiers.back();
    };

    const std::string inserterName = settings.defaultInserter.empty() ? "inserter" : settings.defaultInserter;
    const std::string longInserterName = "long-handed-inserter";
    // Items per second one inserter moves: items per swing (1 + the capacity
    // bonus research gives; Factorio 2.0's table, bulk inserters gain more)
    // times full swings per second (speed in degrees/s from the data).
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
    const double normalRate = inserterRate(inserterName);
    const double longRate = inserterRate(longInserterName);
    // Faster inserters a feed may step up to when the chosen one is too slow.
    // The chosen inserter is the fastest the player can build, so a normal feed
    // never steps up (it gets more machines); a long feed may take the long
    // inserter of the chosen tier, where one exists.
    std::vector<std::pair<std::string, double>> fasterNormal, fasterLong;
    // Loader (1x1, electric) for outputs too fast for inserters: matched from prototype data.
    std::string outLoader;
    double outLoaderRate = 0.0;
    {
        const std::string beltKey = settings.defaultBelt.empty() ? "transport-belt" : settings.defaultBelt;
        std::string lName = loaderForBelt(beltKey);
        if (!lName.empty() && exists(lName)) {
            outLoader = lName;
            outLoaderRate = 15.0;
            for (const auto& t : tiers) if (t.belt == beltKey) outLoaderRate = t.speed;
        }
    }
    {
        size_t pos = inserterName.find("inserter");
        if (pos != std::string::npos && inserterName.find("long") == std::string::npos) {
            std::string pairedLong = inserterName;
            pairedLong.replace(pos, 8, "long-inserter");
            if (pairedLong != longInserterName && exists(pairedLong))
                fasterLong.push_back({pairedLong, inserterRate(pairedLong)});
        }
        auto bySpeed = [](const auto& a, const auto& b) { return a.second < b.second; };
        std::stable_sort(fasterNormal.begin(), fasterNormal.end(), bySpeed);
    }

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

    // ---- Fluid ports --------------------------------------------------------------
    // Assign the recipe's fluids to the machine's fluid boxes (in recipe order,
    // filtered boxes first), then pick a rotation where every used box has a
    // connection facing left or right, no box links to a different box of the
    // machine stacked above, and enough inserter slots stay free.
    struct PortPlan {
        bool ok = false;
        std::string why;
        int direction = 0, w = 0, h = 0, pipeRow = 0;
        std::vector<FluidPort> ports;
    };
    // `forbid` (-1 left, +1 right) keeps that side and the bottom free of pipes
    // (chest handoffs); `want` puts one fluid's port on a side (fluid handoffs).
    struct Want { std::string fluid; bool input = false; int side = 2; };
    auto planPorts = [&](const std::string& machine, const std::string& recipeId, const json& recipe,
                         int w, int h, int leftNeed, int rightNeed, bool columns, int forbid = 2,
                         const Want& want = Want{}) -> PortPlan {
        PortPlan plan;
        if (!m_fluidPorts.contains("machines") || !m_fluidPorts["machines"].contains(machine)) {
            plan.why = m_fluidPorts.contains("machines") ? "no pipe connection data for " + machine
                                                         : "game-json/fluid-ports.json missing";
            return plan;
        }
        // The game gives a recipe only the boxes it uses, spare ones joined
        // (recipe_boxes, from tools/ingame_fluidbox_probe.py); else the prototype's.
        const json* boxesP = &m_fluidPorts["machines"][machine]["boxes"];
        bool gameBoxes = false;
        if (m_fluidPorts.contains("recipe_boxes") && m_fluidPorts["recipe_boxes"].contains(machine)) {
            const json& RB = m_fluidPorts["recipe_boxes"][machine];
            std::string id = recipeId;
            if (!RB.contains(id) && id.size() > 4 && id.compare(id.size() - 4, 4, "-alt") == 0) id = id.substr(0, id.size() - 4);
            if (RB.contains(id)) { boxesP = &RB[id]; gameBoxes = true; }
        }
        const json& boxes = *boxesP;
        std::vector<std::string> fin, fout;
        const json* rp = nullptr;
        if (m_fluidPorts.contains("recipes")) {
            const json& R = m_fluidPorts["recipes"];
            std::string id = recipeId;
            if (!R.contains(id) && id.size() > 4 && id.compare(id.size() - 4, 4, "-alt") == 0) id = id.substr(0, id.size() - 4);
            if (R.contains(id)) rp = &R[id];
        }
        if (rp) {
            for (const auto& f : (*rp)["in"]) fin.push_back("fluid-" + f.get<std::string>());
            for (const auto& f : (*rp)["out"]) fout.push_back("fluid-" + f.get<std::string>());
        } else {
            if (recipe.contains("in")) for (auto el = recipe["in"].begin(); el != recipe["in"].end(); ++el) if (isFluid(el.key())) fin.push_back(el.key());
            if (recipe.contains("out")) for (auto el = recipe["out"].begin(); el != recipe["out"].end(); ++el) if (isFluid(el.key())) fout.push_back(el.key());
        }
        std::vector<std::string> boxFluid(boxes.size());
        std::vector<char> boxIn(boxes.size(), 0);
        auto assign = [&](const std::string& fluid, bool input) {
            std::string raw = stripPrefix(fluid);
            // Recipes may pin a fluid to the n-th input (output) box.
            const char* pinKey = input ? "in_box" : "out_box";
            if (!gameBoxes && rp && rp->contains(pinKey) && (*rp)[pinKey].contains(raw)) {
                int want = (*rp)[pinKey][raw].get<int>(), seen = 0;
                for (size_t i = 0; i < boxes.size(); ++i) {
                    std::string type = boxes[i].value("type", "input");
                    bool fits = input ? (type == "input" || type == "input-output") : (type == "output" || type == "input-output");
                    if (fits && ++seen == want) {
                        if (!boxFluid[i].empty()) return false;
                        boxFluid[i] = fluid;
                        boxIn[i] = input;
                        return true;
                    }
                }
                return false;
            }
            for (int pass = 0; pass < 2; ++pass) {
                for (size_t i = 0; i < boxes.size(); ++i) {
                    std::string type = boxes[i].value("type", "input");
                    bool fits = input ? (type == "input" || type == "input-output") : (type == "output" || type == "input-output");
                    if (!fits || !boxFluid[i].empty()) continue;
                    std::string filter = boxes[i].value("filter", "");
                    if ((pass == 0 && filter == raw) || (pass == 1 && filter.empty())) {
                        boxFluid[i] = fluid;
                        boxIn[i] = input;
                        return true;
                    }
                }
            }
            return false;
        };
        // Pinned fluids first, so the others cannot take their boxes.
        auto pinnedFirst = [&](std::vector<std::string>& list, const char* key) {
            std::stable_partition(list.begin(), list.end(), [&](const std::string& f) {
                return rp && rp->contains(key) && (*rp)[key].contains(stripPrefix(f));
            });
        };
        pinnedFirst(fin, "in_box");
        pinnedFirst(fout, "out_box");
        for (const auto& f : fin) if (!assign(f, true)) { plan.why = "no free input pipe for " + getItemName(f) + " on " + machine; return plan; }
        for (const auto& f : fout) if (!assign(f, false)) { plan.why = "no free output pipe for " + getItemName(f) + " on " + machine; return plan; }

        std::vector<char> through(boxes.size(), 0); // boxes that pass fluid on through the machine
        for (size_t i = 0; i < boxes.size(); ++i)
            for (const auto& c : boxes[i]["conns"]) through[i] |= connPassesThrough(machine, c);
        int bestScore = INT_MIN;
        // Second pass, only when no rotation fits: a pipe row below each machine takes
        // ports on its bottom to the side. Not beside chests, whose rows it would shift.
        for (int pipeRow = 0; pipeRow < (forbid == 2 ? 2 : 1) && !plan.ok; ++pipeRow)
        for (int rot : {0, 4, 8, 12}) {
            int rw = (rot == 4 || rot == 12) ? h : w;
            int rh = (rot == 4 || rot == 12) ? w : h;
            struct C { int col, row, dir; };
            std::vector<std::vector<C>> conns(boxes.size());
            for (size_t i = 0; i < boxes.size(); ++i) {
                for (const auto& c : boxes[i]["conns"]) {
                    double x = c[0].get<double>(), y = c[1].get<double>();
                    int d = c[2].get<int>();
                    for (int k = 0; k < rot / 4; ++k) { double t = x; x = -y; y = t; d = (d + 4) % 16; }
                    conns[i].push_back({static_cast<int>(std::floor(rw / 2.0 + x)), static_cast<int>(std::floor(rh / 2.0 + y)), d});
                }
            }
            bool clash = false; // stacked machines: a top port meeting the machine above's bottom port
            for (size_t i = 0; i < boxes.size() && !clash; ++i)
                for (const auto& a : conns[i]) {
                    if (a.dir != Direction::North || a.row != 0) continue;
                    for (size_t j = 0; j < boxes.size(); ++j)
                        for (const auto& b2 : conns[j])
                            if (b2.dir == Direction::South && b2.row == rh - 1 && b2.col == a.col && i != j &&
                                (!boxFluid[i].empty() || !boxFluid[j].empty()))
                                clash = true;
                }
            if (clash) continue;
            std::vector<int> active;
            for (size_t i = 0; i < boxes.size(); ++i) if (!boxFluid[i].empty()) active.push_back(static_cast<int>(i));
            struct Cand { int first, second, under = -1; }; // side, row, column of a bottom port
            std::vector<std::vector<Cand>> cands(active.size());
            // The pipe from a bottom port to the edge must not touch another box's port.
            auto underClear = [&](int box, int from, int to) {
                for (size_t j = 0; j < boxes.size(); ++j)
                    for (const auto& c : conns[j])
                        if (static_cast<int>(j) != box && c.col >= from && c.col <= to &&
                            ((c.dir == Direction::South && c.row == rh - 1) || (c.dir == Direction::North && c.row == 0))) return false;
                return true;
            };
            bool missing = false;
            for (size_t a = 0; a < active.size(); ++a) {
                for (const auto& c : conns[active[a]]) {
                    if (c.dir == Direction::East && c.col == rw - 1) cands[a].push_back({1, c.row});
                    if (c.dir == Direction::West && c.col == 0) cands[a].push_back({-1, c.row});
                    // A box with ports straight through top and bottom chains the
                    // whole column; it is fed from below the last machine.
                    if (pipeRow && c.dir == Direction::South && c.row == rh - 1) {
                        if (underClear(active[a], 0, c.col)) cands[a].push_back({-1, rh, c.col});
                        if (underClear(active[a], c.col, rw - 1)) cands[a].push_back({1, rh, c.col});
                    }
                    if (!pipeRow && c.dir == Direction::South && c.row == rh - 1 && through[active[a]])
                        for (const auto& c2 : conns[active[a]])
                            if (c2.dir == Direction::North && c2.row == 0 && c2.col == c.col) cands[a].push_back({0, c.col});
                }
                if (cands[a].empty()) missing = true;
            }
            if (missing) continue;
            std::vector<int> pick(active.size(), 0), bestPick;
            int localBest = INT_MIN;
            // Ports that can run down their inserter column: alone on a side with
            // no inserters, and no other fluid box opens onto that side.
            auto lineColumns = [&]() {
                std::vector<size_t> out;
                for (int side : {-1, 1}) {
                    if ((side < 0 ? leftNeed : rightNeed) != 0) continue;
                    int found = -1, n = 0;
                    // A line below the machine's outer column would touch it. Two apart, with an
                    // input belt two apart on the chain's other side, bus rows crossing below find
                    // no two free tiles to surface on, and the slowest underground belt is too short.
                    bool besideChain = false;
                    for (size_t k = 0; k < active.size(); ++k) {
                        if (cands[k][pick[k]].first != 0) continue;
                        const int col = cands[k][pick[k]].second;
                        const int toLine = side < 0 ? col + 1 : rw - col, toBelt = side < 0 ? rw - col + 1 : col + 2;
                        besideChain |= toLine < 2 || (toLine == 2 && toBelt == 2 && (side < 0 ? rightNeed : leftNeed) > 0);
                    }
                    if (besideChain) continue;
                    for (size_t k = 0; k < active.size(); ++k)
                        if (cands[k][pick[k]].first == side) { found = static_cast<int>(k); ++n; }
                    if (n != 1) continue;
                    bool other = false;
                    for (size_t j = 0; j < boxes.size(); ++j) {
                        if (static_cast<int>(j) == active[found]) continue;
                        for (const auto& c : conns[j])
                            if (side < 0 ? (c.dir == Direction::West && c.col == 0) : (c.dir == Direction::East && c.col == rw - 1)) other = true;
                    }
                    if (!other) out.push_back(found);
                }
                return out;
            };
            std::function<void(size_t)> walk = [&](size_t a) {
                if (a == active.size()) {
                    std::set<int> L, R, B;
                    int nL = 0, nR = 0, nB = 0, rowsL = rh, rowsR = rh;
                    std::vector<std::pair<int, int>> under; // tiles taken in the pipe row
                    for (size_t k = 0; k < active.size(); ++k) {
                        int side = cands[k][pick[k]].first, pos = cands[k][pick[k]].second;
                        if (forbid != 2 && (side == forbid || side == 0)) return;
                        if (boxFluid[active[k]] == want.fluid && (boxIn[active[k]] != 0) == want.input && side != want.side) return;
                        if (const int u = cands[k][pick[k]].under; u >= 0) {
                            const std::pair<int, int> t = side < 0 ? std::make_pair(0, u) : std::make_pair(u, rw - 1);
                            for (const auto& o : under) if (t.first <= o.second + 1 && o.first <= t.second + 1) return;
                            under.push_back(t);
                        }
                        if (side < 0) { L.insert(pos); ++nL; rowsL -= pos < rh; }
                        else if (side > 0) { R.insert(pos); ++nR; rowsR -= pos < rh; }
                        else {
                            for (int q : B) if (std::abs(q - pos) < 2) return; // lines below must not touch
                            B.insert(pos); ++nB;
                        }
                    }
                    if (nL != static_cast<int>(L.size()) || nR != static_cast<int>(R.size()) || nL > 3 || nR > 3) return;
                    int slackL = rowsL - leftNeed, slackR = rowsR - rightNeed;
                    if (slackL < 0 || slackR < 0) return;
                    int score = std::min(slackL, slackR) * 4 - (rot ? 1 : 0);
                    if (columns) score += 100 * static_cast<int>(lineColumns().size());
                    if (score > localBest) { localBest = score; bestPick = pick; }
                    return;
                }
                for (size_t c = 0; c < cands[a].size(); ++c) { pick[a] = static_cast<int>(c); walk(a + 1); }
            };
            walk(0);
            if (bestPick.empty() || localBest <= bestScore) continue;
            bestScore = localBest;
            plan.ok = true;
            plan.direction = rot;
            plan.w = rw;
            plan.h = rh + pipeRow;
            plan.pipeRow = pipeRow;
            plan.ports.clear();
            pick = bestPick;
            std::vector<size_t> inCol = columns ? lineColumns() : std::vector<size_t>{};
            for (size_t k = 0; k < active.size(); ++k) {
                FluidPort port;
                port.fluid = boxFluid[active[k]];
                port.input = boxIn[active[k]];
                port.side = cands[k][bestPick[k]].first;
                port.localRow = cands[k][bestPick[k]].second;
                port.underCol = cands[k][bestPick[k]].under;
                port.inColumn = std::find(inCol.begin(), inCol.end(), k) != inCol.end();
                plan.ports.push_back(port);
            }
        }
        if (!plan.ok) plan.why = "no rotation of " + machine + " puts its pipes beside the inserters";
        return plan;
    };

    auto usePlan = [](Block& b, const PortPlan& pp) {
        b.direction = pp.direction;
        b.w = pp.w;
        b.h = pp.h;
        b.pipeRow = pp.pipeRow;
        b.fluidPorts = pp.ports;
        for (auto& port : b.fluidPorts) {
            const char* side = port.input ? "in" : "out";
            const json& recipe = *b.recipe;
            double amount = recipe[side].contains(port.fluid) ? recipe[side][port.fluid].get<double>() : 0.0;
            port.rate = b.craftsPerSecond * amount;
        }
    };
    // Another rotation for a placed block (handoffs); keeps the port rates.
    auto replanPorts = [&](Block& b, int leftNeed, int rightNeed, int forbid, const Want& want) {
        PortPlan pp = planPorts(b.machine.blueprintName, b.stage->recipeId, *b.recipe,
                                std::max(2, static_cast<int>(std::ceil(b.machine.width))),
                                std::max(2, static_cast<int>(std::ceil(b.machine.height))),
                                leftNeed, rightNeed, true, forbid, want);
        if (!pp.ok) return false;
        std::map<std::pair<std::string, bool>, double> rate;
        for (const auto& p : b.fluidPorts) rate[{p.fluid, p.input}] = p.rate;
        usePlan(b, pp);
        for (auto& p : b.fluidPorts) p.rate = rate[{p.fluid, p.input}];
        return true;
    };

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
        double prodMult = 1.0 + std::max(0.0, stage.productivityBonus);
        b.craftsPerSecond = yield > 0 ? stage.targetRate / (yield * prodMult) : 0.0;
        b.outputRate = stage.targetRate;
        b.solidOutput = !isFluid(stage.itemId);
        if (!stage.modules.modules.empty() || !stage.modules.beacon.empty()) {
            info.stageModules[stage.recipeId] = stage.modules;
        }

        std::vector<std::pair<double, std::string>> solids; // (rate, item)
        if (recipe.contains("in") && recipe["in"].is_object()) {
            for (auto el = recipe["in"].begin(); el != recipe["in"].end(); ++el) {
                double consumed = -netYield(recipe, el.key());
                if (consumed < 0 || (consumed == 0 && el.key() == stage.itemId)) continue; // handed back whole: must come in once
                if (isFluid(el.key())) continue;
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
        // Solid by-products need the belt column beside Out, so no third input belt.
        if (recipe.contains("out") && recipe["out"].is_object())
            for (auto el = recipe["out"].begin(); el != recipe["out"].end(); ++el) {
                const double made = netYield(recipe, el.key());
                if (el.key() == stage.itemId || isFluid(el.key()) || made <= 0.0) continue;
                b.byProducts.push_back({el.key(), b.craftsPerSecond * made});
            }
        b.mixedOut = !b.loops() && !b.byProducts.empty() && b.solidOutput && solids.size() > 4;
        auto dropByProducts = [&]() {
            b.mixedOut = false;
            std::string byNames;
            for (const auto& [item, rate] : b.byProducts) byNames += (byNames.empty() ? "" : ", ") + getItemName(item);
            warnOnce(getItemName(stage.itemId) + ": no room to take away the by-product " + byNames + ", which will stop the machines");
            b.byProducts.clear();
        };
        if (recipe.contains("out") && recipe["out"].is_object())
            for (const auto& [rate, item] : solids)
                if (item != stage.itemId && recipe["out"].contains(item))
                    b.returned.push_back({item, b.craftsPerSecond * recipe["out"][item].get<double>()});
        if (b.loops()) {
            const size_t others = solids.size() - b.returned.size();
            const bool fits = b.returned.size() == 1 ? others <= (b.solidOutput ? 1u : 2u)
                                                     : b.returned.size() == 2 && b.byProducts.empty() && others <= (b.solidOutput ? 0u : 2u);
            if (!fits) {
                // No room for a loop: they leave with the by-products, which at least keeps
                // the machines running.
                std::string names;
                for (const auto& p : b.returned) {
                    names += (names.empty() ? "" : ", ") + getItemName(p.first);
                    b.byProducts.push_back(p);
                }
                warnOnce(getItemName(stage.itemId) + ": hands back " + names + ", which leaves with the by-products: "
                         "feed it in again, or the line needs more of it than planned");
                b.returned.clear();
            }
        }
        if (b.loops()) {
            std::vector<std::string> back, others;
            for (const auto& s : solids)
                (std::any_of(b.returned.begin(), b.returned.end(), [&](const auto& p) { return p.first == s.second; }) ? back : others).push_back(s.second);
            // The second item of a group rides on the right lane, where a single returned item arrives.
            if (b.solidOutput && others.size() == 1) { back.insert(back.begin(), others[0]); others.clear(); }
            b.groups.push_back(back);
            if (!others.empty()) b.groups.push_back(others);
            solids.clear();
        }
        const int maxGroups = b.byProducts.empty() || b.mixedOut || !b.solidOutput ? kMaxGroups : 2;
        int n = static_cast<int>(solids.size());
        int pairs = std::max(0, n - maxGroups);
        int singles = n - 2 * pairs;
        for (int i = 0; i < singles; ++i) b.groups.push_back({solids[i].second});
        for (int i = singles; i < n; i += 2) b.groups.push_back({solids[i].second, solids[i + 1].second});

        b.recipe = &recipe;

        bool hasFluid = false;
        for (const char* side : {"in", "out"})
            if (recipe.contains(side))
                for (auto el = recipe[side].begin(); el != recipe[side].end(); ++el) hasFluid |= isFluid(el.key());
        if (hasFluid) {
            int groups = static_cast<int>(b.groups.size());
            int leftNeed = b.leftFeeds(), rightNeed = b.rightFeeds();
            PortPlan pp = planPorts(b.machine.blueprintName, stage.recipeId, recipe, b.w, b.h, leftNeed, rightNeed,
                                    settings.layoutMode >= 1);
            if (!pp.ok) {
                info.unpipedRecipes.push_back(stage.recipeId);
                warnOnce(getItemName(stage.itemId) + ": fluids not piped, connect them by hand (" + pp.why + ")");
            } else {
                usePlan(b, pp);
            }
        }
        // Inserters move only so much per machine: when they cannot keep up even
        // at the fastest allowed tier, add machines (each then runs slower).
        // Estimate per side: the left takes A (long) and B, the right C and the
        // output (normal inserters onto a near Out, else long; a loader if K2
        // has one); a side's rows minus its pipe rows are shared out.
        {
            const double bestNormal = fasterNormal.empty() ? normalRate : fasterNormal.back().second;
            const double bestLong = fasterLong.empty() ? longRate : fasterLong.back().second;
            std::vector<double> needs;
            for (const auto& g : b.groups) {
                double r = 0.0;
                for (const auto& i : g) r += b.grossRate(i);
                needs.push_back(r);
            }
            const double busiest = std::accumulate(needs.begin(), needs.end(), b.outputRate + b.byRate());
            struct F { double need, per, loader = 0.0; }; // loader: what a loader moves in place of the inserters, one a machine
            std::vector<F> left, right, left2; // left2: A and B the other way round, the rows decide
            const bool near = needs.size() < 3;
            if (b.loops()) {
                left.push_back({needs[0], bestNormal});
                if (needs.size() >= 2) right.push_back({needs[1], bestNormal});
            } else {
                if (const int c = b.groupOnC(); c >= 0) {
                    right.push_back({needs[c], bestNormal});
                    needs.erase(needs.begin() + c);
                }
                if (needs.size() >= 1) left.push_back({needs[0], std::min(bestNormal, bestLong)}); // near normal may be slower than long
                if (needs.size() >= 2) {
                    left.push_back({needs[1], bestNormal});
                    left2 = {{needs[1], std::min(bestNormal, bestLong)}, {needs[0], bestNormal}};
                }
            }
            if (b.solidOutput) {
                right.push_back({b.outputRate + (b.mixedOut ? b.byRate() : 0.0), near ? bestNormal : bestLong,
                                 near && !b.hasByBelt() && !outLoader.empty() ? outLoaderRate : 0.0});
            }
            if (!b.loops() && !b.byProducts.empty() && b.freeRows(1) < b.rightFeeds()) dropByProducts();
            if (b.hasByBelt() && !b.mixedOut) right.push_back({b.byRate(), b.byFar() ? bestLong : bestNormal});
            auto rows = [&](const std::vector<F>& fs, int m) {
                int used = 0;
                for (const auto& f : fs)
                    used += f.need / m <= f.loader + 1e-9 ? 1 : std::max(1, static_cast<int>(std::ceil(f.need / m / f.per - 1e-9)));
                return used;
            };
            auto fits = [&](const std::vector<F>& fs, int slots, int m) { return rows(fs, m) <= slots; };
            const int slotsL = b.freeRows(-1), slotsR = b.freeRows(1);
            auto fit = [&](int k) { return fits(left, slotsL, k) && fits(left2, slotsL, k) && fits(right, slotsR, k); };
            int m = b.count;
            // Until the machine limit; a feed that never fits (more feeds than slots) keeps the count.
            const int most = 1 + static_cast<int>(std::ceil(busiest / std::min(bestNormal, bestLong)));
            while (m < most && !fit(m)) ++m;
            if (m > b.count && fit(m)) {
                warnOnce(getItemName(stage.itemId) + ": " + std::to_string(m) + " machines instead of " + std::to_string(b.count) +
                         ", so their inserters keep up");
                b.count = m;
            }
            // What later moves the pipes must leave these; what does not fit now asks for nothing.
            if (fit(b.count)) {
                b.rowsL = std::max(rows(left, b.count), rows(left2, b.count));
                b.rowsR = rows(right, b.count);
            }
        }
        const bool dense = settings.layoutMode >= 2;
        // (A third belt C would need its splitter on a mirrored part's Out column.)
        b.pairable = dense && !b.loops() && !b.mixedOut && b.fluidPorts.empty() && !b.groups.empty() && b.groups.size() <= 2;
        b.gap = dense ? 2 : kStageGap;
        if (settings.useBeacons || !stage.modules.beacon.empty()) {
            std::string bId = !stage.modules.beacon.empty() ? stage.modules.beacon
                            : (settings.defaultBeacon.empty() ? "item-beacon" : settings.defaultBeacon);
            BeaconInfo bi;
            if (getBeaconInfo(bId, bi)) b.gap = std::max(b.gap, bi.width);
        }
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
        // A column's belts carry at most the fastest tier: a single-item input belt
        // both lanes, a mixed one a lane per item, Out one lane (its inserters
        // drop from one side). Mirrored pairs (dense) share their A/B belts. An item
        // made here reaches the bus on one lane (each part's Out side-loads onto
        // it), so a belt tapped from it holds a lane's worth too.
        const double maxSpeed = tiers.empty() ? 0.0 : tiers.back().speed;
        std::set<std::string> madeHere;
        for (const auto& b : blocks)
            if (b.solidOutput) madeHere.insert(b.stage->itemId);
        for (auto& b : blocks) {
            if (maxSpeed <= 0.0) break;
            // Machines come whole: at most floor(cap / one machine's share) per part.
            auto need = [&](double rate, double cap) {
                if (b.count <= 0 || rate <= cap + 1e-9) return 1;
                const int perPart = std::max(1, static_cast<int>(std::floor(cap / (rate / b.count) + 1e-9)));
                return (b.count + perPart - 1) / perPart;
            };
            int n = 1;
            if (b.solidOutput) n = std::max(n, need(b.outputRate, maxSpeed / 2.0));
            if (b.hasByBelt()) n = std::max(n, need(b.byRate(), maxSpeed / 2.0)); // loaded from one side too
            for (const auto& g : b.groups)
                for (const auto& item : g) {
                    auto it = b.ingredientRate.find(item);
                    if (it == b.ingredientRate.end()) continue;
                    if (b.loops() && &g == &b.groups[0]) { // B carries all the machines take on one lane
                        n = std::max(n, need(b.grossRate(item), maxSpeed / 2.0));
                        continue;
                    }
                    const double cap = g.size() == 2 || madeHere.count(item) ? maxSpeed / 2.0 : maxSpeed;
                    // A pair-shared belt feeds two parts: each gets half of what one belt holds.
                    const int k = need(it->second, cap);
                    if (b.pairable && k > 1) {
                        const int perBelt = std::max(1, static_cast<int>(std::floor(cap / (it->second / b.count) + 1e-9)));
                        const int perPart = std::max(1, perBelt / 2);
                        n = std::max(n, (b.count + perPart - 1) / perPart);
                    } else n = std::max(n, k);
                }
            b.minParts = std::clamp(n, 1, std::max(1, b.count));
        }
        if (settings.layoutMode <= 0) {
            for (auto& b : blocks) b.parts = b.minParts; // spacious: one column per stage unless a belt can't carry it
        } else {
            int cap = chooseColumnCap(blocks, 2 * busRows + 1, settings.maxColumnHeight);
            for (auto& b : blocks) b.parts = partsFor(b, cap);
        }
    }

    // ---- Stage order: shorten bus rows ------------------------------------------
    // Adjacent swaps that keep every producer left of its consumers, accepted
    // when the estimated total bus length drops.
    auto consumes = [](const Block& consumer, const std::string& item) {
        for (const auto& g : consumer.groups)
            for (const auto& i : g)
                if (i == item) return true;
        for (const auto& p : consumer.fluidPorts)
            if (p.input && p.fluid == item) return true;
        return false;
    };
    auto estimate = [&](const std::vector<Block>& order) {
        std::unordered_map<std::string, int> producerX, firstUse, lastUse;
        std::unordered_map<std::string, int> prodIdx, lastIdx;
        int x = 0;
        const int n = static_cast<int>(order.size());
        for (int idx = 0; idx < n; ++idx) {
            const auto& b = order[idx];
            auto touch = [&](const std::string& item) {
                if (!firstUse.count(item)) firstUse[item] = x;
                lastUse[item] = x;
                lastIdx[item] = idx;
            };
            for (const auto& g : b.groups)
                for (const auto& i : g) touch(i);
            for (const auto& p : b.fluidPorts)
                if (p.input) touch(p.fluid);
            producerX[b.stage->itemId] = x + b.width();
            prodIdx[b.stage->itemId] = idx;
            x += b.width() + 1 + b.gap;
        }
        long long wirelen = 0;
        std::vector<int> cut(n + 1, 0);
        for (const auto& [item, last] : lastUse) {
            auto p = producerX.find(item);
            bool local = (p != producerX.end() && p->second < last);
            int start = local ? p->second : kLeftEdge;
            wirelen += last - start;
            int a = local ? prodIdx[item] : 0;
            int b = lastIdx[item];
            for (int k = a; k <= b && k < n; ++k) ++cut[k];
        }
        int peakCut = 0;
        for (int c : cut) peakCut = std::max(peakCut, c);
        // Balance total wirelength and peak concurrent bus tracks (cutwidth).
        return wirelen + static_cast<long long>(peakCut) * std::max(1, x / 4);
    };
    {
        // Topological insertion + adjacent swap pass: moves each stage anywhere
        // within its legal [earliestProducer+1 .. earliestConsumer-1] window to
        // minimize weighted wirelength + peak bus cutwidth.
        long long best = estimate(blocks);
        const int n = static_cast<int>(blocks.size());
        for (int pass = 0; pass < std::min(n, 8); ++pass) {
            bool improved = false;
            for (int i = 0; i < n; ++i) {
                int lo = 0, hi = n - 1;
                for (int j = 0; j < n; ++j) {
                    if (j == i) continue;
                    if (consumes(blocks[i], blocks[j].stage->itemId)) lo = std::max(lo, j < i ? j + 1 : j);
                    if (consumes(blocks[j], blocks[i].stage->itemId)) hi = std::min(hi, j > i ? j - 1 : j);
                }
                if (lo >= hi) continue;
                int bestPos = i;
                for (int pos = lo; pos <= hi; ++pos) {
                    if (pos == i) continue;
                    std::vector<Block> cand = blocks;
                    Block moved = std::move(cand[i]);
                    cand.erase(cand.begin() + i);
                    cand.insert(cand.begin() + pos, std::move(moved));
                    long long c = estimate(cand);
                    if (c < best) {
                        best = c;
                        bestPos = pos;
                    }
                }
                if (bestPos != i) {
                    Block moved = std::move(blocks[i]);
                    blocks.erase(blocks.begin() + i);
                    blocks.insert(blocks.begin() + bestPos, std::move(moved));
                    improved = true;
                }
            }
            if (!improved) break;
        }
    }

    // Chest handoffs need a producer right before its consumer: a stage whose
    // only consumer is one other stage moves to just before it (nothing in
    // between needs it, and its own producers stay to its left).
    const bool chains = useChains;
    if (chains) {
        for (int guard = 0; guard < static_cast<int>(blocks.size()); ++guard) {
            bool moved = false;
            for (int i = static_cast<int>(blocks.size()) - 1; i >= 0; --i) {
                const std::string& item = blocks[i].stage->itemId;
                int consumer = -1, n = 0;
                for (int j = 0; j < static_cast<int>(blocks.size()); ++j)
                    if (j != i && consumes(blocks[j], item)) { consumer = j; ++n; }
                if (n != 1 || consumer <= i + 1) continue;
                Block b = std::move(blocks[i]);
                blocks.erase(blocks.begin() + i);
                blocks.insert(blocks.begin() + (consumer - 1), std::move(b));
                moved = true;
            }
            if (!moved) break;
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
                for (auto& [item, rate] : s.byProducts) rate *= f;
                for (auto& [item, rate] : s.returned) rate *= f;
                s.parts = 1;
                s.part = p;
                s.first = first;
                expanded.push_back(std::move(s));
            }
        }
        blocks = std::move(expanded);
    }

    // ---- Chest handoffs -------------------------------------------------------
    // Neighbouring stages P -> C where C is P's only consumer, both one column
    // of the same machine height without pipes. Both get the larger machine
    // count (one producer per consumer); C's other inputs (at most two, single
    // items) go on K and its right belt C.
    if (chains) {
        auto regroup = [&](Block& b) {
            std::vector<std::pair<double, std::string>> solids;
            for (const auto& [item, rate] : b.ingredientRate)
                if (item != b.chainItem) solids.push_back({rate, item});
            std::sort(solids.begin(), solids.end(), [](const auto& a, const auto& c) {
                return a.first != c.first ? a.first > c.first : a.second < c.second;
            });
            b.groups.clear();
            for (const auto& [rate, item] : solids) b.groups.push_back({item});
        };
        auto consumers = [&](const std::string& item) { // stages, not sub-columns
            std::set<const ProductionStage*> n;
            for (const auto& b : blocks)
                for (const auto& g : b.groups)
                    for (const auto& i : g)
                        if (i == item) n.insert(b.stage);
            if (io && io->exports.count(item)) return 99; // also leaves for a later strip
            return static_cast<int>(n.size());
        };
        auto chestRowsNeeded = [&](double perMachine) {
            return std::max(1, static_cast<int>(std::ceil(perMachine / normalRate - 1e-9)));
        };
        // Chest rows of consumer C (layout b per cell, cell L) beside producer
        // stack P (a machines per cell): every chest must lie beside a
        // producer, with a belt row above and below when K carries a belt.
        auto placeChests = [&](Block& C, int a, int hP, int b, int L, int r, bool belt) {
            int lo = belt ? 1 : 0;
            int hi = C.h - (belt ? 1 : 0);
            for (int j = 0; j < b; ++j) hi = std::min(hi, a * hP - j * C.h);
            hi -= r;
            if (hi < lo || b * C.h > L) return false;
            C.chestRow0 = std::max(lo, std::min(hi, (C.h - r) / 2));
            C.chestRow1 = C.chestRow0 + r - 1;
            return true;
        };
        // Every producer machine needs enough chest rows beside it.
        auto producersServed = [&](const Block& C, int a, int hP, int b, double perProducer) {
            int need = chestRowsNeeded(perProducer);
            for (int i = 0; i < a; ++i) {
                int n = 0;
                for (int j = 0; j < b; ++j)
                    for (int k = C.chestRow0; k <= C.chestRow1; ++k) {
                        int y = j * C.h + k;
                        n += (y >= i * hP && y < (i + 1) * hP);
                    }
                if (n < need) return false;
            }
            return true;
        };
        // Can producer P hand over to consumer C (next to it) through chests?
        // Fills the cell shape; P keeps its cells when it is a middle stage.
        struct Link { int a = 0, b = 0, L = 0, cells = 0; };
        // Handed one input through chests, C takes another at its right side, where long
        // inserters then put its output past that belt: do they keep up with m machines?
        const double fastNormal = fasterNormal.empty() ? normalRate : std::max(normalRate, fasterNormal.back().second);
        const double fastLong = fasterLong.empty() ? longRate : std::max(longRate, fasterLong.back().second);
        auto rightKeepsUp = [&](const Block& C, const std::string& handed, int m) {
            double other = 0.0;
            for (const auto& [item, rate] : C.ingredientRate) if (item != handed) other = std::max(other, rate);
            if (other <= 0.0 || !C.solidOutput) return true;
            return std::ceil(other / m / fastNormal - 1e-9) + std::ceil(C.outputRate / m / fastLong - 1e-9) <= C.freeRows(1);
        };
        // Input belts P has without the next stage's K: A and B, or a middle
        // stage's own K when its producer does not use it.
        auto besideP = [](const Block& P) -> size_t { return P.chainPrev ? (P.kForPrev ? 0 : 1) : 2; };
        auto tryLink = [&](const Block& P, const Block& C, const Block* PP, int minCells, int tallest) {
            Link best;
            const std::string& item = P.stage->itemId;
            if (!C.ingredientRate.count(item)) return best;
            if (!P.solidOutput || P.chainNext) return best;
            if (P.hasByBelt() || C.hasByBelt()) return best; // their belt needs the columns
            if (P.chainPrev && !P.fluidPorts.empty()) return best;
            for (const auto& p : P.fluidPorts) if (p.side != -1) return best;
            for (const auto& p : C.fluidPorts) if (p.side != 1) return best;
            if (P.h < 3 || C.h < 3) return best;
            if (consumers(item) != 1) return best;
            int others = static_cast<int>(C.ingredientRate.size()) - 1;
            if (others > 2) return best;
            // P's right belt (C) is K: P may keep it when C does not need K.
            const bool pOnK = P.groups.size() > besideP(P);
            if (pOnK && (others == 2 || P.groups.size() > besideP(P) + 1)) return best;
            if (P.chainPrev && P.h != C.h) return best; // a middle stage's cells are fixed
            if (P.chainPrev)
                for (const auto& g : P.groups)
                    if (g.size() != 1) return best;
            const bool cBelt = (others == 2) || pOnK;
            const double total = C.ingredientRate.at(item);
            long bestH = std::numeric_limits<long>::max();
            for (int a = 1; a <= 4; ++a)
                for (int b = 1; b <= 4; ++b) {
                    if (P.chainPrev && (a != P.perCell || b != P.perCell)) continue;
                    int L = P.chainPrev ? P.cellLen : std::max(a * P.h, b * C.h);
                    if (L - a * P.h >= P.h || L - b * C.h >= C.h) continue; // no empty slot
                    int cells = std::max({(C.count + b - 1) / b, (P.count + a - 1) / a, minCells});
                    if (P.chainPrev) cells = std::max(cells, P.count / P.perCell);
                    for (int more = cells; more > 0 && !rightKeepsUp(C, item, cells * b); --more) ++cells;
                    Block probe = C;
                    int r = chestRowsNeeded(total / (cells * b));
                    if (!placeChests(probe, a, P.h, b, L, r, cBelt)) continue;
                    if (!producersServed(probe, a, P.h, b, total / (cells * a))) continue;
                    if (P.chainPrev && P.kBelt != (P.kForPrev || !P.groups.empty())) {
                        // P turns into a middle stage: its other input moves onto its K belt.
                        Block probeP = P;
                        int rp = chestRowsNeeded(P.ingredientRate.at(P.chainItem) / (cells * P.perCell));
                        if (!placeChests(probeP, PP->perCell, PP->h, P.perCell, P.cellLen, rp, true)) continue;
                    }
                    long height = static_cast<long>(cells) * L;
                    if (height > tallest) continue; // a taller column costs more than K saves
                    if (height < bestH || (height == bestH && a + b < best.a + best.b)) {
                        bestH = height;
                        best = {a, b, L, cells};
                    }
                }
            return best;
        };
        // Pipes must stay off the chest side: the producer's pipes go left, the
        // consumer's right. Re-plans the rotation if needed (keeps port rates).
        auto fitPorts = [&](Block& b, int forbid, int leftNeed, int rightNeed) {
            bool ok = b.pipeRow == 0;
            for (const auto& p : b.fluidPorts) ok &= (p.side == -forbid);
            return ok || replanPorts(b, leftNeed, rightNeed, forbid, Want{});
        };
        // Copies of P and C with their pipes moved off the chest side.
        auto fitPair = [&](Block& P, Block& C) {
            if (!P.fluidPorts.empty() && !P.chainPrev &&
                (!fitPorts(P, 1, std::min(static_cast<int>(P.groups.size()), 2), 0) || P.freeRows(-1) < P.rowsL)) return false;
            if (!C.fluidPorts.empty()) {
                int others = static_cast<int>(C.ingredientRate.size()) - 1;
                if (!fitPorts(C, -1, 0, (others >= 1 ? 1 : 0) + (C.solidOutput ? 1 : 0))) return false;
            }
            return true;
        };
        // Link P -> C with shape k (counts of the chain before P already set).
        auto applyLink = [&](Block& P, Block& C, const Block* PP, const Link& k) {
            const std::string& item = P.stage->itemId;
            if (!P.chainPrev) { P.perCell = k.a; P.cellLen = k.L; }
            C.perCell = k.b;
            C.cellLen = k.L;
            P.count = k.cells * P.perCell;
            C.count = k.cells * C.perCell;
            P.chainNext = true;
            C.chainPrev = true;
            C.chainItem = item;
            C.pairable = P.pairable = false;
            C.kForPrev = P.groups.size() > besideP(P);
            const bool cBelt = C.ingredientRate.size() == 3 || C.kForPrev;
            regroup(C);
            if (P.chainPrev && P.kBelt != (P.kForPrev || !P.groups.empty())) {
                P.kBelt = true;
                placeChests(P, PP->perCell, PP->h, P.perCell, P.cellLen,
                            chestRowsNeeded(P.ingredientRate.at(P.chainItem) / P.count), P.kBelt);
            }
            C.kBelt = cBelt;
            placeChests(C, k.a, P.h, k.b, k.L, chestRowsNeeded(C.ingredientRate.at(item) / C.count), cBelt);
        };
        int tallest = 0;
        for (const auto& b : blocks) tallest = std::max(tallest, b.spanH());

        // Split stages: producer P in n sub-columns right before consumer C in
        // n sub-columns are re-balanced and interleaved P0 C0 P1 C1 ..., each
        // pair handing over through chests; only when every pair can.
        auto resplit = [](const std::vector<Block>& parts, int n) {
            Block whole = parts[0];
            whole.count = 0;
            whole.craftsPerSecond = whole.outputRate = 0.0;
            for (auto& [item, rate] : whole.ingredientRate) rate = 0.0;
            for (const auto& b : parts) {
                whole.count += b.count;
                whole.craftsPerSecond += b.craftsPerSecond;
                whole.outputRate += b.outputRate;
                for (const auto& [item, rate] : b.ingredientRate) whole.ingredientRate[item] += rate;
            }
            std::vector<Block> out;
            for (int p = 0; p < n; ++p) {
                Block s = whole;
                s.count = whole.count / n + (p < whole.count % n ? 1 : 0);
                double f = static_cast<double>(s.count) / whole.count;
                s.craftsPerSecond *= f;
                s.outputRate *= f;
                for (auto& [item, rate] : s.ingredientRate) rate *= f;
                s.part = p;
                s.totalCount = whole.count;
                out.push_back(std::move(s));
            }
            return out;
        };
        for (size_t i = 0; i < blocks.size();) {
            size_t k = 1, m = 0;
            while (i + k < blocks.size() && blocks[i + k].stage == blocks[i].stage) ++k;
            while (i + k + m < blocks.size() && blocks[i + k + m].stage == blocks[i + k].stage) ++m;
            if (m == 0 || (k == 1 && m == 1) || blocks[i].part != 0) { i += k; continue; }
            if (k != m) { i += k; continue; } // re-splitting into more sub-columns costs more than K saves
            std::vector<Block> Ps(blocks.begin() + i, blocks.begin() + i + k);
            std::vector<Block> Cs(blocks.begin() + i + k, blocks.begin() + i + k + m);
            int n = static_cast<int>(std::max(k, m));
            if (std::min(Ps[0].count, Cs[0].count) * 1 < 1 || Ps[0].totalCount < n || Cs[0].totalCount < n) { i += k; continue; }
            Ps = resplit(Ps, n);
            Cs = resplit(Cs, n);
            std::vector<Link> links;
            for (int j = 0; j < n; ++j) {
                if (!fitPair(Ps[j], Cs[j])) break;
                Link l = tryLink(Ps[j], Cs[j], nullptr, 0, tallest);
                if (!l.a) break;
                links.push_back(l);
            }
            if (static_cast<int>(links.size()) != n) { i += k; continue; }
            std::vector<Block> merged;
            int pTotal = 0, cTotal = 0;
            for (int j = 0; j < n; ++j) {
                applyLink(Ps[j], Cs[j], nullptr, links[j]);
                pTotal += Ps[j].count;
                cTotal += Cs[j].count;
            }
            for (int j = 0; j < n; ++j) {
                Ps[j].totalCount = pTotal;
                Cs[j].totalCount = cTotal;
                Ps[j].first = static_cast<int>(i);
                Cs[j].first = static_cast<int>(i) + 1;
                merged.push_back(std::move(Ps[j]));
                merged.push_back(std::move(Cs[j]));
            }
            blocks.erase(blocks.begin() + i, blocks.begin() + i + k + m);
            blocks.insert(blocks.begin() + i, std::make_move_iterator(merged.begin()), std::make_move_iterator(merged.end()));
            i += 2 * n;
        }

        // Whole stages, chains of any length.
        for (size_t i = 0; i + 1 < blocks.size(); ++i) {
            Block& P = blocks[i];
            Block& C = blocks[i + 1];
            if (P.totalCount != P.count || C.totalCount != C.count) continue; // split stages: above
            const Block* PP = P.chainPrev ? &blocks[i - 1] : nullptr;
            Block P2 = P, C2 = C;
            if (!C.ingredientRate.count(P.stage->itemId) || !fitPair(P2, C2)) continue;
            Link l = tryLink(P2, C2, PP, 0, tallest);
            if (!l.a) continue;
            P = std::move(P2);
            C = std::move(C2);
            // The whole chain gets l.cells cells.
            size_t s0 = i;
            while (s0 > 0 && blocks[s0].chainPrev) --s0;
            for (size_t q = s0; q < i; ++q) blocks[q].count = blocks[q].totalCount = l.cells * blocks[q].perCell;
            applyLink(P, C, PP, l);
            P.totalCount = P.count;
            C.totalCount = C.count;
        }
    }
    {   // Interleaving changed indices: sub-columns find their part 0 again.
        std::unordered_map<const ProductionStage*, int> part0;
        for (int bi = 0; bi < static_cast<int>(blocks.size()); ++bi) {
            if (blocks[bi].part == 0) part0[blocks[bi].stage] = bi;
            blocks[bi].first = part0[blocks[bi].stage];
        }
    }

    // ---- Fluid handoffs -----------------------------------------------------------
    // Producer P (right port) next to its only consumer C (left port), both one
    // sub-column: C's port goes under its belts to P's line, which only spans
    // the ports. Kept only if that pipe-to-ground reaches.
    if (settings.layoutMode >= 1) {
        const int reach = pipesFor(settings.surface).toGroundMax;
        auto whole = [&](size_t i) {
            return blocks[i].count == blocks[i].totalCount &&
                   (i == 0 || blocks[i - 1].stage != blocks[i].stage) &&
                   (i + 1 == blocks.size() || blocks[i + 1].stage != blocks[i].stage);
        };
        // Re-plans b's rotation so fluid f's port (in or out) is on `side`.
        auto replan = [&](Block& b, const std::string& f, bool input, int side) {
            return replanPorts(b, b.leftFeeds(), b.rightFeeds(), 2, Want{f, input, side}) &&
                   b.freeRows(-1) >= b.rowsL && b.freeRows(1) >= b.rowsR;
        };
        for (size_t i = 0; i + 1 < blocks.size(); ++i) {
            if (!whole(i) || !whole(i + 1)) continue;
            if (blocks[i].chainNext || blocks[i + 1].chainPrev || blocks[i].pairable || blocks[i + 1].pairable) continue;
            for (size_t pi = 0; pi < blocks[i].fluidPorts.size(); ++pi) {
                if (blocks[i].fluidPorts[pi].input) continue;
                const std::string f = blocks[i].fluidPorts[pi].fluid;
                // Planned to match only for what P is there to make: a by-product is more or
                // less than C takes, and without another way out it fills up and stops P.
                if (f != blocks[i].stage->itemId) continue;
                if (io && (io->exports.count(f) || io->imports.count(f))) continue;
                int users = 0, makers = 0, ci = -1;
                for (size_t j = 0; j < blocks.size(); ++j)
                    for (size_t k = 0; k < blocks[j].fluidPorts.size(); ++k) {
                        const FluidPort& q = blocks[j].fluidPorts[k];
                        if (q.fluid != f) continue;
                        if (q.input) { ++users; if (j == i + 1) ci = static_cast<int>(k); }
                        else ++makers;
                    }
                if (users != 1 || makers != 1 || ci < 0) continue;
                Block P = blocks[i], C = blocks[i + 1];
                bool pLocal = false;
                for (const auto& q : P.fluidPorts) pLocal |= q.local;
                if (P.fluidPorts[pi].side != 1 && (pLocal || P.chainPrev || !replan(P, f, false, 1))) continue;
                if (C.fluidPorts[ci].side != -1 && (C.chainNext || !replan(C, f, true, -1))) continue;
                // Port indices may move with a new rotation.
                int po = -1, co = -1;
                for (size_t k = 0; k < P.fluidPorts.size(); ++k) if (!P.fluidPorts[k].input && P.fluidPorts[k].fluid == f) po = static_cast<int>(k);
                for (size_t k = 0; k < C.fluidPorts.size(); ++k) if (C.fluidPorts[k].input && C.fluidPorts[k].fluid == f) co = static_cast<int>(k);
                if (po < 0 || co < 0) continue;
                FluidPort& out = P.fluidPorts[po];
                // x of P's line and of C's machine, relative to P.x0 (as placed below).
                bool trimR = !P.solidOutput && P.groups.size() < 3 && !P.chainNext;
                int rightEnd = trimR ? 3 + P.w : 5 + P.w, kR = 0;
                for (int k = 0; k < po; ++k) kR += (P.fluidPorts[k].side > 0 && !P.fluidPorts[k].inColumn);
                bool outer = true; // C's pipe comes up beside the line: no other line of P further right
                for (size_t k = po + 1; k < P.fluidPorts.size(); ++k) outer &= !(P.fluidPorts[k].side > 0 && !P.fluidPorts[k].inColumn);
                if (!outer) continue;
                int lineX = out.inColumn ? 3 + P.w : rightEnd + 3 + Block::lineOffset(kR);
                C.fluidPorts[co].local = true;
                bool trimL = C.groups.empty() && C.zoneWidth() == 0;
                int cx0 = rightEnd + 1 + P.rightPad() + P.gap + C.zoneWidth() + C.leftPad() - (trimL ? 2 : 0);
                if (cx0 + 2 - (lineX + 1) > reach) continue;
                out.local = true;
                C.fluidPorts[co].inColumn = false;
                blocks[i] = std::move(P);
                blocks[i + 1] = std::move(C);
                break; // port indices of blocks[i] may have changed
            }
        }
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
    // Fold: imported items take their slots in the order the strip above
    // exports them, so the transfers between strips need not cross.
    std::unordered_map<std::string, int> importRank;
    if (io)
        for (size_t i = 0; i < io->importOrder.size(); ++i) importRank.emplace(io->importOrder[i], static_cast<int>(i));
    if (!importRank.empty()) {
        std::vector<int> slots;
        std::vector<std::string> ranked;
        for (size_t i = 0; i < itemOrder.size(); ++i)
            if (importRank.count(itemOrder[i])) { slots.push_back(static_cast<int>(i)); ranked.push_back(itemOrder[i]); }
        std::sort(ranked.begin(), ranked.end(), [&](const auto& a, const auto& b) { return importRank[a] < importRank[b]; });
        for (size_t i = 0; i < slots.size(); ++i) {
            itemOrder[slots[i]] = ranked[i];
            itemPos[ranked[i]] = slots[i];
        }
    }

    std::vector<Row> rows;
    std::unordered_map<std::string, int> itemRow;
    // Collector rows first: a split product nobody here consumes (the target)
    // gathers its sub-columns' outputs onto one belt.
    std::unordered_map<std::string, int> producerCount;
    for (const auto& b : blocks)
        if (b.solidOutput && !b.chainNext) ++producerCount[b.stage->itemId];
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

    // Fluid rows go below all belt rows, so belt branches never cross them.
    std::unordered_map<std::string, int> fluidRow;
    auto newFluidRow = [&](const std::string& fluid, bool drain) {
        Row r;
        r.fluid = true;
        r.drain = drain;
        r.item = fluid;
        rows.push_back(r);
        return static_cast<int>(rows.size()) - 1;
    };
    if (!importRank.empty()) { // imported fluids first, in the order they arrive
        std::vector<std::string> in;
        for (const auto& b : blocks)
            for (const auto& p : b.fluidPorts)
                if (p.input && importRank.count(p.fluid) && std::find(in.begin(), in.end(), p.fluid) == in.end()) in.push_back(p.fluid);
        std::sort(in.begin(), in.end(), [&](const auto& a, const auto& b) { return importRank[a] < importRank[b]; });
        for (const auto& f : in) fluidRow[f] = newFluidRow(f, false);
    }
    for (auto& b : blocks)
        for (auto& p : b.fluidPorts)
            if (p.input && !p.local) {
                if (!fluidRow.count(p.fluid)) fluidRow[p.fluid] = newFluidRow(p.fluid, false);
                p.row = fluidRow[p.fluid];
            }
    // Outputs: one row per stage and fluid; sub-columns of a split stage share it.
    std::map<std::pair<const ProductionStage*, std::string>, int> outRow;
    for (auto& b : blocks)
        for (auto& p : b.fluidPorts)
            if (!p.input && !p.local) {
                auto key = std::make_pair(b.stage, p.fluid);
                auto known = outRow.find(key);
                if (known != outRow.end()) { p.row = known->second; continue; }
                auto it = fluidRow.find(p.fluid);
                bool mainProduct = (p.fluid == b.stage->itemId);
                if (mainProduct && it != fluidRow.end() && rows[it->second].start == INT_MIN) {
                    p.row = it->second;
                    rows[p.row].start = 0; // marks "has a producer"; set to the line below
                } else {
                    p.row = newFluidRow(p.fluid, true);
                }
                outRow[key] = p.row;
            }

    // Fold: products leaving for a later strip get a row even without a
    // consumer here, and items only passing through get one from edge to edge.
    if (io) {
        for (const auto& b : blocks) {
            const std::string& item = b.stage->itemId;
            if (!b.solidOutput || b.chainNext || b.part != 0 || !io->exports.count(item) || itemRow.count(item)) continue;
            Row r;
            r.item = item;
            r.sink = true;
            itemRow[item] = static_cast<int>(rows.size());
            rows.push_back(r);
        }
        std::vector<std::string> passing(io->exports.begin(), io->exports.end());
        std::sort(passing.begin(), passing.end(), [&](const auto& a, const auto& b) {
            auto ra = importRank.find(a), rb = importRank.find(b);
            int x = ra == importRank.end() ? INT_MAX : ra->second, y = rb == importRank.end() ? INT_MAX : rb->second;
            return x != y ? x < y : a < b;
        });
        for (const auto& item : passing) {
            if (itemRow.count(item) || fluidRow.count(item)) continue;
            bool produced = false;
            for (const auto& row : rows) produced |= row.fluid && row.item == item && !row.drain; // by-products drain apart
            for (const auto& b : blocks) produced |= b.stage->itemId == item;
            if (produced) continue;
            if (isFluid(item)) fluidRow[item] = newFluidRow(item, false);
            else {
                Row r;
                r.item = item;
                itemRow[item] = static_cast<int>(rows.size());
                rows.push_back(r);
            }
        }
    }

    // ---- Horizontal placement ---------------------------------------------------
    int estNorthMaxH = 0;
    for (const auto& b : blocks) estNorthMaxH = std::max(estNorthMaxH, b.spanH());
    int cursor = 0;
    int cursorN = 0, cursorS = 0;
    bool hasSouthBlocks = false;
    std::set<int> busyColsN, busyColsS; // vertical belt/splitter x-columns on each side
    std::unordered_map<std::string, int> prodRightX; // rightmost Out x per produced item
    for (int bi = 0; bi < static_cast<int>(blocks.size()); ++bi) {
        Block& b = blocks[bi];
        if (settings.layoutMode >= 3 && !io) {
            if (b.part == 0) {
                bool canSouth = b.fluidPorts.empty() && !b.hasByBelt() && !b.chainPrev && !b.chainNext && b.mixedCount() == 0 &&
                                !b.groups.empty() && b.spanH() <= 24;
                int minX = 0;
                for (const auto& g : b.groups)
                    for (const auto& it : g)
                        if (prodRightX.count(it)) minX = std::max(minX, prodRightX[it] + 3);
                int tryN = std::max(cursorN, minX);
                int tryS = std::max(cursorS, minX);
                if (canSouth && tryS < tryN) {
                    b.southSide = true;
                    hasSouthBlocks = true;
                    cursor = tryS;
                } else {
                    cursor = tryN;
                }
            } else {
                b.southSide = blocks[b.first].southSide;
                cursor = b.southSide ? cursorS : cursorN;
            }
        }
        b.zoneStart = cursor;
        b.x0 = cursor + b.zoneWidth() + b.leftPad();
        b.trimLeft = settings.layoutMode >= 1 && bi > 0 && b.groups.empty() && b.zoneWidth() == 0 &&
                     !b.pairable && !b.chainPrev && !b.southSide;
        b.trimRight = settings.layoutMode >= 1 && !b.solidOutput && !b.hasByBelt() && b.groups.size() < 3 && !b.pairable && !b.chainNext && !b.southSide;
        if (b.trimLeft) b.x0 -= 2;
        // Dense: an even part mirrors and pairs with the next part of its stage;
        // the partner's A/B columns are this part's B/A columns.
        if (b.pairable && b.part % 2 == 0 && bi + 1 < static_cast<int>(blocks.size()) &&
            blocks[bi + 1].stage == b.stage && blocks[bi + 1].part == b.part + 1) {
            b.mirror = true;
        } else if (bi > 0 && blocks[bi - 1].mirror && blocks[bi - 1].stage == b.stage && blocks[bi - 1].part + 1 == b.part) {
            b.pairedWithPrev = true;
            b.x0 = blocks[bi - 1].x0 + 4 + b.w;
            b.zoneStart = b.x0;
        } else if (b.chainPrev) {
            // Track 4: 1-tile direct insertion (machine -> inserter -> machine) when equal height, no K belt, no pipes.
            const Block& prev = blocks[bi - 1];
            if (prev.h == b.h && prev.count == b.count && !b.cellLen && !b.kBelt &&
                prev.fluidPorts.empty() && b.fluidPorts.empty() && !prev.chainPrev) {
                b.directChain = true;
                b.x0 = prev.x0 + 1 + prev.w; // 1-tile inserter column at b.X(2) = prev.x0 + 3 + prev.w
            } else {
                b.x0 = prev.x0 + 3 + prev.w; // K (= X(1)) right after the producer's output inserters
            }
            b.zoneStart = b.x0;
        }
        // Track 2: Skyline vertical stacking of short single-input solid stages above the previous short stage.
        if (settings.layoutMode >= 1 && (!io || io->wholeLine) && bi > 0 && !b.southSide && !b.chainPrev && !b.chainNext &&
            !settings.noStack.count(b.stage->itemId) &&
            !b.mirror && !b.pairedWithPrev && b.fluidPorts.empty() && b.mixedCount() == 0 &&
            b.groups.size() == 1 && b.solidOutput && !b.hasByBelt() && !blocks[bi - 1].hasByBelt()) {
            const Block& prev = blocks[bi - 1];
            bool prevOk = !prev.southSide && !prev.stackedOnPrev && !prev.chainPrev && !prev.chainNext &&
                          !prev.mirror && !prev.pairedWithPrev && prev.fluidPorts.empty() && prev.mixedCount() == 0 &&
                          prev.w == b.w && prev.groups.size() == 1 && prev.solidOutput && prev.outNear &&
                          !consumes(b, prev.stage->itemId) &&
                          // both outputs turn onto bus rows (see the row order below)
                          itemRow.count(b.stage->itemId) && itemRow.count(prev.stage->itemId) &&
                          prev.spanH() + 2 + b.spanH() <= estNorthMaxH;
            if (prevOk) {
                int bRow = itemRow.count(b.groups[0][0]) ? itemRow[b.groups[0][0]] : -1;
                int pRow = prev.groupRow.empty() ? -1 : prev.groupRow[0];
                if (bRow >= 0 && pRow >= 0 && bRow < pRow) {
                    b.stackedOnPrev = true;
                    b.x0 = prev.x0;
                    b.zoneStart = prev.zoneStart;
                    b.trimLeft = false;
                    b.trimRight = false;
                }
            }
        }
        // Dual-sided: nudge right if any vertical belt/pipe/splitter column comes within 2 tiles of the opposite side.
        if (settings.layoutMode >= 3 && !io && !b.pairedWithPrev && !b.chainPrev) {
            const auto& opp = b.southSide ? busyColsN : busyColsS;
            auto nearOpp = [&](int c) {
                for (int d = -3; d <= 3; ++d)
                    if (opp.count(c + d)) return true;
                return false;
            };
            auto collidesOpp = [&](int testX0) {
                int cols[] = {testX0, testX0 + 1, testX0 + 4 + b.w, testX0 + 5 + b.w};
                for (int c : cols) if (nearOpp(c)) return true;
                if (b.leftPad() > 0)
                    for (int c = testX0 - b.leftPad(); c < testX0; ++c) if (nearOpp(c)) return true;
                if (b.rightPad() > 0)
                    for (int c = testX0 + 5 + b.w + 1; c <= testX0 + 5 + b.w + b.rightPad(); ++c) if (nearOpp(c)) return true;
                if (b.mirror) {
                    int px0 = testX0 + 4 + b.w;
                    int pcols[] = {px0, px0 + 1, px0 + 4 + b.w, px0 + 5 + b.w};
                    for (int c : pcols) if (nearOpp(c)) return true;
                }
                return false;
            };
            while (collidesOpp(b.x0)) { ++b.x0; ++b.zoneStart; }
        }
        int kL = 0, kR = 0;
        for (auto& p : b.fluidPorts)
            if (p.local && p.input) { // the producer's line, just left
                for (const auto& q : blocks[bi - 1].fluidPorts)
                    if (q.local && q.fluid == p.fluid) p.lineX = q.lineX;
            } else p.lineX = p.inColumn ? (p.side < 0 ? b.X(2) : b.X(3 + b.w))
                    : p.side < 0 ? b.x0 - (b.trimLeft ? 1 : 3) - Block::lineOffset(kL++)
                    : p.side > 0 ? b.rightEnd() + 3 + Block::lineOffset(kR++) : b.x0 + 3 + p.localRow;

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
        // A mirrored part swaps A and B so the shallower row stays on the left belt.
        if (b.chainPrev) {
            // K carries a belt only when it must: a middle stage's one input,
            // or the second input of the last stage (the first goes on C).
            if (b.chainNext) { // own K unless the producer uses it, then the next stage's K
                for (size_t k = 0; k < order.size(); ++k)
                    b.groupColumn[order[k]] = (k == 0 && !b.kForPrev) ? b.X(1) : b.X(4 + b.w);
            } else if (order.size() == 1) {
                b.groupColumn[order[0]] = b.X(4 + b.w);
            } else if (order.size() == 2) {
                b.groupColumn[order[0]] = b.X(1);
                b.groupColumn[order[1]] = b.X(4 + b.w);
            }
        } else if (b.loops()) {
            b.groupColumn[0] = b.X(0);
            if (order.size() == 2) b.groupColumn[1] = b.X(4 + b.w);
        } else if (order.size() == 1) {
            b.groupColumn[order[0]] = b.X((b.mirror || b.stackedOnPrev) ? 0 : 1);
        } else if (order.size() >= 2) {
            if (const int c = b.groupOnC(); c >= 0) { // last in the order
                order.erase(std::find(order.begin(), order.end(), c));
                order.push_back(c);
            }
            bool swapAB = b.mirror ^ b.southSide;
            b.groupColumn[order[0]] = b.X(swapAB ? 1 : 0);
            b.groupColumn[order[1]] = b.X(swapAB ? 0 : 1);
            if (order.size() == 3) b.groupColumn[order[2]] = b.X(4 + b.w);
        }
        b.outNear = b.solidOutput && !b.chainNext && !b.stackedOnPrev &&
                    std::find(b.groupColumn.begin(), b.groupColumn.end(), b.X(4 + b.w)) == b.groupColumn.end();
        {
            const double best = fasterNormal.empty() ? normalRate : fasterNormal.back().second;
            const double crafts = b.count > 0 ? b.craftsPerSecond / b.count : 0.0;
            const json& rec = *b.recipe;
            double self = 0.0; // what the machine takes back off Out
            if (rec.contains("in") && rec["in"].contains(b.stage->itemId)) self = crafts * rec["in"][b.stage->itemId].get<double>();
            const int rows = b.freeRows(1) - (self > 0.0 ? std::max(1, static_cast<int>(std::ceil(self / best - 1e-9))) : 0);
            b.outByLoader = b.outNear && !b.hasByBelt() && !outLoader.empty() &&
                            crafts * netYield(rec, b.stage->itemId) > std::max(1, rows) * best * 1.0001;
        }
        int nextCur = b.stackedOnPrev ? cursor
                    : b.mirror ? b.x0 + 4 + b.w
                    : b.chainNext ? b.X(3 + b.w) + 1
                    : std::max(cursor, b.rightEnd() + 1 + b.rightPad() + b.gap);
        if (settings.layoutMode >= 3 && !io) {
            auto& myCols = b.southSide ? busyColsS : busyColsN;
            myCols.insert(b.outX());
            for (int c : b.groupColumn) myCols.insert(c);
            for (int t : b.zoneT) if (t >= 0) myCols.insert(t);
            for (const auto& p : b.fluidPorts) myCols.insert(p.lineX);
            if (b.southSide) cursorS = nextCur;
            else cursorN = nextCur;
            if (b.solidOutput) prodRightX[b.stage->itemId] = std::max(prodRightX[b.stage->itemId], b.outX());
            cursor = std::max(cursorN, cursorS);
        } else {
            cursor = nextCur;
        }
    }
    const int rightEdge = cursor;
    for (size_t i = 0; i < blocks.size(); ++i) {
        int x1 = i + 1 < blocks.size() ? blocks[i + 1].zoneStart : cursor;
        info.stageSpans.push_back({static_cast<int>(blocks[i].stage - stages.data()), blocks[i].zoneStart, x1, blocks[i].spanH()});
    }

    // ---- Reserved power pockets inside tall/wide dense columns ----------------
    // Wide multi-column stages (> 2 * supply tiles across and tall) leave no
    // interior 2x2 space for substations unless we insert periodic vertical pockets.
    {
        int poleSize = 2;
        double poleSupply = 9.0;
        if (m_fluidPorts.contains("poles")) {
            const json& P = m_fluidPorts["poles"];
            for (const std::string& n : {settings.defaultPole, std::string("substation"), std::string("medium-electric-pole"),
                                         std::string("small-electric-pole")}) {
                if (!n.empty() && P.contains(n)) {
                    poleSize = P[n].value("size", 1);
                    poleSupply = P[n].value("supply", 2.5);
                    break;
                }
            }
        }
        std::unordered_map<const ProductionStage*, int> stageParts;
        for (const auto& b : blocks) ++stageParts[b.stage];
        const int maxUnpoweredSpan = std::max(6, static_cast<int>(std::floor(2.0 * poleSupply - 4.0)));
        for (auto& b : blocks) {
            if (b.chainPrev || b.chainNext || b.cellLen || b.portsOn(0) > 0 || b.count < 2 || b.stackedOnPrev) continue;
            if (stageParts[b.stage] >= 3 && b.count * b.h > maxUnpoweredSpan) {
                b.poleGap = poleSize;
                b.poleEvery = std::max(1, maxUnpoweredSpan / b.h);
            }
            // Track 3: reserve interior beacon pockets inside wide/tall beaconed columns.
            if ((settings.useBeacons || !b.stage->modules.beacon.empty()) && stageParts[b.stage] >= 2) {
                std::string bId = !b.stage->modules.beacon.empty() ? b.stage->modules.beacon
                                : (settings.defaultBeacon.empty() ? "item-beacon" : settings.defaultBeacon);
                BeaconInfo bi;
                if (getBeaconInfo(bId, bi) && b.w >= bi.width && b.count * b.h > 2 * bi.range) {
                    b.poleGap = std::max(b.poleGap, bi.height);
                    int bEvery = std::max(1, (2 * bi.range) / b.h);
                    b.poleEvery = b.poleEvery ? std::min(b.poleEvery, bEvery) : bEvery;
                }
            }
        }
    }

    int maxHeight = 0;
    for (size_t i = 0; i < blocks.size(); ++i) {
        if (blocks[i].southSide) continue;
        if (blocks[i].stackedOnPrev) maxHeight = std::max(maxHeight, blocks[i - 1].spanH() + 2 + blocks[i].spanH());
        else maxHeight = std::max(maxHeight, blocks[i].spanH());
    }
    for (size_t i = 0; i < blocks.size(); ++i) {
        if (blocks[i].southSide) continue;
        if (blocks[i].stackedOnPrev) blocks[i].top = blocks[i - 1].top - 2 - blocks[i].spanH();
        else blocks[i].top = maxHeight - blocks[i].spanH(); // bottom-aligned
    }
    const int busTop = maxHeight + 1;
    // Bus rows sit on tracks (two tiles each: spare above, belt). Rows whose
    // spans do not overlap may share a track (assigned below).
    std::vector<int> track;
    // Pitch 1 (compact, dense when it works out): tracks are single tile rows,
    // a row's spare tiles lie on the track above (the row there hops them).
    const int pitch = busPitch;
    auto rowY = [&](int r) { return busTop + pitch * track[r] + 1; };
    auto spareY = [&](int r) { return rowY(r) - 1; };
    std::vector<std::pair<int, int>> mergeRows; // (merge tile x, mixed row)

    // ---- Taps, sources and throughput ------------------------------------------
    std::unordered_map<std::string, int> producerX;              // first sub-column's Out
    std::unordered_map<std::string, std::vector<int>> producerJoins; // the others
    for (const auto& b : blocks) {
        if (!b.solidOutput || b.chainNext) continue;
        if (b.part == 0) producerX[b.stage->itemId] = b.outX();
        else producerJoins[b.stage->itemId].push_back(b.outX());
    }

    for (int bi = 0; bi < static_cast<int>(blocks.size()); ++bi) {
        const Block& b = blocks[bi];
        for (size_t gi = 0; gi < b.groups.size(); ++gi) {
            int r = b.groupRow[gi];
            Tap tap;
            tap.x = b.groupColumn[gi];
            tap.up = !b.southSide;
            tap.columnTop = b.loops() && gi == 0 ? b.top - 1 : b.top; // over the top, see Block::returned
            // K belt: the stage drawing lays it between the chests; the tap
            // brings it up to just below the machines.
            if ((b.chainPrev && tap.x == b.X(1)) || (b.chainNext && tap.x == b.X(4 + b.w))) tap.columnTop = b.top + b.spanH();
            bool shared = b.pairedWithPrev && (tap.x == b.X(0) || tap.x == b.X(1));
            if (shared) {
                // The mirrored partner (at least as tall) taps this belt.
                if (rows[r].mixed) {
                    double laneNeed = 0.0;
                    for (const auto& item : b.groups[gi]) laneNeed = std::max(laneNeed, b.ingredientRate.at(item));
                    rows[r].needSpeed += 2.0 * laneNeed;
                } else {
                    for (auto& pt : rows[r].taps)
                        if (pt.targetRow < 0 && pt.x == tap.x) { pt.rate += b.ingredientRate.at(b.groups[gi][0]); break; }
                }
                for (const auto& item : b.groups[gi]) {
                    rows[itemRow[item]].needSpeed += b.ingredientRate.at(item);
                    rows[itemRow[item]].rate += b.ingredientRate.at(item);
                }
                continue;
            }
            if (b.groups[gi].size() == 1) {
                tap.rate = b.ingredientRate.at(b.groups[gi][0]);
                tap.blockIdx = bi;
                tap.groupIdx = static_cast<int>(gi);
            }
            rows[r].taps.push_back(tap);

            double laneNeed = 0.0;
            for (const auto& item : b.groups[gi]) laneNeed = std::max(laneNeed, b.ingredientRate.at(item));
            if (b.groups[gi].size() == 2) rows[r].needSpeed += 2.0 * laneNeed; // one lane each
            if (b.groups[gi].size() == 2 && b.part == 0) {
                Row& m = rows[r];
                m.start = b.zoneT[gi];
                double sumX = 0.0, sumY = 0.0;
                for (const auto& ob : blocks) {
                    if (ob.stage != b.stage) continue;
                    if (ob.ingredientRate.count(m.itemX)) sumX += ob.ingredientRate.at(m.itemX);
                    if (ob.ingredientRate.count(m.itemY)) sumY += ob.ingredientRate.at(m.itemY);
                }
                Tap fromX;
                fromX.x = m.start;
                fromX.up = false;
                fromX.targetRow = r;
                fromX.rate = sumX;
                rows[itemRow[m.itemX]].taps.push_back(fromX);
                Tap fromY;
                fromY.x = m.start;
                fromY.up = true;
                fromY.targetRow = r;
                fromY.rate = sumY;
                rows[itemRow[m.itemY]].taps.push_back(fromY);
                mergeRows.push_back({m.start, r});
            }
            for (const auto& item : b.groups[gi]) {
                rows[itemRow[item]].needSpeed += b.ingredientRate.at(item);
                rows[itemRow[item]].rate += b.ingredientRate.at(item);
            }
        }
    }

    for (auto& r : rows)
        if (r.fluid) r.start = INT_MIN;
    for (auto& b : blocks) {
        for (auto& p : b.fluidPorts) {
            if (p.local) continue;
            int lineTop = p.side == 0 ? b.top + b.spanH() : b.top + p.localRow;
            if (p.input) {
                Tap tap;
                tap.x = p.lineX;
                tap.columnTop = lineTop;
                rows[p.row].taps.push_back(tap);
                rows[p.row].rate += p.rate;
            } else if (rows[p.row].fromProducer) {
                rows[p.row].fluidJoins.push_back({p.lineX, lineTop}); // another sub-column
                rows[p.row].rate += p.rate;
            } else {
                rows[p.row].start = p.lineX;
                rows[p.row].lineTop = lineTop;
                rows[p.row].fromProducer = true;
                rows[p.row].rate = p.rate;
            }
        }
    }
    // A fluid used before (left of) its producer: feed it from the left edge and
    // give the producer a drain row of its own.
    for (int r = 0; r < static_cast<int>(rows.size()); ++r) {
        if (!rows[r].fluid || rows[r].drain) continue;
        auto& taps = rows[r].taps;
        std::sort(taps.begin(), taps.end(), [](const Tap& a, const Tap& b) { return a.x < b.x; });
        if (rows[r].fromProducer && !taps.empty() && rows[r].start < taps.front().x) continue;
        if (rows[r].fromProducer) {
            warnOnce(getItemName(rows[r].item) + ": produced after a step that needs it (loop); fed from the left edge instead");
            int start = rows[r].start, lineTop = rows[r].lineTop;
            double rate = rows[r].rate;
            int d = newFluidRow(rows[r].item, true);
            rows[d].start = start;
            rows[d].lineTop = lineTop;
            rows[d].fromProducer = true;
            rows[d].rate = rate;
            rows[d].fluidJoins = rows[r].fluidJoins;
            rows[r].fluidJoins.clear();
            for (auto& b : blocks)
                for (auto& p : b.fluidPorts)
                    if (!p.input && p.row == r) p.row = d;
            rows[r].rate = 0.0;
            for (auto& b : blocks)
                for (auto& p : b.fluidPorts)
                    if (p.input && p.row == r) rows[r].rate += p.rate;
        }
        rows[r].fromProducer = false;
        rows[r].external = true;
        rows[r].start = kLeftEdge;
    }

    for (int r = 0; r < static_cast<int>(rows.size()); ++r) {
        Row& row = rows[r];
        std::sort(row.taps.begin(), row.taps.end(), [](const Tap& a, const Tap& b) { return a.x < b.x; });
        if (row.fluid) continue;
        if (row.mixed) {
            row.tier = pickTier(row.needSpeed);
            continue;
        }
        auto p = producerX.find(row.item);
        if (row.sink) {
            row.start = p->second;
            row.fromProducer = true;
            row.joins = producerJoins[row.item];
            row.sinkX = row.joins.empty() ? row.start + 2 : *std::max_element(row.joins.begin(), row.joins.end()) + 2;
            for (const auto& b : blocks)
                if (b.stage->itemId == row.item) row.needSpeed += 2.0 * b.outputRate;
        } else if (p != producerX.end() && !row.taps.empty() && p->second < row.taps.front().x) {
            row.start = p->second;
            row.fromProducer = true;
            row.joins = producerJoins[row.item];
            // A mirrored first sub-column turns East onto the South lane while
            // joining sub-columns side-load from the North onto the North lane,
            // filling both lanes of the bus row instead of just one. A loader fills the
            // other lane of its Out: then a plain first sub-column gets the South lane,
            // and beside a mirrored one the joins are shared out over both lanes.
            double southCap = 0.0;
            if (!row.joins.empty()) {
                for (const auto& b : blocks)
                    if (b.solidOutput && !b.chainNext && b.stage->itemId == row.item && b.outX() == row.start && b.mirror != b.outByLoader) {
                        southCap = b.outputRate;
                        break;
                    }
            }
            if (southCap > 0.0) {
                double southUsed = std::min(row.rate, southCap);
                double northUsed = std::max(0.0, row.rate - southUsed);
                row.needSpeed = 2.0 * std::max(southUsed, northUsed);
            } else if (const auto first = std::find_if(blocks.begin(), blocks.end(), [&](const Block& b) {
                           return b.solidOutput && !b.chainNext && b.outX() == row.start && b.mirror && b.outByLoader; });
                       first != blocks.end() && !row.joins.empty()) {
                double north = first->outputRate, south = 0.0;
                row.joinSouth.assign(row.joins.size(), 0);
                for (size_t k = 0; k < row.joins.size(); ++k)
                    for (const auto& b : blocks) {
                        if (!b.solidOutput || b.chainNext || b.outX() != row.joins[k]) continue;
                        const bool s = south < north;
                        (s ? south : north) += b.outputRate;
                        row.joinSouth[k] = s;
                        break;
                    }
                row.needSpeed = 2.0 * std::max(north, south);
            } else {
                row.needSpeed *= 2.0; // output inserters fill only the far lane
            }
        } else {
            if (p != producerX.end()) {
                warnOnce(getItemName(row.item) + ": produced after a step that needs it (loop); fed from the left edge instead");
            }
            row.start = kLeftEdge;
            row.external = true;
            if (io && io->imports.count(row.item)) {
                row.imported = true;
                row.needSpeed *= 2.0; // arrives on one lane
            }
        }
        row.tier = pickTier(row.needSpeed);
    }

    // ---- Multi-belt bus tracks --------------------------------------------------
    // When a solid item row needs more throughput than the fastest belt tier,
    // split its consumer taps (and producer sub-columns, when produced locally)
    // across multiple parallel bus rows so each row stays within belt capacity.
    std::vector<int> rowOrderKey(rows.size());
    for (size_t i = 0; i < rows.size(); ++i) rowOrderKey[i] = static_cast<int>(i);
    {
        const double maxSpeed = tiers.back().speed;
        const int origCount = static_cast<int>(rows.size());
        // Columns the stages run belts or pipes down (and an Out's neighbours,
        // where joins turn): an overflow between split rows must keep off them.
        std::set<int> stageColumns;
        for (const auto& b : blocks) {
            for (int d = -1; d <= 1; ++d) stageColumns.insert(b.outX() + d);
            for (int c : b.groupColumn) stageColumns.insert(c);
            for (int t : b.zoneT) if (t >= 0) { stageColumns.insert(t); stageColumns.insert(t - 1); }
            for (const auto& fp : b.fluidPorts) stageColumns.insert(fp.lineX);
        }
        for (const auto& row : rows)
            for (const auto& t : row.taps) { stageColumns.insert(t.x); stageColumns.insert(t.x - 1); } // column, splitter
        // Where a row can turn into the next one between columns lo and next (the
        // next row's next tap, whose splitter sits at next - 1): the first column
        // clear of the stages' columns, with a surface tile before it. With
        // ownLast, lo is the row's own last tap, which it continues past on the
        // surface; otherwise lo is a column it crosses. Rows in between cross the
        // column underground, so neither neighbour may be a stage column either.
        auto overflowColumn = [&](int lo, int next, bool ownLast) {
            for (int x = lo + 1; x + 2 <= next; ++x) {
                if (stageColumns.count(x) || stageColumns.count(x + 1)) continue;
                if (!(ownLast && x - 1 == lo) && (x - 1 == lo || stageColumns.count(x - 1))) continue;
                return x;
            }
            return INT_MIN;
        };
        auto reassignTapBlock = [&](const Tap& t, int newRow) {
            if (t.blockIdx < 0 || t.groupIdx < 0) return;
            blocks[t.blockIdx].groupRow[t.groupIdx] = newRow;
            if (blocks[t.blockIdx].mirror && t.blockIdx + 1 < static_cast<int>(blocks.size()) &&
                blocks[t.blockIdx + 1].pairedWithPrev) {
                blocks[t.blockIdx + 1].groupRow[t.groupIdx] = newRow;
            }
        };

        for (int r = 0; r < origCount; ++r) {
            if (rows[r].fluid || rows[r].mixed || rows[r].sink || rows[r].taps.empty()) continue;
            if (rows[r].needSpeed <= maxSpeed + 1e-9) continue;
            const std::string itemName = rows[r].item;
            if (io && (io->imports.count(itemName) || io->exports.count(itemName))) continue;

            std::vector<Tap> fixedTaps, directTaps;
            double fixedRate = 0.0;
            for (const auto& t : rows[r].taps) {
                if (t.targetRow >= 0) { fixedTaps.push_back(t); fixedRate += t.rate; }
                else directTaps.push_back(t);
            }
            if (directTaps.empty()) continue;

            if (rows[r].external && !rows[r].imported) {
                // External input: infinite supply at each row's start, pack taps <= maxSpeed.
                struct Bucket { std::vector<Tap> taps; double rate = 0.0; };
                std::vector<Bucket> buckets;
                buckets.push_back({fixedTaps, fixedRate});
                for (const auto& t : directTaps) {
                    if (!buckets.back().taps.empty() && buckets.back().rate + t.rate > maxSpeed + 1e-9) {
                        buckets.push_back({{}, 0.0});
                    }
                    buckets.back().taps.push_back(t);
                    buckets.back().rate += t.rate;
                }
                if (buckets.size() >= 2) {
                    std::sort(buckets[0].taps.begin(), buckets[0].taps.end(), [](const Tap& a, const Tap& b) { return a.x < b.x; });
                    rows[r].taps = buckets[0].taps;
                    rows[r].rate = buckets[0].rate;
                    rows[r].needSpeed = buckets[0].rate;
                    rows[r].tier = pickTier(rows[r].needSpeed);
                    for (size_t bi = 1; bi < buckets.size(); ++bi) {
                        Row nr;
                        nr.item = itemName;
                        nr.external = true;
                        nr.start = kLeftEdge;
                        nr.taps = buckets[bi].taps;
                        std::sort(nr.taps.begin(), nr.taps.end(), [](const Tap& a, const Tap& b) { return a.x < b.x; });
                        nr.rate = buckets[bi].rate;
                        nr.needSpeed = buckets[bi].rate;
                        nr.tier = pickTier(nr.needSpeed);
                        int newIdx = static_cast<int>(rows.size());
                        for (const auto& t : nr.taps) reassignTapBlock(t, newIdx);
                        rows.push_back(std::move(nr));
                        rowOrderKey.push_back(r);
                    }
                }
            } else if (rows[r].fromProducer && !rows[r].joins.empty()) {
                // Locally produced item: its producer sub-columns' Outs load the row.
                // The first one turns onto it (a mirrored one onto the South lane, else
                // the North lane); the others side-load from above (North lane) or,
                // dropping under the row first, from below (South lane), and are given
                // the lane with less on it. If that is still more than a belt, the
                // producers and taps (both left to right, every producer left of its
                // row's taps) are split into the fewest contiguous parallel rows. A
                // row's last tap is a splitter too: what its taps leave goes on into the
                // next row, which passes there since its taps all lie further right.
                // So the producers need only cover the demand cumulatively, left to
                // right. The taps' rates are upper bounds: when the line draws more than
                // its producers make, every tap gets the same share.
                // Taps feeding mixed rows split like the others, by x: the mixed row then
                // hangs off whichever row ends up holding its tap (mixedSource).
                for (const auto& t : fixedTaps) directTaps.push_back(t);
                std::stable_sort(directTaps.begin(), directTaps.end(), [](const Tap& a, const Tap& b) { return a.x < b.x; });
                fixedTaps.clear();
                fixedRate = 0.0;
                struct ProdCol { int x; double rate; bool startsSouth; bool south; }; // startsSouth: the lane its items get when it starts the row
                std::vector<ProdCol> prods;
                for (const auto& b : blocks)
                    if (b.solidOutput && !b.chainNext && b.stage->itemId == itemName)
                        prods.push_back({b.outX(), b.outputRate, b.mirror != b.outByLoader, b.southSide});
                std::sort(prods.begin(), prods.end(), [](const ProdCol& a, const ProdCol& b) { return a.x < b.x; });
                bool fixedLanes = false; // stages below the bus: their joins come from below already
                for (const auto& pc : prods) fixedLanes |= pc.south;
                // Lanes of a row fed by ps (ps[0] starts it) and `carry` from the
                // previous split row (side-loading onto the North lane when that row lies
                // above, the South lane when below): North and South load, and which
                // joins go on the South lane.
                struct Lanes { double n = 0.0, s = 0.0; std::vector<char> south; };
                auto lanes = [&](const std::vector<ProdCol>& ps, double carry, bool carrySouth) {
                    Lanes l;
                    (carrySouth ? l.s : l.n) = std::max(0.0, carry);
                    (ps[0].startsSouth ? l.s : l.n) += ps[0].rate;
                    l.south.assign(ps.size() - 1, 0);
                    std::vector<size_t> order;
                    for (size_t k = 1; k < ps.size(); ++k) order.push_back(k);
                    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return ps[a].rate > ps[b].rate; });
                    for (size_t k : order) {
                        bool s = fixedLanes ? ps[k].south : l.s < l.n;
                        (s ? l.s : l.n) += ps[k].rate;
                        l.south[k - 1] = s;
                    }
                    return l;
                };
                const int T = static_cast<int>(directTaps.size()), M = static_cast<int>(prods.size());
                double totalSupply = 0.0, totalDemand = fixedRate;
                for (const auto& pc : prods) totalSupply += pc.rate;
                for (const auto& t : directTaps) totalDemand += t.rate;
                const double share = totalDemand > 0.0 ? std::min(1.0, totalSupply / totalDemand) : 1.0;
                std::vector<double> supPre(M + 1, 0.0), demPre(T + 1, fixedRate);
                for (int j = 0; j < M; ++j) supPre[j + 1] = supPre[j] + prods[j].rate;
                for (int i = 0; i < T; ++i) demPre[i + 1] = demPre[i] + directTaps[i].rate;
                auto carryAfter = [&](int i, int j) { return supPre[j] - share * demPre[i]; };
                int fixedMinX = INT_MAX, fixedMaxX = INT_MIN;
                for (const auto& t : fixedTaps) { fixedMinX = std::min(fixedMinX, t.x); fixedMaxX = std::max(fixedMaxX, t.x); }
                // How a row with producers ps (prods j..) and taps i..i2-1 takes the
                // previous row's carry: after its first m taps (the previous row runs on
                // beside it to there), on the lane that keeps both lanes within a belt.
                // At its start a row carries its producers' output; a splitter tap draws
                // about half its rate from each lane.
                struct Fit { bool ok = false; int m = 0; bool carrySouth = false, balanceWithCarry = false; double peak = 0.0; int xe = INT_MIN; };
                auto fit = [&](int i, int j, int i2, const std::vector<ProdCol>& ps, int prevLast) {
                    Fit f;
                    const double lane = maxSpeed / 2.0 + 1e-9;
                    if (i == 0) {
                        Lanes l = lanes(ps, 0.0, false);
                        f.peak = std::max(l.n, l.s);
                        f.ok = f.peak <= lane;
                        return f;
                    }
                    const double carry = std::max(0.0, carryAfter(i, j));
                    const double supply = supPre[j + static_cast<int>(ps.size())] - supPre[j];
                    for (int m = 0; i + m < i2; ++m) {
                        const double drawn = share * (demPre[i + m] - demPre[i]);
                        if (supply + 1e-6 < drawn) break; // these taps would wait for the carry
                        const int lo = m == 0 ? prevLast : std::max(prevLast, directTaps[i + m - 1].x);
                        const int xe = overflowColumn(lo, directTaps[i + m].x, lo == prevLast);
                        if (xe == INT_MIN || ps[0].x >= xe) continue;
                        for (bool cs : {false, true}) {
                            double peak;
                            if (m == 0) { // joins balanced around the carry
                                Lanes l = lanes(ps, carry, cs);
                                peak = std::max(l.n, l.s);
                            } else {
                                Lanes l = lanes(ps, 0.0, false);
                                double n = l.n, s = l.s;
                                double dn = std::min(n, drawn / 2.0), ds = std::min(s, drawn / 2.0);
                                double rest = drawn - dn - ds;
                                n -= dn; s -= ds;
                                double more = std::min(n, rest); n -= more; s = std::max(0.0, s - (rest - more));
                                peak = std::max({l.n, l.s, n + (cs ? 0.0 : carry), s + (cs ? carry : 0.0)});
                            }
                            if (peak <= lane && (!f.ok || peak < f.peak - 1e-9)) {
                                f.ok = true; f.m = m; f.carrySouth = cs; f.balanceWithCarry = m == 0; f.peak = peak; f.xe = xe;
                            }
                        }
                        if (f.ok) break; // join as early as possible
                    }
                    return f;
                };
                const int INF = INT_MAX / 2;
                std::vector<std::vector<int>> best(T + 1, std::vector<int>(M + 1, INF));
                std::vector<std::vector<std::pair<int, int>>> from(T + 1, std::vector<std::pair<int, int>>(M + 1, {-1, -1}));
                std::vector<std::vector<Fit>> how(T + 1, std::vector<Fit>(M + 1));
                best[0][0] = 0;
                for (int i = 0; i < T; ++i)
                    for (int j = 0; j < M; ++j) {
                        if (best[i][j] >= INF) continue;
                        // (the first row also has the fixed taps; best == 1 means (i, j) ends it)
                        const int prevLast = i == 0 ? INT_MIN : best[i][j] == 1 ? std::max(directTaps[i - 1].x, fixedMaxX) : directTaps[i - 1].x;
                        int minX = i == 0 ? fixedMinX : INT_MAX;
                        for (int i2 = i + 1; i2 <= T; ++i2) {
                            minX = std::min(minX, directTaps[i2 - 1].x);
                            std::vector<ProdCol> ps;
                            for (int j2 = j + 1; j2 <= M; ++j2) {
                                if (prods[j2 - 1].x >= minX) break;
                                ps.push_back(prods[j2 - 1]);
                                if (carryAfter(i2, j2) < -1e-6) continue;
                                if (best[i][j] + 1 >= best[i2][j2]) continue;
                                Fit f = fit(i, j, i2, ps, prevLast);
                                if (!f.ok) continue;
                                best[i2][j2] = best[i][j] + 1; from[i2][j2] = {i, j}; how[i2][j2] = f;
                            }
                        }
                    }
                struct Bucket { std::vector<Tap> taps; std::vector<ProdCol> prods; double demand = 0.0, carryIn = 0.0; Fit fit; };
                std::vector<Bucket> buckets;
                if (best[T][M] < INF) {
                    for (int i = T, j = M; i > 0;) {
                        auto [pi, pj] = from[i][j];
                        Bucket bk;
                        if (pi == 0) { bk.taps = fixedTaps; bk.demand = fixedRate; }
                        for (int k = pi; k < i; ++k) { bk.taps.push_back(directTaps[k]); bk.demand += directTaps[k].rate; }
                        for (int k = pj; k < j; ++k) bk.prods.push_back(prods[k]);
                        bk.carryIn = pi == 0 ? 0.0 : std::max(0.0, carryAfter(pi, pj));
                        bk.fit = how[i][j];
                        buckets.insert(buckets.begin(), std::move(bk));
                        i = pi; j = pj;
                    }
                }
                auto fill = [&](Row& row, const Bucket& bk) {
                    row.start = bk.prods[0].x;
                    row.joins.clear();
                    for (size_t k = 1; k < bk.prods.size(); ++k) row.joins.push_back(bk.prods[k].x);
                    row.joinSouth = fixedLanes ? std::vector<char>()
                        : lanes(bk.prods, bk.fit.balanceWithCarry ? bk.carryIn : 0.0, bk.fit.carrySouth).south;
                    row.taps = bk.taps;
                    std::sort(row.taps.begin(), row.taps.end(), [](const Tap& a, const Tap& b) { return a.x < b.x; });
                    row.rate = bk.demand;
                    row.needSpeed = 2.0 * bk.fit.peak;
                    row.tier = pickTier(row.needSpeed);
                };
                if (!buckets.empty()) {
                    fill(rows[r], buckets[0]);
                    int prev = r;
                    for (size_t bi = 1; bi < buckets.size(); ++bi) {
                        Row nr;
                        nr.item = itemName;
                        nr.fromProducer = true;
                        fill(nr, buckets[bi]);
                        int newIdx = static_cast<int>(rows.size());
                        for (const auto& t : nr.taps) reassignTapBlock(t, newIdx);
                        rows[prev].overflowTo = newIdx;
                        rows[prev].overflowUp = buckets[bi].fit.carrySouth;
                        rows[prev].overflowX = buckets[bi].fit.xe;
                        stageColumns.insert(buckets[bi].fit.xe); // taken: other items' overflows keep off
                        rows.push_back(std::move(nr));
                        rowOrderKey.push_back(r);
                        prev = newIdx;
                    }
                }
            }
        }
    }
    for (const auto& row : rows) {
        if (row.fluid) continue;
        if (row.mixed) { // a lane per item, shared by every part of the stage
            if (row.tier.speed + 1e-9 < row.needSpeed)
                warnOnce(getItemName(row.itemX) + " + " + getItemName(row.itemY) + ": need " + fmt(row.needSpeed / 2.0) +
                         "/s per lane, more than the fastest belt carries on one lane");
            continue;
        }
        if (row.tier.speed + 1e-9 < row.needSpeed) {
            warnOnce(getItemName(row.item) + ": needs " + fmt(row.needSpeed / (row.fromProducer ? 2.0 : 1.0)) +
                     "/s, more than the fastest belt carries" + (row.fromProducer ? " on one lane" : ""));
        }
    }

    if (io) {
        for (int r = 0; r < static_cast<int>(rows.size()); ++r) {
            Row& row = rows[r];
            if (row.mixed || row.start == INT_MIN) continue;
            if (row.fluid && row.external && io->imports.count(row.item)) row.imported = true;
            if (!io->exports.count(row.item)) continue;
            int main = -1;
            if (row.fluid) {
                auto f = fluidRow.find(row.item);
                if (f != fluidRow.end() && rows[f->second].start != INT_MIN) main = f->second;
                else
                    for (int k = 0; k < static_cast<int>(rows.size()) && main < 0; ++k)
                        if (rows[k].fluid && rows[k].item == row.item && rows[k].start != INT_MIN) main = k;
            } else {
                main = itemRow.count(row.item) ? itemRow[row.item] : -1;
            }
            if (main != r) continue;
            row.exportRight = true;
            if (row.fluid) continue;
            double out = 0.0;
            for (const auto& b : blocks)
                if (b.solidOutput && b.stage->itemId == row.item) out += b.outputRate;
            for (const auto& b : blocks) { // the lane each sub-column loads (as in the row's joins)
                if (!b.solidOutput || b.chainNext || b.stage->itemId != row.item) continue;
                bool south = b.southSide;
                if (b.outX() == row.start) south = b.mirror != b.outByLoader;
                else
                    for (size_t k = 0; k < row.joins.size() && k < row.joinSouth.size(); ++k)
                        if (row.joins[k] == b.outX()) south = row.joinSouth[k];
                (south ? row.exportSouth : row.exportNorth) += b.outputRate;
            }
            auto er = io->exportRate.find(row.item); // a split stage's part carries the whole stage
            if (er != io->exportRate.end()) out = std::max(out, er->second);
            row.needSpeed = row.external ? std::max(row.needSpeed, tiers.back().speed) : std::max(row.needSpeed, 2.0 * out);
            row.tier = pickTier(row.needSpeed);
        }
    }

    // ---- Raw inputs enter from below, just left of their first use -----------
    // Their rows then start near the first consumer instead of at the left edge,
    // so they can share tracks (fluids: compact and dense; belts: dense). The
    // entry column avoids every column the bus already uses vertically (and its
    // neighbours, for underground ends). Likewise a by-product fluid nobody here
    // uses leaves straight down through the bus instead of running to the right
    // edge, crossing the rows below it underground.
    if (!hasSouthBlocks && settings.layoutMode >= 1 && (!io || io->bottom)) {
        std::set<int> busyX;
        auto busy = [&](int x) { for (int d = -2; d <= 2; ++d) busyX.insert(x + d); };
        for (const auto& row : rows) {
            if (row.start != INT_MIN && !row.external) busy(row.start);
            for (const auto& t : row.taps) { busy(t.x - 1); busy(t.x); }
            for (int jx : row.joins) busy(jx);
            for (const auto& j : row.fluidJoins) busy(j.first);
            if (row.overflowTo >= 0) busy(row.overflowX);
        }
        for (const auto& b : blocks) {
            busy(b.outX());
            for (int c : b.groupColumn) busy(c);
            for (int t : b.zoneT) if (t >= 0) busy(t);
            for (const auto& p : b.fluidPorts) busy(p.lineX);
        }
        for (auto& row : rows) {
            if (!row.fluid) continue;
            if (row.drain && row.fromProducer && row.fluidJoins.empty() && !row.exportRight) row.drainDown = true;
            if (!row.external || row.taps.empty() || row.imported) continue;
            int x = row.taps.front().x - 2;
            while (busyX.count(x)) --x;
            if (x <= row.start + 1) continue;
            row.start = x;
            row.fromBelow = true;
            busy(x);
        }
        // External fluid rows left at the left edge need room to dive under a
        // crossing; belt entries that would land there keep the edge entry.
        int minX = kLeftEdge + 2; // left-edge belt rows dive under entries too
        for (const auto& row : rows)
            if (row.fluid && row.external && !row.fromBelow && row.start != INT_MIN) minX = std::max(minX, row.start + 2);
        for (auto& row : rows) {
            if (hasSouthBlocks || settings.layoutMode < 2 || row.fluid || !row.external || row.taps.empty() || row.imported) continue;
            int x = row.taps.front().x - 2;
            while (busyX.count(x)) --x;
            if (x <= minX || x <= row.start) continue;
            row.start = x;
            row.fromBelow = true;
            busy(x);
        }
    }

    // The row a mixed row's item comes from: the one with the tap into it (an item
    // split over several rows has it on one of them).
    auto mixedSource = [&](int mixed, const std::string& item) {
        for (int k = 0; k < static_cast<int>(rows.size()); ++k)
            if (!rows[k].mixed && !rows[k].fluid && rows[k].item == item)
                for (const auto& t : rows[k].taps)
                    if (t.targetRow == mixed) return k;
        return itemRow[item];
    };

    // ---- Track assignment ---------------------------------------------------------
    // Left-edge channel routing: rows in index order take the lowest track where
    // their span (plus a margin) is free, below every row they must stay under:
    // a mixed row under its X row and above its Y row, a stage's B row under its
    // A row (B's splitter sits on A's column), and all pipe rows under all belts.
    {
        const int n = static_cast<int>(rows.size());
        std::vector<int> lo(n, INT_MAX), hi(n, INT_MIN);
        std::vector<std::vector<int>> pts(n); // columns where the row has a surface tile it cannot hop: start, taps, joins, ends
        auto span = [&](int r, int x) { lo[r] = std::min(lo[r], x); hi[r] = std::max(hi[r], x); pts[r].push_back(x); };
        for (int r = 0; r < n; ++r) {
            const Row& row = rows[r];
            if (row.start == INT_MIN) continue;
            span(r, row.external && !row.fromBelow ? row.start - 1 : row.start);
            for (const auto& t : row.taps) { span(r, t.x - 1); span(r, t.x); }
            for (int jx : row.joins) { span(r, jx - 1); span(r, jx + 1); }
            for (const auto& j : row.fluidJoins) span(r, j.first);
            if (row.sink) span(r, row.sinkX);
            if ((row.drain && !row.drainDown) || row.exportRight) span(r, rightEdge + 1);
            if (row.overflowTo >= 0 && !row.taps.empty()) span(r, row.overflowX);
        }
        // A South-lane join drops under its row and turns up into it from below,
        // on the two tiles under the row. A row whose track lies there hops those
        // columns underground, so it needs an ordinary tile on either side: none of
        // its own fixed tiles (start, taps and their splitters, joins, end) may lie
        // within a tile of them.
        std::vector<std::vector<std::pair<int, int>>> southFoot(n);
        for (int r = 0; r < n; ++r)
            for (size_t k = 0; k < rows[r].joins.size(); ++k)
                if (rows[r].start != INT_MIN && k < rows[r].joinSouth.size() && rows[r].joinSouth[k])
                    southFoot[r].push_back({rows[r].joins[k] - 1, rows[r].joins[k] + 1});
        std::vector<std::vector<int>> above(n); // rows that must be on a smaller track
        std::vector<std::vector<int>> under(n); // rows that must be on a smaller track, any distance
        struct StackRows { int lower, upper; std::string item; }; // stacked pairs' output rows
        std::vector<StackRows> stackRows;
        for (int r = 0; r < n; ++r) {
            if (rows[r].overflowTo >= 0) { // its rest side-loads from above onto the North lane, or from below onto the South lane
                if (rows[r].overflowUp) under[r].push_back(rows[r].overflowTo);
                else under[rows[r].overflowTo].push_back(r);
            }
            if (!rows[r].mixed) continue;
            above[r].push_back(mixedSource(r, rows[r].itemX));
            above[mixedSource(r, rows[r].itemY)].push_back(r);
        }
        for (size_t bi = 0; bi < blocks.size(); ++bi) {
            const auto& b = blocks[bi];
            std::vector<int> fed(b.groupRow.begin(), b.groupRow.end());
            std::sort(fed.begin(), fed.end(), [&](int a, int c) {
                return rowOrderKey[a] != rowOrderKey[c] ? rowOrderKey[a] < rowOrderKey[c] : a < c;
            });
            for (size_t i = 1; i < fed.size(); ++i) above[fed[i]].push_back(fed[i - 1]);
            if (b.stackedOnPrev && !b.groupRow.empty() && !blocks[bi - 1].groupRow.empty()) {
                above[blocks[bi - 1].groupRow[0]].push_back(b.groupRow[0]);
                // The lower stage's Out (left) turns east under the stacked stage's
                // Out (right), which must already have turned onto its row.
                auto po = itemRow.find(blocks[bi - 1].stage->itemId), so = itemRow.find(b.stage->itemId);
                if (po != itemRow.end() && so != itemRow.end()) {
                    above[po->second].push_back(so->second);
                    stackRows.push_back({po->second, so->second, b.stage->itemId});
                }
            }
        }
        // Imported rows keep the strip above's export order where they can:
        // a row stays under every earlier-ranked one laid out before it (~a:
        // one track lower is enough).
        if (!importRank.empty())
            for (int b = 0; b < n; ++b) {
                if (!rows[b].imported || rows[b].start == INT_MIN || !importRank.count(rows[b].item)) continue;
                for (int a = 0; a < n; ++a) {
                    if (a == b || !rows[a].imported || rows[a].start == INT_MIN || !importRank.count(rows[a].item)) continue;
                    bool before = rows[a].fluid != rows[b].fluid ? !rows[a].fluid : a < b;
                    if (before && importRank[rows[a].item] < importRank[rows[b].item]) above[b].push_back(~a);
                }
            }
        track.assign(n, 0);
        const bool share = settings.layoutMode >= 1;
        std::vector<std::vector<std::pair<int, int>>> used; // per track: occupied spans
        std::vector<std::vector<char>> usedFluid;            // per track: span is a pipe row
        std::vector<std::vector<std::pair<int, int>>> footAt; // per track: South-join turns of rows above
        std::vector<std::vector<int>> ptsAt;                  // per track: fixed tiles of its rows
        auto hops = [](const std::vector<int>& xs, const std::vector<std::pair<int, int>>& feet) {
            for (const auto& [a, c] : feet)
                for (int x : xs)
                    if (x >= a - 1 && x <= c + 1) return false;
            return true;
        };
        int beltTracks = 0;
        std::vector<int> rowOrder(n);
        for (int i = 0; i < n; ++i) rowOrder[i] = i;
        std::sort(rowOrder.begin(), rowOrder.end(), [&](int a, int b) {
            return rowOrderKey[a] != rowOrderKey[b] ? rowOrderKey[a] < rowOrderKey[b] : a < b;
        });
        // A row's track counts only the rows above it that already have one, so
        // place rows after those (stable; on a cycle the earliest goes first).
        {
            std::vector<int> ordered;
            std::vector<char> placed(n, 0);
            ordered.reserve(n);
            while (static_cast<int>(ordered.size()) < n) {
                int pick = -1, first = -1;
                for (int r : rowOrder) {
                    if (placed[r]) continue;
                    if (first < 0) first = r;
                    bool ready = true;
                    for (int a : above[r])
                        if (a >= 0 && a != r && !placed[a]) { ready = false; break; }
                    for (int a : under[r])
                        if (!placed[a]) { ready = false; break; }
                    if (ready) { pick = r; break; }
                }
                if (pick < 0) pick = first;
                placed[pick] = 1;
                ordered.push_back(pick);
            }
            rowOrder = std::move(ordered);
        }
        for (int pass = 0; pass < 2; ++pass) { // belts first, then pipes below them
            for (int r : rowOrder) {
                if (rows[r].fluid != (pass == 1)) continue;
                // Spacious keeps pipes below all belts; compact and dense let a
                // pipe row take any free span (crossings go underground either way).
                int minTrack = pass == 1 && settings.layoutMode < 1 ? beltTracks : 0;
                for (int a : above[r]) minTrack = std::max(minTrack, a < 0 ? track[~a] + 1 : track[a] + (pitch == 1 ? 2 : 1));
                for (int a : under[r]) minTrack = std::max(minTrack, track[a] + 1);
                int t = minTrack;
                if (lo[r] <= hi[r]) {
                    for (;; ++t) {
                        if (t >= static_cast<int>(used.size())) { used.resize(t + 1); usedFluid.resize(t + 1); }
                        if (t + 2 >= static_cast<int>(footAt.size())) { footAt.resize(t + 3); ptsAt.resize(t + 3); }
                        bool free = share || used[t].empty();
                        for (const auto& [a, c] : used[t])
                            if (!(hi[r] + 2 < a || c + 2 < lo[r])) { free = false; break; }
                        free = free && hops(pts[r], footAt[t]);
                        for (int k = 1; free && pitch * k <= 2; ++k) free = hops(ptsAt[t + k], southFoot[r]);
                        // Pitch 1: pipes on neighbouring tracks would join.
                        if (free && pitch == 1 && rows[r].fluid)
                            for (int nt : {t - 1, t + 1})
                                if (nt >= 0 && nt < static_cast<int>(used.size()))
                                    for (size_t k = 0; k < used[nt].size(); ++k)
                                        if (usedFluid[nt][k] && !(hi[r] + 1 < used[nt][k].first || used[nt][k].second + 1 < lo[r])) free = false;
                        if (free) break;
                    }
                    used[t].push_back({lo[r], hi[r]});
                    for (int k = 1; pitch * k <= 2; ++k)
                        for (const auto& f : southFoot[r]) footAt[t + k].push_back(f);
                    ptsAt[t].insert(ptsAt[t].end(), pts[r].begin(), pts[r].end());
                    usedFluid.resize(used.size());
                    usedFluid[t].push_back(rows[r].fluid);
                } else if (!share) {
                    t = std::max(t, static_cast<int>(used.size()));
                    used.resize(t + 1);
                    used[t].push_back({0, 0});
                    usedFluid.resize(t + 1);
                    usedFluid[t].push_back(rows[r].fluid);
                }
                track[r] = t;
                if (pass == 0) beltTracks = std::max(beltTracks, t + 1);
            }
        }
        for (const auto& [x, r] : mergeRows) info.merges.push_back({{x, rowY(r)}, rows[r].itemX, rows[r].itemY});
        // A stacked pair whose rows could not be ordered (the other rows' order
        // forbids it) would cross Out columns: layoutBest lays out again
        // without stacking that stage.
        for (const auto& sr : stackRows)
            if (rows[sr.lower].start != INT_MIN && rows[sr.upper].start != INT_MIN && track[sr.upper] >= track[sr.lower])
                info.warnings.push_back("internal: unstack " + sr.item);
    }
    auto joinSouth = [](const Row& row, size_t k) { return k < row.joinSouth.size() && row.joinSouth[k]; };
    int busBottom = busTop; // first tile below the last track
    for (size_t r = 0; r < rows.size(); ++r) {
        if (rows[r].start == INT_MIN) continue;
        busBottom = std::max(busBottom, rowY(static_cast<int>(r)) + 1);
        for (size_t k = 0; k < rows[r].joins.size(); ++k) // South-lane joins turn on the two tiles below
            if (joinSouth(rows[r], k)) busBottom = std::max(busBottom, rowY(static_cast<int>(r)) + 3);
    }
    if (hasSouthBlocks) {
        for (auto& b : blocks)
            if (b.southSide) b.top = busBottom + 2;
        for (auto& row : rows) {
            if (row.fluid) continue;
            for (auto& t : row.taps)
                if (t.targetRow < 0 && !t.up && t.blockIdx >= 0) {
                    int bot = blocks[t.blockIdx].top + blocks[t.blockIdx].spanH() - 1;
                    if (blocks[t.blockIdx].mirror && t.blockIdx + 1 < static_cast<int>(blocks.size()) && blocks[t.blockIdx + 1].pairedWithPrev)
                        bot = std::max(bot, blocks[t.blockIdx + 1].top + blocks[t.blockIdx + 1].spanH() - 1);
                    t.columnTop = bot;
                }
        }
    }
    if (std::getenv("FBPG_BUS_DEBUG")) {
        int ft = 0, bt = 0, maxT = 0, padCols = 0, fports = 0;
        std::set<int> fT, bT;
        for (size_t r = 0; r < rows.size(); ++r) {
            if (rows[r].start == INT_MIN) continue;
            (rows[r].fluid ? fT : bT).insert(track[r]);
            maxT = std::max(maxT, track[r] + 1);
        }
        for (int t : fT) ft += !bT.count(t);
        bt = static_cast<int>(bT.size());
        for (const auto& b : blocks) { padCols += b.leftPad() + b.rightPad(); fports += static_cast<int>(b.fluidPorts.size()); }
        long ext = 0, drn = 0, prod = 0, extL = 0, drnL = 0, prodL = 0;
        for (const auto& row : rows) {
            if (!row.fluid || row.start == INT_MIN) continue;
            int end = row.drain ? rightEdge : (row.taps.empty() ? row.start : row.taps.back().x);
            long len = end - row.start;
            if (row.drain) { ++drn; drnL += len; }
            else if (row.external) { ++ext; extL += len; }
            else { ++prod; prodL += len; }
        }
        std::cerr << "FLUIDROWS ext " << ext << " extLen " << extL << " drain " << drn << " drainLen " << drnL
                  << " prod " << prod << " prodLen " << prodL << " width " << cursor << std::endl;
        long dead = 0;
        for (size_t i = 0; i < blocks.size(); ++i) {
            int x1 = i + 1 < blocks.size() ? blocks[i + 1].zoneStart : cursor;
            dead += static_cast<long>(maxHeight - blocks[i].spanH()) * (x1 - blocks[i].zoneStart);
        }
        std::cerr << "DEAD " << dead << " stage " << static_cast<long>(maxHeight) * cursor << std::endl;
        if (std::getenv("FBPG_STACK_DUMP")) {
            std::cerr << "GEOM maxHeight " << maxHeight << " busTop " << busTop << " busBottom " << busBottom
                      << " width " << cursor << " tracks " << maxT << std::endl;
            for (size_t i = 0; i < blocks.size(); ++i) {
                int x1 = i + 1 < blocks.size() ? blocks[i + 1].zoneStart : cursor;
                std::cerr << "BLK " << blocks[i].zoneStart << ' ' << x1 << ' ' << blocks[i].spanH() << ' ' << blocks[i].chainNext << std::endl;
            }
            for (const auto& row : rows) {
                if (row.start == INT_MIN) continue;
                std::cerr << "ROW " << row.item << " mixed " << row.mixed << " exp " << row.exportRight << " " << row.fluid << ' ' << (row.external || row.fromBelow) << ' ' << row.drain << ' '
                          << row.start;
                for (const auto& t : row.taps) std::cerr << ' ' << t.x;
                if (row.drain) std::cerr << ' ' << rightEdge;
                std::cerr << std::endl;
            }
        }
        std::cerr << "BUS tracks " << maxT << " fluidOnly " << ft << " belt " << bt << " maxHeight " << maxHeight
                  << " padCols " << padCols << " ports " << fports << " width " << cursor << std::endl;
    }

    // ---- Vertical belts (for crossings) -----------------------------------------
    struct Span { int x, y0, y1; };
    std::vector<Span> verticals;
    for (int r = 0; r < static_cast<int>(rows.size()); ++r) {
        const Row& row = rows[r];
        if (row.fluid) {
            if (row.fromProducer) verticals.push_back({row.start, row.lineTop, row.drainDown ? busBottom : spareY(r)});
            if (row.fromBelow) verticals.push_back({row.start, rowY(r) + 1, busBottom});
            for (const auto& j : row.fluidJoins) verticals.push_back({j.first, j.second, spareY(r)});
            for (const auto& t : row.taps) verticals.push_back({t.x, t.columnTop, spareY(r)});
            continue;
        }
        if (row.fromProducer) {
            const Block* prod = nullptr;
            for (const auto& b : blocks) if (b.outX() == row.start) { prod = &b; break; }
            if (prod && prod->southSide) verticals.push_back({row.start, rowY(r) + 1, prod->top + prod->spanH() - 1});
            else verticals.push_back({row.start, 0, spareY(r)});
        }
        if (row.fromBelow) verticals.push_back({row.start, rowY(r) + 1, busBottom});
        for (size_t k = 0; k < row.joins.size(); ++k) {
            const int jx = row.joins[k];
            bool west = false, isSouth = false;
            int jbot = busBottom + 2;
            for (const auto& b : blocks)
                if (b.outX() == jx) { west = b.mirror; isSouth = b.southSide; jbot = b.top + b.spanH() - 1; }
            int side = west ? jx - 1 : jx + 1;
            if (isSouth) {
                verticals.push_back({jx, rowY(r) + 1, jbot});
                verticals.push_back({side, rowY(r) + 1, rowY(r) + 1});
            } else if (joinSouth(row, k)) { // under the row, then up into it from below
                verticals.push_back({jx, 0, spareY(r)});
                verticals.push_back({jx, rowY(r) + 1, rowY(r) + 2});
                verticals.push_back({side, rowY(r) + 1, rowY(r) + 2});
            } else {
                verticals.push_back({jx, 0, spareY(r)});
                verticals.push_back({side, spareY(r), spareY(r)}); // turns onto the row there
            }
        }
        if (row.overflowTo >= 0 && !row.taps.empty()) { // down or up into the next row
            const int xe = row.overflowX, yt = rowY(row.overflowTo);
            if (yt > rowY(r) + 1) verticals.push_back({xe, rowY(r) + 1, yt - 1});
            else if (yt < rowY(r) - 1) verticals.push_back({xe, yt + 1, rowY(r) - 1});
        }
        for (size_t i = 0; i + (row.exportRight || row.overflowTo >= 0 ? 0 : 1) < row.taps.size(); ++i) { // splitters' second tile
            const Tap& t = row.taps[i];
            int y = t.up ? spareY(r) : rowY(r) + 1;
            verticals.push_back({t.x - 1, y, y});
        }
        for (const auto& t : row.taps) {
            if (t.targetRow < 0) {
                if (t.up) verticals.push_back({t.x, t.columnTop, spareY(r)});
                else verticals.push_back({t.x, rowY(r) + 1, t.columnTop});
            } else if (t.up) verticals.push_back({t.x, rowY(t.targetRow) + 1, spareY(r)});
            else verticals.push_back({t.x, rowY(r) + 1, spareY(t.targetRow)});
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
    // Underground runs: a single free tile between two crossings joins the run
    // (no room for two underground ends there), unless the row needs that tile.
    auto blockedRun = [&](int x, int r, const std::set<int>& keep) {
        if (blocked(x, r)) return true;
        return !keep.count(x) && blocked(x - 1, r) && blocked(x + 1, r);
    };
    std::map<std::string, int> undergroundMax;
    if (m_fluidPorts.contains("underground_max"))
        for (auto el = m_fluidPorts["underground_max"].begin(); el != m_fluidPorts["underground_max"].end(); ++el)
            undergroundMax[el.key()] = el.value().get<int>();
    const PipeNames pipes = pipesFor(settings.surface);
    const std::string pipeName = pipes.pipe;
    const std::string pipeToGround = pipes.toGround;
    const int pipeToGroundMax = pipes.toGroundMax;

    // ---- Entities -------------------------------------------------------------
    std::vector<BlueprintEntity> entities;
    struct Rect { int x, y, w, h; };
    std::vector<Rect> rects; // tile footprint per entity
    Grid grid;
    auto add = [&](const std::string& name, double cx, double cy, int dir, int tx, int ty, int tw, int th) -> BlueprintEntity& {
        rects.push_back({tx, ty, tw, th});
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

    // Input labels: a display panel naming the item and rate, left of where it enters.
    auto addLabel = [&](const std::string& itemId, double rate, int tx, int ty, const std::string& suffix) {
        BlueprintEntity& e = add1("display-panel", tx, ty, Direction::North);
        e.text = getItemName(itemId) + " " + fmt(rate) + "/s" + suffix;
        e.iconType = isFluid(itemId) ? "fluid" : "item";
        e.iconName = stripPrefix(itemId);
        auto ic = m_icons.find(e.iconName);
        if (ic == m_icons.end()) ic = m_icons.find(itemId);
        if (ic != m_icons.end()) e.beltIcons.push_back(ic->second);
    };

    // A vertical fluid pipe from y0 to y1, with pumps if it is tall (Factorio 2.0:
    // each pipe network must fit in 320 tiles). Pumps point the way the fluid
    // flows and keep off the ends and the rows in `joins`, where something
    // connects from the side. Crossing rows pass underneath, so they don't mind.
    auto fluidColumn = [&](int x, int y0, int y1, bool up, double rate, const std::set<int>& joins) {
        std::set<int> pumpAt;
        auto ok = [&](int y) { return y > y0 && y + 1 < y1 && !joins.count(y) && !joins.count(y + 1); };
        int last = y0;
        while (y1 - last > 240) {
            int pick = INT_MIN;
            for (int y = last + 240; y > last + 40 && pick == INT_MIN; --y)
                if (ok(y)) pick = y;
            if (pick == INT_MIN) break;
            pumpAt.insert(pick);
            last = pick + 1;
        }
        const std::string pumpName = selectPumpForRate(rate);
        for (int y = y0; y <= y1; ++y) {
            if (pumpAt.count(y)) {
                add(pumpName, x + 0.5, y + 1.0, up ? Direction::North : Direction::South, x, y, 1, 2);
                ++y;
            } else {
                add1(pipeName, x, y, Direction::North);
            }
        }
    };

    const std::string chestName = exists("steel-chest") ? "steel-chest" : "iron-chest";
    // Machines and inserters. Each side of a machine has h inserter slots; the
    // busiest belt on a side gets extra inserters if one is too slow.
    for (size_t bi = 0; bi < blocks.size(); ++bi) {
        const Block& b = blocks[bi];
        const Block* next = b.chainNext ? &blocks[bi + 1] : nullptr;
        const Block* prev = b.chainPrev ? &blocks[bi - 1] : nullptr;
        if (b.part == 0) {
            StageLayoutInfo sli;
            sli.machine = b.machine;
            sli.machinesNeeded = b.totalCount;
            info.stages.push_back(sli);
        }

        double perMachineCrafts = b.count > 0 ? b.craftsPerSecond / b.count : 0.0;
        struct Feed {
            int pickX; std::string name; double rate; double perInserter; int dir; std::string label;
            std::string only, except; // the one item it moves, or leaves alone
        };
        std::vector<Feed> left, right;
        for (size_t gi = 0; gi < b.groups.size(); ++gi) {
            double need = 0.0;
            for (const auto& item : b.groups[gi]) need += b.grossRate(item) / b.count;
            std::string label = getItemName(b.groups[gi][0]) + (b.groups[gi].size() == 2 ? " + " + getItemName(b.groups[gi][1]) : "");
            int col = b.groupColumn[gi];
            // "left"/"right" mean the input side (A, B) and the output side (C, Out);
            // a mirrored part has them the other way round, so directions flip.
            const int towardInputs = b.mirror ? Direction::East : Direction::West;
            const int towardOutputs = b.mirror ? Direction::West : Direction::East;
            if (b.loops() && gi == 0) left.push_back({b.X(1), inserterName, need, normalRate, towardInputs, label});
            else if (col == b.X(0)) left.push_back({col, longInserterName, need, longRate, towardInputs, label});
            else if (col == b.X(1)) left.push_back({col, inserterName, need, normalRate, towardInputs, label});
            else right.push_back({col, inserterName, need, normalRate, towardOutputs, label});
        }
        double selfInPerCraft = 0.0;
        {
            const auto& rec = m_recipes.at(b.stage->recipeId);
            if (rec.contains("in") && rec["in"].is_object() && rec["in"].contains(b.stage->itemId) &&
                rec["in"][b.stage->itemId].is_number())
                selfInPerCraft = rec["in"][b.stage->itemId].get<double>();
        }
        std::vector<int> freeL, freeR; // inserter rows not taken by pipes
        for (int y = 0; y < b.bodyH(); ++y) {
            bool l = true, rr = true;
            for (const auto& p : b.fluidPorts)
                if (p.side != 0 && p.localRow == y) (p.side < 0 ? l : rr) = false;
            if (l) freeL.push_back(y);
            if (rr) freeR.push_back(y);
        }
        if (b.solidOutput && !b.chainNext) {
            const int pickFromOutput = b.mirror ? Direction::West : Direction::East;
            right.push_back({b.dropX(), b.outNear ? inserterName : longInserterName,
                             perMachineCrafts * netYield(m_recipes.at(b.stage->recipeId), b.stage->itemId) +
                                 (b.mixedOut ? b.byRate() / b.count : 0.0),
                             b.outNear ? normalRate : longRate, b.mirror ? Direction::East : Direction::West,
                             getItemName(b.stage->itemId) + " (output)"});
            if (b.hasByBelt() && !b.mixedOut) right.back().only = stripPrefix(b.stage->itemId);
            if (selfInPerCraft > 0.0 && right.size() + 1 <= freeR.size()) {
                right.push_back({b.dropX(), b.outNear ? inserterName : longInserterName,
                                 perMachineCrafts * selfInPerCraft,
                                 b.outNear ? normalRate : longRate, pickFromOutput,
                                 getItemName(b.stage->itemId) + " (self-loop input)"});
            } else if (selfInPerCraft > 0.0) {
                warnOnce(getItemName(b.stage->itemId) + ": no room for the inserter that feeds it back into its machines, add it by hand");
            }
        }
        if (b.hasByBelt() && !b.mixedOut) {
            right.push_back({b.byX(), b.byFar() ? longInserterName : inserterName, b.byRate() / b.count,
                             b.byFar() ? longRate : normalRate, b.mirror ? Direction::East : Direction::West,
                             getItemName(b.stage->itemId) + " by-products"});
            // Everything but the product: a recipe may have more by-products than an inserter filters.
            if (b.solidOutput) right.back().except = stripPrefix(b.stage->itemId);
        }
        auto allocate = [&](std::vector<Feed>& feeds, int slots) {
            // Free slots go to the feed shortest of capacity, counting each inserter
            // at its own speed, so slow inserters are used where they are enough. If
            // a feed still cannot keep up after the upgrade to faster ones below,
            // the slots are shared out again counting each feed at the fastest tier
            // it may be upgraded to: one feed taking slots that faster inserters
            // would not need can leave another without enough.
            auto fastest = [&](const Feed& f) {
                double best = f.perInserter;
                for (const auto& t : f.name == longInserterName ? fasterLong : fasterNormal) best = std::max(best, t.second);
                return best;
            };
            auto share = [&](bool atFastest) {
                std::vector<int> n(feeds.size(), 1);
                int used = static_cast<int>(feeds.size());
                while (used < slots) {
                    int worst = -1;
                    double worstRatio = 0.55; // keep headroom in free slots to avoid full_output/shortage oscillation
                    for (size_t i = 0; i < feeds.size(); ++i) {
                        double ratio = feeds[i].rate / (n[i] * (atFastest ? fastest(feeds[i]) : feeds[i].perInserter));
                        if (ratio > worstRatio) { worstRatio = ratio; worst = static_cast<int>(i); }
                    }
                    if (worst < 0) break;
                    ++n[worst];
                    ++used;
                }
                return n;
            };
            std::vector<int> n = share(false);
            for (size_t i = 0; i < feeds.size(); ++i)
                if (feeds[i].rate > n[i] * fastest(feeds[i]) * 1.0001) { n = share(true); break; }
            for (size_t i = 0; i < feeds.size(); ++i) {
                // Too slow: the slowest faster inserter that keeps up, else the fastest.
                const auto& up = feeds[i].name == longInserterName ? fasterLong : fasterNormal;
                for (size_t t = 0; t < up.size() && feeds[i].rate > n[i] * feeds[i].perInserter * 1.0001; ++t)
                    if (up[t].second > feeds[i].perInserter &&
                        (feeds[i].rate <= n[i] * up[t].second * 1.0001 || t + 1 == up.size())) {
                        feeds[i].name = up[t].first;
                        feeds[i].perInserter = up[t].second;
                    }
                // Still too slow next to Out: one loader (K2) unloads the machine
                // straight onto the belt, as fast as the belt.
                if (b.outByLoader && feeds[i].pickX == b.dropX() &&
                    feeds[i].dir == (b.mirror ? Direction::East : Direction::West)) { // not a self-loop input
                    feeds[i].name = outLoader;
                    feeds[i].perInserter = outLoaderRate;
                    n[i] = 1;
                }
                if (feeds[i].rate > n[i] * feeds[i].perInserter * 1.0001) {
                    warnOnce(getItemName(b.stage->itemId) + ": inserters for " + feeds[i].label + " move ~" +
                             fmt(n[i] * feeds[i].perInserter) + "/s per machine, need " + fmt(feeds[i].rate) +
                             "/s (stack bonus research helps)");
                }
            }
            return n;
        };
        // Chest handoff: the chest rows belong to the chests on both sides.
        if (b.chainPrev) {
            std::vector<int> keepRows;
            for (int y : freeL) if (y < b.chestRow0 || y > b.chestRow1) keepRows.push_back(y);
            freeL = keepRows;
        }
        std::vector<int> nLeft = allocate(left, static_cast<int>(freeL.size()));
        std::vector<int> nRight = allocate(right, static_cast<int>(freeR.size()));
        // A column of inserters without a gap leaves no tile for a pole, and what stands
        // beside it no power. Where the machines fill every slot, one stays free for each
        // stretch a small pole covers, if the other inserters keep up without it.
        constexpr int kPoleSpan = 9; // rows a medium pole reaches (4.5 tiles up and down)
        struct Spare { std::vector<Feed> feeds; std::vector<int> n; int lastFree = 0; bool ok = false; };
        auto spareSlot = [&](const std::vector<Feed>& feeds, const std::vector<int>& n, size_t slots) {
            Spare s{feeds, {}, b.top - kPoleSpan / 2 - 1, false};
            if (feeds.empty() || std::accumulate(n.begin(), n.end(), 0) < static_cast<int>(slots) || slots <= feeds.size()) return s;
            const size_t nWarnings = info.warnings.size();
            const auto warnedBefore = warned;
            s.n = allocate(s.feeds, static_cast<int>(slots) - 1);
            s.ok = info.warnings.size() == nWarnings; // a trial: its warnings do not count
            info.warnings.resize(nWarnings);
            warned = warnedBefore;
            for (size_t f = 0; f < s.feeds.size(); ++f) s.ok = s.ok && s.feeds[f].rate <= s.n[f] * s.feeds[f].perInserter * 1.0001;
            return s;
        };
        Spare spareL = b.chainPrev ? Spare{} : spareSlot(left, nLeft, freeL.size());
        Spare spareR = next ? Spare{} : spareSlot(right, nRight, freeR.size());
        // Machine at `top` leaves its last slot free: the next one's would be too far away.
        auto leavesSlot = [&](Spare& s, const std::vector<int>& free, int top) {
            if (!s.ok || top + b.h + free.back() - s.lastFree <= kPoleSpan) return false;
            s.lastFree = top + free.back();
            return true;
        };

        for (int i = 0; i < b.count; ++i) {
            int top = b.top + b.machineOff(i);
            const bool slotL = leavesSlot(spareL, freeL, top), slotR = leavesSlot(spareR, freeR, top);
            const std::vector<Feed>& feedsL = slotL ? spareL.feeds : left;
            const std::vector<Feed>& feedsR = slotR ? spareR.feeds : right;
            const std::vector<int>& countL = slotL ? spareL.n : nLeft;
            BlueprintEntity& m = add(b.machine.blueprintName, b.x0 + 3 + b.w / 2.0, top + b.bodyH() / 2.0, b.direction,
                                     b.x0 + 3, top, b.w, b.bodyH());
            m.recipe = b.stage->recipeId;
            if (b.machine.moduleSlots > 0 && !b.stage->modules.modules.empty()) {
                bool allowProd = recipeAllowsProductivity(b.stage->recipeId);
                int used = 0;
                for (const auto& [modId, cnt] : b.stage->modules.modules) {
                    if (cnt <= 0 || used >= b.machine.moduleSlots) continue;
                    ModuleInfo miMod;
                    if (getModuleInfo(modId, miMod) && miMod.productivity > 0.0 && !allowProd) continue;
                    int take = std::min(cnt, b.machine.moduleSlots - used);
                    used += take;
                    m.items.push_back({stripPrefix(modId), take});
                }
            }
            // An inserter's direction points at its pickup side.
            size_t slot = 0;
            for (size_t f = 0; f < feedsL.size(); ++f)
                for (int k = 0; k < countL[f] && slot < freeL.size(); ++k) add1(feedsL[f].name, b.X(2), top + freeL[slot++], feedsL[f].dir);
            slot = 0;
            std::vector<int> rowsR = freeR, nR = slotR ? spareR.n : nRight;
            if (next && !right.empty()) { // the next stage's chests take some rows of the right column
                rowsR.clear();
                for (int y : freeR) {
                    bool chest = false;
                    for (int j = 0; j < next->count && !chest; ++j) {
                        int k = top + y - next->top - next->machineOff(j);
                        chest = k >= next->chestRow0 && k <= next->chestRow1;
                    }
                    if (!chest) rowsR.push_back(y);
                }
                nR = allocate(right, static_cast<int>(rowsR.size()));
            }
            for (size_t f = 0; f < feedsR.size(); ++f)
                for (int k = 0; k < nR[f] && slot < rowsR.size(); ++k) {
                    BlueprintEntity& e = add1(feedsR[f].name, b.X(3 + b.w), top + rowsR[slot++],
                                              feedsR[f].name == outLoader ? (feedsR[f].dir + 8) % 16 : feedsR[f].dir);
                    if (feedsR[f].name == outLoader) e.undergroundType = "output"; // unloads the machine, faces the belt
                    e.itemFilter = feedsR[f].only.empty() ? feedsR[f].except : feedsR[f].only;
                    e.filterBlacklist = feedsR[f].only.empty() && !feedsR[f].except.empty();
                }
            if (b.chainPrev) {
                if (b.directChain) {
                    // Track 4: 1-tile direct insertion (machine -> inserter -> machine, no chest).
                    for (int k = b.chestRow0; k <= b.chestRow1; ++k)
                        add1(inserterName, b.X(2), top + k, Direction::West);
                } else {
                    // chest, the inserter filling it (producer's side) and the one emptying it.
                    // One open slot: a full chest stops its producer at once, so a
                    // producer that gets more input than its consumer uses leaves the
                    // rest to the other producers on that input, instead of filling a
                    // whole chest first (hours, while the others' consumers starve).
                    for (int k = b.chestRow0; k <= b.chestRow1; ++k) {
                        add1(inserterName, b.X(0), top + k, Direction::West);
                        add1(chestName, b.X(1), top + k, Direction::North).bar = 1;
                        add1(inserterName, b.X(2), top + k, Direction::West);
                    }
                }
            }
            // Pipes: a pipe-to-ground pair from the port, under the belts, to the line.
            // A pipe-to-ground's direction is the side of its above-ground connection.
            for (const auto& p : b.fluidPorts) {
                int y = top + p.localRow;
                if (p.underCol >= 0)
                    for (int c = p.side < 0 ? 0 : p.underCol; c <= (p.side < 0 ? p.underCol : b.w - 1); ++c)
                        add1(pipeName, b.x0 + 3 + c, y, Direction::North);
                if (p.side == 0 || p.inColumn) continue; // chained through the column / line in the inserter column
                if (p.side > 0) {
                    add1(pipeToGround, b.x0 + 3 + b.w, y, Direction::West);
                    add1(pipeToGround, p.lineX - 1, y, Direction::East);
                } else {
                    add1(pipeToGround, b.x0 + 2, y, Direction::East);
                    add1(pipeToGround, p.lineX + 1, y, Direction::West);
                }
            }
        }
        if (b.chainPrev && b.kBelt) {
            // K belt: North through the whole column, hopping under each chest group.
            std::string kBeltName, kUnderground;
            for (const Block* o : {&b, prev}) // K carries this stage's input or the producer's
                for (size_t gi = 0; gi < o->groups.size(); ++gi)
                    if (o->groupColumn[gi] == b.X(1)) {
                        kBeltName = rows[o->groupRow[gi]].tier.belt;
                        kUnderground = rows[o->groupRow[gi]].tier.underground;
                    }
            std::vector<char> chest(b.spanH(), 0);
            for (int i = 0; i < b.count; ++i)
                for (int k = b.chestRow0; k <= b.chestRow1; ++k) chest[b.machineOff(i) + k] = 1;
            for (int y = 0; y < b.spanH(); ++y) {
                if (chest[y]) continue;
                if (y + 1 < b.spanH() && chest[y + 1]) add1(kUnderground, b.X(1), b.top + y, Direction::North).undergroundType = "output";
                else if (y > 0 && chest[y - 1]) add1(kUnderground, b.X(1), b.top + y, Direction::North).undergroundType = "input";
                else add1(kBeltName, b.X(1), b.top + y, Direction::North);
            }
        }
        for (const auto& p : b.fluidPorts) {
            if (p.local && !p.input) { // handoff line: from the first port to the last, P's and C's
                std::set<int> joins;
                for (int i = 0; i < b.count; ++i) joins.insert(b.top + b.machineOff(i) + p.localRow);
                for (const auto& q : blocks[bi + 1].fluidPorts)
                    if (q.local && q.fluid == p.fluid)
                        for (int i = 0; i < blocks[bi + 1].count; ++i) joins.insert(blocks[bi + 1].top + blocks[bi + 1].machineOff(i) + q.localRow);
                fluidColumn(p.lineX, *joins.begin(), *joins.rbegin(), false, p.rate, joins);
            }
            if (p.row < 0) continue;
            const int y0 = p.side == 0 ? b.top + b.spanH() : b.top + p.localRow;
            const int y1 = rows[p.row].drainDown ? busBottom : spareY(p.row);
            std::set<int> joins; // where the machines' pipes-to-ground come up
            if (p.side != 0)
                for (int i = 0; i < b.count; ++i) joins.insert(b.top + b.machineOff(i) + p.localRow);
            fluidColumn(p.lineX, y0, y1, p.input, p.rate, joins);
            if (p.side == 0 || p.inColumn) continue;
            if (std::abs((p.side > 0 ? p.lineX - 1 : p.lineX + 1) - (p.side > 0 ? b.x0 + 3 + b.w : b.x0 + 2)) > pipeToGroundMax)
                info.warnings.push_back("internal: pipe-to-ground too long at x=" + std::to_string(p.lineX));
        }
    }

    // Flare stacks (K2) burn the fluid by-products nobody here uses; left
    // alone they fill up and stop their producers. Drain rows leaving right
    // get theirs above the pipe past the right edge, in a staircase: the
    // higher a row, the sooner it ends, so a row's flares never sit on another
    // row's pipe. Drains leaving down get theirs right of the line below the
    // bus the same way. Where pipes of two drains run side by side they go
    // underground, so they do not join.
    struct Flares { int n = 0; int start = 0; double perFlare = 0; };
    std::map<int, Flares> flares; // row -> its flare segment
    // Find a furnace that can void a single fluid (e.g. a flare stack).
    std::string flareName;
    std::unordered_map<std::string, const json*> voidRecipes;
    for (const auto& [rid, r] : m_recipes) {
        if (!r.contains("in") || !r["in"].is_object() || r["in"].size() != 1) continue;
        if (r.contains("out") && r["out"].is_object() && !r["out"].empty()) continue;
        const std::string& fid = r["in"].begin().key();
        if (fid.rfind("fluid-", 0) != 0 || !r.contains("producers") || !r["producers"].is_array()) continue;
        for (const auto& prod : r["producers"]) {
            if (!prod.is_string()) continue;
            std::string pid = prod.get<std::string>();
            auto mit = m_machines.find(pid);
            if (mit == m_machines.end() || mit->second.entityType != "furnace") continue;
            std::string pName = stripPrefix(pid);
            if (!exists(pName) || !canPlaceOn(pName, settings.surface)) continue;
            if (flareName.empty()) flareName = pName;
            if (pName == flareName) voidRecipes[fid] = &r;
            break;
        }
    }
    if (!flareName.empty()) {
        auto plan = [&](int r) {
            const Row& row = rows[r];
            // Never what the line is built to make.
            if (std::find(info.products.begin(), info.products.end(), row.item) != info.products.end()) return false;
            auto it = voidRecipes.find(row.item);
            if (it == voidRecipes.end() || !it->second->contains("in")) return false;
            auto num = [](const json& j, double d) { return j.is_number() ? j.get<double>() : d; };
            double t = num(it->second->value("time", json(2.0)), 2.0);
            double per = num((*it->second)["in"].value(row.item, json(0.0)), 0.0) / (t > 0 ? t : 2.0);
            if (per <= 0) return false;
            Flares f;
            f.perFlare = per;
            f.n = std::max(1, static_cast<int>(std::ceil(row.rate / per - 1e-9)));
            flares[r] = f;
            return true;
        };
        std::vector<int> right, down;
        for (int r = 0; r < static_cast<int>(rows.size()); ++r) {
            const Row& row = rows[r];
            if (!row.fluid || !row.drain || row.exportRight || row.start == INT_MIN) continue;
            if (!plan(r)) continue;
            (row.drainDown ? down : right).push_back(r);
        }
        // The pipe past the edge adds to the row's last pipe network (pumps keep
        // the rest under ~240 tiles), so the staircase stays within kFlareRun;
        // rows past that keep their label and a warning.
        constexpr int kFlareRun = 70;
        auto stack = [&](std::vector<int>& list, int at) {
            const int from = at;
            for (int r : list) {
                if (at + 2 * flares[r].n - from > kFlareRun) {
                    info.warnings.push_back(getItemName(rows[r].item) + " " + fmt(rows[r].rate) + "/s is not used here: burn it in " +
                                            std::to_string(flares[r].n) + " flare stacks (not placed: too many)");
                    flares.erase(r);
                    continue;
                }
                flares[r].start = at;
                at += 2 * flares[r].n;
            }
        };
        std::sort(right.begin(), right.end(), [&](int a, int b) { return rowY(a) < rowY(b); });
        // rightEdge + 1 holds the other rows' labels, or a cluster's export ports:
        // routes leave those eastward, so the flares then keep 3 columns free for them
        // (on the exit tile they walled exports in: 242 failed routes on 48 targets).
        bool exportsRight = false;
        for (const auto& row : rows) exportsRight = exportsRight || row.exportRight;
        stack(right, rightEdge + (exportsRight ? 5 : 2));
        std::sort(down.begin(), down.end(), [&](int a, int b) { return rows[a].start > rows[b].start; });
        stack(down, busBottom + 2);
    }
    // A pipe from a to b (inclusive) along x (horizontal) or y, made of
    // pipe-to-ground pairs, so pipes beside it do not connect.
    auto undergroundRun = [&](bool horizontal, int fixed, int a, int b) {
        auto put = [&](int v, int dir) { add1(pipeToGround, horizontal ? v : fixed, horizontal ? fixed : v, dir); };
        const int back = horizontal ? Direction::West : Direction::North;
        const int fwd = horizontal ? Direction::East : Direction::South;
        int e = a;
        while (e <= b) {
            if (e == b) { add1(pipeName, horizontal ? e : fixed, horizontal ? fixed : e, Direction::North); break; }
            int x2 = std::min(e + pipeToGroundMax, b);
            if (x2 < b && b - x2 == 1) --x2;
            put(e, back);
            put(x2, fwd);
            e = x2 + 1;
        }
    };

    // Rows, their taps and the vertical belts.
    for (int r = 0; r < static_cast<int>(rows.size()); ++r) {
        const Row& row = rows[r];
        if (!row.fluid) continue;
        if (row.start == INT_MIN || (row.taps.empty() && !row.drain && !row.exportRight)) continue;
        if (row.drainDown) { // the producer's line already runs down to busBottom
            LayoutConnection conn;
            conn.itemId = row.item;
            conn.byproduct = true;
            conn.from = {row.start, row.lineTop};
            auto fl = flares.find(r);
            if (fl == flares.end()) {
                addLabel(row.item, row.rate, row.start, busBottom + 1, " out");
                if (io && io->wholeLine) info.ports.push_back({row.item, true, false, row.start, busBottom + 1, "", "", true, row.rate});
            } else {
                const Flares& f = fl->second;
                undergroundRun(false, row.start, busBottom + 1, f.start - 1);
                for (int i = 0; i < f.n; ++i) {
                    int y = f.start + 2 * i;
                    conn.to.push_back({row.start, y});
                    add1(pipeName, row.start, y, Direction::North);
                    add1(pipeName, row.start, y + 1, Direction::North);
                    // facing east: its one connection is the lower left tile's west side
                    add(flareName, row.start + 2.0, y + 1.0, Direction::East, row.start + 1, y, 2, 2);
                }
            }
            info.connections.push_back(conn);
            continue;
        }
        int end = row.drain || row.exportRight ? rightEdge : row.taps.back().x;
        std::set<int> keep;
        for (const auto& t : row.taps) keep.insert(t.x);
        for (const auto& j : row.fluidJoins) { keep.insert(j.first); end = std::max(end, j.first); }
        keep.insert(end);
        LayoutConnection conn;
        conn.itemId = row.item;
        conn.external = row.external;
        conn.byproduct = row.drain && !row.exportRight; // exported: another block takes it
        conn.from = row.fromProducer ? std::make_pair(row.start, row.lineTop) : std::make_pair(row.start, rowY(r));
        for (const auto& t : row.taps) conn.to.push_back({t.x, t.columnTop});
        add1(pipeName, row.start, rowY(r), Direction::North);
        if (row.fromBelow) {
            fluidColumn(row.start, rowY(r) + 1, busBottom, true, row.rate, {});
            conn.from = {row.start, busBottom};
            addLabel(row.item, row.rate, row.start, busBottom + 1, "");
        } else if (row.imported) {
            info.ports.push_back({row.item, true, true, row.start - 1, rowY(r), "", ""});
        } else if (row.external) {
            addLabel(row.item, row.rate, row.start - 1, rowY(r), "");
        }
        // Pumps cut the row into pipe networks Factorio 2.0 lets flow: each must
        // fit in a 320-tile box. Rows run east from their source; a pump may not
        // sit between a consumer and a producer that joins further east. Fold
        // strips also get one next to each strip port, so the transfer routes
        // between strips are networks of their own.
        std::set<int> pumpAt; // west tile of each pump
        {
            int lastJoin = INT_MIN, firstTap = INT_MAX;
            for (const auto& j : row.fluidJoins) lastJoin = std::max(lastJoin, j.first);
            for (const auto& t : row.taps) firstTap = std::min(firstTap, t.x);
            auto ok = [&](int x) {
                if (x <= row.start || x + 1 >= end) return false;
                for (int t = x - 1; t <= x + 2; ++t)
                    if (blockedRun(t, r, keep)) return false;
                if (keep.count(x) || keep.count(x + 1)) return false;
                if (lastJoin > x && firstTap < x) return false; // would cut a consumer off from a producer east of it
                return true;
            };
            constexpr int kSpan = 240; // pipe run per network, leaving room for the vertical taps
            int last = row.start, long_ = 0; // longest stretch left without a pump
            if (row.imported)
                for (int x = row.start + 1; x <= row.start + 40; ++x)
                    if (ok(x)) { pumpAt.insert(x); last = x + 1; break; }
            while (end - last > kSpan) {
                int pick = INT_MIN;
                for (int x = last + kSpan; x > last + 40 && pick == INT_MIN; --x)
                    if (ok(x)) pick = x;
                for (int x = last + kSpan + 1; x < end && pick == INT_MIN; ++x)
                    if (ok(x)) pick = x;
                if (pick == INT_MIN) break;
                if (pick - last > 300) long_ = std::max(long_, pick - last);
                pumpAt.insert(pick);
                last = pick + 1;
            }
            if (end - last > 300) long_ = std::max(long_, end - last);
            if (long_ > 0)
                info.warnings.push_back(getItemName(row.item) + ": pipe runs " + std::to_string(long_) +
                                        " tiles with no place for a pump; Factorio 2.0 needs one at least every 320 tiles");
            if (row.exportRight && end - last > 40) // none near the port yet
                for (int x = end - 2; x > last + 1 && x > end - 40; --x)
                    if (ok(x)) { pumpAt.insert(x); break; }
        }
        const std::string pumpName = selectPumpForRate(row.rate);
        int runStart = INT_MIN;
        for (int x = row.start + 1; x <= end; ++x) {
            if (pumpAt.count(x)) {
                add(pumpName, x + 1.0, rowY(r) + 0.5, Direction::East, x, rowY(r), 2, 1);
                ++x;
                continue;
            }
            if (blockedRun(x, r, keep)) {
                if (runStart == INT_MIN) runStart = x;
                continue;
            }
            if (runStart != INT_MIN && x - runStart + 1 > pipeToGroundMax)
                info.warnings.push_back("internal: pipe underground too long at x=" + std::to_string(x));
            runStart = INT_MIN;
            if (x < end && blockedRun(x + 1, r, keep)) add1(pipeToGround, x, rowY(r), Direction::West);
            else if (blockedRun(x - 1, r, keep)) add1(pipeToGround, x, rowY(r), Direction::East);
            else add1(pipeName, x, rowY(r), Direction::North);
        }
        auto fl = flares.find(r);
        if (row.exportRight) info.ports.push_back({row.item, true, false, end + 1, rowY(r), "", ""});
        else if (row.drain && fl != flares.end()) {
            const Flares& f = fl->second;
            undergroundRun(true, rowY(r), end + 1, f.start - 1);
            for (int i = 0; i < f.n; ++i) {
                int x = f.start + 2 * i;
                conn.to.push_back({x, rowY(r)});
                add1(pipeName, x, rowY(r), Direction::North);
                add1(pipeName, x + 1, rowY(r), Direction::North);
                // facing north: its one connection is the lower right tile's south side
                add(flareName, x + 1.0, rowY(r) - 1.0, Direction::North, x, rowY(r) - 2, 2, 2);
            }
        } else if (row.drain) {
            addLabel(row.item, row.rate, end + 1, rowY(r), " out");
            if (io && io->wholeLine) info.ports.push_back({row.item, true, false, end + 1, rowY(r), "", "", false, row.rate});
        }
        info.connections.push_back(conn);
    }

    std::vector<std::vector<int>> rowConns(rows.size());
    std::map<int, int> overflowIn; // row -> x where the previous split row's rest side-loads in
    for (const auto& row : rows)
        if (row.overflowTo >= 0 && !row.taps.empty()) overflowIn[row.overflowTo] = row.overflowX;
    for (int r = 0; r < static_cast<int>(rows.size()); ++r) {
        const Row& row = rows[r];
        if (row.fluid) continue;
        if ((row.taps.empty() && !row.sink && !row.exportRight) || row.start == INT_MIN) continue;
        const Tier& tier = row.tier;

        LayoutConnection conn;
        conn.itemId = row.mixed ? row.itemX + "+" + row.itemY : row.item;
        conn.external = row.external;

        // Source.
        if (row.fromProducer) {
            const Block* producer = nullptr;
            for (const auto& b : blocks)
                if (b.outX() == row.start) producer = &b;
            if (producer && producer->southSide) {
                int bot = producer->top + producer->spanH() - 1;
                column(tier.belt, row.start, rowY(r) + 1, bot, Direction::North);
                add1(tier.belt, row.start, rowY(r), Direction::East);
                conn.from = {row.start, bot};
            } else {
                int top = producer ? producer->top : 0;
                column(tier.belt, row.start, top, spareY(r), Direction::South);
                add1(tier.belt, row.start, rowY(r), Direction::East);
                conn.from = {row.start, top};
            }
            // Further sub-columns: Out turns East on the spare row, then South
            // one tile later, side-loading onto the same lane as the first.
            // Mirrored parts have Out on their left, so they turn West instead.
            // South-lane joins: Out dives under the row (underground from the spare
            // tile to the tile below), turns on the second tile below and comes up
            // beside, side-loading from the South.
            for (size_t k = 0; k < row.joins.size(); ++k) {
                const int jx = row.joins[k];
                int jtop = 0, jbot = 0;
                bool west = false, isSouth = false;
                for (const auto& b : blocks)
                    if (b.outX() == jx) { jtop = b.top; jbot = b.top + b.spanH() - 1; west = b.mirror; isSouth = b.southSide; }
                int side = west ? jx - 1 : jx + 1;
                if (isSouth) {
                    column(tier.belt, jx, rowY(r) + 2, jbot, Direction::North);
                    add1(tier.belt, jx, rowY(r) + 1, west ? Direction::West : Direction::East);
                    add1(tier.belt, side, rowY(r) + 1, Direction::North);
                } else if (joinSouth(row, k)) {
                    column(tier.belt, jx, jtop, spareY(r) - 1, Direction::South);
                    add1(tier.underground, jx, spareY(r), Direction::South).undergroundType = "input";
                    add1(tier.underground, jx, rowY(r) + 1, Direction::South).undergroundType = "output";
                    add1(tier.belt, jx, rowY(r) + 2, west ? Direction::West : Direction::East);
                    add1(tier.belt, side, rowY(r) + 2, Direction::North);
                    add1(tier.belt, side, rowY(r) + 1, Direction::North);
                } else {
                    column(tier.belt, jx, jtop, spareY(r) - 1, Direction::South);
                    add1(tier.belt, jx, spareY(r), west ? Direction::West : Direction::East);
                    add1(tier.belt, side, spareY(r), Direction::South);
                }
                if (blocked(jx, r) || blocked(side, r) || (!west && blocked(jx + 2, r)))
                    info.warnings.push_back("internal: output join blocked at x=" + std::to_string(jx));
            }
        } else {
            // External rows start at the left edge (dense: come up from below the
            // bus); mixed rows start at their merge tile.
            add1(tier.belt, row.start, rowY(r), Direction::East);
            conn.from = {row.start, rowY(r)};
            if (row.fromBelow) {
                column(tier.belt, row.start, rowY(r) + 1, busBottom, Direction::North);
                conn.from = {row.start, busBottom};
                addLabel(row.item, row.rate, row.start, busBottom + 1, "");
            } else if (row.imported) {
                info.ports.push_back({row.item, false, true, row.start - 1, rowY(r), tier.belt, tier.underground});
            } else if (row.external) {
                addLabel(row.item, row.rate, row.start - 1, rowY(r), "");
            }
        }

        // Taps: branch verticals.
        std::set<int> splitterAt;
        for (size_t i = 0; i < row.taps.size(); ++i) {
            const Tap& t = row.taps[i];
            bool last = (i + 1 == row.taps.size()) && !row.exportRight && row.overflowTo < 0;
            if (!last) splitterAt.insert(t.x - 1);
            if (t.targetRow < 0) {
                if (t.up) {
                    column(tier.belt, t.x, t.columnTop, spareY(r), Direction::North);
                    if (last) add1(tier.belt, t.x, rowY(r), Direction::North);
                } else {
                    column(tier.belt, t.x, rowY(r) + 1, t.columnTop, Direction::South);
                    if (last) add1(tier.belt, t.x, rowY(r), Direction::South);
                }
                if (!row.mixed) conn.to.push_back({t.x, t.columnTop});
            } else if (t.up) {
                column(tier.belt, t.x, rowY(t.targetRow) + 1, spareY(r), Direction::North);
                if (last) add1(tier.belt, t.x, rowY(r), Direction::North);
            } else {
                column(tier.belt, t.x, rowY(r) + 1, spareY(t.targetRow), Direction::South);
                if (last) add1(tier.belt, t.x, rowY(r), Direction::South);
            }
        }
        // The row: from the source to the last tap (collector rows: to sinkX).
        std::set<int> keep(splitterAt);
        for (const auto& t : row.taps) keep.insert(t.x);
        for (int jx : row.joins) { keep.insert(jx); keep.insert(jx + 1); keep.insert(jx - 1); }
        auto blocked = [&](int x, int rr) { return blockedRun(x, rr, keep); };
        auto reach = [&](const std::string& ug) { return undergroundMax.count(ug) ? undergroundMax[ug] : 5; };
        // A hop too long for the row's undergrounds uses the next faster tier's.
        std::string hopUg = tier.underground;
        int runStart = INT_MIN;
        const bool overflow = row.overflowTo >= 0;
        if (overflowIn.count(r)) keep.insert(overflowIn[r]);
        int endX = row.exportRight ? rightEdge + 1 : row.sink ? row.sinkX + 1 : overflow ? row.overflowX : row.taps.back().x;
        for (int x = row.start + 1; x < endX; ++x) {
            bool isSplitter = splitterAt.count(x) > 0;
            if (blocked(x, r)) {
                if (isSplitter) info.warnings.push_back("internal: splitter position blocked at x=" + std::to_string(x));
                if (x == row.start + 1) // the source turns onto the row: no tile for an underground entrance
                    info.warnings.push_back("internal: crossing right after the row start at x=" + std::to_string(x));
                if (runStart == INT_MIN) runStart = x;
                continue;
            }
            if (runStart != INT_MIN && x - runStart + 1 > reach(hopUg))
                info.warnings.push_back("internal: underground belt too long at x=" + std::to_string(x));
            runStart = INT_MIN;
            if (isSplitter) {
                if (blocked(x - 1, r)) // an underground run needs its exit before the splitter
                    info.warnings.push_back("internal: underground ends at a splitter at x=" + std::to_string(x));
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
            if (nextBlocked) {
                int e = x + 1;
                while (e < endX && blocked(e, r)) ++e;
                hopUg = tier.underground;
                if (e - x > reach(hopUg))
                    for (const auto& t : tiers)
                        if (t.speed + 1e-9 >= tier.speed && reach(t.underground) >= e - x) { hopUg = t.underground; break; }
                add1(hopUg, x, rowY(r), Direction::East).undergroundType = "input";
            } else if (prevBlocked) add1(hopUg, x, rowY(r), Direction::East).undergroundType = "output";
            else add1(tier.belt, x, rowY(r), Direction::East);
        }
        if (runStart != INT_MIN) info.warnings.push_back("internal: underground runs into the row end at x=" + std::to_string(endX));
        if (overflow) { // the rest turns into the next row, side-loading onto it
            const int yt = rowY(row.overflowTo);
            const int dir = yt > rowY(r) ? Direction::South : Direction::North;
            add1(tier.belt, endX, rowY(r), dir);
            if (yt > rowY(r) + 1) column(tier.belt, endX, rowY(r) + 1, yt - 1, dir);
            else if (yt < rowY(r) - 1) column(tier.belt, endX, yt + 1, rowY(r) - 1, dir);
        }
        if (row.exportRight) info.ports.push_back({row.item, false, false, rightEdge + 1, rowY(r), tier.belt, tier.underground, false, 0.0, false, row.exportNorth, row.exportSouth});
        else if (row.sink) conn.to.push_back({row.sinkX, rowY(r)});
        if (row.exportRight && io->wholeLine) conn.to.push_back({rightEdge, rowY(r)});
        if (!row.mixed) {
            rowConns[r].push_back(static_cast<int>(info.connections.size()));
            info.connections.push_back(conn);
            for (int jx : row.joins) {
                for (const auto& b : blocks)
                    if (b.outX() == jx) conn.from = {jx, b.southSide ? b.top + b.spanH() - 1 : b.top};
                rowConns[r].push_back(static_cast<int>(info.connections.size()));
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
            for (const std::string& srcItem : {row.itemX, row.itemY}) {
                if (!itemRow.count(srcItem)) continue;
                for (int ci : rowConns[mixedSource(r, srcItem)]) info.connections[ci].to.push_back({t.x, t.columnTop});
            }
        }
    }

    // Products nobody downstream uses (the target, loop-fed items) run down to the bus edge.
    for (const auto& b : blocks) {
        if (!b.solidOutput || b.chainNext) continue;
        auto it = itemRow.find(b.stage->itemId);
        if (it != itemRow.end() && rows[it->second].fromProducer) continue;
        if (b.southSide) column(pickTier(b.outputRate * 2.0).belt, b.outX(), busBottom + 1, b.top + b.spanH() - 1, Direction::North);
        else column(pickTier(b.outputRate * 2.0).belt, b.outX(), b.top, busTop - 1, Direction::South);
        // A recipe that takes some of its product back picks it off this column:
        // declare what the column carries.
        if (b.recipe && b.recipe->contains("in") && (*b.recipe)["in"].contains(b.stage->itemId)) {
            LayoutConnection conn;
            conn.itemId = b.stage->itemId;
            conn.from = b.southSide ? std::make_pair(b.outX(), b.top + b.spanH() - 1) : std::make_pair(b.outX(), b.top);
            conn.to.push_back(b.southSide ? std::make_pair(b.outX(), busBottom + 1) : std::make_pair(b.outX(), busTop - 1));
            info.connections.push_back(conn);
        }
    }

    // Solid by-products go North over the machines, where nothing else runs, onto one
    // belt along the top to the right edge. Left in the machines they would stop them.
    {
        // Returned ingredients (Block::returned) use the rows up to 3 above their machines.
        int kTopRow = -2;
        for (const auto& b : blocks) {
            if (b.mixedOut) { // see Block::mixedOut; byX() is the shared column
                kTopRow = std::min(kTopRow, -3);
                const int by = b.byX(), r = b.top - 2, bottom = b.top + b.spanH() - 1;
                const Tier& mix = pickTier(2.0 * (b.outputRate + b.byRate()));
                column(mix.belt, by, b.top, bottom, Direction::North);
                BlueprintEntity& s = add(mix.splitter, by + 1, r + 1.5, Direction::North, by, r + 1, 2, 1);
                s.outputPriority = "right";
                s.splitterFilter = stripPrefix(b.stage->itemId);
                add1(mix.belt, by + 1, r, Direction::East);
                add1(mix.belt, by + 2, r, Direction::South);
                add1(mix.belt, by + 2, r + 1, Direction::South);
                LayoutConnection conn;
                conn.itemId = b.stage->itemId;
                conn.from = {by, bottom};
                conn.to.push_back({b.outX(), b.top});
                conn.returned = true; // rides with the by-products until the sorter
                info.connections.push_back(std::move(conn));
            }
            if (!b.loops()) continue;
            // The rows' order may have put the returned item on the left lane.
            const bool leftLane = b.returned.size() == 1 && b.groups[0].size() == 2 && b.groups[0][0] == b.returned[0].first;
            kTopRow = std::min(kTopRow, b.returned.size() == 2 || leftLane ? -4 : -3);
            const int a = b.X(0), r = b.top - 2, by = b.byX(), bottom = b.top + b.spanH() - 1;
            const bool both = b.returned.size() == 2, sorts = both || !b.byProducts.empty();
            double lane = 0.0;
            for (const auto& i : b.groups[0]) lane = std::max(lane, b.grossRate(i));
            const Tier& in = pickTier(2.0 * lane);
            const Tier& back = pickTier(2.0 * b.byRate());
            // A item that has the belt to itself is put on the right lane, where the returned
            // ones arrive: on two lanes the machines could empty the wrong one.
            if (b.groups[0].size() == 1) add1(in.belt, a - 1, r, Direction::East);
            add1(in.belt, a, r, Direction::East);
            add1(in.belt, a + 1, r, Direction::South);
            add1(in.belt, a + 2, r, Direction::South);
            add(in.splitter, a + 2, r + 1.5, Direction::South, a + 1, r + 1, 2, 1).inputPriority = "left";
            column(in.belt, a + 1, b.top, bottom, Direction::South);
            // The by-product belt. Of two items on it one goes left at the sorter: the only
            // returned one, or of two the one whose lane is the left.
            const int turn = sorts ? by - 1 : by;
            if (sorts) {
                column(back.belt, by, b.top, bottom, Direction::North);
                BlueprintEntity& s = add(back.splitter, by, r + 1.5, Direction::North, by - 1, r + 1, 2, 1);
                s.outputPriority = "left";
                s.splitterFilter = stripPrefix(both ? b.groups[0][0] : b.returned[0].first);
            } else {
                column(back.belt, by, r + 1, bottom, Direction::North);
            }
            for (int x = a + 3; x <= turn; ++x) add1(back.belt, x, r, Direction::West);
            // With a belt above, the returned items come from the side: onto the left lane.
            if (leftLane) add1(back.belt, a + 2, r - 1, Direction::South);
            if (both) { // the other one goes round above and turns South, the first joins from the side
                add1(back.belt, by, r, Direction::North);
                for (int x = a + 3; x <= by; ++x) add1(back.belt, x, r - 1, Direction::West);
                add1(back.belt, a + 2, r - 1, Direction::South);
            }
            for (const auto& [item, rate] : b.returned) {
                LayoutConnection conn;
                conn.itemId = item;
                conn.from = {by, bottom};
                conn.to.push_back({a + 1, bottom});
                conn.returned = true;
                info.connections.push_back(std::move(conn));
            }
        }
        std::vector<const Block*> makers;
        double total = 0.0;
        for (const auto& b : blocks)
            if (!b.byProducts.empty()) {
                makers.push_back(&b);
                for (const auto& p : b.byProducts) total += p.second;
            }
        std::sort(makers.begin(), makers.end(), [](const Block* a, const Block* b) { return a->byX() < b->byX(); });
        if (!makers.empty()) {
            // Side-loaded from the South: one lane. More than that lane carries, and some of
            // the columns pass below the belt and join it from the North.
            auto leaves = [](const Block* b) { double r = 0.0; for (const auto& p : b->byProducts) r += p.second; return r; };
            std::set<const Block*> over;
            double south = total, north = 0.0;
            if (2.0 * total > pickTier(2.0 * total).speed + 1e-6) {
                std::vector<const Block*> bySize = makers;
                std::stable_sort(bySize.begin(), bySize.end(), [&](const Block* a, const Block* b) { return leaves(a) > leaves(b); });
                south = 0.0;
                for (const Block* b : bySize) {
                    if (north < south && b->byX() + 1 <= rightEdge) { over.insert(b); north += leaves(b); }
                    else south += leaves(b);
                }
            }
            const Tier& tier = pickTier(2.0 * std::max(south, north));
            if (2.0 * std::max(south, north) > tier.speed + 1e-6) warnOnce("By-products: " + fmt(total) + "/s, more than one lane of the belt carries");
            std::map<std::string, double> rates;
            for (const Block* b : makers) {
                const Tier& up = pickTier(2.0 * b->byRate());
                const int x = b->byX(), below = over.count(b) ? 1 : 0;
                column(up.belt, x, kTopRow + 1 + below,
                       b->loops() || b->mixedOut ? b->top - 2 : b->top + b->spanH() - 1, Direction::North);
                if (below) {
                    add1(up.underground, x, kTopRow + 1, Direction::North).undergroundType = "input";
                    add1(up.underground, x, kTopRow - 1, Direction::North).undergroundType = "output";
                    add1(up.belt, x, kTopRow - 2, Direction::East);
                    add1(up.belt, x + 1, kTopRow - 2, Direction::South);
                    add1(up.belt, x + 1, kTopRow - 1, Direction::South);
                }
                for (const auto& [item, rate] : b->byProducts) {
                    rates[item] += rate;
                    LayoutConnection conn;
                    conn.itemId = item;
                    conn.from = {b->byX(), b->top + b->spanH() - 1};
                    conn.to.push_back({rightEdge, kTopRow});
                    conn.byproduct = true;
                    info.connections.push_back(std::move(conn));
                }
            }
            for (int x = makers.front()->byX(); x <= rightEdge; ++x) add1(tier.belt, x, kTopRow, Direction::East);
            auto most = std::max_element(rates.begin(), rates.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
            addLabel(most->first, total, rightEdge + 1, kTopRow, " out");
            std::string text = "By-products out:";
            for (const auto& [item, rate] : rates) text += " " + getItemName(item) + " " + fmt(rate) + "/s,";
            text.pop_back();
            entities.back().text = text;
            LayoutPort port;
            port.item = most->first;
            port.x = rightEdge + 1;
            port.y = kTopRow;
            port.belt = tier.belt;
            port.underground = tier.underground;
            port.rate = total;
            port.byproduct = true;
            info.ports.push_back(port);
        }
    }

    lap("layout");
    info.overlaps = grid.overlaps;
    info.entities = std::move(entities);
    for (const Rect& r : rects) info.footprints.push_back({r.x, r.y, r.w, r.h});
    if (finish) finishLayout(info, settings);
    lap("power+encode");
    return info;
}

// What the line delivers: stage items no stage's recipe takes in.
std::vector<std::string> DataProcessor::lineProducts(const std::vector<ProductionStage>& stages) const {
    std::set<std::string> used;
    for (const auto& st : stages) {
        auto r = m_recipes.find(st.recipeId);
        if (r == m_recipes.end() || !r->second.contains("in")) continue;
        for (auto i = r->second["in"].begin(); i != r->second["in"].end(); ++i)
            if (i.key() != st.itemId) used.insert(i.key()); // a catalyst (kovarex) is still the product
    }
    std::vector<std::string> out;
    for (const auto& st : stages)
        if (!used.count(st.itemId) && std::find(out.begin(), out.end(), st.itemId) == out.end()) out.push_back(st.itemId);
    return out;
}

// Power poles and the blueprint string for a laid-out set of entities
// (info.entities with their tile footprints in info.footprints).
void DataProcessor::finishLayout(LayoutInfo& info, const GlobalSettings& settings) const {
    if (settings.trainStations) addTrainStations(info, settings);
    struct Rect { int x, y, w, h; };
    std::vector<BlueprintEntity> entities = std::move(info.entities);
    std::vector<Rect> rects;
    Grid grid;
    for (const auto& f : info.footprints) {
        rects.push_back({f[0], f[1], f[2], f[3]});
        grid.claim(f[0], f[1], f[2], f[3], 0);
    }
    info.overlaps = grid.overlaps; // strips composed by fold may collide
    grid.overlaps = 0;
    for (size_t i = 0; i < entities.size(); ++i) entities[i].entity_number = static_cast<int>(i) + 1;
    auto add = [&](const std::string& name, double cx, double cy, int dir, int tx, int ty, int tw, int th) -> BlueprintEntity& {
        rects.push_back({tx, ty, tw, th});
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
    // ---- Beacons ----------------------------------------------------------------
    // Place beacons beside machines whose stages request them (or globally when
    // settings.useBeacons is on). Respects Space Exploration's single-beacon
    // overload profile ([1, 0]) so no machine is ever overloaded.
    std::set<std::string> placedBeaconNames;
    {
        struct BeaconRequest {
            int entityIdx = -1;
            BeaconInfo bi;
            std::vector<std::pair<std::string, int>> mods;
            bool singleOnly = true;
            int maxBeacons = 1;
        };
        std::vector<int> allMachines;
        std::vector<BeaconRequest> requests;
        for (size_t i = 0; i < entities.size(); ++i) {
            if (entities[i].recipe.empty()) continue;
            allMachines.push_back(static_cast<int>(i));
            MachineInfo mi;
            if (!getMachineInfo("item-" + entities[i].name, mi) && !getMachineInfo("entity-" + entities[i].name, mi))
                continue;
            if (mi.moduleSlots <= 0) continue;

            StageModules sm;
            auto it = info.stageModules.find(entities[i].recipe);
            if (it != info.stageModules.end()) sm = it->second;
            if (sm.beacon.empty() && settings.useBeacons) {
                sm.beacon = settings.defaultBeacon.empty() ? "item-beacon" : settings.defaultBeacon;
                sm.beaconCount = 1.0;
                BeaconInfo biTmp;
                if (getBeaconInfo(sm.beacon, biTmp)) {
                    std::string mId = settings.defaultBeaconModule.empty() ? "item-speed-module-3" : settings.defaultBeaconModule;
                    sm.beaconModules = {{mId, biTmp.moduleSlots}};
                }
            }
            if (sm.beacon.empty() || sm.beaconCount <= 0.0) continue;
            BeaconInfo bi;
            if (!getBeaconInfo(sm.beacon, bi) || !canPlaceOn(bi.blueprintName, settings.surface)) continue;

            BeaconRequest req;
            req.entityIdx = static_cast<int>(i);
            req.bi = bi;
            req.singleOnly = (bi.profile.size() >= 2 && bi.profile[1] == 0.0);
            req.maxBeacons = req.singleOnly ? 1 : std::max(1, static_cast<int>(std::round(sm.beaconCount)));
            int used = 0;
            for (const auto& [mId, cnt] : sm.beaconModules) {
                if (cnt <= 0 || used >= bi.moduleSlots) continue;
                int take = std::min(cnt, bi.moduleSlots - used);
                used += take;
                req.mods.push_back({stripPrefix(mId), take});
            }
            requests.push_back(std::move(req));
        }

        if (!requests.empty()) {
            int bx0 = INT_MAX, by0 = INT_MAX, bx1 = INT_MIN, by1 = INT_MIN;
            for (const Rect& r : rects) {
                bx0 = std::min(bx0, r.x); by0 = std::min(by0, r.y);
                bx1 = std::max(bx1, r.x + r.w - 1); by1 = std::max(by1, r.y + r.h - 1);
            }
            std::unordered_map<int, int> machineHits; // entity index -> beacons affecting it
            std::unordered_map<int, int> reqIndex;
            for (size_t k = 0; k < requests.size(); ++k) reqIndex[requests[k].entityIdx] = static_cast<int>(k);

            auto covers = [](int bx, int by, int bw, int bh, int range, const Rect& r) {
                return r.x < bx + bw + range && r.x + r.w > bx - range &&
                       r.y < by + bh + range && r.y + r.h > by - range;
            };
            auto freeRect = [&](int px, int py, int pw, int ph) {
                for (int dx = 0; dx < pw; ++dx)
                    for (int dy = 0; dy < ph; ++dy)
                        if (grid.tiles.count({px + dx, py + dy})) return false;
                return true;
            };

            int unbeaconed = 0;
            for (size_t k = 0; k < requests.size(); ++k) {
                const BeaconRequest& req = requests[k];
                while (machineHits[req.entityIdx] < req.maxBeacons) {
                    const Rect& mr = rects[req.entityIdx];
                    const int bw = req.bi.width, bh = req.bi.height, rng = req.bi.range;
                    int bestScore = 0, bestX = 0, bestY = 0;
                    int bestDist = INT_MAX;
                    const int xMin = mr.x - rng - bw + 1, xMax = mr.x + mr.w + rng - 1;
                    const int yMin = mr.y - rng - bh + 1, yMax = mr.y + mr.h + rng - 1;

                    for (int pass = 0; pass < 2 && bestScore == 0; ++pass) {
                        bool keepInside = (pass == 0);
                        for (int px = xMin; px <= xMax; ++px) {
                            for (int py = yMin; py <= yMax; ++py) {
                                if (keepInside && (px < bx0 || py < by0 || px + bw - 1 > bx1 || py + bh - 1 > by1))
                                    continue;
                                if (!covers(px, py, bw, bh, rng, mr) || !freeRect(px, py, bw, bh)) continue;

                                bool overload = false;
                                int score = 0;
                                for (int mIdx : allMachines) {
                                    if (!covers(px, py, bw, bh, rng, rects[mIdx])) continue;
                                    if (req.singleOnly && machineHits[mIdx] >= 1) { overload = true; break; }
                                    auto rit = reqIndex.find(mIdx);
                                    if (rit != reqIndex.end()) {
                                        const BeaconRequest& other = requests[rit->second];
                                        if (other.bi.id == req.bi.id && other.mods == req.mods &&
                                            machineHits[mIdx] < other.maxBeacons) {
                                            ++score;
                                        }
                                    }
                                }
                                if (overload || score == 0) continue;
                                int dist = std::abs(px - mr.x) + std::abs(py - mr.y);
                                if (score > bestScore || (score == bestScore && dist < bestDist)) {
                                    bestScore = score;
                                    bestDist = dist;
                                    bestX = px;
                                    bestY = py;
                                }
                            }
                        }
                    }

                    if (bestScore == 0) {
                        ++unbeaconed;
                        break;
                    }
                    BlueprintEntity& be = add(req.bi.blueprintName, bestX + bw / 2.0, bestY + bh / 2.0,
                                              Direction::North, bestX, bestY, bw, bh);
                    be.items = req.mods;
                    placedBeaconNames.insert(req.bi.blueprintName);
                    for (int mIdx : allMachines) {
                        if (covers(bestX, bestY, bw, bh, rng, rects[mIdx])) ++machineHits[mIdx];
                    }
                }
            }
            if (unbeaconed > 0) {
                info.warnings.push_back("Beacons: no room for a beacon near " + std::to_string(unbeaconed) + " machines");
            }
        }
    }

    // ---- Power ------------------------------------------------------------------
    // Greedy cover: for the first unpowered entity, put a pole on the free spot
    // in reach that powers the most unpowered entities. Then join the poles into
    // one network (bridging gaps with extra poles) and wire a spanning tree.
    std::vector<std::pair<int, int>> wires;
    {
        std::string poleName, fbPoleName;
        int ps = 1, fbPs = 1;
        double supply = 0, reach = 0, fbSupply = 0, fbReach = 0;
        if (m_fluidPorts.contains("poles")) {
            const json& P = m_fluidPorts["poles"];
            for (const std::string& n : {settings.defaultPole, std::string("substation"), std::string("medium-electric-pole"),
                                         std::string("small-electric-pole")}) {
                if (!n.empty() && P.contains(n)) {
                    poleName = n;
                    ps = P[n].value("size", 1);
                    supply = P[n].value("supply", 2.5);
                    reach = P[n].value("wire", 7.5);
                    break;
                }
            }
            if (ps > 1) {
                for (const std::string& n : {std::string("medium-electric-pole"), std::string("small-electric-pole")}) {
                    if (P.contains(n) && P[n].value("size", 1) == 1) {
                        fbPoleName = n;
                        fbPs = 1;
                        fbSupply = P[n].value("supply", 3.5);
                        fbReach = P[n].value("wire", 9.0);
                        break;
                    }
                }
            }
        }
        std::set<std::string> electric;
        if (m_fluidPorts.contains("electric"))
            for (const auto& n : m_fluidPorts["electric"]) electric.insert(n.get<std::string>());
        electric.insert("pump");
        if (m_fluidPorts.contains("pumps") && m_fluidPorts["pumps"].is_object())
            for (const auto& [pn, _] : m_fluidPorts["pumps"].items()) electric.insert(pn);
        for (const auto& bn : placedBeaconNames) electric.insert(bn);
        electric.insert(info.poweredEntities.begin(), info.poweredEntities.end());
        for (const auto& e : entities)
            if (e.name.find("beacon") != std::string::npos) electric.insert(e.name);
        if (poleName.empty() || electric.empty()) {
            info.warnings.push_back("Power: no pole data (game-json/fluid-ports.json); place electric poles by hand");
        } else {
            std::vector<int> needs;
            for (size_t i = 0; i < entities.size(); ++i)
                if (electric.count(entities[i].name)) needs.push_back(static_cast<int>(i));
            std::sort(needs.begin(), needs.end(), [&](int a, int b) {
                return rects[a].x != rects[b].x ? rects[a].x < rects[b].x : rects[a].y < rects[b].y;
            });
            constexpr int kCell = 16;
            auto cellOf = [](int v) { return v >= 0 ? v / kCell : -((-v + kCell - 1) / kCell); };
            std::map<std::pair<int, int>, std::vector<int>> buckets;
            for (int i : needs) {
                const Rect& r = rects[i];
                for (int cx = cellOf(r.x); cx <= cellOf(r.x + r.w - 1); ++cx)
                    for (int cy = cellOf(r.y); cy <= cellOf(r.y + r.h - 1); ++cy) buckets[{cx, cy}].push_back(i);
            }
            // Supply area is a square of +-sup around the pole centre; an entity
            // is powered when its collision box (tile box minus a margin) overlaps it.
            auto powersWith = [](double cx, double cy, double sup, const Rect& r) {
                return r.x + 0.2 < cx + sup && r.x + r.w - 0.2 > cx - sup &&
                       r.y + 0.2 < cy + sup && r.y + r.h - 0.2 > cy - sup;
            };
            // Poles stay inside the layout's bounding box unless there is no room.
            int bx0 = INT_MAX, by0 = INT_MAX, bx1 = INT_MIN, by1 = INT_MIN;
            for (const Rect& r : rects) {
                bx0 = std::min(bx0, r.x); by0 = std::min(by0, r.y);
                bx1 = std::max(bx1, r.x + r.w - 1); by1 = std::max(by1, r.y + r.h - 1);
            }
            bx0 -= info.poleMargin; by0 -= info.poleMargin;
            bx1 += info.poleMargin; by1 += info.poleMargin;
            bool inside = true;
            auto freeAtSize = [&](int px, int py, int sz) {
                if (inside && (px < bx0 || py < by0 || px + sz - 1 > bx1 || py + sz - 1 > by1)) return false;
                for (int dx = 0; dx < sz; ++dx)
                    for (int dy = 0; dy < sz; ++dy)
                        if (grid.tiles.count({px + dx, py + dy}) || info.waterTiles.count({px + dx, py + dy})) return false;
                return true;
            };
            std::vector<char> powered(entities.size(), 0);
            std::vector<int> poleIdx;      // entity indices of poles
            std::vector<double> poleReach; // wire reach per placed pole
            auto placePoleSpec = [&](const std::string& pName, int sz, double sup, double wr, int px, int py) {
                add(pName, px + sz / 2.0, py + sz / 2.0, Direction::North, px, py, sz, sz);
                int idx = static_cast<int>(entities.size()) - 1;
                poleIdx.push_back(idx);
                poleReach.push_back(wr);
                double cx = px + sz / 2.0, cy = py + sz / 2.0;
                for (int bx = cellOf(static_cast<int>(std::floor(cx - sup))); bx <= cellOf(static_cast<int>(std::floor(cx + sup))); ++bx)
                    for (int by = cellOf(static_cast<int>(std::floor(cy - sup))); by <= cellOf(static_cast<int>(std::floor(cy + sup))); ++by) {
                        auto it = buckets.find({bx, by});
                        if (it == buckets.end()) continue;
                        for (int j : it->second)
                            if (powersWith(cx, cy, sup, rects[j])) powered[j] = 1;
                    }
            };
            auto bestSpotFor = [&](const Rect& r, int sz, double sup, int& outX, int& outY) {
                int bestScore = 0;
                const int R = static_cast<int>(std::ceil(sup)) + sz;
                for (int px = r.x - R; px <= r.x + r.w + R; ++px) {
                    for (int py = r.y - R; py <= r.y + r.h + R; ++py) {
                        double cx = px + sz / 2.0, cy = py + sz / 2.0;
                        if (!powersWith(cx, cy, sup, r) || !freeAtSize(px, py, sz)) continue;
                        int score = 0;
                        for (int bx = cellOf(static_cast<int>(std::floor(cx - sup))); bx <= cellOf(static_cast<int>(std::floor(cx + sup))); ++bx)
                            for (int by = cellOf(static_cast<int>(std::floor(cy - sup))); by <= cellOf(static_cast<int>(std::floor(cy + sup))); ++by) {
                                auto it = buckets.find({bx, by});
                                if (it == buckets.end()) continue;
                                for (int j : it->second)
                                    if (!powered[j] && powersWith(cx, cy, sup, rects[j])) ++score;
                            }
                        if (score > bestScore) { bestScore = score; outX = px; outY = py; }
                    }
                }
                return bestScore;
            };
            int unpowered = 0;
            for (size_t n = 0; n < needs.size(); ++n) {
                const int i = needs[n];
                if (powered[i]) continue;
                const Rect& r = rects[i];
                int bestX = 0, bestY = 0;
                int bestScore = bestSpotFor(r, ps, supply, bestX, bestY);
                if (bestScore > 0) {
                    placePoleSpec(poleName, ps, supply, reach, bestX, bestY);
                    inside = true;
                    continue;
                }
                // Tight dense block: try a 1x1 fallback pole (e.g. medium-electric-pole) inside before expanding outside.
                if (!fbPoleName.empty()) {
                    int fbX = 0, fbY = 0;
                    if (bestSpotFor(r, fbPs, fbSupply, fbX, fbY) > 0) {
                        placePoleSpec(fbPoleName, fbPs, fbSupply, fbReach, fbX, fbY);
                        inside = true;
                        continue;
                    }
                }
                if (inside) { inside = false; --n; continue; }
                inside = true;
                ++unpowered;
                powered[i] = 1;
            }
            if (unpowered > 0)
                info.warnings.push_back("Power: no room for a " + poleName + " near " + std::to_string(unpowered) + " entities");

            // Include any pre-placed poles (e.g. Mode 5 tileable seam spine) in the spanning tree.
            {
                std::unordered_set<int> knownPoles(poleIdx.begin(), poleIdx.end());
                for (size_t ei = 0; ei < entities.size(); ++ei) {
                    if (knownPoles.count(static_cast<int>(ei))) continue;
                    if (m_fluidPorts.contains("poles") && m_fluidPorts["poles"].contains(entities[ei].name)) {
                        poleIdx.push_back(static_cast<int>(ei));
                        poleReach.push_back(m_fluidPorts["poles"][entities[ei].name].value("wire", reach));
                    }
                }
            }

            // Join the poles into one network.
            auto centre = [&](int e) { return std::make_pair(entities[e].x, entities[e].y); };
            auto dist = [&](int a, int b) {
                auto [ax, ay] = centre(a);
                auto [bx, by] = centre(b);
                return std::hypot(ax - bx, ay - by);
            };
            auto pairReach = [&](int pi, int pj) { return std::min(poleReach[pi], poleReach[pj]); };
            std::vector<int> parent;
            std::function<int(int)> find = [&](int a) { return parent[a] == a ? a : parent[a] = find(parent[a]); };
            auto unite = [&](int a, int b) { parent[find(a)] = find(b); };
            auto grow = [&]() { while (parent.size() < poleIdx.size()) parent.push_back(static_cast<int>(parent.size())); };
            // Pole pairs near each other (same or neighbouring grid cell).
            auto nearPairs = [&](double cell) {
                std::map<std::pair<int, int>, std::vector<int>> grid2;
                for (size_t i = 0; i < poleIdx.size(); ++i) {
                    auto [x, y] = centre(poleIdx[i]);
                    grid2[{static_cast<int>(std::floor(x / cell)), static_cast<int>(std::floor(y / cell))}].push_back(static_cast<int>(i));
                }
                std::vector<std::tuple<double, int, int>> out;
                for (const auto& [k, list] : grid2)
                    for (int dx = -1; dx <= 1; ++dx)
                        for (int dy = -1; dy <= 1; ++dy) {
                            auto it = grid2.find({k.first + dx, k.second + dy});
                            if (it == grid2.end()) continue;
                            for (int i : list)
                                for (int j : it->second)
                                    if (i < j) out.push_back({dist(poleIdx[i], poleIdx[j]), i, j});
                        }
                std::sort(out.begin(), out.end());
                return out;
            };
            // Walk from pole a towards pole b, adding poles in reach of the previous one.
            auto bridge = [&](int a, int b) {
                int curIdx = a;
                const int target = poleIdx[b];
                while (dist(poleIdx[curIdx], target) > pairReach(curIdx, b)) {
                    auto [cx, cy] = centre(poleIdx[curIdx]);
                    auto [tx, ty] = centre(target);
                    auto tryStep = [&](const std::string& pName, int sz, double sup, double wr) {
                        double stepReach = std::min(poleReach[curIdx], wr);
                        double bestD = 1e18;
                        int bx = 0, by = 0;
                        int span = static_cast<int>(stepReach) + 1;
                        for (int px = static_cast<int>(std::floor(cx)) - span; px <= static_cast<int>(std::floor(cx)) + span; ++px)
                            for (int py = static_cast<int>(std::floor(cy)) - span; py <= static_cast<int>(std::floor(cy)) + span; ++py) {
                                double qx = px + sz / 2.0, qy = py + sz / 2.0;
                                if (std::hypot(qx - cx, qy - cy) > stepReach || !freeAtSize(px, py, sz)) continue;
                                double d = std::hypot(qx - tx, qy - ty);
                                if (d < bestD) { bestD = d; bx = px; by = py; }
                            }
                        if (bestD >= dist(poleIdx[curIdx], target) - 0.5) return false;
                        placePoleSpec(pName, sz, sup, wr, bx, by);
                        grow();
                        int newIdx = static_cast<int>(poleIdx.size()) - 1;
                        unite(newIdx, a);
                        curIdx = newIdx;
                        return true;
                    };
                    if (!tryStep(poleName, ps, supply, reach)) {
                        if (fbPoleName.empty() || !tryStep(fbPoleName, fbPs, fbSupply, fbReach)) return false;
                    }
                }
                unite(a, b);
                return true;
            };
            grow();
            const double maxReach = std::max(reach, fbReach);
            // Kruskal over nearby pairs, bridging the gaps that are too long.
            for (const auto& [d, i, j] : nearPairs(2.0 * maxReach)) {
                if (find(i) == find(j)) continue;
                if (d <= pairReach(i, j)) unite(i, j);
                else if (!bridge(i, j)) {
                    inside = false;
                    bridge(i, j); // or a later pair joins the two groups
                    inside = true;
                }
            }
            // Groups still apart: the closest pairs between them, until one can be bridged.
            bool joined = true;
            for (int guard = 0; guard < 1000 && joined && !poleIdx.empty(); ++guard) {
                std::vector<std::tuple<double, int, int>> pairs;
                const int root0 = find(0);
                for (size_t i = 0; i < poleIdx.size(); ++i) {
                    if (find(static_cast<int>(i)) != root0) continue;
                    for (size_t j = 0; j < poleIdx.size(); ++j)
                        if (find(static_cast<int>(j)) != root0) pairs.push_back({dist(poleIdx[i], poleIdx[j]), static_cast<int>(i), static_cast<int>(j)});
                }
                if (pairs.empty()) break;
                constexpr size_t kTries = 200;
                const size_t tries = std::min(kTries, pairs.size());
                std::partial_sort(pairs.begin(), pairs.begin() + tries, pairs.end());
                joined = false;
                for (size_t t = 0; t < tries && !joined; ++t) {
                    const auto [d, a, b] = pairs[t];
                    joined = d <= pairReach(a, b);
                    if (joined) unite(a, b);
                    for (bool in : {true, false}) {
                        inside = in;
                        joined = joined || bridge(a, b);
                    }
                    inside = true;
                }
            }
            if (!joined) info.warnings.push_back("Power: could not connect all poles; join the networks by hand");

            // Wires: minimum spanning tree over pole pairs in reach.
            parent.clear();
            grow();
            for (const auto& [d, i, j] : nearPairs(maxReach)) {
                if (d > pairReach(i, j) || find(i) == find(j)) continue;
                unite(i, j);
                wires.push_back({entities[poleIdx[i]].entity_number, entities[poleIdx[j]].entity_number});
            }
        }
    }

    info.overlaps += grid.overlaps;
    if (info.overlaps > 0) {
        info.warnings.push_back("internal: " + std::to_string(info.overlaps) + " overlapping tiles in the layout");
    }

    // ---- Surface ----------------------------------------------------------------
    // Flag what the surface does not allow (the planner should not pick it).
    {
        std::set<std::string> bad;
        for (const auto& e : entities)
            if (!canPlaceOn(e.name, settings.surface)) bad.insert(e.name);
        for (const auto& n : bad)
            info.warnings.push_back(n + (settings.surface == Surface::Space ? ": cannot be placed in space"
                                                                         : ": space only, cannot be placed on a planet"));
    }

    // ---- Power Draw Estimate (MW) --------------------------------------------
    if (info.estimatedPowerMW <= 0.0) {
        std::unordered_map<std::string, double> entKW;
        std::unordered_map<std::string, double> modCons;
        if (m_data.contains("items") && m_data["items"].is_array()) {
            for (const auto& it : m_data["items"]) {
                std::string id = it.value("id", "");
                if (id.rfind("item-", 0) != 0) continue;
                std::string nm = id.substr(5);
                if (it.contains("machine") && it["machine"].value("type", "") == "electric") {
                    entKW[nm] = it["machine"].value("usage", 0.0) + it["machine"].value("drain", 0.0);
                }
                if (it.contains("module") && it["module"].contains("consumption")) {
                    modCons[nm] = it["module"]["consumption"].get<double>();
                }
            }
        }
        double totalKW = 0.0;
        for (const auto& ent : entities) {
            if (ent.name.find("beacon") != std::string::npos) {
                totalKW += 480.0;
            } else if (ent.name.find("inserter") != std::string::npos) {
                totalKW += 15.0;
            } else if (entKW.count(ent.name)) {
                double base = entKW[ent.name];
                double consBonus = 0.0;
                for (const auto& [mName, cnt] : ent.items) {
                    if (modCons.count(mName)) consBonus += modCons[mName] * cnt;
                }
                totalKW += base * std::max(0.2, 1.0 + consBonus);
            }
        }
        info.estimatedPowerMW = totalKW / 1000.0;
    }

    // ---- Blueprint Rotation (0°, 90° CW, 180°, 270° CW) ----------------------
    const int rotSteps = ((settings.rotation % 4) + 4) % 4;
    if (rotSteps > 0) {
        for (int r = 0; r < rotSteps; ++r) {
            for (auto& ent : entities) {
                double nx = -ent.y, ny = ent.x;
                ent.x = nx; ent.y = ny;
                if (ent.name != "display-panel" && ent.name != "substation" &&
                    ent.name.find("electric-pole") == std::string::npos &&
                    ent.name.find("beacon") == std::string::npos) {
                    ent.direction = (ent.direction + 4) % 16;
                }
            }
            for (auto& rc : rects) {
                int nx = -rc.y - rc.h, ny = rc.x;
                std::swap(rc.w, rc.h);
                rc.x = nx; rc.y = ny;
            }
            std::swap(info.tileW, info.tileH);
            for (auto& c : info.connections) {
                c.from = {-c.from.second - 1, c.from.first};
                for (auto& t : c.to) t = {-t.second - 1, t.first};
            }
            for (auto& m : info.merges) m.tile = {-m.tile.second - 1, m.tile.first};
            for (auto& p : info.ports) { int nx = -p.y - 1, ny = p.x; p.x = nx; p.y = ny; }
        }
    }

    // ---- Blueprint JSON -------------------------------------------------------
    auto isBoiler = [&](const std::string& name) {
        MachineInfo mi;
        return getMachineInfo("item-" + name, mi) && mi.entityType == "boiler";
    };
    json bp;
    bp["blueprint"]["item"] = "blueprint";
    bp["blueprint"]["label"] = "Production line";
    bp["blueprint"]["version"] = kBlueprintVersion;
    if (info.tileW > 0 && info.tileH > 0) {
        bp["blueprint"]["snap-to-grid"] = {{"x", info.tileW}, {"y", info.tileH}};
        bp["blueprint"]["absolute-snapping"] = false;
    }
    bp["blueprint"]["entities"] = json::array();
    for (const auto& ent : entities) {
        json e;
        e["entity_number"] = ent.entity_number;
        e["name"] = ent.name;
        e["position"]["x"] = ent.x;
        e["position"]["y"] = ent.y;
        if (ent.direction != 0) e["direction"] = ent.direction;
        if (ent.mirror) e["mirror"] = true;
        // A boiler has no recipe in game (FactorioLab names its steam "boiler-steam").
        if (!ent.recipe.empty() && !isBoiler(ent.name)) e["recipe"] = ent.recipe;
        if (!ent.undergroundType.empty()) e["type"] = ent.undergroundType;
        if (ent.bar >= 0) e["bar"] = ent.bar;
        if (!ent.inputPriority.empty()) e["input_priority"] = ent.inputPriority;
        if (!ent.outputPriority.empty()) e["output_priority"] = ent.outputPriority;
        if (!ent.splitterFilter.empty())
            e["filter"] = {{"name", ent.splitterFilter}, {"quality", "normal"}, {"comparator", "="}};
        if (!ent.itemFilter.empty()) {
            e["use_filters"] = true;
            if (ent.filterBlacklist) e["filter_mode"] = "blacklist";
            e["filters"] = json::array({{{"index", 1}, {"name", ent.itemFilter}, {"quality", "normal"}, {"comparator", "="}}});
        }
        if (!ent.station.empty()) e["station"] = ent.station;
        if (!ent.control.empty()) e["control_behavior"] = json::parse(ent.control);
        if (ent.stackSize > 0) e["override_stack_size"] = ent.stackSize;
        if (!ent.items.empty()) {
            // Factorio 2.0 BlueprintInsertPlan array (defines.inventory.*_modules):
            // beacon_modules = 1, mining_drill_modules = 2, lab_modules = 3, crafter_modules = 4.
            int invId = 4;
            if (ent.name.find("beacon") != std::string::npos) invId = 1;
            else if (ent.name.find("mining-drill") != std::string::npos) invId = 2;
            else if (ent.name.find("lab") != std::string::npos) invId = 3;

            json plans = json::array();
            int stackIdx = 0;
            for (const auto& [itemName, cnt] : ent.items) {
                if (cnt <= 0) continue;
                json inInv = json::array();
                for (int k = 0; k < cnt; ++k) {
                    inInv.push_back({{"inventory", invId}, {"stack", stackIdx++}, {"count", 1}});
                }
                plans.push_back({
                    {"id", {{"name", itemName}}},
                    {"items", {{"in_inventory", std::move(inInv)}}}
                });
            }
            if (!plans.empty()) e["items"] = std::move(plans);
        }
        if (!ent.text.empty()) {
            e["text"] = ent.text;
            e["icon"] = {{"type", ent.iconType}, {"name", ent.iconName}};
            e["always_show"] = true;
            e["show_in_chart"] = true;
        }
        bp["blueprint"]["entities"].push_back(e);
    }
    if (settings.surface == Surface::Space && !rects.empty()) {
        // Space: scaffolding under the whole bounding box (SE tile se-space-platform-scaffold).
        int x0 = INT_MAX, y0 = INT_MAX, x1 = INT_MIN, y1 = INT_MIN;
        for (const Rect& r : rects) {
            x0 = std::min(x0, r.x); y0 = std::min(y0, r.y);
            x1 = std::max(x1, r.x + r.w); y1 = std::max(y1, r.y + r.h);
        }
        const std::string scaffold = spaceScaffoldName();
        if (!scaffold.empty()) {
            json tiles = json::array();
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x) tiles.push_back({{"name", scaffold}, {"position", {{"x", x}, {"y", y}}}});
            bp["blueprint"]["tiles"] = std::move(tiles);
        }
    }
    if (!wires.empty() || !info.circuitWires.empty()) {
        // [entity, connector, entity, connector]; connector 5 = pole copper wire
        bp["blueprint"]["wires"] = json::array();
        for (const auto& [a, b] : wires) bp["blueprint"]["wires"].push_back({a, 5, b, 5});
        for (const auto& w : info.circuitWires) bp["blueprint"]["wires"].push_back({w[0] + 1, w[1], w[2] + 1, w[3]});
    }

    info.entities = std::move(entities);
    info.footprints.clear();
    for (const Rect& r : rects) info.footprints.push_back({r.x, r.y, r.w, r.h});
    info.blueprintString = compressAndEncode(bp);
}

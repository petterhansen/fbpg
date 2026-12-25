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
#include <optional>
#include <algorithm>
#include <atomic>
#include <future>
#include <sstream>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <map>

#include <queue>
#include <random>
#include <set>
#include <thread>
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

// A pipe path is a list of A* states (tile id * 5 + ds, ds > 0: landed from a
// pipe-to-ground hop in kDirs[ds - 1]). Two hops of one path on the same line
// whose spans meet would pair with each other's pipe-to-grounds, and a hop
// whose ends the path also crosses elsewhere would turn a plain pipe of its
// own into a pipe-to-ground. Bans the offending hop's span on its axis (so the
// next search cannot repeat it) and returns true; false when the path is sound.
bool banOverlappingHop(const std::vector<int>& path, int x0, int y0, int w, std::vector<char> (&banSpan)[2]) {
    struct Hop { int axis, line, lo, hi; std::vector<int> tiles; };
    std::vector<Hop> hops;
    std::map<int, int> visits;
    for (int st : path) ++visits[st / 5];
    for (size_t k = 1; k < path.size(); ++k) {
        int ds = path[k] % 5;
        if (ds == 0) continue;
        int a = path[k - 1] / 5, b = path[k] / 5;
        int ax = x0 + a % w, ay = y0 + a / w, bx = x0 + b % w, by = y0 + b / w;
        int d = kDirs[ds - 1];
        Hop h;
        h.axis = (d == Direction::East || d == Direction::West) ? 0 : 1;
        h.line = h.axis == 0 ? ay : ax;
        h.lo = h.axis == 0 ? std::min(ax, bx) : std::min(ay, by);
        h.hi = h.axis == 0 ? std::max(ax, bx) : std::max(ay, by);
        for (int t = h.lo; t <= h.hi; ++t)
            h.tiles.push_back(h.axis == 0 ? (h.line - y0) * w + (t - x0) : (t - y0) * w + (h.line - x0));
        bool bad = visits[a] > 1 || visits[b] > 1;
        for (const Hop& o : hops) bad = bad || (o.axis == h.axis && o.line == h.line && o.hi >= h.lo && h.hi >= o.lo);
        if (bad) {
            for (int id : h.tiles) banSpan[h.axis][id] = 1;
            return true;
        }
        hops.push_back(std::move(h));
    }
    return false;
}

constexpr int kMaxSynthMachines = 150;

// A search's open list: (cost, state) pairs, smallest first, each packed into one number.
class StepQueue {
public:
    void push(std::pair<int, int> item) { m_queue.push(static_cast<uint64_t>(static_cast<unsigned>(item.first)) << 32 | static_cast<unsigned>(item.second)); }
    std::pair<int, int> top() const { return {static_cast<int>(m_queue.top() >> 32), static_cast<int>(m_queue.top() & 0xffffffffu)}; }
    void pop() { m_queue.pop(); }
    bool empty() const { return m_queue.empty(); }

private:
    std::priority_queue<uint64_t, std::vector<uint64_t>, std::greater<uint64_t>> m_queue;
};
// What a belt search knows of a state, side by side in memory: the searches wait for
// memory more than they compute. Valid while the stamp is the current search's.
struct SearchState {
    int g = 0, parent = -1;
    unsigned stamp = 0;
    int hop = -1; // -1 a step, else the underground tier
};
// Threads laying out 2D blocks at the moment, in the whole program.
std::atomic<int> g_synthThreads{0};
int synthThreadLimit() { return std::max(1, static_cast<int>(std::thread::hardware_concurrency())); }
struct SynthThread { // counts the thread it lives on
    SynthThread() { ++g_synthThreads; }
    ~SynthThread() { --g_synthThreads; }
};
bool sameStage(const ProductionStage& a, const ProductionStage& b) {
    auto key = [](const ProductionStage& s) {
        return std::tie(s.itemId, s.recipeId, s.targetRate, s.availableRecipes, s.availableMachines, s.machineId, s.machinesExact,
                        s.speedMultiplier, s.productivityBonus, s.modules.modules, s.modules.beacon, s.modules.beaconCount, s.modules.beaconModules);
    };
    return key(a) == key(b);
}
bool sameIO(const StripIO& a, const StripIO& b) {
    // The sets in the order they are walked, which a layout may depend on.
    auto list = [](const auto& set) { return std::vector<typename std::decay_t<decltype(set)>::value_type>(set.begin(), set.end()); };
    return list(a.imports) == list(b.imports) && list(a.exports) == list(b.exports) && list(a.sharedByProducts) == list(b.sharedByProducts) &&
           a.importOrder == b.importOrder && a.exportRate == b.exportRate && a.bottom == b.bottom && a.wholeLine == b.wholeLine;
}

// Cuts the loops out of a found belt path (a tile it visits twice) where the
// shortcut is a legal belt: no U-turn (except leaving the start), straight on
// after an underground exit, and an underground entry only where the belt
// arrives along the hop's axis. Each step's dir is the direction it entered its
// tile. lastAt: per tile 0, left that way. False when a loop cannot be cut.
template <class StepT, class HopF, class IdxF>
bool cutLoops(std::vector<StepT>& rev, HopF isHop, IdxF tileId, std::vector<int>& lastAt, int startDirFixed = -1) {
    std::vector<int> touched;
    while (true) {
        int i = -1, j = -1;
        touched.clear();
        for (int k = 0; k < static_cast<int>(rev.size()); ++k) {
            const int t = tileId(rev[k]);
            if (lastAt[t]) { i = lastAt[t] - 1; j = k; break; }
            lastAt[t] = k + 1;
            touched.push_back(t);
        }
        for (int t : touched) lastAt[t] = 0;
        if (j < 0) return true;
        if (j + 1 >= static_cast<int>(rev.size())) return false; // the goal itself was passed earlier
        const StepT& a = rev[i];
        const StepT& b = rev[j + 1];
        if (isHop(a) && (isHop(b) || b.dir != a.dir)) return false;
        if (i > 0 && b.dir == fbpg::opposite(a.dir)) return false;
        if (isHop(b) && (i == 0 || b.dir != a.dir)) return false;
        if (i == 0 && startDirFixed >= 0 && b.dir != startDirFixed) return false;
        rev.erase(rev.begin() + i + 1, rev.begin() + j + 1);
    }
}
// True when a pipe path (states id * 5 + ds) visits a tile twice. The searches
// leave that check out per step and search again with it when this is true.
bool pathCrosses(const std::vector<int>& path) {
    std::vector<int> ids;
    ids.reserve(path.size());
    for (int st : path) ids.push_back(st / 5);
    std::sort(ids.begin(), ids.end());
    return std::adjacent_find(ids.begin(), ids.end()) != ids.end();
}
template <class F> struct ScopeExit { // runs f when the scope ends, however it is left
    F f;
    ~ScopeExit() { f(); }
};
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

// A fluid by-product with a way out of its own (see DataProcessor::sharedFluidByProducts)
// goes by the fluid's name with this added, so its pipes keep apart from the fluid's others.
const std::string kApart = "#by-product";
bool isApart(const std::string& fluid) { return fluid.size() > kApart.size() && fluid.compare(fluid.size() - kApart.size(), kApart.size(), kApart) == 0; }
std::string fluidOf(const std::string& fluid) { return isApart(fluid) ? fluid.substr(0, fluid.size() - kApart.size()) : fluid; }

struct FluidNet {
    int id = 0;
    std::string fluid;
    bool external = false;
    bool outlet = false; // nothing burns it: it leaves at the edge, for the player to use or store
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
    bool mirror = false; // flipped: fluid connections x -> -x before the rotation (measured in game)
    double outRate = 0.0;
    double remOut = 0.0;
    std::map<std::string, double> inRate;
    std::map<std::string, double> remIn;
    std::vector<std::pair<std::string, int>> modItems;
    bool hasFluids = false;
    bool idle = false; // its item reaches every consumer from elsewhere: not built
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
    bool hasOut = false;     // the product's belt ends at the layout's edge, facing out
    int outX = 0, outY = 0, outDir = 0;
    bool exportsOut = false; // carries (part of) the cluster's export of `item`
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
                                          const GlobalSettings& settings, const StripIO* io, bool finish, int attempt,
                                          long long* workUsed, int targetBoxArea,
                                          const SynthPlacement* from, SynthPlacement* placed, const std::atomic<int>* wonBy) const {
    const bool synthDbg = std::getenv("FBPG_SYNTH_DEBUG") != nullptr;
    const auto startTime = std::chrono::steady_clock::now();
    const double maxSeconds = std::getenv("FBPG_SYNTH_BUDGET") ? std::atof(std::getenv("FBPG_SYNTH_BUDGET")) : settings.synthTimeBudget;
    auto elapsed = [&]() {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - startTime).count();
    };
    // The search budget counts router search steps, not seconds, so a layout does not
    // depend on how busy the machine is. The setting stays in seconds: the rip-up router
    // (nearly all of mode 4's time) measured 1.0 to 1.8 million steps a second.
    constexpr double kSearchStepsPerSecond = 1.2e6;
    const long long workBudget = static_cast<long long>(maxSeconds * kSearchStepsPerSecond);
    long long work = 0;
    auto reportWorkFn = [&] { if (workUsed) *workUsed = work; };
    ScopeExit<decltype(reportWorkFn)> reportWork{reportWorkFn};
    if (attempt < 0) {
        const int maxAtt = std::max(1, settings.synthMaxAttempts);
        LayoutInfo bestRes;
        double bestArea = 1e18;
        size_t bestEnts = SIZE_MAX;
        int bestAtt = -1, doneAtt = 0;
        auto evalArea = [](const LayoutInfo& res) {
            int x0 = INT_MAX, y0 = INT_MAX, x1 = INT_MIN, y1 = INT_MIN;
            for (const auto& f : res.footprints) {
                x0 = std::min(x0, f[0]); y0 = std::min(y0, f[1]);
                x1 = std::max(x1, f[0] + f[2]); y1 = std::max(y1, f[1] + f[3]);
            }
            return (!res.footprints.empty()) ? static_cast<double>(x1 - x0) * (y1 - y0) : 1e18;
        };
        if (settings.synthKeepBest && maxAtt > 1) {
            // Parallel shrinking-box multi-start search. The attempts run in rounds of a
            // fixed size, whatever the number of cores: a round builds on the best layouts of
            // the rounds before it and the best is picked in attempt order. So the result
            // depends on the settings alone, not on which thread finishes first.
            // The first round makes the attempts of a normal layout, and the same ones with two
            // and three inserters an item (fewer machines), so the search never ends
            // with something worse than that (12 circuits/s: no tight attempt could be
            // routed, and the dense layout was three times the size of the normal one).
            // Later rounds place from scratch, tightly, or go on from the best layouts so
            // far: squeeze out a row or column, move a machine or two, route again. Nearly
            // every tight placement from scratch fails to route, a small change of one that
            // did route often does not.
            constexpr int kFirstRound = 24, kRound = 32, kLanes = 8;
            constexpr long long kPlacementSteps = 120000; // placing the machines, ~0.1 s, takes no search steps
            constexpr long long kMoveSteps = 6000;        // moving a few
            constexpr size_t kKeep = 9;
            struct Kept { double area; size_t ents; SynthPlacement at; };
            // One with an overfull belt lane never beats one without.
            bool bestLanesOk = false;
            std::vector<Kept> kept; // best first
            const int nThreads = std::min(kLanes, std::max(1, static_cast<int>(std::thread::hardware_concurrency())));
            int round = 0;
            bool longFirst = false; // the normal attempts once more, for as long as they take
            for (; doneAtt < maxAtt && work < workBudget; ++round) {
                const bool first = round == 0 || longFirst;
                const int n = std::min(round == 0 ? kFirstRound : longFirst ? kLanes : kRound, maxAtt - doneAtt);
                // Moves start from the best layout, the best of each machine count, or any kept.
                std::vector<size_t> heads;
                for (size_t i = 0; i < kept.size(); ++i)
                    if (std::none_of(heads.begin(), heads.end(), [&](size_t h) { return kept[h].at.pos.size() == kept[i].at.pos.size(); })) heads.push_back(i);
                std::vector<LayoutInfo> results(n);
                std::vector<SynthPlacement> places(n);
                std::vector<long long> used(n, 0);
                std::vector<char> lanesOk(n, 0);
                std::atomic<int> next{0};
                auto worker = [&]() {
                    for (int k = next.fetch_add(1); k < n; k = next.fetch_add(1)) {
                        const int att = doneAtt + k;
                        const double left = static_cast<double>(workBudget - work) / kSearchStepsPerSecond;
                        GlobalSettings sub = settings;
                        sub.synthTimeBudget = std::min(0.25, left); // those that route mostly take a tenth of it
                        const SynthPlacement* from = nullptr;
                        int attNo = att;
                        if (first) {
                            sub.synthKeepBest = false;
                            sub.synthInsPerItem = 1 + k / kLanes;
                            sub.synthTimeBudget = longFirst ? std::max(1.0, left) : std::min(0.25, left);
                            if (k < kLanes || longFirst) attNo = k % kLanes;
                            else { sub.synthPad = 2 + k % 3; sub.synthCells = k % 8 < 4; }
                        } else if (!kept.empty() && k % (round < 4 ? 4 : 16) != 0) {
                            from = &kept[k % 3 == 0 ? heads[static_cast<size_t>(k / 3 + round) % heads.size()] : k % 3 == 1 ? static_cast<size_t>(k / 3 + round) % kept.size() : 0].at;
                            // One that routes takes about as long as the last did.
                            sub.synthTimeBudget = std::min(sub.synthTimeBudget, (from->steps * 2 + 20000) / kSearchStepsPerSecond);
                        }
                        else {
                            sub.synthInsPerItem = 1 + (round + k / 8) % 3;
                            sub.synthCells = (round + k / 16) % 2 == 0;
                            if ((k / 4) % 2 == 0) { // loose: it routes far more often, and moves then squeeze it
                                sub.synthKeepBest = false;
                                sub.synthPad = 2 + (round + k / 8) % 4;
                            }
                        }
                        // Once there is a valid layout, squeeze further runs into a smaller box.
                        const int boxTarget = bestAtt >= 0 ? static_cast<int>(std::round(bestArea * (0.80 + 0.05 * (att / 48 % 5)))) : 0;
                        LayoutInfo res = synthLayoutCore(stages, machineSelections, sub, io, finish, attNo, &used[k], boxTarget, from, &places[k]);
                        if (std::getenv("FBPG_OPT_DEBUG")) {
                            std::ostringstream o;
                            o << "OPT " << att << " " << (from ? "move" : first ? "first" : "new") << " i" << (from ? from->insPerItem : sub.synthInsPerItem) << "p" << (from ? from->attempt : att) % 4 << " steps=" << used[k]
                              << " area=" << (res.layoutFallback ? 0 : static_cast<int>(evalArea(res))) << " best=" << static_cast<int>(bestAtt < 0 ? 0 : bestArea) << " why=" << (res.layoutFallback ? res.layoutBadge : "") << "\n";
                            std::cerr << o.str();
                        }
                        used[k] += from ? kMoveSteps : kPlacementSteps;
                        lanesOk[k] = places[k].laneOver <= 0.0;
                        if (res.error.empty() && !res.entities.empty() && res.overlaps == 0 && !res.layoutFallback &&
                            analyzeLoad(res, stages, *this).unreached.empty())
                            results[k] = std::move(res);
                    }
                };
                std::vector<std::thread> pool;
                for (int t = 0; t < std::min(nThreads, n); ++t) pool.emplace_back(worker);
                for (auto& th : pool) th.join();
                for (int k = 0; k < n; ++k) {
                    if (results[k].entities.empty()) continue;
                    const double area = evalArea(results[k]);
                    const size_t ents = results[k].entities.size();
                    const bool better = area < bestArea - 0.5 || (std::abs(area - bestArea) <= 0.5 && ents < bestEnts);
                    if ((lanesOk[k] != 0) != bestLanesOk ? lanesOk[k] != 0 : better) {
                        bestLanesOk = lanesOk[k] != 0;
                        bestArea = area;
                        bestEnts = ents;
                        bestRes = std::move(results[k]);
                        bestAtt = doneAtt + k;
                        if (synthDbg) std::cerr << "OPT best att=" << bestAtt << " round=" << round << " area=" << area << " ents=" << ents << " work=" << work / kSearchStepsPerSecond << "\n";
                    }
                    // Layouts of the same machines at the same size count once. An overfull
                    // lane makes one worth going on from only if it is a good deal smaller.
                    const double worth = places[k].laneOver > 0.0 ? area * 1.15 : area;
                    auto same = std::find_if(kept.begin(), kept.end(), [&](const Kept& o) {
                        return std::abs(o.area - worth) <= 0.5 && o.at.pos.size() == places[k].pos.size(); });
                    if (same != kept.end()) { if (ents <= same->ents) *same = {worth, ents, places[k]}; }
                    else kept.push_back({worth, ents, places[k]});
                }
                std::stable_sort(kept.begin(), kept.end(), [](const Kept& x, const Kept& y) { return x.area != y.area ? x.area < y.area : x.ents < y.ents; });
                if (kept.size() > kKeep) kept.resize(kKeep);
                longFirst = round == 0 && std::none_of(kept.begin(), kept.end(), [](const Kept& o) { return o.at.insPerItem == 1; });
                doneAtt += n;
                // As if eight ran at a time, whatever the number of cores.
                work += std::max(*std::max_element(used.begin(), used.end()), std::accumulate(used.begin(), used.end(), 0LL) / kLanes);
            }
            if (bestAtt >= 0) {
                bestRes.layoutBadge = "2D Optimized (" + std::to_string(std::min(doneAtt, maxAtt)) + " trials, #" + std::to_string(bestAtt + 1) + ")";
                return bestRes;
            }
        } else {
            // A whole line has only the dense layout to fall back on: keep trying for longer.
            const int tries = finish ? std::max(maxAtt, 16) : maxAtt;
            // The attempts count in their order: the first that works is taken (Optimize 2D: the
            // smallest). On cores that have nothing to do the next ones already run meanwhile,
            // with the same result as one by one.
            struct Try { LayoutInfo res; long long used = 0; bool ok = false, cut = false, lanesOk = true; };
            auto secondsLeft = [&]() { return std::max(1.0, static_cast<double>(workBudget - work) / kSearchStepsPerSecond); };
            auto run = [&](int att, double seconds, std::atomic<int>* won) {
                Try t;
                SynthPlacement at;
                GlobalSettings sub = settings;
                sub.synthTimeBudget = seconds;
                t.res = synthLayoutCore(stages, machineSelections, sub, io, finish, att, &t.used, 0, nullptr, &at, won);
                t.lanesOk = at.laneOver <= 0.0;
                // Every belt route must arrive, as the game pairs underground belts.
                t.ok = t.res.error.empty() && !t.res.entities.empty() && t.res.overlaps == 0 && !t.res.layoutFallback &&
                       analyzeLoad(t.res, stages, *this).unreached.empty();
                if (won) {
                    t.cut = won->load() < att;
                    for (int w = won->load(); t.ok && t.lanesOk && !settings.synthKeepBest && att < w && !won->compare_exchange_weak(w, att);) {}
                }
                return t;
            };
            std::optional<LayoutInfo> spare;
            for (int att = 0; att < tries && work < workBudget * 9 / 10;) {
                const int more = std::clamp(synthThreadLimit() / 2 - std::max(1, g_synthThreads.load()), 0, std::min(3, tries - att - 1));
                std::vector<Try> batch(1 + static_cast<size_t>(more));
                std::atomic<int> won{INT_MAX};
                const double seconds = secondsLeft();
                std::vector<std::thread> pool;
                for (int k = 1; k <= more; ++k)
                    pool.emplace_back([&, k] {
                        const SynthThread counted;
                        batch[k] = run(att + k, seconds, &won);
                    });
                batch[0] = run(att, seconds, &won);
                for (auto& th : pool) th.join();
                for (size_t k = 0; k < batch.size() && work < workBudget * 9 / 10; ++k, ++att) {
                    // One after the other this one would have had less effort left: where that matters, again.
                    const double left = secondsLeft();
                    if (k > 0 && (batch[k].cut || batch[k].used >= static_cast<long long>(left * kSearchStepsPerSecond))) batch[k] = run(att, left, nullptr);
                    work += batch[k].used;
                    if (!batch[k].ok) continue;
                    if (!settings.synthKeepBest) {
                        if (batch[k].lanesOk) return std::move(batch[k].res);
                        // More on a lane than it carries: only if no other attempt does better.
                        if (synthDbg) std::cerr << "SYNTH_LANE_OVER att=" << att << " " << stages.back().itemId << "\n";
                        if (!spare) spare = std::move(batch[k].res);
                        continue;
                    }
                    const double area = evalArea(batch[k].res);
                    if (area < bestArea - 0.5 || (std::abs(area - bestArea) <= 0.5 && batch[k].res.entities.size() < bestEnts)) {
                        bestArea = area;
                        bestEnts = batch[k].res.entities.size();
                        bestRes = std::move(batch[k].res);
                        bestAtt = att;
                    }
                }
            }
            if (spare) return std::move(*spare);
            if (bestAtt >= 0) {
                bestRes.layoutBadge = "2D Optimized (best of " + std::to_string(maxAtt) + ", #" + std::to_string(bestAtt + 1) + ")";
                return bestRes;
            }
        }
        if (!finish) return LayoutInfo{};
        GlobalSettings fb = settings;
        fb.layoutMode = 2;
        LayoutInfo fbInfo = fb.squareFold ? foldLayout(stages, machineSelections, fb)
                                          : layoutBest(stages, machineSelections, fb, nullptr, true);
        fbInfo.layoutFallback = true;
        fbInfo.layoutBadge = "Dense fallback (all attempts)";
        return fbInfo;
    }

    auto fallbackDense = [&](const char* why = "") -> LayoutInfo {
        if (synthDbg && why && *why) std::cerr << "SYNTH_FALLBACK(att=" << attempt << "): " << why << std::endl;
        LayoutInfo fail;
        fail.layoutFallback = true;
        fail.layoutBadge = why;
        return fail;
    };

    if (stages.empty()) return fallbackDense();
    // The attempt that decides machine counts and cells: they must match the placement to go on from.
    const int cfg = from ? from->attempt : attempt;
    const bool optimizing = from ? from->optimizing : settings.synthKeepBest;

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
    const std::string spaceBelt = spaceBeltName();
    if (m_data.contains("items") && m_data["items"].is_array()) {
        for (const auto& item : m_data["items"]) {
            if (!item.contains("belt") || !item["belt"].contains("speed")) continue;
            std::string name = stripPrefix(item.value("id", ""));
            double speed = item["belt"]["speed"].get<double>();
            if (name == defaultBelt) defaultBeltSpeed = speed;
            if (name.find("transport-belt") == std::string::npos) continue;
            if (space) {
                if ((spaceBelt.empty() || name != spaceBelt) && !(name == defaultBelt && canPlaceOn(name, Surface::Space))) continue;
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
    if (tiers.empty()) {
        if (space && !spaceBelt.empty()) {
            std::string ug = spaceBelt;
            size_t pos = ug.find("transport-belt");
            if (pos != std::string::npos) ug.replace(pos, std::string("transport-belt").size(), "underground-belt");
            int umax = ugMaxMap.count(ug) ? ugMaxMap[ug] : 5;
            tiers.push_back(SynthTier{spaceBelt, ug, getBeltSpeed(spaceBelt), umax});
        } else {
            tiers.push_back(SynthTier{"transport-belt", "underground-belt", 15.0, 5});
        }
    }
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
    const double longInsRate = inserterRate("long-handed-inserter");
    // The preferred inserter is the fastest the player can build: a feed too
    // fast for it gets more machines (below), never a faster inserter.
    auto bestInserterFor = [&](double, std::string& outName) -> double {
        outName = inserterName;
        return baseInsRate;
    };

    // Inserters a machine may use for one item. More of them mean fewer machines, but a
    // tighter fit round each: the optimize search tries 1 to 3 and keeps the smallest.
    const int kInsPerItem = std::max(1, from ? from->insPerItem : settings.synthInsPerItem);
    auto pinsFor = [&](double r) { return r <= 1e-6 ? 0 : std::max(1, static_cast<int>(std::ceil(r / baseInsRate - 1e-9))); };

    // ---- 1. Expand stages into individual 2D Macro instances -------------------
    // Producers a stage gets on top, so a cell (1c) leaves enough on belts; the
    // expansion runs again once when the cells ask for them.
    std::map<std::string, int> cellExtra;
    std::set<std::string> cellExtraAsked;
    const std::unordered_set<std::string> sharedBy = io ? io->sharedByProducts : sharedFluidByProducts(stages);
    const ProductionStage flareStage; // stands in for a stage: flare stacks belong to none
    const json flareRecipe = json::object();
expandStages:
    std::vector<Macro> macros;
    std::map<std::string, double> apartRate; // by-product net -> what flows into it
    std::vector<std::string> machineWarnings;
    std::unordered_set<std::string> producedItems;
    for (const auto& stage : stages) {
        auto rit = m_recipes.find(stage.recipeId);
        if (rit == m_recipes.end()) continue;
        const json& recipe = rit->second;

        MachineInfo mi;
        int count = computeStageMachines(stage, recipe, machineSelections, settings, mi);
        if (count <= 0) continue;
        {
            // One inserter per item and machine (the optimize search tries more, kInsPerItem):
            // when it cannot move a machine's share, add machines (each then runs slower)
            // until it can. A cap here left stages short in game (rocket fuel: 10 solid
            // fuel a craft).
            const double yield0 = netYield(recipe, stage.itemId);
            const double crafts = yield0 > 0 ? stage.targetRate / (yield0 * (1.0 + std::max(0.0, stage.productivityBonus))) : 0.0;
            double busiest = isFluid(stage.itemId) ? 0.0 : stage.targetRate;
            if (recipe.contains("in") && recipe["in"].is_object())
                for (auto el = recipe["in"].begin(); el != recipe["in"].end(); ++el)
                    if (!isFluid(el.key())) busiest = std::max(busiest, crafts * std::max(0.0, -netYield(recipe, el.key())));
            const int slots = kInsPerItem > 1 && std::min(mi.width, mi.height) >= 2.5 ? kInsPerItem : 1;
            const int need = static_cast<int>(std::ceil(busiest / (baseInsRate * slots) - 1e-9));
            if (need > count) {
                const int m = need;
                machineWarnings.push_back(getItemName(stage.itemId) + ": " + std::to_string(m) + " machines instead of " +
                                   std::to_string(count) + ", so their inserters keep up");
                count = m;
            }
        }
        if (auto ce = cellExtra.find(stage.recipeId); ce != cellExtra.end()) {
            machineWarnings.push_back(getItemName(stage.itemId) + ": " + std::to_string(ce->second) +
                                      " more machines, so the ones on belts keep up beside the direct feeds");
            count += ce->second;
        }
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
                return fallbackDense("no_fluid_port_data");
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
            const json* rpPins = nullptr; // recipe entry of fluid-ports.json (in/out order, in_box/out_box pins)
            if (m_fluidPorts.contains("recipes")) {
                const auto& R = m_fluidPorts["recipes"];
                const std::string base = stage.recipeId.size() > 4 && stage.recipeId.substr(stage.recipeId.size() - 4) == "-alt"
                                       ? stage.recipeId.substr(0, stage.recipeId.size() - 4) : std::string();
                if (R.contains(stage.recipeId)) rpPins = &R[stage.recipeId];
                else if (!base.empty() && R.contains(base)) rpPins = &R[base];
            }
            if (rpPins) {
                const auto& rp = *rpPins;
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
                auto fits = [&](size_t bi) {
                    std::string bt = (*boxesJson)[bi].value("type", "");
                    return isIn ? (bt == "input" || bt == "input-output") : (bt == "output" || bt == "input-output");
                };
                // Recipes may pin a fluid to the n-th input (output) box; the game's own
                // per-recipe boxes already carry the right order.
                const char* pinKey = isIn ? "in_box" : "out_box";
                const json* pins = !fromRecipeBoxes && rpPins && rpPins->contains(pinKey) ? &(*rpPins)[pinKey] : nullptr;
                if (pins) {
                    for (auto it = pins->begin(); it != pins->end(); ++it) {
                        int want = it.value().get<int>(), seen = 0;
                        for (size_t bi = 0; bi < boxesJson->size(); ++bi) {
                            if (!fits(bi) || ++seen != want) continue;
                            if (parsedBoxes[bi].used) return false;
                            parsedBoxes[bi].used = true;
                            parsedBoxes[bi].fluid = "fluid-" + it.key();
                            parsedBoxes[bi].isInput = isIn;
                            break;
                        }
                    }
                }
                for (const auto& fl : flist) {
                    std::string bare = stripPrefix(fl);
                    if (pins && pins->contains(bare)) continue;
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
            if (!assignSide(inFluids, true) || !assignSide(outFluids, false)) return fallbackDense("fluid_box_assign");
            for (auto& box : parsedBoxes) {
                if (!box.used || box.isInput || box.fluid == stage.itemId || sharedBy.count(box.fluid)) continue;
                const double made = stageProduction(stage, box.fluid);
                if (made <= 0.0) continue; // the machine hands back less than it takes: there is always room for it
                box.fluid += kApart;
                apartRate[box.fluid] += made;
            }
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
    if (macros.empty()) return fallbackDense("no_macros");

    // Flare stacks burn the by-products that keep apart. They are placed and piped like
    // machines; past kMaxFlares (or with none for the fluid) a labelled pipe leads out.
    constexpr int kMaxFlares = 12;
    std::set<std::string> apartOutlets;
    for (const auto& [net, rate] : apartRate) {
        const std::string fluid = fluidOf(net);
        const auto [name, each] = flareFor(fluid, settings.surface);
        const int n = name.empty() ? 0 : std::max(1, static_cast<int>(std::ceil(rate / each - 1e-9)));
        if (n < 1 || n > kMaxFlares) {
            apartOutlets.insert(net);
            char buf[160];
            snprintf(buf, sizeof(buf), "%s %.1f/s is not used here: use, store or burn it, or its machines stop", getItemName(fluid).c_str(), rate);
            machineWarnings.push_back(buf);
            continue;
        }
        Macro m;
        m.stage = &flareStage;
        m.recipe = &flareRecipe;
        if (!getMachineInfo("item-" + name, m.machine)) return fallbackDense("no_flare_data");
        m.machine.moduleSlots = 0; // no beacon is placed for its sake
        m.w = std::max(1, static_cast<int>(std::ceil(m.machine.width)));
        m.h = std::max(1, static_cast<int>(std::ceil(m.machine.height)));
        m.hasFluids = true;
        for (const auto& bj : m_fluidPorts["machines"][name]["boxes"]) {
            Macro::Box box;
            for (const auto& cj : bj["conns"]) box.conns.push_back({cj[0].get<double>(), cj[1].get<double>(), cj[2].get<int>()});
            box.fluid = net;
            box.isInput = box.used = true;
            m.fluidBoxes.push_back(std::move(box));
        }
        if (static_cast<int>(macros.size()) + n > kMaxSynthMachines) return fallbackDense("max_machines");
        for (int k = 0; k < n; ++k) {
            m.id = static_cast<int>(macros.size());
            macros.push_back(m);
        }
    }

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
        for (const auto& box : macros[i].fluidBoxes) { // flare stacks stay near what they burn
            if (!box.used || !apartRate.count(box.fluid)) continue;
            SaNet& net = saNetMap[box.fluid];
            net.item = box.fluid;
            (box.isInput ? net.cons : net.prods).push_back(i);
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
        ioPinCount[i] = pinsFor(macros[i].outRate);
        for (const auto& [in, r] : macros[i].inRate) ioPinCount[i] += std::max(1, pinsFor(r));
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

    // Most a producer can put on a belt: its machine at full speed, through its inserters.
    auto producerMax = [&](int i) {
        const ProductionStage& st = *macros[i].stage;
        double cap = st.machinesExact > 1e-9 ? st.targetRate / st.machinesExact : macros[i].outRate;
        cap = std::min(cap, baseInsRate * kInsPerItem);
        // Each input arrives through as many: a furnace's ore inserter
        // (20 ore a 15 plates) limits it before its plate inserter does.
        for (const auto& [in, r] : macros[i].inRate)
            if (r > 1e-9) cap = std::min(cap, baseInsRate * kInsPerItem * macros[i].outRate / r);
        return std::max(macros[i].outRate, cap);
    };
    // ---- 1c. Cells: producers and consumers of an item chained in a row ---------
    // P C P C ...: neighbours sit one tile apart and inserters hand the item
    // straight from producer to consumer, no belt. A consumer may take from both
    // its neighbours; a producer gives only to its neighbours (a belt inserter on it
    // would race them), so its spare output is written off. A cell is linked whole
    // or not at all: no consumer gets the item from a link and a belt at once.
    // A machine with fluid connections joins only in an orientation that keeps
    // every fluid box it uses reachable from the north or south: the row's link
    // sides (east, west) stay free of ports.
    // Rows of several stages: a row for one item may continue from an end
    // machine of an existing row that makes or uses that item (cable -> circuit).
    struct CellLink { int p, c; double flow; std::string item; };
    struct CellRole { int m; std::string item; }; // m takes or gives item only through links
    struct Cell { std::vector<int> members; std::vector<int> offX; std::vector<CellLink> links; std::vector<CellRole> roles; int w = 0, h = 0; };
    const int kMaxRowMembers = 5; // measured: 5 beats 8, 12 and 20 on footprint
    std::vector<Cell> cells;
    std::vector<int> cellOf(N, -1);
    // Machines whose belts need the room all round them. Lines the usual attempts could
    // not lay out count those with 6 items too.
    auto crowded = [&](const Macro& m) { return m.inRate.size() > (cfg >= 8 ? 5 : 6); };
    // Every used fluid box has a connection facing north or south in this orientation.
    auto nsOrient = [&](const Macro& m, int d, bool mir) {
        for (const auto& box : m.fluidBoxes) {
            if (!box.used) continue;
            bool any = false;
            for (const auto& c : box.conns) {
                int cd = c.dir;
                if (mir && (cd == Direction::East || cd == Direction::West)) cd = (cd + 8) % 16;
                cd = (cd + 4 * (d / 4)) % 16;
                any = any || cd == Direction::North || cd == Direction::South;
            }
            if (!any) return false;
        }
        return true;
    };
    auto rowOk = [&](int i) {
        const Macro& m = macros[i];
        if (crowded(m)) return false; // neighbours would take two of its four sides
        if (!m.hasFluids) return true;
        for (int d : {0, 4, 8, 12}) {
            if (m.w != m.h && (d == 4 || d == 12)) continue;
            for (bool mir : {false, true}) if (nsOrient(m, d, mir)) return true;
        }
        return false;
    };
    const bool useCells = from ? from->cells : settings.synthCells;
    if (useCells) {
        // From the product back to the raw items: linking an item's producers shifts load
        // between them (one gives only what its neighbours take, those on belts make up the
        // rest), and with it what each of them needs of its own ingredients.
        std::vector<std::string> itemOrder;
        for (size_t s = stages.size(); s-- > 0;)
            if (!isFluid(stages[s].itemId) && std::find(itemOrder.begin(), itemOrder.end(), stages[s].itemId) == itemOrder.end())
                itemOrder.push_back(stages[s].itemId);
        for (const std::string& item : itemOrder) {
            std::vector<int> prods, allCons, makers;
            double totOut = 0.0, totIn = 0.0, totMax = 0.0;
            for (int i = 0; i < N; ++i) {
                if (macros[i].stage->itemId == item && macros[i].outRate > 1e-6) {
                    totOut += macros[i].outRate;
                    totMax += producerMax(i);
                    makers.push_back(i);
                    if (rowOk(i)) prods.push_back(i);
                }
                const auto in = macros[i].inRate.find(item);
                if (in == macros[i].inRate.end() || in->second <= 1e-6) continue;
                totIn += in->second;
                if (rowOk(i)) allCons.push_back(i);
            }
            if (prods.empty() || allCons.empty()) continue;
            const double pr = macros[prods[0]].outRate;
            prods.erase(std::remove_if(prods.begin(), prods.end(), [&](int m) {
                return std::abs(macros[m].outRate - pr) > 1e-6 * std::max(1.0, pr); }), prods.end());
            // What the producers make beyond this block's consumers leaves it (an
            // export or the product): the producers left on belts carry that too,
            // each up to its machine and its one inserter.
            const double pMax = producerMax(prods[0]);
            double restOut = totMax, restIn = std::max(totIn, totOut);
            // Steps that take the item at different rates (stone tablets, steel
            // furnaces) need chains of their own.
            std::vector<std::vector<int>> classes;
            for (int c : allCons) {
                const double r = macros[c].inRate.at(item);
                auto cl = std::find_if(classes.begin(), classes.end(), [&](const std::vector<int>& k) {
                    return std::abs(macros[k[0]].inRate.at(item) - r) <= 1e-6 * std::max(1.0, r); });
                if (cl == classes.end()) classes.push_back({c});
                else cl->push_back(c);
            }
            for (const auto& conss : classes) {
            const double cr = macros[conss[0]].inRate.at(item);
            // Best chain shape: all consumers covered, least spare output.
            struct Shape { std::vector<bool> isP; std::vector<CellLink> links; double waste = 1e18; int a = 0, b = 0; };
            Shape best;
            for (int a = 1; a <= 3; ++a)
                for (int b = 1; b <= 3; ++b) {
                    if (std::abs(a - b) > 1) continue;
                    std::vector<bool> isP;
                    bool nextP = a >= b;
                    for (int k = 0; k < a + b; ++k) { isP.push_back(nextP); nextP = !nextP; }
                    std::vector<double> need(isP.size(), 0.0);
                    for (size_t k = 0; k < isP.size(); ++k) if (!isP[k]) need[k] = cr;
                    std::vector<CellLink> links; // p, c as positions in the chain
                    for (size_t k = 0; k < isP.size(); ++k) {
                        if (!isP[k]) continue;
                        double left = pr;
                        for (int nb : {static_cast<int>(k) - 1, static_cast<int>(k) + 1}) {
                            if (nb < 0 || nb >= static_cast<int>(isP.size()) || left <= 1e-12) continue;
                            const double f = std::min(left, need[nb]);
                            if (f <= 1e-12) continue;
                            need[nb] -= f; left -= f;
                            links.push_back({static_cast<int>(k), nb, f});
                        }
                    }
                    bool ok = true;
                    for (double n : need) ok = ok && n <= 1e-9;
                    for (const auto& l : links) // the inserters a link needs must fit beside the two machines
                        ok = ok && std::ceil(l.flow / baseInsRate - 1e-9) <= std::min(macros[prods[0]].h, macros[conss[0]].h);
                    if (!ok) continue;
                    const double waste = (a * pr - b * cr) / (a * pr);
                    if (waste < best.waste - 1e-9 || (std::abs(waste - best.waste) <= 1e-9 && a + b < best.a + best.b))
                        best = {isP, links, waste, a, b};
                }
            if (best.a == 0) continue;
            size_t ip = 0, ic = 0;
            // Can row machine m take this chain's role (P or C) for the item?
            auto fits = [&](int m, bool isP) {
                for (const auto& r : cells[cellOf[m]].roles) if (r.m == m && r.item == item) return false;
                if (isP) return macros[m].stage->itemId == item && std::abs(macros[m].outRate - pr) <= 1e-6 * std::max(1.0, pr);
                auto it = macros[m].inRate.find(item);
                return it != macros[m].inRate.end() && std::abs(it->second - cr) <= 1e-6 * std::max(1.0, cr);
            };
            while (true) {
                // Continue an existing row where one of its end machines fits.
                int attRow = -1;
                bool atEnd = false;
                for (int r = 0; r < static_cast<int>(cells.size()) && attRow < 0; ++r) {
                    if (static_cast<int>(cells[r].members.size() + best.isP.size()) - 1 > kMaxRowMembers) continue;
                    if (fits(cells[r].members.back(), best.isP.front())) { attRow = r; atEnd = true; }
                    else if (fits(cells[r].members.front(), best.isP.back())) { attRow = r; atEnd = false; }
                }
                const int attM = attRow < 0 ? -1 : (atEnd ? cells[attRow].members.back() : cells[attRow].members.front());
                const bool attP = attRow >= 0 && (atEnd ? best.isP.front() : best.isP.back());
                const int needP = best.a - (attRow >= 0 && attP ? 1 : 0), needC = best.b - (attRow >= 0 && !attP ? 1 : 0);
                while (ip < prods.size() && cellOf[prods[ip]] >= 0) ++ip;
                while (ic < conss.size() && cellOf[conss[ic]] >= 0) ++ic;
                std::vector<int> fp, fc;
                for (size_t k = ip; k < prods.size() && static_cast<int>(fp.size()) < needP; ++k) if (cellOf[prods[k]] < 0) fp.push_back(prods[k]);
                for (size_t k = ic; k < conss.size() && static_cast<int>(fc.size()) < needC; ++k)
                    if (cellOf[conss[k]] < 0 && std::find(fp.begin(), fp.end(), conss[k]) == fp.end()) fc.push_back(conss[k]);
                if (static_cast<int>(fp.size()) < needP || static_cast<int>(fc.size()) < needC) break;
                // The machines left on belts must still cover the rest.
                if (restOut - best.a * pMax + 1e-6 < restIn - best.b * cr) {
                    if (synthDbg) std::cerr << "CELL_STOP " << item << " cells=" << cells.size() << " restOut=" << restOut << " pMax=" << pMax
                                            << " a=" << best.a << " restIn=" << restIn << " b=" << best.b << "\n";
                    // A cell is worth a producer more on the belts (its direct feeds
                    // save their belts); asked once per item.
                    const std::string& rid = macros[prods[0]].stage->recipeId;
                    if (cellExtraAsked.insert(rid).second) {
                        const double deficit = (restIn - best.b * cr) - (restOut - best.a * pMax);
                        cellExtra[rid] += static_cast<int>(std::ceil(deficit / pMax - 1e-9));
                        goto expandStages;
                    }
                    break;
                }
                // The chain in order, the attached machine at its end.
                std::vector<int> chain;
                size_t kp = 0, kc = 0;
                for (size_t k = 0; k < best.isP.size(); ++k) {
                    const bool isAtt = attRow >= 0 && (atEnd ? k == 0 : k + 1 == best.isP.size());
                    chain.push_back(isAtt ? attM : (best.isP[k] ? fp[kp++] : fc[kc++]));
                }
                const int ci = attRow >= 0 ? attRow : static_cast<int>(cells.size());
                if (attRow < 0) cells.emplace_back();
                Cell& cell = cells[ci];
                std::vector<int> fresh;
                for (int mi : chain) if (mi != attM) fresh.push_back(mi);
                if (attRow < 0 || atEnd) {
                    int x = cell.members.empty() ? 0 : cell.w + 1;
                    for (int mi : fresh) { cell.members.push_back(mi); cell.offX.push_back(x); x += macros[mi].w + 1; }
                    cell.w = x - 1;
                } else {
                    int pre = 0;
                    for (int mi : fresh) pre += macros[mi].w + 1;
                    for (int& o : cell.offX) o += pre;
                    std::vector<int> mem, off;
                    int x = 0;
                    for (int mi : fresh) { mem.push_back(mi); off.push_back(x); x += macros[mi].w + 1; }
                    mem.insert(mem.end(), cell.members.begin(), cell.members.end());
                    off.insert(off.end(), cell.offX.begin(), cell.offX.end());
                    cell.members = std::move(mem); cell.offX = std::move(off);
                    cell.w += pre;
                }
                for (int mi : fresh) { cell.h = std::max(cell.h, macros[mi].h); cellOf[mi] = ci; }
                for (const auto& l : best.links) cell.links.push_back({chain[l.p], chain[l.c], l.flow, item});
                for (int mi : chain) cell.roles.push_back({mi, item});
                restOut -= best.a * pMax; restIn -= best.b * cr;
            }
            }
            // What each producer really makes now.
            std::map<int, double> gives;
            double linked = 0.0;
            for (const Cell& cell : cells)
                for (const auto& l : cell.links)
                    if (l.item == item) { gives[l.p] += l.flow; linked += l.flow; }
            if (gives.empty()) continue;
            const double rest = std::max(0.0, std::max(totIn, totOut) - linked);
            for (int m : makers) {
                const auto g = gives.find(m);
                const double now = g != gives.end() ? g->second : rest / static_cast<double>(makers.size() - gives.size());
                const double f = now / macros[m].outRate;
                macros[m].outRate = macros[m].remOut = now;
                for (auto& [in, r] : macros[m].inRate) r *= f;
                for (auto& [in, r] : macros[m].remIn) r *= f;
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
    // Packing modes vary by attempt:
    //   attempt == 0: reliable classic 2D (basePad=2, no tightBox) for instant GUI
    //   padMode 1:    ultra-tight horizontal strips (basePad=1 for N<=50, cross-stage H touch, tightBox)
    //   padMode 2:    ultra-tight vertical columns  (basePad=1 for N<=50, cross-stage V touch, tightBox)
    //   padMode 3:    free-form zero-pad (non-fluid machines may touch on X or Y, pad=0, tightBox)
    //   padMode 0 (att>=4): classic/spacious fallback (basePad=3 for N>40 else 2, margin=10)
    // Only the optimize search (synthKeepBest) uses the tight modes: it makes many attempts
    // and keeps the smallest, so failed ones cost nothing. A normal layout has three
    // attempts and needs the room to route them.
    const int padMode = optimizing ? cfg % 4 : 0;
    const bool freeZeroPad = (padMode == 3 && !io);
    const bool allowTouchH = (padMode == 1);
    const bool allowTouchV = (padMode == 2);
    const bool allowRowTouch = (freeZeroPad || allowTouchH || allowTouchV);
    const bool tightBox = (!io && (padMode == 1 || padMode == 2 || padMode == 3));
    const int basePad = settings.synthPad > 0 ? settings.synthPad : !optimizing ? ((attempt % 4 == 2 || N > 40) ? 3 : 2)
                        : (padMode != 0 && N <= 50) ? 1 : ((padMode == 0 && attempt >= 4 && N > 40) ? 3 : 2);
    auto validPlacement = [&](int idx, int nx, int ny) {
        const Macro& a = macros[idx];
        for (const auto& pb : pinnedBeacons) {
            if (rectsOverlap(nx, ny, a.w, a.h, pb.x, pb.y, pb.w, pb.h, 1)) return false;
        }
        for (int j = 0; j < N; ++j) {
            if (j == idx || (cellOf[idx] >= 0 && cellOf[j] == cellOf[idx])) continue;
            const Macro& b = macros[j];
            if (freeZeroPad && !a.hasFluids && !b.hasFluids && cellOf[idx] < 0 && cellOf[j] < 0) {
                if (rectsOverlap(nx, ny, a.w, a.h, b.x, b.y, b.w, b.h, 0)) return false;
                continue;
            }
            // Non-fluid machines may touch side-by-side in a horizontal row (padMode 3)
            // or stacked in a vertical column (padMode 2), keeping perpendicular faces open.
            if (allowTouchH && !a.hasFluids && !b.hasFluids &&
                cellOf[idx] < 0 && cellOf[j] < 0 && ny == b.y && a.h == b.h &&
                (nx + a.w == b.x || b.x + b.w == nx)) {
                continue;
            }
            if (allowTouchV && !a.hasFluids && !b.hasFluids &&
                cellOf[idx] < 0 && cellOf[j] < 0 && nx == b.x && a.w == b.w &&
                (ny + a.h == b.y || b.y + b.h == ny)) {
                continue;
            }
            // Direct-insertion pairs may sit 1 tile apart; unrelated machines keep basePad.
            const bool closePairs = optimizing ? !(padMode == 0 && attempt >= 4) : attempt % 4 != 2;
            int pad = (closePairs && pairedSet[idx].count(j)) ? 1 : basePad;
            // Belts end two and three tiles off a crowded machine and have to pass each other.
            if (crowded(a) || crowded(b)) pad = std::max(pad, crowded(a) && crowded(b) ? 8 : 5);
            if (rectsOverlap(nx, ny, a.w, a.h, b.x, b.y, b.w, b.h, pad)) return false;
        }
        return true;
    };
    // A cell moves as one: its members keep their offsets from the first one.
    auto validCell = [&](int ci, int nx, int ny) {
        const Cell& c = cells[ci];
        for (size_t k = 0; k < c.members.size(); ++k)
            if (!validPlacement(c.members[k], nx + c.offX[k], ny)) return false;
        return true;
    };
    auto placeCell = [&](int ci, int nx, int ny) {
        const Cell& c = cells[ci];
        for (size_t k = 0; k < c.members.size(); ++k) { macros[c.members[k]].x = nx + c.offX[k]; macros[c.members[k]].y = ny; }
    };

    if (!from) {
        // Wrap by width, aiming at a square: a row counts with its full length.
        double unitArea = 0.0;
        for (int i = 0; i < N; ++i) {
            const int ci = cellOf[i];
            if (ci >= 0 && cells[ci].members[0] != i) continue;
            const int w = ci >= 0 ? cells[ci].w : macros[i].w, h = ci >= 0 ? cells[ci].h : macros[i].h;
            unitArea += static_cast<double>(w + 2) * (h + 2);
        }
        const int wrapW = static_cast<int>(std::ceil(std::sqrt(unitArea)));
        int curX = 0, curY = 0, rowH = 0;
        for (auto& m : macros) { m.x = -100000; m.y = -100000; } // not placed yet: out of the way
        for (int i = 0; i < N; ++i) {
            const int ci = cellOf[i];
            if (ci >= 0 && cells[ci].members[0] != i) continue; // placed with its cell
            const int w = ci >= 0 ? cells[ci].w : macros[i].w, h = ci >= 0 ? cells[ci].h : macros[i].h;
            // Find first non-overlapping spot starting from grid cursor.
            int tx = curX, ty = curY;
            while (ci >= 0 ? !validCell(ci, tx, ty) : !validPlacement(i, tx, ty)) { tx += w + 2; }
            if (ci >= 0) placeCell(ci, tx, ty);
            else { macros[i].x = tx; macros[i].y = ty; }
            curX = tx + w + 2;
            rowH = std::max(rowH, h);
            if (curX >= wrapW) {
                curX = 0;
                curY += rowH + 2;
                rowH = 0;
            }
        }
    }

    // Precompute same-stage sibling lists for tight row-packing moves.
    std::vector<std::vector<int>> sameStageSiblings(N);
    for (int i = 0; i < N; ++i) {
        if (macros[i].hasFluids || cellOf[i] >= 0) continue;
        for (int j = 0; j < N; ++j) {
            if (i != j && !macros[j].hasFluids && cellOf[j] < 0 && macros[i].stage == macros[j].stage)
                sameStageSiblings[i].push_back(j);
        }
    }
    int targetW = 0, targetH = 0;
    if (targetBoxArea > 0) {
        static constexpr double kAspects[4] = {1.0, 1.18, 0.85, 1.32};
        double asp = kAspects[(attempt / 4) % 4];
        // Subtract ~3 tiles per side for perimeter belts/ports to get machine-box target.
        double machArea = std::max(36.0, targetBoxArea * 0.68);
        targetW = std::max(6, static_cast<int>(std::round(std::sqrt(machArea * asp))));
        targetH = std::max(6, static_cast<int>(std::round(std::sqrt(machArea / asp))));
    }

    const double areaWeight = optimizing ? 1.35 : 1.2, wireWeight = optimizing ? 2.2 : 2.5;
    auto evalEnergy = [&]() {
        int x0 = INT_MAX, y0 = INT_MAX, x1 = INT_MIN, y1 = INT_MIN;
        for (const auto& m : macros) {
            x0 = std::min(x0, m.x); y0 = std::min(y0, m.y);
            x1 = std::max(x1, m.x + m.w); y1 = std::max(y1, m.y + m.h);
        }
        const int bw = x1 - x0, bh = y1 - y0;
        double area = static_cast<double>(bw) * bh;
        double boxPen = 0.0;
        if (targetW > 0 && targetH > 0) {
            if (bw > targetW) boxPen += 12.0 * (bw - targetW) * bh;
            if (bh > targetH) boxPen += 12.0 * (bh - targetH) * bw;
        }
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
        // Bonus for same-stage touching pairs (shared straight belt, zero turns).
        int rowTouchPairs = 0;
        if (allowRowTouch) {
            for (int i = 0; i < N; ++i) {
                for (int j : sameStageSiblings[i]) {
                    if (j <= i) continue;
                    if ((freeZeroPad || allowTouchH) && macros[i].y == macros[j].y &&
                        (macros[i].x + macros[i].w == macros[j].x || macros[j].x + macros[j].w == macros[i].x))
                        ++rowTouchPairs;
                    else if ((freeZeroPad || allowTouchV) && macros[i].x == macros[j].x &&
                        (macros[i].y + macros[i].h == macros[j].y || macros[j].y + macros[j].h == macros[i].y))
                        ++rowTouchPairs;
                }
            }
        }
        // In freeZeroPad mode, ensure every machine keeps enough open perimeter tiles for its inserters.
        double pinAccessPen = 0.0;
        if (freeZeroPad) {
            for (int i = 0; i < N; ++i) {
                const Macro& m = macros[i];
                int openTiles = 2 * (m.w + m.h);
                for (int j = 0; j < N; ++j) {
                    if (j == i) continue;
                    const Macro& b = macros[j];
                    if (b.x + b.w == m.x || m.x + m.w == b.x)
                        openTiles -= std::max(0, std::min(m.y + m.h, b.y + b.h) - std::max(m.y, b.y));
                    if (b.y + b.h == m.y || m.y + m.h == b.y)
                        openTiles -= std::max(0, std::min(m.x + m.w, b.x + b.w) - std::max(m.x, b.x));
                }
                int reqPins = static_cast<int>(m.inRate.size()) + 2;
                if (openTiles < reqPins) pinAccessPen += 250.0 * (reqPins - openTiles);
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
        return areaWeight * area + boxPen + pinAccessPen + wireWeight * hpwl - 45.0 * directPairs - 22.0 * rowTouchPairs + beaconPen;
    };

    std::mt19937_64 rng(0xFB042026ULL + static_cast<uint64_t>(attempt + settings.synthSeedOffset * 3) * 0x9E3779B97F4A7C15ULL);
    if (!from) {
        double curE = evalEnergy();
        std::vector<std::pair<int, int>> bestPos(N);
        for (int i = 0; i < N; ++i) bestPos[i] = {macros[i].x, macros[i].y};
        double bestE = curE;

        const int iters = std::min(50000, std::max(4000, 2000 * N));
        const double T0 = 60.0, T1 = 0.08;

        for (int it = 0; it < iters; ++it) {
            double frac = static_cast<double>(it) / iters;
            double T = T0 * std::pow(T1 / T0, frac);

            int moveType = static_cast<int>(rng() % 10);
            if (moveType < 2 && N >= 2) {
                // Swap two same-sized machines.
                int a = static_cast<int>(rng() % N);
                int b = static_cast<int>(rng() % N);
                if (a == b || macros[a].w != macros[b].w || macros[a].h != macros[b].h || cellOf[a] >= 0 || cellOf[b] >= 0) continue;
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
            } else if (allowRowTouch && moveType == 2) {
                // Pull-row-touch move: snap a non-fluid machine cheek-to-cheek with a same-stage sibling.
                int i = static_cast<int>(rng() % N);
                if (sameStageSiblings[i].empty()) continue;
                int j = sameStageSiblings[i][rng() % sameStageSiblings[i].size()];
                int nx = macros[j].x, ny = macros[j].y;
                bool horiz = freeZeroPad ? ((rng() & 1) != 0) : allowTouchH;
                if (horiz) nx = (rng() & 1) ? (macros[j].x + macros[j].w) : (macros[j].x - macros[i].w);
                else ny = (rng() & 1) ? (macros[j].y + macros[j].h) : (macros[j].y - macros[i].h);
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
            } else if (moveType < 5) {
                // Pull-adjacent move: snap a producer 1 tile next to one of its consumers.
                int p = static_cast<int>(rng() % N);
                if (prodToCons[p].empty() || cellOf[p] >= 0) continue;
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
                if (cellOf[i] >= 0) { // the whole cell
                    const int ci = cellOf[i], lead = cells[ci].members[0];
                    const int ox = macros[lead].x, oy = macros[lead].y;
                    if (!validCell(ci, ox + dx, oy + dy)) continue;
                    placeCell(ci, ox + dx, oy + dy);
                    double nE = evalEnergy();
                    double dE = nE - curE;
                    if (dE <= 0.0 || std::uniform_real_distribution<double>(0.0, 1.0)(rng) < std::exp(-dE / T)) {
                        curE = nE;
                        if (curE < bestE) {
                            bestE = curE;
                            for (int k = 0; k < N; ++k) bestPos[k] = {macros[k].x, macros[k].y};
                        }
                    } else {
                        placeCell(ci, ox, oy);
                    }
                    continue;
                }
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

    // Going on from a routed placement: a small change of it, in a box no larger.
    int boxL = 0, boxT = 0, boxR = 0, boxB = 0;
    if (from) {
        if (static_cast<int>(from->pos.size()) != N || !pinnedBeacons.empty()) return fallbackDense("other_machines");
        for (int i = 0; i < N; ++i) { macros[i].x = from->pos[i].first; macros[i].y = from->pos[i].second; }
        auto extent = [&](bool horiz) {
            int lo = INT_MAX, hi = INT_MIN;
            for (const auto& m : macros) { lo = std::min(lo, horiz ? m.x : m.y); hi = std::max(hi, horiz ? m.x + m.w : m.y + m.h); }
            return hi - lo;
        };
        const int w0 = extent(true), h0 = extent(false);
        boxL = from->left; boxT = from->top; boxR = from->right; boxB = from->bottom;
        auto rnd = [&](int n) { return static_cast<int>(rng() % static_cast<uint64_t>(n)); };
        auto fits = [&]() {
            for (int i = 0; i < N; ++i)
                for (int j = i + 1; j < N; ++j) {
                    const Macro& a = macros[i], & b = macros[j];
                    const bool sameCell = cellOf[i] >= 0 && cellOf[i] == cellOf[j];
                    int pad = sameCell || (!a.hasFluids && !b.hasFluids) ? 0 : 1;
                    if (!sameCell && (crowded(a) || crowded(b))) pad = 3;
                    if (rectsOverlap(a.x, a.y, a.w, a.h, b.x, b.y, b.w, b.h, pad)) return false;
                }
            return extent(true) <= w0 && extent(false) <= h0;
        };
        auto unitX = [&](int i) { return cellOf[i] >= 0 ? macros[cells[cellOf[i]].members[0]].x : macros[i].x; };
        auto shift = [&](int i, int dx, int dy) { // with its cell
            if (cellOf[i] < 0) { macros[i].x += dx; macros[i].y += dy; return; }
            for (int m : cells[cellOf[i]].members) { macros[m].x += dx; macros[m].y += dy; }
        };
        auto tryMove = [&](auto&& move) {
            std::vector<std::pair<int, int>> was(N);
            for (int i = 0; i < N; ++i) was[i] = {macros[i].x, macros[i].y};
            for (int t = 0; t < 40; ++t) {
                move();
                if (fits()) return true;
                for (int i = 0; i < N; ++i) { macros[i].x = was[i].first; macros[i].y = was[i].second; }
            }
            return false;
        };
        auto squeeze = [&]() { // everything past a line one tile closer
            const bool horiz = rnd(2) == 0;
            const int at = 1 + rnd(std::max(1, (horiz ? w0 : h0) - 1));
            for (int i = 0; i < N; ++i) {
                if (horiz ? unitX(i) >= at : macros[i].y >= at) { if (horiz) macros[i].x -= 1; else macros[i].y -= 1; }
            }
        };
        auto moveOne = [&]() {
            const int i = rnd(N), j = rnd(N);
            const int kind = rnd(3);
            if (kind == 0 && i != j && cellOf[i] < 0 && cellOf[j] < 0 && macros[i].w == macros[j].w && macros[i].h == macros[j].h) {
                std::swap(macros[i].x, macros[j].x);
                std::swap(macros[i].y, macros[j].y);
            } else if (kind == 1 && cellOf[i] < 0) { // anywhere
                macros[i].x = rnd(std::max(1, w0 - macros[i].w + 1));
                macros[i].y = rnd(std::max(1, h0 - macros[i].h + 1));
            } else {
                const int step = 1 + rnd(3);
                const int d = kDirs[rnd(4)];
                shift(i, step * dxOf(d), step * dyOf(d));
            }
        };
        const int op = rnd(10);
        if (op < 4) { const int k = 1 + (rnd(3) == 0 ? rnd(4) : 0); for (int t = 0; t < k; ++t) tryMove(squeeze); }
        else if (op < 7) { tryMove(moveOne); if (rnd(2)) tryMove(squeeze); }
        else if (op < 9) { const int k = 1 + rnd(3); for (int t = 0; t < k; ++t) tryMove(moveOne); }
        if (extent(true) == w0 && extent(false) == h0 && rnd(3) != 0) { // the same machine box: less round it
            int* side[4] = {&boxL, &boxT, &boxR, &boxB};
            for (int t = 0, s = rnd(4); t < 4; ++t, s = (s + 1) % 4)
                if (*side[s] > (s == 0 ? 2 : 0)) { --*side[s]; break; }
        }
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

    // ---- 2c. Machine orientation ------------------------------------------------
    // Rotating or mirroring a machine moves its fluid connections (measured in
    // game: mirror flips x, East <-> West, then the rotation applies). Pick, per
    // machine with fluids, the orientation whose connections are free, keep
    // apart from other fluids and lie closest to the same fluid's other machines.
    auto connTarget = [&](const Macro& m, const Macro::BoxConn& c, int dir, bool mir, int& tx, int& ty, int& cd) {
        double cx = c.cx, cy = c.cy;
        cd = c.dir;
        if (mir) { cx = -cx; if (cd == Direction::East || cd == Direction::West) cd = (cd + 8) % 16; }
        for (int r = 0; r < dir / 4; ++r) { double t = cx; cx = -cy; cy = t; cd = (cd + 4) % 16; }
        tx = static_cast<int>(std::floor(m.x + m.w / 2.0 + cx)) + dxOf(cd);
        ty = static_cast<int>(std::floor(m.y + m.h / 2.0 + cy)) + dyOf(cd);
    };
    {
        std::set<std::pair<int, int>> solid;
        for (const auto& m : macros)
            for (int dx = 0; dx < m.w; ++dx)
                for (int dy = 0; dy < m.h; ++dy) solid.insert({m.x + dx, m.y + dy});
        for (const auto& pb : activeBeacons)
            for (int dx = 0; dx < pb.w; ++dx)
                for (int dy = 0; dy < pb.h; ++dy) solid.insert({pb.x + dx, pb.y + dy});
        std::vector<int> fluidMacros;
        for (int i = 0; i < N; ++i) if (macros[i].hasFluids) fluidMacros.push_back(i);
        // Cost of the current orientations: blocked boxes, foreign fluids touching, spread per fluid.
        auto orientCost = [&]() {
            struct T { int x, y; const std::string* fluid; bool used; };
            std::vector<T> ts;
            std::map<std::string, std::vector<std::pair<int, int>>> best; // fluid -> one free connection per box
            double cost = 0.0;
            for (int i : fluidMacros) {
                const Macro& m = macros[i];
                for (const auto& box : m.fluidBoxes) {
                    bool any = false;
                    std::pair<int, int> first{0, 0};
                    for (const auto& c : box.conns) {
                        int tx, ty, cd;
                        connTarget(m, c, m.dir, m.mirror, tx, ty, cd);
                        bool blocked = solid.count({tx, ty}) > 0;
                        ts.push_back({tx, ty, &box.fluid, box.used && !blocked});
                        if (box.used && !blocked && !any) { any = true; first = {tx, ty}; }
                    }
                    if (box.used && !any) cost += 1000.0;
                    if (box.used && any) best[box.fluid].push_back(first);
                }
            }
            for (size_t a = 0; a < ts.size(); ++a)
                for (size_t b = a + 1; b < ts.size(); ++b) {
                    if (*ts[a].fluid == *ts[b].fluid && ts[a].used && ts[b].used) continue;
                    int d = std::abs(ts[a].x - ts[b].x) + std::abs(ts[a].y - ts[b].y);
                    if (d <= 1 && (ts[a].used || ts[b].used)) cost += 200.0;
                }
            for (const auto& [f, pts] : best) {
                int x0 = INT_MAX, y0 = INT_MAX, x1 = INT_MIN, y1 = INT_MIN;
                for (const auto& [x, y] : pts) { x0 = std::min(x0, x); y0 = std::min(y0, y); x1 = std::max(x1, x); y1 = std::max(y1, y); }
                cost += 10.0 * ((x1 - x0) + (y1 - y0));
            }
            return cost;
        };
        // Row members start in, and keep to, orientations with no port on a link side.
        auto rowLocked = [&](int i) { return cellOf[i] >= 0; };
        for (int i : fluidMacros) {
            if (!rowLocked(i) || nsOrient(macros[i], macros[i].dir, macros[i].mirror)) continue;
            bool set = false;
            for (int d : {0, 4, 8, 12}) {
                if (set || (macros[i].w != macros[i].h && (d == 4 || d == 12))) continue;
                for (bool mir : {false, true})
                    if (!set && nsOrient(macros[i], d, mir)) { macros[i].dir = d; macros[i].mirror = mir; set = true; }
            }
        }
        double cur = orientCost();
        for (int pass = 0; pass < 4; ++pass) {
            bool changed = false;
            for (int i : fluidMacros) {
                Macro& m = macros[i];
                const int d0 = m.dir;
                const bool m0 = m.mirror;
                int bd = d0;
                bool bm = m0;
                for (int d : {0, 4, 8, 12}) {
                    if (m.w != m.h && (d == 4 || d == 12)) continue; // a quarter turn would change the footprint
                    for (bool mir : {false, true}) {
                        if (d == d0 && mir == m0) continue;
                        if (rowLocked(i) && !nsOrient(m, d, mir)) continue;
                        m.dir = d;
                        m.mirror = mir;
                        double c = orientCost();
                        if (c < cur - 1e-9) { cur = c; bd = d; bm = mir; }
                    }
                }
                m.dir = bd;
                m.mirror = bm;
                changed = changed || bd != d0 || bm != m0;
            }
            if (!changed) break;
        }
    }

    // ---- 3. Build Grid, Direct Insertion, and Perimeter Pins -------------------
    const int margin = tightBox ? 4 : 10;
    // Going on from a placement, its box is a wall: the tiles outside it are taken (5).
    const int bx0 = from ? -boxL - 3 : -margin, by0 = from ? -boxT - 3 : -margin;
    const int bx1 = from ? maxX - 1 + boxR + 3 : maxX + margin, by1 = from ? maxY - 1 + boxB + 3 : maxY + margin;
    const int bw = bx1 - bx0 + 1, bh = by1 - by0 + 1;
    auto inB = [&](int x, int y) { return x >= bx0 && y >= by0 && x <= bx1 && y <= by1; };
    auto idxB = [&](int x, int y) { return (y - by0) * bw + (x - bx0); };

    // Static occupancy: 1 = machine, 2 = inserter, 3 = label
    std::vector<unsigned char> staticOcc(static_cast<size_t>(bw) * bh, 0);
    if (from)
        for (int y = by0; y <= by1; ++y)
            for (int x = bx0; x <= bx1; ++x)
                if (x < -boxL || y < -boxT || x >= maxX + boxR || y >= maxY + boxB) staticOcc[idxB(x, y)] = 5;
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
        fn.external = !producedItems.count(f) && !isApart(f);
        fn.outlet = apartOutlets.count(f) > 0;
        fluidNets.push_back(std::move(fn));
        return id;
    };
    std::vector<int> fluidPinOwner(static_cast<size_t>(bw) * bh, -1); // >=0: fluidNet id
    std::vector<int> fluidPinDir(static_cast<size_t>(bw) * bh, -1);   // a fluid pin: direction away from its machine
    std::vector<int> escapeOwner(static_cast<size_t>(bw) * bh, -1);   // a fluid pin's escape tile: fluidNet id
    // Where each fluid's machines are, to pick the box connection facing them.
    std::map<std::string, std::pair<double, double>> fluidCentre;
    {
        std::map<std::string, std::array<double, 3>> acc;
        for (const auto& m : macros)
            for (const auto& box : m.fluidBoxes)
                if (box.used) { auto& a = acc[box.fluid]; a[0] += m.x + m.w / 2.0; a[1] += m.y + m.h / 2.0; a[2] += 1.0; }
        for (const auto& [f, a] : acc) fluidCentre[f] = {a[0] / a[2], a[1] / a[2]};
    }
    std::vector<int> fluidOwnOnly(static_cast<size_t>(bw) * bh, -1); // a used box's other connections: only its own fluid may pipe there
    for (int i = 0; i < N; ++i) {
        const Macro& m = macros[i];
        if (!m.hasFluids) continue;
        for (const auto& box : m.fluidBoxes) {
            struct C { int x, y, d; };
            std::vector<C> cs;
            for (const auto& c : box.conns) {
                int tx, ty, cd;
                connTarget(m, c, m.dir, m.mirror, tx, ty, cd);
                if (!inB(tx, ty)) return fallbackDense("fluid_conn_off_board");
                cs.push_back({tx, ty, cd});
            }
            if (!box.used) {
                for (const auto& c : cs) pipeForbidden[idxB(c.x, c.y)] = 1; // would join an unfiltered box
                continue;
            }
            const int fid = getFluidNet(box.fluid);
            // A box joins any of its connections: take a free one, nearest the fluid's other machines.
            const auto ctr = fluidCentre[box.fluid];
            int pick = -1;
            double bestD = 1e18;
            for (size_t k = 0; k < cs.size(); ++k) {
                int id = idxB(cs[k].x, cs[k].y);
                if (staticOcc[id] != 0 || pipeForbidden[id]) continue;
                if (fluidPinOwner[id] >= 0 && fluidPinOwner[id] != fid) continue;
                if (fluidOwnOnly[id] >= 0 && fluidOwnOnly[id] != fid) continue;
                bool touches = false; // pins are pipes: next to another fluid's pin they join it
                for (int dd = 0; dd < 4; ++dd) {
                    const int nx = cs[k].x + dxOf(kDirs[dd]), ny = cs[k].y + dyOf(kDirs[dd]);
                    if (inB(nx, ny) && fluidPinOwner[idxB(nx, ny)] >= 0 && fluidPinOwner[idxB(nx, ny)] != fid) touches = true;
                }
                if (touches) continue;
                double dd = std::abs(cs[k].x - ctr.first) + std::abs(cs[k].y - ctr.second);
                if (dd < bestD) { bestD = dd; pick = static_cast<int>(k); }
            }
            if (pick < 0) return fallbackDense("fluid_port_occupied");
            for (size_t k = 0; k < cs.size(); ++k) {
                int id = idxB(cs[k].x, cs[k].y);
                if (static_cast<int>(k) != pick) {
                    if (fluidOwnOnly[id] >= 0 && fluidOwnOnly[id] != fid) return fallbackDense("fluid_port_conflict");
                    fluidOwnOnly[id] = fid;
                    continue;
                }
                fluidPinOwner[id] = fid;
                staticOcc[id] = 4; // reserve for fluid pipe terminal (belts cannot use)
                fluidPinDir[id] = cs[k].d;
                if (box.isInput) fluidNets[fid].sinks.push_back({cs[k].x, cs[k].y});
                else fluidNets[fid].sources.push_back({cs[k].x, cs[k].y});
            }
        }
    }
    // What each fluid net carries: the larger of what its machines use and make.
    for (auto& fn : fluidNets) {
        double use = 0.0, make = 0.0;
        for (const auto& st : stages) { use += stageConsumption(st, fn.fluid); make += stageProduction(st, fn.fluid); }
        if (isApart(fn.fluid)) make = apartRate[fn.fluid];
        fn.totalRate = std::max(use, make);
        if (fn.totalRate > kPipeCapacity + 1e-6) return fallbackDense("fluid_net_rate"); // one pipe network cannot carry it
    }
    // A pin on a tile another box keeps for its own fluid would mix them.
    for (size_t id = 0; id < fluidPinOwner.size(); ++id)
        if (fluidPinOwner[id] >= 0 && fluidOwnOnly[id] >= 0 && fluidOwnOnly[id] != fluidPinOwner[id]) return fallbackDense("fluid_port_conflict");

    // Every fluid pin keeps one free tile next to it (away from its machine if
    // possible) that belts and inserters may not take: from there its pipe can
    // always continue, at worst as a pipe-to-ground under the belts.
    for (int y = by0; y < by0 + bh; ++y)
        for (int x = bx0; x < bx0 + bw; ++x) {
            int id = idxB(x, y);
            if (fluidPinOwner[id] < 0 || fluidPinDir[id] < 0) continue;
            const int d = fluidPinDir[id];
            for (int c : {d, turnL(d), turnR(d)}) {
                int ex = x + dxOf(c), ey = y + dyOf(c);
                if (!inB(ex, ey)) continue;
                int eid = idxB(ex, ey);
                if (staticOcc[eid] != 0 || pipeForbidden[eid] || fluidPinOwner[eid] >= 0 || escapeOwner[eid] >= 0) continue;
                if (fluidOwnOnly[eid] >= 0 && fluidOwnOnly[eid] != fluidPinOwner[id]) continue;
                bool foreign = false; // next to another fluid's pin, a pipe here would join it
                for (int k = 0; k < 4; ++k) {
                    int nx = ex + dxOf(kDirs[k]), ny = ey + dyOf(kDirs[k]);
                    if (inB(nx, ny) && fluidPinOwner[idxB(nx, ny)] >= 0 && fluidPinOwner[idxB(nx, ny)] != fluidPinOwner[id]) foreign = true;
                }
                if (foreign) continue;
                staticOcc[eid] = 6;
                escapeOwner[eid] = fluidPinOwner[id];
                break;
            }
        }

    std::vector<BlueprintEntity> placedIns;
    std::vector<std::array<int, 4>> placedInsFp;

    // Cells: link every pair of a cell, or none of them.
    int cellsLinked = 0;
    for (const Cell& cell : cells) {
        struct Slot { int ix, iy, dir; };
        std::vector<std::vector<Slot>> plan;
        bool ok = true;
        std::set<std::pair<int, int>> taken;
        for (const auto& l : cell.links) {
            int ov0 = 0, ov1 = 0;
            const int d = adjacentDir(macros[l.p], macros[l.c], 1, ov0, ov1);
            if (d < 0) { ok = false; break; }
            std::string insN;
            const double perIns = bestInserterFor(l.flow, insN);
            const int want = std::max(1, static_cast<int>(std::ceil(l.flow / perIns - 1e-9)));
            std::vector<Slot> sl;
            for (int pos = ov0; pos < ov1 && static_cast<int>(sl.size()) < want; ++pos) {
                int ix = 0, iy = 0;
                const Macro& mp = macros[l.p];
                if (d == Direction::East) { ix = mp.x + mp.w; iy = pos; }
                else if (d == Direction::West) { ix = mp.x - 1; iy = pos; }
                else if (d == Direction::South) { ix = pos; iy = mp.y + mp.h; }
                else { ix = pos; iy = mp.y - 1; }
                if (!inB(ix, iy) || staticOcc[idxB(ix, iy)] != 0 || taken.count({ix, iy})) continue;
                taken.insert({ix, iy});
                sl.push_back({ix, iy, opposite(d)}); // the inserter points at its pickup (P)
            }
            if (static_cast<int>(sl.size()) < want) { ok = false; break; }
            plan.push_back(std::move(sl));
        }
        if (!ok) continue;
        for (size_t k = 0; k < cell.links.size(); ++k) {
            const auto& l = cell.links[k];
            std::string insN;
            bestInserterFor(l.flow, insN);
            for (const Slot& sl : plan[k]) {
                staticOcc[idxB(sl.ix, sl.iy)] = 2;
                BlueprintEntity e;
                e.name = insN;
                e.x = sl.ix + 0.5;
                e.y = sl.iy + 0.5;
                e.direction = sl.dir;
                placedIns.push_back(e);
                placedInsFp.push_back({sl.ix, sl.iy, 1, 1});
            }
        }
        for (const auto& r : cell.roles) {
            if (macros[r.m].stage->itemId == r.item) macros[r.m].remOut = 0.0; // gives only to its neighbours
            auto it = macros[r.m].remIn.find(r.item);
            if (it != macros[r.m].remIn.end()) it->second = 0.0;
        }
        ++cellsLinked;
    }
    // The producers left on belts share what the linked ones no longer deliver.
    if (cellsLinked > 0) {
        std::map<std::string, double> out0, in0, inRest;
        std::map<std::string, std::vector<int>> beltProds;
        for (int i = 0; i < N; ++i) {
            const std::string& it = macros[i].stage->itemId;
            if (!isFluid(it)) {
                out0[it] += macros[i].outRate;
                if (macros[i].remOut > 1e-6) beltProds[it].push_back(i);
            }
            for (const auto& [in, r] : macros[i].inRate) in0[in] += r;
            for (const auto& [in, r] : macros[i].remIn) inRest[in] += r;
        }
        std::set<std::string> linkedItems;
        for (const Cell& cell : cells) for (const auto& l : cell.links) linkedItems.insert(l.item);
        for (const std::string& item : linkedItems) {
            auto bp = beltProds.find(item);
            if (bp == beltProds.end() || bp->second.empty()) continue;
            const double need = inRest[item] + std::max(0.0, out0[item] - in0[item]);
            for (int i : bp->second) macros[i].remOut = need / bp->second.size();
        }
    }

    // Direct insertion pass: couple 1-tile-adjacent (P, C) pairs directly.
    // A linked producer serves only its direct consumers (never also a belt,
    // whose inserter would race them for the producer's output), and a linked
    // consumer gets the item from that producer only. A linked producer's spare
    // output is written off, so a link is made only while the other producers
    // can still cover everything else.
    std::map<std::string, double> sumOut, sumIn;
    {
        std::map<std::string, double> out0, in0;
        for (int i = 0; i < N; ++i) {
            sumOut[macros[i].stage->itemId] += macros[i].remOut;
            out0[macros[i].stage->itemId] += macros[i].outRate;
            for (const auto& [it, r] : macros[i].remIn) sumIn[it] += r;
            for (const auto& [it, r] : macros[i].inRate) in0[it] += r;
        }
        // What the cluster exports must stay on belts too.
        if (io)
            for (const auto& it : io->exports) sumIn[it] += std::max(0.0, out0[it] - in0[it]);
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
    // Direct links can cover all consumers and leave a producer without any.
    {
        const auto products = lineProducts(stages);
        std::set<std::string> wanted(products.begin(), products.end());
        if (io) wanted.insert(io->exports.begin(), io->exports.end());
        for (const auto& m : macros)
            for (const auto& [it, r] : m.remIn) if (r > 1e-6) wanted.insert(it);
        for (int p = 0; p < N; ++p) {
            Macro& m = macros[p];
            if (dedicated[p] || m.hasFluids || cellOf[p] >= 0 || m.remIn != m.inRate || wanted.count(m.stage->itemId)) continue;
            m.idle = true;
            m.remOut = 0.0;
            m.remIn.clear();
        }
    }

    // Build remaining belt nets, splitting any item exceeding 1 belt's capacity
    // into parallel 2D sub-nets so high-throughput builds work at any belt tier.
    std::vector<Net> nets;
    std::vector<Pin> pins;
    // Going on from a placement: inserters stay where they were, but for this many percent.
    static constexpr int kNewPins[4] = {0, 4, 12, 40};
    const int newPins = kNewPins[rng() % 4];
    std::map<std::tuple<int, std::string, bool>, size_t> pinsMade;
    int siblingPin = -1; // the same machine's inserter before this one, for the same item
    auto findOnePin = [&](int mi, int netId, bool isOutput, double rate) -> bool {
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
            // A long inserter may be slower than the preferred one (acid: 1.2 of 2 sulfur a second).
            if (reach > 1 && rate > longInsRate + 1e-9) return;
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
            if (siblingPin >= 0) { // side by side, so one straight belt passes both
                const Pin& sp = pins[siblingPin];
                const int md = std::abs(bx - sp.beltX) + std::abs(by - sp.beltY);
                const bool sameSide = (sp.insX - sp.beltX) * (ix - bx) + (sp.insY - sp.beltY) * (iy - by) > 0;
                if (md == 1 && sameSide) selfBonus -= 800;
                else if (md <= 3) selfBonus -= 200;
            }
            int outPen = 0;
            if (tightBox && !from) {
                auto distOut = [&](int x, int y) {
                    int ox = x < 0 ? -x : (x >= maxX ? x - maxX + 1 : 0);
                    int oy = y < 0 ? -y : (y >= maxY ? y - maxY + 1 : 0);
                    return ox + oy;
                };
                outPen = (distOut(ix, iy) + distOut(bx, by)) * 18;
            }
            int score = (reach > 1 ? 60 : 0) + (owner == netId ? -50 : 0) + selfBonus + outPen + (openN < 2 ? 400 : 0) - openN * 12 - freeN * 4;
            if (from) score += static_cast<int>(rng() % 24); // another choice among equals
            int idir = isOutput ? opposite(outDir) : outDir; // inserter points at pickup
            cands.push_back({score, ix, iy, idir, bx, by, reach > 1});
        };
        // Many belts round one machine only fit in a fixed pattern: every second inserter
        // is a long one, so no two belt ends touch and each keeps a way in and out.
        const bool pattern = crowded(m) && !m.hasFluids;
        for (int reach : {1, 2}) {
            for (int dy = 0; dy < m.h; ++dy) {
                if (pattern && dy % 2 != reach - 1) continue;
                trySpot(m.x - 1, m.y + dy, Direction::West, reach);
                trySpot(m.x + m.w, m.y + dy, Direction::East, reach);
            }
            for (int dx = 0; dx < m.w; ++dx) {
                if (pattern && dx % 2 != reach - 1) continue;
                trySpot(m.x + dx, m.y - 1, Direction::North, reach);
                trySpot(m.x + dx, m.y + m.h, Direction::South, reach);
            }
        }
        if (cands.empty()) return false;
        std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) {
            if (a.score != b.score) return a.score < b.score;
            return std::tie(a.bx, a.by) < std::tie(b.bx, b.by);
        });
        if (from && static_cast<int>(rng() % 100) >= newPins) { // where it was, if that still works
            const auto was = from->pins.find({mi, nets[netId].item, isOutput});
            const size_t nth = pinsMade[{mi, nets[netId].item, isOutput}];
            if (was != from->pins.end() && nth < was->second.size()) {
                const auto& w = was->second[nth];
                auto it = std::find_if(cands.begin(), cands.end(), [&](const Cand& c) {
                    return c.ix - m.x == w.insX && c.iy - m.y == w.insY && c.bx - m.x == w.beltX && c.by - m.y == w.beltY; });
                if (it != cands.end()) std::swap(*it, cands.front());
            }
        }
        ++pinsMade[{mi, nets[netId].item, isOutput}];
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
    auto findPinForMacro = [&](int mi, int netId, bool isOutput, double rate) -> bool {
        const int n = std::max(1, pinsFor(rate));
        siblingPin = -1;
        for (int k = 0; k < n; ++k) {
            if (!findOnePin(mi, netId, isOutput, rate / n)) return false;
            siblingPin = static_cast<int>(pins.size()) - 1;
        }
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
                        for (size_t pid = before; pid < pins.size(); ++pid) {
                            nets[nid].consPinsA.push_back(static_cast<int>(pid));
                            nets[nid].consPinsB.push_back(static_cast<int>(pid));
                        }
                    } else {
                        if (rA > 1e-6) {
                            size_t before = pins.size();
                            if (!findPinForMacro(mi, nid, false, rA)) return fallbackDense("find_half_pin");
                            for (size_t pid = before; pid < pins.size(); ++pid) nets[nid].consPinsA.push_back(static_cast<int>(pid));
                        }
                        if (rB > 1e-6) {
                            size_t before = pins.size();
                            if (!findPinForMacro(mi, nid, false, rB)) return fallbackDense("find_half_pin");
                            for (size_t pid = before; pid < pins.size(); ++pid) nets[nid].consPinsB.push_back(static_cast<int>(pid));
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
                    nets.back().exportsOut = true;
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
            // What leaves for later clusters is a consumer too (macro -1), in belts
            // of at most cap: only the nets carrying it get an export pin.
            std::vector<std::pair<int, double>> cons = req.cons;
            if (io && io->exports.count(item) && !ext) {
                double out = 0.0;
                for (const auto& pr : req.prods) out += pr.second;
                for (const auto& cr : req.cons) out -= cr.second;
                for (; out > 1e-6; out -= cap) cons.push_back({-1, std::min(out, cap)});
            }
            std::vector<Bucket> buckets(1);
            for (const auto& cr : cons) {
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
                for (const auto& cr : bk.cons) {
                    if (cr.first < 0) { nets[nid].exportsOut = true; continue; }
                    if (!findPinForMacro(cr.first, nid, false, cr.second)) return fallbackDense("find_in_pin");
                }
            }
        }
    }

    // Assign external source tiles on the West edge and export tiles on the East edge.
    int extYCursor = 0;
    int expYCursor = 0;
    // Round a crowded machine the long inserters' belt ends stand 3 tiles out, where the
    // sources would start: one between them was walled in. Leave a lane for the belts.
    const bool anyCrowded = std::any_of(macros.begin(), macros.end(), [&](const Macro& m) { return crowded(m); });
    const int extColumn = anyCrowded ? std::max(bx0 + 3, -6) : (io || !optimizing) ? -3 : -2;
    for (auto& net : nets) {
        double hint = 0.0; // a split stage's part: its export belt carries the whole stage
        if (io && net.itemB.empty() && !net.external) {
            auto er = io->exportRate.find(net.item);
            if (er != io->exportRate.end() && io->exports.count(net.item)) hint = er->second;
        }
        net.tier = !net.itemB.empty() ? pickTier(std::max(net.rateA, net.rateB) * 2.0)
                                      : pickTier(net.external ? net.totalRate : std::max(net.totalRate, hint) * 2.0);
        if (net.external && !net.consPins.empty() && !net.itemB.empty()) {
            // 3-tile vertical T-merge on West margin: (ex,ey-1) South -> (ex,ey) East <- (ex,ey+1) North
            int avgY = 0;
            for (int pid : net.consPins) avgY += pins[pid].beltY;
            avgY /= static_cast<int>(net.consPins.size());
            int ex = from ? -boxL + 1 : extColumn;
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
            int ex = extColumn;
            int ey = std::max(by0 + 2, std::min(by1 - 2, avgY));
            // For standalone tight layouts, prefer tucking the port into an open West edge (x=0 or x=-1).
            bool placedTight = false;
            if (from) { // on the box's west side, the label in its first column
                ex = -boxL + 1;
                for (int dy = 0; dy < bh && !placedTight; ++dy)
                    for (int ty : {avgY + dy, avgY - dy})
                        if (!placedTight && inB(ex, ty) && staticOcc[idxB(ex, ty)] == 0 && pinOwner[idxB(ex, ty)] < 0 &&
                            staticOcc[idxB(ex - 1, ty)] == 0 && pinOwner[idxB(ex - 1, ty)] < 0) { ey = ty; placedTight = true; }
                if (!placedTight) return fallbackDense("ext_pin");
            }
            if (!from && !io && tightBox) {
                for (int tryX : {0, -1}) {
                    for (int dy = 0; dy <= 4 && !placedTight; ++dy) {
                        for (int sgn : {0, 1, -1}) {
                            if (dy == 0 && sgn != 0) continue;
                            if (dy > 0 && sgn == 0) continue;
                            int ty = avgY + dy * sgn;
                            if (ty < 0 || ty >= maxY) continue;
                            if (inB(tryX, ty) && inB(tryX - 1, ty) &&
                                staticOcc[idxB(tryX, ty)] == 0 && pinOwner[idxB(tryX, ty)] < 0 &&
                                staticOcc[idxB(tryX - 1, ty)] == 0 && pinOwner[idxB(tryX - 1, ty)] < 0) {
                                ex = tryX; ey = ty; placedTight = true; break;
                            }
                        }
                    }
                    if (placedTight) break;
                }
            }
            int guard = 0;
            while (!placedTight && guard++ < bh && inB(ex, ey) && (staticOcc[idxB(ex, ey)] != 0 || pinOwner[idxB(ex, ey)] >= 0 ||
                                                   staticOcc[idxB(ex - 1, ey)] != 0 || pinOwner[idxB(ex - 1, ey)] >= 0)) {
                ey = (ey + 2 <= by1 - 2) ? ey + 2 : by0 + 2 + (extYCursor++ % std::max(1, bh - 4));
            }
            if (!inB(ex, ey) || staticOcc[idxB(ex, ey)] != 0 || pinOwner[idxB(ex, ey)] >= 0) return fallbackDense("ext_pin");
            pinOwner[idxB(ex, ey)] = net.id;
            staticOcc[idxB(ex - 1, ey)] = 3; // reserve tile for display-panel label or hierarchical import port
            // A hierarchical import port (ex - 1) is entered from the west: keep that tile free too.
            if (io && io->imports.count(net.item) && inB(ex - 2, ey)) staticOcc[idxB(ex - 2, ey)] = 3;
            net.extX = ex;
            net.extY = ey;
            net.hasExt = true;
        }
        if (from && !io && net.exportsOut && !net.prodPins.empty()) { // the free edge tile nearest the producers
            double cx = 0.0, cy = 0.0;
            for (int pid : net.prodPins) { cx += pins[pid].beltX; cy += pins[pid].beltY; }
            cx /= static_cast<double>(net.prodPins.size()); cy /= static_cast<double>(net.prodPins.size());
            double bestCost = 1e18;
            auto tryOut = [&](int x, int y, int d) {
                if (staticOcc[idxB(x, y)] != 0 || pinOwner[idxB(x, y)] >= 0) return;
                const double c = std::abs(x - cx) + std::abs(y - cy) + static_cast<double>(rng() % 8);
                if (c < bestCost) { bestCost = c; net.outX = x; net.outY = y; net.outDir = d; net.hasOut = true; }
            };
            for (int y = -boxT; y < maxY + boxB; ++y) { tryOut(maxX + boxR - 1, y, Direction::East); tryOut(-boxL, y, Direction::West); }
            for (int x = -boxL; x < maxX + boxR; ++x) { tryOut(x, -boxT, Direction::North); tryOut(x, maxY + boxB - 1, Direction::South); }
            if (!net.hasOut) return fallbackDense("no_way_out");
            pinOwner[idxB(net.outX, net.outY)] = net.id;
        }
        if (io && io->exports.count(net.item) && net.exportsOut && !net.prodPins.empty()) {
            int avgY = 0;
            for (int pid : net.prodPins) avgY += pins[pid].beltY;
            avgY /= static_cast<int>(net.prodPins.size());
            int ox = maxX + 2;
            int oy = std::max(by0 + 2, std::min(by1 - 2, avgY));
            int guard = 0;
            auto taken = [&](int x, int y) { return inB(x, y) && (staticOcc[idxB(x, y)] != 0 || pinOwner[idxB(x, y)] >= 0); };
            while (guard++ < bh && inB(ox, oy) && (taken(ox, oy) || taken(ox + 1, oy) || taken(ox + 2, oy))) {
                oy = (oy + 2 <= by1 - 2) ? oy + 2 : by0 + 2 + (expYCursor++ % std::max(1, bh - 4));
            }
            if (!inB(ox, oy) || staticOcc[idxB(ox, oy)] != 0 || pinOwner[idxB(ox, oy)] >= 0) return fallbackDense("exp_pin");
            pinOwner[idxB(ox, oy)] = net.id;
            if (inB(ox + 1, oy)) staticOcc[idxB(ox + 1, oy)] = 3; // reserve tile for hierarchical export port
            // The route between clusters leaves that port eastward: keep that tile free too
            // (a belt of this cluster across it walled the export in).
            if (inB(ox + 2, oy)) staticOcc[idxB(ox + 2, oy)] = 3;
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
    // Sides of a pin a belt can come or go by. A free side that only leads into a
    // small closed pocket (machines, inserters, other nets' pins around it) is no
    // way out: a belt passing such a pin cannot leave, so the pin must end the route.
    auto pinFreeDeg = [&](int x, int y, int ni, std::pair<int, int> skip = {INT_MIN, INT_MIN}) {
        auto freeAt = [&](int fx, int fy) {
            return inB(fx, fy) && staticOcc[idxB(fx, fy)] == 0 && (pinOwner[idxB(fx, fy)] < 0 || pinOwner[idxB(fx, fy)] == ni);
        };
        constexpr int kOpen = 12; // a region this large counts as open board
        int deg = 0;
        for (int di = 0; di < 4; ++di) {
            int nx = x + dxOf(kDirs[di]), ny = y + dyOf(kDirs[di]);
            if (!freeAt(nx, ny) || std::make_pair(nx, ny) == skip) continue;
            // The net's own pins (its source among them) are where its belt comes from or goes.
            bool open = false;
            std::vector<std::pair<int, int>> region = {{nx, ny}};
            for (size_t k = 0; k < region.size() && !open; ++k) {
                if (pinOwner[idxB(region[k].first, region[k].second)] == ni || static_cast<int>(region.size()) >= kOpen) { open = true; break; }
                for (int dj = 0; dj < 4; ++dj) {
                    int qx = region[k].first + dxOf(kDirs[dj]), qy = region[k].second + dyOf(kDirs[dj]);
                    if ((qx == x && qy == y) || !freeAt(qx, qy)) continue;
                    if (std::find(region.begin(), region.end(), std::make_pair(qx, qy)) == region.end()) region.push_back({qx, qy});
                }
            }
            if (open || static_cast<int>(region.size()) >= kOpen) ++deg;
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
        // A consumer may take from the very tile a producer drops on. The belt only brings
        // it what was put on before that tile, and much of that runs past its inserter to
        // the others, so the belt comes to such tiles after all other producers (measured:
        // a storehouse at the first of 18 steel furnaces got a third of its steel, one
        // after three of them, just enough on paper, half).
        std::set<std::pair<int, int>> takenFrom;
        for (int pid : net.consPins) takenFrom.insert({pins[pid].beltX, pins[pid].beltY});
        // Leaf-aware nearest-neighbor ordering: start tight prodPins first, defer tight consPins to the end.
        auto appendNearest = [&](const std::vector<int>& plist, bool deferTight, bool producers) {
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
                    if (producers && takenFrom.count(rem[k])) sc += 1000000;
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
            appendNearest(remCons, !net.hasExp, false);
        } else {
            appendNearest(net.prodPins, false, true);
            appendNearest(net.consPins, !net.hasExp, false);
        }
        if (net.hasExp) addWp(net.expX, net.expY);
        if (net.hasOut) addWp(net.outX, net.outY);
        // Nearest first often leaves long ways back: turn round the stretches that shorten the
        // whole way. Producers stay ahead of consumers; a tile both use, and a way that pairs
        // each machine's two sides, stay as they are.
        if (from && !hasSelfLoop) {
            auto& w = netWaypoints[ni];
            std::set<std::pair<int, int>> prodAt;
            for (int pid : net.prodPins) prodAt.insert({pins[pid].beltX, pins[pid].beltY});
            const size_t firstWp = net.hasExt ? 1 : 0, endWp = w.size() - (net.hasExp || net.hasOut ? 1 : 0);
            const size_t split = firstWp + prodAt.size();
            auto dist = [&](size_t a, size_t b) { return std::abs(w[a].first - w[b].first) + std::abs(w[a].second - w[b].second); };
            bool shared = false;
            for (int pid : net.consPins) shared = shared || prodAt.count({pins[pid].beltX, pins[pid].beltY});
            for (auto [lo, hi] : {std::pair<size_t, size_t>{firstWp, shared ? firstWp : split}, std::pair<size_t, size_t>{split, endWp}})
                for (int pass = 0; pass < 6; ++pass) {
                    bool better = false;
                    for (size_t i = lo; i + 1 < hi; ++i)
                        for (size_t j = i + 1; j < hi; ++j) {
                            const int was = (i > 0 ? dist(i - 1, i) : 0) + (j + 1 < w.size() ? dist(j, j + 1) : 0);
                            const int now = (i > 0 ? dist(i - 1, j) : 0) + (j + 1 < w.size() ? dist(i, j + 1) : 0);
                            if (now < was) { std::reverse(w.begin() + static_cast<std::ptrdiff_t>(i), w.begin() + static_cast<std::ptrdiff_t>(j) + 1); better = true; }
                        }
                    if (!better) break;
                }
        }
    }

    // Congestion tables for negotiated-congestion rip-up and reroute.
    const size_t gridSize = static_cast<size_t>(bw) * bh;
    std::vector<int> occCount(gridSize, 0);
    std::vector<int> histCost(gridSize, 0);
    std::vector<int> tileNet(gridSize, -1);       // net owning tile (if occCount == 1)
    std::vector<int> tileUgTier(gridSize, -1);    // tier index of underground belt at tile (-1 if none)
    std::vector<int> tileUgDir(gridSize, -1);     // direction of underground belt at tile
    std::vector<int> fedByNet(gridSize, -1);      // if a belt points into this tile, which net (-2 = multiple)
    // Tiles strictly inside an underground pair, per axis (0 = H, 1 = V): bit per tier index.
    std::vector<unsigned char> tunnelMask[2] = {std::vector<unsigned char>(gridSize, 0), std::vector<unsigned char>(gridSize, 0)};
    auto tierOfUg = [&](const std::string& n) {
        for (size_t ti = 0; ti < tiers.size(); ++ti) if (tiers[ti].underground == n) return static_cast<int>(ti);
        return -1;
    };
    auto markTunnels = [&](const std::vector<RoutedTile>& route, std::vector<unsigned char> (&mask)[2]) {
        for (size_t ri = 0; ri + 1 < route.size(); ++ri) {
            const auto& a = route[ri];
            const auto& b = route[ri + 1];
            if (a.ugType != "input" || b.ugType != "output") continue;
            int t = tierOfUg(a.name);
            if (t < 0 || t >= 8) continue;
            int axis = (a.dir == Direction::East || a.dir == Direction::West) ? 0 : 1;
            int dx = dxOf(a.dir), dy = dyOf(a.dir);
            int dist = std::abs(b.x - a.x) + std::abs(b.y - a.y);
            for (int k = 1; k < dist; ++k)
                if (inB(a.x + k * dx, a.y + k * dy)) mask[axis][idxB(a.x + k * dx, a.y + k * dy)] |= static_cast<unsigned char>(1u << t);
        }
    };
    // The net being routed: its segments so far (set by the routing loop), whose
    // undergrounds a later segment must not catch either.
    const std::vector<RoutedTile>* ownRoute = nullptr;

    auto rebuildBoardMaps = [&](int skipNet) {
        std::fill(occCount.begin(), occCount.end(), 0);
        for (auto& m : tunnelMask) std::fill(m.begin(), m.end(), 0);
        std::fill(tileNet.begin(), tileNet.end(), -1);
        std::fill(tileUgTier.begin(), tileUgTier.end(), -1);
        std::fill(tileUgDir.begin(), tileUgDir.end(), -1);
        std::fill(fedByNet.begin(), fedByNet.end(), -1);
        for (int ni = 0; ni < nNets; ++ni) {
            if (ni == skipNet) continue;
            markTunnels(netRoutes[ni], tunnelMask);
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

    // Search buffers shared by every routeSegment call. A state's entries count
    // only while its stamp is the current search's, so a search costs what it
    // explores, not a fill of the whole board; the per-net masks are cleared
    // tile by tile on the way out.
    const int kSegStates = bw * bh * 8;
    std::vector<SearchState> segState(kSegStates);
    std::vector<int> segLastAt(gridSize, 0);
    unsigned segCur = 0;
    std::vector<unsigned char> ownTunnel[2] = {std::vector<unsigned char>(gridSize, 0), std::vector<unsigned char>(gridSize, 0)};
    std::vector<int> ownUgTier(gridSize, -1), ownUgDir(gridSize, 0);
    std::vector<unsigned> banTun[2] = {std::vector<unsigned>(gridSize, 0), std::vector<unsigned>(gridSize, 0)};
    std::vector<std::pair<int, int>> banTouched; // (axis, tile)
    std::vector<unsigned> segSelf(gridSize, 0); // the routed net's own earlier tiles, by stamp
    std::vector<unsigned> segStartAt(gridSize, 0); // the search's start tiles, by the same stamp
    unsigned segSelfCur = 0;
    // Pins next to each tile, counted once: belt and fluid pins stay put while belts route.
    std::vector<unsigned char> nearPinCnt(gridSize, 0), nearFluidCnt(gridSize, 0);
    for (int y = by0; y < by0 + bh; ++y)
        for (int x = bx0; x < bx0 + bw; ++x)
            for (int di = 0; di < 4; ++di) {
                const int px = x + dxOf(kDirs[di]), py = y + dyOf(kDirs[di]);
                if (!inB(px, py)) continue;
                if (pinOwner[idxB(px, py)] >= 0) ++nearPinCnt[idxB(x, y)];
                if (fluidPinOwner[idxB(px, py)] >= 0) ++nearFluidCnt[idxB(x, y)];
            }

    // Route a single directed segment (sx, sy) -> (gx, gy) for net `ni` using A* with underground hops.
    // extraStarts: more tiles the segment may start from instead (one search for all
    // of them); the path found starts at outSeg[0].
    auto routeSegment = [&](int ni, int iter, int sx, int sy, int gx, int gy,
                            const std::set<std::pair<int, int>>& selfUsed,
                            std::vector<RoutedTile>& outSeg, int& outStartDir, int& outEndDir,
                            const std::vector<std::pair<int, int>>* extraStarts = nullptr) -> bool {
        if (++segSelfCur == 0) {
            std::fill(segSelf.begin(), segSelf.end(), 0u);
            std::fill(segStartAt.begin(), segStartAt.end(), 0u);
            segSelfCur = 1;
        }
        std::vector<std::pair<int, int>> starts = {{sx, sy}};
        if (extraStarts) starts.insert(starts.end(), extraStarts->begin(), extraStarts->end());
        for (const auto& [ax, ay] : starts)
            if (inB(ax, ay)) segStartAt[idxB(ax, ay)] = segSelfCur;
        for (const auto& [ux, uy] : selfUsed)
            if (inB(ux, uy)) segSelf[idxB(ux, uy)] = segSelfCur;
        const SynthTier& tier = nets[ni].tier;
        int myTierIdx = 0;
        for (size_t ti = 0; ti < tiers.size(); ++ti)
            if (tiers[ti].belt == tier.belt) myTierIdx = static_cast<int>(ti);

        // Underground tiers a hop may use: the net's own, then every other researched
        // tier at least as fast (belt weaving: different tiers may cross each other).
        std::vector<int> hopTiers = {myTierIdx};
        for (size_t ti = 0; ti < tiers.size(); ++ti)
            if (static_cast<int>(ti) != myTierIdx && tiers[ti].speed + 1e-9 >= tier.speed) hopTiers.push_back(static_cast<int>(ti));
        // This net's earlier segments: underground ends and tunnels.
        const std::vector<RoutedTile>* ownR = ownRoute;
        if (ownR) {
            markTunnels(*ownR, ownTunnel);
            for (const auto& rt : *ownR)
                if (!rt.ugType.empty() && rt.ugType != "split_replaced" && inB(rt.x, rt.y)) {
                    ownUgTier[idxB(rt.x, rt.y)] = tierOfUg(rt.name);
                    ownUgDir[idxB(rt.x, rt.y)] = rt.dir;
                }
        }
        auto segCleanup = [&]() {
            if (ownR) {
                for (size_t ri = 0; ri + 1 < ownR->size(); ++ri) {
                    const auto& a = (*ownR)[ri];
                    const auto& b = (*ownR)[ri + 1];
                    if (a.ugType != "input" || b.ugType != "output") continue;
                    const int axis = (a.dir == Direction::East || a.dir == Direction::West) ? 0 : 1;
                    const int dist = std::abs(b.x - a.x) + std::abs(b.y - a.y);
                    for (int k = 1; k < dist; ++k)
                        if (inB(a.x + k * dxOf(a.dir), a.y + k * dyOf(a.dir))) ownTunnel[axis][idxB(a.x + k * dxOf(a.dir), a.y + k * dyOf(a.dir))] = 0;
                }
                for (const auto& rt : *ownR)
                    if (inB(rt.x, rt.y)) ownUgTier[idxB(rt.x, rt.y)] = -1;
            }
            for (const auto& [axis, id] : banTouched) banTun[axis][id] = 0;
            banTouched.clear();
        };
        ScopeExit<decltype(segCleanup)> segExit{segCleanup};
        auto ugEndAt = [&](int id, int ti, int d) { // a same-tier underground end on this axis
            if (tileUgTier[id] == ti && (tileUgDir[id] == d || tileUgDir[id] == opposite(d))) return true;
            return ownUgTier[id] == ti && (ownUgDir[id] == d || ownUgDir[id] == opposite(d));
        };
        auto inTunnel = [&](int id, int ti, int axis) {
            return ((tunnelMask[axis][id] | ownTunnel[axis][id]) >> ti) & 1u;
        };

        // Hops of one segment are only on the board once it is laid: two of the
        // same tier on one line whose spans meet would pair with each other. Such
        // a path bans the later hop's span for that tier and searches again.
        struct Step { int x, y, dir, hopTier; };
        std::vector<Step> rev;
        // A belt may not cross itself. Checking every step against its ancestors
        // cost hundreds of parent hops per expanded state; instead search freely,
        // cut what loops the found path has and, where a cut is no legal belt,
        // search again checking each step against its last 8 tiles, then 32.
        // (Such loops mostly come from the straight exit after an underground:
        // the belt drives on and comes back across that tile to turn.)
        int loopWin = 0;
        for (int attempt = 0; ; ++attempt) {
        if (++segCur == 0) { for (auto& st : segState) st.stamp = 0; segCur = 1; }
        auto gCostOf = [&](int st) { return segState[st].stamp == segCur ? segState[st].g : INT_MAX / 4; };
        auto setState = [&](int st, int g, int par, int hop) {
            segState[st] = {g, par, segCur, hop};
        };
        auto parentOf = [&](int st) { return segState[st].parent; };
        auto sid = [&](int x, int y, int di, int h) { return (((y - by0) * bw + (x - bx0)) * 4 + di) * 2 + h; };

        auto tileHardBlocked = [&](int x, int y, bool allowGoal) {
            if (!inB(x, y)) return true;
            int id = idxB(x, y);
            if (staticOcc[id] != 0) return true;
            if (pinOwner[id] >= 0 && pinOwner[id] != ni) return true;
            if (!allowGoal && segSelf[id] == segSelfCur && segStartAt[id] != segSelfCur) return true;
            return false;
        };

        auto stepCost = [&](int x, int y) {
            int id = idxB(x, y);
            int c = 10 + histCost[id] * 16 + occCount[id] * (50 + iter * 80);
            int ox = x < 0 ? -x : (x >= maxX ? x - maxX + 1 : 0);
            int oy = y < 0 ? -y : (y >= maxY ? y - maxY + 1 : 0);
            if (optimizing && !from) c += (ox + oy) * (tightBox ? 120 : 25);
            if (fedByNet[id] != -1 && fedByNet[id] != ni) c += 80 + iter * 60;
            if (!(x == gx && y == gy)) {
                // Pins next to this tile, the segment's own two ends not counted.
                int np = nearPinCnt[id], nf = nearFluidCnt[id];
                if (std::abs(sx - x) + std::abs(sy - y) == 1) {
                    np -= pinOwner[idxB(sx, sy)] >= 0;
                    nf -= fluidPinOwner[idxB(sx, sy)] >= 0;
                }
                if (std::abs(gx - x) + std::abs(gy - y) == 1 && !(gx == sx && gy == sy)) {
                    np -= pinOwner[idxB(gx, gy)] >= 0;
                    nf -= fluidPinOwner[idxB(gx, gy)] >= 0;
                }
                if (np > 0) c += 35;
                if (nf > 0) c += 60;
            }
            return c;
        };

        StepQueue pq;
        for (const auto& [ax, ay] : starts) {
            if (!inB(ax, ay)) continue;
            for (int di = 0; di < 4; ++di) {
                int s = sid(ax, ay, di, 0);
                if (gCostOf(s) == 0) continue;
                setState(s, 0, -1, -1);
                int h = 10 * (std::abs(gx - ax) + std::abs(gy - ay));
                pq.push({h, s});
            }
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
            const int gS = gCostOf(s);
            if (f - 10 * (std::abs(gx - x) + std::abs(gy - y)) > gS) continue;
            ++expanded;

            int curD = kDirs[di];
            // 1. Normal 1-tile belt step in direction curD (or turning L/R at (x, y)).
            // After landing from an underground hop (isH == 1), must exit straight in curD!
            for (int ndi = 0; ndi < 4; ++ndi) {
                int nd = kDirs[ndi];
                if (isH && nd != curD) continue;
                if (!nets[ni].itemB.empty() && nets[ni].hasExt && x == nets[ni].extX && y == nets[ni].extY && nd != Direction::East) continue;
                if (nd == opposite(curD) && parentOf(s) >= 0) continue; // a U-turn only on the start tile
                int nx = x + dxOf(nd), ny = y + dyOf(nd);
                bool isGoal = (nx == gx && ny == gy);
                if (tileHardBlocked(nx, ny, isGoal)) continue;
                if (loopWin) {
                    bool onPath = false;
                    int p = s;
                    for (int st = 0; st < loopWin && p >= 0; ++st, p = parentOf(p)) {
                        int pc = p >> 3;
                        int px = bx0 + (pc % bw), py = by0 + (pc / bw);
                        if (px == nx && py == ny) { onPath = true; break; }
                    }
                    if (onPath) continue;
                }
                // Do not let a belt feed into another net's occupied tile if avoidable.
                int turnPen = (nd == curD) ? 0 : 4;
                int ng = gS + stepCost(nx, ny) + turnPen;
                int ns = sid(nx, ny, ndi, 0);
                if (ng < gCostOf(ns)) {
                    setState(ns, ng, s, -1);
                    int h = 10 * (std::abs(gx - nx) + std::abs(gy - ny));
                    pq.push({ng + h, ns});
                }
            }

            // 2. Underground hop starting from (x, y) in direction curD (cannot start on a drop/pickup pin or right after another underground hop).
            if (!isH && parentOf(s) >= 0 && !pinIsDrop[idxB(x, y)] && pinOwner[idxB(x, y)] != ni) {
                const int axis = (curD == Direction::East || curD == Direction::West) ? 0 : 1;
                for (int ti : hopTiers) {
                    const SynthTier& ut = tiers[ti];
                    // The entrance must not sit inside another same-tier tunnel on this axis.
                    if (inTunnel(idxB(x, y), ti, axis)) continue;
                    for (int k = 2; k <= ut.ugMax; ++k) {
                        int ex = x + k * dxOf(curD), ey = y + k * dyOf(curD);
                        if (!inB(ex, ey)) break;
                        // The tunnel must not pass a same-tier underground end on this axis, nor
                        // run inside another same-tier tunnel (belt weaving allowed for different tiers!).
                        int mx = x + (k - 1) * dxOf(curD), my = y + (k - 1) * dyOf(curD);
                        int mid = idxB(mx, my);
                        if (ugEndAt(mid, ti, curD) || inTunnel(mid, ti, axis) || ((banTun[axis][mid] >> ti) & 1u)) break;
                        if (inTunnel(idxB(ex, ey), ti, axis) || ((banTun[axis][idxB(ex, ey)] >> ti) & 1u)) break;
                        // Cannot land directly on goal pin (must land at least 1 tile before goal so goal is a surface belt).
                        if (ex == gx && ey == gy) continue;
                        if (tileHardBlocked(ex, ey, false)) continue;
                        if (pinOwner[idxB(ex, ey)] == ni) continue;
                        if (loopWin) {
                            bool onPath = false; // the landing tile must not be on this segment already
                            int p = s;
                            for (int st = 0; st < loopWin && p >= 0; ++st, p = parentOf(p)) {
                                int pc = p >> 3;
                                if (bx0 + (pc % bw) == ex && by0 + (pc / bw) == ey) { onPath = true; break; }
                            }
                            if (onPath) continue;
                        }
                        int ugPen = 24 + (ti != myTierIdx ? 15 : 0);
                        int ng = gS + stepCost(ex, ey) + ugPen;
                        int ns = sid(ex, ey, di, 1);
                        if (ng < gCostOf(ns)) {
                            setState(ns, ng, s, ti);
                            int h = 10 * (std::abs(gx - ex) + std::abs(gy - ey));
                            pq.push({ng + h, ns});
                        }
                    }
                }
            }
        }

        work += expanded;

        if (bestGoalState < 0) return false;

        // Reconstruct path from bestGoalState back to (sx, sy).
        rev.clear();
        int cur = bestGoalState;
        while (cur >= 0) {
            int di = (cur >> 1) & 3;
            int cell = cur >> 3;
            int x = bx0 + (cell % bw);
            int y = by0 + (cell / bw);
            rev.push_back({x, y, kDirs[di], segState[cur].hop});
            cur = parentOf(cur);
        }
        std::reverse(rev.begin(), rev.end());
        if (rev.size() < 2) return false;
        if (loopWin < 32 &&
            !cutLoops(rev, [](const Step& st) { return st.hopTier >= 0; }, [&](const Step& st) { return idxB(st.x, st.y); }, segLastAt)) {
            loopWin = loopWin ? 32 : 8; continue;
        }
        bool overlap = false;
        {
            struct Hop { int ti, axis, line, lo, hi; };
            std::vector<Hop> hops;
            for (size_t i = 1; i < rev.size() && !overlap; ++i) {
                if (rev[i].hopTier < 0) continue;
                Hop h;
                h.ti = rev[i].hopTier;
                h.axis = (rev[i].dir == Direction::East || rev[i].dir == Direction::West) ? 0 : 1;
                h.line = h.axis == 0 ? rev[i].y : rev[i].x;
                h.lo = h.axis == 0 ? std::min(rev[i - 1].x, rev[i].x) : std::min(rev[i - 1].y, rev[i].y);
                h.hi = h.axis == 0 ? std::max(rev[i - 1].x, rev[i].x) : std::max(rev[i - 1].y, rev[i].y);
                for (const Hop& o : hops)
                    if (o.ti == h.ti && o.axis == h.axis && o.line == h.line && o.hi >= h.lo && h.hi >= o.lo) overlap = true;
                if (overlap)
                    for (int t = h.lo; t <= h.hi; ++t) {
                        const int bx = h.axis == 0 ? t : h.line, by = h.axis == 0 ? h.line : t;
                        if (inB(bx, by)) {
                            banTun[h.axis][idxB(bx, by)] |= 1u << h.ti;
                            banTouched.push_back({h.axis, idxB(bx, by)});
                        }
                    }
                hops.push_back(h);
            }
        }
        if (!overlap) break;
        if (attempt >= 8) return false;
        }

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
    // own: the net's own tiles. A dead end that points at one of them runs back into the
    // belt it came from: the items circle, and the trunk side-loads onto one lane.
    auto safeTerminalDir = [&](int ni, int x, int y, int prefDir, const std::set<std::pair<int, int>>& own) {
        int order[4] = {prefDir, turnR(prefDir), turnL(prefDir), opposite(prefDir)};
        for (int d : order) {
            int fx = x + dxOf(d), fy = y + dyOf(d);
            if (own.count({fx, fy})) continue;
            if (!inB(fx, fy)) return d;
            int fid = idxB(fx, fy);
            if (staticOcc[fid] == 1) return d; // pointing into a machine wall is completely safe
            if (staticOcc[fid] == 3) continue; // a reserved belt tile (merge feeder, port approach): laid later
            if (occCount[fid] == 0 && (pinOwner[fid] < 0 || pinOwner[fid] == ni)) return d;
        }
        return prefDir;
    };

    // Route all nets with negotiated-congestion rip-up and reroute.
    bool routedAll = false;
    std::vector<int> netFails(nNets, 0); // consecutive iterations a net could not be built
    constexpr int kMaxRipup = 25;
    // Negotiation that stops improving does not recover: over 417 routings of the
    // realistic sample every success had at most 4 rounds in a row without a new
    // fewest-conflicts count, while failures sat 17 to 24 rounds on theirs, each
    // slower than the last as the costs grow. Give up after kMaxStall such rounds.
    constexpr int kMaxStall = 5;
    int bestConflicts = INT_MAX, stall = 0;
    for (int iter = 0; iter < kMaxRipup && work < workBudget; ++iter) {
        bool allBuilt = true;
        for (int nStep = 0; nStep < nNets; ++nStep) {
            if (wonBy && wonBy->load(std::memory_order_relaxed) < attempt) return fallbackDense("superseded");
            int ni = (nStep + iter * 3) % nNets;
            const auto& wps = netWaypoints[ni];
            if (wps.empty()) continue;
            if (wps.size() == 1) {
                // Single-pin net (e.g. unconsumed final product stub): one surface belt tile.
                rebuildBoardMaps(ni);
                int d = safeTerminalDir(ni, wps[0].first, wps[0].second, Direction::East, {});
                netRoutes[ni] = {{nets[ni].tier.belt, wps[0].first, wps[0].second, d, "", true}};
                continue;
            }
            rebuildBoardMaps(ni);
            std::vector<RoutedTile> fullRoute;
            std::vector<RoutedSplitter> curSplitters;
            std::set<std::pair<int, int>> selfUsed;
            std::vector<size_t> deadEnds; // tiles of fullRoute the belt does not go on from
            const size_t prodEndIdx = (nets[ni].hasExt ? 1 : 0) + nets[ni].prodPins.size();
            // A consumer pin the belt reached by its only usable side is a dead end: the
            // belt cannot go on from it, so the next waypoint branches off the route.
            auto deadEndAt = [&](size_t wi) {
                if (wi < prodEndIdx || wi == 0 || fullRoute.size() < 2) return false;
                const RoutedTile& last = fullRoute.back();
                if (last.x != wps[wi].first || last.y != wps[wi].second || !last.ugType.empty()) return false;
                const RoutedTile& prev = fullRoute[fullRoute.size() - 2];
                if (std::abs(prev.x - last.x) + std::abs(prev.y - last.y) != 1) return false;
                return pinFreeDeg(last.x, last.y, ni, {prev.x, prev.y}) == 0;
            };
            // Other nets only cost, so a segment fails when the net's own earlier
            // segments (or fixed things) wall in its ends. Make the net's own tiles
            // around the stuck ends dearer and route it again, so the earlier
            // segments leave room.
            bool ok = false;
            for (int retry = 0; retry < 3 && !ok; ++retry) {
            fullRoute.clear();
            curSplitters.clear();
            selfUsed.clear();
            deadEnds.clear();
            size_t lastProd = 0; // tile of fullRoute where the last producer puts its items on
            ownRoute = &fullRoute;
            ok = true;
            std::pair<int, int> stuckA{INT_MIN / 2, 0}, stuckB{INT_MIN / 2, 0};
            for (size_t wi = 0; wi + 1 < wps.size(); ++wi) {
                std::vector<RoutedTile> seg;
                int sDir = 0, eDir = 0;
                bool branched = false;
                if (deadEndAt(wi) || !routeSegment(ni, iter, wps[wi].first, wps[wi].second, wps[wi + 1].first, wps[wi + 1].second,
                                  selfUsed, seg, sDir, eDir)) {
                    // Steiner splitter fallback: if chaining from wps[wi] is boxed in (consumer segment),
                    // branch with a 1x2 splitter from a free straight tile earlier in fullRoute!
                    if (wi + 1 >= prodEndIdx && !fullRoute.empty()) {
                        // Every straight tile of the route so far, on either side, can take the
                        // splitter: (rt, side tile) splits, its output tile starts the branch.
                        // Only past the last producer: a branch before it never sees what the later
                        // producers make, and starved while they stood on a full belt.
                        // One search from all output tiles finds the cheapest branch.
                        struct Branch { size_t ri; int sx2, sy2, ox, oy; };
                        std::vector<Branch> cands;
                        std::set<std::pair<int, int>> candOut;
                        for (size_t ri = lastProd + 1; ri + 1 < fullRoute.size(); ++ri) {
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
                                if (!candOut.insert({ox, oy}).second) continue;
                                cands.push_back({ri, sx2, sy2, ox, oy});
                            }
                        }
                        while (!cands.empty() && !branched) {
                            // The branch may not run over its own splitter's side tile.
                            std::set<std::pair<int, int>> tmpUsed = selfUsed;
                            std::vector<std::pair<int, int>> more;
                            for (size_t k = 1; k < cands.size(); ++k) more.push_back({cands[k].ox, cands[k].oy});
                            if (cands.size() == 1) tmpUsed.insert({cands[0].sx2, cands[0].sy2});
                            seg.clear();
                            if (!routeSegment(ni, iter, cands[0].ox, cands[0].oy, wps[wi + 1].first, wps[wi + 1].second, tmpUsed, seg, sDir, eDir, &more)) break;
                            size_t k = 0;
                            while (k < cands.size() && !(cands[k].ox == seg[0].x && cands[k].oy == seg[0].y)) ++k;
                            if (k == cands.size()) break;
                            const Branch br = cands[k];
                            bool crossesSide = false;
                            for (const auto& t : seg) crossesSide |= (t.x == br.sx2 && t.y == br.sy2);
                            if (crossesSide) { cands.erase(cands.begin() + static_cast<std::ptrdiff_t>(k)); continue; }
                            std::string splName = nets[ni].tier.belt;
                            size_t p = splName.find("transport-belt");
                            if (p != std::string::npos) splName.replace(p, std::string("transport-belt").size(), "splitter");
                            const RoutedTile& rt = fullRoute[br.ri];
                            curSplitters.push_back({splName, rt.x, rt.y, br.sx2, br.sy2, rt.dir});
                            fullRoute[br.ri].ugType = "split_replaced";
                            selfUsed.insert({br.sx2, br.sy2});
                            if (fullRoute.back().ugType.empty()) deadEnds.push_back(fullRoute.size() - 1);
                            branched = true;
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
                    stuckA = wps[wi];
                    stuckB = wps[wi + 1];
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
                if (wi + 1 < prodEndIdx) lastProd = fullRoute.size() - 1;
            }
            if (!ok) {
                auto near = [](const RoutedTile& rt, std::pair<int, int> p) { return std::max(std::abs(rt.x - p.first), std::abs(rt.y - p.second)) <= 2; };
                for (const auto& rt : fullRoute)
                    if (inB(rt.x, rt.y) && (near(rt, stuckA) || near(rt, stuckB))) histCost[idxB(rt.x, rt.y)] += 4;
            }
            } // retry
            if (!ok) {
                ownRoute = nullptr;
                allBuilt = false;
                // Failing again and again is not congestion: stop early.
                if (++netFails[ni] >= 3) break;
                continue;
            }
            netFails[ni] = 0;
            if (!fullRoute.empty() && fullRoute.back().ugType.empty()) {
                fullRoute.back().dir = nets[ni].hasExp ? Direction::East : nets[ni].hasOut ? nets[ni].outDir
                                     : safeTerminalDir(ni, fullRoute.back().x, fullRoute.back().y, fullRoute.back().dir, selfUsed);
            }
            // Only now is the whole net known.
            for (size_t e : deadEnds)
                fullRoute[e].dir = safeTerminalDir(ni, fullRoute[e].x, fullRoute[e].y, fullRoute[e].dir, selfUsed);
            netRoutes[ni] = std::move(fullRoute);
            ownRoute = nullptr;
            netSplitters[ni] = std::move(curSplitters);
        }
        if (!allBuilt) {
            bool stuck = false;
            for (int f : netFails) stuck = stuck || f >= 3;
            if (stuck) break;
            continue;
        }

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
        if (conflicts < bestConflicts) { bestConflicts = conflicts; stall = 0; }
        else if (++stall >= kMaxStall) break;
    }

    if (!routedAll) return fallbackDense("routedAll_false");

    // An inserter drops on the far lane of a belt that crosses it, and on the lane to its
    // right of one that runs along it, but in a curve on the inner one (asked the game). A
    // lane carries half the belt: with 13 of 20 circuit machines on one it gave 24 of 30/s.
    double laneOver = 0.0;
    if (placed) {
        for (int ni = 0; ni < nNets; ++ni) {
            const Net& net = nets[ni];
            if (net.external || net.prodPins.empty()) continue;
            std::map<std::pair<int, int>, int> dirAt;
            for (const auto& rt : netRoutes[ni]) dirAt[{rt.x, rt.y}] = rt.dir;
            std::map<std::pair<int, int>, int> cameFrom; // direction of the belt that runs into the tile
            for (const auto& rt : netRoutes[ni])
                if (rt.ugType != "input") cameFrom[{rt.x + dxOf(rt.dir), rt.y + dyOf(rt.dir)}] = rt.dir;
            std::map<std::pair<int, int>, std::vector<int>> pinsAt;
            for (int pid : net.prodPins) pinsAt[{pins[pid].beltX, pins[pid].beltY}].push_back(pid);
            for (int pid : net.consPins) pinsAt[{pins[pid].beltX, pins[pid].beltY}].push_back(pid);
            double lane[2] = {0.0, 0.0}, over = 0.0;
            for (const auto& wp : netWaypoints[ni]) {
                auto here = pinsAt.find(wp);
                auto dir = dirAt.find(wp);
                if (here == pinsAt.end() || dir == dirAt.end()) continue;
                const int rx = -dyOf(dir->second), ry = dxOf(dir->second); // right of the belt
                for (int pid : here->second) {
                    const Pin& p = pins[pid];
                    if (!p.isOutput) { // takes what there is, from the fuller lane first
                        double& more = lane[0] >= lane[1] ? lane[0] : lane[1];
                        more = std::max(0.0, more - p.rate);
                        continue;
                    }
                    const int dx = (p.beltX > p.insX) - (p.beltX < p.insX), dy = (p.beltY > p.insY) - (p.beltY < p.insY);
                    int side = dx * rx + dy * ry;
                    if (side == 0) {
                        auto in = cameFrom.find(wp);
                        const int turn = in == cameFrom.end() ? 0 : dxOf(in->second) * rx + dyOf(in->second) * ry;
                        side = turn != 0 ? -turn : -dy * rx + dx * ry;
                    }
                    lane[side > 0 ? 1 : 0] += p.rate;
                }
                over = std::max(over, std::max(lane[0], lane[1]) - net.tier.speed / 2.0);
            }
            if (over > net.tier.speed * 0.001) laneOver += over;
        }
    }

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
                int ex = from ? -boxL + 1 : -3, ey = std::max(by0 + 2, std::min(by1 - 2, avgY));
                int guard = 0;
                const bool hierImport = io && io->imports.count(fn.fluid);
                while (guard++ < bh && (!inB(ex, ey) || pipeOcc[idxB(ex, ey)] != 0 || pipeOcc[idxB(ex - 1, ey)] != 0 ||
                                        (hierImport && pipeOcc[idxB(ex - 2, ey)] != 0) ||
                                        (inB(ex, ey - 1) && fluidPinOwner[idxB(ex, ey - 1)] >= 0) ||
                                        (inB(ex, ey + 1) && fluidPinOwner[idxB(ex, ey + 1)] >= 0))) {
                    ey = (ey + 2 <= by1 - 2) ? ey + 2 : by0 + 2 + (extYCursor++ % std::max(1, bh - 4));
                }
                if (!inB(ex, ey) || pipeOcc[idxB(ex, ey)] != 0) return fallbackDense("fluid_ext_blocked");
                fn.extX = ex; fn.extY = ey; fn.hasExt = true;
                fn.sources.push_back({ex, ey});
                pipeOcc[idxB(ex, ey)] = 4;
                if (!hierImport) pipeOcc[idxB(ex - 1, ey)] = 3;
                else { // the port tile and its approach from the west: no pipe of the cluster may run there
                    pipeOcc[idxB(ex - 1, ey)] = 3; staticOcc[idxB(ex - 1, ey)] = 3;
                    pipeOcc[idxB(ex - 2, ey)] = 3; staticOcc[idxB(ex - 2, ey)] = 3;
                }
                fluidPinOwner[idxB(ex, ey)] = fn.id;
            }
            if (((io && io->exports.count(fn.fluid)) || fn.outlet) && !fn.sources.empty()) {
                int avgY = 0;
                for (const auto& s : fn.sources) avgY += s.second;
                avgY /= static_cast<int>(fn.sources.size());
                int ox = from ? maxX + boxR - (fn.outlet ? 2 : 1) : std::max(maxX + 2, bx1 - 3), oy = std::max(by0 + 2, std::min(by1 - 2, avgY));
                int guard = 0;
                // The pin, its port tile and the tile the route between clusters leaves by
                // must all be free: belts are already laid, and one on the port tile cut the
                // export off from the pipe outside (as the import side checks its two tiles).
                auto freeAt = [&](int x, int y) { return !inB(x, y) || pipeOcc[idxB(x, y)] == 0; };
                while (guard++ < bh && (!inB(ox, oy) || pipeOcc[idxB(ox, oy)] != 0 || !freeAt(ox + 1, oy) || !freeAt(ox + 2, oy) ||
                                        (inB(ox, oy - 1) && fluidPinOwner[idxB(ox, oy - 1)] >= 0) ||
                                        (inB(ox, oy + 1) && fluidPinOwner[idxB(ox, oy + 1)] >= 0))) {
                    oy = (oy + 2 <= by1 - 2) ? oy + 2 : by0 + 2 + (expYCursor++ % std::max(1, bh - 4));
                }
                if (!inB(ox, oy) || pipeOcc[idxB(ox, oy)] != 0 || !freeAt(ox + 1, oy) || !freeAt(ox + 2, oy)) return fallbackDense("fluid_exp_pin");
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
            if (fluidOwnOnly[id] >= 0 && fluidOwnOnly[id] != fid) return false;
            if (pipeOcc[id] != 0 && !(pipeOcc[id] == 4 && fluidPinOwner[id] == fid) && !(pipeOcc[id] == 6 && escapeOwner[id] == fid)) return false;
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

        // Rip up and reroute: a fluid that finds no way goes first on the next
        // pass, and the tiles around its terminals cost more, so the fluids
        // routed before it leave that corridor (as kHierPasses between clusters).
        std::vector<int> fluidOrder(fluidNets.size());
        for (size_t i = 0; i < fluidOrder.size(); ++i) fluidOrder[i] = static_cast<int>(i);
        std::vector<int> fluidHist(gridSize, 0);
        // Pipe search buffers, reused: each search resets only the states it touched.
        std::vector<int> fG(gridSize * 9, INT_MAX / 4), fPar(gridSize * 9, -1);
        std::vector<int> fTouched;
        const auto snapOcc = pipeOcc;
        const auto snapTileFluid = tileFluid;
        const auto snapPtgDir = ptgDirAt;
        const std::vector<int> snapTunnel[2] = {ptgTunnel[0], ptgTunnel[1]};
        constexpr int kFluidPasses = 5;
        for (int fpass = 0; ; ++fpass) {
        int failedNet = -1;
        if (fpass > 0) {
            pipeOcc = snapOcc;
            tileFluid = snapTileFluid;
            ptgDirAt = snapPtgDir;
            ptgTunnel[0] = snapTunnel[0]; ptgTunnel[1] = snapTunnel[1];
            for (auto& r : fluidRoutes) r.clear();
        }
            for (int fi : fluidOrder) {
                if (failedNet >= 0) break;
                auto& fn = fluidNets[fi];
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

                for (size_t ti = 1; ti < terms.size() && failedNet < 0; ++ti) {
                    auto [gx, gy] = terms[ti];
                    if (treeTiles.count({gx, gy})) continue;

                    // 4-neighbor A* from any tile in treeTiles to (gx, gy), with pipe-to-ground hops.
                    // State = id * 9 + ds: ds 0 a tree tile, 1..4 landed from a ptg hop in kDirs[ds-1],
                    // 5..8 a surface pipe entered moving kDirs[ds-5]. The entry direction is part of
                    // the state because a hop can only start on a pipe entered along the hop (a
                    // ptg's one surface connection faces away from its tunnel); with one state per
                    // tile, a cheaper side entry hid the straight one. path keeps id * 5 + hop ds.
                    // Hops of one path must not overlap on a line (they would pair with each other):
                    // a found path whose hops do overlap bans the later hop's span and searches again.
                    std::vector<char> banSpan[2] = {std::vector<char>(gridSize, 0), std::vector<char>(gridSize, 0)};
                    std::vector<int> path;
                    int loopWin = 0; // 24 once a found path crossed itself (rare): checked per step then
                    for (int attempt = 0; ; ++attempt) {
                    for (int t : fTouched) { fG[t] = INT_MAX / 4; fPar[t] = -1; }
                    fTouched.clear();
                    std::vector<int>& gCost = fG;
                    std::vector<int>& parent = fPar;
                    using QItem = std::pair<int, int>;
                    std::priority_queue<QItem, std::vector<QItem>, std::greater<QItem>> pq;
                    for (const auto& [tx, ty] : treeTiles) {
                        int id = idxB(tx, ty);
                        // Only branch from surface pipes (not ptg ends unless opening).
                        if (ptgDirAt[id] >= 0) continue;
                        int st = id * 9;
                        fTouched.push_back(st);
                        gCost[st] = 0;
                        pq.push({10 * (std::abs(gx - tx) + std::abs(gy - ty)), st});
                    }

                    const int goalId = idxB(gx, gy);
                    int goalSt = -1;
                    bool found = false;
                    int exp = 0;
                    while (!pq.empty() && exp < 100000) {
                        auto [f, st] = pq.top(); pq.pop();
                        if (st / 9 == goalId) { found = true; goalSt = st; break; }
                        int id = st / 9, ds = st % 9;
                        int x = bx0 + (id % bw), y = by0 + (id / bw);
                        if (f - 10 * (std::abs(gx - x) + std::abs(gy - y)) > gCost[st]) continue;
                        ++exp;

                        // 1-tile surface pipe step (after landing from a ptg hop, must exit straight in kDirs[ds-1]!)
                        for (int di = 0; di < 4; ++di) {
                            int d = kDirs[di];
                            if (ds >= 1 && ds <= 4 && d != kDirs[ds - 1]) continue;
                            int nx = x + dxOf(d), ny = y + dyOf(d);
                            if (!pipeSafeAt(fn.id, nx, ny)) continue;
                            if (loopWin) {
                                bool onPath = false;
                                int p = st;
                                for (int s = 0; s < loopWin && p >= 0; ++s, p = parent[p]) {
                                    int pid2 = p / 9;
                                    if (bx0 + (pid2 % bw) == nx && by0 + (pid2 / bw) == ny) { onPath = true; break; }
                                }
                                if (onPath) continue;
                            }
                            int nst = idxB(nx, ny) * 9 + 5 + di;
                            int ng = gCost[st] + 10 + fluidHist[idxB(nx, ny)];
                            if (ng < gCost[nst]) {
                                if (parent[nst] < 0) fTouched.push_back(nst);
                                gCost[nst] = ng;
                                parent[nst] = st;
                                pq.push({ng + 10 * (std::abs(gx - nx) + std::abs(gy - ny)), nst});
                            }
                        }
                        // pipe-to-ground hop: straight along entry direction (never on a terminal, fluid port, or after another ptg)
                        if (!treeTiles.count({x, y}) && fluidPinOwner[id] < 0 && ds >= 5) {
                            int d = kDirs[ds - 5];
                            {
                                int dIdx = dirIndex(d);
                                int axis = (d == Direction::East || d == Direction::West) ? 0 : 1;
                                if (ptgTunnel[axis][id] < 0)
                                for (int k = 2; k <= pipes.toGroundMax; ++k) {
                                    int ex = x + k * dxOf(d), ey = y + k * dyOf(d);
                                    if (!inB(ex, ey)) break;
                                    int mx = x + (k - 1) * dxOf(d), my = y + (k - 1) * dyOf(d);
                                    int mid = idxB(mx, my);
                                    if (ptgTunnel[axis][mid] >= 0 || banSpan[axis][mid] || (ptgDirAt[mid] >= 0 && (ptgDirAt[mid] == d || ptgDirAt[mid] == opposite(d)))) break;
                                    if (ex == gx && ey == gy || fluidPinOwner[idxB(ex, ey)] >= 0) continue; // keep terminals & fluid ports as surface pipes
                                    if (treeTiles.count({ex, ey}) || banSpan[axis][idxB(ex, ey)]) continue; // a hop lands on a new tile
                                    if (!pipeSafeAt(fn.id, ex, ey)) continue;
                                    if (ptgTunnel[axis][idxB(ex, ey)] >= 0) continue;
                                    if (loopWin) {
                                        bool onPath = false;
                                        int p = st;
                                        for (int s = 0; s < loopWin && p >= 0; ++s, p = parent[p]) {
                                            int pid2 = p / 9;
                                            if (bx0 + (pid2 % bw) == ex && by0 + (pid2 / bw) == ey) { onPath = true; break; }
                                        }
                                        if (onPath) continue;
                                    }
                                    int est = idxB(ex, ey) * 9 + (dIdx + 1);
                                    int ng = gCost[st] + 10 * k + 18 + fluidHist[idxB(ex, ey)];
                                    if (ng < gCost[est]) {
                                        if (parent[est] < 0) fTouched.push_back(est);
                                        gCost[est] = ng;
                                        parent[est] = st;
                                        pq.push({ng + 10 * (std::abs(gx - ex) + std::abs(gy - ey)), est});
                                    }
                                }
                            }
                        }
                    }
                    work += exp;
                    if (!found) {
                        if (synthDbg) {
                            int seen = 0; for (int v : gCost) seen += v < INT_MAX / 4;
                            std::cerr << "  fluid A* miss: term " << ti << "/" << terms.size() << " goal (" << gx << "," << gy << ") exp=" << exp
                                      << " states=" << seen << " tree=" << treeTiles.size() << " attempt=" << attempt << "\n";
                            for (int yy = gy - 4; yy <= gy + 6; ++yy) {
                                std::cerr << "   ";
                                for (int xx = gx - 4; xx <= gx + 4; ++xx) {
                                    if (!inB(xx, yy)) { std::cerr << " #"; continue; }
                                    int best = INT_MAX / 4, bd = -1;
                                    for (int k = 0; k < 9; ++k) if (gCost[idxB(xx, yy) * 9 + k] < best) { best = gCost[idxB(xx, yy) * 9 + k]; bd = k; }
                                    std::cerr << ' ' << (bd < 0 ? '.' : char('0' + bd));
                                }
                                std::cerr << '\n';
                            }
                        }
                        failedNet = fn.id; break;
                    }

                    path.clear();
                    for (int cur = goalSt; cur >= 0; cur = parent[cur])
                        path.push_back(cur / 9 * 5 + (cur % 9 >= 1 && cur % 9 <= 4 ? cur % 9 : 0));
                    std::reverse(path.begin(), path.end());
                    if (!loopWin && pathCrosses(path)) { loopWin = 24; continue; }
                    if (!banOverlappingHop(path, bx0, by0, bw, banSpan)) break;
                    if (attempt >= 8) { failedNet = fn.id; break; }
                    }

                    if (failedNet >= 0) break;
                    // Reconstruct fluid path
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
        if (failedNet < 0) break;
        if (synthDbg) {
            const FluidNet& bad = fluidNets[failedNet];
            std::cerr << "SYNTH_FLUID_FAIL pass=" << fpass << " fluid=" << bad.fluid << " ext=" << bad.external
                      << " src=" << bad.sources.size() << " sink=" << bad.sinks.size() << " board=" << bw << "x" << bh << "\n";
            int fx0 = INT_MAX, fy0 = INT_MAX, fx1 = INT_MIN, fy1 = INT_MIN;
            for (const auto* ts : {&bad.sources, &bad.sinks})
                for (const auto& [tx, ty] : *ts) { fx0 = std::min(fx0, tx); fy0 = std::min(fy0, ty); fx1 = std::max(fx1, tx); fy1 = std::max(fy1, ty); }
            std::vector<char> reach(gridSize, 0); // surface steps only, from every sink
            std::vector<int> bfs;
            for (const auto& [tx, ty] : bad.sinks) if (inB(tx, ty)) { reach[idxB(tx, ty)] = 1; bfs.push_back(idxB(tx, ty)); }
            for (size_t qi = 0; qi < bfs.size(); ++qi) {
                int x = bx0 + bfs[qi] % bw, y = by0 + bfs[qi] / bw;
                for (int di = 0; di < 4; ++di) {
                    int nx = x + dxOf(kDirs[di]), ny = y + dyOf(kDirs[di]);
                    if (!inB(nx, ny) || reach[idxB(nx, ny)] || !pipeSafeAt(bad.id, nx, ny)) continue;
                    reach[idxB(nx, ny)] = 1; bfs.push_back(idxB(nx, ny));
                }
            }
            std::cerr << "  reach from sinks: " << bfs.size() << " tiles";
            {   // with straight pipe-to-ground hops (no entry-direction rules)
                std::vector<char> r2(gridSize, 0); std::vector<int> q2;
                for (const auto& [tx, ty] : bad.sinks) if (inB(tx, ty)) { r2[idxB(tx, ty)] = 1; q2.push_back(idxB(tx, ty)); }
                for (size_t qi = 0; qi < q2.size(); ++qi) {
                    int x = bx0 + q2[qi] % bw, y = by0 + q2[qi] / bw;
                    for (int di = 0; di < 4; ++di)
                        for (int k = 1; k <= pipes.toGroundMax; ++k) {
                            int nx = x + k * dxOf(kDirs[di]), ny = y + k * dyOf(kDirs[di]);
                            if (!inB(nx, ny)) break;
                            int axis = (kDirs[di] == Direction::East || kDirs[di] == Direction::West) ? 0 : 1;
                            if (k > 1 && ptgTunnel[axis][idxB(x + (k - 1) * dxOf(kDirs[di]), y + (k - 1) * dyOf(kDirs[di]))] >= 0) break;
                            if (r2[idxB(nx, ny)] || !pipeSafeAt(bad.id, nx, ny)) continue;
                            r2[idxB(nx, ny)] = 1; q2.push_back(idxB(nx, ny));
                        }
                }
                bool hit = false;
                for (const auto& [tx, ty] : bad.sources) hit = hit || (inB(tx, ty) && r2[idxB(tx, ty)]);
                std::cerr << ", with hops: " << q2.size() << (hit ? " (reaches a source)" : " (no source)") << "\n";
            }
            for (int yy = fy0 - 6; yy <= fy1 + 6; ++yy) {
                for (int xx = fx0 - 6; xx <= fx1 + 6; ++xx) {
                    if (inB(xx, yy) && reach[idxB(xx, yy)] && staticOcc[idxB(xx, yy)] == 0 && tileFluid[idxB(xx, yy)] < 0) { std::cerr << 'r'; continue; }
                    bool src = false, snk = false;
                    for (const auto& t : bad.sources) src = src || (t.first == xx && t.second == yy);
                    for (const auto& t : bad.sinks) snk = snk || (t.first == xx && t.second == yy);
                    const int q = inB(xx, yy) ? idxB(xx, yy) : -1;
                    std::cerr << (src ? 'S' : snk ? 'G' : q < 0 ? '#' : staticOcc[q] == 1 ? 'M' : staticOcc[q] == 2 ? 'I'
                                  : pipeOcc[q] == 5 ? 'b' : tileFluid[q] >= 0 ? char('a' + tileFluid[q] % 20)
                                  : fluidPinOwner[q] >= 0 ? 'P' : pipeForbidden[q] ? 'x' : pipeOcc[q] ? char('0' + pipeOcc[q]) : '.');
                }
                std::cerr << '\n';
            }
        }
        if (fpass + 1 >= kFluidPasses) return fallbackDense("fluid_route_fail");
        {
            const FluidNet& bad = fluidNets[failedNet];
            int fx0 = INT_MAX, fy0 = INT_MAX, fx1 = INT_MIN, fy1 = INT_MIN;
            for (const auto* ts : {&bad.sources, &bad.sinks})
                for (const auto& [tx, ty] : *ts) { fx0 = std::min(fx0, tx); fy0 = std::min(fy0, ty); fx1 = std::max(fx1, tx); fy1 = std::max(fy1, ty); }
            for (int yy = fy0 - 3; yy <= fy1 + 3; ++yy)
                for (int xx = fx0 - 3; xx <= fx1 + 3; ++xx)
                    if (inB(xx, yy)) fluidHist[idxB(xx, yy)] += 8;
            auto it = std::find(fluidOrder.begin(), fluidOrder.end(), failedNet);
            std::rotate(fluidOrder.begin(), it, it + 1);
        }
        }

    }

    // ---- 5. Emit Entities, Connections, and finishLayout -----------------------
    LayoutInfo info;
    info.warnings = machineWarnings;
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
        if (m.idle) continue;
        BlueprintEntity e;
        e.name = m.machine.blueprintName;
        e.x = m.x + m.w / 2.0;
        e.y = m.y + m.h / 2.0;
        e.direction = m.dir;
        e.mirror = m.mirror;
        e.recipe = m.stage->recipeId; // none for a flare stack: like any furnace it takes what comes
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
    struct ProductEnd { int net, x, y; };
    std::vector<ProductEnd> productEnds; // final product belts to label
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
        } else if (net.consPins.empty() && !net.prodPins.empty() && !net.item.empty() && !netRoutes[ni].empty() &&
                   (!io || !io->exports.count(net.item))) {
            productEnds.push_back({ni, netRoutes[ni].back().x, netRoutes[ni].back().y});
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
        if (fn.hasExp && fn.outlet) {
            BlueprintEntity lbl;
            lbl.name = "display-panel";
            lbl.x = (fn.expX + 1) + 0.5;
            lbl.y = fn.expY + 0.5;
            lbl.direction = Direction::North;
            char buf[96];
            snprintf(buf, sizeof(buf), "%s %.1f/s out", getItemName(fluidOf(fn.fluid)).c_str(), fn.totalRate);
            lbl.text = buf;
            lbl.iconName = stripPrefix(fluidOf(fn.fluid));
            lbl.iconType = "fluid";
            emit(lbl, fn.expX + 1, fn.expY, 1, 1);
        } else if (fn.hasExp) {
            info.ports.push_back({fn.fluid, true, false, fn.expX + 1, fn.expY, "", ""});
        }
        if (!fn.sources.empty()) {
            LayoutConnection conn;
            conn.itemId = fluidOf(fn.fluid);
            conn.external = fn.external;
            conn.byproduct = isApart(fn.fluid);
            conn.from = fn.outlet && fn.hasExp ? std::make_pair(fn.expX, fn.expY) : fn.sources.front();
            if (!fn.outlet)
                for (const auto& t : fn.sinks) conn.to.push_back(t);
            info.connections.push_back(std::move(conn));
        }
    }

    // Label the end of each final product belt so the player can spot where to pull it
    // off. Done last: a label placed earlier took tiles that later belts and pipes use.
    for (const auto& [ni, endX, endY] : productEnds) {
        const auto& net = nets[ni];
        auto tileFree = [&](int x, int y) {
            for (const auto& f : info.footprints)
                if (x >= f[0] && x < f[0] + f[2] && y >= f[1] && y < f[1] + f[3]) return false;
            return true;
        };
        for (int d : {Direction::East, Direction::South, Direction::North, Direction::West}) {
            const int lx = endX + dxOf(d), ly = endY + dyOf(d);
            if (!tileFree(lx, ly)) continue;
            // An end at the edge keeps its way out free; inside the box or not at all.
            if (net.hasOut && (d == net.outDir || lx < -boxL || ly < -boxT || lx >= maxX + boxR || ly >= maxY + boxB)) continue;
            BlueprintEntity lbl;
            lbl.name = "display-panel";
            lbl.x = lx + 0.5;
            lbl.y = ly + 0.5;
            lbl.direction = Direction::North;
            char buf[96];
            snprintf(buf, sizeof(buf), "OUT: %s %.1f/s", getItemName(net.item).c_str(), net.totalRate);
            lbl.text = buf;
            lbl.iconName = stripPrefix(net.item);
            lbl.iconType = "item";
            emit(lbl, lx, ly, 1, 1);
            break;
        }
    }

    // Factorio 2.x carries no fluid in a pipe network whose bounding box exceeds the
    // pipeline extent (measured: 320 tiles). Nothing here takes a pump, so a layout
    // with such a network is no layout: a later attempt or the dense one takes over
    // (a 395-tile-wide cluster's own pipes sank the whole hierarchical layout).
    if (!fluidNets.empty() && splitPipeNetworks(info, {}, {}, pipesFor(settings.surface))) return fallbackDense("fluid_span_limit");

    if (placed) {
        int x0 = 0, y0 = 0, x1 = maxX, y1 = maxY;
        for (const auto& f : info.footprints) {
            x0 = std::min(x0, f[0]); y0 = std::min(y0, f[1]);
            x1 = std::max(x1, f[0] + f[2]); y1 = std::max(y1, f[1] + f[3]);
        }
        placed->pos.clear();
        for (const auto& m : macros) placed->pos.push_back({m.x, m.y});
        placed->left = -x0; placed->top = -y0; placed->right = x1 - maxX; placed->bottom = y1 - maxY;
        placed->pins.clear();
        for (const Net& net : nets)
            for (const auto* ps : {&net.prodPins, &net.consPins})
                for (int pid : *ps) {
                    const Pin& p = pins[pid];
                    const Macro& m = macros[p.macroIdx];
                    placed->pins[{p.macroIdx, net.item, p.isOutput}].push_back({p.insX - m.x, p.insY - m.y, p.beltX - m.x, p.beltY - m.y});
                }
        placed->steps = work;
        placed->attempt = cfg; placed->optimizing = optimizing; placed->insPerItem = kInsPerItem; placed->cells = useCells; placed->laneOver = laneOver;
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
                                      const GlobalSettings& settings) const {
    std::shared_future<LayoutInfo> denseLine;
    LayoutInfo first = synthLayout(stages, machineSelections, settings, false, &denseLine);
    // Dense clusters are often the tighter line: on 383 realistic hierarchical targets
    // they had the smaller footprint in 74 of 135 lines joined from 2D clusters. Kept
    // only without more overloaded belts, that cut the footprint by 5.9% overall.
    // Building them costs no 2D search. A line that fell back already tried them.
    const std::string hier = "Hierarchical 2D (";
    if (first.layoutFallback || first.layoutBadge.rfind(hier, 0) != 0 || first.layoutBadge.rfind(hier + "0/", 0) == 0) return first;
    LayoutInfo dense = denseLine.valid() ? denseLine.get() : synthLayout(stages, machineSelections, settings, true);
    if (dense.layoutFallback || !dense.error.empty() || dense.entities.empty()) return first;
    auto overloaded = [&](const LayoutInfo& l) {
        int n = 0;
        for (const auto& b : analyzeLoad(l, stages, *this).belts) n += b.flow > b.cap * 1.001;
        return n;
    };
    auto area = [](const LayoutInfo& l) {
        int x0 = INT_MAX, y0 = INT_MAX, x1 = INT_MIN, y1 = INT_MIN;
        for (const auto& f : l.footprints) {
            x0 = std::min(x0, f[0]); y0 = std::min(y0, f[1]);
            x1 = std::max(x1, f[0] + f[2]); y1 = std::max(y1, f[1] + f[3]);
        }
        return l.footprints.empty() ? 0.0 : static_cast<double>(x1 - x0) * (y1 - y0);
    };
    const int oFirst = overloaded(first), oDense = overloaded(dense);
    if (oDense != oFirst) return oDense < oFirst ? dense : first;
    const double aFirst = area(first), aDense = area(dense);
    if (aDense != aFirst) return aDense < aFirst ? dense : first;
    return dense.entities.size() < first.entities.size() ? dense : first;
}

LayoutInfo DataProcessor::synthLayout(const std::vector<ProductionStage>& stages,
                                      const std::unordered_map<std::string, std::string>& machineSelections,
                                      const GlobalSettings& settings, bool denseClusters,
                                      std::shared_future<LayoutInfo>* denseLine) const {
    const bool synthDbg = std::getenv("FBPG_SYNTH_DEBUG") != nullptr;
    int synthClusters2D = 0;
    bool clustersBuilt = false;
    auto fallbackDense = [&](const char* why = "") {
        if (synthDbg && why && *why) std::cerr << "HIER_FALLBACK: " << why << std::endl;
        // 2D clusters pack their ports and belts tighter than dense ones: when
        // they cannot be joined, join the same clusters laid out densely.
        // Dense clusters take each item through one port belt, so the retry can
        // overload a belt the whole line laid out densely would not: keep the
        // one with fewer belts over capacity.
        auto overloaded = [&](const LayoutInfo& l) {
            int n = 0;
            for (const auto& b : analyzeLoad(l, stages, *this).belts) n += b.flow > b.cap * 1.001;
            return n;
        };
        std::optional<LayoutInfo> retry;
        if (clustersBuilt && synthClusters2D > 0 && !denseClusters) {
            retry = denseLine && denseLine->valid() ? denseLine->get() : synthLayout(stages, machineSelections, settings, true);
            if (!retry->layoutFallback && overloaded(*retry) == 0) return *retry;
        }
        GlobalSettings fb = settings;
        fb.layoutMode = 2;
        LayoutInfo fbInfo = fb.squareFold ? foldLayout(stages, machineSelections, fb)
                                          : layoutBest(stages, machineSelections, fb, nullptr, true);
        fbInfo.layoutFallback = true;
        fbInfo.layoutBadge = std::string("Dense fallback") + (why && *why ? " (" + std::string(why) + ")" : "");
        if (retry && !retry->layoutFallback && (!fbInfo.error.empty() || overloaded(*retry) <= overloaded(fbInfo))) return *retry;
        return fbInfo;
    };
    if (stages.empty()) return fallbackDense();

    // The 2D router carries one item per belt: a stage with solid by-products is laid out
    // densely, where filter inserters sort them onto a belt of their own.
    auto byProducts = [&](const std::vector<ProductionStage>& s) {
        return std::any_of(s.begin(), s.end(), [&](const ProductionStage& st) { return hasSolidByProducts(st); });
    };
    // A dense column feeds a machine 6 solid ingredients at most (3 belts, an item a lane).
    // A recipe with more only works in the 2D layout, where each has an inserter of its
    // own; it gets a cluster for itself, so nothing else can make that one fail.
    auto manyInputs = [&](const ProductionStage& st) {
        auto rit = m_recipes.find(st.recipeId);
        if (rit == m_recipes.end() || !rit->second.contains("in") || !rit->second["in"].is_object()) return false;
        int n = 0;
        for (auto el = rit->second["in"].begin(); el != rit->second["in"].end(); ++el) n += !isFluid(el.key());
        return n > 6;
    };
    auto denseByProducts = [&]() {
        LayoutInfo l = fallbackDense();
        l.layoutFallback = false;
        l.layoutBadge = "Dense (sorts by-products)";
        return l;
    };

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
    if (byProducts(stages) && totalMachines <= 36) return denseByProducts();
    if (totalMachines <= 60 && !byProducts(stages)) {
        LayoutInfo single = synthLayoutCore(stages, machineSelections, settings, nullptr, true);
        if (!single.layoutFallback && single.error.empty() && !single.entities.empty()) return single;
        if (totalMachines <= 36) return single;
    }

    // ---- Hierarchical 2D Cluster Synthesis (for 37..2000 machine chains) -----
    constexpr int kMaxClusterMach = 28;
    // A stage too large for one cluster is split into parts that each make at
    // most one belt of its item, every part a cluster of its own: one cluster
    // past kMaxSynthMachines was laid out densely, which carries an item on one
    // belt row however much of it there is (copper plate at 500/s on a 90/s belt).
    std::vector<ProductionStage> parts;
    std::vector<int> partCounts;
    std::unordered_map<std::string, double> mergedRate; // item -> whole stage's rate, parts merge
    double beltCap = 0.0; // the most one belt between clusters carries
    std::vector<std::vector<ProductionStage>> clusters;
    int nClust = 0;
    std::unordered_map<std::string, int> producerCluster; // the last one, for a split stage
    std::unordered_map<std::string, std::vector<int>> producerClusters;
    std::map<std::pair<int, std::string>, int> feedingPart; // (consuming cluster, item) -> producing cluster
    std::map<std::pair<int, std::string>, int> mergesInto; // (producing cluster, item) -> the part whose belt it joins
    std::map<std::pair<int, std::string>, double> trunkRate; // (producing cluster, item) -> what its belt carries, merged parts included
    std::map<std::string, int> minParts; // item -> parts its consumers need, found by matching them
    // Cuts the line into clusters and gives each split stage's consumers their part.
    // Returns true when some stage needs more parts (minParts): cut again.
    auto cutLine = [&]() -> bool {
    parts.clear(); partCounts.clear(); mergedRate.clear(); clusters.clear();
    producerCluster.clear(); producerClusters.clear(); feedingPart.clear(); mergesInto.clear(); trunkRate.clear();
    bool again = false;
    {
        const bool space = settings.surface == Surface::Space;
        const std::string spaceBelt = spaceBeltName();
        const double maxBeltSpeed = !settings.maxBelt.empty() ? getBeltSpeed(settings.maxBelt) : 0.0;
        double fastest = 0.0;
        for (const auto& item : m_data["items"]) {
            if (!item.contains("belt") || !item["belt"].contains("speed")) continue;
            const std::string name = stripPrefix(item.value("id", ""));
            const double speed = item["belt"]["speed"].get<double>();
            if (name.find("transport-belt") == std::string::npos) continue;
            if (space ? (spaceBelt.empty() || name != spaceBelt) : (name.find("space") != std::string::npos || (maxBeltSpeed > 0.0 && speed > maxBeltSpeed + 1e-9))) continue;
            fastest = std::max(fastest, speed);
        }
        const double cap = (fastest > 0.0 ? fastest : 15.0) * 0.95; // as a cluster fills its belts
        beltCap = cap;
        for (size_t i = 0; i < stages.size(); ++i) {
            const ProductionStage& st = stages[i];
            // The most of one solid item the stage moves: its output, or an input.
            double busiest = isFluid(st.itemId) ? 0.0 : st.targetRate;
            auto rit0 = m_recipes.find(st.recipeId);
            if (rit0 != m_recipes.end() && rit0->second.contains("in") && rit0->second.contains("out")) {
                const auto& r = rit0->second;
                double made = 0.0;
                if (r["out"].contains(st.itemId)) made = r["out"][st.itemId].get<double>();
                if (made > 1e-9) {
                    const double crafts = st.targetRate / made;
                    for (auto el = r["in"].begin(); el != r["in"].end(); ++el)
                        if (!isFluid(el.key())) busiest = std::max(busiest, crafts * el.value().get<double>());
                }
            }
            int k = 1;
            if (stageCounts[i] >= 2 && busiest > cap)
                k = std::min(stageCounts[i], static_cast<int>(std::ceil(busiest / cap - 1e-9)));
            // A fluid stage carries no belt to fill, but one cluster of all its machines
            // stands as a tower (hydrogen at 1700/s: 90 electrolysers, 865 tiles tall) and its
            // pipe outgrows what a pipe network carries. Its parts' exports join one pipe.
            if (isFluid(st.itemId) && i + 1 < stages.size() && stageCounts[i] > kMaxClusterMach)
                k = std::max(k, (stageCounts[i] + kMaxClusterMach - 1) / kMaxClusterMach);
            // So does a solid stage below one belt (engine units at 40/s: 320 machines in
            // one 967-tile column). Its parts leave on belts that merge into the first
            // one, which is laid for the whole stage (StripIO::exportRate).
            if (!isFluid(st.itemId) && k == 1 && i + 1 < stages.size() && stageCounts[i] > kMaxClusterMach) {
                k = (stageCounts[i] + kMaxClusterMach - 1) / kMaxClusterMach;
                mergedRate[st.itemId] = st.targetRate;
            }
            if (auto mp = minParts.find(st.itemId); mp != minParts.end() && k > 1) k = std::max(k, std::min(stageCounts[i], mp->second));
            for (int j = 0; j < k; ++j) {
                ProductionStage part = st;
                part.targetRate = st.targetRate / k;
                part.machinesExact = st.machinesExact / k;
                int c = stageCounts[i];
                if (k > 1) {
                    auto rit = m_recipes.find(part.recipeId);
                    MachineInfo mi;
                    c = std::max(0, computeStageMachines(part, rit->second, machineSelections, settings, mi));
                }
                parts.push_back(std::move(part));
                partCounts.push_back(c);
            }
        }
    }
    {
        int curMach = 0;
        clusters.emplace_back();
        for (size_t i = 0; i < parts.size(); ++i) {
            // A part of a split stage is a cluster of its own.
            const bool split = (i > 0 && parts[i - 1].itemId == parts[i].itemId && parts[i - 1].recipeId == parts[i].recipeId) ||
                               (i + 1 < parts.size() && parts[i + 1].itemId == parts[i].itemId && parts[i + 1].recipeId == parts[i].recipeId);
            if (!clusters.back().empty() && (split || manyInputs(parts[i]) || curMach + partCounts[i] > kMaxClusterMach)) {
                clusters.emplace_back();
                curMach = 0;
            }
            clusters.back().push_back(parts[i]);
            curMach += partCounts[i];
            if (split || manyInputs(parts[i])) curMach = kMaxClusterMach + 1; // nothing joins it
        }
    }
    nClust = static_cast<int>(clusters.size());
    for (int ci = 0; ci < nClust; ++ci) {
        for (const auto& st : clusters[ci]) { producerCluster[st.itemId] = ci; producerClusters[st.itemId].push_back(ci); }
    }
    // Each cluster that takes a split stage's item gets it from one part. Give every
    // part the consumers it is to feed and the rate they need: equal parts left one
    // short with two big consumers while another's surplus had no way there.
    // A consumer needing more than a part makes, or fewer consumers than parts: each
    // consumer gets parts of its own, which merge into one belt on the way.
    // Consumers come after their producers, so from the last cluster back.
    for (int ci = nClust - 1; ci >= 0; --ci) {
        const std::string item = clusters[ci][0].itemId;
        const std::vector<int>& prod = producerClusters[item];
        if (prod.size() < 2 || prod.back() != ci || isFluid(item)) continue;
        bool wholeParts = true; // several recipes for one item: leave them
        for (int pc : prod) wholeParts = wholeParts && clusters[pc].size() == 1 && clusters[pc][0].recipeId == clusters[ci][0].recipeId;
        if (!wholeParts) continue;
        std::vector<std::pair<double, int>> need;
        double made = 0.0, wanted = 0.0;
        for (int pc : prod) made += clusters[pc][0].targetRate;
        for (int cj = ci + 1; cj < nClust; ++cj) {
            double r = 0.0;
            for (const auto& st : clusters[cj]) {
                auto rit = m_recipes.find(st.recipeId);
                if (rit == m_recipes.end() || !rit->second.contains("in") || !rit->second["in"].contains(item)) continue;
                const double yield = netYield(rit->second, st.itemId) * (1.0 + std::max(0.0, st.productivityBonus));
                if (yield > 1e-9) r += st.targetRate / yield * std::max(0.0, -netYield(rit->second, item));
            }
            if (r > 1e-9) { need.push_back({r, cj}); wanted += r; }
        }
        if (synthDbg) {
            std::cerr << "HIER_NEED " << item << " parts " << prod.size() << " make " << made << "/s, belt " << beltCap << ":";
            for (const auto& [r, cj] : need) std::cerr << " " << cj << "=" << r;
            std::cerr << std::endl;
        }
        if (need.empty()) continue;
        if (std::any_of(need.begin(), need.end(), [&](const auto& n) { return n.first > beltCap + 1e-9; })) continue;
        std::stable_sort(need.begin(), need.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        // A part may fill a belt with its item or with its busiest ingredient, no more.
        double perItem = 1.0;
        const json& rec = m_recipes.at(clusters[ci][0].recipeId);
        const double yield = netYield(rec, item);
        if (yield > 1e-9 && rec.contains("in"))
            for (auto el = rec["in"].begin(); el != rec["in"].end(); ++el)
                if (!isFluid(el.key())) perItem = std::max(perItem, el.value().get<double>() / yield);
        const double partMax = beltCap / 0.95 / perItem;
        std::vector<double> load(prod.size(), 0.0);
        if (need.size() < prod.size() || need[0].first > partMax * 1.001) {
            std::vector<int> n; // parts for each consumer
            int sum = 0;
            for (const auto& [r, cj] : need) { n.push_back(std::max(1, static_cast<int>(std::ceil(r / partMax - 1e-3)))); sum += n.back(); }
            const int np = static_cast<int>(prod.size());
            if (sum > np) {
                if (sum <= 2 * np + 2 && minParts[item] < sum) { minParts[item] = sum; again = true; }
                continue;
            }
            for (; sum < np; ++sum) { // the spare ones where a part has the most to make
                size_t b = 0;
                for (size_t k = 1; k < need.size(); ++k) if (need[k].first / n[k] > need[b].first / n[b]) b = k;
                ++n[b];
            }
            size_t j = 0;
            for (size_t k = 0; k < need.size(); ++k) {
                const int trunk = prod[j];
                feedingPart[{need[k].second, item}] = trunk;
                trunkRate[{trunk, item}] = need[k].first + std::max(0.0, made - wanted) * n[k] / np;
                for (int p = 0; p < n[k]; ++p, ++j) {
                    load[j] = need[k].first / n[k];
                    if (p > 0) mergesInto[{prod[j], item}] = trunk;
                }
            }
        } else {
            for (const auto& [r, cj] : need) {
                const size_t j = std::min_element(load.begin(), load.end()) - load.begin();
                load[j] += r;
                feedingPart[{cj, item}] = prod[j];
            }
            // Consumers that do not fit onto the parts' belts (three of 48/s on two of 90/s)
            // need another part; with one each they always fit.
            const int more = static_cast<int>(prod.size()) + 1;
            if (*std::max_element(load.begin(), load.end()) > partMax * 1.001 && more <= static_cast<int>(need.size()) && minParts[item] < more) {
                minParts[item] = more;
                again = true;
            }
        }
        for (size_t j = 0; j < prod.size(); ++j) {
            ProductionStage& part = clusters[prod[j]][0];
            const double rate = std::min(partMax, load[j] + std::max(0.0, made - wanted) / prod.size());
            if (synthDbg) std::cerr << "HIER_PART " << item << " cluster " << prod[j] << ": was " << part.targetRate << "/s, now " << rate << "/s, consumers take " << load[j] << "/s, at most " << partMax << std::endl;
            part.machinesExact *= rate / part.targetRate;
            part.targetRate = rate;
        }
    }
    return again;
    };
    for (int round = 0; cutLine() && round < 32; ++round) {}
    if (clusters.size() <= 1 && byProducts(stages)) return denseByProducts();
    if (clusters.size() <= 1) return synthLayoutCore(stages, machineSelections, settings, nullptr, true);

    // Compute StripIO for each cluster (what it must import from earlier clusters
    // and export to later clusters).
    std::vector<StripIO> ios(nClust);
    const auto sharedBy = sharedFluidByProducts(stages);
    for (int ci = 0; ci < nClust; ++ci) {
        ios[ci].bottom = (ci == 0);
        ios[ci].sharedByProducts = sharedBy;
        for (const auto& st : clusters[ci]) {
            auto rit = m_recipes.find(st.recipeId);
            if (rit == m_recipes.end() || !rit->second.contains("in")) continue;
            for (auto el = rit->second["in"].begin(); el != rit->second["in"].end(); ++el) {
                const std::string& ing = el.key();
                auto pit = producerClusters.find(ing);
                if (pit == producerClusters.end()) continue;
                for (int pc : pit->second)
                    if (pc < ci) {
                        ios[ci].imports.insert(ing);
                        ios[pc].exports.insert(ing);
                    }
            }
        }
        for (const auto& imp : ios[ci].imports) ios[ci].importOrder.push_back(imp);
    }
    for (const auto& [it, rate] : mergedRate)
        for (int pc : producerClusters[it])
            if (ios[pc].exports.count(it) && !mergesInto.count({pc, it})) ios[pc].exportRate[it] = rate;
    for (const auto& [at, rate] : trunkRate)
        if (ios[at.first].exports.count(at.second)) ios[at.first].exportRate[at.second] = rate;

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
    GlobalSettings clusterSettings = settings;
    if (clusterSettings.synthKeepBest && nClust > 1)
        clusterSettings.synthTimeBudget = std::max(2.0, settings.synthTimeBudget / static_cast<double>(nClust));
    auto synthCluster = [&](int ci) {
        if ((denseClusters && !manyInputs(clusters[ci][0])) || byProducts(clusters[ci])) {
            LayoutInfo none;
            none.error = "dense";
            return none;
        }
        GlobalSettings own = clusterSettings;
        // The dense layout is no way out here, and an attempt at one stage takes little time.
        if (manyInputs(clusters[ci][0])) own.synthMaxAttempts = std::max(own.synthMaxAttempts, 16);
        return synthLayoutCore(clusters[ci], machineSelections, own, &ios[ci], false);
    };
    // The 2D layouts depend on nothing but their own cluster, so they are computed side
    // by side. (The optimize search already uses every core for one cluster.)
    std::vector<LayoutInfo> ahead(nClust);
    std::vector<char> stale(nClust, 0); // its imports or exports changed since
    if (!clusterSettings.synthKeepBest) {
        // The parts of a split stage are often alike: one of them is laid out for all. The
        // largest go first, so none is left running alone at the end.
        std::vector<int> like(nClust), todo;
        std::vector<double> size(nClust, 0.0);
        for (int ci = 0; ci < nClust; ++ci) {
            for (const auto& st : clusters[ci]) size[ci] += std::ceil(st.machinesExact);
            like[ci] = ci;
            for (int cj : todo)
                if (std::equal(clusters[ci].begin(), clusters[ci].end(), clusters[cj].begin(), clusters[cj].end(), sameStage) && sameIO(ios[ci], ios[cj])) { like[ci] = cj; break; }
            if (like[ci] == ci) todo.push_back(ci);
        }
        std::stable_sort(todo.begin(), todo.end(), [&](int a, int b) { return size[a] > size[b]; });
        std::atomic<size_t> next{0};
        auto worker = [&] {
            const SynthThread counted;
            for (size_t k = next.fetch_add(1); k < todo.size(); k = next.fetch_add(1)) ahead[todo[k]] = synthCluster(todo[k]);
        };
        std::vector<std::thread> pool;
        const int nThreads = std::min(static_cast<int>(todo.size()), synthThreadLimit());
        for (int t = 0; t < nThreads; ++t) pool.emplace_back(worker);
        for (auto& th : pool) th.join();
        for (int ci = 0; ci < nClust; ++ci) if (like[ci] != ci) ahead[ci] = ahead[like[ci]];
    } else {
        std::fill(stale.begin(), stale.end(), 1);
    }
    for (int ci = 0; ci < nClust; ++ci) {
        LayoutInfo li = stale[ci] ? synthCluster(ci) : std::move(ahead[ci]);
        if (!li.error.empty() || li.entities.empty() || li.overlaps > 0) {
            li = layoutBest(clusters[ci], machineSelections, denseCluster, &ios[ci], false);
        } else {
            ++synthClusters2D;
        }
        if (!li.error.empty() || li.entities.empty() || li.overlaps > 0) return fallbackDense("cluster_build_fail");
        // A recipe whose fluids the cluster left for the player exports nothing
        // through a pipe: its later consumers take that fluid as an external
        // input, as in a single dense layout.
        for (const std::string& rid : li.unpipedRecipes)
            for (const auto& st : clusters[ci]) {
                if (st.recipeId != rid || !isFluid(st.itemId) || !ios[ci].exports.count(st.itemId)) continue;
                bool ported = false;
                for (const auto& p : li.ports) ported |= !p.import && !p.byproduct && p.item == st.itemId;
                if (ported) continue;
                ios[ci].exports.erase(st.itemId);
                for (int cj = ci + 1; cj < nClust; ++cj)
                    if (ios[cj].imports.erase(st.itemId)) {
                        stale[cj] = 1;
                        ios[cj].importOrder.erase(std::remove(ios[cj].importOrder.begin(), ios[cj].importOrder.end(), st.itemId),
                                                  ios[cj].importOrder.end());
                    }
            }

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
        if (std::getenv("FBPG_SYNTH_DEBUG")) {
            int nm = 0;
            for (const auto& f : li.footprints) nm += f[2] >= 2 && f[3] >= 2;
            std::cerr << "HIER_CLUSTER " << ci << " " << cb.w() << "x" << cb.h() << " machines~" << nm << " "
                      << (li.layoutBadge.empty() ? std::string("mode2") : li.layoutBadge) << " :";
            for (const auto& st : clusters[ci]) std::cerr << " " << st.itemId << "@" << st.targetRate;
            std::cerr << "\n";
        }
        cb.info = std::move(li);
        totalArea += static_cast<double>(cb.w()) * cb.h();
        maxBlockW = std::max(maxBlockW, cb.w());
        blocks[ci] = std::move(cb);
    }
    clustersBuilt = true;
    // The same line from dense clusters is needed either way: to compare with, or because
    // these cannot be joined. The routing ahead uses one core, so lay it out meanwhile.
    if (denseLine && synthClusters2D > 0)
        *denseLine = std::async(std::launch::async, [this, st = &stages, ms = &machineSelections, se = &settings] {
            const SynthThread counted;
            return synthLayout(*st, *ms, *se, true);
        }).share();

    // ---- 2D Skyline Floorplanning of Cluster Blocks (area + link length) -----
    // Free tiles between cluster blocks. The routes between clusters also run around
    // the blocks and under them, so wide corridors mostly cost footprint: on 383
    // realistic hierarchical targets 3 tiles (instead of 6-8) cut the footprint by 7%
    // with as many layouts joined; at 1 or 0, 6 and 10 more failed to join.
    const int kCorridor = 3;
    struct PlacedRect { int x, y, w, h; };
    std::vector<int> topoOrder(nClust), areaOrder(nClust);
    std::iota(topoOrder.begin(), topoOrder.end(), 0);
    std::iota(areaOrder.begin(), areaOrder.end(), 0);
    std::sort(areaOrder.begin(), areaOrder.end(), [&](int a, int b) {
        int aa = blocks[a].w() * blocks[a].h(), ab = blocks[b].w() * blocks[b].h();
        if (aa != ab) return aa > ab;
        return blocks[a].h() > blocks[b].h();
    });

    // Item links between clusters: an import port and the export ports of its
    // producer, in block coordinates. Routes leave exports eastward and enter
    // imports from the west, so a consumer west of its producer costs a detour.
    struct Link { int a, b; int ax, ay; std::vector<std::pair<int, int>> bs; }; // a imports from b
    std::vector<Link> links;
    for (int ci = 0; ci < nClust; ++ci)
        for (const auto& p : blocks[ci].info.ports) {
            if (!p.import) continue;
            auto pit = producerClusters.find(p.item);
            if (pit == producerClusters.end()) continue;
            for (int pc : pit->second) {
                if (pc == ci) continue;
                Link l{ci, pc, p.x - blocks[ci].x0, p.y - blocks[ci].y0, {}};
                for (const auto& q : blocks[pc].info.ports)
                    if (!q.import && !q.byproduct && q.item == p.item) l.bs.push_back({q.x - blocks[pc].x0, q.y - blocks[pc].y0});
                if (!l.bs.empty()) links.push_back(std::move(l));
            }
        }
    // Weight of a link tile against a tile of bounding area. On the sample's
    // hierarchical targets 2 gave fewer entities (-2.5%), a smaller footprint (-1.5%)
    // and one fewer failed join; from 8 up the footprint grows (+4% at 8, +9% at 32).
    constexpr double kWireWeight = 2.0;
    auto linkCost = [&](const Link& l, std::pair<int, int> pa, std::pair<int, int> pb) {
        int best = INT_MAX;
        for (const auto& [bx, by] : l.bs) {
            const int ix = pa.first + l.ax, iy = pa.second + l.ay, ex = pb.first + bx, ey = pb.second + by;
            best = std::min(best, std::abs(ix - ex) + std::abs(iy - ey) + (ix < ex ? 2 * (ex - ix) : 0));
        }
        return best;
    };

    double bestScore = 1e18;
    std::vector<std::pair<int, int>> bestPos(nClust);
    const double mults[] = {1.05, 1.35, 1.75, 2.25, 3.0};
    for (const auto& ord : {topoOrder, areaOrder}) {
        for (double mult : mults) {
            int limitW = std::max(maxBlockW, static_cast<int>(std::ceil(std::sqrt(totalArea * mult))));
            std::vector<PlacedRect> placed;
            std::vector<std::pair<int, int>> pos(nClust);
            std::vector<char> isPlaced(nClust, 0);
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
                double bestLocalArea = 1e18;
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
                        double nArea = static_cast<double>(nW) * nH;
                        if (nW > 0 && nH > 3 * nW)
                            nArea *= 1.0 + 0.25 * (static_cast<double>(nH) / nW - 3.0);
                        for (const auto& l : links) {
                            if (l.a == ci && isPlaced[l.b]) nArea += kWireWeight * linkCost(l, {cx, cy}, pos[l.b]);
                            else if (l.b == ci && isPlaced[l.a]) nArea += kWireWeight * linkCost(l, pos[l.a], {cx, cy});
                        }
                        if (nArea < bestLocalArea || (nArea == bestLocalArea && (cy < by || (cy == by && cx < bx)))) {
                            bestLocalArea = nArea;
                            bx = cx; by = cy;
                        }
                    }
                }
                placed.push_back({bx, by, bw, bh});
                pos[ci] = {bx, by};
                isPlaced[ci] = 1;
                maxX = std::max(maxX, bx + bw);
                maxY = std::max(maxY, by + bh);
            }
            double area = static_cast<double>(maxX) * maxY;
            if (maxX > 0 && maxY > 3 * maxX)
                area *= 1.0 + 0.25 * (static_cast<double>(maxY) / maxX - 3.0);
            for (const auto& l : links) area += kWireWeight * linkCost(l, pos[l.a], pos[l.b]);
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
            if (!c.external && !c.byproduct && !c.returned && ios[ci].exports.count(c.itemId)) {
                exportConnIdx[{ci, c.itemId}] = idx;
            }
            combined.connections.push_back(std::move(c));
        }
        for (auto p : cb.info.ports) {
            p.x += dx; p.y += dy;
            bx0 = std::min(bx0, p.x); by0 = std::min(by0, p.y);
            bx1 = std::max(bx1, p.x + 1); by1 = std::max(by1, p.y + 1);
            if (p.byproduct) continue; // leaves at the cluster's edge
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
            if (c.external || c.byproduct || c.returned || c.itemId != gp.port.item) continue;
            for (const auto& t : c.to)
                if (t.first == gp.port.x - 1 && t.second == gp.port.y) connOfExport[{gp.port.x, gp.port.y}] = static_cast<int>(k);
        }
    std::map<std::pair<int, int>, std::pair<int, int>> sourceOfImport; // import port -> export port feeding it
    std::set<std::pair<int, int>> mergedExports; // export ports merged into another belt

    // ---- Inter-Cluster PathFinder Routing (Belts & Pipes) --------------------
    const int margin = 10;
    bx0 -= margin; by0 -= margin; bx1 += margin; by1 += margin;
    fbpg::RouterBoard board;
    board.init(bx0, by0, bx1, by1);
    for (size_t i = 0; i < combined.entities.size(); ++i) {
        board.addEntity(combined.entities[i], combined.footprints[i]);
        board.addFluidPorts(fluidPortTargets(combined.entities[i]));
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
    // The one tile on the cluster's side of each port: its own pipe or belt.
    std::map<std::pair<int, int>, std::pair<int, int>> portInner;
    for (const auto& gp : exportsList) {
        allPortTiles.insert({gp.port.x, gp.port.y});
        int d = findDirAt(gp.port.x, gp.port.y, Direction::East);
        reservedApproach.try_emplace({gp.port.x + fbpg::dxOf(d), gp.port.y + fbpg::dyOf(d)}, gp.port.item);
        portInner[{gp.port.x, gp.port.y}] = {gp.port.x - fbpg::dxOf(d), gp.port.y - fbpg::dyOf(d)};
    }
    for (const auto& gp : importsList) {
        allPortTiles.insert({gp.port.x, gp.port.y});
        reservedApproach.try_emplace({gp.port.x - 1, gp.port.y}, gp.port.item);
        portInner[{gp.port.x, gp.port.y}] = {gp.port.x + 1, gp.port.y};
    }
    // A branch's first belt (after its splitter) needs a free tile to go on to:
    // one already taken on every side kills the route on its first step.
    auto beltCanLeave = [&](int x, int y, int fromX, int fromY, const std::string& item) {
        for (int d : fbpg::kDirs) {
            const int nx = x + fbpg::dxOf(d), ny = y + fbpg::dyOf(d);
            if ((nx == fromX && ny == fromY) || !board.in(nx, ny) || board.f(nx, ny) != 0 || allPortTiles.count({nx, ny})) continue;
            auto rit = reservedApproach.find({nx, ny});
            if (rit != reservedApproach.end() && rit->second != item) continue;
            return true;
        }
        return false;
    };
    // The same as flat tables for the belt search's inner loop.
    std::vector<char> portAt(static_cast<size_t>(board.w) * board.h, 0);
    std::vector<const std::string*> resvAt(static_cast<size_t>(board.w) * board.h, nullptr);
    for (const auto& pt : allPortTiles)
        if (board.in(pt.first, pt.second)) portAt[board.at(pt.first, pt.second)] = 1;
    for (const auto& [pt, it] : reservedApproach)
        if (board.in(pt.first, pt.second)) resvAt[board.at(pt.first, pt.second)] = &it;
    // Fluid ports get their pipe later: no other fluid's pipe may run next to one.
    std::map<std::pair<int, int>, std::string> fluidPortItem;
    for (const auto* list : {&exportsList, &importsList})
        for (const auto& gp : *list)
            if (gp.port.fluid) fluidPortItem[{gp.port.x, gp.port.y}] = gp.port.item;
    std::vector<const std::string*> fluidPortAt(static_cast<size_t>(board.w) * board.h, nullptr);
    for (const auto& [pt, it] : fluidPortItem)
        if (board.in(pt.first, pt.second)) fluidPortAt[board.at(pt.first, pt.second)] = &it;

    const size_t hierGridSize = static_cast<size_t>(board.w) * board.h;
    std::vector<int> hierPipeFluid(hierGridSize, -1); // fluid id owning surface pipe/ptg
    std::vector<int> hierPipeTunnel[2] = {std::vector<int>(hierGridSize, -1), std::vector<int>(hierGridSize, -1)}; // 0=H, 1=V
    // Underground belt tunnels per axis (0=H, 1=V): a bit per underground name (several tiers may weave).
    std::vector<unsigned> hierTunnelUg[2] = {std::vector<unsigned>(hierGridSize, 0), std::vector<unsigned>(hierGridSize, 0)};
    std::map<int, unsigned> ugBits;
    auto ugBit = [&](int nameId) { auto it = ugBits.find(nameId); if (it != ugBits.end()) return it->second; unsigned b = ugBits.size() < 32 ? 1u << ugBits.size() : 0u; ugBits[nameId] = b; return b; };
    int curFluidId = 0;
    // Inter-cluster pipe routes: their entities in flow order (export side first).
    std::vector<std::pair<std::string, std::vector<int>>> hierPipeRoutes; // (fluid, entity indices)
    for (size_t id = 0; id < hierGridSize; ++id) {
        if (board.flags[id] & fbpg::RouterBoard::Fluidish) {
            hierPipeFluid[id] = 999999; // cluster internal pipe (do not touch orthogonally)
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
                        // One lying across this axis neither pairs with nor ends the tunnel.
                        if (board.ugDir[tid] != d && board.ugDir[tid] != opp) continue;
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
    // The clusters' pipe networks, one id per tile (-1 elsewhere): pipes join every
    // pipe-like beside them, a pipe-to-ground its open side and its underground
    // partner. A port's route may then touch, on any side, cluster pipes of the
    // network its inner side joins (the same fluid), not only the inner tile.
    std::vector<int> clusterNet(hierGridSize, -1);
    {
        const int ptgId = board.nameId(pipes.toGround);
        std::vector<int> uf(hierGridSize);
        std::iota(uf.begin(), uf.end(), 0);
        std::function<int(int)> find = [&](int a) { while (uf[a] != a) a = uf[a] = uf[uf[a]]; return a; };
        auto opensTo = [&](int id, int dir) { // the pipe-like at id joins its neighbour in direction dir
            return board.ugName[id] != ptgId || board.ugDir[id] == dir;
        };
        for (int y = board.y0; y < board.y0 + board.h; ++y)
            for (int x = board.x0; x < board.x0 + board.w; ++x) {
                const int id = board.at(x, y);
                if (hierPipeFluid[id] != 999999) continue;
                for (int d : {Direction::East, Direction::South}) {
                    const int nx = x + fbpg::dxOf(d), ny = y + fbpg::dyOf(d);
                    if (!board.in(nx, ny)) continue;
                    const int nid = board.at(nx, ny);
                    if (hierPipeFluid[nid] == 999999 && opensTo(id, d) && opensTo(nid, fbpg::opposite(d))) uf[find(id)] = find(nid);
                }
                if (board.ugName[id] == ptgId) { // its underground partner, behind it
                    const int bd = fbpg::opposite(board.ugDir[id]);
                    for (int k = 1; k <= pipes.toGroundMax; ++k) {
                        const int tx = x + k * fbpg::dxOf(bd), ty = y + k * fbpg::dyOf(bd);
                        if (!board.in(tx, ty)) break;
                        const int tid = board.at(tx, ty);
                        if (board.ugName[tid] != ptgId) continue;
                        if (board.ugDir[tid] == bd) uf[find(id)] = find(tid);
                        if (board.ugDir[tid] == bd || board.ugDir[tid] == board.ugDir[id]) break;
                    }
                }
            }
        for (size_t id = 0; id < hierGridSize; ++id)
            if (hierPipeFluid[id] == 999999) clusterNet[id] = find(static_cast<int>(id));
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
                        for (int s = 0; s <= k; ++s) hierTunnelUg[axis][board.at(x + s * ux, y + s * uy)] |= ugBit(board.ugName[id]);
                    break;
                }
            }
        }
    }

    // Inter-cluster routes are negotiated: a pass routes every item in order;
    // when a route fails, the state is restored, the failed item goes first and
    // the tiles earlier routes took around the failed one cost more, so they
    // leave it room (rip-up and reroute with history costs).
    std::vector<int> hierHist(hierGridSize, 0);
    // Pipe search buffers, reused: each search resets only the states it touched.
    std::vector<int> hfG(hierGridSize * 9, INT_MAX / 4), hfPar(hierGridSize * 9, -1);
    std::vector<int> hfTouched;
    // A walled-in goal is known from the few states that lead to it. Forwards, a search
    // only finds out after the whole board: 3.8 million steps, and again in every pass.
    // A state is a tile and the direction a route leaves it by.
    std::vector<unsigned> pocketSeen(hierGridSize * 4, 0);
    std::vector<int> pocketTodo;
    unsigned pocketCur = 0;
    constexpr size_t kPocket = 2000; // so many states and it is no pocket
    auto pocketStart = [&]() {
        if (++pocketCur == 0) { std::fill(pocketSeen.begin(), pocketSeen.end(), 0u); pocketCur = 1; }
        pocketTodo.clear();
    };
    auto pocketAdd = [&](int x, int y, int di) {
        if (!board.in(x, y)) return;
        const int st = board.at(x, y) * 4 + di;
        if (pocketSeen[st] == pocketCur) return;
        pocketSeen[st] = pocketCur;
        pocketTodo.push_back(st);
    };
    const int ptgNameId = board.nameId(pipes.toGround);
    // Steps one search may take: a long way across a large board needs more than a fixed number.
    const int kHierSteps = static_cast<int>(std::max<size_t>(400000, hierGridSize * 6));
    // Belt search buffers, valid per state while its stamp is the current search's.
    std::vector<SearchState> hbState(hierGridSize * 8);
    std::vector<int> hbLastAt(hierGridSize, 0);
    unsigned hbCur = 0;
    std::vector<std::string> routeOrder;
    for (const auto& [it, v] : impsByItem) routeOrder.push_back(it);
    struct HierFail { std::string item; int x0 = 0, y0 = 0, x1 = 0, y1 = 0; };
    HierFail hierFail;
    int failSx = 0, failSy = 0, failGx = 0, failGy = 0; // the route being laid
    auto failAt = [&](const std::string& item, const char* why) -> const char* {
        hierFail = {item, std::min(failSx, failGx), std::min(failSy, failGy), std::max(failSx, failGx), std::max(failSy, failGy)};
        return why;
    };
    const LayoutInfo snapCombined = combined;
    fbpg::RouterBoard snapBoard = board;
    const auto snapPipeFluid = hierPipeFluid;
    const std::vector<int> snapPipeTunnel[2] = {hierPipeTunnel[0], hierPipeTunnel[1]};
    const std::vector<unsigned> snapTunnelUg[2] = {hierTunnelUg[0], hierTunnelUg[1]};
    const auto snapSourceOfImport = sourceOfImport;
    const auto snapMergedExports = mergedExports;
    auto routeAllItems = [&]() -> const char* {
    for (const std::string& item : routeOrder) {
        const auto& imps = impsByItem.at(item);
        auto eit = expByItem.find(item);
        if (eit == expByItem.end() || eit->second.empty()) {
            if (synthDbg) std::cerr << "HIER_MISSING_EXP: " << item << std::endl;
            return failAt(item, "missing_exp");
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
        // Parts of a split stage feed the consumers they were sized for (feedingPart):
        // first one consumer for each part, then the others, off that part's belt.
        std::vector<size_t> partFor; // index in exps for each of sortedImps, empty when any part will do
        std::vector<std::pair<size_t, size_t>> joins; // (part, the part whose belt it merges into), indices in exps
        size_t nTrunks = exps.size();
        if (!exps[0].port.fluid && exps.size() > 1) {
            std::vector<std::vector<GlobalPort>> fed(exps.size());
            std::set<int> consumers;
            bool ok = true;
            for (const auto& gp : sortedImps) {
                auto fp = feedingPart.find({gp.cluster, item});
                size_t e = 0;
                while (fp != feedingPart.end() && e < exps.size() && exps[e].cluster != fp->second) ++e;
                ok = ok && fp != feedingPart.end() && e < exps.size() && consumers.insert(gp.cluster).second;
                if (!ok) break;
                fed[e].push_back(gp);
            }
            for (size_t e = 0; e < exps.size() && ok; ++e) {
                auto mi = mergesInto.find({exps[e].cluster, item});
                if (mi == mergesInto.end()) { ok = !fed[e].empty(); continue; }
                size_t t = 0;
                while (t < exps.size() && exps[t].cluster != mi->second) ++t;
                ok = fed[e].empty() && t < exps.size();
                joins.push_back({e, t});
            }
            if (!ok) joins.clear();
            if (ok) {
                sortedImps.clear();
                nTrunks = exps.size() - joins.size();
                for (size_t e = 0; e < fed.size(); ++e)
                    if (!fed[e].empty()) { sortedImps.push_back(fed[e][0]); partFor.push_back(e); }
                for (size_t e = 0; e < fed.size(); ++e)
                    for (size_t k = 1; k < fed[e].size(); ++k) { sortedImps.push_back(fed[e][k]); partFor.push_back(e); }
            }
        }
        struct BeltNode { int x, y, dir; size_t entIdx; int src; }; // src: index in exps of the belt's export
        std::vector<BeltNode> placedStraight;
        // Items/s on the left and right lane of each export's belt, parts merged into it
        // included. A splitter keeps the lanes: two belts loaded on the same one carry no
        // more than one of them, so such a part joins from the side, onto the other lane.
        struct Lanes { double left = 0.0, right = 0.0; };
        std::vector<Lanes> laneLoad;
        for (const auto& gp : exps) {
            double rate = 0.0;
            for (const auto& st : clusters[gp.cluster]) if (st.itemId == item) rate += st.targetRate;
            const double known = gp.port.left + gp.port.right;
            laneLoad.push_back(known > 1e-9 ? Lanes{rate * gp.port.left / known, rate * gp.port.right / known} : Lanes{rate / 2.0, rate / 2.0});
        }
        // A fluid's further exports (the parts of a split stage) join the pipe its
        // imports already have: one more route each, from that pipe to the export.
        // A solid stage split by machine count merges its further exports into a
        // belt already carrying the item, through a splitter (mergedRate).
        // Parts matched with a consumer (joins) merge into the belt that goes there.
        const bool beltMerge = !exps[0].port.fluid && partFor.empty() && mergedRate.count(item) && exps.size() > sortedImps.size();
        const size_t nRoutes = exps[0].port.fluid ? sortedImps.size() + exps.size() - 1
                             : !joins.empty() ? sortedImps.size() + joins.size()
                             : beltMerge          ? exps.size() : sortedImps.size();
        for (size_t ii = 0; ii < nRoutes; ++ii) {
            const bool extraExp = ii >= sortedImps.size();
            const size_t ei = !extraExp ? (partFor.empty() ? std::min(ii, exps.size() - 1) : partFor[ii]) : exps[0].port.fluid ? ii - sortedImps.size() + 1
                            : !joins.empty() ? joins[ii - sortedImps.size()].first : ii;
            const LayoutPort& ep = exps[ei].port;
            const LayoutPort& ip = extraExp ? sortedImps.back().port : sortedImps[ii].port;
            int curSrc = static_cast<int>(ei);
            int sx = ep.x, sy = ep.y, startDir = findDirAt(ep.x, ep.y, Direction::East);
            bool startOccupied = (board.f(sx, sy) & fbpg::RouterBoard::Occupied) != 0;
            int mergeGx = 0, mergeGy = 0, goalDir = Direction::East;
            if (extraExp && !ep.fluid) {
                // The splitter sits on a straight trunk tile and the tile beside it; the
                // route arrives behind that side tile, heading along the trunk. The side
                // output leads nowhere, so everything leaves on the trunk: no belt may lie
                // or start in front of it (it put steel ingots on the product's belt).
                int best = -1, bestD = INT_MAX, bestTx = 0, bestTy = 0;
                // Ways to join: 0 splitter, -1 from the left, 1 from the right; fullest lane first.
                const bool matched = !joins.empty();
                int how = 0;
                std::vector<std::pair<double, int>> ways = {{0.0, 0}};
                if (matched) {
                    const LayoutPort& trunk = exps[joins[ii - sortedImps.size()].second].port;
                    const Lanes& t = laneLoad[joins[ii - sortedImps.size()].second];
                    const Lanes& p = laneLoad[ei];
                    const double lane = getBeltSpeed(trunk.belt.empty() ? "transport-belt" : trunk.belt) / 2.0;
                    auto over = [&](double l, double r) { return std::max(0.0, std::max(l, r) - lane * 1.001); };
                    ways = {{over(t.left + p.left, t.right + p.right), 0},
                            {over(t.left + p.left + p.right, t.right), -1},
                            {over(t.left, t.right + p.left + p.right), 1}};
                    std::stable_sort(ways.begin(), ways.end(), [](const auto& a, const auto& b) { return a.first < b.first - 1e-9; });
                }
                for (size_t w = 0; w < ways.size() && best < 0; ++w) {
                how = ways[w].second;
                for (size_t bi = 0; bi < placedStraight.size(); ++bi) {
                    const BeltNode& bn = placedStraight[bi];
                    if (!joins.empty() && bn.src != static_cast<int>(joins[ii - sortedImps.size()].second)) continue;
                    const int fx = fbpg::dxOf(bn.dir), fy = fbpg::dyOf(bn.dir);
                    if (how != 0) { // the last belt lies beside the trunk, facing it
                        const int tx = bn.x - how * fy, ty = bn.y + how * fx;
                        if (!board.in(tx, ty) || board.f(tx, ty) != 0 || allPortTiles.count({tx, ty}) || reservedApproach.count({tx, ty})) continue;
                        const int d = std::abs(tx - ep.x) + std::abs(ty - ep.y);
                        if (d < bestD) { bestD = d; best = static_cast<int>(bi); bestTx = tx; bestTy = ty; }
                        continue;
                    }
                    for (int side : {-1, 1}) {
                        const int tx = bn.x + side * fy, ty = bn.y + side * fx; // beside the trunk
                        const int bx = tx - fx, by = ty - fy;                   // behind that
                        if (!board.in(bx, by) || !board.in(tx + fx, ty + fy)) continue;
                        if (board.f(tx, ty) != 0 || board.f(bx, by) != 0) continue;
                        if ((board.f(tx + fx, ty + fy) & fbpg::RouterBoard::Occupied) || allPortTiles.count({tx + fx, ty + fy})) continue;
                        if (allPortTiles.count({tx, ty}) || allPortTiles.count({bx, by})) continue;
                        if (reservedApproach.count({tx, ty}) || reservedApproach.count({bx, by})) continue;
                        const int d = std::abs(bx - ep.x) + std::abs(by - ep.y);
                        if (d < bestD) { bestD = d; best = static_cast<int>(bi); bestTx = tx; bestTy = ty; }
                    }
                }
                }
                if (best < 0) {
                    if (synthDbg) {
                        int east = 0;
                        for (const auto& bn : placedStraight) east += bn.dir == Direction::East;
                        std::cerr << "HIER_NO_MERGE: " << item << " exps=" << exps.size() << " imps=" << sortedImps.size()
                                  << " straight=" << placedStraight.size() << " east=" << east << "\n";
                    }
                    return failAt(item, "no_merge_splitter");
                }
                const BeltNode bn = placedStraight[best];
                if (matched) {
                    Lanes& t = laneLoad[bn.src];
                    const Lanes& p = laneLoad[ei];
                    if (how == 0) { t.left += p.left; t.right += p.right; }
                    else (how < 0 ? t.left : t.right) += p.left + p.right;
                }
                if (how != 0) {
                    placedStraight.erase(placedStraight.begin() + best);
                    mergeGx = bestTx; mergeGy = bestTy;
                    goalDir = bestTx < bn.x ? Direction::East : bestTx > bn.x ? Direction::West : bestTy < bn.y ? Direction::South : Direction::North;
                } else {
                const LayoutPort& trunk = exps[bn.src].port;
                std::string splName = trunk.belt.empty() ? "splitter" : trunk.belt;
                size_t p = splName.find("transport-belt");
                if (p != std::string::npos) splName.replace(p, std::string("transport-belt").size(), "splitter");
                BlueprintEntity& se = combined.entities[bn.entIdx];
                se.name = splName;
                se.x = (bn.x + bestTx) / 2.0 + 0.5;
                se.y = (bn.y + bestTy) / 2.0 + 0.5;
                combined.footprints[bn.entIdx] = {std::min(bn.x, bestTx), std::min(bn.y, bestTy),
                                                  bn.x == bestTx ? 1 : 2, bn.y == bestTy ? 1 : 2};
                board.addEntity(se, combined.footprints[bn.entIdx]);
                placedStraight.erase(placedStraight.begin() + best);
                mergeGx = bestTx - fbpg::dxOf(bn.dir); mergeGy = bestTy - fbpg::dyOf(bn.dir);
                goalDir = bn.dir;
                }
                mergedExports.insert({ep.x, ep.y});
            } else if (ii >= nTrunks && !ep.fluid) {
                bool branched = false;
                for (size_t bi = 0; bi < placedStraight.size() && !branched; ++bi) {
                    const BeltNode& bn = placedStraight[bi];
                    if (!partFor.empty() && bn.src != curSrc) continue;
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
                        if (!beltCanLeave(outX, outY, sx2, sy2, item)) continue;
                        // Replace belt at bn.entIdx with a 1x2 splitter.
                        const LayoutPort& trunk = exps[bn.src].port; // the splitter sits on that export's belt
                        std::string splName = trunk.belt.empty() ? "splitter" : trunk.belt;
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
                    for (size_t ci2 = 0; ci2 < combined.entities.size() && !branched; ++ci2) {
                        const auto& ce = combined.entities[ci2];
                        const auto& cf = combined.footprints[ci2];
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
                            if (!beltCanLeave(outX, outY, sx2, sy2, item)) continue;
                            std::string splName = ep.belt.empty() ? "splitter" : ep.belt;
                            size_t p = splName.find("transport-belt");
                            if (p != std::string::npos) splName.replace(p, std::string("transport-belt").size(), "splitter");
                            BlueprintEntity& se = combined.entities[ci2];
                            se.name = splName;
                            se.x = (ep.x + sx2) / 2.0 + 0.5;
                            se.y = (ep.y + sy2) / 2.0 + 0.5;
                            combined.footprints[ci2] = {std::min(ep.x, sx2), std::min(ep.y, sy2), 1, 2};
                            board.addEntity(se, combined.footprints[ci2]);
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
                    return failAt(item, "no_splitter_branch");
                }
            } else if (ii > 0 && ep.fluid) {
                sx = sortedImps[std::min(ii, sortedImps.size()) - 1].port.x;
                sy = sortedImps[std::min(ii, sortedImps.size()) - 1].port.y;
            }
            const int gx = !extraExp ? ip.x : ep.fluid ? ep.x : mergeGx, gy = !extraExp ? ip.y : ep.fluid ? ep.y : mergeGy;
            failSx = sx; failSy = sy; failGx = gx; failGy = gy;
            int routeNet[2] = {-1, -1}; // the cluster pipe networks the two ends' ports join
            for (int e = 0; e < 2; ++e) {
                auto pit = portInner.find(e ? std::make_pair(gx, gy) : std::make_pair(sx, sy));
                if (pit != portInner.end() && board.in(pit->second.first, pit->second.second))
                    routeNet[e] = clusterNet[board.at(pit->second.first, pit->second.second)];
            }
            if (!extraExp) sourceOfImport[{ip.x, ip.y}] = {exps[curSrc].port.x, exps[curSrc].port.y};

            if (ep.fluid) {
                // 4-neighbor A* with pipe-to-ground hops (state = id * 9 + ds, as in the in-cluster
                // fluid search: ds 1..4 landed from a hop, 5..8 a surface pipe entered moving
                // kDirs[ds-5], so a hop starts only on a pipe entered along it); a path whose
                // hops overlap bans the offending span and searches again (banOverlappingHop).
                std::vector<char> banSpan[2] = {std::vector<char>(hierGridSize, 0), std::vector<char>(hierGridSize, 0)};
                std::vector<int> path;
                int loopWin = 0; // 24 once a found path crossed itself (rare): checked per step then
                for (int attempt = 0; ; ++attempt) {
                for (int t : hfTouched) { hfG[t] = INT_MAX / 4; hfPar[t] = -1; }
                hfTouched.clear();
                std::vector<int>& gCost = hfG;
                std::vector<int>& parent = hfPar;
                StepQueue pq;
                int sSt = board.at(sx, sy) * 9;
                hfTouched.push_back(sSt);
                gCost[sSt] = 0;
                pq.push({10 * (std::abs(gx - sx) + std::abs(gy - sy)), sSt});
                // A further consumer branches off the nearest plain pipe this fluid
                // already has between the clusters, not off the previous consumer.
                std::vector<char> seed(hierGridSize, 0);
                seed[board.at(sx, sy)] = 1;
                if (ii > 0)
                    for (const auto& [rItem, rEnts] : hierPipeRoutes) {
                        if (rItem != item) continue;
                        for (int ei : rEnts) {
                            if (combined.entities[ei].name != pipes.pipe) continue;
                            const int tx = combined.footprints[ei][0], ty = combined.footprints[ei][1];
                            const int tid = board.at(tx, ty);
                            if (seed[tid]) continue;
                            seed[tid] = 1;
                            hfTouched.push_back(tid * 9);
                            gCost[tid * 9] = 0;
                            pq.push({10 * (std::abs(gx - tx) + std::abs(gy - ty)), tid * 9});
                        }
                    }
                const int goalId = board.at(gx, gy);
                int goalSt = -1;
                bool found = false;
                auto okPipe = [&](int px, int py) {
                    if (!board.in(px, py)) return false;
                    bool isEnd = (px == sx && py == sy) || (px == gx && py == gy);
                    const int pid = board.at(px, py);
                    if (!isEnd && portAt[pid]) return false;
                    if (!isEnd && resvAt[pid] && *resvAt[pid] != item) return false;
                    if (board.f(px, py) & fbpg::RouterBoard::Occupied) return false;
                    // A pipe here would join a machine's fluid box or a pump's end.
                    if ((board.f(px, py) & fbpg::RouterBoard::FluidPort) && !isEnd) return false;
                    for (int di = 0; di < 4; ++di) {
                        int nx = px + fbpg::dxOf(fbpg::kDirs[di]), ny = py + fbpg::dyOf(fbpg::kDirs[di]);
                        if (!board.in(nx, ny)) continue;
                        int nid = board.at(nx, ny);
                        if (fluidPortAt[nid] && *fluidPortAt[nid] != item) return false;
                        if (hierPipeFluid[nid] >= 0 && hierPipeFluid[nid] != myFluidId) {
                            bool neighIsEnd = (nx == sx && ny == sy) || (nx == gx && ny == gy);
                            // An end joins its own cluster's pipe, on the port's inner side only:
                            // another side may hold a different fluid's pipe.
                            if (hierPipeFluid[nid] == 999999) {
                                // The pipe networks its own two ports join carry this fluid:
                                // touching them anywhere is the same network.
                                if (clusterNet[nid] >= 0 && (clusterNet[nid] == routeNet[0] || clusterNet[nid] == routeNet[1])) continue;
                                if (isEnd) {
                                    auto pit = portInner.find({px, py});
                                    if (pit != portInner.end() && pit->second == std::make_pair(nx, ny)) continue;
                                } else if (neighIsEnd) {
                                    continue; // the end tile itself is that port's pipe
                                }
                            }
                            int ugd = board.ugDir[nid];
                            if (board.ugName[nid] < 0 || ugd == fbpg::opposite(fbpg::kDirs[di])) return false;
                        }
                    }
                    return true;
                };
                // Can the goal be reached at all? Backwards: a surface pipe comes from any side,
                // a hop's landing from its entrance, which a pipe entered along the hop.
                auto walledIn = [&]() {
                    if (seed[goalId]) return false;
                    if (!okPipe(gx, gy)) return true;
                    pocketStart();
                    for (int di = 0; di < 4; ++di) pocketAdd(gx - fbpg::dxOf(fbpg::kDirs[di]), gy - fbpg::dyOf(fbpg::kDirs[di]), di);
                    for (size_t n = 0; n < pocketTodo.size(); ++n) {
                        if (n >= kPocket) return false;
                        const int id = pocketTodo[n] / 4, di = pocketTodo[n] % 4;
                        if (seed[id]) return false;
                        const int x = board.x0 + id % board.w, y = board.y0 + id / board.w;
                        if (!okPipe(x, y)) continue;
                        for (int dj = 0; dj < 4; ++dj) pocketAdd(x - fbpg::dxOf(fbpg::kDirs[dj]), y - fbpg::dyOf(fbpg::kDirs[dj]), dj);
                        const int d = fbpg::kDirs[di], ux = fbpg::dxOf(d), uy = fbpg::dyOf(d), axis = ux != 0 ? 0 : 1;
                        if (hierPipeTunnel[axis][id] >= 0) continue;
                        for (int k = 2; k <= pipes.toGroundMax; ++k) {
                            const int ex = x - k * ux, ey = y - k * uy;
                            if (!board.in(ex, ey)) break;
                            const int mid = board.at(ex + ux, ey + uy);
                            if (hierPipeTunnel[axis][mid] >= 0 ||
                                (board.ugName[mid] == ptgNameId && (board.ugDir[mid] == d || board.ugDir[mid] == fbpg::opposite(d)))) break;
                            if (hierPipeTunnel[axis][board.at(ex, ey)] >= 0 || !okPipe(ex, ey)) continue;
                            pocketAdd(ex - ux, ey - uy, di);
                        }
                    }
                    return true;
                };
                const bool hopeless = walledIn();
                int exp = 0;
                while (!hopeless && !pq.empty() && exp < kHierSteps) {
                    auto [f, st] = pq.top(); pq.pop();
                    if (st / 9 == goalId) { found = true; goalSt = st; break; }
                    int id = st / 9, ds = st % 9;
                    int x = board.x0 + (id % board.w), y = board.y0 + (id / board.w);
                    if (f - 10 * (std::abs(gx - x) + std::abs(gy - y)) > gCost[st]) continue;
                    ++exp;
                    for (int di = 0; di < 4; ++di) {
                        int d = fbpg::kDirs[di];
                        if (ds >= 1 && ds <= 4 && d != fbpg::kDirs[ds - 1]) continue;
                        int nx = x + fbpg::dxOf(d), ny = y + fbpg::dyOf(d);
                        if (!okPipe(nx, ny)) continue;
                        if (loopWin) {
                            bool onPath = false;
                            int p = st;
                            for (int s = 0; s < loopWin && p >= 0; ++s, p = parent[p]) {
                                int pid2 = p / 9;
                                if (board.x0 + (pid2 % board.w) == nx && board.y0 + (pid2 / board.w) == ny) { onPath = true; break; }
                            }
                            if (onPath) continue;
                        }
                        int nst = board.at(nx, ny) * 9 + 5 + di;
                        int ng = gCost[st] + 10 + hierHist[board.at(nx, ny)];
                        if (ng < gCost[nst]) {
                            if (parent[nst] < 0) hfTouched.push_back(nst);
                            gCost[nst] = ng; parent[nst] = st;
                            pq.push({ng + 10 * (std::abs(gx - nx) + std::abs(gy - ny)), nst});
                        }
                    }
                    if (!(x == sx && y == sy) && ds >= 5) {
                        int d = fbpg::kDirs[ds - 5];
                        int dIdx = fbpg::dirIndex(d);
                        int axis = (d == Direction::East || d == Direction::West) ? 0 : 1;
                        if (hierPipeTunnel[axis][board.at(x, y)] < 0)
                        for (int k = 2; k <= pipes.toGroundMax; ++k) {
                            int ex = x + k * fbpg::dxOf(d), ey = y + k * fbpg::dyOf(d);
                            if (!board.in(ex, ey)) break;
                            int mx = x + (k - 1) * fbpg::dxOf(d), my = y + (k - 1) * fbpg::dyOf(d);
                            int mid = board.at(mx, my);
                            if (hierPipeTunnel[axis][mid] >= 0 || banSpan[axis][mid] ||
                                (board.ugName[mid] == ptgNameId &&
                                 (board.ugDir[mid] == d || board.ugDir[mid] == fbpg::opposite(d)))) break;
                            if (ex == gx && ey == gy) continue;
                            if (banSpan[axis][board.at(ex, ey)]) continue;
                            if (!okPipe(ex, ey)) continue;
                            if (hierPipeTunnel[axis][board.at(ex, ey)] >= 0) continue;
                            if (loopWin) {
                                bool onPath = false;
                                int p = st;
                                for (int s = 0; s < loopWin && p >= 0; ++s, p = parent[p]) {
                                    int pid2 = p / 9;
                                    if (board.x0 + (pid2 % board.w) == ex && board.y0 + (pid2 / board.w) == ey) { onPath = true; break; }
                                }
                                if (onPath) continue;
                            }
                            int est = board.at(ex, ey) * 9 + (dIdx + 1);
                            int ng = gCost[st] + 10 * k + 18 + hierHist[board.at(ex, ey)];
                            if (ng < gCost[est]) {
                                if (parent[est] < 0) hfTouched.push_back(est);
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
                            std::cerr << " resW=" << (reservedApproach.count({gx - 1, gy}) ? reservedApproach.at({gx - 1, gy}) : std::string("-"));
                        std::cerr << "\n";
                        auto dumpWin = [&](const char* lbl, int cx, int cy) {
                            std::cerr << "  " << lbl << " (" << cx << "," << cy << "):\n";
                            for (int dy = -8; dy <= 8; ++dy) {
                                std::cerr << "    ";
                                for (int dx = -10; dx <= 10; ++dx) {
                                    int px = cx + dx, py = cy + dy;
                                    if (dx == 0 && dy == 0) std::cerr << (lbl[0] == 'S' ? 'S' : 'G');
                                    else if (!board.in(px, py)) std::cerr << '#';
                                    else if (allPortTiles.count({px, py})) std::cerr << 'P';
                                    else if (reservedApproach.count({px, py})) std::cerr << 'R';
                                    else if (hierPipeFluid[board.at(px, py)] == 999999) std::cerr << 'c'; // a cluster's own pipe
                                    else if (hierPipeFluid[board.at(px, py)] >= 0 && hierPipeFluid[board.at(px, py)] == myFluidId) std::cerr << 'o';
                                    else if (hierPipeFluid[board.at(px, py)] >= 0) std::cerr << 'p'; // another fluid's route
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
                    return failAt(item, "inter_cluster_route_fail");
                }
                path.clear();
                for (int cur = goalSt; cur >= 0; cur = parent[cur])
                    path.push_back(cur / 9 * 5 + (cur % 9 >= 1 && cur % 9 <= 4 ? cur % 9 : 0));
                std::reverse(path.begin(), path.end());
                if (!loopWin && pathCrosses(path)) { loopWin = 24; continue; }
                if (!banOverlappingHop(path, board.x0, board.y0, board.w, banSpan)) break;
                if (attempt >= 8) return failAt(item, "inter_cluster_route_fail");
                }
                std::vector<int> entOfStep(path.size(), -1); // combined.entities index placed for each path step
                for (size_t k = 0; k < path.size(); ++k) {
                    int id = path[k] / 5, ds = path[k] % 5;
                    int x = board.x0 + (id % board.w), y = board.y0 + (id / board.w);
                    if (board.f(x, y) & fbpg::RouterBoard::Occupied) {
                        if (ds > 0) return failAt(item, "inter_cluster_route_fail"); // a hop must land on its own tile
                        continue;
                    }
                    BlueprintEntity pe;
                    pe.name = pipes.pipe; pe.x = x + 0.5; pe.y = y + 0.5; pe.direction = Direction::North;
                    if (ds > 0) {
                        int d = fbpg::kDirs[ds - 1];
                        pe.name = pipes.toGround; pe.direction = d;
                        // Also convert the hop's entrance (the previous step, a pipe this path placed) to a ptg.
                        if (k > 0) {
                            if (entOfStep[k - 1] < 0) return failAt(item, "inter_cluster_route_fail");
                            int pid = path[k - 1] / 5;
                            int px = board.x0 + (pid % board.w), py = board.y0 + (pid / board.w);
                            combined.entities[entOfStep[k - 1]].name = pipes.toGround;
                            combined.entities[entOfStep[k - 1]].direction = fbpg::opposite(d);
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
                    entOfStep[k] = static_cast<int>(combined.entities.size());
                    combined.entities.push_back(pe);
                    combined.footprints.push_back({x, y, 1, 1});
                    board.addEntity(pe, {x, y, 1, 1});
                    hierPipeFluid[id] = myFluidId;
                }
                hierPipeRoutes.push_back({item, {}});
                for (int ei : entOfStep) if (ei >= 0) hierPipeRoutes.back().second.push_back(ei);
            } else {
                // Belt A* from (sx, sy) facing East to (gx, gy) facing East.
                // The belt carries its source's flow: a branch split off another export's
                // belt takes that export's tier.
                const LayoutPort& src = exps[curSrc].port;
                const std::string& beltName = src.belt.empty() ? "transport-belt" : src.belt;
                const std::string& ugName = src.underground.empty() ? "underground-belt" : src.underground;
                int ugId = board.nameId(ugName);
                // Underground tiers a hop may use: the route's own, then every other one at
                // least as fast (belt weaving: different tiers may cross under each other).
                struct HopTier { int id, max; std::string name; };
                std::vector<HopTier> hopTiers = {{ugId, ugMaxMap.count(ugName) ? ugMaxMap[ugName] : 5, ugName}};
                {
                    auto beltOf = [](std::string u) { u.replace(u.find("underground-belt"), 16, "transport-belt"); return u; };
                    const double own = getBeltSpeed(beltName);
                    const double cap = settings.maxBelt.empty() ? 0.0 : getBeltSpeed(settings.maxBelt);
                    for (const auto& [un, umax] : ugMaxMap) {
                        if (un == ugName || !fbpg::strHas(un, "underground-belt") || !m_itemNames.count("item-" + un)) continue;
                        const bool spaceUg = fbpg::strHas(un, "space");
                        if ((settings.surface == Surface::Space) != spaceUg) continue;
                        const double sp = getBeltSpeed(beltOf(un));
                        if (sp + 1e-9 < own || (cap > 0.0 && sp > cap + 1e-9)) continue;
                        hopTiers.push_back({board.nameId(un), umax, un});
                    }
                }
                std::vector<unsigned> hopBit;
                for (const HopTier& t : hopTiers) hopBit.push_back(ugBit(t.id));
                constexpr unsigned char kNoBelt = fbpg::RouterBoard::Occupied | fbpg::RouterBoard::FedInto | fbpg::RouterBoard::Grabbed;
                // Can the goal be reached at all? Backwards, as for pipes.
                auto beltOk = [&](int id) {
                    return !portAt[id] && !(resvAt[id] && *resvAt[id] != item) && !(board.flags[id] & kNoBelt);
                };
                auto walledIn = [&]() {
                    if (sx == gx && sy == gy) return false;
                    if (board.f(gx, gy) & kNoBelt) return true;
                    const int startId = board.at(sx, sy), goalId = board.at(gx, gy);
                    pocketStart();
                    for (int di = 0; di < 4; ++di)
                        if (fbpg::kDirs[di] != fbpg::opposite(goalDir)) pocketAdd(gx - fbpg::dxOf(fbpg::kDirs[di]), gy - fbpg::dyOf(fbpg::kDirs[di]), di);
                    for (size_t n = 0; n < pocketTodo.size(); ++n) {
                        if (n >= kPocket) return false;
                        const int id = pocketTodo[n] / 4, di = pocketTodo[n] % 4;
                        if (id == startId) return false;
                        if (id == goalId || !beltOk(id)) continue;
                        const int x = board.x0 + id % board.w, y = board.y0 + id / board.w;
                        const int d = fbpg::kDirs[di], ux = fbpg::dxOf(d), uy = fbpg::dyOf(d), axis = ux != 0 ? 0 : 1;
                        for (int dj = 0; dj < 4; ++dj)
                            if (fbpg::kDirs[dj] != fbpg::opposite(d)) pocketAdd(x - fbpg::dxOf(fbpg::kDirs[dj]), y - fbpg::dyOf(fbpg::kDirs[dj]), dj);
                        for (size_t t = 0; t < hopTiers.size(); ++t) {
                            if (hierTunnelUg[axis][id] & hopBit[t]) continue;
                            for (int k = 2; k <= hopTiers[t].max; ++k) {
                                const int ex = x - k * ux, ey = y - k * uy;
                                if (!board.in(ex, ey)) break;
                                const int mid = board.at(ex + ux, ey + uy), eid = board.at(ex, ey);
                                if ((hierTunnelUg[axis][mid] & hopBit[t]) ||
                                    (board.ugName[mid] == hopTiers[t].id && (board.ugDir[mid] == d || board.ugDir[mid] == fbpg::opposite(d)))) break;
                                if ((hierTunnelUg[axis][eid] & hopBit[t]) || !beltOk(eid)) continue;
                                pocketAdd(ex - ux, ey - uy, di);
                            }
                        }
                    }
                    return true;
                };
                const bool hopeless = walledIn();
                struct Step { int x, y, dir, h, tier; };
                std::vector<Step> rev;
                // As in the cluster router: search without the per-step self-crossing
                // check, cut the found path's loops, and only where a cut is no legal
                // belt search again checking the last 8, then 32 tiles.
                for (int hierWin = 0; ; hierWin = hierWin ? 32 : 8) {
                if (++hbCur == 0) { for (auto& st : hbState) st.stamp = 0; hbCur = 1; }
                auto gCostOf = [&](int st) { return hbState[st].stamp == hbCur ? hbState[st].g : INT_MAX / 4; };
                auto setState = [&](int st, int g, int par, int hop) {
                    hbState[st] = {g, par, hbCur, hop};
                };
                auto parentOf = [&](int st) { return hbState[st].parent; };
                auto sid = [&](int x, int y, int di, int h) { return (((y - board.y0) * board.w + (x - board.x0)) * 4 + di) * 2 + h; };
                        StepQueue pq;
                int s0 = sid(sx, sy, fbpg::dirIndex(startDir), 0);
                setState(s0, 0, -1, -1);
                pq.push({10 * (std::abs(gx - sx) + std::abs(gy - sy)), s0});
                int bestGoalS = -1;
                bool found = false;
                int exp = 0;
                while (!hopeless && !pq.empty() && exp < kHierSteps) {
                    auto [f, s] = pq.top(); pq.pop();
                    int isH = s & 1, di = (s >> 1) & 3, cell = s >> 3;
                    int x = board.x0 + (cell % board.w), y = board.y0 + (cell / board.w);
                    if (x == gx && y == gy && !isH && fbpg::kDirs[di] != fbpg::opposite(goalDir)) {
                        bestGoalS = s; found = true; break;
                    }
                    const int gS = gCostOf(s);
                    if (f - 10 * (std::abs(gx - x) + std::abs(gy - y)) > gS) continue;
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
                        if (!isEnd && portAt[board.at(nx, ny)]) continue;
                        if (!isEnd && resvAt[board.at(nx, ny)] && *resvAt[board.at(nx, ny)] != item) continue;
                        if (board.f(nx, ny) & (fbpg::RouterBoard::Occupied | fbpg::RouterBoard::FedInto | fbpg::RouterBoard::Grabbed))
                            continue;
                        if (nx == gx && ny == gy && nd == fbpg::opposite(goalDir)) continue;
                        if (hierWin) {
                            bool onPath = false;
                            int p = s;
                            for (int st = 0; st < hierWin && p >= 0; ++st, p = parentOf(p)) {
                                int pc = p >> 3;
                                int px = board.x0 + (pc % board.w), py = board.y0 + (pc / board.w);
                                if (px == nx && py == ny) { onPath = true; break; }
                            }
                            if (onPath) continue;
                        }
                        int ng = gS + 10 + (nd != curD ? 4 : 0) + hierHist[board.at(nx, ny)];
                        int ns = sid(nx, ny, ndi, 0);
                        if (ng < gCostOf(ns)) {
                            setState(ns, ng, s, -1);
                            pq.push({ng + 10 * (std::abs(gx - nx) + std::abs(gy - ny)), ns});
                        }
                    }
                    if (!isH && !(x == sx && y == sy)) {
                        int axis = (curD == Direction::East || curD == Direction::West) ? 0 : 1;
                        for (size_t hti = 0; hti < hopTiers.size(); ++hti) {
                        const int hugId = hopTiers[hti].id;
                        if (hierTunnelUg[axis][board.at(x, y)] & hopBit[hti]) continue;
                        for (int k = 2; k <= hopTiers[hti].max; ++k) {
                            int ex = x + k * fbpg::dxOf(curD), ey = y + k * fbpg::dyOf(curD);
                            if (!board.in(ex, ey)) break;
                            int mx = x + (k - 1) * fbpg::dxOf(curD), my = y + (k - 1) * fbpg::dyOf(curD);
                            int mid = board.at(mx, my);
                            if ((hierTunnelUg[axis][mid] & hopBit[hti]) ||
                                (board.ugName[mid] == hugId && (board.ugDir[mid] == curD || board.ugDir[mid] == fbpg::opposite(curD))))
                                break;
                            if (ex == gx && ey == gy) continue;
                            if (portAt[board.at(ex, ey)]) continue;
                            if (resvAt[board.at(ex, ey)] && *resvAt[board.at(ex, ey)] != item) continue;
                            if (board.f(ex, ey) & (fbpg::RouterBoard::Occupied | fbpg::RouterBoard::FedInto | fbpg::RouterBoard::Grabbed))
                                continue;
                            if (hierTunnelUg[axis][board.at(ex, ey)] & hopBit[hti]) break;
                            if (hierWin) {
                                bool onPath = false;
                                int p = s;
                                for (int st = 0; st < hierWin && p >= 0; ++st, p = parentOf(p)) {
                                    int pc = p >> 3;
                                    int px = board.x0 + (pc % board.w), py = board.y0 + (pc / board.w);
                                    if (px == ex && py == ey) { onPath = true; break; }
                                }
                                if (onPath) continue;
                            }
                            int ng = gS + 10 * k + 18 + (hti ? 15 : 0) + hierHist[board.at(ex, ey)];
                            int ns = sid(ex, ey, di, 1);
                            if (ng < gCostOf(ns)) {
                                setState(ns, ng, s, static_cast<int>(hti));
                                pq.push({ng + 10 * (std::abs(gx - ex) + std::abs(gy - ey)), ns});
                            }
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
                            std::cerr << " resW=" << (reservedApproach.count({gx - 1, gy}) ? reservedApproach.at({gx - 1, gy}) : std::string("-"));
                        std::cerr << "\n  gW=(" << gCostOf(sid(gx-1,gy,0,0)) << "," << gCostOf(sid(gx-1,gy,1,0))
                                  << "," << gCostOf(sid(gx-1,gy,2,0)) << "," << gCostOf(sid(gx-1,gy,3,0)) << ")"
                                  << " pqEmpty=" << pq.empty() << "\n";
                        auto dumpWin = [&](const char* lbl, int cx, int cy) {
                            std::cerr << "  " << lbl << " (" << cx << "," << cy << "):\n";
                            for (int dy = -8; dy <= 8; ++dy) {
                                std::cerr << "    ";
                                for (int dx = -10; dx <= 10; ++dx) {
                                    int px = cx + dx, py = cy + dy;
                                    if (dx == 0 && dy == 0) std::cerr << (lbl[0] == 'S' ? 'S' : 'G');
                                    else if (!board.in(px, py)) std::cerr << '#';
                                    else if (allPortTiles.count({px, py})) std::cerr << 'P';
                                    else if (reservedApproach.count({px, py})) std::cerr << 'R';
                                    else if (hierPipeFluid[board.at(px, py)] == 999999) std::cerr << 'c'; // a cluster's own pipe
                                    else if (hierPipeFluid[board.at(px, py)] >= 0 && hierPipeFluid[board.at(px, py)] == myFluidId) std::cerr << 'o';
                                    else if (hierPipeFluid[board.at(px, py)] >= 0) std::cerr << 'p'; // another fluid's route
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
                    return failAt(item, "inter_cluster_route_fail");
                }
                rev.clear();
                for (int cur = bestGoalS; cur >= 0; cur = parentOf(cur)) {
                    int isH = cur & 1, di = (cur >> 1) & 3, cell = cur >> 3;
                    rev.push_back({board.x0 + (cell % board.w), board.y0 + (cell / board.w), fbpg::kDirs[di], isH, std::max(0, hbState[cur].hop)});
                }
                std::reverse(rev.begin(), rev.end());
                if (hierWin == 32) break;
                if (cutLoops(rev, [](const Step& st) { return st.h != 0; }, [&](const Step& st) { return board.at(st.x, st.y); }, hbLastAt,
                             startOccupied ? startDir : -1))
                    break;
                } // hierWin
                for (size_t k = 0; k < rev.size(); ++k) {
                    if (board.f(rev[k].x, rev[k].y) & fbpg::RouterBoard::Occupied) continue;
                    bool isEnd = (k + 1 == rev.size());
                    int d = isEnd ? goalDir : rev[k + 1].dir;
                    BlueprintEntity be;
                    be.x = rev[k].x + 0.5; be.y = rev[k].y + 0.5; be.direction = d;
                    if (!isEnd && rev[k + 1].h) {
                        be.name = hopTiers[rev[k + 1].tier].name; be.undergroundType = "input"; be.direction = rev[k + 1].dir;
                    } else if (rev[k].h) {
                        be.name = hopTiers[rev[k].tier].name; be.undergroundType = "output"; be.direction = rev[k].dir;
                        int axis = (rev[k].dir == Direction::East || rev[k].dir == Direction::West) ? 0 : 1;
                        int x0 = rev[k - 1].x, y0 = rev[k - 1].y, x1 = rev[k].x, y1 = rev[k].y;
                        int sdx = (x1 > x0) ? 1 : (x1 < x0 ? -1 : 0);
                        int sdy = (y1 > y0) ? 1 : (y1 < y0 ? -1 : 0);
                        for (int tx = x0, ty = y0; ; tx += sdx, ty += sdy) {
                            hierTunnelUg[axis][board.at(tx, ty)] |= ugBit(hopTiers[rev[k].tier].id);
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
    return nullptr;
    };
    // Poles come last, on tiles left free. A machine or inserter whose last such tile a
    // route took gets one kept clear, for the next pass. Returns whether there were any.
    struct PoleKind { int size; double supply; };
    std::vector<PoleKind> poleKinds; // the chosen pole, and the small one that fills gaps
    std::set<std::string> electric;
    if (m_fluidPorts.contains("poles") && m_fluidPorts.contains("electric")) {
        const json& polesData = m_fluidPorts["poles"];
        for (const std::string& n : {settings.defaultPole, std::string("substation"), std::string("medium-electric-pole"), std::string("small-electric-pole")}) {
            if (n.empty() || !polesData.contains(n)) continue;
            const int size = polesData[n].value("size", 1);
            if (poleKinds.empty() || size == 1) poleKinds.push_back({size, polesData[n].value("supply", 2.5)});
            if (size == 1) break;
        }
        for (const auto& n : m_fluidPorts["electric"]) electric.insert(n.get<std::string>());
    }
    auto keepPoleTiles = [&]() {
        // Spots where a pole of this kind powers the footprint, as the pole placement counts it.
        auto spots = [&](const std::array<int, 4>& f, const PoleKind& k, auto&& free, auto&& visit) {
            const int R = static_cast<int>(std::ceil(k.supply)) + k.size;
            for (int y = f[1] - R; y <= f[1] + f[3] + R; ++y)
                for (int x = f[0] - R; x <= f[0] + f[2] + R; ++x) {
                    const double cx = x + k.size / 2.0, cy = y + k.size / 2.0;
                    if (f[0] + 0.2 >= cx + k.supply || f[0] + f[2] - 0.2 <= cx - k.supply ||
                        f[1] + 0.2 >= cy + k.supply || f[1] + f[3] - 0.2 <= cy - k.supply) continue;
                    bool ok = true;
                    for (int dx = 0; dx < k.size && ok; ++dx)
                        for (int dy = 0; dy < k.size && ok; ++dy) ok = free(x + dx, y + dy);
                    if (ok && !visit(x, y)) return;
                }
        };
        auto freeNow = [&](int x, int y) { return board.in(x, y) && !(board.f(x, y) & fbpg::RouterBoard::Occupied); };
        auto freeBefore = [&](int x, int y) {
            return snapBoard.in(x, y) && snapBoard.f(x, y) == 0 && !portAt[snapBoard.at(x, y)] && !resvAt[snapBoard.at(x, y)];
        };
        std::vector<size_t> dark;
        for (size_t i = 0; i < snapCombined.entities.size(); ++i) {
            if (!electric.count(snapCombined.entities[i].name)) continue;
            bool any = false;
            for (const auto& k : poleKinds)
                if (!any) spots(snapCombined.footprints[i], k, freeNow, [&](int, int) { any = true; return false; });
            if (!any) dark.push_back(i);
        }
        bool kept = false;
        while (!dark.empty() && !poleKinds.empty()) {
            const PoleKind& k = poleKinds.back();
            std::map<std::pair<int, int>, std::vector<size_t>> covers;
            for (size_t i : dark) spots(snapCombined.footprints[i], k, freeBefore, [&](int x, int y) { covers[{x, y}].push_back(i); return true; });
            if (covers.empty()) break;
            const auto best = std::max_element(covers.begin(), covers.end(), [](const auto& a, const auto& b) { return a.second.size() < b.second.size(); });
            for (int dx = 0; dx < k.size; ++dx)
                for (int dy = 0; dy < k.size; ++dy) snapBoard.mark(best->first.first + dx, best->first.second + dy, fbpg::RouterBoard::Occupied);
            if (synthDbg) std::cerr << "HIER_POLE (" << best->first.first << "," << best->first.second << ") for " << best->second.size() << std::endl;
            dark.erase(std::remove_if(dark.begin(), dark.end(), [&](size_t i) {
                return std::find(best->second.begin(), best->second.end(), i) != best->second.end(); }), dark.end());
            kept = true;
        }
        return kept;
    };
    const char* hierWhy = nullptr;
    constexpr int kHierPasses = 16;
    for (int pass = 0; pass < kHierPasses; ++pass) {
        if (pass > 0) {
            combined = snapCombined;
            board = snapBoard;
            hierPipeFluid = snapPipeFluid;
            for (int a = 0; a < 2; ++a) { hierPipeTunnel[a] = snapPipeTunnel[a]; hierTunnelUg[a] = snapTunnelUg[a]; }
            sourceOfImport = snapSourceOfImport;
            mergedExports = snapMergedExports;
            hierPipeRoutes.clear();
            curFluidId = 0;
        }
        hierWhy = routeAllItems();
        if (!hierWhy && pass + 1 < kHierPasses && keepPoleTiles()) continue;
        if (!hierWhy) break;
        if (std::string(hierWhy) != "inter_cluster_route_fail" && std::string(hierWhy) != "no_splitter_branch" && std::string(hierWhy) != "no_merge_splitter") break;
        if (synthDbg) std::cerr << "HIER_PASS " << pass << " failed at " << hierFail.item << std::endl;
        // Tiles this pass's earlier routes took near the failed route get dearer.
        const int m = 8;
        for (size_t i = snapCombined.entities.size(); i < combined.entities.size(); ++i) {
            const auto& f = combined.footprints[i];
            if (f[0] < hierFail.x0 - m || f[0] > hierFail.x1 + m || f[1] < hierFail.y0 - m || f[1] > hierFail.y1 + m) continue;
            if (board.in(f[0], f[1])) hierHist[board.at(f[0], f[1])] += 6;
        }
        auto fit = std::find(routeOrder.begin(), routeOrder.end(), hierFail.item);
        if (fit != routeOrder.end()) std::rotate(routeOrder.begin(), fit, fit + 1);
    }
    if (hierWhy) return fallbackDense(hierWhy);

    // Factorio 2.x carries no fluid in a pipe network whose bounding box exceeds
    // the pipeline extent (measured: 320 tiles per axis; pumps split networks).
    // Each fluid import port carries what its cluster uses (shared among that
    // cluster's ports of the item): a pump carries the demand downstream of it.
    std::vector<FluidPortRate> fluidPorts;
    {
        std::map<std::pair<int, std::string>, int> portsOf;
        for (const auto& gp : importsList) if (gp.port.fluid) ++portsOf[{gp.cluster, gp.port.item}];
        for (const auto& gp : importsList) {
            if (!gp.port.fluid) continue;
            double use = 0.0;
            for (const auto& st : clusters[gp.cluster]) use += stageConsumption(st, gp.port.item);
            fluidPorts.push_back({gp.port.item, gp.port.x, gp.port.y, true, use / portsOf[{gp.cluster, gp.port.item}]});
        }
        for (const auto& gp : exportsList)
            if (gp.port.fluid) fluidPorts.push_back({gp.port.item, gp.port.x, gp.port.y, false, 0.0});
    }
    if (const char* why = splitPipeNetworks(combined, hierPipeRoutes, fluidPorts, pipes)) return fallbackDense(why);

    // An export belt no import is routed from strands its machines' output. Exports
    // are split into full belts, so with fewer imports than exports every import
    // is already full: the consumers take one belt each, and no layout of them
    // takes more. Anything else is a routing gap.
    {
        std::set<std::pair<int, int>> used;
        for (const auto& [ip, ep] : sourceOfImport) used.insert(ep);
        used.insert(mergedExports.begin(), mergedExports.end());
        std::map<std::string, int> stranded;
        for (const auto& gp : exportsList)
            if (!gp.port.fluid && !used.count({gp.port.x, gp.port.y})) {
                const auto ii = impsByItem.find(gp.port.item);
                const size_t nImp = ii == impsByItem.end() ? 0 : ii->second.size();
                if (nImp == 0 || nImp >= expByItem[gp.port.item].size()) {
                    if (synthDbg) {
                        std::cerr << "HIER_UNROUTED " << gp.port.item << " of cluster " << gp.cluster << ", exports from";
                        for (const auto& e : expByItem[gp.port.item]) std::cerr << " " << e.cluster;
                        std::cerr << ", imports by";
                        if (nImp) for (const auto& i : ii->second) std::cerr << " " << i.cluster;
                        std::cerr << std::endl;
                    }
                    return fallbackDense("export_unrouted");
                }
                ++stranded[gp.port.item];
            }
        for (const auto& [item, n] : stranded) {
            const size_t nImp = impsByItem.at(item).size();
            combined.warnings.push_back(getItemName(item) + ": " + std::to_string(expByItem[item].size()) +
                                        " belts are made but its consumers take " + std::to_string(nImp) +
                                        " (one each); " + std::to_string(n) + " belt" + (n > 1 ? "s stay" : " stays") +
                                        " on the producers");
        }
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
                // The cluster of the export the route came from (a split stage has several).
                int pc = -1;
                if (src != sourceOfImport.end())
                    for (const auto& gp : exportsList)
                        if (gp.port.x == src->second.first && gp.port.y == src->second.second) pc = gp.cluster;
                if (pc < 0) {
                    auto pit = producerCluster.find(c.itemId);
                    if (pit == producerCluster.end()) continue;
                    pc = pit->second;
                }
                auto ec = exportConnIdx.find({pc, c.itemId});
                if (ec == exportConnIdx.end()) continue;
                target = ec->second;
            }
            for (const auto& t : c.to) combined.connections[target].to.push_back({t.first + dx, t.second + dy});
        }
    }
    // The parts of a split fluid stage share one pipe, so each feeds every consumer. A
    // connection without one means a fluid that leaves the layout.
    for (const auto& [item, prod] : producerClusters) {
        if (prod.size() < 2 || !isFluid(item)) continue;
        std::vector<int> conns;
        std::vector<std::pair<int, int>> to;
        for (int pc : prod)
            if (auto ec = exportConnIdx.find({pc, item}); ec != exportConnIdx.end()) conns.push_back(ec->second);
        for (int k : conns) to.insert(to.end(), combined.connections[k].to.begin(), combined.connections[k].to.end());
        std::sort(to.begin(), to.end());
        to.erase(std::unique(to.begin(), to.end()), to.end());
        for (int k : conns) combined.connections[k].to = to;
    }

    // Label final product exits and extend final outputs / buried raw inputs along the shortest clear cardinal ray to the perimeter.
    {
        std::set<std::string> prodSet(combined.products.begin(), combined.products.end());
        std::set<std::pair<int, int>> labeledEnds;
        for (size_t i = 0; i < combined.entities.size(); ++i) {
            if (combined.entities[i].name == "display-panel" && combined.entities[i].text.rfind("OUT:", 0) == 0)
                labeledEnds.insert({combined.footprints[i][0], combined.footprints[i][1]});
        }
        // How many footprints lie on each board tile; entities added since the last look are counted first.
        std::vector<int> covered(static_cast<size_t>(board.w) * board.h, 0);
        size_t coveredUpTo = 0;
        auto cover = [&](const std::array<int, 4>& f, int by) {
            for (int y = f[1]; y < f[1] + f[3]; ++y)
                for (int x = f[0]; x < f[0] + f[2]; ++x)
                    if (board.in(x, y)) covered[board.at(x, y)] += by;
        };
        auto fpFree = [&](int x, int y, int ignoreIdx = -1) {
            for (; coveredUpTo < combined.footprints.size(); ++coveredUpTo) cover(combined.footprints[coveredUpTo], 1);
            auto on = [&](const std::array<int, 4>& f) { return x >= f[0] && x < f[0] + f[2] && y >= f[1] && y < f[1] + f[3]; };
            if (board.in(x, y)) return covered[board.at(x, y)] == (ignoreIdx >= 0 && on(combined.footprints[ignoreIdx]) ? 1 : 0);
            for (size_t i = 0; i < combined.footprints.size(); ++i)
                if (static_cast<int>(i) != ignoreIdx && on(combined.footprints[i])) return false;
            return true;
        };
        auto movePanel = [&](int pi, int x, int y) {
            fpFree(x, y); // counts what is new, so the old tile is counted
            cover(combined.footprints[pi], -1);
            combined.entities[pi].x = x + 0.5;
            combined.entities[pi].y = y + 0.5;
            combined.footprints[pi] = {x, y, 1, 1};
            cover(combined.footprints[pi], 1);
        };
        auto findBeltAt = [&](int x, int y) -> int {
            for (size_t i = 0; i < combined.entities.size(); ++i) {
                const auto& f = combined.footprints[i];
                if (x >= f[0] && x < f[0] + f[2] && y >= f[1] && y < f[1] + f[3] &&
                    combined.entities[i].name.find("transport-belt") != std::string::npos)
                    return static_cast<int>(i);
            }
            return -1;
        };
        auto findPanelFor = [&](int x, int y) -> int {
            for (size_t i = 0; i < combined.entities.size(); ++i) {
                if (combined.entities[i].name != "display-panel") continue;
                const auto& f = combined.footprints[i];
                if (std::abs(f[0] - x) + std::abs(f[1] - y) == 1) return static_cast<int>(i);
            }
            return -1;
        };
        int minEntX = INT_MAX, minEntY = INT_MAX, maxEntX = INT_MIN, maxEntY = INT_MIN;
        for (const auto& f : combined.footprints) {
            minEntX = std::min(minEntX, f[0]);
            minEntY = std::min(minEntY, f[1]);
            maxEntX = std::max(maxEntX, f[0] + f[2]);
            maxEntY = std::max(maxEntY, f[1] + f[3]);
        }
        auto clearRay = [&](int x, int y, int d, int ignoreIdx, int& outEndX, int& outEndY) -> int {
            int dx = fbpg::dxOf(d), dy = fbpg::dyOf(d);
            int steps = 0;
            int cx = x, cy = y;
            while (cx >= minEntX && cx < maxEntX && cy >= minEntY && cy < maxEntY) {
                cx += dx; cy += dy;
                if (!fpFree(cx, cy, ignoreIdx)) return -1;
                ++steps;
            }
            outEndX = cx; outEndY = cy;
            return steps;
        };

        // Its buffers, reused: each search resets only the states the last one touched.
        std::vector<int> escG(static_cast<size_t>(board.w) * board.h * 8, INT_MAX / 4), escPar(escG.size(), -1), escTouched;
        auto escapeBeltToPerimeter = [&](int startX, int startY, int startDir, bool forward,
                                         std::string beltName, int ignorePanelIdx,
                                         int& outEndX, int& outEndY, int& outEndDir) -> bool {
            std::string ugName = beltName;
            size_t upos = ugName.find("transport-belt");
            if (upos != std::string::npos) ugName.replace(upos, std::string("transport-belt").size(), "underground-belt");
            int ugMax = ugMaxMap.count(ugName) ? ugMaxMap[ugName] : 5;
            int ugId = board.nameId(ugName);
            const int bw = board.w;
            auto sid = [&](int x, int y, int di, int h) { return (((y - board.y0) * bw + (x - board.x0)) * 4 + di) * 2 + h; };
            auto minPerimDist = [&](int x, int y) {
                int dW = std::max(0, x - (minEntX - 1));
                int dE = std::max(0, maxEntX - x);
                int dN = std::max(0, y - (minEntY - 1));
                int dS = std::max(0, maxEntY - y);
                return std::min({dW, dE, dN, dS});
            };
            auto tileOk = [&](int x, int y) {
                if (!board.in(x, y)) return false;
                if (board.f(x, y) & (fbpg::RouterBoard::Occupied | fbpg::RouterBoard::FedInto | fbpg::RouterBoard::Grabbed))
                    return false;
                return fpFree(x, y, ignorePanelIdx);
            };
            for (int t : escTouched) { escG[t] = INT_MAX / 4; escPar[t] = -1; }
            escTouched.clear();
            std::vector<int>& gCost = escG;
            std::vector<int>& parent = escPar;
            using QItem = std::pair<int, int>;
            std::priority_queue<QItem, std::vector<QItem>, std::greater<QItem>> pq;
            int initDi = fbpg::dirIndex(forward ? startDir : fbpg::opposite(startDir));
            int s0 = sid(startX, startY, initDi, 0);
            gCost[s0] = 0;
            escTouched.push_back(s0);
            pq.push({10 * minPerimDist(startX, startY), s0});
            int bestGoal = -1;
            int exp = 0;
            constexpr int kMaxEscExp = 15000;
            while (!pq.empty() && exp < kMaxEscExp) {
                auto [f, s] = pq.top(); pq.pop();
                int isH = s & 1, di = (s >> 1) & 3, cell = s >> 3;
                int x = board.x0 + (cell % bw), y = board.y0 + (cell / bw);
                if (!isH && !(x == startX && y == startY) &&
                    (x <= minEntX - 1 || x >= maxEntX || y <= minEntY - 1 || y >= maxEntY)) {
                    bestGoal = s;
                    break;
                }
                if (f - 10 * minPerimDist(x, y) > gCost[s]) continue;
                ++exp;
                int curD = fbpg::kDirs[di];
                for (int ndi = 0; ndi < 4; ++ndi) {
                    int nd = fbpg::kDirs[ndi];
                    if (isH && nd != curD) continue;
                    if (x == startX && y == startY && !forward && nd != curD) continue;
                    if (nd == fbpg::opposite(curD)) continue;
                    int nx = x + fbpg::dxOf(nd), ny = y + fbpg::dyOf(nd);
                    if (!tileOk(nx, ny)) continue;
                    int ng = gCost[s] + 10 + (nd != curD ? 4 : 0);
                    int ns = sid(nx, ny, ndi, 0);
                    if (ng < gCost[ns]) {
                        escTouched.push_back(ns);
                        gCost[ns] = ng; parent[ns] = s;
                        pq.push({ng + 10 * minPerimDist(nx, ny), ns});
                    }
                }
                if (!isH && !(x == startX && y == startY)) {
                    int axis = (curD == Direction::East || curD == Direction::West) ? 0 : 1;
                    if (!(hierTunnelUg[axis][board.at(x, y)] & ugBit(ugId))) {
                        for (int k = 2; k <= ugMax; ++k) {
                            int ex = x + k * fbpg::dxOf(curD), ey = y + k * fbpg::dyOf(curD);
                            if (!board.in(ex, ey)) break;
                            int mx = x + (k - 1) * fbpg::dxOf(curD), my = y + (k - 1) * fbpg::dyOf(curD);
                            int mid = board.at(mx, my);
                            if ((hierTunnelUg[axis][mid] & ugBit(ugId)) ||
                                (board.ugName[mid] == ugId && (board.ugDir[mid] == curD || board.ugDir[mid] == fbpg::opposite(curD))))
                                break;
                            if (!tileOk(ex, ey)) continue;
                            if (hierTunnelUg[axis][board.at(ex, ey)] & ugBit(ugId)) continue;
                            int ng = gCost[s] + 10 * k + 18;
                            int ns = sid(ex, ey, di, 1);
                            if (ng < gCost[ns]) {
                                escTouched.push_back(ns);
                                gCost[ns] = ng; parent[ns] = s;
                                pq.push({ng + 10 * minPerimDist(ex, ey), ns});
                            }
                        }
                    }
                }
            }
            if (bestGoal < 0) return false;
            struct EscStep { int x, y, dir, h; };
            std::vector<EscStep> steps;
            for (int cur = bestGoal; cur >= 0; cur = parent[cur]) {
                int isH = cur & 1, di = (cur >> 1) & 3, cell = cur >> 3;
                steps.push_back({board.x0 + (cell % bw), board.y0 + (cell / bw), fbpg::kDirs[di], isH});
            }
            std::reverse(steps.begin(), steps.end());
            // Reject any self-revisited tile.
            std::set<std::pair<int, int>> seen;
            for (const auto& st : steps) if (!seen.insert({st.x, st.y}).second) return false;
            if (steps.size() < 2) return false;

            if (forward) {
                for (size_t k = 1; k < steps.size(); ++k) {
                    bool isEnd = (k + 1 == steps.size());
                    int d = isEnd ? steps[k].dir : steps[k + 1].dir;
                    BlueprintEntity be;
                    be.x = steps[k].x + 0.5;
                    be.y = steps[k].y + 0.5;
                    be.direction = d;
                    if (!isEnd && steps[k + 1].h) {
                        be.name = ugName; be.undergroundType = "input"; be.direction = steps[k + 1].dir;
                    } else if (steps[k].h) {
                        be.name = ugName; be.undergroundType = "output"; be.direction = steps[k].dir;
                        int axis = (steps[k].dir == Direction::East || steps[k].dir == Direction::West) ? 0 : 1;
                        int x0 = steps[k - 1].x, y0 = steps[k - 1].y, x1 = steps[k].x, y1 = steps[k].y;
                        int sdx = (x1 > x0) ? 1 : (x1 < x0 ? -1 : 0);
                        int sdy = (y1 > y0) ? 1 : (y1 < y0 ? -1 : 0);
                        for (int tx2 = x0, ty2 = y0; ; tx2 += sdx, ty2 += sdy) {
                            hierTunnelUg[axis][board.at(tx2, ty2)] |= ugBit(ugId);
                            if (tx2 == x1 && ty2 == y1) break;
                        }
                    } else {
                        be.name = beltName;
                    }
                    combined.entities.push_back(be);
                    combined.footprints.push_back({steps[k].x, steps[k].y, 1, 1});
                    board.addEntity(be, {steps[k].x, steps[k].y, 1, 1});
                }
                outEndX = steps.back().x;
                outEndY = steps.back().y;
                outEndDir = steps.back().dir;
            } else {
                // Backward search: flow goes from steps.back() -> steps[0].
                for (size_t k = steps.size() - 1; k >= 1; --k) {
                    int flowD = fbpg::opposite(steps[k].dir);
                    BlueprintEntity be;
                    be.x = steps[k].x + 0.5;
                    be.y = steps[k].y + 0.5;
                    be.direction = flowD;
                    if (steps[k].h) {
                        be.name = ugName; be.undergroundType = "input"; be.direction = flowD;
                    } else if (k + 1 < steps.size() && steps[k + 1].h) {
                        be.name = ugName; be.undergroundType = "output"; be.direction = fbpg::opposite(steps[k + 1].dir);
                        int axis = (steps[k + 1].dir == Direction::East || steps[k + 1].dir == Direction::West) ? 0 : 1;
                        int x0 = steps[k + 1].x, y0 = steps[k + 1].y, x1 = steps[k].x, y1 = steps[k].y;
                        int sdx = (x1 > x0) ? 1 : (x1 < x0 ? -1 : 0);
                        int sdy = (y1 > y0) ? 1 : (y1 < y0 ? -1 : 0);
                        for (int tx2 = x0, ty2 = y0; ; tx2 += sdx, ty2 += sdy) {
                            hierTunnelUg[axis][board.at(tx2, ty2)] |= ugBit(ugId);
                            if (tx2 == x1 && ty2 == y1) break;
                        }
                    } else {
                        be.name = beltName;
                    }
                    combined.entities.push_back(be);
                    combined.footprints.push_back({steps[k].x, steps[k].y, 1, 1});
                    board.addEntity(be, {steps[k].x, steps[k].y, 1, 1});
                }
                outEndX = steps.back().x;
                outEndY = steps.back().y;
                outEndDir = fbpg::opposite(steps.back().dir);
            }
            return true;
        };

        // 1. Final product exits: extend along the shortest clear cardinal ray (preferring East on ties),
        //    or fall back to a best-effort A* escape with underground belts if landlocked.
        std::set<std::pair<int, int>> handledEnds;
        for (const auto& c : combined.connections) {
            if (c.external || !prodSet.count(c.itemId) || c.to.empty()) continue;
            int tx = c.to.back().first, ty = c.to.back().second;
            if (!handledEnds.insert({tx, ty}).second) continue;
            int bi = findBeltAt(tx, ty);
            bool already = false;
            for (int d : {Direction::East, Direction::South, Direction::North, Direction::West})
                if (labeledEnds.count({tx + fbpg::dxOf(d), ty + fbpg::dyOf(d)})) already = true;
            if (already) continue;

            int lblPref = Direction::East;
            if (bi >= 0 && !isFluid(c.itemId) && combined.entities[bi].undergroundType.empty()) {
                int bestDir = -1, bestSteps = INT_MAX, bestEx = tx, bestEy = ty;
                for (int d : {Direction::East, Direction::South, Direction::North, Direction::West}) {
                    if (d == fbpg::opposite(combined.entities[bi].direction)) continue;
                    int ex = tx, ey = ty;
                    int st = clearRay(tx, ty, d, -1, ex, ey);
                    if (st > 0 && st < bestSteps) {
                        bestSteps = st; bestDir = d; bestEx = ex; bestEy = ey;
                    }
                }
                if (bestDir >= 0) {
                    const std::string beltName = combined.entities[bi].name;
                    combined.entities[bi].direction = bestDir;
                    int dx = fbpg::dxOf(bestDir), dy = fbpg::dyOf(bestDir);
                    for (int x = tx + dx, y = ty + dy; ; x += dx, y += dy) {
                        BlueprintEntity be;
                        be.name = beltName;
                        be.x = x + 0.5;
                        be.y = y + 0.5;
                        be.direction = bestDir;
                        combined.entities.push_back(be);
                        combined.footprints.push_back({x, y, 1, 1});
                        board.addEntity(be, {x, y, 1, 1});
                        if (x == bestEx && y == bestEy) break;
                    }
                    tx = bestEx; ty = bestEy; lblPref = bestDir;
                } else {
                    int escX = tx, escY = ty, escD = combined.entities[bi].direction;
                    if (escapeBeltToPerimeter(tx, ty, combined.entities[bi].direction, true,
                                              combined.entities[bi].name, -1, escX, escY, escD)) {
                        tx = escX; ty = escY; lblPref = escD;
                    }
                }
            }
            double prodRate = 0.0;
            for (const auto& st : stages)
                if (st.itemId == c.itemId) prodRate += st.targetRate;
            int dirs[4] = {lblPref, Direction::East, Direction::South, Direction::North};
            for (int d : {dirs[0], dirs[1], dirs[2], dirs[3], Direction::West}) {
                int lx = tx + fbpg::dxOf(d), ly = ty + fbpg::dyOf(d);
                if (!fpFree(lx, ly)) continue;
                BlueprintEntity lbl;
                lbl.name = "display-panel";
                lbl.x = lx + 0.5;
                lbl.y = ly + 0.5;
                lbl.direction = Direction::North;
                char buf[96];
                snprintf(buf, sizeof(buf), "OUT: %s %.1f/s", getItemName(c.itemId).c_str(), prodRate);
                lbl.text = buf;
                lbl.iconName = stripPrefix(c.itemId);
                lbl.iconType = isFluid(c.itemId) ? "fluid" : "item";
                combined.entities.push_back(lbl);
                combined.footprints.push_back({lx, ly, 1, 1});
                labeledEnds.insert({lx, ly});
                break;
            }
        }

        // 2. External raw belt inputs: if buried inside the bounding box, pull straight out along the shortest clear ray,
        //    or fall back to a best-effort A* escape with underground belts if landlocked.
        for (auto& c : combined.connections) {
            if (!c.external || isFluid(c.itemId)) continue;
            int sx = c.from.first, sy = c.from.second;
            int bi = findBeltAt(sx, sy);
            if (bi < 0 || !combined.entities[bi].undergroundType.empty()) continue;
            int pi = findPanelFor(sx, sy);
            // Already on the outer perimeter?
            int dummyX = 0, dummyY = 0;
            if (clearRay(sx, sy, Direction::West, pi, dummyX, dummyY) == 1) continue;
            // Pick shortest clear cardinal ray along the belt's axis (no side-loading lane limits).
            int bestDir = -1, bestSteps = INT_MAX, bestEx = sx, bestEy = sy;
            const int inDir = combined.entities[bi].direction;
            for (int d : {Direction::West, Direction::North, Direction::South, Direction::East}) {
                if (d != fbpg::opposite(inDir)) continue;
                int ex = sx, ey = sy;
                int st = clearRay(sx, sy, d, pi, ex, ey);
                if (st > 1 && st < bestSteps) {
                    bestSteps = st; bestDir = d; bestEx = ex; bestEy = ey;
                }
            }
            if (bestDir >= 0) {
                const std::string beltName = combined.entities[bi].name;
                const int feedDir = fbpg::opposite(bestDir);
                int dx = fbpg::dxOf(bestDir), dy = fbpg::dyOf(bestDir);
                for (int x = sx + dx, y = sy + dy; ; x += dx, y += dy) {
                    BlueprintEntity be;
                    be.name = beltName;
                    be.x = x + 0.5;
                    be.y = y + 0.5;
                    be.direction = feedDir;
                    combined.entities.push_back(be);
                    combined.footprints.push_back({x, y, 1, 1});
                    board.addEntity(be, {x, y, 1, 1});
                    if (x == bestEx && y == bestEy) break;
                }
                c.from = {bestEx, bestEy};
                if (pi >= 0) {
                    movePanel(pi, bestEx + dx, bestEy + dy);
                }
            } else if (sx > minEntX && sx < maxEntX - 1 && sy > minEntY && sy < maxEntY - 1) {
                int escX = sx, escY = sy, escD = inDir;
                if (escapeBeltToPerimeter(sx, sy, inDir, false, combined.entities[bi].name, pi, escX, escY, escD)) {
                    c.from = {escX, escY};
                    if (pi >= 0) {
                        int opp = fbpg::opposite(escD);
                        movePanel(pi, escX + fbpg::dxOf(opp), escY + fbpg::dyOf(opp));
                    }
                }
            }
        }
    }

    finishLayout(combined, settings);
    if (combined.overlaps > 0) return fallbackDense("combined_overlaps");
    // The router can join a route onto a belt it cannot actually feed: check every
    // route arrives, as the game pairs underground belts.
    if (const auto unreached = analyzeLoad(combined, stages, *this).unreached; !unreached.empty()) {
        if (synthDbg) for (const auto& u : unreached) std::cerr << "HIER_UNREACHED " << u << std::endl;
        return fallbackDense("inter_cluster_unconnected");
    }
    combined.layoutBadge = "Hierarchical 2D (" + std::to_string(synthClusters2D) + "/" + std::to_string(nClust) + " clusters 2D)";
    return combined;
}

// Splits every pipe network of `info` whose bounding box exceeds the pipeline
// extent (320 tiles per axis, measured in game) by turning two plain pipes of
// an inter-cluster route into a pump, at the spot that leaves the smaller
// largest part, until all fit. Networks are built as validate_layout.py builds
// them: pipes join all sides, pipe-to-grounds their open side and their
// underground partner, pumps and machines join nothing. Returns a fallback
// reason, or nullptr when every network fits.
const char* DataProcessor::splitPipeNetworks(LayoutInfo& info, const std::vector<std::pair<std::string, std::vector<int>>>& routes,
                                             const std::vector<FluidPortRate>& ports, const PipeNames& pipes) const {
    constexpr int kExtent = 320;
    auto kindOf = [](const std::string& n) { // 1 pipe, 2 pipe-to-ground, 0 other
        if (strHas(n, "pipe-to-ground")) return 2;
        if (strHas(n, "pipe") && !strHas(n, "heat-pipe")) return 1;
        return 0;
    };
    std::vector<char> removed(info.entities.size(), 0);
    bool fits = false;
    for (int round = 0; round < 64 && !fits; ++round) {
        // Tiles of pipe-likes and their adjacency.
        std::map<std::pair<int, int>, int> at; // tile -> node
        std::vector<int> entOf;
        for (size_t i = 0; i < info.entities.size(); ++i) {
            if (removed[i] || !kindOf(info.entities[i].name)) continue;
            at[{info.footprints[i][0], info.footprints[i][1]}] = static_cast<int>(entOf.size());
            entOf.push_back(static_cast<int>(i));
        }
        const int n = static_cast<int>(entOf.size());
        std::vector<std::vector<int>> adj(n);
        auto pos = [&](int v) { return std::pair<int, int>{info.footprints[entOf[v]][0], info.footprints[entOf[v]][1]}; };
        auto side = [&](int v, int d) { // joins above ground on side d
            const auto& e = info.entities[entOf[v]];
            return kindOf(e.name) == 1 || e.direction == d;
        };
        for (int v = 0; v < n; ++v) {
            auto [x, y] = pos(v);
            for (int d : {Direction::East, Direction::South}) {
                auto it = at.find({x + dxOf(d), y + dyOf(d)});
                if (it != at.end() && side(v, d) && side(it->second, opposite(d))) { adj[v].push_back(it->second); adj[it->second].push_back(v); }
            }
            const auto& e = info.entities[entOf[v]];
            if (kindOf(e.name) == 2) {
                int ud = opposite(e.direction);
                int maxLen = e.name == pipes.toGround ? pipes.toGroundMax : 10;
                for (int k = 1; k <= maxLen; ++k) {
                    auto it = at.find({x + k * dxOf(ud), y + k * dyOf(ud)});
                    if (it == at.end()) continue;
                    const auto& o = info.entities[entOf[it->second]];
                    if (kindOf(o.name) != 2 || (o.direction != ud && o.direction != e.direction)) continue;
                    if (o.direction == ud && v < it->second) { adj[v].push_back(it->second); adj[it->second].push_back(v); }
                    break; // (the partner finds this one too; joined once, from the lower node)
                }
            }
        }
        // Components with a cut set (tiles treated as absent) and their sides.
        std::vector<int> comp(n, -1);
        auto flood = [&](int start, const std::vector<char>& cut, std::vector<int>& mark, int id, int box[4]) {
            std::vector<int> stack = {start};
            mark[start] = id;
            box[0] = box[2] = pos(start).first; box[1] = box[3] = pos(start).second;
            while (!stack.empty()) {
                int v = stack.back(); stack.pop_back();
                auto [x, y] = pos(v);
                box[0] = std::min(box[0], x); box[1] = std::min(box[1], y); box[2] = std::max(box[2], x); box[3] = std::max(box[3], y);
                for (int u : adj[v]) if (!cut[u] && mark[u] != id) { mark[u] = id; stack.push_back(u); }
            }
            return std::max(box[2] - box[0], box[3] - box[1]) + 1;
        };
        std::vector<char> noCut(n, 0);
        int worst = -1, worstSide = 0;
        for (int v = 0, c = 0; v < n; ++v) {
            if (comp[v] >= 0) continue;
            int box[4];
            int sd = flood(v, noCut, comp, c, box);
            if (sd > kExtent && sd > worstSide) { worst = c; worstSide = sd; }
            ++c;
        }
        if (worst < 0) { fits = true; break; }
        // Candidate pumps on a route in that network (entities in flow order):
        // 1: two plain pipes in line with both neighbours; 2: the exit of a
        // pipe-to-ground hop of 3+ tiles, moved back two tiles, with the pump on
        // the freed tile and the old exit's (as FoldLayout's withPumps).
        struct Cand { const std::string* item; int kind, a, b, dir; int cutA, cutB, before, after; };
        std::set<std::pair<int, int>> taken; // every entity tile: a moved exit needs two free ones
        for (size_t i = 0; i < info.entities.size(); ++i) {
            if (removed[i]) continue;
            const auto& f = info.footprints[i];
            for (int yy = f[1]; yy < f[1] + f[3]; ++yy)
                for (int xx = f[0]; xx < f[0] + f[2]; ++xx) taken.insert({xx, yy});
        }
        auto tileOf = [&](int ei) { return std::pair<int, int>{info.footprints[ei][0], info.footprints[ei][1]}; };
        std::vector<Cand> cands;
        for (const auto& [item, ents] : routes) {
            for (size_t k = 1; k + 2 < ents.size(); ++k) {
                bool ok = true;
                for (size_t j = k - 1; j <= k + 2 && ok; ++j) ok = !removed[ents[j]] && kindOf(info.entities[ents[j]].name) == 1;
                if (!ok) continue;
                auto p0 = tileOf(ents[k - 1]), p1 = tileOf(ents[k]);
                int dx = p1.first - p0.first, dy = p1.second - p0.second;
                if (std::abs(dx) + std::abs(dy) != 1) continue;
                for (size_t j = k; j <= k + 2 && ok; ++j)
                    ok = tileOf(ents[j]).first - tileOf(ents[j - 1]).first == dx && tileOf(ents[j]).second - tileOf(ents[j - 1]).second == dy;
                if (!ok || comp[at[p1]] != worst) continue;
                int dir = dx == 1 ? Direction::East : dx == -1 ? Direction::West : dy == 1 ? Direction::South : Direction::North;
                const int va = at[p1], vb = at[tileOf(ents[k + 1])];
                int before = -1, after = -1;
                for (int u : adj[va]) if (u != vb) before = u;
                for (int u : adj[vb]) if (u != va) after = u;
                if (before < 0 || after < 0 || adj[va].size() != 2 || adj[vb].size() != 2) continue;
                cands.push_back({&item, 1, ents[k], ents[k + 1], dir, va, vb, before, after});
            }
            for (size_t k = 1; k + 1 < ents.size(); ++k) { // ents[k-1] hop entry, ents[k] its exit, ents[k+1] next
                const int en = ents[k - 1], ex = ents[k], nx = ents[k + 1];
                if (removed[en] || removed[ex] || removed[nx]) continue;
                if (kindOf(info.entities[en].name) != 2 || info.entities[ex].name != info.entities[en].name) continue;
                auto pe = tileOf(en), px = tileOf(ex), pn = tileOf(nx);
                int len = std::abs(px.first - pe.first) + std::abs(px.second - pe.second);
                if (len < 3 || (pe.first != px.first && pe.second != px.second)) continue;
                int dx = (px.first > pe.first) - (px.first < pe.first), dy = (px.second > pe.second) - (px.second < pe.second);
                if (pn.first - px.first != dx || pn.second - px.second != dy) continue;
                if (taken.count({px.first - dx, px.second - dy}) || taken.count({px.first - 2 * dx, px.second - 2 * dy})) continue;
                if (!at.count(px) || comp[at[px]] != worst) continue;
                const int vx = at[px], ve = at[pe], vn = at[pn];
                if (adj[vx].size() != 2) continue; // nothing else joins at the exit
                int dir = dx == 1 ? Direction::East : dx == -1 ? Direction::West : dy == 1 ? Direction::South : Direction::North;
                cands.push_back({&item, 2, en, ex, dir, vx, vx, ve, vn});
            }
        }
        int best = -1, bestSide = worstSide;
        std::vector<char> cut(n, 0);
        std::vector<int> mark(n, -1);
        int stamp = 0;
        for (size_t ci = 0; ci < cands.size(); ++ci) {
            const auto& c = cands[ci];
            cut[c.cutA] = cut[c.cutB] = 1;
            int boxA[4], boxB[4];
            int sa = flood(c.before, cut, mark, ++stamp, boxA);
            if (mark[c.after] != stamp) { // the pump really separates them
                int sb = flood(c.after, cut, mark, ++stamp, boxB);
                if (std::max(sa, sb) < bestSide) { bestSide = std::max(sa, sb); best = static_cast<int>(ci); }
            }
            cut[c.cutA] = cut[c.cutB] = 0;
        }
        if (best < 0) return "fluid_span_limit";
        const auto c = cands[best];
        // The pump carries what the import ports on its far side from the export use.
        double rate = 0.0;
        {
            cut[c.cutA] = cut[c.cutB] = 1;
            int box[4];
            flood(c.before, cut, mark, ++stamp, box);
            const int sideA = stamp;
            cut[c.cutA] = cut[c.cutB] = 0;
            auto nodeAt = [&](const FluidPortRate& p) { // the port tile or a pipe beside it, in this network
                for (auto [dx, dy] : {std::pair{0, 0}, {-1, 0}, {1, 0}, {0, -1}, {0, 1}}) {
                    auto it = at.find({p.x + dx, p.y + dy});
                    if (it != at.end() && comp[it->second] == worst) return it->second;
                }
                return -1;
            };
            double use[2] = {0.0, 0.0};
            int exportSide = -1;
            for (const auto& p : ports) {
                if (p.item != *c.item) continue;
                int v = nodeAt(p);
                if (v < 0 || v == c.cutA || v == c.cutB) continue;
                const int sideOf = mark[v] == sideA ? 0 : 1;
                if (p.import) use[sideOf] += p.rate;
                else exportSide = sideOf;
            }
            rate = exportSide < 0 ? std::max(use[0], use[1]) : use[1 - exportSide];
        }
        const std::string pumpName = selectPumpForRate(rate, true);
        if (pumpName.empty()) return "fluid_pump_rate";
        const bool across = c.dir == Direction::East || c.dir == Direction::West;
        const int ddx = dxOf(c.dir), ddy = dyOf(c.dir);
        int x0, y0;
        if (c.kind == 1) {
            x0 = std::min(info.footprints[c.a][0], info.footprints[c.b][0]);
            y0 = std::min(info.footprints[c.a][1], info.footprints[c.b][1]);
            removed[c.b] = 1;
        } else { // the exit moves back two tiles; the pump takes the freed tile and the old exit's
            const int ex = info.footprints[c.b][0], ey = info.footprints[c.b][1];
            BlueprintEntity& xe = info.entities[c.b];
            xe.x -= 2 * ddx; xe.y -= 2 * ddy;
            info.footprints[c.b][0] = ex - 2 * ddx; info.footprints[c.b][1] = ey - 2 * ddy;
            x0 = std::min(ex, ex - ddx); y0 = std::min(ey, ey - ddy);
        }
        BlueprintEntity pe;
        pe.name = pumpName;
        pe.direction = c.dir;
        pe.x = x0 + (across ? 1.0 : 0.5);
        pe.y = y0 + (across ? 0.5 : 1.0);
        if (c.kind == 1) {
            info.entities[c.a] = pe;
            info.footprints[c.a] = {x0, y0, across ? 2 : 1, across ? 1 : 2};
        } else {
            info.entities.push_back(pe);
            info.footprints.push_back({x0, y0, across ? 2 : 1, across ? 1 : 2});
            removed.push_back(0);
        }
    }
    {
        std::vector<BlueprintEntity> ents;
        std::vector<std::array<int, 4>> fps;
        for (size_t i = 0; i < info.entities.size(); ++i) {
            if (removed[i]) continue;
            ents.push_back(std::move(info.entities[i]));
            fps.push_back(info.footprints[i]);
        }
        info.entities = std::move(ents);
        info.footprints = std::move(fps);
    }
    // Still too large after 64 pumps: give up rather than emit a dead network.
    return fits ? nullptr : "fluid_span_limit";
}

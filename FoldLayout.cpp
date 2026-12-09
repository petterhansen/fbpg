// Square fold (GlobalSettings::squareFold): a long production line is cut
// into strips of consecutive stages, stacked top to bottom so the whole
// layout comes close to a square. Every strip is an ordinary layout (stages
// above, bus below, raw inputs from the left). Items an earlier strip makes
// for a later one leave on a row that runs to the strip's right edge and
// arrive on a row that starts at the next strip's left edge; items needed
// further down pass through the strips in between on a row of their own.
// A router lays the transfer belts and pipes: from each export port around
// the right of the strip, back along the gap below its bus and down the left
// side into the import port, hopping whatever it must cross underground.
#include "DataProcessor.h"
#include <algorithm>
#include <climits>
#include <cmath>
#include <functional>
#include <iostream>
#include <map>
#include <queue>
#include <set>
#include <cstdio>
#include <future>
#include <chrono>

namespace {
int dxOf(int d) { return d == Direction::East ? 1 : d == Direction::West ? -1 : 0; }
int dyOf(int d) { return d == Direction::South ? 1 : d == Direction::North ? -1 : 0; }
int turnL(int d) { return (d + 12) % 16; }
int turnR(int d) { return (d + 4) % 16; }
int opposite(int d) { return (d + 8) % 16; }
int dirIndex(int d) { return d / 4; }
const int kDirs[4] = {Direction::North, Direction::East, Direction::South, Direction::West};
bool contains(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }

// Everything already placed, as the router sees it.
struct Board {
    int x0 = 0, y0 = 0, w = 0, h = 0;
    enum : unsigned char { Occupied = 1, FedInto = 2, Grabbed = 4, Fluidish = 8 };
    std::vector<unsigned char> flags;
    std::vector<int> ugName, ugDir; // underground belts and pipe-to-grounds: name id (-1 none), direction
    std::vector<char> ugIn;          // underground belts: an input
    std::vector<unsigned char> cost; // extra step cost (inside a strip)
    std::map<std::string, int> names;

    bool in(int x, int y) const { return x >= x0 && y >= y0 && x < x0 + w && y < y0 + h; }
    int at(int x, int y) const { return (y - y0) * w + (x - x0); }
    unsigned char f(int x, int y) const { return in(x, y) ? flags[at(x, y)] : Occupied; }
    int nameId(const std::string& n) {
        auto it = names.find(n);
        if (it != names.end()) return it->second;
        int id = static_cast<int>(names.size());
        names[n] = id;
        return id;
    }
    void mark(int x, int y, unsigned char bit) { if (in(x, y)) flags[at(x, y)] |= bit; }

    void addEntity(const BlueprintEntity& e, const std::array<int, 4>& fp) {
        for (int dx = 0; dx < fp[2]; ++dx)
            for (int dy = 0; dy < fp[3]; ++dy) mark(fp[0] + dx, fp[1] + dy, Occupied);
        const std::string& n = e.name;
        int d = e.direction, ex = dxOf(d), ey = dyOf(d);
        if (contains(n, "splitter")) {
            for (int dx = 0; dx < fp[2]; ++dx)
                for (int dy = 0; dy < fp[3]; ++dy) mark(fp[0] + dx + ex, fp[1] + dy + ey, FedInto);
        } else if (contains(n, "underground-belt")) {
            if (e.undergroundType == "output") mark(fp[0] + ex, fp[1] + ey, FedInto);
            if (in(fp[0], fp[1])) {
                ugName[at(fp[0], fp[1])] = nameId(n);
                ugDir[at(fp[0], fp[1])] = d;
                ugIn[at(fp[0], fp[1])] = e.undergroundType == "input";
            }
        } else if (contains(n, "transport-belt")) {
            mark(fp[0] + ex, fp[1] + ey, FedInto);
        } else if (contains(n, "inserter")) {
            int r = contains(n, "long") ? 2 : 1;
            mark(fp[0] + ex * r, fp[1] + ey * r, Grabbed);
            mark(fp[0] - ex * r, fp[1] - ey * r, Grabbed);
        } else if (contains(n, "pipe-to-ground")) {
            mark(fp[0], fp[1], Fluidish);
            if (in(fp[0], fp[1])) { ugName[at(fp[0], fp[1])] = nameId(n); ugDir[at(fp[0], fp[1])] = d; }
        } else if (contains(n, "pipe")) {
            mark(fp[0], fp[1], Fluidish);
        }
        if (fp[2] * fp[3] > 1 && !contains(n, "splitter"))
            for (int dx = 0; dx < fp[2]; ++dx)
                for (int dy = 0; dy < fp[3]; ++dy) mark(fp[0] + dx, fp[1] + dy, Fluidish);
    }
};

struct Placed { std::string name; int x, y, dir; std::string ugType; };

// FBPG_FOLD_TIME: where the fold spends its time.
struct FoldTimer {
    double strips = 0, negotiate = 0, lay = 0, board = 0;
    long routes = 0, expanded = 0;
};
thread_local FoldTimer g_foldTime;
double nowSec() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// One transfer: from an export port (entered moving East) to an import port
// (left moving East). Returns the entities to place, empty when no route.
std::vector<Placed> routeOnce(const Board& B, const std::vector<char>& ban, const LayoutPort& from, const LayoutPort& to, bool fluid,
                              const std::string& belt, const std::string& underground, int ugReach,
                              const std::string& pipe, const std::string& ptg, int ptgReach,
                              const std::vector<float>* extra, int maxExpand, int window) {
    const int N = B.w * B.h * 4;
    // Search state is kept between calls and reset lazily (a stamp per
    // state): clearing whole-board arrays for every route cost more than
    // the searches themselves.
    struct Buffers {
        std::vector<float> g;
        std::vector<int> parent, how; // how: 0 belt/pipe, L>0 underground of length L; low bits: out dir index
        std::vector<unsigned> stamp;
        unsigned cur = 0;
    };
    thread_local Buffers buf;
    if (static_cast<int>(buf.g.size()) < N) {
        buf.g.resize(N);
        buf.parent.resize(N);
        buf.how.resize(N);
        buf.stamp.assign(N, 0);
        buf.cur = 0;
    }
    if (++buf.cur == 0) { std::fill(buf.stamp.begin(), buf.stamp.end(), 0u); buf.cur = 1; }
    auto& g = buf.g;
    auto& parent = buf.parent;
    auto& how = buf.how;
    auto touch = [&](int k) {
        if (buf.stamp[k] == buf.cur) return;
        buf.stamp[k] = buf.cur;
        g[k] = 1e30f;
        parent[k] = -1;
        how[k] = 0;
    };
    // Only a box around both ends, when a window is given.
    const int wx0 = window > 0 ? std::min(from.x, to.x) - window : INT_MIN, wx1 = window > 0 ? std::max(from.x, to.x) + window : INT_MAX;
    const int wy0 = window > 0 ? std::min(from.y, to.y) - window : INT_MIN, wy1 = window > 0 ? std::max(from.y, to.y) + window : INT_MAX;
    auto inWin = [&](int x, int y) { return B.in(x, y) && x >= wx0 && x <= wx1 && y >= wy0 && y <= wy1; };
    using QE = std::pair<float, int>;
    std::priority_queue<QE, std::vector<QE>, std::greater<QE>> open;
    auto key = [&](int x, int y, int d) { return B.at(x, y) * 4 + dirIndex(d); };
    // Slightly greedy: keeps the search small on big boards.
    auto hcost = [&](int x, int y) { return 1.5f * static_cast<float>(std::abs(x - to.x) + std::abs(y - to.y)); };
    if (!B.in(from.x, from.y) || !B.in(to.x, to.y)) return {};
    int start = key(from.x, from.y, Direction::East);
    touch(start);
    g[start] = 0;
    open.push({hcost(from.x, from.y), start});
    const int nameU = B.names.count(fluid ? ptg : underground) ? B.names.at(fluid ? ptg : underground) : -2;
    const int reach = fluid ? ptgReach : ugReach;

    auto banned = [&](int x, int y) { return B.in(x, y) && ban[B.at(x, y)]; };
    auto beltOk = [&](int x, int y) {
        if (banned(x, y)) return false;
        unsigned char f = B.f(x, y);
        return !(f & (Board::Occupied | Board::FedInto | Board::Grabbed));
    };
    // A pipe at (x, y) must not touch another fluid's pipes or machines, except
    // on the sides listed in `allow` (bit per direction index).
    const int namePtg = B.names.count(ptg) ? B.names.at(ptg) : -2;
    auto pipeOk = [&](int x, int y, int allow) {
        if ((B.f(x, y) & Board::Occupied) || banned(x, y)) return false;
        for (int k = 0; k < 4; ++k) {
            if (allow & (1 << k)) continue;
            int nx = x + dxOf(kDirs[k]), ny = y + dyOf(kDirs[k]);
            if (!(B.f(nx, ny) & Board::Fluidish)) continue;
            // A pipe-to-ground connects on its open side only.
            if (B.in(nx, ny) && B.ugName[B.at(nx, ny)] == namePtg && B.ugDir[B.at(nx, ny)] != opposite(kDirs[k])) continue;
            return false;
        }
        return true;
    };
    // An underground pair on this line must not catch, or be caught by, a
    // same-named one along the same axis.
    // Belts pair an input with the next same-named output facing the same
    // way; pipe-to-grounds pair with the next one on the axis facing back.
    auto lineClear = [&](int x, int y, int d, int len) {
        if (nameU < 0) return true;
        int ex = dxOf(d), ey = dyOf(d);
        auto ugAt = [&](int i) -> int { // index of a same-named parallel one i steps along, or -1
            int px = x + ex * i, py = y + ey * i;
            if (!B.in(px, py)) return -1;
            int k = B.at(px, py);
            if (B.ugName[k] != nameU) return -1;
            if (fluid ? (B.ugDir[k] == d || B.ugDir[k] == opposite(d)) : B.ugDir[k] == d) return k;
            return -1;
        };
        for (int i = 1; i < len; ++i)
            if (ugAt(i) >= 0) return false;
        for (int i = 1; i <= reach; ++i) { // behind the entry: one waiting for a partner ahead
            int k = ugAt(-i);
            if (k < 0) continue;
            if (fluid ? B.ugDir[k] == opposite(d) : B.ugIn[k] != 0) return false;
            break;
        }
        if (fluid)
            for (int i = len + 1; i <= len + reach; ++i) { // past the exit: one looking back
                int k = ugAt(i);
                if (k < 0) continue;
                if (B.ugDir[k] == d) return false;
                break;
            }
        return true;
    };

    // A path must not lay a tile it already used (loops are short).
    auto onPath = [&](int k, int cell) {
        for (int i = 0; i < 24 && k >= 0; ++i, k = parent[k]) {
            if (k / 4 == cell) return true;
            int L = how[k] >> 2;
            if (L > 0) { // the underground exit tile lies just behind this node
                int c = k / 4;
                int x = B.x0 + c % B.w - dxOf(kDirs[k % 4]), y = B.y0 + c / B.w - dyOf(kDirs[k % 4]);
                if (B.in(x, y) && B.at(x, y) == cell) return true;
            }
        }
        return false;
    };
    int goal = -1;
    int goalUg = 0, goalFrom = -1; // reached by an underground ending on the port
    int expanded = 0;
    while (!open.empty()) {
        auto [fs, k] = open.top();
        open.pop();
        int cell = k / 4, di = k % 4;
        int x = B.x0 + cell % B.w, y = B.y0 + cell / B.w, din = kDirs[di];
        if (fs - hcost(x, y) > g[k] + 1e-3f) continue;
        if (++expanded > maxExpand || goalFrom >= 0) break;
        float gc = g[k];
        if (x == to.x && y == to.y && din != Direction::West) {
            bool ok = fluid ? pipeOk(x, y, (1 << dirIndex(opposite(din))) | (1 << dirIndex(Direction::East)))
                            : beltOk(x, y);
            if (ok) { goal = k; break; }
        }
        float step = 1.0f + B.cost[cell] + (extra ? (*extra)[cell] : 0.0f);
        // Plain tile.
        bool plain = fluid ? pipeOk(x, y, 1 << dirIndex(opposite(din))) : beltOk(x, y);
        if (plain) {
            for (int dout : {din, turnL(din), turnR(din)}) {
                int nx = x + dxOf(dout), ny = y + dyOf(dout);
                if (!inWin(nx, ny) || (nx == from.x && ny == from.y)) continue;
                if (onPath(k, B.at(nx, ny))) continue;
                int nk = key(nx, ny, dout);
                float ng = gc + step + (dout != din ? 0.2f : 0.0f);
                touch(nk);
                if (ng < g[nk]) { g[nk] = ng; parent[nk] = k; how[nk] = dirIndex(dout); open.push({ng + hcost(nx, ny), nk}); }
            }
        }
        // Underground, only to pass something.
        int fx = x + dxOf(din), fy = y + dyOf(din);
        bool frontBlocked = fluid ? !pipeOk(fx, fy, 1 << dirIndex(opposite(din))) : !beltOk(fx, fy);
        bool entryOk = fluid ? !(B.f(x, y) & Board::Occupied) && !banned(x, y) : beltOk(x, y);
        // A pipe-to-ground only connects along its axis, so it may also start
        // where a plain pipe would touch another fluid.
        // Also under tiles other routes want (negotiation prices them).
        bool frontPriced = extra && B.in(fx, fy) && (*extra)[B.at(fx, fy)] > 0.0f;
        if ((frontBlocked || frontPriced || (fluid && !plain)) && entryOk && nameU != -2) {
            for (int L = 2; L <= reach; ++L) {
                int qx = x + dxOf(din) * L, qy = y + dyOf(din) * L;
                if (!inWin(qx, qy)) break;
                bool exitOk = fluid ? !(B.f(qx, qy) & Board::Occupied) && !banned(qx, qy) : beltOk(qx, qy);
                if (!exitOk) continue;
                if (!lineClear(x, y, din, L)) break;
                if (qx == to.x && qy == to.y && din == Direction::East) { // surfaces into the port
                    goalUg = (L << 2) | dirIndex(din);
                    goalFrom = k;
                    break;
                }
                int nx = qx + dxOf(din), ny = qy + dyOf(din);
                if (!inWin(nx, ny)) break;
                if ((nx == from.x && ny == from.y) || onPath(k, B.at(nx, ny)) || onPath(k, B.at(qx, qy))) continue;
                int nk = key(nx, ny, din);
                float ng = gc + L + 3.0f + (extra ? (*extra)[B.at(qx, qy)] : 0.0f);
                touch(nk);
                if (ng < g[nk]) { g[nk] = ng; parent[nk] = k; how[nk] = (L << 2) | dirIndex(din); open.push({ng + hcost(nx, ny), nk}); }
            }
        }
    }
    std::vector<Placed> out;
    if (goal < 0 && goalFrom >= 0) {
        int cell = goalFrom / 4;
        int x = B.x0 + cell % B.w, y = B.y0 + cell / B.w;
        int L = goalUg >> 2;
        if (fluid) {
            out.push_back({ptg, x + L, y, Direction::East, ""});
            out.push_back({ptg, x, y, Direction::West, ""});
        } else {
            out.push_back({underground, x + L, y, Direction::East, "output"});
            out.push_back({underground, x, y, Direction::East, "input"});
        }
        goal = goalFrom;
    }
    g_foldTime.routes++;
    g_foldTime.expanded += expanded;
    if (goalFrom >= 0) {
        // Reached by an underground ending on the port: placed above.
    } else if (goal < 0) {
        if (std::getenv("FBPG_FOLD_DEBUG")) std::cerr << "  expanded " << expanded << std::endl;
        return {};
    } else {
        int cell = goal / 4;
        int x = B.x0 + cell % B.w, y = B.y0 + cell / B.w;
        out.push_back(fluid ? Placed{pipe, x, y, Direction::North, ""} : Placed{belt, x, y, Direction::East, ""});
    }
    for (int k = goal; parent[k] >= 0; k = parent[k]) {
        int pk = parent[k];
        int pcell = pk / 4;
        int px = B.x0 + pcell % B.w, py = B.y0 + pcell / B.w;
        int pdin = kDirs[pk % 4];
        int L = how[k] >> 2, dout = kDirs[how[k] & 3];
        if (L == 0) {
            out.push_back(fluid ? Placed{pipe, px, py, Direction::North, ""} : Placed{belt, px, py, dout, ""});
        } else {
            int qx = px + dxOf(pdin) * L, qy = py + dyOf(pdin) * L;
            if (fluid) {
                out.push_back({ptg, qx, qy, pdin, ""});
                out.push_back({ptg, px, py, opposite(pdin), ""});
            } else {
                out.push_back({underground, qx, qy, pdin, "output"});
                out.push_back({underground, px, py, pdin, "input"});
            }
        }
    }
    return out;
}

// Factorio 2.0 stops a pipe network that does not fit in 320x320 tiles. Put a
// pump (two tiles, pointing downstream) into the path whenever the stretch
// since the last one would get wider than `span`: on two plain pipes in line,
// or at the end of a pipe-to-ground hop shortened by two tiles where those are
// free. The path runs from the import back to the export; fluid flows the
// other way.
std::vector<Placed> withPumps(const std::vector<Placed>& path, const std::string& pipe, const std::string& pump,
                              const std::function<bool(int, int)>& freeTile, bool& complete, int span = 230) {
    complete = true;
    std::vector<Placed> f(path.rbegin(), path.rend());
    const int n = static_cast<int>(f.size());
    auto plain = [&](int i) { return i >= 1 && i < n - 1 && f[i].name == pipe; };
    auto dirOf = [&](int a, int b, int& dx, int& dy) { // unit direction a -> b, if in line
        dx = (f[b].x > f[a].x) - (f[b].x < f[a].x);
        dy = (f[b].y > f[a].y) - (f[b].y < f[a].y);
        return (dx == 0) != (dy == 0);
    };
    auto adjacent = [&](int a, int b, int dx, int dy) { return f[b].x - f[a].x == dx && f[b].y - f[a].y == dy; };
    // The route itself is not on the board yet; it may pass over its own hops.
    std::set<std::pair<int, int>> own;
    for (const auto& p : f) own.insert({p.x, p.y});
    auto free = [&](int x, int y) { return !own.count({x, y}) && freeTile(x, y); };
    // 1: pump on f[j], f[j+1]. 2: f[j] is a hop's exit; move it back two tiles, pump on the two freed.
    auto spot = [&](int j) {
        if (j < 1 || j + 1 >= n) return 0;
        int dx, dy;
        if (plain(j) && plain(j + 1) && j + 2 < n && dirOf(j, j + 1, dx, dy) && adjacent(j, j + 1, dx, dy) &&
            adjacent(j - 1, j, dx, dy) && adjacent(j + 1, j + 2, dx, dy))
            return 1;
        if (f[j].name != pipe && f[j - 1].name == f[j].name && !f[j].ugType.size() && dirOf(j - 1, j, dx, dy) &&
            std::abs(f[j].x - f[j - 1].x) + std::abs(f[j].y - f[j - 1].y) >= 3 && adjacent(j, j + 1, dx, dy) &&
            free(f[j].x - dx, f[j].y - dy) && free(f[j].x - 2 * dx, f[j].y - 2 * dy))
            return 2;
        return 0;
    };
    std::vector<std::pair<int, int>> pumps; // (index, kind)
    int start = 0;
    // A long route also gets a pump near each end, so it never joins the rows
    // it links into one network (their own pumps may be far from the ports).
    int bx0 = INT_MAX, by0 = INT_MAX, bx1 = INT_MIN, by1 = INT_MIN;
    for (const auto& p : f) { bx0 = std::min(bx0, p.x); bx1 = std::max(bx1, p.x); by0 = std::min(by0, p.y); by1 = std::max(by1, p.y); }
    const bool longRoute = n > 0 && std::max(bx1 - bx0, by1 - by0) >= 60;
    if (longRoute)
        for (int j = 1; j < std::min(n - 1, 40); ++j)
            if (int kind = spot(j)) { pumps.push_back({j, kind}); start = kind == 1 ? j + 1 : j; break; }
    int x0 = f.empty() ? 0 : f[start].x, x1 = x0, y0 = f.empty() ? 0 : f[start].y, y1 = y0;
    for (int i = start; i < n; ++i) {
        x0 = std::min(x0, f[i].x); x1 = std::max(x1, f[i].x);
        y0 = std::min(y0, f[i].y); y1 = std::max(y1, f[i].y);
        if (std::max(x1 - x0, y1 - y0) < span) continue;
        int pick = -1, kind = 0;
        for (int j = i - 1; j > start + 1 && pick < 0; --j)
            if ((kind = spot(j))) pick = j;
        for (int j = i; j < n && pick < 0; ++j)
            if ((kind = spot(j))) pick = j;
        if (pick < 0) { complete = false; break; }
        { // a spot found only past the span still leaves this stretch too long
            int sx0 = f[start].x, sx1 = sx0, sy0 = f[start].y, sy1 = sy0;
            for (int j = start; j <= pick + 1 && j < n; ++j) {
                sx0 = std::min(sx0, f[j].x); sx1 = std::max(sx1, f[j].x);
                sy0 = std::min(sy0, f[j].y); sy1 = std::max(sy1, f[j].y);
            }
            if (std::max(sx1 - sx0, sy1 - sy0) > 300) complete = false;
        }
        pumps.push_back({pick, kind});
        start = kind == 1 ? pick + 1 : pick;
        i = start;
        x0 = x1 = f[i].x; y0 = y1 = f[i].y;
    }
    if (longRoute && complete) {
        bool tail = false;
        for (int j = n - 3; j > start + 1 && j > n - 40 && !tail; --j)
            if (int kind = spot(j)) { pumps.push_back({j, kind}); tail = true; }
        if (pumps.empty() || !tail) complete = false;
    }
    if (std::getenv("FBPG_FOLD_DEBUG")) {
        std::cerr << "PUMPS n=" << n << " box " << bx0 << "," << by0 << "-" << bx1 << "," << by1 << " complete " << complete << " at";
        for (auto& p : pumps) std::cerr << " " << f[p.first].x << "," << f[p.first].y << "/" << p.second;
        std::cerr << std::endl;
    }
    if (pumps.empty()) return path;
    std::vector<Placed> out;
    size_t pi = 0;
    for (int i = 0; i < n; ++i) {
        if (pi < pumps.size() && pumps[pi].first == i) {
            int dx, dy;
            const int kind = pumps[pi++].second;
            if (kind == 1) dirOf(i, i + 1, dx, dy);
            else dirOf(i - 1, i, dx, dy);
            int dir = dx > 0 ? Direction::East : dx < 0 ? Direction::West : dy > 0 ? Direction::South : Direction::North;
            int ax = kind == 1 ? f[i].x : f[i].x - dx, ay = kind == 1 ? f[i].y : f[i].y - dy; // the pump's tiles: a, a + d
            int bx = ax + dx, by = ay + dy;
            if (kind == 2) out.push_back({f[i].name, f[i].x - 2 * dx, f[i].y - 2 * dy, f[i].dir, ""});
            out.push_back({pump, std::min(ax, bx), std::min(ay, by), dir, ""});
            if (kind == 1) ++i;
        } else {
            out.push_back(f[i]);
        }
    }
    return out;
}

// A* may lay a path across itself (same tile, other direction); ban the
// tiles of such a loop and try again.
std::vector<Placed> route(const Board& B, const LayoutPort& from, const LayoutPort& to, bool fluid,
                          const std::string& belt, const std::string& underground, int ugReach,
                          const std::string& pipe, const std::string& ptg, int ptgReach,
                          const std::vector<float>* extra = nullptr, int maxExpand = 2000000) {
    // Near the ends first (cheap), then the whole board.
    for (int window : {24, 0}) {
    // Banned tiles (loops found so far); kept between calls, cleared on the way out.
    thread_local std::vector<char> ban;
    thread_local std::vector<int> banned;
    if (ban.size() < B.flags.size()) ban.assign(B.flags.size(), 0);
    struct Unban {
        ~Unban() { for (int c : banned) ban[c] = 0; banned.clear(); }
    } unban;
    for (int attempt = 0; attempt < 8; ++attempt) {
        auto path = routeOnce(B, ban, from, to, fluid, belt, underground, ugReach, pipe, ptg, ptgReach, extra, maxExpand, window);
        if (path.empty()) {
            if (std::getenv("FBPG_FOLD_DEBUG")) std::cerr << "  A* found nothing on attempt " << attempt << " window " << window << std::endl;
            break;
        }
        std::map<std::pair<int, int>, int> seen;
        bool clean = true;
        for (int i = 0; i < static_cast<int>(path.size()) && clean; ++i) {
            auto [it, fresh] = seen.insert({{path[i].x, path[i].y}, i});
            if (fresh) continue;
            clean = false;
            if (std::getenv("FBPG_FOLD_DEBUG")) std::cerr << "  path crosses itself at " << path[i].x << "," << path[i].y << " loop " << i - it->second << std::endl;
            if (B.in(path[i].x, path[i].y)) { ban[B.at(path[i].x, path[i].y)] = 1; banned.push_back(B.at(path[i].x, path[i].y)); }
        }
        // An underground pair must not span another of the route's own
        // undergrounds of the same kind on its line: they would pair wrongly.
        for (size_t i = 0; i + 1 < path.size() && clean; ++i) {
            const Placed& a = path[i];
            const Placed& b = path[i + 1];
            bool ugA = a.name == underground || a.name == ptg;
            if (!ugA || b.name != a.name || (a.x != b.x && a.y != b.y) || std::abs(a.x - b.x) + std::abs(a.y - b.y) < 2) continue;
            for (size_t k = 0; k < path.size() && clean; ++k) {
                const Placed& c = path[k];
                if (k == i || k == i + 1 || c.name != a.name) continue;
                bool between = a.x == b.x ? c.x == a.x && c.y > std::min(a.y, b.y) && c.y < std::max(a.y, b.y)
                                          : c.y == a.y && c.x > std::min(a.x, b.x) && c.x < std::max(a.x, b.x);
                if (!between) continue;
                clean = false;
                if (std::getenv("FBPG_FOLD_DEBUG")) std::cerr << "  underground spans its own at " << c.x << "," << c.y << std::endl;
                if (B.in(c.x, c.y)) { ban[B.at(c.x, c.y)] = 1; banned.push_back(B.at(c.x, c.y)); }
            }
        }
        if (clean) return path;
    }
    }
    return {};
}
} // namespace

LayoutInfo DataProcessor::foldLayout(const std::vector<ProductionStage>& stages,
                                     const std::unordered_map<std::string, std::string>& machineSelections,
                                     const GlobalSettings& settings) {
    const bool debug = std::getenv("FBPG_FOLD_DEBUG") != nullptr;
    g_foldTime = FoldTimer{};
    const double tStart = nowSec();
    LayoutInfo base = layoutBest(stages, machineSelections, settings, nullptr, false);
    const double tBase = nowSec() - tStart;
    struct Report {
        double t0, base;
        ~Report() {
            if (!std::getenv("FBPG_FOLD_TIME")) return;
            const auto& f = g_foldTime;
            std::cerr << "FOLDTIME total " << nowSec() - t0 << " base " << base << " strips " << f.strips << " board " << f.board
                      << " negotiate " << f.negotiate << " lay " << f.lay << " routes " << f.routes << " expanded " << f.expanded << std::endl;
        }
    } report{tStart, tBase};
    auto finished = [&](LayoutInfo l) {
        if (l.error.empty()) finishLayout(l, settings);
        return l;
    };
    if (!base.error.empty() || base.entities.empty()) return base;
    auto bbox = [](const LayoutInfo& l) {
        std::array<int, 4> b{INT_MAX, INT_MAX, INT_MIN, INT_MIN};
        for (const auto& f : l.footprints) {
            b[0] = std::min(b[0], f[0]); b[1] = std::min(b[1], f[1]);
            b[2] = std::max(b[2], f[0] + f[2] - 1); b[3] = std::max(b[3], f[1] + f[3] - 1);
        }
        return b;
    };
    auto bb = bbox(base);
    const double W = bb[2] - bb[0] + 1, H = bb[3] - bb[1] + 1;
    const int k0 = static_cast<int>(std::lround(std::sqrt(W / H)));
    if (k0 < 2) return finished(base);

    // Stage order and widths, left to right.
    std::vector<int> order;
    std::map<int, int> width;
    for (const auto& s : base.stageSpans) {
        if (!width.count(s[0])) order.push_back(s[0]);
        width[s[0]] += s[2] - s[1];
    }
    if (order.size() < 2) return finished(base);
    double total = 0;
    for (int s : order) total += width[s];

    // What each stage makes and uses.
    std::vector<std::set<std::string>> uses(stages.size());
    for (size_t i = 0; i < stages.size(); ++i) {
        auto it = m_recipes.find(stages[i].recipeId);
        if (it == m_recipes.end() || !it->second.contains("in")) continue;
        for (auto el = it->second["in"].begin(); el != it->second["in"].end(); ++el)
            if (netYield(it->second, el.key()) < 0) uses[i].insert(el.key());
    }

    // Strips keep the line's column height: alone, a strip with few stages
    // would stack them into very tall columns.
    GlobalSettings stripSettings = settings;
    if (stripSettings.maxColumnHeight <= 0) {
        int cap = 0;
        for (const auto& s : base.stageSpans) cap = std::max(cap, s[3]);
        stripSettings.maxColumnHeight = cap;
    }

    const std::string pipe = m_fluidPorts.value("pipe", std::string("pipe"));
    const std::string ptg = m_fluidPorts.value("pipe_to_ground", std::string("pipe-to-ground"));
    const int ptgReach = m_fluidPorts.value("pipe_to_ground_max", 10);
    auto ugReach = [&](const std::string& ug) {
        if (m_fluidPorts.contains("underground_max") && m_fluidPorts["underground_max"].contains(ug))
            return m_fluidPorts["underground_max"][ug].get<int>();
        return 5;
    };

    // The strips depend only on k: lay them out once per k, not per try.
    struct Strips { bool done = false, ok = false; std::vector<StripIO> io; std::vector<LayoutInfo> L; };
    std::map<int, Strips> stripCache;
    auto layStrips = [&](int k) -> const Strips& {
        Strips& st = stripCache.at(k); // created up front: each k is laid out by one thread
        if (st.done) return st;
        st.done = true;
        auto lay = [&]() -> bool {
        // Cut where the running width passes each k-th of the total.
        std::vector<int> stripOf(stages.size(), -1);
        double run = 0;
        int strip = 0;
        for (size_t i = 0; i < order.size(); ++i) {
            double mid = run + width[order[i]] / 2.0;
            while (strip + 1 < k && mid > total * (strip + 1) / k) ++strip;
            stripOf[order[i]] = strip;
            run += width[order[i]];
        }
        std::vector<std::vector<ProductionStage>> parts(k);
        for (size_t i = 0; i < stages.size(); ++i)
            if (stripOf[i] >= 0) parts[stripOf[i]].push_back(stages[i]);
        for (const auto& p : parts)
            if (p.empty()) { if (debug) std::cerr << "FOLD empty strip" << std::endl; return false; }
        // Flows: producer strip and the strips that use each item.
        // Only items one strip makes are handed on; anything made in several
        // strips stays with each (users elsewhere get it as an input).
        std::map<std::string, std::set<int>> madeIn, usedIn;
        for (size_t i = 0; i < stages.size(); ++i) {
            if (stripOf[i] < 0) continue;
            madeIn[stages[i].itemId].insert(stripOf[i]);
            for (const auto& u : uses[i]) usedIn[u].insert(stripOf[i]);
        }
        auto& io = st.io;
        io.assign(k, StripIO{});
        for (const auto& [item, users] : usedIn) {
            auto m = madeIn.find(item);
            if (m == madeIn.end() || m->second.size() != 1) continue;
            int from = *m->second.begin();
            int last = *users.rbegin();
            for (int s = from; s < last; ++s) io[s].exports.insert(item);
            for (int s = from + 1; s <= last; ++s) io[s].imports.insert(item);
        }
        for (int s = 0; s + 1 < k; ++s) io[s].bottom = false;
        auto& L = st.L;
        L.assign(k, LayoutInfo{});
        for (int round = 0; round < 2; ++round) {
        for (int s = 0; s < k; ++s) {
            // Imports in the order the strip above hands them on.
            io[s].importOrder.clear();
            if (s > 0) {
                std::vector<const LayoutPort*> ex;
                for (const auto& p : L[s - 1].ports)
                    if (!p.import) ex.push_back(&p);
                std::stable_sort(ex.begin(), ex.end(), [](auto a, auto b) { return a->y < b->y; });
                for (auto p : ex) io[s].importOrder.push_back(p->item);
            }
            L[s] = layoutBest(parts[s], machineSelections, stripSettings, &io[s], false);
            if (!L[s].error.empty()) { if (debug) std::cerr << "FOLD strip error " << L[s].error << std::endl; return false; }
            if (debug) {
                std::cerr << "FOLD k=" << k << " strip " << s << " ports";
                for (const auto& p : L[s].ports) std::cerr << " " << (p.import ? "in:" : "out:") << p.item << "@" << p.x << "," << p.y;
                std::cerr << std::endl;
            }
        }
        // An item a strip makes but cannot hand on (its makers feed no row,
        // so even the flat line takes it from outside) comes from outside in
        // every strip.
        std::set<std::string> dropped;
        for (int s = 0; s < k; ++s)
            for (const auto& item : io[s].exports) {
                bool has = false;
                for (const auto& p : L[s].ports) has |= !p.import && p.item == item;
                if (!has) dropped.insert(item);
            }
        if (dropped.empty()) break;
        if (debug) for (const auto& d : dropped) std::cerr << "FOLD dropping transfer of " << d << std::endl;
        for (auto& x : io)
            for (const auto& d : dropped) { x.imports.erase(d); x.exports.erase(d); }
        }
        return true;
        };
        double t0 = nowSec();
        st.ok = lay();
        g_foldTime.strips += nowSec() - t0;
        return st;
    };

    auto attempt = [&](int k, bool exportFirst, int spread) -> LayoutInfo {
        LayoutInfo none;
        none.error = "fold failed";
        const Strips& st = layStrips(k);
        if (!st.ok) return none;
        const auto& io = st.io;
        const auto& L = st.L;
        // Stack: strip s at offset oy[s]; gaps hold the transfers.
        auto weight = [&](int s) {
            int n = 0;
            for (const auto& p : L[s].ports)
                if (!p.import) n += p.fluid ? 2 : 1;
            return n;
        };
        int margin = 4;
        for (int s = 0; s + 1 < k; ++s) margin = std::max(margin, spread * weight(s) + 4);
        std::vector<int> oy(k);
        std::vector<std::array<int, 4>> box(k);
        int y = 0;
        for (int s = 0; s < k; ++s) {
            box[s] = bbox(L[s]);
            oy[s] = y - box[s][1];
            y = box[s][3] + oy[s] + 1 + (s + 1 < k ? spread * weight(s) + 2 : 0);
        }
        LayoutInfo out;
        int minX = INT_MAX, maxX = INT_MIN;
        for (int s = 0; s < k; ++s) {
            minX = std::min(minX, box[s][0]);
            maxX = std::max(maxX, box[s][2]);
            for (size_t i = 0; i < L[s].entities.size(); ++i) {
                BlueprintEntity e = L[s].entities[i];
                e.y += oy[s];
                out.entities.push_back(e);
                auto f = L[s].footprints[i];
                f[1] += oy[s];
                out.footprints.push_back(f);
            }
            for (const auto& w : L[s].warnings)
                if (std::find(out.warnings.begin(), out.warnings.end(), w) == out.warnings.end()) out.warnings.push_back(w);
            for (auto m : L[s].merges) { m.tile.second += oy[s]; out.merges.push_back(m); }
            for (const auto& u : L[s].unpipedRecipes) out.unpipedRecipes.push_back(u);
            for (const auto& st : L[s].stages) out.stages.push_back(st);
            out.overlaps += L[s].overlaps;
        }
        // Route the transfers between neighbouring strips.
        double tBoard = nowSec();
        Board B;
        B.x0 = minX - margin;
        B.y0 = -2;
        B.w = maxX + margin - B.x0 + 1;
        B.h = y + 2 - B.y0 + 1;
        B.flags.assign(static_cast<size_t>(B.w) * B.h, 0);
        B.ugName.assign(B.flags.size(), -1);
        B.ugDir.assign(B.flags.size(), 0);
        B.ugIn.assign(B.flags.size(), 0);
        B.cost.assign(B.flags.size(), 0);
        B.nameId(ptg);
        for (int s = 0; s < k; ++s) {
            for (const auto& p : L[s].ports)
                if (!p.fluid) B.nameId(p.underground);
            for (int yy = box[s][1] + oy[s]; yy <= box[s][3] + oy[s]; ++yy)
                for (int xx = box[s][0]; xx <= box[s][2]; ++xx)
                    if (B.in(xx, yy)) B.cost[B.at(xx, yy)] = 6;
        }
        for (size_t i = 0; i < out.entities.size(); ++i) B.addEntity(out.entities[i], out.footprints[i]);
        g_foldTime.board += nowSec() - tBoard;
        auto place = [&](const Placed& p) {
            BlueprintEntity e{};
            e.name = p.name;
            const bool pump = p.name == "pump";
            const bool across = p.dir == Direction::East || p.dir == Direction::West;
            const int w = pump && across ? 2 : 1, h = pump && !across ? 2 : 1;
            e.x = p.x + w / 2.0;
            e.y = p.y + h / 2.0;
            e.direction = p.dir;
            e.undergroundType = p.ugType;
            out.entities.push_back(e);
            std::array<int, 4> f{p.x, p.y, w, h};
            out.footprints.push_back(f);
            B.addEntity(e, f);
        };
        // Every port, of every boundary, is kept free until its own transfer.
        for (int s = 0; s < k; ++s)
            for (const auto& p : L[s].ports)
                if (B.in(p.x, p.y + oy[s])) B.flags[B.at(p.x, p.y + oy[s])] |= Board::Occupied;
        // Every import must be fed by the strip above.
        for (int s = 1; s < k; ++s)
            for (const auto& im : L[s].ports) {
                if (!im.import) continue;
                bool fed = false;
                for (const auto& ex : L[s - 1].ports) fed |= !ex.import && ex.item == im.item;
                if (!fed) {
                    if (debug) std::cerr << "FOLD import of " << im.item << " in strip " << s << " has no export above" << std::endl;
                    return none;
                }
            }
        for (int s = 0; s + 1 < k; ++s) {
            std::vector<std::pair<LayoutPort, LayoutPort>> jobs;
            for (auto ex : L[s].ports) {
                if (ex.import) continue;
                ex.y += oy[s];
                bool found = false;
                for (auto im : L[s + 1].ports)
                    if (im.import && im.item == ex.item) {
                        im.y += oy[s + 1];
                        jobs.push_back({ex, im});
                        found = true;
                        break;
                    }
                // Users left for the player to pipe have no row: the export
                // just ends at the strip edge.
                if (!found && !io[s + 1].exports.count(ex.item)) continue;
                if (!found) {
                    if (debug) {
                        std::cerr << "FOLD no import for " << ex.item << " (strip " << s + 1 << " imports";
                        for (const auto& i : io[s + 1].imports) std::cerr << " " << i;
                        std::cerr << "; ports";
                        for (const auto& p : L[s + 1].ports) std::cerr << " " << (p.import ? "in:" : "out:") << p.item;
                        std::cerr << ")" << std::endl;
                    }
                    return none;
                }
            }
            // Shallow imports first: their transfers keep to the inside of the
            // left margin, deeper ones pass outside them.
            std::sort(jobs.begin(), jobs.end(), [&](const auto& a, const auto& b) {
                return exportFirst ? a.first.y > b.first.y : a.second.y < b.second.y;
            });
            // Rip up and retry: a transfer that finds no way through goes
            // first on the next pass.
            const Board snap = B;
            const size_t entSnap = out.entities.size();
            // Negotiated congestion (PathFinder): route every transfer as if
            // alone, make tiles that several want dearer (now and for good),
            // and repeat until no tile is shared. The real routes below are
            // then steered off the others' negotiated paths.
            std::map<std::pair<int, int>, std::vector<Placed>> negotiated; // by export tile
            double tNeg = nowSec();
            if (jobs.size() > 1 && !std::getenv("FBPG_FOLD_NONEG")) {
                Board N = B;
                const size_t cells = N.flags.size();
                std::vector<std::vector<int>> resv(jobs.size());
                for (size_t j = 0; j < jobs.size(); ++j) {
                    const auto& ex = jobs[j].first;
                    const auto& im = jobs[j].second;
                    for (int d = 0; d <= 2; ++d)
                        for (auto t : {std::make_pair(ex.x + d, ex.y), std::make_pair(im.x - d, im.y)})
                            if (N.in(t.first, t.second) && !(N.f(t.first, t.second) & Board::Occupied)) {
                                N.flags[N.at(t.first, t.second)] |= Board::Occupied;
                                resv[j].push_back(N.at(t.first, t.second));
                            }
                    for (const LayoutPort* p : {&ex, &im})
                        if (N.in(p->x, p->y)) resv[j].push_back(N.at(p->x, p->y));
                }
                std::vector<float> hist(cells, 0.0f), extraBelt(cells, 0.0f), extraPipe(cells, 0.0f);
                std::vector<int> present(cells, 0), halo(cells, 0);
                std::vector<int> live; // cells ever priced: only these need repricing
                std::vector<char> isLive(cells, 0);
                auto mark = [&](int c) { if (!isLive[c]) { isLive[c] = 1; live.push_back(c); } };
                std::vector<std::vector<Placed>> paths(jobs.size());
                float pf = 0.5f;
                auto price = [&](int c) {
                    mark(c);
                    extraBelt[c] = hist[c] + pf * (1.0f + hist[c]) * 4.0f * present[c];
                    extraPipe[c] = extraBelt[c] + pf * (1.0f + hist[c]) * 4.0f * halo[c];
                };
                // Tiles beside a route's plain pipes (pipe-to-grounds connect
                // along their axis only), each once.
                auto haloCells = [&](const std::vector<Placed>& path, auto&& fn) {
                    std::set<int> seen;
                    for (const auto& q : path) {
                        if (q.name != pipe) continue;
                        for (int d : kDirs) {
                            int x = q.x + dxOf(d), y = q.y + dyOf(d);
                            if (N.in(x, y) && seen.insert(N.at(x, y)).second) fn(N.at(x, y));
                        }
                    }
                };
                auto account = [&](size_t j, int sign) {
                    for (const auto& q : paths[j])
                        if (N.in(q.x, q.y)) { present[N.at(q.x, q.y)] += sign; price(N.at(q.x, q.y)); }
                    if (jobs[j].first.fluid) haloCells(paths[j], [&](int c) { halo[c] += sign; price(c); });
                };
                bool converged = false, stuck = false;
                int bestOver = INT_MAX;
                std::vector<std::vector<Placed>> bestPaths;
                int sinceBest = 0;
                for (int iter = 0; iter < 12 && !converged && !stuck && sinceBest < 3; ++iter) {
                    for (size_t j = 0; j < jobs.size() && !stuck; ++j) {
                        const auto& ex = jobs[j].first;
                        const auto& im = jobs[j].second;
                        account(j, -1);
                        std::vector<unsigned char> keep;
                        for (int c : resv[j]) { keep.push_back(N.flags[c]); N.flags[c] &= ~Board::Occupied; }
                        unsigned char exFlags = N.in(ex.x, ex.y) ? N.f(ex.x, ex.y) : 0;
                        if (N.in(ex.x, ex.y)) N.flags[N.at(ex.x, ex.y)] &= ~Board::FedInto;
                        paths[j] = route(N, ex, im, ex.fluid, ex.belt, ex.underground, ugReach(ex.underground), pipe, ptg, ptgReach,
                                         ex.fluid ? &extraPipe : &extraBelt, 250000); // a sketch: cheap or nothing
                        if (N.in(ex.x, ex.y)) N.flags[N.at(ex.x, ex.y)] = exFlags;
                        for (size_t i = 0; i < resv[j].size(); ++i) N.flags[resv[j][i]] = keep[i];
                        if (paths[j].empty()) stuck = true; // no way even alone: leave it to the passes below
                        else account(j, +1);
                    }
                    if (stuck) break;
                    // Shared tiles: two routes on one tile, or a pipe beside another fluid's.
                    int over = 0, overTile = 0;
                    for (size_t j = 0; j < jobs.size(); ++j) {
                        std::set<int> own;
                        if (jobs[j].first.fluid) haloCells(paths[j], [&](int c) { own.insert(c); });
                        for (const auto& q : paths[j]) {
                            if (!N.in(q.x, q.y)) continue;
                            int c = N.at(q.x, q.y);
                            bool clash = present[c] > 1 || (q.name == pipe && halo[c] > (own.count(c) ? 1 : 0));
                            if (clash) { hist[c] += 1.0f; ++over; overTile += present[c] > 1; }
                        }
                    }
                    if (debug) std::cerr << "FOLD negotiate strip " << s << " iter " << iter << " shared " << over << " (same tile " << overTile << ") jobs " << jobs.size() << std::endl;
                    converged = over == 0;
                    if (over < bestOver) { bestOver = over; bestPaths = paths; sinceBest = 0; }
                    else ++sinceBest; // stalled: stop paying for more rounds
                    pf *= 1.8f;
                    for (size_t i = 0; i < live.size(); ++i) price(live[i]);
                }
                // Close is good enough to steer by; the passes below settle the rest.
                if (!stuck && !bestPaths.empty())
                    for (size_t j = 0; j < jobs.size(); ++j) negotiated[{jobs[j].first.x, jobs[j].first.y}] = bestPaths[j];
            }
            g_foldTime.negotiate += nowSec() - tNeg;
            double tLay = nowSec();
            std::vector<float> steer;
            if (!negotiated.empty()) steer.assign(B.flags.size(), 0.0f);
            bool boundaryOk = false;
            for (int pass = 0; pass < 8 && !boundaryOk; ++pass) {
            if (pass > 0) {
                B = snap;
                out.entities.resize(entSnap);
                out.footprints.resize(entSnap);
            }
            int failed = -1;
            // Every port stays reserved until its own transfer is laid.
            // (with the two tiles in front of it, so no other transfer walls it in).
            auto reserveTiles = [&](const LayoutPort& ex, const LayoutPort& im) {
                std::vector<std::pair<int, int>> t;
                for (int d = 0; d <= 2; ++d) { t.push_back({ex.x + d, ex.y}); t.push_back({im.x - d, im.y}); }
                return t;
            };
            std::map<std::pair<int, int>, int> reservedBy;
            for (size_t j = 0; j < jobs.size(); ++j)
                for (auto t : reserveTiles(jobs[j].first, jobs[j].second))
                    if (B.in(t.first, t.second) && !(B.f(t.first, t.second) & Board::Occupied)) {
                        B.flags[B.at(t.first, t.second)] |= Board::Occupied;
                        reservedBy[t] = static_cast<int>(j);
                    }
            for (size_t j = 0; j < jobs.size(); ++j) {
                const auto& ex = jobs[j].first;
                const auto& im = jobs[j].second;
                for (const auto& [t, owner] : reservedBy)
                    if (owner == static_cast<int>(j)) B.flags[B.at(t.first, t.second)] &= ~Board::Occupied;
                for (const LayoutPort* p : {&ex, &im})
                    if (B.in(p->x, p->y)) B.flags[B.at(p->x, p->y)] &= ~Board::Occupied;
                if (B.in(ex.x, ex.y)) B.flags[B.at(ex.x, ex.y)] &= ~Board::FedInto; // the row's own end feeds it
                // Keep off the tiles the other transfers negotiated.
                std::vector<int> steered;
                for (const auto& [key, np] : negotiated) {
                    if (key == std::make_pair(ex.x, ex.y)) continue;
                    for (const auto& q : np)
                        if (B.in(q.x, q.y)) { steer[B.at(q.x, q.y)] = 8.0f; steered.push_back(B.at(q.x, q.y)); }
                }
                // A route that exists is found well within this; past it the
                // search only proves there is none, at great cost.
                auto path = route(B, ex, im, ex.fluid, ex.belt, ex.underground, ugReach(ex.underground), pipe, ptg, ptgReach,
                                  negotiated.empty() ? nullptr : &steer, 400000);
                for (int c : steered) steer[c] = 0.0f;
                if (path.empty()) {
                    if (debug) {
                        std::cerr << "FOLD no route for " << ex.item << " strip " << s << " from " << ex.x << "," << ex.y
                                  << " to " << im.x << "," << im.y << " flags " << int(B.f(ex.x, ex.y)) << "/" << int(B.f(im.x, im.y)) << " board " << B.x0 << "," << B.y0 << " " << B.w << "x" << B.h << std::endl;
                        for (size_t i = 0; i < out.entities.size(); ++i)
                            if ((std::abs(out.footprints[i][0] - im.x) <= 1 && std::abs(out.footprints[i][1] - im.y) <= 2) ||
                                (std::abs(out.footprints[i][0] - ex.x - 2) <= 2 && std::abs(out.footprints[i][1] - ex.y) <= 2))
                                std::cerr << "  near import: " << out.entities[i].name << " " << out.footprints[i][0] << "," << out.footprints[i][1]
                                          << " " << out.footprints[i][2] << "x" << out.footprints[i][3] << std::endl;
                        for (int yy = ex.y - 3; yy <= ex.y + 3; ++yy) {
                            for (int xx = ex.x - 3; xx <= ex.x + 3; ++xx) std::cerr << int(B.f(xx, yy)) << ' ';
                            std::cerr << "   ";
                            for (int xx = im.x - 3; xx <= im.x + 3; ++xx) std::cerr << int(B.f(xx, im.y - ex.y + yy)) << ' ';
                            std::cerr << std::endl;
                        }
                    }
                    if (const char* dump = std::getenv("FBPG_FOLD_BOARD")) {
                        FILE* fp = std::fopen(dump, "w");
                        for (int yy = B.y0; yy < B.y0 + B.h; ++yy) {
                            for (int xx = B.x0; xx < B.x0 + B.w; ++xx) {
                                unsigned char f = B.f(xx, yy);
                                char c = (xx == ex.x && yy == ex.y) ? 'S' : (xx == im.x && yy == im.y) ? 'G'
                                       : (f & Board::Occupied) ? '#' : (f & (Board::FedInto | Board::Grabbed)) ? '+' : '.';
                                std::fputc(c, fp);
                            }
                            std::fputc(10, fp);
                        }
                        std::fclose(fp);
                    }
                    if (std::getenv("FBPG_FOLD_PARTIAL")) continue;
                    failed = static_cast<int>(j);
                    break;
                }
                if (debug) {
                    std::cerr << "FOLD routed " << ex.item << " " << ex.x << "," << ex.y << " -> " << im.x << "," << im.y << ":";
                    for (const auto& p : path) std::cerr << " " << p.x << "," << p.y;
                    std::cerr << std::endl;
                }
                if (ex.fluid) {
                    bool complete = true;
                    path = withPumps(path, pipe, "pump", [&](int x, int y) { return B.in(x, y) && !(B.f(x, y) & Board::Occupied); }, complete);
                    if (!complete)
                        out.warnings.push_back("Square fold: the " + ex.item.substr(ex.item.find('-') + 1) +
                                               " pipe between strips has no room for a pump; Factorio 2.0 needs one at least every 320 tiles, add it by hand");
                }
                for (const auto& p : path) place(p);
            }
            if (failed < 0) { boundaryOk = true; break; }
            if (failed == 0) break; // already first
            auto jf = jobs[failed];
            jobs.erase(jobs.begin() + failed);
            jobs.insert(jobs.begin(), jf);
            }
            g_foldTime.lay += nowSec() - tLay;
            if (!boundaryOk) return none;
        }
        // Connections: an imported item comes from its producer upstream.
        std::map<std::string, std::pair<int, int>> origin;
        for (int s = 0; s < k; ++s)
            for (auto c : L[s].connections) {
                c.from.second += oy[s];
                for (auto& t : c.to) t.second += oy[s];
                bool imported = false;
                for (const auto& p : L[s].ports)
                    if (p.import && p.item == c.itemId) imported = true;
                if (imported && c.external) {
                    auto o = origin.find(c.itemId);
                    if (o != origin.end()) { c.from = o->second; c.external = false; }
                } else if (!c.external && !origin.count(c.itemId)) {
                    origin[c.itemId] = c.from;
                }
                if (!c.to.empty()) out.connections.push_back(c);
            }
        return out;
    };

    LayoutInfo best;
    double bestScore = 1e18;
    // Each strip count on its own thread: they share nothing but read-only data.
    std::vector<int> ks;
    for (int k = std::max(2, k0 - 1); k <= std::min<int>(k0 + 1, static_cast<int>(order.size())); ++k) {
        ks.push_back(k);
        stripCache[k];
    }
    std::vector<std::future<LayoutInfo>> runs;
    for (int k : ks)
        runs.push_back(std::async(std::launch::async, [&attempt, k] {
            LayoutInfo l;
            l.error = "none";
            for (int spread = 1; spread <= 2 && !l.error.empty(); ++spread)
                for (bool ef : {true, false})
                    if (!l.error.empty()) l = attempt(k, ef, spread);
            return l;
        }));
    for (size_t i = 0; i < ks.size(); ++i) {
        const int k = ks[i];
        LayoutInfo l = runs[i].get();
        if (!l.error.empty()) continue;
        auto b = bbox(l);
        double w = b[2] - b[0] + 1, h = b[3] - b[1] + 1;
        double score = std::max(w / h, h / w) * 1e9 + w * h;
        if (debug) std::cerr << "FOLD k=" << k << " " << w << "x" << h << std::endl;
        if (score < bestScore) { bestScore = score; best = std::move(l); }
    }
    if (bestScore >= 1e18) {
        base.warnings.push_back("Square fold: could not route the transfers between strips; laid out in one line");
        return finished(base);
    }
    return finished(best);
}

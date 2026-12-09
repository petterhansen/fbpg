// Train stations (GlobalSettings::trainStations): a pass over the finished
// layout, before power poles are placed. Inputs arrive by train and the
// product leaves by train; no robots, plain train stops.
//
// Both stations are straight through lines below the layout, trains running
// East. Rails sit on the 2x2 rail grid (even tile x and y); the stop stands
// right of the track (south) and the train halts with its front at the stop's
// east edge. Cars are 7 tiles apart: the locomotive takes the 6 tiles west of
// the front, each wagon the next 6 after a gap tile.
//
// North of the track, per wagon tile (unloading):
//   y-4  collector belt, East; turns North in the gap after the group
//   y-3  inserter chest -> belt        fluids: collector pipe
//   y-2  chest                         fluids: pump (2 tiles, pointing North)
//   y-1  inserter wagon -> chest
//   y    rail (the wagon)
// Loading is the same with the belt fed from the west and the inserters
// turned round. The unloading line is the upper one; the loading line runs
// below it. Every input (left edge or from below) gets its own wagon group,
// and every product exit its own loading group, sized from the rate. A router
// (A*, with undergrounds and pipe-to-grounds) lays the belt or pipe from each
// group to where the input enters, or from the exit to the loading belt.
#include "DataProcessor.h"
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <map>
#include <queue>
#include <set>

using json = nlohmann::json;

namespace {
int dxOf(int d) { return d == Direction::East ? 1 : d == Direction::West ? -1 : 0; }
int dyOf(int d) { return d == Direction::South ? 1 : d == Direction::North ? -1 : 0; }
int turnL(int d) { return (d + 12) % 16; }
int turnR(int d) { return (d + 4) % 16; }
int opposite(int d) { return (d + 8) % 16; }
int dirIndex(int d) { return d / 4; }
const int kDirs[4] = {Direction::North, Direction::East, Direction::South, Direction::West};
bool has(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }
int floorEven(int v) { return v >= 0 ? v - v % 2 : v - ((v % 2) + 2) % 2; }

// Everything placed so far, as the router sees it.
struct Board {
    int x0 = 0, y0 = 0, w = 0, h = 0;
    enum : unsigned char { Occupied = 1, FedInto = 2, Grabbed = 4, Fluidish = 8 };
    std::vector<unsigned char> flags;
    std::vector<int> ugName, ugDir; // underground belts and pipe-to-grounds
    std::vector<char> ugIn;
    std::map<std::string, int> names;

    void init(int bx0, int by0, int bx1, int by1) {
        x0 = bx0; y0 = by0; w = bx1 - bx0 + 1; h = by1 - by0 + 1;
        flags.assign(static_cast<size_t>(w) * h, 0);
        ugName.assign(flags.size(), -1);
        ugDir.assign(flags.size(), 0);
        ugIn.assign(flags.size(), 0);
    }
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
    void add(const BlueprintEntity& e, const std::array<int, 4>& fp) {
        for (int dx = 0; dx < fp[2]; ++dx)
            for (int dy = 0; dy < fp[3]; ++dy) mark(fp[0] + dx, fp[1] + dy, Occupied);
        const std::string& n = e.name;
        const int d = e.direction, ex = dxOf(d), ey = dyOf(d);
        if (has(n, "splitter")) {
            for (int dx = 0; dx < fp[2]; ++dx)
                for (int dy = 0; dy < fp[3]; ++dy) mark(fp[0] + dx + ex, fp[1] + dy + ey, FedInto);
        } else if (has(n, "underground-belt")) {
            if (e.undergroundType == "output") mark(fp[0] + ex, fp[1] + ey, FedInto);
            if (in(fp[0], fp[1])) {
                ugName[at(fp[0], fp[1])] = nameId(n);
                ugDir[at(fp[0], fp[1])] = d;
                ugIn[at(fp[0], fp[1])] = e.undergroundType == "input";
            }
        } else if (has(n, "transport-belt")) {
            mark(fp[0] + ex, fp[1] + ey, FedInto);
        } else if (has(n, "inserter")) {
            int r = has(n, "long") ? 2 : 1;
            mark(fp[0] + ex * r, fp[1] + ey * r, Grabbed);
            mark(fp[0] - ex * r, fp[1] - ey * r, Grabbed);
        } else if (has(n, "pipe-to-ground")) {
            mark(fp[0], fp[1], Fluidish);
            if (in(fp[0], fp[1])) { ugName[at(fp[0], fp[1])] = nameId(n); ugDir[at(fp[0], fp[1])] = d; }
        } else if (has(n, "pipe")) {
            mark(fp[0], fp[1], Fluidish);
        }
        if (fp[2] * fp[3] > 1 && !has(n, "splitter"))
            for (int dx = 0; dx < fp[2]; ++dx)
                for (int dy = 0; dy < fp[3]; ++dy) mark(fp[0] + dx, fp[1] + dy, Fluidish);
    }
};

struct Piece { std::string name; int x, y, dir; std::string ugType; };

// One route: the first tile is (sx, sy), entered moving sdir; the last is
// (gx, gy), and its belt faces gdir (pipes: connects that way).
struct RouteSpec {
    int sx = 0, sy = 0, sdir = 0;
    int gx = 0, gy = 0, gdir = 0;
    bool fluid = false;
    std::string belt, ug, pipe, ptg;
    int ugReach = 5, ptgReach = 10;
};

std::vector<Piece> routeOnce(const Board& B, const std::vector<char>& ban, const RouteSpec& R) {
    if (!B.in(R.sx, R.sy) || !B.in(R.gx, R.gy)) return {};
    const int N = B.w * B.h * 4;
    std::vector<float> g(N, 1e30f);
    std::vector<int> parent(N, -1), how(N, 0); // how: L << 2 | out dir index (L > 0: underground of length L)
    const bool fluid = R.fluid;
    auto key = [&](int x, int y, int d) { return B.at(x, y) * 4 + dirIndex(d); };
    auto hcost = [&](int x, int y) { return 1.2f * static_cast<float>(std::abs(x - R.gx) + std::abs(y - R.gy)); };
    const std::string& ugName = fluid ? R.ptg : R.ug;
    const int nameU = B.names.count(ugName) ? B.names.at(ugName) : -1;
    const int namePtg = B.names.count(R.ptg) ? B.names.at(R.ptg) : -1;
    const int reach = fluid ? R.ptgReach : R.ugReach;
    auto banned = [&](int x, int y) { return B.in(x, y) && ban[B.at(x, y)]; };
    auto isStart = [&](int x, int y) { return x == R.sx && y == R.sy; };
    auto beltOk = [&](int x, int y) {
        if (!B.in(x, y) || banned(x, y)) return false;
        unsigned char f = B.f(x, y);
        if (isStart(x, y)) f &= static_cast<unsigned char>(~Board::FedInto); // fed by the source on purpose
        return !(f & (Board::Occupied | Board::FedInto | Board::Grabbed));
    };
    // A pipe must not touch other fluid things except on the sides in `allow`.
    auto pipeOk = [&](int x, int y, int allow) {
        if (!B.in(x, y) || (B.f(x, y) & Board::Occupied) || banned(x, y)) return false;
        for (int k = 0; k < 4; ++k) {
            if (allow & (1 << k)) continue;
            int nx = x + dxOf(kDirs[k]), ny = y + dyOf(kDirs[k]);
            if (!(B.f(nx, ny) & Board::Fluidish)) continue;
            if (B.in(nx, ny) && B.ugName[B.at(nx, ny)] == namePtg && namePtg >= 0 && B.ugDir[B.at(nx, ny)] != opposite(kDirs[k])) continue;
            return false;
        }
        return true;
    };
    // An underground pair must not catch, or be caught by, a same-named one on its line.
    auto lineClear = [&](int x, int y, int d, int len) {
        if (nameU < 0) return true;
        int ex = dxOf(d), ey = dyOf(d);
        auto ugAt = [&](int i) -> int {
            int px = x + ex * i, py = y + ey * i;
            if (!B.in(px, py)) return -1;
            int k = B.at(px, py);
            if (B.ugName[k] != nameU) return -1;
            if (fluid ? (B.ugDir[k] == d || B.ugDir[k] == opposite(d)) : B.ugDir[k] == d) return k;
            return -1;
        };
        for (int i = 1; i < len; ++i)
            if (ugAt(i) >= 0) return false;
        for (int i = 1; i <= reach; ++i) {
            int k = ugAt(-i);
            if (k < 0) continue;
            if (fluid ? B.ugDir[k] == opposite(d) : B.ugIn[k] != 0) return false;
            break;
        }
        if (fluid)
            for (int i = len + 1; i <= len + reach; ++i) {
                int k = ugAt(i);
                if (k < 0) continue;
                if (B.ugDir[k] == d) return false;
                break;
            }
        return true;
    };
    auto onPath = [&](int k, int cell) {
        for (int i = 0; i < 24 && k >= 0; ++i, k = parent[k]) {
            if (k / 4 == cell) return true;
            int L = how[k] >> 2;
            if (L > 0) {
                int c = k / 4;
                int x = B.x0 + c % B.w - dxOf(kDirs[k % 4]), y = B.y0 + c / B.w - dyOf(kDirs[k % 4]);
                if (B.in(x, y) && B.at(x, y) == cell) return true;
            }
        }
        return false;
    };
    using QE = std::pair<float, int>;
    std::priority_queue<QE, std::vector<QE>, std::greater<QE>> open;
    int start = key(R.sx, R.sy, R.sdir);
    g[start] = 0;
    open.push({hcost(R.sx, R.sy), start});
    int goal = -1, goalUg = 0, goalFrom = -1;
    int expanded = 0;
    while (!open.empty()) {
        auto [fs, k] = open.top();
        open.pop();
        int cell = k / 4, di = k % 4;
        int x = B.x0 + cell % B.w, y = B.y0 + cell / B.w, din = kDirs[di];
        if (fs - hcost(x, y) > g[k] + 1e-3f) continue;
        if (++expanded > 3000000) break;
        const float gc = g[k];
        if (x == R.gx && y == R.gy) {
            if (din != opposite(R.gdir)) {
                bool ok = fluid ? pipeOk(x, y, (1 << dirIndex(opposite(din))) | (1 << dirIndex(R.gdir))) : beltOk(x, y);
                if (ok) { goal = k; break; }
            }
            continue;
        }
        const bool plain = fluid ? pipeOk(x, y, 1 << dirIndex(opposite(din))) : beltOk(x, y);
        if (plain) {
            for (int dout : {din, turnL(din), turnR(din)}) {
                int nx = x + dxOf(dout), ny = y + dyOf(dout);
                if (!B.in(nx, ny) || isStart(nx, ny) || onPath(k, B.at(nx, ny))) continue;
                int nk = key(nx, ny, dout);
                float ng = gc + 1.0f + (dout != din ? 0.3f : 0.0f);
                if (ng < g[nk]) { g[nk] = ng; parent[nk] = k; how[nk] = dirIndex(dout); open.push({ng + hcost(nx, ny), nk}); }
            }
        }
        // Underground, only to pass something.
        int fx = x + dxOf(din), fy = y + dyOf(din);
        bool frontBlocked = fluid ? !pipeOk(fx, fy, 1 << dirIndex(opposite(din))) : !beltOk(fx, fy);
        bool entryOk = fluid ? !(B.f(x, y) & Board::Occupied) && !banned(x, y) : beltOk(x, y);
        if ((frontBlocked || (fluid && !plain)) && entryOk) {
            for (int L = 2; L <= reach; ++L) {
                int qx = x + dxOf(din) * L, qy = y + dyOf(din) * L;
                if (!B.in(qx, qy)) break;
                bool exitOk = fluid ? !(B.f(qx, qy) & Board::Occupied) && !banned(qx, qy) : beltOk(qx, qy);
                if (!exitOk || isStart(qx, qy)) continue;
                if (!lineClear(x, y, din, L)) break;
                if (qx == R.gx && qy == R.gy) { // surfaces on the last tile
                    if (din == R.gdir) { goalUg = (L << 2) | dirIndex(din); goalFrom = k; break; }
                    continue;
                }
                int nx = qx + dxOf(din), ny = qy + dyOf(din);
                if (!B.in(nx, ny) || isStart(nx, ny) || onPath(k, B.at(nx, ny)) || onPath(k, B.at(qx, qy))) continue;
                int nk = key(nx, ny, din);
                float ng = gc + L + 3.0f;
                if (ng < g[nk]) { g[nk] = ng; parent[nk] = k; how[nk] = (L << 2) | dirIndex(din); open.push({ng + hcost(nx, ny), nk}); }
            }
            if (goalFrom >= 0) break;
        }
    }
    std::vector<Piece> out; // goal first
    if (goalFrom >= 0) {
        int cell = goalFrom / 4;
        int x = B.x0 + cell % B.w, y = B.y0 + cell / B.w;
        int L = goalUg >> 2, d = R.gdir;
        if (fluid) {
            out.push_back({R.ptg, x + dxOf(d) * L, y + dyOf(d) * L, d, ""});
            out.push_back({R.ptg, x, y, opposite(d), ""});
        } else {
            out.push_back({R.ug, x + dxOf(d) * L, y + dyOf(d) * L, d, "output"});
            out.push_back({R.ug, x, y, d, "input"});
        }
        goal = goalFrom;
    } else if (goal < 0) {
        if (std::getenv("FBPG_TRAIN_DEBUG"))
            std::cerr << "route " << R.sx << "," << R.sy << " -> " << R.gx << "," << R.gy << " failed after " << expanded
                      << " (start flags " << int(B.f(R.sx, R.sy)) << ", goal flags " << int(B.f(R.gx, R.gy)) << ")\n";
        return {};
    } else {
        int cell = goal / 4;
        int x = B.x0 + cell % B.w, y = B.y0 + cell / B.w;
        out.push_back(fluid ? Piece{R.pipe, x, y, Direction::North, ""} : Piece{R.belt, x, y, R.gdir, ""});
    }
    for (int k = goal; parent[k] >= 0; k = parent[k]) {
        int pk = parent[k];
        int pcell = pk / 4;
        int px = B.x0 + pcell % B.w, py = B.y0 + pcell / B.w;
        int pdin = kDirs[pk % 4];
        int L = how[k] >> 2, dout = kDirs[how[k] & 3];
        if (L == 0) {
            out.push_back(fluid ? Piece{R.pipe, px, py, Direction::North, ""} : Piece{R.belt, px, py, dout, ""});
        } else {
            int qx = px + dxOf(pdin) * L, qy = py + dyOf(pdin) * L;
            if (fluid) {
                out.push_back({R.ptg, qx, qy, pdin, ""});
                out.push_back({R.ptg, px, py, opposite(pdin), ""});
            } else {
                out.push_back({R.ug, qx, qy, pdin, "output"});
                out.push_back({R.ug, px, py, pdin, "input"});
            }
        }
    }
    std::reverse(out.begin(), out.end());
    return out;
}

// A* may lay a path across itself; ban such tiles and try again.
std::vector<Piece> route(const Board& B, std::vector<char> ban, const RouteSpec& R) {
    for (int attempt = 0; attempt < 8; ++attempt) {
        auto path = routeOnce(B, ban, R);
        if (path.empty()) return {};
        std::map<std::pair<int, int>, int> seen;
        bool clean = true;
        for (const auto& p : path) {
            if (seen.insert({{p.x, p.y}, 0}).second) continue;
            clean = false;
            if (B.in(p.x, p.y)) ban[B.at(p.x, p.y)] = 1;
            break;
        }
        // An underground pair must not span one of the route's own of the same kind.
        for (size_t i = 0; i + 1 < path.size() && clean; ++i) {
            const Piece& a = path[i];
            const Piece& b = path[i + 1];
            bool ugA = a.name == R.ug || a.name == R.ptg;
            if (!ugA || b.name != a.name || (a.x != b.x && a.y != b.y) || std::abs(a.x - b.x) + std::abs(a.y - b.y) < 2) continue;
            for (size_t k = 0; k < path.size() && clean; ++k) {
                const Piece& c = path[k];
                if (k == i || k == i + 1 || c.name != a.name) continue;
                bool between = a.x == b.x ? c.x == a.x && c.y > std::min(a.y, b.y) && c.y < std::max(a.y, b.y)
                                          : c.y == a.y && c.x > std::min(a.x, b.x) && c.x < std::max(a.x, b.x);
                if (!between) continue;
                clean = false;
                if (B.in(c.x, c.y)) ban[B.at(c.x, c.y)] = 1;
            }
        }
        if (clean) return path;
    }
    return {};
}

std::string fmtRate(double v) {
    char buf[32];
    snprintf(buf, sizeof(buf), v < 10 ? "%.2f" : "%.1f", v);
    return buf;
}
} // namespace

void DataProcessor::addTrainStations(LayoutInfo& info, const GlobalSettings& settings) const {
    if (info.entities.empty() || info.entities.size() != info.footprints.size()) return;
    auto exists = [this](const std::string& name) { return m_itemNames.count("item-" + name) > 0; };

    // ---- Belt tiers, inserter and pump rates ------------------------------------
    struct Tier { std::string belt, ug; double speed; };
    std::vector<Tier> tiers;
    double defaultSpeed = 15.0;
    const std::string defaultBelt = settings.defaultBelt.empty() ? "transport-belt" : settings.defaultBelt;
    double insSpeed = 308.0;
    const std::string inserterName = settings.defaultInserter.empty() ? "inserter" : settings.defaultInserter;
    double pumpRate = 1200.0;
    for (const auto& item : m_data.value("items", json::array())) {
        std::string name = stripPrefix(item.value("id", ""));
        if (item.contains("inserter") && name == inserterName) insSpeed = item["inserter"].value("speed", 308.0);
        if (item.contains("pipe") && name == "pump") pumpRate = item["pipe"].value("speed", 1200.0);
        if (!item.contains("belt") || !item["belt"].contains("speed")) continue;
        double speed = item["belt"]["speed"].get<double>();
        if (name == defaultBelt) defaultSpeed = speed;
        size_t pos = name.find("transport-belt");
        if (pos == std::string::npos || has(name, "space")) continue;
        std::string ug = name;
        ug.replace(pos, std::string("transport-belt").size(), "underground-belt");
        if (!exists(ug)) continue;
        tiers.push_back({name, ug, speed});
    }
    std::sort(tiers.begin(), tiers.end(), [](const Tier& a, const Tier& b) { return a.speed < b.speed; });
    if (tiers.empty()) tiers.push_back({"transport-belt", "underground-belt", 15.0});
    auto pickTier = [&](double need) {
        for (const auto& t : tiers)
            if (t.speed + 1e-9 >= defaultSpeed && t.speed + 1e-9 >= need) return t;
        return tiers.back();
    };
    const double insRate = insSpeed / 360.0; // one item per swing, as the layout assumes
    std::map<std::string, int> ugMax;
    if (m_fluidPorts.contains("underground_max"))
        for (auto el = m_fluidPorts["underground_max"].begin(); el != m_fluidPorts["underground_max"].end(); ++el)
            ugMax[el.key()] = el.value().get<int>();
    const std::string pipeName = m_fluidPorts.value("pipe", std::string("pipe"));
    const std::string ptgName = m_fluidPorts.value("pipe_to_ground", std::string("pipe-to-ground"));
    const int ptgReach = m_fluidPorts.value("pipe_to_ground_max", 10);
    const std::string chestName = exists("steel-chest") ? "steel-chest" : "iron-chest";

    std::vector<BlueprintEntity>& ents = info.entities;
    std::vector<std::array<int, 4>>& fps = info.footprints;
    int X0 = INT_MAX, Y0 = INT_MAX, X1 = INT_MIN, Y1 = INT_MIN; // layout bounding box
    for (const auto& f : fps) {
        X0 = std::min(X0, f[0]); Y0 = std::min(Y0, f[1]);
        X1 = std::max(X1, f[0] + f[2] - 1); Y1 = std::max(Y1, f[1] + f[3] - 1);
    }
    const long long gw = X1 - X0 + 1;
    std::vector<int> tileOf(static_cast<size_t>(gw * (Y1 - Y0 + 1)), -1); // tile -> entity
    for (size_t i = 0; i < fps.size(); ++i)
        for (int dx = 0; dx < fps[i][2]; ++dx)
            for (int dy = 0; dy < fps[i][3]; ++dy) tileOf[(fps[i][1] + dy - Y0) * gw + fps[i][0] + dx - X0] = static_cast<int>(i);
    auto entAt = [&](int x, int y) { return x < X0 || x > X1 || y < Y0 || y > Y1 ? -1 : tileOf[(y - Y0) * gw + x - X0]; };

    // ---- What to serve -------------------------------------------------------------
    struct Feed {
        std::string item;
        bool fluid = false, loading = false, below = false;
        double rate = 0.0;
        int label = -1;            // input label entity (removed)
        int sx = 0, sy = 0, sdir = 0; // route start
        int gx = 0, gy = 0, gdir = 0; // route end
        std::pair<int, int> entry; // unloading: the row's first tile
        int wagons = 1, firstWagon = 0;
        bool routed = false;
    };
    std::vector<Feed> inputs, outputs;
    std::set<int> seenLabels;
    for (const auto& c : info.connections) {
        if (!c.external) continue;
        const int fx = c.from.first, fy = c.from.second;
        for (int below = 0; below < 2; ++below) {
            int lx = below ? fx : fx - 1, ly = below ? fy + 1 : fy;
            int e = entAt(lx, ly);
            if (e < 0 || ents[e].name != "display-panel" || seenLabels.count(e)) continue;
            const std::string& text = ents[e].text;
            size_t s = text.rfind("/s");
            size_t sp = s == std::string::npos ? std::string::npos : text.rfind(' ', s);
            if (sp == std::string::npos || has(text, " out")) continue;
            Feed f;
            f.item = c.itemId;
            f.fluid = c.itemId.rfind("fluid-", 0) == 0;
            f.rate = std::atof(text.substr(sp + 1, s - sp - 1).c_str());
            f.label = e;
            f.below = below != 0;
            f.gx = lx; f.gy = ly;
            f.gdir = below ? Direction::North : Direction::East;
            f.entry = {fx, fy};
            seenLabels.insert(e);
            inputs.push_back(f);
        }
    }
    // Product exits: a belt end (not an input column, those run North) pointing
    // at an empty tile, fed by machines' output inserters.
    {
        std::map<std::string, const MachineInfo*> machineByName;
        for (const auto& [id, m] : m_machines) machineByName[m.blueprintName] = &m;
        auto isBelt = [&](int i) { return i >= 0 && (has(ents[i].name, "transport-belt") || has(ents[i].name, "underground-belt") || has(ents[i].name, "splitter")); };
        // Drop tiles of inserters fed by machines.
        std::map<std::pair<int, int>, std::vector<int>> dropsFrom; // tile -> machine entities
        for (size_t i = 0; i < ents.size(); ++i) {
            if (!has(ents[i].name, "inserter")) continue;
            int r = has(ents[i].name, "long") ? 2 : 1, d = ents[i].direction;
            int tx = fps[i][0], ty = fps[i][1];
            int m = entAt(tx + dxOf(d) * r, ty + dyOf(d) * r);
            if (m >= 0 && !ents[m].recipe.empty()) dropsFrom[{tx - dxOf(d) * r, ty - dyOf(d) * r}].push_back(m);
        }
        for (size_t i = 0; i < ents.size(); ++i) {
            const BlueprintEntity& e = ents[i];
            bool belt = has(e.name, "transport-belt") || (has(e.name, "underground-belt") && e.undergroundType == "output");
            if (!belt || e.direction == Direction::North) continue;
            int x = fps[i][0], y = fps[i][1];
            int nx = x + dxOf(e.direction), ny = y + dyOf(e.direction);
            if (entAt(nx, ny) >= 0) continue;
            // Walk the belts upstream and collect the machines putting items on them.
            std::set<std::pair<int, int>> seen;
            std::vector<std::pair<int, int>> stack{{x, y}};
            std::set<int> machines;
            while (!stack.empty() && seen.size() < 20000) {
                auto t = stack.back();
                stack.pop_back();
                if (!seen.insert(t).second) continue;
                auto df = dropsFrom.find(t);
                if (df != dropsFrom.end()) machines.insert(df->second.begin(), df->second.end());
                int cur = entAt(t.first, t.second);
                if (!isBelt(cur)) continue;
                if (has(ents[cur].name, "underground-belt") && ents[cur].undergroundType == "output") {
                    int d = ents[cur].direction;
                    for (int k = 1; k <= 40; ++k) {
                        int o = entAt(t.first - dxOf(d) * k, t.second - dyOf(d) * k);
                        if (o >= 0 && ents[o].name == ents[cur].name && ents[o].direction == d) {
                            if (ents[o].undergroundType == "input") stack.push_back({fps[o][0], fps[o][1]});
                            break;
                        }
                    }
                }
                for (int k = 0; k < 4; ++k) {
                    int px = t.first - dxOf(kDirs[k]), py = t.second - dyOf(kDirs[k]);
                    int p = entAt(px, py);
                    if (!isBelt(p) || ents[p].direction != kDirs[k]) continue;
                    if (has(ents[p].name, "underground-belt") && ents[p].undergroundType == "input") continue;
                    if (has(ents[p].name, "splitter"))
                        for (int dx = 0; dx < fps[p][2]; ++dx)
                            for (int dy = 0; dy < fps[p][3]; ++dy) stack.push_back({fps[p][0] + dx, fps[p][1] + dy});
                    stack.push_back({px, py});
                }
                if (has(ents[cur].name, "splitter"))
                    for (int dx = 0; dx < fps[cur][2]; ++dx)
                        for (int dy = 0; dy < fps[cur][3]; ++dy) stack.push_back({fps[cur][0] + dx, fps[cur][1] + dy});
            }
            Feed f;
            f.loading = true;
            for (int m : machines) {
                auto r = m_recipes.find(ents[m].recipe);
                auto mi = machineByName.find(ents[m].name);
                if (r == m_recipes.end()) continue;
                double time = r->second.value("time", 1.0);
                double speed = mi != machineByName.end() ? mi->second->speed : 1.0;
                // The main product: the largest solid output net of what the
                // recipe takes back in (K2 uranium processing also gives iron
                // ore and stone; SE enrichment returns some of its input).
                std::string main;
                double best = -1.0;
                const json& ins = r->second.contains("in") ? r->second["in"] : json::object();
                for (auto o = r->second["out"].begin(); o != r->second["out"].end(); ++o) {
                    if (o.key().rfind("fluid-", 0) == 0) continue;
                    double amount = o.value().is_number() ? o.value().get<double>() : 1.0;
                    if (ins.contains(o.key()) && ins[o.key()].is_number()) amount -= ins[o.key()].get<double>();
                    if (amount <= 0) continue;
                    if (amount > best) { best = amount; main = o.key(); }
                }
                // Prefer what the line delivers (a U-235 line's exit carries U-235).
                for (auto o = r->second["out"].begin(); o != r->second["out"].end(); ++o)
                    if (std::find(info.products.begin(), info.products.end(), o.key()) != info.products.end()) {
                        main = o.key();
                        best = o.value().is_number() ? o.value().get<double>() : 1.0;
                        break;
                    }
                if (main.empty()) continue;
                if (f.item.empty()) f.item = main;
                if (main == f.item && time > 0) f.rate += best * speed / time;
            }
            if (f.item.empty()) continue;
            f.sx = nx; f.sy = ny; f.sdir = e.direction;
            f.entry = {x, y};
            outputs.push_back(f);
        }
    }
    if (inputs.empty() && outputs.empty()) return;

    // ---- Wagon groups ---------------------------------------------------------------
    for (auto* list : {&inputs, &outputs})
        for (auto& f : *list) {
            double perWagon = f.fluid ? 2.0 * pumpRate : 6.0 * insRate;
            f.wagons = std::max(1, static_cast<int>(std::ceil(f.rate / perWagon - 1e-9)));
            // Some recipes claim absurd yields (Mining Drones' depots: 65535 a
            // craft); a station that long is no use, so cap it and say so.
            constexpr int kMaxWagons = 8;
            if (f.wagons > kMaxWagons) {
                info.warnings.push_back(getItemName(f.item) + ": " + fmtRate(f.rate) + "/s would need " + std::to_string(f.wagons) +
                                        " wagons; the station has " + std::to_string(kMaxWagons) + ", add more by hand");
                f.wagons = kMaxWagons;
            }
        }
    // Inputs around the layout's edge: left edge top to bottom, then from below
    // left to right; wagons west to east in that order, so routes need not cross.
    std::stable_sort(inputs.begin(), inputs.end(), [](const Feed& a, const Feed& b) {
        if (a.below != b.below) return !a.below;
        return a.below ? a.gx < b.gx : a.gy < b.gy;
    });
    std::sort(outputs.begin(), outputs.end(), [](const Feed& a, const Feed& b) { return a.sx < b.sx; });

    std::vector<BlueprintEntity> added; // station entities and routes
    std::vector<std::array<int, 4>> addedFp;
    std::vector<const Feed*> owner; // the group an added entity belongs to (rails, stops: none)
    const Feed* curOwner = nullptr;
    auto place = [&](const std::string& name, double cx, double cy, int dir, int tx, int ty, int tw, int th) -> BlueprintEntity& {
        BlueprintEntity e;
        e.name = name;
        e.x = cx;
        e.y = cy;
        e.direction = dir;
        added.push_back(e);
        addedFp.push_back({tx, ty, tw, th});
        owner.push_back(curOwner);
        return added.back();
    };
    auto place1 = [&](const std::string& name, int tx, int ty, int dir) -> BlueprintEntity& {
        return place(name, tx + 0.5, ty + 0.5, dir, tx, ty, 1, 1);
    };
    auto label = [&](const std::string& item, double rate, int tx, int ty, const std::string& suffix) {
        BlueprintEntity& e = place1("display-panel", tx, ty, Direction::North);
        e.text = getItemName(item) + " " + fmtRate(rate) + "/s" + suffix;
        e.iconType = item.rfind("fluid-", 0) == 0 ? "fluid" : "item";
        e.iconName = stripPrefix(item);
        auto ic = m_icons.find(e.iconName);
        if (ic == m_icons.end()) ic = m_icons.find(item);
        if (ic != m_icons.end()) e.beltIcons.push_back(ic->second);
    };

    // One station: wagons west to east from w0, track row yt (even), stop
    // east of them. Returns the wagon rects per feed via the callbacks below.
    auto buildStation = [&](std::vector<Feed>& feeds, int w0, int yt, bool loading) {
        int n = 0;
        for (auto& f : feeds) { f.firstWagon = n; n += f.wagons; }
        if ((w0 + 7 * n + 4) % 2) --w0; // the stop's west tile must be even
        const int front = w0 + 7 * n + 6, stopX = front - 2;
        for (int x = floorEven(w0 - 4); x < front + 4; x += 2)
            place("straight-rail", x + 1.0, yt + 1.0, Direction::East, x, yt, 2, 2);
        BlueprintEntity& stop = place("train-stop", stopX + 1.0, yt + 3.0, Direction::East, stopX, yt + 2, 2, 2);
        stop.station = (outputs.empty() ? std::string("Production line") : getItemName(outputs.front().item)) + (loading ? " pickup" : " inputs");
        for (size_t gi = 0; gi < feeds.size(); ++gi) {
            Feed& f = feeds[gi];
            curOwner = &f;
            const int a = w0 + 7 * f.firstWagon;          // first wagon tile
            const int last = a + 7 * (f.wagons - 1) + 5;  // last wagon tile
            label(f.item, f.rate, a + 2, yt + 2, loading ? " load" : "");
            std::vector<std::array<int, 4>> wagons;
            for (int k = 0; k < f.wagons; ++k) wagons.push_back({a + 7 * k, yt, 6, 2});
            StationFeed sf;
            sf.item = f.item;
            sf.fluid = f.fluid;
            sf.loading = loading;
            sf.rate = f.rate;
            sf.wagons = wagons;
            if (f.fluid) { // unloading only
                double perWagon = f.rate / f.wagons;
                int pumps = std::min(4, 2 * std::max(1, static_cast<int>(std::ceil(perWagon / pumpRate - 1e-9))));
                for (int k = 0; k < f.wagons; ++k)
                    for (int p = 1; p <= pumps; ++p) {
                        int x = a + 7 * k + p;
                        place("pump", x + 0.5, yt - 1.0, Direction::North, x, yt - 2, 1, 2);
                    }
                for (int x = a + 1; x <= last + 1; ++x) place1(pipeName, x, yt - 3, Direction::North);
                f.sx = last + 1; f.sy = yt - 4; f.sdir = Direction::North;
                sf.from = {a + 1, yt - 3};
            } else if (!loading) {
                for (int k = 0; k < f.wagons; ++k)
                    for (int t = 0; t < 6; ++t) {
                        int x = a + 7 * k + t;
                        place1(inserterName, x, yt - 1, Direction::South);
                        place1(chestName, x, yt - 2, Direction::North);
                        place1(inserterName, x, yt - 3, Direction::South);
                    }
                const std::string belt = pickTier(f.rate).belt;
                for (int x = a; x <= last; ++x) place1(belt, x, yt - 4, Direction::East);
                place1(belt, last + 1, yt - 4, Direction::North);
                f.sx = last + 1; f.sy = yt - 5; f.sdir = Direction::North;
                sf.from = {a, yt - 4};
            } else {
                // A group followed by another stops a tile short: its belt must
                // not run into the next group's feed.
                const int end = gi + 1 < feeds.size() ? last - 1 : last;
                for (int k = 0; k < f.wagons; ++k)
                    for (int t = 0; t < 6; ++t) {
                        int x = a + 7 * k + t;
                        if (x > end) continue;
                        place1(inserterName, x, yt - 3, Direction::North);
                        place1(chestName, x, yt - 2, Direction::North);
                        place1(inserterName, x, yt - 1, Direction::North);
                    }
                const std::string belt = pickTier(f.rate).belt;
                for (int x = a; x <= end; ++x) place1(belt, x, yt - 4, Direction::East);
                f.gx = a - 1; f.gy = yt - 4; f.gdir = Direction::East;
                sf.from = f.entry;
                sf.to = {end, yt - 4};
            }
            if (!loading) sf.to = f.entry;
            info.stationFeeds.push_back(sf);
        }
        curOwner = nullptr;
    };
    const int nFeeds = static_cast<int>(inputs.size() + outputs.size());
    int nLeft = 0;
    for (const auto& f : inputs) nLeft += !f.below;
    int ytIn = 0, ytOut = 0;
    if (!inputs.empty()) {
        ytIn = Y1 + 2 + static_cast<int>(inputs.size()) + 2 + 4;
        ytIn += ytIn % 2 != 0;
        buildStation(inputs, X0 - nLeft - 4, ytIn, false);
    }
    if (!outputs.empty()) {
        ytOut = inputs.empty() ? Y1 + 2 + static_cast<int>(outputs.size()) + 2 + 4 : ytIn + 4 + 3 + 4;
        ytOut += ytOut % 2 != 0;
        buildStation(outputs, outputs.front().sx - 1, ytOut, true);
    }

    // ---- Board -----------------------------------------------------------------------
    std::set<int> removed;
    for (const auto& f : inputs) removed.insert(f.label);
    // Only around the stations and the route ends (layouts can be thousands of tiles).
    int bx0 = INT_MAX, by0 = INT_MAX, bx1 = INT_MIN, by1 = INT_MIN;
    auto cover = [&](int x, int y) { bx0 = std::min(bx0, x); by0 = std::min(by0, y); bx1 = std::max(bx1, x); by1 = std::max(by1, y); };
    for (const auto& f : addedFp) { cover(f[0], f[1]); cover(f[0] + f[2] - 1, f[1] + f[3] - 1); }
    for (auto* list : {&inputs, &outputs})
        for (const auto& f : *list) { cover(f.sx, f.sy); cover(f.gx, f.gy); }
    const int margin = nFeeds + 12;
    Board B;
    B.init(bx0 - margin, by0 - margin, bx1 + margin, by1 + 4);
    B.nameId(ptgName);
    for (const auto& t : tiers) B.nameId(t.ug);
    {
        std::vector<char> seen(ents.size(), 0);
        for (int y = std::max(Y0, B.y0 - 2); y <= std::min(Y1, B.y0 + B.h + 1); ++y)
            for (int x = std::max(X0, B.x0 - 2); x <= std::min(X1, B.x0 + B.w + 1); ++x) {
                int i = entAt(x, y);
                if (i < 0 || seen[i] || removed.count(i)) continue;
                seen[i] = 1;
                B.add(ents[i], fps[i]);
            }
    }
    for (size_t i = 0; i < added.size(); ++i) B.add(added[i], addedFp[i]);
    // Route ends stay free for their own route.
    std::vector<char> reserved(B.flags.size(), 0);
    auto reserve = [&](int x, int y, char v) { if (B.in(x, y)) reserved[B.at(x, y)] = v; };
    for (auto* list : {&inputs, &outputs})
        for (const auto& f : *list) { reserve(f.sx, f.sy, 1); reserve(f.gx, f.gy, 1); }

    // Inputs from below first, then left-edge ones bottom to top (inner routes
    // first), then the product.
    std::vector<Feed*> order;
    for (auto& f : inputs) if (f.below) order.push_back(&f);
    for (auto it = inputs.rbegin(); it != inputs.rend(); ++it) if (!it->below) order.push_back(&*it);
    for (auto& f : outputs) order.push_back(&f);
    for (Feed* f : order) {
        curOwner = f;
        RouteSpec R;
        R.sx = f->sx; R.sy = f->sy; R.sdir = f->sdir;
        R.gx = f->gx; R.gy = f->gy; R.gdir = f->gdir;
        R.fluid = f->fluid;
        Tier tier = pickTier(f->rate);
        R.belt = tier.belt;
        R.ug = tier.ug;
        R.ugReach = ugMax.count(tier.ug) ? ugMax[tier.ug] : 5;
        R.pipe = pipeName;
        R.ptg = ptgName;
        R.ptgReach = ptgReach;
        reserve(f->sx, f->sy, 0);
        reserve(f->gx, f->gy, 0);
        auto path = route(B, reserved, R);
        if (path.empty() && !f->fluid) { // longer hops with the longest-reaching undergrounds
            for (const auto& t : tiers) {
                int reach = ugMax.count(t.ug) ? ugMax[t.ug] : 5;
                if (reach > R.ugReach) { R.ug = t.ug; R.ugReach = reach; }
            }
            if (R.ug != tier.ug) path = route(B, reserved, R);
        }
        if (path.empty()) {
            info.warnings.push_back("Train station: no room to lay the " + std::string(f->fluid ? "pipe" : "belt") + " for " +
                                    getItemName(f->item) + "; connect it by hand");
            if (f->label >= 0) B.add(ents[f->label], fps[f->label]); // the label stays
            reserve(f->sx, f->sy, 1);
            reserve(f->gx, f->gy, 1);
            continue;
        }
        // Pumps in long pipes: Factorio 2.0 needs each pipe network inside
        // 320x320 tiles. One every ~200 tiles, and one near the end so the
        // route never adds much to the row's network.
        if (f->fluid && path.size() > 40) {
            const int n = static_cast<int>(path.size());
            std::set<std::pair<int, int>> own;
            for (const auto& p : path) own.insert({p.x, p.y});
            auto freeTile = [&](int x, int y) {
                return B.in(x, y) && !(B.f(x, y) & Board::Occupied) && !reserved[B.at(x, y)] && !own.count({x, y});
            };
            auto unit = [](int v) { return (v > 0) - (v < 0); };
            // 1: a pump on path[j], path[j + 1] (plain pipes in line; their neighbours
            // in line may be pipe-to-ground ends, which open towards the pump).
            // 2: path[j] ends a pipe-to-ground hop of 4+ tiles: the exit moves back
            // two tiles and the pump takes the freed tile and the old exit's.
            auto spot = [&](int j) {
                if (j < 1 || j + 2 >= n) return 0;
                const Piece &a = path[j - 1], &b = path[j], &c = path[j + 1], &d = path[j + 2];
                int dx = c.x - b.x, dy = c.y - b.y;
                if (std::abs(dx) + std::abs(dy) != 1) return 0;
                if (b.name == pipeName && c.name == pipeName && a.name != "pump" && d.name != "pump" &&
                    b.x - a.x == dx && b.y - a.y == dy && d.x - c.x == dx && d.y - c.y == dy)
                    return 1;
                const int dir = dx > 0 ? Direction::East : dx < 0 ? Direction::West : dy > 0 ? Direction::South : Direction::North;
                if (b.name == ptgName && a.name == ptgName && b.dir == dir && unit(b.x - a.x) == dx && unit(b.y - a.y) == dy &&
                    std::abs(b.x - a.x) + std::abs(b.y - a.y) >= 4 && freeTile(b.x - dx, b.y - dy) && freeTile(b.x - 2 * dx, b.y - 2 * dy))
                    return 2;
                return 0;
            };
            std::vector<std::pair<int, int>> pumps; // index, kind
            int last = 0, x0 = path[0].x, x1 = x0, y0 = path[0].y, y1 = y0;
            for (int i = 0; i < n; ++i) {
                x0 = std::min(x0, path[i].x); x1 = std::max(x1, path[i].x);
                y0 = std::min(y0, path[i].y); y1 = std::max(y1, path[i].y);
                if (std::max(x1 - x0, y1 - y0) < 180) continue;
                int pick = -1, kind = 0;
                for (int j = i; j > last + 1 && pick < 0; --j) if ((kind = spot(j))) pick = j;
                for (int j = i + 1; j < n && pick < 0; ++j) if ((kind = spot(j))) pick = j;
                if (pick < 0) break;
                pumps.push_back({pick, kind});
                last = i = pick + 2;
                if (i >= n) break;
                x0 = x1 = path[i].x; y0 = y1 = path[i].y;
            }
            if (pumps.empty() || pumps.back().first < n - 40)
                for (int j = n - 3; j > n - 60 && j > (pumps.empty() ? 1 : pumps.back().first + 2); --j)
                    if (int kind = spot(j)) { pumps.push_back({j, kind}); break; }
            std::sort(pumps.begin(), pumps.end());
            std::vector<Piece> out;
            size_t k = 0;
            for (int i = 0; i < n; ++i) {
                if (k < pumps.size() && pumps[k].first == i) {
                    const Piece &b = path[i], &c = path[i + 1];
                    int dx = c.x - b.x, dy = c.y - b.y;
                    int dir = dx > 0 ? Direction::East : dx < 0 ? Direction::West : dy > 0 ? Direction::South : Direction::North;
                    if (pumps[k].second == 1) {
                        out.push_back({"pump", std::min(b.x, c.x), std::min(b.y, c.y), dir, ""});
                        ++i;
                    } else {
                        out.push_back({b.name, b.x - 2 * dx, b.y - 2 * dy, b.dir, ""});
                        out.push_back({"pump", std::min(b.x, b.x - dx), std::min(b.y, b.y - dy), dir, ""});
                    }
                    ++k;
                    continue;
                }
                out.push_back(path[i]);
            }
            path = std::move(out);
        }
        for (const auto& p : path) {
            BlueprintEntity* e;
            if (p.name == "pump") {
                bool horiz = p.dir == Direction::East || p.dir == Direction::West;
                e = horiz ? &place(p.name, p.x + 1.0, p.y + 0.5, p.dir, p.x, p.y, 2, 1) : &place(p.name, p.x + 0.5, p.y + 1.0, p.dir, p.x, p.y, 1, 2);
            } else {
                e = &place1(p.name, p.x, p.y, p.dir);
            }
            e->undergroundType = p.ugType;
            B.add(*e, addedFp.back());
        }
        f->routed = true;
    }
    curOwner = nullptr;

    // ---- Commit --------------------------------------------------------------------------
    // Unrouted feeds keep their label; their wagons get no inserters or pumps.
    std::vector<BlueprintEntity> keepE;
    std::vector<std::array<int, 4>> keepF;
    for (size_t i = 0; i < ents.size(); ++i) {
        bool served = false;
        for (const auto& f : inputs)
            if (f.label == static_cast<int>(i) && f.routed) served = true;
        if (served) continue;
        keepE.push_back(std::move(ents[i]));
        keepF.push_back(fps[i]);
    }
    for (size_t i = 0; i < added.size(); ++i) {
        if (owner[i] && !owner[i]->routed) continue;
        keepE.push_back(std::move(added[i]));
        keepF.push_back(addedFp[i]);
    }
    ents = std::move(keepE);
    fps = std::move(keepF);
    // Connections start at the station now.
    size_t sfi = info.stationFeeds.size() - inputs.size() - outputs.size();
    for (const auto& f : inputs) {
        StationFeed& sf = info.stationFeeds[sfi++];
        if (!f.routed) continue;
        for (auto& c : info.connections)
            if (c.external && c.from == f.entry) c.from = sf.from;
    }
    for (const auto& f : outputs) {
        StationFeed& sf = info.stationFeeds[sfi++];
        if (!f.routed) continue;
        LayoutConnection c;
        c.itemId = f.item;
        c.from = sf.from;
        c.to.push_back(sf.to);
        info.connections.push_back(c);
    }
    // Drop the records of feeds that were not routed.
    std::vector<StationFeed> kept;
    sfi = info.stationFeeds.size() - inputs.size() - outputs.size();
    for (size_t i = 0; i < sfi; ++i) kept.push_back(info.stationFeeds[i]);
    for (const auto& f : inputs) { if (f.routed) kept.push_back(info.stationFeeds[sfi]); ++sfi; }
    for (const auto& f : outputs) { if (f.routed) kept.push_back(info.stationFeeds[sfi]); ++sfi; }
    info.stationFeeds = std::move(kept);
}

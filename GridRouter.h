#pragma once

#include "DataProcessor.h"
#include <array>
#include <map>
#include <string>
#include <vector>

// Shared grid board and direction helpers for A* / negotiated-congestion
// routing (used by FoldLayout.cpp and TrainStation.cpp).
namespace fbpg {

inline int dxOf(int d) { return d == Direction::East ? 1 : d == Direction::West ? -1 : 0; }
inline int dyOf(int d) { return d == Direction::South ? 1 : d == Direction::North ? -1 : 0; }
inline int turnL(int d) { return (d + 12) % 16; }
inline int turnR(int d) { return (d + 4) % 16; }
inline int opposite(int d) { return (d + 8) % 16; }
inline int dirIndex(int d) { return d / 4; }
inline constexpr int kDirs[4] = {Direction::North, Direction::East, Direction::South, Direction::West};
inline bool strHas(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }

struct RouterBoard {
    int x0 = 0, y0 = 0, w = 0, h = 0;
    // Fluidish: a pipe-like that joins any pipe next to it. FluidPort: a pipe on
    // this tile would join a machine's fluid box or a pump's end.
    enum : unsigned char { Occupied = 1, FedInto = 2, Grabbed = 4, Fluidish = 8, FluidPort = 16 };
    std::vector<unsigned char> flags;
    std::vector<int> ugName, ugDir; // underground belts and pipe-to-grounds: name id (-1 none), direction
    std::vector<char> ugIn;         // underground belts: an input
    std::vector<unsigned char> cost; // optional extra step cost (e.g. inside a strip)
    std::map<std::string, int> names;

    void init(int bx0, int by0, int bx1, int by1) {
        x0 = bx0; y0 = by0; w = bx1 - bx0 + 1; h = by1 - by0 + 1;
        flags.assign(static_cast<size_t>(w) * h, 0);
        ugName.assign(flags.size(), -1);
        ugDir.assign(flags.size(), 0);
        ugIn.assign(flags.size(), 0);
        cost.assign(flags.size(), 0);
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

    void addEntity(const BlueprintEntity& e, const std::array<int, 4>& fp) {
        for (int dx = 0; dx < fp[2]; ++dx)
            for (int dy = 0; dy < fp[3]; ++dy) mark(fp[0] + dx, fp[1] + dy, Occupied);
        const std::string& n = e.name;
        const int d = e.direction, ex = dxOf(d), ey = dyOf(d);
        if (strHas(n, "splitter")) {
            for (int dx = 0; dx < fp[2]; ++dx)
                for (int dy = 0; dy < fp[3]; ++dy) mark(fp[0] + dx + ex, fp[1] + dy + ey, FedInto);
        } else if (strHas(n, "underground-belt")) {
            if (e.undergroundType == "output") mark(fp[0] + ex, fp[1] + ey, FedInto);
            if (in(fp[0], fp[1])) {
                ugName[at(fp[0], fp[1])] = nameId(n);
                ugDir[at(fp[0], fp[1])] = d;
                ugIn[at(fp[0], fp[1])] = e.undergroundType == "input";
            }
        } else if (strHas(n, "transport-belt")) {
            mark(fp[0] + ex, fp[1] + ey, FedInto);
        } else if (strHas(n, "inserter")) {
            int r = strHas(n, "long") ? 2 : 1;
            mark(fp[0] + ex * r, fp[1] + ey * r, Grabbed);
            mark(fp[0] - ex * r, fp[1] - ey * r, Grabbed);
        } else if (strHas(n, "loader")) {
            // A loader takes from one end and puts onto the other, along its axis:
            // the tiles past both ends are someone's pickup or drop.
            for (int dx = 0; dx < fp[2]; ++dx)
                for (int dy = 0; dy < fp[3]; ++dy) {
                    int x = fp[0] + dx, y = fp[1] + dy;
                    if (ex || ey) {
                        if (!(x + ex >= fp[0] && x + ex < fp[0] + fp[2] && y + ey >= fp[1] && y + ey < fp[1] + fp[3])) mark(x + ex, y + ey, Grabbed);
                        if (!(x - ex >= fp[0] && x - ex < fp[0] + fp[2] && y - ey >= fp[1] && y - ey < fp[1] + fp[3])) mark(x - ex, y - ey, Grabbed);
                    }
                }
        } else if (strHas(n, "pipe-to-ground")) {
            mark(fp[0], fp[1], Fluidish);
            if (in(fp[0], fp[1])) { ugName[at(fp[0], fp[1])] = nameId(n); ugDir[at(fp[0], fp[1])] = d; }
        } else if (strHas(n, "pump") && !strHas(n, "offshore")) {
            // A pump joins pipes only at its two ends, along its axis.
            if (ex) { mark(fp[0] - 1, fp[1], FluidPort); mark(fp[0] + fp[2], fp[1], FluidPort); }
            else { mark(fp[0], fp[1] - 1, FluidPort); mark(fp[0], fp[1] + fp[3], FluidPort); }
        } else if (strHas(n, "pipe") && !strHas(n, "heat-pipe")) {
            mark(fp[0], fp[1], Fluidish);
        }
    }

    // A machine's fluid connection tiles (DataProcessor::fluidPortTargets).
    void addFluidPorts(const std::vector<std::pair<int, int>>& tiles) {
        for (const auto& [x, y] : tiles) mark(x, y, FluidPort);
    }

    void add(const BlueprintEntity& e, const std::array<int, 4>& fp) { addEntity(e, fp); }
};

struct PlacedTile {
    std::string name;
    int x = 0, y = 0, dir = 0;
    std::string ugType;
};

} // namespace fbpg

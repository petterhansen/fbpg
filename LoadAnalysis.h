#pragma once

#include <algorithm>
#include <string>
#include <vector>
#include "DataProcessor.h"

// Estimated load of the belts, pipes and machines of a layout. A C++ port of
// throughput() and the fluid networks in tools/validate_layout.py (which stays
// the reference; layout_check with FBPG_LOADS=1 lets it compare the two).

// One belt node (a splitter counts once) or one pipe-like entity.
struct LoadEntry {
    int entity = -1;                // index into LayoutInfo::entities
    int x = 0, y = 0;               // tile; a splitter's first tile
    std::vector<std::string> items; // items on the belt, or the pipe's fluid
    double flow = 0, cap = 0;       // per second
    bool fluid = false;
    double ratio() const { return cap > 0 ? flow / cap : 0; }
};

struct MachineLoad {
    int entity = -1;
    double planned = -1; // machines the plan needs for its recipe (-1: unknown)
    int built = 0;       // machines of that recipe in the layout
    double use() const { return planned < 0 || built == 0 ? 1.0 : std::min(1.0, planned / built); }
};

struct LoadReport {
    std::vector<LoadEntry> belts, pipes;
    // Belt routes that do not arrive, as the game pairs underground belts:
    // "<item> from (x, y) never reaches (x, y)".
    std::vector<std::string> unreached;
    std::vector<MachineLoad> machines;
    int pipeSegments = 0; // pipe networks before pumps join them
    int maxPipeExtent = 0; // longest side of a pipe network's box in tiles (the game allows 320)
    // Worst spots at or above minRatio, at most one per stretch of belt or pipe.
    std::vector<LoadEntry> bottlenecks(double minRatio = 0.9, int max = 8) const;
};

// Pipe throughput assumed per segment, and per pump.
constexpr double kPipeCapacity = 6000;
double pumpCapacity(const std::string& name);

LoadReport analyzeLoad(const LayoutInfo& layout, const std::vector<ProductionStage>& stages, const DataProcessor& data);

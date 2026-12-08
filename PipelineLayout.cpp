// Connected production line layout.
//
// Stages are placed left to right in flow order (producers first). Each stage
// is a vertical column of machines:
//
//   x0    x0+1  x0+2   x0+3 .. x0+2+w   x0+3+w  x0+4+w  x0+5+w
//   [A]   [B]   [insL] [  machine   ]   [insR]  [C]     [Out]
//
//   A, B, C : input belts, flowing North (fed from the bus below)
//   Out     : output belt, flowing South (into the bus below)
//   insL    : per machine, a normal inserter from B and a long-handed one from A
//   insR    : per machine, a normal inserter from C and a long-handed output
//             inserter that drops onto Out (reaching over C)
//
// Below all stages is the bus: per item a "spare" row and a belt row, flowing
// East. A producer's Out belt turns into its item's row; every consumer takes
// a branch: a splitter for all but the last consumer, which gets the belt end.
// Branches run North up the consumer's input belt. Where a vertical belt of a
// deeper item crosses a row, the row goes underground (always <= 2 tiles).
//
// Raw / supplied items get rows that start at the left edge, to be fed by
// the player. Fluids are not routed (the data has no pipe connection points).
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

bool isFluid(const std::string& itemId) { return itemId.rfind("fluid-", 0) == 0; }

struct Block {
    const ProductionStage* stage = nullptr;
    MachineInfo machine;
    int count = 0;
    int w = 3, h = 3;
    int x0 = 0;
    std::vector<std::string> solids;            // solid ingredients actually connected
    std::map<std::string, int> inputColumn;     // ingredient -> column x
    bool solidOutput = false;
    int outX() const { return x0 + 5 + w; }
};

struct Grid {
    std::map<std::pair<int, int>, int> tiles;
    int overlaps = 0;
    std::vector<std::pair<int, int>> overlapTiles;
    void claim(int x, int y, int w, int h, int id) {
        for (int dx = 0; dx < w; ++dx)
            for (int dy = 0; dy < h; ++dy) {
                auto key = std::make_pair(x + dx, y + dy);
                if (!tiles.emplace(key, id).second) {
                    ++overlaps;
                    overlapTiles.push_back(key);
                }
            }
    }
    bool used(int x, int y) const { return tiles.count({x, y}) > 0; }
};
} // namespace

LayoutInfo DataProcessor::generateBlueprint(const std::vector<ProductionStage>& stages,
                                            const std::unordered_map<std::string, std::string>& machineSelections,
                                            const GlobalSettings& settings) {
    LayoutInfo info;

    // ---- Names --------------------------------------------------------------
    auto exists = [this](const std::string& name) { return m_itemNames.count("item-" + name) > 0; };
    std::string beltName = settings.defaultBelt.empty() ? "transport-belt" : settings.defaultBelt;
    auto derive = [&](const std::string& replacement, const std::string& fallback) {
        std::string name = beltName;
        size_t pos = name.find("transport-belt");
        if (pos == std::string::npos) return fallback;
        name.replace(pos, std::string("transport-belt").size(), replacement);
        return exists(name) ? name : fallback;
    };
    if (beltName.find("transport-belt") == std::string::npos) beltName = "transport-belt";
    const std::string undergroundName = derive("underground-belt", "underground-belt");
    const std::string splitterName = derive("splitter", "splitter");
    const std::string inserterName = settings.defaultInserter.empty() ? "inserter" : settings.defaultInserter;
    const std::string longInserterName = "long-handed-inserter";

    // ---- Size check -----------------------------------------------------------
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

    // ---- Blocks ---------------------------------------------------------------
    std::vector<Block> blocks;
    std::unordered_map<std::string, int> producerBlock; // item -> block index
    std::set<std::string> fluidWarned;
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

        if (recipe.contains("in") && recipe["in"].is_object()) {
            for (auto el = recipe["in"].begin(); el != recipe["in"].end(); ++el) {
                double consumed = el.value().is_number() ? el.value().get<double>() : 0.0;
                if (recipe.contains("out") && recipe["out"].is_object() && recipe["out"].contains(el.key()) &&
                    recipe["out"][el.key()].is_number()) {
                    consumed -= recipe["out"][el.key()].get<double>();
                }
                if (consumed <= 0) continue;
                if (isFluid(el.key())) {
                    if (fluidWarned.insert(stage.itemId + "|" + el.key()).second) {
                        info.warnings.push_back(getItemName(stage.itemId) + ": fluid input " + getItemName(el.key()) +
                                                " is not piped (connect it by hand)");
                    }
                    continue;
                }
                b.solids.push_back(el.key());
            }
        }
        if (b.solids.size() > 3) {
            info.warnings.push_back(getItemName(stage.itemId) + ": needs " + std::to_string(b.solids.size()) +
                                    " item ingredients, only 3 can be belted for now (" +
                                    std::to_string(b.solids.size() - 3) + " left unconnected)");
            b.solids.resize(3);
        }
        b.solidOutput = !isFluid(stage.itemId);
        if (!b.solidOutput) {
            info.warnings.push_back(getItemName(stage.itemId) + ": fluid output is not piped (connect it by hand)");
        }
        producerBlock[stage.itemId] = static_cast<int>(blocks.size());
        blocks.push_back(b);
    }
    if (blocks.empty()) {
        info.error = "Nothing to lay out.";
        return info;
    }

    // ---- Bus rows: one per connected solid item -------------------------------
    std::unordered_map<std::string, int> rowOf;
    std::vector<std::string> rowItems;
    for (const auto& b : blocks) {
        for (const auto& item : b.solids) {
            if (!rowOf.count(item)) {
                rowOf[item] = static_cast<int>(rowItems.size());
                rowItems.push_back(item);
            }
        }
    }

    // ---- Horizontal placement and input columns -------------------------------
    // Ingredient on B must have a deeper bus row than the one on A, so A's
    // vertical never blocks the splitter/turn that feeds B.
    int x = 0;
    for (auto& b : blocks) {
        b.x0 = x;
        std::vector<std::string> sorted = b.solids;
        std::sort(sorted.begin(), sorted.end(), [&](const std::string& p, const std::string& q) { return rowOf[p] < rowOf[q]; });
        if (sorted.size() == 1) {
            b.inputColumn[sorted[0]] = b.x0 + 1; // B: plain inserter
        } else if (sorted.size() >= 2) {
            b.inputColumn[sorted[0]] = b.x0;     // A
            b.inputColumn[sorted[1]] = b.x0 + 1; // B
            if (sorted.size() == 3) b.inputColumn[sorted[2]] = b.x0 + 4 + b.w; // C
        }
        x = b.outX() + 1 + kStageGap;
    }

    int maxHeight = 0;
    for (const auto& b : blocks) maxHeight = std::max(maxHeight, b.count * b.h);
    const int busTop = maxHeight + 1;
    auto spareY = [&](int row) { return busTop + 2 * row; };
    auto rowY = [&](int row) { return busTop + 2 * row + 1; };

    // Consumers and producer column per item.
    std::vector<std::vector<int>> consumers(rowItems.size());
    std::vector<int> producerX(rowItems.size(), INT_MIN);
    for (const auto& b : blocks) {
        for (const auto& [item, col] : b.inputColumn) consumers[rowOf[item]].push_back(col);
        auto pit = rowOf.find(b.stage->itemId);
        if (b.solidOutput && pit != rowOf.end()) producerX[pit->second] = b.outX();
    }
    for (auto& c : consumers) std::sort(c.begin(), c.end());
    for (size_t r = 0; r < rowItems.size(); ++r) {
        if (producerX[r] != INT_MIN && !consumers[r].empty() && producerX[r] > consumers[r].front()) {
            // Produced to the right of a step that needs it (recipe loop): belts can't flow back West.
            info.warnings.push_back(getItemName(rowItems[r]) + ": produced after a step that needs it (loop); fed from the left edge instead");
            producerX[r] = INT_MIN;
        }
    }

    // Vertical belts entering the bus: column x -> deepest row it reaches.
    std::map<int, int> verticalRow;
    for (size_t r = 0; r < rowItems.size(); ++r) {
        for (int c : consumers[r]) verticalRow[c] = static_cast<int>(r);
        if (producerX[r] != INT_MIN) verticalRow[producerX[r]] = static_cast<int>(r);
    }
    auto blocks_row = [&](int col, int row) {
        auto it = verticalRow.find(col);
        return it != verticalRow.end() && it->second > row;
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

    for (const auto& b : blocks) {
        StageLayoutInfo sli;
        sli.machine = b.machine;
        sli.machinesNeeded = b.count;
        info.stages.push_back(sli);

        bool useA = false, useB = false, useC = false;
        for (const auto& [item, col] : b.inputColumn) {
            useA |= (col == b.x0);
            useB |= (col == b.x0 + 1);
            useC |= (col == b.x0 + 4 + b.w);
        }
        for (int i = 0; i < b.count; ++i) {
            int top = i * b.h;
            BlueprintEntity& m = add(b.machine.blueprintName, b.x0 + 3 + b.w / 2.0, top + b.h / 2.0, Direction::North,
                                     b.x0 + 3, top, b.w, b.h);
            m.recipe = b.stage->recipeId; // recipe ids are used as-is (e.g. "fluid-wagon")

            // An inserter's direction points at its pickup side.
            if (useB) add1(inserterName, b.x0 + 2, top, Direction::West);
            if (useA) add1(longInserterName, b.x0 + 2, top + 1, Direction::West);
            if (useC) add1(inserterName, b.x0 + 3 + b.w, top, Direction::East);
            if (b.solidOutput) add1(longInserterName, b.x0 + 3 + b.w, top + 1, Direction::West);
        }
    }

    for (size_t r = 0; r < rowItems.size(); ++r) {
        const int row = static_cast<int>(r);
        const auto& cols = consumers[r];
        if (cols.empty()) continue;

        // Input belts: North from the item's spare row up to the top of the stage.
        for (size_t i = 0; i < cols.size(); ++i) {
            for (int y = 0; y <= spareY(row); ++y) add1(beltName, cols[i], y, Direction::North);
        }
        // Last consumer takes the end of the row (turns North).
        add1(beltName, cols.back(), rowY(row), Direction::North);

        // Source of the row.
        LayoutConnection conn;
        conn.itemId = rowItems[r];
        int start;
        if (producerX[r] != INT_MIN) {
            start = producerX[r];
            for (int y = 0; y <= spareY(row); ++y) add1(beltName, start, y, Direction::South);
            add1(beltName, start, rowY(row), Direction::East);
        } else {
            start = kLeftEdge;
            conn.external = true;
            add1(beltName, start, rowY(row), Direction::East);
        }
        conn.from = {start, conn.external ? rowY(row) : 0};
        for (int c : cols) conn.to.push_back({c, 0});
        info.connections.push_back(conn);

        // The row itself, from just after the source to just before the last consumer.
        std::set<int> splitterAt;
        for (size_t i = 0; i + 1 < cols.size(); ++i) splitterAt.insert(cols[i] - 1);
        for (int tx = start + 1; tx < cols.back(); ++tx) {
            if (splitterAt.count(tx) && blocks_row(tx, row)) {
                info.warnings.push_back("internal: splitter position blocked at x=" + std::to_string(tx));
            }
            if (blocks_row(tx, row)) continue; // a deeper vertical passes here; we are underground
            if (splitterAt.count(tx)) {
                // Splitter covers the spare tile (branch, North) and the row tile (continues East).
                add(splitterName, tx + 0.5, rowY(row), Direction::East, tx, spareY(row), 1, 2);
                continue;
            }
            bool nextBlocked = blocks_row(tx + 1, row);
            bool prevBlocked = blocks_row(tx - 1, row);
            if (nextBlocked && prevBlocked) {
                info.warnings.push_back("internal: no room for underground belt ends at x=" + std::to_string(tx));
                continue;
            }
            if (nextBlocked) {
                add1(undergroundName, tx, rowY(row), Direction::East).undergroundType = "input";
            } else if (prevBlocked) {
                add1(undergroundName, tx, rowY(row), Direction::East).undergroundType = "output";
            } else {
                add1(beltName, tx, rowY(row), Direction::East);
            }
        }
    }

    // Target output (and any product nobody downstream uses) just runs down to the bus edge.
    for (const auto& b : blocks) {
        if (!b.solidOutput) continue;
        auto rit = rowOf.find(b.stage->itemId);
        if (rit != rowOf.end() && producerX[rit->second] != INT_MIN) continue; // feeds the bus
        for (int y = 0; y < busTop; ++y) add1(beltName, b.outX(), y, Direction::South);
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

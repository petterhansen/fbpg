// Production planning: treats the recipe data as an AND/OR graph and builds
// one production tree per set of recipe choices. See DataProcessor.h.
#include "DataProcessor.h"
#include <algorithm>
#include <cmath>
#include <functional>

using json = nlohmann::json;

namespace {
// Costs are "machines per 1 item/s". Inputs from outside get a small cost so
// that, all else equal, trees needing fewer raw resources win.
constexpr double kRawCost = 0.02;
constexpr double kNoRecipeCost = 50.0; // unproducible leaf: allowed, but avoided
constexpr double kInf = 1e18;
// A recipe that needs some of its own product (K2 biomass, kovarex) only runs
// once seeded, and the layout does not loop its output back: avoid it while
// any other recipe works.
constexpr double kSelfFedCost = 1000.0;

static bool selfFed(const nlohmann::json& recipe, const std::string& itemId) {
    return recipe.contains("in") && recipe["in"].is_object() && recipe["in"].contains(itemId);
}

bool hasFlag(const json& recipe, const char* flag) {
    if (!recipe.contains("flags") || !recipe["flags"].is_array()) return false;
    for (const auto& f : recipe["flags"]) {
        if (f.is_string() && f.get<std::string>() == flag) return true;
    }
    return false;
}

bool touchesItem(const json& recipe, const char* key, const std::string& itemId) {
    return recipe.contains(key) && recipe[key].is_object() && recipe[key].contains(itemId);
}

// Recipes that technically produce an item but are not how you would build a
// production line for it. Offered only when "show hidden recipes" is on.
bool isHiddenRecipe(const std::string& id, const json& recipe) {
    static const char* kKeywords[] = {"recycle", "crush", "matter-to-", "-to-matter", "scrap", "void"};
    for (const char* kw : kKeywords) {
        if (id.find(kw) != std::string::npos) return true;
    }
    // Rocket launches ("launch-..."): a silo mechanic, not a belt-fed production step.
    if (id.rfind("launch-", 0) == 0) return true;
    // Barrel filling/emptying and reprocessing (but not making barrels).
    if (id != "barrel" && (touchesItem(recipe, "in", "item-barrel") || touchesItem(recipe, "out", "item-barrel"))) {
        return true;
    }
    return false;
}

double numberOr(const json& j, double fallback) {
    return j.is_number() ? j.get<double>() : fallback;
}
} // namespace

// ---------------------------------------------------------------------------
// Index
// ---------------------------------------------------------------------------

void DataProcessor::buildRecipeIndex() {
    m_itemRecipes.clear();
    m_itemHiddenRecipes.clear();
    m_rawItems.clear();

    for (const auto& [id, recipe] : m_recipes) {
        if (recipe.value("category", "") == "technology" || hasFlag(recipe, "technology")) continue;
        if (!recipe.contains("out") || !recipe["out"].is_object()) continue;

        bool noInputs = !recipe.contains("in") || !recipe["in"].is_object() || recipe["in"].empty();
        if (noInputs || hasFlag(recipe, "mining")) {
            // Mining / pumping: its outputs are raw resources, always inputs to a line.
            for (auto el = recipe["out"].begin(); el != recipe["out"].end(); ++el) {
                m_rawItems.insert(el.key());
            }
            continue;
        }

        bool hidden = isHiddenRecipe(id, recipe);
        for (auto el = recipe["out"].begin(); el != recipe["out"].end(); ++el) {
            // Only recipes that make more than they consume count as producers
            // (e.g. kr-hydrogen outputs 6 iron plates but eats 10).
            if (netYield(recipe, el.key()) <= 0) continue;
            (hidden ? m_itemHiddenRecipes : m_itemRecipes)[el.key()].push_back(id);
        }
    }

    // Stable, predictable order: the recipe named after the item first, then by id.
    auto order = [this](std::unordered_map<std::string, std::vector<std::string>>& map) {
        for (auto& [itemId, list] : map) {
            std::string base = stripPrefix(itemId);
            std::sort(list.begin(), list.end(), [&](const std::string& a, const std::string& b) {
                bool aBase = (a == base), bBase = (b == base);
                if (aBase != bBase) return aBase;
                return a < b;
            });
        }
    };
    order(m_itemRecipes);
    order(m_itemHiddenRecipes);
}

double DataProcessor::netYield(const json& recipe, const std::string& itemId) const {
    double out = 0.0, in = 0.0;
    if (touchesItem(recipe, "out", itemId)) out = numberOr(recipe["out"][itemId], 0.0);
    if (touchesItem(recipe, "in", itemId)) in = numberOr(recipe["in"][itemId], 0.0);
    return out - in;
}

std::vector<std::string> DataProcessor::getTargetItems() const {
    std::vector<std::string> items;
    for (const auto& [itemId, list] : m_itemRecipes) {
        if (!list.empty()) items.push_back(itemId);
    }
    std::sort(items.begin(), items.end(), [this](const std::string& a, const std::string& b) {
        std::string na = getItemName(a), nb = getItemName(b);
        return na != nb ? na < nb : a < b;
    });
    return items;
}

std::string DataProcessor::getItemName(const std::string& itemId) const {
    auto it = m_itemNames.find(itemId);
    return it != m_itemNames.end() ? it->second : stripPrefix(itemId);
}

bool DataProcessor::getItemIcon(const std::string& itemId, IconCoords& out) const {
    auto ref = m_itemIconRef.find(itemId);
    if (ref == m_itemIconRef.end()) return false;
    auto it = m_icons.find(ref->second);
    if (it == m_icons.end()) return false;
    out = it->second;
    return true;
}

std::string DataProcessor::getRecipeName(const std::string& recipeId) const {
    auto it = m_recipes.find(recipeId);
    if (it != m_recipes.end() && it->second.contains("name") && it->second["name"].is_string()) {
        return it->second["name"].get<std::string>();
    }
    return recipeId;
}

std::vector<std::string> DataProcessor::getRecipesForItem(const std::string& itemId, bool includeHidden) const {
    std::vector<std::string> result;
    auto it = m_itemRecipes.find(itemId);
    if (it != m_itemRecipes.end()) result = it->second;
    if (includeHidden) {
        auto hit = m_itemHiddenRecipes.find(itemId);
        if (hit != m_itemHiddenRecipes.end()) result.insert(result.end(), hit->second.begin(), hit->second.end());
    }
    return result;
}

std::string DataProcessor::defaultMachineFor(const std::string& recipeId, const std::string& preferredMachine,
                                             Surface surface) const {
    std::vector<std::string> producers;
    for (const auto& id : getProducersForRecipe(recipeId))
        if (machineUsableOn(id, surface)) producers.push_back(id);
    if (producers.empty()) return "";
    // In space the usual assembler cannot be placed; the space assembler stands in.
    for (const std::string& want : {preferredMachine, std::string(surface == Surface::Space ? "se-space-assembling-machine" : "")}) {
        if (want.empty()) continue;
        std::string candidate = "item-" + want;
        if (std::find(producers.begin(), producers.end(), candidate) != producers.end()) return candidate;
    }
    // Otherwise the fastest machine: skip spaceship and burner machines
    // unless nothing else can make the recipe.
    auto usable = [](const std::string& id) {
        return id.find("spaceship") == std::string::npos && id.find("burner") == std::string::npos;
    };
    std::string best;
    double bestSpeed = -1.0;
    for (int pass = 0; pass < 2 && best.empty(); ++pass) {
        for (const auto& id : producers) {
            if (pass == 0 && !usable(id)) continue;
            MachineInfo info;
            double speed = getMachineInfo(id, info) ? info.speed : 0.0;
            if (speed > bestSpeed) { bestSpeed = speed; best = id; }
        }
    }
    return best.empty() ? producers.front() : best;
}

std::string DataProcessor::machineFor(const std::string& recipeId, const PlannerOptions& options) const {
    auto it = options.machineChoices.find(recipeId);
    if (it != options.machineChoices.end() && !it->second.empty() && machineUsableOn(it->second, options.surface)) {
        auto producers = getProducersForRecipe(recipeId);
        if (std::find(producers.begin(), producers.end(), it->second) != producers.end()) return it->second;
    }
    return defaultMachineFor(recipeId, options.preferredMachine, options.surface);
}

double DataProcessor::machineSpeedFor(const std::string& recipeId, const PlannerOptions& options) const {
    MachineInfo info;
    std::string machine = machineFor(recipeId, options);
    if (machine.empty() || !getMachineInfo(machine, info)) return 0.0;
    return info.speed;
}

// ---------------------------------------------------------------------------
// Cheapest tree (memoised search over the AND/OR graph)
// ---------------------------------------------------------------------------

struct DataProcessor::CostContext {
    const PlannerOptions& options;
    std::string targetItem;
    std::unordered_map<std::string, double> memo;          // "item#depth" -> cost per item/s
    std::unordered_map<std::string, std::string> choice;   // "item#depth" -> recipe ("" = input)
    std::unordered_set<std::string> onPath;                // cycle guard
    std::unordered_set<std::string> cycleBlocked;          // items whose every recipe loops back
    std::unordered_set<std::string> surfaceBlocked;        // items with a recipe no machine here can make

    explicit CostContext(const PlannerOptions& o) : options(o) {}
    static std::string key(const std::string& item, int depth) { return item + "#" + std::to_string(depth); }
};

double DataProcessor::bestCost(const std::string& itemId, int depth, CostContext& ctx) const {
    const PlannerOptions& opt = ctx.options;
    bool isTarget = (itemId == ctx.targetItem && depth == 0);

    if (!isTarget) {
        if (opt.suppliedItems.count(itemId)) return 0.0;
        if (m_rawItems.count(itemId)) return kRawCost;
        if (depth > opt.maxDepth) return kRawCost;
    }
    if (ctx.onPath.count(itemId)) return kInf; // this branch loops back

    std::string k = CostContext::key(itemId, depth);
    auto mit = ctx.memo.find(k);
    if (mit != ctx.memo.end()) return mit->second;

    std::vector<std::string> candidates;
    auto forced = opt.recipeChoices.find(itemId);
    if (forced != opt.recipeChoices.end()) {
        candidates.push_back(forced->second);
    } else {
        candidates = getRecipesForItem(itemId, opt.includeHiddenRecipes);
    }

    double best = kInf;
    std::string bestRecipe;
    bool sawCycleOnly = !candidates.empty();

    ctx.onPath.insert(itemId);
    for (const auto& rid : candidates) {
        auto rit = m_recipes.find(rid);
        if (rit == m_recipes.end()) continue;
        const json& recipe = rit->second;
        double yield = netYield(recipe, itemId);
        double speed = machineSpeedFor(rid, opt);
        double time = numberOr(recipe.value("time", json(0.5)), 0.5);
        if (speed <= 0 && !getProducersForRecipe(rid).empty()) ctx.surfaceBlocked.insert(itemId);
        if (yield <= 0 || speed <= 0 || time <= 0) { sawCycleOnly = false; continue; }

        double cost = time / (yield * speed);
        if (selfFed(recipe, itemId)) cost += kSelfFedCost;
        if (recipe.contains("in") && recipe["in"].is_object()) {
            for (auto el = recipe["in"].begin(); el != recipe["in"].end() && cost < best; ++el) {
                double consumed = numberOr(el.value(), 0.0);
                if (touchesItem(recipe, "out", el.key())) consumed -= numberOr(recipe["out"][el.key()], 0.0);
                if (consumed <= 0) continue; // catalyst, returned in full
                cost += (consumed / yield) * bestCost(el.key(), depth + 1, ctx);
            }
        }
        if (cost < kInf / 2) sawCycleOnly = false;
        if (cost < best) {
            best = cost;
            bestRecipe = rid;
        }
    }
    ctx.onPath.erase(itemId);

    if (best >= kInf / 2) {
        // Nothing usable: the item becomes an input to the line.
        bestRecipe.clear();
        best = isTarget ? kInf : kNoRecipeCost;
        if (sawCycleOnly) ctx.cycleBlocked.insert(itemId);
    }
    ctx.memo[k] = best;
    ctx.choice[k] = bestRecipe;
    return best;
}

std::string DataProcessor::chooseRecipe(const std::string& itemId, int depth, CostContext& ctx) const {
    bestCost(itemId, depth, ctx);
    auto it = ctx.choice.find(CostContext::key(itemId, depth));
    return it != ctx.choice.end() ? it->second : "";
}

// ---------------------------------------------------------------------------
// Plan
// ---------------------------------------------------------------------------

ProductionPlan DataProcessor::planProduction(const std::string& targetItem, double rate, const PlannerOptions& options) const {
    ProductionPlan plan;
    plan.targetItem = targetItem;
    plan.targetRate = rate;

    if (m_rawItems.count(targetItem)) {
        plan.error = getItemName(targetItem) + " is a raw resource; nothing to build.";
        return plan;
    }

    const bool space = options.surface == Surface::Space;
    CostContext ctx(options);
    ctx.targetItem = targetItem;
    if (bestCost(targetItem, 0, ctx) >= kInf / 2) {
        if (ctx.surfaceBlocked.count(targetItem))
            plan.error = getItemName(targetItem) + (space ? " cannot be made in space: build it on a planet."
                                                          : " needs a space machine: build it in space or import it.");
        else
            plan.error = "No usable recipe makes " + getItemName(targetItem) + ".";
        return plan;
    }

    // 1. Fix one recipe per item, taken where the item is first reached
    //    (shallowest depth), so the plan is a single coherent tree.
    struct Node { std::string recipe; int depth; InputReason reason; bool produced; };
    std::unordered_map<std::string, Node> nodes;
    std::vector<std::pair<std::string, int>> frontier = {{targetItem, 0}};
    while (!frontier.empty()) {
        std::vector<std::pair<std::string, int>> next;
        for (const auto& [item, depth] : frontier) {
            if (nodes.count(item)) continue;
            Node n{"", depth, InputReason::NoRecipe, false};
            bool isTarget = (item == targetItem);
            if (!isTarget && options.suppliedItems.count(item)) n.reason = InputReason::Supplied;
            else if (!isTarget && m_rawItems.count(item)) n.reason = InputReason::Raw;
            else if (!isTarget && depth > options.maxDepth) n.reason = InputReason::DepthLimit;
            else {
                n.recipe = chooseRecipe(item, depth, ctx);
                n.produced = !n.recipe.empty();
                if (!n.produced) n.reason = ctx.cycleBlocked.count(item)     ? InputReason::Cycle
                                            : ctx.surfaceBlocked.count(item) ? InputReason::OtherSurface
                                                                             : InputReason::NoRecipe;
            }
            nodes[item] = n;
            if (n.produced) {
                const json& recipe = m_recipes.at(n.recipe);
                if (recipe.contains("in") && recipe["in"].is_object()) {
                    for (auto el = recipe["in"].begin(); el != recipe["in"].end(); ++el) {
                        if (!nodes.count(el.key())) next.push_back({el.key(), depth + 1});
                    }
                }
            }
        }
        frontier.swap(next);
    }

    // 2. Topological order (DFS post-order: producers before consumers).
    //    An edge back into the current DFS path is a loop; that demand
    //    becomes an input instead of being produced.
    std::vector<std::string> postOrder;
    std::unordered_map<std::string, int> state; // 0 new, 1 on path, 2 done
    std::unordered_set<std::string> backEdges;  // "consumer|ingredient"
    std::function<void(const std::string&)> visit = [&](const std::string& item) {
        state[item] = 1;
        const Node& n = nodes.at(item);
        if (n.produced) {
            const json& recipe = m_recipes.at(n.recipe);
            if (recipe.contains("in") && recipe["in"].is_object()) {
                for (auto el = recipe["in"].begin(); el != recipe["in"].end(); ++el) {
                    int st = state[el.key()];
                    if (st == 1) backEdges.insert(item + "|" + el.key());
                    else if (st == 0) visit(el.key());
                }
            }
        }
        state[item] = 2;
        postOrder.push_back(item);
    };
    visit(targetItem);

    // 3. Push demand from the target down to the inputs (consumers first).
    std::unordered_map<std::string, double> demand;
    std::unordered_map<std::string, double> cycleDemand;
    demand[targetItem] = rate;
    for (auto it = postOrder.rbegin(); it != postOrder.rend(); ++it) {
        const std::string& item = *it;
        const Node& n = nodes.at(item);
        if (!n.produced) continue;
        const json& recipe = m_recipes.at(n.recipe);
        double crafts = demand[item] / netYield(recipe, item);
        if (recipe.contains("in") && recipe["in"].is_object()) {
            for (auto el = recipe["in"].begin(); el != recipe["in"].end(); ++el) {
                double consumed = numberOr(el.value(), 0.0);
                if (touchesItem(recipe, "out", el.key())) consumed -= numberOr(recipe["out"][el.key()], 0.0);
                if (consumed <= 0) continue;
                double need = crafts * consumed;
                if (backEdges.count(item + "|" + el.key())) cycleDemand[el.key()] += need;
                else demand[el.key()] += need;
            }
        }
    }

    // 4. Collect stages (producers first) and inputs.
    for (const auto& item : postOrder) {
        const Node& n = nodes.at(item);
        if (!n.produced) {
            if (demand[item] > 0) plan.inputs.push_back({item, demand[item], n.reason});
            continue;
        }
        const json& recipe = m_recipes.at(n.recipe);
        if (selfFed(recipe, item))
            plan.warnings.push_back(getItemName(item) + ": the chosen recipe needs some " + getItemName(item) +
                                    " to run; put a few in each machine by hand and loop its output back");
        ProductionStage stage;
        stage.itemId = item;
        stage.recipeId = n.recipe;
        stage.targetRate = demand[item];
        stage.availableRecipes = getRecipesForItem(item, options.includeHiddenRecipes);
        if (std::find(stage.availableRecipes.begin(), stage.availableRecipes.end(), n.recipe) == stage.availableRecipes.end()) {
            stage.availableRecipes.insert(stage.availableRecipes.begin(), n.recipe); // forced hidden recipe
        }
        for (const auto& id : getProducersForRecipe(n.recipe))
            if (machineUsableOn(id, options.surface)) stage.availableMachines.push_back(id);
        stage.machineId = machineFor(n.recipe, options);

        double speed = machineSpeedFor(n.recipe, options);
        double time = numberOr(recipe.value("time", json(0.5)), 0.5);
        double perMachine = (netYield(recipe, item) / time) * speed;
        stage.machinesExact = perMachine > 0 ? stage.targetRate / perMachine : 0.0;

        plan.choices[item] = n.recipe;
        plan.totalMachinesExact += stage.machinesExact;
        plan.totalMachines += static_cast<int>(std::ceil(stage.machinesExact - 1e-9));
        plan.stages.push_back(std::move(stage));
    }
    for (const auto& [item, need] : cycleDemand) {
        plan.inputs.push_back({item, need, InputReason::Cycle});
    }
    // Largest inputs first.
    std::sort(plan.inputs.begin(), plan.inputs.end(), [](const PlanInput& a, const PlanInput& b) { return a.rate > b.rate; });

    // What has to be shipped in from another surface (rocket, delivery cannon, elevator).
    std::string other, raw;
    for (const auto& in : plan.inputs) {
        std::string& list = in.reason == InputReason::OtherSurface ? other : raw;
        if (in.reason == InputReason::OtherSurface || (space && in.reason == InputReason::Raw))
            list += (list.empty() ? "" : ", ") + getItemName(in.itemId);
    }
    if (!other.empty())
        plan.warnings.push_back(space ? "Cannot be made in space, ship up from a planet: " + other
                                      : "Needs a space machine, build in space or import: " + other);
    if (!raw.empty())
        plan.warnings.push_back("No ore or water in orbit, ship up or mine asteroids: " + raw);

    plan.valid = true;
    return plan;
}

std::vector<PlanAlternative> DataProcessor::findAlternatives(const ProductionPlan& current, const PlannerOptions& options, int maxResults,
                                                           const std::function<bool()>& shouldStop) const {
    std::vector<PlanAlternative> result;
    if (!current.valid) return result;

    for (const auto& stage : current.stages) {
        for (const auto& recipe : getRecipesForItem(stage.itemId, options.includeHiddenRecipes)) {
            if (recipe == stage.recipeId) continue;
            if (shouldStop && shouldStop()) return {};

            // Keep every other choice of the current tree; re-optimise only
            // what lies below the swapped recipe.
            PlannerOptions variant = options;
            for (const auto& [item, rid] : current.choices) variant.recipeChoices.emplace(item, rid);
            variant.recipeChoices[stage.itemId] = recipe;

            ProductionPlan plan = planProduction(current.targetItem, current.targetRate, variant);
            if (!plan.valid) continue;
            auto used = plan.choices.find(stage.itemId);
            if (used == plan.choices.end() || used->second != recipe) continue; // swap fell away
            result.push_back({stage.itemId, recipe, plan.totalMachines,
                              static_cast<int>(plan.stages.size()), static_cast<int>(plan.inputs.size())});
        }
    }

    std::sort(result.begin(), result.end(), [](const PlanAlternative& a, const PlanAlternative& b) {
        if (a.totalMachines != b.totalMachines) return a.totalMachines < b.totalMachines;
        return a.stageCount < b.stageCount;
    });
    if (static_cast<int>(result.size()) > maxResults) result.resize(maxResults);
    return result;
}

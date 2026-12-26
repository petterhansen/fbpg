// Production planning: treats the recipe data as an AND/OR graph and builds
// one production tree per set of recipe choices. See DataProcessor.h.
#include "DataProcessor.h"
#include "LpSolver.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <memory>
#include <queue>

using json = nlohmann::json;

namespace {
// Costs are "machines per 1 item/s". Inputs from outside get a small cost so
// that, all else equal, trees needing fewer raw resources win.
constexpr double kRawCost = 0.02;
constexpr double kNoRecipeCost = 50.0; // unproducible leaf: allowed, but avoided
// On a planet, a resource Nauvis does not have arrives from another world like
// any import: allowed, but a local route wins whenever there is one.
constexpr double kOffworldCost = kNoRecipeCost;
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

std::string matchingSpeedModule(const DataProcessor& dp, const std::string& modId) {
    std::string s = modId;
    size_t pos = s.find("productivity-module");
    if (pos != std::string::npos) {
        s.replace(pos, std::string("productivity-module").size(), "speed-module");
        ModuleInfo m;
        if (dp.getModuleInfo(s, m)) return m.id;
    }
    pos = s.find("efficiency-module");
    if (pos != std::string::npos) {
        s.replace(pos, std::string("efficiency-module").size(), "speed-module");
        ModuleInfo m;
        if (dp.getModuleInfo(s, m)) return m.id;
    }
    ModuleInfo m;
    if (dp.getModuleInfo(modId, m) && m.speed > 0.0) return m.id;
    if (dp.getModuleInfo("item-speed-module-3", m)) return m.id;
    return "";
}

std::string matchingProdModule(const DataProcessor& dp, const std::string& modId) {
    ModuleInfo m;
    if (dp.getModuleInfo(modId, m) && m.productivity > 0.0) return m.id;
    for (const char* kind : {"speed-module", "efficiency-module"}) {
        std::string s = modId;
        size_t pos = s.find(kind);
        if (pos != std::string::npos) {
            s.replace(pos, std::string(kind).size(), "productivity-module");
            if (dp.getModuleInfo(s, m) && m.productivity > 0.0) return m.id;
        }
    }
    for (const char* fb : {"item-productivity-module-3", "item-productivity-module-2", "item-productivity-module"}) {
        if (dp.getModuleInfo(fb, m) && m.productivity > 0.0) return m.id;
    }
    return "";
}

StageModules resolveStageModules(const DataProcessor& dp, const std::string& recipeId,
                                 const std::string& machineId, const PlannerOptions& options) {
    StageModules sm;
    auto it = options.stageModules.find(recipeId);
    if (it != options.stageModules.end()) sm = it->second;
    MachineInfo mi;
    const bool hasSlots = dp.getMachineInfo(machineId, mi) && mi.moduleSlots > 0;

    if (options.machineModuleMode == MachineModuleMode::Always && sm.modules.empty() && hasSlots) {
        std::string mId = options.defaultMachineModule.empty() ? "item-productivity-module-3" : options.defaultMachineModule;
        ModuleInfo mod;
        if (dp.getModuleInfo(mId, mod)) {
            if (mod.productivity > 0.0 && !dp.recipeAllowsProductivity(recipeId)) {
                mId = matchingSpeedModule(dp, mId);
                if (!mId.empty() && dp.getModuleInfo(mId, mod)) sm.modules = {{mod.id, mi.moduleSlots}};
            } else {
                sm.modules = {{mod.id, mi.moduleSlots}};
            }
        }
    } else if (options.machineModuleMode == MachineModuleMode::SmartProdSpeed && sm.modules.empty() && hasSlots) {
        std::string pref = options.defaultMachineModule.empty() ? "item-productivity-module-3" : options.defaultMachineModule;
        std::string mId = dp.recipeAllowsProductivity(recipeId) ? matchingProdModule(dp, pref)
                                                                : matchingSpeedModule(dp, pref);
        ModuleInfo mod;
        if (!mId.empty() && dp.getModuleInfo(mId, mod))
            sm.modules = {{mod.id, mi.moduleSlots}};
    }

    if (options.useBeacons && sm.beacon.empty() && hasSlots) {
        std::string bId = options.defaultBeacon.empty() ? "item-beacon" : options.defaultBeacon;
        BeaconInfo bi;
        if (dp.getBeaconInfo(bId, bi) && dp.canPlaceOn(bi.blueprintName, options.surface)) {
            sm.beacon = bi.id;
            sm.beaconCount = 1.0;
            std::string mId = options.defaultBeaconModule.empty() ? "item-speed-module-3" : options.defaultBeaconModule;
            ModuleInfo mod;
            if (dp.getModuleInfo(mId, mod)) {
                sm.beaconModules = {{mod.id, bi.moduleSlots}};
            }
        }
    }
    return sm;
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

    // Everything a resource entity yields is mined, not crafted (measured in game,
    // fluid-ports.json "resource_products"). data.json has drill recipes for only
    // some resources; for the rest it lists only AAI mining depot recipes (one
    // drone for 65535 ore), which would make those resources look free.
    if (m_fluidPorts.contains("resource_products") && m_fluidPorts["resource_products"].is_array())
        for (const auto& id : m_fluidPorts["resource_products"])
            if (id.is_string()) m_rawItems.insert(id.get<std::string>());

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

bool DataProcessor::hasSolidByProducts(const ProductionStage& stage) const {
    auto it = m_recipes.find(stage.recipeId);
    if (it == m_recipes.end() || !it->second.contains("out") || !it->second["out"].is_object()) return false;
    for (auto el = it->second["out"].begin(); el != it->second["out"].end(); ++el)
        if (el.key() != stage.itemId && el.key().rfind("item-", 0) == 0) return true;
    return false;
}

double DataProcessor::stageConsumption(const ProductionStage& stage, const std::string& itemId) const {
    auto it = m_recipes.find(stage.recipeId);
    if (it == m_recipes.end()) return 0.0;
    const double yield = netYield(it->second, stage.itemId);
    const double used = -netYield(it->second, itemId);
    if (yield <= 0.0 || used <= 0.0) return 0.0;
    const double crafts = stage.targetRate / (yield * (1.0 + std::max(0.0, stage.productivityBonus)));
    return crafts * used;
}

double DataProcessor::stageProduction(const ProductionStage& stage, const std::string& itemId) const {
    if (itemId == stage.itemId) return stage.targetRate;
    auto it = m_recipes.find(stage.recipeId);
    if (it == m_recipes.end()) return 0.0;
    const double yield = netYield(it->second, stage.itemId);
    const double made = netYield(it->second, itemId);
    if (yield <= 0.0 || made <= 0.0) return 0.0;
    return stage.targetRate / yield * made; // productivity scales main and by-products alike
}

std::unordered_set<std::string> DataProcessor::sharedFluidByProducts(const std::vector<ProductionStage>& stages) const {
    std::unordered_set<std::string> shared;
    for (const auto& p : lineProducts(stages)) shared.insert(p);
    for (const auto& st : stages) {
        if (st.itemId.rfind("fluid-", 0) != 0) continue;
        double made = 0.0, used = 0.0;
        for (const auto& s : stages) {
            if (s.itemId == st.itemId) made += s.targetRate;
            used += stageConsumption(s, st.itemId);
        }
        if (made < used * (1.0 - 1e-6)) shared.insert(st.itemId);
    }
    return shared;
}

std::pair<std::string, double> DataProcessor::flareFor(const std::string& fluid, Surface surface) const {
    for (const auto& [rid, r] : m_recipes) {
        if (!r.contains("in") || !r["in"].is_object() || r["in"].size() != 1 || r["in"].begin().key() != fluid) continue;
        if (r.contains("out") && r["out"].is_object() && !r["out"].empty()) continue;
        if (!r.contains("producers") || !r["producers"].is_array()) continue;
        for (const auto& prod : r["producers"]) {
            if (!prod.is_string()) continue;
            const auto mit = m_machines.find(prod.get<std::string>());
            // A furnace picks the recipe by what flows in.
            if (mit == m_machines.end() || mit->second.entityType != "furnace") continue;
            const std::string name = stripPrefix(mit->first);
            if (!canPlaceOn(name, surface) || !m_fluidPorts.contains("machines") || !m_fluidPorts["machines"].contains(name)) continue;
            const double time = numberOr(r.value("time", json(0.5)), 0.5);
            const double perSecond = time > 0.0 ? numberOr(r["in"].begin().value(), 0.0) / time * mit->second.speed : 0.0;
            if (perSecond > 0.0) return {name, perSecond};
        }
    }
    return {"", 0.0};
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

std::vector<std::string> DataProcessor::plannedRecipesFor(const std::string& itemId, const PlannerOptions& options) const {
    auto forced = options.recipeChoices.find(itemId);
    if (forced != options.recipeChoices.end()) return {forced->second};
    std::vector<std::string> all = getRecipesForItem(itemId, options.includeHiddenRecipes);
    if (itemId != "fluid-steam") return all;
    // Steam: the base boiler unless the user picks another source. No production
    // recipe in the data asks for hotter steam (planProduction warns if one does).
    std::vector<std::string> boiled;
    for (const auto& rid : all) {
        MachineInfo mi;
        const std::string m = machineFor(rid, options);
        if (!m.empty() && getMachineInfo(m, mi) && mi.entityType == "boiler" && mi.energyType == "burner") boiled.push_back(rid);
    }
    return boiled.empty() ? all : boiled;
}

double DataProcessor::boilerSteamTemperature() const {
    if (!m_fluidPorts.contains("machines") || !m_fluidPorts["machines"].contains("boiler")) return 0.0;
    const auto& b = m_fluidPorts["machines"]["boiler"];
    return b.contains("target_temperature") && b["target_temperature"].is_number() ? b["target_temperature"].get<double>() : 0.0;
}

std::string DataProcessor::defaultMachineFor(const std::string& recipeId, const std::string& preferredMachine,
                                             Surface surface) const {
    std::vector<std::string> producers;
    for (const auto& id : getProducersForRecipe(recipeId))
        if (machineUsableOn(id, surface)) producers.push_back(id);
    if (producers.empty()) return "";
    if (!preferredMachine.empty()) {
        std::string candidate = "item-" + preferredMachine;
        if (std::find(producers.begin(), producers.end(), candidate) != producers.end()) return candidate;
    }
    // Otherwise the fastest machine: skip spaceship and burner machines unless
    // nothing else can make the recipe, and heat-powered ones (a heat exchanger
    // needs a reactor's heat pipes) unless nothing at all can.
    auto usable = [&](const std::string& id) {
        MachineInfo mi;
        const bool burner = getMachineInfo(id, mi) && mi.energyType == "burner";
        return id.find("spaceship") == std::string::npos && id.find("burner") == std::string::npos && !burner;
    };
    std::string best;
    double bestSpeed = -1.0;
    for (int pass = 0; pass < 3 && best.empty(); ++pass) {
        for (const auto& id : producers) {
            if (pass < 2 && isHeatPowered(id)) continue;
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

    // Prices items past maxDepth: they become inputs, but what they cost to
    // make (or import) still counts, without the depth limit.
    bool unlimited = false;
    PlannerOptions deepOptions;
    std::unique_ptr<CostContext> deep;

    explicit CostContext(const PlannerOptions& o) : options(o) {}
    // Without a depth limit an item's cost does not depend on its depth.
    std::string key(const std::string& item, int depth) const {
        return item + "#" + std::to_string(unlimited ? 0 : depth);
    }
};

double DataProcessor::bestCost(const std::string& itemId, int depth, CostContext& ctx) const {
    const PlannerOptions& opt = ctx.options;
    bool isTarget = (itemId == ctx.targetItem && depth == 0);

    if (!isTarget) {
        if (opt.suppliedItems.count(itemId)) return 0.0;
        if (m_rawItems.count(itemId))
            return opt.surface == Surface::Planet && m_offworldItems.count(itemId) ? kOffworldCost : kRawCost;
        if (depth > opt.maxDepth && !ctx.unlimited) {
            if (!ctx.deep) {
                ctx.deepOptions = opt;
                ctx.deepOptions.maxDepth = std::numeric_limits<int>::max() / 2;
                ctx.deep = std::make_unique<CostContext>(ctx.deepOptions);
                ctx.deep->unlimited = true;
            }
            double c = bestCost(itemId, depth, *ctx.deep);
            return c >= kInf / 2 ? kNoRecipeCost : c;
        }
    }
    if (ctx.onPath.count(itemId)) return kInf; // this branch loops back

    std::string k = ctx.key(itemId, depth);
    auto mit = ctx.memo.find(k);
    if (mit != ctx.memo.end()) return mit->second;

    std::vector<std::string> candidates = plannedRecipesFor(itemId, opt);

    double best = kInf;
    std::string bestRecipe;
    bool sawCycleOnly = !candidates.empty();

    ctx.onPath.insert(itemId);
    for (const auto& rid : candidates) {
        auto rit = m_recipes.find(rid);
        if (rit == m_recipes.end()) continue;
        const json& recipe = rit->second;
        double yield = netYield(recipe, itemId);
        std::string machId = machineFor(rid, opt);
        double speed = machineSpeedFor(rid, opt);
        double time = numberOr(recipe.value("time", json(0.5)), 0.5);
        if (speed <= 0 && !getProducersForRecipe(rid).empty()) ctx.surfaceBlocked.insert(itemId);
        if (yield <= 0 || speed <= 0 || time <= 0) { sawCycleOnly = false; continue; }

        double speedMult = 1.0, prodBonus = 0.0;
        StageModules sm = resolveStageModules(*this, rid, machId, opt);
        computeModuleBonuses(machId, sm, speedMult, prodBonus, rid);
        double effYield = yield * (1.0 + prodBonus);

        double cost = time / (effYield * speed * speedMult);
        if (selfFed(recipe, itemId)) cost += kSelfFedCost;
        if (recipe.contains("in") && recipe["in"].is_object()) {
            for (auto el = recipe["in"].begin(); el != recipe["in"].end() && cost < best; ++el) {
                double consumed = numberOr(el.value(), 0.0);
                if (touchesItem(recipe, "out", el.key())) consumed -= numberOr(recipe["out"][el.key()], 0.0);
                if (consumed <= 0) continue; // catalyst, returned in full
                cost += (consumed / effYield) * bestCost(el.key(), depth + 1, ctx);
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
    auto it = ctx.choice.find(ctx.key(itemId, depth));
    return it != ctx.choice.end() ? it->second : "";
}

// ---------------------------------------------------------------------------
// Plan
// ---------------------------------------------------------------------------

namespace {
bool runLpPlanner(const DataProcessor& dp,
                  const std::vector<std::pair<std::string, double>>& targets,
                  const PlannerOptions& options,
                  ProductionPlan& plan,
                  const std::unordered_map<std::string, json>& recipes,
                  const std::unordered_set<std::string>& rawItems,
                  const std::function<double(const std::string&, const PlannerOptions&)>& machineSpeedFn,
                  const std::function<std::string(const std::string&, const PlannerOptions&)>& machineForFn,
                  const std::function<void(const std::string&, const StageModules&, double&, double&, const std::string&)>& bonusFn,
                  const std::function<double(const json&, double)>& numberOrFn) {
    std::vector<std::string> items;
    std::unordered_map<std::string, int> itemIdx;
    std::unordered_map<std::string, int> itemDepth;
    std::vector<std::string> recipeList;
    std::unordered_set<std::string> seenRecipes;
    std::unordered_set<std::string> hasUsableRecipe;
    std::unordered_set<std::string> targetSet;
    auto addItem = [&](const std::string& id, int depth) {
        auto it = itemIdx.find(id);
        if (it != itemIdx.end()) {
            itemDepth[id] = std::min(itemDepth[id], depth);
            return it->second;
        }
        int idx = static_cast<int>(items.size());
        items.push_back(id);
        itemIdx[id] = idx;
        itemDepth[id] = depth;
        return idx;
    };

    for (const auto& kv : targets) {
        targetSet.insert(kv.first);
        addItem(kv.first, 0);
    }
    constexpr size_t kMaxLpItems = 160;
    constexpr size_t kMaxLpRecipes = 220;
    bool tooBig = false;
    for (size_t qi = 0; qi < items.size() && !tooBig; ++qi) {
        std::string itId = items[qi];
        int depth = itemDepth[itId];
        bool isTarget = targetSet.count(itId) > 0;
        if (!isTarget && (options.suppliedItems.count(itId) || rawItems.count(itId) || depth >= options.maxDepth))
            continue;
        std::vector<std::string> cands;
        cands = dp.plannedRecipesFor(itId, options);

        for (const auto& rid : cands) {
            if (!seenRecipes.insert(rid).second) continue;
            auto rit = recipes.find(rid);
            if (rit == recipes.end()) continue;
            if (machineSpeedFn(rid, options) <= 0.0) continue;
            hasUsableRecipe.insert(itId);
            recipeList.push_back(rid);
            if (recipeList.size() > kMaxLpRecipes) { tooBig = true; break; }
            const json& r = rit->second;
            if (r.contains("in") && r["in"].is_object()) {
                for (auto el = r["in"].begin(); el != r["in"].end(); ++el) {
                    if (items.size() >= kMaxLpItems && !itemIdx.count(el.key())) { tooBig = true; break; }
                    addItem(el.key(), depth + 1);
                }
            }
            if (r.contains("out") && r["out"].is_object()) {
                for (auto el = r["out"].begin(); el != r["out"].end(); ++el) {
                    if (items.size() >= kMaxLpItems && !itemIdx.count(el.key())) { tooBig = true; break; }
                    addItem(el.key(), depth + 1);
                }
            }
        }
    }

    if (tooBig || recipeList.empty()) return false;

    const int nRec = static_cast<int>(recipeList.size());
    const int nIt = static_cast<int>(items.size());
    const int nVars = nRec + nIt; // [0..nRec-1]: recipe crafts/s; [nRec..nVars-1]: external supply/s
    std::vector<std::vector<double>> A(nIt, std::vector<double>(nVars, 0.0));
    std::vector<double> b(nIt, 0.0);
    std::vector<double> c(nVars, 0.0);
    for (const auto& kv : targets)
        b[itemIdx[kv.first]] += kv.second;

    std::vector<StageModules> recMods(nRec);
    std::vector<double> recSpeedMult(nRec, 1.0), recProd(nRec, 0.0);
    std::vector<std::string> recMach(nRec);

    for (int rj = 0; rj < nRec; ++rj) {
        const std::string& rid = recipeList[rj];
        const json& r = recipes.at(rid);
        recMach[rj] = machineForFn(rid, options);
        recMods[rj] = resolveStageModules(dp, rid, recMach[rj], options);
        bonusFn(recMach[rj], recMods[rj], recSpeedMult[rj], recProd[rj], rid);
        double baseSpeed = machineSpeedFn(rid, options);
        double time = numberOrFn(r.value("time", json(0.5)), 0.5);
        c[rj] = (baseSpeed > 0 && time > 0) ? (time / (baseSpeed * recSpeedMult[rj])) : 1e6;
        if (r.contains("out") && r["out"].is_object()) {
            for (auto el = r["out"].begin(); el != r["out"].end(); ++el) {
                auto it = itemIdx.find(el.key());
                if (it != itemIdx.end()) A[it->second][rj] += numberOrFn(el.value(), 0.0) * (1.0 + recProd[rj]);
            }
        }
        if (r.contains("in") && r["in"].is_object()) {
            for (auto el = r["in"].begin(); el != r["in"].end(); ++el) {
                auto it = itemIdx.find(el.key());
                if (it != itemIdx.end()) A[it->second][rj] -= numberOrFn(el.value(), 0.0);
            }
        }
    }
    for (int i = 0; i < nIt; ++i) {
        A[i][nRec + i] = 1.0;
        const std::string& itId = items[i];
        bool isTarget = targetSet.count(itId) > 0;
        if (isTarget) c[nRec + i] = 1e6; // forbid external supply of targets
        else if (options.suppliedItems.count(itId)) c[nRec + i] = 0.0;
        else if (rawItems.count(itId) && options.surface == Surface::Planet && dp.isOffworldItem(itId)) c[nRec + i] = kOffworldCost;
        else if (rawItems.count(itId) || itemDepth[itId] >= options.maxDepth) c[nRec + i] = kRawCost;
        else if (hasUsableRecipe.count(itId)) c[nRec + i] = 1e6;
        else c[nRec + i] = kNoRecipeCost;
    }

    LpResult lp = solveLpMinGe(A, b, c);
    if (!lp.feasible || !lp.bounded) return false;
    for (const auto& t : targetSet)
        if (lp.x[nRec + itemIdx[t]] >= 1e-6) return false;

    std::vector<int> active;
    for (int rj = 0; rj < nRec; ++rj)
        if (lp.x[rj] > 1e-7) active.push_back(rj);

    std::vector<std::string> primaryItem(active.size());
    for (size_t k = 0; k < active.size(); ++k) {
        int rj = active[k];
        double bestY = -1.0;
        for (int i = 0; i < nIt; ++i) {
            if (A[i][rj] <= 1e-9) continue;
            if (targetSet.count(items[i])) { primaryItem[k] = items[i]; break; }
            if (A[i][rj] > bestY) { bestY = A[i][rj]; primaryItem[k] = items[i]; }
        }
    }
    const int mAct = static_cast<int>(active.size());
    std::vector<std::vector<int>> adj(mAct);
    std::vector<int> indeg(mAct, 0);
    for (int u = 0; u < mAct; ++u) {
        for (int v = 0; v < mAct; ++v) {
            if (u == v) continue;
            bool feeds = false;
            for (int i = 0; i < nIt && !feeds; ++i)
                if (A[i][active[u]] > 1e-9 && A[i][active[v]] < -1e-9) feeds = true;
            if (feeds) { adj[u].push_back(v); ++indeg[v]; }
        }
    }
    std::queue<int> q;
    for (int u = 0; u < mAct; ++u) if (indeg[u] == 0) q.push(u);
    std::vector<int> order;
    std::vector<char> placed(mAct, 0);
    while (static_cast<int>(order.size()) < mAct) {
        if (q.empty()) {
            int pick = -1;
            for (int u = 0; u < mAct; ++u)
                if (!placed[u] && (pick < 0 || indeg[u] < indeg[pick])) pick = u;
            q.push(pick);
        }
        int u = q.front(); q.pop();
        if (placed[u]) continue;
        placed[u] = 1;
        order.push_back(u);
        for (int v : adj[u])
            if (!placed[v] && --indeg[v] == 0) q.push(v);
    }

    for (int u : order) {
        int rj = active[u];
        const std::string& rid = recipeList[rj];
        const std::string& item = primaryItem[u];
        if (item.empty()) continue;
        const json& recipe = recipes.at(rid);
        ProductionStage stage;
        stage.itemId = item;
        stage.recipeId = rid;
        stage.targetRate = lp.x[rj] * A[itemIdx[item]][rj];
        stage.availableRecipes = dp.getRecipesForItem(item, options.includeHiddenRecipes);
        if (std::find(stage.availableRecipes.begin(), stage.availableRecipes.end(), rid) == stage.availableRecipes.end())
            stage.availableRecipes.insert(stage.availableRecipes.begin(), rid);
        for (const auto& id : dp.getProducersForRecipe(rid))
            if (dp.machineUsableOn(id, options.surface)) stage.availableMachines.push_back(id);
        stage.machineId = recMach[rj];
        stage.modules = recMods[rj];
        stage.speedMultiplier = recSpeedMult[rj];
        stage.productivityBonus = recProd[rj];
        double time = numberOrFn(recipe.value("time", json(0.5)), 0.5);
        double speed = machineSpeedFn(rid, options);
        stage.machinesExact = (speed > 0 && time > 0) ? (lp.x[rj] * time / (speed * stage.speedMultiplier)) : 0.0;
        plan.choices[item] = rid;
        plan.totalMachinesExact += stage.machinesExact;
        plan.totalMachines += static_cast<int>(std::ceil(stage.machinesExact - 1e-9));
        plan.stages.push_back(std::move(stage));
    }
    for (int i = 0; i < nIt; ++i) {
        double sup = lp.x[nRec + i];
        if (sup <= 1e-7) continue;
        const std::string& itId = items[i];
        InputReason rsn = options.suppliedItems.count(itId) ? InputReason::Supplied
                        : rawItems.count(itId)            ? InputReason::Raw
                        : itemDepth[itId] >= options.maxDepth ? InputReason::DepthLimit
                                                              : InputReason::NoRecipe;
        plan.inputs.push_back({itId, sup, rsn});
    }
    std::sort(plan.inputs.begin(), plan.inputs.end(), [](const PlanInput& a, const PlanInput& b) { return a.rate > b.rate; });
    plan.valid = !plan.stages.empty();
    return plan.valid;
}
} // namespace

ProductionPlan DataProcessor::planProductionMultiImpl(const std::vector<std::pair<std::string, double>>& targets, const PlannerOptions& options) const {
    if (targets.empty()) {
        ProductionPlan p;
        p.error = "No target items specified.";
        return p;
    }
    if (targets.size() == 1)
        return planProduction(targets[0].first, targets[0].second, options);

    ProductionPlan plan;
    plan.targetItem = targets[0].first;
    plan.targetRate = targets[0].second;
    for (const auto& kv : targets) {
        if (m_rawItems.count(kv.first)) {
            plan.error = getItemName(kv.first) + " is a raw resource; nothing to build.";
            return plan;
        }
    }

    auto machSpd = [&](const std::string& r, const PlannerOptions& o) { return machineSpeedFor(r, o); };
    auto machId  = [&](const std::string& r, const PlannerOptions& o) { return machineFor(r, o); };
    auto bonusFn = [&](const std::string& m, const StageModules& s, double& spd, double& prod, const std::string& rid) {
        computeModuleBonuses(m, s, spd, prod, rid);
    };
    auto numFn   = [](const json& v, double d) { return numberOr(v, d); };

    if (runLpPlanner(*this, targets, options, plan, m_recipes, m_rawItems, machSpd, machId, bonusFn, numFn))
        return plan;

    // Fallback: merge individual single-target plans by (itemId, recipeId)
    std::unordered_map<std::string, size_t> stageIdx;
    std::unordered_map<std::string, size_t> inputIdx;
    for (const auto& kv : targets) {
        ProductionPlan sub = planProduction(kv.first, kv.second, options);
        if (!sub.valid) {
            plan.error = sub.error;
            return plan;
        }
        for (const auto& st : sub.stages) {
            std::string key = st.itemId + "|" + st.recipeId;
            auto it = stageIdx.find(key);
            if (it == stageIdx.end()) {
                stageIdx[key] = plan.stages.size();
                plan.stages.push_back(st);
                plan.choices[st.itemId] = st.recipeId;
            } else {
                auto& dst = plan.stages[it->second];
                dst.targetRate += st.targetRate;
                dst.machinesExact += st.machinesExact;
            }
        }
        for (const auto& in : sub.inputs) {
            auto it = inputIdx.find(in.itemId);
            if (it == inputIdx.end()) {
                inputIdx[in.itemId] = plan.inputs.size();
                plan.inputs.push_back(in);
            } else {
                plan.inputs[it->second].rate += in.rate;
            }
        }
    }
    plan.totalMachines = 0;
    plan.totalMachinesExact = 0.0;
    for (const auto& st : plan.stages) {
        plan.totalMachinesExact += st.machinesExact;
        plan.totalMachines += static_cast<int>(std::ceil(st.machinesExact - 1e-9));
    }
    std::sort(plan.inputs.begin(), plan.inputs.end(), [](const PlanInput& a, const PlanInput& b) { return a.rate > b.rate; });
    plan.valid = !plan.stages.empty();
    return plan;
}

template <class F> ProductionPlan DataProcessor::withSuppliedFuel(const PlannerOptions& options, F plan) const {
    if (m_burnerFuel.empty() || options.suppliedItems.count(m_burnerFuel)) return plan(options);
    PlannerOptions fed = options;
    fed.suppliedItems.insert(m_burnerFuel);
    ProductionPlan p = plan(fed);
    for (const auto& st : p.stages) {
        auto it = m_recipesBase.find(st.recipeId);
        if (st.itemId != m_burnerFuel && it != m_recipesBase.end() && touchesItem(it->second, "in", m_burnerFuel)) return plan(options);
    }
    return p;
}

ProductionPlan DataProcessor::planProduction(const std::string& targetItem, double rate, const PlannerOptions& options) const {
    return withSuppliedFuel(options, [&](const PlannerOptions& o) { return planProductionImpl(targetItem, rate, o); });
}

ProductionPlan DataProcessor::planProductionMulti(const std::vector<std::pair<std::string, double>>& targets, const PlannerOptions& options) const {
    return withSuppliedFuel(options, [&](const PlannerOptions& o) { return planProductionMultiImpl(targets, o); });
}

ProductionPlan DataProcessor::planProductionImpl(const std::string& targetItem, double rate, const PlannerOptions& options) const {
    ProductionPlan plan;
    plan.targetItem = targetItem;
    plan.targetRate = rate;

    if (m_rawItems.count(targetItem)) {
        plan.error = getItemName(targetItem) + " is a raw resource; nothing to build.";
        return plan;
    }

    // Optional Two-Phase Simplex LP solver: balances multi-output by-products
    // (e.g. oil cracking) and recipe cycles without breaking them into external inputs.
    if (options.useLpSolver) {
        auto machSpd = [&](const std::string& r, const PlannerOptions& o) { return machineSpeedFor(r, o); };
        auto machId  = [&](const std::string& r, const PlannerOptions& o) { return machineFor(r, o); };
        auto bonusFn = [&](const std::string& m, const StageModules& s, double& spd, double& prod, const std::string& rid) {
            computeModuleBonuses(m, s, spd, prod, rid);
        };
        auto numFn   = [](const json& v, double d) { return numberOr(v, d); };
        if (runLpPlanner(*this, {{targetItem, rate}}, options, plan, m_recipes, m_rawItems, machSpd, machId, bonusFn, numFn))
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
    std::unordered_map<std::string, StageModules> resolvedModules;
    demand[targetItem] = rate;
    const double beltCap = options.maxBeltSpeed > 0.0 ? options.maxBeltSpeed : 45.0;
    for (auto it = postOrder.rbegin(); it != postOrder.rend(); ++it) {
        const std::string& item = *it;
        const Node& n = nodes.at(item);
        if (!n.produced) continue;
        const json& recipe = m_recipes.at(n.recipe);
        std::string machId = machineFor(n.recipe, options);
        double speedMult = 1.0, prodBonus = 0.0;
        StageModules sm = resolveStageModules(*this, n.recipe, machId, options);
        computeModuleBonuses(machId, sm, speedMult, prodBonus, n.recipe);

        // AutoShortfall: deploy modules into individual machines when this stage
        // would otherwise cause a belt/throughput shortfall or need an extra machine
        // just to cover a small fractional quota.
        if (options.machineModuleMode == MachineModuleMode::AutoShortfall && sm.modules.empty()) {
            MachineInfo mi;
            if (getMachineInfo(machId, mi) && mi.moduleSlots > 0) {
                double yield = netYield(recipe, item);
                double baseCrafts = yield > 0 ? demand[item] / (yield * (1.0 + prodBonus)) : 0.0;
                double time = numberOr(recipe.value("time", json(0.5)), 0.5);
                double baseMachines = (mi.speed > 0 && time > 0) ? baseCrafts * time / (mi.speed * speedMult) : 0.0;

                bool beltPressure = (item.rfind("fluid-", 0) != 0 && demand[item] > beltCap * 0.5 + 1e-9);
                if (!beltPressure && recipe.contains("in") && recipe["in"].is_object()) {
                    for (auto el = recipe["in"].begin(); el != recipe["in"].end(); ++el) {
                        if (el.key().rfind("fluid-", 0) == 0) continue;
                        double consumed = numberOr(el.value(), 0.0);
                        if (touchesItem(recipe, "out", el.key())) consumed -= numberOr(recipe["out"][el.key()], 0.0);
                        if (consumed > 0 && baseCrafts * consumed > beltCap + 1e-9) { beltPressure = true; break; }
                    }
                }

                std::string mId = options.defaultMachineModule.empty() ? "item-speed-module-3" : options.defaultMachineModule;
                ModuleInfo chosen;
                bool hasChosen = getModuleInfo(mId, chosen);
                std::string spdId = matchingSpeedModule(*this, mId);
                ModuleInfo spdMod;
                bool hasSpd = !spdId.empty() && getModuleInfo(spdId, spdMod) && spdMod.speed > 0.0;
                if (beltPressure && hasChosen && chosen.productivity > 0.0 && recipeAllowsProductivity(n.recipe)) {
                    if (!sm.beacon.empty()) {
                        sm.modules = {{chosen.id, mi.moduleSlots}};
                    } else if (hasSpd) {
                        // Without beacons, mix prod + speed so net output/machine >= 1.0x (never inflates machine count).
                        for (int p = mi.moduleSlots; p >= 1; --p) {
                            int s = mi.moduleSlots - p;
                            StageModules trial = sm;
                            trial.modules.push_back({chosen.id, p});
                            if (s > 0) trial.modules.push_back({spdMod.id, s});
                            double tSpd = 1.0, tProd = 0.0;
                            computeModuleBonuses(machId, trial, tSpd, tProd, n.recipe);
                            if (tSpd * (1.0 + tProd) >= 1.0 - 1e-6) {
                                sm.modules = std::move(trial.modules);
                                break;
                            }
                        }
                        if (sm.modules.empty()) sm.modules = {{spdMod.id, mi.moduleSlots}};
                    } else {
                        sm.modules = {{chosen.id, mi.moduleSlots}};
                    }
                } else {
                    // Quota shortfall: if deploying speed modules lets floor(baseMachines)
                    // meet the exact quota (or relieves high output rate), deploy the minimum count.
                    int floorM = static_cast<int>(std::floor(baseMachines + 1e-9));
                    if (hasSpd) {
                        if (beltPressure) {
                            sm.modules = {{spdMod.id, mi.moduleSlots}};
                        } else if (floorM >= 1 && baseMachines - floorM > 1e-4) {
                            for (int cnt = 1; cnt <= mi.moduleSlots; ++cnt) {
                                StageModules trial = sm;
                                trial.modules = {{spdMod.id, cnt}};
                                double tSpd = 1.0, tProd = 0.0;
                                computeModuleBonuses(machId, trial, tSpd, tProd, n.recipe);
                                double mNeed = baseCrafts * time / (mi.speed * tSpd);
                                if (mNeed <= floorM + 1e-6) {
                                    sm.modules = {{spdMod.id, cnt}};
                                    break;
                                }
                            }
                        }
                    }
                }
                if (!sm.modules.empty()) computeModuleBonuses(machId, sm, speedMult, prodBonus, n.recipe);
            }
        }

        resolvedModules[n.recipe] = sm;
        double crafts = demand[item] / (netYield(recipe, item) * (1.0 + prodBonus));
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
        if (selfFed(recipe, item)) {
            // The layouts loop a solid product back into the machine that made it.
            if (item.rfind("item-", 0) == 0 && recipe["in"][item].is_number()) {
                char amount[32];
                snprintf(amount, sizeof(amount), "%g", recipe["in"][item].get<double>());
                plan.warnings.push_back(getItemName(item) + ": its recipe needs " + getItemName(item) + " itself; put " + amount +
                                        " by hand into each machine running \"" + getRecipeName(n.recipe) + "\" once to start it");
            } else {
                plan.warnings.push_back(getItemName(item) + ": the chosen recipe needs some " + getItemName(item) +
                                        " to run; put a few in each machine by hand and loop its output back");
            }
        }
        if (m_fluidPorts.contains("recipes") && m_fluidPorts["recipes"].contains(n.recipe)) {
            const json& fr = m_fluidPorts["recipes"][n.recipe];
            const double boiled = boilerSteamTemperature();
            if (fr.contains("temps") && fr["temps"].contains("steam") && fr["temps"]["steam"].is_array() && boiled > 0.0 &&
                fr["temps"]["steam"][0].is_number() && fr["temps"]["steam"][0].get<double>() >= boiled &&
                nodes.count("fluid-steam") && nodes.at("fluid-steam").produced)
                plan.warnings.push_back(getRecipeName(n.recipe) + " needs steam above " + std::to_string(int(fr["temps"]["steam"][0].get<double>())) +
                                        " °C; base boilers make " + std::to_string(int(boiled)) + " °C: pick a hotter steam recipe");
        }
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
        auto rmit = resolvedModules.find(n.recipe);
        stage.modules = rmit != resolvedModules.end() ? rmit->second : resolveStageModules(*this, n.recipe, stage.machineId, options);
        computeModuleBonuses(stage.machineId, stage.modules, stage.speedMultiplier, stage.productivityBonus, n.recipe);

        double speed = machineSpeedFor(n.recipe, options);
        double time = numberOr(recipe.value("time", json(0.5)), 0.5);
        double perMachine = (netYield(recipe, item) * (1.0 + stage.productivityBonus) / time) * speed * stage.speedMultiplier;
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

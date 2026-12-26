#pragma once

#include <string>
#include <vector>
#include <atomic>
#include <future>
#include <map>
#include <tuple>
#include <array>
#include <unordered_map>
#include <unordered_set>
#include <set>
#include <functional>
#include <nlohmann/json.hpp>

struct IconCoords {
    int x = 0;
    int y = 0;
};

// Factorio 2.0 uses a 16-way direction scheme (1.x used 8-way: E=2, S=4, W=6).
namespace Direction {
    constexpr int North = 0;
    constexpr int East  = 4;
    constexpr int South = 8;
    constexpr int West  = 12;
}

// Blueprint "version": four 16-bit fields major.minor.patch.dev packed into
// one 64-bit integer. Matches the 2.0.77 data.json, so the game reads the
// directions above as 2.0 values rather than migrating them from 1.x.
constexpr long long kBlueprintVersion =
    (2LL << 48) | (0LL << 32) | (77LL << 16) | 0LL;

struct BlueprintEntity {
    int entity_number;
    std::string name;
    double x;
    double y;
    int direction = 0; // A Direction:: value (Factorio 2.0 16-way scheme)
    bool mirror = false; // flipped (Factorio 2.0): fluid connections x -> -x before the rotation
    std::string recipe; // For assemblers
    std::string undergroundType; // "input" / "output" for underground belts
    int bar = -1; // containers: index of the first locked slot (-1 = no limit)

    // Display panels (input labels): shown text and icon signal
    std::string text;
    std::string iconName;
    std::string iconType; // "item" or "fluid"
    std::string station;  // train stop name
    
    // For adjustable inserters
    double pickup_x = 0;
    double pickup_y = 0;
    
    // For combinators
    struct Filter {
        std::string name;
        int count;
        int index;
    };
    std::vector<Filter> filters;
    // Inserters: the only item it moves, or (blacklist) the one it leaves alone.
    std::string itemFilter;
    bool filterBlacklist = false;
    // Splitters: "left" or "right" as seen along the belt; the filtered item leaves on
    // the output priority's side, everything else on the other.
    std::string inputPriority, outputPriority, splitterFilter;
    
    // Module / item requests (blueprint name -> count)
    std::vector<std::pair<std::string, int>> items;

    std::string control;  // circuit settings, as the blueprint's "control_behavior" JSON
    int stackSize = 0;    // inserters: items per swing (0 = no override)

    // For UI Rendering
    std::vector<std::string> beltIngredients;
    std::vector<IconCoords> beltIcons;
};

struct ModuleInfo {
    std::string id;
    std::string blueprintName;
    double speed = 0.0;
    double productivity = 0.0;
    double consumption = 0.0;
    double pollution = 0.0;
};

struct BeaconInfo {
    std::string id;
    std::string blueprintName;
    double effectivity = 0.5;
    int moduleSlots = 2;
    int range = 3;
    int width = 3;
    int height = 3;
    std::vector<double> profile;
};

struct StageModules {
    std::vector<std::pair<std::string, int>> modules;       // module item id -> count
    std::string beacon;                                     // beacon item id ("" = none)
    double beaconCount = 0.0;                               // beacons affecting each machine
    std::vector<std::pair<std::string, int>> beaconModules; // module item id -> count per beacon
};

// Represents a parsed machine from data.json
struct MachineInfo {
    std::string id;
    std::string blueprintName; // Stripped "item-" or "entity-"
    std::string category;
    double speed = 1.0;
    double width = 3.0;
    double height = 3.0;
    int moduleSlots = 0;
    std::string entityType; // prototype type, e.g. "assembling-machine", "furnace"
    std::string energyType; // "burner" (burns fuel), "electric", or empty (heat, void, unknown)
    double usageKW = 0.0;   // energy use at full speed
    std::vector<std::string> fuelCategories; // burner: what it burns
    IconCoords iconCoords;
};

// Where the line is built (Space Exploration). Machines and recipes are
// limited to what can be placed there; see DataProcessor::canPlaceOn.
enum class Surface {
    Planet, // planet or moon ground (Nauvis-like)
    Space   // orbit / asteroid field, on space platform scaffolding
};

struct ProductionStage {
    std::string itemId;
    std::string recipeId;
    double targetRate = 0.0;
    std::vector<std::string> availableRecipes;
    std::vector<std::string> availableMachines;
    std::string machineId;      // machine the planner costed this stage with
    double machinesExact = 0.0; // fractional machine count at targetRate
    StageModules modules;       // modules & beacon applied to this stage
    double speedMultiplier = 1.0;
    double productivityBonus = 0.0;
};

// ---------------------------------------------------------------------------
// Production planning
//
// The recipe data is an AND/OR graph: an item is made by ONE of its recipes
// (or supplied from outside), and a recipe needs ALL of its ingredients. A
// production line is one complete set of choices, i.e. one tree. The planner
// finds the cheapest tree (fewest machines), and lists alternative trees that
// differ from the current one by a single recipe choice.
// ---------------------------------------------------------------------------

// Why an item is an input to the line instead of being produced in it.
enum class InputReason {
    Raw,        // mined / pumped resource
    Supplied,   // the user marked it as supplied from outside
    DepthLimit, // below the max depth
    NoRecipe,   // nothing in the data can produce it (with current filters)
    Cycle,      // the chosen recipes loop back to this item
    OtherSurface // only machines that cannot be placed on this surface make it
};

struct PlanInput {
    std::string itemId;
    double rate = 0.0;
    InputReason reason = InputReason::Raw;
};

enum class MachineModuleMode {
    Off = 0,
    AutoShortfall = 1, // deploy modules into machines to fix throughput/quota shortfalls
    Always = 2,        // deploy modules into all eligible machines
    SmartProdSpeed = 3 // Productivity in eligible stages + Speed elsewhere (and with beacons)
};

struct PlannerOptions {
    // Machine to prefer when a recipe allows it (blueprint name, e.g. "assembling-machine-3").
    std::string preferredMachine;
    int maxDepth = 8;
    // Also offer by-product-only, recycling, crushing, matter and barrel recipes.
    bool includeHiddenRecipes = false;
    // Forced recipe choices (item id -> recipe id), e.g. picked by the user.
    std::unordered_map<std::string, std::string> recipeChoices;
    // Machine overrides (recipe id -> machine id).
    std::unordered_map<std::string, std::string> machineChoices;
    // Items the user supplies from outside (bus, train stop, ...).
    std::unordered_set<std::string> suppliedItems;
    // Per-recipe modules and beacons (recipe id -> StageModules).
    std::unordered_map<std::string, StageModules> stageModules;
    bool useBeacons = false;
    std::string defaultBeacon;
    std::string defaultBeaconModule;
    MachineModuleMode machineModuleMode = MachineModuleMode::Off;
    std::string defaultMachineModule;
    double maxBeltSpeed = 0.0; // >0: belt capacity cap (for auto-module shortfall detection)
    bool useLpSolver = false;  // use Two-Phase Simplex LP solver to balance cycles and by-products
    Surface surface = Surface::Planet;
};

struct ProductionPlan {
    bool valid = false;
    std::string error;
    std::string targetItem;
    double targetRate = 0.0;
    std::vector<ProductionStage> stages; // producers first (ore side -> target)
    std::vector<PlanInput> inputs;
    std::unordered_map<std::string, std::string> choices; // item -> recipe actually used
    double totalMachinesExact = 0.0;
    int totalMachines = 0; // sum of per-stage ceil()
    std::vector<std::string> warnings; // surface notes: inputs that must come from another surface
};

// A tree that differs from the current plan by one recipe choice.
struct PlanAlternative {
    std::string itemId;
    std::string recipeId;
    int totalMachines = 0;
    int stageCount = 0;
    int inputCount = 0;
};

struct StageLayoutInfo {
    MachineInfo machine;
    int machinesNeeded = 0;
};

// Represents parsed layout info returned to the UI
// Above this many machines in one layout, generateBlueprint refuses and sets
// LayoutInfo::error instead (layouts grow to millions of entities otherwise).
constexpr int kMaxLayoutMachines = 2000;

// One item's belt path in the layout: from its source tile to the top tile of
// every input belt that consumes it. Used for checks and tests.
struct LayoutConnection {
    std::string itemId;
    bool external = false; // raw / supplied: fed by the player at the left edge
    std::pair<int, int> from;
    std::vector<std::pair<int, int>> to;
    bool byproduct = false; // unused solid by-products, all on one belt that leaves the layout
    bool returned = false;  // an ingredient the recipe hands back, on its way to the input belt
};

// Two items merged onto one belt, one per lane (side-loaded at `tile`).
struct LayoutMerge {
    std::pair<int, int> tile;
    std::string itemA, itemB;
};

// Fold (GlobalSettings::squareFold): a belt or pipe end where a strip hands an
// item to a later strip. Exports: the first tile past the row's end (the row
// arrives moving East). Imports: the tile left of the row's first tile, which
// the transfer must enter moving East.
struct LayoutPort {
    std::string item;
    bool fluid = false;
    bool import = false;
    int x = 0, y = 0;
    std::string belt, underground; // the row's belt tier (belts)
    bool down = false;             // the exit is on the bottom edge, not the right one
    double rate = 0.0;             // fluid and by-product exits: items/s that must leave
    bool byproduct = false;        // a belt of mixed by-products; item is one of them
    double left = 0.0, right = 0.0; // belt exits: items/s on each lane as it leaves, both 0 when unknown
};

// Fold: what one strip receives from earlier strips and hands to later ones.
struct StripIO {
    std::unordered_set<std::string> imports, exports;
    bool bottom = true; // the lowest strip: raw inputs may enter from below
    std::unordered_set<std::string> sharedByProducts; // the whole line's DataProcessor::sharedFluidByProducts
    // Imports top to bottom as the strip above exports them: rows in the same
    // order let the transfers run side by side without crossing.
    std::vector<std::string> importOrder;
    // Items/s an export belt must carry beyond the strip's own output: one part of a
    // stage split by machine count leaves on the belt the other parts merge onto.
    std::unordered_map<std::string, double> exportRate;
    // Mode 5: not a strip but a whole line (or macro) whose exports leave on one belt at
    // the right edge; unflared fluid exits are listed in LayoutInfo::ports as well.
    bool wholeLine = false;
};

// Train stations (GlobalSettings::trainStations): one wagon group per input
// (unloading) or product exit (loading) and the belt or pipe it is routed to.
struct StationFeed {
    std::string item;
    bool fluid = false;
    bool loading = false;
    double rate = 0.0;
    std::pair<int, int> from, to; // unloading: collector start -> row entry; loading: line exit -> loading belt end
    std::vector<std::array<int, 4>> wagons; // tile x, y, w, h per wagon
};

struct LayoutInfo {
    std::string error; // Non-empty when no layout was generated
    std::string blueprintString;
    std::vector<StageLayoutInfo> stages;
    std::vector<BlueprintEntity> entities;
    std::vector<std::string> warnings; // things the layout could not connect
    std::vector<LayoutConnection> connections;
    std::vector<LayoutMerge> merges;
    std::vector<std::string> unpipedRecipes; // stages whose fluids were left for the player
    int overlaps = 0; // tiles claimed twice (should always be 0)
    std::vector<std::array<int, 4>> footprints; // per entity: tile x, y, w, h
    std::vector<LayoutPort> ports;               // fold strips and mode 5 only
    std::vector<std::array<int, 4>> stageSpans;  // per block, left to right: stage index, zone x0, x1, height
    std::vector<StationFeed> stationFeeds;       // train stations only
    std::vector<std::string> products;           // stage items no other stage uses (what the line delivers)
    std::unordered_map<std::string, StageModules> stageModules; // recipe id -> modules & beacon (for finishLayout)
    std::vector<std::array<int, 4>> circuitWires; // entity index, connector, entity index, connector (power plants)
    std::set<std::pair<int, int>> waterTiles; // where offshore pumps need water: no poles there
    int poleMargin = 0; // rows around the layout that poles may use before they go anywhere
    std::vector<std::string> poweredEntities; // entity names that need a pole besides the known consumers (power plants)
    std::string layoutBadge; // optional status badge (e.g. Mode 4 "2D Synthesized" vs "Dense fallback")
    bool layoutFallback = false;
    double estimatedPowerMW = 0.0; // estimated total electric demand (or output for power plants) in MW
    int tileW = 0, tileH = 0;      // when > 0, emit Factorio 2.0 relative snap-to-grid for tileable blueprints
};

enum class PowerPlantType {
    SteamBoilers = 0, // Boiler + Steam Engine (1:2)
    Nuclear2xN   = 1, // 2xN Nuclear Reactor + Heat Exchangers + Steam Turbines
    SolarAccum      = 2, // Solar Panels + Accumulators (~25:21)
    GasPower        = 3, // Krastorio2 Gas Power Stations (if available)
    Best = 5, // whichever of the others needs the least room
    BiomethanolLoop = 4  // Self-sustaining Water + Air -> Wood/Oxygen/Steam -> Biomethanol -> Gas Power
};

struct GlobalSettings {
    std::string defaultBelt;
    std::string maxBelt;     // highest researched belt tier ("" = uncapped)
    std::string defaultInserter;
    std::string defaultAssembler;
    std::string defaultPole; // electric pole placed for power coverage
    int inserterResearch = 0; // inserter capacity bonus research done (0-7): items per swing
    int layoutMode = 1;      // 0 spacious, 1 compact, 2 dense (mirrored pairs), 3 dual-sided, 4 synthesizer (2D place & route), 5 human (tileable)
    double dutyCap = 1.0;    // max planned machine duty cycle (e.g. 0.96 in Mode 5 for backpressure headroom)
    int maxColumnHeight = 0; // layout: max machine column height in tiles (0 = pick the most compact)
    bool squareFold = false; // layout: cut long lines into strips stacked into a near-square block
    bool trainStations = false; // add an unloading station for the inputs and a loading one for the product
    bool useBeacons = false; // place beacons beside machine columns
    std::string defaultBeacon;       // beacon item id (e.g. "item-beacon")
    std::string defaultBeaconModule; // module item id for beacons (e.g. "item-speed-module-3")
    Surface surface = Surface::Planet; // space: space belts and pipes, scaffolding tiles under the layout
    std::set<std::string> noStack; // internal: stages the layout must not stack (their bus rows conflict)
    int rotation = 0;        // 0=0°, 1=90° CW, 2=180°, 3=270° CW
    int synthSeedOffset = 0; // Mode 4 re-roll seed offset
    double synthTimeBudget = 12.0; // Mode 4 search effort, in seconds of a typical PC (counted as router steps)
    int synthMaxAttempts = 3;      // Mode 4 max SA/routing attempts
    int synthInsPerItem = 1;      // inserters a machine may use for one item (the optimize search tries 1 to 3)
    bool synthCells = true;       // chain producers and consumers that hand items over directly
    int synthPad = 0;             // >0: free tiles between machines, for the optimize search's loose attempts
    int plantModuleLevel = 2;      // power plants: best module level to plan with (0 = none)
    bool plantBeacons = true;      // power plants: may use beacons
    bool synthKeepBest = false;    // true: search up to synthMaxAttempts within budget and keep smallest area
};

class DataProcessor {
public:
    DataProcessor() = default;
    
    // Load data from JSON and build internal maps
    bool loadData(const std::string& filePath);
    // The folder holding data.json (and fluid-ports.json, icons.png), with a
    // trailing slash: $FBPG_DATA_DIR, else game-json/ next to `start` (the
    // exe's folder) or one of its parents, else in the working directory.
    // Empty when none has data.json.
    static std::string findDataDir(const std::string& start);
    
    // ---- Planning (ProductionPlanner.cpp) ----
    // Items that at least one usable recipe can produce, sorted by display name.
    std::vector<std::string> getTargetItems() const;
    std::string getItemName(const std::string& itemId) const;
    std::string getRecipeName(const std::string& recipeId) const;
    bool getItemIcon(const std::string& itemId, IconCoords& out) const; // pixel position of its 64 px sprite
    // Recipes that make the item (net positive output), visible ones first.
    std::vector<std::string> getRecipesForItem(const std::string& itemId, bool includeHidden) const;
    bool isRawItem(const std::string& itemId) const { return m_rawItems.count(itemId) > 0; }
    // Mined only from resources that do not generate on Nauvis (methane ice,
    // vulcanite, other planets' core fragments; fluid-ports.json "offworld_items").
    bool isOffworldItem(const std::string& itemId) const { return m_offworldItems.count(itemId) > 0; }
    // Machine a recipe would use on the surface: the preferred one if allowed, else the
    // fastest usable producer; "" if no producer can be placed there.
    std::string defaultMachineFor(const std::string& recipeId, const std::string& preferredMachine,
                                  Surface surface = Surface::Planet) const;
    // Space Exploration placement rules for an entity (blueprint name).
    bool canPlaceOn(const std::string& entityName, Surface surface) const;
    // A machine id (data.json) the planner may pick on the surface.
    bool machineUsableOn(const std::string& machineId, Surface surface) const;

    ProductionPlan planProduction(const std::string& targetItem, double rate, const PlannerOptions& options) const;
    ProductionPlan planProductionMulti(const std::vector<std::pair<std::string, double>>& targets, const PlannerOptions& options) const;
private:
    ProductionPlan planProductionImpl(const std::string& targetItem, double rate, const PlannerOptions& options) const;
    ProductionPlan planProductionMultiImpl(const std::vector<std::pair<std::string, double>>& targets, const PlannerOptions& options) const;
    // Burner fuel comes from outside the line (the player's fuel belt) unless the
    // line makes it anyway: plan with it supplied, and again without if a stage
    // uses it as a real ingredient.
    template <class F> ProductionPlan withSuppliedFuel(const PlannerOptions& options, F plan) const;
public:
    // Single-choice variations of `current`, cheapest first.
    // Safe to call from a worker thread; stops early when shouldStop() returns true.
    std::vector<PlanAlternative> findAlternatives(const ProductionPlan& current, const PlannerOptions& options, int maxResults,
                                                  const std::function<bool()>& shouldStop = {}) const;

    // Calculate required machines and generate layout using column strategy
    LayoutInfo generateBlueprint(const std::vector<ProductionStage>& stages, const std::unordered_map<std::string, std::string>& machineSelections, const GlobalSettings& settings) const;
    // Bundle multiple encoded ("0eN...") blueprints into a Factorio 2.0 Blueprint Book string.
    std::string encodeBlueprintBook(const std::vector<std::pair<std::string, std::string>>& entries,
                                    const std::string& bookLabel = "FBPG Blueprint Book") const;
    
    // Return a list of all recipe IDs
    std::vector<std::string> getAllRecipeIds() const;
    
    std::vector<std::string> getAvailableBelts() const { return m_availableBelts; }
    std::vector<std::string> getAvailableInserters() const { return m_availableInserters; }
    std::vector<std::string> getAvailablePoles() const; // from fluid-ports.json
    std::vector<std::string> getAvailableAssemblers() const { return m_availableAssemblers; }
    std::vector<std::string> getAvailableBeacons() const { return m_availableBeacons; }
    std::vector<std::string> getAvailableModules() const { return m_availableModules; }

    LayoutInfo generatePowerPlant(PowerPlantType type, double targetMW, const GlobalSettings& settings) const;
    // The smallest plant that reaches the target; false with info.error without one (PowerPlantSearch.cpp).
    bool bestNuclear(LayoutInfo& info, double targetMW, const GlobalSettings& settings) const;
    bool bestBiomethanol(LayoutInfo& info, double targetMW, const GlobalSettings& settings) const;
    double itemNumber(const std::string& itemId, const char* group, const char* field, double fallback) const;
    bool hasItem(const std::string& itemId) const;

    // Get producers for a given recipe
    std::vector<std::string> getProducersForRecipe(const std::string& recipeId) const;

    // Get the machine, beacon, or module info
    bool getMachineInfo(const std::string& machineId, MachineInfo& outInfo) const;
    bool getBeaconInfo(const std::string& beaconId, BeaconInfo& outInfo) const;
    bool getModuleInfo(const std::string& moduleId, ModuleInfo& outInfo) const;
    bool recipeAllowsProductivity(const std::string& recipeId) const;
    double getBeltSpeed(const std::string& beltName) const;
    // Prototype-driven pump and loader lookups (from fluid-ports.json).
    bool isPumpEntity(const std::string& entityName) const;
    double pumpRateOf(const std::string& entityName) const;
    std::string selectPumpForRate(double rate, bool requireCapacity = false) const;
    std::string loaderForBelt(const std::string& beltName) const;
    std::string spaceBeltName() const;
    std::string spaceScaffoldName() const;
    void computeModuleBonuses(const std::string& machineId, const StageModules& mods,
                              double& outSpeedMult, double& outProdBonus,
                              const std::string& recipeId = "") const;

    // Raw data.json and fluid-ports.json (LoadAnalysis reads them as validate_layout.py does).
    const nlohmann::json& gameData() const { return m_data; }
    // Recipes as planned: data.json's, with burner fuel added (setBurnerFuel).
    const std::unordered_map<std::string, nlohmann::json>& recipeData() const { return m_recipes; }
    const nlohmann::json& fluidPortData() const { return m_fluidPorts; }
    // Whether a machine's fluid connection [x, y, direction] passes fluid on to the box's
    // other connections. Recipe boxes join prototype boxes, so this looks up the prototype.
    bool connPassesThrough(const std::string& machine, const nlohmann::json& conn) const {
        if (!m_fluidPorts.contains("machines") || !m_fluidPorts["machines"].contains(machine)) return false;
        for (const auto& b : m_fluidPorts["machines"][machine]["boxes"])
            for (const auto& c : b["conns"])
                if (c == conn) return b.value("through", false);
        return false;
    }
    // Fuel for burner machines (base boilers): a recipe only burner machines can run
    // (heat-powered ones aside) gets the fuel it burns per craft as an ingredient,
    // so planning and layouts feed it like any input. Default: solid fuel.
    bool setBurnerFuel(const std::string& fuelItemId);
    const std::string& burnerFuel() const { return m_burnerFuel; }
    bool isHeatPowered(const std::string& machineId) const;
    // Recipes the planner weighs for an item: the user's forced choice, else all of
    // them, except steam, which comes from the base (burner) boiler where one can boil it.
    std::vector<std::string> plannedRecipesFor(const std::string& itemId, const PlannerOptions& options) const;
    double boilerSteamTemperature() const; // the base boiler's steam (165 °C), 0 if unknown
    std::vector<std::string> fuelItems() const; // items with a fuel value, by name

    // Tiles outside a machine where a pipe would join one of its fluid boxes
    // (as validate_layout.py connects them): only for recipes that use fluids.
    std::vector<std::pair<int, int>> fluidPortTargets(const BlueprintEntity& e) const;

private:
    // One layout attempt; generateBlueprint picks the best of several.
    LayoutInfo generateLayout(const std::vector<ProductionStage>& stages, const std::unordered_map<std::string, std::string>& machineSelections, const GlobalSettings& settings, bool useChains, int busPitch, bool finish = true, const StripIO* io = nullptr) const;
    LayoutInfo layoutBest(const std::vector<ProductionStage>& stages, const std::unordered_map<std::string, std::string>& machineSelections, const GlobalSettings& settings, const StripIO* io, bool finish) const;
    LayoutInfo foldLayout(const std::vector<ProductionStage>& stages, const std::unordered_map<std::string, std::string>& machineSelections, const GlobalSettings& settings) const;
    // Mode 4: for a line split into clusters, builds it with 2D clusters and with dense
    // clusters and keeps the better one.
    LayoutInfo synthLayout(const std::vector<ProductionStage>& stages, const std::unordered_map<std::string, std::string>& machineSelections, const GlobalSettings& settings) const;
    // Mode 5: Human / Tileable layout (single belt tier, readable mirrored rows, pitch 2).
    LayoutInfo humanLayout(const std::vector<ProductionStage>& stages, const std::unordered_map<std::string, std::string>& machineSelections, const GlobalSettings& settings) const;
    // denseClusters: lay every cluster out densely (the retry when 2D clusters could not be joined).
    LayoutInfo synthLayout(const std::vector<ProductionStage>& stages, const std::unordered_map<std::string, std::string>& machineSelections,
                           const GlobalSettings& settings, bool denseClusters, std::shared_future<LayoutInfo>* denseLine = nullptr) const; // denseLine: gets the line of dense clusters, laid out alongside
    // A routed mode 4 placement the optimize search goes on from: a later attempt
    // moves a few of its machines and routes again in a box no larger.
    struct SynthPlacement {
        std::vector<std::pair<int, int>> pos; // machine corners, the first column and row at 0
        int left = 0, top = 0, right = 0, bottom = 0; // tiles the layout takes beyond its machines
        // Where each machine's inserters are: corner of inserter and belt tile from the machine's.
        struct PinAt { int insX, insY, beltX, beltY; };
        std::map<std::tuple<int, std::string, bool>, std::vector<PinAt>> pins; // machine, item, output
        long long steps = 0;      // search steps its routing took
        int attempt = 0;          // the attempt that chose machine counts and cells ...
        bool optimizing = false;  // ... whether it was a tight one of the optimize search
        int insPerItem = 1;       // ... GlobalSettings::synthInsPerItem
        bool cells = true;        // ... and synthCells
        double laneOver = 0.0;    // items/s dropped on belt lanes beyond what they carry
    };
    LayoutInfo synthLayoutCore(const std::vector<ProductionStage>& stages, const std::unordered_map<std::string, std::string>& machineSelections, const GlobalSettings& settings, const StripIO* io, bool finish, int attempt = -1, long long* workUsed = nullptr, int targetBoxArea = 0,
                               const SynthPlacement* from = nullptr, SynthPlacement* placed = nullptr,
                               const std::atomic<int>* wonBy = nullptr) const; // wonBy: give up once an earlier attempt than this has won
    void finishLayout(LayoutInfo& info, const GlobalSettings& settings) const;
    void addTrainStations(LayoutInfo& info, const GlobalSettings& settings) const; // TrainStation.cpp
    std::vector<std::string> lineProducts(const std::vector<ProductionStage>& stages) const;
    struct PipeNames { std::string pipe, toGround; int toGroundMax = 10; };
    PipeNames pipesFor(Surface surface) const;
    // A fluid port of a cluster (tile in the combined layout); imports carry their cluster's demand.
    struct FluidPortRate { std::string item; int x = 0, y = 0; bool import = false; double rate = 0.0; };
    const char* splitPipeNetworks(LayoutInfo& info, const std::vector<std::pair<std::string, std::vector<int>>>& routes,
                                  const std::vector<FluidPortRate>& ports, const PipeNames& pipes) const; // SynthLayout.cpp
    nlohmann::json m_data;
    nlohmann::json m_fluidPorts; // game-json/fluid-ports.json (pipe connections), empty if missing
    
    // Quick lookup maps
    std::unordered_map<std::string, nlohmann::json> m_recipes;
    std::unordered_map<std::string, nlohmann::json> m_recipesBase; // as loaded, before fuel
    std::unordered_map<std::string, std::pair<double, std::string>> m_fuels; // item -> (MJ, category)
    std::string m_burnerFuel = "item-solid-fuel";
    std::unordered_map<std::string, std::vector<std::string>> m_itemRecipes;       // visible producing recipes
    std::unordered_map<std::string, std::vector<std::string>> m_itemHiddenRecipes; // recycling, by-product, ...
    std::unordered_map<std::string, std::string> m_itemNames;
    std::unordered_set<std::string> m_rawItems;
    std::unordered_set<std::string> m_offworldItems;
    std::unordered_set<std::string> m_spaceOnly;
    std::unordered_set<std::string> m_spaceBlocked;
    std::unordered_map<std::string, MachineInfo> m_machines;
    std::unordered_map<std::string, ModuleInfo> m_modules;
    std::unordered_map<std::string, BeaconInfo> m_beacons;
    std::unordered_map<std::string, IconCoords> m_icons;
    std::unordered_map<std::string, std::string> m_itemIconRef; // item/fluid id -> its "icons" entry
    
    std::vector<std::string> m_availableBelts;
    std::vector<std::string> m_availableInserters;
    std::vector<std::string> m_availableAssemblers;
    std::vector<std::string> m_availableBeacons;
    std::vector<std::string> m_availableModules;
    
    std::string compressAndEncode(const nlohmann::json& blueprintJson) const;
    std::string stripPrefix(const std::string& id) const;
    int computeStageMachines(const ProductionStage& stage, const nlohmann::json& recipe, const std::unordered_map<std::string, std::string>& machineSelections, const GlobalSettings& settings, MachineInfo& outMachine) const;
    void buildRecipeIndex();
    double netYield(const nlohmann::json& recipe, const std::string& itemId) const;
    // Do solid items besides the stage's own come out of its recipe (by-products, or
    // ingredients handed back)?
    bool hasSolidByProducts(const ProductionStage& stage) const;
    // Items/s (or fluid units/s) of `itemId` the stage uses up, net of what its
    // own recipe gives back; 0 when it does not use it.
    double stageConsumption(const ProductionStage& stage, const std::string& itemId) const;
    // Items/s of `itemId` the stage makes, net of what it uses (by-products too).
    double stageProduction(const ProductionStage& stage, const std::string& itemId) const;
    // Fluid by-products that may share a pipe with the fluid's own makers: the line's
    // products, and those the plan counts on to cover the demand. Any other needs a way
    // out of its own. The makers (or the supply) keep the shared pipe full, the by-product
    // gets stuck and its machines stop.
    std::unordered_set<std::string> sharedFluidByProducts(const std::vector<ProductionStage>& stages) const;
    // The entity that burns `fluid` (Krastorio 2's flare stack) and how much a second;
    // an empty name when there is none for it on this surface.
    std::pair<std::string, double> flareFor(const std::string& fluid, Surface surface) const;
    double machineSpeedFor(const std::string& recipeId, const PlannerOptions& options) const;
    std::string machineFor(const std::string& recipeId, const PlannerOptions& options) const;

    struct CostContext;
    double bestCost(const std::string& itemId, int depth, CostContext& ctx) const;
    std::string chooseRecipe(const std::string& itemId, int depth, CostContext& ctx) const;
};

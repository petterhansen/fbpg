#include "LoadAnalysis.h"
#include <array>
#include <cmath>
#include <cstring>
#include <tuple>
#include <deque>
#include <limits>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>

using json = nlohmann::json;

double pumpCapacity(const std::string&) {
    return 1200; // vanilla pump: 1200/s (use DataProcessor::pumpRateOf for prototype speed)
}

std::vector<LoadEntry> LoadReport::bottlenecks(double minRatio, int max) const {
    std::vector<const LoadEntry*> all;
    for (const auto* list : {&belts, &pipes})
        for (const auto& e : *list)
            if (e.ratio() >= minRatio) all.push_back(&e);
    std::stable_sort(all.begin(), all.end(), [](const LoadEntry* a, const LoadEntry* b) { return a->ratio() > b->ratio(); });
    std::vector<LoadEntry> out;
    for (const LoadEntry* e : all) {
        if (static_cast<int>(out.size()) >= max) break;
        bool near = false; // same stretch: same items close by
        for (const auto& o : out)
            if (o.items == e->items && o.fluid == e->fluid && std::abs(o.x - e->x) <= 8 && std::abs(o.y - e->y) <= 8) near = true;
        if (!near) out.push_back(*e);
    }
    return out;
}

namespace {

using Key = long long;
Key key(int x, int y) { return (static_cast<long long>(x) << 32) | static_cast<unsigned int>(y); }
int kx(Key k) { return static_cast<int>(k >> 32); }
int ky(Key k) { return static_cast<int>(static_cast<unsigned int>(k & 0xffffffffLL)); }

void dirStep(int d, int& dx, int& dy) {
    dx = d == 4 ? 1 : d == 12 ? -1 : 0;
    dy = d == 0 ? -1 : d == 8 ? 1 : 0;
}
Key step(Key t, int d) {
    int dx, dy;
    dirStep(d, dx, dy);
    return key(kx(t) + dx, ky(t) + dy);
}

std::string strip(const std::string& id) {
    for (const char* p : {"item-", "entity-", "fluid-"}) {
        size_t n = std::char_traits<char>::length(p);
        if (id.compare(0, n, p) == 0) return id.substr(n);
    }
    return id;
}
bool contains(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }
bool endsWith(const std::string& s, const std::string& end) {
    return s.size() >= end.size() && s.compare(s.size() - end.size(), end.size(), end) == 0;
}

enum Kind { Pole, Label, Pump, Ptg, Pipe, Ug, Splitter, Belt, Inserter, Chest, Machine };
bool beltKind(Kind k) { return k == Belt || k == Ug || k == Splitter; }

struct Ent {
    const BlueprintEntity* e;
    Kind k;
    int d;
    std::vector<Key> occ;
};

struct UnionFind {
    std::vector<int> p;
    int add() { p.push_back(static_cast<int>(p.size())); return static_cast<int>(p.size()) - 1; }
    int find(int a) {
        while (p[a] != a) { p[a] = p[p[a]]; a = p[a]; }
        return a;
    }
    void join(int a, int b) { p[find(a)] = find(b); }
};

double num(const json& j, const std::string& k) {
    auto it = j.find(k);
    return it != j.end() && it->is_number() ? it->get<double>() : 0.0;
}

} // namespace

LoadReport analyzeLoad(const LayoutInfo& layout, const std::vector<ProductionStage>& stages, const DataProcessor& data) {
    LoadReport rep;
    const json& D = data.gameData();
    const json& F = data.fluidPortData();
    static const json empty = json::object();
    auto sub = [](const json& j, const char* k) -> const json& {
        auto it = j.find(k);
        return it != j.end() ? *it : empty;
    };

    // ---- game data, as validate_layout.py reads it
    std::unordered_map<std::string, std::pair<int, int>> sizes;
    std::unordered_map<std::string, double> speeds, beltSpeed;
    std::unordered_map<std::string, const json*> recipes;
    if (D.contains("items"))
        for (const auto& it : D["items"]) {
            std::string id = it.value("id", "");
            std::string n = (id.rfind("item-", 0) == 0 || id.rfind("entity-", 0) == 0) ? id.substr(id.find('-') + 1) : id;
            if (it.contains("machine")) {
                const json& m = it["machine"];
                if (m.contains("size") && m["size"].is_array() && m["size"].size() == 2)
                    sizes[n] = {m["size"][0].get<int>(), m["size"][1].get<int>()};
                speeds[n] = m.contains("speed") ? m["speed"].get<double>() : 1.0;
            }
            if (it.contains("belt")) beltSpeed[n] = num(it["belt"], "speed");
        }
    for (const auto& [id, r] : data.recipeData()) recipes[id] = &r; // burner fuel included
    auto recipe = [&](const std::string& id) -> const json& {
        auto it = recipes.find(id);
        return it != recipes.end() ? *it->second : empty;
    };
    auto tierSpeed = [&](std::string name) {
        for (const char* part : {"underground-belt", "splitter"}) {
            size_t at;
            while ((at = name.find(part)) != std::string::npos) name.replace(at, std::strlen(part), "transport-belt");
        }
        auto it = beltSpeed.find(name);
        return it != beltSpeed.end() ? it->second : 15.0;
    };
    const json& poles = sub(F, "poles");
    const json& ugMaxes = sub(F, "underground_max");
    // Space pipe-to-ground reaches less (SE: pipe_span + 1 = 6).
    const int ptgMax = F.contains("pipe_to_ground_max") ? F["pipe_to_ground_max"].get<int>() : 10;
    const int spacePtgMax = F.contains("space_pipe_to_ground_max") ? F["space_pipe_to_ground_max"].get<int>() : 6;
    auto ptgReach = [&](const std::string& n) { return contains(n, "space") ? spacePtgMax : ptgMax; };
    auto ugMax = [&](const std::string& n) { return ugMaxes.contains(n) ? ugMaxes[n].get<int>() : 5; };
    auto kindOf = [&](const std::string& n) {
        if (poles.contains(n)) return Pole;
        if (n == "display-panel") return Label;
        if (data.isPumpEntity(n)) return Pump;
        if (contains(n, "pipe-to-ground")) return Ptg;
        if (endsWith(n, "pipe")) return Pipe;
        if (contains(n, "underground-belt")) return Ug;
        if (contains(n, "splitter")) return Splitter;
        if (contains(n, "transport-belt")) return Belt;
        if (contains(n, "inserter") || contains(n, "loader")) return Inserter; // loaders: see below
        if (endsWith(n, "-chest")) return Chest;
        return Machine;
    };

    // ---- tiles
    std::vector<Ent> ents;
    ents.reserve(layout.entities.size());
    std::unordered_map<Key, int> tiles; // tile -> entity index (the last one there)
    for (size_t i = 0; i < layout.entities.size(); ++i) {
        const BlueprintEntity& e = layout.entities[i];
        Ent en{&e, kindOf(e.name), e.direction, {}};
        // An unloading loader faces its belt; as an inserter it points at its pickup.
        if (contains(e.name, "loader") && e.undergroundType == "output") en.d = (e.direction + 8) % 16;
        const int fx = static_cast<int>(std::floor(e.x)), fy = static_cast<int>(std::floor(e.y));
        const bool horiz = e.direction == 4 || e.direction == 12;
        if (en.k == Splitter) {
            en.occ = horiz ? std::vector<Key>{key(fx, fy - 1), key(fx, fy)} : std::vector<Key>{key(fx - 1, fy), key(fx, fy)};
        } else if (en.k == Pump) {
            en.occ = horiz ? std::vector<Key>{key(static_cast<int>(std::floor(e.x - 1)), fy), key(fx, fy)}
                           : std::vector<Key>{key(fx, static_cast<int>(std::floor(e.y - 1))), key(fx, fy)};
        } else if (en.k == Pole || en.k == Machine) {
            int w, h;
            if (en.k == Pole) {
                w = h = poles[e.name].value("size", 1);
            } else {
                auto s = sizes.find(e.name);
                w = s != sizes.end() ? s->second.first : 3;
                h = s != sizes.end() ? s->second.second : 3;
                if (horiz) std::swap(w, h);
            }
            const int x0 = static_cast<int>(std::floor(e.x - w / 2.0)), y0 = static_cast<int>(std::floor(e.y - h / 2.0));
            for (int a = 0; a < w; ++a)
                for (int b = 0; b < h; ++b) en.occ.push_back(key(x0 + a, y0 + b));
        } else {
            en.occ = {key(fx, fy)};
        }
        for (Key t : en.occ) tiles[t] = static_cast<int>(i);
        ents.push_back(std::move(en));
    }
    auto at = [&](Key t) -> const Ent* {
        auto it = tiles.find(t);
        return it != tiles.end() ? &ents[it->second] : nullptr;
    };
    auto accepts = [&](Key t, int d) {
        const Ent* e = at(t);
        if (!e) return false;
        if (e->k == Belt) return e->d != (d + 8) % 16; // not head-on
        if (e->k == Ug) return e->e->undergroundType == "input" && e->d == d;
        if (e->k == Splitter) return e->d == d;
        return false;
    };
    // The paired underground exit of an entrance, or nothing.
    auto ugExit = [&](Key t, const Ent& e, Key& out) {
        Key cur = t;
        for (int i = 0, n = ugMax(e.e->name); i < n; ++i) {
            cur = step(cur, e.d);
            const Ent* o = at(cur);
            if (o && o->k == Ug && o->d == e.d && o->e->name == e.e->name) { // the game pairs same-tier ends only
                if (o->e->undergroundType == "output") { out = cur; return true; }
                return false;
            }
        }
        return false;
    };
    auto trace = [&](Key src, const std::string& item) {
        std::unordered_set<Key> seen;
        std::deque<Key> q{src};
        while (!q.empty()) {
            Key t = q.front();
            q.pop_front();
            if (seen.count(t) || !tiles.count(t)) continue;
            const Ent& e = *at(t);
            seen.insert(t);
            if (e.k == Ug && e.e->undergroundType == "input") {
                Key o;
                if (ugExit(t, e, o)) q.push_back(o);
            } else if (e.k == Belt || e.k == Ug) {
                Key n = step(t, e.d);
                if (accepts(n, e.d)) q.push_back(n);
            } else if (e.k == Splitter) {
                Key pass[2] = {e.occ[0], e.occ[1]};
                if (!e.e->splitterFilter.empty()) { // the item leaves on one side only
                    const bool firstLeft = e.d == Direction::North || e.d == Direction::East; // occ[0]: smaller x or y
                    const bool left = (strip(item) == e.e->splitterFilter) == (e.e->outputPriority == "left");
                    pass[0] = pass[1] = e.occ[left == firstLeft ? 0 : 1];
                }
                for (Key o : e.occ) seen.insert(o);
                for (Key o : pass) {
                    Key n = step(o, e.d);
                    if (accepts(n, e.d)) q.push_back(n);
                }
            }
        }
        return seen;
    };

    // ---- items on belts
    std::unordered_map<Key, std::set<std::string>> itemAt;
    for (const auto& c : layout.connections) {
        if (c.itemId.rfind("fluid-", 0) == 0) continue;
        const auto seen = trace(key(c.from.first, c.from.second), c.itemId);
        for (Key t : seen) itemAt[t].insert(c.itemId);
        for (const auto& to : c.to)
            if (!seen.count(key(to.first, to.second)))
                rep.unreached.push_back(data.getItemName(c.itemId) + " from (" + std::to_string(c.from.first) + ", " +
                                        std::to_string(c.from.second) + ") never reaches (" + std::to_string(to.first) +
                                        ", " + std::to_string(to.second) + ")");
    }

    // ---- belt throughput (validate_layout.py throughput())
    auto nid = [&](Key t) { const Ent* e = at(t); return e && e->k == Splitter ? e->occ[0] : t; };
    std::unordered_map<Key, std::vector<Key>> succ, pred;
    for (const auto& [t, idx] : tiles) {
        const Ent& e = ents[idx];
        if (!beltKind(e.k)) continue;
        Key n = nid(t);
        if (succ.count(n)) continue;
        std::vector<Key> out;
        if (e.k == Ug && e.e->undergroundType == "input") {
            Key o;
            if (ugExit(t, e, o)) out.push_back(o);
        } else {
            std::vector<Key> from = e.k == Splitter ? e.occ : std::vector<Key>{t};
            for (Key o : from) {
                Key nx = step(o, e.d);
                if (accepts(nx, e.d)) out.push_back(nid(nx));
            }
        }
        for (Key m : out) pred[m].push_back(n);
        succ[n] = std::move(out);
    }

    // Machines run only as much as the plan needs: a step needing 0.6
    // machines has one machine at 60%.
    std::unordered_map<std::string, int> built;
    for (const auto& e : ents)
        if (e.k == Machine && !e.e->recipe.empty()) ++built[e.e->recipe];
    std::unordered_map<std::string, double> load;
    for (const auto& s : stages) load[s.recipeId] = s.machinesExact;
    auto crafts = [&](const Ent& m) {
        const json& r = recipe(m.e->recipe);
        double time = num(r, "time");
        if (time == 0) return 0.0;
        double use = 1.0;
        auto l = load.find(m.e->recipe);
        auto b = built.find(m.e->recipe);
        if (l != load.end() && b != built.end() && b->second) use = std::min(1.0, l->second / b->second);
        auto sp = speeds.find(m.e->name);
        return use * (sp != speeds.end() ? sp->second : 1.0) / time;
    };
    // net use: some recipes hand part of an ingredient back
    auto net = [&](const json& r, const std::string& item, bool input) {
        const json& a = sub(r, input ? "in" : "out");
        const json& b = sub(r, input ? "out" : "in");
        return std::max(0.0, num(a, item) - num(b, item));
    };

    using Rates = std::map<std::string, std::unordered_map<Key, double>>; // item -> node -> rate
    Rates demand, supply;
    std::map<std::pair<int, std::string>, std::vector<std::pair<Key, double>>> takers, givers;
    for (size_t i = 0; i < ents.size(); ++i) {
        const Ent& e = ents[i];
        if (e.k != Inserter) continue;
        const int reach = contains(e.e->name, "long") ? 2 : 1;
        int dx, dy;
        dirStep(e.d, dx, dy);
        Key t = e.occ[0];
        Key pick = key(kx(t) + dx * reach, ky(t) + dy * reach), drop = key(kx(t) - dx * reach, ky(t) - dy * reach);
        auto pi = tiles.find(pick), di = tiles.find(drop);
        if (pi == tiles.end() || di == tiles.end()) continue;
        const Ent& pe = ents[pi->second];
        const Ent& de = ents[di->second];
        if (beltKind(pe.k) && de.k == Machine) {
            const json& r = recipe(de.e->recipe);
            auto its = itemAt.find(pick);
            if (its == itemAt.end()) continue;
            for (const auto& it : its->second)
                if (sub(r, "in").contains(it)) takers[{di->second, it}].push_back({nid(pick), net(r, it, true) * crafts(de)});
        } else if (pe.k == Machine && beltKind(de.k)) {
            const json& r = recipe(pe.e->recipe);
            auto its = itemAt.find(drop);
            if (its == itemAt.end()) continue;
            for (const auto& it : its->second)
                if (sub(r, "out").contains(it)) givers[{pi->second, it}].push_back({nid(drop), net(r, it, false) * crafts(pe)});
        }
    }
    auto share = [](const auto& table, Rates& acc) { // a machine's rate is shared by its inserters for that item
        for (const auto& [k, lst] : table)
            for (const auto& [n, rate] : lst) acc[k.second][n] += rate / lst.size();
    };
    share(takers, demand);
    share(givers, supply);
    const double inf = std::numeric_limits<double>::infinity();
    for (const auto& c : layout.connections) {
        if (!c.external || c.itemId.rfind("fluid-", 0) == 0) continue;
        Key f = key(c.from.first, c.from.second);
        const Ent* e = at(f);
        if (e && beltKind(e->k)) supply[c.itemId][nid(f)] = inf;
    }

    // local[n] plus everything flowing in along edges (within nodes), in topological order.
    auto accumulate = [](const std::unordered_map<Key, double>& local, const std::unordered_set<Key>& nodes,
                         const std::unordered_map<Key, std::vector<Key>>& edges) {
        std::unordered_map<Key, int> indeg;
        for (Key n : nodes) indeg[n] = 0;
        for (Key n : nodes) {
            auto it = edges.find(n);
            if (it == edges.end()) continue;
            for (Key m : it->second)
                if (indeg.count(m)) ++indeg[m];
        }
        std::unordered_map<Key, double> tot;
        for (Key n : nodes) {
            auto l = local.find(n);
            tot[n] = l != local.end() ? l->second : 0.0;
        }
        std::deque<Key> q;
        for (Key n : nodes)
            if (indeg[n] == 0) q.push_back(n);
        while (!q.empty()) {
            Key n = q.front();
            q.pop_front();
            auto it = edges.find(n);
            if (it == edges.end()) continue;
            for (Key m : it->second) {
                auto d = indeg.find(m);
                if (d == indeg.end()) continue;
                tot[m] += tot[n];
                if (--d->second == 0) q.push_back(m);
            }
        }
        return tot;
    };
    std::map<std::string, std::unordered_set<Key>> byItem;
    for (const auto& [t, its] : itemAt) {
        const Ent* e = at(t);
        if (!e || !beltKind(e->k)) continue;
        for (const auto& it : its) byItem[it].insert(nid(t));
    }
    std::unordered_map<Key, double> flow;
    std::unordered_map<Key, std::vector<std::string>> flowItems;
    static const std::unordered_map<Key, double> none;
    // Steady state: items flow forward from the producers; a node carries what flows
    // into it, at most what is still wanted downstream of it; a splitter shares what
    // passes it evenly between its outputs, an output that wants less (it backs up)
    // leaving the rest to the others. What a node is wanted for is the demand
    // downstream of it less what other belts bring in there: found by alternating
    // the two passes, starting from all the demand downstream (validate_layout.py
    // does the same).
    auto steady = [&](const std::unordered_map<Key, double>& local, const std::unordered_map<Key, double>& take,
                      const std::unordered_set<Key>& nodes) {
        auto get = [](const std::unordered_map<Key, double>& m, Key k) { auto it = m.find(k); return it != m.end() ? it->second : 0.0; };
        // A belt loop is cut where it closes back into the node items enter it at:
        // items travel forward from where they are put on to where they are taken,
        // and what nobody takes backs up instead of going round again. Depth-first
        // from the nodes nothing feeds, then those with supply, then the rest, each
        // by (x, y); an edge back into a node still being searched closes a loop.
        auto byXY = [](Key a, Key b) { return std::make_pair(kx(a), ky(a)) < std::make_pair(kx(b), ky(b)); };
        std::unordered_map<Key, std::vector<Key>> fwd, back;
        {
            std::unordered_map<Key, std::vector<Key>> all;
            std::unordered_set<Key> fed;
            for (Key n : nodes) {
                auto it = succ.find(n);
                if (it == succ.end()) continue;
                for (Key m : it->second)
                    if (nodes.count(m)) { all[n].push_back(m); fed.insert(m); }
                std::sort(all[n].begin(), all[n].end(), byXY);
            }
            std::vector<Key> roots(nodes.begin(), nodes.end());
            auto rank = [&](Key n) { return fed.count(n) ? (get(local, n) > 0 ? 1 : 2) : 0; };
            std::sort(roots.begin(), roots.end(), [&](Key a, Key b) {
                const int ra = rank(a), rb = rank(b);
                return ra != rb ? ra < rb : byXY(a, b);
            });
            std::unordered_map<Key, int> state; // 1 being searched, 2 done
            for (Key r : roots) {
                if (state[r]) continue;
                std::vector<std::pair<Key, size_t>> stack{{r, 0}};
                state[r] = 1;
                while (!stack.empty()) {
                    auto& [n, k] = stack.back();
                    const auto& ms = all[n];
                    if (k == ms.size()) { state[n] = 2; stack.pop_back(); continue; }
                    const Key m = ms[k++];
                    const int st = state[m];
                    if (st == 1) continue; // closes a loop: cut
                    fwd[n].push_back(m);
                    back[m].push_back(n);
                    if (st == 0) { state[m] = 1; stack.push_back({m, 0}); }
                }
            }
        }
        std::unordered_map<Key, int> indeg;
        for (Key n : nodes) indeg[n] = 0;
        for (const auto& [n, ms] : fwd)
            for (Key m : ms) ++indeg[m];
        std::vector<Key> order;
        std::deque<Key> q;
        for (Key n : nodes)
            if (indeg[n] == 0) q.push_back(n);
        while (!q.empty()) {
            Key n = q.front();
            q.pop_front();
            order.push_back(n);
            auto it = fwd.find(n);
            if (it == fwd.end()) continue;
            for (Key m : it->second)
                if (--indeg[m] == 0) q.push_back(m);
        }
        auto want = accumulate(take, nodes, back);
        std::unordered_map<Key, double> out;
        for (int iter = 0; iter < 50; ++iter) {
            std::unordered_map<Key, double> inflow;
            std::map<std::pair<Key, Key>, double> edge;
            for (Key n : nodes) inflow[n] = get(local, n);
            for (Key n : order) {
                const double f = std::min(inflow[n], want[n]);
                out[n] = f;
                double rest = f - std::min(f, get(take, n));
                auto it = fwd.find(n);
                if (it == fwd.end()) continue;
                std::vector<Key> nxt = it->second;
                std::stable_sort(nxt.begin(), nxt.end(), [&](Key a, Key b) { return want[a] < want[b]; });
                for (size_t k = 0; k < nxt.size(); ++k) {
                    const double give = std::min(want[nxt[k]], rest / static_cast<double>(nxt.size() - k));
                    rest -= give;
                    inflow[nxt[k]] += give;
                    edge[{n, nxt[k]}] = give;
                }
            }
            std::unordered_map<Key, double> next;
            for (auto r = order.rbegin(); r != order.rend(); ++r) {
                const Key n = *r;
                double w = get(take, n);
                auto it = fwd.find(n);
                if (it != fwd.end())
                    for (Key m : it->second) {
                        auto e = edge.find({n, m});
                        w += std::max(0.0, next[m] - (inflow[m] - (e != edge.end() ? e->second : 0.0)));
                    }
                next[n] = w;
            }
            bool done = true;
            for (Key n : nodes)
                if (std::abs(next[n] - want[n]) > 1e-9 * std::max(1.0, want[n])) { done = false; break; }
            want = std::move(next);
            if (done) break;
        }
        return out;
    };
    for (const auto& [it, nodes] : byItem) {
        auto s = supply.find(it);
        auto d = demand.find(it);
        auto f = steady(s != supply.end() ? s->second : none, d != demand.end() ? d->second : none, nodes);
        for (Key n : nodes) {
            flow[n] += f[n];
            flowItems[n].push_back(it);
        }
    }
    for (const auto& [n, f] : flow) {
        LoadEntry le;
        le.entity = tiles[n];
        le.x = kx(n);
        le.y = ky(n);
        le.items = flowItems[n];
        le.flow = f;
        const Ent& e = ents[le.entity];
        le.cap = tierSpeed(e.e->name) * (e.k == Splitter ? 2 : 1);
        rep.belts.push_back(std::move(le));
    }
    std::sort(rep.belts.begin(), rep.belts.end(), [](const LoadEntry& a, const LoadEntry& b) {
        return a.y != b.y ? a.y < b.y : a.x < b.x;
    });

    // ---- fluids: pipe networks as validate_layout.py builds them
    UnionFind uf;
    std::unordered_map<Key, int> tileNode;
    auto tnode = [&](Key t) {
        auto it = tileNode.find(t);
        if (it != tileNode.end()) return it->second;
        int n = uf.add();
        tileNode[t] = n;
        return n;
    };
    auto pipeSide = [&](Key t, int d) { // does the pipe-like at t connect above ground on side d?
        const Ent* e = at(t);
        if (!e) return false;
        if (e->k == Pipe) return true;
        if (e->k == Ptg) return e->d == d;
        return false;
    };
    std::vector<Key> piped;
    for (const auto& [t, idx] : tiles) {
        const Ent& e = ents[idx];
        if (e.k != Pipe && e.k != Ptg) continue;
        piped.push_back(t);
        tnode(t);
        for (int d : {4, 8}) // East and South: each neighbour pair once
            if (pipeSide(t, d) && pipeSide(step(t, d), (d + 8) % 16)) uf.join(tnode(t), tnode(step(t, d)));
        if (e.k == Ptg) {
            const int ud = (e.d + 8) % 16;
            Key cur = t;
            for (int i = 0, reach = ptgReach(e.e->name); i < reach; ++i) {
                cur = step(cur, ud);
                const Ent* o = at(cur);
                if (o && o->k == Ptg && (o->d == ud || o->d == e.d)) { // perpendicular ones lie on another axis
                    if (o->d == ud) uf.join(tnode(t), tnode(cur));
                    break;
                }
            }
        }
    }
    {
        std::unordered_map<int, std::array<int, 4>> box; // network -> x0, y0, x1, y1
        for (Key t : piped) {
            auto [it, first] = box.try_emplace(uf.find(tnode(t)), std::array<int, 4>{kx(t), ky(t), kx(t), ky(t)});
            auto& b = it->second;
            b = {std::min(b[0], kx(t)), std::min(b[1], ky(t)), std::max(b[2], kx(t)), std::max(b[3], ky(t))};
            rep.maxPipeExtent = std::max({rep.maxPipeExtent, b[2] - b[0] + 1, b[3] - b[1] + 1});
        }
        rep.pipeSegments = static_cast<int>(box.size());
    }
    // Pumps pass fluid on: join what is behind to what is in front.
    std::unordered_map<int, Key> pumpBack; // pump entity -> tile behind it
    for (size_t i = 0; i < ents.size(); ++i) {
        const Ent& e = ents[i];
        if (e.k != Pump) continue;
        Key a = e.occ[0], b = e.occ[1]; // sorted by (x, y)
        if (std::make_pair(kx(b), ky(b)) < std::make_pair(kx(a), ky(a))) std::swap(a, b);
        int dx, dy;
        dirStep(e.d, dx, dy);
        Key back = a, front = b;
        if (!(kx(b) - kx(a) == dx && ky(b) - ky(a) == dy)) std::swap(back, front);
        Key bt = key(kx(back) - dx, ky(back) - dy), ft = key(kx(front) + dx, ky(front) + dy);
        if (pipeSide(bt, e.d) && pipeSide(ft, (e.d + 8) % 16)) uf.join(tnode(bt), tnode(ft));
        if (pipeSide(bt, e.d)) pumpBack[static_cast<int>(i)] = bt;
    }
    // A machine's boxes for a recipe: the game's (recipe_boxes: used boxes only,
    // spare ones joined) when known, else the prototype's.
    auto boxesFor = [&](const std::string& machine, const std::string& recipeId, bool& game) -> const json& {
        const json& RB = sub(sub(F, "recipe_boxes"), machine.c_str());
        game = true;
        if (RB.contains(recipeId)) return RB[recipeId];
        if (endsWith(recipeId, "-alt") && RB.contains(recipeId.substr(0, recipeId.size() - 4)))
            return RB[recipeId.substr(0, recipeId.size() - 4)];
        game = false;
        return sub(sub(sub(F, "machines"), machine.c_str()), "boxes");
    };
    // Machine fluid boxes: which fluid each box holds, as the game assigns them.
    auto boxFluids = [&](const std::string& machine, const std::string& recipeId,
                         std::vector<std::pair<bool, std::string>>& res) { // (input, fluid); "" unused
        const json& M = sub(F, "machines");
        if (!M.contains(machine)) return false;
        bool game = false;
        const json& boxes = boxesFor(machine, recipeId, game);
        const json& R = sub(F, "recipes");
        std::vector<std::string> fin, fout;
        const json* rp = nullptr;
        if (R.contains(recipeId) && !R[recipeId].empty()) rp = &R[recipeId];
        else if (endsWith(recipeId, "-alt") && R.contains(recipeId.substr(0, recipeId.size() - 4)) &&
                 !R[recipeId.substr(0, recipeId.size() - 4)].empty())
            rp = &R[recipeId.substr(0, recipeId.size() - 4)];
        if (rp) {
            for (const auto& f : sub(*rp, "in")) fin.push_back(f.get<std::string>());
            for (const auto& f : sub(*rp, "out")) fout.push_back(f.get<std::string>());
        } else {
            const json& r = recipe(recipeId);
            for (auto el = sub(r, "in").begin(); el != sub(r, "in").end(); ++el)
                if (el.key().rfind("fluid-", 0) == 0) fin.push_back(strip(el.key()));
            for (auto el = sub(r, "out").begin(); el != sub(r, "out").end(); ++el)
                if (el.key().rfind("fluid-", 0) == 0) fout.push_back(strip(el.key()));
        }
        res.assign(boxes.size(), {false, ""});
        for (int side = 0; side < 2; ++side) {
            const bool input = side == 0;
            const auto& lst = input ? fin : fout;
            auto fits = [&](const json& b) {
                std::string type = b.value("type", "");
                return input ? (type == "input" || type == "input-output") : (type == "output" || type == "input-output");
            };
            const json& pins = rp && !game ? sub(*rp, input ? "in_box" : "out_box") : empty;
            for (auto el = pins.begin(); el != pins.end(); ++el) {
                std::vector<size_t> idx;
                for (size_t i = 0; i < boxes.size(); ++i)
                    if (fits(boxes[i])) idx.push_back(i);
                int want = el.value().get<int>();
                if (want - 1 < static_cast<int>(idx.size()) && want >= 1) res[idx[want - 1]] = {input, el.key()};
            }
            for (const auto& f : lst) {
                if (pins.contains(f)) continue;
                bool done = false;
                for (int pass = 0; pass < 2; ++pass)
                    for (size_t i = 0; i < boxes.size(); ++i) {
                        if (done || !res[i].second.empty() || !fits(boxes[i])) continue;
                        std::string flt = boxes[i].value("filter", "");
                        if ((pass == 0 && flt == f) || (pass == 1 && flt.empty())) {
                            res[i] = {input, f};
                            done = true;
                        }
                    }
            }
        }
        return true;
    };
    std::unordered_set<std::string> unpiped(layout.unpipedRecipes.begin(), layout.unpipedRecipes.end());
    struct Port { std::vector<int> nodes; bool input; std::string fluid; int ent; };
    std::vector<Port> ports;
    std::unordered_map<int, std::vector<std::tuple<Key, int, int, int>>> entPorts; // entity -> (tile, dir, node, flow)
    for (size_t i = 0; i < ents.size(); ++i) {
        const Ent& e = ents[i];
        if (e.k != Machine || e.e->recipe.empty() || unpiped.count(e.e->recipe)) continue;
        std::vector<std::pair<bool, std::string>> bf;
        if (!boxFluids(e.e->name, e.e->recipe, bf)) continue;
        const json& r = recipe(e.e->recipe);
        bool usesFluid = false;
        for (const char* side : {"in", "out"})
            for (auto el = sub(r, side).begin(); el != sub(r, side).end(); ++el)
                if (el.key().rfind("fluid-", 0) == 0) usesFluid = true;
        if (!usesFluid) continue;
        bool game = false;
        const json& boxes = boxesFor(e.e->name, e.e->recipe, game);
        for (size_t b = 0; b < boxes.size(); ++b) {
            // A node per connection, one for all where the box passes fluid through. Plain
            // inputs (outputs) do not connect to each other.
            bool through = false;
            for (const auto& c : sub(boxes[b], "conns")) through |= data.connPassesThrough(e.e->name, c);
            const int flow = through ? 2 : bf[b].second.empty() ? (boxes[b].value("type", "input") == "input") : bf[b].first;
            std::vector<int> nodes;
            for (const auto& c : sub(boxes[b], "conns")) {
                if (nodes.empty() || !through) nodes.push_back(uf.add());
                const int node = nodes.back();
                double cx = c[0].get<double>(), cy = c[1].get<double>();
                int cd = c[2].get<int>();
                if (e.e->mirror) { cx = -cx; if (cd == 4 || cd == 12) cd = (cd + 8) % 16; } // mirrored first, then rotated
                for (int k = 0; k < e.d / 4; ++k) {
                    double ox = cx;
                    cx = -cy;
                    cy = ox;
                    cd = (cd + 4) % 16;
                }
                Key tile = key(static_cast<int>(std::floor(e.e->x + cx)), static_cast<int>(std::floor(e.e->y + cy)));
                Key tgt = step(tile, cd);
                if (pipeSide(tgt, (cd + 8) % 16)) uf.join(node, tnode(tgt));
                auto ot = tiles.find(tgt);
                if (ot != tiles.end() && ot->second != static_cast<int>(i) && ents[ot->second].k == Machine) {
                    auto op = entPorts.find(ot->second);
                    if (op != entPorts.end())
                        for (const auto& [otile, od, onode, oflow] : op->second)
                            if (otile == tgt && od == (cd + 8) % 16 && (flow != oflow || flow == 2)) uf.join(node, onode);
                }
                entPorts[static_cast<int>(i)].push_back({tile, cd, node, flow});
            }
            ports.push_back({nodes, bf[b].first, bf[b].second, static_cast<int>(i)});
        }
    }
    // Per network and fluid: what producers put in and consumers take out.
    std::unordered_map<int, std::map<std::string, std::pair<double, double>>> fl; // root -> fluid -> (supply, demand)
    auto portRate = [&](const Port& p) {
        const Ent& e = ents[p.ent];
        return net(recipe(e.e->recipe), "fluid-" + p.fluid, p.input) * crafts(e);
    };
    for (const auto& p : ports) {
        if (p.fluid.empty() || p.input) continue;
        std::set<int> roots;
        for (int n : p.nodes) roots.insert(uf.find(n));
        for (int root : roots) fl[root][p.fluid].first += portRate(p);
    }
    for (const auto& c : layout.connections) {
        if (!c.external || c.itemId.rfind("fluid-", 0) != 0) continue;
        Key f = key(c.from.first, c.from.second);
        if (!tiles.count(f)) continue;
        fl[uf.find(tnode(f))][strip(c.itemId)].first = inf;
    }
    for (const auto& p : ports) { // an input draws from a network that has its fluid
        if (p.fluid.empty() || !p.input || p.nodes.empty()) continue;
        int root = uf.find(p.nodes.front());
        for (int n : p.nodes) {
            auto it = fl.find(uf.find(n));
            if (it != fl.end() && it->second.count(p.fluid) && it->second[p.fluid].first > 0.0) { root = it->first; break; }
        }
        fl[root][p.fluid].second += portRate(p);
    }
    auto networkLoad = [&](int root, LoadEntry& le) {
        auto it = fl.find(root);
        if (it == fl.end()) return;
        for (const auto& [f, sd] : it->second) {
            le.items.push_back("fluid-" + f);
            le.flow += std::min(sd.first, sd.second);
        }
    };
    std::unordered_set<int> seenPipe;
    for (Key t : piped) {
        int idx = tiles[t];
        if (!seenPipe.insert(idx).second) continue;
        LoadEntry le;
        le.entity = idx;
        le.x = kx(t);
        le.y = ky(t);
        le.fluid = true;
        le.cap = kPipeCapacity;
        networkLoad(uf.find(tnode(t)), le);
        rep.pipes.push_back(std::move(le));
    }
    for (const auto& [idx, bt] : pumpBack) {
        LoadEntry le;
        le.entity = idx;
        le.x = kx(ents[idx].occ[0]);
        le.y = ky(ents[idx].occ[0]);
        le.fluid = true;
        le.cap = data.pumpRateOf(ents[idx].e->name);
        networkLoad(uf.find(tnode(bt)), le);
        rep.pipes.push_back(std::move(le));
    }
    std::sort(rep.pipes.begin(), rep.pipes.end(), [](const LoadEntry& a, const LoadEntry& b) {
        return a.y != b.y ? a.y < b.y : a.x < b.x;
    });

    // ---- machines
    for (size_t i = 0; i < ents.size(); ++i) {
        const Ent& e = ents[i];
        if (e.k != Machine || e.e->recipe.empty()) continue;
        MachineLoad m;
        m.entity = static_cast<int>(i);
        auto l = load.find(e.e->recipe);
        if (l != load.end()) m.planned = l->second;
        m.built = built[e.e->recipe];
        rep.machines.push_back(m);
    }
    return rep;
}

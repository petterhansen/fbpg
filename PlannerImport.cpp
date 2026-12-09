// Import of production plans from Factory Planner, Helmod and YAFC.
//
// Formats (see the mods' sources):
//  - Factory Planner: helpers.encode_string(table_to_json(export_table)),
//    i.e. base64 of zlib-deflated JSON {export_modset, factories=[...]}.
//    util/porter.lua and backend/data/*.lua (pack functions).
//  - Helmod: helpers.encode_string(serpent.dump(model)), i.e. base64 of
//    zlib-deflated Lua source "do local _={...};return _;end".
//    core/Converter.lua, data/Model.lua.
//  - YAFC (CE): share string = base64 of raw-deflated "YAFC\n<type>\n<version>\n\n\n" + JSON;
//    project files (.yafc) are plain JSON. Yafc.Model/Serialization/ShareString.cs.

#include "PlannerImport.h"
#include <QByteArray>
#include <zlib.h>
#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <cmath>
#include <cstring>
#include <set>
#include <unordered_set>

using json = nlohmann::json;

namespace {

// ---------------------------------------------------------------------------
// Decoding
// ---------------------------------------------------------------------------

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    if (s.size() >= 3 && (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF) a = 3;
    while (a < b && std::isspace((unsigned char)s[a])) ++a;
    while (b > a && std::isspace((unsigned char)s[b - 1])) --b;
    return s.substr(a, b - a);
}

bool startsWith(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }

// windowBits 15: zlib stream; -15: raw deflate (.NET DeflateStream).
bool inflateBytes(const QByteArray& in, int windowBits, std::string& out) {
    z_stream zs;
    std::memset(&zs, 0, sizeof(zs));
    if (inflateInit2(&zs, windowBits) != Z_OK) return false;
    zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
    zs.avail_in = static_cast<uInt>(in.size());
    char buf[65536];
    int ret;
    out.clear();
    do {
        zs.next_out = reinterpret_cast<Bytef*>(buf);
        zs.avail_out = sizeof(buf);
        ret = inflate(&zs, Z_NO_FLUSH);
        if (ret != Z_OK && ret != Z_STREAM_END) break;
        out.append(buf, sizeof(buf) - zs.avail_out);
        if (out.size() > (512u << 20)) { ret = Z_MEM_ERROR; break; }
    } while (ret != Z_STREAM_END && (zs.avail_in > 0 || zs.avail_out == 0));
    inflateEnd(&zs);
    return ret == Z_STREAM_END;
}

// ---------------------------------------------------------------------------
// serpent.dump reader (Lua table literals plus "path=path" shared references)
// Tables become JSON objects; numeric keys become strings ("1", "2", ...).
// ---------------------------------------------------------------------------

class LuaReader {
public:
    explicit LuaReader(const std::string& s) : m_s(s) {}

    json run() {
        json env = json::object();
        while (true) {
            skip();
            if (m_p >= m_s.size()) break;
            if (m_s[m_p] == ';') { ++m_p; continue; }
            std::string word = peekIdent();
            if (word == "do" || word == "end") { m_p += word.size(); continue; }
            if (word == "return") break; // "return _" ends the chunk
            if (word == "local") { m_p += 5; skip(); }
            std::string name = ident();
            std::vector<std::string> path = pathRest();
            skip();
            expect('=');
            json value = valueOrRef(env);
            if (path.empty()) env[name] = std::move(value);
            else assign(env, name, path, std::move(value));
        }
        if (!env.contains("_")) fail("no table found");
        return env["_"];
    }

private:
    const std::string& m_s;
    size_t m_p = 0;

    [[noreturn]] void fail(const std::string& what) const {
        throw std::runtime_error("Lua data: " + what + " at offset " + std::to_string(m_p));
    }
    void skip() {
        while (m_p < m_s.size()) {
            char c = m_s[m_p];
            if (std::isspace((unsigned char)c)) { ++m_p; continue; }
            if (c == '-' && m_p + 1 < m_s.size() && m_s[m_p + 1] == '-') {
                m_p += 2;
                if (m_s.compare(m_p, 2, "[[") == 0) {
                    size_t e = m_s.find("]]", m_p);
                    m_p = (e == std::string::npos) ? m_s.size() : e + 2;
                } else {
                    while (m_p < m_s.size() && m_s[m_p] != '\n') ++m_p;
                }
                continue;
            }
            break;
        }
    }
    void expect(char c) {
        skip();
        if (m_p >= m_s.size() || m_s[m_p] != c) fail(std::string("expected '") + c + "'");
        ++m_p;
    }
    std::string peekIdent() const {
        size_t q = m_p;
        while (q < m_s.size() && (std::isalnum((unsigned char)m_s[q]) || m_s[q] == '_')) ++q;
        if (q == m_p || std::isdigit((unsigned char)m_s[m_p])) return "";
        return m_s.substr(m_p, q - m_p);
    }
    std::string ident() {
        skip();
        std::string w = peekIdent();
        if (w.empty()) fail("expected a name");
        m_p += w.size();
        return w;
    }
    // ".name" / "[key]" segments after a variable name.
    std::vector<std::string> pathRest() {
        std::vector<std::string> path;
        while (true) {
            skip();
            if (m_p < m_s.size() && m_s[m_p] == '.') {
                ++m_p;
                path.push_back(ident());
            } else if (m_p < m_s.size() && m_s[m_p] == '[') {
                ++m_p;
                path.push_back(keyString(value()));
                expect(']');
            } else {
                return path;
            }
        }
    }
    static std::string keyString(const json& k) {
        if (k.is_string()) return k.get<std::string>();
        if (k.is_number_integer()) return std::to_string(k.get<long long>());
        if (k.is_number()) {
            double d = k.get<double>();
            if (d == std::floor(d) && std::fabs(d) < 1e15) return std::to_string(static_cast<long long>(d));
            return k.dump();
        }
        if (k.is_boolean()) return k.get<bool>() ? "true" : "false";
        throw std::runtime_error("Lua data: unsupported table key");
    }
    static json* walk(json& env, const std::string& name, const std::vector<std::string>& path, size_t count) {
        if (!env.contains(name)) return nullptr;
        json* cur = &env[name];
        for (size_t i = 0; i < count; ++i) {
            if (!cur->is_object() || !cur->contains(path[i])) return nullptr;
            cur = &(*cur)[path[i]];
        }
        return cur;
    }
    void assign(json& env, const std::string& name, const std::vector<std::string>& path, json value) {
        json* parent = walk(env, name, path, path.size() - 1);
        if (!parent || !parent->is_object()) fail("reference into a missing table");
        (*parent)[path.back()] = std::move(value);
    }
    json valueOrRef(json& env) {
        skip();
        std::string w = peekIdent();
        if (!w.empty() && w != "true" && w != "false" && w != "nil") {
            m_p += w.size();
            std::vector<std::string> path = pathRest();
            json* v = walk(env, w, path, path.size());
            if (!v) fail("reference to a missing value");
            return *v;
        }
        return value();
    }
    json value() {
        skip();
        if (m_p >= m_s.size()) fail("unexpected end");
        char c = m_s[m_p];
        if (c == '{') return table();
        if (c == '"' || c == '\'') return str();
        if (c == '-' || c == '.' || std::isdigit((unsigned char)c)) return number();
        std::string w = peekIdent();
        if (w == "true") { m_p += 4; return true; }
        if (w == "false") { m_p += 5; return false; }
        if (w == "nil") { m_p += 3; return nullptr; }
        if (w == "math") { // math.huge
            m_p += 4;
            pathRest();
            return 1e300;
        }
        fail("unexpected '" + std::string(1, c) + "'");
    }
    json number() {
        size_t start = m_p;
        if (m_s[m_p] == '-') ++m_p;
        while (m_p < m_s.size() && (std::isalnum((unsigned char)m_s[m_p]) || m_s[m_p] == '.' ||
                                    ((m_s[m_p] == '-' || m_s[m_p] == '+') && (m_s[m_p - 1] == 'e' || m_s[m_p - 1] == 'E')))) ++m_p;
        std::string tok = m_s.substr(start, m_p - start);
        double v = 0;
        try { v = std::stod(tok); } catch (...) { fail("bad number '" + tok + "'"); }
        skip();
        if (m_p < m_s.size() && m_s[m_p] == '/') { // 1/0, -1/0, 0/0
            ++m_p;
            skip();
            json d = number();
            double den = d.get<double>();
            v = (den == 0) ? (v == 0 ? 0 : (v > 0 ? 1e300 : -1e300)) : v / den;
            return v;
        }
        if (v == std::floor(v) && std::fabs(v) < 9e15 && tok.find_first_of(".eE") == std::string::npos)
            return static_cast<long long>(v);
        return v;
    }
    json str() {
        char q = m_s[m_p++];
        std::string out;
        while (true) {
            if (m_p >= m_s.size()) fail("unterminated string");
            char c = m_s[m_p++];
            if (c == q) break;
            if (c != '\\') { out += c; continue; }
            if (m_p >= m_s.size()) fail("unterminated string");
            char e = m_s[m_p++];
            switch (e) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': out += '\r'; break;
                case 'a': out += '\a'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'v': out += '\v'; break;
                case '\n': out += '\n'; break;
                default:
                    if (std::isdigit((unsigned char)e)) {
                        int v = e - '0';
                        for (int i = 0; i < 2 && m_p < m_s.size() && std::isdigit((unsigned char)m_s[m_p]); ++i) v = v * 10 + (m_s[m_p++] - '0');
                        out += static_cast<char>(v);
                    } else {
                        out += e; // \\ \" \'
                    }
            }
        }
        return out;
    }
    json table() {
        ++m_p; // {
        json t = json::object();
        long long next = 1;
        while (true) {
            skip();
            if (m_p >= m_s.size()) fail("unterminated table");
            if (m_s[m_p] == '}') { ++m_p; break; }
            std::string key;
            bool keyed = false;
            if (m_s[m_p] == '[') {
                ++m_p;
                key = keyString(value());
                expect(']');
                expect('=');
                keyed = true;
            } else {
                std::string w = peekIdent();
                if (!w.empty()) {
                    size_t save = m_p;
                    m_p += w.size();
                    skip();
                    if (m_p < m_s.size() && m_s[m_p] == '=' && (m_p + 1 >= m_s.size() || m_s[m_p + 1] != '=')) {
                        ++m_p;
                        key = w;
                        keyed = true;
                    } else {
                        m_p = save;
                    }
                }
            }
            json v = value();
            if (!keyed) key = std::to_string(next++);
            if (!v.is_null()) t[key] = std::move(v);
            skip();
            if (m_p < m_s.size() && (m_s[m_p] == ',' || m_s[m_p] == ';')) ++m_p;
        }
        return t;
    }
};

// ---------------------------------------------------------------------------
// Tolerant JSON access (Lua tables arrive as objects, empty arrays as {})
// ---------------------------------------------------------------------------

std::vector<const json*> elements(const json& j) {
    std::vector<const json*> out;
    if (j.is_array()) {
        for (const auto& e : j) out.push_back(&e);
    } else if (j.is_object()) {
        // Numeric keys in numeric order, others after.
        std::vector<std::pair<std::string, const json*>> items;
        for (auto it = j.begin(); it != j.end(); ++it) items.push_back({it.key(), &it.value()});
        std::stable_sort(items.begin(), items.end(), [](const auto& a, const auto& b) {
            auto numeric = [](const std::string& k) {
                return !k.empty() && k.size() < 18 && std::all_of(k.begin(), k.end(), [](char c) { return c >= '0' && c <= '9'; });
            };
            bool na = numeric(a.first), nb = numeric(b.first);
            if (na != nb) return na;
            if (na) return std::stoll(a.first) < std::stoll(b.first);
            return false;
        });
        for (auto& [k, v] : items) out.push_back(v);
    }
    return out;
}

const json& field(const json& j, const char* key) {
    static const json null;
    if (j.is_object()) {
        auto it = j.find(key);
        if (it != j.end()) return *it;
    }
    return null;
}

std::string text(const json& j, const char* key) {
    const json& v = field(j, key);
    return v.is_string() ? v.get<std::string>() : "";
}

double number(const json& j, const char* key, double fallback = 0) {
    const json& v = field(j, key);
    return v.is_number() ? v.get<double>() : fallback;
}

bool flag(const json& j, const char* key, bool fallback) {
    const json& v = field(j, key);
    return v.is_boolean() ? v.get<bool>() : fallback;
}

// Fluids can carry a temperature: "steam|165" (FP), "steam@165" (YAFC).
std::string baseName(std::string name) {
    size_t cut = name.find_first_of("|@");
    if (cut != std::string::npos && cut > 0) name.resize(cut);
    return name;
}

// ---------------------------------------------------------------------------
// Factory Planner
// ---------------------------------------------------------------------------

std::string fpProtoName(const json& proto) {
    if (proto.is_string()) return proto.get<std::string>();
    return text(proto, "name");
}

std::vector<ImportedModule> fpModules(const json& moduleSet) {
    std::vector<ImportedModule> out;
    for (const json* m : elements(field(moduleSet, "modules"))) {
        std::string name = fpProtoName(field(*m, "proto"));
        if (!name.empty()) out.push_back({name, number(*m, "amount", 1)});
    }
    return out;
}

void fpFloor(const json& floor, ImportedPlan& plan) {
    for (const json* lp : elements(field(floor, "lines"))) {
        const json& line = *lp;
        if (text(line, "class") == "Floor" || field(line, "lines").is_object() || field(line, "lines").is_array()) {
            fpFloor(line, plan);
            continue;
        }
        ImportedLine l;
        const json& recipe = field(line, "recipe");
        if (recipe.is_object()) l.recipe = fpProtoName(field(recipe, "proto"));
        if (l.recipe.empty()) l.recipe = fpProtoName(field(line, "recipe_proto")); // before FP 2.0.41
        if (l.recipe.empty()) continue;
        l.skip = startsWith(l.recipe, "impostor-"); // mining, pumping, boiling, power, rockets
        l.enabled = flag(line, "active", true) && number(line, "percentage", 100) != 0;
        const json& machine = field(line, "machine");
        l.machine = fpProtoName(field(machine, "proto"));
        l.modules = fpModules(field(machine, "module_set"));
        const json& beacon = field(line, "beacon");
        if (beacon.is_object()) {
            l.beacon = fpProtoName(field(beacon, "proto"));
            l.beaconCount = number(beacon, "amount", number(beacon, "total_amount", 0));
            l.beaconModules = fpModules(field(beacon, "module_set"));
        }
        plan.lines.push_back(std::move(l));
    }
}

// "1.2.10" < "1.2.2"? Compares numerically.
bool versionLess(const std::string& a, const std::string& b) {
    auto parts = [](const std::string& v) {
        std::vector<int> p;
        size_t i = 0;
        while (i < v.size()) {
            size_t j = v.find('.', i);
            if (j == std::string::npos) j = v.size();
            try { p.push_back(std::stoi(v.substr(i, j - i))); } catch (...) { p.push_back(0); }
            i = j + 1;
        }
        return p;
    };
    return parts(a) < parts(b);
}

ImportResult parseFactoryPlanner(const json& root) {
    ImportResult r;
    r.format = "Factory Planner";
    std::string version = text(field(root, "export_modset"), "factoryplanner");
    const json& factories = root.contains("factories") ? root["factories"] : field(root, "subfactories");
    for (const json* fp : elements(factories)) {
        const json& f = *fp;
        ImportedPlan plan;
        plan.name = text(f, "name");
        if (field(f, "top_floor").is_null() || field(field(f, "top_floor"), "lines").is_null()) {
            r.error = "This Factory Planner string is too old to read (version " + (version.empty() ? "?" : version) +
                      "). Import it into a current Factory Planner and export it again.";
            return r;
        }
        // Products: "items" (FP 2.1.20+, with ingredients too) or "products".
        const json& items = f.contains("items") ? f["items"] : field(f, "products");
        double timescale = number(f, "timescale", 1);
        bool perTimescale = !version.empty() && versionLess(version, "1.2.2") && timescale > 0;
        for (const json* ip : elements(items)) {
            const json& item = *ip;
            std::string category = text(item, "category");
            if (category == "ingredient" || !flag(item, "active", true)) continue;
            const json& proto = field(item, "proto");
            ImportedTarget t;
            t.name = baseName(fpProtoName(proto));
            std::string type = text(proto, "type");
            if (type.empty()) type = text(proto, "category");
            t.fluid = (type == "fluid");
            const json& def = field(item, "definition");
            std::string kind = def.is_object() ? text(def, "type") : text(item, "defined_by");
            if (def.is_object()) {
                if (kind == "belts") {
                    t.belts = number(def, "belt_count") * std::max(1.0, number(def, "belt_stack", 1));
                    t.beltName = fpProtoName(field(def, "belt_proto"));
                } else if (kind == "machines") {
                    t.machines = number(def, "machine_count");
                } else {
                    t.rate = number(def, "amount");
                }
            } else {
                double amount = number(item, "required_amount");
                if (kind == "belts" || kind == "lanes") {
                    t.belts = (kind == "lanes") ? amount / 2 : amount;
                    t.beltName = fpProtoName(field(item, "belt_proto"));
                } else {
                    t.rate = perTimescale ? amount / timescale : amount;
                }
            }
            if (!t.name.empty()) plan.targets.push_back(t);
        }
        fpFloor(f["top_floor"], plan);
        if (!plan.lines.empty() || !plan.targets.empty()) r.plans.push_back(std::move(plan)); // skip blank factories
    }
    if (r.plans.empty()) r.error = "The Factory Planner string holds no factories.";
    return r;
}

// ---------------------------------------------------------------------------
// Helmod
// ---------------------------------------------------------------------------

std::vector<ImportedModule> helmodModules(const json& modules) {
    std::vector<ImportedModule> out;
    if (!modules.is_object() && !modules.is_array()) return out;
    // Current: list of {name, quality, amount}. Old: map name -> count.
    bool list = false;
    for (const json* m : elements(modules)) list = list || m->is_object();
    if (list) {
        for (const json* m : elements(modules)) {
            std::string name = text(*m, "name");
            if (!name.empty()) out.push_back({name, number(*m, "amount", number(*m, "value", 1))});
        }
    } else if (modules.is_object()) {
        for (auto it = modules.begin(); it != modules.end(); ++it) {
            if (it.value().is_number()) out.push_back({it.key(), it.value().get<double>()});
        }
    }
    return out;
}

std::vector<const json*> sortedByIndex(const json& map) {
    std::vector<const json*> out = elements(map);
    std::stable_sort(out.begin(), out.end(), [](const json* a, const json* b) {
        return number(*a, "index", 0) < number(*b, "index", 0);
    });
    return out;
}

bool helmodIsBlock(const json& j) {
    return text(j, "class") == "Block" || field(j, "children").is_object() || field(j, "children").is_array();
}

void helmodBlock(const json& block, ImportedPlan& plan) {
    const json& children = block.contains("children") ? block["children"] : field(block, "recipes"); // old: recipes
    for (const json* cp : sortedByIndex(children)) {
        const json& child = *cp;
        if (helmodIsBlock(child)) {
            helmodBlock(child, plan);
            continue;
        }
        ImportedLine l;
        l.recipe = text(child, "name");
        if (l.recipe.empty()) continue;
        std::string type = text(child, "type");
        l.skip = !(type.empty() || type == "recipe"); // resource, fluid, energy, rocket, technology, ...
        l.enabled = number(child, "production", 1) != 0;
        const json& factory = field(child, "factory");
        l.machine = text(factory, "name");
        l.modules = helmodModules(field(factory, "modules"));
        std::vector<const json*> beacons = elements(field(child, "beacons"));
        if (beacons.empty() && field(child, "beacon").is_object()) beacons.push_back(&child["beacon"]); // old: one beacon
        if (!beacons.empty()) {
            const json& b = *beacons.front();
            l.beacon = text(b, "name");
            l.beaconCount = number(b, "amount", 0);
            l.beaconModules = helmodModules(field(b, "modules"));
        }
        plan.lines.push_back(std::move(l));
    }
}

void helmodTargets(const json& block, double time, ImportedPlan& plan) {
    if (field(block, "by_product").is_boolean() && !block["by_product"].get<bool>()) return; // targets are ingredients
    for (const json* pp : elements(field(block, "products"))) {
        const json& p = *pp;
        const json& input = field(p, "input");
        if (!input.is_number() || input.get<double>() <= 0) continue;
        ImportedTarget t;
        t.name = baseName(text(p, "name"));
        t.fluid = text(p, "type") == "fluid";
        t.rate = input.get<double>() / time;
        if (!t.name.empty()) plan.targets.push_back(t);
    }
    if (!plan.targets.empty()) return;
    // No set amount: take the main products the model computed.
    for (const json* pp : elements(field(block, "products"))) {
        const json& p = *pp;
        if (number(p, "state", 0) != 1 || number(p, "count", 0) <= 0) continue;
        ImportedTarget t;
        t.name = baseName(text(p, "name"));
        t.fluid = text(p, "type") == "fluid";
        t.rate = number(p, "count") / time;
        if (!t.name.empty()) plan.targets.push_back(t);
    }
}

ImportResult parseHelmod(const json& model) {
    ImportResult r;
    r.format = "Helmod";
    double time = number(model, "time", 1);
    if (time <= 0) time = 1;
    if (helmodIsBlock(model) && !model.contains("block_root")) { // a copied block
        ImportedPlan plan;
        plan.name = text(model, "name");
        helmodBlock(model, plan);
        helmodTargets(model, time, plan);
        r.plans.push_back(std::move(plan));
    } else if (field(model, "block_root").is_object()) {
        ImportedPlan plan;
        plan.name = text(model, "group");
        if (plan.name.empty()) plan.name = text(model, "id");
        helmodBlock(model["block_root"], plan);
        helmodTargets(model["block_root"], time, plan);
        r.plans.push_back(std::move(plan));
    } else {
        // Older Helmod: blocks side by side, each with its own products.
        for (const json* bp : sortedByIndex(field(model, "blocks"))) {
            ImportedPlan plan;
            plan.name = text(*bp, "name");
            helmodBlock(*bp, plan);
            helmodTargets(*bp, time, plan);
            if (!plan.lines.empty()) r.plans.push_back(std::move(plan));
        }
    }
    if (r.plans.empty() || r.plans.front().lines.empty()) r.error = "The Helmod string holds no recipes.";
    return r;
}

// ---------------------------------------------------------------------------
// YAFC
// ---------------------------------------------------------------------------

// "Recipe.x", "!Recipe.x!normal" or {"target": "Recipe.x", "quality": ...} -> ("Recipe", "x").
std::pair<std::string, std::string> yafcObject(const json& v) {
    std::string s;
    if (v.is_string()) s = v.get<std::string>();
    else if (v.is_object()) s = text(v, "target");
    if (!s.empty() && (s[0] == '!' || s[0] == '@')) {
        size_t n = s.find_first_not_of("!@");
        std::string sep = s.substr(0, n);
        size_t end = s.rfind(sep);
        if (n != std::string::npos && end != std::string::npos && end > n) s = s.substr(n, end - n);
        else if (n != std::string::npos) s = s.substr(n);
    }
    size_t dot = s.find('.');
    if (dot == std::string::npos) return {"", s};
    return {s.substr(0, dot), s.substr(dot + 1)};
}

std::vector<ImportedModule> yafcModules(const json& list) {
    std::vector<ImportedModule> out;
    for (const json* m : elements(list)) {
        auto [type, name] = yafcObject(field(*m, "module"));
        if (!name.empty()) out.push_back({name, number(*m, "fixedCount", 0)});
    }
    return out;
}

void yafcRow(const json& row, ImportedPlan& plan) {
    auto [type, name] = yafcObject(field(row, "recipe"));
    if (!name.empty()) {
        ImportedLine l;
        l.recipe = name;
        l.skip = (type != "Recipe"); // Mechanics (mining, launch, ...), Technology
        l.enabled = flag(row, "enabled", true);
        l.machine = yafcObject(field(row, "entity")).second;
        const json& modules = field(row, "modules");
        l.modules = yafcModules(field(modules, "list"));
        l.beacon = yafcObject(field(modules, "beacon")).second;
        l.beaconModules = yafcModules(field(modules, "beaconList"));
        plan.lines.push_back(std::move(l));
    }
    const json& sub = field(row, "subgroup");
    if (sub.is_object()) {
        for (const json* r : elements(field(sub, "recipes"))) yafcRow(*r, plan);
    }
}

void yafcTable(const json& table, ImportedPlan& plan) {
    for (const json* r : elements(field(table, "recipes"))) yafcRow(*r, plan);
    for (const json* lp : elements(field(table, "links"))) {
        double amount = number(*lp, "amount", 0);
        if (amount <= 0) continue; // < 0: wanted consumption
        auto [type, name] = yafcObject(field(*lp, "goods"));
        if (type != "Item" && type != "Fluid") continue;
        ImportedTarget t;
        t.name = baseName(name);
        t.fluid = (type == "Fluid");
        t.rate = amount;
        plan.targets.push_back(t);
    }
}

void yafcPage(const json& page, ImportResult& r) {
    const json& content = field(page, "content");
    std::string type = text(page, "contentType");
    if (!content.is_object() || (!type.empty() && type.find("ProductionTable") == std::string::npos)) return;
    ImportedPlan plan;
    plan.name = text(page, "name");
    yafcTable(content, plan);
    if (!plan.lines.empty()) r.plans.push_back(std::move(plan));
}

// ---------------------------------------------------------------------------
// Dispatch
// ---------------------------------------------------------------------------

ImportResult fromJson(const json& j) {
    ImportResult r;
    if (j.contains("factories") || j.contains("subfactories")) return parseFactoryPlanner(j);
    if (j.contains("blueprint") || j.contains("blueprint_book") || j.contains("upgrade_planner") || j.contains("deconstruction_planner")) {
        r.error = "That is a Factorio blueprint string, not a production plan.";
        return r;
    }
    r.format = "YAFC";
    if (j.contains("pages")) {
        for (const json* p : elements(j["pages"])) yafcPage(*p, r);
        if (r.plans.empty()) r.error = "The YAFC project has no production table pages with recipes.";
    } else if (j.contains("contentType") || j.contains("content")) {
        yafcPage(j, r);
        if (r.plans.empty()) r.error = "The YAFC page is not a production table, or it is empty.";
    } else if (j.contains("recipes")) {
        ImportedPlan plan;
        yafcTable(j, plan);
        r.plans.push_back(std::move(plan));
    } else if (j.contains("recipe")) { // a copied recipe row
        ImportedPlan plan;
        yafcRow(j, plan);
        r.plans.push_back(std::move(plan));
    } else {
        r.format.clear();
        r.error = "Unknown JSON: not a Factory Planner, Helmod or YAFC export.";
    }
    return r;
}

ImportResult fromDecoded(const std::string& s, int depth);

ImportResult fromText(const std::string& raw, int depth) {
    ImportResult r;
    std::string s = trim(raw);
    if (s.empty()) {
        r.error = "Nothing to import.";
        return r;
    }
    if (s[0] == '{' || s[0] == '[') {
        try {
            return fromJson(json::parse(s));
        } catch (const std::exception& e) {
            r.error = std::string("Not valid JSON: ") + e.what();
            return r;
        }
    }
    if (startsWith(s, "do local") || startsWith(s, "local ")) {
        try {
            return parseHelmod(LuaReader(s).run());
        } catch (const std::exception& e) {
            r.format = "Helmod";
            r.error = e.what();
            return r;
        }
    }
    if (startsWith(s, "YAFC\n") || startsWith(s, "YAFC\r\n")) {
        // Five header lines: YAFC, type, version, two empty.
        size_t p = 0;
        for (int i = 0; i < 5 && p != std::string::npos; ++i) {
            p = s.find('\n', p);
            if (p != std::string::npos) ++p;
        }
        if (p == std::string::npos) {
            r.format = "YAFC";
            r.error = "Broken YAFC share string header.";
            return r;
        }
        return fromText(s.substr(p), depth + 1);
    }
    if (depth > 2) {
        r.error = "Unrecognised data.";
        return r;
    }
    return fromDecoded(s, depth);
}

ImportResult fromDecoded(const std::string& s, int depth) {
    // Exchange strings: base64, maybe with a leading version "0" like
    // blueprints, of zlib (Factorio encode_string) or raw deflate (YAFC).
    std::string compact;
    for (char c : s) if (!std::isspace((unsigned char)c)) compact += c;
    for (int skipVersion = 0; skipVersion < 2; ++skipVersion) {
        if (skipVersion && (compact.empty() || compact[0] != '0')) break;
        QByteArray b64 = QByteArray::fromStdString(compact.substr(skipVersion));
        auto decoded = QByteArray::fromBase64Encoding(b64, QByteArray::AbortOnBase64DecodingErrors);
        if (!decoded || decoded.decoded.isEmpty()) continue;
        std::string out;
        for (int bits : {15, -15}) {
            if (inflateBytes(decoded.decoded, bits, out)) return fromText(out, depth + 1);
        }
    }
    ImportResult r;
    r.error = "Not a Factory Planner, Helmod or YAFC export string (could not decode it).";
    return r;
}

// ---------------------------------------------------------------------------
// Mapping onto data.json
// ---------------------------------------------------------------------------

// Belt speeds (items/s) from game-json/data.json, plus vanilla turbo.
double beltSpeed(const std::string& belt) {
    static const std::unordered_map<std::string, double> speeds = {
        {"transport-belt", 15}, {"fast-transport-belt", 30}, {"express-transport-belt", 45},
        {"turbo-transport-belt", 60}, {"kr-advanced-transport-belt", 60}, {"kr-superior-transport-belt", 90},
        {"se-space-transport-belt", 45}};
    auto it = speeds.find(belt);
    if (it != speeds.end()) return it->second;
    if (startsWith(belt, "se-deep-space-transport-belt")) return 90;
    return 0;
}

std::string targetId(const ImportedTarget& t) { return (t.fluid ? "fluid-" : "item-") + t.name; }

std::string joined(const std::vector<std::string>& v, size_t max = 12) {
    std::string out;
    for (size_t i = 0; i < v.size() && i < max; ++i) out += (i ? ", " : "") + v[i];
    if (v.size() > max) out += ", … (" + std::to_string(v.size() - max) + " more)";
    return out;
}

std::string machineId(const DataProcessor& data, const std::string& recipe, const std::string& entity, bool& known) {
    known = false;
    if (entity.empty()) return "";
    auto producers = data.getProducersForRecipe(recipe);
    MachineInfo info;
    for (const char* prefix : {"item-", "entity-"}) {
        std::string id = prefix + entity;
        if (data.getMachineInfo(id, info)) known = true;
        if (std::find(producers.begin(), producers.end(), id) != producers.end()) return id;
    }
    return "";
}

} // namespace

// ---------------------------------------------------------------------------
// Public
// ---------------------------------------------------------------------------

ImportResult parsePlannerExport(const std::string& input) {
    try {
        return fromText(input, 0);
    } catch (const std::exception& e) {
        ImportResult r;
        r.error = std::string("Could not read the plan: ") + e.what();
        return r;
    }
}

std::vector<std::string> importTargets(const ImportedPlan& plan, const DataProcessor& data) {
    auto buildable = data.getTargetItems();
    std::unordered_set<std::string> ok(buildable.begin(), buildable.end());
    std::vector<std::string> out;
    for (const auto& t : plan.targets) {
        std::string id = targetId(t);
        if (ok.count(id) && std::find(out.begin(), out.end(), id) == out.end()) out.push_back(id);
    }
    return out;
}

PlannerSetup applyImportedPlan(const ImportedPlan& plan, const DataProcessor& data, const std::string& wanted,
                               const std::string& preferredMachine) {
    PlannerSetup s;
    s.options.preferredMachine = preferredMachine;
    s.options.maxDepth = 30; // the source decided the depth: do not cut the tree short

    auto allRecipes = data.getAllRecipeIds();
    std::unordered_set<std::string> recipeSet(allRecipes.begin(), allRecipes.end());
    auto targetList = data.getTargetItems();
    std::unordered_set<std::string> buildable(targetList.begin(), targetList.end());

    // recipe -> items it makes (net), from the planner's index.
    std::unordered_map<std::string, std::vector<std::string>> outputs;
    for (const auto& item : targetList)
        for (const auto& r : data.getRecipesForItem(item, true)) outputs[r].push_back(item);

    // ---- lines ----
    std::vector<std::string> missingRecipes, kept, skipped, disabled;
    for (const auto& line : plan.lines) {
        if (line.skip) { skipped.push_back(line.recipe); continue; }
        if (!line.enabled) { disabled.push_back(line.recipe); continue; }
        if (!recipeSet.count(line.recipe)) {
            if (std::find(missingRecipes.begin(), missingRecipes.end(), line.recipe) == missingRecipes.end())
                missingRecipes.push_back(line.recipe);
            continue;
        }
        if (std::find(kept.begin(), kept.end(), line.recipe) != kept.end()) continue; // FP allows repeats
        kept.push_back(line.recipe);

        bool known = false;
        std::string machine = machineId(data, line.recipe, line.machine, known);
        if (!machine.empty()) s.options.machineChoices[line.recipe] = machine;
        else if (!line.machine.empty())
            s.notes.push_back(known ? line.machine + " cannot make " + line.recipe + " in this data; the planner picks a machine."
                                    : "Unknown machine " + line.machine + " for " + line.recipe + "; the planner picks one.");

        ImportedModules mods;
        for (const auto& m : line.modules) mods.modules.push_back({"item-" + m.name, m.count});
        if (!line.beacon.empty()) {
            mods.beacon = "item-" + line.beacon;
            mods.beaconCount = line.beaconCount;
            for (const auto& m : line.beaconModules) mods.beaconModules.push_back({"item-" + m.name, m.count});
        }
        if (!mods.modules.empty() || !mods.beacon.empty()) s.modules[line.recipe] = mods;

        // Recipe choices: the first line making an item wins.
        for (const auto& item : outputs[line.recipe]) {
            auto it = s.options.recipeChoices.find(item);
            if (it == s.options.recipeChoices.end()) s.options.recipeChoices[item] = line.recipe;
            else if (it->second != line.recipe)
                s.notes.push_back(data.getItemName(item) + " is made by " + it->second + " and " + line.recipe + "; using " + it->second + ".");
        }
    }
    if (!skipped.empty()) s.notes.push_back("Skipped (mining, pumping, power, rockets): " + joined(skipped));
    if (!disabled.empty()) s.notes.push_back("Skipped (disabled in the source): " + joined(disabled));
    if (!s.modules.empty())
        s.notes.push_back("Modules / beacons read for " + std::to_string(s.modules.size()) + " recipes (kept; not used by the layout yet).");

    // ---- targets ----
    std::vector<std::string> missingItems;
    const ImportedTarget* target = nullptr;
    for (const auto& t : plan.targets) {
        std::string id = targetId(t);
        if (buildable.count(id)) {
            if (!target && (wanted.empty() || wanted == id)) target = &t;
        } else if (!data.isRawItem(id)) {
            IconCoords c;
            if (!data.getItemIcon(id, c)) missingItems.push_back(id);
            else s.notes.push_back("Nothing in this data makes " + data.getItemName(id) + "; not a target.");
        }
    }

    if (!missingRecipes.empty() || !missingItems.empty()) {
        s.error = "Not in game-json/data.json (different mods or versions?):";
        if (!missingRecipes.empty()) s.error += "\n  recipes: " + joined(missingRecipes, 40);
        if (!missingItems.empty()) s.error += "\n  items: " + joined(missingItems, 40);
        return s;
    }

    if (target) {
        s.targetItem = targetId(*target);
        s.rate = target->rate;
    } else if (!wanted.empty() && buildable.count(wanted)) {
        s.targetItem = wanted;
    } else if (!kept.empty() && !outputs[kept.front()].empty()) {
        // No usable target given (e.g. a single YAFC row): the first line's product.
        s.targetItem = outputs[kept.front()].front();
        s.notes.push_back("No target amount in the plan; using " + data.getItemName(s.targetItem) + " at 1 /s.");
        s.rate = 1;
    } else {
        s.error = "The plan names no product FBPG can build.";
        return s;
    }
    if (!s.options.recipeChoices.count(s.targetItem))
        s.notes.push_back("No line of the plan makes " + data.getItemName(s.targetItem) + "; the planner picks its recipe.");

    std::vector<std::string> others;
    for (const auto& id : importTargets(plan, data))
        if (id != s.targetItem) others.push_back(data.getItemName(id));
    if (!others.empty()) s.notes.push_back("Other products of the plan (FBPG lays out one at a time): " + joined(others));

    // ---- rate ----
    if (target && target->rate <= 0 && target->belts > 0) {
        double speed = beltSpeed(target->beltName);
        if (speed <= 0) {
            speed = 15;
            s.notes.push_back("Unknown belt " + target->beltName + "; counting it as 15 /s.");
        }
        s.rate = target->belts * speed;
    }
    if (target && target->rate <= 0 && target->machines > 0) {
        ProductionPlan probe = data.planProduction(s.targetItem, 1.0, s.options);
        for (const auto& st : probe.stages)
            if (st.itemId == s.targetItem && st.machinesExact > 0) s.rate = target->machines / st.machinesExact;
    }
    if (s.rate <= 0) {
        s.rate = 1;
        s.notes.push_back("No usable amount for the target; using 1 /s.");
    }
    if (s.rate < 0.01 || s.rate > 10000) {
        s.notes.push_back("Rate " + std::to_string(s.rate) + " /s is outside 0.01–10000 /s; clamped.");
        s.rate = std::clamp(s.rate, 0.01, 10000.0);
    }

    // ---- inputs: what the plan does not make itself comes from outside ----
    std::unordered_set<std::string> produced;
    for (const auto& [item, recipe] : s.options.recipeChoices) produced.insert(item);
    ProductionPlan result;
    for (int pass = 0; pass < 10; ++pass) {
        result = data.planProduction(s.targetItem, s.rate, s.options);
        if (!result.valid) break;
        bool changed = false;
        for (const auto& st : result.stages) {
            if (st.itemId != s.targetItem && !produced.count(st.itemId) && s.options.suppliedItems.insert(st.itemId).second) changed = true;
        }
        if (!changed) break;
    }
    if (!result.valid) {
        s.error = result.error.empty() ? "The planner could not build this plan." : result.error;
        return s;
    }
    std::unordered_set<std::string> used;
    for (const auto& st : result.stages) used.insert(st.recipeId);
    std::vector<std::string> unused;
    for (const auto& r : kept)
        if (!used.count(r)) unused.push_back(r);
    if (!unused.empty())
        s.notes.push_back("Lines not needed for " + data.getItemName(s.targetItem) + ": " + joined(unused));
    s.valid = true;
    return s;
}

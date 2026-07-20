#include "netlist.hpp"

#include <cctype>
#include <cstdint>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace rtlquery {
namespace {
constexpr long long max_ff_bits = 2'048;
constexpr long long max_mem_bits = 32'768;
constexpr long long max_mem_count = 8;
constexpr long long max_mem_words = 1'024;
constexpr long long max_mem_width = 64;
constexpr long long max_arith_cells = 32;

// minimal json reader (no need for external lib)
struct Json {
    enum class Kind { Null, Bool, Num, Str, Arr, Obj };
    Kind kind = Kind::Null;
    bool boolean = false;
    double number = 0.0;
    std::string text;
    std::vector<Json> items;
    std::map<std::string, Json> fields;

    [[nodiscard]]
    const Json* find(const std::string& key) const {
        if (kind != Kind::Obj) {
            return nullptr;
        }
        const auto it = fields.find(key);
        return it == fields.end() ? nullptr : &it->second;
    }
};

class JsonParser {
public:
    explicit JsonParser(const std::string& text) : s_{text} {}

    Json parse() { return value(); }

private:
    const std::string& s_;
    std::size_t i_ = 0;

    [[noreturn]] static void fail(const char* what) {
        throw std::runtime_error{std::string{"bad JSON: "} + what};
    }

    void skip_ws() {
        while (i_ < s_.size() &&
               std::isspace(static_cast<unsigned char>(s_[i_]))) {
            ++i_;
        }
    }

    char peek() {
        skip_ws();
        if (i_ >= s_.size()) {
            fail("unexpected end of input");
        }
        return s_[i_];
    }

    void expect(char c) {
        if (peek() != c) {
            fail("unexpected character");
        }
        ++i_;
    }

    void literal(const char* word) {
        skip_ws();
        for (const char* p = word; *p != '\0'; ++p, ++i_) {
            if (i_ >= s_.size() || s_[i_] != *p) {
                fail("bad literal");
            }
        }
    }

    std::string string_value() {
        expect('"');
        std::string out;
        while (true) {
            if (i_ >= s_.size()) {
                fail("unterminated string");
            }
            const char c = s_[i_++];
            if (c == '"') {
                return out;
            }
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (i_ >= s_.size()) {
                fail("unterminated escape");
            }
            const char e = s_[i_++];
            switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u':
                    if (i_ + 4 > s_.size()) {
                        fail("bad unicode escape");
                    }
                    i_ += 4;
                    out.push_back('?');
                    break;
                default: fail("unknown escape");
            }
        }
    }

    Json number_value() {
        skip_ws();
        const std::size_t start = i_;
        if (i_ < s_.size() && (s_[i_] == '-' || s_[i_] == '+')) {
            ++i_;
        }
        while (i_ < s_.size() &&
               (std::isdigit(static_cast<unsigned char>(s_[i_])) ||
                s_[i_] == '.' || s_[i_] == 'e' || s_[i_] == 'E' ||
                s_[i_] == '-' || s_[i_] == '+')) {
            ++i_;
        }
        if (i_ == start) {
            fail("bad number");
        }
        Json v;
        v.kind = Json::Kind::Num;
        v.number = std::stod(s_.substr(start, i_ - start));
        return v;
    }

    Json value() {
        switch (peek()) {
            case '{': return object_value();
            case '[': return array_value();
            case '"': {
                Json v;
                v.kind = Json::Kind::Str;
                v.text = string_value();
                return v;
            }
            case 't': {
                literal("true");
                Json v;
                v.kind = Json::Kind::Bool;
                v.boolean = true;
                return v;
            }
            case 'f': {
                literal("false");
                Json v;
                v.kind = Json::Kind::Bool;
                return v;
            }
            case 'n': {
                literal("null");
                return {};
            }
            default: return number_value();
        }
    }

    Json object_value() {
        expect('{');
        Json v;
        v.kind = Json::Kind::Obj;
        if (peek() == '}') {
            ++i_;
            return v;
        }
        while (true) {
            std::string key = string_value();
            expect(':');
            v.fields.emplace(std::move(key), value());
            const char c = peek();
            ++i_;
            if (c == '}') {
                return v;
            }
            if (c != ',') {
                fail("expected , or } in object");
            }
        }
    }

    Json array_value() {
        expect('[');
        Json v;
        v.kind = Json::Kind::Arr;
        if (peek() == ']') {
            ++i_;
            return v;
        }
        while (true) {
            v.items.push_back(value());
            const char c = peek();
            ++i_;
            if (c == ']') {
                return v;
            }
            if (c != ',') {
                fail("expected , or ] in array");
            }
        }
    }
};

// yosys returns integers or bit strings
long long param_value(const Json& v) {
    if (v.kind == Json::Kind::Num) {
        return static_cast<long long>(v.number);
    }
    if (v.kind == Json::Kind::Str) {
        long long out = 0;
        for (const char c : v.text) {
            if (c != '0' && c != '1') {
                return -1;
            }
            if (out >= (1LL << 40)) {
                return 1LL << 40;
            }
            out = out * 2 + (c == '1' ? 1 : 0);
        }
        return out;
    }
    return -1;
}

bool is_dff_type(const std::string& type) {
    static const std::set<std::string> dffs{
        "$dff", "$dffe", "$adff", "$adffe", "$sdff", "$sdffe",
        "$aldff", "$aldffe", "$dffsr", "$dffsre",
    };
    return dffs.count(type) > 0;
}

bool is_latch_type(const std::string& type) {
    static const std::set<std::string> latches{
        "$dlatch", "$adlatch", "$dlatchsr", "$sr",
    };
    return latches.count(type) > 0;
}

bool is_mem_type(const std::string& type) {
    return type == "$mem" || type == "$mem_v2";
}

bool is_arith_type(const std::string& type) {
    static const std::set<std::string> arith{
        "$mul", "$div", "$mod", "$divfloor", "$modfloor", "$pow",
    };
    return arith.count(type) > 0;
}
} // namespace

NetlistVerdict check_netlist(const std::string& json_text) {
    Json root;
    try {
        root = JsonParser{json_text}.parse();
    } catch (const std::exception&) {
        return {false, "internal error: could not parse the synthesized netlist"};
    }

    const Json* modules = root.find("modules");
    const Json* mod = modules ? modules->find("trading_agent") : nullptr;
    if (mod == nullptr || mod->find("ports") == nullptr) {
        return {false, "internal error: synthesized netlist has no trading_agent module"};
    }

    std::set<long long> input_bits;
    std::map<long long, const std::string*> driver;

    const Json* cells = mod->find("cells");
    long long ff_bits = 0;
    long long mem_bits = 0;
    long long mem_count = 0;
    long long arith_cells = 0;

    if (cells != nullptr && cells->kind == Json::Kind::Obj) {
        for (const auto& [name, cell] : cells->fields) {
            const Json* type_v = cell.find("type");
            if (type_v == nullptr || type_v->kind != Json::Kind::Str) {
                continue;
            }
            const std::string& type = type_v->text;

            const Json* dirs = cell.find("port_directions");
            const Json* conns = cell.find("connections");
            if (dirs != nullptr && conns != nullptr) {
                for (const auto& [port, dir] : dirs->fields) {
                    if (dir.kind != Json::Kind::Str ||
                        dir.text != "output") {
                        continue;
                    }
                    const Json* bits = conns->find(port);
                    if (bits == nullptr) {
                        continue;
                    }
                    for (const Json& bit : bits->items) {
                        if (bit.kind == Json::Kind::Num) {
                            driver[static_cast<long long>(bit.number)] =
                                &type_v->text;
                        }
                    }
                }
            }

            if (is_dff_type(type)) {
                const Json* q = conns ? conns->find("Q") : nullptr;
                ff_bits += q ? static_cast<long long>(q->items.size()) : 0;
            } else if (is_mem_type(type)) {
                ++mem_count;
                const Json* params = cell.find("parameters");
                const long long words =
                    params && params->find("SIZE")
                        ? param_value(*params->find("SIZE")) : -1;
                const long long width =
                    params && params->find("WIDTH")
                        ? param_value(*params->find("WIDTH")) : -1;
                if (words > max_mem_words) {
                    return {false,
                            "a memory is too deep (" + std::to_string(words) +
                            " > " + std::to_string(max_mem_words) +
                            " words)"};
                }
                if (width > max_mem_width) {
                    return {false,
                            "a memory is too wide (" + std::to_string(width) +
                            " > " + std::to_string(max_mem_width) +
                            " bits per word)"};
                }
                if (words > 0 && width > 0) {
                    mem_bits += words * width;
                }
            } else if (is_arith_type(type)) {
                ++arith_cells;
            }
        }
    }

    // ensure everything is registered
    const Json* ports = mod->find("ports");
    for (const auto& [name, port] : ports->fields) {
        const Json* dir = port.find("direction");
        const Json* bits = port.find("bits");
        if (dir == nullptr || dir->kind != Json::Kind::Str ||
            dir->text != "input" || bits == nullptr) {
            continue;
        }
        for (const Json& bit : bits->items) {
            if (bit.kind == Json::Kind::Num) {
                input_bits.insert(static_cast<long long>(bit.number));
            }
        }
    }

    for (const auto& [name, port] : ports->fields) {
        const Json* dir = port.find("direction");
        const Json* bits = port.find("bits");
        if (dir == nullptr || dir->kind != Json::Kind::Str ||
            dir->text != "output" || bits == nullptr) {
            continue;
        }
        for (const Json& bit : bits->items) {
            if (bit.kind == Json::Kind::Str) {
                continue; 
            }
            const long long id = static_cast<long long>(bit.number);
            if (input_bits.count(id) > 0) {
                return {false,
                        "output '" + name + "' is wired directly to an "
                        "input: every output must come from a register "
                        "(always @(posedge clk) ... <=)"};
            }
            const auto it = driver.find(id);
            if (it == driver.end()) {
                return {false,
                        "output '" + name + "' is not driven by a register "
                        "(every output must come from always @(posedge clk) "
                        "with non-blocking assignments)"};
            }
            const std::string& type = *it->second;
            if (is_dff_type(type)) {
                continue;
            }
            if (is_latch_type(type)) {
                return {false,
                        "output '" + name + "' is driven by a latch: use "
                        "always @(posedge clk) with non-blocking "
                        "assignments, and cover every branch"};
            }
            return {false,
                    "output '" + name + "' is combinational (driven by " +
                    type + " logic): every output must come from a register "
                    "(always @(posedge clk) ... <=)"};
        }
    }

    if (ff_bits > max_ff_bits) {
        return {false,
                "design exceeds the flip-flop budget (" +
                std::to_string(ff_bits) + " > " +
                std::to_string(max_ff_bits) + " bits)"};
    }
    if (mem_count > max_mem_count) {
        return {false,
                "design uses too many memories (" +
                std::to_string(mem_count) + " > " +
                std::to_string(max_mem_count) + ")"};
    }
    if (mem_bits > max_mem_bits) {
        return {false,
                "design exceeds the memory budget (" +
                std::to_string(mem_bits) + " > " +
                std::to_string(max_mem_bits) + " bits)"};
    }
    if (arith_cells > max_arith_cells) {
        return {false,
                "design uses too many multiply/divide units (" +
                std::to_string(arith_cells) + " > " +
                std::to_string(max_arith_cells) + ")"};
    }

    return {true, ""};
}
} // namespace rtlquery

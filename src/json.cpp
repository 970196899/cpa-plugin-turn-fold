#include "json.hpp"

#include <cctype>
#include <charconv>
#include <cstdio>

namespace xctf {

// Zero-allocation iterative destruction using intrusive next_free links.
// Guaranteed noexcept: never allocates memory, never recurses, safe for arbitrary nesting depth.
void JsonValue::clear_iterative() noexcept {
    ArrayNode* arr_head = nullptr;
    ObjectNode* obj_head = nullptr;

    auto detach = [&](JsonValue& node) noexcept {
        if (node.arr_node) {
            node.arr_node->next_free = arr_head;
            arr_head = node.arr_node;
            node.arr_node = nullptr;
        }
        if (node.obj_node) {
            node.obj_node->next_free = obj_head;
            obj_head = node.obj_node;
            node.obj_node = nullptr;
        }
        node.type = Type::Null;
        node.bool_val = false;
        node.str_val.clear();
    };

    detach(*this);

    while (arr_head != nullptr || obj_head != nullptr) {
        if (arr_head != nullptr) {
            ArrayNode* a = arr_head;
            arr_head = a->next_free;
            a->next_free = nullptr;
            for (auto& elem : a->items) {
                detach(elem);
            }
            delete a;
        } else {
            ObjectNode* o = obj_head;
            obj_head = o->next_free;
            o->next_free = nullptr;
            for (auto& kv : o->items) {
                detach(kv.second);
            }
            delete o;
        }
    }
}

JsonValue::~JsonValue() {
    clear_iterative();
}

JsonValue::JsonValue(const JsonValue& other) {
    // Iterative deep copy to avoid stack overflow on deep trees.
    // Catch any allocation exception and clean up partial subtree with zero-allocation clear_iterative()
    // because C++ does not invoke ~JsonValue() if a constructor exits via exception.
    try {
        struct CopyTask {
            const JsonValue* src;
            JsonValue* dst;
        };
        std::vector<CopyTask> stack;
        stack.push_back({&other, this});
        while (!stack.empty()) {
            CopyTask task = stack.back();
            stack.pop_back();
            task.dst->type = task.src->type;
            task.dst->bool_val = task.src->bool_val;
            task.dst->str_val = task.src->str_val;
            if (task.src->type == Type::Array) {
                task.dst->arr_node = new ArrayNode();
                if (task.src->arr_node) {
                    const auto& src_items = task.src->arr_node->items;
                    auto& dst_items = task.dst->arr_node->items;
                    dst_items.resize(src_items.size());
                    for (size_t i = 0; i < src_items.size(); ++i) {
                        stack.push_back({&src_items[i], &dst_items[i]});
                    }
                }
            } else if (task.src->type == Type::Object) {
                task.dst->obj_node = new ObjectNode();
                if (task.src->obj_node) {
                    const auto& src_items = task.src->obj_node->items;
                    auto& dst_items = task.dst->obj_node->items;
                    dst_items.resize(src_items.size());
                    for (size_t i = 0; i < src_items.size(); ++i) {
                        dst_items[i].first = src_items[i].first;
                        stack.push_back({&src_items[i].second, &dst_items[i].second});
                    }
                }
            }
        }
    } catch (...) {
        clear_iterative();
        throw;
    }
}

JsonValue& JsonValue::operator=(const JsonValue& other) {
    if (this == &other) {
        return *this;
    }
    JsonValue copy(other);
    *this = std::move(copy);
    return *this;
}

JsonValue::JsonValue(JsonValue&& other) noexcept
    : type(other.type),
      bool_val(other.bool_val),
      str_val(std::move(other.str_val)),
      arr_node(other.arr_node),
      obj_node(other.obj_node) {
    other.type = Type::Null;
    other.bool_val = false;
    other.arr_node = nullptr;
    other.obj_node = nullptr;
}

JsonValue& JsonValue::operator=(JsonValue&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    clear_iterative();
    type = other.type;
    bool_val = other.bool_val;
    str_val = std::move(other.str_val);
    arr_node = other.arr_node;
    obj_node = other.obj_node;
    other.type = Type::Null;
    other.bool_val = false;
    other.arr_node = nullptr;
    other.obj_node = nullptr;
    return *this;
}

JsonValue JsonValue::make_null() {
    return JsonValue();
}

JsonValue JsonValue::make_bool(bool b) {
    JsonValue v;
    v.type = Type::Bool;
    v.bool_val = b;
    return v;
}

JsonValue JsonValue::make_int(int64_t n) {
    JsonValue v;
    v.type = Type::Number;
    v.str_val = std::to_string(n);
    return v;
}

JsonValue JsonValue::make_uint(uint64_t n) {
    JsonValue v;
    v.type = Type::Number;
    v.str_val = std::to_string(n);
    return v;
}

JsonValue JsonValue::make_number_raw(std::string raw) {
    JsonValue v;
    v.type = Type::Number;
    v.str_val = std::move(raw);
    return v;
}

JsonValue JsonValue::make_string(std::string s) {
    JsonValue v;
    v.type = Type::String;
    v.str_val = std::move(s);
    return v;
}

JsonValue JsonValue::make_array() {
    JsonValue v;
    v.type = Type::Array;
    v.arr_node = new ArrayNode();
    return v;
}

JsonValue JsonValue::make_object() {
    JsonValue v;
    v.type = Type::Object;
    v.obj_node = new ObjectNode();
    return v;
}

const JsonValue::ArrayType& JsonValue::as_array() const {
    static const ArrayType kEmpty;
    return arr_node ? arr_node->items : kEmpty;
}

JsonValue::ArrayType& JsonValue::as_array() {
    if (!arr_node) {
        arr_node = new ArrayNode();
    }
    return arr_node->items;
}

const JsonValue::ObjectType& JsonValue::as_object() const {
    static const ObjectType kEmpty;
    return obj_node ? obj_node->items : kEmpty;
}

JsonValue::ObjectType& JsonValue::as_object() {
    if (!obj_node) {
        obj_node = new ObjectNode();
    }
    return obj_node->items;
}

bool JsonValue::as_int64(int64_t& out) const {
    if (type != Type::Number || str_val.empty()) {
        return false;
    }
    int64_t val = 0;
    const char* begin = str_val.data();
    const char* end = begin + str_val.size();
    auto res = std::from_chars(begin, end, val);
    if (res.ec != std::errc() || res.ptr != end) {
        return false;
    }
    out = val;
    return true;
}

const JsonValue* JsonValue::find(std::string_view key) const {
    if (type != Type::Object || !obj_node) {
        return nullptr;
    }
    for (const auto& kv : obj_node->items) {
        if (kv.first == key) {
            return &kv.second;
        }
    }
    return nullptr;
}

JsonValue* JsonValue::find(std::string_view key) {
    if (type != Type::Object || !obj_node) {
        return nullptr;
    }
    for (auto& kv : obj_node->items) {
        if (kv.first == key) {
            return &kv.second;
        }
    }
    return nullptr;
}

void JsonValue::set(std::string key, JsonValue val) {
    if (type != Type::Object) {
        clear_iterative();
        type = Type::Object;
        obj_node = new ObjectNode();
    } else if (!obj_node) {
        obj_node = new ObjectNode();
    }
    for (auto& kv : obj_node->items) {
        if (kv.first == key) {
            kv.second = std::move(val);
            return;
        }
    }
    obj_node->items.emplace_back(std::move(key), std::move(val));
}

namespace {

bool is_ws(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

void append_utf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

bool parse_hex4(std::string_view input, size_t& pos, uint16_t& out) {
    if (pos + 4 > input.size()) {
        return false;
    }
    uint16_t v = 0;
    for (int i = 0; i < 4; ++i) {
        int h = hex_val(input[pos + i]);
        if (h < 0) {
            return false;
        }
        v = static_cast<uint16_t>((v << 4) | h);
    }
    pos += 4;
    out = v;
    return true;
}

bool read_string(std::string_view input, size_t& pos, std::string* out, std::string* err) {
    auto fail = [&](const char* msg) {
        if (err) *err = msg;
        return false;
    };
    if (pos >= input.size() || input[pos] != '"') {
        return fail("expected '\"'");
    }
    ++pos;
    if (out) out->clear();
    const auto append = [out](char c) { if (out) out->push_back(c); };
    while (pos < input.size()) {
        unsigned char c = static_cast<unsigned char>(input[pos++]);
        if (c == '"') {
            return true;
        }
        if (c < 0x20) {
            return fail("unescaped control character in string");
        }
        if (c != '\\') {
            append(static_cast<char>(c));
            continue;
        }
        if (pos >= input.size()) {
            return fail("unterminated escape sequence");
        }
        char esc = input[pos++];
        switch (esc) {
            case '"': append('"'); break;
            case '\\': append('\\'); break;
            case '/': append('/'); break;
            case 'b': append('\b'); break;
            case 'f': append('\f'); break;
            case 'n': append('\n'); break;
            case 'r': append('\r'); break;
            case 't': append('\t'); break;
            case 'u': {
                uint16_t u1 = 0;
                if (!parse_hex4(input, pos, u1)) {
                    return fail("invalid \\uXXXX escape");
                }
                if (u1 >= 0xD800 && u1 <= 0xDBFF) {
                    if (pos + 2 > input.size() || input[pos] != '\\' || input[pos + 1] != 'u') {
                        return fail("lone high surrogate");
                    }
                    pos += 2;
                    uint16_t u2 = 0;
                    if (!parse_hex4(input, pos, u2) || u2 < 0xDC00 || u2 > 0xDFFF) {
                        return fail("invalid low surrogate");
                    }
                    uint32_t cp = 0x10000 + ((static_cast<uint32_t>(u1 - 0xD800) << 10) |
                                             static_cast<uint32_t>(u2 - 0xDC00));
                    if (out) append_utf8(*out, cp);
                } else if (u1 >= 0xDC00 && u1 <= 0xDFFF) {
                    return fail("lone low surrogate");
                } else {
                    if (out) append_utf8(*out, u1);
                }
                break;
            }
            default:
                return fail("invalid escape character");
        }
    }
    return fail("unterminated string");
}

bool parse_string(std::string_view input, size_t& pos, std::string& out, std::string* err) {
    return read_string(input, pos, &out, err);
}

bool read_number(std::string_view input, size_t& pos, std::string* raw, std::string* err) {
    auto fail = [&](const char* msg) {
        if (err) *err = msg;
        return false;
    };
    const size_t start = pos;
    if (pos < input.size() && input[pos] == '-') {
        ++pos;
    }
    if (pos >= input.size()) {
        return fail("unexpected end of number");
    }
    if (input[pos] == '0') {
        ++pos;
        if (pos < input.size() && input[pos] >= '0' && input[pos] <= '9') {
            return fail("leading zero in number");
        }
    } else if (input[pos] >= '1' && input[pos] <= '9') {
        while (pos < input.size() && input[pos] >= '0' && input[pos] <= '9') {
            ++pos;
        }
    } else {
        return fail("invalid number");
    }

    if (pos < input.size() && input[pos] == '.') {
        ++pos;
        if (pos >= input.size() || input[pos] < '0' || input[pos] > '9') {
            return fail("invalid fractional number");
        }
        while (pos < input.size() && input[pos] >= '0' && input[pos] <= '9') {
            ++pos;
        }
    }

    if (pos < input.size() && (input[pos] == 'e' || input[pos] == 'E')) {
        ++pos;
        if (pos < input.size() && (input[pos] == '+' || input[pos] == '-')) {
            ++pos;
        }
        if (pos >= input.size() || input[pos] < '0' || input[pos] > '9') {
            return fail("invalid exponent in number");
        }
        while (pos < input.size() && input[pos] >= '0' && input[pos] <= '9') {
            ++pos;
        }
    }

    if (raw) raw->assign(input.substr(start, pos - start));
    return true;
}

bool parse_number(std::string_view input, size_t& pos, std::string& raw, std::string* err) {
    return read_number(input, pos, &raw, err);
}

void write_escaped_string(std::string_view s, std::string& out) {
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[7];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
}

} // namespace

bool decode_json_string_token(std::string_view token, std::string& out) {
    size_t pos = 0;
    return parse_string(token, pos, out, nullptr) && pos == token.size();
}

bool walk_json_tokens(std::string_view input, const JsonTokenVisitor& visit) {
    using K = JsonTokenKind;
    size_t pos = 0;
    const auto skip_ws = [&] { while (pos < input.size() && is_ws(input[pos])) ++pos; };
    const auto peek = [&] { return pos < input.size() ? input[pos] : '\0'; };
    const auto emit_string = [&](K kind) {
        const auto begin = pos;
        return read_string(input, pos, nullptr, nullptr) && visit(kind, input.substr(begin, pos - begin));
    };
    const auto emit_key = [&] {
        if (!emit_string(K::Key)) return false;
        skip_ws();
        if (peek() != ':') return false;
        ++pos;
        return true;
    };
    std::vector<char> closing;
    bool value = true;
    for (;;) {
        skip_ws();
        if (value) {
            const char c = peek();
            if (c == '{' || c == '[') {
                const bool object = c == '{';
                const char end = object ? '}' : ']';
                if (!visit(object ? K::ObjectStart : K::ArrayStart, {})) return false;
                ++pos;
                skip_ws();
                if (peek() == end) {
                    ++pos;
                    if (!visit(object ? K::ObjectEnd : K::ArrayEnd, {})) return false;
                } else {
                    closing.push_back(end);
                    if (object && !emit_key()) return false;
                    continue;
                }
            } else if (c == '"') {
                if (!emit_string(K::String)) return false;
            } else {
                const auto begin = pos;
                if (c == '-' || (c >= '0' && c <= '9')) {
                    if (!read_number(input, pos, nullptr, nullptr)) return false;
                } else {
                    const std::string_view literal = c == 't' ? "true" : c == 'f' ? "false" : c == 'n' ? "null" : "";
                    if (literal.empty() || input.substr(pos, literal.size()) != literal) return false;
                    pos += literal.size();
                }
                if (!visit(K::Scalar, input.substr(begin, pos - begin))) return false;
            }
            value = false;
        } else {
            if (closing.empty()) return pos == input.size();
            const char end = closing.back();
            const bool object = end == '}';
            if (peek() == end) {
                ++pos;
                closing.pop_back();
                if (!visit(object ? K::ObjectEnd : K::ArrayEnd, {})) return false;
            } else if (peek() == ',') {
                ++pos;
                skip_ws();
                if (object && !emit_key()) return false;
                value = true;
            } else {
                return false;
            }
        }
    }
}

bool json_parse(std::string_view input, JsonValue& out, std::string* err) {
    out.clear_iterative();
    if (err) {
        err->clear();
    }
    auto fail = [&](const char* msg) {
        out.clear_iterative();
        if (err) *err = msg;
        return false;
    };

    size_t pos = 0;
    auto skip_ws = [&]() {
        while (pos < input.size() && is_ws(input[pos])) {
            ++pos;
        }
    };

    enum class FrameKind { Array, Object };
    struct Frame {
        FrameKind kind;
        JsonValue container;
        std::string pending_key;
    };

    std::vector<Frame> stack;
    bool expecting_value = true;
    JsonValue root;
    bool has_root = false;

    auto attach_value = [&](JsonValue val) -> bool {
        if (stack.empty()) {
            if (has_root) {
                return fail("unexpected extra root value");
            }
            root = std::move(val);
            has_root = true;
            return true;
        }
        Frame& top = stack.back();
        if (top.kind == FrameKind::Array) {
            top.container.as_array().push_back(std::move(val));
        } else {
            top.container.as_object().emplace_back(std::move(top.pending_key), std::move(val));
            top.pending_key.clear();
        }
        return true;
    };

    while (true) {
        skip_ws();
        if (expecting_value) {
            if (pos >= input.size()) {
                return fail("unexpected end of input");
            }
            char c = input[pos];
            if (c == '{') {
                ++pos;
                skip_ws();
                if (pos < input.size() && input[pos] == '}') {
                    ++pos;
                    if (!attach_value(JsonValue::make_object())) return false;
                    expecting_value = false;
                    continue;
                }
                Frame f;
                f.kind = FrameKind::Object;
                f.container = JsonValue::make_object();
                if (!parse_string(input, pos, f.pending_key, err)) {
                    return false;
                }
                skip_ws();
                if (pos >= input.size() || input[pos] != ':') {
                    return fail("expected ':' after object key");
                }
                ++pos;
                stack.push_back(std::move(f));
                expecting_value = true;
                continue;
            }
            if (c == '[') {
                ++pos;
                skip_ws();
                if (pos < input.size() && input[pos] == ']') {
                    ++pos;
                    if (!attach_value(JsonValue::make_array())) return false;
                    expecting_value = false;
                    continue;
                }
                Frame f;
                f.kind = FrameKind::Array;
                f.container = JsonValue::make_array();
                stack.push_back(std::move(f));
                expecting_value = true;
                continue;
            }
            if (c == '"') {
                std::string s;
                if (!parse_string(input, pos, s, err)) {
                    return false;
                }
                if (!attach_value(JsonValue::make_string(std::move(s)))) return false;
                expecting_value = false;
                continue;
            }
            if (c == 't') {
                if (input.substr(pos, 4) != "true") {
                    return fail("invalid literal");
                }
                pos += 4;
                if (!attach_value(JsonValue::make_bool(true))) return false;
                expecting_value = false;
                continue;
            }
            if (c == 'f') {
                if (input.substr(pos, 5) != "false") {
                    return fail("invalid literal");
                }
                pos += 5;
                if (!attach_value(JsonValue::make_bool(false))) return false;
                expecting_value = false;
                continue;
            }
            if (c == 'n') {
                if (input.substr(pos, 4) != "null") {
                    return fail("invalid literal");
                }
                pos += 4;
                if (!attach_value(JsonValue::make_null())) return false;
                expecting_value = false;
                continue;
            }
            if (c == '-' || (c >= '0' && c <= '9')) {
                std::string raw;
                if (!parse_number(input, pos, raw, err)) {
                    return false;
                }
                if (!attach_value(JsonValue::make_number_raw(std::move(raw)))) return false;
                expecting_value = false;
                continue;
            }
            return fail("unexpected token");
        } else {
            if (stack.empty()) {
                if (pos != input.size()) {
                    return fail("trailing characters after JSON value");
                }
                out = std::move(root);
                return true;
            }
            if (pos >= input.size()) {
                return fail("unclosed container");
            }
            char c = input[pos];
            Frame& top = stack.back();
            if (top.kind == FrameKind::Array) {
                if (c == ',') {
                    ++pos;
                    expecting_value = true;
                    continue;
                }
                if (c == ']') {
                    ++pos;
                    JsonValue finished = std::move(top.container);
                    stack.pop_back();
                    if (!attach_value(std::move(finished))) return false;
                    expecting_value = false;
                    continue;
                }
                return fail("expected ',' or ']' in array");
            } else {
                if (c == ',') {
                    ++pos;
                    skip_ws();
                    if (!parse_string(input, pos, top.pending_key, err)) {
                        return false;
                    }
                    skip_ws();
                    if (pos >= input.size() || input[pos] != ':') {
                        return fail("expected ':' after object key");
                    }
                    ++pos;
                    expecting_value = true;
                    continue;
                }
                if (c == '}') {
                    ++pos;
                    JsonValue finished = std::move(top.container);
                    stack.pop_back();
                    if (!attach_value(std::move(finished))) return false;
                    expecting_value = false;
                    continue;
                }
                return fail("expected ',' or '}' in object");
            }
        }
    }
}

std::string json_stringify(const JsonValue& v) {
    std::string out;
    struct Frame {
        const JsonValue* node;
        size_t index;
        bool opened;
    };
    std::vector<Frame> stack;
    stack.push_back({&v, 0, false});

    while (!stack.empty()) {
        Frame& f = stack.back();
        const JsonValue& cur = *f.node;
        switch (cur.type) {
            case JsonValue::Type::Null:
                out += "null";
                stack.pop_back();
                break;
            case JsonValue::Type::Bool:
                out += (cur.bool_val ? "true" : "false");
                stack.pop_back();
                break;
            case JsonValue::Type::Number:
                out += cur.str_val;
                stack.pop_back();
                break;
            case JsonValue::Type::String:
                write_escaped_string(cur.str_val, out);
                stack.pop_back();
                break;
            case JsonValue::Type::Array: {
                const auto& items = cur.as_array();
                if (!f.opened) {
                    out.push_back('[');
                    f.opened = true;
                }
                if (f.index >= items.size()) {
                    out.push_back(']');
                    stack.pop_back();
                } else {
                    if (f.index > 0) {
                        out.push_back(',');
                    }
                    const JsonValue* child = &items[f.index++];
                    stack.push_back({child, 0, false});
                }
                break;
            }
            case JsonValue::Type::Object: {
                const auto& items = cur.as_object();
                if (!f.opened) {
                    out.push_back('{');
                    f.opened = true;
                }
                if (f.index >= items.size()) {
                    out.push_back('}');
                    stack.pop_back();
                } else {
                    if (f.index > 0) {
                        out.push_back(',');
                    }
                    const auto& kv = items[f.index++];
                    write_escaped_string(kv.first, out);
                    out.push_back(':');
                    stack.push_back({&kv.second, 0, false});
                }
                break;
            }
        }
    }
    return out;
}

} // namespace xctf

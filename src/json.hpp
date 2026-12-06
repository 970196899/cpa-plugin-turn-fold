#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace xctf {

struct JsonValue {
    enum class Type {
        Null,
        Bool,
        Number,
        String,
        Array,
        Object
    };

    using ArrayType = std::vector<JsonValue>;
    using ObjectType = std::vector<std::pair<std::string, JsonValue>>;

    struct ArrayNode {
        ArrayNode* next_free = nullptr;
        ArrayType items;
    };

    struct ObjectNode {
        ObjectNode* next_free = nullptr;
        ObjectType items;
    };

    Type type = Type::Null;
    bool bool_val = false;
    std::string str_val; // Used for String and raw Number literal
    ArrayNode* arr_node = nullptr;
    ObjectNode* obj_node = nullptr;

    JsonValue() = default;
    ~JsonValue();
    JsonValue(const JsonValue& other);
    JsonValue& operator=(const JsonValue& other);
    JsonValue(JsonValue&& other) noexcept;
    JsonValue& operator=(JsonValue&& other) noexcept;

    void clear_iterative() noexcept;

    static JsonValue make_null();
    static JsonValue make_bool(bool b);
    static JsonValue make_int(int64_t n);
    static JsonValue make_uint(uint64_t n);
    static JsonValue make_number_raw(std::string raw);
    static JsonValue make_string(std::string s);
    static JsonValue make_array();
    static JsonValue make_object();

    bool is_null() const { return type == Type::Null; }
    bool is_bool() const { return type == Type::Bool; }
    bool is_number() const { return type == Type::Number; }
    bool is_string() const { return type == Type::String; }
    bool is_array() const { return type == Type::Array; }
    bool is_object() const { return type == Type::Object; }

    bool as_bool() const { return bool_val; }
    const std::string& as_string() const { return str_val; }
    const std::string& as_number_raw() const { return str_val; }
    bool as_int64(int64_t& out) const;
    const ArrayType& as_array() const;
    ArrayType& as_array();
    const ObjectType& as_object() const;
    ObjectType& as_object();

    const JsonValue* find(std::string_view key) const;
    JsonValue* find(std::string_view key);
    void set(std::string key, JsonValue val);
};

enum class JsonTokenKind { ObjectStart, ObjectEnd, ArrayStart, ArrayEnd, Key, String, Scalar };
using JsonTokenVisitor = std::function<bool(JsonTokenKind, std::string_view)>;
// 键和值以含原始引号的切片传递；返回 false 可拒绝输入。
bool walk_json_tokens(std::string_view input, const JsonTokenVisitor& visit);
bool decode_json_string_token(std::string_view token, std::string& out);

bool json_parse(std::string_view input, JsonValue& out, std::string* err = nullptr);
std::string json_stringify(const JsonValue& v);

} // namespace xctf

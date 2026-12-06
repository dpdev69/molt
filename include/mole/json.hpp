#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace mole {

class JsonValue {
public:
    enum class Type { Null, Bool, Int, Double, String, Array, Object };

    JsonValue() : type_(Type::Null) {}
    JsonValue(std::nullptr_t) : type_(Type::Null) {}
    JsonValue(bool b) : type_(Type::Bool), bool_val_(b) {}
    JsonValue(int i) : type_(Type::Int), int_val_(i) {}
    JsonValue(int64_t i) : type_(Type::Int), int_val_(i) {}
    JsonValue(uint64_t u) : type_(Type::Int), int_val_(static_cast<int64_t>(u)) {}
    JsonValue(double d) : type_(Type::Double), double_val_(d) {}
    JsonValue(const char* s) : type_(Type::String), str_val_(s ? s : "") {}
    JsonValue(std::string s) : type_(Type::String), str_val_(std::move(s)) {}

    static JsonValue array() {
        JsonValue v;
        v.type_ = Type::Array;
        return v;
    }

    static JsonValue object() {
        JsonValue v;
        v.type_ = Type::Object;
        return v;
    }

    Type type() const { return type_; }
    bool is_null() const { return type_ == Type::Null; }
    bool is_bool() const { return type_ == Type::Bool; }
    bool is_int() const { return type_ == Type::Int; }
    bool is_double() const { return type_ == Type::Double; }
    bool is_number() const { return type_ == Type::Int || type_ == Type::Double; }
    bool is_string() const { return type_ == Type::String; }
    bool is_array() const { return type_ == Type::Array; }
    bool is_object() const { return type_ == Type::Object; }

    bool as_bool(bool def = false) const { return is_bool() ? bool_val_ : def; }
    int64_t as_int(int64_t def = 0) const {
        if (type_ == Type::Int) return int_val_;
        if (type_ == Type::Double) return static_cast<int64_t>(double_val_);
        return def;
    }
    double as_double(double def = 0.0) const {
        if (type_ == Type::Double) return double_val_;
        if (type_ == Type::Int) return static_cast<double>(int_val_);
        return def;
    }
    const std::string& as_string() const { return str_val_; }
    std::string as_string_or(const std::string& def) const { return is_string() ? str_val_ : def; }

    const std::vector<JsonValue>& as_array() const { return arr_val_; }
    std::vector<JsonValue>& as_array_mut() { return arr_val_; }

    const std::vector<std::pair<std::string, JsonValue>>& as_object() const { return obj_val_; }
    std::vector<std::pair<std::string, JsonValue>>& as_object_mut() { return obj_val_; }

    void push(JsonValue v) {
        if (type_ != Type::Array) type_ = Type::Array;
        arr_val_.push_back(std::move(v));
    }

    void set(const std::string& key, JsonValue v) {
        if (type_ != Type::Object) type_ = Type::Object;
        for (auto& kv : obj_val_) {
            if (kv.first == key) {
                kv.second = std::move(v);
                return;
            }
        }
        obj_val_.emplace_back(key, std::move(v));
    }

    bool has(const std::string& key) const {
        if (type_ != Type::Object) return false;
        for (const auto& kv : obj_val_) {
            if (kv.first == key) return true;
        }
        return false;
    }

    const JsonValue& get(const std::string& key) const {
        static const JsonValue kNull;
        if (type_ != Type::Object) return kNull;
        for (const auto& kv : obj_val_) {
            if (kv.first == key) return kv.second;
        }
        return kNull;
    }

    std::string serialize(bool pretty = false, int indent = 0) const;

    static bool parse(const std::string& input, JsonValue& out, std::string& err);
    static std::string escape_string(const std::string& s);

private:
    Type type_ = Type::Null;
    bool bool_val_ = false;
    int64_t int_val_ = 0;
    double double_val_ = 0.0;
    std::string str_val_;
    std::vector<JsonValue> arr_val_;
    std::vector<std::pair<std::string, JsonValue>> obj_val_;
};

} // namespace mole

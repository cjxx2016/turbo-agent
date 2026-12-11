#pragma once

#include "Base/Inc/NLBaseInc.h"
#include "Base/Data/String/StringCont.h"

#include <cmath>
#include <concepts>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace NL {

// 紧凑、可递归的值类型。整数/双精度不再携带无用的字符串和容器对象。
class Value {
public:
    enum class Type { INT, DOUBLE, STRING, ARRAY, MAP, NONE };
    using Array = std::vector<Value>;
    using Map = std::map<std::string, Value>;

    // 保留公开 type，兼容现有解释器与导出器；实际存储由 variant 管理。
    Type type = Type::NONE;

    Value() = default;

    template<std::integral T>
    requires (!std::same_as<std::remove_cv_t<T>, bool>)
    Value(T v) : type(Type::INT), storage(static_cast<int64_t>(v)) {}

    Value(bool v) : type(Type::INT), storage(static_cast<int64_t>(v ? 1 : 0)) {}
    Value(double v) : type(Type::DOUBLE), storage(v) {}
    Value(float v) : Value(static_cast<double>(v)) {}
    Value(const char* v) : type(Type::STRING), storage(v ? std::string(v) : std::string()) {}
    Value(std::string v) : type(Type::STRING), storage(std::move(v)) {}
    Value(Array v) : type(Type::ARRAY), storage(std::make_shared<Array>(std::move(v))) {}
    Value(Map v) : type(Type::MAP), storage(std::make_shared<Map>(std::move(v))) {}

    Value(const Value& other) : type(other.type) {
        switch (type) {
            case Type::ARRAY: storage = std::make_shared<Array>(other.array()); break;
            case Type::MAP: storage = std::make_shared<Map>(other.map()); break;
            default: storage = other.storage; break;
        }
    }

    Value(Value&&) noexcept = default;

    Value& operator=(const Value& other) {
        if (this == &other) return *this;
        Value copy(other);
        *this = std::move(copy);
        return *this;
    }

    Value& operator=(Value&&) noexcept = default;

    int asInt() const { return static_cast<int>(asInt64()); }

    int64_t asInt64() const {
        switch (type) {
            case Type::INT: return std::get<int64_t>(storage);
            case Type::DOUBLE: return static_cast<int64_t>(std::get<double>(storage));
            case Type::STRING: return string().empty() ? 0 : 1;
            case Type::ARRAY: return static_cast<int64_t>(array().size());
            case Type::MAP: return static_cast<int64_t>(map().size());
            default: return 0;
        }
    }

    double asDouble() const {
        switch (type) {
            case Type::INT: return static_cast<double>(std::get<int64_t>(storage));
            case Type::DOUBLE: return std::get<double>(storage);
            default: return 0.0;
        }
    }

    bool truthy() const {
        switch (type) {
            case Type::INT: return std::get<int64_t>(storage) != 0;
            case Type::DOUBLE: return std::get<double>(storage) != 0.0;
            case Type::STRING: return !string().empty();
            case Type::ARRAY: return !array().empty();
            case Type::MAP: return !map().empty();
            default: return false;
        }
    }

    bool isNull() const { return type == Type::NONE; }
    bool isNumber() const { return type == Type::INT || type == Type::DOUBLE; }

    const std::string& string() const {
        if (type != Type::STRING) throw std::runtime_error("Not a string");
        return std::get<std::string>(storage);
    }

    Array& array() {
        if (type != Type::ARRAY) throw std::runtime_error("Not an array");
        auto p = std::get<ArrayPtr>(storage);
        if (!p) throw std::runtime_error("Array value was moved from");
        return *p;
    }

    const Array& array() const {
        if (type != Type::ARRAY) throw std::runtime_error("Not an array");
        const auto& p = std::get<ArrayPtr>(storage);
        if (!p) throw std::runtime_error("Array value was moved from");
        return *p;
    }

    Map& map() {
        if (type != Type::MAP) throw std::runtime_error("Not a map");
        auto p = std::get<MapPtr>(storage);
        if (!p) throw std::runtime_error("Map value was moved from");
        return *p;
    }

    const Map& map() const {
        if (type != Type::MAP) throw std::runtime_error("Not a map");
        const auto& p = std::get<MapPtr>(storage);
        if (!p) throw std::runtime_error("Map value was moved from");
        return *p;
    }

    std::string asString() const {
        switch (type) {
            case Type::STRING: return string();
            case Type::INT: return std::to_string(asInt64());
            case Type::DOUBLE: return std::to_string(asDouble());
            case Type::ARRAY: {
                std::string result = "[";
                const auto& values = array();
                for (size_t i = 0; i < values.size(); ++i) {
                    if (i > 0) result += ", ";
                    result += values[i].asString();
                }
                return result + "]";
            }
            case Type::MAP: {
                std::string result = "{";
                bool first = true;
                for (const auto& [key, value] : map()) {
                    if (!first) result += ", ";
                    result += key + ": " + value.asString();
                    first = false;
                }
                return result + "}";
            }
            default: return "";
        }
    }

    wstr asWString() const {
        switch (type) {
            case Type::STRING: return CStr::WStr(string());
            case Type::INT: return CStr::WStr(asInt64());
            case Type::DOUBLE: return CStr::WStr(asDouble());
            case Type::ARRAY: {
                wstr result = L"[";
                const auto& values = array();
                for (size_t i = 0; i < values.size(); ++i) {
                    if (i > 0) result += L", ";
                    result += values[i].asWString();
                }
                return result + L"]";
            }
            case Type::MAP: {
                wstr result = L"{";
                bool first = true;
                for (const auto& [key, value] : map()) {
                    if (!first) result += L", ";
                    result += CStr::WStr(key) + L": " + value.asWString();
                    first = false;
                }
                return result + L"}";
            }
            default: return L"";
        }
    }

    Value& at(int index) {
        auto& values = array();
        if (index < 0 || index >= static_cast<int>(values.size())) {
            throw std::runtime_error("Array index out of bounds");
        }
        return values[static_cast<size_t>(index)];
    }

    const Value& at(int index) const {
        const auto& values = array();
        if (index < 0 || index >= static_cast<int>(values.size())) {
            throw std::runtime_error("Array index out of bounds");
        }
        return values[static_cast<size_t>(index)];
    }

    void push(Value v) {
        if (type == Type::NONE) {
            type = Type::ARRAY;
            storage = std::make_shared<Array>();
        }
        array().push_back(std::move(v));
    }

    size_t size() const {
        if (type == Type::ARRAY) return array().size();
        if (type == Type::MAP) return map().size();
        return 0;
    }

    Value& get(const std::string& key) { return map()[key]; }

    const Value* find(const std::string& key) const {
        if (type != Type::MAP) return nullptr;
        const auto& values = map();
        auto it = values.find(key);
        return it == values.end() ? nullptr : &it->second;
    }

    void set(const std::string& key, Value v) {
        if (type == Type::NONE) {
            type = Type::MAP;
            storage = std::make_shared<Map>();
        }
        map()[key] = std::move(v);
    }

    bool has(const std::string& key) const {
        return type == Type::MAP && map().find(key) != map().end();
    }

    bool erase(const std::string& key) {
        return type == Type::MAP && map().erase(key) != 0;
    }

    bool operator==(const Value& other) const {
        if (isNumber() && other.isNumber()) return asDouble() == other.asDouble();
        if (type != other.type) return false;
        switch (type) {
            case Type::STRING: return string() == other.string();
            case Type::ARRAY: return array() == other.array();
            case Type::MAP: return map() == other.map();
            case Type::NONE: return true;
            default: return asInt64() == other.asInt64();
        }
    }

    bool operator!=(const Value& other) const { return !(*this == other); }

    Value operator+(const Value& other) const {
        if (type == Type::STRING || other.type == Type::STRING) {
            return Value(asString() + other.asString());
        }
        if (type == Type::DOUBLE || other.type == Type::DOUBLE) return Value(asDouble() + other.asDouble());
        return Value(asInt64() + other.asInt64());
    }

    Value operator-(const Value& other) const {
        if (type == Type::DOUBLE || other.type == Type::DOUBLE) return Value(asDouble() - other.asDouble());
        return Value(asInt64() - other.asInt64());
    }

    Value operator*(const Value& other) const {
        if (type == Type::DOUBLE || other.type == Type::DOUBLE) return Value(asDouble() * other.asDouble());
        return Value(asInt64() * other.asInt64());
    }

    Value operator/(const Value& other) const {
        if (type == Type::DOUBLE || other.type == Type::DOUBLE) {
            const double rhs = other.asDouble();
            return Value(rhs != 0.0 ? asDouble() / rhs : 0.0);
        }
        const int64_t rhs = other.asInt64();
        return Value(rhs != 0 ? asInt64() / rhs : 0);
    }

    Value operator%(const Value& other) const {
        if (type == Type::DOUBLE || other.type == Type::DOUBLE) {
            const double rhs = other.asDouble();
            return Value(rhs != 0.0 ? std::fmod(asDouble(), rhs) : 0.0);
        }
        const int64_t rhs = other.asInt64();
        return Value(rhs != 0 ? asInt64() % rhs : 0);
    }

    Value operator>(const Value& other) const { return CompareResult(compare(*this, other), 1); }
    Value operator<(const Value& other) const { return CompareResult(compare(*this, other), -1); }
    Value operator>=(const Value& other) const {
        const auto c = compare(*this, other);
        return Value(c.valid && c.order >= 0);
    }
    Value operator<=(const Value& other) const {
        const auto c = compare(*this, other);
        return Value(c.valid && c.order <= 0);
    }

    Value operator!() const { return Value(!truthy()); }
    Value operator-() const {
        return type == Type::DOUBLE ? Value(-asDouble()) : Value(-asInt64());
    }

private:
    using ArrayPtr = std::shared_ptr<Array>;
    using MapPtr = std::shared_ptr<Map>;
    using Storage = std::variant<std::monostate, int64_t, double, std::string, ArrayPtr, MapPtr>;
    Storage storage;

    struct Compare { bool valid; int order; };

    static Compare compare(const Value& a, const Value& b) {
        if (a.isNumber() && b.isNumber()) {
            const double av = a.asDouble(), bv = b.asDouble();
            return {true, av < bv ? -1 : (av > bv ? 1 : 0)};
        }
        if (a.type == Type::STRING && b.type == Type::STRING) {
            if (a.string() < b.string()) return {true, -1};
            if (a.string() > b.string()) return {true, 1};
            return {true, 0};
        }
        return {false, 0};
    }

    static Value CompareResult(Compare c, int expected) {
        return Value(c.valid && c.order == expected);
    }
};

} // namespace NL

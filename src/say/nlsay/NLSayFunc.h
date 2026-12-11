#pragma once

#include "NLSay.h"

#include "Base/Sys/MSConsole.h"

#include "Depend/nlohmann/json.hpp"
#include "Base/Data/UTF8/UTF8ToCode.h"

namespace NL {
// ==================== JSON 辅助函数 ====================

// 递归地将 nlohmann::json 转换为 NL::Value
inline Value JsonToValue(const nlohmann::json& j) {
    if (j.is_null()) {
        return Value();
    } else if (j.is_boolean()) {
        return Value(j.get<bool>());
    } else if (j.is_number_integer()) {
        return Value(j.get<int64_t>());
    } else if (j.is_number_float()) {
        return Value(j.get<double>());
    } else if (j.is_string()) {
        return Value(j.get<std::string>());
    } else if (j.is_array()) {
        Value result = Value::Array{};
        for (const auto& item : j) result.push(JsonToValue(item));
        return result;
    } else if (j.is_object()) {
        Value result = Value::Map{};
        for (auto it = j.begin(); it != j.end(); ++it) result.set(it.key(), JsonToValue(it.value()));
        return result;
    }
    return Value();
}

// 调试打印函数，输出到控制台，黄色字体
template <MSConsole::Color co = MSConsole::Color::Yellow, typename... Args>
inline void DebugPrint(std::format_string<Args...> fmt, Args&&... args) {
    std::string str = std::format(fmt, std::forward<Args>(args)...);
    MSConsole::SetColor(co);
    wstr out = CUTF8::UTF8ToUTF16(str);
    std::wcout << out << std::endl;
    MSConsole::White();
}

}
// JsonGet - 将 JSON 字符串解析为 NL::Value
// 参数: args[0] - 要解析的 JSON 字符串
// 返回: 成功解析返回对应的 NL::Value，失败返回 0
inline NL::AsyncTask JsonParse(NL::RuntimeInspector& inspector, const std::vector<NL::Value>& args) {
    if (args.empty()) {
        co_return NL::Value(0);
    }
    
    std::string jsonStr = args[0].asString();
    
    try {
        nlohmann::json j = nlohmann::json::parse(jsonStr);
        co_return NL::JsonToValue(j);
    } catch (const nlohmann::json::parse_error& e) {
        // 解析失败，返回 0
        co_return NL::Value(0);
    } catch (const std::exception& e) {
        // 其他异常，返回 0
        co_return NL::Value(0);
    }
}

// JsonCheck - 检查字符串是否为有效的 JSON
// 参数: args[0] - 要检查的字符串
// 返回: 有效返回 true，无效返回 false
inline NL::AsyncTask JsonCheck(NL::RuntimeInspector& inspector, const std::vector<NL::Value>& args) {
    if (args.empty()) {
        co_return NL::Value(false);
    }
    
    std::string jsonStr = args[0].asString();
    
    if (!nlohmann::json::accept(jsonStr)) {
        co_return NL::Value(false);
    }   
    co_return NL::Value(true);
}

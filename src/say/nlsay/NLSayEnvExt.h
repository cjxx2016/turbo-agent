#pragma once
/*
 * NLSay Environment 扩展
 * 提供Environment与NLSay脚本系统的互操作能力
 * 
 * 本文件仅提供辅助类型转换功能
 * 脚本中的环境操作宏定义在 NLSayDef.h 中
 */

#include "Base/Inc/NLBaseInc.h"
#include "NLSay.h"

// 前向声明 Environment
class Environment;

namespace NL {

// ==================== Environment 辅助类型转换 ====================

// 将C++基本类型转换为NL::Value
template<typename T>
inline Value ToNLValue(const T& val);

// 特化: int
template<>
inline Value ToNLValue<int>(const int& val) {
    return Value(val);
}

// 特化: double
template<>
inline Value ToNLValue<double>(const double& val) {
    return Value(val);
}

// 特化: float
template<>
inline Value ToNLValue<float>(const float& val) {
    return Value(static_cast<double>(val));
}

// 特化: bool
template<>
inline Value ToNLValue<bool>(const bool& val) {
    return Value(val ? 1 : 0);
}

// 特化: str
template<>
inline Value ToNLValue<str>(const str& val) {
    return Value(val);
}

// 特化: wstr (需要转换为str)
template<>
inline Value ToNLValue<wstr>(const wstr& val) {
    return Value(CStr::Str(val));
}

// 将NL::Value转换为C++基本类型
template<typename T>
inline T FromNLValue(const Value& val);

// 特化: int
template<>
inline int FromNLValue<int>(const Value& val) {
    return val.asInt();
}

// 特化: double
template<>
inline double FromNLValue<double>(const Value& val) {
    return val.asDouble();
}

// 特化: float
template<>
inline float FromNLValue<float>(const Value& val) {
    return static_cast<float>(val.asDouble());
}

// 特化: bool
template<>
inline bool FromNLValue<bool>(const Value& val) {
    return val.asInt() != 0;
}

// 特化: str
template<>
inline str FromNLValue<str>(const Value& val) {
    return val.asString();
}

// 特化: wstr
template<>
inline wstr FromNLValue<wstr>(const Value& val) {
    return CStr::WStr(val.asString());
}

} // namespace NL

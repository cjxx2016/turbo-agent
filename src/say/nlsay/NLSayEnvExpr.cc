#include "NLSayEnvExpr.h"

namespace NL {
namespace {

Value StringArray(const arr<str>& values) {
    Value result = Value::Array{};
    for (const auto& value : values) result.push(Value(value));
    return result;
}

bool MatchesType(const Value& value, const std::string& typeName) {
    if (typeName == "int") return value.type == Value::Type::INT;
    if (typeName == "double") return value.type == Value::Type::DOUBLE;
    if (typeName == "str") return value.type == Value::Type::STRING;
    return false;
}

} // namespace

IEnvironment* EnvironmentOpExpr::getEnv(Context& ctx) const {
    return ctx.inspector ? ctx.inspector->environment : nullptr;
}

Value EnvCreateExpr::eval(Context& ctx) {
    auto* env = getEnv(ctx);
    if (!env) return Value(0);
    const str name = nameExpr->eval(ctx).asString();
    const str desc = descExpr->eval(ctx).asString();
    return Value(env->CreateEnv(name, desc));
}

Value EnvDeleteExpr::eval(Context& ctx) {
    auto* env = getEnv(ctx);
    if (!env) return Value(0);
    const str name = nameExpr->eval(ctx).asString();
    return Value(env->DeleteSubEnv(name));
}

Value EnvHasExpr::eval(Context& ctx) {
    auto* env = getEnv(ctx);
    if (!env) return Value(0);
    return Value(env->IsHaveSubEnv(nameExpr->eval(ctx).asString()));
}

Value EnvListExpr::eval(Context& ctx) {
    auto* env = getEnv(ctx);
    return env ? StringArray(env->Envs()) : Value(Value::Array{});
}

Value EnvGetExpr::eval(Context& ctx) {
    auto* env = getEnv(ctx);
    if (!env) return Value(0);
    auto* child = env->GetSubEnv(nameExpr->eval(ctx).asString());
    // 兼容旧宏；新代码应使用路径，不应把宿主地址当作脚本标识符。
    return Value(reinterpret_cast<int64_t>(child));
}

Value EnvAddAttrExpr::eval(Context& ctx) {
    auto* env = getEnv(ctx);
    if (!env) return Value(0);
    const str name = nameExpr->eval(ctx).asString();
    const str desc = descExpr->eval(ctx).asString();
    if (env->IsHaveAttr(name)) return Value(0);

    Value value = valueExpr->eval(ctx);
    if (typeName == "int") value = Value(value.asInt64());
    else if (typeName == "double") value = Value(value.asDouble());
    else if (typeName == "str") value = Value(value.asString());
    else return Value(0);
    return Value(env->SetAttrValue(name, value, desc, true));
}

Value EnvHasAttrExpr::eval(Context& ctx) {
    auto* env = getEnv(ctx);
    return Value(env && env->IsHaveAttr(nameExpr->eval(ctx).asString()));
}

Value EnvGetAttrExpr::eval(Context& ctx) {
    auto* env = getEnv(ctx);
    if (!env) return Value(0);
    const str name = nameExpr->eval(ctx).asString();
    if (!env->IsHaveAttr(name)) return Value(0);
    Value value = env->GetAttrValue(name);
    if (typeName.empty()) return value;
    return MatchesType(value, typeName) ? value : Value(0);
}

Value EnvSetAttrExpr::eval(Context& ctx) {
    auto* env = getEnv(ctx);
    if (!env) return Value(0);
    const str name = nameExpr->eval(ctx).asString();
    if (typeName.empty()) {
        Value input = valueExpr->eval(ctx);
        return Value(env->SetAttrValue(name, input, "", true));
    }
    if (!env->IsHaveAttr(name)) return Value(0);

    // 按已有属性类型转换，绝不通过错误的 C++ 类型覆写宿主对象。
    const Value current = env->GetAttrValue(name);
    if (!MatchesType(current, typeName)) return Value(0);
    Value input = valueExpr->eval(ctx);
    Value converted;
    if (typeName == "int") converted = Value(input.asInt64());
    else if (typeName == "double") converted = Value(input.asDouble());
    else if (typeName == "str") converted = Value(input.asString());
    else return Value(0);
    return Value(env->SetAttrValue(name, converted, "", false));
}

Value EnvDelAttrExpr::eval(Context& ctx) {
    auto* env = getEnv(ctx);
    if (!env) return Value(0);
    return Value(env->DelAttrValue(nameExpr->eval(ctx).asString()));
}

Value EnvListAttrsExpr::eval(Context& ctx) {
    auto* env = getEnv(ctx);
    return env ? StringArray(env->GetAttrNames()) : Value(Value::Array{});
}

Value EnvSwitchExpr::eval(Context& ctx) {
    auto* env = getEnv(ctx);
    if (!env) return Value(0);
    const str name = nameExpr->eval(ctx).asString();
    if (!env->GetSubEnv(name) || !env->SwitchNowEnv(name)) return Value(0);
    ctx.inspector->environment = env->GetSubEnv(name);
    return Value(1);
}

Value EnvGetNameExpr::eval(Context& ctx) {
    auto* env = getEnv(ctx);
    return Value(env ? env->GetName() : "");
}

Value EnvSetNameExpr::eval(Context& ctx) {
    auto* env = getEnv(ctx);
    if (!env) return Value(0);
    env->SetName(nameExpr->eval(ctx).asString());
    return Value(1);
}

Value EnvGetDescExpr::eval(Context& ctx) {
    auto* env = getEnv(ctx);
    return Value(env ? env->GetDesc() : "");
}

Value EnvSetDescExpr::eval(Context& ctx) {
    auto* env = getEnv(ctx);
    if (!env) return Value(0);
    env->SetDesc(descExpr->eval(ctx).asString());
    return Value(1);
}

Value EnvGetPathExpr::eval(Context& ctx) {
    auto* env = getEnv(ctx);
    return Value(env ? env->GetAbsolutePath() : "");
}

Value EnvSwitchParentExpr::eval(Context& ctx) {
    auto* env = getEnv(ctx);
    if (!env || !env->GetParent()) return Value(0);
    ctx.inspector->environment = env->GetParent();
    return Value(1);
}

Value EnvSwitchPathExpr::eval(Context& ctx) {
    auto* env = getEnv(ctx);
    if (!env) return Value(0);
    const str path = pathExpr->eval(ctx).asString();
    if (path.empty()) return Value(0);
    auto* target = path[0] == '/' ? env->GetEnvByAbsolutePath(path) : env->GetEnvByRelativePath(path);
    if (!target) return Value(0);
    ctx.inspector->environment = target;
    return Value(1);
}

Value EnvListTreeExpr::eval(Context& ctx) {
    auto* env = getEnv(ctx);
    return env ? StringArray(env->GetAllSubEnvPaths()) : Value(Value::Array{});
}

Value EnvFindExpr::eval(Context& ctx) {
    auto* env = getEnv(ctx);
    if (!env) return Value(Value::Array{});
    return StringArray(env->FindEnvsByPattern(patternExpr->eval(ctx).asString()));
}

} // namespace NL

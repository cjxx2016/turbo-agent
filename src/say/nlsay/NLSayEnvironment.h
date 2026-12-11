#pragma once

#include "NLSayValue.h"

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace NL {

// NLSay 对宿主环境的最小抽象。Base 不再依赖任何上层 Environment 实现。
class IEnvironment {
public:
    virtual ~IEnvironment() = default;

    virtual IEnvironment* GetNowEnv() = 0;
    virtual IEnvironment* GetSubEnv(const str& name) = 0;
    virtual bool IsHaveSubEnv(const str& name) = 0;
    virtual bool CreateEnv(const str& name, const str& desc) = 0;
    virtual bool SwitchNowEnv(const str& name) = 0;
    virtual arr<str> Envs() = 0;
    virtual bool DeleteSubEnv(const str& name) = 0;
    virtual IEnvironment* GetParent() const = 0;

    virtual str GetName() const = 0;
    virtual void SetName(const str& name) = 0;
    virtual str GetDesc() const = 0;
    virtual void SetDesc(const str& desc) = 0;

    virtual bool IsHaveAttr(const str& name) const = 0;
    virtual arr<str> GetAttrNames() const = 0;
    virtual Value GetAttrValue(const str& name) const = 0;
    virtual bool SetAttrValue(const str& name, const Value& value, const str& desc = "", bool create = true) = 0;
    virtual bool DelAttrValue(const str& name) = 0;

    virtual str GetAbsolutePath() const;
    virtual IEnvironment* GetEnvByAbsolutePath(const str& path);
    virtual IEnvironment* GetEnvByRelativePath(const str& path);
    virtual arr<str> GetAllSubEnvPaths() const;
    virtual arr<str> FindEnvsByPattern(const str& pattern) const;
};

// 可直接嵌入、也便于测试的通用树形环境。子环境拥有明确的所有权。
class BasicEnvironment final : public IEnvironment {
public:
    explicit BasicEnvironment(str name = "root", str desc = "");

    IEnvironment* GetNowEnv() override;
    IEnvironment* GetSubEnv(const str& name) override;
    bool IsHaveSubEnv(const str& name) override;
    bool CreateEnv(const str& name, const str& desc) override;
    bool SwitchNowEnv(const str& name) override;
    arr<str> Envs() override;
    bool DeleteSubEnv(const str& name) override;
    IEnvironment* GetParent() const override;

    str GetName() const override;
    void SetName(const str& name) override;
    str GetDesc() const override;
    void SetDesc(const str& desc) override;

    bool IsHaveAttr(const str& name) const override;
    arr<str> GetAttrNames() const override;
    Value GetAttrValue(const str& name) const override;
    bool SetAttrValue(const str& name, const Value& value, const str& desc = "", bool create = true) override;
    bool DelAttrValue(const str& name) override;

private:
    bool Contains(const BasicEnvironment* env) const;

    str name_;
    str desc_;
    BasicEnvironment* parent_ = nullptr;
    BasicEnvironment* now_;
    std::map<str, std::unique_ptr<BasicEnvironment>> children_;
    std::map<str, Value> attrs_;
    std::map<str, str> attrDescs_;
};

} // namespace NL

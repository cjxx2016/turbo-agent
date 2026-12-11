#include "NLSayEnvironment.h"

#include <algorithm>

namespace NL {
namespace {

arr<str> SplitPath(const str& path) {
    arr<str> parts;
    size_t begin = 0;
    while (begin <= path.size()) {
        const size_t end = path.find_first_of("/\\", begin);
        auto part = path.substr(begin, end == str::npos ? str::npos : end - begin);
        if (!part.empty() && part != ".") parts.push_back(std::move(part));
        if (end == str::npos) break;
        begin = end + 1;
    }
    return parts;
}

} // namespace

str IEnvironment::GetAbsolutePath() const {
    if (!GetParent()) return "/" + GetName();
    const str parent = GetParent()->GetAbsolutePath();
    return parent == "/" ? parent + GetName() : parent + "/" + GetName();
}

IEnvironment* IEnvironment::GetEnvByAbsolutePath(const str& path) {
    if (path.empty() || (path[0] != '/' && path[0] != '\\')) return nullptr;
    IEnvironment* root = this;
    while (root->GetParent()) root = root->GetParent();

    auto parts = SplitPath(path);
    if (!parts.empty() && parts.front() == root->GetName()) parts.erase(parts.begin());
    else if (!parts.empty()) return nullptr;

    IEnvironment* current = root;
    for (const auto& part : parts) {
        current = current->GetSubEnv(part);
        if (!current) return nullptr;
    }
    return current;
}

IEnvironment* IEnvironment::GetEnvByRelativePath(const str& path) {
    if (path.empty() || path == ".") return this;
    if (path[0] == '/' || path[0] == '\\') return GetEnvByAbsolutePath(path);

    IEnvironment* current = this;
    for (const auto& part : SplitPath(path)) {
        if (part == "..") {
            current = current->GetParent();
            if (!current) return nullptr;
        } else {
            current = current->GetSubEnv(part);
            if (!current) return nullptr;
        }
    }
    return current;
}

arr<str> IEnvironment::GetAllSubEnvPaths() const {
    arr<str> paths;
    auto* self = const_cast<IEnvironment*>(this);
    for (const auto& name : self->Envs()) {
        auto* child = self->GetSubEnv(name);
        if (!child) continue;
        paths.push_back(child->GetAbsolutePath());
        auto descendants = child->GetAllSubEnvPaths();
        paths.insert(paths.end(), descendants.begin(), descendants.end());
    }
    return paths;
}

arr<str> IEnvironment::FindEnvsByPattern(const str& pattern) const {
    const IEnvironment* root = this;
    while (root->GetParent()) root = root->GetParent();
    auto paths = root->GetAllSubEnvPaths();
    paths.push_back(root->GetAbsolutePath());
    paths.erase(std::remove_if(paths.begin(), paths.end(), [&](const str& p) {
        return p.find(pattern) == str::npos;
    }), paths.end());
    return paths;
}

BasicEnvironment::BasicEnvironment(str name, str desc)
    : name_(std::move(name)), desc_(std::move(desc)), now_(this) {}

IEnvironment* BasicEnvironment::GetNowEnv() { return now_ ? now_ : this; }

IEnvironment* BasicEnvironment::GetSubEnv(const str& name) {
    auto it = children_.find(name);
    return it == children_.end() ? nullptr : it->second.get();
}

bool BasicEnvironment::IsHaveSubEnv(const str& name) {
    return children_.find(name) != children_.end();
}

bool BasicEnvironment::CreateEnv(const str& name, const str& desc) {
    if (name.empty() || name == "." || name == ".." || name.find_first_of("/\\") != str::npos) return false;
    if (IsHaveSubEnv(name)) return true;
    auto child = std::make_unique<BasicEnvironment>(name, desc);
    child->parent_ = this;
    child->now_ = child.get();
    children_[name] = std::move(child);
    return true;
}

bool BasicEnvironment::SwitchNowEnv(const str& name) {
    auto* child = GetSubEnv(name);
    if (!child) return false;
    now_ = static_cast<BasicEnvironment*>(child);
    return true;
}

arr<str> BasicEnvironment::Envs() {
    arr<str> names;
    names.reserve(children_.size());
    for (const auto& [name, child] : children_) names.push_back(name);
    return names;
}

bool BasicEnvironment::DeleteSubEnv(const str& name) {
    auto it = children_.find(name);
    if (it == children_.end()) return false;
    if (now_ && it->second->Contains(now_)) now_ = this;
    children_.erase(it);
    return true;
}

IEnvironment* BasicEnvironment::GetParent() const { return parent_; }
str BasicEnvironment::GetName() const { return name_; }

void BasicEnvironment::SetName(const str& name) {
    if (name.empty() || name == name_ || name.find_first_of("/\\") != str::npos) return;
    if (parent_) {
        if (parent_->children_.find(name) != parent_->children_.end()) return;
        auto node = parent_->children_.extract(name_);
        if (node.empty()) return;
        node.key() = name;
        parent_->children_.insert(std::move(node));
    }
    name_ = name;
}
str BasicEnvironment::GetDesc() const { return desc_; }
void BasicEnvironment::SetDesc(const str& desc) { desc_ = desc; }
bool BasicEnvironment::IsHaveAttr(const str& name) const { return attrs_.find(name) != attrs_.end(); }

arr<str> BasicEnvironment::GetAttrNames() const {
    arr<str> names;
    names.reserve(attrs_.size());
    for (const auto& [name, value] : attrs_) names.push_back(name);
    return names;
}

Value BasicEnvironment::GetAttrValue(const str& name) const {
    auto it = attrs_.find(name);
    return it == attrs_.end() ? Value() : it->second;
}

bool BasicEnvironment::SetAttrValue(const str& name, const Value& value, const str& desc, bool create) {
    auto it = attrs_.find(name);
    if (it == attrs_.end()) {
        if (!create) return false;
        attrs_[name] = value;
        attrDescs_[name] = desc;
        return true;
    }
    it->second = value;
    if (!desc.empty()) attrDescs_[name] = desc;
    return true;
}

bool BasicEnvironment::DelAttrValue(const str& name) {
    attrDescs_.erase(name);
    return attrs_.erase(name) != 0;
}

bool BasicEnvironment::Contains(const BasicEnvironment* env) const {
    if (this == env) return true;
    for (const auto& [name, child] : children_) {
        if (child->Contains(env)) return true;
    }
    return false;
}

} // namespace NL

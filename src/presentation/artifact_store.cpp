#include "artifact_store.h"

#include <fstream>
#include <sstream>

namespace presentation {

namespace {

std::string safe_name(std::string name) {
    for (char & c : name) {
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' ||
            c == '"' || c == '<' || c == '>' || c == '|') {
            c = '_';
        }
    }
    if (name.empty() || name == "." || name == "..") {
        name = "artifact";
    }
    return name;
}

} // namespace

ArtifactStore::ArtifactStore(std::filesystem::path root)
    : root_(std::move(root)) {
    std::error_code ec;
    std::filesystem::create_directories(root_, ec);
}

core::Artifact ArtifactStore::put(const std::string & kind,
                                  const std::string & name,
                                  const std::string & content) {
    std::lock_guard<std::mutex> lock(mu_);
    const std::string clean_kind = safe_name(kind);
    const std::string clean_name = safe_name(name);
    const std::filesystem::path dir = root_ / clean_kind;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::filesystem::path path = dir / clean_name;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << content;

    core::Artifact a;
    a.id = clean_kind + "/" + clean_name;
    a.kind = kind;
    a.uri = a.id;
    a.media_type = "text/plain";
    a.meta = {{"bytes", content.size()}};
    return a;
}

bool ArtifactStore::get(const core::Artifact & artifact, std::string & out) const {
    std::lock_guard<std::mutex> lock(mu_);
    const std::filesystem::path path = root_ / std::filesystem::u8path(artifact.uri);
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return true;
}

} // namespace presentation

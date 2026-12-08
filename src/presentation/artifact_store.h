#pragma once

// Content store for artifacts referenced by events/results.

#include "../core/contract.h"

#include <filesystem>
#include <mutex>
#include <string>

namespace presentation {

class ArtifactStore {
public:
    explicit ArtifactStore(std::filesystem::path root);

    core::Artifact put(const std::string & kind, const std::string & name,
                       const std::string & content);
    bool get(const core::Artifact & artifact, std::string & out) const;
    const std::filesystem::path & root() const { return root_; }

private:
    std::filesystem::path root_;
    mutable std::mutex mu_;
};

} // namespace presentation

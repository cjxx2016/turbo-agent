#pragma once

// Semantic event stream -> per-agent lanes.
//
// DisplayPolicy is the only place that decides whether reasoning/tool details
// are visible. Agents and flows never know this exists.

#include "../core/contract.h"
#include "view_model.h"

#include <map>
#include <mutex>
#include <string>

namespace presentation {

enum class Detail {
    Hidden,
    Summary,
    Full,
};

struct DisplayPolicy {
    Detail reasoning = Detail::Hidden;
    Detail message = Detail::Full;
    Detail tool_args = Detail::Summary;
    Detail tool_results = Detail::Summary;
    bool show_artifacts = true;
    std::map<std::string, Detail> role_message;

    Detail message_detail(const std::string & role) const;
};

class Projection {
public:
    virtual ~Projection() = default;
    virtual void on_event(const core::Event & event) = 0;
    virtual ViewModel snapshot() const = 0;
};

class TranscriptProjection : public Projection {
public:
    explicit TranscriptProjection(DisplayPolicy policy = {});

    void on_event(const core::Event & event) override;
    ViewModel snapshot() const override;

private:
    AgentLane & lane_for(const core::Event & event);

    mutable std::mutex mu_;
    DisplayPolicy policy_;
    ViewModel model_;
};

} // namespace presentation

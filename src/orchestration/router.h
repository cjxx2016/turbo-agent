#pragma once

#include "plan.h"

#include <string>
#include <utility>

namespace orchestration {

struct RouteRequest {
    std::string prompt;
    nlohmann::json params = nlohmann::json::object();
};

class Router {
public:
    virtual ~Router() = default;
    virtual FlowPlan route(const RouteRequest & request) = 0;
};

class StaticRouter : public Router {
public:
    explicit StaticRouter(FlowPlan plan) : plan_(std::move(plan)) {}
    FlowPlan route(const RouteRequest &) override { return plan_; }

private:
    FlowPlan plan_;
};

} // namespace orchestration

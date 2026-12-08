#pragma once

#include "../core/contract.h"

#include <string>

namespace presentation {

nlohmann::json event_to_json(const core::Event & event);
core::Event event_from_json(const nlohmann::json & json);
core::EventKind event_kind_from_name(const std::string & name);

} // namespace presentation

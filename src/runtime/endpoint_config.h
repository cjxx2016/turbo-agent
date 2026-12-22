#pragma once

// Endpoint configuration file: one optional locally controlled server entry
// ("local") plus any number of remote API endpoints ("endpoints"). This is the
// single source of truth loaded into the SlotManager at client startup (see
// docs/ENDPOINTS.md for the schema and capability tiers).
//
// Secrets: `api_key` may be given inline or resolved from `api_key_env`.
// EndpointInfo/SlotManager never serialize the resolved secret.

#include "slot_manager.h"

#include <string>
#include <vector>

namespace runtime {

// Parse one endpoint object. `default_kind` is used when "kind" is absent.
bool endpoint_spec_from_json(const nlohmann::json & j,
                             const std::string & default_kind,
                             EndpointSpec & out, std::string & err);

// Serialize an endpoint spec back to the config-file shape (api_key omitted).
nlohmann::json endpoint_spec_to_config_json(const EndpointSpec & spec);

// Parse a whole configuration document:
//   {"version":1, "local": {...}, "endpoints": [{...}, ...]}
// At most one local endpoint is allowed.
bool parse_endpoint_config(const nlohmann::json & doc,
                           std::vector<EndpointSpec> & specs, std::string & err);

// Load a configuration file and atomically replace the SlotManager contents.
bool load_endpoint_config(const std::string & path, SlotManager & mgr,
                          std::string & err);

// Raw document helpers used by the web console when saving endpoint edits.
bool read_endpoint_config_doc(const std::string & path, nlohmann::json & doc,
                              std::string & err);
bool write_endpoint_config_doc(const std::string & path,
                               const nlohmann::json & doc, std::string & err);

} // namespace runtime

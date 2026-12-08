#pragma once

// Slot layer contract (legacy scaffold).
//
// The active runtime contract is core::AgentEndpoint in src/core/contract.h,
// implemented by runtime::LocalAgentEndpoint. This file is retained as the
// slot/binding data model until the process/http adapters and scheduler are
// ported; it is not wired into the current build.
//
// A slot is an execution endpoint that can run one agent task. Context and
// slots are deliberately independent: a context (or one of its derived
// compressions) can be bound to any slot, and the binding is configuration,
// not part of the context file.

#include <cstdint>
#include <string>
#include <vector>

namespace slot {

enum class Kind {
    LocalServer, // llama-server, max two logical slots on this machine
    Api,         // OpenAI or Anthropic compatible HTTP endpoint
    Process,     // local child process, e.g. `agy -p`, independent completion
    Other,       // reserved for future adapters (MCP/remote sandbox/...)
};

enum class Protocol {
    OpenAI,
    Anthropic,
};

enum class InputMode {
    StdinText, // write the task/context as UTF-8 text
    StdinJson, // write one JSON request envelope
    FileJson,  // write a JSON request to a temporary file
};

enum class OutputMode {
    StdoutText, // final answer is stdout
    StdoutJson, // JSON envelope on stdout
    FileJson,   // JSON envelope in a result file
};

struct Config {
    std::string id;
    Kind kind = Kind::LocalServer;

    // API slots
    Protocol protocol = Protocol::OpenAI;
    std::string base_url;   // e.g. https://api.example.com/v1
    std::string api_key;    // never written to logs
    std::string model;

    // Process slots
    std::string command;             // e.g. "agy"
    std::vector<std::string> args;   // e.g. {"-p", "{prompt}"}
    std::string working_dir;
    InputMode input = InputMode::StdinJson;
    OutputMode output = OutputMode::StdoutJson;
    int timeout_sec = 600;

    // Common limits
    int context_limit = 0;      // model/slot context window in tokens
    int max_output_tokens = 0;  // 0 = slot default
    int priority = 0;           // scheduling preference, higher first
    bool enabled = true;
};

// A separable binding: slot -> context (+ optional compression).
// compression_id empty + auto_context=true means "pick raw or a fitting
// compression using the slot's context_limit".
struct Binding {
    std::string slot_id;
    std::string context_id;
    std::string compression_id;
    bool auto_context = true;
};

struct Request {
    std::string task;
    std::string context_id;
    std::string compression_id;
    std::string cwd;
};

struct Result {
    bool ok = false;
    std::string text;
    std::string error;
    std::string slot_id;
    int prompt_tokens = 0;
    int completion_tokens = 0;
    int64_t elapsed_ms = 0;
};

// Adapter contract for a future SlotManager. Local and API adapters run the
// normal tool loop; a process adapter runs the child as one task and maps its
// final output to Result/observer events.
class Adapter {
public:
    virtual ~Adapter() = default;
    virtual const Config & config() const = 0;
    virtual bool healthy(std::string & err) = 0;
    virtual Result run(const Request & request) = 0;
};

} // namespace slot

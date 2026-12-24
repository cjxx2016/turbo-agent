// One streaming chat request plus the token-budget estimates it needs.

#include "agent.h"
#include "agent_internal.h"
#include "prompts.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <exception>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>

using namespace agent_detail;

int Agent::tool_token_estimate() const {
    if (!cfg.tools_enabled) {
        return 0;
    }
    const nlohmann::json schema = cfg.protocol == "anthropic"
        ? build_anthropic_tools(cfg.caps.vision, &cfg.tool_policy)
        : build_tools_schema(cfg.caps.vision, &cfg.tool_policy);
    return (int) (schema.dump().size() / 3) + 16;
}

int Agent::model_context_budget() const {
    if (cfg.token_budget <= 0) {
        return cfg.token_budget;
    }
    return std::max(1024, cfg.token_budget - tool_token_estimate());
}

nlohmann::json Agent::chat(bool with_tools, std::string & err, bool quiet, bool raw_only) {
    nlohmann::json msgs = nlohmann::json::array();
    std::string sys = sys_prompt;
    // Keep the system prefix stable for prompt caching. todo_write already
    // returns the full plan into history; compact() adds the current plan to
    // the summarizer input explicitly.
    // Select the model-visible context: raw history when it fits, otherwise
    // the newest saved compression plus messages appended after it. The raw
    // history is always retained for /resume and future re-compression.
    context::ContextView view;
    if (raw_only) {
        view.messages = history;
        view.tokens = estimate_tokens();
        view.fitted = true;
    } else {
        view = ctx_->view(sys, model_context_budget());
    }
    nlohmann::json payload;
    if (cfg.protocol == "anthropic") {
        payload = {
            {"model", cfg.model},
            {"stream", true},
            {"system", sys},
            {"messages", build_anthropic_messages(view.messages, sys)},
            {"temperature", cfg.temperature},
            {"max_tokens", cfg.max_tokens},
        };
        payload["system"] = sys;
        if (with_tools) {
            payload["tools"] = build_anthropic_tools(cfg.caps.vision, &cfg.tool_policy);
        }
    } else {
        payload = {
            {"model", cfg.model},
            {"stream", true},
            {"stream_options", {{"include_usage", true}}},
            {"temperature", cfg.temperature},
            {"max_tokens", cfg.max_tokens},
        };
        if (!cfg.remote_api) {
            payload["cache_prompt"] = true; // llama-server only; remote APIs may reject it
            if (cfg.server_slot >= 0) {
                // Pin logical slots to physical llama-server slots so each
                // conversation reuses its own KV cache instead of triggering
                // large prompt re-prefills when requests interleave.
                payload["id_slot"] = cfg.server_slot;
            }
        }
        msgs.push_back(nlohmann::json{{"role", "system"}, {"content", sys}});
        for (const auto & m : view.messages) {
            msgs.push_back(m);
        }
        payload["messages"] = msgs;
        if (with_tools) {
            payload["tools"] = build_tools_schema(cfg.caps.vision, &cfg.tool_policy);
        }
    }
    // never ask for more tokens than the slot context can hold, otherwise the
    // server truncates mid tool call and the JSON arguments become invalid
    if (cfg.n_ctx > 0) {
        int prompt_est = (int) (sys.size() / 3) + 16;
        for (const auto & m : view.messages) {
            prompt_est += msg_tokens(m);
        }
        if (with_tools) {
            prompt_est += tool_token_estimate();
        }
        int avail = cfg.n_ctx - prompt_est - 256;
        if (avail < 256) {
            avail = 256;
        }
        if (cfg.max_tokens > avail) {
            payload["max_tokens"] = avail;
        }
    }
    // per-request thinking effort (llama-server maps this to the template kwarg;
    // "off"/"none" disables reasoning for this request)
    if (!cfg.reasoning_effort.empty()) {
        if (cfg.protocol == "anthropic") {
            payload["output_config"] = {{"effort", cfg.reasoning_effort}};
        } else {
            payload["reasoning_effort"] = cfg.reasoning_effort;
        }
    }
    // Optional structured output. Only emitted when a task supplied a schema;
    // the default single-agent path is unchanged. llama.cpp/OpenAI-compatible
    // servers that do not support json_schema can ignore the hint and the
    // runtime still validates the final answer.
    if (cfg.response_format_enabled && !cfg.output_schema.is_null() &&
        cfg.output_schema.is_object() && cfg.protocol != "anthropic") {
        payload["response_format"] = {
            {"type", "json_schema"},
            {"json_schema", {
                {"name", "structured_output"},
                {"schema", cfg.output_schema},
                {"strict", true},
            }},
        };
    }
    // replace invalid UTF-8 instead of throwing (tool output may be legacy-encoded)
    std::string body = payload.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);

    if (cancel_flag_.load() || fast_stop_.load()) {
        err = cancel_flag_.load() ? "cancelled" : "fast-final";
        return nlohmann::json();
    }

    std::string content;
    std::string reasoning;
    bool first_token_emitted = false;
    const bool show = !quiet && !cfg.quiet;
    prompt_tokens_measured = -1;
    completion_tokens_measured = -1;
    std::vector<nlohmann::json> tcs;
    std::map<int, int> anthropic_tool_indexes;
    std::string finish_reason;
    std::string sse_buf;
    std::string err_body;

    long status = api_->messages(body,
        [&](const char * d, size_t n) {
            if (cancel_flag_.load() || fast_stop_.load()) {
                err = cancel_flag_.load() ? "cancelled" : "fast-final";
                return false;
            }
            sse_buf.append(d, n);
            size_t pos;
            while ((pos = sse_buf.find('\n')) != std::string::npos) {
                std::string line = sse_buf.substr(0, pos);
                sse_buf.erase(0, pos + 1);
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                if (line.rfind("data:", 0) != 0) {
                    continue;
                }
                size_t b = 5;
                while (b < line.size() && line[b] == ' ') {
                    ++b;
                }
                std::string data = line.substr(b);
                if (show && cfg.verbose) {
                    observer->on_notice(NoticeLevel::Debug, "[sse] " + brief(data, 200));
                }
                if (data == "[DONE]") {
                    continue;
                }
                nlohmann::json obj = nlohmann::json::parse(data, nullptr, false);
                if (obj.is_discarded()) {
                    continue;
                }
                // the usage chunk arrives with an empty choices array
                if (obj.contains("usage") && obj["usage"].is_object()) {
                    int64_t pt = get_num(obj["usage"], "prompt_tokens", -1);
                    if (pt >= 0) {
                        prompt_tokens_measured = (int) pt;
                    }
                    int64_t ct = get_num(obj["usage"], "completion_tokens", -1);
                    if (ct >= 0) {
                        completion_tokens_measured = (int) ct;
                    }
                }
                if (cfg.protocol == "anthropic") {
                    std::string type = get_str(obj, "type");
                    if (type == "message_start" && obj.contains("message") && obj["message"].is_object()) {
                        int64_t pt = get_num(obj["message"].value("usage", nlohmann::json::object()), "input_tokens", -1);
                        if (pt >= 0) {
                            prompt_tokens_measured = (int) pt;
                        }
                    } else if (type == "content_block_start" && obj.contains("content_block") && obj["content_block"].is_object()) {
                        const auto & block = obj["content_block"];
                        int block_index = (int) get_num(obj, "index", -1);
                        if (get_str(block, "type") == "tool_use" && block_index >= 0 && block_index <= 64) {
                            int tool_index = (int) tcs.size();
                            tcs.push_back({{"id", get_str(block, "id")}, {"function", {{"name", get_str(block, "name")}, {"arguments", ""}}}});
                            anthropic_tool_indexes[block_index] = tool_index;
                        }
                    } else if (type == "content_block_delta" && obj.contains("delta") && obj["delta"].is_object()) {
                        const auto & delta = obj["delta"];
                        std::string delta_type = get_str(delta, "type");
                        std::string text;
                        if (delta_type == "text_delta") {
                            text = get_str(delta, "text");
                            content += text;
                        } else if (delta_type == "thinking_delta") {
                            text = get_str(delta, "thinking");
                            reasoning += text;
                        } else if (delta_type == "input_json_delta") {
                            int block_index = (int) get_num(obj, "index", -1);
                            auto it = anthropic_tool_indexes.find(block_index);
                            if (it != anthropic_tool_indexes.end()) {
                                tcs[it->second]["function"]["arguments"] =
                                    get_str(tcs[it->second]["function"], "arguments") + get_str(delta, "partial_json");
                            }
                        }
                        if (show && !text.empty()) {
                            if (!first_token_emitted) {
                                first_token_emitted = true;
                                observer->on_first_token();
                            }
                            if (delta_type == "thinking_delta") {
                                observer->on_reasoning_delta(text);
                            } else if (delta_type == "text_delta") {
                                observer->on_content_delta(text);
                            }
                        }
                    } else if (type == "message_delta" && obj.contains("delta") && obj["delta"].is_object()) {
                        std::string stop = get_str(obj["delta"], "stop_reason");
                        if (stop == "max_tokens") {
                            finish_reason = "length";
                        } else if (stop == "tool_use") {
                            finish_reason = "tool_calls";
                        } else {
                            finish_reason = "stop";
                        }
                        if (obj.contains("usage") && obj["usage"].is_object()) {
                            int64_t ot = get_num(obj["usage"], "output_tokens", -1);
                            if (ot >= 0) {
                                completion_tokens_measured = (int) ot;
                            }
                        }
                    }
                    continue;
                }
                if (!obj.contains("choices") || !obj["choices"].is_array() || obj["choices"].empty()) {
                    continue;
                }
                const nlohmann::json & ch = obj["choices"][0];
                if (ch.contains("finish_reason") && ch["finish_reason"].is_string()) {
                    finish_reason = ch["finish_reason"].get<std::string>();
                }
                if (!ch.contains("delta") || !ch["delta"].is_object()) {
                    continue;
                }
                const nlohmann::json & delta = ch["delta"];
                if (delta.contains("content") && delta["content"].is_string()) {
                    const std::string & s = delta["content"].get_ref<const std::string &>();
                    if (!s.empty()) {
                        content += s;
                        if (show) {
                            if (!first_token_emitted) {
                                first_token_emitted = true;
                                observer->on_first_token();
                            }
                            observer->on_content_delta(s);
                        }
                    }
                }
                // thinking models emit thoughts separately; show dimmed, keep out of content
                if (delta.contains("reasoning_content") && delta["reasoning_content"].is_string()) {
                    const std::string & s = delta["reasoning_content"].get_ref<const std::string &>();
                    if (!s.empty()) {
                        reasoning += s;
                        if (show) {
                            if (!first_token_emitted) {
                                first_token_emitted = true;
                                observer->on_first_token();
                            }
                            observer->on_reasoning_delta(s);
                        }
                    }
                }
                if (delta.contains("tool_calls") && delta["tool_calls"].is_array()) {
                    for (const auto & tc : delta["tool_calls"]) {
                        int idx = 0;
                        if (tc.contains("index") && tc["index"].is_number_integer()) {
                            idx = tc["index"].get<int>();
                        }
                        if (idx < 0 || idx > 64) {
                            continue;
                        }
                        if ((int) tcs.size() <= idx) {
                            tcs.resize(idx + 1);
                        }
                        if (tcs[idx].is_null()) {
                            tcs[idx] = {{"id", ""}, {"function", {{"name", ""}, {"arguments", ""}}}};
                        }
                        if (tc.contains("id") && tc["id"].is_string()) {
                            tcs[idx]["id"] = tc["id"];
                        }
                        if (tc.contains("function") && tc["function"].is_object()) {
                            if (tc["function"].contains("name") && tc["function"]["name"].is_string()) {
                                tcs[idx]["function"]["name"] =
                                    tcs[idx]["function"]["name"].get<std::string>() + tc["function"]["name"].get<std::string>();
                            }
                            if (tc["function"].contains("arguments") && tc["function"]["arguments"].is_string()) {
                                tcs[idx]["function"]["arguments"] =
                                    tcs[idx]["function"]["arguments"].get<std::string>() + tc["function"]["arguments"].get<std::string>();
                            }
                        }
                    }
                }
            }
            return true;
        }, err, err_body);

    if (cancel_flag_.load()) {
        err = "cancelled";
        if (show) {
            observer->on_chat_end(err, prompt_tokens_measured, completion_tokens_measured);
        }
        return nlohmann::json();
    }
    if (status == 0) {
        err = err.empty() ? "network error" : err;
        if (show) {
            observer->on_chat_end("error", prompt_tokens_measured, completion_tokens_measured);
        }
        return nlohmann::json();
    }
    if (status != 200) {
        err = "HTTP " + std::to_string(status) + ": " + brief(err_body, 400);
        if (show) {
            observer->on_chat_end("error", prompt_tokens_measured, completion_tokens_measured);
        }
        return nlohmann::json();
    }

    nlohmann::json msg = {{"role", "assistant"}};
    if (!tcs.empty()) {
        nlohmann::json arr = nlohmann::json::array();
        for (auto & tc : tcs) {
            if (tc.is_null()) {
                continue;
            }
            std::string id = get_str(tc, "id");
            if (id.empty()) {
                id = "call_" + std::to_string(&tc - tcs.data());
            }
            arr.push_back({
                {"id", id},
                {"type", "function"},
                {"function", tc["function"]},
            });
        }
        msg["tool_calls"] = arr;
    }
    // content must be null (not "") when tool calls are present, some
    // chat templates reject an empty string there
    if (!content.empty()) {
        msg["content"] = content;
    } else if (tcs.empty()) {
        if (!reasoning.empty()) {
            msg["content"] = reasoning; // only thoughts were emitted, surface them
        } else {
            msg["content"] = nullptr;
        }
    } else {
        msg["content"] = nullptr;
    }
    last_finish_reason = finish_reason;
    if (show) {
        if (finish_reason == "length") {
            observer->on_notice(NoticeLevel::Warn, "[warning] hit max_tokens, output truncated");
        }
        observer->on_chat_end(finish_reason, prompt_tokens_measured, completion_tokens_measured);
    }
    return msg;
}

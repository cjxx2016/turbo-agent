#pragma once

// Runtime-editable prompt templates.
//
// Lookup order:
//   1. %TURBO_PROMPTS_DIR%\name
//   2. <directory of turbo-agent.exe>\prompts\name
//   3. caller-provided embedded fallback
//
// A missing or unreadable file never prevents the client from starting.

#include <string>

namespace prompts {

// Load a UTF-8 template; returns fallback when the file is missing/empty.
// agent.md supports {{CWD}}; compact.md supports {{TRANSCRIPT}}.
std::string load(const std::string & name, const std::string & fallback);

// Replace every occurrence of {{KEY}} with value.
std::string fill(std::string text, const std::string & key, const std::string & value);

} // namespace prompts

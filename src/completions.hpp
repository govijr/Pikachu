// OpenAI Chat Completions, shared by providers and compatible local servers.
#pragma once

#include "api.hpp"
#include "json.hpp"

#include <array>
#include <string>
#include <string_view>

namespace ax {

// Servers disagree on the name of the field that holds a model's reasoning. Some send two with the same text; the
// first of these that has any counts.
inline constexpr std::array<const char*, 3> kReasoningFields = {"reasoning_content", "reasoning", "reasoning_text"};
bool is_reasoning_field(std::string_view name);

// Whether an error is about the earlier reasoning sent with the history, and not, say, about reasoning_effort.
bool refuses_reasoning(std::string_view error);

struct CompletionsRequest {
  std::string model, effort;
  int max_tokens = 64000;
  bool reasoning = false, images = false, summarize = false;
  CompletionsOptions compat;
  int summary_words = 1000;  // the most a summary may have
};

// Converts the canonical history and tools. Unsupported user images raise invalid_argument. Tool images degrade to text.
json::Value completions_body(const CompletionsRequest& req, const std::string& instructions,
                             const json::Value& tools, const json::Array& history, size_t count);

}  // namespace ax

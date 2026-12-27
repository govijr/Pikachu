// The agent's own tools as the model sees them: their definitions, which of them a model gets, and the ones it only
// hears about in a line each. Every definition goes with every request, so the ones a model rarely needs share one
// small tool, more_tools, which says what they are for and calls them.
#pragma once

#include <string>
#include <vector>

#include "json.hpp"

namespace ax {

// search, read_file, write_file, edit_file, apply_patch, bash and process.
json::Value tool_definitions();
// The exec tool (agent_exec.cpp).
json::Value exec_tool_definition();
// The one tool for finding and calling MCP tools; see mcp_catalog.hpp.
json::Value mcp_tool_definition();
// The definition of one of pikachu's own tools, those for the web and exec included; null for any other name.
const json::Value* local_tool(const std::string& name);
// A definition as text, for a model that doesn't have the tool among its own: what it does and all it takes.
std::string describe_tool(const json::Value& definition);

inline constexpr const char* kMoreTools = "more_tools";

struct ToolChoice {
  json::Array offered;                 // definitions to send with every request
  std::vector<std::string> on_demand;  // tools that more_tools, one of the offered ones, calls
};
// Splits `tools` (definitions) for this model. A tool that does the same job as one it is better with is left out.
ToolChoice choose_tools(json::Array tools, const std::string& model);
// The tools that a more_tools definition calls, from a saved conversation.
std::vector<std::string> on_demand_tools(const json::Value& definition);

// If this call is for a tool behind `mcp` or more_tools, gets that tool and its input. Everything to do with the call
// (approval, undo, what the user sees) must use those instead.
bool unwrap_call(const std::string& name, const json::Value& input, std::string& tool, json::Value& tool_input);

}  // namespace ax

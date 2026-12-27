// The edit_file tool: any number of exact replacements in one file, all made or none.
#pragma once

#include "json.hpp"
#include "tools.hpp"

namespace ax {

ToolResult edit_file(const json::Value& input, const ToolContext& ctx);

}  // namespace ax

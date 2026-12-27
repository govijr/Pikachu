// What the agent's source files share (agent*.cpp); not for anything else.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "agent.hpp"
#include "json.hpp"
#include "tool_catalog.hpp"

namespace ax {

class McpManager;

inline bool is_automation(const std::string& name) { return name == "browser" || name == "computer"; }
ToolTraits automation_traits(const std::string& name, const json::Value& input, ApprovalMode mode);
// The exec tool (agent_exec.cpp): whether this agent has it.
bool offers_exec(const Config& cfg);

namespace agent_detail {

constexpr size_t kMaxListed = 40;  // tool calls named after a turn is removed

// Whether two JSON values are the same, whatever order their keys are in.
bool same(const json::Value& a, const json::Value& b);

std::string today();  // 2026-12-31

// What a new conversation starts with. It depends on the model, which gets the tools it is best with.
json::Value system_blocks(const Config& cfg, const std::string& code);

}  // namespace agent_detail

// Idle cache warming's thread and what it did (see agent_warming.cpp).
struct Agent::Warmer {
  std::thread thread;
  std::mutex mu;
  std::condition_variable cv;
  bool stop = false;
  std::atomic<bool> cancel{false};
  struct Refresh {
    Usage usage;
    bool ok = false;
    long status = 0;
    size_t bytes = 0;
    int64_t elapsed_ms = 0;
    std::chrono::steady_clock::time_point at;
  };
  std::vector<Refresh> done;
};

}  // namespace ax

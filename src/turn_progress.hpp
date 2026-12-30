#pragma once

#include <chrono>
#include <deque>
#include <string>

#include "tools.hpp"

namespace ax {

// Per user turn. Hints never interrupt work or start another request.
class TurnProgress {
 public:
  using Clock = std::chrono::steady_clock;
  void begin(int seconds, Clock::time_point now = Clock::now());
  std::string observe(const std::string& name, const json::Value& input, const ToolResult& result);
  std::string reminder(Clock::time_point now = Clock::now());
  int64_t elapsed_ms() const;
  int stalls = 0, reminders = 0, failures = 0;

 private:
  struct Attempt {
    size_t call, result;
    bool failed;
  };
  std::deque<Attempt> recent_;
  Clock::time_point start_{};
  int budget_ = 0;
  bool warned_ = false;
};

}  // namespace ax

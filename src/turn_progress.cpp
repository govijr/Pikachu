#include "turn_progress.hpp"

#include <algorithm>
#include <functional>

namespace ax {

void TurnProgress::begin(int seconds, Clock::time_point now) {
  *this = {};
  start_ = now;
  budget_ = seconds;
}

int64_t TurnProgress::elapsed_ms() const {
  if (start_ == Clock::time_point{}) return 0;
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start_).count();
}

std::string TurnProgress::reminder(Clock::time_point now) {
  if (!budget_) return {};
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - start_).count();
  const int64_t left = budget_ * 1000LL - elapsed;
  if (left <= 0) {
    budget_ = 0;
    ++reminders;
    return "The time budget has elapsed. Report what is complete and what remains unverified.";
  }
  if (warned_ || left > budget_ * 200LL) return {};
  warned_ = true;
  ++reminders;
  return "About " + std::to_string((left + 999) / 1000) +
         " seconds remain. Prioritize the requested result and its most important verification.";
}

std::string TurnProgress::observe(const std::string& name, const json::Value& input, const ToolResult& result) {
  const bool failed = result.is_error || result.exit_code.value_or(0) != 0;
  failures += failed;
  if (result.process || name == "process") return {};  // polling can legitimately repeat
  if (!result.changes.empty() || (!failed && (is_file_write_tool(name) || name == "exec"))) {
    recent_.clear();
    return {};
  }
  if (!failed && name != "read_file" && name != "search" && name != "bash") return {};
  if (!failed && name == "bash" && result.text.empty()) return {};
  const std::hash<std::string> hash;
  Attempt attempt{hash(name + input.dump()), hash(result.file_digest.empty() ? result.text : result.file_digest), failed};
  recent_.push_back(attempt);
  if (recent_.size() > 10) recent_.pop_front();
  const auto repeats = std::count_if(recent_.begin(), recent_.end(), [&](const Attempt& a) {
    return a.call == attempt.call && a.failed == failed && a.result == attempt.result;
  });
  if (repeats < 3 || stalls >= 3) return {};
  recent_.clear();
  ++stalls;
  return failed ? "This call has failed three times with the same result. Diagnose the failure or try another approach before repeating it."
                : "This call has returned the same information three times. Use the evidence already available or investigate a different question.";
}

}  // namespace ax

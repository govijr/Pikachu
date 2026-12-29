#include "compaction.hpp"

#include <algorithm>
#include <charconv>

namespace ax {

bool CompactionPolicy::parse(std::string_view text) {
  const bool share = !text.empty() && text.back() == '%';
  if (share) text.remove_suffix(1);
  int64_t n = 0;
  auto [end, err] = std::from_chars(text.data(), text.data() + text.size(), n);
  if (text.empty() || err != std::errc() || end != text.data() + text.size()) return false;
  if (share) {
    if (n < 1 || n > kMaxPercent) return false;
    percent = static_cast<int>(n);
    tokens = 0;
  } else {
    if (n < 1000) return false;
    tokens = n;
  }
  chosen = true;
  return true;
}

int64_t CompactionPolicy::threshold(int64_t window, int64_t long_over, int64_t output) const {
  if (tokens > 0) return window > 0 ? std::min(tokens, window * kMaxPercent / 100) : tokens;
  int64_t limit = window > 0 ? window * percent / 100 : kUnknownWindow;
  if (chosen) return limit;
  if (window > 0) limit = std::max(limit, std::min(kRoomy, window - std::max(kReserve, output)));
  limit = std::min(limit, kDefaultMost);
  if (long_over > 0) limit = std::min(limit, long_over * 5 / 6);  // with room for the results still to be sent
  return limit;
}

int64_t CompactionPolicy::keep(int64_t threshold) {
  constexpr int64_t kMost = 20000;
  return std::min(kMost, threshold / 5);
}

int CompactionPolicy::summary_words(int64_t threshold) {
  return static_cast<int>(std::clamp<int64_t>(threshold / 32, 400, 3000));  // about a sixteenth of it in tokens
}

std::string CompactionPolicy::describe() const {
  if (tokens > 0) return std::to_string(tokens) + " tokens";
  return std::to_string(percent) + "% of the context window" + (chosen ? "" : ", later on a small one, at most " + std::to_string(kDefaultMost) + " tokens");
}

}  // namespace ax

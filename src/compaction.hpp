// When automatic compaction starts: a share of the model's context window, or a fixed number of tokens.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace ax {

struct CompactionPolicy {
  static constexpr int kDefaultPercent = 50;
  // Unless a limit was asked for, compaction starts here at the latest, however large the window: every request reads
  // the whole conversation again, and past some length that costs more than anything else it does.
  static constexpr int64_t kDefaultMost = 225000;  // tokens
  static constexpr int64_t kUnknownWindow = 150000;  // tokens, when the model's window isn't known
  static constexpr int kMaxPercent = 95;             // a fixed limit never reaches past this share of a known window

  int percent = kDefaultPercent;  // of the context window; used when tokens is 0
  int64_t tokens = 0;             // a fixed limit, if one was asked for
  bool chosen = false;            // a share or a limit was asked for, so nothing else lowers it

  // "60%" (1 to 95) or a number of tokens such as "200000" (at least 1000). False, leaving it unchanged, otherwise.
  bool parse(std::string_view text);
  // The number of tokens to compact at, for a context window of `window` tokens (0 if unknown) and a model that
  // charges more for prompts over `long_over` tokens (0 if it doesn't; Price::long_over).
  int64_t threshold(int64_t window, int64_t long_over = 0) const;
  std::string describe() const;  // "60% of the context window" or "200000 tokens"
};

}  // namespace ax

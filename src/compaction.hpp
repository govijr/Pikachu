// When automatic compaction starts: a share of the model's context window, or a fixed number of tokens. And how much of
// the conversation it leaves as it is.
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
  // On a small window, half of it is too early: a few source files fill it, and the model reads them again after every
  // compaction. There it starts here, or where the window's last kReserve tokens begin if that is sooner.
  static constexpr int64_t kRoomy = 64000;
  static constexpr int64_t kReserve = 16384;  // for the reply, and the results that come before the next check
  static constexpr int64_t kUnknownWindow = 150000;  // tokens, when the model's window isn't known
  static constexpr int kMaxPercent = 95;             // a fixed limit never reaches past this share of a known window

  int percent = kDefaultPercent;  // of the context window; used when tokens is 0
  int64_t tokens = 0;             // a fixed limit, if one was asked for
  bool chosen = false;            // a share or a limit was asked for, so nothing else lowers it

  // "60%" (1 to 95) or a number of tokens such as "200000" (at least 1000). False, leaving it unchanged, otherwise.
  bool parse(std::string_view text);
  // The number of tokens to compact at, for a context window of `window` tokens (0 if unknown) and a model that
  // charges more for prompts over `long_over` tokens (0 if it doesn't; Price::long_over). `output` is how long a reply
  // each request asks for, which some servers refuse if it doesn't fit in the window too (0 if it isn't known).
  int64_t threshold(int64_t window, int64_t long_over = 0, int64_t output = 0) const;
  // How many tokens of the latest messages stay word for word when it starts at `threshold`: what the model is working
  // with. At most a fifth, so that there is room to go on before the next one.
  static int64_t keep(int64_t threshold);
  // How long a summary may get, in words. Each one takes in the one before, so without a limit they grow until they fill
  // a small window themselves, and compaction follows compaction.
  static int summary_words(int64_t threshold);
  std::string describe() const;  // "60% of the context window" or "200000 tokens"
};

}  // namespace ax

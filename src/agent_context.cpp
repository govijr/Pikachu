// Keeping the conversation within the context window: compaction and folding old results.
#include "agent.hpp"
#include "image_context.hpp"
#include "agent_internal.hpp"

#include <cmath>
#include <cstdlib>

#include <fcntl.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <condition_variable>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <random>
#include <thread>

#include "calls.hpp"
#include "fold.hpp"
#include "mcp.hpp"
#include "mcp_catalog.hpp"
#include "responses.hpp"
#include "completions.hpp"
#include "provider.hpp"
#include "task_group.hpp"
#include "term_ui.hpp"
#include "shell_policy.hpp"
#include "tags.hpp"

namespace ax {

using namespace agent_detail;

namespace {

using json::Array;
using json::Object;
using json::Value;

constexpr int64_t kCompactRetryStep = 50000;  // how much more to wait for after it fails

// A rough token count, on the high side for text. Images cost a few thousand tokens whatever their size in bytes.
int64_t estimate_tokens(const Value& v) {
  if (v.is_string()) return static_cast<int64_t>(v.as_str().size() / 3) + 1;
  if (v.is_object() && v["type"].as_str() == "image") return 5000;
  int64_t n = 0;
  for (const Value& x : v.items()) n += estimate_tokens(x);
  for (const auto& [k, x] : v.members()) n += estimate_tokens(x);
  return n;
}

}  // namespace

bool Agent::compact() {
  if (messages_.empty()) return true;
  cancel_->store(false);
  StreamAccumulator acc{StreamCallbacks{}};
  Rejected rejected;
  if (!request(acc, messages_.size(), true, rejected)) {
    if (rejected.problem.empty()) return false;
    if (rejected.too_long && compact_earlier(compaction_cut(0))) return true;  // all of it doesn't fit, but the earlier part did
    if (cancel_->load() || !send(acc, true, rejected)) return false;
  }
  if (!summarized(acc)) return false;
  // The summary replaces everything it covered and goes first, exactly as returned.
  context_tokens_ = 0;
  change(0, messages_.size(), {Value(Object{{"role", "assistant"}, {"content", Value(Array(acc.blocks.begin(), acc.blocks.end()))}})});
  forget_context();
  compact_at_ = compact_threshold();
  return true;
}

void Agent::learn_window(const std::string& error) {
  const int64_t limit = stated_context_limit(error);
  if (limit <= 0 || limit == window_) return;
  window_ = limit;
  // So the conversation is compacted before it gets that long again, instead of after a refused request.
  compact_at_ = std::min(compact_at_, compact_threshold());
}

int64_t Agent::compact_threshold() const {
  return cfg_.compact_at.threshold(window_, info_.price.long_over, configured_output_limit(cfg_.provider, cfg_.model, cfg_.max_tokens));
}

int64_t Agent::estimate_prompt(size_t count) const {
  // Prefix summaries and the first request after compaction have no applicable usage sample.
  if (count == messages_.size() && context_tokens_ > 0) return next_prompt();
  ImageContext context(messages_, count);
  int64_t tokens = estimate_tokens(system_) + estimate_tokens(tools_) + 128;
  for (size_t i = 0; i < count; ++i) tokens += estimate_tokens(context[i]) + 8;
  return tokens;
}

int64_t Agent::next_prompt() const {
  int64_t tokens = context_tokens_;
  ImageContext context(messages_, messages_.size());
  for (size_t i = unaccepted(); i < messages_.size(); ++i) tokens += estimate_tokens(context[i]);
  return tokens;
}

void Agent::compact_if_needed() {
  if (!cfg_.auto_compact || !unaccepted()) return;
  const int64_t tokens = estimate_prompt(messages_.size());
  if (tokens >= compact_at_ && !compact_earlier(compaction_cut(CompactionPolicy::keep(compact_threshold()))))
    compact_at_ = tokens + std::min(kCompactRetryStep, std::max<int64_t>(1, compact_threshold() / 8));
}

void Agent::fold_old_results() {
  // The most recent results are what the model is working with; short ones save too little.
  constexpr size_t kKeepRecent = 4;
  constexpr size_t kMinBytes = 1000;
  if (!cfg_.fold_results || messages_.empty()) return;
  // It saves money, at the risk that the model reads again what was folded. So not where tokens are free. Nor in a small
  // window: there is little to save, and a file it still works on is soon among the older results.
  if (info_.free || compact_threshold() < CompactionPolicy::kRoomy) return;
  stop_warming();  // it may have kept the cache alive until now

  std::map<std::string, const Value*> calls;  // tool_use id -> the call
  for (const Value& m : messages_)
    if (m["role"].as_str() == "assistant")
      for (const Value& b : m["content"].items())
        if (b["type"].as_str() == "tool_use") calls[b["id"].as_str()] = &b;
  std::vector<std::pair<size_t, size_t>> results;  // message, block
  for (size_t i = 0; i < messages_.size(); ++i)
    if (messages_[i]["role"].as_str() == "user")
      for (size_t j = 0; j < messages_[i]["content"].size(); ++j)
        if (messages_[i]["content"].at(j)["type"].as_str() == "tool_result") results.emplace_back(i, j);
  if (results.size() <= kKeepRecent) return;
  // A "Not shown again" note points back at an earlier read_file result, which must then stay.
  const std::string repeat_note = std::string("<") + kNoteTag + " " + code_ + ">\n[pikachu] Not shown again: ";
  size_t last_repeat = 0;  // message index + 1
  for (const auto& [i, j] : results)
    if (messages_[i]["content"].at(j)["content"].as_str().rfind(repeat_note, 0) == 0) last_repeat = i + 1;
  results.resize(results.size() - kKeepRecent);

  const std::string note_open = std::string("<") + kNoteTag + " " + code_ + ">", note_close = std::string("</") + kNoteTag + " " + code_ + ">";
  const std::string ins_open = std::string("<") + kInstructionsTag + " " + code_ + ">", ins_close = std::string("</") + kInstructionsTag + " " + code_ + ">";
  struct Fold {
    size_t msg, block;
    std::string body, folded, read_path;  // read_path: a read_file's, to read again
    bool whole = false;                    // the result is all instructions or notes: leave it
  };
  std::vector<Fold> folds;
  FoldCosts costs;
  size_t first = messages_.size();
  for (const auto& [i, j] : results) {
    const Value& block = messages_[i]["content"].at(j);
    if (block["tool_use_id"].as_str().empty()) continue;
    const Value& content = block["content"];
    std::string text;
    if (content.is_string()) {
      text = content.as_str();
    } else {
      bool text_only = content.size() > 0;
      for (const Value& c : content.items()) {
        text_only = text_only && c["type"].as_str() == "text";
        text += (text.empty() ? "" : "\n") + c["text"].as_str();
      }
      if (!text_only) continue;  // images and such stay as they are
    }
    if (text.size() < kMinBytes || text.rfind(kFoldedMark, 0) == 0) continue;
    ++costs.candidates;

    // Notes from pikachu are stale by now; instructions must stay whole.
    std::string body, instructions;
    for (size_t pos = 0; pos < text.size();) {
      const size_t note = text.find(note_open, pos), ins = text.find(ins_open, pos);
      const size_t at = std::min(note, ins);
      body.append(text, pos, at == std::string::npos ? std::string::npos : at - pos);
      if (at == std::string::npos) break;
      const std::string& close = at == note ? note_close : ins_close;
      size_t end = text.find(close, at);
      end = end == std::string::npos ? text.size() : end + close.size();
      if (at == ins) instructions += "\n" + text.substr(at, end - at);
      pos = end;
    }
    Fold f{i, j, body, "", ""};
    const auto it = calls.find(block["tool_use_id"].as_str());
    const std::string name = it == calls.end() ? "" : (*it->second)["name"].as_str();
    if (name == "read_file") {
      if (i < last_repeat) continue;
      f.read_path = tool_path(ToolContext{cfg_.cwd, nullptr}, name, (*it->second)["input"]);
      f.folded = std::string(kFoldedMark) + " to save tokens: what read_file showed here is left out. Read the " +
                 "file again if you need it.]";
      if (f.folded.size() * 2 > text.size()) continue;
    } else {
      // The real path is longer than this, by about as much as it doesn't matter.
      f.folded = fold_text(body, std::string(kFoldedMark) + " to save tokens. All of it: {path}]");
      if (f.folded.empty()) continue;
    }
    f.folded += instructions;
    costs.savings += estimate_tokens(Value(text)) - estimate_tokens(Value(f.folded));
    first = std::min(first, i);
    folds.push_back(std::move(f));
  }
  if (folds.empty()) return;

  const CacheInfo& cache = info_.cache;
  const std::string kept = retention();
  int ttl = kept == "long" ? cache.long_ttl : cache.short_ttl;
  if (ttl <= 0) ttl = 300;
  if (const char* t = std::getenv("PIKACHU_TEST_CACHE_TTL"); t && cfg_.base_url.rfind("http://127.0.0.1:", 0) == 0) ttl = std::atoi(t);
  costs.read = cache.read;
  costs.write = kept == "long" ? cache.long_write : cache.write;
  costs.cache_cold = kept == "none" || cache_base_ == 0 || std::chrono::steady_clock::now() - cache_time_ >= std::chrono::seconds(ttl);
  for (size_t k = first; k < messages_.size(); ++k) costs.suffix += estimate_tokens(messages_[k]);
  costs.suffix -= costs.savings;
  costs.requests = requests_;
  costs.since_last = requests_ - fold_requests_;
  if (!fold_pays(costs)) return;

  std::map<size_t, Value> changed;  // message index -> its new version
  for (Fold& f : folds) {
    if (!f.read_path.empty()) {
      feedback_.forget_content(f.read_path);
    } else {
      const std::string path = processes_.keep(f.body, false);
      const size_t at = f.folded.find("{path}]");
      f.folded.replace(at, 7, path.empty() ? "gone; run it again if you need it]" : path + "]");
    }
    auto [it, fresh] = changed.try_emplace(f.msg, messages_[f.msg]);
    (void)fresh;
    Value& block = it->second.find("content")->items_mut()[f.block];
    block.set("content", f.folded);
  }
  for (auto& [i, message] : changed) change(i, 1, {std::move(message)});
  context_tokens_ = std::max<int64_t>(0, context_tokens_ - costs.savings);
  fold_requests_ = requests_;
  feedback_pending_ = true;
  fe_->notice(Frontend::Level::Info, "folded " + std::to_string(folds.size()) + " older tool result" +
                                         (folds.size() == 1 ? "" : "s") + ", about " + fmt_tokens(costs.savings) +
                                         " fewer tokens in each request" +
                                         (costs.cache_cold ? " (the prompt cache had expired)" : ""));
}

size_t Agent::compaction_cut(int64_t keep) const {
  // Always at a reply: what comes before one is exactly what an earlier request sent, so it fits, no tool call in it
  // is missing its result, and thinking in the messages that are kept stays valid.
  const auto starts_reply = [this](size_t i) {
    return messages_[i]["role"].as_str() == "assistant" && (i == 0 || messages_[i - 1]["role"].as_str() != "assistant");
  };
  const size_t accepted = unaccepted(), first = starts_with_summary() ? 1 : 0;
  size_t cut = accepted;
  while (cut > 0 && messages_[cut - 1]["role"].as_str() == "assistant") --cut;
  if (cut <= first) return 0;

  ImageContext context(messages_, messages_.size());
  std::vector<int64_t> sizes;
  int64_t sent = 0;
  for (size_t i = 0; i < messages_.size(); ++i) {
    sizes.push_back(estimate_tokens(context[i]));
    if (i < accepted) sent += sizes.back();
  }
  // The API has counted what it was sent, so the estimate for a part of it can be put right.
  const double scale = context_tokens_ > 0 && sent > 0 ? static_cast<double>(context_tokens_) / static_cast<double>(sent) : 1;
  double kept = 0;
  for (size_t i = messages_.size(); i-- > first + 1;) {
    kept += scale * static_cast<double>(sizes[i]);
    if (kept > static_cast<double>(keep)) break;
    if (i < cut && starts_reply(i)) cut = i;
  }
  return cut;
}

bool Agent::compact_earlier(size_t cut) {
  if (cut == 0) return false;
  StreamAccumulator acc{StreamCallbacks{}};
  Rejected rejected;
  if (!request(acc, cut, true, rejected)) {
    if (!rejected.problem.empty()) fe_->notice(Frontend::Level::Warn, "couldn't compact the conversation: " + rejected.problem);
    return false;
  }
  if (!summarized(acc)) return false;
  if (!turn_.summarized) {
    if (cut <= turn_.count) {
      turn_.count = turn_.count - cut + 1;  // the summary and what is left of the earlier turns
      turn_.context_tokens = 0;
      turn_.instructions.reset();
      turn_.known_mcp = {};
    } else {
      turn_.summarized = true;
      turn_.messages.assign(messages_.begin(), messages_.begin() + static_cast<std::ptrdiff_t>(turn_.count));
    }
  }
  context_tokens_ = 0;
  change(0, cut, {Value(Object{{"role", "assistant"}, {"content", Value(Array(acc.blocks.begin(), acc.blocks.end()))}})});
  forget_context();
  compact_at_ = compact_threshold();

  // A read that wasn't shown because the lines were earlier in the conversation: they may be in the summary now.
  const std::string mine = std::string("<") + kNoteTag + " " + code_ + ">\n[pikachu] Not shown again: ";
  for (size_t i = 1; i < messages_.size(); ++i) {
    if (messages_[i]["role"].as_str() != "user") continue;
    Value message = messages_[i];
    bool renoted = false;
    for (Value& block : message.find("content")->items_mut())
      if (block["type"].as_str() == "tool_result" && block["content"].as_str().rfind(mine, 0) == 0) {
        block.set("content", tagged(kNoteTag, "[pikachu] Not shown: you had read those lines, but that part of the conversation "
                                               "may have been summarized since. If they aren't above, read them again."));
        renoted = true;
      }
    if (renoted) change(i, 1, {std::move(message)});
  }

  // The last message hasn't been sent yet, so what the summary dropped can still go in it:
  // before a prompt, but after tool results.
  if (unaccepted() < messages_.size()) {
    Value message = messages_.back();
    Array& content = message.find("content")->items_mut();
    const size_t before = content.size();
    const bool results = !content.empty() && content[0]["type"].as_str() == "tool_result";
    size_t at = results ? content.size() : 0;
    for (const std::string& text : deliver(Boundary::Compaction))
      content.insert(content.begin() + static_cast<std::ptrdiff_t>(at++), Value(Object{{"type", "text"}, {"text", text}}));
    if (content.size() != before) change(messages_.size() - 1, 1, {std::move(message)});
  }
  return true;
}

}  // namespace ax

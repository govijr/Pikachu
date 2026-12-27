#include "atif.hpp"

#include <algorithm>
#include <cstdio>
#include <ctime>

#include "file_io.hpp"
#include "stream.hpp"

namespace ax {

using json::Array;
using json::Object;
using json::Value;

namespace {

std::string timestamp() {
  const auto now = std::chrono::system_clock::now();
  const std::time_t t = std::chrono::system_clock::to_time_t(now);
  const int ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000);
  std::tm utc{};
  gmtime_r(&t, &utc);
  char out[40];
  std::strftime(out, sizeof out, "%Y-%m-%dT%H:%M:%S", &utc);
  char full[48];
  std::snprintf(full, sizeof full, "%s.%03dZ", out, ms);
  return full;
}

void append(std::string& text, const std::string& more) {
  if (more.empty()) return;
  if (!text.empty()) text += "\n\n";
  text += more;
}

// The text of a message or a result. Images would make the file huge, so it only says that they were there.
std::string text_of(const Value& content) {
  if (content.is_string()) return content.as_str();
  std::string text;
  for (const Value& part : content.items()) {
    const std::string& type = part["type"].as_str();
    if (type == "text") append(text, part["text"].as_str());
    else if (type == "image") append(text, "[image: " + part["source"]["media_type"].as_str() + ", " +
                                               std::to_string(part["source"]["data"].as_str().size() * 3 / 4) + " bytes]");
  }
  return text;
}

}  // namespace

void Trajectory::setup(const std::string& model, const std::string& effort, const Value& system, const Value& tools) {
  model_ = model;
  effort_ = effort;
  tools_ = tools;
  if (!steps_.empty()) return;
  steps_.push_back(Value(step("system", text_of(system))));
  steps_before_ = steps_.size();
}

void Trajectory::used(const Usage& u, std::optional<double> cost) {
  for (Tokens* t : {&pending_, &total_}) {
    t->prompt += u.input + u.cache_read + u.cache_write;
    t->cached += u.cache_read;
    t->output += u.output;
    t->cost += cost.value_or(0);
    t->priced = t->priced && cost;
    ++t->requests;
  }
}

Object Trajectory::step(const char* source, std::string message) const {
  return {{"step_id", steps_.size() + 1}, {"timestamp", timestamp()}, {"source", source}, {"message", std::move(message)}};
}

Object Trajectory::metrics(const Tokens& t, const char* prefix) {
  const std::string p = prefix;
  Object out{{p + "prompt_tokens", t.prompt}, {p + "completion_tokens", t.output}, {p + "cached_tokens", t.cached}};
  if (t.priced && t.requests) out.emplace_back(p + "cost_usd", t.cost);
  return out;
}

void Trajectory::add(const Value& message) {
  const Value& content = message["content"];
  steps_before_ = steps_.size();
  last_before_ = steps_.empty() ? Value() : steps_.back();
  if (message["role"].as_str() == "assistant") {
    if (content.at(0)["type"].as_str() == "compaction") {
      steps_.push_back(Value(step("system", "[The conversation up to here was replaced by this summary.]\n\n" + content.at(0)["content"].as_str())));
      return;
    }
    std::string text, reasoning;
    Array calls;
    for (const Value& b : content.items()) {
      const std::string& type = b["type"].as_str();
      if (type == "text") append(text, b["text"].as_str());
      else if (type == "thinking") append(reasoning, b["thinking"].as_str());
      else if (type == "tool_use")
        calls.push_back(Value(Object{{"tool_call_id", b["id"]}, {"function_name", b["name"]},
                                     {"arguments", b["input"].is_object() ? b["input"] : Value(Object{{"input", b["input"]}})}}));
    }
    Object s = step("agent", std::move(text));
    s.emplace_back("model_name", model_);
    if (!effort_.empty()) s.emplace_back("reasoning_effort", effort_);
    if (!reasoning.empty()) s.emplace_back("reasoning_content", std::move(reasoning));
    if (!calls.empty()) s.emplace_back("tool_calls", Value(std::move(calls)));
    if (pending_.requests) {
      s.emplace_back("metrics", Value(metrics(pending_, "")));
      s.emplace_back("llm_call_count", pending_.requests);
    }
    pending_ = Tokens{};
    steps_.push_back(Value(std::move(s)));
    return;
  }

  Array results;
  std::string text = content.is_string() ? content.as_str() : "";
  for (const Value& b : content.items()) {
    if (b["type"].as_str() != "tool_result") {
      append(text, text_of(Value(Array{b})));
      continue;
    }
    Object r{{"source_call_id", b["tool_use_id"]}, {"content", text_of(b["content"])}};
    if (b["is_error"].as_bool()) r.emplace_back("extra", Value(Object{{"is_error", true}}));
    results.push_back(Value(std::move(r)));
  }
  if (results.empty() || steps_.empty() || !steps_.back().find("tool_calls")) {
    steps_.push_back(Value(step("user", std::move(text))));
    return;
  }
  if (!text.empty()) results.push_back(Value(Object{{"content", std::move(text)}}));  // pikachu's own notes
  steps_.back().set("observation", Value(Object{{"results", Value(std::move(results))}}));
}

void Trajectory::changed(size_t at, size_t size, size_t remove, const Array& added) {
  const bool last_replaced = remove == 1 && size > 0 && at == size - 1;
  if (last_replaced) {
    steps_.resize(std::min(steps_.size(), steps_before_));
    if (!steps_.empty() && !last_before_.is_null()) steps_.back() = last_before_;
  }
  const bool summary = at == 0 && !added.empty() && added[0]["content"].at(0)["type"].as_str() == "compaction";
  if (last_replaced || at == size || summary)
    for (const Value& m : added) add(m);
}

std::string Trajectory::write(bool now) {
  using Clock = std::chrono::steady_clock;
  const auto start = Clock::now();
  if (!now && took_ > std::chrono::milliseconds(50) && start - written_ < 20 * took_) return "";
  Array tools;
  for (const Value& t : tools_.items())
    tools.push_back(Value(Object{{"type", "function"}, {"function", Value(Object{{"name", t["name"]}, {"description", t["description"]},
                                                                                 {"parameters", t["input_schema"]}})}}));
  Object agent{{"name", "pikachu"}, {"version", PIKACHU_VERSION}, {"model_name", model_}, {"tool_definitions", Value(std::move(tools))}};
  Object totals = metrics(total_, "total_");
  totals.emplace_back("total_steps", steps_.size());
  const Value whole(Object{{"schema_version", "ATIF-v1.7"}, {"session_id", session_}, {"agent", Value(std::move(agent))},
                           {"steps", Value(steps_)}, {"final_metrics", Value(std::move(totals))}});
  std::string error;
  write_all(path_, whole.dump() + "\n", error);
  written_ = Clock::now();
  took_ = written_ - start;
  return error;
}

}  // namespace ax

// The `exec` tool: one call runs a JavaScript script that calls pikachu's other tools in order, so dependent
// steps (write files, then build, then test) cost one model round trip instead of one each. Each step goes
// through run_call like a call the model made itself: refusals, approval, undo, feedback and the user's view.

#include "agent.hpp"
#include "agent_internal.hpp"
#include "hooks.hpp"
#include "image_context.hpp"
#include "script.hpp"
#include "call_batch.hpp"
#include "tags.hpp"
#include "task_group.hpp"
#include "tool_args.hpp"

#include <set>
#include <utility>

namespace ax {

using json::Array;
using json::Object;
using json::Value;

namespace {

constexpr size_t kMaxCallsListed = 30;

// The parameter a plain string argument fills, so scripts can write tools.bash("npm test").
std::string primary_parameter(const std::string& tool) {
  if (tool == "bash") return "command";
  if (tool == "read_file") return "path";
  if (tool == "apply_patch") return "patch";
  if (tool == "search" || tool == "web_search") return "query";
  if (tool == "web_fetch") return "urls";
  return "";
}

// What a script gets back from a tool: its text, whether it worked, and for commands the exit code or the
// background process that is still running.
Value script_result(const ToolResult& res) {
  std::string text = res.text;
  if (res.content.is_array())
    for (const Value& c : res.content.items()) {
      if (c["type"].as_str() == "text") text += (text.empty() ? "" : "\n") + c["text"].as_str();
      else if (c["type"].as_str() == "image") text += "\n[image: shown to the model with the exec result]";
      else text += "\n[pikachu] (media that exec scripts can't use)";
    }
  Object out{{"output", text}, {"ok", !res.is_error}};
  if (res.process > 0) out.emplace_back("process", res.process);
  else if (res.exit_code) out.emplace_back("exit_code", *res.exit_code);
  return Value(std::move(out));
}

}  // namespace

bool offers_exec(const Config& cfg) {
  return script_engine_available() && (!cfg.policy || cfg.policy->tools.count("exec"));
}

ToolResult Agent::run_exec(const std::string& id, const Value& input, CallRun& run) {
  const std::string& code = input["code"].as_str();
  if (code.empty()) return {"\"code\" must be a script", true, Value()};

  ScriptHost host;
  std::set<std::string> has;
  auto offer = [&](const Value& t) {
    const std::string& name = t["name"].as_str();
    // No scripts inside scripts; team tasks need the model's turn; what more_tools calls is there under its own name.
    if (name == "exec" || name == "task" || name == kMoreTools || !has.insert(name).second) return;
    host.tools.push_back({name, t["description"].as_str().substr(0, 200), primary_parameter(name)});
  };
  for (const Value& t : tools_.items()) offer(t);
  for (const Value& t : own_tools()) offer(t);
  host.aliases = {{"exec_command", "bash"}};  // the name some models know from other harnesses
  host.store = &script_store_;
  host.cancelled = [this] { return cancel_->load(); };

  struct Made {
    std::string what;
    bool failed;
  };
  std::vector<Made> made;
  std::string script_checks;
  Array images;  // images the script's calls returned, shown to the model with the result
  size_t n = 0;
  CallBatch batch;
  auto* outer_batch = std::exchange(run.batch, &batch);
  // The calls of one Promise.all, which the script made before any of them ran. The first is call number queued_from.
  std::vector<std::pair<std::string, Value>> queued;
  size_t queued_from = 0;
  host.queue_call = [&](const std::string& name, const Value& given, size_t preceding) {
    if (run.stop || cancel_->load() || send_now()) return false;
    Value in = canonical_input(name, given);
    const Together kind = together(name, in, true);
    if (kind == Together::Alone) return false;
    if (!preceding) queued.clear(), queued_from = n + 1;
    else if (queued.empty() || together(queued.front().first, queued.front().second, true) != kind) return false;
    queued.emplace_back(name, std::move(in));
    return true;
  };
  host.call = [&](const std::string& tool, const Value& args, std::string& abort) -> Value {
    if (run.stop && !batch.has(n + 1)) {
      abort = "Stopped: the user interrupted or declined an earlier call.";
      return Value();
    }
    const std::string sub = id + ":" + std::to_string(++n);
    std::string name = tool, wrapped;
    Value in = canonical_input(tool, args), wrapped_input;
    if (unwrap_call(tool, args, wrapped, wrapped_input)) name = std::move(wrapped), in = std::move(wrapped_input);
    if (!run.shown.count(sub)) fe_->tool_start(sub, name, in);
    std::string checks;
    ToolResult res = run_call(sub, name, in, run, n, [&] {
      std::vector<NextCall> next;
      for (size_t i = n < queued_from ? queued.size() : n + 1 - queued_from; i < queued.size(); ++i)
        next.push_back({queued_from + i, id + ":" + std::to_string(queued_from + i), queued[i].first, &queued[i].second});
      return next;
    }, &checks);
    ToolResult shown = res;
    shown.text = untagged(std::move(shown.text));
    fe_->tool_end(sub, name, in, shown);
    std::string what = name + " " + tool_summary(name, in).substr(0, 80);
    Value result = script_result(res);
    if (res.content.is_array())
      for (const Value& c : res.content.items())
        if (c["type"].as_str() == "image") {
          images.push_back(Value(Object{{"type", "text"}, {"text", "Image from " + what + ":"}}));
          images.push_back(c);
        }
    if (!checks.empty()) {
      hide_code(checks);
      script_checks += (script_checks.empty() ? "" : "\n") + checks;
      result.set("diagnostics", std::move(checks));
    }
    if (result["exit_code"].is_number() && result["exit_code"].as_num() != 0)
      what += " (exit " + std::to_string(static_cast<int>(result["exit_code"].as_num())) + ")";
    made.push_back({what, res.is_error});
    // A refusal from the user ends the script: what it does next was planned without their answer.
    // Calls that run already are finished first.
    if (!batch.commands_left() && (run.stop || res.text.rfind("The user denied", 0) == 0)) abort = res.text;
    return result;
  };

  ScriptOutcome out = run_script(code, host);
  run.batch = outer_batch;
  ToolResult res;
  res.text = out.output;
  if (!out.error.empty()) {
    res.is_error = true;
    res.text += (res.text.empty() ? "" : "\n\n") + std::string("[script stopped] ") + out.error;
  }
  if (!made.empty()) {
    std::string list;
    for (size_t i = 0; i < made.size() && i < kMaxCallsListed; ++i)
      list += "\n- " + made[i].what + (made[i].failed ? " (failed)" : "");
    if (made.size() > kMaxCallsListed) list += "\n- and " + std::to_string(made.size() - kMaxCallsListed) + " more";
    res.text += (res.text.empty() ? "" : "\n\n") + std::string("[calls]") + list;
  }
  if (res.text.empty()) res.text = "(the script printed nothing and made no calls)";
  hide_code(res.text);
  if (!images.empty()) {
    // No more than stay in the conversation (see ImageContext). Each is two parts: what it is, and the image.
    const size_t skip = images.size() > 2 * kToolImagesKept ? images.size() - 2 * kToolImagesKept : 0;
    Array content{Value(Object{{"type", "text"}, {"text", res.text}})};
    content.insert(content.end(), std::make_move_iterator(images.begin() + static_cast<long>(skip)),
                   std::make_move_iterator(images.end()));
    res.content = Value(std::move(content));
  }
  if (!script_checks.empty()) append_note(res, tagged(kNoteTag, std::move(script_checks)));
  return res;
}

}  // namespace ax

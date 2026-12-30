// One tool call: what may stop it, the user's approval, undo, the tool itself, and what the model is told with its
// result. Calls that can share their time are started together here, and still finish in the order the model made them.
#include "agent.hpp"
#include "agent_internal.hpp"
#include "approvals.hpp"
#include "calls.hpp"
#include "call_batch.hpp"
#include "hooks.hpp"
#include "model_profile.hpp"
#include "tags.hpp"
#include "tool_args.hpp"

#include <chrono>
#include <utility>

namespace ax {

using namespace agent_detail;
using json::Object;
using json::Value;

ToolContext Agent::command_context() {
  ToolContext ctx{cfg_.cwd, cancel_, &processes_, fe_->send_now(), {}, cfg_.feedback, cfg_.tool_previews};
  ctx.output_limit = model_profile(cfg_.model).output_limit;
  return ctx;
}

void Agent::start_alongside(const std::string& name, const Value& input, CallRun& run, const std::vector<NextCall>& next, bool nested) {
  const Together kind = together(name, input, nested);
  if (kind == Together::Alone || !run.batch->empty()) return;
  const bool commands = kind == Together::Commands;
  if (commands && hooked(HookEvent::PostTool, name)) return;  // a hook may look at the files each command left
  for (const NextCall& call : next) {
    const Value& in = *call.input;
    // The first call that has to wait keeps its place, and so does everything after it.
    if (together(call.name, in, nested) != kind || hooked(HookEvent::PreTool, call.name) || cancel_->load() || send_now()) return;
    if (const Value* definition = local_tool(call.name); definition && !check_input(*definition, in).problem.empty()) return;
    if (!refuse(call.name, in).empty() || classify(call.name, in).approval) return;
    ToolContext ctx = call.name == "bash" ? command_context() : ToolContext{cfg_.cwd, cancel_};
    if (commands) {
      // On disk before it starts, as for any call that may change something: see run_call.
      if (!nested) save(Value(Object{{"type", "call"}, {"id", call.id}}), true);
      // Answering calls to MCP tools takes the agent's own thread, which is with the first command.
      if (mcp_on_demand_)
        ctx.on_call = [](const Value&) {
          return Value(Object{{"exit", static_cast<int>(kCallNotRun)},
                              {"err", "Not run: this command ran at the same time as another, and only one at a time can call MCP "
                                      "tools. Make it the only command of a reply."}});
        };
      if (fe_->shows_overlap()) {
        ctx.on_output = [fe = fe_, id = call.id](std::string_view text) { fe->tool_output(id, text); };
        fe_->tool_start(call.id, call.name, in);
        fe_->tool_running(call.id);
        run.shown.insert(call.id);
      }
    }
    if (!run.batch->start(kind, call.index, call.name, in, std::move(ctx))) return;
    ++(commands ? parallel_commands_ : parallel_reads_);
  }
}

ToolResult Agent::run_call(const std::string& id, const std::string& name, const Value& input, CallRun& run, size_t index,
                           const NextCalls& next, std::string* nested_checks) {
  // Whether it runs already, alongside an earlier call. Everything that could have stopped it was checked then.
  const bool started = run.batch->has(index);
  bool back_to_back = run.after_bash && name == "bash";
  const bool saved = run.after_save && back_to_back;
  run.after_bash = run.after_save = false;
  std::string ignored;
  if (const Value* definition = local_tool(name)) {
    InputCheck check = check_input(*definition, input);
    if (!check.problem.empty())
      return {check.problem + (on_demand_.count(name) ? "\n\n" + describe_tool(*definition) : ""), true, Value()};
    ignored = std::move(check.ignored);
  }
  const auto traits = classify(name, input);
  const bool may_change = traits.may_change;
  if (!started) {
    if (std::string no = refuse(name, input); !no.empty()) return {no, true, Value()};  // don't ask to approve what can't work
    if (std::string problem = check_mcp(name, input); !problem.empty()) {
      hide_code(problem);
      if (cancel_->load()) run.stop = true;
      return {problem, true, Value()};
    }
    std::string ask;
    if (hooked(HookEvent::PreTool, name)) {
      back_to_back = false;  // a hook can take a while too
      if (std::string no = check_call(name, input, ask); !no.empty()) {
        if (cancel_->load()) run.stop = true;
        return {"Not run: " + no, true, Value()};
      }
    }
    bool allowed = true;
    std::string feedback;
    if (traits.approval || !ask.empty()) {
      back_to_back = false;  // the user can take any amount of time
      std::string about = name == "process" ? processes_.about(input) : "";
      if (!ask.empty()) about += (about.empty() ? "" : "\n") + ask;
      Frontend::Approval a = fe_->approve(id, name, input, about, feedback);
      if (a == Frontend::Approval::AllowAlways && ask.empty()) {  // a hook that asks does so each time
        std::string key = always_key(name, input, cfg_.cwd);
        if (!key.empty()) always_allow_.insert(key);
      }
      allowed = a != Frontend::Approval::Deny;
    }
    // Nothing has happened since the save after the last command, but that has to finish before anything does.
    if (allowed && may_change && saved && back_to_back) finish_saving();
    else if (allowed && may_change && !cancel_->load()) save_files("", cancel_);
    if (cancel_->load()) {
      run.stop = true;
      return {"Not run: the user interrupted.", true, Value()};
    }
    if (!allowed) {
      if (feedback.empty()) run.stop = true;  // a plain "no" hands control back
      return {feedback.empty() ? "The user denied this tool call." : "The user denied this tool call and said: " + feedback,
              true, Value()};
    }
  }
  // On disk first if it may change something, so it's never taken for a call that didn't start. An exec
  // script's calls are covered by the exec call's own record.
  if (!nested_checks && !(started && may_change)) save(Value(Object{{"type", "call"}, {"id", id}}), may_change || name == "exec");
  if (!run.shown.count(id)) fe_->tool_running(id);
  command_calls_ = {};
  command_calls_.id = id;
  command_calls_.command = name == "bash" ? tool_summary(name, input) : "";
  ++tool_executions_;
  const auto tool_started = std::chrono::steady_clock::now();
  ToolResult res;
  if (name == "exec") {
    res = run_exec(id, input, run);
  } else {
    res = execute(name, input, back_to_back, traits, *run.batch, index, id, [&] {
      if (!started && next && !traits.approval) start_alongside(name, input, run, next(), nested_checks != nullptr);
    });
    // An exec script's own writes aren't in writes_left: the script sees each check as it goes.
    if (!nested_checks && is_file_write_tool(name))
      for (const auto& path : tool_paths(ToolContext{cfg_.cwd}, name, input))
        if (auto it = run.writes_left.find(path); it != run.writes_left.end() && !--it->second) run.writes_left.erase(it);
    if (cfg_.feedback && is_file_write_tool(name) && (!res.is_error || !res.changes.empty())) {
      std::vector<std::string> paths;
      if (name == "apply_patch") {
        for (const auto& change : res.changes)
          if (!change.deleted) paths.push_back(change.path);
      } else paths.push_back(tool_path(ToolContext{cfg_.cwd}, name, input));
      // Later writes check it, or the end of the response does if they don't run.
      if (!nested_checks) std::erase_if(paths, [&](const std::string& path) { return run.writes_left.contains(path); });
      std::vector<std::string> passed;
      auto diagnostics = feedback_.check_edits(paths, cancel_, &passed);
      // Say so when a write checks out, or the model tends to spend a call confirming it by hand.
      if (passed.size() == 1 && paths.size() == 1) res.text += "\nSyntax check passed.";
      else if (!passed.empty()) {
        res.text += "\nSyntax checks passed:";
        for (const auto& path : passed) res.text += " " + visible(path);
      }
      if (!diagnostics.empty()) {
        if (nested_checks) *nested_checks = std::move(diagnostics);
        else append_note(res, tagged(kNoteTag, diagnostics));
      }
    }
    tool_ms_ += std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - tool_started).count();
  }
  if (!ignored.empty()) append_note(res, tagged(kNoteTag, ignored));
  if (std::string calls = report_calls(); !calls.empty()) append_note(res, calls);
  if (command_calls_.declined) run.stop = true;  // as for one the model makes itself
  const bool noted = hooked(HookEvent::PostTool, name);
  if (noted)  // before the files are saved, so what a hook changes, such as by formatting, is part of the call
    if (std::string notes = notes_on_call(name, input, res); !notes.empty()) {
      if (nested_checks) *nested_checks += (nested_checks->empty() ? "" : "\n") + notes;
      else append_note(res, tagged(kNoteTag, notes));
    }
  if (may_change) {
    run.unsaved += (run.unsaved.empty() ? "" : "; ") + name + " " + tool_summary(name, input);
    // Even if it was interrupted. Commands that ran together are saved as one step, after the last of them.
    if (!run.batch->commands_left()) save_files_soon(std::exchange(run.unsaved, ""));
    std::vector<std::string> done = std::move(command_calls_.changes);
    done.push_back(name + " " + tool_summary(name, input).substr(0, 200) + (res.is_error ? " (failed)" : ""));
    for (const std::string& what : done) {
      ++*run.listed;
      if (*run.listed <= kMaxListed) *run.did += "\n- " + what;
      else if (*run.listed == kMaxListed + 1) *run.did += "\n- and more";
    }
  }
  run.after_bash = name == "bash" && !noted;
  run.after_save = may_change;
  if (cancel_->load()) run.stop = true;
  return res;
}

}  // namespace ax

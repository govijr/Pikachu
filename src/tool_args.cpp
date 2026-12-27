#include "tool_args.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <set>
#include <vector>

#include "tool_catalog.hpp"
#include "tools.hpp"

namespace ax {

namespace {

using json::Array;
using json::Object;
using json::Value;

using Names = std::map<std::string, std::string>;  // another harness's name -> the tool's own

const Names kPath = {{"file_path", "path"}, {"filePath", "path"},      {"filename", "path"},
                     {"file", "path"},      {"absolute_path", "path"}, {"target_file", "path"}};
const Names kEdit = {{"oldText", "old_string"},   {"old_text", "old_string"},     {"old_str", "old_string"},
                     {"oldString", "old_string"}, {"old", "old_string"},          {"newText", "new_string"},
                     {"new_text", "new_string"},  {"new_str", "new_string"},      {"newString", "new_string"},
                     {"new", "new_string"},       {"replaceAll", "replace_all"},  {"allow_multiple", "replace_all"}};

const std::map<std::string, Names>& aliases() {
  static const auto all = [] {
    std::map<std::string, Names> m;
    for (const char* tool : {"read_file", "write_file", "edit_file"}) m[tool] = kPath;
    m["read_file"].insert({{"start_line", "offset"}, {"startLine", "offset"}, {"line", "offset"},
                           {"lines", "limit"}, {"max_lines", "limit"}, {"num_lines", "limit"}});
    m["write_file"].insert({{"contents", "content"}, {"text", "content"}, {"data", "content"}, {"file_text", "content"}});
    m["edit_file"].insert(kEdit.begin(), kEdit.end());
    m["bash"] = {{"cmd", "command"}, {"script", "command"}, {"yield_time_ms", "wait_ms"}, {"timeout_ms", "wait_ms"}};
    m["process"] = {{"process_id", "id"}, {"session_id", "id"}, {"process", "id"}, {"chars", "input"},
                    {"yield_time_ms", "wait_ms"}, {"timeout_ms", "wait_ms"}, {"kill", "stop"}};
    m["apply_patch"] = {{"input", "patch"}, {"patch_text", "patch"}, {"patchText", "patch"}};
    m["search"] = {{"include", "glob"}, {"text", "query"}};
    m["web_fetch"] = {{"url", "urls"}};
    m["exec"] = {{"script", "code"}, {"source", "code"}};
    return m;
  }();
  return all;
}

// What other harnesses ask for that only describes a call, so leaving it out changes nothing.
bool only_describes(const std::string& key) {
  static const std::set<std::string> all = {"description", "explanation", "justification", "reason", "intent", "instruction"};
  return all.count(key) > 0;
}

// Where to run: leaving that out could do the work in the wrong folder.
bool names_a_folder(const std::string& key) {
  static const std::set<std::string> all = {"cwd", "workdir", "working_directory", "workingDirectory", "dir_path", "directory"};
  return all.count(key) > 0;
}

void rename(Value& input, const Names& names) {
  Value out{Object{}};
  for (const auto& [key, value] : input.members()) {
    const auto it = names.find(key);
    // The tool's own name wins if both are there.
    if (it == names.end()) out.set(key, value);
    else if (!input.find(it->second) && !out.find(it->second)) out.set(it->second, value);
  }
  input = std::move(out);
}

Value without(const Value& input, const std::string& gone) {
  Object out;
  for (const auto& [key, value] : input.members())
    if (key != gone) out.emplace_back(key, value);
  return Value(std::move(out));
}

bool number_in(const Value& v, double& out) {
  if (v.is_number()) return out = v.as_num(), true;
  if (!v.is_string() || v.as_str().empty()) return false;
  char* end = nullptr;
  out = std::strtod(v.as_str().c_str(), &end);
  return *end == '\0' && std::isfinite(out);
}

// bash waits in milliseconds. Others name a timeout in seconds or milliseconds, both as "timeout": nobody means
// under 10 seconds with 10000 of anything, or waits 10000 seconds for a command.
void convert_timeout(Value& input) {
  for (const char* key : {"timeout", "timeout_seconds", "timeoutSeconds", "timeout_sec"}) {
    const Value* given = input.find(key);
    double n = 0;
    if (!given || !number_in(*given, n) || n <= 0) continue;
    const bool ms = std::string(key) == "timeout" && n >= 10000;
    const Value wait(ms ? n : n * 1000);
    input = without(input, key);
    if (!input.find("wait_ms")) input.set("wait_ms", wait);
  }
  for (const char* key : {"run_in_background", "is_background", "background"}) {
    const Value* given = input.find(key);
    if (!given || !given->is_bool()) continue;
    const bool background = given->as_bool();
    input = without(input, key);
    if (background && !input.find("wait_ms")) input.set("wait_ms", 1000);  // long enough to see it fail to start
  }
}

// ["bash", "-lc", "make"], as some models write a command.
void unwrap_command(Value& input) {
  const Value* cmd = input.find("command");
  if (!cmd || !cmd->is_array() || cmd->size() != 3) return;
  const std::string shell = cmd->at(0).as_str(), flag = cmd->at(1).as_str();
  const std::string program = shell.substr(shell.find_last_of('/') + 1);
  if ((program != "bash" && program != "sh" && program != "zsh") || (flag != "-c" && flag != "-lc") || !cmd->at(2).is_string()) return;
  input.set("command", Value(cmd->at(2).as_str()));
}

// One edit written straight into the input, and edits sent as JSON text or as a single object.
void collect_edits(Value& input) {
  if (Value* edits = input.find("edits")) {
    Value parsed;
    if (edits->is_string() && json::try_parse(edits->as_str(), parsed)) *edits = std::move(parsed);
    if (edits->is_object()) *edits = Value(Array{*edits});
    if (edits->is_array())
      for (Value& edit : edits->items_mut())
        if (edit.is_object()) rename(edit, kEdit);
    return;
  }
  if (!input.find("old_string") && !input.find("new_string")) return;
  Object edit;
  for (const char* key : {"old_string", "new_string", "replace_all"})
    if (const Value* v = input.find(key)) edit.emplace_back(key, *v);
  for (const char* key : {"old_string", "new_string", "replace_all"}) input = without(input, key);
  input.set("edits", Value(Array{Value(std::move(edit))}));
}

void convert_line_range(Value& input) {
  if (const Value* range = input.find("view_range"); range && range->is_array() && range->size() == 2) {
    const double from = range->at(0).as_num(1), to = range->at(1).as_num(-1);
    input = without(input, "view_range");
    input.set("offset", from);
    if (to >= from) input.set("limit", to - from + 1);
  }
  for (const char* key : {"end_line", "endLine"}) {
    const Value* last = input.find(key);
    double to = 0;
    if (!last || !number_in(*last, to)) continue;
    double from = 1;
    if (const Value* first = input.find("offset")) number_in(*first, from);
    input = without(input, key);
    if (to >= from && !input.find("limit")) input.set("limit", to - from + 1);
  }
}

// "42" for a number and "true" for a boolean.
void convert_types(Value& input, const Value& definition) {
  for (const auto& [key, schema] : definition["input_schema"]["properties"].members()) {
    Value* v = input.find(key);
    if (!v || !v->is_string()) continue;
    const std::string& type = schema["type"].as_str();
    double n = 0;
    if ((type == "integer" || type == "number") && number_in(*v, n)) *v = Value(n);
    else if (type == "boolean" && (v->as_str() == "true" || v->as_str() == "false")) *v = Value(v->as_str() == "true");
    else if (type == "array" && !v->as_str().empty() && v->as_str()[0] != '[') *v = Value(Array{*v});
  }
}

bool is_required(const Value& definition, const std::string& name) {
  for (const Value& r : definition["input_schema"]["required"].items())
    if (r.as_str() == name) return true;
  return false;
}

std::string quoted_list(const std::vector<std::string>& names) {
  std::string out;
  for (const std::string& n : names) out += (out.empty() ? "\"" : ", \"") + visible(clip_text(n, 60)) + "\"";
  return out;
}

}  // namespace

json::Value canonical_input(const std::string& tool, json::Value input) {
  if (!input.is_object()) return input;
  const Value* definition = local_tool(tool);
  if (!definition) return input;
  if (const auto it = aliases().find(tool); it != aliases().end())
    if (std::any_of(input.members().begin(), input.members().end(), [&](const auto& m) { return it->second.count(m.first) > 0; }))
      rename(input, it->second);
  if (tool == "bash") convert_timeout(input), unwrap_command(input);
  if (tool == "read_file") convert_line_range(input);
  if (tool == "edit_file") collect_edits(input);
  if (tool == "search" && input.find("pattern")) {  // a pattern is a regular expression everywhere else
    rename(input, {{"pattern", "query"}});
    if (!input.find("mode")) input.set("mode", "regex");
  }
  convert_types(input, *definition);
  return input;
}

std::string parameters_text(const Value& definition) {
  std::string out;
  for (const auto& [name, schema] : definition["input_schema"]["properties"].members())
    out += (out.empty() ? "" : ", ") + name + " (" + schema["type"].as_str() + (is_required(definition, name) ? ", required)" : ")");
  return out;
}

std::string signature_text(const Value& definition) {
  std::string out;
  for (const auto& [name, schema] : definition["input_schema"]["properties"].members()) {
    (void)schema;
    out += (out.empty() ? "" : ", ") + name + (is_required(definition, name) ? "" : "?");
  }
  return definition["name"].as_str() + "(" + out + ")";
}

InputCheck check_input(const Value& definition, const Value& input) {
  const std::string& tool = definition["name"].as_str();
  const Value& properties = definition["input_schema"]["properties"];
  if (!input.is_object()) return {tool + ": the input must be a JSON object. It takes: " + parameters_text(definition) + ".", ""};
  std::vector<std::string> missing, unknown, folders;
  for (const Value& r : definition["input_schema"]["required"].items())
    if (const Value* v = input.find(r.as_str()); !v || v->is_null()) missing.push_back(r.as_str());
  for (const auto& [key, value] : input.members()) {
    (void)value;
    if (properties.find(key) || only_describes(key)) continue;
    unknown.push_back(key);
    if (tool == "bash" && names_a_folder(key)) folders.push_back(key);
  }
  const std::string takes = " It takes: " + parameters_text(definition) + ".";
  if (!missing.empty())
    return {tool + ": missing " + quoted_list(missing) + "." +
                (unknown.empty() ? "" : " It has no argument " + quoted_list(unknown) + ".") + takes, ""};
  if (!folders.empty())
    return {"Not run: bash has no argument " + quoted_list(folders) +
                ". Commands run in the working directory; start this one with cd to run it somewhere else.", ""};
  if (unknown.empty()) return {};
  return {"", "[pikachu] " + tool + " has no argument " + quoted_list(unknown) + ", so it was ignored." + takes};
}

}  // namespace ax

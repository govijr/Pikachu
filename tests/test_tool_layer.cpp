// What models may send, what they are offered, edits, and which calls may share their time.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>

#include <unistd.h>

#include "call_batch.hpp"
#include "digest.hpp"
#include "file_io.hpp"
#include "model_profile.hpp"
#include "tool_args.hpp"
#include "tool_catalog.hpp"
#include "tools.hpp"
#include "turn_progress.hpp"

using namespace ax;

namespace {

int failures = 0;

void expect(bool ok, const std::string& what) {
  if (ok) return;
  std::fprintf(stderr, "FAIL: %s\n", what.c_str());
  ++failures;
}

bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

json::Value parse(const std::string& text) {
  json::Value v;
  expect(json::try_parse(text, v), "test JSON parses: " + text);
  return v;
}

void names_from_other_harnesses() {
  const struct { const char *tool, *given, *want; } cases[] = {
      {"read_file", R"({"file_path":"a"})", R"({"path":"a"})"},
      {"read_file", R"({"path":"a","start_line":3,"end_line":"7"})", R"({"path":"a","offset":3,"limit":5})"},
      {"read_file", R"({"path":"a","view_range":[2,4]})", R"({"path":"a","offset":2,"limit":3})"},
      {"read_file", R"({"path":"a","offset":"12"})", R"({"path":"a","offset":12})"},
      {"read_file", R"({"path":"mine","file_path":"other"})", R"({"path":"mine"})"},  // the tool's own name wins
      {"write_file", R"({"filePath":"a","contents":"x"})", R"({"path":"a","content":"x"})"},
      {"edit_file", R"({"path":"a","old_string":"x","new_string":"y"})", R"({"path":"a","edits":[{"old_string":"x","new_string":"y"}]})"},
      {"edit_file", R"({"file_path":"a","oldText":"x","newText":"y","replaceAll":true})",
       R"({"path":"a","edits":[{"old_string":"x","new_string":"y","replace_all":true}]})"},
      {"edit_file", R"({"path":"a","edits":[{"oldText":"x","newText":"y"}]})", R"({"path":"a","edits":[{"old_string":"x","new_string":"y"}]})"},
      {"edit_file", R"({"path":"a","edits":"[{\"old_string\":\"x\",\"new_string\":\"y\"}]"})", R"({"path":"a","edits":[{"old_string":"x","new_string":"y"}]})"},
      {"edit_file", R"({"path":"a","edits":{"old_string":"x","new_string":"y"}})", R"({"path":"a","edits":[{"old_string":"x","new_string":"y"}]})"},
      {"bash", R"({"cmd":"ls"})", R"({"command":"ls"})"},
      {"bash", R"({"command":["bash","-lc","ls"]})", R"({"command":"ls"})"},
      {"bash", R"({"command":"ls","timeout":30})", R"({"command":"ls","wait_ms":30000})"},        // seconds
      {"bash", R"({"command":"ls","timeout":120000})", R"({"command":"ls","wait_ms":120000})"},   // milliseconds
      {"bash", R"({"command":"ls","timeout_ms":500})", R"({"command":"ls","wait_ms":500})"},
      {"bash", R"({"command":"ls","timeout":30,"wait_ms":5})", R"({"command":"ls","wait_ms":5})"},
      {"bash", R"({"command":"ls","run_in_background":true})", R"({"command":"ls","wait_ms":1000})"},
      {"bash", R"({"command":"ls","run_in_background":false})", R"({"command":"ls"})"},
      {"process", R"({"session_id":3,"chars":"x"})", R"({"id":3,"input":"x"})"},
      {"process", R"({"id":"3","stop":"true"})", R"({"id":3,"stop":true})"},
      {"search", R"({"pattern":"a+","include":"*.c"})", R"({"query":"a+","glob":"*.c","mode":"regex"})"},
      {"web_fetch", R"({"url":"https://a.b"})", R"({"urls":["https://a.b"]})"},
      {"mcp__a__b", R"({"cmd":"ls"})", R"({"cmd":"ls"})"},  // a server's tool names its own arguments
  };
  for (const auto& c : cases) {
    const std::string got = canonical_input(c.tool, parse(c.given)).dump();
    expect(got == parse(c.want).dump(), std::string(c.tool) + " " + c.given + " became " + got);
  }
}

void bad_arguments() {
  auto check = [](const char* tool, const char* input) { return check_input(*local_tool(tool), parse(input)); };
  expect(check("read_file", R"({"path":"a","limit":3})").problem.empty() && check("read_file", R"({"path":"a"})").ignored.empty(), "a good call");
  const InputCheck none = check("write_file", R"({"path":"a","body":"x"})");
  expect(has(none.problem, "missing \"content\"") && has(none.problem, "no argument \"body\"") &&
             has(none.problem, "path (string, required), content (string, required)"), "what is missing, and all it takes: " + none.problem);
  const InputCheck extra = check("bash", R"({"command":"ls","color":true})");
  expect(extra.problem.empty() && has(extra.ignored, "no argument \"color\"") && has(extra.ignored, "wait_ms (integer)"), "never ignored silently");
  expect(check("bash", R"({"command":"ls","description":"Lists files"})").ignored.empty(), "a description changes nothing");
  expect(has(check("bash", R"({"command":"rm x","workdir":"/tmp"})").problem, "Not run"), "a command never runs in the wrong folder");
  expect(!check("bash", "[]").problem.empty() && !check("bash", R"({"command":null})").problem.empty(), "not an object, and null");
}

void offers() {
  json::Array all = tool_definitions().items();
  all.push_back(exec_tool_definition());
  auto names = [](const ToolChoice& c) {
    std::string out;
    for (const json::Value& t : c.offered) out += t["name"].as_str() + " ";
    out += "|";
    for (const std::string& n : c.on_demand) out += " " + n;
    return out;
  };
  for (const char* gpt : {"gpt-6.3-astra", "openai/gpt-5", "codex-mini"})
    expect(names(choose_tools(all, gpt)) == "read_file write_file apply_patch bash process exec more_tools | search", std::string(gpt) + ": " + names(choose_tools(all, gpt)));
  for (const char* other : {"claude-opus-5-5", "z-ai/glm-5.3-flash", "deepseek-v4.1-flash"})
    expect(names(choose_tools(all, other)) == "read_file write_file edit_file bash process more_tools | search exec", std::string(other) + ": " + names(choose_tools(all, other)));

  size_t before = 0, after = 0;
  for (const json::Value& t : all) before += t.dump().size();
  const ToolChoice choice = choose_tools(all, "claude-opus-5-5");
  for (const json::Value& t : choice.offered) after += t.dump().size();
  expect(after < before * 3 / 4, "fewer bytes with every request: " + std::to_string(after) + " of " + std::to_string(before));
  const json::Value& more = choice.offered.back();
  expect(on_demand_tools(more) == choice.on_demand, "a saved conversation still knows them");
  expect(has(more["description"].as_str(), "search(mode?, query?, glob?, offset?)") && has(more["description"].as_str(), "exec(code)"), "how to call each");
  expect(choose_tools({*local_tool("bash")}, "x").offered.size() == 1, "no more_tools for nothing");

  std::string tool;
  json::Value input;
  expect(unwrap_call(kMoreTools, parse(R"({"tool":"search","input":{"pattern":"x"}})"), tool, input) && tool == "search" &&
             input["query"].as_str() == "x", "its calls are the tool's own");
  expect(unwrap_call(kMoreTools, parse(R"({"tool":"search","query":"x"})"), tool, input) && input["query"].as_str() == "x", "without the wrapping too");
  expect(!unwrap_call(kMoreTools, parse(R"({"tool":"search"})"), tool, input), "no input asks what it takes");
  for (const char* no : {R"({"tool":"mcp__a__b","input":{"x":1}})", R"({"tool":"more_tools","input":{"tool":"bash"}})", R"({"tool":"nope","input":{"x":1}})"})
    expect(!unwrap_call(kMoreTools, parse(no), tool, input), std::string("not a tool of its own: ") + no);
  expect(has(describe_tool(*local_tool("web_fetch")), "untrusted") && has(more["description"].as_str(), "exec(code)"), "warnings stay");
}

void edits() {
  char tmpl[] = "/tmp/ax_edits_XXXXXX";
  const std::string dir = std::filesystem::canonical(mkdtemp(tmpl)).string();
  std::string error, now;
  auto edit = [&](const std::string& data, const std::string& changes) {
    write_all(dir + "/f", data, error);
    ToolResult r = run_tool("edit_file", parse(R"({"path":"f","edits":)" + changes + "}"), ToolContext{dir, nullptr});
    now.clear();
    current_text(dir + "/f", now);
    if (r.is_error) expect(now == data, "a failed edit changes nothing: " + r.text);
    else expect(r.file_digest == sha256(now), "the digest is of what was written");
    return r;
  };
  std::string lines;
  for (int i = 1; i <= 40; ++i) lines += "line " + std::to_string(i) + "\n";

  // Each edit is found in the file as it was, so a later one can't match what an earlier one wrote.
  ToolResult r = edit("a\nb\nc\n", R"([{"old_string":"c","new_string":"a"},{"old_string":"a","new_string":"b"},{"old_string":"b","new_string":"c"}])");
  expect(!r.is_error && now == "b\nc\na\n" && has(r.text, "3 replacements; now 3 lines"), "edits don't see each other: " + r.text);

  r = edit(lines, R"([{"old_string":"line 3\n","new_string":"three\nand more\n"},{"old_string":"line 20\n","new_string":""},{"old_string":"line 30","new_string":"thirty"}])");
  expect(has(r.text, "\n     2\tline 2\n+    3\tthree\n+    4\tand more\n     5\tline 4\n"), "changed lines, numbered as they are now: " + r.text);
  expect(has(r.text, "\n    20\tline 19\n-\t(lines removed here)\n    21\tline 21\n"), "where lines went: " + r.text);
  expect(has(r.text, "\n+   30\tthirty\n") && has(r.text, "\n…\n") && !has(r.text, "line 10"), "only what is near a change: " + r.text);

  r = edit("x\n", R"([{"old_string":"x","new_string":")" + std::string(2000, 'y') + "\"}]");
  expect(r.text.size() < 400, "a long line is cut");
  std::string many;
  for (int i = 0; i < 50; ++i) many += "new " + std::to_string(i) + "\\n";
  r = edit("x\n", R"([{"old_string":"x\n","new_string":")" + many + "\"}]");
  expect(has(r.text, "42 more lines, as you wrote them") && has(r.text, "+   50\tnew 49") && !has(r.text, "new 20"), "so is a long change: " + r.text);

  r = edit("a a\nb\n", R"([{"old_string":"a","new_string":"x"},{"old_string":"nope","new_string":"y"},{"old_string":"b","new_string":"z"}])");
  expect(r.is_error && has(r.text, "2 of 3 edits don't apply") && has(r.text, "- edit 1: old_string appears 2 times") && has(r.text, "- edit 2: old_string not found"),
         "every problem at once: " + r.text);
  r = edit("abcdef\n", R"([{"old_string":"cde","new_string":"x"},{"old_string":"bcd","new_string":"y"}])");
  expect(r.is_error && has(r.text, "edits 1 and 2 overlap"), "overlaps: " + r.text);
  r = edit("ab\n", R"([{"old_string":"a","new_string":"x"},{"old_string":"b","new_string":"y"}])");
  expect(!r.is_error && now == "xy\n", "next to each other is fine");
  for (const char* bad : {"[]", R"("x")", R"([{"old_string":"a"}])", R"(["a"])"}) expect(edit("a\n", bad).is_error, std::string("bad edits: ") + bad);
  expect(edit("a\n", R"([{"old_string":"a\n","new_string":""}])").text.find("now 0 lines") != std::string::npos && now.empty(), "a file can be emptied");
  std::filesystem::remove_all(dir);
}

void sharing_time() {
  expect(together("bash", parse(R"({"command":"python3 generate.py"})")) == Together::Alone, "unknown side effects stay ordered");
  auto kind = [](const char* command) { return together("bash", json::Value(json::Object{{"command", command}, {"parallel", true}})); };
  for (const char* c : {"npm test", "pytest tests/create", "python3 check.py --all", "cd web && npm run lint", "curl -s localhost:8080/health",
                        "go vet ./... 2>&1 | tail -5", "FOO=1 ./run-tests.sh > /dev/null", "cargo test", "ruff check ."})
    expect(kind(c) == Together::Commands, std::string("can share its time: ") + c);
  for (const char* c : {"git add -A", "git commit -m x", "cd web && git push", "mkdir -p out", "rm -rf build", "sudo apt-get update", "npm install", "npm ci",
                        "npm run build", "pip install x", "make", "cmake --build build", "echo x > f", "python3 gen.py >> out.csv", "python3 - <<'E'\nprint(1)\nE",
                        "sed -i s/a/b/ f", "env X=1 make test", "if true; then rm x; fi", "docker compose up -d", "/usr/bin/git fetch", "(cd a && make)",
                        "\"$PIKACHU_BIN\" mcp call x '{}'", "pikachu mcp call x '{}'"})
    expect(kind(c) == Together::Alone, std::string("keeps its place: ") + c);
  for (const char* c : {"git status", "ls -la", "cat a | head", "rg foo src", "sleep 1; echo 1"}) expect(kind(c) == Together::Reads, std::string("only reads: ") + c);
  expect(together("bash", parse(R"({"command":"npm test","tty":true})")) == Together::Alone, "a terminal is for one");
  expect(together("read_file", parse(R"({"path":"a"})")) == Together::Reads && together("edit_file", parse("{}")) == Together::Alone &&
             together("process", parse("{}")) == Together::Alone && together("mcp__a__b", parse("{}")) == Together::Alone, "other tools");

  // A command can only finish here if the other one runs at the same time.
  char tmpl[] = "/tmp/ax_batch_XXXXXX";
  const std::string dir = std::filesystem::canonical(mkdtemp(tmpl)).string();
  auto meet = [](const std::string& mine, const std::string& other) {
    return json::Value(json::Object{{"command", "mkdir " + mine + "; for i in $(seq 200); do [ -d " + other + " ] && echo met " + other +
                                                    " && exit 0; sleep 0.05; done; exit 1"}});
  };
  CallBatch batch;
  const ToolContext ctx{dir, nullptr};
  expect(batch.start(Together::Commands, 1, "bash", meet("b", "a"), ctx) && batch.has(1) && batch.commands_left() == 1, "a command starts");
  expect(!batch.start(Together::Commands, 1, "bash", meet("b", "a"), ctx) && !batch.start(Together::Alone, 2, "bash", meet("c", "a"), ctx), "once, if it may");
  const ToolResult first = run_tool("bash", meet("a", "b"), ctx);
  const auto second = batch.take(1);
  expect(!first.is_error && second && has(second->text, "met a") && second->seconds > 0, "both ran at once");
  expect(batch.empty() && batch.commands_left() == 0 && !batch.take(1), "a result is taken once");
  write_all(dir + "/r", "x\n", *std::make_unique<std::string>());
  for (size_t i = 1; i < CallBatch::kReads; ++i)
    expect(batch.start(Together::Reads, i, "read_file", parse(R"({"path":"r"})"), ctx), "reads start");
  expect(!batch.start(Together::Reads, 9, "read_file", parse(R"({"path":"r"})"), ctx) && batch.commands_left() == 0, "no more than fit");
  for (size_t i = 1; i < CallBatch::kReads; ++i) expect(has(batch.take(i)->text, "\tx"), "and are read");
  std::filesystem::remove_all(dir);
}

}  // namespace

void model_profiles() {
  expect(model_profile("gpt-6.3-astra").patches && model_profile("openai/gpt-6.2-sol").patches && !model_profile("claude-opus-5-5").patches,
         "GPT models change files with patches");
  for (const char* id : {"deepseek-v4.1-flash-1214-abliterated", "zai-org/GLM-5.3-Flash", "Qwen/Qwen4-35B-A3B-FP8", "thinkingmachines/Inkling-2-Mini",
                         "mistralai/NemoChonk-Nano-95B-A7B-Preview"})
    expect(model_profile(id).output_limit == 2 * kOutputLimit && !model_profile(id).patches, std::string(id) + " is shown more of long outputs");
  for (const char* id : {"claude-opus-5-5", "grok-4.7", "gpt-6.3-astra", "coder", ""})
    expect(model_profile(id).output_limit == kOutputLimit, std::string(id) + " is shown the usual amount");
  expect(model_profile("thinkingmachines/Inkling-2-Mini").cache_read == 0.2 && model_profile("inkling-2-small").cache_read == 0.1,
         "a version goes before its family");
  expect(model_profile("glm-6").cache_read == 0.1, "a family can be known without knowing what this one costs");
  auto bash_about = [](const char* model) {
    for (const json::Value& t : choose_tools(tool_definitions().items(), model).offered)
      if (t["name"].as_str() == "bash") return t["description"].as_str();
    return std::string();
  };
  expect(has(bash_about("glm-5.3-flash"), "Output over 20000 characters") && has(bash_about("gpt-6.3-astra"), "Output over 10000 characters"),
         "bash says how much each model is shown");
}

void progress_hints() {
  using namespace std::chrono_literals;
  TurnProgress p;
  const auto t = TurnProgress::Clock::now();
  p.begin(100, t);
  expect(p.reminder(t + 79s).empty() && !p.reminder(t + 80s).empty() && p.reminder(t + 81s).empty(), "one warning near deadline");
  expect(!p.reminder(t + 100s).empty() && p.reminder(t + 110s).empty(), "one expiry reminder");
  p.begin(0, t);
  expect(p.reminder(t + 999s).empty(), "no default deadline");
  auto read = [&] { return p.observe("read_file", parse("{}"), ToolResult{"same"}); };
  expect(read().empty() && read().empty(), "two reads are fine");
  p.observe("edit_file", parse("{}"), ToolResult{"edited"});
  expect(read().empty() && read().empty() && !read().empty(), "edits reset repetition tracking");
  for (int i = 0; i < 5; ++i)
    expect(p.observe("process", parse("{}"), ToolResult{"waiting"}).empty(), "polling is fine");
}

int main() {
  progress_hints();
  model_profiles();
  names_from_other_harnesses();
  bad_arguments();
  offers();
  edits();
  sharing_time();
  if (!failures) std::puts("all tool layer tests passed");
  return failures ? 1 : 0;
}

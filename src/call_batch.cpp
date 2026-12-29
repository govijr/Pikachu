#include "call_batch.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <set>
#include <system_error>
#include <utility>
#include <vector>

#include "path_policy.hpp"
#include "rpc.hpp"
#include "shell_policy.hpp"
#include "web.hpp"

namespace ax {

namespace {

// The words of each command in a line, split at ; | & and newlines outside quotes. Only good enough to recognize
// programs: quotes are dropped, and nothing is expanded. `writes`: something is written to a file.
std::vector<std::vector<std::string>> commands_in(const std::string& line, bool& writes) {
  std::vector<std::vector<std::string>> out(1);
  std::string word;
  char quote = 0;
  auto end_word = [&] {
    if (!word.empty()) out.back().push_back(std::exchange(word, ""));
  };
  for (size_t i = 0; i < line.size(); ++i) {
    const char c = line[i];
    if (quote) {
      if (c == quote) quote = 0;
      else word += c;
    } else if (c == '\'' || c == '"') {
      quote = c;
    } else if (c == '\\' && i + 1 < line.size()) {
      if (line[++i] != '\n') word += line[i];
    } else if (c == '<' && i + 1 < line.size() && line[i + 1] == '<') {
      writes = true;  // a here-document: what follows isn't commands
      return out;
    } else if (c == '>') {
      size_t at = i + 1;
      while (at < line.size() && (line[at] == '>' || line[at] == ' ')) ++at;
      // 2>&1 and /dev/null aren't files.
      writes = writes || !(line[at] == '&' || line.compare(at, 9, "/dev/null") == 0);
      end_word();
      i = at - 1;
      if (at < line.size() && line[at] == '&') i = at;  // not the end of a command
    } else if (c == ';' || c == '|' || c == '&' || c == '\n' || c == '(' || c == ')') {
      end_word();
      if (!out.back().empty()) out.emplace_back();
    } else if (std::isspace(static_cast<unsigned char>(c))) {
      end_word();
    } else {
      word += c;
    }
  }
  end_word();
  return out;
}

bool assigns(const std::string& word) {
  const size_t eq = word.find('=');
  return eq != std::string::npos && eq > 0 &&
         std::all_of(word.begin(), word.begin() + static_cast<long>(eq), [](unsigned char c) { return std::isalnum(c) || c == '_'; });
}

}  // namespace

bool is_setup_command(const std::string& command) {
  static const std::set<std::string> programs = {
      "git", "mkdir", "rmdir", "rm", "mv", "cp", "ln", "touch", "chmod", "chown", "install", "tee", "dd", "truncate", "patch",
      "unzip", "gunzip", "tar", "rsync", "sed", "perl", "kill", "pkill", "killall", "export", "source", ".", "cd", "eval",
      "make", "gmake", "cmake", "ninja", "meson", "bazel", "mvn", "gradle", "gradlew", "msbuild", "xcodebuild", "autoconf",
      "configure", "apt", "apt-get", "dpkg", "yum", "dnf", "apk", "brew", "pip", "pip3", "docker", "docker-compose", "podman",
      "systemctl", "service", "launchctl", "createdb", "dropdb", "psql", "mysql", "sqlite3"};
  static const std::set<std::string> actions = {"build", "install", "ci", "add", "remove", "uninstall", "update", "upgrade", "sync",
                                                "init", "create", "clean", "migrate", "generate", "publish", "deploy", "up", "down"};
  static const std::set<std::string> wrappers = {"sudo", "env", "time", "nohup", "nice", "command", "exec", "then", "do", "else",
                                                 "if", "while", "until", "!", "{"};
  bool writes = false;
  for (const auto& words : commands_in(command, writes)) {
    size_t at = 0;
    while (at < words.size() && (wrappers.count(words[at]) || assigns(words[at]))) ++at;
    if (at == words.size()) continue;
    const std::string program = words[at].substr(words[at].find_last_of('/') + 1);
    // Moving to a folder is a step only for the rest of its own line.
    if (program == "cd" && words.size() == at + 2) continue;
    if (programs.count(program)) return true;
    for (size_t i = at + 1; i < words.size(); ++i)
      if (actions.count(words[i])) return true;
  }
  return writes;
}

Together together(const std::string& tool, const json::Value& input, bool explicit_group) {
  if (tool == "read_file" || tool == "search" || is_web_tool(tool)) return Together::Reads;
  if (tool != "bash" || input["tty"].as_bool()) return Together::Alone;
  const std::string& command = input["command"].as_str();
  if (is_read_only_command(command)) return Together::Reads;
  // `pikachu mcp call` is answered by the agent itself, for one command at a time.
  if (command.find("mcp call") != std::string::npos || command.find("PIKACHU_") != std::string::npos) return Together::Alone;
  if (!explicit_group && !input["parallel"].as_bool()) return Together::Alone;
  return is_setup_command(command) ? Together::Alone : Together::Commands;
}

bool CallBatch::start(Together kind, size_t index, const std::string& name, const json::Value& input, ToolContext context) {
  const bool command = kind == Together::Commands;
  if (kind == Together::Alone || jobs_.size() >= (command ? kCommands : kReads) - 1 || jobs_.count(index)) return false;
  std::string path;
  FileStamp stamp;
  if (name == "read_file") {
    path = tool_path(context, name, input);
    if (path.empty() || sensitive_path(path, context.cwd, false, "", false)) return false;
    stamp = stamp_of(path);
    if (stamp.size < 0 || stamp.size > (16 << 20)) return false;
  }
  try {
    auto future = std::async(std::launch::async, [name, input, context = std::move(context)] {
      block_sigint();  // Ctrl-C is the main thread's
      if (context.cancel && context.cancel->load()) return ToolResult{"Not run: the user interrupted.", true};
      const auto started = std::chrono::steady_clock::now();
      ToolResult result = run_tool(name, input, context);
      result.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
      return result;
    });
    jobs_.emplace(index, Job{path, stamp, command, std::move(future)});
    commands_ += command;
    return true;
  } catch (const std::system_error&) {
    return false;  // use the ordinary serial path if threads are unavailable
  }
}

std::optional<ToolResult> CallBatch::take(size_t index) {
  auto entry = jobs_.extract(index);
  if (!entry) return {};
  Job& job = entry.mapped();
  commands_ -= job.command;
  auto result = job.result.get();
  if (!job.path.empty() && stamp_of(job.path) != job.stamp)
    return ToolResult{"File changed during the batch. Read it again.", true};
  return result;
}
}

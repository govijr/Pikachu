// Tool calls that run at the same time as the one the agent is on: the reads, or the commands, that come right after it
// in the same reply. Their results are taken in the order the model made the calls.
#pragma once
#include <cstdint>
#include <future>
#include <map>
#include <optional>
#include <string>
#include "tools.hpp"
#include "workspace.hpp"

namespace ax {

// What a call can share its time with. Reads and commands don't mix: a read after a command is probably about what the
// command did, and waiting for a read costs next to nothing.
enum class Together : uint8_t {
  Alone,     // runs in its place, after everything before it and before everything after it
  Reads,     // changes nothing: file reads, searches, web reads and read-only commands
  Commands,  // a command that can take a while and doesn't look like a step for the next one, such as a test run
};
Together together(const std::string& tool, const json::Value& input, bool explicit_group = false);
// Whether a command prepares something that others may need, so it has to keep its place: git changes, making or moving
// files, installs, builds, writing output to a file, or stopping something. A guess from its words, on the safe side.
bool is_setup_command(const std::string& command);

class CallBatch {
 public:
  // How many run at once, the agent's own call included. Commands mostly wait, so more of them fit.
  static constexpr size_t kReads = 4, kCommands = 8;
  bool empty() const { return jobs_.empty(); }
  bool has(size_t index) const { return jobs_.count(index) > 0; }
  size_t commands_left() const { return commands_; }  // started, and not taken yet
  // Starts a call on a thread of its own. False if it has to run in its place after all.
  bool start(Together kind, size_t index, const std::string& name, const json::Value& input, ToolContext context);
  std::optional<ToolResult> take(size_t index);  // waits for it

 private:
  struct Job {
    std::string path;  // of a file read, to notice if it changed meanwhile
    FileStamp stamp;
    bool command = false;
    std::future<ToolResult> result;
  };
  std::map<size_t, Job> jobs_;
  size_t commands_ = 0;
};
}

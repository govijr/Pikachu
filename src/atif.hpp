// A record of a run as one JSON file, in the Agent Trajectory Interchange Format (ATIF) that benchmarks read: what the
// model was told, what it thought, said and called, what came back, and the tokens of each request.
#pragma once

#include <chrono>
#include <cstddef>
#include <optional>
#include <string>

#include "json.hpp"

namespace ax {

struct Usage;  // stream.hpp

class Trajectory {
 public:
  Trajectory(std::string path, std::string session) : path_(std::move(path)), session_(std::move(session)) {}

  // What the model is and is offered. Call before the first change, and again when it is different.
  void setup(const std::string& model, const std::string& effort, const json::Value& system, const json::Value& tools);
  // A request that was answered. Counts for the next reply that is kept.
  void used(const Usage& usage, std::optional<double> cost);
  // The history changed: `remove` messages at `at` made way for `add`. `size` is how many there were before. What was
  // already recorded stays, as it did happen, except for a last message that is replaced before it is sent.
  void changed(size_t at, size_t size, size_t remove, const json::Array& add);

  // Writes the file, whole each time so that it is complete whenever the run is killed. Without `now`, a file that takes
  // long to write is left for later if it was just written. Returns why it couldn't, or "".
  std::string write(bool now);

 private:
  void add(const json::Value& message);
  json::Object step(const char* source, std::string message) const;

  std::string path_, session_, model_, effort_;
  json::Value system_, tools_;
  json::Array steps_;
  // How it was before the last message, in case that is replaced.
  size_t steps_before_ = 0;
  json::Value last_before_;
  struct Tokens {
    int64_t prompt = 0, cached = 0, output = 0;
    double cost = 0;
    int requests = 0;
    bool priced = true;
  };
  static json::Object metrics(const Tokens& t, const char* prefix);
  Tokens pending_, total_;
  std::chrono::steady_clock::time_point written_{};
  std::chrono::steady_clock::duration took_{};
};

}  // namespace ax

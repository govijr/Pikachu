// The finish check: before a turn ends, a reviewer that has seen none of the work compares the result with the words of
// the request. Models often stop with time to spare, sure of a result that misses something the request says. The
// reviewer only reads; what it finds goes back to the agent, which has to show who is right.
#pragma once

#include <string>

namespace ax {

constexpr int kMaxFinishChecks = 2;    // in one turn
constexpr int kFinishCheckTurns = 8;   // model requests per check, before it is asked for its verdict

struct FinishReview {
  bool done = true;
  std::string findings;  // what is missing, if it isn't done
};

// The reviewer's first message. `did` lists the calls that may have changed something; `reply` is what the agent says.
std::string finish_brief(const std::string& request, const std::string& did, const std::string& reply);
// Asks a reviewer that has used up its requests for its verdict.
std::string finish_last_call();
// What a reviewer's reply came to. One that doesn't end as asked counts as done: it can't hold up the user.
FinishReview read_review(const std::string& reply);
// What the agent is told when something is missing.
std::string finish_note(const std::string& findings);

}  // namespace ax

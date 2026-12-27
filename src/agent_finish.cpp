// The agent's side of the finish check: runs the reviewer as a child agent that can only read (see finish_check.hpp).
#include "agent.hpp"
#include "finish_check.hpp"
#include "roles.hpp"
#include "task_group.hpp"

#include <memory>

namespace ax {

namespace {

// Shows what the reviewer looks at as notices, and passes on what it has to ask.
class ReviewerFrontend : public Frontend {
 public:
  explicit ReviewerFrontend(Frontend& parent) : parent_(parent) {}
  Approval approve(const std::string& id, const std::string& name, const json::Value& input, const std::string& about,
                   std::string& feedback) override {
    return parent_.approve(id, name, input, "finish check" + (about.empty() ? "" : ": " + about), feedback);
  }
  void tool_start(const std::string&, const std::string& name, const json::Value& input) override {
    parent_.notice(Level::Info, visible("finish check › " + name + " " + tool_summary(name, input)));
  }
  void notice(Level level, const std::string& message) override {
    if (level != Level::Info) parent_.notice(level, "finish check: " + message);
  }

 private:
  Frontend& parent_;
};

}  // namespace

bool Agent::held_by_finish_check(const std::string& did, size_t changes, FinishState& state) {
  // Only work can be unfinished: a question that was answered, or a review that nothing has happened since, is done.
  if (!cfg_.finish_check || cfg_.policy || changes == state.changes || state.checks >= kMaxFinishChecks) return false;
  state.changes = changes;
  ++state.checks;

  Role role;
  role.name = "finish-check";
  role.max_turns = kFinishCheckTurns;
  Config cfg;
  std::string error;
  if (!child_config(cfg_, role, "", cfg_.finish_check_model, "", cfg, error)) {
    fe_->notice(Frontend::Level::Warn, "finish check: " + error);
    return false;
  }
  auto policy = std::make_shared<ToolPolicy>();
  policy->task = role.name;
  policy->tools = {"read_file", "search", "bash"};
  cfg.policy = policy;
  cfg.finish_check = false;

  finish_saving();
  fe_->notice(Frontend::Level::Info, "checking the result against the request" +
                                         (cfg.model == cfg_.model ? "" : " with " + visible(cfg.model)));
  ReviewerFrontend fe(*fe_);
  Agent reviewer(cfg, &fe, nullptr, cancel_);
  std::string stop = reviewer.run_turn(finish_brief(request_, untagged(did), untagged(last_reply())));
  if (stop == "max_turns" && !cancel_->load()) {
    reviewer.config().max_turns = 1;
    stop = reviewer.run_turn(finish_last_call());
  }
  totals_ += reviewer.totals();
  cost_ += reviewer.cost_;  // it may be a dearer model
  unpriced_requests_ += reviewer.unpriced_requests_;
  if (cancel_->load()) return false;
  if (stop != "end_turn") {
    fe_->notice(Frontend::Level::Info, "finish check: no verdict");
    return false;
  }
  const FinishReview review = read_review(reviewer.last_reply());
  if (review.done) {
    fe_->notice(Frontend::Level::Info, "finish check: nothing is missing");
    return false;
  }
  fe_->notice(Frontend::Level::Info, "finish check: going on, as this may be missing:\n" + visible(review.findings));
  go_on(finish_note(review.findings));
  return true;
}

}  // namespace ax

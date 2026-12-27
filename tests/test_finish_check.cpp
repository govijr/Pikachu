// What a reviewer is asked, and how its answer is read.
#include <cstdio>
#include <string>

#include "finish_check.hpp"

using namespace ax;

static int failures = 0;

static void expect(bool ok, const std::string& what) {
  if (ok) return;
  std::fprintf(stderr, "FAIL: %s\n", what.c_str());
  ++failures;
}

int main() {
  for (const char* done : {"All of it holds.\nDONE", "DONE", "**DONE**", "done.", "", "  \n", "I looked at everything.", "NOT DONE",  // no findings: nothing to act on
                           "It is NOT DONE because of x\nI stopped here", "\"a.txt\" is missing\nNOT DONE\nDONE"})
    expect(read_review(done).done, std::string("counts as done: ") + done);
  for (const char* missing : {"\"a.txt\" isn't there; ls a.txt\nNOT DONE", "\"a.txt\" isn't there; ls a.txt\n\n**NOT DONE**\n", "\"a.txt\" isn't there; ls a.txt\nNot done."}) {
    const FinishReview r = read_review(missing);
    expect(!r.done && r.findings == "\"a.txt\" isn't there; ls a.txt", std::string("something is missing: ") + missing + " -> " + r.findings);
  }
  expect(read_review(std::string(50000, 'x') + "\nNOT DONE").findings.size() < 7000, "long findings are cut");

  const std::string brief = finish_brief("write a.txt with 1", "\n- bash echo 2 > a.txt", "I wrote it.");
  expect(brief.find("write a.txt with 1") != std::string::npos && brief.find("echo 2 > a.txt") != std::string::npos && brief.find("I wrote it.") != std::string::npos,
         "the reviewer gets the request, the calls and the reply");
  expect(finish_brief(std::string(100000, 'x'), "", "").find("[cut here: it goes on]") != std::string::npos, "a huge request is cut, and says so");
  expect(finish_note("X is missing").find("X is missing") != std::string::npos, "the agent gets the findings");
  if (!failures) std::puts("all finish check tests passed");
  return failures ? 1 : 0;
}

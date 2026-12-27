#include "finish_check.hpp"

#include <algorithm>
#include <cctype>

#include "tools.hpp"

namespace ax {

namespace {

constexpr size_t kMaxRequest = 60000, kMaxReply = 4000, kMaxFindings = 6000;

std::string part(const std::string& text, size_t most) {
  return text.size() <= most ? text : clip_text(text, most) + "\n[cut here: it goes on]";
}

}  // namespace

std::string finish_brief(const std::string& request, const std::string& did, const std::string& reply) {
  return "Someone else has finished a piece of work here. Check whether it does what was asked, before it is handed over. You can't "
         "change anything.\n\n"
         "The request, word for word:\n<request>\n" + part(request, kMaxRequest) + "\n</request>\n\n"
         "The calls they made that may have changed something:" + (did.empty() ? " none" : did) + "\n\n"
         "What they say about it:\n<reply>\n" + part(reply, kMaxReply) + "\n</reply>\n\n"
         "Go through the request sentence by sentence. For everything it asks for or rules out (names, signatures, paths, formats, "
         "commands, limits, what has to stay as it is), look at the files themselves and see whether it holds. Compare the exact "
         "words: one keyword or character that differs counts. Don't take their word for anything. Where the request says how it "
         "will be used or checked, see whether it was tried in just that way, and whether it would work from the state things are in "
         "now: trying it out may have left files, commits, data or accounts behind that get in the way.\n"
         "\nYou have " + std::to_string(kFinishCheckTurns) + " requests, so start with what is most likely to be wrong, look at several "
         "things in each, and stop as soon as you know. Commands run only if every part of them just reads: ls, cat, head, tail, sed -n, "
         "grep, rg, find, wc, sort, uniq, cut, tr, diff, cmp, stat, file, jq, ps, ss, sha256sum, and git log, show, diff, status and "
         "ls-files (cd to a repository first), joined with |, && or ;. A command with anything else in it, such as python, curl, awk, "
         "a loop, $(...) or output to a file, isn't run at all. Don't try: say in your findings what should be run instead.\n"
         "Report only what the request says or plainly needs. No advice, no style, and nothing that nobody asked for.\n\n"
         "Reply with one line for each problem: the request's words in quotes, what is there instead, and a command that shows it. "
         "Then end with a last line that says only DONE if nothing is missing, or only NOT DONE if something is.";
}

std::string finish_last_call() {
  return "That was your last look. Don't call any more tools. Answer now, from what you have seen: one line for each problem, as "
         "described above, then a last line that says only DONE or only NOT DONE. Leave out what you couldn't settle, unless the request "
         "makes it likely to be wrong; then say what should be run to find out.";
}

FinishReview read_review(const std::string& reply) {
  size_t end = reply.find_last_not_of(" \t\r\n*_`.");
  if (end == std::string::npos) return {};
  const size_t line = reply.rfind('\n', end);
  const size_t start = line == std::string::npos ? 0 : line + 1;
  std::string verdict;
  for (size_t i = start; i <= end; ++i)
    if (std::isalpha(static_cast<unsigned char>(reply[i]))) verdict += static_cast<char>(std::toupper(static_cast<unsigned char>(reply[i])));
  if (verdict != "NOTDONE") return {};
  std::string findings = reply.substr(0, start);
  findings.erase(findings.find_last_not_of(" \t\r\n") + 1);
  if (findings.empty()) return {};  // nothing to go on
  return {false, part(findings, kMaxFindings)};
}

std::string finish_note(const std::string& findings) {
  return "[pikachu] Before you finish: a reviewer who has only seen the request and the files as they are now says that this is "
         "missing or wrong:\n\n" + findings +
         "\n\nThe reviewer couldn't run anything that writes, and may be mistaken. For each point, go back to the words of the request, "
         "and run something that shows which of you is right. Fix what is wrong. Then reply with your summary for the user, who "
         "doesn't see this note.";
}

}  // namespace ax

#include "edit_file.hpp"

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "digest.hpp"
#include "edit_hint.hpp"
#include "file_io.hpp"
#include "workspace.hpp"

namespace ax {

namespace {

using json::Value;

constexpr size_t kMaxShown = 3000;     // bytes of changed lines in a result
constexpr size_t kContext = 2;         // unchanged lines around each change
constexpr size_t kLongChange = 12;     // a longer change shows only its first and last lines: the model wrote it
constexpr size_t kLongChangeEnds = 4;
constexpr size_t kMaxShownLine = 200;

ToolResult err(std::string msg) { return {std::move(msg), true}; }

// Turns \r\n into \n. A lone \r is kept.
std::string fold_crlf(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i)
    if (s[i] != '\r' || i + 1 >= s.size() || s[i + 1] != '\n') out.push_back(s[i]);
  return out;
}

struct Span {
  size_t begin, end;
};

std::vector<Span> find_spans(const std::string& data, const std::string& text) {
  std::vector<Span> out;
  for (size_t pos = data.find(text); pos != std::string::npos; pos = data.find(text, pos + text.size()))
    out.push_back({pos, pos + text.size()});
  return out;
}

// Moves spans of fold_crlf(data) to the same text in data.
void unfold_spans(const std::string& data, std::vector<Span>& spans) {
  size_t i = 0, folded = 0;
  auto to_data = [&](size_t target) {
    while (folded < target) {
      if (data[i] == '\r' && i + 1 < data.size() && data[i + 1] == '\n') ++i;
      ++i;
      ++folded;
    }
    return i;
  };
  for (Span& s : spans) {
    s.begin = to_data(s.begin);
    s.end = to_data(s.end);
  }
}

// Whether the text at a span uses \r\n: decided by the first line ending in
// it, else the next one after it, else the last one before it.
bool uses_crlf(const std::string& data, const Span& s) {
  size_t nl = data.find('\n', s.begin);
  if (nl == std::string::npos && s.begin > 0) nl = data.rfind('\n', s.begin - 1);
  return nl != std::string::npos && nl > 0 && data[nl - 1] == '\r';
}

// One replacement: where in the file, by what, and which edit it is from.
struct Change {
  Span at;
  std::string text;
  size_t edit;
};

// Finds where an edit applies. Returns why it can't, or "".
std::string locate(const Value& edit, size_t number, const std::string& data, const std::string& path, std::vector<Change>& out) {
  for (const char* key : {"old_string", "new_string"})
    if (!edit[key].is_string()) return std::string("it needs ") + key + ", as a string";
  std::string old_s = edit["old_string"].as_str(), new_s = edit["new_string"].as_str();
  if (old_s.empty()) return "old_string is empty; use write_file to create a file";
  if (old_s == new_s) return "old_string and new_string are identical";

  // \n and \r\n match each other: models usually write \n whatever the file uses.
  const bool old_crlf = old_s.find("\r\n") != std::string::npos;
  const bool fold = old_crlf || data.find("\r\n") != std::string::npos;
  std::vector<Span> spans;
  if (!fold) {
    spans = find_spans(data, old_s);
  } else {
    const std::string folded = fold_crlf(data);
    spans = find_spans(folded, fold_crlf(old_s));
    if (spans.empty() && old_s.back() == '\r') {
      // Copied up to the \r of a \r\n: use the whole line ending in both strings.
      old_s.back() = '\n';
      if (!new_s.empty() && new_s.back() == '\r') new_s.pop_back();
      new_s.push_back('\n');
      spans = find_spans(folded, fold_crlf(old_s));
    }
    unfold_spans(data, spans);
  }
  if (spans.empty())
    return "old_string not found in " + path + ". It must match exactly, including whitespace." + edit_hint(data, old_s);
  if (spans.size() > 1 && !edit["replace_all"].as_bool(false)) {
    size_t line = 1, pos = 0;
    std::string locations;
    for (size_t i = 0; i < std::min<size_t>(spans.size(), 12); ++i) {
      while (pos < spans[i].begin)
        if (data[pos++] == '\n') ++line;
      locations += (i ? ", " : "") + std::to_string(line);
    }
    if (spans.size() > 12) locations += ", …";
    return "old_string appears " + std::to_string(spans.size()) + " times in " + path + " at lines " + locations +
           ". Add surrounding context to make it unique, or set replace_all.";
  }

  const std::string new_lf = fold_crlf(new_s);
  std::string new_crlf;
  for (char c : new_lf) {
    if (c == '\n') new_crlf.push_back('\r');
    new_crlf.push_back(c);
  }
  // In \n text, a new \r\n is deliberate unless old_string had \r\n too.
  for (const Span& s : spans) out.push_back({s, fold && uses_crlf(data, s) ? new_crlf : old_crlf ? new_lf : new_s, number});
  return "";
}

// The lines of the new file around each change, numbered as read_file does, with + on the changed ones. The model can
// go on from these without reading the file again.
std::string changed_lines(const std::string& after, const std::vector<Span>& changes) {
  std::vector<size_t> starts{0};
  for (size_t i = 0; i < after.size(); ++i)
    if (after[i] == '\n' && i + 1 < after.size()) starts.push_back(i + 1);
  auto line_at = [&](size_t pos) {
    return static_cast<size_t>(std::upper_bound(starts.begin(), starts.end(), pos) - starts.begin()) - 1;
  };
  struct Range {
    size_t first, last;  // lines
    bool removed;        // whole lines went from before `first`, and nothing replaced them
  };
  std::vector<Range> changed;
  for (const Span& s : changes) {
    // Up to the last character that was written; where text was only removed, the line it was on.
    const Range r{line_at(s.begin), line_at(s.end > s.begin ? s.end - 1 : s.begin),
                  s.end == s.begin && (s.begin == 0 || after[s.begin - 1] == '\n')};
    if (!changed.empty() && !r.removed && !changed.back().removed && r.first <= changed.back().last + 1)
      changed.back().last = std::max(changed.back().last, r.last);
    else changed.push_back(r);
  }
  std::string out;
  size_t next = 0;  // the first line that hasn't been shown
  auto show = [&](char mark, size_t line) {
    const size_t end = line + 1 < starts.size() ? starts[line + 1] : after.size();
    std::string text = after.substr(starts[line], end - starts[line]);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    if (text.size() > kMaxShownLine) text = clip_text(text, kMaxShownLine) + "…";
    char number[24];
    std::snprintf(number, sizeof number, "\n%c%5zu\t", mark, line + 1);
    out += number + text;
    next = line + 1;
  };
  for (size_t i = 0; i < changed.size(); ++i) {
    if (out.size() > kMaxShown) return out + "\n(" + std::to_string(changed.size() - i) + " more changes aren't shown)";
    const Range& r = changed[i];
    const size_t from = std::max(next, r.first - std::min(r.first, kContext));
    if (from > next && next > 0) out += "\n…";
    for (size_t line = from; line < r.first; ++line) show(' ', line);
    if (r.removed) out += "\n-\t(lines removed here)";
    const size_t count = r.last - r.first + 1;
    for (size_t line = r.first; line <= r.last; ++line) {
      if (count > kLongChange && line == r.first + kLongChangeEnds) {
        out += "\n+…" + std::to_string(count - 2 * kLongChangeEnds) + " more lines, as you wrote them";
        line = r.last + 1 - kLongChangeEnds;
      }
      if (line >= next) show(r.removed ? ' ' : '+', line);
    }
    const size_t until = i + 1 < changed.size() ? changed[i + 1].first : starts.size();
    for (size_t line = r.last + 1; line < until && line <= r.last + kContext; ++line)
      if (line >= next) show(' ', line);
  }
  return out;
}

}  // namespace

ToolResult edit_file(const Value& in, const ToolContext& ctx) {
  const std::string& path = in["path"].as_str();
  const auto& edits = in["edits"].items();
  if (path.empty()) return err("missing required parameter: path");
  if (edits.empty()) return err("\"edits\" must be a list of {old_string, new_string}");

  const std::string file = resolve_tool_path(ctx, path);
  std::string data, error;
  if (!read_all(file, data, error)) return err(error);

  // Every edit is looked up in the file as it is, so what is wrong with any of them can be said at once.
  std::vector<Change> changes;
  std::string problems;
  size_t failed = 0;
  for (size_t i = 0; i < edits.size(); ++i) {
    const std::string why = locate(edits[i], i + 1, data, path, changes);
    if (why.empty()) continue;
    ++failed;
    problems += edits.size() == 1 ? why : "\n- edit " + std::to_string(i + 1) + ": " + why;
  }
  std::stable_sort(changes.begin(), changes.end(), [](const Change& a, const Change& b) { return a.at.begin < b.at.begin; });
  for (size_t i = 1; i < changes.size() && !failed; ++i)
    if (changes[i].at.begin < changes[i - 1].at.end)
      return err("Not edited: edits " + std::to_string(std::min(changes[i - 1].edit, changes[i].edit)) + " and " +
                 std::to_string(std::max(changes[i - 1].edit, changes[i].edit)) + " overlap in " + path +
                 ". Make them one edit.");
  if (failed)
    return err(edits.size() == 1 ? problems
                                 : "Not edited: " + std::to_string(failed) + " of " + std::to_string(edits.size()) +
                                       " edits don't apply, so none was made. Send them all again, corrected." + problems);

  std::string out;
  std::vector<Span> written;
  size_t last = 0;
  for (const Change& c : changes) {
    out.append(data, last, c.at.begin - last);
    written.push_back({out.size(), out.size() + c.text.size()});
    out += c.text;
    last = c.at.end;
  }
  out.append(data, last, std::string::npos);
  if (out == data)
    return err("no change: only the line endings differ, and edit_file keeps the file's. Use bash to convert them.");
  const auto original = sha256(data);
  const auto version = stamp_of(file);
  auto guard = [&]() -> std::string {
    if (stamp_of(file) != version || file_digest(file) != original)
      return "Not edited: " + path + " changed while the edit was prepared. Re-read it and retry.";
    return "";
  };
  if (!write_all(file, out, error, guard)) return err(error);
  const size_t n = changes.size();
  ToolResult result{"Edited " + path + " (" + std::to_string(n) + " replacement" + (n == 1 ? "" : "s") + "; now " + lines_text(out) +
                        ")." + (out.empty() ? "" : " Changed lines:" + changed_lines(out, written)),
                    false};
  result.file_digest = sha256(out);
  return result;
}

}  // namespace ax

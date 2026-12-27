#include "tools.hpp"
#include "discovery.hpp"
#include "edit_file.hpp"
#include "media.hpp"
#include "patch.hpp"

#include "file_io.hpp"
#include "process.hpp"
#include "digest.hpp"
#include "workspace.hpp"
#include "rpc.hpp"
#include "web.hpp"

#include <fcntl.h>
#include <glob.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#ifdef __APPLE__
#include <copyfile.h>
#else
#include <sys/xattr.h>
#endif
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>
#include <set>
#include <vector>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

namespace ax {

namespace {

using json::Array;
using json::Object;
using json::Value;

// What a read shows stays in the conversation and goes with every later request, so a read without a
// limit shows a few hundred lines, not a whole large file.
constexpr int kDefaultReadLines = 600;
constexpr size_t kMaxReadChars = 40000;      // read_file stops at the last line that fits
constexpr size_t kMaxLineLen = 2000;

ToolResult err(std::string msg) { return {std::move(msg), true}; }

bool get_str(const Value& in, const char* key, std::string& out, ToolResult& e, bool required = true) {
  const Value* v = in.find(key);
  if (!v || v->is_null()) {
    if (required) e = err(std::string("missing required parameter: ") + key);
    return !required;
  }
  if (!v->is_string()) {
    e = err(std::string("parameter '") + key + "' must be a string");
    return false;
  }
  out = v->as_str();
  return true;
}

fs::path resolve(const ToolContext& ctx, const std::string& p) {
  fs::path path(p);
  if (!p.empty() && p[0] == '~') {
    if (const char* home = std::getenv("HOME")) path = fs::path(home) / p.substr(p.size() > 1 ? 2 : 1);
  }
  if (path.is_absolute()) return path.lexically_normal();
  return (fs::path(ctx.cwd.empty() ? fs::current_path().string() : ctx.cwd) / path).lexically_normal();
}

}  // namespace

namespace {

// ---------------------------------------------------------------- tools

ToolResult read_file(const Value& in, const ToolContext& ctx) {
  ToolResult e;
  std::string path;
  if (!get_str(in, "path", path, e)) return e;
  if (in.find("outline") && !in["outline"].is_bool()) return err("outline must be a boolean");
  long offset = static_cast<long>(std::clamp(in["offset"].as_num(1), 1., 1e9));
  long limit = static_cast<long>(std::clamp(in["limit"].as_num(kDefaultReadLines), 0., 1e9));
  if (limit < 1) limit = kDefaultReadLines;

  const std::string resolved = resolve(ctx, path);
  if (std::FILE* f = std::fopen(resolved.c_str(), "rb")) {
    char head[64];
    const size_t got = std::fread(head, 1, sizeof head, f);
    std::fclose(f);
    if (const MediaKind kind = media_kind(std::string_view(head, got), resolved); kind != MediaKind::None)
      return read_media(kind, resolved, path, in, ctx);
  }
  std::string data, error;
  if (!read_all(resolved, data, error)) return err(error);
  if (std::string_view(data).substr(0, 8192).find('\0') != std::string_view::npos)
    return err("binary file, not shown: " + path);
  if (data.empty()) return {"(empty file)", false};

  if (in["outline"].as_bool() || in.find("symbol")) {
    if (in.find("symbol") && !in.find("limit")) limit = 150;
    auto selection = select_symbol(in, data, offset, limit);
    if (selection.is_error || in["outline"].as_bool()) return selection;
  }
  ToolResult res;
  res.file_digest = sha256(data);
  std::string& out = res.text;
  long lineno = 0, shown = 0;
  bool full = false;
  size_t pos = 0;
  char num[16];
  while (pos <= data.size()) {
    size_t nl = data.find('\n', pos);
    size_t end = nl == std::string::npos ? data.size() : nl;
    if (nl == std::string::npos && pos == data.size()) break;  // trailing newline
    ++lineno;
    std::string_view line(data.data() + pos, end - pos);
    if (shown > 0 && out.size() + std::min(line.size(), kMaxLineLen) + 32 > kMaxReadChars) full = true;
    if (lineno >= offset && shown < limit && !full) {
      std::snprintf(num, sizeof num, "%6ld\t", lineno);
      out += num;
      if (line.size() > kMaxLineLen) {
        out.append(line.substr(0, kMaxLineLen));
        out += " [line truncated]";
        if (!res.cut_line) res.cut_line = lineno;
      } else {
        out.append(line);
      }
      out.push_back('\n');
      ++shown;
    }
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  if (offset > lineno)
    return err("offset " + std::to_string(offset) + " is past the end of " + path + " (" + std::to_string(lineno) +
               (lineno == 1 ? " line)" : " lines)"));
  res.first_line = offset;
  res.last_line = offset + shown - 1;
  res.total_lines = lineno;
  if (lineno >= offset + shown)
    out += "[" + std::to_string(lineno) + " lines total; showing " + std::to_string(offset) + "-" +
           std::to_string(offset + shown - 1) + ". Use offset/limit to read more.]\n";
  return res;
}

ToolResult write_file(const Value& in, const ToolContext& ctx) {
  ToolResult e;
  std::string path, content;
  if (!get_str(in, "path", path, e) || !get_str(in, "content", content, e)) return e;
  std::string error;
  if (!write_all(resolve(ctx, path), content, error, ctx.before_replace)) return err(error);
  ToolResult result{"Wrote " + lines_text(content) + " (" + std::to_string(content.size()) +
                        " bytes) to " + path, false};
  result.file_digest = sha256(content);
  return result;
}

std::string first_line(const std::string& s, size_t max = 100) {
  std::string l = s.substr(0, s.find('\n'));
  if (l.size() > max) l = l.substr(0, max) + "…";
  else if (l.size() < s.size()) l += " …";
  return l;
}

}  // namespace

void append_note(ToolResult& result, const std::string& note) {
  if (result.content.is_array() && result.content.size() > 0)
    result.content.push(Value(Object{{"type", "text"}, {"text", note}}));
  else
    result.text += "\n\n" + note;
}

bool is_builtin_tool(const std::string& name) {
  return name == "search" || name == "read_file" || is_file_write_tool(name) || name == "bash" || name == "process";
}

bool is_file_write_tool(const std::string& name) {
  return name == "write_file" || name == "edit_file" || name == "apply_patch";
}

std::string resolve_tool_path(const ToolContext& ctx, const std::string& path) { return resolve(ctx, path).string(); }

std::vector<std::string> tool_paths(const ToolContext& ctx, const std::string& name, const json::Value& input) {
  std::vector<std::string> out;
  if (name == "apply_patch") {
    for (const std::string& p : patch_paths(input)) out.push_back(resolve(ctx, p).string());
  } else if (std::string p = tool_path(ctx, name, input); !p.empty()) {
    out.push_back(std::move(p));
  }
  return out;
}


std::string tool_path(const ToolContext& ctx, const std::string& name, const json::Value& input) {
  if (name != "read_file" && name != "write_file" && name != "edit_file") return "";
  const std::string& p = input["path"].as_str();
  return p.empty() ? "" : resolve(ctx, p).string();
}

std::string tool_summary(const std::string& name, const json::Value& in) {
  if (name == "browser" || name == "computer") {
    std::string display = in["action"].as_str();
    for (const char* key : {"app", "origin", "url", "tab", "ref", "key"})
      if (const auto* v = in.find(key)) display += " " + std::string(key) + "=" + v->dump();
    return first_line(display, 240);
  }
  if (name == "search") return first_line(in["mode"].as_str() + " " + in["query"].as_str() + " " + in["glob"].as_str(), 160);
  if (is_web_tool(name)) return first_line(visible(web_summary(name, in)), 160);
  if (name == "bash") return first_line(in["command"].as_str(), 160);
  if (name == "process") {
    const std::string& text = in["input"].as_str();
    return std::to_string(static_cast<long>(std::clamp(in["id"].as_num(), 0.0, 1e9))) +
           (in["stop"].as_bool() ? ": stop" : text.empty() ? "" : ": type " + visible(first_line(text)));
  }
  if (name == "read_file") {
    std::string s = in["path"].as_str();
    if (in["outline"].as_bool()) s += " (outline)";
    if (in.find("symbol")) s += " " + in["symbol"].as_str();
    if (in.find("offset") || in.find("limit"))
      s += " (" + std::to_string(static_cast<long>(in["offset"].as_num(1))) + "+" +
           std::to_string(static_cast<long>(in["limit"].as_num(kDefaultReadLines))) + ")";
    return s;
  }
  if (name == "write_file")
    return in["path"].as_str() + " (" + std::to_string(in["content"].as_str().size()) + " bytes)";
  if (name == "edit_file") {
    const size_t edits = in["edits"].size();
    return in["path"].as_str() + (edits > 1 ? " (" + std::to_string(edits) + " edits)" : "");
  }
  if (name == "apply_patch") {
    const auto paths = patch_paths(in);
    if (paths.empty()) return "(patch that doesn't parse)";
    std::string s;
    for (size_t i = 0; i < paths.size() && i < 4; ++i) s += (i ? ", " : "") + paths[i];
    if (paths.size() > 4) s += ", +" + std::to_string(paths.size() - 4) + " more";
    return first_line(s, 200);
  }
  if (name == "mcp") {
    std::string s = in["action"].as_str();
    for (const char* key : {"tool", "server", "query"})
      if (!in[key].as_str().empty()) s += " " + in[key].as_str();
    return first_line(s, 120);
  }
  if (name == "task") {
    std::string s = in["title"].as_str();
    for (const Value& t : in["tasks"].items()) s += (s.empty() ? "" : " · ") + t["id"].as_str() + " (" + t["role"].as_str() + ")";
    return first_line(visible(s), 160);
  }
  return first_line(in.dump(), 120);
}

size_t count_lines(std::string_view s) {
  return std::count(s.begin(), s.end(), '\n') + (!s.empty() && s.back() != '\n');
}

std::string lines_text(std::string_view s) {
  const size_t n = count_lines(s);
  return std::to_string(n) + (n == 1 ? " line" : " lines");
}

std::string clip_text(const std::string& s, size_t max) {
  if (s.size() <= max) return s;
  while (max > 0 && (static_cast<unsigned char>(s[max]) & 0xC0) == 0x80) --max;
  return s.substr(0, max);
}

std::string visible(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  char buf[16];
  for (size_t i = 0; i < s.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    auto at = [&](size_t k) { return i + k < s.size() ? static_cast<unsigned char>(s[i + k]) : 0u; };
    if ((c < 0x20 && c != '\n' && c != '\t' && !(c == '\r' && at(1) == '\n')) || c == 0x7f) {
      std::snprintf(buf, sizeof buf, "\\x%02x", c);
      out += buf;
      continue;
    }
    unsigned cp = 0;
    size_t len = 0;
    if (c == 0xC2 && (at(1) & 0xC0) == 0x80) cp = at(1), len = 2;
    else if (c == 0xD8 && at(1) == 0x9C) cp = 0x61C, len = 2;
    else if ((c & 0xF0) == 0xE0 && (at(1) & 0xC0) == 0x80 && (at(2) & 0xC0) == 0x80)
      cp = (c & 0x0Fu) << 12 | (at(1) & 0x3Fu) << 6 | (at(2) & 0x3Fu), len = 3;
    const bool hidden = (cp >= 0x80 && cp < 0xA0) || cp == 0xAD || cp == 0x61C ||
                        cp == 0x200B || cp == 0x200E || cp == 0x200F || (cp >= 0x2028 && cp <= 0x202E) ||
                        (cp >= 0x2060 && cp <= 0x206F) || cp == 0xFEFF;
    if (hidden) {
      std::snprintf(buf, sizeof buf, "\\u%04x", cp);
      out += buf;
      i += len - 1;
    } else {
      out.push_back(s[i]);
    }
  }
  return out;
}

ToolResult run_tool(const std::string& name, const json::Value& input, const ToolContext& ctx) {
  if (!input.is_object()) return err("tool input must be a JSON object");
  try {
    if (name == "search") return search_workspace(input, ctx);
    if (is_web_tool(name)) return run_web_tool(name, input, ctx.cancel);
    if (name == "read_file") return read_file(input, ctx);
    if (name == "write_file") return write_file(input, ctx);
    if (name == "edit_file") return edit_file(input, ctx);
    if (name == "apply_patch") return apply_patch(input, ctx);
    if (name == "bash") {
      if (ctx.processes) return ctx.processes->run(input, ctx);
      Processes once;
      return once.run(input, ctx);
    }
    if (name == "process" && ctx.processes) return ctx.processes->control(input, ctx.cancel, ctx.stop_waiting);
  } catch (const std::exception& ex) {
    return err(std::string("tool failed: ") + ex.what());
  }
  return err("unknown tool: " + name);
}

}  // namespace ax

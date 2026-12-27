#include "image_context.hpp"
#include "digest.hpp"
#include <algorithm>
#include <deque>
#include <map>

namespace ax {
using namespace json;
namespace {
// Copy only the retained parts, never the discarded base64 strings.
Value replace_content(const Value& source, Array content) {
  Object fields;
  for (const auto& [key, value] : source.members()) {
    if (key == "content") fields.emplace_back(key, Value(std::move(content)));
    else fields.emplace_back(key, value);
  }
  return Value(std::move(fields));
}
}

// What stands in for an image that isn't sent.
constexpr const char* kSameImage = "[The same image as an earlier one, which is still shown above.]";
constexpr const char* kOldImage = "[An older image, left out to save room. Open it again if you still need it.]";
constexpr size_t kMostBytes = 10000000;  // base64, of all the images in a request: one full-size MCP image fits

ImageContext::ImageContext(const Array& history, size_t count) : history_(history) {
  count = std::min(count, history.size());
  struct Shown {
    const Value* part;
    std::string digest;
    size_t bytes;
  };
  std::deque<Shown> shown;
  size_t bytes = 0;
  std::map<const Value*, const char*> omitted;  // the image -> what is said instead
  // From the start, so that what one request leaves out, the next one leaves out too and the start stays the same.
  for (size_t i = 0; i < count; ++i) {
    if (history[i]["role"].as_str() != "user") continue;
    for (const Value& block : history[i]["content"].items()) {
      if (block["type"].as_str() != "tool_result") continue;
      for (const Value& part : block["content"].items()) {
        if (part["type"].as_str() != "image") continue;
        const auto& data = part["source"]["data"].as_str();
        std::string digest = sha256(data.empty() ? part["source"]["url"].as_str() : data);
        if (std::any_of(shown.begin(), shown.end(), [&](const Shown& s) { return s.digest == digest; })) {
          omitted[&part] = kSameImage;
          continue;
        }
        shown.push_back({&part, std::move(digest), data.size()});
        bytes += data.size();
        if (shown.size() <= kMostToolImages && bytes <= kMostBytes) continue;
        while (shown.size() > 1 && (shown.size() > kToolImagesKept || bytes > kMostBytes / 2)) {
          omitted[shown.front().part] = kOldImage;
          bytes -= shown.front().bytes;
          shown.pop_front();
        }
        if (bytes > kMostBytes) {  // the newest alone is too much
          omitted[&part] = kOldImage;
          shown.clear();
          bytes = 0;
        }
      }
    }
  }
  if (omitted.empty()) return;
  for (size_t i = 0; i < count; ++i) {
    const Value& msg = history[i];
    if (msg["role"].as_str() != "user") continue;
    bool changed = false;
    Array projected;
    for (const Value& block : msg["content"].items()) {
      if (block["type"].as_str() != "tool_result" || !block["content"].is_array()) {
        projected.push_back(block);
        continue;
      }
      Array parts;
      for (const Value& part : block["content"].items()) {
        const auto it = omitted.find(&part);
        if (it == omitted.end()) {
          parts.push_back(part);
          continue;
        }
        changed = true;
        parts.emplace_back(Object{{"type", "text"}, {"text", it->second}});
      }
      projected.push_back(replace_content(block, std::move(parts)));
    }
    if (changed) replacements_.emplace(i, replace_content(msg, std::move(projected)));
  }
}
}

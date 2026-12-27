// Which of the images that tools returned are sent again with each request.
#pragma once
#include <map>
#include "json.hpp"

namespace ax {

// How many a request carries at most, and how many are left once there are more. A model that compares images needs all of
// them at once: with too few, opening one hides another, and it opens the same ones again and again. They go several at a
// time, because every change to an earlier message has the rest of the conversation read again at the full price.
constexpr size_t kMostToolImages = 20, kToolImagesKept = 10;

// A request-local view. Session records and user attachments remain untouched.
class ImageContext {
 public:
  ImageContext(const json::Array& history, size_t count);
  const json::Value& operator[](size_t i) const {
    auto it = replacements_.find(i);
    return it == replacements_.end() ? history_[i] : it->second;
  }
 private:
  const json::Array& history_;
  std::map<size_t, json::Value> replacements_;
};
}

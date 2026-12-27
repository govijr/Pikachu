#include "model_profile.hpp"

#include <cctype>
#include <string_view>

namespace ax {

namespace {

// Open models, by a part of their name. The first that fits counts, so a version goes before its family.
//
// They are shown twice as much of a long output as others. In 80 public DeepSWE runs whose harness cut nothing under 50 KB,
// a third of the names that a model took from an output over 10,000 bytes and used in its next step lay beyond what a
// limit of 10,000 shows, and 1 to 8% beyond 20,000. And DeepSeek never opened the log of an output that was cut (69 times).
// Only 2% of outputs are that long, so it adds little to read.
//
// cache_read: the middle of what the providers on Hugging Face's router charge (router.huggingface.co/v1/models, December
// 2026). 0: not known.
constexpr size_t kOpenOutputLimit = 20000;
struct Family {
  std::string_view name;
  double cache_read;
};
constexpr Family kFamilies[] = {{"deepseek-v4.1-flash", 0.02}, {"deepseek", 0},     {"cyberseek", 0},   {"glm-5.3", 0.2}, {"glm-", 0}, {"qwen4", 0.05},
                                {"qwen", 0},                   {"inkling-2-mini", 0.2}, {"inkling-2", 0.1}, {"nemochonk", 0}};

}  // namespace

ModelProfile model_profile(const std::string& model) {
  std::string id = model.substr(model.find_last_of('/') + 1);
  for (char& c : id) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  ModelProfile p;
  p.patches = id.rfind("gpt-", 0) == 0 || id.find("codex") != std::string::npos;
  for (const Family& f : kFamilies) {
    if (id.find(f.name) == std::string::npos) continue;
    p.output_limit = kOpenOutputLimit;
    if (f.cache_read > 0) p.cache_read = f.cache_read;
    break;
  }
  return p;
}

}  // namespace ax

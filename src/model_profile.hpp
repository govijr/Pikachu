// How pikachu works with a model, beyond what its API takes (catalog.hpp).
#pragma once

#include <string>

#include "tools.hpp"

namespace ax {

struct ModelProfile {
  // Changes files best with apply_patch, and chains its calls with exec: OpenAI's models are trained on both. Others do
  // better with exact replacements (edit_file).
  bool patches = false;
  // Bytes of a command's output it is shown. More costs input on every later request, and less has it look again.
  size_t output_limit = kOutputLimit;
  // What cached input usually costs, as a multiple of the input price, whoever serves the model. It decides whether
  // shortening the conversation is worth sending the rest of it again, and differs tenfold between models.
  double cache_read = 0.1;
};

// By the model's name, whichever provider it comes from. A model that isn't known gets the defaults.
ModelProfile model_profile(const std::string& model);

}  // namespace ax

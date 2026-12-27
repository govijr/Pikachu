// What a model sends as a tool's input, made into what the tool takes. Models learn other harnesses' names for the
// same things (file_path, cmd, old_string next to path), and a call that fails over a name costs a whole request.
// Arguments nobody knows are never dropped in silence: the model is told, or the call doesn't run.
#pragma once

#include <string>

#include "json.hpp"

namespace ax {

// `input` with other harnesses' argument names changed to the tool's own, and what they mean converted with them
// (a timeout in seconds becomes wait_ms). Leaves tools it doesn't know, and inputs that are right already, as they are.
json::Value canonical_input(const std::string& tool, json::Value input);

struct InputCheck {
  std::string problem;  // why the call can't run, with everything the tool takes; "" if it can
  std::string ignored;  // what to tell the model about arguments the tool doesn't have; "" if there are none
};
// Checks an input against the tool's definition: whether anything required is missing, and what it doesn't take.
InputCheck check_input(const json::Value& definition, const json::Value& input);

// A definition's parameters: "path (string, required), offset (integer)".
std::string parameters_text(const json::Value& definition);
// A definition in one line, to call it by: "web_search(query, objective?, num_results?)".
std::string signature_text(const json::Value& definition);

}  // namespace ax

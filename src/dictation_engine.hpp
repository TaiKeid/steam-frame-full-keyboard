#pragma once

#include <functional>
#include <optional>
#include <span>
#include <string>

namespace dictation_engine {
// Each executable links exactly one implementation and its own static ggml.
int load_model(const std::string& path, int threads);
using Recognize = std::function<std::optional<std::string>(
    std::span<const float> audio, const std::string& language, const std::string& prompt)>;
// Synchronously run the pipe protocol for the lifetime of the loaded model.
int serve(const Recognize& recognize);
} // namespace dictation_engine

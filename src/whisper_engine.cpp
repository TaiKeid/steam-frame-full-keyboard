#include "dictation_engine.hpp"

#include <memory>
#include <whisper.h>

int dictation_engine::load_model(const std::string& model, int threads) {
    whisper_log_set([](ggml_log_level, const char*, void*) {}, nullptr);
    auto params = whisper_context_default_params();
    // The Frame's GPU made VR unresponsive (docs/dictation.md, Why on device
    // uses the CPU).
    params.use_gpu = false;
    std::unique_ptr<whisper_context, decltype(&whisper_free)> context(
        model.empty() ? nullptr : whisper_init_from_file_with_params(model.c_str(), params),
        whisper_free);
    if (!context) {
        return serve({});
    }
    return serve([&](std::span<const float> audio, const std::string& language,
                     const std::string& prompt) -> std::optional<std::string> {
        // As the speech server is run: greedy with temperature fallback,
        // Whisper's 30 s window, no timestamps, non-speech tokens suppressed.
        auto full = whisper_full_default_params(WHISPER_SAMPLING_GREEDY);
        full.n_threads = threads;
        full.language = language.empty() ? "auto" : language.c_str();
        full.translate = false;
        full.no_timestamps = true;
        full.suppress_nst = true;
        full.print_progress = full.print_realtime = full.print_timestamps = full.print_special = false;
        if (!prompt.empty()) {
            full.initial_prompt = prompt.c_str();
        }
        if (whisper_full(context.get(), full, audio.data(), static_cast<int>(audio.size())) != 0) {
            return std::nullopt;
        }
        std::string text;
        for (int s = 0; s < whisper_full_n_segments(context.get()); ++s) {
            text += whisper_full_get_segment_text(context.get(), s);
        }
        return text;
    });
}

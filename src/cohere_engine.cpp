#include "dictation_engine.hpp"

#include <memory>
#include <speech.h>

int dictation_engine::load_model(const std::string& path, int threads) {
    speech_log_set(nullptr, nullptr);
    speech_load_params* params{};
    if (speech_load_params_new(&params) != SPEECH_OK) {
        return serve({});
    }
    speech_model* model{};
    const bool loaded = speech_load_params_set_device(params, "cpu") == SPEECH_OK &&
                        speech_load_params_set_threads(params, threads) == SPEECH_OK &&
                        speech_load_params_set_warmup(params, 0) == SPEECH_OK &&
                        speech_model_load(path.c_str(), params, &model) == SPEECH_OK;
    speech_load_params_free(params);
    if (!loaded) {
        return serve({});
    }
    std::unique_ptr<speech_model, decltype(&speech_model_free)> context(model, speech_model_free);
    return serve([&](std::span<const float> audio, const std::string& language,
                     const std::string&) -> std::optional<std::string> {
        speech_request* request{};
        if (speech_request_new(context.get(), &request) != SPEECH_OK) {
            return std::nullopt;
        }
        std::unique_ptr<speech_request, decltype(&speech_request_free)> job(request,
                                                                            speech_request_free);
        if (speech_request_set_audio(request, audio.data(), audio.size(), 16000) != SPEECH_OK ||
            speech_request_set_string(request, SPEECH_OPT_LANGUAGE, language.c_str()) != SPEECH_OK ||
            speech_request_set_string(request, SPEECH_OPT_TRANSCRIPT_MODE, "verbatim") != SPEECH_OK ||
            speech_transcribe(request) != SPEECH_OK) {
            return std::nullopt;
        }
        // A truncated hypothesis must never reach Type as I speak.
        const auto* result = speech_request_result(request);
        if (result && speech_result_stop(result) == SPEECH_STOP_MODEL_LIMIT) {
            // This clip hit a decoding limit. Let Whisper retry it without
            // counting it as a failure of the engine itself.
            return std::string{};
        }
        if (!result || speech_result_stop(result) != SPEECH_STOP_COMPLETE ||
            !speech_result_text(result)) {
            return std::nullopt;
        }
        return std::string(speech_result_text(result));
    });
}

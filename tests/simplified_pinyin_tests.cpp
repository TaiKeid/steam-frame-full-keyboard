#include "../src/chinese_model.hpp"
#include "../src/cjk_engine.hpp"
#include "../src/cjk_module.hpp"
#include "framekeyboard/output.hpp"
#include <algorithm>
#include <cstdlib>
#include <dlfcn.h>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <unistd.h>
using namespace framekeyboard;
static_assert(OutputController::max_commit_codepoints >= 1024,
              "Simplified retry front and raw tail must fit output admission");
namespace {
constexpr auto window = ChineseModel::pinyin_keys;
constexpr auto dense_window = ChineseModel::pinyin_dense_syllables;
void require(bool value, const char* message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}
void type(CjkEngine& engine, const std::string& keys) {
    for (char key : keys) {
        engine.type(key);
    }
}
std::string repeat(const std::string& value, int count) {
    std::string result;
    while (count-- > 0) {
        result += value;
    }
    return result;
}
std::string raw(const CjkEngine& engine) {
    std::string result;
    for (char key : engine.preedit()) {
        if ((key >= 'a' && key <= 'z') || key == '\'') {
            result += key;
        }
    }
    return result;
}
} // namespace
int main(int argc, char** argv) {
    try {
        const auto path = argc == 2 ? std::filesystem::path(argv[1])
                                    : std::filesystem::read_symlink("/proc/self/exe").parent_path() /
                                          "engines/framekeyboard-models.so";
        auto* module = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        require(module, "model module loads");
        const auto create =
            reinterpret_cast<CreateCjkEngine>(dlsym(module, "framekeyboard_create_cjk_v4"));
        const auto finished_snapshot = reinterpret_cast<SnapshotCjkLearning>(
            dlsym(module, "framekeyboard_snapshot_cjk_finished_learning_v1"));
        const auto clear =
            reinterpret_cast<ClearCjkLearning>(dlsym(module, "framekeyboard_clear_cjk_v1"));
        const auto set_cache = reinterpret_cast<void (*)(CjkEngine*, bool)>(
            dlsym(module, "framekeyboard_set_cjk_rank_cache_v1"));
        const auto move_segment = reinterpret_cast<void (*)(CjkEngine*, int, bool)>(
            dlsym(module, "framekeyboard_move_pinyin_segment_v1"));
        require(create && finished_snapshot && clear && set_cache && move_segment,
                "factory, correction, cache and learning receipt hooks exist");
        const auto make = [&] {
            auto engine = std::unique_ptr<CjkEngine>(create("chinese-pinyin-simplified", ""));
            engine->enable_background_ranking();
            return engine;
        };
        const auto* search = std::getenv("FRAMEKEYBOARD_PINYIN_SEARCH");
        const bool reference = search && std::string(search) == "reference";
        {
            auto engine = make();
            type(*engine, "nihao");
            engine->settle_ranking();
            const auto shown = engine->candidates();
            require(shown == std::vector<std::string>{"你好", "你号", "你耗", "你豪", "你毫"},
                    "ordinary short input retains the selected decoder's exact order");
            for (std::size_t slot = 0; slot < shown.size(); ++slot) {
                engine->choose(static_cast<int>(slot));
                require(engine->text() == shown[slot], "every displayed slot selects its own text");
                engine->cancel();
                type(*engine, "nihao");
                engine->settle_ranking();
            }
        }
        for (const std::string& full :
             {repeat("zhong", 14) + "ni", repeat("nihao'", 12), repeat("zhong", 13) + "zzzzzzz",
              repeat("xian", 18), std::string("beijinghuar") + repeat("nihao", 11) + "zhong'"}) {
            auto engine = make();
            require(full.size() == window, "every boundary fixture fills the extended raw-key window");
            type(*engine, full);
            engine->settle_ranking();
            require(engine->reading_full() && engine->finished().empty() && raw(*engine) == full,
                    "reaching the raw-key bound preserves the entire editable reading");
            const auto shown = engine->text();
            engine->type('g');
            const auto prefix = engine->finished();
            auto remaining = raw(*engine);
            require(!prefix.empty() && shown.starts_with(prefix) && remaining.size() <= window &&
                        remaining.back() == 'g',
                    "the next key flushes a displayed complete prefix and creates bounded headroom");
            remaining.pop_back();
            require(full.ends_with(remaining) && !remaining.starts_with("'") &&
                        !remaining.starts_with("r"),
                    "raw suffix survives intact without detached separators or erhua");
            if (full.starts_with("beijinghuar")) {
                require(prefix.ends_with("儿") || remaining.find("huar") != std::string::npos,
                        "overflow keeps standalone-r erhua attached to its displayed predecessor");
            }
            engine->cancel_open();
            require(engine->text() == prefix, "tail cancellation preserves a refused converted front");
            engine->backspace();
            require(utf8_length(engine->text()) + 1 == utf8_length(prefix),
                    "Backspace edits the undelivered front by one character");
            engine->drop_finished();
            require(engine->empty(), "admitted front leaves no duplicate delivery ownership");
        }
        for (const bool selected : {false, true}) {
            auto engine = make();
            type(*engine, "ni" + std::string(window - 2, 'z'));
            engine->settle_ranking();
            if (selected) {
                engine->choose(0);
            }
            engine->type('z');
            require(engine->finished() == "你" && raw(*engine) == std::string(window - 1, 'z'),
                    "a shorter safe or selected prefix makes progress beside an incomplete tail");
            engine->type('z');
            const auto before = engine->preedit();
            bool refused = false;
            try {
                engine->type('z');
            } catch (const CjkMessage&) {
                refused = true;
            }
            require(refused && engine->preedit() == before && engine->finished() == "你",
                    "no safe prefix refuses a further key without mutating retained text");
        }
        {
            auto engine = make();
            std::string delivered;
            int chunks = 0;
            for (const char key : repeat("zhong", 38)) {
                engine->type(key);
                if (const auto prefix = engine->finished(); !prefix.empty()) {
                    delivered += prefix;
                    engine->drop_finished();
                    engine->set_context(delivered);
                    ++chunks;
                }
                require(raw(*engine).size() <= window,
                        "sustained typing stays within the extended raw-key bound");
            }
            engine->settle_ranking();
            require(chunks >= 3 && utf8_length(delivered + engine->text()) == 38,
                    "sustained complete-prefix overflow preserves output length and finite progress");
        }
        {
            auto engine = make();
            const std::string full = "buzhidaotaweishenmezhemedanxin";
            require(full.size() == 30, "the ambiguous pronoun fills the former editable window");
            type(*engine, full);
            engine->settle_ranking();
            const auto choices = engine->candidates();
            const auto has = [](const auto& menu, const std::string& value) {
                return std::any_of(menu.begin(), menu.end(), [&](const auto& item) {
                    return item.find(value) != std::string::npos;
                });
            };
            require(has(choices, "他") && has(choices, "她"),
                    "the displayed full reading still offers alternative pronouns");
            engine->type('n');
            require(engine->finished().empty() && raw(*engine) == full + "n" && !engine->reading_full(),
                    "a thirty-first key preserves the complete phrase and ambiguous pronoun");
            engine->settle_ranking();
            require(has(engine->candidates(), "他") && has(engine->candidates(), "她"),
                    "the longer editable reading preserves the actual alternative pronoun selection");
        }
        for (const bool corrected : {false, true}) {
            auto engine = make();
            type(*engine, repeat("zhong", 14) + "ni");
            engine->settle_ranking();
            move_segment(engine.get(), -1000, false);
            engine->settle_ranking();
            require(engine->candidates().size() > 1,
                    "the extended reading still exposes character correction choices");
            if (corrected) {
                engine->choose(1);
                const auto selected = engine->text();
                engine->type('g');
                require(engine->finished() == selected && raw(*engine) == "g",
                        "overflow preserves the complete explicitly corrected phrase");
            } else {
                const auto before = engine->preedit();
                bool refused = false;
                try {
                    engine->type('g');
                } catch (const CjkMessage&) {
                    refused = true;
                }
                require(refused && engine->preedit() == before && engine->finished().empty(),
                        "a focused correction cannot authorize a whole-reading prefix flush");
            }
        }
        if (!reference) {
            auto engine = make();
            engine->set_context(repeat("你", 40));
            type(*engine, std::string(40, 'a'));
            engine->settle_ranking();
            const auto cold = engine->candidates();
            require(!cold.empty() && engine->finished().empty() && !engine->reading_full(),
                    "long dense input reserves model positions without premature delivery");
            type(*engine, std::string(dense_window - 40, 'a'));
            engine->settle_ranking();
            require(engine->reading_full() && engine->finished().empty(),
                    "the dense syllable bound remains editable until a further key");
            engine->backspace();
            require(!engine->reading_full() && raw(*engine).size() == dense_window - 1,
                    "Backspace clears the cached Simplified dense bound");
            engine->type('a');
            engine->settle_ranking();
            engine->choose(0);
            require(!engine->reading_full(), "a selected prefix frees the dense composing budget");
            engine->backspace();
            engine->settle_ranking();
            require(engine->reading_full() && raw(*engine).size() == dense_window,
                    "undoing a selected prefix restores the dense composing bound");
            const auto shown = engine->text();
            engine->type('z');
            require(!engine->finished().empty() && shown.starts_with(engine->finished()) &&
                        raw(*engine).size() == 33,
                    "dense overflow retains a complete displayed prefix and invalid raw suffix");
            engine->cancel_open();
            require(!engine->finished().empty() && !engine->reading_full(),
                    "tail cancellation clears the dense bound and retains a refused front");
            engine->drop_finished();
            set_cache(engine.get(), false);
            type(*engine, std::string(40, 'a'));
            engine->settle_ranking();
            require(engine->candidates() == cold,
                    "cache-disabled dense conversion preserves the complete candidate order");
        }
        if (!reference) {
            auto engine = make();
            engine->set_context(repeat("你", 40));
            std::size_t delivered = 0;
            int flushes = 0;
            for (std::size_t i = 0; i < 73; ++i) {
                std::string shown;
                if (engine->reading_full()) {
                    engine->settle_ranking();
                    shown = engine->text();
                }
                engine->type('a');
                if (const auto prefix = engine->finished(); !prefix.empty()) {
                    require(shown.starts_with(prefix),
                            "sustained dense input delivers only a displayed complete prefix");
                    delivered += utf8_length(prefix);
                    engine->drop_finished();
                    engine->set_context(repeat("你", 40));
                    ++flushes;
                }
                require(raw(*engine).size() <= dense_window,
                        "repeated short syllables stay within the dense composing budget");
            }
            engine->settle_ranking();
            require(flushes == 2 && delivered + raw(*engine).size() == 73 &&
                        !engine->candidates().empty(),
                    "dense sliding input preserves every syllable and its editable tail");
        }
        if (!reference) {
            auto engine = make();
            constexpr auto chunks = (1024 - window) / dense_window;
            for (std::size_t chunk = 0; chunk <= chunks; ++chunk) {
                type(*engine, std::string(dense_window, 'a'));
                engine->settle_ranking();
                engine->choose(0);
                type(*engine, std::string(window - dense_window, 'z'));
                const auto before = engine->preedit();
                bool refused = false;
                try {
                    engine->type('z');
                } catch (const CjkMessage&) {
                    refused = true;
                }
                require(refused == (chunk == chunks),
                        "undelivered fronts stop before the reserved full-tail admission limit");
                require(utf8_length(engine->text()) <= OutputController::max_commit_codepoints,
                        "retained converted text and full editable tail fit output admission");
                if (refused) {
                    require(engine->preedit() == before &&
                                utf8_length(engine->finished()) == chunks * dense_window,
                            "capacity refusal preserves every selected character and the old front");
                }
                engine->cancel_open();
            }
        }
        auto pattern =
            (std::filesystem::temp_directory_path() / "framekeyboard-cn-front-XXXXXX").string();
        require(mkdtemp(pattern.data()), "isolated private learning fixture exists");
        {
            std::unique_ptr<CjkEngine> engine(create("chinese-pinyin-simplified", pattern.c_str()));
            engine->enable_background_ranking();
            type(*engine, "nihaoz");
            engine->settle_ranking();
            const auto original = engine->candidates();
            require(original.size() == 5, "a partial suffix leaves the original five-slot selection");
            const auto selected = original[1];
            engine->choose(1);
            type(*engine, std::string(window - 6, 'z'));
            engine->type('z');
            require(engine->finished() == selected, "overflow preserves the exact selected group");
            std::function<void()> receipt;
            finished_snapshot(engine.get(), &receipt);
            require(static_cast<bool>(receipt), "a refused selected front retains a prefix receipt");
            engine->cancel_open();
            std::function<void()> retry;
            finished_snapshot(engine.get(), &retry);
            require(static_cast<bool>(retry), "tail cancellation retains the refused front's learning");
            engine->drop_finished();
            std::function<void()> duplicate;
            finished_snapshot(engine.get(), &duplicate);
            require(!duplicate, "admitted selected front cannot attach to another delivery");
            type(*engine, "nihaoz");
            engine->settle_ranking();
            require(engine->candidates() == original,
                    "admission without acknowledgement learns nothing");
            retry();
            engine->cancel();
            type(*engine, "nihaoz");
            engine->settle_ranking();
            require(engine->candidates().front() == selected,
                    "confirmed prefix retry learns only its explicitly selected reading");
            clear(pattern.c_str());
            receipt();
            engine->cancel();
            type(*engine, "nihaoz");
            engine->settle_ranking();
            require(engine->candidates() == original, "Clear invalidates stale front learning receipts");
        }
        std::filesystem::remove_all(pattern);
        dlclose(module);
        std::cout << "Simplified complete-prefix overflow, selection and learning ownership passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

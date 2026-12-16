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
using namespace framekeyboard;
static_assert(OutputController::max_commit_codepoints >= 1024,
              "TP retry-front reserve must fit the output controller");
namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}
void type(CjkEngine& engine, const std::string& keys) {
    for (char key : keys) {
        engine.type(key);
    }
}
std::string repeat(const std::string& value, int times) {
    std::string out;
    for (int i = 0; i < times; ++i) {
        out += value;
    }
    return out;
}
std::size_t raw_keys(const std::string& text) {
    return std::count_if(text.begin(), text.end(),
                         [](unsigned char c) { return (c >= 'a' && c <= 'z') || c == '\''; });
}
std::string tail40(const std::string& text) {
    auto position = text.size();
    std::size_t count = 0;
    while (position && count < 40) {
        --position;
        while (position && (static_cast<unsigned char>(text[position]) & 0xc0) == 0x80) {
            --position;
        }
        ++count;
    }
    return text.substr(position);
}
} // namespace
int main(int argc, char** argv) {
    try {
        const auto path = argc == 2 ? std::filesystem::path(argv[1])
                                    : std::filesystem::read_symlink("/proc/self/exe").parent_path() /
                                          "engines/framekeyboard-models.so";
        auto* module = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        require(module, "model module loads");
        auto create = reinterpret_cast<CreateCjkEngine>(dlsym(module, "framekeyboard_create_cjk_v4"));
        require(create, "model factory exists");
        auto set_cache = reinterpret_cast<void (*)(CjkEngine*, bool)>(
            dlsym(module, "framekeyboard_set_cjk_rank_cache_v1"));
        const auto* search = std::getenv("FRAMEKEYBOARD_TRADITIONAL_PINYIN_SEARCH");
        const bool fast = !search || std::string(search) != "reference";
        {
            std::unique_ptr<CjkEngine> engine(create("chinese-pinyin-traditional", ""));
            engine->enable_background_ranking();
            type(*engine, repeat("zhong", 13) + "shi");
            engine->settle_ranking();
            require(engine->finished().empty() && !engine->reading_full() &&
                        raw_keys(engine->preedit()) == 68,
                    "all 68 frozen raw keys remain editable without delivery");
            type(*engine, "nian");
            engine->settle_ranking();
            const auto shown = engine->text();
            require(engine->finished().empty() && engine->reading_full(),
                    "the 72nd key itself never flushes text");
            engine->type('n');
            const auto prefix = engine->finished();
            require(!prefix.empty() && shown.starts_with(prefix),
                    "overflow uses only the displayed converted front");
            require(
                raw_keys(engine->preedit()) <= 49 && raw_keys(engine->preedit()) >= 40,
                "the smallest sufficient complete boundary creates headroom without flushing all text");
            engine->cancel_open();
            require(engine->text() == prefix,
                    "a refused front survives cancellation of the remaining raw reading");
            engine->drop_finished();
            require(engine->empty(), "acknowledged front ownership is dropped exactly once");
        }
        for (bool selected : {false, true}) {
            std::unique_ptr<CjkEngine> engine(create("chinese-pinyin-traditional", ""));
            engine->enable_background_ranking();
            type(*engine, "ni" + std::string(70, 'z'));
            engine->settle_ranking();
            if (selected) {
                engine->choose(0);
            }
            engine->type('z');
            require(
                engine->finished() == "你" && raw_keys(engine->preedit()) == 71,
                "a selected or convertible prefix still makes progress beside an unconvertible tail");
            engine->type('z');
            const auto before = engine->preedit();
            bool refused = false;
            try {
                engine->type('z');
            } catch (const CjkMessage&) {
                refused = true;
            }
            require(
                refused && engine->preedit() == before && engine->finished() == "你",
                "zero safe progress refuses the new key atomically, preserving old front and reading");
        }
        {
            std::unique_ptr<CjkEngine> engine(create("chinese-pinyin-traditional", ""));
            engine->enable_background_ranking();
            std::string delivered;
            int flushes = 0;
            for (char key : repeat("zhong", 38)) {
                std::string before;
                if (engine->reading_full()) {
                    engine->settle_ranking();
                    before = engine->text();
                }
                engine->type(key);
                auto prefix = engine->finished();
                if (!prefix.empty()) {
                    require(!before.empty() && before.starts_with(prefix),
                            "sustained overflow never invents undisplayed text");
                    delivered += prefix;
                    engine->drop_finished();
                    engine->set_context(tail40(delivered));
                    ++flushes;
                }
                require(raw_keys(engine->preedit()) <= 72,
                        "sustained input stays inside the editable raw bound");
            }
            engine->settle_ranking();
            require(flushes >= 3 && !delivered.empty() && !engine->text().empty(),
                    "sustained input repeatedly frees headroom and keeps its tail");
        }
        if (fast) {
            require(set_cache, "the TP cache policy hook exists");
            std::unique_ptr<CjkEngine> engine(create("chinese-pinyin-traditional", ""));
            engine->enable_background_ranking();
            engine->set_context(repeat("你", 40));
            type(*engine, std::string(40, 'a'));
            engine->settle_ranking();
            const auto cold = engine->candidates();
            require(!cold.empty() && engine->finished().empty() && !engine->reading_full() &&
                        raw_keys(engine->preedit()) == 40,
                    "dense input reserves model positions without delivering its editable text");
            type(*engine, std::string(8, 'a'));
            engine->settle_ranking();
            require(engine->reading_full() && engine->finished().empty(),
                    "dense high water remains editable until a further key");
            engine->backspace();
            require(!engine->reading_full() && raw_keys(engine->preedit()) == 47,
                    "backspace immediately clears the cached dense bound");
            engine->type('a');
            engine->settle_ranking();
            engine->choose(0);
            require(!engine->reading_full(), "a selected prefix frees the open syllable budget");
            engine->backspace();
            engine->settle_ranking();
            require(engine->reading_full() && raw_keys(engine->preedit()) == 48,
                    "undoing a selected prefix restores its dense bound");
            const auto shown = engine->text();
            engine->type('z');
            require(!engine->finished().empty() && shown.starts_with(engine->finished()) &&
                        raw_keys(engine->preedit()) == 33,
                    "dense overflow keeps the visible prefix and an invalid suffix editable");
            engine->cancel_open();
            require(!engine->finished().empty() && !engine->reading_full(),
                    "cancel retires the dense bound while preserving a refused front");
            engine->drop_finished();
            require(engine->empty(), "dense front ownership clears exactly once");

            engine->set_context(repeat("你", 40));
            set_cache(engine.get(), false);
            type(*engine, std::string(40, 'a'));
            engine->settle_ranking();
            require(engine->candidates() == cold,
                    "dense context reservation gives identical cached and uncached choices");
        }
        if (fast) {
            std::unique_ptr<CjkEngine> engine(create("chinese-pinyin-traditional", ""));
            engine->enable_background_ranking();
            engine->set_context(repeat("你", 40));
            std::size_t delivered = 0;
            int flushes = 0;
            for (int i = 0; i < 73; ++i) {
                std::string shown;
                if (engine->reading_full()) {
                    engine->settle_ranking();
                    shown = engine->text();
                }
                engine->type('a');
                const auto prefix = engine->finished();
                if (!prefix.empty()) {
                    require(shown.starts_with(prefix),
                            "dense sustained input flushes only the displayed complete prefix");
                    delivered += utf8_length(prefix);
                    engine->drop_finished();
                    engine->set_context(repeat("你", 40));
                    ++flushes;
                }
                require(raw_keys(engine->preedit()) <= 48,
                        "sustained dense input stays within its composing depth budget");
            }
            engine->settle_ranking();
            require(flushes == 2 && delivered + raw_keys(engine->preedit()) == 73 &&
                        !engine->candidates().empty(),
                    "73 dense keys keep every consumed syllable and their editable tail");
        }
        {
            std::unique_ptr<CjkEngine> cn(create("chinese-pinyin-simplified", ""));
            cn->enable_background_ranking();
            type(*cn, repeat("ni", 15));
            require(!cn->reading_full() && cn->finished().empty(),
                    "Simplified Pinyin remains editable across the old limit");
            type(*cn, repeat("ni", 21));
            require(cn->reading_full() && cn->finished().empty(),
                    "both Pinyin methods accept 72 keys before a new key can send a prefix");
            std::unique_ptr<CjkEngine> zh(create("chinese-zhuyin", ""));
            zh->enable_background_ranking();
            type(*zh, repeat("a93", 30));
            require(zh->reading_full() && zh->finished().empty(),
                    "Zhuyin keeps its 30-syllable boundary");
        }
        dlclose(module);
        std::cout
            << "Traditional Pinyin editable window, headroom, prefix refusal and ownership passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

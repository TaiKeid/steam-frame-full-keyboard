#include "../src/chinese_model.hpp"
#include "../src/chinese_phrases.hpp"
#include <filesystem>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
using framekeyboard::ChineseModel;
namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}
void check_budget(const std::shared_ptr<ChineseModel::Session>& session) {
    require(session->stats().bytes <= 32u * 1024u * 1024u, "Pinyin memo stays within its byte budget");
}
void check_prefix_reuse(ChineseModel& model) {
    auto session = model.create_session();
    auto check = [&](const std::string& spelling, const std::string& context = "") {
        const auto fresh = model.pinyin(spelling, context);
        require(!fresh.empty() && model.pinyin(spelling, context, {}, session) == fresh,
                "Pinyin checkpoint preserves the full fresh menu");
        check_budget(session);
    };
    check("woxiangquxian");
    check("woxiangquxiang");
    require(session->stats().frontier_hits > 0, "appending reuses a stable Pinyin prefix");
    check("woxiangquxi'an");
    check("woxiangquxian");
    check("nixiangquxian");
    check("nixiangquxian", "昨天");
    session->invalidate();
    require(!session->stats().bytes, "retire all Pinyin checkpoints on invalidation");
}
} // namespace
int main(int argc, char** argv) {
    try {
        if (argc == 4 && std::string_view(argv[1]) == "--check-release") {
            // Validate newer packs with the production search implementations.
            // A compatible weight update need not reproduce the pinned ranking.
            using Search = ChineseModel::Search;
            for (bool tw : {false, true}) {
                ChineseModel model(tw ? argv[3] : argv[2], tw,
                                   tw ? Search::FastTraditionalPinyin : Search::Fast);
                const auto choices = model.pinyin("nihao", "", {}, model.create_session());
                require(!choices.empty() && !choices.front().empty(),
                        tw ? "Traditional Pinyin conversion failed"
                           : "Simplified Pinyin conversion failed");
            }
            ChineseModel model(argv[3], true, Search::FrontierZhuyin);
            const auto choices = model.zhuyin({"ㄋㄧˇ", "ㄏㄠˇ"}, "", {}, model.create_session());
            require(!choices.empty() && !choices.front().empty(), "Zhuyin conversion failed");
            std::cout << "Both Pinyin methods and Zhuyin converted with the release packs.\n";
            return 0;
        }
        require(argc == 1 || argc == 3, "Expected optional CN and TW release pack directories");
        const auto data =
            std::filesystem::read_symlink("/proc/self/exe").parent_path() / "engines/chinese";
        const auto cn = argc == 3 ? std::filesystem::path(argv[1]) : data / "zh-cn-15m.v1.q8_0";
        const auto tw = argc == 3 ? std::filesystem::path(argv[2]) : data / "zh-tw-15m.v1.q8_0";
        ChineseModel reference(cn, false);
        require(reference.pinyin("nihao", "") ==
                    std::vector<std::string>{"你好", "你号", "你耗", "你豪", "你毫"},
                "the selectable CN reference preserves release order");
        require(!reference.create_session(), "the release reference creates no session cache");
        ChineseModel fast(cn, false, ChineseModel::Search::Fast);
        // A multi-token prefill must not let earlier positions attend to
        // later ones. Without the causal mask this pack ranks 以 first.
        const auto clothing = fast.pinyin("yi", "这件");
        require(!clothing.empty() && clothing.front() == "衣",
                "causal attention preserves the contextual Simplified candidate");
        auto first = fast.create_session();
        auto second = fast.create_session();
        const auto cold = fast.pinyin("nihao", "", {}, first);
        require(cold == std::vector<std::string>{"你好", "你号", "你耗", "你豪", "你毫"},
                "fast search preserves the measured padded native-Q8 order");
        require(first->stats().rows > 0 && first->stats().misses > 0,
                "a composition owns the rows computed for its first lookup");
        const auto hit_count = first->stats().hits;
        require(fast.pinyin("nihao", "", {}, first) == cold && first->stats().hits > hit_count,
                "a repeated current-composition lookup reuses rows without changing choices");
        require(second->stats().rows == 0 && second->stats().bytes == 0,
                "another composition never inherits those personal rows");
        require(fast.pinyin("nihao", "", {}, second) == cold && second->stats().hits == 0,
                "a second composer starts cold even with the same pack and context");
        require(fast.pinyin("nihao", "", {}, first) == cold,
                "interleaving composers restores the right scratch prefix");
        // An uncached request displaces shared graph scratch too.
        const auto contextual = fast.pinyin("shi", "这件");
        require(!contextual.empty() && fast.pinyin("nihao", "", {}, first) == cold,
                "uncached calculations cannot contaminate a cached composition");
        first->set_enabled(false);
        require(first->stats().bytes == 0 && first->stats().rows == 0,
                "disabling cache retires old composition ownership immediately");
        require(fast.pinyin("nihao", "", {}, first) == cold && first->stats().bytes == 0,
                "private-scope calculations retain no memo rows");
        first->set_enabled(true);
        require(fast.pinyin("nihao", "", {}, first) == cold, "a re-enabled composition starts safely");
        first->invalidate();
        require(first->stats().bytes == 0 && first->stats().rows == 0,
                "cancel retires cache even if no later calculation follows");
        std::stop_source cancelled;
        cancelled.request_stop();
        require(fast.pinyin("nihao", "", cancelled.get_token(), first).empty() &&
                    first->stats().rows == 0,
                "a cancelled request cannot repopulate retired rows");
        for (const std::string spelling :
             {"shi", "shishi", "shishishi", "shishishishi", "shishishishishi", "shishishishishishi"}) {
            (void)fast.pinyin(spelling, "", {}, first);
            check_budget(first);
        }
        auto uninterrupted = fast.pinyin("zhongguo", "这件");
        (void)fast.pinyin("zhongguo", "当时我就", {}, first);
        require(fast.pinyin("zhongguo", "这件", {}, first) == uninterrupted,
                "context replacement never reuses the previous field's graph root");
        first->invalidate();
        std::string reading;
        for (const char key : std::string("nihao")) {
            reading += key;
            const auto covered = fast.pinyin_prefix_length(reading);
            if (covered) {
                (void)fast.pinyin(reading.substr(0, covered), "", {}, first);
            }
        }
        require(fast.pinyin("nihao", "", {}, first) == cold,
                "stable tiled search gives the same final choices after ordinary typing");
        {
            auto sliding = fast.create_session();
            std::string context;
            for (int i = 0; i < 40; ++i) {
                context += "你";
            }
            const auto before = fast.pinyin("nihao", context, {}, sliding);
            require(!fast.pinyin(std::string(24, 'm'), context, {}, sliding).empty(),
                    "a long one-letter reading exercises the sliding graph window");
            require(fast.pinyin("nihao", context, {}, sliding) == before,
                    "a sliding graph never leaves an earlier memo root marked resident");
            check_budget(sliding);
        }
        {
            const std::string short_reading = std::string(19, 'a') + "beijinghuar";
            const std::string context =
                "你你你你你你你你你你你你你你你你你你你你你你你你你你你你你你你你你你你你你你你你";
            require(short_reading.size() == 30,
                    "the legacy boundary includes ambiguous splits and erhua");
            const auto expected = fast.pinyin(short_reading, context);
            require(!expected.empty() && fast.pinyin(short_reading, context, {}, first) == expected,
                    "the legacy thirty-key context and erhua paths remain exact with reuse");
            const auto bounds = fast.pinyin_bounds(std::string(48, 'a') + "zh");
            require(bounds.prefix_keys == 48 && bounds.minimum_syllables == 48 &&
                        bounds.next_minimum_max == 49,
                    "Simplified dense bounds check completions after an invalid suffix");
            require(fast.pinyin_bounds(std::string(47, 'a') + "'").minimum_syllables == 47,
                    "Simplified apostrophes consume no composing position");
            bool too_dense = false;
            try {
                (void)fast.pinyin(std::string(49, 'a'), context);
            } catch (const std::length_error&) {
                too_dense = true;
            }
            require(too_dense, "over-depth native Simplified requests fail explicitly");
            const auto dense = fast.pinyin(std::string(40, 'a'), context);
            require(!dense.empty() && fast.pinyin(std::string(40, 'a'), context, {}, first) == dense,
                    "long-context dense reservation matches cached and cold candidate order");
            check_budget(first);
            const auto next = fast.pinyin(std::string(41, 'a'), context);
            require(!next.empty() && fast.pinyin(std::string(41, 'a'), context, {}, first) == next,
                    "dense extension safely reuses the fixed reservation");
            check_budget(first);
            for (auto* model : {&fast, &reference}) {
                bool too_long = false;
                try {
                    (void)model->pinyin(std::string(ChineseModel::pinyin_keys + 1, 'm'), "");
                } catch (const std::length_error&) {
                    too_long = true;
                }
                require(too_long, "both Simplified model APIs reject readings beyond 72 keys");
            }
        }
        first->invalidate();
        auto concurrent = std::async(std::launch::async, [&] {
            for (int i = 0; i < 8; ++i) {
                const auto choices = fast.pinyin("shishishishishi", "这件", {}, first);
                require(choices.size() <= 5, "cancelled sessions never expose an unbounded result");
            }
        });
        for (int i = 0; i < 32; ++i) {
            first->invalidate();
            first->set_enabled(i % 2 == 0);
        }
        concurrent.get();
        first->invalidate();
        require(first->stats().bytes == 0 && first->stats().rows == 0,
                "concurrent work cannot restore a retired epoch after completion");
        ChineseModel traditional(tw, true, ChineseModel::Search::Fast);
        require(!traditional.create_session(), "TW creates no fast-session cleanup work");
        bool too_long = false;
        try {
            (void)traditional.pinyin(std::string(73, 'm'), "");
        } catch (const std::length_error&) {
            too_long = true;
        }
        require(too_long, "the TP model API explicitly refuses readings past its finite raw bound");
        require(traditional.zhuyin({"ㄋㄧˇ", "ㄏㄠˇ"}, "") ==
                    std::vector<std::string>{"你好", "妳好", "擬好", "你郝", "妳郝"},
                "requesting CN fast mode never changes the TW reference backend");
        ChineseModel tp_fast(tw, true, ChineseModel::Search::FastTraditionalPinyin);
        namespace chat = framekeyboard::chinese_phrases;
        for (const auto& phrase : chat::phrases) {
            for (bool traditional_text : {false, true}) {
                auto& decoder = traditional_text ? tp_fast : fast;
                if (decoder.pinyin_endpoints(phrase.spelling(), phrase.text(traditional_text)).empty()) {
                    std::cerr << "Invalid dictionary entry for " << (traditional_text ? "TW " : "CN ")
                              << phrase.syllables << std::endl;
                    throw std::runtime_error("phrase must have a legal full reading");
                }
            }
        }
        require(chat::neighbours('p', 'o') && chat::neighbours('a', 'q') && chat::neighbours('w', 'a') &&
                    !chat::neighbours('q', 'e') && !chat::neighbours('p', 'm') &&
                    !chat::neighbours('a', 'a'),
                "adjacency respects the staggered US rows");
        auto tp_session = tp_fast.create_session();
        require(tp_session != nullptr, "TP fast search owns a separate per-composer cache");
        const auto dense_bounds = tp_fast.pinyin_bounds(std::string(48, 'a') + "zh");
        require(dense_bounds.prefix_keys == 48 && dense_bounds.minimum_syllables == 48 &&
                    dense_bounds.next_minimum_max == 49,
                "dense bound lookup includes a completion after an unconvertible suffix");
        require(tp_fast.pinyin_bounds(std::string(47, 'a') + "'").minimum_syllables == 47,
                "explicit separators consume no composing position");
        bool too_dense = false;
        try {
            std::string context;
            for (int i = 0; i < 40; ++i) {
                context += "你";
            }
            (void)tp_fast.pinyin(std::string(49, 'a'), context);
        } catch (const std::length_error&) {
            too_dense = true;
        }
        require(too_dense, "an over-depth direct request refuses explicitly without an empty menu");
        const auto tp_cold = tp_fast.pinyin("nihao", "", {}, tp_session);
        {
            ChineseModel zh(tw, true, ChineseModel::Search::FrontierZhuyin);
            const auto zh_session = zh.create_session();
            const std::vector<std::string> sounds{"ㄋㄧˇ", "ㄏㄠˇ"};
            const auto expected = zh.zhuyin(sounds, "");
            auto running =
                std::async(std::launch::async, [&] { return zh.zhuyin(sounds, "", {}, zh_session); });
            tp_session->invalidate();
            require(tp_fast.pinyin("nihao", "", {}, tp_session) == tp_cold &&
                        running.get() == expected && !expected.empty(),
                    "two Traditional graphs share assets with independent cancellation");
            // The shared character model sees the same field. Only Pinyin
            // can choose first-tone 師 when Zhuyin explicitly requests tone 4.
            for (const auto& [field, first] :
                 std::vector<std::pair<std::string, std::string>>{{"台北", "市"}, {"這件", "事"}}) {
                const auto latin = tp_fast.pinyin("shi", field, {}, tp_session);
                const auto toned = zh.zhuyin({"ㄕˋ"}, field, {}, zh_session);
                require(!latin.empty() && !toned.empty() && latin.front() == first &&
                            toned.front() == first,
                        "both Traditional methods rank homophones using field context");
            }
            const auto latin = tp_fast.pinyin("shi", "我的老", {}, tp_session);
            const auto toned = zh.zhuyin({"ㄕˋ"}, "我的老", {}, zh_session);
            require(!latin.empty() && latin.front() == "師" && !toned.empty() && toned.front() != "師",
                    "explicit Zhuyin tone still constrains the shared Taiwan model");
        }
        require(tp_fast.pinyin("nihao", "", {}, tp_session) == tp_cold,
                "removing Zhuyin leaves Pinyin weights and cache alive");
        check_prefix_reuse(fast);
        check_prefix_reuse(tp_fast);
        require(!tp_cold.empty() && tp_cold.front() == "你好" && tp_cold.size() <= 5,
                "TP fast search uses its TW reading table and ranks at most five choices");
        require(tp_fast.pinyin("nihao", "", {}, tp_session) == tp_cold && tp_session->stats().hits > 0,
                "TP's own session can reuse its prefix rows");
        tp_session->set_enabled(false);
        require(tp_fast.pinyin("nihao", "", {}, tp_session) == tp_cold && tp_session->stats().bytes == 0,
                "cache-disabled TP matches its own cold padded backend");
        bool wrong_route = false;
        try {
            (void)tp_fast.zhuyin({"ㄋㄧˇ", "ㄏㄠˇ"}, "");
        } catch (const std::logic_error&) {
            wrong_route = true;
        }
        require(wrong_route, "the TP fast instance cannot silently change Zhuyin's backend");
        require(traditional.zhuyin({"ㄋㄧˇ", "ㄏㄠˇ"}, "") ==
                    std::vector<std::string>{"你好", "妳好", "擬好", "你郝", "妳郝"},
                "Zhuyin remains exact after a TP fast instance has run");
        std::cout << "Reference and fast Pinyin session isolation, cancellation and bounds passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

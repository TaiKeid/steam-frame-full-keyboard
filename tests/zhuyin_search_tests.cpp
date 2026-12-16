#include "../src/chinese_model.hpp"
#include "../src/cjk_engine.hpp"
#include "../src/cjk_module.hpp"
#include <algorithm>
#include <cstdlib>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>
using namespace framekeyboard;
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
template <typename Action> void refuses_intact(CjkEngine& engine, Action action) {
    const auto text = engine.text();
    const auto preedit = engine.preedit();
    const auto finished = engine.finished();
    const auto candidates = engine.candidates();
    const auto selected = engine.selected();
    const auto pending = engine.ranking_pending();
    const auto open = engine.takes_space();
    size_t begin{}, end{}, caret{};
    const auto highlight = engine.highlight(begin, end, caret);
    bool refused = false;
    try {
        action();
    } catch (const std::exception& error) {
        refused = std::string(error.what()) == "ime.commit-first";
    }
    require(refused, "an unsafe insertion explicitly asks for a commit first");
    require(engine.text() == text && engine.preedit() == preedit && engine.finished() == finished &&
                engine.candidates() == candidates && engine.selected() == selected &&
                engine.ranking_pending() == pending && engine.takes_space() == open,
            "a refused insertion retains the grid, open sound, converted row and pending delivery");
    size_t next_begin{}, next_end{}, next_caret{};
    require(engine.highlight(next_begin, next_end, next_caret) == highlight &&
                (!highlight || (begin == next_begin && end == next_end && caret == next_caret)),
            "a refused insertion preserves its highlighted span and cursor");
}
std::string pick_displayed_span(CjkEngine& engine, int index) {
    engine.settle_ranking();
    size_t begin, end, caret;
    require(engine.highlight(begin, end, caret), "a segment pick exposes its displayed byte span");
    auto expected = engine.text();
    expected.replace(begin, end - begin, engine.candidates().at(static_cast<size_t>(index)));
    engine.choose(index);
    engine.settle_ranking();
    require(engine.text() == expected, "a segment pick preserves all text outside its display span");
    return expected;
}
int expanded_choice(CjkEngine& engine, SetCandidateList list, const std::string& text) {
    require(list(&engine, true), "the segment offers its expanded candidates");
    const auto choices = engine.candidates();
    const auto choice = std::find(choices.begin(), choices.end(), text);
    require(choice != choices.end(), "the expanded segment contains the requested correction");
    return static_cast<int>(choice - choices.begin());
}
using Singles = std::map<std::string, std::set<std::string>>;
Singles singles(const std::filesystem::path& file) {
    Singles result;
    std::ifstream in(file);
    require(in.good(), "the shipped Taiwan reading table is available");
    for (std::string line; std::getline(in, line);) {
        std::istringstream row(line);
        std::string sound, text;
        double score;
        if (row >> sound >> text >> score && !sound.starts_with('#') && !sound.starts_with('_') &&
            sound.find('-') == sound.npos && utf8_length(text) == 1) {
            result[sound].insert(text);
        }
    }
    return result;
}
void tone_compatible(const Singles& table, const std::vector<std::string>& sounds,
                     const std::vector<std::string>& candidates) {
    require(!candidates.empty() && candidates.size() <= 5, "Zhuyin ranks up to five complete choices");
    for (const auto& text : candidates) {
        require(utf8_length(text) == sounds.size(), "each completed sound consumes one character");
        std::size_t position = 0;
        for (const auto& sound : sounds) {
            const auto letter =
                text.substr(position, utf8_prefix(std::string_view(text).substr(position), 1));
            require(table.at(sound).contains(letter), "a native candidate uses the exact typed tone");
            position += letter.size();
        }
    }
}
} // namespace
int main(int argc, char** argv) {
    try {
        require(argc == 1 || argc == 3, "Expected optional TW pack and module paths");
        const auto engines = std::filesystem::read_symlink("/proc/self/exe").parent_path() / "engines";
        const auto pack =
            argc == 3 ? std::filesystem::path(argv[1]) : engines / "chinese/zh-tw-15m.v1.q8_0";
        const auto module_path =
            argc == 3 ? std::filesystem::path(argv[2]) : engines / "framekeyboard-models.so";
        auto table = singles(pack / "reading-table.txt");
        ChineseModel reference(pack, true);
        const std::vector<std::string> nihao{"ㄋㄧˇ", "ㄏㄠˇ"};
        const auto reference_choices = reference.zhuyin(nihao, "");
        require(reference_choices == std::vector<std::string>{"你好", "妳好", "擬好", "你郝", "妳郝"},
                "the adapted Zhuyin reference preserves its complete order");
        tone_compatible(table, nihao, reference_choices);
        ChineseModel native(pack, true, ChineseModel::Search::FrontierZhuyin);
        const auto choices = native.zhuyin(nihao, "");
        tone_compatible(table, nihao, choices);
        tone_compatible(table, {"ㄔㄨㄥˊ", "ㄑㄧㄥˋ"}, native.zhuyin({"ㄔㄨㄥˊ", "ㄑㄧㄥˋ"}, ""));
        bool wrong_route = false;
        try {
            (void)native.pinyin("nihao", "");
        } catch (const std::logic_error&) {
            wrong_route = true;
        }
        require(wrong_route, "the native Zhuyin instance cannot silently change Traditional Pinyin");
        std::stop_source stop;
        stop.request_stop();
        require(native.zhuyin(nihao, "", stop.get_token()).empty(),
                "cancelled native work publishes no menu");
        require(reference.zhuyin(nihao, "") == reference_choices,
                "native Zhuyin never changes the separate reference model");
        ChineseModel cached(pack, true, ChineseModel::Search::FrontierZhuyin);
        auto session = cached.create_session();
        auto other = cached.create_session();
        require(session && other, "cached Zhuyin creates isolated composition owners");
        (void)cached.zhuyin({nihao.front()}, "", {}, session);
        const auto before_hits = session->stats().frontier_hits;
        require(cached.zhuyin(nihao, "", {}, session) == choices &&
                    session->stats().frontier_hits > before_hits,
                "a new completed syllable reuses its exact saved beam without moving the menu");
        require(session->stats().bytes <= 16u * 1024u * 1024u && session->stats().rows == 0 &&
                    session->stats().frontier_depth == 2 && other->stats().bytes == 0,
                "the bounded Zhuyin memo belongs only to its current composer");
        auto fallback = cached.create_session();
        require(cached.zhuyin({"你"}, "", {}, fallback) == native.zhuyin({"你"}, "") &&
                    fallback->stats().rows == 0 && cached.zhuyin(nihao, "", {}, fallback) == choices,
                "a raw unknown fallback cannot poison a genuine token frontier");
        require(cached.zhuyin(nihao, "", {}, other) == choices && other->stats().frontier_hits == 0,
                "another composer starts cold even with identical tones");
        require(cached.zhuyin(nihao, "這件") == native.zhuyin(nihao, "這件") &&
                    cached.zhuyin(nihao, "", {}, session) == choices,
                "uncached and contextual lookups never contaminate a cached root");
        session->set_enabled(false);
        require(session->stats().bytes == 0 && session->stats().rows == 0 &&
                    cached.zhuyin(nihao, "", {}, session) == choices && session->stats().bytes == 0,
                "private-scope native Zhuyin retains no prefix memo");
        session->set_enabled(true);
        require(cached.zhuyin(nihao, "", {}, session) == choices,
                "re-enabled Zhuyin starts a clean composition epoch");
        session->invalidate();
        require(session->stats().bytes == 0 &&
                    cached.zhuyin(nihao, "", stop.get_token(), session).empty() &&
                    session->stats().bytes == 0,
                "cancelled Zhuyin work cannot restore a retired cache");
        auto* module = dlopen(module_path.c_str(), RTLD_NOW | RTLD_LOCAL);
        require(module, "the actual model module loads");
        auto create = reinterpret_cast<CreateCjkEngine>(dlsym(module, "framekeyboard_create_cjk_v4"));
        auto policy =
            reinterpret_cast<SetCjkRankCache>(dlsym(module, "framekeyboard_set_cjk_rank_cache_v1"));
        const auto list =
            reinterpret_cast<SetCandidateList>(dlsym(module, "framekeyboard_set_candidate_list_v1"));
        require(create && policy && list,
                "the model module exposes its factory, candidate list and transient-cache policy");
        {
            setenv("FRAMEKEYBOARD_ZHUYIN_SEARCH", "reference", 1);
            std::unique_ptr<CjkEngine> old(create("chinese-zhuyin", ""));
            type(*old, "su3cl3");
            require(old->candidates() == reference_choices,
                    "the explicit reference override preserves the exact release list");
            unsetenv("FRAMEKEYBOARD_ZHUYIN_SEARCH");
            std::unique_ptr<CjkEngine> engine(create("chinese-zhuyin", ""));
            type(*engine, "su3cl");
            require(engine->takes_space() && engine->preedit().ends_with("ㄏㄠ") &&
                        engine->candidates() == native.zhuyin({"ㄋㄧˇ"}, ""),
                    "an open syllable stays editable beside the preceding native conversion");
            engine->type('3');
            require(!engine->takes_space() && engine->candidates() == choices &&
                        engine->text() == choices.front(),
                    "the normal keyboard displays the direct native whole-reading choices");
            engine->move(-1);
            require(engine->candidates() == native.zhuyin({"ㄋㄧˇ"}, ""),
                    "cursor movement retains native segment correction");
            engine->move(1);
            engine->cancel();
            type(*engine, "wu0");
            require(engine->takes_space(), "Space remains the first-tone completion key");
            engine->type(' ');
            type(*engine, "fu4");
            require(engine->candidates() == native.zhuyin({"ㄊㄧㄢ", "ㄑㄧˋ"}, ""),
                    "first tone and explicit fourth tone follow the normal keyboard path");
            engine->set_choosing(true);
            engine->choose(0);
            require(engine->text() == native.zhuyin({"ㄊㄧㄢ", "ㄑㄧˋ"}, "").front(),
                    "selection preserves the displayed native whole phrase");
            engine->cancel();
            require(engine->empty(), "native composition cancels completely");
            {
                // Derived keys and spelling variants from Tatoeba sentence 5581056
                // by grindeldore, https://tatoeba.org/en/sentences/show/5581056
                // CC BY 2.0 FR, https://creativecommons.org/licenses/by/2.0/fr/
                std::unique_ptr<CjkEngine> correction(create("chinese-zhuyin", ""));
                type(*correction, "su3tj/ yl3xk7");
                require(correction->text() == "你沖澡了", "the segment regression starts in context");
                correction->move(-2);
                const int variant = expanded_choice(*correction, list, "冲");
                require(variant >= 5, "the segment regression selects a later-page spelling");
                require(pick_displayed_span(*correction, variant) == "你冲澡了",
                        "a spelling correction does not re-decode the neighbouring bath character");
                correction->move(1);
                require(correction->candidates().front() != "澡",
                        "the default segment replacement differs from its in-context display");
                auto replaced = pick_displayed_span(*correction, 0);
                correction->move(-1);
                replaced = pick_displayed_span(*correction, expanded_choice(*correction, list, "沖"));
                correction->set_context("我想");
                correction->move(100);
                require(correction->text() == replaced,
                        "repeated movement and a context receipt retain the corrected conversion");
                require(correction->insert_symbol('.', "……"),
                        "a corrected phrase accepts multi-character punctuation");
                const auto punctuated = replaced + "……";
                type(*correction, "1u;3su3");
                const std::string literal = "ㄅㄧㄤˇ";
                correction->move(-1);
                size_t begin, end, caret;
                require(correction->highlight(begin, end, caret) && begin == punctuated.size() &&
                            end == punctuated.size() + literal.size(),
                        "a multi-codepoint literal remains one correction span after punctuation");
                pick_displayed_span(*correction, 0);
                correction->move(1);
                pick_displayed_span(*correction, 1);
                correction->backspace();
                require(correction->text() == punctuated + literal,
                        "Backspace after correction removes only the following unit");
                type(*correction, "su3");
                correction->move(-1);
                correction->delete_forward();
                require(correction->text() == punctuated + literal,
                        "Delete after correction preserves its literal and punctuation neighbours");
                type(*correction, "cl3");
                const auto preserved = correction->text();
                while (!correction->reading_full()) {
                    type(*correction, "8 ");
                }
                type(*correction, "8 ");
                require(correction->finished().starts_with(preserved),
                        "follow-on overflow delivers the corrected displayed prefix intact");
                const auto refused = correction->finished();
                correction->cancel_open();
                require(correction->text() == refused,
                        "tail cancellation retains the refused corrected prefix exactly once");
            }
            std::unique_ptr<CjkEngine> memo(create("chinese-zhuyin", ""));
            memo->enable_background_ranking();
            type(*memo, "su3cl");
            memo->settle_ranking();
            require(memo->takes_space() && memo->preedit().ends_with("ㄏㄠ"),
                    "an asynchronous cached reading retains its unfinished syllable");
            memo->type('3');
            policy(memo.get(), false);
            memo->settle_ranking();
            require(memo->candidates() == choices,
                    "disabling reuse while ranking is pending safely resolves the current reading");
            memo->move(-1);
            memo->settle_ranking();
            require(memo->candidates() == native.zhuyin({"ㄋㄧˇ"}, ""),
                    "private-scope cursor correction matches uncached native search");
            memo->cancel();
            policy(memo.get(), true);
            type(*memo, "su3cl3");
            memo->settle_ranking();
            require(memo->candidates() == choices,
                    "cached burst typing presents the same whole-reading native choices");
            memo->choose(0);
            const auto picked = memo->text();
            type(*memo, "a87");
            memo->settle_ranking();
            require(memo->text().starts_with(picked),
                    "later cached suffix ranking preserves a chosen displayed prefix");
            memo->cancel();
            memo->clear_context();
            type(*memo, "su3cl3");
            memo->settle_ranking();
            require(memo->candidates() == choices,
                    "cancel and context retirement preserve a fresh keyboard conversion");
            const auto thirty = native.zhuyin(std::vector<std::string>(30, "ㄚ"), "");
            require(!thirty.empty(), "the native decoder handles the complete 30-syllable window");
            const auto front = thirty.front().substr(0, utf8_prefix(thirty.front(), 10));
            std::unique_ptr<CjkEngine> pending(create("chinese-zhuyin", ""));
            pending->enable_background_ranking();
            policy(pending.get(), false);
            for (int i = 0; i < 30; ++i) {
                type(*pending, "8 ");
            }
            require(pending->reading_full() && pending->ranking_pending(),
                    "the complete private-scope window still owns its pending answer");
            type(*pending, "8 ");
            require(pending->finished() == front,
                    "cached-mode overflow settles its old answer before private-scope invalidation");
            pending->cancel_open();
            require(pending->text() == front,
                    "cancelling the new Zhuyin tail preserves a refused converted front");
            pending->drop_finished();
            require(pending->empty(), "acknowledged Zhuyin front ownership drops exactly once");
            pending->drop_finished();
            require(pending->text().empty(), "a second acknowledgement cannot duplicate the prefix");
            for (int i = 0; i < 30; ++i) {
                type(*pending, "8 ");
            }
            pending->settle_ranking();
            require(pending->finished().empty(), "thirty completed units remain editable");
            pending->move(-15);
            type(*pending, "8 ");
            pending->settle_ranking();
            require(utf8_length(pending->finished()) == 1,
                    "mid-cursor overflow keeps the single-unit correction policy");
            pending->cancel();
            for (int i = 0; i < 30; ++i) {
                type(*pending, "8 ");
            }
            pending->settle_ranking();
            require(pending->insert_symbol('!', "！"), "punctuation can trigger the same overflow");
            pending->settle_ranking();
            require(pending->finished() == front && pending->text().ends_with("！"),
                    "a refused punctuation-triggered chunk stays ahead of the editable tail");
            pending->move(-21);
            pending->delete_forward();
            pending->settle_ranking();
            require(pending->finished() == front && pending->text().ends_with("！"),
                    "Delete changes only the tail after a refused overflow");
            pending->cancel_open();
            require(pending->text() == front,
                    "cancel keeps the refused chunk exactly once after cursor deletion");
            pending->backspace();
            require(utf8_length(pending->finished()) == 9,
                    "Backspace still edits a refused chunk when its tail is gone");
            pending->cancel();
            require(pending->empty(), "full cancellation retires refused chunks");
            // A punctuation key may add both the open first-tone sound and a
            // fixed symbol. Reserve room against the unchanged old grid.
            const auto compound = [&](int count, int cursor, bool deliver) {
                std::unique_ptr<CjkEngine> actual(create("chinese-zhuyin", ""));
                std::unique_ptr<CjkEngine> control(create("chinese-zhuyin", ""));
                for (auto* engine : {actual.get(), control.get()}) {
                    engine->enable_background_ranking();
                    policy(engine, false);
                    type(*engine, "su3");
                    for (int i = 1; i < count; ++i) {
                        type(*engine, "8 ");
                    }
                    engine->settle_ranking();
                    engine->choose(0); // Pin neighbours so both paths preserve the same display.
                    engine->settle_ranking();
                    engine->move(cursor - count);
                    engine->settle_ranking();
                    type(*engine, "u");
                    engine->settle_ranking();
                }
                if (count + 2 > 30 && cursor < count + 2 - 30) {
                    refuses_intact(*actual, [&] { actual->insert_symbol('[', "「"); });
                    return;
                }
                control->type(' ');
                control->settle_ranking();
                require(control->insert_symbol('[', "「"),
                        "the explicitly sealed control accepts a symbol");
                control->settle_ranking();
                require(actual->insert_symbol('[', "「"), "a safe compound edit accepts both units");
                actual->settle_ranking();
                require(actual->text() == control->text() && !actual->takes_space(),
                        "compound insertion preserves the complete explicitly sealed output");
                const auto complete = actual->text();
                const auto prefix = actual->finished();
                if (deliver) {
                    actual->drop_finished();
                }
                require((deliver ? prefix : std::string{}) + actual->text() == complete,
                        "accepted and refused prefixes each own the compound output exactly once");
                actual->cancel_open();
                require(actual->text() == (deliver ? std::string{} : prefix),
                        "canceling a compound edit's tail retains only an undelivered prefix");
            };
            compound(28, 0, false);
            compound(29, 0, false);
            compound(29, 1, false);
            compound(29, 15, true);
            compound(30, 0, false);
            compound(30, 1, false);
            compound(30, 15, true);
            compound(30, 30, false);
            pending->cancel();
            for (int i = 0; i < 29; ++i) {
                type(*pending, "8 ");
            }
            type(*pending, "u");
            require(pending->ranking_pending(), "the compound refusal fixture has an unsettled grid");
            refuses_intact(*pending, [&] { pending->insert_symbol('!', "！"); });
            pending->settle_ranking();
            require(pending->takes_space(),
                    "refusing a pending compound edit retains its first-tone sound");
            pending->cancel();
            for (const int cursor : {0, 1, 15, 30}) {
                for (const bool syllable : {false, true}) {
                    pending->cancel();
                    type(*pending, "su3");
                    for (int i = 1; i < 30; ++i) {
                        type(*pending, "8 ");
                    }
                    pending->settle_ranking();
                    pending->choose(0);
                    pending->settle_ranking();
                    const auto original = pending->text();
                    const auto at = utf8_prefix(original, static_cast<size_t>(cursor));
                    pending->move(cursor - 30);
                    pending->settle_ranking();
                    if (!cursor) {
                        if (syllable) {
                            type(*pending, "u");
                            pending->settle_ranking();
                            refuses_intact(*pending, [&] { pending->type('3'); });
                            refuses_intact(*pending, [&] { pending->type(' '); });
                            pending->cancel_open();
                            type(*pending, "3");
                            pending->settle_ranking();
                            refuses_intact(*pending, [&] { pending->type('u'); });
                        } else {
                            refuses_intact(*pending, [&] { pending->insert_symbol('[', "「"); });
                        }
                        require(pending->finished().empty(),
                                "Home never sends an old character to the right of the insertion");
                        continue;
                    }
                    std::string inserted = "「";
                    if (syllable) {
                        inserted = native.zhuyin({"ㄧˇ"}, original.substr(0, at)).front();
                        type(*pending, "u3");
                    } else {
                        require(pending->insert_symbol('[', inserted),
                                "punctuation can free old units strictly left of its cursor");
                    }
                    pending->settle_ranking();
                    const auto expected = original.substr(0, at) + inserted + original.substr(at);
                    require(pending->text() == expected,
                            "overflow keeps the complete insertion order at cursor one, middle and end");
                    const auto prefix = pending->finished();
                    require(original.substr(0, at).starts_with(prefix),
                            "finished text is entirely to the left of the insertion");
                    pending->drop_finished();
                    require(prefix + pending->text() == expected,
                            "acknowledging a safe prefix preserves the same complete order");
                }
            }
            pending->cancel();
            for (int i = 0; i < 12; ++i) {
                type(*pending, "8 ");
            }
            pending->settle_ranking();
            require(pending->candidates().size() > 1, "a boundary group has a real alternative");
            const auto selected_group = pending->candidates()[1];
            pending->choose(1);
            for (int i = 0; i < 19; ++i) {
                type(*pending, "8 ");
            }
            pending->settle_ranking();
            require(pending->finished() == selected_group && utf8_length(selected_group) == 12,
                    "overflow extends its boundary rather than splitting an explicit picked group");
            pending->cancel();
            type(*pending, "su3");
            pending->settle_ranking();
            const auto first_unit = pending->text();
            type(*pending, "1u;3");
            pending->settle_ranking();
            const std::string literal = "ㄅㄧㄤˇ";
            require(pending->text().ends_with(literal) &&
                        pending->text() == pending->candidates().front(),
                    "a literal missing tone occupies one complete display unit");
            const auto mixed = pending->text();
            pending->choose(0);
            pending->settle_ranking();
            require(pending->text() == mixed, "choosing a mixed literal candidate keeps every symbol");
            pending->cancel();
            type(*pending, "1u;3su3");
            pending->settle_ranking();
            pending->move(-1);
            pending->settle_ranking();
            size_t literal_begin, literal_end, literal_caret;
            require(pending->highlight(literal_begin, literal_end, literal_caret) &&
                        literal_begin == 0 && literal_end == literal.size() &&
                        literal_caret == literal.size() && pending->text().starts_with(literal),
                    "cursor editing treats the complete phonetic fallback as one unit");
            pending->delete_forward();
            pending->settle_ranking();
            require(pending->text() == literal, "Delete targets the unit following a literal");
            pending->cancel();
            type(*pending, "su3");
            pending->settle_ranking();
            require(pending->insert_symbol('.', "……"), "multi-character punctuation after a syllable");
            type(*pending, "c");
            pending->settle_ranking();
            const auto punctuated = first_unit + "……";
            require(pending->text() == punctuated + "ㄏ", "open reading follows both characters");
            type(*pending, "l3");
            pending->settle_ranking();
            size_t left, right, caret;
            require(pending->highlight(left, right, caret) && left == punctuated.size() &&
                        right == pending->text().size() && right == caret,
                    "active range follows both characters");
            pending->move(-1);
            pending->settle_ranking();
            require(pending->highlight(left, right, caret) && caret == punctuated.size(),
                    "caret moves by one syllable");
            pending->delete_forward();
            pending->settle_ranking();
            require(pending->text() == punctuated, "Delete preserves the complete punctuation unit");
            pending->cancel();
            require(pending->insert_symbol('.', "……"), "a fixed multi-character unit is accepted");
            for (int i = 0; i < 30; ++i) {
                type(*pending, "8 ");
            }
            pending->settle_ranking();
            require(pending->finished().starts_with("……") && utf8_length(pending->finished()) == 11,
                    "ten-unit overflow preserves both characters of fixed punctuation");
            pending->cancel();

            const auto snapshot = reinterpret_cast<SnapshotCjkLearning>(
                dlsym(module, "framekeyboard_snapshot_cjk_learning_v1"));
            const auto clear =
                reinterpret_cast<ClearCjkLearning>(dlsym(module, "framekeyboard_clear_cjk_v1"));
            require(snapshot && clear, "native Zhuyin keeps the existing learning receipt hooks");
            const auto finished_snapshot = reinterpret_cast<SnapshotCjkLearning>(
                dlsym(module, "framekeyboard_snapshot_cjk_finished_learning_v1"));
            require(finished_snapshot, "chunked overflow provides a prefix-only learning receipt");
            auto pattern =
                (std::filesystem::temp_directory_path() / "framekeyboard-zhuyin-XXXXXX").string();
            std::vector<char> temporary(pattern.begin(), pattern.end());
            temporary.push_back('\0');
            auto* directory = mkdtemp(temporary.data());
            require(directory, "the learning fixture has an isolated private directory");
            {
                std::unique_ptr<CjkEngine> learned(create("chinese-zhuyin", directory));
                learned->enable_background_ranking();
                type(*learned, "su3cl3");
                learned->settle_ranking();
                require(learned->candidates().size() > 1, "the learning fixture offers another choice");
                const auto selected = learned->candidates()[1];
                learned->choose(1);
                std::function<void()> delivered;
                snapshot(learned.get(), &delivered);
                require(static_cast<bool>(delivered), "a chosen phrase detaches its delivery receipt");
                auto stale = delivered;
                learned->cancel();
                type(*learned, "su3cl3");
                learned->settle_ranking();
                require(learned->candidates() == choices,
                        "an unconfirmed native selection does not learn");
                delivered();
                delivered = {};
                learned->cancel();
                type(*learned, "su3cl3");
                learned->settle_ranking();
                require(learned->candidates().front() == selected,
                        "confirmed delivery learns the exact selected native whole phrase");
                clear(directory);
                stale();
                learned->cancel();
                type(*learned, "su3cl3");
                learned->settle_ranking();
                require(learned->candidates() == choices,
                        "Clear invalidates both cached answers and stale learning receipts");
                learned->choose(1);
                for (int i = 0; i < 28; ++i) {
                    type(*learned, "8 ");
                }
                learned->settle_ranking();
                type(*learned, "8 ");
                learned->settle_ranking();
                require(utf8_length(learned->finished()) == 10 &&
                            learned->finished().starts_with(selected),
                        "overflow preserves the exact explicitly selected leading group");
                std::function<void()> prefix_receipt;
                finished_snapshot(learned.get(), &prefix_receipt);
                require(static_cast<bool>(prefix_receipt),
                        "a refused selected prefix retains its learning intent");
                learned->drop_finished();
                std::function<void()> repeated_receipt;
                finished_snapshot(learned.get(), &repeated_receipt);
                require(!repeated_receipt, "acknowledged selections cannot attach to another chunk");
                learned->cancel();
                type(*learned, "su3cl3");
                learned->settle_ranking();
                require(learned->candidates() == choices,
                        "prefix admission alone does not learn before acknowledgement");
                prefix_receipt();
                learned->cancel();
                type(*learned, "su3cl3");
                learned->settle_ranking();
                require(learned->candidates().front() == selected,
                        "acknowledged prefix receipt learns its selected group after tail cancel");
                clear(directory);
                learned->cancel();
                type(*learned, "su3cl3");
                learned->settle_ranking();
                learned->choose(1);
                for (int i = 0; i < 28; ++i) {
                    type(*learned, "8 ");
                }
                learned->settle_ranking();
                learned->move(-15);
                require(learned->insert_symbol('!', "！"),
                        "a mid-cursor edit keeps the existing single-unit overflow behavior");
                learned->settle_ranking();
                require(utf8_length(learned->finished()) == 1 && learned->text().starts_with(selected),
                        "mid-cursor overflow preserves fixed text while splitting its old group");
                std::function<void()> split_group;
                snapshot(learned.get(), &split_group);
                finished_snapshot(learned.get(), &repeated_receipt);
                require(!split_group && !repeated_receipt,
                        "a mid-cursor split keeps the prior policy of retiring group learning");
                clear(directory);
                learned->cancel();
                type(*learned, "su3cl3");
                learned->settle_ranking();
                learned->choose(1);
                for (int i = 0; i < 28; ++i) {
                    type(*learned, "8 ");
                }
                learned->settle_ranking();
                learned->move(-1000);
                learned->settle_ranking();
                type(*learned, "u");
                learned->settle_ranking();
                refuses_intact(*learned, [&] { learned->insert_symbol('[', "「"); });
                std::function<void()> retained_pick;
                snapshot(learned.get(), &retained_pick);
                require(static_cast<bool>(retained_pick),
                        "a refused compound edit keeps its old pick eligible");
                learned->cancel_open();
                learned->move(15);
                learned->settle_ranking();
                type(*learned, "u");
                learned->settle_ranking();
                require(learned->insert_symbol('[', "「"),
                        "a compound edit can reserve two old prefix units");
                learned->settle_ranking();
                require(learned->finished() == selected,
                        "a two-unit reservation keeps the selected prefix and its offsets aligned");
                prefix_receipt = {};
                finished_snapshot(learned.get(), &prefix_receipt);
                require(static_cast<bool>(prefix_receipt),
                        "the two-unit prefix retains its learning receipt");
                learned->drop_finished();
                learned->cancel();
                prefix_receipt();
                type(*learned, "su3cl3");
                learned->settle_ranking();
                require(learned->candidates().front() == selected,
                        "a confirmed compound-overflow receipt learns the complete selected prefix");
                clear(directory); // Clear while the store is live, before its destructor saves.
            }
            {
                std::unique_ptr<CjkEngine> picks(create("chinese-zhuyin", directory));
                type(*picks, "su3tj/ yl3xk7");
                picks->move(-2);
                pick_displayed_span(*picks, expanded_choice(*picks, list, "冲"));
                picks->move(1);
                require(picks->candidates().front() != "澡",
                        "the learning regression includes a changed default replacement");
                pick_displayed_span(*picks, 0);
                picks->move(-1);
                pick_displayed_span(*picks, expanded_choice(*picks, list, "冲"));
                std::function<void()> receipt;
                snapshot(picks.get(), &receipt);
                require(static_cast<bool>(receipt),
                        "identical reacceptance retains the original explicit pick receipt");
                receipt();
                const auto save =
                    reinterpret_cast<SaveCjkLearning>(dlsym(module, "framekeyboard_save_cjk_v1"));
                require(save, "the module can flush the isolated learning fixture");
                save();
                std::ifstream records(std::filesystem::path(directory) / "models-v1" /
                                      "chinese-zhuyin.tsv");
                std::string header, record, extra;
                require(std::getline(records, header) && header == "full-keyboard-model-learning-v1" &&
                            std::getline(records, record) && record == "ㄔㄨㄥ\t冲\t1" &&
                            !std::getline(records, extra),
                        "only the explicit variant learns; preserved neighbours and a changed "
                        "default replacement create no records");
                clear(directory);
                picks->cancel();
                type(*picks, "su3tj/ yl3xk7");
                picks->move(-2);
                pick_displayed_span(*picks, expanded_choice(*picks, list, "冲"));
                require(picks->candidates().front() != "冲",
                        "the unlearned default can intentionally replace an earlier explicit pick");
                pick_displayed_span(*picks, 0);
                receipt = {};
                snapshot(picks.get(), &receipt);
                require(!receipt, "a changed default retires the overwritten pick without learning");
            }
            std::filesystem::remove_all(directory);
            {
                std::unique_ptr<CjkEngine> selected(create("chinese-zhuyin", ""));
                selected->enable_background_ranking();
                type(*selected, "su3");
                selected->settle_ranking();
                type(*selected, "cl3");
                selected->settle_ranking();
                require(selected->candidates() == choices,
                        "the default keyboard matches its independent cold model menu");
                policy(selected.get(), false);
                selected->cancel();
                type(*selected, "su3cl3");
                selected->settle_ranking();
                require(selected->candidates() == choices,
                        "cutoff-12 keyboard menus are unchanged when transient reuse is disabled");
            }
            unsetenv("FRAMEKEYBOARD_ZHUYIN_SEARCH");
            unsetenv("FRAMEKEYBOARD_PINYIN_SEARCH");
            std::unique_ptr<CjkEngine> cn(create("chinese-pinyin-simplified", ""));
            type(*cn, "nihao");
            require(cn->candidates() == std::vector<std::string>{"你好", "你号", "你耗", "你豪", "你毫"},
                    "native Zhuyin leaves the default Simplified search unchanged");
        }
        dlclose(module);
        std::cout << "Native Zhuyin tone arcs, reference isolation and keyboard routing passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

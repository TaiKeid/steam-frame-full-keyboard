#include "framekeyboard/app.hpp"
#include "framekeyboard/cjk.hpp"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <unistd.h>

using namespace framekeyboard;
namespace {
void check(bool ok, const char* message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}
void type(CjkComposer& c, std::string_view keys) {
    c.cancel();
    for (char key : keys) {
        c.type(key);
    }
    c.settle_ranking();
}
void check_composer() {
    CjkComposer c("chinese-pinyin-traditional");
    check(!c.pinyin_tone().mask && !c.select_pinyin_tone(1), "an empty reading has no tone options");
    type(c, "shi");
    auto compact = c.candidates();
    check(compact.size() == 5, "normal compact size");
    check(c.set_candidate_list(true), "ambiguous reading expands");
    auto original = c.candidates();
    auto hint = c.pinyin_tone();
    check(original.size() == 50 && hint.mask == 62 && hint.syllable == "shi" && !hint.index,
          "all five tones occur in this expanded single syllable");
    check(!c.select_pinyin_tone(-1) && !c.select_pinyin_tone(6) && c.candidates() == original,
          "invalid tone does not change the menu");
    // Confirm that each choice of tone is reversible and never drops alternatives.
    for (int n = 1; n <= 5; n++) {
        check(c.select_pinyin_tone(n) && c.pinyin_tone().selected == n, "choose a supported tone");
        auto after = c.candidates();
        check(std::is_permutation(after.begin(), after.end(), original.begin(), original.end()) &&
                  c.text() == after.front(),
              "tone changes ordering, keeping all selections");
        check(c.select_pinyin_tone(0) && c.candidates() == original, "reset restores original order");
    }
    check(c.select_pinyin_tone(1), "set first tone");
    auto adjusted = c.candidates();
    check(adjusted.front() != original.front(), "tone promotes a different candidate");
    c.set_table_context("前文");
    c.clear_table_context();
    check(c.candidates() == adjusted && c.pinyin_tone().selected == 1,
          "a late receipt and pointer reset preserve the expanded tone correction");
    c.set_candidate_list(false);
    check(c.candidates().size() == 5 && c.text() == adjusted.front(),
          "the manual choice survives closing");
    c.set_candidate_list(true);
    check(c.candidates() == adjusted && c.select_pinyin_tone(0) && c.candidates() == original,
          "a cached reopen preserves the choice and allows undo");
    c.select_pinyin_tone(1);
    c.as_typed();
    check(c.text() == "shi", "raw Enter behavior");
    type(c, "mai'mai");
    hint = c.pinyin_tone();
    check(hint.index == 1 && hint.syllable == "mai" &&
              c.preedit().substr(hint.begin, hint.end - hint.begin) == "mai",
          "explicit apostrophe leaves second syllable addressable");
    auto before = c.candidates();
    check(!c.select_pinyin_tone(1) && c.candidates() == before, "unavailable tone is harmless");
    check(c.select_pinyin_tone(4), "tone on a second syllable");
    c.backspace();
    check(c.pinyin_tone().selected == 0, "edits do not reuse an old tone");
    type(c, "shi");
    check(c.candidates() == compact, "fresh reading has its normal rank order");
    c.enable_background_ranking();
    type(c, "shi");
    c.set_candidate_list(true);
    c.type('j');
    c.settle_ranking();
    check(!c.pinyin_tone().selected && !c.poll_ranking(), "obsolete expansion cannot supply a tone");
    for (const auto* method : {"chinese-pinyin-simplified", "chinese-zhuyin"}) {
        CjkComposer other(method);
        type(other, other.phonetic_keys() ? "g4" : "shi");
        other.set_candidate_list(true);
        const auto options = other.candidates();
        check(!other.pinyin_tone().mask && !other.select_pinyin_tone(1) && other.candidates() == options,
              "other Chinese input methods are unchanged");
    }
}

struct PrivateProfile {
    std::filesystem::path path;
    PrivateProfile() {
        char buf[] = "/tmp/framekeyboard-tone-XXXXXX";
        check(mkdtemp(buf), "private tone test settings");
        path = buf;
    }
    ~PrivateProfile() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};
struct Receiver : KeySink {
    std::vector<std::string> commits;
    void send(int, int) override { throw std::runtime_error("unexpected raw key delivery"); }
    bool text_available() override { return true; }
    bool commit_text(const std::string& value) override {
        commits.push_back(value);
        return true;
    }
    std::uint32_t focused_window() const override { return 7; }
    std::uint64_t focus_serial() const override { return 3; }
};
void check_controls() {
    PrivateProfile profile;
    Receiver sink;
    Settings settings;
    settings.active = {"en-us-full", "zh-tw-pinyin", "graphite"};
    save_settings(profile.path, settings);
    Options options;
    options.config_dir = profile.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.target_language = "en-us";
    options.background_chinese = true;
    App app(options, sink);
    app.set_context("field");
    app.tick(monotonic_seconds());
    auto tap = [&](Rect b) {
        double x = b.x + b.width / 2, y = b.y + b.height / 2;
        app.down(1, x, y, monotonic_seconds());
        app.up(1, x, y);
    };
    auto key = [&](std::string_view name) {
        auto v = app.view();
        for (const auto& k : v.layout->keys) {
            if (k.action == name) {
                tap(panel_rect(v, k.bounds));
                return;
            }
        }
        throw std::runtime_error("missing fixture key");
    };
    auto button = [&](std::string_view id) {
        auto v = app.view();
        for (const auto& c : v.controls) {
            if (c.id == id) {
                return c;
            }
        }
        throw std::runtime_error("missing candidate menu button");
    };
    auto wait = [&](auto ready) {
        auto end = monotonic_seconds() + 10;
        do {
            app.tick(monotonic_seconds());
            if (ready(app.view())) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        } while (monotonic_seconds() < end);
        throw std::runtime_error("menu did not settle");
    };
    key("KeyS");
    key("KeyH");
    key("KeyI");
    wait([](const auto& v) { return v.candidates && v.candidates->chips.size() == 5; });
    auto first = app.view().candidates->chips.front().text;
    tap(button("ime-more").bounds);
    wait([](const auto& v) {
        return v.candidates && v.candidates->chips.size() > 5 && v.preedit_active_end == 3;
    });
    auto menu = app.view();
    check(menu.candidates->list && button("pinyin-tone-1").label == "1 shī" &&
              button("pinyin-tone-5").label == "5 shi",
          "numbered Pinyin marks with neutral option");
    for (int i = 1; i <= 5; i++) {
        auto choice = button("pinyin-tone-" + std::to_string(i));
        check(choice.enabled && choice.bounds.y + choice.bounds.height <= menu.candidates->list->y,
              "tone buttons stay above the scrolling candidates");
    }
    check(!button("pinyin-tone-reset").enabled, "reset starts disabled");
    app.paint(monotonic_seconds());
    // The other hand may close and reopen the list during a press. Its
    // eventual release cannot apply a correction to the reopened menu.
    const auto held = button("pinyin-tone-1").bounds;
    const auto x = held.x + held.width / 2, y = held.y + held.height / 2;
    app.down(2, x, y, monotonic_seconds());
    tap(button("ime-more").bounds);
    tap(button("ime-more").bounds);
    app.up(2, x, y);
    check(app.view().preedit == "shi" && !button("pinyin-tone-1").selected,
          "obsolete tone press cancelled");
    tap(button("pinyin-tone-1").bounds);
    check(app.view().preedit == "shī" && app.view().candidates->chips.front().text != first &&
              button("pinyin-tone-1").selected && sink.commits.empty(),
          "tone promotes without committing");
    tap(button("pinyin-tone-reset").bounds);
    check(app.view().preedit == "shi" && app.view().candidates->chips.front().text == first,
          "reset restores the original visible choice");
    tap(button("pinyin-tone-1").bounds);
    const auto expected = app.view().candidates->chips.front().text.substr(2);
    tap(button("ime-more").bounds);
    check(!app.view().candidates->list && app.view().preedit == "shī",
          "manual mark is visible after closing");
    key("Digit1");
    wait([&](const auto&) { return !sink.commits.empty(); });
    check(sink.commits == std::vector<std::string>{expected},
          "number key still selects the displayed candidate");

    // A compact reading can have a tone distinction without any sixth choice.
    key("KeyN");
    key("KeyV");
    wait([](const auto& v) { return v.preedit == "nv" && v.candidates; });
    tap(button("ime-more").bounds);
    wait([](const auto& v) { return v.preedit_active_end == 2; });
    const auto unsupported = button("pinyin-tone-1");
    const auto third = button("pinyin-tone-3");
    check(!unsupported.enabled && third.enabled && third.label == "3 nǚ",
          "ü uses the marked vowel, unavailable tones are disabled");
    tap(unsupported.bounds);
    check(app.view().candidates && app.view().candidates->list && app.view().preedit == "nv",
          "unsupported tone leaves the menu and reading unchanged");
    tap(third.bounds);
    check(app.view().preedit == "nǚ", "the highlighted reading includes the accented vowel");
    tap(button("ime-more").bounds);
    key("Enter");
    wait([&](const auto&) { return sink.commits.size() == 2; });
    check(sink.commits.back() == "nv", "Enter never sends the displayed accent");

    for (int separators : {1, 2, 3}) {
        app.set_context("separator-" + std::to_string(separators)); // Same empty field context.
        const std::string prefix = "mai" + std::string(separators, '\'');
        for (auto action : {"KeyM", "KeyA", "KeyI"}) {
            key(action);
        }
        for (int i = 0; i < separators; ++i) {
            key("Quote");
        }
        for (auto action : {"KeyM", "KeyA", "KeyI"}) {
            key(action);
        }
        wait([&](const auto& v) { return v.preedit == prefix + "mai" && v.candidates; });
        tap(button("ime-more").bounds);
        wait([&](const auto& v) { return v.preedit_active_begin == prefix.size(); });
        check(app.view().preedit_active_end == prefix.size() + 3, "highlight the second syllable");
        tap(button("pinyin-tone-3").bounds);
        const auto marked = app.view();
        check(marked.preedit == prefix + "mǎi" && marked.preedit_active_begin == prefix.size() &&
                  marked.preedit_active_end == marked.preedit.size(),
              "the accent and highlight skip the entire separator run");
        tap(button("pinyin-tone-reset").bounds);
        check(app.view().preedit == prefix + "mai", "reset preserves every separator");
        tap(button("pinyin-tone-3").bounds);
        tap(button("ime-more").bounds);
        const auto delivered = sink.commits.size();
        key("Enter");
        wait([&](const auto&) { return sink.commits.size() > delivered; });
        check(sink.commits.back() == prefix + "mai", "Enter preserves raw apostrophes");
    }
}
} // namespace
int main() {
    try {
        if (!CjkComposer::supported("chinese-pinyin-traditional")) {
            return 77;
        }
        check_composer();
        check_controls();
        std::cout << "Traditional Pinyin tone controls, selection, reset and cancellation passed.\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}

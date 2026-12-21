#include "framekeyboard/app.hpp"
#include "framekeyboard/cjk.hpp"
#include <chrono>
#include <fstream>
#include <iostream>
#include <linux/input-event-codes.h>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <unistd.h>
using namespace framekeyboard;
namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}
struct Directory {
    fs::path path;
    Directory() {
        std::string name = "/tmp/framekeyboard-chinese-shortcuts-XXXXXX";
        require(mkdtemp(name.data()) != nullptr, "temporary shortcut fixture");
        path = name;
    }
    ~Directory() {
        std::error_code error;
        fs::remove_all(path, error);
    }
};
struct Sink : KeySink {
    std::vector<std::string> events;
    std::uint32_t window = 7;
    std::uint64_t serial = 3;
    std::optional<AppIdentity> app;
    bool steam{}, accept = true, asynchronous{}, pending{}, complete{};
    int attempts{};
    void send(int code, int value) override {
        events.push_back(std::to_string(code) + ":" + std::to_string(value));
    }
    bool text_available() override { return true; }
    bool commit_text(const std::string& text) override {
        ++attempts;
        if (!accept) {
            return false;
        }
        if (asynchronous && !complete) {
            pending = true;
            return false;
        }
        events.push_back(text);
        pending = false;
        return true;
    }
    bool text_pending() const override { return pending; }
    std::uint32_t focused_window() const override { return window; }
    FocusedApp focused_app() const override { return {window, app, {}}; }
    std::uint64_t focus_serial() const override { return serial; }
    bool steam_field_target() const override { return steam; }
};
ShortcutButton chord(const char* key) {
    ShortcutButton button;
    button.label = key;
    button.action.chords = {{{}, key}};
    return button;
}
ShortcutButton macro(const char* key, MacroRepeat repeat, bool wait) {
    auto button = chord(key);
    button.action.kind = ShortcutAction::Kind::Macro;
    button.action.chords.clear();
    button.action.steps = {{MacroStep::Kind::Keys, {{{}, key}}, 0}};
    if (wait) {
        button.action.steps.push_back({MacroStep::Kind::Wait, {}, 100});
    }
    button.action.repeat = repeat;
    return button;
}
struct Fixture {
    Directory directory;
    Sink sink;
    std::unique_ptr<App> app;
    enum class ModeFlag { Normal, PreviewEditor, Hosted };
    explicit Fixture(const std::string& language = "zh-cn-pinyin", ModeFlag mode = ModeFlag::Normal,
                     bool pull = false) {
        const bool preview_editor = mode == ModeFlag::PreviewEditor;
        Settings settings;
        settings.shortcuts = !preview_editor;
        settings.key_flicks = pull;
        if (preview_editor) {
            settings.dictation = "server";
            settings.dictation_server = "127.0.0.1:9987";
            settings.dictation_direct = false;
        }
        settings.active = {"en-us-full", language, "graphite"};
        save_settings(directory.path, settings);
        ShortcutModel model;
        model.profiles = {
            {"bar",
             "Bar",
             {chord("F5"), chord("F6"), macro("F7", {MacroRepeat::Mode::WhileHeld, 0}, true),
              macro("F8", {MacroRepeat::Mode::Times, 3}, true),
              macro("F9", {MacroRepeat::Mode::WhileHeld, 0}, false)}}};
        model.free_profile = "bar";
        std::ofstream(directory.path / "shortcuts.json") << serialize_shortcuts(model);
        Options options;
        options.config_dir = directory.path;
        options.mode = preview_editor ? Mode::Preview : Mode::Vr;
        options.input = preview_editor ? InputBackend::None : InputBackend::Ei;
        options.start_enabled = !preview_editor;
        options.target_language = "en-us";
        options.background_chinese = true;
        if (mode == ModeFlag::Hosted) {
            options.hosted_fd = 1;
        }
        app = std::make_unique<App>(options, sink);
        app->set_context("field");
        app->tick(monotonic_seconds());
        require(app->selection().language == language, "Chinese fixture uses the actual model module");
        require(mode != ModeFlag::Normal ||
                    (app->view().shortcut_bar && app->view().shortcut_bar->buttons.size() == 5),
                "shortcut fixture is visible");
    }
    std::pair<double, double> key(const std::string& action) const {
        const auto view = app->view();
        for (const auto& key : view.layout->keys) {
            if (key.action == action) {
                const auto bounds = panel_rect(view, key.bounds);
                return {bounds.x + bounds.width / 2, bounds.y + bounds.height / 2};
            }
        }
        throw std::runtime_error("missing fixture key");
    }
    void tap_key(const std::string& action, unsigned pointer = 1) {
        const auto [x, y] = key(action);
        app->down(pointer, x, y, monotonic_seconds());
        app->up(pointer, x, y);
    }
    std::pair<double, double> button(size_t index) const {
        const auto bounds = app->view().shortcut_bar->buttons[index].bounds;
        return {bounds.x + bounds.width / 2, bounds.y + bounds.height / 2};
    }
    void down(size_t index) {
        const auto [x, y] = button(index);
        app->move(0, x, y);
        app->down(0, x, y, monotonic_seconds());
    }
    void up(size_t index) {
        const auto [x, y] = button(index);
        app->up(0, x, y);
    }
    void tap(size_t index) {
        down(index);
        up(index);
    }
    void reading() {
        for (const auto* action : {"KeyN", "KeyI", "KeyH", "KeyA", "KeyO"}) {
            tap_key(action);
        }
        require(!app->view().preedit.empty() && sink.events.empty(),
                "reading has not been delivered before shortcut release");
    }
    // The previous five stay visible while the next page loads. Merely
    // having a candidate row does not mean the requested page is ready.
    void wait_for_page(const auto& ready) {
        const auto deadline = monotonic_seconds() + 15;
        do {
            app->tick(monotonic_seconds());
            if (ready()) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        } while (monotonic_seconds() < deadline);
        throw std::runtime_error("requested page or its delivery did not arrive");
    }
    void pump() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        bool settled = false;
        while (std::chrono::steady_clock::now() < deadline) {
            app->tick(monotonic_seconds());
            const auto view = app->view();
            const bool running =
                view.shortcut_bar &&
                std::any_of(view.shortcut_bar->buttons.begin(), view.shortcut_bar->buttons.end(),
                            [](const auto& button) { return button.running; });
            if (!running && (view.preedit.empty() || view.candidates)) {
                settled = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        require(settled, "deferred shortcut and conversion settle");
        // Later passes must not reappear after a released or stopped macro.
        const auto pause = std::chrono::steady_clock::now() + std::chrono::milliseconds(350);
        while (std::chrono::steady_clock::now() < pause) {
            app->tick(monotonic_seconds());
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    int count(int code) const {
        return std::count(sink.events.begin(), sink.events.end(), std::to_string(code) + ":1");
    }
};
void chinese_script_toggle() {
    for (const auto* language : {"zh-cn-pinyin", "zh-tw-pinyin", "zh-tw-zhuyin"}) {
        Fixture f(language);
        const auto toggle = [&] {
            const auto view = f.app->view();
            for (const auto& control : view.controls) {
                if (control.id != "ime-toggle") {
                    continue;
                }
                const auto& r = control.bounds;
                require(r.x + r.width < ime_band(view).candidates.x,
                        "script switch leaves room for the first candidate");
                const auto x = r.x + r.width / 2, y = r.y + r.height / 2;
                f.app->down(0, x, y, monotonic_seconds());
                f.app->up(0, x, y);
                return;
            }
            throw std::runtime_error("missing Chinese script toggle");
        };
        if (std::string_view(language) == "zh-tw-zhuyin") {
            for (const auto* key : {"KeyS", "KeyU", "Digit3", "KeyC", "KeyL", "Digit3"}) {
                f.tap_key(key);
            }
        } else {
            f.reading();
        }
        f.wait_for_page([&] { return f.app->view().candidates.has_value(); });
        f.sink.accept = false;
        toggle();
        require(!f.app->view().chinese_latin && !f.app->view().preedit.empty(),
                "refusal retains the reading and script");
        f.sink.accept = true;
        toggle();
        f.pump();
        require(f.app->view().chinese_latin && f.app->view().preedit.empty() &&
                    f.app->view().composition_hint.find("英 / 中") != std::string::npos &&
                    f.sink.events == std::vector<std::string>{"你好"},
                "switch delivers the reading once before Latin input");
        f.tap_key("KeyQ");
        f.tap_key("Period");
        f.pump();
        require(f.sink.events == std::vector<std::string>{"你好", "q", "."} &&
                    f.app->selection().language == language,
                "Latin letters and punctuation use the same Chinese profile");
        toggle();
        f.tap_key("KeyS");
        require(!f.app->view().chinese_latin && !f.app->view().preedit.empty(),
                "switching back restores conversion");
    }
}
void simplified_learning_policy() {
    App::HostHints terminal;
    terminal.purpose = "terminal";
    {
        Fixture f;
        f.reading();
        f.pump();
        const auto initial = f.app->view().candidates->chips.front().text;
        f.tap_key("Digit2");
        f.pump();
        require(f.sink.events.size() == 1, "a normal selection reaches the field");
        f.sink.events.clear();
        f.app->set_context("field", terminal);
        f.reading();
        f.pump();
        require(f.app->view().candidates->chips.front().text == initial,
                "the terminal ignores the previously learned selection");
        f.app->set_context("field");
        f.pump();
        require(f.app->view().candidates->chips.front().text != initial,
                "the normal field can still use its learned ranking");
    }
    {
        Fixture f;
        f.app->set_context("field", terminal);
        f.reading();
        f.tap_key("KeyZ");
        f.pump();
        f.tap_key("Digit2");
        require(f.sink.events.empty(), "the terminal choice remains in the reading");
        f.app->set_context("field");
        f.tap_key("Enter");
        f.pump();
        CjkComposer::save_learning();
        require(f.sink.events.size() == 1 && !fs::exists(f.directory.path / "chinese/models-v1"),
                "a purpose change cannot make a terminal choice learnable");
    }
    {
        Fixture f("zh-cn-pinyin", Fixture::ModeFlag::PreviewEditor);
        f.app->show_dictation();
        f.pump();
        require(f.app->view().candidates.has_value(), "preview editor offers sample choices");
        f.tap_key("Digit2");
        f.pump();
        CjkComposer::save_learning();
        require(f.sink.events.empty() && !fs::exists(f.directory.path / "chinese/models-v1"),
                "a local preview editor never writes a learning file");
    }
}
void deferred_private_pick(const std::string& language, bool pull, bool partial) {
    Fixture f(language, Fixture::ModeFlag::Hosted, pull);
    App::HostHints terminal;
    terminal.purpose = "terminal";
    f.app->set_context("field", terminal);
    const bool zhuyin = language == "zh-tw-zhuyin";
    const auto select = [&] {
        if (zhuyin) {
            for (auto key : {"KeyS", "KeyU", "Digit3", "KeyC", "KeyL", "Digit3", "Space"}) {
                f.tap_key(key);
            }
        } else {
            f.reading();
            if (partial) {
                f.tap_key("KeyZ");
            }
        }
        f.tap_key("Digit2");
        if (zhuyin) {
            f.tap_key("Enter");
        }
    };
    select();
    require(f.sink.events.empty(), "the terminal selection is still queued");
    f.app->set_context("field"); // The receiver stays, but learning becomes eligible before replay.
    if (partial) {
        const auto deadline = monotonic_seconds() + 10;
        while (monotonic_seconds() < deadline) {
            f.app->tick(monotonic_seconds());
            const auto text = f.app->view().preedit;
            if (text.ends_with("z") && !text.starts_with("ni")) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        require(f.sink.events.empty() && f.app->view().preedit.ends_with("z") &&
                    !f.app->view().preedit.starts_with("ni"),
                "the deferred pick leaves an unconverted suffix");
        f.tap_key("Enter");
    }
    f.pump();
    CjkComposer::save_learning();
    const auto folder = f.directory.path / "chinese/models-v1";
    require(f.sink.events.size() == 1 && !fs::exists(folder),
            "a deferred terminal selection delivers once without learning");
    f.sink.events.clear();
    select();
    if (partial) {
        f.tap_key("Enter");
    }
    f.pump();
    CjkComposer::save_learning();
    require(f.sink.events.size() == 1 && fs::exists(folder),
            "the next ordinary-field selection can learn");
}
void terminal_flick_release() {
    for (auto language : {"zh-cn-pinyin", "zh-tw-pinyin"}) {
        for (bool settle_first : {false, true}) {
            Fixture f(language, Fixture::ModeFlag::Hosted, true);
            App::HostHints terminal;
            terminal.purpose = "terminal";
            f.app->set_context("field", terminal);
            f.reading();
            if (settle_first) {
                f.pump();
            }
            const auto [x, y] = f.key("Digit2");
            f.app->down(1, x, y, monotonic_seconds());
            require(f.sink.events.empty(), "the terminal key is held until release");
            f.app->set_context("field");
            f.app->up(1, x, y);
            f.pump();
            CjkComposer::save_learning();
            require(f.sink.events.size() == 1 && !fs::exists(f.directory.path / "chinese/models-v1"),
                    "a normal-field release cannot promote a terminal press");
        }
    }
}
void reranked_tap() {
    for (const auto* language : {"zh-cn-pinyin", "zh-tw-pinyin"}) {
        Fixture f(language, Fixture::ModeFlag::Hosted, true);
        f.reading();
        f.pump();
        const auto choice = f.app->view().candidates->chips.at(1).text.substr(2);
        const auto [x, y] = f.key("Digit2");
        f.app->down(1, x, y, monotonic_seconds());
        App::HostHints terminal;
        terminal.purpose = "terminal";
        f.app->set_context("field", terminal);
        f.app->up(1, x, y);
        require(!f.sink.attempts && !f.app->pointer_pressed(1),
                "a lookup started after key down cannot block release");
        f.pump();
        require(f.sink.events == std::vector<std::string>{choice},
                "the retained tap delivers once when the new ranking is ready");
        CjkComposer::save_learning();
        require(!fs::exists(f.directory.path / "chinese/models-v1"),
                "a terminal release must not learn an earlier tap");
    }
}
enum class ChoiceChange { HeldTerminal, HeldIdentity, BeforePress, BeforePressWithPull };
void number_choice(const std::string& language, ChoiceChange change, bool settled) {
    const bool zhuyin = language == "zh-tw-zhuyin";
    const bool terminal = change == ChoiceChange::HeldTerminal;
    Fixture f(language, Fixture::ModeFlag::Hosted, change != ChoiceChange::BeforePress);
    const auto spell = [&] {
        for (auto key : {"KeyS", zhuyin ? "KeyU" : "KeyH", zhuyin ? "Digit3" : "KeyI"}) {
            f.tap_key(key);
        }
        f.pump();
        if (zhuyin) {
            f.tap_key("Space");
            f.pump();
        }
        return f.app->view().candidates->chips.at(1).text.substr(2);
    };
    const auto folder = f.directory.path / "chinese/models-v1";
    const auto history = [&] {
        CjkComposer::save_learning();
        std::map<fs::path, std::string> records;
        if (fs::exists(folder)) {
            for (const auto& entry : fs::directory_iterator(folder)) {
                std::ifstream file(entry.path());
                records[entry.path()] = std::string(std::istreambuf_iterator<char>(file), {});
            }
        }
        return records;
    };
    const auto initial = spell();
    if (!zhuyin) {
        // Promote the second candidate so the same digit will mean something
        // different after switching to a field without this preference.
        f.tap_key("Digit2");
        f.pump();
        require(f.sink.events == std::vector<std::string>{initial}, "seed a Pinyin preference");
        f.sink.events.clear();
        f.app->set_context("next");
    }
    const auto expected = zhuyin ? initial : spell();
    require(zhuyin || initial != expected, "the held number now points to another choice");
    const auto before = history();
    const auto [x, y] = f.key("Digit2");
    if (change == ChoiceChange::BeforePress || change == ChoiceChange::BeforePressWithPull) {
        // No shell field event. This press is the first observation of the
        // identity even when several frames have passed since it arrived.
        const auto row = f.app->view().candidates;
        f.sink.app = AppIdentity{AppIdentity::Kind::Program, "notes"};
        if (settled) {
            for (int i = 0; i < 15; ++i) {
                f.app->tick(monotonic_seconds());
            }
        }
        require(f.app->view().candidates == row, "the same numbered row is still displayed");
        f.app->down(1, x, y, monotonic_seconds());
    } else {
        f.app->down(1, x, y, monotonic_seconds());
        App::HostHints hints;
        if (terminal) {
            hints.purpose = "terminal";
        } else {
            f.sink.app = AppIdentity{AppIdentity::Kind::Program, "notes"};
        }
        f.app->set_context(zhuyin ? "field" : "next", hints);
        if (settled) {
            f.pump();
        }
    }
    f.app->up(1, x, y);
    f.pump();
    require(!f.app->pointer_pressed(1), "the number no longer owns a pointer");
    if (zhuyin) {
        require(f.sink.events.empty(), "a Zhuyin pick stays in the composition until Enter");
        f.tap_key("Enter");
        f.pump();
    }
    require(f.sink.events == std::vector<std::string>{expected},
            "a held digit selects the original choice exactly once");
    const auto after = history();
    if (terminal) {
        require(before == after, "a held terminal pick leaves all learning stores unchanged");
    } else {
        require(std::any_of(after.begin(), after.end(),
                            [&](const auto& record) {
                                return record.second.find("\t" + expected + "\t1\n") !=
                                       std::string::npos;
                            }),
                "the actual selection reaches learning after application identification");
    }
}
void highlighted_confirmation() {
    for (const std::string code : {"Space", "Enter", "NumpadEnter"}) {
        const bool zhuyin = code != "Space";
        for (bool pull : {false, true}) {
            for (bool identify : {false, true}) {
                Fixture f(zhuyin ? "zh-tw-zhuyin" : "zh-tw-pinyin", Fixture::ModeFlag::Hosted, pull);
                const auto spell = [&] {
                    for (auto key : {"KeyS", zhuyin ? "KeyU" : "KeyH", zhuyin ? "Digit3" : "KeyI"}) {
                        f.tap_key(key);
                    }
                    f.wait_for_page([&] { return f.app->view().candidates.has_value(); });
                    if (zhuyin) {
                        f.tap_key("Space");
                    }
                };
                spell();
                if (!zhuyin) {
                    // Move the second choice to first. Identifying the app
                    // switches to a fresh profile where that order differs.
                    const auto old = f.app->view().candidates->chips.at(1).text.substr(2);
                    f.tap_key("Digit2");
                    f.wait_for_page([&] { return !f.sink.events.empty(); });
                    f.sink.events.clear();
                    f.app->set_context("second");
                    spell();
                    require(f.app->view().candidates->chips.at(0).text.substr(2) == old,
                            "a learned preference reordered the displayed choices");
                }
                f.tap_key("ArrowDown");
                f.wait_for_page([&] { return f.app->view().candidates.has_value(); });
                const auto row = f.app->view().candidates;
                require(row && row->chips.at(1).selected, "the second choice is highlighted");
                const auto expected = row->chips.at(1).text.substr(2);
                if (identify) {
                    f.sink.app = AppIdentity{AppIdentity::Kind::Program, "notes"};
                    f.app->tick(monotonic_seconds());
                    require(f.app->view().candidates == row, "the highlight remains visible");
                }
                f.tap_key(code);
                if (zhuyin) {
                    f.wait_for_page([&] { return f.app->view().preedit == expected; });
                    require(f.sink.events.empty(), "first Enter leaves the chosen character editable");
                    f.tap_key(code);
                }
                f.wait_for_page([&] { return !f.sink.events.empty(); });
                require(f.sink.events == std::vector<std::string>{expected} &&
                            !f.app->pointer_pressed(1),
                        "confirmation sends the original highlighted choice once");
            }
        }
    }
    for (const auto* code : {"Enter", "NumpadEnter"}) {
        Fixture f("zh-tw-pinyin", Fixture::ModeFlag::Hosted);
        for (auto key : {"KeyS", "KeyH", "KeyI"}) {
            f.tap_key(key);
        }
        f.wait_for_page([&] { return f.app->view().candidates.has_value(); });
        f.tap_key("ArrowDown");
        f.sink.app = AppIdentity{AppIdentity::Kind::Program, "notes"};
        f.tap_key(code);
        f.wait_for_page([&] { return !f.sink.events.empty(); });
        require(f.sink.events == std::vector<std::string>{"shi"},
                "Pinyin Enter still sends raw spelling");
    }
}
void highlighted_navigation() {
    for (bool zhuyin : {false, true}) {
        for (bool pull : {false, true}) {
            Fixture f(zhuyin ? "zh-tw-zhuyin" : "zh-tw-pinyin", Fixture::ModeFlag::Hosted, pull);
            int field = 0;
            const auto settle = [&] {
                f.wait_for_page([&] { return f.app->view().candidates.has_value(); });
            };
            const auto spell = [&] {
                f.sink.app.reset();
                f.app->set_context(std::to_string(++field));
                if (zhuyin) {
                    for (auto k : {"KeyS", "KeyU", "Digit3", "KeyC", "KeyL", "Digit3"}) {
                        f.tap_key(k);
                    }
                    settle();
                    f.tap_key("Space");
                } else {
                    f.reading();
                }
                settle();
            };
            for (const std::string command :
                 {"Escape", "Space", "ArrowDown", "ArrowUp", "Home", "End", "ArrowLeft", "ArrowRight"}) {
                if (!zhuyin && (command == "Escape" || command == "Space")) {
                    continue;
                }
                for (bool late : {false, true}) {
                    spell();
                    f.tap_key("ArrowDown");
                    settle();
                    const auto before = f.app->view();
                    require(before.candidates->chips.at(1).selected, "second choice highlighted");
                    if (late) {
                        f.sink.app = AppIdentity{AppIdentity::Kind::Program, "notes"};
                    }
                    f.tap_key(command);
                    settle();
                    const auto after = f.app->view();
                    require(f.sink.events.empty() && !after.preedit.empty(),
                            "navigation keeps the phrase in the composer");
                    if (command == "Escape") {
                        require(after.preedit == before.preedit &&
                                    !after.candidates->chips.front().text.starts_with("1 "),
                                "first Escape closes only the chooser");
                        f.tap_key("Escape");
                        require(f.app->view().preedit.empty(), "second Escape clears the reading");
                    } else if (command == "ArrowUp" || command == "ArrowDown" || command == "Space") {
                        require(after.candidates->chips.at(command == "ArrowUp" ? 0 : 2).selected,
                                "navigation starts at the displayed highlight");
                    } else if (zhuyin) {
                        const auto caret = command == "Home" ? 0u : command == "ArrowLeft" ? 3u : 6u;
                        require(after.preedit == before.preedit && after.preedit_cursor == caret,
                                "cursor movement exits the chooser without committing");
                    } else {
                        require(after.preedit == before.candidates->chips.at(1).text.substr(2),
                                "Pinyin starts correction on the highlighted choice");
                    }
                }
            }
            if (!zhuyin) {
                spell();
                const auto learned = f.app->view().candidates->chips.at(1).text.substr(2);
                f.tap_key("Digit2");
                f.wait_for_page([&] { return !f.sink.events.empty(); });
                f.sink.events.clear();
                spell();
                require(f.app->view().candidates->chips.front().text.substr(2) == learned,
                        "the learned choice moved to first");
                f.sink.app = AppIdentity{AppIdentity::Kind::Program, "notes"};
                f.tap_key("Home");
                settle();
                require(f.app->view().preedit == learned,
                        "correction follows the choice across a reorder");
            }
            spell();
            f.sink.app = AppIdentity{AppIdentity::Kind::Program, "notes"};
            f.tap_key("ArrowDown");
            f.app->set_context("unrelated");
            f.app->tick(monotonic_seconds());
            require(f.app->view().preedit.empty() && f.sink.events.empty(),
                    "a new field drops navigation and its reading");
        }
    }
}
void disappeared_number_choice() {
    Fixture f("zh-tw-pinyin", Fixture::ModeFlag::Hosted, true);
    for (auto key : {"KeyS", "KeyH", "KeyI"}) {
        f.tap_key(key);
    }
    f.pump();
    const auto first = f.app->view().candidates->chips.front().text;
    f.tap_key("Equal");
    f.wait_for_page([&] {
        const auto row = f.app->view().candidates;
        return row && !row->chips.empty() && row->chips.front().text != first;
    });
    // Promote rank six into a compact row. It disappears from that row
    // when a terminal field stops using the learned preference.
    const auto promoted = f.app->view().candidates->chips.front().text;
    f.tap_key("Digit1");
    f.pump();
    f.sink.events.clear();
    f.app->set_context("another");
    for (auto key : {"KeyS", "KeyH", "KeyI"}) {
        f.tap_key(key);
    }
    f.pump();
    require(f.app->view().candidates->chips.front().text == promoted, "learn a later choice");
    const auto [x, y] = f.key("Digit1");
    f.app->down(1, x, y, monotonic_seconds());
    App::HostHints hints;
    hints.purpose = "terminal";
    f.app->set_context("another", hints);
    f.app->up(1, x, y);
    f.pump();
    require(f.sink.events.empty() && f.app->view().candidates->chips.front().text == first,
            "a disappeared choice leaves the reading open without picking a replacement");
    f.app->set_context("another");
    f.wait_for_page([&] {
        const auto row = f.app->view().candidates;
        return row && row->chips.front().text == promoted;
    });
    const auto spelling = f.app->view().preedit;
    f.sink.app = AppIdentity{AppIdentity::Kind::Program, "notes"};
    f.tap_key("Home");
    f.wait_for_page([&] { return f.app->view().candidates.has_value(); });
    require(f.app->view().preedit == spelling && f.sink.events.empty(),
            "correction does not switch to another phrase if the highlight disappears");
}
void hosted_ranking_pause() {
    Fixture f("zh-tw-pinyin", Fixture::ModeFlag::Hosted);
    for (int i = 0; i < 9; ++i) {
        f.reading();
    }
    f.pump();
    const auto settled = f.app->view();
    require(settled.candidates.has_value(), "long Traditional reading is settled");
    f.app->set_interaction_active(false);
    f.app->tick(monotonic_seconds());
    require(f.app->view().candidates == settled.candidates, "hiding keeps the settled row");
    f.app->set_interaction_active(true);
    f.app->tick(monotonic_seconds());
    const auto resumed = f.app->view();
    require(resumed.candidates == settled.candidates && resumed.conversion_label.empty(),
            "resuming the same field reuses the settled row without ranking again");
    f.tap_key("KeyN");
    f.tap_key("KeyI");
    require(f.app->view().preedit != resumed.preedit, "the additional syllable was entered");
    f.app->set_interaction_active(false);
    f.app->set_interaction_active(true);
    f.pump();
    require(f.app->view().candidates && f.sink.events.empty(),
            "an interrupted lookup resumes without committing the reading");
}
void first_pick_after_resume() {
    for (const auto* language : {"zh-cn-pinyin", "zh-tw-pinyin"}) {
        Fixture f(language, Fixture::ModeFlag::Hosted);
        f.reading();
        f.pump();
        f.tap_key("Home");
        f.pump();
        f.app->set_interaction_active(false);
        f.app->set_interaction_active(true);
        f.pump();
        f.tap_key("Escape");
        f.pump();
        f.tap_key("Digit2");
        f.pump();
        CjkComposer::save_learning();
        require(f.sink.events.size() == 1 && fs::exists(f.directory.path / "chinese/models-v1"),
                "a same-field pause before the first choice preserves learning");
    }
}
void handoff_pick(Fixture& f, const CandidateStripView::Chip& chip) {
    const auto& b = chip.bounds;
    const double x = b.x + b.width / 2, y = b.y + b.height / 2;
    f.app->down(2, x, y, monotonic_seconds());
    require(f.app->pointer_pressed(2), "second controller holds a candidate");
    f.app->cancel_pointer(1, false);
    require(f.app->pointer_pressed(2), "the first laser leaving preserves the second capture");
    f.app->up(2, x, y);
    require(!f.app->pointer_pressed(2), "the second controller releases its own press");
}
void compact_handoff(const std::string& language) {
    Fixture f(language, Fixture::ModeFlag::Hosted);
    const bool zhuyin = language == "zh-tw-zhuyin";
    if (zhuyin) {
        f.tap_key("KeyG");
        f.tap_key("Digit4");
    } else {
        for (auto key : {"KeyS", "KeyH", "KeyI"}) {
            f.tap_key(key);
        }
    }
    f.wait_for_page([&] { return f.app->view().candidates.has_value(); });
    const auto chip = f.app->view().candidates->chips.at(1);
    handoff_pick(f, chip);
    if (zhuyin) {
        f.tap_key("Enter", 2);
    }
    f.wait_for_page([&] { return !f.sink.events.empty(); });
    require(f.sink.events == std::vector<std::string>{chip.text.substr(zhuyin ? 0 : 2)},
            "the other hand delivers the compact choice once");
}
void contextual_handoff(const std::string& language) {
    enum class Leave { Transfer, OutsideClick, LastPointer };
    for (auto leave : {Leave::Transfer, Leave::OutsideClick, Leave::LastPointer}) {
        Fixture f(language, Fixture::ModeFlag::Hosted);
        for (auto key : {"KeyZ", "KeyH", "KeyE", "KeyJ", "KeyI", "KeyA", "KeyN"}) {
            f.tap_key(key);
        }
        f.wait_for_page([&] { return f.app->view().candidates.has_value(); });
        f.tap_key("Digit1");
        f.wait_for_page([&] { return f.sink.events.size() == 1; });
        CjkComposer control(language == "zh-cn-pinyin" ? "chinese-pinyin-simplified"
                                                       : "chinese-pinyin-traditional");
        const auto rank = [&] {
            for (char k : std::string("shi")) {
                control.type(k);
            }
            return control.candidates();
        };
        control.set_table_context(f.sink.events.front());
        const auto contextual = rank();
        control.cancel();
        control.clear_table_context();
        const auto cold = rank();
        require(contextual != cold, "fixture distinguishes delivered from empty context");
        f.tap_key("KeyS", 2);
        f.app->cancel_pointer(leave == Leave::LastPointer ? 2 : 1, leave == Leave::OutsideClick);
        f.tap_key("KeyH", 2);
        f.tap_key("KeyI", 2);
        f.wait_for_page([&] { return f.app->view().candidates.has_value(); });
        const auto row = f.app->view().candidates;
        std::vector<std::string> actual;
        for (const auto& chip : row->chips) {
            actual.push_back(chip.text.substr(2));
        }
        require(actual == (leave == Leave::Transfer ? contextual : cold),
                "only a no-click transfer preserves the acknowledged typing context");
    }
}
void expanded_candidates(const std::string& language, bool scoped = false) {
    const bool resume = language == "zh-cn-pinyin";
    Fixture f(language, resume ? Fixture::ModeFlag::Hosted : Fixture::ModeFlag::Normal);
    if (scoped) {
        f.sink.app = AppIdentity{AppIdentity::Kind::Program, "notes-test"};
        f.app->tick(monotonic_seconds());
    }
    if (language == "zh-tw-zhuyin") {
        f.tap_key("KeyG");
        f.tap_key("Digit4");
    } else {
        f.tap_key("KeyS");
        f.tap_key("KeyH");
        f.tap_key("KeyI");
    }
    // No tick has polled the background worker yet, even for a fast lookup.
    const auto pending = f.app->view();
    require(!pending.candidates &&
                pending.conversion_label == (language == "zh-cn-pinyin" ? "转换中" : "轉換中"),
            "the pending row follows the typing script without exposing a selectable chip");
    f.pump();
    f.app->cancel_pointer(7, false); // The other hand left the panel.
    const auto compact = f.app->view();
    require(compact.conversion_label.empty(), "results retire the conversion indicator");
    require(compact.candidates && compact.candidates->chips.size() == 5 && !compact.candidates->list,
            "a short reading initially fits five choices");
    if (resume) {
        f.app->set_interaction_active(false);
        f.app->set_interaction_active(true);
        f.pump();
        require(f.app->view().candidates == compact.candidates,
                "the first page stays in place after a same-field pause");
    }
    auto toggle = [&] {
        const auto view = f.app->view();
        for (const auto& control : view.controls) {
            if (control.id == "ime-more") {
                const auto& b = control.bounds;
                f.app->down(1, b.x + b.width / 2, b.y + b.height / 2, monotonic_seconds());
                f.app->up(1, b.x + b.width / 2, b.y + b.height / 2);
                return;
            }
        }
        throw std::runtime_error("missing expand control for a five-chip reading");
    };
    toggle();
    const auto deadline = monotonic_seconds() + 10;
    while (monotonic_seconds() < deadline) {
        f.app->tick(monotonic_seconds());
        auto v = f.app->view();
        if (v.candidates && v.candidates->chips.size() > 5) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    const auto expanded = f.app->view();
    require(expanded.candidates && expanded.candidates->list && expanded.candidates->chips.size() > 5,
            "the open list exposes more choices");
    for (size_t i = 0; i < 5; ++i) {
        require(compact.candidates->chips[i].text == expanded.candidates->chips[i].text &&
                    compact.candidates->chips[i].bounds == expanded.candidates->chips[i].bounds,
                "expansion keeps the first five in place");
    }
    toggle();
    const auto closed = f.app->view();
    require(closed.candidates && closed.candidates->chips.size() == 5 && f.sink.events.empty(),
            "closing restores the first five without committing");
    toggle();
    const auto reopened = f.app->view();
    require(reopened.candidates && reopened.candidates->chips.size() > 5,
            "reopening the same menu reuses its extra candidates");
    const auto& chip = reopened.candidates->chips[5];
    require(chip.listed, "the sixth choice appears in the expanded list");
    handoff_pick(f, chip);
    if (language == "zh-tw-zhuyin") {
        f.tap_key("Enter");
    }
    f.pump();
    require(f.sink.events == std::vector<std::string>{chip.text},
            "a pointer pick beyond five delivers the exact displayed option");
    if (scoped) {
        auto first = [&](const char* program) {
            f.sink.app = AppIdentity{AppIdentity::Kind::Program, program};
            ++f.sink.window;
            ++f.sink.serial;
            f.app->tick(monotonic_seconds());
            f.tap_key("KeyS");
            f.tap_key("KeyH");
            f.tap_key("KeyI");
            f.pump();
            const auto view = f.app->view();
            require(view.candidates && !view.candidates->chips.empty(), "app has a settled menu");
            auto label = view.candidates->chips.front().text;
            f.tap_key("Escape");
            return label;
        };
        require(first("chat-test") == compact.candidates->chips.front().text,
                "a second application keeps its original default");
        require(first("notes-test") == "1 " + chip.text,
                "new window of the same program recalls the pick");
        return;
    }
    const bool zhuyin = language == "zh-tw-zhuyin";
    const auto* method = zhuyin                       ? "chinese-zhuyin"
                         : language == "zh-tw-pinyin" ? "chinese-pinyin-traditional"
                                                      : "chinese-pinyin-simplified";
    CjkComposer probe(method, f.directory.path / "chinese");
    for (char key : std::string(zhuyin ? "g4" : "shi")) {
        probe.type(key);
    }
    const auto learned = probe.candidates();
    require(learned.size() == 5 && learned.front() == chip.text,
            "a confirmed deep pick is learned without opening the menu again");
}
void shortcut_after_held_tap() {
    enum class Action { Keyboard, Shortcut, Macro, CancelMacro, MoveFocus };
    for (const std::string language : {"zh-cn-pinyin", "zh-tw-pinyin", "zh-tw-zhuyin"}) {
        const bool zhuyin = language == "zh-tw-zhuyin";
        for (bool digit : {true, false}) {
            if (!digit && zhuyin) {
                continue;
            }
            for (auto action : {Action::Keyboard, Action::Shortcut, Action::Macro, Action::CancelMacro,
                                Action::MoveFocus}) {
                if (digit && action == Action::CancelMacro) {
                    continue; // An immediate selection can already have delivered a macro pass.
                }
                Fixture f(language, Fixture::ModeFlag::Normal, true);
                if (zhuyin) {
                    for (auto key : {"KeyS", "KeyU", "Digit3"}) {
                        f.tap_key(key);
                    }
                } else if (digit) {
                    for (auto key : {"KeyS", "KeyH", "KeyI"}) {
                        f.tap_key(key);
                    }
                } else {
                    for (auto key : {"KeyN", "KeyI", "KeyH", "KeyA"}) {
                        f.tap_key(key);
                    }
                }
                f.wait_for_page([&] { return f.app->view().candidates.has_value(); });
                if (zhuyin) {
                    f.tap_key("Space");
                    f.wait_for_page(
                        [&] { return f.app->view().candidates->chips.front().text.starts_with("1 "); });
                }
                const auto choice =
                    digit ? f.app->view().candidates->chips.at(1).text.substr(2) : "你好";
                const auto [x, y] = f.key(digit ? "Digit2" : "KeyO");
                f.app->down(1, x, y, monotonic_seconds());
                require(f.app->pointer_pressed(1), "the earlier tap is still held");
                if (action == Action::Keyboard) {
                    f.tap_key("F5", 2);
                } else if (action == Action::CancelMacro) {
                    f.down(2);
                    f.app->cancel_pointer(0);
                } else if (action == Action::MoveFocus) {
                    f.down(0);
                    ++f.sink.serial;
                    f.up(0);
                } else {
                    f.tap(action == Action::Macro ? 2 : 0);
                }
                if (!digit || zhuyin) {
                    require(f.sink.events.empty(), "a new ranking keeps the shortcut deferred");
                }
                f.app->up(1, x, y);
                f.pump();
                require(!f.app->pointer_pressed(1) && !f.app->pointer_pressed(0),
                        "both hands have released their captures");
                if (action == Action::CancelMacro || action == Action::MoveFocus) {
                    require(f.sink.events.empty(), "a canceled or retargeted shortcut delivers nothing");
                    continue;
                }
                const auto code = std::to_string(action == Action::Macro ? KEY_F7 : KEY_F5);
                require(f.sink.events == std::vector<std::string>{choice, code + ":1", code + ":0"} &&
                            f.app->view().preedit.empty(),
                        "the complete choice precedes one balanced shortcut or macro");
            }
        }
        const auto pull = [&](bool overlap) {
            Fixture f(language, Fixture::ModeFlag::Normal, true);
            if (zhuyin) {
                f.tap_key("KeyG");
                f.tap_key("Digit4");
            } else {
                f.reading();
            }
            f.wait_for_page([&] { return f.app->view().candidates.has_value(); });
            const auto [x, y] = f.key("Digit2");
            f.app->down(1, x, y, monotonic_seconds());
            f.app->move(1, x, y + 175);
            if (overlap) {
                f.tap(0);
            }
            f.app->up(1, x, y + 175);
            if (!overlap) {
                f.tap(0);
            }
            f.pump();
            require(f.count(KEY_F5) == 1, "the pulled symbol is followed by a single shortcut");
            return f.sink.events;
        };
        require(pull(true) == pull(false), "finishing a held pull preserves its shifted symbol");
    }
}
void keys_wait_in_order() {
    Fixture f;
    f.reading();
    f.tap(0);
    require(f.sink.events.empty(), "shortcut release queues instead of settling Chinese synchronously");
    f.tap_key("KeyS");
    f.tap_key("Enter");
    f.pump();
    require(f.sink.events == std::vector<std::string>{"你好", std::to_string(KEY_F5) + ":1",
                                                      std::to_string(KEY_F5) + ":0", "s"},
            "Chinese commit, shortcut and later typing keep their input order");
}
void two_shortcuts_wait_in_order() {
    for (size_t second : {size_t(0), size_t(1)}) {
        Fixture f;
        f.reading();
        f.tap(0);
        f.tap(second);
        require(f.sink.events.empty(), "accepted shortcut releases remain deferred");
        f.pump();
        const int code = second ? KEY_F6 : KEY_F5;
        require(f.sink.events == std::vector<std::string>{"你好", std::to_string(KEY_F5) + ":1",
                                                          std::to_string(KEY_F5) + ":0",
                                                          std::to_string(code) + ":1",
                                                          std::to_string(code) + ":0"},
                "two accepted single-chord shortcuts both follow the text in FIFO order");
    }
}
void macros_keep_press_semantics() {
    {
        Fixture f;
        f.reading();
        f.tap(2);
        require(f.sink.events.empty(), "quick held-macro release does not wait");
        f.pump();
        require(f.count(KEY_F7) == 1, "a While held tap released before start executes only one pass");
    }
    {
        Fixture f;
        f.reading();
        f.tap(2);
        f.tap(2);
        f.pump();
        require(f.count(KEY_F7) == 1,
                "a second tap reholds the still-finishing pass without duplicating it");
    }
    {
        Fixture f;
        f.reading();
        f.tap(4);
        f.pump();
        require(f.count(KEY_F9) == 1,
                "an already-released single-chord held macro cannot prestart a second pass");
    }
    {
        Fixture f;
        f.reading();
        f.tap(3);
        f.tap(1);
        f.pump();
        require(f.count(KEY_F8) == 1 && f.count(KEY_F6) == 1,
                "a later button stops remaining deferred macro passes and acts in order");
    }
    {
        Fixture f;
        f.reading();
        f.tap(3);
        f.tap(3);
        f.pump();
        require(f.count(KEY_F8) == 1,
                "pressing a still-running Times macro again stops instead of restarting it");
    }
    {
        Fixture f;
        f.reading();
        f.down(2);
        f.app->cancel_pointer(0);
        f.pump();
        require(f.sink.events.empty(),
                "a canceled unstarted held macro sends neither text nor shortcut");
    }
}
void invalidation_and_immediate_path() {
    enum class End { Cancel, Hide, Window, Serial, Field, Private, Steam, Refuse, Drag };
    for (auto end : {End::Cancel, End::Hide, End::Window, End::Serial, End::Field, End::Private,
                     End::Steam, End::Refuse, End::Drag}) {
        Fixture f;
        f.reading();
        if (end == End::Drag) {
            f.down(0);
            f.app->move(0, 20, 500);
            f.app->up(0, 20, 500);
        } else {
            f.tap(0);
            if (end == End::Cancel) {
                f.app->cancel();
            } else if (end == End::Hide) {
                f.app->set_interaction_active(false);
            } else if (end == End::Window) {
                ++f.sink.window;
            } else if (end == End::Serial) {
                ++f.sink.serial;
            } else if (end == End::Field) {
                f.app->set_context("other");
            } else if (end == End::Private) {
                App::HostHints hints;
                hints.purpose = "password";
                f.app->set_context("field", hints);
            } else if (end == End::Steam) {
                f.sink.steam = true;
            } else if (end == End::Refuse) {
                f.sink.accept = false;
            }
        }
        f.pump();
        require(f.sink.events.empty(), "invalidated or refused deferred shortcut sends nothing");
    }
    Fixture immediate;
    immediate.tap(0);
    require(immediate.count(KEY_F5) == 1,
            "without pending composition a shortcut still acts immediately");
}
// The earlier hand's release-to-type tap can start ranking only after
// down() has checked whether the later hand must wait.
struct TwoHandFixture {
    enum class Field { Text, Terminal, Editor };
    Directory directory;
    Sink sink;
    std::unique_ptr<App> app;
    explicit TwoHandFixture(const std::string& language, Field field = Field::Text) {
        Settings settings;
        settings.active = {"en-us-full", language, "graphite"};
        settings.key_flicks = true;
        settings.swipe_typing = false;
        settings.dictation = "server";
        settings.dictation_server = "127.0.0.1:1";
        save_settings(directory.path, settings);
        Options options;
        options.config_dir = directory.path;
        options.mode = Mode::Vr;
        options.input = InputBackend::Ei;
        options.start_enabled = true;
        options.target_language = "en-us";
        options.background_chinese = true;
        app = std::make_unique<App>(options, sink);
        App::HostHints hints;
        if (field == Field::Terminal) {
            hints.purpose = "terminal";
        }
        app->set_context("field", hints);
        app->tick(monotonic_seconds());
        require(app->selection().language == language && app->view().key_flick_hints,
                "the overlap fixture uses Chinese with release-to-type taps");
        if (field == Field::Editor) {
            app->show_dictation();
            require(app->dictation_open(), "the overlap fixture opens the local editor");
            tap("Escape"); // Retire show_dictation()'s sample reading.
            settle();
        }
    }
    std::pair<double, double> key(const std::string& action) const {
        const auto view = app->view();
        for (const auto& key : view.layout->keys) {
            if (key.action == action) {
                const auto r = panel_rect(view, key.bounds);
                return {r.x + r.width / 2, r.y + r.height / 2};
            }
        }
        throw std::runtime_error("missing overlap fixture key");
    }
    void tap(const std::string& action, unsigned pointer = 1) {
        const auto [x, y] = key(action);
        app->down(pointer, x, y, monotonic_seconds());
        app->up(pointer, x, y);
    }
    template <class Ready> void wait(Ready ready) {
        const auto deadline = monotonic_seconds() + 15;
        while (monotonic_seconds() < deadline) {
            app->tick(monotonic_seconds());
            if (ready()) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        throw std::runtime_error("overlapping presses did not settle");
    }
    void settle() {
        wait([&] {
            const auto v = composition();
            return v.conversion_label.empty() && (v.preedit.empty() || v.candidates);
        });
    }
    PanelView composition() const {
        auto v = app->view();
        if (v.dictation) {
            const auto& d = *v.dictation;
            v.preedit = d.text.substr(d.preedit_begin, d.preedit_end - d.preedit_begin);
            v.preedit_active_begin = d.active_begin;
            v.preedit_active_end = d.active_end;
        }
        return v;
    }
    void prefix() {
        for (const auto* key : {"KeyN", "KeyI", "KeyH", "KeyA"}) {
            tap(key);
        }
        settle();
        require(!composition().preedit.empty() && sink.events.empty(),
                "the first four letters settle before either hand presses");
    }
};
struct TwoHandResult {
    bool operator==(const TwoHandResult&) const = default;
    std::string preedit, editor;
    std::size_t begin{}, end{};
    std::optional<std::size_t> cursor;
    std::vector<std::pair<std::string, bool>> candidates;
    std::vector<std::string> delivered;
};
enum class TwoHandOrder { Sequential, LetterFirst, CommandFirst };
TwoHandResult two_hand_command(const std::string& language, TwoHandFixture::Field field,
                               const std::string& command, TwoHandOrder order) {
    TwoHandFixture f(language, field);
    f.prefix();
    const auto [ox, oy] = f.key("KeyO");
    const auto [cx, cy] = f.key(command);
    const auto before = f.composition().preedit;
    f.app->down(1, ox, oy, monotonic_seconds());
    require(f.composition().preedit == before, "a held letter has not typed yet");
    if (order == TwoHandOrder::Sequential) {
        f.app->up(1, ox, oy);
    }
    f.app->down(2, cx, cy, monotonic_seconds());
    // No tick can publish the new row yet, even if the worker is fast. In
    // particular Space must not synchronously settle it inside down().
    require(f.sink.attempts == 0 && !f.composition().preedit.empty() &&
                f.composition().preedit != before,
            "the command returns with the flushed letter still awaiting publication");
    if (order == TwoHandOrder::LetterFirst) {
        f.app->up(1, ox, oy);
    }
    f.app->up(2, cx, cy);
    if (order == TwoHandOrder::CommandFirst) {
        f.app->up(1, ox, oy);
    }
    require(f.sink.attempts == 0 && !f.composition().preedit.empty() &&
                f.composition().preedit != before,
            "releasing either hand also leaves the ranked command deferred");
    f.settle();
    const auto v = f.composition();
    require(!f.app->pointer_pressed(1) && !f.app->pointer_pressed(2),
            "both replayed releases retire their original pointer ownership");
    if (command == "Home" || command == "End" || command == "ArrowLeft" || command == "ArrowRight") {
        require(v.preedit == "你好" && v.preedit_active_begin < v.preedit_active_end,
                "an overlapping navigation key enters correction on the complete reading");
    } else if (command == "Space" || command == "Digit2") {
        require(v.preedit.empty(), "an overlapping acceptance key consumes the complete reading");
        require(field == TwoHandFixture::Field::Editor ? f.sink.events.empty()
                                                       : f.sink.events.size() == 1,
                "the accepted conversion uses exactly its original delivery route");
    }
    TwoHandResult result{v.preedit,
                         v.dictation ? v.dictation->text : "",
                         v.preedit_active_begin,
                         v.preedit_active_end,
                         v.preedit_cursor,
                         {},
                         f.sink.events};
    if (v.candidates) {
        for (const auto& chip : v.candidates->chips) {
            result.candidates.emplace_back(chip.text, chip.selected);
        }
    }
    return result;
}
void dictation_key_identity() {
    enum class Release { OverSend, OverLetter, Cancelled, Pending, Queued, Selected };
    for (const auto* language : {"zh-cn-pinyin", "zh-tw-pinyin"}) {
        for (auto release : {Release::OverSend, Release::OverLetter, Release::Cancelled,
                             Release::Pending, Release::Queued, Release::Selected}) {
            TwoHandFixture f(language, TwoHandFixture::Field::Editor);
            const bool selecting = release == Release::Pending || release == Release::Queued ||
                                   release == Release::Selected;
            if (selecting) {
                for (auto code : {"KeyS", "KeyH", "KeyI"}) {
                    f.tap(code);
                }
                f.settle();
            }
            const auto [x, y] = f.key("mic");
            const auto [tx, ty] = f.key(release == Release::OverLetter ? "KeyA" : "send");
            if (release != Release::Queued) {
                f.app->down(2, x, y, monotonic_seconds());
                require(f.app->pointer_pressed(2), "the original mic press is enabled");
            }
            if (selecting) {
                f.tap("Equal");
                f.tap("Digit2");
                if (release == Release::Queued) {
                    f.app->down(2, x, y, monotonic_seconds());
                } else if (release == Release::Selected) {
                    f.wait([&] { return f.composition().preedit.empty(); });
                }
            }
            f.app->move(2, tx, ty);
            if (release == Release::Cancelled) {
                f.app->cancel_pointer(2);
            }
            f.app->up(2, tx, ty);
            f.wait([&] { return f.composition().preedit.empty(); });
            f.app->tick(monotonic_seconds());
            const auto view = f.app->view();
            require(!f.app->pointer_pressed(2) && f.sink.events.empty() && view.dictation &&
                        !view.dictation->sending && !view.dictation->text.empty(),
                    "dragging across dictation keys never dispatches Send");
            f.tap("send", 2);
            f.wait([&] { return !f.app->dictation_open(); });
            require(!f.sink.events.empty(), "a new matching press can still send the draft");
        }
    }
}
void send_focus() {
    enum class Change { Window, Activation, Queued, Field, AfterRelease };
    for (const auto* language : {"zh-cn-pinyin", "zh-tw-pinyin"}) {
        for (auto change :
             {Change::Window, Change::Activation, Change::Queued, Change::Field, Change::AfterRelease}) {
            TwoHandFixture f(language, TwoHandFixture::Field::Editor);
            for (auto code : {"KeyS", "KeyH", "KeyI"}) {
                f.tap(code);
            }
            f.settle();
            const auto [x, y] = f.key("send");
            if (change != Change::Queued) {
                f.app->down(2, x, y, monotonic_seconds());
                require(f.app->pointer_pressed(2), "Send initially owns the pointer");
            }
            f.tap("Equal");
            f.tap("Digit2");
            if (change == Change::Queued) {
                f.app->down(2, x, y, monotonic_seconds());
                require(!f.app->pointer_pressed(2), "Send is still queued behind the selection");
            }
            if (change == Change::Window) {
                ++f.sink.window;
            } else if (change == Change::Activation || change == Change::Queued) {
                ++f.sink.serial;
            }
            f.wait([&] { return f.composition().preedit.empty(); });
            const auto draft = f.app->view().dictation->text;
            if (change == Change::Field) {
                f.app->set_context("replacement-field");
            }
            f.app->up(2, x, y);
            if (change == Change::AfterRelease) {
                ++f.sink.serial;
            }
            for (int i = 0; i < 4; ++i) {
                f.app->tick(monotonic_seconds());
            }
            const auto view = f.app->view();
            require(!f.app->pointer_pressed(2) && f.sink.events.empty() && view.dictation &&
                        !view.dictation->sending && view.dictation->text == draft,
                    "an old Send cannot follow a focus change or erase the draft");
            f.tap("send", 2);
            f.wait([&] { return !f.app->dictation_open(); });
            require(!f.sink.events.empty(), "a fresh Send uses the new destination");
        }
    }
}
void send_during_typing() {
    enum class Input { First, Final, Pull, Cancel };
    for (const std::string language : {"zh-cn-pinyin", "zh-tw-pinyin", "zh-tw-zhuyin"}) {
        const bool zhuyin = language == "zh-tw-zhuyin";
        for (auto input : {Input::First, Input::Final, Input::Pull, Input::Cancel}) {
            std::string draft;
            std::vector<std::string> delivered;
            for (bool send_first : {false, true}) {
                TwoHandFixture f(language, TwoHandFixture::Field::Editor);
                const auto original = f.app->view().dictation->text;
                if (input == Input::Final) {
                    if (zhuyin) {
                        for (auto key : {"KeyS", "KeyU", "Digit3", "KeyC", "KeyL"}) {
                            f.tap(key);
                        }
                        f.settle();
                    } else {
                        f.prefix();
                    }
                }
                const auto [sx, sy] = f.key("send");
                const auto* code = input == Input::Pull    ? "Digit2"
                                   : input == Input::Final ? (zhuyin ? "Digit3" : "KeyO")
                                                           : (zhuyin ? "KeyS" : "KeyA");
                const auto [x, y] = f.key(code);
                f.app->down(2, sx, sy, monotonic_seconds());
                f.app->down(1, x, y, monotonic_seconds());
                require(f.app->pointer_pressed(1) && f.app->pointer_pressed(2), "both gestures started");
                const auto end = y + (input == Input::Pull ? 175 : 0);
                f.app->move(1, x, end);
                if (send_first) {
                    f.app->up(2, sx, sy);
                    f.app->tick(monotonic_seconds());
                    require(!f.app->pointer_pressed(2) && f.app->pointer_pressed(1) &&
                                !f.app->view().dictation->sending && f.sink.events.empty(),
                            "a stale Send leaves the other hand in control of its character");
                }
                if (input == Input::Cancel) {
                    f.app->cancel_pointer(1);
                } else {
                    f.app->up(1, x, end);
                }
                if (zhuyin && input == Input::First) {
                    f.app->tick(monotonic_seconds()); // An open syllable has no candidate yet.
                } else {
                    f.settle();
                }
                const auto text = f.app->view().dictation->text;
                require(!f.app->pointer_pressed(1) && f.sink.events.empty() &&
                            (input == Input::Cancel ? text == original : text != original),
                        "the editor keeps the gesture result until a confirmed Send");
                if (send_first) {
                    require(text == draft, "release order preserves the entire draft");
                    f.tap("send", 2);
                } else {
                    draft = text;
                    f.app->up(2, sx, sy);
                }
                f.wait([&] { return !f.app->dictation_open(); });
                require(!f.sink.events.empty() && !f.app->pointer_pressed(2),
                        "confirmed Send completed");
                if (send_first) {
                    require(f.sink.events == delivered, "fresh Send includes the same complete text");
                } else {
                    delivered = f.sink.events;
                }
            }
        }
    }
}
void check_editor_delivery(TwoHandFixture& f, const std::string& expected) {
    f.wait([&] { return !f.app->dictation_open(); });
    std::vector<std::string> delivery;
    for (const auto& piece : send_pieces(expected, true)) {
        if (piece.kind == SendPiece::Kind::Break) {
            for (int code : {KEY_LEFTSHIFT, KEY_ENTER, -KEY_ENTER, -KEY_LEFTSHIFT}) {
                delivery.push_back(std::to_string(std::abs(code)) + (code > 0 ? ":1" : ":0"));
            }
        } else {
            delivery.push_back(piece.text);
        }
    }
    require(f.sink.events == delivery && !f.app->pointer_pressed(1) && !f.app->pointer_pressed(2),
            "only a confirmed Send delivers the corrected editor");
}
void symbols_during_candidate_press() {
    enum class Gesture { Phonetic, ShiftFirst, ShiftAfter, Pull };
    for (const std::string language : {"zh-cn-pinyin", "zh-tw-pinyin", "zh-tw-zhuyin"}) {
        const bool zh = language == "zh-tw-zhuyin";
        for (bool pull : {false, true}) {
            Fixture f(language, Fixture::ModeFlag::Normal, pull);
            App::HostHints terminal;
            terminal.purpose = "terminal";
            f.app->set_context("field", terminal); // Both orders see identical learning.
            const auto type = [&](const std::string& code, Gesture gesture, bool overlap) {
                f.app->cancel(true);
                f.app->tick(monotonic_seconds());
                f.sink.events.clear();
                if (zh) {
                    f.tap_key("KeyG");
                    f.tap_key("Digit4");
                } else {
                    for (auto key : {"KeyS", "KeyH", "KeyI"}) {
                        f.tap_key(key);
                    }
                }
                f.wait_for_page([&] { return f.app->view().candidates.has_value(); });
                if (zh) {
                    f.tap_key("ArrowDown");
                    f.app->tick(monotonic_seconds());
                }
                if (gesture == Gesture::ShiftFirst) {
                    f.tap_key("ShiftLeft", 2);
                }
                const auto chip = f.app->view().candidates->chips.at(1);
                require(chip.text.starts_with("2 "), "the numbered chooser is visible");
                const auto choice = chip.text.substr(2);
                const auto x = chip.bounds.x + chip.bounds.width / 2;
                const auto y = chip.bounds.y + chip.bounds.height / 2;
                f.app->down(1, x, y, monotonic_seconds());
                if (!overlap) {
                    f.app->up(1, x, y);
                    f.wait_for_page([&] { return !zh || f.app->view().preedit == choice; });
                }
                if (gesture == Gesture::ShiftAfter) {
                    f.tap_key("ShiftLeft", 2);
                }
                const auto [kx, ky] = f.key(code);
                const auto end = ky + (gesture == Gesture::Pull ? 175 : 0);
                f.app->down(2, kx, ky, monotonic_seconds());
                f.app->move(2, kx, end);
                f.app->up(2, kx, end);
                if (overlap) {
                    require(f.sink.events.empty() && f.app->pointer_pressed(1),
                            "a shifted or phonetic key cannot overtake the pressed candidate");
                    f.app->up(1, x, y);
                }
                f.wait_for_page([&] {
                    const auto view = f.app->view();
                    return f.sink.events.size() >= 2 ||
                           (zh && view.preedit.starts_with(choice) && view.preedit != choice);
                });
                const auto view = f.app->view();
                require(view.keyboard->modifiers().empty() && !f.app->pointer_pressed(1) &&
                            !f.app->pointer_pressed(2),
                        "both pointers and Shift are released");
                require(f.sink.events.empty() || f.sink.events.front() == choice,
                        "the symbol follows the intended conversion");
                return std::pair{f.sink.events, view.preedit};
            };
            const auto compare = [&](const std::string& code, Gesture gesture) {
                const auto sequential = type(code, gesture, false);
                require(type(code, gesture, true) == sequential,
                        "overlapping input preserves the sequential symbol and reading");
            };
            if (zh) {
                for (auto code : {"Digit6", "Digit7", "Digit8", "Digit9", "Digit0"}) {
                    compare(code, Gesture::Phonetic);
                }
            }
            for (auto code : {"Digit1", "Minus"}) {
                compare(code, Gesture::ShiftFirst);
                compare(code, Gesture::ShiftAfter);
                if (pull) {
                    compare(code, Gesture::Pull);
                }
            }
        }
    }
}
void commands_during_candidate_press() {
    enum class End { Pick, Drag, Cancel, Focus, CancelMacro, ReleaseBarLast };
    for (const std::string language : {"zh-cn-pinyin", "zh-tw-pinyin", "zh-tw-zhuyin"}) {
        const bool zhuyin = language == "zh-tw-zhuyin";
        Fixture f(language, Fixture::ModeFlag::Normal, true);
        const auto begin = [&](bool gap = false) {
            f.app->cancel(true);
            f.sink.events.clear();
            if (zhuyin) {
                f.tap_key("KeyG");
                f.tap_key("Digit4");
            } else {
                for (auto code : {"KeyS", "KeyH", "KeyI"}) {
                    f.tap_key(code);
                }
            }
            f.wait_for_page([&] { return f.app->view().candidates.has_value(); });
            const auto row = f.app->view().candidates;
            const auto& first = row->chips.front().bounds;
            const auto& chip = row->chips.at(1);
            const auto x = gap ? (first.x + first.width + chip.bounds.x) / 2
                               : chip.bounds.x + chip.bounds.width / 2;
            const auto y = chip.bounds.y + chip.bounds.height / 2;
            f.app->down(1, x, y, monotonic_seconds());
            require(f.app->pointer_pressed(1), "candidate press is active");
            return std::tuple{x, y, chip.text.substr(zhuyin ? 0 : 2)};
        };
        for (const std::string command : {"KeyA", "Tab", "Bar", "Digit2"}) {
            if (zhuyin && command == "Digit2") {
                continue;
            }
            const auto [x, y, choice] = begin(true);
            const auto before = f.app->view().preedit;
            if (command == "Bar") {
                f.tap(0);
            } else {
                f.tap_key(command, 2);
            }
            f.app->up(1, x, y);
            f.pump();
            if (command == "KeyA") {
                require(f.app->view().preedit != before && f.sink.events.empty(),
                        "a pointer in a gap does not swallow the next letter");
            } else if (command == "Digit2") {
                require(f.sink.events == std::vector<std::string>{choice},
                        "a gap is not a competing numbered choice");
            } else {
                require(f.count(command == "Bar" ? KEY_F5 : KEY_TAB) == 1,
                        "a gap cannot block an unrelated command");
            }
        }
        for (int command : {0, 2, 3, -1, -2}) {
            const auto [x, y, choice] = begin();
            if (command >= 0) {
                f.tap(command);
            } else {
                f.tap_key(command == -1 ? "F5" : "Tab", 2);
            }
            f.app->tick(monotonic_seconds());
            require(f.sink.events.empty() && f.app->pointer_pressed(1),
                    "the command cannot commit before candidate release");
            f.app->up(1, x, y);
            const auto key = std::to_string(command == 2    ? KEY_F7
                                            : command == 3  ? KEY_F8
                                            : command == -2 ? KEY_TAB
                                                            : KEY_F5);
            std::vector<std::string> expected{choice};
            for (int i = 0; i < (command == 3 ? 3 : 1); ++i) {
                expected.push_back(key + ":1");
                expected.push_back(key + ":0");
            }
            f.wait_for_page([&] { return f.sink.events.size() >= expected.size(); });
            f.pump();
            require(f.sink.events == expected && f.app->view().preedit.empty() &&
                        !f.app->pointer_pressed(0) && !f.app->pointer_pressed(2),
                    "only the selected conversion precedes the balanced command");
        }
        for (auto end :
             {End::Pick, End::Drag, End::Cancel, End::Focus, End::CancelMacro, End::ReleaseBarLast}) {
            const auto [x, y, choice] = begin();
            if (end == End::CancelMacro) {
                f.down(2);
                f.app->cancel_pointer(0);
            } else if (end == End::ReleaseBarLast) {
                f.down(0);
            } else if (end == End::Pick) {
                const auto view = f.app->view();
                const auto k =
                    std::find_if(view.layout->keys.begin(), view.layout->keys.end(),
                                 [](const Key& key) { return key.action_kind == ActionKind::Emoji; });
                require(k != view.layout->keys.end(), "Emoji key available");
                const auto area = panel_rect(view, k->bounds);
                f.app->down(2, area.x + 2, area.y + 2, monotonic_seconds());
                f.app->up(2, area.x + 2, area.y + 2);
                require(!f.app->emoji_open(), "an overlapping Emoji tap is retired");
            } else {
                f.tap(0);
                f.tap_key("Tab", 2);
            }
            require(f.sink.events.empty(), "the candidate still owns the reading");
            if (end == End::Focus) {
                ++f.sink.serial;
            }
            if (end == End::Cancel || end == End::ReleaseBarLast) {
                f.app->cancel_pointer(1);
            } else if (end == End::Drag) {
                f.app->move(1, x + 60, y);
                f.app->up(1, x + 60, y);
            } else {
                f.app->up(1, x, y);
            }
            if (end == End::ReleaseBarLast) {
                f.up(0);
            }
            f.pump();
            const bool picked = end == End::Pick || end == End::CancelMacro;
            if (picked && zhuyin) {
                require(f.sink.events.empty() && f.app->view().preedit == choice,
                        "the Zhuyin selection stays editable");
                f.tap_key("Enter");
            }
            require(picked ? f.sink.events == std::vector<std::string>{choice} : f.sink.events.empty(),
                    "a canceled action or gesture cannot authorize a default commit");
            require(!f.app->pointer_pressed(1), "the original chip is released");
        }

        for (const auto* edit : {"Backspace", "Escape"}) {
            const auto [x, y, choice] = begin();
            f.tap(0);
            f.tap_key(edit, 2);
            f.app->up(1, x, y);
            f.app->tick(monotonic_seconds());
            require(f.sink.events.empty() && !f.app->pointer_pressed(1),
                    "editing the reading cancels the waiting shortcut without forwarding the edit");
        }
        if (!zhuyin) {
            const auto [x, y, choice] = begin();
            f.tap_key("Digit1", 2);
            f.app->up(1, x, y);
            f.pump();
            require(f.sink.events == std::vector<std::string>{choice},
                    "a competing selection cannot turn into a literal digit");
        }
        if (language == "zh-tw-pinyin") {
            const auto [x, y, choice] = begin();
            f.sink.app = AppIdentity{AppIdentity::Kind::Program, "new-app"};
            f.tap(0);
            f.app->up(1, x, y);
            f.pump();
            require(f.sink.events.empty() && !f.app->view().preedit.empty(),
                    "a shortcut cannot commit from a row replaced on that very press");
        }

        TwoHandFixture editor(language, TwoHandFixture::Field::Editor);
        if (zhuyin) {
            editor.tap("KeyG");
            editor.tap("Digit4");
        } else {
            for (auto code : {"KeyS", "KeyH", "KeyI"}) {
                editor.tap(code);
            }
        }
        editor.settle();
        const auto v = editor.app->view();
        const auto& d = *v.dictation;
        const auto& chip = v.candidates->chips.at(1);
        const auto x = chip.bounds.x + chip.bounds.width / 2;
        const auto y = chip.bounds.y + chip.bounds.height / 2;
        const auto area = editor_text_area(v);
        editor.app->down(1, x, y, monotonic_seconds());
        editor.app->down(2, area.x + 15, area.y + 12, monotonic_seconds());
        editor.app->up(2, area.x + 15, area.y + 12);
        const auto during = *editor.app->view().dictation;
        require(during.text == d.text && during.cursor == d.cursor && editor.app->pointer_pressed(1),
                "an older caret gesture cannot move or commit the held candidate");
        editor.app->up(1, x, y);
        editor.settle();
        const auto expected = d.text.substr(0, d.preedit_begin) + chip.text.substr(zhuyin ? 0 : 2) +
                              d.text.substr(d.preedit_end);
        require(editor.sink.events.empty() && editor.app->view().dictation->text == expected,
                "the picked text stays at the original position");
    }
}
void send_during_candidate_press() {
    enum class Release { ChipFirst, SendFirst, CancelChip, DragOff };
    for (const std::string language : {"zh-cn-pinyin", "zh-tw-pinyin", "zh-tw-zhuyin"}) {
        const bool zhuyin = language == "zh-tw-zhuyin";
        for (bool press_send_first : {false, true}) {
            for (auto release :
                 {Release::ChipFirst, Release::SendFirst, Release::CancelChip, Release::DragOff}) {
                TwoHandFixture f(language, TwoHandFixture::Field::Editor);
                if (zhuyin) {
                    f.tap("KeyG");
                    f.tap("Digit4");
                } else {
                    for (auto key : {"KeyS", "KeyH", "KeyI"}) {
                        f.tap(key);
                    }
                }
                f.settle();
                const auto before = f.app->view();
                const auto& d = *before.dictation;
                const auto& chip = before.candidates->chips.at(1);
                const auto expected = d.text.substr(0, d.preedit_begin) +
                                      chip.text.substr(zhuyin ? 0 : 2) + d.text.substr(d.preedit_end);
                const auto x = chip.bounds.x + chip.bounds.width / 2;
                const auto y = chip.bounds.y + chip.bounds.height / 2;
                const auto [sx, sy] = f.key("send");
                const auto press_send = [&] { f.app->down(2, sx, sy, monotonic_seconds()); };
                const auto press_chip = [&] { f.app->down(1, x, y, monotonic_seconds()); };
                if (press_send_first) {
                    press_send();
                    press_chip();
                } else {
                    press_chip();
                    press_send();
                }
                require(f.app->pointer_pressed(1) && f.app->pointer_pressed(2), "both holds are live");
                if (release != Release::ChipFirst) {
                    f.app->up(2, sx, sy);
                    f.app->tick(monotonic_seconds());
                    const auto held = f.app->view();
                    require(f.app->pointer_pressed(1) && !f.app->pointer_pressed(2) &&
                                f.sink.events.empty() && held.dictation && !held.dictation->sending &&
                                held.dictation->text == d.text,
                            "release of Send leaves the chip and draft alone");
                }
                if (release == Release::CancelChip || release == Release::DragOff) {
                    if (release == Release::CancelChip) {
                        f.app->cancel_pointer(1);
                    } else {
                        f.app->move(1, x, y + 100);
                        f.app->up(1, x, y + 100);
                    }
                    f.app->tick(monotonic_seconds());
                    require(!f.app->pointer_pressed(1) && f.sink.events.empty() &&
                                f.app->view().dictation->text == d.text,
                            "abandoning the chip keeps the original reading");
                    press_chip();
                }
                f.app->up(1, x, y);
                f.settle();
                if (release != Release::ChipFirst) {
                    require(f.sink.events.empty(), "the retired Send does not resume after a pick");
                    press_send();
                }
                f.app->up(2, sx, sy);
                check_editor_delivery(f, expected);
            }
        }
    }
}
void send_during_handoff() {
    enum class Press { Queued, Moved, LateCancel, Active, Released, Letter };
    for (bool traditional : {false, true}) {
        CjkComposer control(traditional ? "chinese-pinyin-traditional" : "chinese-pinyin-simplified");
        for (const char k : std::string("shi")) {
            control.type(k);
        }
        control.page_pinyin(1);
        const auto seventh = control.candidates().at(1);
        for (bool drag : {false, true}) {
            for (auto press : {Press::Queued, Press::Moved, Press::LateCancel, Press::Active,
                               Press::Released, Press::Letter}) {
                TwoHandFixture f(traditional ? "zh-tw-pinyin" : "zh-cn-pinyin",
                                 TwoHandFixture::Field::Editor);
                for (auto code : {"KeyS", "KeyH", "KeyI"}) {
                    f.tap(code);
                }
                f.settle();
                const auto d = *f.app->view().dictation;
                const auto expected =
                    d.text.substr(0, d.preedit_begin) + seventh + d.text.substr(d.preedit_end);
                f.tap("Equal");
                f.tap("Digit2");
                const auto [x, y] = f.key(press == Press::Letter ? "KeyA" : "send");
                require(f.app->down(2, x, y, monotonic_seconds()), "press waits behind page selection");
                if (press == Press::Moved) {
                    f.app->move(2, x + 1, y);
                } else if (press == Press::Active) {
                    f.wait([&] { return f.app->pointer_pressed(2); });
                } else if (press == Press::Released) {
                    f.app->up(2, x, y);
                }
                if (drag) {
                    f.app->set_dragging(true);
                    f.app->set_dragging(false);
                } else {
                    f.app->release_input(false);
                }
                if (press == Press::LateCancel) {
                    f.app->cancel_pointer(2);
                }
                if (press == Press::Released) {
                    check_editor_delivery(f, expected);
                    continue;
                }
                f.wait([&] { return f.composition().preedit == (press == Press::Letter ? "a" : ""); });
                f.app->tick(monotonic_seconds());
                require(!f.app->pointer_pressed(2) && f.sink.events.empty() && f.app->dictation_open() &&
                            !f.app->view().dictation->sending,
                        "a pointer transition cannot authorize a held Send");
                if (press == Press::Letter) {
                    f.tap("Escape");
                }
                require(f.app->view().dictation->text == expected, "the queued candidate survived");
                f.tap("send", 2);
                check_editor_delivery(f, expected);
            }
        }
    }
}
void disabled_send() {
    for (const std::string language : {"zh-cn-pinyin", "zh-tw-pinyin", "zh-tw-zhuyin"}) {
        TwoHandFixture f(language, TwoHandFixture::Field::Editor);
        const auto sample = *f.app->view().dictation;
        for (size_t i = 0; i < sample.text.size(); ++i) {
            f.tap(i < sample.cursor ? "Backspace" : "Delete");
        }
        const auto disabled = [&] { return f.app->view().disabled_keys.contains("Dictation-send"); };
        require(disabled() && f.app->view().dictation->text.empty(), "Send starts disabled");
        const auto [x, y] = f.key("send");
        const auto choose = [&] {
            if (language == "zh-tw-zhuyin") {
                for (auto key : {"KeyG", "Digit4", "Space", "Digit2", "Enter"}) {
                    f.tap(key);
                }
            } else {
                for (auto key : {"KeyS", "KeyH", "KeyI", "Digit2"}) {
                    f.tap(key);
                }
            }
        };
        choose();
        require(disabled() && !f.app->down(2, x, y, monotonic_seconds()) && !f.app->pointer_pressed(2),
                "a disabled key cannot be captured while the choice waits");
        require(!f.app->up(2, x, y), "no queued release follows a disabled press");
        f.wait([&] { return !disabled() && f.composition().preedit.empty(); });
        f.app->tick(monotonic_seconds());
        const auto draft = *f.app->view().dictation;
        require(!draft.text.empty() && !draft.sending && f.sink.events.empty(),
                "the new choice remains in the editor until another press");

        require(f.app->down(2, x, y, monotonic_seconds()), "a new press starts while enabled");
        f.tap("Backspace");
        require(disabled(), "removing the only character disables Send again");
        f.app->up(2, x, y);
        require(!f.app->pointer_pressed(2) && f.app->dictation_open() && f.sink.events.empty(),
                "Send must still be enabled on release");
        choose();
        f.wait([&] { return !disabled() && f.composition().preedit.empty(); });
        f.tap("send", 2);
        check_editor_delivery(f, draft.text);
    }
}
void fill_editor(TwoHandFixture& f, size_t length) {
    // Fill in the middle with copies of the sample's ASCII text. Thousands of
    // single presses would lay out the growing document for every character.
    f.tap("ShiftLeft");
    f.tap("Home");
    const auto selected = *f.app->view().dictation;
    const auto block = selected.selection_end - selected.selection_begin;
    require(block > 0, "the sample has a prefix to copy");
    f.tap("copy");
    f.tap("ArrowRight");
    for (auto size = selected.text.size(); size + block <= length; size += block) {
        f.tap("paste");
    }
    const auto [x, y] = f.key("Space");
    for (size_t i = f.app->view().dictation->text.size(); i < length; ++i) {
        f.app->down(1, x, y, monotonic_seconds());
        f.app->up(1, x, y);
    }
    require(f.app->view().dictation->text.size() == length, "draft has the intended character budget");
}
void compose_greeting(TwoHandFixture& f) {
    if (f.app->selection().language == "zh-tw-zhuyin") {
        for (auto key : {"KeyS", "KeyU", "Digit3", "KeyC", "KeyL", "Digit3"}) {
            f.tap(key);
        }
    } else {
        for (auto key : {"KeyN", "KeyI", "KeyH", "KeyA", "KeyO"}) {
            f.tap(key);
        }
    }
    f.settle();
    require(!f.composition().preedit.empty(), "the two-character phrase is open");
}
void edit_at_limit() {
    enum class Action { Place, Select, Paste };
    for (const std::string language : {"zh-cn-pinyin", "zh-tw-pinyin", "zh-tw-zhuyin"}) {
        for (auto action : {Action::Place, Action::Select, Action::Paste}) {
            for (size_t room : {1, 2, 3}) {
                if (room == 3 && action != Action::Paste) {
                    continue;
                }
                TwoHandFixture f(language, TwoHandFixture::Field::Editor);
                fill_editor(f, DictationEditor::typing_limit - room);
                std::string copied;
                if (action == Action::Paste) {
                    // Copy uses only the local editor's own one-character buffer.
                    f.tap("ShiftLeft");
                    f.tap("ArrowLeft");
                    const auto selected = *f.app->view().dictation;
                    copied = selected.text.substr(selected.selection_begin,
                                                  selected.selection_end - selected.selection_begin);
                    f.tap("copy");
                    f.tap("ArrowRight");
                    require(copied.size() == 1 &&
                                !f.app->view().disabled_keys.contains("Dictation-paste"),
                            "one editor character available to paste");
                }
                const auto original = *f.app->view().dictation;
                compose_greeting(f);
                const auto before = *f.app->view().dictation;
                if (action == Action::Paste) {
                    f.tap("paste");
                } else {
                    if (action == Action::Select) {
                        f.tap("ShiftLeft");
                    }
                    const auto area = editor_text_area(f.app->view());
                    f.app->down(2, area.x + 15, area.y + 12, monotonic_seconds());
                    f.app->up(2, area.x + 15, area.y + 12);
                }
                f.app->tick(monotonic_seconds());
                const auto after = *f.app->view().dictation;
                auto expected = original.text;
                if (room == 1) {
                    require(after.text == before.text && after.cursor == before.cursor &&
                                after.preedit_begin == before.preedit_begin &&
                                after.selection_begin == before.selection_begin &&
                                after.selection_end == before.selection_end &&
                                !f.app->view().status.empty(),
                            "refused insertion keeps text, selection and original caret");
                    const bool zh = language == "zh-tw-zhuyin";
                    for (int i = 0; i < (zh ? 1 : 3); ++i) {
                        f.tap("Backspace");
                    }
                    f.settle();
                    f.tap(zh ? "Enter" : "Space");
                    f.settle();
                    expected.insert(original.cursor, "你");
                } else {
                    expected.insert(original.cursor, "你好" + (room == 3 ? copied : std::string{}));
                    if (action != Action::Paste) {
                        require(after.cursor < original.cursor &&
                                    (after.selection_begin != after.selection_end) ==
                                        (action == Action::Select),
                                "successful insertion permits the requested caret action");
                    }
                }
                require(f.sink.events.empty() && f.app->view().dictation->text == expected &&
                            f.composition().preedit.empty(),
                        "only fitting text lands at the original insertion point");
            }
        }
    }
}
void send_at_limit() {
    enum class Room { Short, Exact, Replace };
    for (const std::string language : {"zh-cn-pinyin", "zh-tw-pinyin", "zh-tw-zhuyin"}) {
        for (auto room : {Room::Short, Room::Exact, Room::Replace}) {
            TwoHandFixture f(language, TwoHandFixture::Field::Editor);
            const auto fill = DictationEditor::typing_limit - (room == Room::Exact ? 2 : 1);
            fill_editor(f, fill);
            const auto full = *f.app->view().dictation;
            if (room == Room::Short) {
                compose_greeting(f);
                const auto before = f.composition();
                f.tap("send", 2);
                f.app->tick(monotonic_seconds());
                const auto after = f.composition();
                require(f.sink.events.empty() && after.dictation && !after.dictation->sending &&
                            after.dictation->text == before.dictation->text &&
                            after.preedit == before.preedit && !after.status.empty(),
                        "an insertion failure preserves the full editor and its reading with a warning");
                f.tap("Escape");
                f.tap("Backspace");
            } else if (room == Room::Replace) {
                f.tap("ShiftLeft");
                f.tap("ArrowLeft");
                const auto selection = *f.app->view().dictation;
                require(selection.selection_begin + 1 == selection.selection_end,
                        "one selected character can be replaced");
            }
            const auto begin = full.cursor - (room == Room::Exact ? 0 : 1);
            const auto expected = full.text.substr(0, begin) + "你好" + full.text.substr(full.cursor);
            compose_greeting(f);
            f.tap("send", 2);
            check_editor_delivery(f, expected);
        }
    }
}
void send_during_selection() {
    enum class Order { SendFirst, DigitFirst, LostFocus, Settled };
    for (bool traditional : {false, true}) {
        CjkComposer control(traditional ? "chinese-pinyin-traditional" : "chinese-pinyin-simplified");
        for (char k : std::string("shi")) {
            control.type(k);
        }
        control.page_pinyin(1);
        const auto row = control.candidates();
        for (auto order : {Order::SendFirst, Order::DigitFirst, Order::LostFocus, Order::Settled}) {
            TwoHandFixture f(traditional ? "zh-tw-pinyin" : "zh-cn-pinyin",
                             TwoHandFixture::Field::Editor);
            for (auto code : {"KeyS", "KeyH", "KeyI"}) {
                f.tap(code);
            }
            f.settle();
            const auto v = f.app->view();
            const auto& d = *v.dictation;
            const auto expected =
                d.text.substr(0, d.preedit_begin) + row.at(1) + d.text.substr(d.preedit_end);
            const auto [x, y] = f.key("send");
            f.app->down(2, x, y, monotonic_seconds());
            require(f.app->pointer_pressed(2), "Send is held over existing editor text");
            f.tap("Equal");
            if (order == Order::Settled) {
                f.wait([&] {
                    const auto choices = f.composition().candidates;
                    return choices && choices->chips.at(0).text == "1 " + row[0];
                });
            }
            const auto [dx, dy] = f.key("Digit2");
            f.app->down(1, dx, dy, monotonic_seconds());
            if (order != Order::SendFirst) {
                f.app->up(1, dx, dy);
            }
            if (order == Order::LostFocus) {
                ++f.sink.serial;
            }
            f.app->up(2, x, y);
            require(!f.app->pointer_pressed(2), "Send releases immediately");
            if (order == Order::SendFirst) {
                f.app->up(1, dx, dy);
            }
            if (order != Order::Settled) {
                require(!f.composition().preedit.empty(), "Send did not settle the lookup on release");
                f.wait([&] { return f.composition().preedit.empty(); });
                f.app->tick(monotonic_seconds());
                require(f.sink.events.empty() && f.app->dictation_open() &&
                            f.app->view().dictation->text == expected,
                        "a stale Send leaves the exact selection in the local editor");
                if (order == Order::LostFocus) {
                    continue;
                }
                f.tap("send", 2);
            }
            check_editor_delivery(f, expected);
        }
    }
}
void release_during_selection() {
    enum class Order { ControlFirst, DigitFirst, Settled, LostFocus };
    for (bool page : {false, true}) {
        CjkComposer control("chinese-pinyin-simplified");
        for (char k : std::string(page ? "shi" : "nihao")) {
            control.type(k);
        }
        if (page) {
            control.page_pinyin(1);
        }
        const auto row = control.candidates();
        require(row.size() == 5, "the expected numbered page exists");
        for (bool editor : {false, true}) {
            for (auto order :
                 {Order::ControlFirst, Order::DigitFirst, Order::Settled, Order::LostFocus}) {
                TwoHandFixture f("zh-cn-pinyin",
                                 editor ? TwoHandFixture::Field::Editor : TwoHandFixture::Field::Text);
                if (page) {
                    for (auto code : {"KeyS", "KeyH", "KeyI"}) {
                        f.tap(code);
                    }
                    f.settle();
                } else {
                    f.prefix();
                }
                const auto v = f.app->view();
                Rect area{};
                std::string expected_editor;
                if (editor) {
                    const auto& d = *v.dictation;
                    expected_editor =
                        d.text.substr(0, d.preedit_begin) + row[1] + d.text.substr(d.preedit_end);
                    area = editor_text_area(v);
                } else {
                    for (const auto& key : v.layout->keys) {
                        if (key.action_kind == ActionKind::Emoji && !v.disabled_keys.contains(key.id)) {
                            area = panel_rect(v, key.bounds);
                        }
                    }
                }
                require(area.width > 0, "the caret or Emoji target is available");
                const auto x = area.x + area.width / 2, y = area.y + area.height / 2;
                f.app->down(2, x, y, monotonic_seconds());
                f.tap(page ? "Equal" : "KeyO");
                if (order == Order::Settled) {
                    f.wait([&] {
                        auto choices = f.composition().candidates;
                        return choices && choices->chips.at(0).text == "1 " + row[0];
                    });
                }
                const auto [dx, dy] = f.key("Digit2");
                f.app->down(1, dx, dy, monotonic_seconds());
                if (order != Order::ControlFirst) {
                    f.app->up(1, dx, dy);
                }
                if (order == Order::LostFocus) {
                    ++f.sink.serial;
                }
                f.app->up(2, x, y);
                require(!f.app->pointer_pressed(2), "a stale tap always releases its pointer");
                if (order == Order::ControlFirst) {
                    f.app->up(1, dx, dy);
                }
                if (order == Order::ControlFirst || order == Order::DigitFirst) {
                    require(!f.sink.attempts && !f.composition().preedit.empty(),
                            "the older release must not settle a pending selection");
                }
                const bool cancelled = order == Order::LostFocus && !editor;
                f.wait([&] { return f.composition().preedit.empty(); });
                f.app->tick(monotonic_seconds());
                require(!f.app->pointer_pressed(1), "the replayed number is released");
                if (editor) {
                    require(f.sink.events.empty() && f.app->view().dictation->text == expected_editor,
                            "only the selected choice reaches the independent local editor");
                } else {
                    require(cancelled ? f.sink.events.empty()
                                      : f.sink.events == std::vector<std::string>{row[1]},
                            "the selected choice reaches only its original field once");
                }
            }
        }
    }
}
void two_hand_commands() {
    for (const auto* language : {"zh-cn-pinyin", "zh-tw-pinyin"}) {
        for (auto field : {TwoHandFixture::Field::Text, TwoHandFixture::Field::Terminal,
                           TwoHandFixture::Field::Editor}) {
            for (const auto* command : {"Home", "Space", "Digit2", "ArrowLeft"}) {
                const auto sequential =
                    two_hand_command(language, field, command, TwoHandOrder::Sequential);
                for (auto order : {TwoHandOrder::LetterFirst, TwoHandOrder::CommandFirst}) {
                    require(two_hand_command(language, field, command, order) == sequential,
                            "overlap and both release orders match sequential composition and picks");
                }
            }
        }
    }
}
void two_hand_order_and_cancellation() {
    for (const auto* language : {"zh-cn-pinyin", "zh-tw-pinyin"}) {
        {
            TwoHandFixture f(language);
            f.prefix();
            const auto [ox, oy] = f.key("KeyO");
            const auto [sx, sy] = f.key("Space");
            f.app->down(1, ox, oy, monotonic_seconds());
            f.app->down(2, sx, sy, monotonic_seconds());
            f.app->up(2, sx, sy);
            f.app->up(1, ox, oy);
            f.tap("KeyS", 3);
            f.tap("Enter", 3);
            f.tap("Home", 4);
            require(f.sink.events.empty(), "later taps and controls cannot overtake the deferred pick");
            f.wait([&] { return f.sink.events.size() >= 4; });
            require(f.sink.events == std::vector<std::string>{"你好", "s",
                                                              std::to_string(KEY_HOME) + ":1",
                                                              std::to_string(KEY_HOME) + ":0"},
                    "replay keeps the commit, later raw spelling and native down/up in order");
        }
        {
            TwoHandFixture f(language);
            f.prefix();
            const auto [ox, oy] = f.key("KeyO");
            const auto [tx, ty] = f.key("Tab");
            f.app->down(1, ox, oy, monotonic_seconds());
            f.app->down(2, tx, ty, monotonic_seconds());
            f.app->cancel_pointer(2);
            f.app->up(1, ox, oy);
            require(f.sink.events.empty(), "a queued native control does not block its down handler");
            f.wait([&] { return f.sink.events.size() >= 3; });
            require(f.sink.events == std::vector<std::string>{"你好", std::to_string(KEY_TAB) + ":1",
                                                              std::to_string(KEY_TAB) + ":0"} &&
                        !f.app->pointer_pressed(2),
                    "a queued cancellation follows its press and releases the native control");
        }
        enum class End { Cancel, Hide, Window, Serial, Field, Private };
        for (auto end : {End::Cancel, End::Hide, End::Window, End::Serial, End::Field, End::Private}) {
            TwoHandFixture f(language);
            f.prefix();
            const auto [ox, oy] = f.key("KeyO");
            const auto [sx, sy] = f.key("Space");
            f.app->down(1, ox, oy, monotonic_seconds());
            f.app->down(2, sx, sy, monotonic_seconds());
            require(f.sink.events.empty(), "the target can still invalidate a deferred acceptance");
            if (end == End::Cancel) {
                f.app->cancel();
            } else if (end == End::Hide) {
                f.app->set_interaction_active(false);
                f.app->set_interaction_active(true);
            } else if (end == End::Window) {
                ++f.sink.window;
            } else if (end == End::Serial) {
                ++f.sink.serial;
            } else if (end == End::Field) {
                f.app->set_context("other-field");
            } else {
                App::HostHints hints;
                hints.purpose = "password";
                f.app->set_context("field", hints);
            }
            f.app->up(1, ox, oy);
            f.app->up(2, sx, sy);
            f.settle();
            require(f.sink.events.empty() && f.composition().preedit.empty() &&
                        !f.app->pointer_pressed(1) && !f.app->pointer_pressed(2),
                    "target invalidation drops the waiting press and late physical releases");
        }
    }
}
void pending_shift_pull() {
    for (const std::string language : {"zh-cn-pinyin", "zh-tw-pinyin", "zh-tw-zhuyin"}) {
        const bool zh = language == "zh-tw-zhuyin";
        for (const bool other_hand : {false, true}) {
            TwoHandFixture f(language);
            if (zh) {
                for (auto k : {"KeyS", "KeyU", "Digit3", "KeyC", "KeyL", "Digit3"}) {
                    f.tap(k);
                }
            } else {
                f.prefix();
                f.tap("KeyO");
            }
            const auto [x, y] = f.key(zh ? "Digit2" : "Quote");
            f.app->down(1, x, y, monotonic_seconds());
            f.app->move(1, x, y + 175);
            if (other_hand) {
                f.tap("Home", 2);
            }
            f.app->up(1, x, y + 175);
            require(f.sink.attempts == 0 && !f.app->pointer_pressed(1),
                    "a shifted edit releases its pointer without waiting for the candidate");
            std::vector<std::string> expected{"你好", zh ? "@" : "“"};
            if (other_hand) {
                expected.push_back(std::to_string(KEY_HOME) + ":1");
                expected.push_back(std::to_string(KEY_HOME) + ":0");
            }
            f.wait([&] { return f.sink.events.size() >= expected.size(); });
            require(f.sink.events == expected, "the pull follows conversion before later keys");
        }
    }
    TwoHandFixture f("zh-cn-pinyin");
    f.prefix();
    f.tap("KeyO");
    const auto [x, y] = f.key("Quote");
    f.app->down(1, x, y, monotonic_seconds());
    f.app->up(1, x, y + 175);
    ++f.sink.window;
    f.settle();
    require(f.sink.events.empty(), "a pending pull cannot reach a different window");
    TwoHandFixture late("zh-tw-pinyin");
    late.prefix();
    late.tap("KeyO");
    const auto [qx, qy] = late.key("Quote");
    late.app->down(1, qx, qy, monotonic_seconds());
    late.app->up(1, qx, qy + 175);
    late.sink.app = AppIdentity{AppIdentity::Kind::Program, "notes"};
    late.wait([&] { return late.sink.events.size() == 2; });
    require(late.sink.events == std::vector<std::string>{"你好", "“"},
            "a late app identity preserves the deferred pull and conversion order");
}
void two_hand_immediate_paths() {
    for (const auto* language : {"zh-cn-pinyin", "zh-tw-pinyin"}) {
        {
            TwoHandFixture f(language);
            f.prefix();
            const auto [ox, oy] = f.key("KeyO");
            f.app->down(1, ox, oy, monotonic_seconds());
            f.tap("KeyS", 2); // Editing supersedes ranking instead of waiting for it.
            f.app->up(1, ox, oy);
            f.tap("Enter", 2);
            require(f.composition().preedit.empty() &&
                        f.sink.events == std::vector<std::string>{"nihaos"},
                    "letters still supersede a flushed row and Enter commits the raw spelling");
        }
        {
            TwoHandFixture f(language);
            for (const auto* key : {"KeyS", "KeyH", "KeyI"}) {
                f.tap(key);
            }
            f.settle();
            const auto before = f.app->view();
            const auto [ox, oy] = f.key("KeyO");
            f.app->down(1, ox, oy, monotonic_seconds());
            const auto view = f.app->view();
            const auto control = std::find_if(view.controls.begin(), view.controls.end(),
                                              [](const auto& c) { return c.id == "ime-more"; });
            require(control != view.controls.end(), "a settled reading has the candidate menu control");
            const auto& b = control->bounds;
            const double x = b.x + b.width / 2, y = b.y + b.height / 2;
            f.app->down(2, x, y, monotonic_seconds());
            require(f.app->pointer_pressed(1) && f.app->pointer_pressed(2),
                    "a candidate control captures immediately without flushing the other hand");
            f.app->up(2, x, y);
            f.app->up(1, ox, oy);
            const auto open = f.app->view();
            require(open.candidates && open.candidates->list && open.preedit == before.preedit &&
                        f.sink.events.empty() && !f.app->pointer_pressed(1),
                    "opening the list still cancels the held tap and preserves its displayed reading");
        }
    }
}

void pinyin_pages(const std::string& language) {
    const auto method =
        language == "zh-cn-pinyin" ? "chinese-pinyin-simplified" : "chinese-pinyin-traditional";
    CjkComposer control(method);
    for (char key : std::string("shi")) {
        control.type(key);
    }
    control.set_candidate_list(true);
    const auto full = control.candidates();
    require(full.size() == 50, "the reference menu has ten pages");
    auto spell = [](Fixture& f) {
        for (auto key : {"KeyS", "KeyH", "KeyI"}) {
            f.tap_key(key);
        }
    };
    auto page = [&](Fixture& f, size_t begin) {
        f.wait_for_page([&] {
            const auto row = f.app->view().candidates;
            return row && !row->chips.empty() && row->chips.front().text == "1 " + full[begin];
        });
        const auto row = f.app->view().candidates;
        require(row && !row->list && row->chips.size() == 5 && row->chips.front().selected,
                "a keyboard page shows five choices without covering the keys");
        for (size_t i = 0; i < 5; ++i) {
            require(row->chips[i].text == std::to_string(i + 1) + " " + full[begin + i],
                    "each page has local labels in expanded rank order");
        }
    };
    {
        Fixture f(language);
        spell(f);
        page(f, 0);
        f.tap_key("ArrowDown");
        f.tap_key("Equal");
        page(f, 5);
        f.tap_key("Equal");
        page(f, 10);
        f.tap_key("Minus");
        page(f, 5);
        const auto b = f.app->view().candidates->chips[2].bounds;
        f.app->down(1, b.x + 2, b.y + 2, monotonic_seconds());
        f.app->up(1, b.x + 2, b.y + 2);
        f.wait_for_page([&] { return !f.sink.events.empty(); });
        f.pump();
        require(f.sink.events == std::vector<std::string>{full[7]},
                "a tap on the third chip of the second page delivers slot eight");
    }
    for (bool pull : {false, true}) {
        for (int pages : {1, 2}) {
            Fixture f(language, Fixture::ModeFlag::Hosted, pull);
            spell(f);
            for (int i = 0; i < pages; ++i) {
                f.tap_key("Equal");
            }
            f.tap_key(pull ? "Space" : "Digit1");
            require(f.sink.events.empty(), "acceptance waits for the requested page");
            f.wait_for_page([&] { return !f.sink.events.empty(); });
            f.pump();
            require(f.sink.events == std::vector<std::string>{full[pages * 5]},
                    "queued page keys select the correct expanded rank once");
        }
    }
    for (bool focus : {false, true}) {
        Fixture f(language);
        spell(f);
        page(f, 0);
        f.tap_key("Equal");
        f.tap_key("Digit1");
        if (focus) {
            ++f.sink.serial;
        } else {
            f.app->cancel();
        }
        f.pump();
        require(f.sink.events.empty() && f.app->view().preedit.empty(),
                "a cancelled page cannot send a choice to the field");
    }
    for (bool already_pressed : {false, true}) {
        Fixture f(language);
        spell(f);
        page(f, 0);
        const auto b = f.app->view().candidates->chips.at(2).bounds;
        const auto x = b.x + b.width / 2, y = b.y + b.height / 2;
        f.tap_key("Equal");
        if (already_pressed) {
            f.app->down(2, x, y, monotonic_seconds());
        }
        f.tap_key(already_pressed ? "Space" : "Digit1");
        if (!already_pressed) {
            f.app->down(2, x, y, monotonic_seconds());
        }
        f.app->up(2, x, y);
        require(f.sink.events.empty(), "the old row cannot overtake a queued choice");
        f.wait_for_page([&] { return !f.sink.events.empty(); });
        f.pump();
        require(f.sink.events == std::vector<std::string>{full[5]} && !f.app->pointer_pressed(2),
                "only the requested page selection reaches the field");
    }
    // Keep a press on the previous page through publication. Replay runs
    // before the strip is repainted, but the old press has no claim on it.
    for (const std::string command : {"Digit1", "Space", "Tab", "Bar"}) {
        Fixture f(language, Fixture::ModeFlag::Normal, command == "Space" || command == "Bar");
        spell(f);
        page(f, 0);
        const auto b = f.app->view().candidates->chips.at(2).bounds;
        const auto x = b.x + b.width / 2, y = b.y + b.height / 2;
        f.tap_key("Equal");
        f.app->down(2, x, y, monotonic_seconds());
        require(f.app->pointer_pressed(2), "the old row is held before the command");
        if (command == "Bar") {
            f.tap(0);
        } else {
            f.tap_key(command);
        }
        require(f.sink.events.empty(), "the command waits for the requested page");
        f.wait_for_page([&] { return !f.app->pointer_pressed(2); });
        f.app->up(2, x, y);
        f.pump();
        std::vector<std::string> expected{full[5]};
        if (command == "Tab" || command == "Bar") {
            const auto key = std::to_string(command == "Bar" ? KEY_F5 : KEY_TAB);
            expected = {full[0], key + ":1", key + ":0"};
        }
        require(f.sink.events == expected && f.app->view().preedit.empty(),
                "only the command addressed to the new page executes");
    }
    // The focus watcher may learn the app without a shell field event.
    // In that case the first observation can be the queued press itself.
    if (language == "zh-tw-pinyin") {
        for (bool pull : {false, true}) {
            Fixture f(language, Fixture::ModeFlag::Hosted, pull);
            spell(f);
            page(f, 0);
            f.tap_key("Equal");
            f.tap_key(pull ? "Digit1" : "Space");
            require(f.sink.events.empty(), "the first expansion is pending");
            f.sink.app = AppIdentity{AppIdentity::Kind::Program, "notes"};
            f.wait_for_page([&] { return !f.sink.events.empty(); });
            f.pump();
            require(f.sink.events == std::vector<std::string>{full[5]},
                    "late identification at replay preserves the requested page");
        }
    }
    {
        Fixture f(language, Fixture::ModeFlag::Hosted);
        spell(f);
        page(f, 0);
        f.tap_key("Equal");
        page(f, 5);
        f.tap_key("Equal");
        page(f, 10);
        f.tap_key("ArrowDown");
        App::HostHints hints;
        hints.purpose = "terminal";
        f.app->set_context("field", hints);
        f.tap_key("Space");
        f.wait_for_page([&] { return !f.sink.events.empty(); });
        f.pump();
        require(f.sink.events == std::vector<std::string>{full[11]},
                "reranking restores the selection within a settled later page");
    }
    enum class Transition { Terminal, Application, Pause };
    for (auto change : {Transition::Terminal, Transition::Application, Transition::Pause}) {
        Fixture f(language, Fixture::ModeFlag::Hosted);
        spell(f);
        page(f, 0);
        f.tap_key("Equal");
        f.tap_key(change == Transition::Application ? "Space" : "Digit1");
        require(f.sink.events.empty(), "the page selection is queued");
        if (change == Transition::Terminal) {
            App::HostHints hints;
            hints.purpose = "terminal";
            f.app->set_context("field", hints);
        } else if (change == Transition::Application) {
            f.sink.app = AppIdentity{AppIdentity::Kind::Program, "notes"};
            f.app->set_context("field");
        } else {
            f.app->set_interaction_active(false);
            f.app->set_interaction_active(true);
        }
        f.wait_for_page([&] { return !f.sink.events.empty(); });
        f.pump();
        require(f.sink.events == std::vector<std::string>{full[5]},
                "a same-field transition preserves the requested page before acceptance");
        if (change == Transition::Terminal) {
            CjkComposer::save_learning();
            require(!fs::exists(f.directory.path / "chinese/models-v1"),
                    "a reranked terminal page cannot learn");
        }
    }
}
void correct_segment(const std::string& language) {
    Fixture f(language);
    f.reading();
    // No intermediate polling: a correction must wait for the right row.
    f.tap_key("ArrowLeft");
    f.pump();
    const auto last = f.app->view();
    require(f.sink.events.empty() && last.preedit == "你好" && last.preedit_active_begin == 3 &&
                last.preedit_active_end == 6 && last.candidates && last.candidates->chips.size() > 1,
            "Left targets the final syllable without committing to the field");
    const auto second = last.candidates->chips.at(1).text.substr(2);
    f.tap_key("Digit2");
    f.pump();
    const auto correction = "你" + second;
    require(f.sink.events.empty() && f.app->view().preedit == correction,
            "a numbered segment choice changes only the highlighted character");
    f.tap_key("Home");
    f.pump();
    const auto [sx, sy] = f.key("ShiftLeft");
    f.app->down(0, sx, sy, monotonic_seconds());
    f.tap_key("ArrowRight");
    f.app->up(0, sx, sy);
    f.pump();
    const auto both = f.app->view();
    require(both.preedit_active_begin == 0 && both.preedit_active_end == 6 && both.candidates &&
                both.candidates->chips.front().text == "1 你好",
            "Shift+Right requests candidates for the full selected word");
    f.tap_key("Escape");
    f.pump();
    require(f.app->view().preedit == correction && f.sink.events.empty(),
            "leaving the range retains previous corrections");
    f.tap_key("Space");
    f.pump();
    require(f.sink.events == std::vector<std::string>{correction} && f.app->view().preedit.empty(),
            "a confirmed correction is delivered once");
    f.sink.events.clear();
    f.reading();
    f.tap_key("Home");
    f.pump();
    const auto view = f.app->view();
    require(view.candidates && view.candidates->chips.size() >= 2, "focused syllable has choices");
    const auto chip = view.candidates->chips[1];
    const auto [x, y] =
        std::pair{chip.bounds.x + chip.bounds.width / 2, chip.bounds.y + chip.bounds.height / 2};
    f.app->down(1, x, y, monotonic_seconds());
    f.app->up(1, x, y);
    const auto edited = chip.text.substr(2) + view.preedit.substr(3);
    require(f.app->view().preedit == edited && f.sink.events.empty(),
            "a pointer choice keeps the rest of the conversion");
    ++f.sink.window;
    f.pump();
    require(f.app->view().preedit.empty() && f.sink.events.empty(),
            "a target change discards the correction");
}
void hosted_correction_resume() {
    enum class Change { None, Terminal, App };
    for (auto lang : {"zh-cn-pinyin", "zh-tw-pinyin"}) {
        for (auto change : {Change::None, Change::Terminal, Change::App}) {
            for (bool toggle : {false, true}) {
                for (bool tail : {false, true}) {
                    Fixture f(lang, Fixture::ModeFlag::Hosted);
                    f.reading();
                    if (tail) {
                        f.tap_key("KeyZ");
                    }
                    f.tap_key("ArrowLeft");
                    f.wait_for_page([&] {
                        const auto v = f.app->view();
                        return v.preedit_active_begin == 3 && v.candidates &&
                               v.candidates->chips.size() > 1;
                    });
                    const auto expected =
                        "你" + f.app->view().candidates->chips[1].text.substr(2) + (tail ? "z" : "");
                    f.tap_key("Digit2");
                    f.wait_for_page([&] { return f.app->view().preedit == expected; });
                    f.app->set_interaction_active(false);
                    if (change == Change::Terminal) {
                        App::HostHints hints;
                        hints.purpose = "terminal";
                        f.app->set_context("field", hints);
                    } else if (change == Change::App) {
                        f.sink.app = AppIdentity{AppIdentity::Kind::Program, "notes"};
                        f.app->tick(monotonic_seconds());
                    }
                    f.app->set_interaction_active(true);
                    f.wait_for_page([&] { return f.app->view().candidates.has_value(); });
                    auto view = f.app->view();
                    require(view.preedit == expected && f.sink.events.empty(),
                            "resumed correction retains only its true tail");
                    if (toggle) {
                        auto it = std::find_if(view.controls.begin(), view.controls.end(),
                                               [](const Control& c) { return c.id == "ime-toggle"; });
                        require(it != view.controls.end(), "script switch available");
                        const auto r = it->bounds;
                        const auto x = r.x + r.width / 2, y = r.y + r.height / 2;
                        f.app->down(1, x, y, monotonic_seconds());
                        f.app->up(1, x, y);
                    } else {
                        f.tap_key("Space");
                        if (tail) {
                            f.tap_key("Enter");
                        }
                    }
                    f.wait_for_page([&] { return !f.sink.events.empty(); });
                    require(f.sink.events == std::vector<std::string>{expected} &&
                                f.app->view().preedit.empty(),
                            "resumed correction commits once without duplicating the spelling");
                    if (change == Change::Terminal ||
                        (change == Change::App && std::string_view(lang) == "zh-tw-pinyin")) {
                        CjkComposer::save_learning();
                        require(!fs::exists(f.directory.path / "chinese/models-v1"),
                                "resumed correction does not carry learning across scopes");
                    }
                }
            }
        }
    }
}
void zhuyin_cold_backspace() {
    for (bool pull : {false, true}) {
        const auto check = [&](std::initializer_list<const char*> keys, const std::string& expected) {
            Fixture f("zh-tw-zhuyin", Fixture::ModeFlag::Normal, pull);
            for (int pass : {0, 1}) {
                for (auto key : keys) {
                    f.tap_key(key);
                }
                f.tap_key("Backspace");
                f.wait_for_page([&] { return f.app->view().preedit == expected; });
                require(f.sink.events.empty(), "Zhuyin Backspace stays in the reading");
                if (!expected.empty()) {
                    f.tap_key("Escape");
                }
                for (auto key : {"KeyS", "KeyU", "Digit3", "Enter"}) {
                    f.tap_key(key);
                }
                f.wait_for_page([&] { return !f.sink.events.empty(); });
                require(f.sink.events == std::vector<std::string>{"你"},
                        "next reading starts from the corrected state");
                f.sink.events.clear();
                f.app->set_context(pass ? "finished" : "warm");
            }
        };
        check({"KeyS", "KeyU", "Digit3"}, "");
        check({"KeyS", "KeyU", "Space"}, "");
        check({"Digit1", "KeyM", "Digit3"}, "ㄅㄩ");
        check({"KeyS", "KeyU"}, "ㄋ");
        check({"KeyS", "KeyU", "Digit3", "KeyC", "KeyL", "Digit3"}, "你");
    }
}
void zhuyin_cold_punctuation() {
    for (bool pull : {false, true}) {
        Fixture f("zh-tw-zhuyin", Fixture::ModeFlag::Normal, pull);
        auto compose = [&] {
            f.tap_key("KeyG");
            f.tap_key("Quote");
            f.wait_for_page([&] {
                const auto text = f.app->view().preedit;
                return text.ends_with("、") && !text.starts_with("ㄕ");
            });
            auto v = f.app->view();
            require(f.sink.events.empty() && v.preedit.size() == 6,
                    "punctuation seals a first tone locally");
            f.tap_key("Enter");
            f.wait_for_page([&] { return !f.sink.events.empty(); });
            require(f.sink.events == std::vector<std::string>{v.preedit}, "deliver both units once");
            f.sink.events.clear();
            return std::pair{v.preedit, v.preedit_cursor};
        };
        auto first = compose();
        f.app->set_context("next-field");
        require(first == compose(), "validating a cold Zhuyin body preserves its conversion and cursor");
        f.tap_key("Digit1");
        f.tap_key("KeyM");
        f.tap_key("Quote");
        require(f.app->view().preedit == "ㄅㄩ" && f.sink.events.empty(),
                "invalid syllable stays editable");
    }
}
void full_reading_enter() {
    for (const bool traditional : {false, true}) {
        Fixture f(traditional ? "zh-tw-pinyin" : "zh-cn-pinyin");
        for (const auto key : {"Enter", "NumpadEnter"}) {
            std::string raw;
            for (int i = 0; i < 36; ++i) {
                f.tap_key("KeyN");
                f.tap_key("KeyI");
                raw += "ni";
            }
            f.tap_key(key); // No intervening tick to poll any worker answer.
            require(f.app->view().preedit.empty(), "raw Enter clears the full spelling immediately");
            f.app->tick(monotonic_seconds());
            f.pump();
            std::string delivered;
            for (const auto& part : f.sink.events) {
                delivered += part;
            }
            require(delivered == raw, "Enter delivers the entire unconverted spelling exactly once");
            f.sink.events.clear();
        }
    }
}
void separator_overflow() {
    for (const bool traditional : {false, true}) {
        for (const bool accept : {false, true}) {
            Fixture f(traditional ? "zh-tw-pinyin" : "zh-cn-pinyin");
            f.tap_key("KeyN");
            f.tap_key("KeyI");
            f.pump();
            for (int i = 2; i < 72; ++i) {
                f.tap_key("KeyZ");
            }
            require(f.sink.attempts == 0, "reaching the limit leaves the reading editable");
            f.sink.accept = accept;
            f.tap_key("Quote");
            f.app->tick(monotonic_seconds());
            require(f.sink.attempts == 1 && f.sink.events.size() == (accept ? 1u : 0u),
                    "a separator crossing the bound attempts prefix delivery immediately");
            f.sink.accept = true;
            f.tap_key("KeyZ");
            f.app->tick(monotonic_seconds());
            require(f.sink.events == std::vector<std::string>{"你"},
                    "only a refused prefix needs a retry on the next key");
        }
    }
}
void simplified_prefix_learning() {
    enum class Delivery { Immediate, Refused, Asynchronous, ChangedField };
    for (const auto delivery :
         {Delivery::Immediate, Delivery::Refused, Delivery::Asynchronous, Delivery::ChangedField}) {
        Fixture f;
        CjkComposer probe("chinese-pinyin-simplified", f.directory.path / "chinese");
        const auto read = [&] {
            probe.cancel();
            for (const char key : std::string("nihao")) {
                probe.type(key);
            }
            return probe.candidates();
        };
        const auto original = read();
        require(original.size() == 5, "the overflow learning fixture has five original choices");
        const auto selected = original[1];
        f.reading();
        f.tap_key("KeyZ"); // Keep a tail open after selecting the complete nihao prefix.
        f.pump();
        f.tap_key("Digit2");
        require(f.sink.events.empty(), "choosing beside an incomplete suffix does not deliver yet");
        for (int i = 6; i < 72; ++i) { // Five selected letters and the first z count too.
            f.tap_key("KeyZ");
        }
        require(f.sink.attempts == 0, "the selected prefix stays editable until the next key");
        f.sink.accept = delivery != Delivery::Refused;
        f.sink.asynchronous = delivery == Delivery::Asynchronous || delivery == Delivery::ChangedField;
        f.tap_key("KeyZ");
        f.app->tick(monotonic_seconds());
        require(f.sink.events == (delivery == Delivery::Immediate ? std::vector<std::string>{selected}
                                                                  : std::vector<std::string>{}),
                "overflow submits only its selected prefix through the actual App output path");
        if ((read().front() == selected) != (delivery == Delivery::Immediate)) {
            throw std::runtime_error("finished prefix receipt timing, delivery mode " +
                                     std::to_string(static_cast<int>(delivery)));
        }
        f.tap_key("Escape"); // Cancel the raw tail while retaining any refused prefix.
        if (delivery == Delivery::Refused) {
            require(f.app->view().preedit == selected && read() == original,
                    "a synchronous refusal retains selected front text without learning");
            f.sink.accept = true;
            f.tap_key("Enter");
        } else if (delivery == Delivery::ChangedField) {
            f.app->set_context("another-field");
        }
        f.sink.complete = true;
        f.app->tick(monotonic_seconds());
        if (!f.app->view().preedit.empty() ||
            f.sink.events != (delivery == Delivery::ChangedField ? std::vector<std::string>{}
                                                                 : std::vector<std::string>{selected})) {
            throw std::runtime_error("tail cancel and prefix retry ownership, delivery mode " +
                                     std::to_string(static_cast<int>(delivery)));
        }
        require((read().front() == selected) == (delivery != Delivery::ChangedField),
                "confirmed retry learns once while a changed field invalidates late learning");
        CjkComposer::save_learning();
        const auto record = f.directory.path / "chinese/models-v1/chinese-pinyin-simplified.tsv";
        if (delivery == Delivery::ChangedField) {
            require(!fs::exists(record), "a canceled field receipt never persists learning");
        } else {
            std::ifstream saved(record);
            std::string header, row, extra;
            std::getline(saved, header);
            std::getline(saved, row);
            require(header == "full-keyboard-model-learning-v1" && row == "nihao\t" + selected + "\t1" &&
                        !std::getline(saved, extra),
                    "the actual delivery learns exactly one selected conversion exactly once");
        }
    }
}
} // namespace
int main(int argc, char** argv) {
    try {
        if (!CjkComposer::supported("chinese-pinyin-simplified")) {
            return 77;
        }
        if (argc == 2 && std::string(argv[1]) == "--simplified-prefix") {
            full_reading_enter();
            separator_overflow();
            simplified_prefix_learning();
            std::cout << "Simplified App prefix admission, retry and learning receipts passed.\n";
            return 0;
        }
        hosted_correction_resume();
        if (argc == 2 && std::string_view(argv[1]) == "--hosted-correction") {
            return 0;
        }
        zhuyin_cold_punctuation();
        zhuyin_cold_backspace();
        if (argc == 2 && std::string_view(argv[1]) == "--cold-zhuyin") {
            return 0;
        }
        chinese_script_toggle();
        if (argc == 2 && std::string_view(argv[1]) == "--script-toggle") {
            return 0;
        }
        pending_shift_pull();
        dictation_key_identity();
        send_focus();
        send_during_typing();
        symbols_during_candidate_press();
        commands_during_candidate_press();
        send_during_candidate_press();
        send_during_handoff();
        disabled_send();
        edit_at_limit();
        send_at_limit();
        send_during_selection();
        release_during_selection();
        two_hand_commands();
        two_hand_order_and_cancellation();
        two_hand_immediate_paths();
        if (argc == 2 && std::string(argv[1]) == "--two-hand") {
            return 0;
        }
        simplified_learning_policy();
        for (const auto* language : {"zh-cn-pinyin", "zh-tw-pinyin", "zh-tw-zhuyin"}) {
            deferred_private_pick(language, false, false);
            deferred_private_pick(language, true, false);
        }
        deferred_private_pick("zh-cn-pinyin", false, true);
        terminal_flick_release();
        reranked_tap();
        for (const auto* language : {"zh-cn-pinyin", "zh-tw-pinyin", "zh-tw-zhuyin"}) {
            for (bool settled : {false, true}) {
                number_choice(language, ChoiceChange::HeldTerminal, settled);
                number_choice(language, ChoiceChange::HeldIdentity, settled);
                if (std::string_view(language) != "zh-cn-pinyin") {
                    number_choice(language, ChoiceChange::BeforePress, settled);
                    number_choice(language, ChoiceChange::BeforePressWithPull, settled);
                }
            }
        }
        highlighted_navigation();
        highlighted_confirmation();
        disappeared_number_choice();
        hosted_ranking_pause();
        first_pick_after_resume();
        pinyin_pages("zh-cn-pinyin");
        pinyin_pages("zh-tw-pinyin");
        correct_segment("zh-cn-pinyin");
        correct_segment("zh-tw-pinyin");
        for (const auto* language : {"zh-cn-pinyin", "zh-tw-pinyin", "zh-tw-zhuyin"}) {
            compact_handoff(language);
            if (std::string_view(language) != "zh-tw-zhuyin") {
                contextual_handoff(language);
            }
            expanded_candidates(language);
        }
        expanded_candidates("zh-tw-pinyin", true);
        shortcut_after_held_tap();
        keys_wait_in_order();
        two_shortcuts_wait_in_order();
        macros_keep_press_semantics();
        invalidation_and_immediate_path();
        std::cout << "Chinese shortcut deferral, ordering, cancellation and held macros passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

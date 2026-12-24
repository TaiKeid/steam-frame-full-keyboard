#include "../src/cjk_module.hpp"
#include "../src/table_engine.hpp"
#include "framekeyboard/app.hpp"
#include "framekeyboard/chinese_candidates.hpp"
#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <glib.h>
#include <iostream>
#include <linux/input-event-codes.h>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <unistd.h>

using namespace framekeyboard;
namespace {
void require(bool value, const char* message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}
const Key& key(const Layout& layout, const std::string& action) {
    for (const auto& key : layout.keys) {
        if (key.action == action) {
            return key;
        }
    }
    throw std::runtime_error("Missing test key");
}
void type(CjkComposer& composer, const std::string& text) {
    for (char ch : text) {
        composer.type(ch);
    }
}
struct Sink : KeySink {
    std::vector<std::string> events;
    bool accept{true};
    bool available{true};
    void send(int code, int value) override {
        events.push_back(std::to_string(code) + ":" + std::to_string(value));
    }
    bool text_available() override { return available; }
    bool commit_text(const std::string& value) override {
        if (!accept) {
            return false;
        }
        events.push_back(value);
        return true;
    }
};
void click(App& app, const std::string& action, bool expected = true) {
    auto view = app.view();
    for (int y = 96; y < panel_height; y += 4) {
        for (int x = 0; x < panel_width; x += 4) {
            const auto* key = app.renderer.hit_key(view, x, y);
            if (key && key->action == action) {
                require(app.down(0, x, y, 1) == expected, "app key acceptance");
                app.up(0, x, y);
                return;
            }
        }
    }
    throw std::runtime_error("Could not find app key");
}
void toolbar(App& app, const std::string& id) {
    const auto controls = app.view().controls;
    const auto item =
        std::find_if(controls.begin(), controls.end(), [&](const auto& c) { return c.id == id; });
    require(item != controls.end(), "expected toolbar control");
    const auto x = item->bounds.x + item->bounds.width / 2;
    const auto y = item->bounds.y + item->bounds.height / 2;
    app.down(0, x, y, monotonic_seconds());
    app.up(0, x, y);
}
// Where the keys start on the panel.
double keys_top(const PanelView& view) {
    double top = panel_height;
    for (const auto& key : view.layout->keys) {
        top = std::min(top, panel_rect(view, key.bounds).y);
    }
    return top;
}
// Pull for Shift: character keys type on release, and pulled down their Shift
// character, never repeating; Space and Backspace still act on press.
void key_flicks() {
    const auto path =
        fs::temp_directory_path() / ("framekeyboard-key-flicks-" + std::to_string(getpid()));
    fs::create_directories(path);
    struct Cleanup {
        fs::path path;
        ~Cleanup() { fs::remove_all(path); }
    } cleanup{path};
    std::ofstream(path / "config.json")
        << R"({"schema_version":1,"active":{"layout":"en-us-full","language":"en-us","theme":"graphite"},)"
        << R"("key_flicks":true})";
    Options options;
    options.config_dir = path;
    options.input = InputBackend::Ei;
    options.mode = Mode::Vr;
    options.target_language = "en-us";
    options.start_enabled = true;
    Sink sink;
    App app(options, sink);
    const auto centre = [&](const std::string& action) {
        const auto view = app.view();
        for (const auto& key : view.layout->keys) {
            if (key.action == action) {
                const auto r = panel_rect(view, key.bounds);
                return std::pair{r.x + r.width / 2, r.y + r.height / 2};
            }
        }
        throw std::runtime_error("no key " + action);
    };
    // A key's height on the panel: the pull is measured in it.
    const auto height = [&](const std::string& action) {
        const auto view = app.view();
        for (const auto& key : view.layout->keys) {
            if (key.action == action) {
                return panel_rect(view, key.bounds).height;
            }
        }
        throw std::runtime_error("no key " + action);
    };
    double now = 1;
    // Presses, pulls down by `pull` of the key's heights, holds for `hold`
    // seconds and lets go.
    const auto flick = [&](const std::string& action, double pull, double hold = .05) {
        const auto [x, y] = centre(action);
        const double dy = pull * height(action);
        require(app.down(0, x, y, now), "a key flick starts with a press");
        app.move(0, x, y + dy / 2);
        app.move(0, x, y + dy);
        for (double t = 0; t < hold; t += .05) {
            app.tick(now += .05);
        }
        app.up(0, x, y + dy);
        app.tick(now += .05);
    };
    const auto typed = [&] {
        std::string text;
        for (const auto& event : sink.events) {
            if (event.find(':') == std::string::npos) {
                text += event;
            }
        }
        return text;
    };
    {
        const auto [x, y] = centre("Digit6");
        app.down(0, x, y, now);
        require(typed().empty(), "a character key waits for release");
        app.up(0, x, y);
    }
    require(typed() == "6", "and types its character then");
    flick("Digit6", .7);
    require(typed() == "66", "pulled down by less than its height, a key types itself");
    flick("Digit6", 1.1);
    require(typed() == "66^", "pulled down by its height, the Shift character: 6 then ^");
    sink.events.clear();
    flick("Digit6", 0);
    flick("KeyK", 0);
    flick("KeyK", 1.1);
    require(typed() == "6kK", "a letter flicks to its capital while swipe isn't on");
    flick("Digit6", 1.1, 1.5);
    require(typed() == "6kK^", "held, it types once: character keys don't repeat");
    sink.events.clear();
    {
        // Backspace keeps acting on press, held down for the target to repeat.
        const auto [x, y] = centre("Backspace");
        app.down(0, x, y, now);
        require(sink.events == std::vector<std::string>{"14:1"}, "Backspace acts on press");
        app.up(0, x, y);
    }
    sink.events.clear();
    click(app, "CapsLock");
    flick("KeyK", 0);
    flick("KeyK", 1.1);
    flick("Digit6", 1.1);
    require(typed() == "KK^", "with Caps Lock a flick still types what the key shows");
    click(app, "CapsLock");
    sink.events.clear();
    {
        // A flick past the threshold that comes back up types the key itself.
        const auto [x, y] = centre("Digit6");
        app.down(0, x, y, now);
        app.move(0, x, y + 1.1 * height("Digit6"));
        app.move(0, x, y + 2);
        app.up(0, x, y + 2);
    }
    require(typed() == "6", "pulled back up, the flick is undone");
    // German: ´ flicks to its Shift character `, a dead grave that composes.
    app.apply({"international-full", "de-de", "graphite"});
    sink.events.clear();
    flick("Equal", 1.1);
    flick("KeyE", 0);
    require(typed() == "è", "a dead Shift character composes with the next key");
    if (CjkComposer::supported("korean-2set")) {
        // Korean: ㅂ flicks to ㅃ, the jamo its Shift gives.
        app.apply({"en-us-full", "ko-kr", "graphite"});
        flick("KeyQ", 1.1);
        require(app.view().preedit == "ㅃ", "ㅂ flicks to ㅃ");
        click(app, "Escape");
        sink.events.clear();
        flick("Digit6", 1.1);
        flick("Slash", 1.1);
        require(typed() == "^?", "and its digits and punctuation flick as on US QWERTY");
    }
    if (CjkComposer::supported("chinese-zhuyin")) {
        // Zhuyin's ㄅ composes and its pull types ！: without a target only
        // the pull is refused (R143).
        app.apply({"en-us-full", "zh-tw-zhuyin", "graphite"});
        app.set_dashboard_focus(true);
        sink.events.clear();
        const auto shaken = app.view().focus_shake_since;
        flick("Digit1", 0);
        require(app.view().preedit == "ㄅ" && app.view().focus_shake_since == shaken,
                "a tap that only composes needs no target");
        click(app, "Escape");
        flick("Digit1", 1.1);
        require(typed().empty() && app.view().focus_shake_since != shaken,
                "a pull that types waits for a target");
        app.set_dashboard_focus(false);
        flick("Digit1", 1.1);
        require(typed() == "！", "with one, the pull types its punctuation");
    }
    // Text the field refuses at release waits for Enter's retry, as a press's does.
    app.apply({"en-us-full", "en-us", "graphite"});
    sink.events.clear();
    sink.accept = false;
    flick("Digit6", 1.1);
    sink.accept = true;
    require(typed().empty(), "a refused flick types nothing yet");
    click(app, "Enter");
    app.tick(now += .1);
    require(typed() == "^", "and Enter types it");
    // Kana ろ and ー have no symbol in the keymap below, and still wait for release.
    app.apply({"ja-jis-full", "ja-kana", "graphite"});
    {
        const auto [x, y] = centre("IntlRo");
        app.down(0, x, y, now);
        require(app.view().preedit.empty(), "ろ waits for release");
        app.up(0, x, y);
        require(app.view().preedit == "ろ", "and types then");
        click(app, "Escape");
    }
    {
        // A kana key pulled shows its small kana; in Latin mode the keys are
        // letters, each flicking to its capital, whatever their kana do.
        const auto pulled = [&](const std::string& action) {
            const auto [x, y] = centre(action);
            app.down(0, x, y, now);
            app.move(0, x, y + 30);
            const auto shown = app.view().key_flick;
            app.cancel_pointer(0);
            return shown ? shown->legend : std::string{};
        };
        require(pulled("KeyE") == "ぃ" && pulled("KeyK").empty(), "kana keys flick to their small kana");
        click(app, "KanaMode");
        require(pulled("KeyE") == "E" && pulled("KeyK") == "K",
                "in Latin mode, letters to their capitals");
        sink.events.clear();
        flick("KeyK", 1.1);
        flick("KeyE", 1.1);
        require(typed() == "KE", "and type them");
        click(app, "KanaMode");
    }
    {
        // The toolbar's switch pauses flicks: keys type on press again.
        app.apply({"en-us-full", "en-us", "graphite"});
        const auto toggle = [&] {
            for (const auto& control : app.view().controls) {
                if (control.id == "key-flicks-toggle") {
                    const double x = control.bounds.x + control.bounds.width / 2,
                                 y = control.bounds.y + control.bounds.height / 2;
                    app.down(2, x, y, now);
                    app.up(2, x, y);
                    return;
                }
            }
            throw std::runtime_error("no key flick switch");
        };
        require(app.view().key_flick_hints, "with flicks on, keys show their flick hints");
        toggle();
        require(!app.view().key_flick_hints, "paused, the hints go, as ㅃ over ㅂ would");
        sink.events.clear();
        const auto [x, y] = centre("Digit6");
        app.down(0, x, y, now);
        require(typed() == "6", "paused, a key types on press");
        app.move(0, x, y + 1.1 * height("Digit6"));
        app.up(0, x, y + 1.1 * height("Digit6"));
        require(typed() == "6", "and pulling it down types nothing more");
        toggle();
        sink.events.clear();
        flick("Digit6", 1.1);
        require(typed() == "^", "switched back on, it flicks again");
    }
    // Romaji composes lowercase: its letters don't flick, its digits do.
    app.apply({"en-us-full", "ja-romaji", "graphite"});
    flick("KeyK", 1.1);
    flick("KeyA", 0);
    require(app.view().preedit == "か", "a romaji letter types its romaji, flicked or not");
    click(app, "Escape");
}
// Pull distance: the pull a Shift character takes, in the key's own heights.
void key_flick_distances() {
    const auto path =
        fs::temp_directory_path() / ("framekeyboard-flick-distance-" + std::to_string(getpid()));
    fs::create_directories(path);
    struct Cleanup {
        fs::path path;
        ~Cleanup() { fs::remove_all(path); }
    } cleanup{path};
    // What a pull of each length types, for each saved distance.
    const std::vector<std::pair<std::string, std::string>> cases{
        {"", "6^^"}, {R"(,"key_flick_distance":0.5)", "^^^"}, {R"(,"key_flick_distance":2)", "66^"}};
    for (const auto& [saved, expected] : cases) {
        std::ofstream(path / "config.json")
            << R"({"schema_version":1,"active":{"layout":"en-us-full","language":"en-us","theme":"graphite"},)"
            << R"("key_flicks":true)" << saved << "}";
        Options options;
        options.config_dir = path;
        options.input = InputBackend::Ei;
        options.mode = Mode::Vr;
        options.target_language = "en-us";
        options.start_enabled = true;
        Sink sink;
        App app(options, sink);
        const auto view = app.view();
        const auto key = std::find_if(view.layout->keys.begin(), view.layout->keys.end(),
                                      [](const Key& k) { return k.action == "Digit6"; });
        const auto r = panel_rect(view, key->bounds);
        const double x = r.x + r.width / 2, y = r.y + r.height / 2;
        double now = 1;
        for (const double pull : {.6, 1.1, 2.1}) {
            app.down(0, x, y, now += .1);
            app.move(0, x, y + pull * r.height);
            app.up(0, x, y + pull * r.height);
        }
        std::string text;
        for (const auto& event : sink.events) {
            text += event;
        }
        const auto message =
            "pulls of .6, 1.1 and 2.1 key heights with" + saved + " type " + expected + ", not " + text;
        require(text == expected, message.c_str());
    }
    {
        // At 2.0x the bottom letter row has less room below it than the
        // pull: one to just inside the case's foot still makes the flick.
        std::ofstream(path / "config.json")
            << R"({"schema_version":1,"active":{"layout":"en-us-full","language":"en-us","theme":"graphite"},)"
            << R"("key_flicks":true,"key_flick_distance":2})";
        Options options;
        options.config_dir = path;
        options.input = InputBackend::Ei;
        options.mode = Mode::Vr;
        options.target_language = "en-us";
        options.start_enabled = true;
        Sink sink;
        App app(options, sink);
        const auto view = app.view();
        const auto key = std::find_if(view.layout->keys.begin(), view.layout->keys.end(),
                                      [](const Key& k) { return k.action == "Slash"; });
        const auto r = panel_rect(view, key->bounds);
        const auto foot = panel_case_bounds(view);
        require(r.y + r.height / 2 + 2 * r.height > foot.y + foot.height,
                "a 2.0x pull from the bottom letter row runs past the case");
        const double x = r.x + r.width / 2, y = r.y + r.height / 2, bottom = foot.y + foot.height - 2;
        app.down(0, x, y, 1);
        app.move(0, x, bottom);
        app.up(0, x, bottom);
        require(sink.events == std::vector<std::string>{"?"},
                "a pull to the case's foot types its Shift character");
    }
}
void unicode_input() {
    const auto path =
        fs::temp_directory_path() / ("framekeyboard-unicode-test-" + std::to_string(getpid()));
    fs::create_directories(path);
    struct Cleanup {
        fs::path path;
        ~Cleanup() { fs::remove_all(path); }
    } cleanup{path};
    Sink sink;
    Options options;
    options.config_dir = path;
    options.input = InputBackend::Ei;
    options.mode = Mode::Vr;
    options.start_enabled = true;
    // Deliberately no target-language declaration: characters are resolved locally.
    App app(options, sink);
    app.apply({"en-us-full", "ru-ru", "graphite"});
    click(app, "KeyQ");
    require(sink.events == std::vector<std::string>{"й"}, "Russian text independent of target layout");
    app.apply({"international-full", "de-de", "graphite"});
    sink.events.clear();
    click(app, "KeyY");
    click(app, "BracketLeft");
    click(app, "ShiftLeft");
    click(app, "KeyY");
    click(app, "CapsLock");
    click(app, "KeyY");
    click(app, "ShiftRight");
    click(app, "KeyY");
    click(app, "CapsLock");
    click(app, "AltRight");
    click(app, "KeyQ");
    require(sink.events == std::vector<std::string>{"z", "ü", "Z", "Z", "z", "@"},
            "local Shift, Caps and AltGr produce Unicode only");
    sink.events.clear();
    click(app, "Equal");
    require(sink.events.empty(), "dead accent waits locally");
    click(app, "KeyE");
    require(sink.events == std::vector<std::string>{"é"}, "dead acute composition");
    click(app, "Equal");
    click(app, "Escape");
    click(app, "KeyE");
    require(sink.events == std::vector<std::string>{"é", "e"},
            "Escape cancels pending accent without native event");
    sink.events.clear();
    click(app, "Numpad7");
    click(app, "NumLock");
    click(app, "Numpad7");
    require(sink.events == std::vector<std::string>{"102:1", "102:0", "7"},
            "numpad navigation and digits ignore system Num Lock");
    sink.events.clear();
    click(app, "Enter");
    click(app, "ArrowLeft");
    require(sink.events == std::vector<std::string>{"28:1", "28:0", "105:1", "105:0"},
            "Enter and arrows stay native");
    app.apply({"international-full", "fr-fr", "graphite"});
    sink.events.clear();
    click(app, "ControlLeft");
    click(app, "KeyQ");
    require(sink.events == std::vector<std::string>{"29:1", "30:1", "30:0", "29:0"},
            "AZERTY Ctrl+A uses displayed A, not physical Q");
    sink.events.clear();
    click(app, "ControlLeft");
    click(app, "Semicolon");
    require(sink.events == std::vector<std::string>{"29:1", "50:1", "50:0", "29:0"},
            "AZERTY Ctrl+M works from punctuation position");
    sink.events.clear();
    sink.accept = false;
    click(app, "KeyQ");
    click(app, "Tab", false);
    require(sink.events.empty(), "failed character commit blocks focus-changing Tab");
    sink.accept = true;
    click(app, "Enter");
    require(sink.events == std::vector<std::string>{"a"},
            "Enter retries pending text without submitting a form");
    sink.events.clear();
    const auto view = app.view();
    bool held = false;
    for (int y = 96; y < panel_height && !held; y += 4) {
        for (int x = 0; x < panel_width && !held; x += 4) {
            const auto* k = app.renderer.hit_key(view, x, y);
            if (k && k->action == "KeyQ") {
                held = app.down(5, x, y, 10);
            }
        }
    }
    require(held, "capture repeat test key");
    app.tick(10.51);
    app.tick(20);
    require(sink.events == std::vector<std::string>{"a", "a", "a"},
            "Unicode repeat is bounded with no backlog");
    app.cancel_pointer(5);
    app.tick(21);
    require(sink.events.size() == 3, "pointer cancellation stops Unicode repeat");
    app.set_interaction_active(false);
    click(app, "KeyQ", false);
    require(sink.events.size() == 3, "hidden keyboard blocks Unicode");
}
// Each national keymap types its own letters through Unicode: plain keys,
// AltGr levels and dead keys composed locally.
// Cangjie and Quick logic against a small table laid out as the system's are.
void table_engine() {
    const auto path =
        fs::temp_directory_path() / ("framekeyboard-table-test-" + std::to_string(getpid()) + ".db");
    struct Cleanup {
        fs::path path;
        ~Cleanup() { fs::remove(path); }
    } cleanup{path};
    const auto script = "import sqlite3,sys\n"
                        "c=sqlite3.connect(sys.argv[1])\n"
                        "c.execute('create table phrases(id integer primary key,tabkeys text,"
                        "phrase text,freq integer,user_freq integer)')\n"
                        "c.executemany('insert into phrases(tabkeys,phrase,freq,user_freq) "
                        "values(?,?,?,0)',[('a','日',10),('a','曰',5),('ab','明',90),('b','月',1),"
                        "('e','𠮷',1),('f','明日',1)]"
                        "+[('c',str(i),1) for i in range(60)]+[('c'+chr(97+i%26)+chr(97+i//26),"
                        "'x'+str(i),1) for i in range(120)]+[('d'+chr(97+i%26)+chr(97+i//26),"
                        "'y'+str(i),1) for i in range(120)])\n"
                        "c.commit()\n";
    const auto file = path.string() + ".py";
    std::ofstream(file) << script;
    const auto command = "python3 -I " + file + " " + path.string();
    const int result = std::system(command.c_str());
    fs::remove(file);
    if (result != 0 || !TableEngine::available(path)) {
        std::cout << "Table engine test skipped: no SQLite.\n";
        return;
    }
    TableEngine table(TableEngine::load(path), 2);
    table.type('a');
    require(table.preedit() == "日", "keys show as radicals");
    require(table.candidates() == std::vector<std::string>({"日", "曰", "明"}),
            "exact codes lead, then longer ones by frequency");
    table.cycle(1);
    require(table.selected() == 1 && table.text() == "曰", "the selection moves");
    table.cycle(-2);
    require(table.selected() == 2, "and wraps");
    table.type('z');
    require(table.candidates().empty() && table.text().empty() && table.has_reading(),
            "a reading that matches nothing has no text");
    table.type('b');
    require(table.preedit() == "日重", "the table's key limit holds");
    table.backspace();
    table.type('b');
    require(table.text() == "明" && table.preedit() == "日月", "a corrected reading finds it");
    table.choose(0);
    require(!table.has_reading() && !table.empty() && table.text() == "明", "choosing ends the reading");
    table.type('a');
    require(table.preedit() == "明日" && table.text() == "明日",
            "a choice not yet committed stays ahead of the next reading");
    table.type('z');
    require(table.text().empty() && table.preedit() == "明日重", "and waits while nothing matches");
    table.backspace();
    table.backspace();
    require(table.text() == "明" && !table.has_reading(), "Backspace returns to it");
    table.cancel();
    require(table.empty() && table.text().empty(), "cancel clears it");
    table.type('1');
    require(table.empty(), "only letters take part");
    table.type('c');
    require(table.candidates().size() == 60 && table.candidates().back() == "59",
            "a long list of exact matches is typed in full");
    table.cancel();
    table.type('d');
    require(table.candidates().size() == 50, "a prefix alone stops at enough to page through");
    table.cancel();
    for (const char ch : std::string("abe")) {
        table.type(ch);
        table.choose(0);
    }
    require(table.text() == "日月𠮷", "retained choices include four-byte Unicode characters");
    table.backspace();
    require(table.text() == "日月", "Backspace removes one complete retained code point");
    table.backspace();
    require(table.text() == "日", "earlier retained choices survive another Backspace");
    table.backspace();
    require(table.empty(), "Backspace can remove the final retained choice");

    constexpr std::size_t retained_limit = 1024;
    for (std::size_t i = 0; i < retained_limit - 1; ++i) {
        table.type('a');
        table.choose(0);
    }
    table.type('f');
    const auto before = table.preedit();
    const auto candidates = table.candidates();
    bool refused = false;
    try {
        table.choose(0); // This two-character choice would overflow the bound.
    } catch (const std::runtime_error&) {
        refused = true;
    }
    require(refused && table.preedit() == before && table.candidates() == candidates &&
                table.has_reading(),
            "overflow refuses the choice without losing its reading or accepted text");
    table.backspace(); // Remove only the unchosen reading.
    table.type('a');
    table.choose(0);
    require(static_cast<std::size_t>(g_utf8_strlen(table.text().c_str(), -1)) == retained_limit,
            "the last fitting retained character is accepted");
    const auto full = table.text();
    refused = false;
    try {
        table.type('a');
    } catch (const std::runtime_error&) {
        refused = true;
    }
    require(refused && !table.has_reading() && table.text() == full,
            "a full retained buffer stays ready for an explicit commit");
    table.backspace();
    table.type('b');
    table.choose(0);
    require(g_utf8_validate(table.text().c_str(), -1, nullptr) && table.text().ends_with("月") &&
                static_cast<std::size_t>(g_utf8_strlen(table.text().c_str(), -1)) == retained_limit,
            "shortening full text frees room without corrupting UTF-8");
    table.cancel();
    require(!TableEngine::available(path.string() + ".missing"), "a missing table is unavailable");
}
// Caps Lock is the keyboard's state, whatever a layout does with its key, and
// every dead key shows its accent.
void locks_and_accents(const Profiles& profiles) {
    const auto find = [](const Layout& layout, const std::string& id) -> const Key& {
        return *std::find_if(layout.keys.begin(), layout.keys.end(),
                             [&](const Key& key) { return key.id == id; });
    };
    const auto& us = profiles.layouts.at("en-us-full");
    LanguageMap colemak(profiles.languages.at("en-us-colemak"));
    require(colemak.symbol(find(us, "KeyA"), {}, true, false) == XKB_KEY_A,
            "Caps Lock works on a layout that makes its key a Backspace");
    require(colemak.legend(find(us, "KeyA"), {}, true, false) == "A", "and the keys show it");
    LanguageMap english(profiles.languages.at("en-us"));
    require(english.symbol(find(us, "KeyA"), {key_code("ShiftLeft")}, true, false) == XKB_KEY_a,
            "Shift still undoes it");
    LanguageMap serbian(profiles.languages.at("sr-rs"));
    const std::set<int> altgr{key_code("AltRight")};
    require(serbian.legend(find(us, "Digit8"), altgr, false, false) == "◌̏" &&
                serbian.legend(find(us, "Digit0"), altgr, false, false) == "◌̑",
            "a dead accent shows on its key, not the digit");
}
void national_keymaps(const Profiles& profiles) {
    const auto path =
        fs::temp_directory_path() / ("framekeyboard-national-test-" + std::to_string(getpid()));
    fs::create_directories(path);
    struct Cleanup {
        fs::path path;
        ~Cleanup() { fs::remove_all(path); }
    } cleanup{path};
    Sink sink;
    Options options;
    options.config_dir = path;
    options.input = InputBackend::Ei;
    options.mode = Mode::Vr;
    options.start_enabled = true;
    App app(options, sink);
    struct Case {
        const char* language;
        const char* layout;
        // Keys in order; "Shift+" and "AltGr+" latch those modifiers first.
        std::vector<std::string> keys;
        std::vector<std::string> typed;
    };
    const std::vector<Case> cases{
        // Keyboard options of a language: the letters move, its own stay.
        {"fr-be", "international-full", {"KeyQ", "KeyW", "Digit2", "Semicolon"}, {"a", "z", "é", "m"}},
        {"nl-be", "international-full", {"KeyQ", "KeyW", "Semicolon"}, {"a", "z", "m"}},
        {"fr-fr-qwerty", "en-us-full", {"KeyQ", "KeyW", "Quote", "KeyE"}, {"q", "w", "é"}},
        {"de-de-qwerty", "en-us-full", {"KeyY", "KeyZ", "AltGr+KeyA"}, {"y", "z", "ä"}},
        {"cs-cz-qwerty", "international-full", {"KeyY", "KeyZ", "Digit2"}, {"y", "z", "ě"}},
        {"sk-sk-qwerty", "international-full", {"KeyY", "KeyZ", "Digit3"}, {"y", "z", "š"}},
        {"hu-hu-qwerty", "international-full", {"KeyY", "KeyZ"}, {"y", "z"}},
        {"hr-hr-qwerty", "en-us-full", {"KeyY", "KeyZ", "AltGr+BracketLeft"}, {"y", "z", "š"}},
        {"pl-pl-qwertz", "international-full", {"KeyY", "KeyZ"}, {"z", "y"}},
        {"tr-tr-f", "international-full", {"KeyQ", "KeyW", "KeyE"}, {"f", "g", "ğ"}},
        {"en-us-dvorak", "en-us-full", {"KeyS", "KeyD", "KeyJ", "Semicolon"}, {"o", "e", "h", "s"}},
        {"en-us-colemak", "en-us-full", {"KeyS", "KeyD", "KeyJ", "KeyK"}, {"r", "s", "n", "e"}},
        {"en-us-colemak-dh",
         "en-us-full",
         {"KeyS", "KeyG", "KeyH", "KeyC", "KeyB", "KeyM"},
         {"r", "g", "m", "d", "z", "h"}},
        {"en-us-intl", "en-us-full", {"KeyQ", "Quote", "KeyE"}, {"q", "é"}},
        {"bg-bg", "en-us-full", {"KeyD", "KeyF", "KeyJ"}, {"а", "о", "т"}},
        {"bg-bg-phonetic", "en-us-full", {"KeyQ", "KeyW", "KeyA"}, {"ч", "ш", "а"}},
        {"bg-bg-traditional", "en-us-full", {"KeyQ", "KeyW", "KeyA"}, {"я", "в", "а"}},
        {"pt-pt", "international-full", {"KeyQ", "Semicolon"}, {"q", "ç"}},
        {"es-419", "international-full", {"KeyQ", "Semicolon"}, {"q", "ñ"}},
        {"de-ch",
         "international-full",
         {"KeyY", "Semicolon", "Quote", "BracketLeft"},
         {"z", "ö", "ä", "ü"}},
        {"fr-ch",
         "international-full",
         {"KeyY", "Semicolon", "Quote", "BracketLeft"},
         {"z", "é", "à", "è"}},
        {"ca-es", "international-full", {"KeyQ", "Semicolon"}, {"q", "ñ"}},
        {"sr-rs", "en-us-full", {"KeyQ", "KeyW", "KeyA"}, {"љ", "њ", "а"}},
        {"sr-rs-latin",
         "en-us-full",
         {"KeyY", "BracketLeft", "Semicolon", "Quote"},
         {"z", "š", "č", "ć"}},
        {"fa-ir", "en-us-full", {"KeyQ", "KeyA"}, {"ض", "ش"}},
        {"fil-ph", "en-us-full", {"KeyQ", "AltGr+KeyN"}, {"q", "ñ"}},
        {"is-is", "international-full", {"Semicolon", "BracketLeft", "Slash"}, {"æ", "ð", "þ"}},
        {"ka-ge", "en-us-full", {"KeyQ", "KeyA"}, {"ქ", "ა"}},
        {"hy-am", "international-full", {"KeyQ", "KeyA"}, {"ճ", "ջ"}},
        {"kk-kz", "international-full", {"KeyQ", "Digit2"}, {"й", "ә"}},
        {"az-az", "international-full", {"KeyQ", "BracketRight", "Quote"}, {"q", "ğ", "ə"}},
        {"mk-mk", "international-full", {"KeyQ", "KeyA"}, {"љ", "а"}},
        {"sq-al", "en-us-full", {"KeyY", "Semicolon", "BracketLeft"}, {"z", "ë", "ç"}},
        // Latching Shift keeps the pending accent for the capital.
        {"de-de", "international-full", {"Equal", "Shift+KeyE"}, {"É"}},
        {"tr-tr",
         "international-full",
         {"KeyI", "Shift+Quote", "BracketLeft", "Semicolon", "Comma"},
         {"ı", "İ", "ğ", "ş", "ö"}},
        {"pl-pl",
         "en-us-full",
         {"AltGr+KeyA", "AltGr+KeyZ", "AltGr+KeyX", "AltGr+KeyL", "Shift+AltGr+KeyS"},
         {"ą", "ż", "ź", "ł", "Ś"}},
        {"cs-cz",
         "international-full",
         {"Digit2", "Shift+Equal", "KeyD", "Equal", "KeyO", "Shift+Backquote", "KeyU", "Shift+Equal",
          "Shift+KeyD"},
         {"ě", "ď", "ó", "ů", "Ď"}},
        {"sk-sk",
         "international-full",
         {"Digit2", "Digit3", "BracketRight", "Shift+Equal", "KeyD"},
         {"ľ", "š", "ä", "ď"}},
        {"hu-hu",
         "international-full",
         {"Backquote", "Digit0", "BracketLeft", "Backslash", "IntlBackslash", "AltGr+Digit0", "KeyO"},
         {"0", "ö", "ő", "ű", "í", "ő"}},
        {"ro-ro",
         "international-full",
         {"BracketLeft", "Semicolon", "Quote", "Backquote"},
         {"ă", "ș", "ț", "„"}},
        {"hr-hr",
         "international-full",
         {"BracketLeft", "Semicolon", "Quote", "BracketRight", "Backslash"},
         {"š", "č", "ć", "đ", "ž"}},
        {"sl-si", "international-full", {"BracketLeft", "Semicolon", "Backslash"}, {"š", "č", "ž"}},
        {"et-ee", "international-full", {"BracketRight", "Backquote", "KeyS"}, {"õ", "š"}},
        {"lv-lv",
         "en-us-full",
         {"AltGr+KeyA", "AltGr+KeyG", "AltGr+KeyC", "Shift+AltGr+KeyN"},
         {"ā", "ģ", "č", "Ņ"}},
        {"lt-lt", "en-us-full", {"Digit1", "Digit2", "Equal"}, {"ą", "č", "ž"}},
        {"sv-se",
         "international-full",
         {"BracketLeft", "Semicolon", "Quote", "Equal", "KeyE"},
         {"å", "ö", "ä", "é"}},
        {"fi-fi",
         "international-full",
         {"BracketLeft", "Semicolon", "AltGr+Backslash", "KeyS"},
         {"å", "ö", "š"}},
        {"da-dk", "international-full", {"Semicolon", "Quote", "BracketLeft"}, {"æ", "ø", "å"}},
        {"nb-no",
         "international-full",
         {"Semicolon", "Quote", "BracketLeft", "Shift+Equal", "KeyE"},
         {"ø", "æ", "å", "è"}},
        {"fr-ca",
         "international-full",
         {"BracketLeft", "KeyE", "Quote", "KeyA", "BracketRight", "KeyC", "Slash", "IntlBackslash"},
         {"ê", "à", "ç", "é", "«"}},
        // The apostrophe stays plain, so "zo'n" is not composed into ń.
        {"nl-nl",
         "en-us-full",
         {"AltGr+KeyE", "Shift+AltGr+Quote", "KeyE", "Quote", "KeyN"},
         {"é", "ë", "'", "n"}},
        {"el-gr",
         "en-us-full",
         {"KeyA", "Semicolon", "KeyA", "KeyW", "Shift+Semicolon", "KeyI", "Semicolon", "Shift+Semicolon",
          "KeyI"},
         {"α", "ά", "ς", "ϊ", "ΐ"}},
        // A dead tone before the letter composes; the plain tone key after it combines.
        {"vi-vn",
         "en-us-full",
         {"Digit1", "AltGr+Digit8", "Digit2", "KeyA", "Digit8", "BracketLeft", "Digit0"},
         {"ă", "ấ", "a", "́", "ư", "đ"}},
        {"he-il", "en-us-full", {"KeyA", "KeyT", "Shift+Digit9"}, {"ש", "א", ")"}},
        {"ar", "international-full", {"KeyA", "KeyH", "KeyB", "Shift+Digit9"}, {"ش", "ا", "لا", ")"}},
        {"hi-in",
         "international-full",
         {"KeyK", "KeyD", "KeyE", "KeyJ", "Digit1"},
         {"क", "्", "ा", "र", "१"}},
        {"th-th", "international-full", {"KeyA", "KeyD", "KeyY"}, {"ฟ", "ก", "ั"}},
        {"id-id", "en-us-full", {"KeyA", "Quote"}, {"a", "'"}},
        {"ms-my", "en-us-full", {"KeyA", "Quote"}, {"a", "'"}},
    };
    for (const auto& test : cases) {
        validate_selection(profiles, {test.layout, test.language, "graphite"});
        app.apply({test.layout, test.language, "graphite"});
        sink.events.clear();
        for (const auto& step : test.keys) {
            std::string rest = step;
            for (const auto& [prefix, modifier] :
                 {std::pair<std::string, std::string>{"Shift+", "ShiftLeft"}, {"AltGr+", "AltRight"}}) {
                if (rest.starts_with(prefix)) {
                    click(app, modifier);
                    rest.erase(0, prefix.size());
                }
            }
            click(app, rest);
        }
        if (sink.events != test.typed) {
            std::string got;
            for (const auto& event : sink.events) {
                got += " " + event;
            }
            throw std::runtime_error(std::string(test.language) + " typed" + got);
        }
    }
    for (const auto& [id, language] : profiles.languages) {
        // ABNT2 and JIS languages need keys of their own layouts.
        if (language.input_method != "xkb" ||
            std::any_of(language.required_keys.begin(), language.required_keys.end(),
                        [](const std::string& name) { return name != "IntlBackslash"; })) {
            continue;
        }
        // Every other keymap language fits the international layout, and the
        // US layout exactly when it needs no extra key.
        validate_selection(profiles, {"international-full", id, "graphite"});
        bool us = true;
        try {
            validate_selection(profiles, {"en-us-full", id, "graphite"});
        } catch (const std::exception&) {
            us = false;
        }
        require(us == language.required_keys.empty(), "only languages needing a key are dimmed on US");
        // No letter or digit key is left without a legend of its own.
        LanguageMap map(language);
        for (const auto& k : profiles.layouts.at("international-full").keys) {
            if (k.action.starts_with("Key") || k.action.starts_with("Digit")) {
                require(LanguageMap::printable(map.symbol(k, {}, false, false)),
                        "every letter and digit key types something");
            }
        }
        require(map.right_to_left() == (id == "ar" || id == "fa-ir" || id == "he-il"),
                "Arabic, Persian and Hebrew legends are laid out right to left");
    }
}
void input_gate_recovery() {
    Sink sink;
    OutputController gate(sink);
    gate.set_enabled(true);
    gate.send(KEY_BACKSPACE, 1);
    gate.set_enabled(false);
    gate.send(KEY_BACKSPACE, 2);
    gate.send(KEY_A, 1);
    gate.send(KEY_A, 0);
    gate.send(KEY_BACKSPACE, 0);
    gate.send(KEY_BACKSPACE, 0);
    require(sink.events == std::vector<std::string>{"14:1", "14:0"},
            "disabled gate releases only owned keys and drops downs and repeats");

    const auto path =
        fs::temp_directory_path() / ("framekeyboard-gate-test-" + std::to_string(getpid()));
    fs::create_directories(path);
    struct Cleanup {
        fs::path path;
        ~Cleanup() { fs::remove_all(path); }
    } cleanup{path};
    Options options;
    options.config_dir = path;
    options.input = InputBackend::Ei;
    options.mode = Mode::Vr;
    options.start_enabled = true;
    App app(options, sink);
    sink.events.clear();
    bool pressed = false;
    for (int y = 96; y < panel_height && !pressed; y += 4) {
        for (int x = 0; x < panel_width && !pressed; x += 4) {
            const auto* hit = app.renderer.hit_key(app.view(), x, y);
            if (hit && hit->action == "Backspace") {
                require(app.down(0, x, y, 1), "hold Backspace before text loss");
                sink.available = false;
                app.tick(2);
                app.up(0, x, y);
                app.cancel();
                pressed = true;
            }
        }
    }
    require(pressed && sink.events == std::vector<std::string>{"14:1", "14:0"},
            "text loss releases Backspace before disabling input and stops repeats");
    click(app, "ArrowLeft");
    require(sink.events.size() == 2, "disabled key press and release send nothing");

    sink.available = true;
    app.tick(3);
    app.apply({"ja-jis-full", "ja-romaji", "graphite"});
    click(app, "KeyK");
    const auto preedit = app.view().preedit;
    require(!preedit.empty(), "composition exists before text loss");
    sink.available = false;
    app.tick(4);
    require(app.view().preedit == preedit, "text loss retains composition for retry");
}
// A shell preview builds its engine on a worker thread while the keyboard
// types with its own. Both share module and engine state; creating, typing
// and destroying them at once, including the last Pinyin engine ending as the
// other thread makes a new one, must neither race nor crash.
void concurrent_engines(const std::string& method, const std::string& keys) {
    std::exception_ptr failure;
    std::mutex failure_mutex;
    auto work = [&] {
        try {
            for (int i = 0; i < (method.starts_with("chinese-") ? 2 : 20); ++i) {
                CjkComposer composer(method);
                type(composer, keys);
                require(!composer.empty() && !composer.preedit().empty(), "each thread composes");
                (void)composer.candidates();
                composer.cancel();
            }
        } catch (...) {
            std::lock_guard lock(failure_mutex);
            failure = failure ? failure : std::current_exception();
        }
    };
    std::thread preview(work);
    work();
    preview.join();
    if (failure) {
        std::rethrow_exception(failure);
    }
}
void engines(const std::string& group = "") {
    if (group != "--chinese") {
        if (CjkComposer::supported("korean-2set")) {
            CjkComposer korean("korean-2set");
            type(korean, "gksrmf");
            require(korean.text() == "한글" && korean.finished() == "한",
                    "two-set Korean finishes 한 as 글 starts");
            korean.drop_finished();
            require(korean.text() == "글", "a sent syllable leaves only the open one");
            korean.backspace();
            require(korean.text() == "그", "Korean final-consonant backspace");
            korean.cancel();
            type(korean, "rkrk");
            require(korean.text() == "가가" && korean.finished() == "가",
                    "Korean trailing consonant moves to next syllable");
            korean.backspace();
            require(korean.text() == "가ㄱ", "Backspace edits only the open syllable");
            korean.cancel();
            type(korean, "ekfr");
            korean.backspace();
            require(korean.text() == "달", "Backspace takes one jamo of a double final");
            korean.cancel();
            type(korean, "Rk");
            require(korean.text() == "까", "Korean Shift doubles consonant");
            korean.cancel();
            for (int i = 0; i < 31; ++i) {
                type(korean, "rk");
            }
            bool refused = false;
            try {
                korean.type('r');
            } catch (const UiError&) {
                refused = true;
            }
            require(refused && g_utf8_strlen(korean.finished().c_str(), -1) == 30,
                    "ordinary Hangul output still bounds the undelivered prefix");
        } else {
            require(!std::getenv("FRAMEKEYBOARD_TEST_CJK_REQUIRED"), "Korean engine required");
            std::cout << "Korean integration skipped: build lacks libhangul\n";
        }
    }
    if (group != "--korean") {
        // The real tables on a system that has them, or in
        // FRAMEKEYBOARD_TEST_TABLE_DIRECTORY; the fixture test covers logic.
        require(
            !std::getenv("FRAMEKEYBOARD_TEST_TABLE_DIRECTORY") ||
                (CjkComposer::supported("chinese-cangjie") && CjkComposer::supported("chinese-quick")),
            "the given tables open");
        if (CjkComposer::supported("chinese-cangjie")) {
            CjkComposer cangjie("chinese-cangjie");
            type(cangjie, "cnkq");
            require(cangjie.preedit() == "金弓大手" && cangjie.text() == "鍵",
                    "Cangjie looks up a code");
            cangjie.choose(0);
            require(!cangjie.has_reading() && cangjie.text() == "鍵", "a choice ends the reading");
            cangjie.cancel();
        }
        if (CjkComposer::supported("chinese-quick")) {
            CjkComposer quick("chinese-quick");
            type(quick, "cq");
            const auto keys = quick.candidates();
            require(std::find(keys.begin(), keys.end(), "鍵") != keys.end(), "Quick looks up two keys");
            const auto first = keys.front();
            type(quick, "a");
            require(quick.finished() == first && quick.preedit() == first + "日",
                    "a third Quick key types the highlighted character and starts the next code");
            quick.cancel();
            // Local replacements may be longer than the external receiver's queue.
            type(quick, "cqa");
            quick.retain_editor_prefix(DictationEditor::hard_limit);
            quick.backspace();
            for (int i = 0; i < 1024; ++i) {
                type(quick, "cq");
            }
            quick.choose(0);
            require(g_utf8_strlen(quick.text().c_str(), -1) == 1025,
                    "a long local correction can keep a prefix beyond the ordinary output bound");
            quick.cancel();
        }
        if (CjkComposer::supported("chinese-pinyin-simplified")) {
            for (const auto& method : {"chinese-pinyin-simplified", "chinese-pinyin-traditional"}) {
                CjkComposer chinese(method);
                type(chinese, "nihao");
                require(chinese.text() == "你好", "Pinyin phrase conversion");
                require(!chinese.candidates().empty(), "Chinese candidates");
                require(chinese.candidates().size() <= 5,
                        "the release decoder offers up to five sentences");
                chinese.choose(0);
                require(!chinese.has_reading() && chinese.text() == "你好",
                        "a Pinyin selection is ready to commit");
                chinese.cancel();
                type(chinese, "nihao");
                chinese.backspace();
                auto spelling = chinese.preedit();
                std::erase(spelling, ' ');
                require(spelling == "niha", "Backspace edits the Pinyin spelling");
                chinese.cancel();
                type(chinese, "zhongguo");
                const std::string expected =
                    std::string(method).ends_with("simplified") ? "中国" : "中國";
                require(chinese.text() == expected, "Simplified/Traditional conversion");
                chinese.cycle(1);
                require(chinese.selected() == 1, "candidate navigation");
                chinese.cycle(-1);
                require(chinese.text() == expected, "candidate restoration");
            }
        } else {
            require(!std::getenv("FRAMEKEYBOARD_TEST_CJK_REQUIRED"), "Chinese engine required");
            std::cout << "Chinese integration skipped: build lacks the model module\n";
        }
    }
}
// Model order is pinned for both default 15M packs. Learning
// tests use the actual public composer and keep historical engines' files intact.
void chinese_engines() {
    auto pattern = (fs::temp_directory_path() / "framekeyboard-model-learning-XXXXXX").string();
    std::vector<char> name(pattern.begin(), pattern.end());
    name.push_back('\0');
    const auto* created = mkdtemp(name.data());
    require(created != nullptr, "a unique model-learning fixture can be created");
    const fs::path dir = created;
    fs::create_directories(dir / "libime");
    std::ofstream(dir / "libime/user.dict") << "legacy sentinel";
    struct Cleanup {
        fs::path dir;
        ~Cleanup() { fs::remove_all(dir); }
    } cleanup{dir};
    struct Case {
        const char* method;
        const char* keys;
        std::vector<std::string> expected;
    };
    const std::vector<Case> cases{
        {"chinese-pinyin-simplified", "nihao", {"你好", "你号", "你耗", "你豪", "你毫"}},
        {"chinese-zhuyin", "su3cl3", {"你好", "妳好", "擬好", "你郝", "妳郝"}},
        {"chinese-pinyin-traditional", "nihao", {"你好", "妳好", "你號", "你豪", "兒好"}}};
    for (const auto& test : cases) {
        std::string choice;
        std::vector<std::string> original;
        {
            CjkComposer composer(test.method, dir);
            require(composer.engine() == "models", "phonetic input uses only the standalone module");
            type(composer, test.keys);
            const auto candidates = composer.candidates();
            original = candidates;
            require(candidates.size() >= 2 && candidates.size() <= 5,
                    "both packs offer bounded ranked alternatives");
            if (!test.expected.empty()) {
                require(candidates == test.expected,
                        "candidate order matches the fixture for the selected decoder");
            }
            choice = candidates[1];
            composer.choose(1);
            composer.committed(false);
            CjkComposer::save_learning();
            require(!fs::exists(dir / "models-v1" / (std::string(test.method) + ".tsv")),
                    "a refused or private commit learns nothing");
            auto abandoned = composer.snapshot_learning();
            abandoned.reset();
            composer.committed(true);
            CjkComposer::save_learning();
            require(fs::exists(dir / "models-v1" / (std::string(test.method) + ".tsv")),
                    "confirmed selection persists in the new format");
            composer.cancel();
            type(composer, test.keys);
            require(composer.candidates().front() == choice,
                    "confirmed selections promote the exact reading");
        }
        {
            CjkComposer reloaded(test.method, dir);
            type(reloaded, test.keys);
            require(reloaded.candidates().front() == choice, "selection learning survives restart");
            CjkComposer::clear_learning(dir);
            fs::remove_all(dir / "models-v1");
            reloaded.cancel();
            type(reloaded, test.keys);
            CjkComposer::save_learning();
            require(reloaded.candidates() == original,
                    "Clear restores the selected backend's original ranking in a live composer");
        }
    }
    {
        CjkComposer simplified("chinese-pinyin-simplified");
        simplified.set_table_context("这件");
        type(simplified, "shi");
        require(simplified.candidates() == std::vector<std::string>{"事", "是", "时", "十", "士"},
                "Simplified ranking consumes delivered context");
        const auto shown = simplified.candidates();
        simplified.clear_table_context();
        require(simplified.candidates() == shown,
                "context invalidation keeps a presented candidate identity");
        simplified.cancel();
        type(simplified, "shi");
        require(simplified.candidates().front() == "是", "future lookups use cleared context");
    }
    {
        CjkComposer traditional("chinese-zhuyin");
        traditional.set_table_context("這件");
        type(traditional, "g4");
        require(traditional.candidates() == std::vector<std::string>{"事", "是", "式", "世", "飾"},
                "Traditional ranking consumes delivered context");
        traditional.cancel();
        traditional.clear_table_context();
        {
            const auto* selected = std::getenv("FRAMEKEYBOARD_ZHUYIN_SEARCH");
            struct RestoreSearch {
                std::optional<std::string> value;
                ~RestoreSearch() {
                    if (value) {
                        setenv("FRAMEKEYBOARD_ZHUYIN_SEARCH", value->c_str(), 1);
                    } else {
                        unsetenv("FRAMEKEYBOARD_ZHUYIN_SEARCH");
                    }
                }
            } restore{selected ? std::optional<std::string>(selected) : std::nullopt};
            setenv("FRAMEKEYBOARD_ZHUYIN_SEARCH", "reference", 1);
            CjkComposer release("chinese-zhuyin");
            type(release, "su3cl3");
            require(release.candidates() ==
                        std::vector<std::string>{"你好", "妳好", "擬好", "你郝", "妳郝"},
                    "the explicit release control preserves its exact complete candidate order");
            release.cancel();
            type(release, "tj/6fu/4"); // ㄔㄨㄥˊ ㄑㄧㄥˋ
            require(release.candidates() ==
                        std::vector<std::string>{"重慶", "崇慶", "蟲慶", "重罄", "重磬"},
                    "release precision preserves all five ranked Traditional candidates");
        }
        type(traditional, "a93");
        require(traditional.candidates() == std::vector<std::string>{"買"},
                "Zhuyin tones constrain candidate characters");
        traditional.cancel();
        type(traditional, "su3cl3");
        traditional.move(-1);
        require(traditional.highlight() && traditional.highlight()->caret == 3,
                "Zhuyin cursor moves between syllables");
        traditional.delete_forward();
        require(traditional.text() == "你", "Delete removes the following syllable");
        type(traditional, "cl3");
        traditional.move(-1);
        traditional.insert_symbol('<', "，");
        require(traditional.text() == "你，好", "punctuation is inserted at the composition cursor");
        traditional.backspace();
        require(traditional.text() == "你好", "Backspace removes cursor punctuation");
        traditional.cancel();
        type(traditional, "1m");
        require(traditional.takes_space(), "an invalid open syllable stays editable");
        require(!traditional.insert_symbol('<', "，"),
                "invalid syllables cannot be silently committed by punctuation");
        traditional.cancel_open();
        require(traditional.empty(), "Escape drops only the invalid open syllable");
    }
    for (const auto* spelling :
         {"xian", "xi'an", "tiananmen", "tian'an'men", "lvyou", "lveyang", "yinyue"}) {
        CjkComposer traditional("chinese-pinyin-traditional");
        type(traditional, spelling);
        require(!traditional.candidates().empty(),
                "Traditional Pinyin accepts alternative boundaries, ü and unknown tones");
        for (const auto& candidate : traditional.candidates()) {
            require(candidate.find("˙") == std::string::npos,
                    "tone symbols never leak into Traditional Pinyin output");
        }
    }
    {
        fs::create_directories(dir / "models-v1");
        const auto file = dir / "models-v1/chinese-pinyin-simplified.tsv";
        std::ofstream(file) << "unrecognized personal history";
        {
            CjkComposer composer("chinese-pinyin-simplified", dir);
            type(composer, "nihao");
            composer.choose(1);
            composer.committed(true);
            CjkComposer::save_learning();
        }
        std::ifstream in(file);
        std::string unchanged;
        std::getline(in, unchanged);
        require(unchanged == "unrecognized personal history",
                "unrecognized personal history is preserved without overwriting");
    }
    for (const auto* retired : {"libime", "mcbopomofo", "pinyin", "pyzy", "chewing"}) {
        setenv("FRAMEKEYBOARD_CHINESE_ENGINE", retired, 1);
        CjkComposer composer("chinese-pinyin-simplified");
        require(composer.engine() == "models", "old experimental environment cannot disable the model");
    }
    unsetenv("FRAMEKEYBOARD_CHINESE_ENGINE");
    require(
        [](const fs::path& file) {
            std::ifstream in(file);
            std::string text;
            std::getline(in, text);
            return text == "legacy sentinel";
        }(dir / "libime/user.dict"),
        "migration leaves historical learning files untouched");
}
// The simulator's --chinese-candidates: each method by the line's script, then
// every engine where it has the method.
void chinese_report() {
    const auto report = [](const ChineseCandidatesOptions& options) {
        std::istringstream readings("nihao\n# a note\n\nㄋㄧˇ ㄏㄠˇ\n");
        std::ostringstream out;
        report_chinese_candidates(readings, out, options);
        return out.str();
    };
    for (const auto* method :
         {"chinese-pinyin-simplified", "chinese-pinyin-traditional", "chinese-zhuyin"}) {
        CjkComposer composer(method);
        const std::string keys = composer.phonetic_keys() ? "g4ru,4" : "shijie";
        type(composer, keys);
        composer.set_candidate_list(true);
        const auto choices = composer.candidates();
        require(choices.size() == 50, "the probe fixture has fifty distinct keyboard choices");
        for (size_t count : {1, 5, 12, 50}) {
            std::istringstream input(keys + "\n");
            std::ostringstream output;
            report_chinese_candidates(input, output, {{method}, {}, count});
            std::string expected = "[";
            for (size_t i = 0; i < count; ++i) {
                expected += (i ? " | " : "") + choices[i];
            }
            expected += count == 1 ? " | … 4 more]" : count == 12 ? " | … 38 more]" : "]";
            require(output.str().find(expected) != std::string::npos,
                    "candidate report follows the requested length and keyboard order");
        }
    }
    for (const bool automatic : {true, false}) {
        ChineseCandidatesOptions options;
        if (!automatic) {
            options.methods = {"chinese-zhuyin"};
        }
        std::istringstream input(std::string(14, 's') + "\xe3\n\xf0\x9f\x92\nㄋㄧˇ ㄏㄠˇ\n");
        std::ostringstream output;
        report_chinese_candidates(input, output, options);
        require(output.str().starts_with("(invalid UTF-8)\n(invalid UTF-8)\nㄋㄧˇ ㄏㄠˇ\n") &&
                    output.str().find("你好") != std::string::npos,
                "malformed final characters are rejected without consuming the next line");
    }
    const auto plain = report({});
    require(plain.find("# a note\n\n") != std::string::npos, "notes and empty lines are copied");
    require(plain.find("  chinese-pinyin-simplified (") != std::string::npos &&
                plain.find("  chinese-pinyin-traditional (") != std::string::npos,
            "a Latin line is typed with both Pinyin methods");
    const auto zhuyin = plain.find("ㄋㄧˇ ㄏㄠˇ\n  chinese-zhuyin (");
    require(zhuyin != std::string::npos && plain.find("你好", zhuyin) != std::string::npos,
            "Zhuyin symbols are typed as Zhuyin, and convert");
    const auto all = report({{}, {"models"}, 3});
    require(all.find("(models)") != std::string::npos, "the model report names its retained engine");
    require(!std::getenv("FRAMEKEYBOARD_CHINESE_ENGINE"), "the report puts the engine choice back");
}
// Overflow text still belongs to the composer until the output accepts it.
void chinese_pending_front() {
    for (const auto* method : {"chinese-pinyin-simplified", "chinese-zhuyin"}) {
        if (!CjkComposer::supported(method)) {
            continue;
        }
        CjkComposer composer(method);
        if (composer.has_cursor()) {
            for (int i = 0; i < 30; ++i) {
                type(composer, "a93");
            }
            require(composer.insert_symbol('<', "，"), "punctuation fits after a long Zhuyin reading");
        } else {
            type(composer, "wojintianwanshangyaoqupengyoujiachifan");
            require(composer.finished().empty(),
                    "a normal sentence past 30 keys must stay editable");
            type(composer, "wojintianwanshangyaoqupengyoujiachifan");
        }
        const auto pending = composer.finished();
        require(!pending.empty(), "the long reading produces an unsent prefix");
        for (int i = 0; i < 100 && composer.preedit() != pending; ++i) {
            composer.backspace();
        }
        require(composer.text() == pending && !composer.empty(),
                "deleting the remaining reading keeps the unsent prefix committable");
        composer.backspace();
        require(utf8_length(composer.text()) + 1 == utf8_length(pending),
                "Backspace can edit the last character of an unsent prefix");
        composer.drop_finished();
        require(composer.empty(), "acknowledging the prefix empties the composer");
    }
    if (CjkComposer::supported("chinese-zhuyin")) {
        Options options;
        options.input = InputBackend::Ei;
        options.mode = Mode::Vr;
        options.start_enabled = true;
        Sink sink;
        App app(options, sink);
        app.apply({"en-us-full", "zh-tw-zhuyin", "graphite"});
        for (int i = 0; i < 30; ++i) {
            for (const auto* action : {"KeyA", "Digit9", "Digit3"}) {
                click(app, action);
            }
        }
        sink.accept = false;
        click(app, "ShiftLeft");
        click(app, "Comma");
        require(sink.events.empty() && utf8_length(app.view().preedit) == 31,
                "a receiver-refused punctuation overflow remains wholly in the reading");
        click(app, "ArrowLeft");
        click(app, "Delete");
        require(sink.events.empty() && utf8_length(app.view().preedit) == 30,
                "Delete can remove punctuation after a receiver-refused chunk");
        click(app, "Escape");
        const auto prefix = app.view().preedit;
        require(utf8_length(prefix) == 10 && sink.events.empty(),
                "Esc removes the editable tail and preserves only the refused chunk");
        sink.accept = true;
        click(app, "Enter");
        require(sink.events == std::vector<std::string>{prefix} && app.view().preedit.empty(),
                "explicit retry delivers the refused chunk exactly once after Delete");
    }
}
// Chinese keys as a PC input method's: Chinese punctuation after the reading,
// plain . , : after a digit, Pinyin's letters as typed with Enter, Shift
// letters at once, and - = paging the candidates.
// A terminal the output detects, with no shell hint, learns nothing (R138).
// Drive context through the output receipts used by the keyboard, including
// the change of destination between two otherwise identical readings.
void chinese_delivered_context() {
    struct WindowSink : Sink {
        std::uint32_t window{17};
        std::uint32_t focused_window() const override { return window; }
    } sink;
    Options options;
    options.input = InputBackend::Ei;
    options.mode = Mode::Vr;
    options.target_language = "en-us";
    options.start_enabled = true;
    App app(options, sink);
    app.apply({"en-us-full", "zh-cn-pinyin", "graphite"});
    for (const auto* key : {"KeyZ","KeyH","KeyE","KeyJ","KeyI","KeyA","KeyN","Space",
                            "KeyS","KeyH","KeyI","Space"}) click(app,key);
    require(sink.events == std::vector<std::string>{"这件","事"},
            "preceding text received in the same field changes the chosen homophone");
    ++sink.window;
    app.tick(monotonic_seconds());
    for (const auto* key : {"KeyS","KeyH","KeyI","Space"}) click(app,key);
    require(sink.events.back()=="是","a new destination starts with empty Chinese context");
}
void missing_restored_pack() {
    const auto path = fs::temp_directory_path() / ("framekeyboard-restore-" + std::to_string(getpid()));
    fs::create_directories(path);
    struct Cleanup {
        fs::path path;
        ~Cleanup() { fs::remove_all(path); }
    } cleanup{path};
    Options options;
    options.config_dir = path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.background_chinese = true;
    Settings prefs;
    prefs.remember_last_language = true;
    const Selection pinyin{"en-us-full", "zh-cn-pinyin", "graphite"};
    prefs.favorites = {{"cn", "Pinyin", pinyin}};
    prefs.remembered_language = LanguagePair{pinyin.layout, pinyin.language};
    for (const std::string_view scenario : {"idle", "queued", "hint", "blur", "reload"}) {
        options.hosted_fd = scenario == "idle" || scenario == "queued" ? -1 : 99;
        save_settings(path, prefs);
        Sink sink;
        App app(options, sink);
        app.set_interaction_active(true);
        require(app.selection() == pinyin, "the module opens before the pack is ready");
        if (scenario == "queued") {
            click(app, "KeyN");
            click(app, "Digit2");
        } else if (scenario == "blur" || scenario == "reload") {
            App::HostHints field;
            field.language = "de-de";
            app.set_context("new", field);
            require(app.selection().language == "de-de", "the field temporarily covers Pinyin");
            if (scenario == "reload") {
                app.flush_settings();
                app.reload();
            }
            app.set_context(std::nullopt);
            require(app.selection() == pinyin, "blur resumes the pending restoration");
        } else if (scenario == "hint") {
            App::HostHints field;
            field.language = "zh-tw-pinyin";
            app.set_context("new", field);
        }
        const auto selected = app.selection();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (app.selection() == selected && app.view().status.empty() &&
               std::chrono::steady_clock::now() < deadline) {
            app.tick(monotonic_seconds());
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
        app.tick(monotonic_seconds());
        if (scenario == "hint") {
            require(app.selection().language == "zh-tw-pinyin" && !app.view().status.empty(),
                    "startup recovery cannot override a later field hint");
            continue;
        }
        require(app.selection() == prefs.active && app.view().preedit.empty() && sink.events.empty(),
                "missing data restores the main keyboard without replaying queued input");
        click(app, "KeyA");
        require(sink.events == std::vector<std::string>{"a"}, "the recovered main is usable");
        app.flush_settings();
        std::vector<std::string> errors;
        const auto saved = load_settings(path, errors);
        require(saved.remembered_language && saved.remembered_language->matches(pinyin),
                "an unavailable pack leaves the remembered pair for another launch");
    }
}
void toolbar_model_choice(bool installed) {
    const auto path = fs::temp_directory_path() / ("framekeyboard-toolbar-" + std::to_string(getpid()));
    fs::create_directories(path);
    struct Cleanup {
        fs::path path;
        ~Cleanup() { fs::remove_all(path); }
    } cleanup{path};
    Options options;
    options.config_dir = path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.background_chinese = true;
    options.hosted_fd = 99;
    Settings prefs;
    prefs.remember_last_language = true;
    const Selection german{"international-full", "de-de", "graphite"};
    const Selection pinyin{"en-us-full", "zh-cn-pinyin", "graphite"};
    prefs.favorites = {{"de", "German", german}, {"cn", "Pinyin", pinyin}};
    prefs.remembered_language = LanguagePair{german.layout, german.language};
    save_settings(path, prefs);
    Sink sink;
    App app(options, sink);
    app.set_interaction_active(true);
    auto remembered = [&] {
        app.flush_settings();
        std::vector<std::string> errors;
        const auto saved = load_settings(path, errors);
        require(errors.empty() && saved.active == prefs.active, "toolbar keeps the main keyboard");
        return saved.remembered_language;
    };
    toolbar(app, "language-cycle");
    require(app.selection() == pinyin, "the toolbar opens Pinyin asynchronously");
    toolbar(app, "pin");
    const auto prior = remembered();
    require(prior && prior->matches(german), "Pin cannot save an unverified model");
    App::HostHints field;
    field.language = "fr-fr";
    app.set_context("one", field);
    app.tick(monotonic_seconds());
    app.reload();
    require(app.selection().language == "fr-fr", "the field takes precedence while loading");
    app.set_context(std::nullopt);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (std::chrono::steady_clock::now() < deadline && app.view().status.empty()) {
        app.tick(monotonic_seconds());
        if (const auto pair = remembered(); pair && pair->matches(pinyin)) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    require(installed == app.view().status.empty(), "only a missing pack reports a load failure");
    toolbar(app, "pin");
    const auto result = remembered();
    require(result && result->matches(installed ? pinyin : german),
            "only a usable model supersedes the last working choice");
    toolbar(app, "language-cycle");
    require(app.selection() == prefs.active && !remembered(), "a new choice supersedes the old one");
    if (installed) {
        toolbar(app, "language-cycle");
        toolbar(app, "language-cycle");
        click(app, "KeyN");
        click(app, "Escape");
        app.tick(monotonic_seconds());
        const auto cached = remembered();
        require(cached && cached->matches(pinyin),
                "a cached model attached and released between polls also confirms the choice");
        for (const std::string_view edit : {"unchanged", "disabled", "removed", "replaced"}) {
            app.apply(prefs.active);
            app.flush_settings();
            save_settings(path, prefs);
            app.reload();
            App::HostHints password;
            password.purpose = "password";
            app.set_context("private", password);
            toolbar(app, "language-cycle");
            toolbar(app, "language-cycle");
            require(app.selection() == pinyin, "the private field defers the Pinyin check");
            app.flush_settings();
            auto updated = prefs;
            if (edit == "disabled") {
                updated.remember_last_language = false;
            } else if (edit == "removed") {
                updated.favorites.pop_back();
            } else if (edit == "replaced") {
                updated.favorites.push_back(
                    {"fr", "French", {"international-full", "fr-fr", "graphite"}});
                updated.remembered_language = LanguagePair{"international-full", "fr-fr"};
            }
            save_settings(path, updated);
            app.reload();
            app.set_context(std::nullopt);
            click(app, "KeyN");
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(15);
            while (!app.view().candidates && std::chrono::steady_clock::now() < until) {
                app.tick(monotonic_seconds());
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            require(app.view().candidates.has_value(), "Reload retains the working typing session");
            app.tick(monotonic_seconds());
            toolbar(app, "pin");
            const auto saved = remembered();
            if (edit == "unchanged") {
                require(saved && saved->matches(pinyin), "Reload keeps an unresolved choice");
            } else {
                require(saved == (updated.remember_last_language ? updated.remembered_language
                                                                 : std::nullopt),
                        "a completed check cannot override edits on disk");
            }
            click(app, "Escape");
        }
    }
}
// A quick selection and the next word can arrive before neural ranking returns.
void chinese_background_input() {
    Options options;
    options.input = InputBackend::Ei;
    options.mode = Mode::Vr;
    options.target_language = "en-us";
    options.start_enabled = true;
    options.background_chinese = true;
    Sink sink;
    App app(options, sink);
    app.apply({"en-us-full", "zh-cn-pinyin", "graphite"});
    for (const auto* key : {"KeyN", "KeyI", "KeyH", "KeyA", "KeyO", "Digit2", "KeyS", "Enter"}) {
        click(app, key);
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (sink.events.size() < 2 && std::chrono::steady_clock::now() < deadline) {
        app.tick(monotonic_seconds());
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
    require(sink.events == std::vector<std::string>{"你号", "s"},
            "a pending pick commits the original reading, and the next word follows it");
    for (const auto* key : {"KeyN", "KeyI", "KeyH", "KeyA", "KeyO", "Escape"}) {
        click(app, key);
    }
    require(app.view().preedit.empty(), "cancel discards a reading awaiting ranking");
    for (const auto* key : {"KeyN", "KeyI", "KeyH", "KeyA", "KeyO", "KeyZ", "KeyH", "Digit2", "Enter"}) {
        click(app, key);
    }
    const auto suffix_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (sink.events.size() < 3 && std::chrono::steady_clock::now() < suffix_deadline) {
        app.tick(monotonic_seconds());
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
    require(sink.events == std::vector<std::string>{"你号", "s", "你号zh"},
            "selecting a convertible prefix keeps the unfinished Pinyin tail for Enter");
    app.apply({"en-us-full", "zh-tw-zhuyin", "graphite"});
    for (const auto* key : {"KeyS", "KeyU", "Digit3", "KeyC", "KeyL", "Digit3", "Enter"}) {
        click(app, key);
    }
    const auto zhuyin_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (sink.events.size() < 4 && std::chrono::steady_clock::now() < zhuyin_deadline) {
        app.tick(monotonic_seconds());
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
    require(sink.events == std::vector<std::string>{"你号", "s", "你号zh", "你好"},
            "Zhuyin Enter waits for the current completed reading");
}
void chinese_model_lifetime() {
    CjkComposer::ModelCache models;
    require(models.lifetime == std::chrono::minutes(5), "five minute phonetic model grace");
    models.lifetime = std::chrono::milliseconds(60);
    const auto settle = [](CjkComposer& c) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (c.ranking_pending() && std::chrono::steady_clock::now() < deadline) {
            c.poll_ranking();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        require(!c.ranking_pending(), "cold model and ranking complete");
    };
    for (const auto* method : {"chinese-pinyin-simplified", "chinese-pinyin-traditional"}) {
        CjkComposer c(method, {}, &models);
        c.enable_background_ranking();
        c.set_rank_cache_enabled(true);
        for (char ch : std::string("nihao")) {
            c.type(ch);
        }
        require(!c.preedit().empty(), "letters appear before the first poll");
        settle(c);
        auto choices = c.candidates();
        require(choices.size() == 5, "cold reading ranks");
        c.cycle(1);
        c.set_rank_cache_enabled(false, true);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        require(!c.poll_ranking(), "hidden composer does no inference");
        c.set_rank_cache_enabled(true);
        settle(c);
        require(c.candidates() == choices && c.selected() == 1,
                "hosted row and highlight survive eviction");
        c.choose(1);
        require(c.text() == choices[1], "restored candidate selection");
        c.cancel();
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        c.type('n');
        c.type('h');
        settle(c);
        require(c.text() == "你好", "a selected idle layout reloads on the next input");
    }
}
void chinese_pending_field_change() {
    Options options;
    options.input = InputBackend::Ei;
    options.mode = Mode::Vr;
    options.target_language = "en-us";
    options.start_enabled = true;
    options.background_chinese = true;
    Sink sink;
    App app(options, sink);
    app.apply({"en-us-full", "zh-cn-pinyin", "graphite"});
    app.set_context("first");
    for (const auto* k : {"KeyZ", "KeyH", "KeyE", "KeyJ", "KeyI", "KeyA", "KeyN"}) {
        click(app, k);
    }
    require(!app.view().preedit.empty(), "the first field owns an unfinished Pinyin reading");
    App::HostHints hints;
    hints.purpose = "password";
    app.set_context("private-field", hints);
    app.tick(monotonic_seconds());
    require(app.view().preedit.empty() && sink.events.empty(),
            "moving into a private field discards the old reading and its ranking");
    app.set_context("second");
    for (const auto* k : {"KeyN", "KeyI", "KeyH", "KeyA", "KeyO"}) {
        click(app, k);
    }
    // A terminal hint can arrive for the same field while the worker is ranking.
    hints.purpose = "terminal";
    app.set_context("second", hints);
    click(app, "Digit2");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (sink.events.empty() && std::chrono::steady_clock::now() < deadline) {
        app.tick(monotonic_seconds());
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    require(
        sink.events == std::vector<std::string>{"你号"} && app.view().preedit.empty(),
        "changing cache policy preserves the pending reading and delivers its selected candidate once");

    // Hosted hide retains the open reading for the same field; releasing its
    // cache must not commit it or prevent selecting it after the panel returns.
    options.hosted_fd = 1;
    Sink hosted_sink;
    App hosted(options, hosted_sink);
    hosted.apply({"en-us-full", "zh-cn-pinyin", "graphite"});
    hosted.set_context("hosted-field");
    for (const auto* k : {"KeyN", "KeyI", "KeyH", "KeyA", "KeyO"}) {
        click(hosted, k);
    }
    hosted.set_interaction_active(false);
    require(!hosted.view().preedit.empty() && hosted_sink.events.empty(),
            "hosted hide preserves the reading without delivery");
    hosted.set_interaction_active(true);
    click(hosted, "Digit2");
    const auto shown_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (hosted_sink.events.empty() && std::chrono::steady_clock::now() < shown_deadline) {
        hosted.tick(monotonic_seconds());
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    require(hosted_sink.events == std::vector<std::string>{"你号"},
            "the preserved reading still accepts its candidate after hosted hide and show");
}
void chinese_terminal_learning() {
    const auto path =
        fs::temp_directory_path() / ("framekeyboard-terminal-learning-" + std::to_string(getpid()));
    fs::create_directories(path);
    struct Cleanup {
        fs::path path;
        ~Cleanup() { fs::remove_all(path); }
    } cleanup{path};
    struct TerminalSink : Sink {
        EditKeys keys{EditKeys::CtrlShift};
        EditKeys edit_keys() const override { return keys; }
    };
    Options options;
    options.config_dir = path;
    options.input = InputBackend::Ei;
    options.mode = Mode::Vr;
    options.target_language = "en-us";
    options.start_enabled = true;
    TerminalSink sink;
    App app(options, sink);
    app.apply({"en-us-full", "zh-cn-pinyin", "graphite"});
    const auto learned = path / "chinese/models-v1/chinese-pinyin-simplified.tsv";
    const auto type_and_pick = [&] {
        for (const auto* action : {"KeyN", "KeyI", "KeyH", "KeyA", "KeyO"}) {
            click(app, action);
        }
        click(app, "Digit2"); // a pick, not the top candidate
        if (!app.view().preedit.empty()) {
            click(app, "Space"); // the rest as offered (Enter would type the letters)
        }
    };
    type_and_pick();
    app.tick(10);
    require(!sink.events.empty() && !fs::exists(learned), "a detected terminal learns nothing");
    sink.keys = EditKeys::Standard;
    type_and_pick();
    // Saved once typing pauses for 3 s, not on the commit (R142).
    app.tick(11);
    require(!fs::exists(learned), "a learned pick waits for the pause");
    app.tick(13.5);
    require(fs::exists(learned), "an ordinary field learns the pick");
    // Opening Settings writes learning still waiting, for Clear (R155).
    fs::remove(learned);
    type_and_pick();
    require(!fs::exists(learned), "the next pick waits for the pause");
    app.show_settings();
    require(fs::exists(learned), "Settings opens with what was learned written");
    app.apply({"en-us-full", "en-us", "graphite"});
}
void chinese_keys(bool flicks = false) {
    const auto path = fs::temp_directory_path() / ("framekeyboard-chinese-keys-" +
                                                   std::to_string(getpid()) + (flicks ? "-flicks" : ""));
    fs::create_directories(path);
    std::ofstream(path / "config.json")
        << R"({"schema_version":1,"active":{"layout":"en-us-full","language":"en-us","theme":"graphite"},"key_flicks":)"
        << (flicks ? "true}" : "false}");
    struct Cleanup {
        fs::path path;
        ~Cleanup() { fs::remove_all(path); }
    } cleanup{path};
    Options options;
    options.config_dir = path;
    options.input = InputBackend::Ei;
    options.mode = Mode::Vr;
    options.target_language = "en-us";
    options.start_enabled = true;
    Sink sink;
    App app(options, sink);
    // Keys in order; "Shift+" latches Shift first.
    require(app.view().key_flick_hints == flicks,
            "the punctuation fixture uses the requested input path");
    const auto press = [&](std::initializer_list<std::string> keys) {
        sink.events.clear();
        for (auto key : keys) {
            if (key.starts_with("Shift+")) {
                click(app, "ShiftLeft");
                key.erase(0, 6);
            }
            click(app, key);
        }
    };
    using Typed = std::vector<std::string>;
    app.apply({"en-us-full", "zh-cn-pinyin", "graphite"});
    press({"KeyN", "KeyI", "Comma"});
    require(sink.events == Typed{"你", "，"}, "a comma types the reading, then ，");
    press({"Shift+Quote", "Shift+Quote", "Shift+Digit1", "Backslash", "Shift+Digit4"});
    require(sink.events == Typed{"“", "”", "！", "、", "￥"}, "quotes take turns; ！ 、 ￥");
    press({"Digit3", "Period", "Digit5", "Shift+Semicolon", "Comma"});
    require(sink.events == Typed{"3", ".", "5", ":", "，"}, "after a digit, . and : type themselves");
    press({"Digit1", "Comma", "Digit2", "Comma", "Period"});
    require(sink.events == Typed{"1", ",", "2", ",", "。"},
            "a numeric comma consumes the exception before ordinary Chinese punctuation");
    press({"Digit3", "KeyN", "KeyI", "Space", "Period"});
    require(sink.events == Typed{"3", "你", "。"}, "composition clears the preceding digit context");
    press({"Digit3", "Shift+Period", "Digit4", "Shift+Comma"});
    require(sink.events == Typed{"3", "》", "4", "《"},
            "after a digit, Shift+. and Shift+, stay 》《 (R136)");
    press({"Digit3"});
    app.set_interaction_active(false);
    app.set_interaction_active(true);
    press({"Period"});
    require(sink.events == Typed{"。"},
            "a digit before the keyboard was hidden no longer counts (R137)");
    press({"Digit3"});
    app.set_dragging(true, false);
    app.set_dragging(false, false);
    press({"Period", "Digit5"});
    require(sink.events == Typed{".", "5"}, "moving the panel keeps the digit before (R158)");
    press({"Shift+Quote"});
    app.set_interaction_active(false);
    app.set_interaction_active(true);
    press({"Shift+Quote", "Shift+Quote"});
    require(sink.events == Typed{"“", "”"}, "reopened, the first quote opens again (R144)");
    press({"KeyS", "KeyT", "KeyE", "KeyA", "KeyM", "Enter"});
    require(sink.events == Typed{"steam"} && app.view().preedit.empty(), "Enter types Pinyin's letters");
    press({"Shift+KeyO", "KeyK"});
    require(sink.events == Typed{"O"} && app.view().preedit == "k",
            "a Shift letter types itself at once");
    click(app, "Escape");
    press({"KeyS", "KeyH", "KeyI", "Equal", "Equal", "Minus"});
    require(sink.events.empty() && app.view().preedit == "shi", "- and = page, typing nothing");
    click(app, "Escape");
    if (CjkComposer::supported("chinese-zhuyin")) {
        app.apply({"en-us-full", "zh-tw-zhuyin", "graphite"});
        press({"Shift+Comma", "Quote", "Shift+Period", "BracketLeft"});
        require(sink.events == Typed{"，", "、", "。", "「"},
                "Zhuyin punctuation follows the selected language");
        // ← moves Zhuyin's cursor inside the reading, sending nothing.
        press({"KeyS", "KeyU", "Digit3", "KeyC", "KeyL", "Digit3", "ArrowLeft"});
        const auto view = app.view();
        require(sink.events.empty() && view.preedit == "你好" && view.preedit_cursor == 3u &&
                    view.preedit_active_begin == 0 && view.preedit_active_end == 3,
                "← moves the cursor, and the phrase over it is highlighted");
        press({"Space"});
        app.tick(2); // The row follows on the next frame.
        require(sink.events.empty() && app.view().candidates &&
                    app.view().candidates->chips.front().text == "1 你",
                "Space starts choosing, numbered for 1–5, and sends nothing");
        press({"Escape", "Shift+Comma", "End"});
        require(sink.events.empty() && app.view().preedit == "你，好",
                "Esc stops choosing; ， goes into the reading at the cursor");
        press({"Enter"});
        require(sink.events == Typed{"你，好"}, "Enter sends the whole line");
        // ㄅㄩ can't finish: ， can't go in at the cursor, nor after the
        // whole reading (R146).
        press({"KeyS", "KeyU", "Digit3", "KeyC", "KeyL", "Digit3", "ArrowLeft", "Digit1", "KeyM"});
        const auto open = app.view().preedit;
        press({"Shift+Comma"});
        require(sink.events.empty() && app.view().preedit == open && !app.view().status.empty(),
                "punctuation that can't go in at the cursor waits, saying why");
        press({"Escape", "End", "Enter"});
        require(sink.events == Typed{"你好"}, "the reading is as it was");
        for (int i = 0; i < 30; ++i) {
            press({"KeyA", "Digit9", "Digit3"});
        }
        press({"Shift+Comma"});
        require(!sink.events.empty() && app.view().preedit.ends_with("，"),
                "punctuation flushes Zhuyin's overflow prefix immediately");
        press({"Escape"});
    }
    app.apply({"en-us-full", "zh-tw-pinyin", "graphite"});
    press({"BracketLeft", "Shift+BracketRight"});
    require(sink.events == Typed{"「", "』"}, "Traditional quotes are corner brackets");
    app.apply({"en-us-full", "en-us", "graphite"});
}
// Traditional Chinese through real key presses: digits are Zhuyin symbols, but
// choose a candidate in Cangjie and Quick.
void app_traditional() {
    const auto path =
        fs::temp_directory_path() / ("framekeyboard-traditional-test-" + std::to_string(getpid()));
    fs::create_directories(path);
    struct Cleanup {
        fs::path path;
        ~Cleanup() { fs::remove_all(path); }
    } cleanup{path};
    Options options;
    options.config_dir = path;
    options.input = InputBackend::Ei;
    options.mode = Mode::Vr;
    options.target_language = "en-us";
    options.start_enabled = true;
    struct Case {
        const char* method;
        const char* language;
        std::vector<std::string> keys;
        const char* preedit;
        const char* finish;
        const char* typed;
    };
    const std::vector<Case> cases{
        // Zhuyin Space chooses; only Enter sends.
        {"chinese-zhuyin", "zh-tw-zhuyin", {"KeyS", "KeyU", "Digit3"}, "你", "Enter", "你"},
        {"chinese-cangjie",
         "zh-tw-cangjie",
         {"KeyC", "KeyN", "KeyK", "KeyQ"},
         "金弓大手",
         "Space",
         "鍵"},
        {"chinese-cangjie", "zh-tw-cangjie", {"KeyL"}, "中", "Digit1", "中"},
        {"chinese-quick", "zh-tw-quick", {"KeyL"}, "中", "Digit1", "中"},
    };
    for (const auto& test : cases) {
        if (!CjkComposer::supported(test.method)) {
            continue;
        }
        Sink sink;
        App app(options, sink);
        app.apply({"en-us-full", test.language, "graphite"});
        for (const auto& key : test.keys) {
            click(app, key);
        }
        require(app.view().preedit == test.preedit, "keys compose into the reading");
        require(sink.events.empty(), "nothing is typed while composing");
        // Settings, left with Apply in the same language, keeps the reading.
        app.show_settings();
        for (const auto& c : app.view().controls) {
            if (c.id == "apply") {
                app.down(9, c.bounds.x + 2, c.bounds.y + 2, 1);
                app.up(9, c.bounds.x + 2, c.bounds.y + 2);
            }
        }
        require(!app.view().settings && app.view().preedit == test.preedit && sink.events.empty(),
                "the reading waits through Settings");
        click(app, test.finish);
        for (int i = 0; i < 40 && sink.events.empty(); ++i) {
            app.tick(1 + i * .05);
        }
        require(sink.events == std::vector<std::string>{test.typed}, "the choice is typed");
        app.apply({"en-us-full", "en-us", "graphite"}); // Saved; the next case starts clean.
    }
}
// The method's symbols on the keys.
void traditional_legends(const Profiles& profiles) {
    const auto& layout = profiles.layouts.at("en-us-full");
    const auto key = std::find_if(layout.keys.begin(), layout.keys.end(),
                                  [](const Key& item) { return item.id == "KeyA"; });
    const auto digit = std::find_if(layout.keys.begin(), layout.keys.end(),
                                    [](const Key& item) { return item.id == "Digit1"; });
    LanguageMap cangjie(profiles.languages.at("zh-tw-cangjie"));
    require(cangjie.legend(*key, {}, false, false) == "日", "Cangjie shows radicals");
    LanguageMap quick(profiles.languages.at("zh-tw-quick"));
    require(quick.legend(*key, {}, false, false) == "日", "Quick shares the radicals");
    LanguageMap zhuyin(profiles.languages.at("zh-tw-zhuyin"));
    require(zhuyin.legend(*key, {}, false, false) == "ㄇ" &&
                zhuyin.legend(*digit, {}, false, false) == "ㄅ",
            "Zhuyin's symbols cover the digits too");
}
void app_composition(const Profiles& profiles, const std::string& group = "") {
    auto path = fs::temp_directory_path() / ("framekeyboard-language-test-" + std::to_string(getpid()));
    fs::create_directories(path);
    struct Cleanup {
        fs::path path;
        ~Cleanup() { fs::remove_all(path); }
    } cleanup{path};
    Options options;
    options.config_dir = path;
    options.input = InputBackend::Ei;
    options.mode = Mode::Vr;
    options.target_language = "en-us";
    options.start_enabled = true;
    for (const auto* id : {"zh-cn-pinyin", "zh-tw-pinyin", "ko-kr"}) {
        if ((group == "--korean" && std::string(id) != "ko-kr") ||
            (group == "--chinese" && std::string(id) == "ko-kr")) {
            continue;
        }
        if (!CjkComposer::supported(profiles.languages.at(id).input_method)) {
            Sink sink;
            App app(options, sink);
            bool rejected = false;
            try {
                app.apply({"en-us-full", id, "graphite"});
            } catch (const std::exception&) {
                rejected = true;
            }
            require(rejected && app.selection().language == "en-us",
                    "unavailable engine preserves working selection");
            save_selection(path, {"en-us-full", id, "graphite"});
            App restored(options, sink);
            require(restored.selection().language == "en-us",
                    "missing saved engine falls back to English at startup");
            std::vector<std::string> errors;
            require(load_settings(path, errors).active.language == id,
                    "startup fallback preserves the user's saved language");
            toolbar(restored, "pin");
            restored.flush_settings();
            require(load_settings(path, errors).active.language == id,
                    "pin save preserves the unavailable saved language");
            sink.events.clear();
            click(restored, "KeyA");
            require(sink.events == std::vector<std::string>{"a"},
                    "startup fallback can still type English");
            Settings prefs;
            prefs.remember_last_language = true;
            prefs.favorites = {{"missing", "Missing engine", {"en-us-full", id, "graphite"}}};
            prefs.remembered_language = LanguagePair{"en-us-full", id};
            for (bool another : {false, true}) {
                if (another) {
                    prefs.favorites.push_back(
                        {"de", "German", {"international-full", "de-de", "graphite"}});
                }
                save_settings(path, prefs);
                App fallback(options, sink);
                require(fallback.selection() == prefs.active, "missing favorite starts at main");
                toolbar(fallback, "language-cycle");
                fallback.flush_settings();
                const auto stored = load_settings(path, errors);
                require(stored.remembered_language &&
                            stored.remembered_language->matches(prefs.favorites.back().selection),
                        "only a successful switch replaces the remembered language");
                require(another
                            ? fallback.selection().language == "de-de"
                            : fallback.selection() == prefs.active && !fallback.view().status.empty(),
                        "cycle skips missing engines or reports failure without switching");
            }
            fs::remove(path / "config.json");
            continue;
        }
        Sink sink;
        App app(options, sink);
        const auto english = app.view();
        app.apply({"en-us-full", id, "graphite"});
        const auto controls = app.view().controls;
        require(std::count_if(controls.begin(), controls.end(),
                              [](const auto& c) { return c.id == "ime-toggle"; }) ==
                    (std::string_view(id).starts_with("zh-") ? 1 : 0),
                "Chinese has a script toggle and Korean retains its own key");
        // The reading has a line of its own and the candidates the toolbar's
        // row; the case fits the keys, with no room left at the sides.
        require(app.view().ime_band &&
                    panel_case_bounds(app.view()).width <= panel_case_bounds(english).width &&
                    keys_top(app.view()) >
                        ime_band(app.view()).band.y + ime_band(app.view()).band.height,
                "the keys follow the reading line, in a case that fits them");
        click(app, "KeyR");
        require(sink.events.empty(), "composition does not emit raw letters");
        require(!app.view().preedit.empty(), "visible local preedit");
        sink.accept = false;
        click(app, "Tab", false);
        require(!app.view().preedit.empty() && sink.events.empty(),
                "failed commit retains text and blocks Tab");
        sink.accept = true;
        click(app, "Tab");
        require(app.view().preedit.empty(), "Tab commits preedit");
        require(sink.events.size() == 3 && sink.events[1] == "15:1", "commit precedes physical Tab");
        if (std::string(id).starts_with("zh-")) {
            sink.events.clear();
            require(!app.stick_scrolls(), "nothing to scroll: the stick isn't read");
            for (const auto* action : {"KeyN", "KeyI", "KeyH", "KeyA", "KeyO"}) {
                click(app, action);
            }
            app.tick(2);
            const auto strip = app.view().candidates;
            const auto line = ime_band(app.view());
            require(strip && !strip->chips.empty() && strip->area.y == line.candidates.y &&
                        strip->area.x >= line.candidates.x &&
                        strip->area.x + strip->area.width <= line.candidates.x + line.candidates.width &&
                        strip->area.y < line.band.y &&
                        line.band.y + line.band.height < keys_top(app.view()),
                    "candidates scroll in the toolbar row, above the reading line and the keys");
            require(strip->chips.size() <= 5 && strip->chips.front().text == "1 你好" &&
                        strip->chips.front().selected,
                    "the first five are numbered for 1–5, the first selected for Space");
            {
                const auto& chip = strip->chips.front().bounds;
                const double x = chip.x + chip.width / 2, y = chip.y + chip.height / 2;
                app.down(3, x, y, 3);
                app.up(3, x, y);
            }
            require(sink.events == std::vector<std::string>{"你好"} && app.view().preedit.empty(),
                    "a tapped candidate commits");
            sink.events.clear();
            for (const auto* action : {"KeyN", "KeyI", "KeyH", "KeyA", "KeyO"}) {
                click(app, action);
            }
            click(app, "Digit1");
            require(sink.events == std::vector<std::string>{"你好"},
                    "candidate number commits text without a native digit");
        }
        // Ordinary Unicode characters must not overtake an unfinished IME word.
        sink.events.clear();
        if (std::string(id) == "ko-kr") {
            for (const auto* action :
                 {"KeyG", "KeyK", "KeyS", "Space", "KeyR", "Digit1", "KeyM", "Comma", "Enter"}) {
                click(app, action);
            }
            require(sink.events ==
                        std::vector<std::string>{"한", " ", "ㄱ", "1", "ㅡ", ",", "28:1", "28:0"},
                    "Korean composition precedes space, digit, punctuation and Enter");
            // As on a PC, a syllable goes in as the next one starts; only the
            // open one waits, and Backspace takes its jamo before the target's.
            sink.events.clear();
            for (const auto* action : {"KeyG", "KeyK", "KeyS", "KeyR", "KeyM", "KeyF"}) {
                click(app, action);
            }
            require(sink.events == std::vector<std::string>{"한"} && app.view().preedit == "글",
                    "a finished syllable goes in at once");
            for (int i = 0; i < 3; ++i) {
                click(app, "Backspace");
            }
            require(sink.events.size() == 1 && app.view().preedit.empty(),
                    "Backspace takes the open syllable's jamo");
            click(app, "Backspace");
            require(sink.events == std::vector<std::string>{"한", "14:1", "14:0"},
                    "then the target's Backspace deletes the sent syllable");
            {
                // Held, Backspace takes the open syllable's jamo, pauses at its
                // end, then goes on deleting in the field, as on a PC.
                sink.events.clear();
                for (const auto* action : {"KeyG", "KeyK", "KeyS", "KeyR", "KeyM", "KeyF"}) {
                    click(app, action);
                }
                const auto view = app.view();
                const auto& keys = view.layout->keys;
                const auto backspace =
                    panel_rect(view, std::find_if(keys.begin(), keys.end(), [](const Key& k) {
                                         return k.action == "Backspace";
                                     })->bounds);
                const double x = backspace.x + backspace.width / 2,
                             y = backspace.y + backspace.height / 2;
                double now = 10;
                app.down(0, x, y, now);
                const auto hold = [&](double until) {
                    for (; now < until; now += .02) {
                        app.tick(now);
                    }
                };
                hold(10.56);
                require(app.view().preedit.empty() && sink.events == std::vector<std::string>{"한"},
                        "a held Backspace takes the open syllable, then pauses at its end");
                hold(11.0);
                require(sink.events == std::vector<std::string>{"한"}, "for a fresh repeat delay");
                hold(11.3);
                require(sink.events.size() > 3 && sink.events[1] == "14:1" && sink.events[2] == "14:2",
                        "then it deletes on in the field, repeating");
                app.up(0, x, y);
                app.tick(now);
                require(sink.events.back() == "14:0", "and lets go with the press");
            }
            sink.events.clear();
            click(app, "KeyE");
            click(app, "KeyK");
            click(app, "Enter");
            require(sink.events == std::vector<std::string>{"다", "28:1", "28:0"} &&
                        app.view().preedit.empty(),
                    "Enter commits the open syllable and goes on, in one press");
            sink.events.clear();
            for (const auto* action : {"KeyW", "KeyJ", "KeyS", "KeyG", "KeyH", "KeyK"}) {
                click(app, action);
            }
            require(sink.events == std::vector<std::string>{"전"} && app.view().preedit == "화",
                    "전 goes in as 화 starts");
            click(app, "Escape");
            require(sink.events == std::vector<std::string>{"전", "1:1", "1:0"} &&
                        app.view().preedit.empty(),
                    "Esc reaches the target at once, dropping only the open syllable");
            sink.events.clear();
            for (int i = 0; i < 40; ++i) {
                click(app, "KeyZ");
            }
            require(sink.events.size() == 39 && app.view().preedit == "ㅋ",
                    "a run of 40 ㅋ goes in as it is typed, with no limit");
            click(app, "Space");
            // A syllable the target refuses waits ahead of the open one and
            // goes with the next commit, in order.
            sink.events.clear();
            sink.accept = false;
            for (const auto* action : {"KeyG", "KeyK", "KeyS", "KeyR"}) {
                click(app, action);
            }
            require(sink.events.empty() && app.view().preedit == "한ㄱ",
                    "a refused syllable stays in the reading line");
            sink.accept = true;
            click(app, "Space");
            require(sink.events == std::vector<std::string>{"한ㄱ", " "} && app.view().preedit.empty(),
                    "the refused syllable goes in with the open one");
            // 한/영, in right Alt's place, types the open syllable and switches
            // to the layout's own letters, without latching Alt; again, back.
            sink.events.clear();
            click(app, "KeyR");
            click(app, "AltRight");
            require(sink.events == std::vector<std::string>{"ㄱ"} && app.view().preedit.empty(),
                    "한/영 types the open syllable first");
            click(app, "KeyG");
            require(sink.events == std::vector<std::string>{"ㄱ", "g"} &&
                        !app.view().key_labels.contains("KeyG"),
                    "then the keys type Latin letters, which they show");
            click(app, "AltRight");
            click(app, "KeyG");
            require(app.view().preedit == "ㅎ" && app.view().key_labels.at("KeyG") == "ㅎ",
                    "and 한/영 again goes back to Hangul");
            click(app, "Space");
            // A latched Shift waits through 한/영 for the letter after it.
            sink.events.clear();
            click(app, "ShiftLeft");
            click(app, "AltRight");
            click(app, "KeyA");
            require(sink.events == std::vector<std::string>{"A"}, "한/영 leaves a latched Shift");
            // Reload returns to Hangul: the reloaded profile may have no 한/영.
            app.reload();
            click(app, "KeyG");
            require(app.view().preedit == "ㅎ", "Reload returns Korean to Hangul");
            click(app, "Space");
        } else {
            for (const auto* action :
                 {"Comma", "Period", "Digit0", "Digit6", "Digit7", "Digit8", "Digit9"}) {
                sink.events.clear();
                for (const auto* letter : {"KeyN", "KeyI", "KeyH", "KeyA", "KeyO"}) {
                    click(app, letter);
                }
                click(app, action);
                require(sink.events.size() == 2 && sink.events.front() == "你好" &&
                            app.view().preedit.empty(),
                        "Pinyin composition precedes ordinary punctuation and digits");
            }
        }
        sink.events.clear();
        click(app, "KeyR");
        sink.accept = false;
        click(app, "Comma", false);
        require(sink.events.empty() && !app.view().preedit.empty(),
                "failed composition commit blocks following Unicode character");
        sink.accept = true;
        click(app, "Comma");
        // Chinese types its own comma.
        require(sink.events.size() == 2 &&
                    sink.events.back() == (std::string(id).starts_with("zh-") ? "，" : ",") &&
                    app.view().preedit.empty(),
                "retry commits composition before punctuation exactly once");
        click(app, "KeyR");
        app.set_interaction_active(false);
        require(app.view().preedit.empty(), "hiding clears composition");
        const auto count = sink.events.size();
        click(app, "KeyR", false);
        require(sink.events.size() == count, "hidden keyboard sends nothing");
    }
}
} // namespace
// Steam answers a text commit on a later frame: a refusal leaves Enter's
// retry pending while the next syllable is already open.
struct AsyncSink : Sink {
    bool pending{}, refuse{};
    bool commit_text(const std::string& value) override {
        if (!pending) {
            pending = true; // submitted; the answer comes with the next call
            return false;
        }
        pending = false;
        return !refuse && Sink::commit_text(value);
    }
    bool text_pending() const override { return pending; }
};
void korean_delivery_failures() {
    const auto path =
        fs::temp_directory_path() / ("framekeyboard-korean-retry-" + std::to_string(getpid()));
    fs::create_directories(path);
    struct Cleanup {
        fs::path path;
        ~Cleanup() { fs::remove_all(path); }
    } cleanup{path};
    Options options;
    options.config_dir = path;
    options.input = InputBackend::Ei;
    options.mode = Mode::Vr;
    options.target_language = "en-us";
    options.start_enabled = true;
    double now = 2;
    const auto tap = [&](App& app, const std::string& action) {
        const auto view = app.view();
        for (const auto& key : view.layout->keys) {
            if (key.action == action) {
                const auto r = panel_rect(view, key.bounds);
                const bool accepted = app.down(0, r.x + r.width / 2, r.y + r.height / 2, now);
                app.up(0, r.x + r.width / 2, r.y + r.height / 2);
                for (int i = 0; i < 3; ++i) {
                    app.tick(now += .05);
                }
                return accepted;
            }
        }
        throw std::runtime_error("no key " + action);
    };
    {
        // 한 goes, the target refuses it, and ㄱ is open: Enter retries 한
        // and leaves ㄱ open; Esc then drops ㄱ, reaching the target.
        AsyncSink sink;
        App app(options, sink);
        app.apply({"en-us-full", "ko-kr", "graphite"});
        sink.refuse = true;
        for (const auto* action : {"KeyG", "KeyK", "KeyS", "KeyR"}) {
            tap(app, action);
        }
        require(sink.events.empty() && app.view().preedit == "ㄱ",
                "한 was sent and refused, ㄱ is open");
        sink.refuse = false;
        require(tap(app, "Enter") && sink.events == std::vector<std::string>{"한"} &&
                    app.view().preedit == "ㄱ",
                "Enter retries 한 and leaves the open syllable");
        require(tap(app, "Escape") && sink.events == std::vector<std::string>{"한", "1:1", "1:0"} &&
                    app.view().preedit.empty(),
                "Esc drops the open syllable and reaches the target");
    }
    {
        // While the retry waits, Esc can't go, but still drops ㄱ.
        AsyncSink sink;
        App app(options, sink);
        app.apply({"en-us-full", "ko-kr", "graphite"});
        sink.refuse = true;
        for (const auto* action : {"KeyG", "KeyK", "KeyS", "KeyR"}) {
            tap(app, action);
        }
        sink.refuse = false;
        require(!tap(app, "Escape") && app.view().preedit.empty(),
                "Esc refused by a pending retry still drops the open syllable");
        require(tap(app, "Enter") && sink.events == std::vector<std::string>{"한"},
                "and Enter then retries");
    }
    {
        // A syllable refused at once waits ahead of the open one; Esc drops
        // only the open one and the refused one goes in before the Esc.
        Sink sink;
        App app(options, sink);
        app.apply({"en-us-full", "ko-kr", "graphite"});
        sink.accept = false;
        for (const auto* action : {"KeyG", "KeyK", "KeyS", "KeyR"}) {
            tap(app, action);
        }
        require(sink.events.empty() && app.view().preedit == "한ㄱ", "한 waits, refused");
        sink.accept = true;
        require(tap(app, "Escape") && sink.events == std::vector<std::string>{"한", "1:1", "1:0"} &&
                    app.view().preedit.empty(),
                "Esc keeps the refused 한, which goes in first, and drops ㄱ");
    }
}
int main(int argc, char** argv) {
    try {
        if (const char* directory = std::getenv("FRAMEKEYBOARD_TEST_TABLE_DIRECTORY")) {
            set_table_directory(directory);
        }
        table_engine();
        const auto profiles = load_profiles({}, {});
        traditional_legends(profiles);
        const std::string group = argc > 1 ? argv[1] : "";
        if (group == "--missing-pack") {
            missing_restored_pack();
            toolbar_model_choice(false);
            return 0;
        }
        if (group == "--zhuyin-overflow") {
            chinese_pending_front();
            return 0;
        }
        if (group == "--chinese-background") {
            chinese_model_lifetime();
            chinese_background_input();
            chinese_pending_field_change();
            chinese_delivered_context();
            return 0;
        }
        if (group == "--chinese-models") {
            chinese_engines();
            chinese_report();
            return 0;
        }
        if (group == "--korean" || group == "--chinese") {
            const auto method = group == "--korean" ? "korean-2set" : "chinese-pinyin-simplified";
            if (!CjkComposer::supported(method)) {
                std::cout << method << ": engine unavailable; integration not run\n";
                return std::getenv("FRAMEKEYBOARD_TEST_CJK_REQUIRED") ? 1 : 77;
            }
            std::cout << "CJK engine basics\n" << std::flush;
            engines(group);
            std::cout << "CJK concurrent lifetime\n" << std::flush;
            concurrent_engines(method, group == "--korean" ? "gksrmf" : "nihao");
            std::cout << "CJK keyboard composition\n" << std::flush;
            app_composition(profiles, group);
            if (group == "--korean") {
                korean_delivery_failures();
            }
            if (group == "--chinese") {
                std::cout << "Chinese keyboard paths\n" << std::flush;
                app_traditional();
                chinese_keys();
                chinese_terminal_learning();
                chinese_keys(true);
                std::cout << "Chinese bounded composition\n" << std::flush;
                chinese_pending_front();
                std::cout << "Standalone model learning and reference order\n" << std::flush;
                chinese_engines();
                chinese_report();
                toolbar_model_choice(true);
                chinese_model_lifetime();
                chinese_background_input();
                chinese_pending_field_change();
                chinese_delivered_context();
            }
            std::cout << method << ": engine and delivery ordering passed\n";
            return 0;
        }
        if (group == "--without-engines") {
            require(!CjkComposer::supported("korean-2set") &&
                        !CjkComposer::supported("chinese-pinyin-simplified"),
                    "isolated test must have no usable optional engines");
            // Removed engines must stay unavailable even if stale adapter
            // files are present in this executable's private module directory.
            for (const auto* retired : {"pyzy", "pinyin", "chewing", "libime", "mcbopomofo"}) {
                setenv("FRAMEKEYBOARD_CHINESE_ENGINE", retired, 1);
                require(!CjkComposer::supported("chinese-pinyin-simplified") &&
                            !CjkComposer::supported("chinese-zhuyin"),
                        "retired engine overrides never load stale modules");
            }
            unsetenv("FRAMEKEYBOARD_CHINESE_ENGINE");
            unicode_input();
            app_composition(profiles);
            std::cout
                << "English/Unicode works without optional engines; failed Apply preserves selection\n";
            return 0;
        }
        require(group.empty() || group == "--core", "unknown test group");
        input_gate_recovery();
        key_flicks();
        key_flick_distances();
        struct Case {
            const char* id;
            const char* layout;
            const char* key;
            const char* normal;
            const char* shifted;
        };
        for (const auto& test : std::vector<Case>{{"fr-fr", "international-full", "KeyQ", "a", "A"},
                                                  {"es-es", "international-full", "Semicolon", "ñ", "Ñ"},
                                                  {"it-it", "international-full", "Semicolon", "ò", "ç"},
                                                  {"pt-br", "br-abnt2-full", "Semicolon", "ç", "Ç"},
                                                  {"ru-ru", "en-us-full", "KeyQ", "й", "Й"},
                                                  {"uk-ua", "en-us-full", "KeyS", "і", "І"}}) {
            validate_selection(profiles, {test.layout, test.id, "graphite"});
            LanguageMap map(profiles.languages.at(test.id));
            const auto k = key(profiles.layouts.at(test.layout), test.key);
            require(map.legend(k, {}, false, false) == test.normal, "native language legend");
            require(map.legend(k, {KEY_LEFTSHIFT}, false, false) == test.shifted,
                    "native shifted legend");
        }
        LanguageMap brazil(profiles.languages.at("pt-br"));
        require(brazil.legend(key(profiles.layouts.at("br-abnt2-full"), "IntlRo"), {}, false, false) ==
                    "/",
                "ABNT2 extra slash");
        require(key_code("NumpadComma") == KEY_KPCOMMA, "ABNT2 keypad separator evdev code");
        // Japanese composes on a US keymap, which has nothing on the JIS ¥ and
        // ろ keys; they type and show what a JIS keyboard's do in Latin mode.
        for (const auto* id : {"ja-kana", "ja-romaji"}) {
            LanguageMap japanese(profiles.languages.at(id));
            const auto& jis = profiles.layouts.at("ja-jis-full");
            const auto yen = key(jis, "IntlYen"), ro = key(jis, "IntlRo");
            require(japanese.symbol(yen, {}, false, false) == XKB_KEY_yen &&
                        japanese.symbol(yen, {KEY_LEFTSHIFT}, false, false) == XKB_KEY_bar &&
                        japanese.symbol(ro, {}, false, false) == XKB_KEY_backslash &&
                        japanese.symbol(ro, {KEY_RIGHTSHIFT}, false, false) == XKB_KEY_underscore,
                    "the JIS ¥ and ろ keys type ¥ | and \\ _");
            require(japanese.legend(yen, {}, false, false) == "¥" &&
                        japanese.legend(ro, {}, false, false) == "\\" &&
                        japanese.legend(ro, {KEY_LEFTSHIFT}, false, false) == "_",
                    "and show them");
        }
        LanguageMap english(profiles.languages.at("en-us"));
        require(english.symbol(key(profiles.layouts.at("ja-jis-full"), "IntlRo"), {}, false, false) ==
                    XKB_KEY_NoSymbol,
                "other languages keep their keymap's keys");
        unicode_input();
        national_keymaps(profiles);
        locks_and_accents(profiles);
        if (group.empty()) {
            engines();
            app_composition(profiles);
        }
        std::cout << "Language profiles, CJK composition and input ordering passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

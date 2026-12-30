#include "framekeyboard/app.hpp"
#include "framekeyboard/swipe.hpp"
#include "framekeyboard/word_suggestions.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <linux/input-event-codes.h>
#include <pango/pango.h>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <unistd.h>
#include <utility>

using namespace framekeyboard;
namespace {
void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}
struct TemporaryDirectory {
    fs::path path;
    TemporaryDirectory() {
        std::string name = "/tmp/framekeyboard-swipe-tests-XXXXXX";
        if (!mkdtemp(name.data())) {
            throw std::runtime_error("mkdtemp failed");
        }
        path = name;
    }
    ~TemporaryDirectory() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};
const Profiles& profiles() {
    static const auto bundled = load_profiles({}, {});
    return bundled;
}
SwipeKeyboard keyboard_for(const std::string& layout, const std::string& language) {
    LanguageMap keymap(profiles().languages.at(language));
    auto keyboard = build_swipe_keyboard(profiles().layouts.at(layout), keymap);
    require(keyboard.has_value(), "letter keys found for " + language);
    return *keyboard;
}
int letter(const SwipeKeyboard& keyboard, char32_t c) {
    const int index = keyboard.index_of(c);
    require(index >= 0, "letter is on the keyboard");
    return index;
}
// Emits each letter of a path for two steps, separated by blanks: an ideal
// encoder output for exactly that collapsed path.
std::vector<float> emissions(const std::vector<int>& path, int& steps) {
    // Three steps a letter; longer words than the usual get more.
    steps = std::max(32, static_cast<int>(path.size()) * 3 + 1);
    const int classes = swipe_max_keys + 1;
    std::vector<float> result(static_cast<std::size_t>(steps * classes), -20.0f);
    int t = 0;
    for (const int key : path) {
        for (int repeat = 0; repeat < 2 && t < steps; ++repeat, ++t) {
            result[static_cast<std::size_t>(t * classes + key)] = 0;
        }
        if (t < steps) {
            result[static_cast<std::size_t>(t++ * classes + classes - 1)] = 0;
        }
    }
    for (; t < steps; ++t) {
        result[static_cast<std::size_t>(t * classes + classes - 1)] = 0;
    }
    return result;
}
std::vector<int> path_of(const SwipeKeyboard& keyboard, const std::u32string& word) {
    std::vector<int> path;
    for (const auto c : word) {
        const int index = letter(keyboard, c);
        if (path.empty() || path.back() != index) {
            path.push_back(index);
        }
    }
    return path;
}
struct FakeEncoder : SwipeEncoder {
    std::shared_ptr<std::vector<int>> path;
    std::shared_ptr<int> calls;
    std::shared_ptr<std::atomic<bool>> hold; // While set, decoding waits.
    std::shared_ptr<std::atomic<bool>> bent;
    std::vector<float> encode(const float* features, const float*, const unsigned char* mask,
                              int& steps) override {
        while (hold && *hold) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        ++*calls;
        for (int i = 0; i < 2 * swipe_points; ++i) {
            require(std::isfinite(features[i]), "features are finite");
        }
        if (bent) {
            *bent = *std::min_element(features, features + swipe_points) <
                    std::min(features[0], features[swipe_points - 1]) - .2f;
        }
        require(mask[0] == 1, "key mask marks letters");
        return emissions(*path, steps);
    }
};

// Dvorak's letters sit where its keymap puts them, not where QWERTY has them.
void dvorak_geometry() {
    const auto keyboard = keyboard_for("en-us-full", "en-us-dvorak");
    require(keyboard.key_index.at("KeyS") == letter(keyboard, U'o'), "Dvorak o is on the S key");
    require(keyboard.key_index.at("KeyD") == letter(keyboard, U'e'), "Dvorak e is on the D key");
    require(keyboard.key_index.at("KeyJ") == letter(keyboard, U'h'), "Dvorak h is on the J key");
}
void keyboard_geometry() {
    const auto us = keyboard_for("en-us-full", "en-us");
    require(us.letters.size() == 26, "US layout has 26 swipe letters");
    require(us.key_index.contains("KeyA") && !us.key_index.contains("Digit1") &&
                !us.key_index.contains("Space"),
            "only letter keys take part in swipes");
    require(us.frame.width > 9 * us.key_width && us.frame.width < 12 * us.key_width,
            "frame spans the letter block");
    const auto q = us.centers[static_cast<std::size_t>(letter(us, U'q'))];
    require(q.x > us.frame.x && q.y > us.frame.y, "letter centers lie inside the frame");
    require(letter(us, U'A') == letter(us, U'a'), "uppercase maps to its letter key");
    require(letter(us, U'é') == letter(us, U'e') && letter(us, U'ñ') == letter(us, U'n'),
            "accents without their own key fold onto the base letter");

    const auto de = keyboard_for("international-full", "de-de");
    require(letter(de, U'ä') != letter(de, U'a') && letter(de, U'ö') != letter(de, U'o') &&
                letter(de, U'ü') != letter(de, U'u'),
            "German umlauts have their own keys");
    require(letter(de, U'ß') == letter(de, U's') && !de.key_index.contains("Minus"),
            "ß on the number row is no swipe key: it is swiped on S, as on a phone");
    require(de.centers[static_cast<std::size_t>(letter(de, U'z'))].x ==
                us.centers[static_cast<std::size_t>(letter(us, U'y'))].x,
            "German keymap places Z on the QWERTZ key");
    require(letter(de, U'Ä') == letter(de, U'ä'), "German uppercase umlauts map to their key");

    const auto fr = keyboard_for("international-full", "fr-fr");
    require(letter(fr, U'é') == letter(fr, U'e') && letter(fr, U'à') == letter(fr, U'a') &&
                !fr.key_index.contains("Digit2") && !fr.key_index.contains("Digit0"),
            "AZERTY é and à on the number row are no swipe keys: swiped on E and A");
    require(letter(fr, U'ù') != letter(fr, U'u'), "accents inside the letter block keep their key");
    const auto it = keyboard_for("international-full", "it-it");
    require(letter(it, U'ì') == letter(it, U'i') && letter(it, U'ò') != letter(it, U'o'),
            "Italian ì on the number row is swiped on I; ò keeps its key");
    const auto uk = keyboard_for("en-us-full", "uk-ua");
    require(letter(uk, U'ґ') != letter(uk, U'г'), "Ukrainian ґ has its own key");
    require(letter(uk, U'ё') == letter(uk, U'е'), "an AltGr letter is swiped on the key that types it");
    const auto pl = keyboard_for("en-us-full", "pl-pl");
    require(letter(pl, U'ł') == letter(pl, U'l'),
            "Polish ł, with no plain-letter key, stays on AltGr+L");
    require(letter(pl, U'ź') == letter(pl, U'z') && letter(pl, U'ą') == letter(pl, U'a'),
            "Polish accented letters fold to their plain letter, ź to Z rather than AltGr+X");
    const auto nl = keyboard_for("en-us-full", "nl-nl");
    require(letter(nl, U'ë') == letter(nl, U'e') && letter(nl, U'ö') == letter(nl, U'o'),
            "Dutch ë folds to E, not AltGr+R on US international");
    const auto ru = keyboard_for("en-us-full", "ru-ru");
    require(letter(ru, U'ё') == letter(ru, U'е') && !ru.key_index.contains("Backquote"),
            "Russian ё on the number row is swiped on е");
    const auto es = keyboard_for("international-full", "es-es");
    require(es.index_of(U'ñ') >= 0 && es.index_of(U'ñ') != es.index_of(U'n'),
            "Spanish ñ has its own key");
    require(letter(es, U'á') == letter(es, U'a'), "Spanish dead-key accents fold");
    const auto vi = keyboard_for("international-full", "vi-vn");
    require(letter(vi, U'đ') == letter(vi, U'd') && letter(vi, U'ê') == letter(vi, U'e'),
            "Vietnamese đ and ê on the number row are swiped on D and E");
    require(letter(vi, U'ừ') == letter(vi, U'ư') && letter(vi, U'ư') != letter(vi, U'u') &&
                letter(vi, U'ợ') == letter(vi, U'ơ'),
            "a Vietnamese tone mark keeps ư and ơ on their own keys");
    const auto hr = keyboard_for("international-full", "hr-hr-qwerty");
    require(letter(hr, U'đ') == letter(hr, U'd'), "đ without a key of its own is swiped on D");
    const auto tr = keyboard_for("international-full", "tr-tr");
    require(tr.index_of(U'I') == tr.index_of(U'ı') && tr.index_of(U'İ') == tr.index_of(U'i') &&
                tr.index_of(U'ı') != tr.index_of(U'i'),
            "Turkish I is the capital of ı, İ of i");
    const auto ar = keyboard_for("international-full", "ar");
    require(letter(ar, U'ذ') == letter(ar, U'د') && !ar.key_index.contains("Backquote"),
            "Arabic ذ on the number row is swiped on د");
    require(letter(ar, U'أ') == letter(ar, U'ا') && letter(ar, U'ة') != letter(ar, U'ه'),
            "Arabic hamza forms fold to ا; ة keeps its key");
    const auto he = keyboard_for("international-full", "he-il");
    require(letter(he, U'ם') != letter(he, U'מ'), "Hebrew final forms have keys of their own");
}

void lexicon_paths() {
    const auto us = keyboard_for("en-us-full", "en-us");
    std::istringstream input("# comment\nhello\t200\nhelo\t100\ndon't\t180\nnaïve\t90\n"
                             "x\t250\ncafé\t120\nπι\t200\nbad line\n");
    const auto lexicon = SwipeLexicon::parse(input, us);
    require(lexicon.size() == 5, "unmappable, single-letter and malformed entries are skipped");
    int steps = 0;
    auto log_probs = emissions(path_of(us, U"helo"), steps);
    auto words = lexicon.decode(log_probs, steps, swipe_max_keys + 1, 5);
    require(words.size() == 2 && words[0].word == "hello" && words[1].word == "helo",
            "a doubled letter shares its collapsed path; frequency orders them");
    auto swiss = us;
    swiss.spelling = {{"ß", "ss"}};
    std::istringstream german("Masse\t200\nMaße\t150\nStraße\t100\n");
    const auto respelled = SwipeLexicon::parse(german, swiss);
    require(respelled.size() == 2, "a regional spelling merges the words it makes the same");
    log_probs = emissions(path_of(swiss, U"Strasse"), steps);
    words = respelled.decode(log_probs, steps, swipe_max_keys + 1, 5);
    require(!words.empty() && words[0].word == "Strasse", "and the word list types it");
    log_probs = emissions(path_of(us, U"dont"), steps);
    words = lexicon.decode(log_probs, steps, swipe_max_keys + 1, 5);
    require(!words.empty() && words[0].word == "don't", "apostrophes are skipped in the path");
    log_probs = emissions(path_of(us, U"cafe"), steps);
    words = lexicon.decode(log_probs, steps, swipe_max_keys + 1, 5);
    require(!words.empty() && words[0].word == "café", "accented words decode from base keys");
    require(lexicon.decode({}, 0, swipe_max_keys + 1, 5).empty(), "empty output decodes to nothing");

    const auto fr = keyboard_for("international-full", "fr-fr");
    std::istringstream french("été\t150\nêtes\t140\n");
    const auto accents = SwipeLexicon::parse(french, fr);
    log_probs = emissions(path_of(fr, U"ete"), steps);
    words = accents.decode(log_probs, steps, swipe_max_keys + 1, 5);
    require(!words.empty() && words[0].word == "été" &&
                std::count_if(words.begin(), words.end(),
                              [](const auto& c) { return c.word == "été"; }) == 1,
            "a number-row accent decodes from its plain letter, listed once");
    const auto de = keyboard_for("international-full", "de-de");
    std::istringstream sharp_words("straße\t150\n");
    const auto sharp = SwipeLexicon::parse(sharp_words, de);
    log_probs = emissions(path_of(de, U"strase"), steps);
    words = sharp.decode(log_probs, steps, swipe_max_keys + 1, 5);
    require(!words.empty() && words[0].word == "straße", "ß decodes from S");
}

void spanish_article() {
    std::ifstream input(swipe_lexicon_path({}, {}, "es-es"));
    require(input.good(), "the bundled Spanish list is beside the tests");
    const auto list = WordList::parse(input);
    // "El" (213) and "el" (212) share one key; each key keeps only its
    // commonest spelling, so the sentence-initial capital used to win and the
    // article could not be typed. The list folds "El" into "el".
    const auto article = list.find("el");
    require(article && article->spelling == "el",
            "el is listed lowercase, not only its sentence-initial El");
    const auto pronoun = list.find("él");
    require(pronoun && pronoun->spelling == "él", "the accented pronoun stays");
    const auto name = list.find("cruz");
    require(name && name->spelling == "Cruz", "a name above its lowercase stays capitalized");
}

void english_case() {
    // Sentence starts put "He" a few steps above "he" in the written lists, and
    // the blend used to give the subtitle count to the capital: each key keeps
    // only its commonest spelling, so "he", "no" and "so" came out capitalized
    // in mid-sentence. The lists fold such capitals before the blend.
    // A capital folds only if its lowercase word is common in its own right, so
    // rarer names whose lowercase twin is noise keep their capital.
    const auto check = [](const char* language, std::initializer_list<const char*> lowercase,
                          const char* name_key, const char* name) {
        std::ifstream input(swipe_lexicon_path({}, {}, language));
        require(input.good(), std::string("the bundled list is beside the tests: ") + language);
        const auto list = WordList::parse(input);
        for (const auto* word : lowercase) {
            const auto found = list.find(word);
            require(found && found->spelling == word,
                    std::string(language) + " offers " + word + " in lowercase");
        }
        for (const auto& [key, spelling] :
             {std::pair<const char*, const char*>{"john", "John"}, {name_key, name}}) {
            const auto found = list.find(key);
            require(found && found->spelling == spelling,
                    std::string(language) + " keeps " + spelling + " capitalized");
        }
    };
    check("en-us", {"he", "no", "so", "sir"}, "seine", "Seine");
    check("en-gb", {"how", "our", "hi"}, "wikipedia", "Wikipedia");
}

void features() {
    const auto us = keyboard_for("en-us-full", "en-us");
    const auto a = us.centers[static_cast<std::size_t>(letter(us, U'a'))];
    const auto p = us.centers[static_cast<std::size_t>(letter(us, U'p'))];
    const auto values = swipe_features({{a.x, a.y, 1.0}, {p.x, p.y, 1.2}, {p.x, p.y, 1.1}}, us);
    require(values.size() == 2 * swipe_points, "features have the encoder's size");
    require(values.front() < values[swipe_points - 1], "path moves from A towards P");
    for (const auto v : values) {
        require(v > -0.1f && v < 1.1f, "letter positions normalize into the frame");
    }
    const auto still = swipe_features({{a.x, a.y, 2.0}}, us);
    require(still[0] == still[swipe_points - 1], "a single point stays put");
}

struct TextSink : KeySink {
    std::vector<std::pair<int, int>> events;
    std::vector<std::string> text;
    bool ordered_replace{}; // Local Gamescope text; false models acknowledged Steam-field keys.
    bool reject_replace{};  // The replacement fails without being applied.
    // Asynchronous results: while `hold` is set, a replacement or key press
    // stays pending; it fails once `polls_until_failure` more checks reach 0.
    bool hold{}, held_pending{};
    int polls_until_failure{-1};
    bool offline{};         // The input connection is lost.
    bool keys_known{true};  // SteamOS's Desktop hasn't said which app is active yet.
    std::uint32_t window{}; // The window with the keys.
    std::uint32_t focused_window() const override { return window; }
    std::uint64_t serial{}; // SteamOS Desktop's activations inside one window.
    std::uint64_t focus_serial() const override { return serial; }
    bool edit_keys_known() const override { return keys_known; }
    std::vector<std::size_t> replaced;
    bool pump() override { return !offline; }
    void send(int code, int value) override { events.emplace_back(code, value); }
    bool held_failed() {
        if (polls_until_failure == 0) {
            held_pending = false;
            polls_until_failure = -1;
            return true;
        }
        if (polls_until_failure > 0) {
            --polls_until_failure;
        }
        return false;
    }
    bool text_pending() const override { return held_pending; }
    Delivery deliver_key(int code, int value) override {
        if (!hold || value != 1) {
            send(code, value);
            return Delivery::Success;
        }
        if (held_pending) {
            return held_failed() ? Delivery::Failure : Delivery::Waiting;
        }
        send(code, value);
        held_pending = true;
        return Delivery::Waiting;
    }
    bool text_available() override { return true; }
    bool refuse{}; // The target refuses text, as a full field does.
    bool commit_text(const std::string& value) override {
        if (refuse) {
            return false;
        }
        text.push_back(value);
        return true;
    }
    bool replaces_text() override { return ordered_replace; }
    bool replace_text(std::size_t delete_before, const std::string& value) override {
        if (held_pending) {
            held_failed();
            return false; // Still pending, or failed once no longer pending.
        }
        replaced.push_back(delete_before);
        if (reject_replace) {
            return false;
        }
        if (hold) {
            held_pending = true;
            return false;
        }
        text.push_back(value);
        return ordered_replace;
    }
};
std::pair<double, double> key_point(App& app, const std::string& action) {
    const auto view = app.view();
    // Scan from the bottom so the point is clear of the toolbar row.
    for (double y = panel_height - 4; y > 96; y -= 4) {
        for (double x = 0; x < panel_width; x += 4) {
            if (const auto* key = app.renderer.hit_key(view, x, y); key && key->action == action) {
                return {x, y};
            }
        }
    }
    throw std::runtime_error("missing visible key " + action);
}
bool has_control(const PanelView& view, const std::string& id) {
    return std::any_of(view.controls.begin(), view.controls.end(),
                       [&](const Control& control) { return control.id == id; });
}
Control control(const PanelView& view, const std::string& id) {
    for (const auto& c : view.controls) {
        if (c.id == id) {
            return c;
        }
    }
    throw std::runtime_error("missing control " + id);
}
void click(App& app, const std::string& id) {
    const auto c = control(app.view(), id);
    const double x = c.bounds.x + c.bounds.width / 2, y = c.bounds.y + c.bounds.height / 2;
    app.down(0, x, y, 1);
    app.up(0, x, y);
}
// `pressed` runs right after the press, as SteamVR's cancel of the other
// hand's laser does.
// Through points found beforehand, as SteamVR's events carry them.
void swipe_through(App& app, const std::vector<std::pair<double, double>>& points, double now,
                   unsigned pointer = 0, const std::function<void()>& pressed = {}) {
    auto [x, y] = points.front();
    require(app.down(pointer, x, y, now), "swipe starts on a letter");
    if (pressed) {
        pressed();
    }
    for (std::size_t i = 1; i < points.size(); ++i) {
        const auto [nx, ny] = points[i];
        for (int step = 1; step <= 4; ++step) {
            app.move(pointer, x + (nx - x) * step / 4, y + (ny - y) * step / 4);
        }
        x = nx;
        y = ny;
    }
    app.up(pointer, x, y);
}
std::vector<std::pair<double, double>> key_points(App& app, const std::vector<std::string>& actions) {
    std::vector<std::pair<double, double>> points;
    for (const auto& action : actions) {
        points.push_back(key_point(app, action));
    }
    return points;
}
void swipe(App& app, const std::vector<std::string>& actions, double now, unsigned pointer = 0,
           const std::function<void()>& pressed = {}) {
    swipe_through(app, key_points(app, actions), now, pointer, pressed);
}
// Long enough for a sanitizer build, whose word lists load several times slower.
template <class Done> void settle(App& app, Done done, int tries = 2000) {
    for (int i = 0; i < tries && !done(); ++i) {
        app.tick(monotonic_seconds());
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

// Swipe taps, swiped words and alternatives all type through App's text
// output, so a replacement output (a local editor) receives every one of them.
struct RecordedText : TextOutput {
    std::vector<std::string> calls;
    bool text_press(unsigned, const std::string& text, double) override {
        calls.push_back("press:" + text);
        return true;
    }
    bool commit_text(const std::string& text) override {
        calls.push_back("commit:" + text);
        return true;
    }
    bool replaces_text() override { return true; }
    bool replace_text(std::size_t delete_before, const std::string& text) override {
        calls.push_back("replace:" + std::to_string(delete_before) + ":" + text);
        return true;
    }
    bool taps_then_text(int, std::size_t count, const std::string& text) override {
        calls.push_back("taps:" + std::to_string(count) + ":" + text);
        return true;
    }
};
void text_output_capture() {
    TemporaryDirectory directory;
    fs::create_directories(directory.path / "swipe/lexicons");
    std::ofstream(directory.path / "swipe/lexicons/en-us.tsv") << "hello\t200\nhelo\t100\n";
    Settings settings;
    settings.swipe_typing = true;
    save_settings(directory.path, settings);
    auto path = std::make_shared<std::vector<int>>();
    RecordedText recorded;
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.text_output = &recorded;
    options.swipe_encoder = [path] {
        auto encoder = std::make_unique<FakeEncoder>();
        encoder->path = path;
        encoder->calls = std::make_shared<int>(0);
        return encoder;
    };
    TextSink sink;
    {
        App app(options, sink);
        settle(app, [&] { return app.swipe_ready(); });
        *path = path_of(keyboard_for("en-us-full", "en-us"), U"helo");
        auto [ax, ay] = key_point(app, "KeyA");
        app.down(0, ax, ay, 1);
        app.up(0, ax, ay);
        auto [dx, dy] = key_point(app, "Digit1");
        app.down(0, dx, dy, 1.1);
        app.up(0, dx, dy);
        swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
        settle(app, [&] { return recorded.calls.size() == 3; });
        click(app, "swipe-candidate-1");
        require(recorded.calls ==
                    std::vector<std::string>{"commit:a", "press:1", "commit: hello", "replace:5:helo"},
                "taps, text keys, swiped words and alternatives use the text output");
        require(sink.text.empty() && sink.replaced.empty(),
                "nothing reaches the target past the text output");
        // The next input keeps the chosen word, which typing suggestions learn.
        auto [sx, sy] = key_point(app, "Space");
        app.down(0, sx, sy, 3);
        app.up(0, sx, sy);
    }
    std::ifstream learned(directory.path / "words/en-us.tsv");
    std::string line;
    require(std::getline(learned, line) && line.starts_with("helo\t1\t") && !std::getline(learned, line),
            "the swiped word that stayed is learned, not the one replaced");
}
// Alternatives chosen faster than a target takes their Backspaces fill the
// output queue: a message asks to wait, and goes by itself once the output
// is out and a moment has passed, or at once when a key is pressed.
void waiting_message() {
    TemporaryDirectory directory;
    fs::create_directories(directory.path / "swipe/lexicons");
    std::ofstream(directory.path / "swipe/lexicons/en-us.tsv") << "hello\t200\nhelo\t100\n";
    Settings settings;
    settings.swipe_typing = true;
    settings.typing_suggestions = false;
    save_settings(directory.path, settings);
    auto path = std::make_shared<std::vector<int>>();
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.swipe_encoder = [path] {
        auto encoder = std::make_unique<FakeEncoder>();
        encoder->path = path;
        encoder->calls = std::make_shared<int>(0);
        return encoder;
    };
    TextSink sink; // Not ordered: alternatives go as Backspace taps.
    App app(options, sink);
    settle(app, [&] { return app.swipe_ready(); });
    *path = path_of(keyboard_for("en-us-full", "en-us"), U"helo");
    swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
    settle(app, [&] { return has_control(app.view(), "swipe-candidate-1"); });
    const std::string wait = "Wait for typing to finish, then choose again.";
    sink.hold = true; // The target takes the Backspaces' presses only slowly.
    for (int i = 0; i < 12 && app.view().status != wait; ++i) {
        click(app, i % 2 ? "swipe-candidate-0" : "swipe-candidate-1");
    }
    require(app.view().status == wait, "choosing faster than typing goes out asks to wait");
    sink.hold = false;
    sink.held_pending = false;
    settle(app, [&] { return app.view().status != wait; }, 600);
    require(app.view().status.empty(), "once the typing is out, the message goes by itself");
    sink.hold = true;
    for (int i = 0; i < 12 && app.view().status != wait; ++i) {
        click(app, i % 2 ? "swipe-candidate-0" : "swipe-candidate-1");
    }
    require(app.view().status == wait, "asked again");
    sink.hold = false;
    sink.held_pending = false;
    settle(app, [&] { return app.idle_for_update(); }, 600);
    auto [x, y] = key_point(app, "KeyA");
    app.down(0, x, y, 30);
    app.up(0, x, y);
    require(app.view().status.empty(), "a key pressed again ends it at once");
}
void turkic_swipe_case() {
    for (const auto* language : {"tr-tr", "tr-tr-f", "az-az"}) {
        TemporaryDirectory directory;
        fs::create_directories(directory.path / "swipe/lexicons");
        std::ofstream(directory.path / "swipe/lexicons" /
                      (profiles().languages.at(language).swipe_lexicon + ".tsv"))
            << "iki\t200\nılık\t100\n";
        Settings settings;
        settings.active = {"international-full", language, "graphite"};
        settings.swipe_typing = true;
        save_settings(directory.path, settings);
        auto path = std::make_shared<std::vector<int>>();
        Options options;
        options.config_dir = directory.path;
        options.mode = Mode::Vr;
        options.input = InputBackend::Ei;
        options.start_enabled = true;
        options.swipe_encoder = [path] {
            auto encoder = std::make_unique<FakeEncoder>();
            encoder->path = path;
            encoder->calls = std::make_shared<int>(0);
            return encoder;
        };
        TextSink sink;
        App app(options, sink);
        settle(app, [&] { return app.swipe_ready(); });
        const auto keyboard = keyboard_for("international-full", language);
        double now = 1;
        for (const auto& [word, expected, mode] :
             std::vector<std::tuple<std::u32string, std::string, int>>{
                 {U"iki", "İki", 0}, {U"ılık", "Ilık", 0}, {U"iki", "İKİ", 1}, {U"iki", "İKİ", 2}}) {
            std::vector<std::string> keys;
            for (auto c : word) {
                const auto index = letter(keyboard, c);
                const auto found = std::find_if(keyboard.key_index.begin(), keyboard.key_index.end(),
                                                [&](const auto& key) { return key.second == index; });
                require(found != keyboard.key_index.end(), "the casing fixture has its physical key");
                keys.push_back(found->first);
            }
            *path = path_of(keyboard, word);
            const auto [sx, sy] = key_point(app, mode == 1 ? "CapsLock" : "ShiftLeft");
            app.down(0, sx, sy, now++);
            if (mode == 2) {
                app.tick(now); // Hold Shift until it locks.
            }
            app.up(0, sx, sy);
            sink.text.clear();
            swipe(app, keys, now++);
            settle(app, [&] { return !sink.text.empty(); });
            require(!sink.text.empty() && sink.text.back() == expected,
                    std::string(language) + " swipe capitalization preserves dotted and dotless i");
            if (mode != 0) {
                app.down(0, sx, sy, now++);
                app.up(0, sx, sy);
            }
            const auto [x, y] = key_point(app, "Space");
            app.down(0, x, y, now++);
            app.up(0, x, y);
        }
        // A shell's autocapitalize=words follows the same casing (R152).
        App::HostHints words;
        words.autocapitalize = "words";
        app.set_context(std::string("field"), words);
        std::vector<std::string> keys;
        for (auto c : std::u32string(U"iki")) {
            const auto index = letter(keyboard, c);
            keys.push_back(
                std::find_if(keyboard.key_index.begin(), keyboard.key_index.end(), [&](const auto& key) {
                    return key.second == index;
                })->first);
        }
        *path = path_of(keyboard, U"iki");
        sink.text.clear();
        swipe(app, keys, now++);
        settle(app, [&] { return !sink.text.empty(); });
        require(!sink.text.empty() && sink.text.back() == "İki",
                std::string(language) + " autocapitalized words keep the dotted İ");
        app.set_context(std::nullopt);
    }
}
void app_flow(bool ordered_replace) {
    TemporaryDirectory directory;
    fs::create_directories(directory.path / "swipe/lexicons");
    std::ofstream(directory.path / "swipe/lexicons/en-us.tsv") << "hello\t200\nhelo\t100\n";
    // A user profile without a "swipe" entry stands in for any unsupported language.
    fs::create_directories(directory.path / "languages");
    std::ofstream(directory.path / "languages/en-plain.json")
        << R"({"schema_version":1,"id":"en-plain","name":"Plain English","locale":"en-US",)"
        << R"("keymap":{"rules":"evdev","model":"pc105","layout":"us","variant":"","options":[]},)"
        << R"("legends":{"source":"keymap","overrides":{}},"font_families":["Noto Sans"]})";
    Settings settings;
    settings.swipe_typing = true;
    save_settings(directory.path, settings);
    auto path = std::make_shared<std::vector<int>>();
    auto calls = std::make_shared<int>(0);
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.swipe_encoder = [path, calls] {
        auto encoder = std::make_unique<FakeEncoder>();
        encoder->path = path;
        encoder->calls = calls;
        return encoder;
    };
    TextSink sink;
    sink.ordered_replace = ordered_replace;
    App app(options, sink);
    settle(app, [&] { return app.swipe_ready(); });
    *path = path_of(keyboard_for("en-us-full", "en-us"), U"helo");

    // A tap types on release while swipe is active.
    auto [ax, ay] = key_point(app, "KeyA");
    require(app.down(0, ax, ay, 1) && sink.text.empty(), "swipe mode defers a letter until release");
    app.up(0, ax, ay);
    require(sink.text == std::vector<std::string>{"a"} && *calls == 0, "a tap is not decoded");
    {
        // Taps type on release, so two hands overlap: the other hand's press
        // types the held tap first, and neither is dropped.
        const auto [tx, ty] = key_point(app, "KeyT");
        const auto [hx, hy] = key_point(app, "KeyH");
        app.down(0, tx, ty, 1.2);
        app.down(1, hx, hy, 1.3);
        require(sink.text.back() == "t", "the other hand's press types the held tap first");
        app.up(0, tx, ty);
        app.up(1, hx, hy);
        const auto [sx, sy] = key_point(app, "Space");
        app.down(0, tx, ty, 1.4);
        app.down(1, sx, sy, 1.5);
        app.up(1, sx, sy);
        app.up(0, tx, ty);
        require(sink.text == std::vector<std::string>{"a", "t", "h", "t", " "},
                "overlapping presses from two hands type in press order");
        sink.text = {"a"};
    }
    {
        // A trembling tap that drifts just past its key into the next one
        // still types its letter; it is not decoded as a swipe.
        const auto [sx, sy] = key_point(app, "KeyS");
        const double drift = ax + (sx - ax) * .6;
        app.down(0, ax, ay, 1.6);
        app.move(0, drift, ay);
        app.up(0, drift, ay);
        require(sink.text == std::vector<std::string>{"a", "a"} && *calls == 0,
                "a tap that drifts over the key edge still types");
        sink.text = {"a"};
    }

    swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
    require(sink.text.size() == 1, "a swipe sends nothing before its result");
    settle(app, [&] { return sink.text.size() == 2; });
    require(sink.text.back() == " hello", "the swiped word is committed, after the typed a: Auto-space");
    require(has_control(app.view(), "swipe-candidate-1"), "alternatives are offered");
    require(app.view().swipe_trail.empty(), "the trail clears when the swipe ends");

    swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 3);
    settle(app, [&] { return sink.text.size() == 3; });
    require(sink.text.back() == " hello", "consecutive swiped words get a space");

    sink.events.clear();
    click(app, "swipe-candidate-1");
    int backspaces = 0;
    for (const auto& [code, value] : sink.events) {
        backspaces += code == KEY_BACKSPACE && value == 1;
    }
    if (ordered_replace) {
        require(backspaces == 0 && sink.replaced == std::vector<std::size_t>{5} &&
                    sink.text.back() == "helo",
                "local text replaces the word in one ordered request, without libei Backspace");
    } else {
        require(backspaces == 5 && sink.text.back() == "helo",
                "an alternative replaces only the swiped word");
    }
    require(control(app.view(), "swipe-candidate-1").selected, "the chosen alternative is marked");

    const auto [sx, sy] = key_point(app, "Space");
    app.down(0, sx, sy, 4);
    app.up(0, sx, sy);
    require(!has_control(app.view(), "swipe-candidate-0"), "other input discards alternatives");

    // Shift capitalizes; a canceled decode never types.
    const auto [shx, shy] = key_point(app, "ShiftLeft");
    app.down(0, shx, shy, 5);
    app.up(0, shx, shy);
    swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 6);
    settle(app, [&] { return sink.text.back() == "Hello"; });
    require(sink.text.back() == "Hello", "a latched Shift capitalizes the swiped word");
    app.down(0, shx, shy, 6.5);
    app.up(0, shx, shy);
    swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 6.6);
    settle(app, [&] { return sink.text.back() == " Hello"; });
    require(sink.text.back() == " Hello", "a Shift tap between swiped words keeps the space");
    app.down(0, shx, shy, 6.7);
    app.tick(7.7); // held: Shift locks
    app.up(0, shx, shy);
    swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 7.8);
    settle(app, [&] { return sink.text.back() == " HELLO"; });
    require(sink.text.back() == " HELLO", "a locked Shift types the swiped word in capitals");
    app.down(0, shx, shy, 7.9);
    app.up(0, shx, shy);
    const auto count = sink.text.size();
    swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 7);
    app.cancel();
    settle(app, [&] { return false; }, 200);
    require(sink.text.size() == count, "a decode cancelled by hiding is discarded");

    // Leaving the panel mid-swipe drops the path, and the release types nothing.
    auto [hx, hy] = key_point(app, "KeyH");
    const auto [ex, ey] = key_point(app, "KeyE");
    app.down(0, hx, hy, 8);
    app.move(0, ex, ey);
    require(!app.view().swipe_trail.empty() && app.pointer_pressed(0),
            "a swipe still captures its pointer, so lost tracking can cancel it");
    app.cancel_pointer(0);
    app.up(0, ex, ey);
    settle(app, [&] { return false; }, 200);
    require(sink.text.size() == count, "a cancelled pointer leaves no swipe behind");
    swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 9);
    settle(app, [&] { return sink.text.size() == count + 1; });
    app.cancel_pointer(0); // The laser leaves, perhaps to click another field.
    swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 10);
    settle(app, [&] { return sink.text.size() == count + 2; });
    require(sink.text.back() == "hello", "pointing away clears the automatic space");

    // Settings: enabled for a supported language, disabled otherwise.
    app.show_settings();
    auto swipe_box = control(app.view(), "swipe-typing");
    require(swipe_box.enabled && swipe_box.selected, "swipe checkbox reflects the saved choice");
    bool note = false;
    for (const auto& label : app.view().field_labels) {
        note |= label.text == "Powered by FUTO Swipe";
    }
    require(note, "the FUTO notice is shown beside the checkbox");
    click(app, "language");
    {
        const auto popup = *app.view().popup;
        app.move(0, popup.x + 10, popup.y + 10);
        app.scroll(0, 0, -100); // Start at the top of the list, whatever is selected.
    }
    for (int i = 0; i < 30 && !has_control(app.view(), "choose:language:en-plain"); ++i) {
        const auto popup = *app.view().popup;
        app.move(0, popup.x + 10, popup.y + 10);
        app.scroll(0, 0, 1);
    }
    click(app, "choose:language:en-plain");
    swipe_box = control(app.view(), "swipe-typing");
    require(!swipe_box.enabled && !swipe_box.selected, "unsupported languages disable swipe");
    note = false;
    for (const auto& label : app.view().field_labels) {
        note |= label.text == "Powered by FUTO Swipe" && !label.enabled && label.size < 22;
    }
    require(note, "the smaller notice stays visible and dims with its option");
    click(app, "apply");
    app.flush_settings();
    std::vector<std::string> errors;
    require(load_settings(directory.path, errors).swipe_typing,
            "the saved choice survives a disabled language");

    // A profile without a word list types on press again.
    const auto before = sink.text.size();
    const auto [fx, fy] = key_point(app, "KeyQ");
    app.down(0, fx, fy, 9);
    require(sink.text.size() == before + 1, "without swipe, letters still type on press");
    app.up(0, fx, fy);
}

// The trail repaints only its extent; that must equal a full repaint.
// The middle of the clear gap on the line from one key's point to another's.
std::pair<double, double> gap_between(App& app, const std::string& from, const std::string& to) {
    const auto view = app.view();
    const auto [ax, ay] = key_point(app, from);
    const auto [bx, by] = key_point(app, to);
    double first = -1, last = -1;
    for (int i = 0; i <= 400; ++i) {
        const double t = i / 400.0;
        if (!app.renderer.hit_key(view, ax + (bx - ax) * t, ay + (by - ay) * t)) {
            first = first < 0 ? t : first;
            last = t;
        }
    }
    require(first >= 0, "a gap lies between " + from + " and " + to);
    const double t = (first + last) / 2;
    return {ax + (bx - ax) * t, ay + (by - ay) * t};
}
// With Extended key collision off, a gap between letters only starts swipes.
void swipes_between_keys() {
    TemporaryDirectory directory;
    fs::create_directories(directory.path / "swipe/lexicons");
    std::ofstream(directory.path / "swipe/lexicons/en-us.tsv") << "hello\t200\nhelo\t100\n";
    Settings settings;
    settings.swipe_typing = true;
    settings.extended_key_collision = false;
    save_settings(directory.path, settings);
    auto path = std::make_shared<std::vector<int>>();
    auto calls = std::make_shared<int>(0);
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.swipe_encoder = [path, calls] {
        auto encoder = std::make_unique<FakeEncoder>();
        encoder->path = path;
        encoder->calls = calls;
        return encoder;
    };
    TextSink sink;
    App app(options, sink);
    settle(app, [&] { return app.swipe_ready(); });
    *path = path_of(keyboard_for("en-us-full", "en-us"), U"helo");
    auto swipe_from = [&](std::pair<double, double> start, double now) {
        auto [x, y] = start;
        app.down(0, x, y, now);
        for (const auto* action : {"KeyE", "KeyL", "KeyO"}) {
            const auto [nx, ny] = key_point(app, action);
            for (int step = 1; step <= 4; ++step) {
                app.move(0, x + (nx - x) * step / 4, y + (ny - y) * step / 4);
            }
            x = nx;
            y = ny;
        }
        app.up(0, x, y);
    };
    auto tap = [&](double x, double y, double now) {
        const bool pressed = app.down(0, x, y, now);
        return app.up(0, x, y) || pressed;
    };

    const auto [gx, gy] = gap_between(app, "KeyG", "KeyH");
    const auto* nearest = app.renderer.swipe_key(app.view(), gx, gy);
    require(!app.renderer.hit_key(app.view(), gx, gy) && nearest &&
                (nearest->id == "KeyG" || nearest->id == "KeyH"),
            "a gap between letters belongs to the nearer letter");
    require(!tap(gx, gy, 1) && sink.text.empty() && *calls == 0,
            "a tap between letters presses and releases no key, and types nothing");

    swipe_from({gx, gy}, 2);
    settle(app, [&] { return !sink.text.empty(); });
    require(sink.text == std::vector<std::string>{"hello"} && *calls == 1,
            "a swipe can start between letters");
    require(has_control(app.view(), "swipe-candidate-1"), "and offers alternatives");
    tap(gx, gy, 3);
    require(has_control(app.view(), "swipe-candidate-1") && sink.text.size() == 1,
            "a tap between letters leaves the word and its alternatives");

    const auto [shift_x, shift_y] = key_point(app, "ShiftLeft");
    tap(shift_x, shift_y, 4);
    tap(gx, gy, 4.1);
    require(!app.view().keyboard->modifiers().empty(), "a tap between letters leaves Shift latched");
    swipe_from({gx, gy}, 5);
    settle(app, [&] { return sink.text.back() == "Hello"; });
    require(app.view().keyboard->modifiers().empty(), "a swipe from between letters uses the latch");

    // Half of each gap belongs to the letter, beside a key that isn't one too.
    auto first_miss = [&](double x, double y, double dx, double dy) {
        while (app.renderer.hit_key(app.view(), x, y)) {
            x += dx;
            y += dy;
        }
        return std::pair{x, y};
    };
    const auto [ax, ay] = key_point(app, "KeyA");
    const auto [below_x, below_y] = first_miss(ax, ay, 0, 1);
    const auto* below = app.renderer.swipe_key(app.view(), below_x, below_y);
    require(below && below->id == "KeyA", "the gap under a letter starts a swipe on it");
    const auto [left_x, left_y] = first_miss(ax, ay, -1, 0);
    const auto* beside = app.renderer.swipe_key(app.view(), left_x, left_y);
    require(beside && beside->id == "KeyA", "so does the gap beside it");
    double caps_x = left_x;
    while (!app.renderer.hit_key(app.view(), caps_x, left_y)) {
        caps_x -= 1;
    }
    require(!app.renderer.swipe_key(app.view(), caps_x + 1, left_y),
            "but not the half of the gap by Caps Lock");

    click(app, "swipe-toggle");
    const auto typed = sink.text;
    require(!app.renderer.swipe_key(app.view(), gx, gy) && !tap(gx, gy, 6) && sink.text == typed,
            "with swipe off a gap starts nothing");
}
// With it on, as by default, half the gap is the letter's own: a tap there
// types it, and a swipe starts there as on the key.
void swipes_from_key_areas() {
    TemporaryDirectory directory;
    fs::create_directories(directory.path / "swipe/lexicons");
    std::ofstream(directory.path / "swipe/lexicons/en-us.tsv") << "hello\t200\nhelo\t100\n";
    Settings settings;
    settings.swipe_typing = true;
    save_settings(directory.path, settings);
    auto path = std::make_shared<std::vector<int>>();
    auto calls = std::make_shared<int>(0);
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.swipe_encoder = [path, calls] {
        auto encoder = std::make_unique<FakeEncoder>();
        encoder->path = path;
        encoder->calls = calls;
        return encoder;
    };
    TextSink sink;
    App app(options, sink);
    settle(app, [&] { return app.swipe_ready(); });
    *path = path_of(keyboard_for("en-us-full", "en-us"), U"helo");
    const auto view = app.input_view();
    const auto [left, top] = app.renderer.layout_point(view, 0, 0);
    const auto [right, bottom] = app.renderer.layout_point(view, 1000, 1000);
    // G ends at 521.7 and H starts at 527.7: 523 is in G's half of the gap.
    const double gx = (523 - left) * 1000 / (right - left), gy = (240 - top) * 1000 / (bottom - top);
    const auto* key = app.renderer.hit_key(view, gx, gy);
    require(key && key->id == "KeyG" && !view.swipe_reach, "G's half of the gap is G's");
    app.down(0, gx, gy, 1);
    app.up(0, gx, gy);
    settle(app, [&] { return !sink.text.empty(); });
    require(sink.text == std::vector<std::string>{"g"} && *calls == 0, "a tap there types G");
    double x = gx, y = gy;
    app.down(0, x, y, 2);
    for (const auto* action : {"KeyE", "KeyL", "KeyO"}) {
        const auto [nx, ny] = key_point(app, action);
        for (int step = 1; step <= 4; ++step) {
            app.move(0, x + (nx - x) * step / 4, y + (ny - y) * step / 4);
        }
        x = nx;
        y = ny;
    }
    app.up(0, x, y);
    settle(app, [&] { return sink.text.size() == 2; });
    require(sink.text.back() == " hello" && *calls == 1,
            "and a swipe starts there as on G, a word after the typed g");
}
void trail_repaint() {
    TemporaryDirectory directory;
    Settings settings;
    settings.swipe_typing = true;
    save_settings(directory.path, settings);
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.swipe_encoder = [] { return std::unique_ptr<SwipeEncoder>(); };
    TextSink sink;
    App app(options, sink);
    settle(app, [&] { return app.swipe_ready(); });
    auto identical = [&](double now) {
        const auto partial = app.renderer.rgba();
        app.renderer.paint(app.view(), now, true);
        const auto full = app.renderer.rgba();
        int count = 0, left = panel_width, top = texture_height, right = -1, bottom = -1;
        for (std::size_t i = 0; i < full.size(); i += 4) {
            if (!std::equal(full.begin() + static_cast<std::ptrdiff_t>(i),
                            full.begin() + static_cast<std::ptrdiff_t>(i + 4),
                            partial.begin() + static_cast<std::ptrdiff_t>(i))) {
                const int px = static_cast<int>(i / 4 % panel_width),
                          py = static_cast<int>(i / 4 / panel_width);
                if (!count++) {
                    std::cerr << "first difference at " << px << "," << py << ": partial "
                              << int(partial[i]) << "," << int(partial[i + 1]) << ","
                              << int(partial[i + 2]) << "," << int(partial[i + 3]) << " full "
                              << int(full[i]) << "," << int(full[i + 1]) << "," << int(full[i + 2])
                              << "," << int(full[i + 3]) << '\n';
                }
                left = std::min(left, px);
                right = std::max(right, px);
                top = std::min(top, py);
                bottom = std::max(bottom, py);
            }
        }
        if (count) {
            std::cerr << count << " pixels differ in " << left << "," << top << " - " << right << ","
                      << bottom << " (texture coordinates)\n";
        }
        return count == 0;
    };
    app.paint(1);
    auto [x, y] = key_point(app, "KeyQ");
    app.down(0, x, y, 1);
    app.paint(1.1);
    for (const auto* action : {"KeyB", "KeyP", "KeyA"}) {
        const auto [nx, ny] = key_point(app, action);
        // Laser coordinates are fractional; damage must still cover whole pixels.
        for (int step = 1; step <= 6; ++step) {
            app.move(0, x + (nx - x) * step / 6 + 0.37 * step, y + (ny - y) * step / 6 + 0.61);
            app.paint(1.2);
        }
        x = nx;
        y = ny;
    }
    require(!app.view().swipe_trail.empty() && identical(1.2),
            "a partial trail repaint matches a full one");
    app.up(0, x, y);
    app.paint(1.3);
    require(identical(1.3), "removing the trail leaves no residue");
    // A trail repaints only its newest segment while it grows, so every
    // intermediate frame must match a full repaint too, not just the last.
    std::tie(x, y) = key_point(app, "KeyZ");
    app.down(0, x, y, 2);
    for (const auto* action : {"KeyY", "KeyM", "KeyQ"}) {
        const auto [nx, ny] = key_point(app, action);
        for (int step = 1; step <= 6; ++step) {
            app.move(0, x + (nx - x) * step / 6 + 0.29 * step, y + (ny - y) * step / 6 + 0.43);
            app.paint(2.1);
            require(identical(2.1), "each frame of a growing trail matches a full repaint");
        }
        x = nx;
        y = ny;
    }
    app.up(0, x, y);
    app.paint(2.2);
    require(identical(2.2), "the ended trail leaves no residue");
    app.cancel();
}
// Needs the Pinyin engine module, which Frame builds include.
// Unchanged word lists are not parsed again; edits and a release load them
// anew. Only a release that names the encoder loads that again.
void service_reuse() {
    TemporaryDirectory directory;
    const auto path = directory.path / "words.tsv";
    std::ofstream(path) << "hello\t200\n";
    auto encoders = std::make_shared<std::atomic<int>>(0);
    SwipeService service([encoders] {
        ++*encoders;
        return std::unique_ptr<SwipeEncoder>();
    });
    const auto keyboard = std::make_shared<const SwipeKeyboard>(keyboard_for("en-us-full", "en-us"));
    auto prepare = [&](std::shared_ptr<const SwipeKeyboard> board) {
        service.prepare(std::move(board), path);
        for (int i = 0; i < 400 && !service.ready(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    };
    prepare(keyboard);
    prepare(std::make_shared<const SwipeKeyboard>(*keyboard)); // Reload builds an equal copy.
    require(service.loads() == 1, "an unchanged word list for an equal keyboard is not parsed again");
    prepare(std::make_shared<const SwipeKeyboard>(keyboard_for("international-full", "de-de")));
    require(service.loads() == 2, "another keyboard parses the list again");
    std::ofstream(path) << "hello\t200\nhelp\t150\n";
    prepare(keyboard);
    require(service.loads() == 3, "an edited word list is parsed again");
    service.release();
    prepare(keyboard);
    require(service.loads() == 4, "a released word list loads again");
    require(*encoders == 1, "a word list release keeps the encoder");
    service.release(true);
    prepare(keyboard);
    require(service.loads() == 5 && *encoders == 2, "a released encoder loads again");
}
// The toolbar switch keeps the encoder, so switching back is quick; turning
// swipe typing off in Settings frees it, and turning it on loads it again.
void encoder_release() {
    TemporaryDirectory directory;
    fs::create_directories(directory.path / "swipe/lexicons");
    std::ofstream(directory.path / "swipe/lexicons/en-us.tsv") << "hello\t200\n";
    Settings settings;
    settings.swipe_typing = true;
    save_settings(directory.path, settings);
    auto encoders = std::make_shared<std::atomic<int>>(0);
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.swipe_encoder = [encoders] {
        ++*encoders;
        return std::unique_ptr<SwipeEncoder>();
    };
    TextSink sink;
    App app(options, sink);
    settle(app, [&] { return app.swipe_ready(); });
    require(*encoders == 1, "swipe typing loads the encoder");
    click(app, "swipe-toggle");
    click(app, "swipe-toggle");
    settle(app, [&] { return app.swipe_ready(); });
    require(app.swipe_ready() && *encoders == 1, "the toolbar switch keeps the encoder");
    auto set_option = [&](bool on) {
        app.show_settings();
        if (control(app.view(), "swipe-typing").selected != on) {
            click(app, "swipe-typing");
        }
        click(app, "apply");
        app.flush_settings();
        app.summon();
    };
    set_option(false);
    set_option(true);
    settle(app, [&] { return app.swipe_ready() && *encoders == 2; });
    require(app.swipe_ready() && *encoders == 2, "the option frees the encoder and loads it again");
}
// The laser leaving while a released swipe is decoding: the target's cursor
// may move before the result arrives, so the word is discarded.
void leave_while_decoding() {
    TemporaryDirectory directory;
    fs::create_directories(directory.path / "swipe/lexicons");
    std::ofstream(directory.path / "swipe/lexicons/en-us.tsv") << "hello\t200\nhelo\t100\n";
    Settings settings;
    settings.swipe_typing = true;
    save_settings(directory.path, settings);
    auto path =
        std::make_shared<std::vector<int>>(path_of(keyboard_for("en-us-full", "en-us"), U"helo"));
    auto calls = std::make_shared<int>(0);
    auto hold = std::make_shared<std::atomic<bool>>(false);
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.swipe_encoder = [path, calls, hold] {
        auto encoder = std::make_unique<FakeEncoder>();
        encoder->path = path;
        encoder->calls = calls;
        encoder->hold = hold;
        return encoder;
    };
    TextSink sink;
    App app(options, sink);
    settle(app, [&] { return app.swipe_ready(); });
    *hold = true;
    swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 1);
    app.cancel_pointer(0);
    *hold = false;
    settle(app, [&] { return !app.view().status.empty(); });
    require(sink.text.empty() && !has_control(app.view(), "swipe-candidate-0") &&
                app.view().status.starts_with("Swipe discarded"),
            "a word decoded after the laser left is discarded, with a notice");
    swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
    settle(app, [&] { return sink.text.size() == 1; });
    require(sink.text.back() == "hello" && has_control(app.view(), "swipe-candidate-0"),
            "the next swipe types without an inherited space and offers alternatives");
}
// Suggestions start after the first toolbar row and end before Close, with
// the numpad shown or hidden and with or without the language button.
void suggestions_clear_the_toolbar() {
    for (const bool hide_numpad : {false, true}) {
        for (const bool favorite : {false, true}) {
            TemporaryDirectory directory;
            fs::create_directories(directory.path / "swipe/lexicons");
            std::ofstream(directory.path / "swipe/lexicons/en-us.tsv") << "hello\t200\nhelo\t100\n";
            Settings settings;
            settings.swipe_typing = true;
            settings.hide_numpad = hide_numpad;
            if (favorite) {
                settings.favorites.push_back(
                    {"de", "German", {"international-full", "de-de", "graphite"}});
            }
            save_settings(directory.path, settings);
            auto path = std::make_shared<std::vector<int>>(
                path_of(keyboard_for("en-us-full", "en-us"), U"helo"));
            Options options;
            options.config_dir = directory.path;
            options.mode = Mode::Vr;
            options.input = InputBackend::Ei;
            options.start_enabled = true;
            options.swipe_encoder = [path] {
                auto encoder = std::make_unique<FakeEncoder>();
                encoder->path = path;
                encoder->calls = std::make_shared<int>(0);
                return encoder;
            };
            TextSink sink;
            App app(options, sink);
            settle(app, [&] { return app.swipe_ready(); });
            swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 1);
            settle(app, [&] { return has_control(app.view(), "swipe-candidate-1"); });
            const auto view = app.view();
            const auto close = control(view, "close").bounds;
            double toolbar_end = 0;
            for (const auto& c : view.controls) {
                if (c.action.kind != ControlKind::SwipeCandidate && c.id != "close" &&
                    c.bounds.y == 12) {
                    toolbar_end = std::max(toolbar_end, c.bounds.x + c.bounds.width);
                }
            }
            require(
                !favorite || toolbar_end ==
                                 [&] {
                                     const auto language = control(view, "language-cycle").bounds;
                                     return language.x + language.width;
                                 }(),
                "the language button ends the first row");
            for (const auto& c : view.controls) {
                if (c.action.kind == ControlKind::SwipeCandidate) {
                    require(c.bounds.x > toolbar_end && c.bounds.x + c.bounds.width < close.x &&
                                c.bounds.width > 100,
                            "suggestions sit between the toolbar and Close, readable");
                }
            }
            // With the numpad hidden, passthrough moves to a second row.
            const auto passthrough = control(view, "passthrough").bounds;
            require((passthrough.y > 12) == hide_numpad,
                    "a compact toolbar moves passthrough below the first row");
            require(!hide_numpad || passthrough.x == control(view, "settings").bounds.x,
                    "the second row starts under Settings");
        }
    }
}
// After a failed replacement the field may still hold the old word, so the
// alternatives must go: replacing by the assumed word's length could delete
// text before it ("Xhelo" minus five characters).
void failed_replacement() {
    TemporaryDirectory directory;
    fs::create_directories(directory.path / "swipe/lexicons");
    std::ofstream(directory.path / "swipe/lexicons/en-us.tsv") << "helo\t200\nhello\t100\n";
    Settings settings;
    settings.swipe_typing = true;
    save_settings(directory.path, settings);
    auto path =
        std::make_shared<std::vector<int>>(path_of(keyboard_for("en-us-full", "en-us"), U"helo"));
    auto calls = std::make_shared<int>(0);
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.swipe_encoder = [path, calls] {
        auto encoder = std::make_unique<FakeEncoder>();
        encoder->path = path;
        encoder->calls = calls;
        return encoder;
    };
    TextSink sink;
    sink.ordered_replace = true;
    App app(options, sink);
    settle(app, [&] { return app.swipe_ready(); });
    swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 1);
    settle(app, [&] { return !sink.text.empty(); });
    require(sink.text.back() == "helo" && has_control(app.view(), "swipe-candidate-1"),
            "the swiped word and its alternatives");
    sink.reject_replace = true;
    click(app, "swipe-candidate-1");
    app.tick(monotonic_seconds());
    require(!has_control(app.view(), "swipe-candidate-0") && !app.view().status.empty(),
            "a failed replacement removes the alternatives and says so");
    require(sink.replaced == std::vector<std::size_t>{4}, "only the one replacement was attempted");
    sink.reject_replace = false;
    const auto [ax, ay] = key_point(app, "KeyA");
    app.down(0, ax, ay, 2);
    app.up(0, ax, ay);
    require(sink.text.size() >= 2 && sink.text[sink.text.size() - 2] == " " && sink.text.back() == "a",
            "typing continues after the failure, as a new word");
}
// A failure can become known inside the next suggestion click, before any
// tick: that click must not replace by the length of the undelivered word.
// `polls` is how many more delivery checks pass before the failure shows.
void failure_found_by_click(bool ordered, int polls) {
    TemporaryDirectory directory;
    fs::create_directories(directory.path / "swipe/lexicons");
    std::ofstream(directory.path / "swipe/lexicons/en-us.tsv") << "helo\t200\nhello\t100\n";
    Settings settings;
    settings.swipe_typing = true;
    save_settings(directory.path, settings);
    auto path =
        std::make_shared<std::vector<int>>(path_of(keyboard_for("en-us-full", "en-us"), U"helo"));
    auto calls = std::make_shared<int>(0);
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.swipe_encoder = [path, calls] {
        auto encoder = std::make_unique<FakeEncoder>();
        encoder->path = path;
        encoder->calls = calls;
        return encoder;
    };
    TextSink sink;
    sink.ordered_replace = ordered;
    App app(options, sink);
    settle(app, [&] { return app.swipe_ready(); });
    swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 1);
    settle(app, [&] { return !sink.text.empty(); });
    sink.hold = true;
    click(app, "swipe-candidate-1"); // "hello": its first request stays pending.
    auto backspaces = [&] {
        return std::count(sink.events.begin(), sink.events.end(), std::pair<int, int>{KEY_BACKSPACE, 1});
    };
    require(has_control(app.view(), "swipe-candidate-0") &&
                (ordered ? sink.replaced.size() == 1 : backspaces() == 1),
            "the chosen alternative is pending");
    sink.polls_until_failure = polls; // The result is a failure; no tick sees it first.
    click(app, "swipe-candidate-0");
    require(ordered ? sink.replaced == std::vector<std::size_t>{4} : backspaces() == 1,
            "no second deletion follows a failure found by the click");
    app.tick(monotonic_seconds());
    require(!has_control(app.view(), "swipe-candidate-0") && !app.view().status.empty(),
            "the alternatives are gone and the failure is reported");
}
// Resting and very long gestures keep bounded history; a rest still decodes.
void long_gestures() {
    TemporaryDirectory directory;
    fs::create_directories(directory.path / "swipe/lexicons");
    std::ofstream(directory.path / "swipe/lexicons/en-us.tsv") << "hello\t200\nhelo\t100\n";
    Settings settings;
    settings.swipe_typing = true;
    save_settings(directory.path, settings);
    auto path =
        std::make_shared<std::vector<int>>(path_of(keyboard_for("en-us-full", "en-us"), U"helo"));
    auto calls = std::make_shared<int>(0);
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.swipe_encoder = [path, calls] {
        auto encoder = std::make_unique<FakeEncoder>();
        encoder->path = path;
        encoder->calls = calls;
        return encoder;
    };
    TextSink sink;
    App app(options, sink);
    settle(app, [&] { return app.swipe_ready(); });
    auto [x, y] = key_point(app, "KeyH");
    const auto [ex, ey] = key_point(app, "KeyE");
    app.down(0, x, y, 1);
    app.move(0, ex, ey);
    for (int i = 0; i < 5000; ++i) {
        app.move(0, ex + (i % 2) * .1, ey); // Resting, with sub-pixel jitter.
    }
    require(app.view().swipe_trail.size() < 8, "a resting laser does not grow the gesture");
    for (const auto* action : {"KeyL", "KeyO"}) {
        std::tie(x, y) = key_point(app, action);
        app.move(0, x, y);
    }
    app.up(0, x, y);
    settle(app, [&] { return !sink.text.empty(); });
    require(sink.text == std::vector<std::string>{"hello"}, "a swipe with a long rest still decodes");

    std::tie(x, y) = key_point(app, "KeyH");
    const auto [lx, ly] = key_point(app, "KeyL");
    app.down(0, x, y, 2);
    for (int i = 0; i < 2100; ++i) {
        app.move(0, i % 2 ? lx : x, i % 2 ? ly : y);
    }
    require(app.view().swipe_trail.empty() && app.view().status.find("too long") != std::string::npos,
            "an endless gesture ends without typing");
    app.up(0, x, y);
    settle(app, [&] { return false; }, 200);
    require(sink.text.size() == 1, "nothing types for the ended gesture");
}
// A word list still loading must not hold up keys on the VR thread.
void loading_does_not_block() {
    TemporaryDirectory directory;
    Settings settings;
    settings.swipe_typing = true;
    save_settings(directory.path, settings);
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    // The encoder loads inside the first prepare job, so this stands in for a slow load.
    options.swipe_encoder = [] {
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        return std::unique_ptr<SwipeEncoder>();
    };
    TextSink sink;
    App app(options, sink);
    require(!app.swipe_ready(), "swipe waits for its word list");
    // Found before the clock starts: only the presses and moves are timed,
    // as a real pointer's events arrive with their positions (R449).
    const auto [x, y] = key_point(app, "KeyA");
    const auto hello = key_points(app, {"KeyH", "KeyE", "KeyL", "KeyO"});
    const auto started = std::chrono::steady_clock::now();
    app.down(0, x, y, 1);
    app.up(0, x, y);
    swipe_through(app, hello, 2);
    app.down(0, x, y, 3);
    app.up(0, x, y);
    require(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(150),
            "keys pressed while the word list loads do not wait for it");
    require(!sink.text.empty() && sink.text.front() == "a", "letters type on press while loading");
    settle(app, [&] { return app.swipe_ready(); });
    require(app.swipe_ready(), "swipe becomes ready after loading");
}
// A press that never leaves its letter is a tap even when Swipe typing is ready.
void pinyin_swipe_taps(Options options) {
    options.background_chinese = true;
    options.hosted_fd = 1;
    enum class End { Settled, Release, OtherHand, Focus };
    for (auto language : {"zh-cn-pinyin", "zh-tw-pinyin"}) {
        TemporaryDirectory directory;
        Settings settings;
        settings.swipe_typing = true;
        settings.active = {"en-us-full", language, "graphite"};
        options.config_dir = directory.path;
        save_settings(options.config_dir, settings);
        for (bool full : {false, true}) {
            std::vector<std::string> expected;
            std::string residual;
            for (auto end : {End::Settled, End::Release, End::OtherHand, End::Focus}) {
                TextSink target;
                target.window = 8;
                App app(options, target);
                App::HostHints terminal;
                terminal.purpose = "terminal";
                app.set_context("field");
                settle(app, [&] { return app.swipe_ready(); });
                require(app.swipe_ready(), "Pinyin tap test has a ready swipe service");
                const auto press = [&](const char* code, unsigned pointer = 1) {
                    const auto [x, y] = key_point(app, code);
                    app.down(pointer, x, y, monotonic_seconds());
                    app.up(pointer, x, y);
                };
                for (int i = 0; i < (full ? 14 : 1); ++i) {
                    for (auto key : {"KeyN", "KeyI", "KeyH", "KeyA", "KeyO"}) {
                        press(key);
                    }
                }
                if (full) {
                    press("KeyN");
                    press("KeyI");
                }
                settle(app, [&] { return app.view().candidates.has_value(); }, 6000);
                require(app.view().candidates && target.text.empty(), "the initial reading settles");
                if (!full) {
                    press("ShiftLeft");
                }
                const auto [x, y] = key_point(app, "KeyA");
                app.down(1, x, y, monotonic_seconds());
                require(target.text.empty() && app.pointer_pressed(1), "the tap waits for release");
                if (end != End::Settled) {
                    app.set_context("field", terminal);
                }
                if (end == End::OtherHand) {
                    // Shift can act before conversion and finishes the earlier tap.
                    press("ShiftLeft", 2);
                    require(!app.pointer_pressed(1), "the other hand retired the earlier pointer");
                }
                app.up(1, x, y);
                require(!app.pointer_pressed(1), "release leaves no visual key hold");
                if (end != End::Settled) {
                    require(target.text.empty(), "the callback does not settle the new lookup");
                }
                if (end == End::Focus) {
                    ++target.serial;
                    app.tick(monotonic_seconds());
                    require(target.text.empty() && app.view().preedit.empty(),
                            "a delayed swipe tap cannot follow focus");
                    continue;
                }
                settle(app, [&] { return target.text.size() >= (full ? 1u : 2u); }, 6000);
                app.tick(monotonic_seconds());
                if (end == End::Settled) {
                    expected = target.text;
                    residual = app.view().preedit;
                    require(full ? expected.size() == 1 && !expected.front().empty() && !residual.empty()
                                 : expected == std::vector<std::string>{"你好", "A"} && residual.empty(),
                            "control delivers a prefix or the conversion followed by Shift+A");
                } else {
                    require(target.text == expected && app.view().preedit == residual &&
                                !app.pointer_pressed(2),
                            "deferred tap preserves delivery order, modifiers and remaining spelling");
                }
            }
        }
    }
}
int chinese_flow() {
    if (!CjkComposer::supported("chinese-pinyin-simplified")) {
        std::cout << "Pinyin engine not built\n";
        return 77;
    }
    TemporaryDirectory directory;
    Settings settings;
    settings.swipe_typing = true;
    settings.active = {"en-us-full", "zh-cn-pinyin", "graphite"};
    save_settings(directory.path, settings);
    auto path = std::make_shared<std::vector<int>>();
    auto calls = std::make_shared<int>(0);
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.swipe_encoder = [path, calls] {
        auto encoder = std::make_unique<FakeEncoder>();
        encoder->path = path;
        encoder->calls = calls;
        return encoder;
    };
    pinyin_swipe_taps(options);
    TextSink sink;
    sink.window = 3;
    App app(options, sink);
    settle(app, [&] { return app.swipe_ready(); });
    require(app.selection().language == "zh-cn-pinyin", "Pinyin profile is active");
    {
        auto async_options = options;
        async_options.background_chinese = true;
        auto bent = std::make_shared<std::atomic<bool>>(false);
        async_options.swipe_encoder = [path, calls, bent] {
            auto encoder = std::make_unique<FakeEncoder>();
            encoder->path = path;
            encoder->calls = calls;
            encoder->bent = bent;
            return encoder;
        };
        TextSink target;
        target.window = 8;
        App live(async_options, target);
        live.set_context("swipe-field");
        settle(live, [&] { return live.swipe_ready(); });
        *path = path_of(keyboard_for("en-us-full", "zh-cn-pinyin"), U"nihao");
        const auto press = [&](const std::string& action) {
            const auto [x, y] = key_point(live, action);
            live.down(0, x, y, monotonic_seconds());
            live.up(0, x, y);
        };
        press("KeyN");
        press("KeyI");
        settle(live, [&] { return live.view().candidates.has_value(); });
        const auto settled = live.view();
        require(settled.candidates && !settled.candidates->chips.empty(), "a chip before a swipe");
        const auto old = settled.candidates->chips.front().bounds;
        *path = path_of(keyboard_for("en-us-full", "zh-cn-pinyin"), U"hao");
        swipe(live, {"KeyH", "KeyA", "KeyO"}, monotonic_seconds());
        live.down(1, old.x + old.width / 2, old.y + old.height / 2, monotonic_seconds());
        live.up(1, old.x + old.width / 2, old.y + old.height / 2);
        settle(live, [&] {
            const auto view = live.view();
            return view.preedit != settled.preedit && view.candidates.has_value();
        });
        live.tick(monotonic_seconds());
        require(!live.view().preedit.empty() && target.text.empty(),
                "a chip from before the swipe never selects a new row at the old coordinates");
        press("Escape");
        *path = path_of(keyboard_for("en-us-full", "zh-cn-pinyin"), U"nihao");
        // Both swipes finish before the next tick can take the first word.
        swipe(live, {"KeyN", "KeyI", "KeyH", "KeyA", "KeyO"}, monotonic_seconds());
        const auto [nx, ny] = key_point(live, "KeyN");
        const auto [ax, ay] = key_point(live, "KeyA");
        const auto [ox, oy] = key_point(live, "KeyO");
        live.down(0, nx, ny, monotonic_seconds());
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        live.move(0, ax, ay);
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        live.move(0, ox, oy);
        live.up(0, ox, oy);
        const auto both_words = [&] {
            auto reading = live.view().preedit;
            std::erase(reading, ' ');
            return reading == "nihaonihao";
        };
        settle(live, both_words);
        require(both_words() && *bent, "a deferred second swipe preserves the bend through the A key");
        press("Escape");
        for (bool change_focus : {true, false}) {
            for (int i = 0; i < 35; ++i) {
                press("KeyN");
                press("KeyI");
            }
            settle(live, [&] { return live.view().candidates.has_value(); });
            const auto before = live.view().preedit;
            swipe(live, {"KeyN", "KeyI", "KeyH", "KeyA", "KeyO"}, monotonic_seconds());
            settle(live, [&] { return live.view().preedit != before; });
            require(live.view().preedit != before && target.text.empty(),
                    "the swipe yields a tick at the full, still undelivered reading");
            if (change_focus) {
                target.window = 9;
                live.tick(monotonic_seconds());
                require(live.view().preedit.empty() && target.text.empty(),
                        "a target change discards the deferred suffix and its prefix");
            } else {
                App::HostHints terminal;
                terminal.purpose = "terminal";
                live.set_context("swipe-field", terminal);
                press("KeyX");
                const auto appended = [&] {
                    auto reading = live.view().preedit;
                    std::erase(reading, ' ');
                    return reading.ends_with("haox");
                };
                settle(live, appended);
                require(target.text.size() == 1, "a resumed swipe sends exactly one prefix");
                require(appended(), "the resumed swipe precedes a subsequent tap");
            }
        }
    }
    {
        const auto press = [&](const std::string& action) {
            const auto [x, y] = key_point(app, action);
            app.down(0, x, y, monotonic_seconds());
            app.up(0, x, y);
        };
        press("KeyN");
        press("KeyI");
        for (int i = 2; i < 72; ++i) {
            press("KeyZ");
        }
        const auto original = app.view().preedit;
        *path = path_of(keyboard_for("en-us-full", "zh-cn-pinyin"), U"shi");
        swipe(app, {"KeyS", "KeyH", "KeyI"}, 0.5);
        settle(app, [&] { return !app.view().status.empty(); });
        require(!app.view().status.empty() && app.view().preedit == original && sink.text.empty(),
                "a refused swipe restores the raw prefix and every previously typed key");
        press("Escape");
        press("Escape");
    }
    *path = path_of(keyboard_for("en-us-full", "zh-cn-pinyin"), U"nihao");
    swipe(app, {"KeyN", "KeyI", "KeyH", "KeyA", "KeyO"}, 1);
    settle(app, [&] { return !app.view().preedit.empty(); });
    settle(app, [&] { return app.view().candidates.has_value(); });
    require(!app.view().preedit.empty() && app.view().candidates &&
                !app.view().candidates->chips.empty(),
            "a Pinyin swipe fills the composer and offers characters");
    require(sink.text.empty() && !has_control(app.view(), "swipe-candidate-0"),
            "nothing is sent and no Latin alternatives appear");
    {
        // A known target handoff discards both its old reading and the decoding
        // swipe. Nothing can go to the other window (R445, R479).
        swipe(app, {"KeyN", "KeyI", "KeyH", "KeyA", "KeyO"}, 1.5);
        sink.window = 7; // before any tick takes the result
        settle(app, [&] { return !app.view().status.empty(); });
        require(app.view().preedit.empty() && sink.text.empty() &&
                    app.view().status.starts_with("Swipe discarded: another window"),
                "a Pinyin swipe finishing in another window is discarded");
        sink.window = 3;
        app.tick(monotonic_seconds());
    }
    const auto before = app.view().preedit;
    const auto [x, y] = key_point(app, "KeyA");
    app.down(0, x, y, 2);
    require(app.view().preedit == before, "a Pinyin tap waits for release");
    app.up(0, x, y);
    require(app.view().preedit != before && sink.text.empty(), "a Pinyin tap types into the composer");
    // Past 72 keys the reading sends its converted front and goes on, as a PC
    // input method does: no swiped word or tap is refused, and none ends the process.
    for (int i = 0; i < 15; ++i) {
        const auto before_swipe = app.view().preedit;
        swipe(app, {"KeyN", "KeyI", "KeyH", "KeyA", "KeyO"}, 3 + i);
        // An earlier focus notice can remain until the next decoded word.
        // Wait for this swipe to change the reading before testing delivery.
        settle(app, [&] { return app.view().preedit != before_swipe && app.view().status.empty(); });
        require(app.view().preedit != before_swipe && app.view().status.empty(),
                "all Pinyin swipes in the long reading are accepted");
        if (i < 14) {
            require(sink.text.empty(), "the initial tap and fourteen swipes stay editable");
        }
    }
    settle(app, [&] { return !sink.text.empty(); });
    require(sink.text.size() == 1 && app.view().status.empty(),
            "a swipe past 72 keys sends the reading's front and goes on");
    for (int i = 0; i < 10; ++i) {
        const auto before_tap = app.view().preedit;
        app.down(0, x, y, 20 + i);
        app.up(0, x, y);
        require(app.view().preedit != before_tap && app.view().status.empty(), "so does a tap");
    }
    {
        // A Shift letter types its capital at once, after the reading, with
        // swipe on as without it (R134).
        const auto [sx, sy] = key_point(app, "ShiftLeft");
        app.down(0, sx, sy, 40);
        app.up(0, sx, sy);
        app.down(0, x, y, 41);
        app.up(0, x, y);
        require(!sink.text.empty() && sink.text.back() == "A" && app.view().preedit.empty(),
                "a Shift tap types the capital after the reading");
    }
    {
        // Without a target it is refused as a press would be: the Focus mode
        // icon shakes, from the refused commit (R160 needed no change).
        const auto typed = sink.text.size();
        const auto shaken = app.view().focus_shake_since;
        app.set_dashboard_focus(true);
        const auto [sx, sy] = key_point(app, "ShiftLeft");
        app.down(0, sx, sy, 43);
        app.up(0, sx, sy);
        app.down(0, x, y, 44);
        app.up(0, x, y);
        require(sink.text.size() == typed && app.view().preedit.empty() &&
                    app.view().focus_shake_since != shaken,
                "a Shift tap without a target is refused as a press is");
        app.set_dashboard_focus(false);
    }
    // A long swiped reading can have a completed prefix waiting behind
    // another request. The ordinary control proves the last swipe produced it.
    const auto nihao = key_points(app, {"KeyN", "KeyI", "KeyH", "KeyA", "KeyO"});
    for (const std::string purpose : {"text", "password", "pin"}) {
        app.set_context("pinyin-" + purpose);
        sink.text.clear();
        sink.hold = true;
        const auto [tx, ty] = key_point(app, "Tab");
        app.down(0, tx, ty, 50);
        app.up(0, tx, ty);
        require(sink.held_pending, "Tab holds the output queue");
        for (int i = 0; i < 15; ++i) {
            swipe_through(app, nihao, 51 + i);
        }
        // Starting the next letter settles the last decode without committing
        // the whole reading. Its release is an ordinary Pinyin tap.
        app.down(0, x, y, 66);
        require(sink.text.empty(), "the prefix is still queued");
        App::HostHints hints;
        hints.purpose = purpose;
        app.set_context("pinyin-" + purpose, hints);
        sink.hold = sink.held_pending = false;
        app.tick(monotonic_seconds());
        require(purpose == "text" ? sink.text.size() == 1 : sink.text.empty(),
                "the queued Pinyin prefix follows the field purpose " + purpose);
        app.up(0, x, y);
    }
    app.cancel();
    return 0;
}
void disabled_by_default() {
    TemporaryDirectory directory;
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    auto calls = std::make_shared<int>(0);
    options.swipe_encoder = [calls] {
        ++*calls;
        return std::unique_ptr<SwipeEncoder>();
    };
    TextSink sink;
    App app(options, sink);
    const auto [x, y] = key_point(app, "KeyA");
    app.down(0, x, y, 1);
    require(sink.text == std::vector<std::string>{"a"}, "default typing sends on press");
    app.up(0, x, y);
    require(*calls == 0, "the swipe engine is not loaded while swipe is off");
}

// The Additional languages popup marks swipe support, and only while swiping
// is on; otherwise its rows say nothing about it.
void languages_popup_marks() {
    TemporaryDirectory directory;
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.swipe_encoder = [] { return std::unique_ptr<SwipeEncoder>(); };
    TextSink sink;
    App app(options, sink);
    auto press = [&](const std::string& id) {
        const auto view = app.view();
        const auto control = std::find_if(view.controls.begin(), view.controls.end(),
                                          [&](const Control& item) { return item.id == id; });
        require(control != view.controls.end(), "the control shows");
        const double x = control->bounds.x + control->bounds.width / 2;
        const double y = control->bounds.y + control->bounds.height / 2;
        app.move(0, x, y);
        app.down(0, x, y, 1);
        app.up(0, x, y);
    };
    // How many listed rows say each thing, as the list runs past what shows.
    auto rows = [&](std::optional<bool> swipe) {
        const auto languages = app.view().languages->languages;
        return std::count_if(languages.begin(), languages.end(),
                             [&](const auto& item) { return item.swipe == swipe; });
    };
    app.show_settings();
    press("additional-languages");
    require(rows(true) == 0 && rows(false) == 0, "no icon while swiping is off");
    require(!app.view().languages->main.swipe, "on the main language either");
    press("languages-close");
    press("swipe-typing");
    press("additional-languages");
    require(rows(true) > 0, "languages with a word list can swipe");
    require(rows(false) > 0, "those without are marked as unsupported");
    require(rows(std::nullopt) == 0, "and every row says which");
    require(app.view().languages->main.swipe == true, "the main language shows it too");
}

// The toolbar's shortcut for Swipe typing follows the languages in the cycle.
// The editor takes swipes as the keyboard does, and its alternatives replace
// only the word they typed.
void swipes_in_the_editor() {
    TemporaryDirectory directory;
    fs::create_directories(directory.path / "swipe/lexicons");
    std::ofstream(directory.path / "swipe/lexicons/en-us.tsv") << "hello\t200\nhelo\t100\n";
    Settings settings;
    settings.swipe_typing = true;
    save_settings(directory.path, settings);
    auto path = std::make_shared<std::vector<int>>();
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::RenderDictation;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    auto calls = std::make_shared<int>(0);
    options.swipe_encoder = [path, calls] {
        auto encoder = std::make_unique<FakeEncoder>();
        encoder->path = path;
        encoder->calls = calls;
        return encoder;
    };
    TextSink sink;
    App app(options, sink);
    settle(app, [&] { return app.swipe_ready(); });
    *path = path_of(keyboard_for("en-us-full", "en-us"), U"helo");
    app.show_dictation();
    auto text = [&] { return app.view().dictation->text; };
    const auto before = text();
    {
        const auto [hx, hy] = key_point(app, "KeyH");
        const auto [ox, oy] = key_point(app, "KeyO");
        app.down(0, hx, hy, 1);
        for (int step = 1; step <= 6; ++step) {
            app.move(0, hx + (ox - hx) * step / 6, hy + (oy - hy) * step / 6);
        }
        require(app.view().swipe_trail.size() > 1, "a swipe in the editor draws its trail");
        app.cancel_pointer(0);
        require(app.view().swipe_trail.empty(), "and the trail ends with it");
    }
    swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
    settle(app, [&] { return text() != before; });
    const auto word = text().find(" hello in one go") != std::string::npos ? "hello" : "helo";
    require(text().find(std::string(" ") + word + " in one go") != std::string::npos,
            "a swiped word joins the editor at the cursor, with its space");
    require(sink.text.empty(), "and nothing reaches the target");
    const auto other = std::string(word) == "hello" ? "helo" : "hello";
    const auto view = app.view();
    const auto candidate =
        std::find_if(view.controls.begin(), view.controls.end(), [&](const Control& c) {
            return c.id.starts_with("swipe-candidate-") && c.label == other;
        });
    require(candidate != view.controls.end(), "its alternatives show");
    click(app, candidate->id);
    require(text().find(std::string(" ") + other + " in one go") != std::string::npos,
            "an alternative replaces just that word");
    auto [ax, ay] = key_point(app, "KeyA");
    app.down(0, ax, ay, 3);
    app.up(0, ax, ay);
    require(text().find(std::string(" ") + other + " a in one go") != std::string::npos,
            "a tap types one letter, on release, after a space: Auto-space");
    const auto [bx, by] = key_point(app, "Backspace");
    app.down(0, bx, by, 3.2);
    app.up(0, bx, by);
    bool left = false;
    for (const auto& control : app.view().controls) {
        left |= control.id.starts_with("swipe-candidate-");
    }
    require(!left, "another key ends the alternatives");
    // A word that doesn't fit stays out whole, and so do its alternatives'
    // replacements of text before it. The notice goes with the text.
    for (const auto [dx, dy] = key_point(app, "KeyD");
         text().size() < DictationEditor::typing_limit - 2;) {
        app.down(0, dx, dy, 3.5);
        app.up(0, dx, dy);
    }
    const auto full = text();
    swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 3.6);
    settle(app, [&] { return !app.view().dictation->notice.empty(); });
    require(text() == full && app.view().dictation->notice.starts_with("The editor is full"),
            "a swiped word too long for the editor says so and types nothing");
    const auto [back_x, back_y] = key_point(app, "Backspace");
    app.down(0, back_x, back_y, 3.7);
    app.up(0, back_x, back_y);
    require(app.view().dictation->notice.empty(), "and making room clears the notice");
    sink.offline = true;
    app.tick(monotonic_seconds());
    const auto connected = text();
    const auto [cx, cy] = key_point(app, "KeyC");
    app.down(0, cx, cy, 4);
    app.up(0, cx, cy);
    require(text() != connected, "the editor is local, so its keys work without a connection");
    sink.offline = false;
    app.tick(monotonic_seconds());
}

// A swiped word replaces a selection. Its space depends on the text it follows,
// whichever way the selection was made.
void swiping_over_a_selection() {
    TemporaryDirectory directory;
    fs::create_directories(directory.path / "swipe/lexicons");
    std::ofstream(directory.path / "swipe/lexicons/en-us.tsv") << "hello\t200\nhelo\t100\n";
    Settings settings;
    settings.swipe_typing = true;
    save_settings(directory.path, settings);
    auto path = std::make_shared<std::vector<int>>();
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::RenderDictation;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.swipe_encoder = [path] {
        auto encoder = std::make_unique<FakeEncoder>();
        encoder->path = path;
        encoder->calls = std::make_shared<int>(0);
        return encoder;
    };
    TextSink sink;
    App app(options, sink);
    settle(app, [&] { return app.swipe_ready(); });
    *path = path_of(keyboard_for("en-us-full", "en-us"), U"helo");
    double now = 1;
    auto tap = [&](const char* id) {
        const auto [x, y] = key_point(app, id);
        app.down(0, x, y, now);
        app.up(0, x, y);
        app.tick(now += .1);
    };
    auto select = [&](const char* arrow, int steps) {
        for (int i = 0; i < steps; ++i) {
            tap("ShiftLeft");
            tap(arrow);
        }
    };
    auto text = [&] { return app.view().dictation->text; };
    auto swiped = [&] {
        const auto before = text();
        swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, now += 1);
        settle(app, [&] { return text() != before; });
    };
    auto after = [&](const char* prefix, const char* rest) {
        return text().find(std::string(prefix) + "hello" + rest) != std::string::npos ||
               text().find(std::string(prefix) + "helo" + rest) != std::string::npos;
    };

    // The sample's cursor follows "application", between words.
    app.show_dictation();
    for (int i = 0; i < 11; ++i) {
        tap("ArrowLeft");
    }
    select("ArrowRight", 11);
    swiped();
    require(after("focused ", " in one go"), "a forward selection takes one space from the text before");

    const auto word = text().find("focused hello ") != std::string::npos ? "hello" : "helo";
    const auto other = std::string(word) == "hello" ? "helo" : "hello";
    const auto view = app.view();
    const auto candidate =
        std::find_if(view.controls.begin(), view.controls.end(), [&](const Control& c) {
            return c.id.starts_with("swipe-candidate-") && c.label == other;
        });
    require(candidate != view.controls.end(), "its alternatives show");
    click(app, candidate->id);
    require(text().find(std::string("focused ") + other + " in one go") != std::string::npos,
            "and an alternative replaces only the word");

    app.show_dictation();
    select("ArrowLeft", 11);
    swiped();
    require(after("focused ", " in one go"), "so does a backward selection");

    app.show_dictation();
    tap("Home");
    select("ArrowRight", 9);
    swiped();
    require(after("", " turns speech") && (text().starts_with("hello") || text().starts_with("helo")),
            "a forward selection of the first word leaves no space");
}

// The way a wearer gets there: the mic key opens the editor and listens, and a
// second press stops, leaving the editor to type in.
void swipes_after_listening() {
    TemporaryDirectory directory;
    fs::create_directories(directory.path / "swipe/lexicons");
    std::ofstream(directory.path / "swipe/lexicons/en-us.tsv") << "hello\t200\nhelo\t100\n";
    // A silent microphone. The real helper would record this machine's own
    // microphone, and any sound there would turn into phrases mid-test.
    std::ofstream(directory.path / "helper.py") << R"PY(
import json, socket
peer = socket.socket(fileno=3)
while True:
    data = peer.recv(65536)
    if not data:
        break
    message = json.loads(data)
    if message["op"] == "capture" and not message["on"]:
        peer.send(b'{"op":"paused"}')
)PY";
    Settings settings;
    settings.swipe_typing = true;
    settings.hide_numpad = true;
    settings.dictation = "server";
    settings.dictation_server = "127.0.0.1";
    save_settings(directory.path, settings);
    auto path = std::make_shared<std::vector<int>>();
    auto calls = std::make_shared<int>(0);
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.dictation_helper = directory.path / "helper.py";
    options.swipe_encoder = [path, calls] {
        auto encoder = std::make_unique<FakeEncoder>();
        encoder->path = path;
        encoder->calls = calls;
        return encoder;
    };
    TextSink sink;
    App app(options, sink);
    settle(app, [&] { return app.swipe_ready(); });
    *path = path_of(keyboard_for("en-us-full", "en-us"), U"helo");
    auto press = [&](const char* id) {
        const auto view = app.view();
        const auto key = std::find_if(view.layout->keys.begin(), view.layout->keys.end(),
                                      [&](const Key& item) { return item.id == id; });
        require(key != view.layout->keys.end(), "the mic key shows");
        const auto r = panel_rect(view, key->bounds);
        app.move(0, r.x + r.width / 2, r.y + r.height / 2);
        app.down(0, r.x + r.width / 2, r.y + r.height / 2, 1);
        app.up(0, r.x + r.width / 2, r.y + r.height / 2);
    };
    press("Dictation");
    require(app.dictation_open() && app.listening(), "the mic key opens the editor and listens");
    const auto toggle = [&] {
        const auto view = app.view();
        return *std::find_if(view.controls.begin(), view.controls.end(),
                             [](const Control& item) { return item.id == "swipe-toggle"; });
    };
    require(!toggle().enabled && toggle().icon == Icon::SwipeOff,
            "the swipe button is disabled while the editor can't be typed in");
    swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
    settle(app, [&] { return !app.view().dictation->text.empty(); }, 200);
    require(app.view().dictation->text.empty() && *calls == 0,
            "while listening the editor is read-only, so a swipe does nothing");
    press("Dictation");
    settle(app, [&] { return !app.listening(); });
    require(app.dictation_open() && !app.listening(), "the mic key stops listening");
    settle(app, [&] { return toggle().enabled; });
    require(toggle().enabled && toggle().icon == Icon::Swipe, "and it returns once it can");
    swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
    settle(app, [&] { return !app.view().dictation->text.empty(); });
    require(!app.view().dictation->text.empty(), "a swipe types once listening has stopped");
}

// A tap the other hand holds types before the mic, Type as I speak's Esc or
// Enter's retry acts on this press, as it was pressed first.
void held_tap_before_dictation_keys() {
    TemporaryDirectory directory;
    fs::create_directories(directory.path / "swipe/lexicons");
    std::ofstream(directory.path / "swipe/lexicons/en-us.tsv") << "hello\t200\nhelo\t100\n";
    // A stand-in microphone: one phrase as listening starts, then quiet.
    std::ofstream(directory.path / "helper.py") << R"PY(
import json, socket
peer = socket.socket(fileno=3)
def send(**m):
    peer.send(json.dumps(m).encode())
while True:
    data = peer.recv(65536)
    if not data:
        break
    message = json.loads(data)
    if message["op"] == "capture" and message["on"]:
        send(op="phrase", id=1)
        send(op="ready", id=1)
    elif message["op"] == "capture":
        send(op="paused")
    elif message["op"] == "prompt":
        send(op="text", id=message["id"], text="Hello there.")
)PY";
    for (const auto* order : {"release", "mic", "esc", "retry"}) {
        const std::string which = order;
        Settings settings;
        settings.swipe_typing = true;
        settings.hide_numpad = true;
        settings.dictation = "server";
        settings.dictation_server = "127.0.0.1";
        settings.dictation_direct = which != "mic";
        save_settings(directory.path, settings);
        auto path = std::make_shared<std::vector<int>>();
        auto calls = std::make_shared<int>(0);
        Options options;
        options.config_dir = directory.path;
        options.mode = Mode::Vr;
        options.input = InputBackend::Ei;
        options.start_enabled = true;
        options.dictation_helper = directory.path / "helper.py";
        options.swipe_encoder = [path, calls] {
            auto encoder = std::make_unique<FakeEncoder>();
            encoder->path = path;
            encoder->calls = calls;
            return encoder;
        };
        TextSink sink;
        App app(options, sink);
        settle(app, [&] { return app.swipe_ready(); });
        const auto tap = [&](const char* id) {
            const auto view = app.view();
            const auto key = std::find_if(view.layout->keys.begin(), view.layout->keys.end(),
                                          [&](const Key& item) { return item.id == id; });
            require(key != view.layout->keys.end(), std::string("the key shows: ") + id);
            const auto r = panel_rect(view, key->bounds);
            app.down(0, r.x + r.width / 2, r.y + r.height / 2, monotonic_seconds());
            app.up(0, r.x + r.width / 2, r.y + r.height / 2);
        };
        const auto [ox, oy] = key_point(app, "KeyO");
        if (which == "release") {
            // A change that keeps the target lets a held tap go as its
            // release would; one that gives the target up drops it.
            app.down(1, ox, oy, monotonic_seconds());
            app.show_settings();
            app.up(1, ox, oy);
            require(sink.text == std::vector<std::string>{"o"}, "opening Settings types a held tap");
            app.back();
            app.down(1, ox, oy, monotonic_seconds());
            app.cancel();
            app.up(1, ox, oy);
            app.down(1, ox, oy, monotonic_seconds());
            app.suspend_input();
            app.up(1, ox, oy);
            require(sink.text.size() == 1, "a cancel or a sleep drops it");
            continue;
        }
        if (which == "mic") {
            app.down(1, ox, oy, monotonic_seconds());
            tap("Dictation");
            require(sink.text == std::vector<std::string>{"o"} && app.dictation_open(),
                    "a held tap types into the app before the mic opens the editor");
            app.up(1, ox, oy);
            require(app.view().dictation->text.empty(), "and not into the editor");
            continue;
        }
        if (which == "esc") {
            tap("Dictation");
            require(app.listening(), "Type as I speak listens");
            settle(app, [&] { return !sink.text.empty(); });
            sink.text.clear();
            app.down(1, ox, oy, monotonic_seconds());
            tap("Escape");
            require(sink.text == std::vector<std::string>{"o"} && !app.listening(),
                    "a held tap types before Esc stops Type as I speak");
            app.up(1, ox, oy);
            require(sink.text.size() == 1, "and only once");
            continue;
        }
        sink.refuse = true;
        tap("Dictation");
        settle(app, [&] { return app.view().status.find("Enter") != std::string::npos; });
        require(sink.text.empty() && app.view().status.find("Enter") != std::string::npos,
                "a refused phrase waits for Enter");
        sink.refuse = false;
        app.down(1, ox, oy, monotonic_seconds());
        tap("Enter");
        settle(app, [&] { return sink.text.size() >= 2; });
        app.up(1, ox, oy);
        require(sink.text == std::vector<std::string>{"o", "Hello there."},
                "a held tap types before Enter's retried phrase");
    }
}

// A launch that cannot type still has the local editor.
void editor_in_preview() {
    TemporaryDirectory directory;
    fs::create_directories(directory.path / "swipe/lexicons");
    std::ofstream(directory.path / "swipe/lexicons/en-us.tsv") << "hello\t200\nhelo\t100\n";
    Settings settings;
    settings.swipe_typing = true;
    save_settings(directory.path, settings);
    auto path = std::make_shared<std::vector<int>>();
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::RenderDictation;
    options.input = InputBackend::None;
    options.swipe_encoder = [path] {
        auto encoder = std::make_unique<FakeEncoder>();
        encoder->path = path;
        encoder->calls = std::make_shared<int>(0);
        return encoder;
    };
    TextSink sink;
    App app(options, sink);
    settle(app, [&] { return app.swipe_ready(); });
    *path = path_of(keyboard_for("en-us-full", "en-us"), U"helo");
    app.show_dictation();
    const auto text = [&] { return app.view().dictation->text; };
    const auto before = text();
    const auto [ax, ay] = key_point(app, "KeyA");
    app.down(0, ax, ay, 1);
    app.up(0, ax, ay);
    require(text().size() == before.size() + 1, "a tap types in the preview's editor");
    const auto tapped = text();
    swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
    settle(app, [&] { return text() != tapped; });
    require(text().size() > tapped.size(), "and so does a swipe");
    const auto swiped = text();
    const auto word = swiped.find("hello") != std::string::npos ? "hello" : "helo";
    const auto other = std::string(word) == "hello" ? "helo" : "hello";
    const auto view = app.view();
    const auto candidate =
        std::find_if(view.controls.begin(), view.controls.end(), [&](const Control& c) {
            return c.id.starts_with("swipe-candidate-") && c.label == other;
        });
    require(candidate != view.controls.end(), "its alternatives show");
    click(app, candidate->id);
    require(text().find(other) != std::string::npos && text() != swiped, "and they replace it");
    require(sink.text.empty() && sink.events.empty(), "nothing leaves the keyboard");
}

// Listening has paused, and a phrase is still being recognized.
void swipes_wait_for_recognition() {
    TemporaryDirectory directory;
    fs::create_directories(directory.path / "swipe/lexicons");
    std::ofstream(directory.path / "swipe/lexicons/en-us.tsv") << "hello\t200\nhelo\t100\n";
    std::ofstream(directory.path / "helper.py") << R"PY(
import json, socket, time
peer = socket.socket(fileno=3)
def send(**m):
    peer.send(json.dumps(m).encode())
while True:
    data = peer.recv(65536)
    if not data:
        break
    message = json.loads(data)
    if message["op"] == "capture" and message["on"]:
        send(op="phrase", id=1)
    elif message["op"] == "capture":
        send(op="ready", id=1)
        send(op="paused")
    elif message["op"] == "prompt":
        time.sleep(.4)
        send(op="text", id=1, text="Hello there.")
)PY";
    Settings settings;
    settings.swipe_typing = true;
    settings.hide_numpad = true;
    settings.dictation = "server";
    settings.dictation_server = "127.0.0.1";
    save_settings(directory.path, settings);
    auto path = std::make_shared<std::vector<int>>();
    auto calls = std::make_shared<int>(0);
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.dictation_helper = directory.path / "helper.py";
    options.swipe_encoder = [path, calls] {
        auto encoder = std::make_unique<FakeEncoder>();
        encoder->path = path;
        encoder->calls = calls;
        return encoder;
    };
    TextSink sink;
    App app(options, sink);
    settle(app, [&] { return app.swipe_ready(); });
    *path = path_of(keyboard_for("en-us-full", "en-us"), U"helo");
    auto press_mic = [&] {
        const auto view = app.view();
        const auto key = std::find_if(view.layout->keys.begin(), view.layout->keys.end(),
                                      [](const Key& item) { return item.id == "Dictation"; });
        require(key != view.layout->keys.end(), "the mic key shows");
        const auto r = panel_rect(view, key->bounds);
        app.move(0, r.x + r.width / 2, r.y + r.height / 2);
        app.down(0, r.x + r.width / 2, r.y + r.height / 2, 1);
        app.up(0, r.x + r.width / 2, r.y + r.height / 2);
    };
    press_mic();
    press_mic();
    swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
    settle(app, [&] {
        const auto view = app.view();
        return view.dictation->text.find("Hello there.") != std::string::npos;
    });
    require(*calls == 0,
            "a swipe waits for the phrase, so its alternatives can't replace the phrase's end");
    require(app.view().dictation->text.find("Hello there.") != std::string::npos,
            "the phrase arrives whole");
}

void toolbar_toggle() {
    TemporaryDirectory directory;
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.swipe_encoder = [] {
        auto encoder = std::make_unique<FakeEncoder>();
        encoder->calls = std::make_shared<int>(0);
        return encoder;
    };
    auto config = [&](const std::string& language, const std::string& favorites, bool swipe = true,
                      const std::string& layout = "en-us-full") {
        std::ofstream(directory.path / "config.json")
            << R"({"schema_version":1,"active":{"layout":")" << layout << R"(","language":")" << language
            << R"(","theme":"graphite"},"swipe_typing":)" << (swipe ? "true" : "false")
            << R"(,"favorites":[)" << favorites << "]}";
    };
    auto button = [](App& app) {
        const auto view = app.view();
        const auto found = std::find_if(view.controls.begin(), view.controls.end(),
                                        [](const Control& item) { return item.id == "swipe-toggle"; });
        return found == view.controls.end() ? std::optional<Control>{} : std::optional{*found};
    };
    auto press = [](App& app, const Control& control) {
        const double x = control.bounds.x + control.bounds.width / 2;
        const double y = control.bounds.y + control.bounds.height / 2;
        app.move(0, x, y);
        app.down(0, x, y, 1);
        app.up(0, x, y);
        app.flush_settings();
    };
    auto saved = [&] {
        std::vector<std::string> errors;
        return load_settings(directory.path, errors);
    };
    config("en-us", "", false);
    {
        TextSink sink;
        App app(options, sink);
        require(!button(app), "with the option off there is no button");
    }
    config("en-us", "");
    {
        TextSink sink;
        App app(options, sink);
        auto toggle = button(app);
        require(toggle && toggle->enabled && toggle->icon == Icon::Swipe && !toggle->dimmed,
                "with the option on, the button shows on a language that can swipe");
        press(app, *toggle);
        toggle = button(app);
        require(toggle && toggle->icon == Icon::SwipeOff && !toggle->dimmed, "off slashes the icon");
        require(!saved().swipe_switch && saved().swipe_typing,
                "the button is saved on its own and leaves the option alone");
        app.show_settings();
        const auto view = app.view();
        const auto row = std::find_if(view.controls.begin(), view.controls.end(),
                                      [](const Control& item) { return item.id == "swipe-typing"; });
        require(row != view.controls.end() && row->selected, "Settings keeps the option on");
    }
    {
        TextSink sink;
        App app(options, sink);
        const auto toggle = button(app);
        require(toggle && toggle->icon == Icon::SwipeOff, "its state survives a restart");
        press(app, *toggle);
        require(saved().swipe_switch, "and it turns back on");
    }
    // A main language that can't swipe, with an additional one that can.
    const auto english = R"({"id":"a","name":"a","layout":"en-us-full","language":"en-us"})";
    config("th-th", english);
    {
        TextSink sink;
        App app(options, sink);
        auto toggle = button(app);
        require(toggle && toggle->enabled && toggle->dimmed && toggle->icon == Icon::Swipe,
                "a language that can't swipe greys the icon");
        press(app, *toggle);
        toggle = button(app);
        require(toggle && toggle->dimmed && toggle->icon == Icon::SwipeOff && !saved().swipe_switch,
                "it still toggles");
        press(app, *toggle);
        app.show_settings();
        const auto view = app.view();
        const auto row = std::find_if(view.controls.begin(), view.controls.end(),
                                      [](const Control& item) { return item.id == "swipe-typing"; });
        require(row != view.controls.end() && row->enabled && row->selected,
                "Settings can turn swiping off for the language that can swipe");
    }
    // No language that can swipe: the press shakes the icon and changes nothing.
    config("th-th", "");
    {
        TextSink sink;
        App app(options, sink);
        const auto toggle = button(app);
        require(toggle && toggle->enabled && toggle->dimmed && toggle->icon == Icon::SwipeOff,
                "no language can swipe: greyed out and crossed");
        require(app.view().swipe_shake_since < 0, "nothing shakes yet");
        press(app, *toggle);
        require(app.view().swipe_shake_since >= 0, "a press shakes it");
        require(saved().swipe_switch, "and toggles nothing");
        app.show_settings();
        const auto view = app.view();
        const auto row = std::find_if(view.controls.begin(), view.controls.end(),
                                      [](const Control& item) { return item.id == "swipe-typing"; });
        require(row != view.controls.end() && !row->enabled, "and the option has nothing to reach");
    }
    // A flick layout: grayed out and not reactive, even with a language that can swipe.
    config("ja-flick", english, true, "ja-flick-12");
    {
        TextSink sink;
        App app(options, sink);
        const auto toggle = button(app);
        require(toggle && !toggle->enabled && toggle->dimmed && toggle->icon == Icon::SwipeOff,
                "a flick layout disables the button");
        press(app, *toggle);
        require(app.view().swipe_shake_since < 0 && saved().swipe_switch, "and ignores presses");
    }
}

// Ideal minimum-jerk path through key centers, sampled at the overlay rate.
std::vector<SwipePoint> ideal_swipe(const SwipeKeyboard& keyboard, const std::u32string& word) {
    std::vector<SwipePoint> points;
    double t = 0;
    for (std::size_t i = 0; i < word.size(); ++i) {
        const auto& to = keyboard.centers[static_cast<std::size_t>(letter(keyboard, word[i]))];
        if (i == 0) {
            points.push_back({to.x, to.y, t});
            continue;
        }
        const auto from = points.back();
        const double distance = std::hypot(to.x - from.x, to.y - from.y) / keyboard.key_width;
        const int samples = std::max(2, static_cast<int>((0.08 + 0.06 * distance) * 90));
        for (int s = 1; s <= samples; ++s) {
            const double tau = static_cast<double>(s) / samples;
            const double f = 10 * std::pow(tau, 3) - 15 * std::pow(tau, 4) + 6 * std::pow(tau, 5);
            t += 1.0 / 90;
            points.push_back({from.x + (to.x - from.x) * f, from.y + (to.y - from.y) * f, t});
        }
    }
    return points;
}
int model() {
    if (!swipe_engine_installed({})) {
        std::cout << "swipe engine not built\n";
        return 77;
    }
    struct Case {
        std::string layout, language;
        std::u32string path;
        std::string word;
    };
    const std::vector<Case> cases{{"en-us-full", "en-us", U"computer", "computer"},
                                  {"en-us-full", "en-us", U"keyboard", "keyboard"},
                                  {"en-us-full", "en-us", U"hello", "hello"},
                                  {"en-us-full", "en-us", U"no", "no"},
                                  {"en-gb-full", "en-gb", U"how", "how"},
                                  {"international-full", "de-de", U"strasse", "Straße"},
                                  {"international-full", "de-de", U"über", "über"},
                                  {"international-full", "es-es", U"tambien", "también"},
                                  {"international-full", "es-es", U"año", "año"},
                                  {"en-gb-full", "en-gb", U"colour", "colour"},
                                  {"international-full", "fr-fr", U"bonjour", "bonjour"},
                                  {"international-full", "fr-fr", U"ete", "été"},
                                  {"international-full", "it-it", U"città", "città"},
                                  {"br-abnt2-full", "pt-br", U"obrigado", "obrigado"},
                                  {"br-abnt2-full", "pt-br", U"nao", "não"},
                                  {"en-us-full", "uk-ua", U"привіт", "привіт"},
                                  {"en-us-full", "ru-ru", U"привет", "привет"},
                                  {"en-us-full", "pl-pl", U"jestem", "jestem"},
                                  {"en-us-full", "pl-pl", U"łódź", "łódź"},
                                  {"en-us-full", "nl-nl", U"bedankt", "bedankt"},
                                  {"en-us-full", "nl-nl", U"ideeën", "ideeën"},
                                  {"international-full", "sv-se", U"också", "också"},
                                  {"international-full", "sv-se", U"tack", "tack"},
                                  {"international-full", "cs-cz", U"dekuji", "děkuji"},
                                  {"international-full", "tr-tr", U"teşekkürler", "teşekkürler"},
                                  {"international-full", "el-gr", U"ευχαριστω", "ευχαριστώ"},
                                  {"international-full", "sr-rs-latin", U"hvala", "hvala"},
                                  {"international-full", "vi-vn", U"cam", "cảm"},
                                  {"international-full", "ar", U"شكرا", "شكرا"},
                                  {"international-full", "he-il", U"תודה", "תודה"},
                                  {"en-us-full", "zh-cn-pinyin", U"zhongguo", "zhongguo"},
                                  {"en-us-full", "zh-cn-pinyin", U"nihao", "nihao"}};
    auto encoder = load_swipe_encoder(swipe_model_path({}));
    int first = 0;
    for (const auto& item : cases) {
        auto keyboard = keyboard_for(item.layout, item.language);
        const auto& profile = profiles().languages.at(item.language);
        keyboard.spelling = profile.swipe_replace; // Serbian Latin respells the Cyrillic list.
        const auto lexicon =
            SwipeLexicon::load(swipe_lexicon_path({}, {}, profile.swipe_lexicon), keyboard);
        // "strasse" is swiped as s-t-r-a-ß-e on QWERTZ: ß has its own key.
        auto path = item.path;
        if (item.word == "Straße") {
            path = U"straße";
        }
        std::vector<float> keys(2 * swipe_max_keys);
        std::vector<unsigned char> mask(swipe_max_keys);
        for (std::size_t i = 0; i < keyboard.centers.size(); ++i) {
            keys[2 * i] =
                static_cast<float>((keyboard.centers[i].x - keyboard.frame.x) / keyboard.frame.width);
            keys[2 * i + 1] =
                static_cast<float>((keyboard.centers[i].y - keyboard.frame.y) / keyboard.frame.height);
            mask[i] = 1;
        }
        const auto started = std::chrono::steady_clock::now();
        const auto values = swipe_features(ideal_swipe(keyboard, path), keyboard);
        int steps = 0;
        const auto log_probs = encoder->encode(values.data(), keys.data(), mask.data(), steps);
        const auto words = lexicon.decode(log_probs, steps, swipe_max_keys + 1, 5);
        const double ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started)
                .count();
        std::cout << item.language << " " << item.word << ":";
        for (const auto& candidate : words) {
            std::cout << ' ' << candidate.word << '(' << candidate.score << ')';
        }
        std::cout << " [" << ms << " ms, " << lexicon.size() << " words]\n";
        const auto found = std::find_if(words.begin(), words.end(), [&](const auto& candidate) {
            return candidate.word == item.word;
        });
        require(found != words.end() && found - words.begin() < 3, "real model offers " + item.word);
        if (item.word == "no" || item.word == "how") {
            // Mid-sentence common words: the capital no longer outranks them.
            require(found == words.begin(), "real model offers " + item.word + " first, in lowercase");
        }
        first += found == words.begin();
    }
    // Ideal synthetic paths are not human swipes; held-out human accuracy is in
    // docs/swipe-typing.md. This guards the integration, not the model.
    require(first + 1 >= static_cast<int>(cases.size()),
            "real model ranks nearly every ideal path first");
    return 0;
}
} // namespace

void tap(App& app, const std::string& action, double now = 1) {
    const auto [x, y] = key_point(app, action);
    app.down(0, x, y, now);
    app.up(0, x, y);
}
void composition_keeps_destination() {
    for (const std::string language :
         {"ja-romaji", "ko-kr", "zh-cn-pinyin", "zh-tw-pinyin", "zh-tw-zhuyin"}) {
        for (int change : {0, 1, 2, 3}) {
            for (bool tick_first : {false, true}) {
                TemporaryDirectory directory;
                Settings settings;
                settings.active = {"en-us-full", language, "graphite"};
                save_settings(directory.path, settings);
                Options options;
                options.wait_for_japanese = true;
                options.config_dir = directory.path;
                options.mode = Mode::Vr;
                options.input = InputBackend::Ei;
                options.start_enabled = true;
                TextSink sink;
                sink.window = 7;
                App app(options, sink);
                if (app.selection().language != language) {
                    continue; // Optional engines can be absent from a host build.
                }
                app.set_context("same-shell-context");
                if (language == "ko-kr") {
                    tap(app, "KeyR");
                    tap(app, "KeyK");
                } else {
                    tap(app, "KeyN");
                    tap(app, "KeyI");
                }
                require(!app.view().preedit.empty(), "an unfinished reading has an owner");
                const auto before = sink.text.size();
                if (change == 1) {
                    ++sink.window;
                }
                if (change == 2) {
                    ++sink.serial;
                }
                if (change == 3) {
                    sink.window = 0;
                }
                if (tick_first) {
                    app.tick(monotonic_seconds());
                    require(!app.view().preedit.empty() == (change == 0),
                            "only the same destination keeps its reading");
                }
                tap(app, "Enter");
                require((sink.text.size() > before) == (change == 0),
                        "a reading cannot follow focus, even before the next tick");
            }
        }
    }
}
void type(App& app, const std::string& letters) {
    for (const char letter : letters) {
        tap(app, letter == ' '    ? std::string("Space")
                 : letter == '\'' ? std::string("Quote")
                 : letter == '.'  ? std::string("Period")
                 : std::isdigit(static_cast<unsigned char>(letter))
                     ? std::string("Digit") + letter
                     : std::string("Key") + static_cast<char>(std::toupper(letter)));
    }
}
std::vector<std::string> typing_suggestions(App& app) {
    std::vector<std::string> words;
    for (const auto& c : app.view().controls) {
        if (c.id.starts_with("typing-suggestion-")) {
            words.push_back(c.label);
        }
    }
    return words;
}
// Scrolls Settings' Languages card until the control shows whole.
void scroll_to(App& app, const std::string& id) {
    static double now = 100;
    const auto row = control(app.view(), "language");
    for (int step = 0; step < 20; ++step) {
        const auto view = app.view();
        if (has_control(view, id)) {
            const auto c = control(view, id);
            if (!c.clip || (c.bounds.y >= c.clip->y &&
                            c.bounds.y + c.bounds.height <= c.clip->y + c.clip->height)) {
                return;
            }
        }
        app.move(9, row.bounds.x + 20, row.bounds.y + 20);
        app.scroll(9, 0, 1);
        for (int i = 0; i < 10; ++i) {
            app.tick(now += .05); // The card glides to its place.
        }
    }
    throw std::runtime_error("missing control " + id);
}
std::string read_file(const fs::path& path) {
    std::ifstream input(path);
    return {std::istreambuf_iterator<char>(input), {}};
}

// Typing suggestions complete the word being typed from the language's swipe
// word list, learn finished words, and stop where the cursor may have moved.
int typing_flow() {
    TemporaryDirectory directory;
    fs::create_directories(directory.path / "swipe/lexicons");
    std::ofstream(directory.path / "swipe/lexicons/en-us.tsv")
        << "hello\t200\nhelp\t180\nhelmet\t100\nheld\t90\nhelpless\t50\nworld\t150\n";
    // Held back as an offensive word would be, for this test.
    std::ofstream(directory.path / "swipe/lexicons/en-us-offensive.tsv") << "# test\nhelmet\n";
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.swipe_encoder = [] { return std::unique_ptr<SwipeEncoder>(); };
    const auto learned = directory.path / "words/en-us.tsv";
    {
        TextSink sink;
        App app(options, sink);
        type(app, "hel");
        settle(app, [&] { return !typing_suggestions(app).empty(); });
        require(typing_suggestions(app) ==
                    std::vector<std::string>{"hello", "help", "held", "helpless", "helmet"},
                "up to five completions of the typed word, commonest first, offensive words last");
        click(app, "typing-suggestion-1");
        require(sink.text == std::vector<std::string>{"h", "e", "l", "p", " "},
                "a pick types the rest of the word and a space");
        require(typing_suggestions(app).empty(), "a picked word ends the suggestions");

        type(app, "hel");
        tap(app, "Backspace");
        require(typing_suggestions(app) ==
                    std::vector<std::string>{"help", "hello", "held", "helpless", "helmet"},
                "Backspace shortens the typed word, and the picked word now ranks first");
        tap(app, "Backspace");
        tap(app, "Backspace");
        require(typing_suggestions(app).empty(), "nothing is suggested for an empty word");
        tap(app, "Backspace");
        require(typing_suggestions(app) == std::vector<std::string>{"helpless"},
                "Backspace steps back into the word before");
        type(app, " he");
        require(!typing_suggestions(app).empty(), "a space starts a new word");
        tap(app, "ArrowLeft");
        require(typing_suggestions(app).empty(), "an arrow key leaves the word");
        type(app, "wo");
        require(typing_suggestions(app) == std::vector<std::string>{"world"},
                "typing after an arrow starts a new word");
        tap(app, "ArrowRight");
        tap(app, "Backspace");
        type(app, "wo");
        require(typing_suggestions(app) == std::vector<std::string>{"world"},
                "deleting text the keys didn't type, as a field's, starts a new word too");
        {
            // Held until it repeats, Backspace deletes an unknown amount.
            const auto [bx, by] = key_point(app, "Backspace");
            app.down(0, bx, by, 5);
            app.tick(5.6);
            app.up(0, bx, by);
            require(typing_suggestions(app).empty(), "a held Backspace forgets the word");
            type(app, "wo");
            require(typing_suggestions(app) == std::vector<std::string>{"world"},
                    "and typing goes on at a word's start");
            // So does a letter held into its repeat.
            tap(app, "ArrowRight");
            type(app, "he");
            const auto [lx, ly] = key_point(app, "KeyL");
            app.down(0, lx, ly, 7);
            app.tick(7.6);
            app.up(0, lx, ly);
            require(typing_suggestions(app).empty(), "a held letter forgets the word");
            // Enter forgets it too: a single-line field has no line break to
            // take back, so Backspace after it is the field's own text.
            type(app, " hel");
            tap(app, "Enter");
            tap(app, "Backspace");
            type(app, "wo");
            require(typing_suggestions(app) == std::vector<std::string>{"world"},
                    "Backspace after Enter starts a new word");
            // Two hands: the other hand's press takes SteamVR's laser, and the
            // first hand's pointer is canceled after it.
            tap(app, "ArrowRight");
            type(app, "he");
            const auto [hx, hy] = key_point(app, "KeyL");
            app.down(1, hx, hy, 8);
            app.up(1, hx, hy);
            app.cancel_pointer(0);
            const auto chips = typing_suggestions(app);
            require(!chips.empty() && chips.front().starts_with("hel"),
                    "the word goes on when the other hand typed last");
            app.cancel_pointer(1);
            require(typing_suggestions(app).empty(), "and ends when the hand that typed it leaves");
            // The other hand's click off the keyboard may move the cursor:
            // the word ends though that hand didn't type it.
            type(app, "he");
            app.cancel_pointer(1, true);
            require(typing_suggestions(app).empty(), "the other hand's click elsewhere ends the word");
            // The laser leaving is watched only while a word is being typed.
            type(app, "he");
            require(app.holds_typing_state(), "a word being typed is kept while the laser points away");
            tap(app, "ArrowRight");
            require(!app.holds_typing_state(), "with none, there is nothing to watch");
        }
        tap(app, "ArrowRight");

        // A word the list lacks is offered once finished three times. Enter
        // and digits end a word without learning it, as in a password.
        type(app, " zork zork");
        tap(app, "Enter");
        type(app, "zork1 zork ");
        type(app, "zo");
        require(typing_suggestions(app).empty(), "Enter and digits don't count a word as used");
        type(app, "rk zo");
        require(typing_suggestions(app) == std::vector<std::string>{"zork"},
                "a new word is offered after three uses");
        type(app, " 'hel");
        require(typing_suggestions(app).front() == "help", "an opening quote isn't part of the word");
        type(app, " 'quux' 'quux' 'quux' qu");
        require(typing_suggestions(app) == std::vector<std::string>{"quux"},
                "nor is a closing quote, which isn't learned with it");
        // Punctuation waits for a space: a password ending in it, then Enter,
        // isn't learned, nor is a word a letter follows (an address).
        for (int i = 0; i < 3; ++i) {
            type(app, " pqrs.");
            tap(app, "Enter");
            type(app, "pqrs.x ");
        }
        type(app, "pq");
        require(typing_suggestions(app).empty(), "a word punctuation ended waits for a space");
        type(app, "rs. pqrs. pqrs. pq");
        require(typing_suggestions(app) == std::vector<std::string>{"pqrs"}, "which confirms it");
        // A pick counts once, also when its space is taken back and the
        // sentence ends there.
        type(app, " wo");
        click(app, "typing-suggestion-0");
        tap(app, "Backspace");
        type(app, ". ");
    }
    {
        // Clear learned words lists the language with its count, off; Clear
        // forgets only the languages switched on.
        fs::create_directories(directory.path / "words");
        std::ofstream(directory.path / "words/de-de.tsv") << "Straße\t4\t1\n";
        fs::permissions(directory.path / "words/de-de.tsv",
                        fs::perms::owner_read | fs::perms::owner_write);
        TextSink sink;
        App app(options, sink);
        app.show_settings();
        scroll_to(app, "clear-learning");
        click(app, "clear-learning");
        const auto popup = app.view().confirm;
        require(popup && popup->rows.size() == 2 && popup->rows[0].title == "English (US)" &&
                    popup->rows[1].title == "German" && popup->rows[1].note == "1 word you typed" &&
                    !control(app.view(), "confirm-accept").enabled,
                "each language's words show by name and count, none chosen");
        click(app, "confirm-row-1");
        click(app, "confirm-accept");
        require(!app.view().confirm && app.view().status == "Learned words cleared." &&
                    !fs::exists(directory.path / "words/de-de.tsv") && fs::exists(learned),
                "only the chosen language is forgotten");
    }
    const auto saved = read_file(learned);
    require(saved.find("help\t") != std::string::npos && saved.find("zork\t") != std::string::npos,
            "picked and finished words are saved on exit");
    require(saved.find("world\t1\t") != std::string::npos, "a word typed once counts once");
    require(saved.find("wo\t") == std::string::npos && saved.find("he\t") == std::string::npos,
            "words cut short by an arrow or Backspace are not learned");
    require((fs::status(learned).permissions() & (fs::perms::group_all | fs::perms::others_all)) ==
                fs::perms::none,
            "the learned words are the owner's alone");

    {
        Settings swiping;
        swiping.swipe_typing = true;
        swiping.key_flicks = true;
        save_settings(directory.path, swiping);
        for (const std::string purpose : {"password", "pin"}) {
            TextSink sink;
            App app(options, sink);
            app.set_context("field");
            type(app, "hel");
            settle(app, [&] { return !typing_suggestions(app).empty(); });
            require(!typing_suggestions(app).empty(), "public suggestions are active before the hint");
            App::HostHints hints;
            hints.purpose = purpose;
            app.set_context("field", hints);
            require(control(app.view(), "swipe-toggle").icon == Icon::Lock, "a lock says why");
            const auto before = sink.text.size();
            type(app, "quux quux quux hel");
            std::string entered;
            for (auto i = before; i < sink.text.size(); ++i) {
                entered += sink.text[i];
            }
            require(entered == "quux quux quux hel" && typing_suggestions(app).empty() &&
                        !app.holds_typing_state(),
                    "private typing sends exactly the pressed keys");
            const auto [x, y] = key_point(app, "KeyA");
            require(app.down(1, x, y, 2), "the private field accepts a held Pull for Shift letter");
            const auto delivered = sink.text.size();
            app.set_context("field", {});
            app.up(1, x, y);
            require(sink.text.size() == delivered && typing_suggestions(app).empty() &&
                        !app.holds_typing_state(),
                    "a public field cannot suggest from the private prefix");
            tap(app, "Space"); // Cannot learn the preceding private prefix.
        }
        require(read_file(learned) == saved, "private typing leaves the learned word file unchanged");
        fs::remove(directory.path / "config.json");
    }
    {
        // Unused for five minutes, as while hidden, the word list goes, and
        // comes back with the next letter.
        TextSink sink;
        App app(options, sink);
        type(app, "hel");
        settle(app, [&] { return !typing_suggestions(app).empty(); });
        app.tick(monotonic_seconds() + 301);
        require(typing_suggestions(app).empty(), "an unused word list is let go");
        type(app, "p");
        settle(app, [&] { return !typing_suggestions(app).empty(); });
        require(typing_suggestions(app).front() == "helpless", "and loaded again by typing");
    }
    {
        // In SteamOS's Desktop, suggestions wait until it says which app is
        // active, as a terminal's commands mustn't be learned.
        TextSink sink;
        sink.keys_known = false;
        App app(options, sink);
        type(app, "hel");
        settle(app, [&] { return false; }, 100);
        require(typing_suggestions(app).empty(), "no suggestions while the app is unknown");
        sink.keys_known = true;
        type(app, "p");
        settle(app, [&] { return !typing_suggestions(app).empty(); });
        require(typing_suggestions(app).front() == "helpless", "then they come");
    }
    // Switched off in Settings, nothing is offered or learned.
    fs::remove(learned);
    Settings settings;
    settings.typing_suggestions = false;
    save_settings(directory.path, settings);
    {
        TextSink sink;
        App app(options, sink);
        type(app, "hel");
        settle(app, [&] { return false; }, 100);
        require(typing_suggestions(app).empty(), "suggestions switched off offer nothing");
        type(app, "lo ");
    }
    require(!fs::exists(learned), "suggestions switched off learn nothing");
    std::cout << "typing suggestion tests passed\n";
    return 0;
}

// An app typing into `sink` with swipe typing on, its swipes decoding to
// "helo", which the word list ranks after "hello".
std::unique_ptr<App> swipe_app(const fs::path& directory, TextSink& sink, const Settings& settings,
                               Mode mode = Mode::Vr, std::shared_ptr<std::atomic<bool>> hold = {}) {
    fs::create_directories(directory / "swipe/lexicons");
    std::ofstream(directory / "swipe/lexicons/en-us.tsv") << "hello\t200\nhelo\t100\n";
    save_settings(directory, settings);
    auto path =
        std::make_shared<std::vector<int>>(path_of(keyboard_for("en-us-full", "en-us"), U"helo"));
    Options options;
    options.config_dir = directory;
    options.mode = mode;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.swipe_encoder = [path, hold] {
        auto encoder = std::make_unique<FakeEncoder>();
        encoder->path = path;
        encoder->calls = std::make_shared<int>(0);
        encoder->hold = hold;
        return encoder;
    };
    auto app = std::make_unique<App>(options, sink);
    settle(*app, [&] { return app->swipe_ready(); });
    return app;
}
// What the target received since `from`, as one string.
std::string received(const TextSink& sink, std::size_t from) {
    std::string text;
    for (auto i = from; i < sink.text.size(); ++i) {
        text += sink.text[i];
    }
    return text;
}
// Auto-space (issue 24): swiped words and typed text join with a space,
// either way round; punctuation follows a swiped word directly. Off, only
// swiped words are spaced, and a letter lengthens the swiped word.
void auto_space(bool on) {
    TemporaryDirectory directory;
    Settings settings;
    settings.swipe_typing = true;
    settings.swipe_auto_space = on;
    TextSink sink;
    auto hold = std::make_shared<std::atomic<bool>>(false);
    const auto app = swipe_app(directory.path, sink, settings, Mode::Vr, hold);
    double now = 2;
    const auto swiped = [&] {
        const auto count = sink.text.size();
        swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, now += 1);
        settle(*app, [&] { return sink.text.size() > count; });
        return received(sink, count);
    };
    const auto typed = [&](const std::string& action) {
        const auto count = sink.text.size();
        tap(*app, action, now += 1);
        return received(sink, count);
    };
    if (!on) {
        require(typed("KeyA") == "a" && swiped() == "hello", "off, a typed word gets no space after it");
        require(typed("KeyS") == "s", "and a letter lengthens the swiped word");
        require(swiped() == "hello" && swiped() == " hello" && typed("Digit1") == "1",
                "while swiped words still get theirs");
        typed("Period");
        require(!app->holds_typing_state(),
                "typed text keeps no space for a swiped word, so the laser isn't watched for it");
        return;
    }
    require(typed("KeyA") == "a" && swiped() == " hello",
            "a swiped word after a typed one gets a space");
    require(typed("KeyS") == " s" && sink.text.back() == "s",
            "a letter after a swiped word starts a new word, its space sent on its own");
    require(swiped() == " hello" && typed("Period") == ".",
            "punctuation follows the swiped word directly");
    require(swiped() == " hello", "and a swiped word after it gets a space");
    require(typed("Digit1") == " 1", "a digit after a swiped word gets one, and keeps repeating alone");
    require(typed("Space") == " " && swiped() == "hello", "none after a space");
    require(typed("Minus") == "-" && swiped() == "hello", "none around a hyphen");
    require(typed("KeyA") == " a" && typed("KeyB") == "b", "letters after a swiped word");
    typed("Backspace");
    require(swiped() == " hello", "after Backspace, what the keys typed before the cursor counts");
    tap(*app, "ShiftLeft", now += 1);
    require(typed("KeyA") == " A", "a latched Shift keeps the space for the capital");
    typed("Enter");
    require(swiped() == "hello", "Enter forgets what was typed: the cursor may be elsewhere");
    require(typed("KeyA") == " a", "");
    app->cancel_pointer(0); // The laser leaves, perhaps to click elsewhere in the field.
    require(swiped() == "hello", "pointing away forgets a typed word's space too");
    {
        // Two hands: the other hand's press takes SteamVR's laser, which
        // cancels the first hand's, and the field's cursor stays.
        const auto other = [&](const std::string& action) {
            const auto count = sink.text.size();
            const auto [x, y] = key_point(*app, action);
            app->down(1, x, y, now += 1);
            app->cancel_pointer(0);
            app->up(1, x, y);
            return received(sink, count);
        };
        require(other("KeyS") == " s", "a letter the other hand taps after a swiped word starts a word");
        const auto count = sink.text.size();
        swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, now += 1, 1, [&] { app->cancel_pointer(0); });
        settle(*app, [&] { return sink.text.size() > count; });
        require(received(sink, count) == " hello", "a word the other hand swipes after a typed one too");
        // SteamVR's cancel of the first hand comes up to a quarter second
        // late, often after a quick tap was let go: the other hand typed
        // since, so the space stays.
        swiped();
        const auto [ix, iy] = key_point(*app, "KeyI");
        app->down(1, ix, iy, now += 1);
        app->up(1, ix, iy);
        app->cancel_pointer(0);
        {
            const auto before = sink.text.size();
            swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, now += 1, 0, [&] { app->cancel_pointer(1); });
            settle(*app, [&] { return sink.text.size() > before; });
            require(received(sink, before) == " hello",
                    "a late cancel after a quick tap keeps the space");
        }
        {
            // The other hand's swipe still decoding when the first hand's
            // cancel comes: its word isn't discarded.
            const auto before = sink.text.size();
            *hold = true;
            swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, now += 1, 1);
            app->cancel_pointer(0);
            *hold = false;
            settle(*app, [&] { return sink.text.size() > before; });
            require(received(sink, before) == " hello" && app->view().status.empty(),
                    "the other hand's word decoding as the first hand's cancel comes is typed");
        }
        {
            // A quick Shift tap by the other hand counts too, also when
            // SteamVR's cancel comes after it was let go.
            swiped();
            const auto [shx, shy] = key_point(*app, "ShiftLeft");
            app->down(1, shx, shy, now += 1);
            app->up(1, shx, shy);
            app->cancel_pointer(0);
            const auto before = sink.text.size();
            swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, now += 1, 0, [&] { app->cancel_pointer(1); });
            settle(*app, [&] { return sink.text.size() > before; });
            require(received(sink, before) == " Hello", "a Shift the other hand tapped keeps the space");
        }
        {
            // The first hand takes the laser back to click the app: the hand
            // that latched Shift is canceled, and the space goes.
            swiped();
            const auto [shx, shy] = key_point(*app, "ShiftLeft");
            app->down(1, shx, shy, now += 1);
            app->up(1, shx, shy);
            app->cancel_pointer(0);
            app->cancel_pointer(1);
            require(swiped() == "Hello", "a cancel of the hand that pressed last ends them");
        }
        {
            // The first hand's own word still decoding as the other hand
            // presses the panel, here no key, and its cancel comes: typed.
            app->cancel_pointer(1, true);
            const auto before = sink.text.size();
            *hold = true;
            swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, now += 1, 0);
            app->down(1, 4, 300, now += .01); // the case's edge: a press on the panel, no key
            app->up(1, 4, 300);
            app->cancel_pointer(0);
            *hold = false;
            settle(*app, [&] { return sink.text.size() > before; });
            require(received(sink, before) == "hello" && app->view().status.empty(),
                    "a word decoding as the other hand presses the panel is typed");
        }
        app->cancel_pointer(1, true); // A click off the keys may move the cursor.
        require(swiped() == "hello", "a click still ends them");
    }
    {
        // Focus that only passes through, as over the dashboard's bar, keeps
        // a typed word's space; another window keeping the keys drops it.
        typed("Space");
        require(typed("KeyA") == "a", "");
        sink.window = 7;
        app->tick(now += .1);
        sink.window = 0;
        app->tick(now += .1);
        require(swiped() == " hello", "focus passing through keeps a typed word's space");
        typed("Space");
        typed("KeyA");
        sink.window = 7;
        app->tick(now += .1);
        require(swiped() == "hello", "another window has its own cursor: no space");
        sink.window = 0;
        app->tick(now += .1);
    }
    // Settings: both switches follow Swipe typing, on by default.
    app->show_settings();
    scroll_to(*app, "swipe-backspace-word");
    const auto view = app->view();
    require(
        control(view, "swipe-auto-space").selected && control(view, "swipe-backspace-word").selected &&
            control(view, "swipe-auto-space").bounds.y > control(view, "swipe-typing").bounds.y &&
            control(view, "swipe-backspace-word").bounds.y > control(view, "swipe-auto-space").bounds.y,
        "Auto-space and Delete word on Backspace follow Swipe typing, on");
    click(*app, "swipe-auto-space");
    click(*app, "apply");
    app->flush_settings();
    std::vector<std::string> errors;
    const auto saved = load_settings(directory.path, errors);
    require(!saved.swipe_auto_space && saved.swipe_backspace_word, "Apply saves the switch");
    app->show_settings();
    click(*app, "swipe-typing");
    require(!has_control(app->view(), "swipe-auto-space") &&
                !has_control(app->view(), "swipe-backspace-word"),
            "with Swipe typing off, they go");
}
// Delete word on Backspace (issue 24): Backspace right after a swiped word
// deletes all of it, with Backspace taps, and the space before it stays.
void backspace_deletes_word(bool ordered_replace) {
    TemporaryDirectory directory;
    Settings settings;
    settings.swipe_typing = true;
    TextSink sink;
    sink.ordered_replace = ordered_replace;
    const auto app = swipe_app(directory.path, sink, settings);
    double now = 2;
    const auto swiped = [&] {
        const auto count = sink.text.size();
        swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, now += 1);
        settle(*app, [&] { return sink.text.size() > count; });
        return received(sink, count);
    };
    // Backspace presses the target got for one press of the key.
    const auto backspace = [&] {
        sink.events.clear();
        sink.replaced.clear();
        tap(*app, "Backspace", now += 1);
        require(sink.replaced.empty(), "deleting goes as Backspace keys, never a text replacement");
        return std::count(sink.events.begin(), sink.events.end(), std::pair{KEY_BACKSPACE, 1});
    };
    require(swiped() == "hello" && backspace() == 5, "Backspace after a swiped word deletes all of it");
    require(!has_control(app->view(), "swipe-candidate-0"), "and its alternatives");
    require(swiped() == "hello", "the next swiped word starts where it was, without a space");
    require(swiped() == " hello" && backspace() == 5 && swiped() == "hello",
            "the space before a deleted word stays, so the next one needs none");
    click(*app, "swipe-candidate-1");
    require(backspace() == 4, "an alternative chosen in its place goes whole too");
    require(backspace() == 1, "the next Backspace deletes one character");
    {
        // Another window takes the keys without a click: the word isn't
        // there, so Backspace deletes one character, and no space goes first.
        swiped();
        sink.window = 7;
        app->tick(now += .1);
        require(backspace() == 1, "in another window Backspace deletes one character");
        sink.window = 0;
        app->tick(now += .1);
        swiped();
        sink.window = 7;
        sink.text.clear();
        tap(*app, "KeyA", now += 1);
        require(sink.text == std::vector<std::string>{"a"}, "nor does a letter there take a space");
        // Focus that only passes through changes nothing.
        sink.window = 0;
        app->tick(now += .1);
        swiped();
        sink.window = 7;
        app->tick(now += .1);
        sink.window = 0;
        app->tick(now += .1);
        require(backspace() == 5, "back in the word's window, Backspace deletes the word again");
        // In SteamOS's Desktop another window's activation shows only in
        // the activation count: Backspace there deletes one character.
        swiped();
        ++sink.serial;
        app->tick(now += .1);
        require(backspace() == 1,
                "after another Desktop window activates, Backspace deletes one character");
    }
    {
        const auto [x, y] = key_point(*app, "Backspace");
        const auto presses = [&](int value) {
            return std::count(sink.events.begin(), sink.events.end(), std::pair{KEY_BACKSPACE, value});
        };
        swiped();
        sink.events.clear();
        app->down(0, x, y, now += 1);
        app->tick(now + .49);
        require(presses(1) == 5 && presses(2) == 0 && app->holds_repeat(0),
                "word deletion pauses before repeating, even if the laser drifts off the panel");
        app->tick(now + .51);
        require(presses(1) == 6 && presses(2) == 0, "the first repeat deletes one character");
        app->tick(now + .56);
        require(presses(2) == 1, "held Backspace continues at the normal pace");
        app->up(0, x, y);
        app->tick(now + .8);
        require(!app->holds_repeat(0) && presses(0) == 6 && presses(2) == 1,
                "release stops the continued Backspace and balances every press");

        swiped();
        sink.events.clear();
        app->down(0, x, y, now += 1);
        ++sink.serial;
        app->tick(now + .1);
        app->tick(now + .6);
        app->up(0, x, y);
        require(presses(1) == 5 && presses(2) == 0, "a new window never inherits the repeat");

        swiped();
        sink.events.clear();
        app->down(0, x, y, now += 1);
        app->cancel_pointer(0);
        app->tick(now + .6);
        require(presses(1) == 5 && presses(2) == 0, "cancel during the pause stops the repeat");
    }
    swiped();
    tap(*app, "ControlLeft", now += 1);
    require(backspace() == 1, "Ctrl+Backspace is the target's own word deletion");
    TemporaryDirectory off;
    settings.swipe_backspace_word = false;
    TextSink plain;
    const auto without = swipe_app(off.path, plain, settings);
    swipe(*without, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
    settle(*without, [&] { return !plain.text.empty(); });
    tap(*without, "Backspace", 3);
    require(std::count(plain.events.begin(), plain.events.end(), std::pair{KEY_BACKSPACE, 1}) == 1,
            "turned off, Backspace deletes one character");
}
// Full uppercase can expand one Greek letter into a combining sequence (R461).
// A grapheme-deleting receiver must never lose the prefix before the word.
void combining_swipe_edits_preserve_prefix() {
    TemporaryDirectory directory;
    fs::create_directories(directory.path / "swipe/lexicons");
    std::ofstream(directory.path / "swipe/lexicons/el-gr.tsv") << "Μαΐου\t200\nμαίου\t100\n";
    Settings settings;
    settings.active = {"international-full", "el-gr", "graphite"};
    settings.swipe_typing = true;
    save_settings(directory.path, settings);
    const auto keyboard = keyboard_for("international-full", "el-gr");
    auto path = std::make_shared<std::vector<int>>(path_of(keyboard, U"Μαΐου"));
    Options options;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.config_dir = directory.path;
    options.swipe_encoder = [path] {
        auto encoder = std::make_unique<FakeEncoder>();
        encoder->path = path;
        encoder->calls = std::make_shared<int>(0);
        return encoder;
    };
    struct Receiver : TextSink {
        std::string field{"abc "};
        bool commit_text(const std::string& value) override {
            field += value;
            return TextSink::commit_text(value);
        }
        void send(int code, int value) override {
            if (code == KEY_BACKSPACE && value == 1 && !field.empty()) {
                const auto length = g_utf8_strlen(field.c_str(), -1);
                std::vector<PangoLogAttr> attrs(static_cast<std::size_t>(length) + 1);
                pango_get_log_attrs(field.c_str(), static_cast<int>(field.size()), -1, nullptr,
                                    attrs.data(), static_cast<int>(attrs.size()));
                auto cursor = length - 1;
                while (cursor > 0 && !attrs[static_cast<std::size_t>(cursor)].is_cursor_position) {
                    --cursor;
                }
                field.erase(static_cast<std::size_t>(g_utf8_offset_to_pointer(field.c_str(), cursor) -
                                                     field.c_str()));
            }
            TextSink::send(code, value);
        }
    } sink;
    App app(options, sink);
    settle(app, [&] { return app.swipe_ready(); });
    tap(app, "CapsLock", 1);
    std::vector<std::string> keys;
    for (const auto c : std::u32string(U"Μαΐου")) {
        const auto index = letter(keyboard, c);
        keys.push_back(
            std::find_if(keyboard.key_index.begin(), keyboard.key_index.end(), [&](const auto& key) {
                return key.second == index;
            })->first);
    }
    swipe(app, keys, 2);
    settle(app, [&] { return !sink.text.empty(); });
    require(sink.field == "abc ΜΑΪ́ΟΥ", "Greek uppercase has a combining iota");
    require(has_control(app.view(), "swipe-candidate-1"), "a second spelling is offered");
    const auto before = sink.field;
    click(app, "swipe-candidate-1");
    require(sink.field == before && sink.replaced.empty() && sink.events.empty(),
            "an ambiguous deletion count cannot replace the word");
    // Swipe again, so the Backspace guard is tested independently of the choice.
    swipe(app, keys, 3);
    settle(app, [&] { return sink.text.size() == 2; });
    tap(app, "Backspace", 4);
    require(sink.field.starts_with("abc ") &&
                std::count(sink.events.begin(), sink.events.end(), std::pair{KEY_BACKSPACE, 1}) == 1,
            "ordinary Backspace preserves the entire prefix for a combining word");
}
// Ordinary Backspace cannot assume whether the receiver erases code points or
// graphemes. Only a known final boundary can preserve the tracked word.
void ambiguous_backspace_forgets_word_history() {
    for (const auto& word : {std::u32string(U"φαΐ"), std::u32string(U"Μαΐου"), std::u32string(U"ǰa")}) {
        for (bool simple_suffix : {false, true}) {
            TemporaryDirectory directory;
            fs::create_directories(directory.path / "swipe/lexicons");
            const bool greek = word != U"ǰa";
            const std::string language = greek ? "el-gr" : "en-us";
            const std::string layout = greek ? "international-full" : "en-us-full";
            const auto spelling = word == U"φαΐ" ? "φαΐ" : greek ? "Μαΐου" : "ǰa";
            std::ofstream(directory.path / "swipe/lexicons" / (language + ".tsv"))
                << spelling << "\t200\n";
            Settings settings;
            settings.active = {layout, language, "graphite"};
            settings.swipe_typing = true;
            settings.swipe_auto_space = false;
            save_settings(directory.path, settings);
            const auto keyboard = keyboard_for(layout, language);
            auto path = std::make_shared<std::vector<int>>(path_of(keyboard, word));
            Options options;
            options.mode = Mode::Vr;
            options.input = InputBackend::Ei;
            options.start_enabled = true;
            options.config_dir = directory.path;
            options.swipe_encoder = [path] {
                auto encoder = std::make_unique<FakeEncoder>();
                encoder->path = path;
                encoder->calls = std::make_shared<int>(0);
                return encoder;
            };
            struct Receiver : TextSink {
                std::string field{"abc "};
                bool commit_text(const std::string& value) override {
                    field += value;
                    return TextSink::commit_text(value);
                }
                void send(int code, int value) override {
                    if (code == KEY_BACKSPACE && value == 1 && !field.empty()) {
                        const auto count = g_utf8_strlen(field.c_str(), -1);
                        std::vector<PangoLogAttr> attrs(static_cast<std::size_t>(count) + 1);
                        pango_get_log_attrs(field.c_str(), static_cast<int>(field.size()), -1, nullptr,
                                            attrs.data(), static_cast<int>(attrs.size()));
                        auto last = count - 1;
                        while (last > 0 && !attrs[static_cast<std::size_t>(last)].is_cursor_position) {
                            --last;
                        }
                        field.erase(static_cast<std::size_t>(
                            g_utf8_offset_to_pointer(field.c_str(), last) - field.c_str()));
                    }
                    TextSink::send(code, value);
                }
            } sink;
            {
                App app(options, sink);
                settle(app, [&] { return app.swipe_ready(); });
                tap(app, "CapsLock", 1);
                std::vector<std::string> keys;
                for (const auto c : word) {
                    const auto index = letter(keyboard, c);
                    keys.push_back(std::find_if(keyboard.key_index.begin(), keyboard.key_index.end(),
                                                [&](const auto& key) { return key.second == index; })
                                       ->first);
                }
                swipe(app, keys, 2);
                settle(app, [&] { return !sink.text.empty(); });
                if (simple_suffix) {
                    tap(app, "KeyX", 3); // A standalone letter after the earlier combining cluster.
                }
                tap(app, "Backspace", 4);
                tap(app, "KeyX", 5);
                tap(app, "Space", 6);
                require(sink.field.starts_with("abc ") &&
                            std::count(sink.events.begin(), sink.events.end(),
                                       std::pair{KEY_BACKSPACE, 1}) == 1,
                        "ordinary Backspace leaves unknown receiver text intact");
            }
            const auto file = directory.path / "words" / (language + ".tsv");
            const auto saved = fs::exists(file) ? read_file(file) : "";
            if (word == U"φαΐ" && !simple_suffix) {
                require(sink.field == "abc ΦΑΧ " && saved.empty(),
                        "an ambiguous grapheme deletion discards history without phantom letters");
            } else {
                const auto expected = sink.field.substr(4, sink.field.size() - 5);
                require(saved.starts_with(expected + "\t1\t"),
                        "a simple trailing letter preserves history despite earlier combining marks");
            }
        }
    }
}
// In an email or URL field, which takes no automatic space, a swiped word's
// alternatives and deletion still belong to its own window (R455).
void address_field_word_keeps_its_window() {
    for (const std::string purpose : {"email", "url"}) {
        TemporaryDirectory directory;
        Settings settings;
        settings.swipe_typing = true;
        TextSink sink;
        const auto app = swipe_app(directory.path, sink, settings);
        App::HostHints text;
        app->set_context("first", text);
        swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2); // in window 0
        settle(*app, [&] { return !sink.text.empty(); });
        sink.window = 7;
        app->tick(monotonic_seconds());
        App::HostHints address;
        address.purpose = purpose;
        app->set_context("second", address);
        swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 3); // in window 7
        settle(*app, [&] { return sink.text.size() > 1; });
        require(has_control(app->view(), "swipe-candidate-0"),
                "the " + purpose + " word offers alternatives");
        sink.window = 0; // back to the first window, no click
        app->tick(monotonic_seconds());
        sink.events.clear();
        tap(*app, "Backspace", 4);
        require(std::count(sink.events.begin(), sink.events.end(), std::pair{KEY_BACKSPACE, 1}) == 1,
                "in the first window Backspace deletes one character, not the " + purpose + " word");
    }
}
// A terminal field takes no automatic space, so a typed letter keeps no
// space for a swiped word, and the laser isn't watched for it (R446).
void terminal_keeps_no_space() {
    TemporaryDirectory directory;
    Settings settings;
    settings.swipe_typing = true;
    settings.typing_suggestions = false;
    TextSink sink;
    const auto app = swipe_app(directory.path, sink, settings);
    App::HostHints terminal;
    terminal.purpose = "terminal";
    app->set_context("shell", terminal);
    tap(*app, "KeyA", 1);
    require(!sink.text.empty() && !app->holds_typing_state(),
            "a letter in a terminal leaves nothing to watch");
    const auto typed = sink.text.size();
    swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 1.5);
    settle(*app, [&] { return sink.text.size() > typed; });
    require(!app->holds_typing_state(), "nor does a swiped word");
    App::HostHints text;
    app->set_context("field", text);
    tap(*app, "KeyA", 2);
    require(app->holds_typing_state(), "in a text field it keeps the space a swiped word would take");
    for (const std::string purpose : {"email", "url"}) {
        // The same field turning an address field: that space goes (R458).
        App::HostHints address;
        address.purpose = purpose;
        app->set_context("field", address);
        require(!app->holds_typing_state(),
                "a field turned " + purpose + " keeps no space to watch for");
        app->set_context("field", text);
        tap(*app, "KeyA", 3);
    }
    App::HostHints search;
    search.purpose = "search";
    app->set_context("field", search);
    require(app->holds_typing_state(), "a field turned search keeps its usable space");
}
// Focus moves while a swiped word decodes, to another window or another
// SteamOS Desktop window: the word isn't typed there (R445).
void queued_swipe_edits_end_at_cursor_click() {
    for (bool paced : {false, true}) {
        for (bool alternative : {false, true}) {
            for (bool clicked : {false, true}) {
                TemporaryDirectory directory;
                struct Receiver : TextSink {
                    std::string first, second{"untouched"};
                    bool second_caret{}, paced{}, blocked{}, awaiting{};
                    bool stream_focused() const override { return paced; }
                    bool commit_text(const std::string& value) override {
                        (second_caret ? second : first) += value;
                        return TextSink::commit_text(value);
                    }
                    Delivery deliver_key(int code, int value) override {
                        if (code == KEY_BACKSPACE && value == 1) {
                            if (awaiting) {
                                if (blocked) {
                                    return Delivery::Waiting;
                                }
                                awaiting = false;
                                return Delivery::Success;
                            }
                            auto& field = second_caret ? second : first;
                            if (!field.empty()) {
                                field.pop_back();
                            }
                            if (blocked) {
                                awaiting = true;
                                return Delivery::Waiting;
                            }
                        }
                        return TextSink::deliver_key(code, value);
                    }
                } sink;
                sink.paced = paced;
                sink.window = 4;
                Settings settings;
                settings.swipe_typing = true;
                const auto app = swipe_app(directory.path, sink, settings);
                swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 1);
                settle(*app, [&] { return has_control(app->view(), "swipe-candidate-1"); });
                require(sink.first == "hello", "the swipe reached the first field");
                sink.blocked = !paced;
                const auto now = monotonic_seconds();
                if (alternative) {
                    click(*app, "swipe-candidate-1");
                } else {
                    tap(*app, "Backspace", now);
                }
                require(sink.first == "hell", "only the first deletion has been submitted");
                require(app->holds_typing_state(),
                        "an unfinished deletion keeps VR's existing off-key click watch");
                // An independent deliberate text key stays ordered after the edit.
                tap(*app, "KeyZ", now + .001);
                if (clicked) {
                    app->cancel_pointer(0, true);
                    sink.second_caret = true;
                }
                sink.blocked = false;
                for (int i = 1; i < 10; ++i) {
                    app->tick(now + i * .05);
                }
                require(sink.second == (clicked ? "untouchedz" : "untouched"),
                        "a click cancels unsent Backspaces and replacement text, preserving a key");
                require(sink.first == (clicked       ? "hell"
                                       : alternative ? "helo z"
                                                     : "z"),
                        "a stationary caret still receives the complete edit");
            }
        }
    }
}
void decoded_word_stays_in_its_window() {
    for (const bool desktop : {false, true}) {
        TemporaryDirectory directory;
        Settings settings;
        settings.swipe_typing = true;
        TextSink sink;
        auto hold = std::make_shared<std::atomic<bool>>(false);
        const auto app = swipe_app(directory.path, sink, settings, Mode::Vr, hold);
        *hold = true;
        swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
        if (desktop) {
            ++sink.serial;
        } else {
            sink.window = 7;
        }
        app->tick(monotonic_seconds());
        *hold = false;
        settle(*app, [&] { return !app->view().status.empty(); });
        require(sink.text.empty() && app->view().status.starts_with("Swipe discarded: another window"),
                desktop ? "a word decoded as another Desktop window activates isn't typed"
                        : "a word decoded as another window takes the keys isn't typed");
    }
}
// A shell switches the same field to password or PIN: the swiped word's
// deletion ends with the change (R444).
void purpose_change_retires_the_word() {
    for (const std::string purpose : {"password", "pin"}) {
        TemporaryDirectory directory;
        Settings settings;
        settings.swipe_typing = true;
        TextSink sink;
        const auto app = swipe_app(directory.path, sink, settings);
        App::HostHints text;
        app->set_context("field", text);
        swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
        settle(*app, [&] { return !sink.text.empty(); });
        App::HostHints secret;
        secret.purpose = purpose;
        app->set_context("field", secret);
        sink.events.clear();
        tap(*app, "Backspace", 3);
        require(std::count(sink.events.begin(), sink.events.end(), std::pair{KEY_BACKSPACE, 1}) == 1,
                "after the field turns " + purpose + ", Backspace deletes one character");
    }
}
void swipe_backspace_has_one_pause() {
    struct Compositor : TextSink {
        bool compositor_repeats() const override { return true; }
        void send(int code, int value) override {
            if (value != 2) {
                TextSink::send(code, value);
            }
        }
    } sink;
    TemporaryDirectory directory;
    Settings settings;
    settings.swipe_typing = true;
    const auto app = swipe_app(directory.path, sink, settings);
    swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
    settle(*app, [&] { return has_control(app->view(), "swipe-candidate-1"); });
    const auto [x, y] = key_point(*app, "Backspace");
    require(app->down(0, x, y, 3), "Backspace takes the swiped word");
    app->tick(3.49);
    require(sink.events.size() == 10, "five taps and a single pause");
    for (int i = 0; i < 4; ++i) {
        app->tick(3.51 + i * .045);
        require(sink.events.size() == 12 + 2 * static_cast<std::size_t>(i),
                "the next character follows at the repeat interval");
    }
    app->up(0, x, y);
    app->tick(4.5);
    require(sink.events.size() == 18, "no extra deletion on release");
    for (std::size_t i = 0; i < sink.events.size(); ++i) {
        require(sink.events[i] == std::pair{KEY_BACKSPACE, i % 2 == 0 ? 1 : 0},
                "every compositor Backspace is balanced");
    }
}
// Once the laser leaves, there is no up event if the repeat watch ends.
void canceled_swipe_backspace_releases_pointer() {
    enum class Stop { Click, Failure, Private };
    for (const auto reason : {Stop::Click, Stop::Failure, Stop::Private}) {
        TemporaryDirectory directory;
        Settings settings;
        settings.swipe_typing = true;
        TextSink sink;
        const auto app = swipe_app(directory.path, sink, settings);
        app->set_context("test");
        swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
        settle(*app, [&] { return has_control(app->view(), "swipe-candidate-1"); });
        const auto [x, y] = key_point(*app, "Backspace");
        sink.hold = reason == Stop::Failure;
        require(app->down(0, x, y, 3) && app->holds_repeat(0), "word deletion holds off panel");
        if (reason == Stop::Click) {
            app->cancel_pointer(1, true);
        } else if (reason == Stop::Failure) {
            sink.polls_until_failure = 0;
        } else {
            App::HostHints hints;
            hints.purpose = "password";
            app->set_context("test", hints);
        }
        app->tick(3.1);
        app->tick(3.6);
        require(!app->holds_repeat(0) && !app->pointer_pressed(0),
                "aborting a hold also releases the captured pointer without an up");
        sink.hold = false;
        const auto [tx, ty] = key_point(*app, "Tab");
        require(app->down(0, tx, ty, 4), "the next press is accepted");
        app->up(0, tx, ty);
    }
}
// A Tab from the other hand can move the caret within one window, change
// windows or fail just as the initial Backspace hold is about to repeat.
void tab_during_swipe_deletion() {
    enum class Result { SameWindow, Activation, Window, Failure };
    for (const auto result : {Result::SameWindow, Result::Activation, Result::Window, Result::Failure}) {
        struct Receiver : TextSink {
            Result result{};
            bool pending{}, ack{};
            Delivery deliver_key(int code, int value) override {
                if (code == KEY_TAB && value == 1) {
                    pending = !ack;
                    if (pending) {
                        return Delivery::Waiting;
                    }
                    if (result == Result::Activation) {
                        ++serial;
                    } else if (result == Result::Window) {
                        ++window;
                    } else if (result == Result::Failure) {
                        return Delivery::Failure;
                    }
                }
                return TextSink::deliver_key(code, value);
            }
        } sink;
        sink.window = 7;
        sink.result = result;
        TemporaryDirectory directory;
        Settings settings;
        settings.swipe_typing = true;
        const auto app = swipe_app(directory.path, sink, settings);
        swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
        settle(*app, [&] { return has_control(app->view(), "swipe-candidate-1"); });
        const auto [x, y] = key_point(*app, "Backspace");
        const auto [tx, ty] = key_point(*app, "Tab");
        require(app->down(0, x, y, 3), "delete the swiped word");
        const auto deletions = [&] {
            return std::count_if(sink.events.begin(), sink.events.end(),
                                 [](const auto& e) { return e.first == KEY_BACKSPACE && e.second; });
        };
        require(deletions() == 5, "the initial word deletion completes");
        app->down(1, tx, ty, 3.45);
        app->up(1, tx, ty);
        require(sink.pending, "Tab is awaiting acknowledgement");
        sink.ack = true;
        app->tick(3.51);
        app->tick(3.56);
        app->up(0, x, y);
        require(!sink.pending && deletions() == 5, "a held deletion never follows Tab into a new field");
    }
}
// An output acknowledgment can change focus inside admission. A successful
// submission can do so before returning to App, too.
void focus_changes_during_swipe_delivery() {
    struct Receiver : TextSink {
        bool wait{}, ack{}, move_on_submission{}, desktop{};
        bool text_pending() const override { return held_pending; }
        void move_focus() {
            if (desktop) {
                ++serial;
            } else {
                ++window;
            }
        }
        bool commit_text(const std::string& value) override {
            if (held_pending) {
                if (!ack) {
                    return false;
                }
                held_pending = false;
                move_focus();
                return true;
            }
            text.push_back(value);
            if (move_on_submission) {
                move_focus();
            }
            held_pending = std::exchange(wait, false);
            return !held_pending;
        }
    };
    enum class Work { Word, Delete, AfterWordDelete, AfterWordChoose };
    for (const auto work : {Work::Word, Work::Delete, Work::AfterWordDelete, Work::AfterWordChoose}) {
        for (const bool desktop : {false, true}) {
            TemporaryDirectory directory;
            Settings settings;
            settings.swipe_typing = true;
            Receiver sink;
            sink.window = 7;
            sink.desktop = desktop;
            sink.ordered_replace = true;
            sink.wait = work == Work::Word || work == Work::Delete;
            sink.move_on_submission = !sink.wait;
            const auto app = swipe_app(directory.path, sink, settings);
            if (work == Work::Word) {
                tap(*app, "KeyA", 1);
            }
            swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
            if (work == Work::Word) {
                sink.ack = true;
                tap(*app, "CapsLock", 3); // admission settles the preceding A
                require(received(sink, 0) == "a", "a swipe never follows admission into a new window");
                continue;
            }
            settle(*app, [&] { return has_control(app->view(), "swipe-candidate-1"); });
            require(received(sink, 0) == "hello", "the swiped word reached its original window");
            sink.ack = true;
            if (work == Work::AfterWordChoose) {
                click(*app, "swipe-candidate-1");
                require(sink.replaced.empty(), "the alternative cannot edit the other window");
            } else {
                tap(*app, "Backspace", 3);
                const auto deletions =
                    std::count(sink.events.begin(), sink.events.end(), std::pair{KEY_BACKSPACE, 1});
                require(deletions == (work == Work::Delete ? 0 : 1),
                        "focus moving during admission drops the edit; a fresh press there deletes one");
            }
        }
    }
}
void private_field_drops_queued_swipe_edits() {
    enum class Edit { Delete, Alternative, OrderedAlternative, SpacedDigit };
    for (const auto edit :
         {Edit::Delete, Edit::Alternative, Edit::OrderedAlternative, Edit::SpacedDigit}) {
        for (const std::string purpose : {"text", "password", "pin"}) {
            TemporaryDirectory directory;
            TextSink sink;
            sink.ordered_replace = edit == Edit::OrderedAlternative;
            Settings settings;
            settings.swipe_typing = true;
            const auto app = swipe_app(directory.path, sink, settings);
            app->set_context("field");
            sink.hold = true;
            tap(*app, "Tab", 1);
            swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
            settle(*app, [&] { return has_control(app->view(), "swipe-candidate-1"); });
            if (edit == Edit::Delete) {
                tap(*app, "Backspace", 3); // deletes the queued word
                tap(*app, "Backspace", 4); // an independent ordinary key
            } else if (edit == Edit::SpacedDigit) {
                tap(*app, "Digit1", 3);
            } else {
                click(*app, "swipe-candidate-1");
            }
            require(sink.held_pending && sink.text.empty(), "Tab still holds the edit");
            App::HostHints hints;
            hints.purpose = purpose;
            app->set_context("field", hints);
            sink.hold = sink.held_pending = false;
            app->tick(monotonic_seconds());
            const bool ordinary = purpose == "text";
            const bool candidate = edit == Edit::Alternative || edit == Edit::OrderedAlternative;
            const auto expected_text = (ordinary ? std::string("hello") : "") +
                                       (ordinary && candidate ? "helo" : "") +
                                       (edit == Edit::SpacedDigit ? (ordinary ? " 1" : "1") : "");
            const int taps = (edit == Edit::Delete ? 1 : 0) +
                             (ordinary && (edit == Edit::Delete || edit == Edit::Alternative) ? 5 : 0);
            require(received(sink, 0) == expected_text &&
                        std::count(sink.events.begin(), sink.events.end(),
                                   std::pair{KEY_BACKSPACE, 1}) == taps &&
                        sink.replaced == (ordinary && edit == Edit::OrderedAlternative
                                              ? std::vector<std::size_t>{5}
                                              : std::vector<std::size_t>{}),
                    "queued text and deletions follow the purpose " + purpose);
        }
    }
}
// A key can activate another window while its delivery call returns (R467).
// Its spacing state belongs to the receiver sampled before that call.
void typed_spacing_keeps_its_delivery_target() {
    for (const int path : {0, 1, 2, 3, 4}) {
        for (const int moved : {0, 1, 2}) {
            struct Receiver : TextSink {
                int moved{};
                bool armed{}, native{};
                std::vector<OutputFocus> destinations;
                void move_focus() {
                    if (std::exchange(armed, false)) {
                        window += moved == 1;
                        serial += moved == 2;
                    }
                }
                bool commit_text(const std::string& text) override {
                    destinations.push_back({window, serial});
                    const auto accepted = TextSink::commit_text(text);
                    if (!native) {
                        move_focus();
                    }
                    return accepted;
                }
                void send(int code, int value) override {
                    TextSink::send(code, value);
                    if (native && code == KEY_BACKSPACE && value == 1) {
                        move_focus();
                    }
                }
            } sink;
            TemporaryDirectory directory;
            Settings settings;
            settings.swipe_typing = true;
            settings.key_flicks = path == 2 || path == 3;
            sink.window = 7;
            sink.serial = 1;
            sink.moved = moved;
            sink.native = path == 4;
            const auto app = swipe_app(directory.path, sink, settings);
            if (sink.native) {
                tap(*app, "KeyA", 1);
                tap(*app, "KeyB", 1.1);
                sink.armed = true;
                tap(*app, "Backspace", 1.2); // one letter remains in the original window
            } else {
                sink.armed = true;
                if (path == 3) {
                    const auto [x, y] = key_point(*app, "Digit1");
                    app->down(0, x, y, 1);
                    app->move(0, x, y + 160);
                    app->up(0, x, y + 160);
                    require(sink.text == std::vector<std::string>{"!"},
                            "the pulled key types its Shift symbol");
                } else {
                    tap(*app, path == 1 ? "KeyA" : "Digit1", 1);
                }
            }
            require(!sink.destinations.empty() && sink.destinations.front() == OutputFocus{7, 1},
                    "the deliberate key reached its original destination");
            app->tick(monotonic_seconds());
            const auto before = sink.text.size();
            swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
            settle(*app, [&] { return sink.text.size() > before; });
            require(received(sink, before) == (moved ? "hello" : " hello"),
                    "only the destination that received the key inherits its automatic space");
        }
    }
}
// Purpose changes remove only generated spaces, even once queue ownership
// has transferred to a retry (R466).
void purpose_change_drops_queued_automatic_spaces() {
    enum class Space { Separate, Prefix, Explicit };
    for (const auto space : {Space::Separate, Space::Prefix, Space::Explicit}) {
        for (const bool retry : {false, true}) {
            for (const std::string purpose : {"text", "email", "url", "terminal"}) {
                TemporaryDirectory directory;
                TextSink sink;
                Settings settings;
                settings.swipe_typing = true;
                const auto app = swipe_app(directory.path, sink, settings);
                app->set_context("field");
                sink.hold = true;
                tap(*app, "Tab", 1);
                if (space != Space::Separate) {
                    tap(*app, "KeyA", 2);
                    if (space == Space::Explicit) {
                        tap(*app, "Space", 3);
                    }
                }
                swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 4);
                settle(*app, [&] { return has_control(app->view(), "swipe-candidate-1"); });
                if (space == Space::Separate) {
                    tap(*app, "Digit1", 5);
                }
                require(sink.held_pending && sink.text.empty(), "Tab still holds the queued text");
                if (retry) {
                    sink.refuse = true;
                    sink.hold = sink.held_pending = false;
                    app->tick(monotonic_seconds());
                    require(sink.text.empty(), "the refused word transfers to the retry queue");
                }
                App::HostHints hints;
                hints.purpose = purpose;
                app->set_context("field", hints);
                sink.refuse = sink.hold = sink.held_pending = false;
                if (retry) {
                    tap(*app, "Enter", 6);
                } else {
                    app->tick(monotonic_seconds());
                }
                const auto separated = purpose == "text" || space == Space::Explicit;
                const auto expected = space == Space::Separate ? (separated ? "hello 1" : "hello1")
                                                               : (separated ? "a hello" : "ahello");
                settle(*app, [&] { return received(sink, 0) == expected; }, 100);
                require(received(sink, 0) == expected,
                        "purpose " + purpose + " preserves the word, direct keys and explicit spaces");
                require(std::count(sink.events.begin(), sink.events.end(), std::pair{KEY_ENTER, 1}) == 0,
                        "the explicit retry consumes Enter without duplicating the sequence");
            }
        }
    }
}
// Turning private while a swipe decodes, or while a Pull for Shift key is
// held after a swiped word: nothing of the word, and no space, reaches the
// field (R451). Turning search keeps the word's alternatives and space (R454).
void purpose_changes_and_swipes() {
    for (const std::string purpose : {"password", "pin"}) {
        TemporaryDirectory directory;
        Settings settings;
        settings.swipe_typing = true;
        settings.key_flicks = true;
        TextSink sink;
        auto hold = std::make_shared<std::atomic<bool>>(false);
        const auto app = swipe_app(directory.path, sink, settings, Mode::Vr, hold);
        App::HostHints text;
        App::HostHints secret;
        secret.purpose = purpose;
        app->set_context("field", text);
        *hold = true;
        swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
        app->set_context("field", secret);
        *hold = false;
        settle(*app, [&] { return false; }, 100);
        require(sink.text.empty(), "a word decoding as the field turns " + purpose + " types nothing");
        app->set_context("field", text);
        swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 3);
        settle(*app, [&] { return !sink.text.empty(); });
        const auto [x, y] = key_point(*app, "Digit1");
        app->down(1, x, y, 4);
        app->set_context("field", secret);
        app->up(1, x, y);
        require(received(sink, 1) == "1", "a held key typed after the field turns " + purpose +
                                              " takes no space: " + received(sink, 1));
    }
    for (const bool turns_private : {true, false}) {
        // A word decoded and queued, not yet sent, as the field turns
        // password: none of it goes. Staying ordinary, it goes once (R451).
        TemporaryDirectory directory;
        Settings settings;
        settings.swipe_typing = true;
        TextSink sink;
        const auto app = swipe_app(directory.path, sink, settings);
        App::HostHints text;
        app->set_context("field", text);
        sink.hold = true; // the target holds the Tab before it
        tap(*app, "Tab", 2);
        swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 3);
        settle(*app, [&] { return has_control(app->view(), "swipe-candidate-0"); });
        require(sink.text.empty(), "the word waits behind the Tab");
        if (turns_private) {
            App::HostHints secret;
            secret.purpose = "password";
            app->set_context("field", secret);
        }
        sink.hold = false;
        sink.held_pending = false;
        settle(*app, [&] { return false; }, 100);
        require(turns_private ? sink.text.empty() : sink.text == std::vector<std::string>{"hello"},
                turns_private ? "a queued word doesn't reach a field turned password"
                              : "in a field that stays ordinary it arrives once");
    }
    TemporaryDirectory directory;
    Settings settings;
    settings.swipe_typing = true;
    TextSink sink;
    const auto app = swipe_app(directory.path, sink, settings);
    App::HostHints text;
    App::HostHints search;
    search.purpose = "search";
    app->set_context("field", text);
    swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
    settle(*app, [&] { return !sink.text.empty(); });
    app->set_context("field", search);
    require(has_control(app->view(), "swipe-candidate-0"),
            "a field turned search keeps the alternatives");
    tap(*app, "KeyA", 3);
    require(received(sink, 0) == "hello a", "and the space: " + received(sink, 0));
}
// A tapped letter the output rejects types nothing, so the next swiped word
// takes no space for it (R443).
void rejected_tap_leaves_no_space() {
    struct Rejecting : RecordedText {
        std::string refused;
        bool commit_text(const std::string& text) override {
            return text != refused && RecordedText::commit_text(text);
        }
    };
    for (const bool reject : {true, false}) {
        TemporaryDirectory directory;
        fs::create_directories(directory.path / "swipe/lexicons");
        std::ofstream(directory.path / "swipe/lexicons/en-us.tsv") << "hello\t200\nhelo\t100\n";
        Settings settings;
        settings.swipe_typing = true;
        save_settings(directory.path, settings);
        auto path =
            std::make_shared<std::vector<int>>(path_of(keyboard_for("en-us-full", "en-us"), U"helo"));
        Rejecting recorded;
        recorded.refused = reject ? "a" : "";
        Options options;
        options.config_dir = directory.path;
        options.mode = Mode::Vr;
        options.input = InputBackend::Ei;
        options.start_enabled = true;
        options.text_output = &recorded;
        options.swipe_encoder = [path] {
            auto encoder = std::make_unique<FakeEncoder>();
            encoder->path = path;
            encoder->calls = std::make_shared<int>(0);
            return encoder;
        };
        TextSink sink;
        App app(options, sink);
        settle(app, [&] { return app.swipe_ready(); });
        tap(app, "KeyA", 1);
        swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
        settle(app, [&] {
            return !recorded.calls.empty() && recorded.calls.back().find("hello") != std::string::npos;
        });
        const auto expected = reject ? std::vector<std::string>{"commit:hello"}
                                     : std::vector<std::string>{"commit:a", "commit: hello"};
        require(recorded.calls == expected, reject
                                                ? "after a rejected tap the word comes without a space"
                                                : "after an accepted tap, with one");
    }
}
// A short Backspace with a frame during it isn't a repeat: the next swiped
// word follows the surviving letter with its space (R453).
void short_backspace_keeps_the_space() {
    TemporaryDirectory directory;
    Settings settings;
    settings.swipe_typing = true;
    TextSink sink;
    const auto app = swipe_app(directory.path, sink, settings);
    tap(*app, "KeyA", 10);
    tap(*app, "KeyB", 10.2);
    const auto [bx, by] = key_point(*app, "Backspace");
    app->down(0, bx, by, 10.4);
    app->tick(10.45); // a frame during the press
    app->up(0, bx, by);
    app->tick(10.5);
    const auto before = sink.text.size();
    swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 10.6);
    settle(*app, [&] { return sink.text.size() > before; });
    require(received(sink, before) == " hello",
            "after a short Backspace the word keeps its space: " + received(sink, before));
}
// Held keys and the swiped word: a Backspace let go just before its first
// repeat keeps the space (R453); a word and a digit's repeat in one tick
// retire the word (R452); a key let go ends its repeat tracking even when
// the same pointer presses Shift at once (R456).
void held_key_timing() {
    for (const bool another_repeat : {false, true}) {
        TemporaryDirectory directory;
        Settings settings;
        settings.swipe_typing = true;
        TextSink sink;
        const auto app = swipe_app(directory.path, sink, settings);
        const auto [dx, dy] = key_point(*app, "Digit1");
        app->down(1, dx, dy, 10);
        app->tick(10.505);
        require(received(sink, 0) == "11", "the digit already repeated");
        swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 10.51);
        tap(*app, "CapsLock", 10.518); // settles decode before the next repeat
        app->tick(another_repeat ? 10.6 : 10.52);
        const auto text = received(sink, 0);
        require(another_repeat ? text.ends_with("hello1") : text.ends_with("hello"),
                "the receiver establishes the repeat's order");
        require(has_control(app->view(), "swipe-candidate-1") == !another_repeat,
                "only a repeat after the word retires its alternatives");
        app->up(1, dx, dy);
        tap(*app, "Backspace", 11);
        require(std::count(sink.events.begin(), sink.events.end(), std::pair{KEY_BACKSPACE, 1}) ==
                    (another_repeat ? 1 : 5),
                "Backspace follows the received order");
    }
    {
        TemporaryDirectory directory;
        Settings settings;
        settings.swipe_typing = true;
        TextSink sink;
        const auto app = swipe_app(directory.path, sink, settings);
        tap(*app, "KeyA", 10);
        tap(*app, "KeyB", 10.2);
        const auto [bx, by] = key_point(*app, "Backspace");
        app->down(0, bx, by, 10.4);
        app->tick(10.87); // 470 ms: its first repeat isn't due until 500
        app->up(0, bx, by);
        const auto before = sink.text.size();
        swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 10.9);
        settle(*app, [&] { return sink.text.size() > before; });
        require(received(sink, before) == " hello",
                "a Backspace let go before its first repeat keeps the space: " + received(sink, before));
    }
    {
        TemporaryDirectory directory;
        Settings settings;
        settings.swipe_typing = true;
        TextSink sink;
        auto hold = std::make_shared<std::atomic<bool>>(false);
        const auto app = swipe_app(directory.path, sink, settings, Mode::Vr, hold);
        const auto [dx, dy] = key_point(*app, "Digit1");
        app->down(1, dx, dy, 10);
        *hold = true;
        swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 10.1);
        *hold = false;
        // Every frame is due another repeat, including the one that takes
        // the decoded word. The worker may need several frames under load.
        for (int i = 0; i < 2000 && !received(sink, 0).ends_with("hello1"); ++i) {
            app->tick(10.6 + .06 * i);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        require(received(sink, 0).ends_with("hello1") && !has_control(app->view(), "swipe-candidate-1"),
                "the receiver got the repeat after the word in the decode frame");
        app->up(1, dx, dy);
        sink.events.clear();
        tap(*app, "Backspace", 10.7);
        require(std::count(sink.events.begin(), sink.events.end(), std::pair{KEY_BACKSPACE, 1}) == 1,
                "a word and a repeat in one tick: Backspace deletes one character");
    }
    {
        TemporaryDirectory directory;
        Settings settings;
        settings.swipe_typing = true;
        TextSink sink;
        const auto app = swipe_app(directory.path, sink, settings);
        const auto [dx, dy] = key_point(*app, "Digit1");
        const auto [sx, sy] = key_point(*app, "ShiftLeft");
        app->down(0, dx, dy, 10);
        app->tick(10.6); // it repeats
        app->up(0, dx, dy);
        app->down(0, sx, sy, 10.65); // Shift, held, by the same pointer
        swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 10.7, 1);
        settle(*app, [&] { return has_control(app->view(), "swipe-candidate-0"); });
        app->tick(monotonic_seconds());
        require(has_control(app->view(), "swipe-candidate-0"),
                "Shift held after a repeating digit keeps them");
        app->up(0, sx, sy);
    }
}
// A repeat after decode invalidates the learning buffer too (R465), while
// an earlier repeat leaves the word that actually followed it available.
void repeats_preserve_learning_order() {
    for (const bool after_word : {false, true}) {
        for (const bool continuation : {false, true}) {
            TemporaryDirectory directory;
            Settings settings;
            settings.swipe_typing = true;
            settings.swipe_auto_space = false;
            TextSink sink;
            {
                const auto app = swipe_app(directory.path, sink, settings);
                const auto [x, y] = key_point(*app, "Digit1");
                app->down(1, x, y, 10);
                app->tick(10.505);
                require(received(sink, 0) == "11", "the held digit repeats before the word");
                swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 10.51);
                tap(*app, "CapsLock", 10.518); // collect decode without advancing the repeat clock
                tap(*app, "CapsLock", 10.519); // keep subsequent letters lowercase
                if (continuation) {
                    tap(*app, "KeyX", 10.52); // dismiss alternatives before the next repeat
                }
                app->tick(after_word ? 10.6 : 10.53);
                app->up(1, x, y);
                tap(*app, continuation ? "KeyY" : "KeyX", 11);
                tap(*app, "Space", 12);
                const auto expected = continuation ? (after_word ? "11hellox1y " : "11helloxy ")
                                                   : (after_word ? "11hello1x " : "11hellox ");
                require(received(sink, 0) == expected,
                        "the isolated receiver establishes the order used for learning");
            }
            const auto saved = read_file(directory.path / "words/en-us.tsv");
            const auto word = continuation ? "helloxy" : "hellox";
            require(after_word ? saved.find(std::string(word) + "\t") == std::string::npos
                               : saved.find(std::string(word) + "\t1\t") != std::string::npos,
                    "only repeats after tracked text invalidate its learning buffer");
        }
    }
}
// The target refuses the space before a digit typed after a swiped word:
// the digit isn't lost, and Enter's retry types both, once (R442).
void refused_space_is_retried(bool flicks) {
    TemporaryDirectory directory;
    Settings settings;
    settings.swipe_typing = true;
    settings.key_flicks = flicks;
    TextSink sink;
    const auto app = swipe_app(directory.path, sink, settings);
    swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
    settle(*app, [&] { return !sink.text.empty(); });
    const auto typed = sink.text.size();
    sink.refuse = true;
    tap(*app, "Digit1", 3);
    app->tick(monotonic_seconds());
    sink.refuse = false;
    sink.events.clear();
    tap(*app, "Enter", 4);
    settle(*app, [&] { return received(sink, typed) == " 1"; }, 200);
    require(received(sink, typed) == " 1",
            std::string(flicks ? "Pull for Shift: " : "") +
                "Enter's retry types the space and the digit: " + received(sink, typed));
    require(std::count(sink.events.begin(), sink.events.end(), std::pair{KEY_ENTER, 1}) == 0,
            "and Enter itself goes nowhere");
}
// A repeat can move the cursor before or after the word. Check the ordering
// in the receiver, including the local dictation editor (R441, R462).
void repeating_key_retires_the_word() {
    {
        TemporaryDirectory directory;
        Settings settings;
        settings.swipe_typing = true;
        TextSink sink;
        const auto app = swipe_app(directory.path, sink, settings);
        const auto [ax, ay] = key_point(*app, "ArrowLeft");
        app->down(1, ax, ay, 10);
        app->tick(10.51);
        require(std::count(sink.events.begin(), sink.events.end(), std::pair{KEY_LEFT, 2}) == 1,
                "the arrow repeated before the swipe");
        swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 10.52);
        tap(*app, "CapsLock", 10.53); // settle the decode, still behind the held arrow
        app->tick(11);
        require(sink.text.empty() &&
                    std::count(sink.events.begin(), sink.events.end(), std::pair{KEY_LEFT, 2}) == 1,
                "the queued word waits for release and no repeat overtakes it");
        app->up(1, ax, ay);
        app->tick(11.1);
        require(received(sink, 0) == "hello", "the word followed the last native repeat");
        sink.events.clear();
        tap(*app, "Backspace", 12);
        require(std::count(sink.events.begin(), sink.events.end(), std::pair{KEY_BACKSPACE, 1}) == 5,
                "a native repeat before the word keeps its correction");
    }
    {
        // A held digit repeats as text through the output, not as a key
        // (R452).
        TemporaryDirectory directory;
        Settings settings;
        settings.swipe_typing = true;
        TextSink sink;
        const auto app = swipe_app(directory.path, sink, settings);
        const auto [dx, dy] = key_point(*app, "Digit1");
        app->down(1, dx, dy, 10);
        swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 10.1);
        tap(*app, "CapsLock", 10.2); // collect the word before the synthetic repeat deadline
        require(received(sink, 0).ends_with("hello"), "the word preceded the digit's repeat");
        app->tick(11);
        require(received(sink, 0).ends_with("hello1"), "the held digit repeated after the word");
        app->up(1, dx, dy);
        sink.events.clear();
        tap(*app, "Backspace", 12);
        require(std::count(sink.events.begin(), sink.events.end(), std::pair{KEY_BACKSPACE, 1}) == 1,
                "after a repeating digit, Backspace deletes one character");
        require(!has_control(app->view(), "swipe-candidate-0"), "and the alternatives are gone");
    }
    {
        TemporaryDirectory directory;
        Settings settings;
        settings.swipe_typing = true;
        TextSink sink;
        const auto app = swipe_app(directory.path, sink, settings, Mode::RenderDictation);
        app->show_dictation();
        const auto text = [&] { return app->view().dictation->text; };
        const auto [ax, ay] = key_point(*app, "ArrowLeft");
        app->down(1, ax, ay, 10);
        const auto before = text();
        swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 10.1);
        settle(*app, [&] { return text() != before; });
        app->tick(monotonic_seconds() + 1); // the editor's Left repeats, on settle()'s clock
        app->up(1, ax, ay);
        const auto moved = text();
        tap(*app, "Backspace", 12);
        require(g_utf8_strlen(text().c_str(), -1) == g_utf8_strlen(moved.c_str(), -1) - 1,
                "in the editor too, Backspace deletes one character");
    }
}
// In dictation's editor, a dead key after a swiped word types nothing yet;
// the letter it makes starts the next word, with its space.
void editor_dead_key_after_a_swipe() {
    TemporaryDirectory directory;
    fs::create_directories(directory.path / "swipe/lexicons");
    std::ofstream(directory.path / "swipe/lexicons/de-de.tsv") << "hello\t200\n";
    Settings settings;
    settings.swipe_typing = true;
    settings.active = {"international-full", "de-de", "graphite"};
    save_settings(directory.path, settings);
    auto path = std::make_shared<std::vector<int>>(
        path_of(keyboard_for("international-full", "de-de"), U"hello"));
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::RenderDictation;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.swipe_encoder = [path] {
        auto encoder = std::make_unique<FakeEncoder>();
        encoder->path = path;
        encoder->calls = std::make_shared<int>(0);
        return encoder;
    };
    TextSink sink;
    App app(options, sink);
    settle(app, [&] { return app.swipe_ready(); });
    app.show_dictation();
    const auto text = [&] { return app.view().dictation->text; };
    const auto before = text();
    swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
    settle(app, [&] { return text() != before; });
    tap(app, "Equal", 3); // ´, a dead key
    tap(app, "KeyE", 4);
    require(text().find("hello é") != std::string::npos, "the accented letter starts a word: " + text());
}
// The space before a letter typed after a swiped word and the letter are
// two entries in the output queue: with room for one, neither goes.
void space_needs_room() {
    TemporaryDirectory directory;
    Settings settings;
    settings.swipe_typing = true;
    TextSink sink;
    const auto app = swipe_app(directory.path, sink, settings);
    sink.hold = true; // The target takes keys only slowly: they queue up.
    double now = 2;
    for (int i = 0; i < 30; ++i) {
        tap(*app, "Tab", now += .01);
    }
    swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, now += 1);
    settle(*app, [&] {
        return !app->view().controls.empty() && has_control(app->view(), "swipe-candidate-0");
    });
    tap(*app, "KeyS", now += 1);
    require(app->view().status.starts_with("Input queue full"),
            "with room for one, the letter waits: " + app->view().status);
    sink.hold = false;
    sink.held_pending = false;
    settle(*app, [&] { return received(sink, 0) == "hello"; });
    tap(*app, "KeyS", now += 1);
    require(received(sink, 0) == "hello s",
            "once there is room, the space and the letter go: " + received(sink, 0));
}
// Dictation's editor with room for one character after a swiped word: a
// letter typed then would need its space too, so neither goes.
void editor_space_needs_room() {
    TemporaryDirectory directory;
    Settings settings;
    settings.swipe_typing = true;
    TextSink sink;
    const auto app = swipe_app(directory.path, sink, settings, Mode::RenderDictation);
    app->show_dictation();
    const auto length = [&] {
        const auto text = app->view().dictation->text; // a copy: the view is a temporary
        return static_cast<std::size_t>(g_utf8_strlen(text.c_str(), -1));
    };
    const auto [dx, dy] = key_point(*app, "KeyD");
    double now = 1;
    for (std::size_t i = 0;
         i < DictationEditor::typing_limit && length() < DictationEditor::typing_limit - 7; ++i) {
        app->down(0, dx, dy, now += .05);
        app->up(0, dx, dy);
    }
    require(length() == DictationEditor::typing_limit - 7, "the editor fills to 7 short");
    tap(*app, "Space", now += 1);
    swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, now += 1);
    settle(*app, [&] { return length() == DictationEditor::typing_limit - 1; });
    require(length() == DictationEditor::typing_limit - 1,
            "the swiped word fills the editor to one short");
    const auto full = app->view().dictation->text;
    tap(*app, "KeyS", now += 1);
    require(app->view().dictation->text == full &&
                app->view().dictation->notice.starts_with("The editor is full"),
            "a letter that would need its space too types nothing, and says why");
}
// With Pull for Shift, a key the other hand holds as the first hand clicks
// the app types at the new cursor without the swiped word's space.
void held_pull_after_a_click() {
    TemporaryDirectory directory;
    Settings settings;
    settings.swipe_typing = true;
    settings.key_flicks = true;
    TextSink sink;
    const auto app = swipe_app(directory.path, sink, settings);
    swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
    settle(*app, [&] { return !sink.text.empty(); });
    const auto [x, y] = key_point(*app, "Digit1");
    app->down(1, x, y, 3);
    app->cancel_pointer(0, true); // the first hand clicks the app
    app->up(1, x, y);
    require(received(sink, 0) == "hello1", "the held key types without the space: " + received(sink, 0));
}
// A swiped word longer than the output queue can hold as Backspace taps:
// Backspace deletes one character, as without the switch.
void backspace_after_a_long_word() {
    TemporaryDirectory directory;
    fs::create_directories(directory.path / "swipe/lexicons");
    const std::string word = "wirtschaftsforderungsgesellschaften"; // 35 letters
    std::ofstream(directory.path / "swipe/lexicons/en-us.tsv") << word << "\t200\n";
    Settings settings;
    settings.swipe_typing = true;
    save_settings(directory.path, settings);
    std::u32string letters(word.begin(), word.end());
    auto path =
        std::make_shared<std::vector<int>>(path_of(keyboard_for("en-us-full", "en-us"), letters));
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.swipe_encoder = [path] {
        auto encoder = std::make_unique<FakeEncoder>();
        encoder->path = path;
        encoder->calls = std::make_shared<int>(0);
        return encoder;
    };
    TextSink sink;
    App app(options, sink);
    settle(app, [&] { return app.swipe_ready(); });
    swipe(app, {"KeyW", "KeyI", "KeyR", "KeyT"}, 2);
    settle(app, [&] { return received(sink, 0).size() == word.size(); }); // in two pieces
    {
        std::string all;
        for (const auto& piece : sink.text) {
            all += piece;
        }
        require(all == word, "the long word is typed, not " + all);
    }
    sink.events.clear();
    tap(app, "Backspace", 3);
    settle(app, [&] { return !sink.events.empty(); }, 200);
    const auto presses = std::count(sink.events.begin(), sink.events.end(), std::pair{KEY_BACKSPACE, 1});
    require(presses == 1, "Backspace after it deletes one character, not " + std::to_string(presses));
}
// In dictation's editor, Backspace after a swiped word deletes it in one edit.
void backspace_deletes_word_in_the_editor() {
    TemporaryDirectory directory;
    Settings settings;
    settings.swipe_typing = true;
    TextSink sink;
    const auto app = swipe_app(directory.path, sink, settings, Mode::RenderDictation);
    app->show_dictation();
    const auto text = [&] { return app->view().dictation->text; };
    const auto before = text();
    swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
    settle(*app, [&] { return text() != before; });
    require(text() != before, "the word joins the editor");
    tap(*app, "Backspace", 3);
    // The editor's sample text puts the cursor after a word, so the swiped
    // word came with a space, which stays.
    auto expected = before;
    expected.insert(before.find(" in one go"), " ");
    require(text() == expected && sink.events.empty(),
            "Backspace takes the whole word out of the editor, and nothing reaches the target");
    swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 3.1);
    settle(*app, [&] { return text() != expected; });
    const auto [bx, by] = key_point(*app, "Backspace");
    app->down(0, bx, by, 3.2);
    app->tick(3.69);
    require(text() == expected, "a hold in the editor pauses after deleting the word");
    app->tick(3.71);
    app->up(0, bx, by);
    app->tick(3.9);
    require(text() == before && sink.events.empty(),
            "the repeat removes the preceding space only in the editor");
    expected = before;
    // A tap in the text moves the cursor: what is typed there next follows
    // the text, not the swiped word.
    swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 4);
    settle(*app, [&] { return text() != expected; });
    const auto area = app->view().dictation->bounds;
    app->down(0, area.x + 30, area.y + 30, 5);
    app->up(0, area.x + 30, area.y + 30);
    const auto moved = text();
    tap(*app, "KeyX", 6);
    require(text().size() == moved.size() + 1, "a letter typed after moving the cursor takes no space");
}
// Prefix ownership is captured before delivery, and checked at selection (R470).
void typing_completion_focus() {
    for (const bool activation : {false, true}) {
        struct Receiver : TextSink {
            bool move_after_commit{};
            bool activation{};
            bool commit_text(const std::string& value) override {
                const bool result = TextSink::commit_text(value);
                if (std::exchange(move_after_commit, false)) {
                    activation ? ++serial : ++window;
                }
                return result;
            }
        } sink;
        sink.window = 10;
        sink.activation = activation;
        TemporaryDirectory directory;
        Settings settings;
        settings.swipe_typing = true;
        const auto app = swipe_app(directory.path, sink, settings);
        app->set_context("field");
        app->tick(monotonic_seconds());
        type(*app, "hel");
        settle(*app, [&] { return !typing_suggestions(*app).empty(); });
        require(!typing_suggestions(*app).empty(), "A offers a completion");
        activation ? ++sink.serial : ++sink.window;
        const auto sent = sink.text.size();
        click(*app, "typing-suggestion-0");
        require(sink.text.size() == sent && typing_suggestions(*app).empty(),
                "choosing A's completion before a tick sends no suffix to B");
        // A genuine B prefix entered before a tick belongs to B, not the last sampled A.
        type(*app, "hel");
        app->tick(monotonic_seconds());
        require(!typing_suggestions(*app).empty(), "fresh B typing keeps its suggestions across tick");
        click(*app, "typing-suggestion-0");
        require(received(sink, sent) == "hello ", "a same-window completion still works");
        tap(*app, "Enter", 5);
        type(*app, "he");
        sink.move_after_commit = true;
        type(*app, "l");
        require(typing_suggestions(*app).empty(),
                "a letter delivered before focus moves cannot seed the next window's word");
        type(*app, "hel");
        require(!typing_suggestions(*app).empty(), "the next window can start its own prefix");
    }
}
void typing_completion_admission_focus() {
    struct Receiver : TextSink {
        bool waiting{}, blocked{}, move_on_ack{};
        std::string pending_text;
        bool output_blocked() const override { return waiting; }
        bool text_pending() const override { return waiting; }
        bool commit_text(const std::string& value) override {
            if (waiting) {
                require(value == pending_text, "a pending prefix keeps its request identity");
                if (blocked) {
                    return false;
                }
                waiting = false;
                if (std::exchange(move_on_ack, false)) {
                    ++serial;
                }
                return true;
            }
            TextSink::commit_text(value);
            if (blocked) {
                pending_text = value;
                waiting = true;
                return false;
            }
            return true;
        }
        void cancel_text() override { waiting = false; }
    } sink;
    sink.window = 10;
    TemporaryDirectory directory;
    Settings settings;
    settings.swipe_typing = true;
    const auto app = swipe_app(directory.path, sink, settings);
    app->set_context("field");
    app->tick(monotonic_seconds());
    sink.blocked = true;
    type(*app, "hel");
    settle(*app, [&] { return !typing_suggestions(*app).empty(); });
    require(!typing_suggestions(*app).empty(), "the queued A prefix offers a completion");
    sink.blocked = false;
    sink.move_on_ack = true;
    click(*app, "typing-suggestion-0");
    require(received(sink, 0) == "h", "admission observes focus moving before the suffix is queued");
    tap(*app, "Enter", 5);
    app->tick(monotonic_seconds());
    require(received(sink, 0).find("lo") == std::string::npos,
            "failure and Enter cannot replay a completion suffix at the new target");
}
void typing_completion_purpose_spacing() {
    for (const bool retry : {false, true}) {
        for (const bool explicit_space : {false, true}) {
            for (const std::string purpose : {"text", "email", "url", "terminal"}) {
                TemporaryDirectory directory;
                TextSink sink;
                Settings settings;
                settings.swipe_typing = true;
                const auto app = swipe_app(directory.path, sink, settings);
                app->set_context("field");
                sink.hold = true;
                tap(*app, "Tab", 1);
                type(*app, "hel");
                settle(*app, [&] { return !typing_suggestions(*app).empty(); });
                require(!typing_suggestions(*app).empty(), "queued prefix offers hello");
                click(*app, "typing-suggestion-0");
                if (explicit_space) {
                    tap(*app, "Space", 2);
                }
                if (retry) {
                    sink.hold = sink.held_pending = false;
                    sink.refuse = true;
                    app->tick(monotonic_seconds());
                }
                App::HostHints hints;
                hints.purpose = purpose;
                app->set_context("field", hints);
                app->set_context("field", {}); // Omission survives a return to ordinary text.
                sink.hold = sink.held_pending = sink.refuse = false;
                if (retry) {
                    tap(*app, "Enter", 3);
                }
                app->tick(monotonic_seconds());
                require(received(sink, 0) == "hello" + std::string(purpose == "text" ? " " : "") +
                                                 (explicit_space ? " " : ""),
                        "completion in " + purpose + " keeps only the appropriate spaces");
            }
        }
    }
}
void learning_waits_for_delivery() {
    enum class Finish { Success, Enter, Reject, LateSpace, Cancel, Private, Retry, Click, Focus };
    for (const auto finish :
         {Finish::Success, Finish::Enter, Finish::Reject, Finish::LateSpace, Finish::Cancel,
          Finish::Private, Finish::Retry, Finish::Click, Finish::Focus}) {
        TemporaryDirectory directory;
        TextSink sink;
        Settings settings;
        settings.swipe_typing = true;
        {
            const auto app = swipe_app(directory.path, sink, settings);
            app->set_context("field");
            sink.hold = true;
            tap(*app, "Tab", 1);
            type(*app, finish == Finish::LateSpace ? "melon" : "melon ");
            require(sink.text.empty(), "a blocked Tab keeps the word and its delimiter undelivered");
            if (finish == Finish::Enter) {
                tap(*app, "Enter", 2);
            }
            if (finish == Finish::Reject || finish == Finish::LateSpace) {
                sink.polls_until_failure = 0;
            } else if (finish == Finish::Cancel) {
                app->cancel();
            } else if (finish == Finish::Private) {
                App::HostHints hints;
                hints.purpose = "password";
                app->set_context("field", hints);
                app->set_context("field", {}); // Returning public cannot resurrect its observation.
            } else if (finish == Finish::Click) {
                app->cancel_pointer(0, true);
            } else if (finish == Finish::Focus) {
                ++sink.serial;
            }
            if (finish != Finish::Reject && finish != Finish::LateSpace) {
                sink.held_pending = sink.hold = false;
            }
            if (finish == Finish::Retry) {
                sink.refuse = true; // Nothing of the queued word was submitted.
            }
            app->tick(monotonic_seconds());
            if (finish == Finish::LateSpace) {
                sink.hold = sink.held_pending = false;
                tap(*app, "Space", 3);
            }
            if (finish == Finish::Retry) {
                sink.refuse = false;
                tap(*app, "Enter", 3);
                app->tick(monotonic_seconds());
                tap(*app, "Space", 4);
                tap(*app, "Backspace", 5);
                tap(*app, "Space", 6); // The retry and a rewind cannot count the word twice.
            }
        }
        const auto file = directory.path / "words/en-us.tsv";
        const auto saved = fs::exists(file) ? read_file(file) : "";
        const bool learned =
            finish == Finish::Success || finish == Finish::Enter || finish == Finish::Retry;
        require(saved.starts_with("melon\t1\t") == learned,
                "only a confirmed same-field word and delimiter count, once, after retry too: " +
                    std::to_string(static_cast<int>(finish)));
        if (!learned) {
            require(saved.empty(), "an invalid delivery leaves no personal word observation");
        }
    }
    // Confirmed first words survive a later refusal, even if one drain observes both.
    {
        TemporaryDirectory directory;
        struct Receiver : TextSink {
            bool commit_text(const std::string& value) override {
                if (value == "s" && text.size() >= 6) {
                    return false;
                }
                return TextSink::commit_text(value);
            }
        } sink;
        Settings settings;
        settings.swipe_typing = true;
        {
            const auto app = swipe_app(directory.path, sink, settings);
            sink.hold = true;
            tap(*app, "Tab", 1);
            type(*app, "first second ");
            sink.hold = sink.held_pending = false;
            app->tick(monotonic_seconds());
        }
        const auto saved = read_file(directory.path / "words/en-us.tsv");
        require(saved.starts_with("first\t1\t") && saved.find("second") == std::string::npos,
                "a later refused word does not revoke an earlier acknowledged word");
    }
    for (const std::string purpose : {"email", "url"}) {
        TemporaryDirectory directory;
        TextSink sink;
        Settings settings;
        settings.swipe_typing = true;
        {
            const auto app = swipe_app(directory.path, sink, settings);
            App::HostHints hints;
            hints.purpose = purpose;
            app->set_context("field", hints);
            type(*app, "hel");
            settle(*app, [&] { return !typing_suggestions(*app).empty(); });
            click(*app, "typing-suggestion-0");
            require(received(sink, 0) == "hello", "a no-space field receives the explicit pick");
        }
        require(read_file(directory.path / "words/en-us.tsv").starts_with("hello\t1\t"),
                "a confirmed explicit pick can finish a word without a delimiter");
    }
    for (bool clear : {false, true}) {
        TemporaryDirectory directory;
        TextSink sink;
        Settings settings;
        settings.swipe_typing = true;
        {
            const auto app = swipe_app(directory.path, sink, settings);
            type(*app, "apple "); // There is a dictionary to clear in Settings.
            sink.hold = true;
            tap(*app, "Tab", 1);
            type(*app, "melon ");
            app->show_settings();
            if (clear) {
                scroll_to(*app, "clear-learning");
                click(*app, "clear-learning");
                click(*app, "confirm-row-0");
                click(*app, "confirm-accept");
            } else {
                scroll_to(*app, "typing-suggestions");
                click(*app, "typing-suggestions");
                click(*app, "apply");
            }
            sink.hold = sink.held_pending = false;
            app->tick(monotonic_seconds());
        }
        const auto file = directory.path / "words/en-us.tsv";
        const auto saved = fs::exists(file) ? read_file(file) : "";
        require(saved.find("melon") == std::string::npos,
                "an explicit dictionary clear or disabled suggestions invalidates pending words");
    }
    {
        TemporaryDirectory directory;
        struct Receiver : TextSink {
            bool awaiting{}, blocked{true}, reject{true};
            bool text_pending() const override { return awaiting; }
            bool commit_text(const std::string& value) override {
                if (awaiting) {
                    if (blocked) {
                        return false;
                    }
                    awaiting = false;
                    return !reject && TextSink::commit_text(value);
                }
                if (blocked) {
                    awaiting = true;
                    return false;
                }
                return TextSink::commit_text(value);
            }
        } sink;
        Settings settings;
        settings.swipe_typing = true;
        {
            const auto app = swipe_app(directory.path, sink, settings);
            type(*app, "melon ");
            sink.blocked = false;
            app->tick(monotonic_seconds()); // The submitted first letter fails asynchronously.
            sink.reject = false;
            tap(*app, "Enter", 2); // Its uncertain retry cannot certify the original observation.
            app->tick(monotonic_seconds());
            tap(*app, "ArrowRight", 3);
            type(*app, "kiwi ");
        }
        const auto saved = read_file(directory.path / "words/en-us.tsv");
        require(saved.starts_with("kiwi\t1\t") && saved.find("melon") == std::string::npos,
                "an asynchronous failure is unlearned and fresh confirmed words still learn");
    }
}
void companion_does_not_learn() {
    TemporaryDirectory directory;
    TextSink sink;
    Settings settings;
    settings.swipe_typing = true;
    settings.shortcuts = false;
    CompanionLink link([](const std::string&) {});
    CompanionClient pc;
    link.begin("test", 1);
    link.event("play-data", "test focus 7 1 0", 1);
    pc.update(&link, 7, 1);
    require(pc.ready(), "companion test focus");
    {
        const auto app = swipe_app(directory.path, sink, settings);
        app->update_companion(&pc);
        type(*app, "melon ");
        type(*app, "banana");
        app->update_companion(nullptr);
        tap(*app, "Space", 2);
        type(*app, "kiwi ");
    }
    const auto saved = read_file(directory.path / "words/en-us.tsv");
    require(saved.starts_with("kiwi\t1\t") && saved.find("melon") == std::string::npos &&
                saved.find("banana") == std::string::npos,
            "only a complete local word should be learned after companion typing");
}

void unobserved_prefix_does_not_learn() {
    TemporaryDirectory directory;
    TextSink sink;
    Settings settings;
    settings.swipe_typing = true;
    {
        const auto app = swipe_app(directory.path, sink, settings);
        sink.keys_known = false;
        type(*app, "melon");
        sink.keys_known = true;
        tap(*app, "Space", 2);
        type(*app, "kiwi ");
    }
    const auto saved = read_file(directory.path / "words/en-us.tsv");
    require(saved.starts_with("kiwi\t1\t") && saved.find("melon") == std::string::npos,
            "a delimiter alone cannot certify an unobserved prefix, and the next word learns");
}
void typing_completion_refusal_does_not_learn() {
    TemporaryDirectory directory;
    {
        TextSink sink;
        Settings settings;
        settings.swipe_typing = true;
        const auto app = swipe_app(directory.path, sink, settings);
        type(*app, "hel");
        settle(*app, [&] { return !typing_suggestions(*app).empty(); });
        sink.refuse = true;
        click(*app, "typing-suggestion-0");
        require(received(sink, 0) == "hel" && !typing_suggestions(*app).empty(),
                "a synchronously refused completion keeps its prefix and suggestions");
    }
    require(!fs::exists(directory.path / "words/en-us.tsv") ||
                read_file(directory.path / "words/en-us.tsv").empty(),
            "a completion whose suffix never arrived is not learned");
}
// A no-space hint also discards the space captured by a still-held key (R473).
void held_flick_drops_hint_space() {
    for (const std::string purpose : {"text", "email", "url", "terminal"}) {
        TemporaryDirectory directory;
        TextSink sink;
        Settings settings;
        settings.swipe_typing = settings.key_flicks = true;
        const auto app = swipe_app(directory.path, sink, settings);
        app->set_context("field");
        swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 1);
        settle(*app, [&] { return !sink.text.empty(); });
        const auto [x, y] = key_point(*app, "Digit1");
        require(app->down(1, x, y, 2), "a Pull for Shift digit is held after the swipe");
        App::HostHints hints;
        hints.purpose = purpose;
        app->set_context("field", hints);
        app->set_context("field", {});
        app->up(1, x, y);
        require(received(sink, 0) == (purpose == "text" ? "hello 1" : "hello1"),
                "the held digit cannot restore a space discarded by " + purpose);
    }
}
// Candidate personalization belongs to confirmed delivery, not admission
// (R484). Both adapters must preserve the actual selected choice while the
// composer moves on, and retain no learning after an invalidated delivery.
void chinese_learning_waits_for_delivery() {
    enum class Finish {
        Sync,
        Success,
        Reject,
        Refuse,
        Cancel,
        Private,
        Terminal,
        Context,
        Focus,
        Window,
        Clear,
        Retry,
        Reuse
    };
    for (const std::string language : {"zh-cn-pinyin", "zh-tw-pinyin", "zh-tw-zhuyin"}) {
        const bool zhuyin = language == "zh-tw-zhuyin";
        const auto history_file =
            ("chinese/models-v1/" +
             std::string(zhuyin                       ? "chinese-zhuyin"
                         : language == "zh-cn-pinyin" ? "chinese-pinyin-simplified"
                                                      : "chinese-pinyin-traditional") +
             ".tsv");
        std::string control_history, control_dictionary;
        for (const auto finish :
             {Finish::Sync, Finish::Success, Finish::Reject, Finish::Refuse, Finish::Cancel,
              Finish::Private, Finish::Terminal, Finish::Context, Finish::Focus, Finish::Window,
              Finish::Clear, Finish::Retry, Finish::Reuse}) {
            TemporaryDirectory directory;
            struct Receiver : TextSink {
                bool blocked{}, reject{}, pending{};
                bool text_pending() const override { return pending; }
                bool commit_text(const std::string& value) override {
                    if (blocked) {
                        pending = true;
                        return false;
                    }
                    pending = false;
                    return !reject && TextSink::commit_text(value);
                }
                void cancel_text() override { pending = false; }
            } sink;
            sink.window = 7;
            sink.serial = 3;
            Settings settings;
            settings.active = {"en-us-full", language, "graphite"};
            save_settings(directory.path, settings);
            Options options;
            options.config_dir = directory.path;
            options.mode = Mode::Vr;
            options.input = InputBackend::Ei;
            options.start_enabled = true;
            {
                App app(options, sink);
                require(app.selection().language == language, "Chinese learning profile is active");
                app.set_context("field");
                app.tick(monotonic_seconds());
                const auto pick = [&] {
                    if (zhuyin) {
                        for (const auto* key :
                             {"KeyS", "KeyU", "Digit3", "KeyC", "KeyL", "Digit3", "Space"}) {
                            tap(app, key);
                        }
                    } else {
                        for (const auto* key : {"KeyN", "KeyI", "KeyH", "KeyA", "KeyO"}) {
                            tap(app, key);
                        }
                    }
                    tap(app, "Digit2");
                    if (!app.view().preedit.empty()) {
                        tap(app, zhuyin ? "Enter" : "Space");
                    }
                };
                if (finish == Finish::Clear) {
                    pick(); // A confirmed record makes Chinese's Clear row available.
                }
                if (finish == Finish::Retry) {
                    App::HostHints terminal;
                    terminal.purpose = "terminal";
                    app.set_context("field", terminal);
                    sink.blocked = true;
                    pick(); // Unlearnable text waits ahead of the selected candidate.
                    app.set_context("field", {});
                }
                sink.blocked = finish != Finish::Sync && finish != Finish::Refuse;
                sink.reject = finish == Finish::Refuse;
                pick();
                if (finish != Finish::Sync && finish != Finish::Clear && finish != Finish::Refuse) {
                    require(sink.pending && sink.text.empty() &&
                                !fs::exists(directory.path / history_file),
                            "admission alone neither delivers nor saves Chinese learning");
                }
                if (finish == Finish::Refuse) {
                    require(!app.view().preedit.empty(),
                            "synchronous refusal keeps the original reading");
                } else if (finish == Finish::Private || finish == Finish::Terminal) {
                    App::HostHints hints;
                    hints.purpose = finish == Finish::Private ? "password" : "terminal";
                    app.set_context("field", hints);
                    app.set_context("field", {}); // Public again cannot resurrect learning.
                } else if (finish == Finish::Context) {
                    app.set_context("other");
                    app.set_context("field");
                } else if (finish == Finish::Focus) {
                    ++sink.serial;
                } else if (finish == Finish::Window) {
                    ++sink.window;
                } else if (finish == Finish::Cancel) {
                    app.cancel();
                } else if (finish == Finish::Clear) {
                    app.show_settings();
                    scroll_to(app, "clear-learning");
                    click(app, "clear-learning");
                    require(app.view().confirm && app.view().confirm->rows.size() == 1 &&
                                app.view().confirm->rows[0].title == "Chinese",
                            "the confirmed Chinese record has its own clear row");
                    click(app, "confirm-row-0");
                    click(app, "confirm-accept");
                } else if (finish == Finish::Reuse) {
                    tap(app, zhuyin ? "KeyS" : "KeyA"); // The next reading must not own the old pick.
                }
                sink.blocked = false;
                sink.reject =
                    finish == Finish::Reject || finish == Finish::Refuse || finish == Finish::Retry;
                app.tick(monotonic_seconds());
                if (finish == Finish::Retry) {
                    require(sink.text.empty(), "the earlier request refused both queued conversions");
                    sink.reject = false;
                    tap(app, "Enter"); // Same-field, unsubmitted choice has an unambiguous retry.
                    app.tick(monotonic_seconds());
                }
                for (int i = 0; i < 3; ++i) {
                    app.tick(monotonic_seconds()); // Confirmation and saving cannot double-count.
                }
                app.show_settings();
            }
            const auto history_path = directory.path / history_file;
            auto history = fs::exists(history_path) ? read_file(history_path) : std::string{};
            const auto dictionary_path = directory.path / "chinese/libime/user.dict";
            const auto dictionary =
                fs::exists(dictionary_path) ? read_file(dictionary_path) : std::string{};
            const bool learned = finish == Finish::Sync || finish == Finish::Success ||
                                 finish == Finish::Retry || finish == Finish::Reuse;
            const auto label = language + " finish " + std::to_string(static_cast<int>(finish));
            if (finish == Finish::Sync) {
                require(!history.empty() && sink.text.size() == 1,
                        "successful control learns: " + label);
                control_history = history;
                control_dictionary = dictionary;
            } else if (learned) {
                require(
                    !history.empty() && history == control_history && dictionary == control_dictionary,
                    "confirmed delayed/retried choices match one synchronous learning event: " + label);
                require(!sink.text.empty(), "learning follows actual receiver delivery: " + label);
            } else {
                require(history.empty() && dictionary.empty(),
                        "invalidated delivery leaves no Chinese history: " + label);
            }
        }
    }
}

// Admission of a new choice can confirm an older one before the next tick.
// Compare native history to the two exact choices learned in delivery order.
void chinese_learning_confirmation_order() {
    for (const std::string language : {"zh-cn-pinyin", "zh-tw-pinyin", "zh-tw-zhuyin"}) {
        const bool zhuyin = language == "zh-tw-zhuyin";
        const std::string method = zhuyin                       ? "chinese-zhuyin"
                                   : language == "zh-cn-pinyin" ? "chinese-pinyin-simplified"
                                                                : "chinese-pinyin-traditional";
        const std::string history_file = "models-v1/" + method + ".tsv";
        TemporaryDirectory directory;
        struct Receiver : TextSink {
            bool blocked{true}, pending{};
            bool text_pending() const override { return pending; }
            bool commit_text(const std::string& value) override {
                pending = blocked;
                return !blocked && TextSink::commit_text(value);
            }
        } sink;
        sink.window = 7;
        Settings settings;
        settings.active = {"en-us-full", language, "graphite"};
        save_settings(directory.path, settings);
        Options options;
        options.config_dir = directory.path;
        options.mode = Mode::Vr;
        options.input = InputBackend::Ei;
        options.start_enabled = true;
        App app(options, sink);
        app.set_context("field");
        const auto read = [&] {
            if (zhuyin) {
                for (const auto* key : {"KeyS", "KeyU", "Digit3", "Space"}) {
                    tap(app, key);
                }
            } else {
                for (const auto* key : {"KeyN", "KeyI"}) {
                    tap(app, key);
                }
            }
        };
        read();
        tap(app, "Digit2");
        if (zhuyin) {
            tap(app, "Enter");
        }
        require(app.view().preedit.empty() && sink.pending && sink.text.empty(),
                "the first exact choice is owned by pending delivery: " + language +
                    " preedit=" + std::to_string(!app.view().preedit.empty()) + " pending=" +
                    std::to_string(sink.pending) + " text=" + std::to_string(sink.text.size()));
        read();
        sink.blocked = false;
        tap(app, "Digit3");
        if (zhuyin) {
            tap(app, "Enter");
        }
        require(sink.text.size() == 2 && sink.text[0] != sink.text[1] && app.view().preedit.empty(),
                "new admission confirms two distinct choices before any tick");
        app.show_settings();
        const auto expected_dir = directory.path / "expected";
        std::unique_ptr<CjkLearning> last;
        {
            CjkComposer expected(method, expected_dir);
            for (const auto& text : sink.text) {
                for (const char key : std::string(zhuyin ? "su3" : "ni")) {
                    expected.type(key);
                }
                const auto candidates = expected.candidates();
                const auto choice = std::find(candidates.begin(), candidates.end(), text);
                require(choice != candidates.end(),
                        "the native control offers the exact delivered choice");
                expected.choose(static_cast<int>(choice - candidates.begin()));
                if (text == sink.text.front()) {
                    expected.committed(true);
                } else {
                    last = expected.snapshot_learning();
                    require(last != nullptr, "the optional snapshot preserves the second exact choice");
                }
                expected.cancel();
            }
        }
        // The composer and its original module owner are gone. Confirmation
        // still owns all code/data, and is single-use even without a next tick.
        require(last->confirm() && !last->confirm(), "detached native learning confirms exactly once");
        last.reset();
        const auto actual = read_file(directory.path / "chinese" / history_file);
        const auto expected = read_file(expected_dir / history_file);
        require(!actual.empty() && actual == expected,
                "new synchronous confirmation follows newly acknowledged older learning: " + language);
    }
}

void held_english_gesture_focus(App& app, TextSink& sink) {
    const auto [x, y] = key_point(app, "KeyH");
    const auto [ex, ey] = key_point(app, "KeyE");
    for (bool serial : {false, true}) {
        for (bool tick : {false, true}) {
            for (bool drag : {false, true}) {
                require(app.down(0, x, y, monotonic_seconds()), "held English letter");
                if (drag) {
                    app.move(0, ex, ey);
                }
                if (serial) {
                    ++sink.serial;
                } else {
                    ++sink.window;
                }
                if (tick) {
                    app.tick(monotonic_seconds());
                    require(!app.pointer_pressed(0), "focus change releases the gesture");
                }
                app.up(0, drag ? ex : x, drag ? ey : y);
                app.tick(monotonic_seconds());
                require(!app.pointer_pressed(0) && sink.text.empty() &&
                            !has_control(app.view(), "swipe-candidate-0"),
                        "a stale English tap or swipe cannot reach a new activation");
            }
        }
    }
}
// Hold an English decode across a second gesture without relying on the
// host's inference speed. The private sink is the only delivery target.
struct EnglishGestures {
    TemporaryDirectory directory;
    TextSink sink;
    std::shared_ptr<std::vector<int>> path = std::make_shared<std::vector<int>>();
    std::shared_ptr<std::atomic<bool>> hold = std::make_shared<std::atomic<bool>>(false);
    std::unique_ptr<App> app;
    explicit EnglishGestures(const std::string& id) {
        fs::create_directories(directory.path / "swipe/lexicons");
        std::ofstream(directory.path / "swipe/lexicons/en-us.tsv")
            << "hello\t200\nhelo\t100\nworld\t300\nworllld\t100\n";
        Settings s;
        const bool flick = id == "ja-flick";
        s.active = {flick                   ? "ja-flick-12"
                    : id.starts_with("ja-") ? "ja-jis-full"
                                            : "en-us-full",
                    id, "graphite"};
        s.favorites.push_back({"de", "German", {"international-full", "de-de", "graphite"}});
        s.swipe_typing = true;
        save_settings(directory.path, s);
        Options options;
        options.config_dir = directory.path;
        options.mode = Mode::Vr;
        options.input = InputBackend::Ei;
        options.start_enabled = options.background_chinese = true;
        options.swipe_encoder = [path = path, hold = hold] {
            auto encoder = std::make_unique<FakeEncoder>();
            encoder->path = path;
            encoder->hold = hold;
            encoder->calls = std::make_shared<int>(0);
            return encoder;
        };
        sink.window = 7;
        app = std::make_unique<App>(options, sink);
        app->set_context("test");
        app->tick(monotonic_seconds());
        if (id.starts_with("ja-")) {
            tap(*app, flick ? "mode" : "KanaMode");
        } else if (id.starts_with("zh-")) {
            click(*app, "ime-toggle");
        }
        settle(*app, [&] { return app->swipe_ready(); });
        require(app->swipe_ready(), "English swipe ready");
        *path = path_of(keyboard_for(app->view().layout->id, id), U"helo");
    }
    ~EnglishGestures() { *hold = false; }
    void start() {
        *hold = true;
        swipe(*app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
    }
};
void delayed_swipe_backspace() {
    EnglishGestures f("ja-flick");
    const auto [x, y] = key_point(*f.app, "Backspace");
    f.start();
    // Deliver a press whose initial timestamp is already older than the
    // repeat delay. The swipe is still waiting on its decoder.
    require(f.app->down(0, x, y, monotonic_seconds() - .7), "Backspace waits for Quick English");
    const auto deletions = [&] {
        return std::count_if(f.sink.events.begin(), f.sink.events.end(),
                             [](const auto& e) { return e.first == KEY_BACKSPACE && e.second; });
    };
    *f.hold = false;
    settle(*f.app, [&] { return deletions() >= 5; });
    const auto deleted = monotonic_seconds();
    f.app->tick(deleted + .3);
    require(deletions() == 5, "decoding does not consume the pause after word deletion");
    f.app->tick(deleted + .55);
    require(deletions() == 6, "a continued hold deletes one character after the pause");
    f.app->up(0, x, y);
}
void switching_after_swipe() {
    for (const std::string id : {"en-us", "ja-kana", "ja-romaji", "ja-flick"}) {
        EnglishGestures f(id);
        f.start();
        click(*f.app, "language-cycle");
        require(f.app->selection().language == id && f.sink.text.empty(),
                "cycle waits for released swipe");
        *f.hold = false;
        settle(*f.app, [&] { return f.app->selection().language == "de-de"; });
        require(f.app->selection().language == "de-de" && received(f.sink, 0) == "hello" &&
                    !has_control(f.app->view(), "swipe-candidate-0"),
                "English delivery precedes cycling");
        tap(*f.app, "KeyX");
        require(received(f.sink, 0) == "hellox", "cycling forgets the old word's space");
    }
    for (int gesture : {0, 1, 2}) {
        EnglishGestures f("ja-flick");
        f.start();
        auto [x, y] = key_point(*f.app, "mode");
        f.app->down(0, x, y, monotonic_seconds());
        if (gesture == 1) {
            x -= 120;
            f.app->move(0, x, y);
        }
        f.app->up(0, x, y);
        require(f.app->view().flick_latin, "no page change during decoding");
        if (gesture == 2) {
            ++f.sink.serial;
            f.app->tick(monotonic_seconds());
        }
        *f.hold = false;
        if (gesture == 2) {
            tap(*f.app, "KeyX");
            require(received(f.sink, 0) == "x" && f.app->view().flick_latin,
                    "new target drops both the word and its queued switch");
        } else {
            settle(*f.app, [&] { return !f.app->view().flick_latin; });
            auto v = f.app->view();
            require(!v.flick_latin && v.flick_digits == (gesture == 0) &&
                        received(f.sink, 0) == "hello" && !has_control(v, "swipe-candidate-0"),
                    "single mode tap or left flick survives decoding");
        }
    }
}
void old_flick_page_gestures() {
    for (const std::string key : {"ArrowRight", "Enter", "Backspace", "KeyQ", "ShiftLeft"}) {
        for (bool mode_first : {false, true}) {
            EnglishGestures f("ja-flick");
            auto& app = *f.app;
            const auto [mx, my] = key_point(app, "mode");
            const auto [x, y] = key_point(app, key);
            f.start();
            app.down(1, mx, my, monotonic_seconds());
            app.down(0, x, y, monotonic_seconds());
            if (mode_first) {
                app.up(1, mx, my);
            }
            app.up(0, x, y);
            if (!mode_first) {
                app.up(1, mx, my);
            }
            *f.hold = false;
            settle(app, [&] { return app.view().flick_digits; });
            app.tick(monotonic_seconds() + .70);
            app.tick(monotonic_seconds() + .78);
            require(app.view().flick_digits && !app.pointer_pressed(0) && !app.pointer_pressed(1) &&
                        f.sink.events.empty() && received(f.sink, 0) == "hello",
                    "overlapping a queued mode switch never strands a held key: " + key);
        }
    }
    for (const std::string key : {"ArrowRight", "ArrowDown", "Enter", "KeyQ"}) {
        for (bool left : {false, true}) {
            EnglishGestures f("ja-flick");
            auto& app = *f.app;
            auto center = [&](std::string_view action) {
                auto v = app.view();
                for (const auto& k : v.layout->keys) {
                    if (k.action == action) {
                        const auto r = panel_rect(v, k.bounds);
                        return std::pair{r.x + r.width / 2, r.y + r.height / 2};
                    }
                }
                throw std::runtime_error("missing flick page key");
            };
            auto [mx, my] = center("mode");
            auto [x, y] = center(key);
            f.start();
            app.down(1, mx, my, monotonic_seconds());
            if (left) {
                mx -= 140;
                app.move(1, mx, my);
            }
            app.up(1, mx, my);
            require(app.view().flick_latin, "old page is still visible");
            app.down(0, x, y, monotonic_seconds());
            if (key != "KeyQ") {
                app.up(0, x, y);
            }
            *f.hold = false;
            settle(app, [&] { return !app.view().flick_latin; });
            if (key == "KeyQ") {
                app.up(0, x, y);
            }
            auto v = app.view();
            require(!v.flick_latin && v.flick_digits != left && !app.pointer_pressed(0) &&
                        !app.pointer_pressed(1) && v.preedit.empty() && f.sink.events.empty() &&
                        received(f.sink, 0) == "hello",
                    "old page gestures cannot be remapped or stay held");
            tap(app, "mode");
            require(app.view().flick_latin == left, "a fresh mode key still works on the new page");
        }
    }
}
void canceled_swipe_edits() {
    enum class End { Click, HeldClick, Suspend, Hide, Focus, Handoff };
    for (const std::string id : {"ja-flick", "zh-cn-pinyin", "zh-tw-zhuyin"}) {
        if (id.starts_with("zh-") && !CjkComposer::supported(profiles().languages.at(id).input_method)) {
            continue;
        }
        for (const std::string key : {"Backspace", "Enter", "KeyX"}) {
            for (const auto end :
                 {End::Click, End::HeldClick, End::Suspend, End::Hide, End::Focus, End::Handoff}) {
                EnglishGestures f(id);
                auto& app = *f.app;
                const auto [x, y] = key_point(app, key);
                f.start();
                app.down(0, x, y, monotonic_seconds());
                if (end == End::HeldClick) {
                    app.cancel_pointer(0, true);
                } else {
                    app.up(0, x, y);
                }
                switch (end) {
                case End::Click:
                    app.cancel_pointer(1, true);
                    break;
                case End::HeldClick:
                    break;
                case End::Suspend:
                    app.suspend_input();
                    break;
                case End::Hide:
                    app.set_interaction_active(false);
                    app.set_interaction_active(true);
                    break;
                case End::Focus:
                    ++f.sink.serial;
                    break;
                case End::Handoff:
                    app.cancel_pointer(1, false);
                    break;
                }
                *f.hold = false;
                app.tick(monotonic_seconds());
                if (end == End::Handoff) {
                    settle(app, [&] {
                        return key == "KeyX" ? received(f.sink, 0).ends_with("x")
                                             : !f.sink.events.empty();
                    });
                    require(received(f.sink, 0).starts_with("hello"), "handoff retains the word");
                    if (key == "KeyX") {
                        require(received(f.sink, 0) == "hello x",
                                "handoff preserves the following letter");
                    } else {
                        const auto code = key == "Enter" ? KEY_ENTER : KEY_BACKSPACE;
                        require(std::count(f.sink.events.begin(), f.sink.events.end(),
                                           std::pair{code, 1}) == (key == "Enter" ? 1 : 5),
                                "handoff preserves the original edit");
                    }
                } else {
                    // A new, deliberate tap must be the only output, even if
                    // the stale decoder finishes after this tap.
                    tap(app, "KeyQ");
                    settle(app, [&] { return !f.sink.text.empty(); });
                    require(received(f.sink, 0) == "q" && f.sink.events.empty(),
                            id + " canceled swipe leaves no edit behind: " + key);
                }
                require(!app.pointer_pressed(0), "no stale pointer after a deferred edit");
            }
        }
    }
}
void stale_word_choices() {
    const auto press = [](App& app, const std::string& id) {
        const auto r = control(app.view(), id).bounds;
        const double x = r.x + r.width / 2, y = r.y + r.height / 2;
        app.down(1, x, y, monotonic_seconds());
        return [&, x, y] {
            app.up(1, x, y);
            app.tick(monotonic_seconds());
        };
    };
    for (const bool same : {false, true}) {
        EnglishGestures f("en-us");
        f.sink.ordered_replace = true;
        App& app = *f.app;
        swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 1);
        settle(app, [&] { return has_control(app.view(), "swipe-candidate-1"); });
        auto release = press(app, "swipe-candidate-1");
        if (same) {
            swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
        } else {
            *f.path = path_of(keyboard_for("en-us-full", "en-us"), U"world");
            swipe(app, {"KeyW", "KeyO", "KeyR", "KeyL", "KeyD"}, 2);
        }
        settle(app, [&] { return has_control(app.view(), "swipe-candidate-1"); });
        require(received(f.sink, 0) == (same ? "hello hello" : "hello world"), "second swipe arrived");
        const auto n = f.sink.text.size();
        release();
        require(f.sink.text.size() == n && f.sink.replaced.empty(),
                "old alternative cannot replace later swipe");
        click(app, "swipe-candidate-1");
        require(f.sink.replaced == std::vector<std::size_t>{5}, "fresh alternative still replaces");
    }
    for (const std::string id : {"en-us", "zh-cn-pinyin", "zh-tw-pinyin", "zh-tw-zhuyin"}) {
        if (id != "en-us" && !CjkComposer::supported(profiles().languages.at(id).input_method)) {
            continue;
        }
        EnglishGestures f(id);
        App& app = *f.app;
        type(app, "he");
        settle(app, [&] { return !typing_suggestions(app).empty(); });
        auto unchanged = press(app, "typing-suggestion-0");
        type(app, "l");
        unchanged();
        require(received(f.sink, 0) == "hel", "an unchanged label still belongs to its original prefix");
        auto release = press(app, "typing-suggestion-0");
        if (id != "en-us") {
            click(app, "ime-toggle");
            click(app, "ime-toggle");
        }
        type(app, " wo");
        settle(app, [&] { return !typing_suggestions(app).empty(); });
        require(control(app.view(), "typing-suggestion-0").label == "world",
                "the shared slot changed words");
        release();
        require(received(f.sink, 0) == "hel wo", "stale completion adds no text");
        click(app, "typing-suggestion-0");
        require(received(f.sink, 0) == "hel world ", "fresh completion works once");
    }
}
void quick_english_flow() {
    canceled_swipe_edits();
    old_flick_page_gestures();
    stale_word_choices();
    delayed_swipe_backspace();
    switching_after_swipe();
    {
        TemporaryDirectory directory;
        Settings settings;
        settings.swipe_typing = true;
        TextSink sink;
        sink.window = 7;
        auto app = swipe_app(directory.path, sink, settings);
        held_english_gesture_focus(*app, sink);
        tap(*app, "KeyH");
        require(received(sink, 0) == "h", "a fresh English tap still works");
    }
    for (const std::string language :
         {"zh-cn-pinyin", "zh-tw-pinyin", "zh-tw-zhuyin", "ko-kr", "ja-kana", "ja-romaji", "ja-flick"}) {
        const bool chinese = language.starts_with("zh-");
        const bool pinyin = language.ends_with("-pinyin");
        const bool korean = language == "ko-kr";
        const bool flick = language == "ja-flick";
        if ((chinese || korean) &&
            !CjkComposer::supported(profiles().languages.at(language).input_method)) {
            continue;
        }
        TemporaryDirectory directory;
        fs::create_directories(directory.path / "swipe/lexicons");
        std::ofstream(directory.path / "swipe/lexicons/en-us.tsv") << "hello\t200\nhelo\t100\n";
        std::ofstream(directory.path / "swipe/lexicons/zh-pinyin.tsv") << "nihao\t200\n";
        Settings settings;
        settings.active = {chinese || korean ? "en-us-full"
                           : flick           ? "ja-flick-12"
                                             : "ja-jis-full",
                           language, "graphite"};
        settings.swipe_typing = settings.typing_suggestions = true;
        save_settings(directory.path, settings);
        auto path = std::make_shared<std::vector<int>>();
        auto decoding = std::make_shared<std::atomic<bool>>(false);
        Options options;
        options.config_dir = directory.path;
        options.mode = Mode::Vr;
        options.input = InputBackend::Ei;
        options.start_enabled = options.background_chinese = true;
        options.swipe_encoder = [path, decoding] {
            auto encoder = std::make_unique<FakeEncoder>();
            encoder->path = path;
            encoder->hold = decoding;
            encoder->calls = std::make_shared<int>(0);
            return encoder;
        };
        TextSink sink;
        sink.window = 7;
        {
            App app(options, sink);
            app.set_context("private-receiver");
            app.tick(monotonic_seconds());
            require(app.selection().language == language, language + " profile loads");
            auto toggle = [&] {
                if (chinese) {
                    click(app, "ime-toggle");
                } else {
                    tap(app, korean ? "AltRight" : flick ? "mode" : "KanaMode");
                }
            };
            toggle();
            settle(app, [&] { return app.swipe_ready(); });
            auto button = control(app.view(), "swipe-toggle");
            require(button.enabled && !button.dimmed && button.icon == Icon::Swipe &&
                        app.swipe_ready() && app.selection().language == language,
                    language + " quick English has swipe without an English favorite");
            const auto keyboard = keyboard_for(app.view().layout->id, language);
            *path = path_of(keyboard, U"helo");
            held_english_gesture_focus(app, sink);
            type(app, "hel");
            settle(app, [&] { return !typing_suggestions(app).empty(); });
            require(!typing_suggestions(app).empty() && typing_suggestions(app).front() == "hello",
                    language + " uses English completions");
            click(app, "typing-suggestion-0");
            require(received(sink, 0) == "hello ", language + " completion commits once");
            swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 2);
            settle(app, [&] { return has_control(app.view(), "swipe-candidate-1"); });
            require(received(sink, 0) == "hello hello" && app.view().preedit.empty() &&
                        has_control(app.view(), "swipe-candidate-1"),
                    language + " swipe delivers an English word and alternatives");
            type(app, "x");
            require(received(sink, 0) == "hello hello x", language + " auto-spaces English");
            if (chinese) {
                *decoding = true;
                swipe(app, {"KeyH", "KeyE", "KeyL", "KeyO"}, 3);
                click(app, "ime-toggle");
                const bool kept = app.view().chinese_latin;
                *decoding = false;
                settle(app, [&] { return !app.view().chinese_latin; });
                require(kept && !app.view().chinese_latin && received(sink, 0) == "hello hello x hello",
                        language + " a switch waits for pending English delivery");
            } else {
                toggle();
            }
            if (flick) {
                toggle(); // English -> digits -> kana.
            }
            require(!has_control(app.view(), "swipe-candidate-0") && typing_suggestions(app).empty(),
                    language + " leaving English clears alternatives and completions");
            if (pinyin) {
                settle(app, [&] { return app.swipe_ready(); });
                *path = path_of(keyboard, U"nihao");
                swipe(app, {"KeyN", "KeyI", "KeyH", "KeyA", "KeyO"}, 3);
                settle(app, [&] { return app.view().candidates.has_value(); });
                require(app.view().candidates && app.view().preedit == "ni hao" &&
                            received(sink, 0) == "hello hello x hello",
                        language + " restores Pinyin conversion");
                tap(app, "Escape");
            } else {
                require(!app.swipe_ready(), language + " native mode keeps swipe off");
            }
            toggle();
            settle(app, [&] { return app.swipe_ready(); });
            App::HostHints hints;
            hints.purpose = "password";
            app.set_context("private-field", hints);
            require(!app.swipe_ready() && typing_suggestions(app).empty(),
                    language + " password fields bypass assistance");
            const auto before = sink.text.size();
            type(app, "hel");
            app.tick(monotonic_seconds());
            require(received(sink, before) == "hel" && typing_suggestions(app).empty() &&
                        app.view().preedit.empty(),
                    language + " private taps are literal");
        }
        std::ifstream learned(directory.path / "words/en-us.tsv");
        std::string line;
        require(std::getline(learned, line) && line.starts_with("hello\t") &&
                    !fs::exists(directory.path / "words/zh-pinyin.tsv"),
                language + " learns the accepted word in the English dictionary");
        if (language == "zh-tw-zhuyin") {
            settings.swipe_typing = false;
            save_settings(directory.path, settings);
            App app(options, sink);
            app.set_context("suggestions-only");
            click(app, "ime-toggle");
            type(app, "hel");
            settle(app, [&] { return !typing_suggestions(app).empty(); });
            require(!app.swipe_ready() && !typing_suggestions(app).empty(),
                    "English completions work independently of swipe");
            click(app, "ime-toggle");
            require(typing_suggestions(app).empty(), "leaving English retires outstanding completions");
            app.show_settings();
            scroll_to(app, "swipe-typing");
            require(control(app.view(), "swipe-typing").enabled, "Zhuyin alone permits English swipe");
            scroll_to(app, "typing-suggestions");
            require(control(app.view(), "typing-suggestions").enabled,
                    "Zhuyin alone permits English suggestions");
        }
    }
}
int main(int argc, char** argv) {
    try {
        const std::string mode = argc > 1 ? argv[1] : "--core";
        if (mode == "--quick-english") {
            quick_english_flow();
            return 0;
        }
        if (mode == "--held-space-hint") {
            held_flick_drops_hint_space();
            return 0;
        }
        if (mode == "--typing") {
            typing_completion_focus();
            typing_completion_admission_focus();
            typing_completion_purpose_spacing();
            typing_completion_refusal_does_not_learn();
            learning_waits_for_delivery();
            companion_does_not_learn();
            unobserved_prefix_does_not_learn();
            return typing_flow();
        }
        if (mode == "--model") {
            return model();
        }
        if (mode == "--chinese") {
            chinese_learning_waits_for_delivery();
            chinese_learning_confirmation_order();
            return chinese_flow();
        }
        if (mode == "--casing") {
            turkic_swipe_case();
            return 0;
        }
        composition_keeps_destination();
        keyboard_geometry();
        dvorak_geometry();
        lexicon_paths();
        spanish_article();
        english_case();
        features();
        disabled_by_default();
        languages_popup_marks();
        toolbar_toggle();
        swipes_in_the_editor();
        swiping_over_a_selection();
        swipes_after_listening();
        swipes_wait_for_recognition();
        held_tap_before_dictation_keys();
        editor_in_preview();
        service_reuse();
        encoder_release();
        leave_while_decoding();
        suggestions_clear_the_toolbar();
        long_gestures();
        failed_replacement();
        failure_found_by_click(true, 0);
        failure_found_by_click(false, 0);
        failure_found_by_click(false, 1); // Found by a later delivery check of the click.
        loading_does_not_block();
        app_flow(false);
        app_flow(true);
        auto_space(true);
        auto_space(false);
        backspace_deletes_word(false);
        backspace_deletes_word(true);
        combining_swipe_edits_preserve_prefix();
        ambiguous_backspace_forgets_word_history();
        backspace_deletes_word_in_the_editor();
        backspace_after_a_long_word();
        editor_dead_key_after_a_swipe();
        repeating_key_retires_the_word();
        short_backspace_keeps_the_space();
        held_key_timing();
        repeats_preserve_learning_order();
        rejected_tap_leaves_no_space();
        purpose_change_retires_the_word();
        purpose_changes_and_swipes();
        decoded_word_stays_in_its_window();
        queued_swipe_edits_end_at_cursor_click();
        focus_changes_during_swipe_delivery();
        tab_during_swipe_deletion();
        canceled_swipe_backspace_releases_pointer();
        swipe_backspace_has_one_pause();
        private_field_drops_queued_swipe_edits();
        purpose_change_drops_queued_automatic_spaces();
        held_flick_drops_hint_space();
        typed_spacing_keeps_its_delivery_target();
        terminal_keeps_no_space();
        address_field_word_keeps_its_window();
        refused_space_is_retried(false);
        refused_space_is_retried(true);
        space_needs_room();
        held_pull_after_a_click();
        editor_space_needs_room();
        turkic_swipe_case();
        text_output_capture();
        waiting_message();
        swipes_between_keys();
        swipes_from_key_areas();
        trail_repaint();
        std::cout << "swipe tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

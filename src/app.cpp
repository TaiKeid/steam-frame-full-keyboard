#include "framekeyboard/app.hpp"
#include "framekeyboard/emoji_words.hpp"
#include "framekeyboard/mozc.hpp"
#include "framekeyboard/text_input.hpp"
#include "framekeyboard/updates.hpp"
#include <utility>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <glib.h>
#include <iostream>
#include <linux/input-event-codes.h>
#include <pango/pango.h>
#include <set>
#include <stdexcept>
#include <thread>
#if defined(__GLIBC__)
#include <malloc.h>
#endif
#include <time.h>
#include <tuple>
#include <xkbcommon/xkbcommon-keysyms.h>

namespace framekeyboard {
bool App::updating() const {
    return updates_ && updates_->prepared();
}
volatile std::sig_atomic_t interrupted = 0;
int hosted_handover_fd = -1;
double monotonic_seconds() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
namespace {
// An older tap can finish inside a newer press. Keep the stricter policy
// through delivery and restore the outer press even on an early return.
struct ConversionPrivacy {
    bool& active;
    bool previous;
    ConversionPrivacy(bool& flag, bool restricted)
        : active(flag), previous(std::exchange(flag, flag || restricted)) {}
    ~ConversionPrivacy() { active = previous; }
};
// Messages by key, some compared later with what the status line shows.
constexpr const char* no_reading_status = "status.no-reading";
constexpr const char* editor_full_notice = "dictation.editor-full-typing";
// Refused while Steam's dashboard has the keys and no Focus mode button can
// shake to say so, as with replacement off.
constexpr const char* dashboard_keys_status = "status.dashboard-keys";
// Every message for output stopped because another window took focus starts
// with the same sentence (dictation.window-moved*, dictation.send-stopped-moved*).
// Type as I speak, when another window took focus mid-session (App::direct_destination_).
constexpr const char* window_status = "dictation.window-moved";
// The same, when the stop also dropped keys or text queued after the rest
// (OutputController::discarded), in the queue's own words.
constexpr const char* window_discarded_status = "dictation.window-moved-discarded";
constexpr const char* window_paste_status = "dictation.window-moved-paste";
bool same_keymap(const Language& a, const Language& b) {
    return std::tie(a.rules, a.model, a.keymap, a.variant, a.options) ==
           std::tie(b.rules, b.model, b.keymap, b.variant, b.options);
}
std::unique_ptr<CjkComposer> prepare_cjk(const Language& language, const fs::path& learning_dir,
                                         CjkComposer::ModelCache* cache) {
    if (language.input_method == "korean-2set" || language.input_method.starts_with("chinese-")) {
        const bool phonetic = language.input_method.starts_with("chinese-pinyin-") ||
                              language.input_method == "chinese-zhuyin";
        return std::make_unique<CjkComposer>(language.input_method, learning_dir,
                                             phonetic ? cache : nullptr);
    }
    return {};
}
bool chinese_table(const std::string& method) {
    return method == "chinese-cangjie" || method == "chinese-quick";
}
// The language a newly chosen layout most likely serves: the current one if it
// fits, then a favorite pair, a variant of the same language (ja-flick ->
// ja-romaji, the layout's own one first), the layout's own language, English,
// and finally any that fits.
std::string likely_language(const Profiles& profiles, const std::vector<Favorite>& favorites,
                            const Selection& selection) {
    auto fit = [&](const std::string& language) {
        return profiles.languages.contains(language) &&
               fits(profiles, {selection.layout, language, selection.theme});
    };
    if (fit(selection.language)) {
        return selection.language;
    }
    for (const auto& favorite : favorites) {
        if (favorite.selection.layout == selection.layout && fit(favorite.selection.language)) {
            return favorite.selection.language;
        }
    }
    const auto& layout = profiles.layouts.at(selection.layout);
    auto family = [](const std::string& id) { return id.substr(0, id.find('-')); };
    if (family(layout.language) == family(selection.language) && fit(layout.language)) {
        return layout.language;
    }
    for (const auto& [id, language] : profiles.languages) {
        (void)language;
        if (family(id) == family(selection.language) && fit(id)) {
            return id;
        }
    }
    if (fit(layout.language)) {
        return layout.language;
    }
    if (fit("en-us")) {
        return "en-us";
    }
    for (const auto& [id, language] : profiles.languages) {
        (void)language;
        if (fit(id)) {
            return id;
        }
    }
    return selection.language; // Apply reports the validation error if none fit.
}
// Layout units a press must travel to become a Japanese flick, about a third
// of a key's height. Pull for Shift goes by the key's own height instead.
constexpr double flick_distance = 24;
// Pull for Shift's distances, as Settings' segments name them: fixed ASCII
// IDs, never the locale's number formatting.
std::string key_flick_distance_id(double distance) {
    return distance == .5 ? "0.5" : distance == 1.5 ? "1.5" : distance == 2 ? "2" : "1";
}
double key_flick_distance_value(const std::string& id) {
    return id == "0.5" ? .5 : id == "1.5" ? 1.5 : id == "2" ? 2 : 1;
}
// Marks what the output queues meanwhile as a swiped word or its correction
// so every part of the edit uses the same destination.
struct SwipedOutput {
    SwipedOutput(OutputController& output, OutputFocus target, bool caret_dependent = true)
        : output(output) {
        output.set_swipe_target(target, caret_dependent);
    }
    ~SwipedOutput() { output.set_swipe_target({}); }
    SwipedOutput(const SwipedOutput&) = delete;
    SwipedOutput& operator=(const SwipedOutput&) = delete;
    OutputController& output;
};
struct WordOutput {
    WordOutput(OutputController& output, std::shared_ptr<OutputController::Receipt> receipt)
        : output(output) {
        output.capture_receipt(std::move(receipt));
    }
    ~WordOutput() { output.capture_receipt({}); }
    OutputController& output;
};
// A repeated tap within this time cycles the toggle kana instead of adding one.
constexpr double flick_toggle_seconds = 1.0;
// Live Japanese candidates wait for this long a pause in typing.
// How long ↶ waits for its Backspaces to be acknowledged before giving up.
constexpr double reopen_patience = 3;
// A swipe longer than this many samples (over 30 s of motion) is not a word,
// or its capture is stuck: it ends without typing.
constexpr std::size_t max_swipe_points = 2000;
// Completions of the word being typed, in the toolbar.
constexpr std::size_t typing_suggestion_count = 5; // As many as swipe alternatives.
// A word list unused this long, as while the panel is hidden, goes until
// the next letter typed: 5–11 MB.
constexpr double word_list_idle = 300;
// A message about a moment, as "wait for typing to finish", goes this long
// after it was last shown, once the keyboard's output is out.
constexpr double passing_status_time = 2;
// KeyboardState repeats a held key after half a second; a little before that,
// the word being typed counts as lost.
constexpr double key_repeats_after = .45;
// Japanese conversions committed before, offered back while their start is typed.
constexpr std::size_t learned_completions = 4;
bool same_pair(const Selection& a, const Selection& b) {
    return a.layout == b.layout && a.language == b.language;
}
std::string language_short_name(const Language& language) {
    if (!language.short_name.empty()) {
        return language.short_name;
    }
    // Locale preserves distinctions such as US/UK English and Chinese script.
    auto name = language.locale.empty() ? language.id : language.locale;
    std::replace(name.begin(), name.end(), '_', '-');
    std::transform(name.begin(), name.end(), name.begin(),
                   [](unsigned char c) { return g_ascii_toupper(c); });
    return name;
}
} // namespace
namespace {
// A listed phrase's usual conversions, the user's own most frequent
// choice for the reading first, the usual one next.
std::vector<std::string> preferred_phrases(const JapaneseWords& preferred, const NextWords& choices,
                                           bool learning, const std::string& reading) {
    auto phrases = preferred.exact(reading, 1);
    if (!phrases.empty() && learning) {
        for (auto& chosen : choices.after(reading, 1)) {
            if (chosen != phrases.front()) {
                phrases.insert(phrases.begin(), std::move(chosen));
            }
        }
    }
    return phrases;
}
// Mozc converts where it is installed, Anthy otherwise and meanwhile.
JapaneseComposer::Factory japanese_factory(const Options& options) {
    if (options.japanese_converter) {
        return options.japanese_converter;
    }
    if (options.mozc_server.empty()) {
        return {};
    }
    return [patience = options.mozc_patience] { return mozc_converter(anthy_converter, patience); };
}
// The toolbar's icon buttons, whose labels show in a tooltip while a laser
// is on them. Buttons with words, such as the language's, need none.
bool toolbar_icon_button(const Control& control) {
    static const std::set<std::string, std::less<>> ids{
        "settings",    "apply",     "reload",       "recenter",      "pin",
        "passthrough", "keep-open", "swipe-toggle", "sounds-toggle", "key-flicks-toggle",
        "bar-toggle",  "close",     "quit"};
    return control.icon != Icon::None && ids.contains(control.id);
}
// The Debug card and what it switches on: only in debug builds, and there
// only with Options::debug. Release builds leave its code out.
bool debug_card([[maybe_unused]] const Options& options) {
#ifdef FRAMEKEYBOARD_DEBUG_MODE
    return options.debug;
#else
    return false;
#endif
}
} // namespace
App::App(const Options& options, KeySink& sink, SettingsWriter::Write write_preferences,
         Updates* updates, SettingsWriter::Write reconcile_preferences)
    : updates_(updates), options_(options),
      profiles_(load_profiles(options.data_dir, options.config_dir)),
      settings_writer_(options.config_dir, std::move(write_preferences),
                       std::move(reconcile_preferences)),
      japanese_worker_(japanese_factory(options)), output_(sink),
      text_output_(options.text_output ? options.text_output : &output_), keyboard_(output_) {
    // The worker converts, with the converter japanese_factory() makes.
    composition_.defer_conversion();
    if (!owns_anthy()) {
        // A preview paints once, with no tick to take an answer: it waits
        // for its sample's conversion. Previews never run in VR.
        options_.wait_for_japanese = true;
    }
    mozc_server_ = options.mozc_server;
    std::vector<std::string> settings_errors;
    settings_ = load_settings(options.config_dir, settings_errors);
    models_dir_ = options.models_dir;
    if (models_dir_.empty()) {
        const char* data = std::getenv("XDG_DATA_HOME");
        const char* home = std::getenv("HOME");
        models_dir_ = (data && *data ? fs::path(data) : fs::path(home ? home : "") / ".local/share") /
                      "framekeyboard/models";
    }
    // The theme picker's previews; with no cache folder known they are drawn
    // each time instead of saved.
    // A relative XDG_CACHE_HOME is ignored, as the XDG spec asks.
    auto previews = options.theme_previews_dir;
    if (previews.empty()) {
        const char* cache = std::getenv("XDG_CACHE_HOME");
        const char* home = std::getenv("HOME");
        if (cache && *cache == '/') {
            previews = fs::path(cache) / "framekeyboard/theme-previews";
        } else if (home && *home) {
            previews = fs::path(home) / ".cache/framekeyboard/theme-previews";
        }
    }
    theme_store_.set_directory(previews);
    // Names found before (R362): an unreadable or invalid record is none,
    // written anew at the next name found.
    if (!options.app_name_record.empty()) {
        std::ifstream file(options.app_name_record, std::ios::binary);
        std::string text(app_name_record_bytes + 1, '\0');
        file.read(text.data(), static_cast<std::streamsize>(text.size()));
        text.resize(static_cast<std::size_t>(std::max<std::streamsize>(file.gcount(), 0)));
        name_record_ = parse_app_name_record(text);
    }
    profiles_.errors.insert(profiles_.errors.end(), settings_errors.begin(), settings_errors.end());
    // Cangjie's and Quick's character order; before any composer loads a table.
    set_character_ranks(data_resource(options.data_dir, "chinese/char-ranks.txt"));
    localization_.load(options.data_dir, options.config_dir);
    profiles_.errors.insert(profiles_.errors.end(), localization_.errors().begin(),
                            localization_.errors().end());
    localization_.choose(options.system_language ? options.system_language() : SystemLanguage{});
    interface_shown_ = localization_.tag();
    persisted_active_ = settings_.active;
    load_startup_keyboard();
    select_field_composer();
    keyboard_.set_num(settings_.num_lock);
    // Asked when a key uses a held or locked right Alt, so it follows the
    // typing language as it changes: AltGr goes down with each key.
    keyboard_.set_altgr([this] { return keymap_ && keymap_->altgr(); });
    // Under a shell the shell decides when the panel shows.
    passthrough_ = settings_.passthrough && !hosted();
    pending_ = default_;
    rebuild_cycle_entries();
    pending_favorites_ = settings_.favorites;
    remember_languages();
    pending_hide_numpad_ = settings_.hide_numpad;
    pending_background_surface_ = settings_.background_surface;
    pending_hover_fade_ = settings_.hover_fade;
    pending_curved_keyboard_ = settings_.curved_keyboard;
    pending_haptic_sounds_ = settings_.haptic_sounds;
    pending_haptic_effect_ = settings_.haptic_effect;
    pending_haptic_volume_ = settings_.haptic_volume;
    pending_use_drag_to_move_ = settings_.use_drag_to_move;
    pending_auto_leveling_ = settings_.auto_leveling;
    pending_vibration_ = settings_.vibration;
    pending_replace_native_keyboard_ = settings_.replace_native_keyboard;
    pending_start_with_steamos_ = settings_.start_with_steamos;
    pending_streaming_support_ = settings_.streaming_support && settings_.replace_native_keyboard;
    streaming_touched_ = false;
    pending_remember_last_language_ = settings_.remember_last_language;
    pending_swipe_typing_ = settings_.swipe_typing;
    pending_typing_suggestions_ = settings_.typing_suggestions;
    pending_key_flicks_ = settings_.key_flicks;
    pending_key_flick_distance_ = settings_.key_flick_distance;
    pending_swipe_auto_space_ = settings_.swipe_auto_space;
    pending_swipe_backspace_word_ = settings_.swipe_backspace_word;
    pending_emoji_close_on_select_ = settings_.emoji_close_on_select;
    pending_flick_only_ = settings_.flick_only;
    pending_flick_katakana_ = settings_.flick_katakana;
    pending_extended_key_collision_ = settings_.extended_key_collision;
    pending_shortcuts_ = settings_.shortcuts;
    pending_hide_empty_profiles_ = settings_.hide_empty_profiles;
    pending_debug_mark_anthy_ = debug_mark_anthy_;
    pending_debug_key_outlines_ = debug_key_outlines_;
    pending_debug_interface_language_ = debug_interface_language_;
    // Emoji from the system's IBus dictionary, as phones offer them (ねこ → 🐈).
    composition_.set_emoji([](const std::vector<std::string>& words) { return emoji_for(words, 4); });
    japanese_words_ = JapaneseWords(data_resource(options_.data_dir, "japanese/words.tsv"));
    composition_.set_words(&japanese_words_);
    japanese_kaomoji_ = JapaneseWords(data_resource(options_.data_dir, "japanese/kaomoji.tsv"));
    composition_.set_kaomoji(&japanese_kaomoji_);
    japanese_preferred_ = JapaneseWords(data_resource(options_.data_dir, "japanese/preferred.tsv"));
    composition_.set_phrases(&japanese_preferred_);
    // In a sentence a listed word follows the user's latest pick for it, as
    // on a phone; typed on its own, their most frequent one, below.
    composition_.set_word_pick([this](const std::string& reading) {
        return learning_allowed() ? japanese_choices_.latest(reading) : std::string{};
    });
    composition_.set_preferred([this](const std::string& reading) {
        return preferred_phrases(japanese_preferred_, japanese_choices_, learning_allowed(), reading);
    });
    composition_.set_learned([this](const std::string& reading) {
        return learning_allowed() ? japanese_completions_.beginning(reading, learned_completions)
                                  : std::vector<std::string>{};
    });
    if (owns_anthy()) {
        configure_anthy({true, anthy_home()});
        // Next words are learning too: only the keyboard that types keeps them.
        if (!options_.config_dir.empty()) {
            // Our own learning starts from what the stock keyboard learned.
            import_stock_learning(options_.config_dir / "japanese-learning-imported");
            next_words_ = NextWords(options_.config_dir / "japanese-next-words.tsv");
            japanese_choices_ = NextWords(options_.config_dir / "japanese-choices.tsv");
            japanese_completions_ = NextWords(options_.config_dir / "japanese-completions.tsv");
        }
    } else if (!anthy_configured()) {
        // An image export on its own still keeps Anthy's lock file in its
        // profile; one beside a running keyboard leaves that keyboard's be.
        configure_anthy({false, anthy_home()});
    }
    sync_mozc();
    sync_chinese();
    pending_focus_tooltip_ = settings_.focus_tooltip;
    pending_desktop_unicode_paste_ = settings_.desktop_unicode_paste;
    pending_dictation_send_gap_ = dictation_gap();
    pending_dictation_send_paste_ = settings_.dictation_send_paste;
    pending_dictation_direct_ = settings_.dictation_direct;
    pending_dictation_ = settings_.dictation;
    pending_dictation_server_ = settings_.dictation_server;
    pending_dictation_fallback_ = settings_.dictation_fallback;
    pending_dictation_device_model_ = settings_.dictation_device_model;
    emoji_preferences_ = emoji_saved_ = load_emoji_preferences(options_.config_dir / "emoji.json");
    load_shortcuts();
    configure_bar();
    prepare_swipe();
    update_settings_ui();
    route_desktop_text();
    status_ = startup_warning();
    if (status_.empty() && !profiles_.errors.empty()) {
        status_ = profiles_.errors.front();
    }
    if (const auto target = profiles_.languages.find(options_.target_language);
        target != profiles_.languages.end()) {
        target_language_ = target->second;
    }
    // A saved language mismatch must leave Settings reachable, not abort launch.
    refresh_typing();
    // Refresh owned units after an update without requiring Apply or Reload.
    // Invalid settings must not remove an existing startup configuration.
    if (options.mode == Mode::Vr && settings_errors.empty()) {
        settings_writer_.reconcile(settings_);
    }
}
App::~App() {
    observe_japanese_learning();
    observe_chinese_learning();
    // Engine work ends first, before the lists and callbacks it reads go
    // with App: learning still waiting runs, the converter and its Mozc
    // session go, then Mozc stops, all on the worker.
    // Without Mozc started, nothing starts the worker's thread only to end.
    if (owns_anthy() && !mozc_server_.empty() && mozc_wanted_.value_or(false)) {
        japanese_worker_.finish([] { stop_mozc(); });
    } else {
        japanese_worker_.finish();
    }
    save_emoji();   // Reports failure only in a status nobody will see; never throws.
    save_chinese(); // The engines would also save as they go.
    next_words_.save();
    for (auto& [lexicon, learned] : learned_words_) {
        learned.save();
    }
    japanese_choices_.save();
    japanese_completions_.save();
}
namespace {
std::string marked_syllable(std::string syllable, int tone) {
    // Pinyin marks a or e first, the o of ou, then the final vowel (iu, ui).
    static constexpr std::string_view vowels = "aeiouv";
    static constexpr const char* marks[][5] = {{"ā", "á", "ǎ", "à", "a"}, {"ē", "é", "ě", "è", "e"},
                                               {"ī", "í", "ǐ", "ì", "i"}, {"ō", "ó", "ǒ", "ò", "o"},
                                               {"ū", "ú", "ǔ", "ù", "u"}, {"ǖ", "ǘ", "ǚ", "ǜ", "ü"}};
    auto pos = syllable.find_first_of("ae");
    if (pos == syllable.npos) {
        pos = syllable.find("ou");
    }
    if (pos == syllable.npos) {
        pos = syllable.find_last_of(vowels);
    }
    if (pos != syllable.npos) {
        syllable.replace(pos, 1, marks[vowels.find(syllable[pos])][tone - 1]);
    }
    if (auto v = syllable.find('v'); v != syllable.npos) {
        syllable.replace(v, 1, "ü");
    }
    return syllable;
}
} // namespace
std::vector<Control> App::controls() const {
    std::vector<Control> result;
    auto add = [&](ControlAction action, Control control) {
        control.action = std::move(action);
        result.push_back(std::move(control));
    };
    PanelView geometry;
    geometry.layout = &shown_layout();
    geometry.theme = &shown_theme();
    geometry.language = &profiles_.languages.at(settings_.active.language);
    geometry.hide_numpad = numpad_hidden();
    geometry.settings = settings_open_;
    geometry.ime_band = ime_band_shown();
    geometry.ime_room = ime_room_kept();
    geometry.reading_room = reading_room();
    geometry.ime_more = band_more();
    // The mic key shows as in geometry(): a hidden one could narrow the case
    // the toolbar is laid out in, but not the one drawn.
    geometry.dictation_available = dictation_available();
    if (download_) {
        geometry.dictation_download = model_download_share();
    }
    if (dictation_open_) {
        // Its keys set the case, as in geometry(): a layout without
        // function keys grows taller there, and its case narrower.
        geometry.layout = &dictation_layout_.layout;
        geometry.dictation.emplace();
    }
    if (emoji_open_) {
        geometry.layout = &emoji_layout_.layout; // Taller over the Japanese band.
        geometry.emoji.emplace().width = emoji_width_;
    }
    const auto body = panel_case_bounds(geometry);
    auto append_move_handle = [&] {
        if (!settings_.pinned && (pc_desktop() || !settings_.use_drag_to_move) && !locked_move() &&
            !forwarded()) {
            add({ControlKind::MoveHandle},
                {"move-handle",
                 tr("tooltip.move-handle"),
                 {body.x + body.width / 2 - 220, body.y + body.height + 12, 440, 60},
                 dragging_ && !resizing_,
                 Icon::None,
                 ControlStyle::MoveHandle});
        }
    };
    if (settings_open_) {
        add({ControlKind::Settings},
            {"settings", tr("tooltip.settings-back"), {18, 12, 60, 42}, false, Icon::Back});
        add({ControlKind::Apply}, {"apply", tr("tooltip.apply"), {88, 12, 60, 42}, false, Icon::Apply});
        result.back().enabled = !download_ || !pending_model_needs_download();
        add({ControlKind::Reload},
            {"reload", tr("tooltip.reload"), {158, 12, 60, 42}, false, Icon::Reload});
        if (!pc_desktop()) {
            add({ControlKind::Updates},
                {"updates", tr(updates_ ? updates_->label() : ui("update.check")), {550, 12, 500, 42}});
        }
        if (replace_native_keyboard() && native_session_) {
            add({ControlKind::NativeFallback},
                {"native-fallback", tr("button.native-fallback"), {250, 12, 245, 42}});
        }
        if (resident_replacement()) {
            // Where × is on the keyboard; its name shows as a tooltip.
            add({ControlKind::Quit},
                {"quit", tr("button.quit"), {body.x + body.width - 78, 12, 60, 42}, false, Icon::Quit});
        }
        append_move_handle();
        append_confirmation_controls(result);
        if (address_) {
            // The popup's geometry: a raised panel over the cards, the field, a
            // hint line, recent servers and a 12-column key grid.
            const Rect panel = address_popup_bounds;
            add({ControlKind::AddressKey, 0, "esc"}, {"address-close",
                                                      tr("dictation.server.close"),
                                                      {panel.x + panel.width - 78, panel.y + 14, 60, 42},
                                                      false,
                                                      Icon::Close});
            double x = panel.x + 30;
            const auto& recent = settings_.dictation_recent_servers;
            for (std::size_t i = 0; i < recent.size(); ++i) {
                // Keep long URLs selectable without crowding out the whole row.
                const auto& address = recent[i];
                const auto label = address.size() <= 48 ? address
                                                        : address.substr(0, 32) + "…" +
                                                              address.substr(address.size() - 15);
                const double width =
                    32 + 11.5 * static_cast<double>(std::min<std::size_t>(48, address.size()));
                if (x + width > panel.x + panel.width - 30) {
                    break;
                }
                add({ControlKind::AddressRecent, 0, address},
                    {"address-recent-" + std::to_string(i), label, {x, panel.y + 172, width, 40}});
                x += width + 10;
            }
            add({ControlKind::AddressKey, 0, "clear"},
                {"address-clear",
                 tr("dictation.server.clear"),
                 {panel.x + panel.width - 92, panel.y + 74, 56, 52},
                 false,
                 Icon::ClearText});
            result.back().enabled = !address_->text.empty();
            static const std::vector<std::vector<std::string>> rows{
                {"esc", "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "backspace"},
                {"q", "w", "e", "r", "t", "y", "u", "i", "o", "p", "-", "."},
                {"a", "s", "d", "f", "g", "h", "j", "k", "l", ":", "[", "]"},
                {"z", "x", "c", "v", "b", "n", "m", "/", "left", "right", "enter"}};
            constexpr double key = 70, height = 56, gap = 8;
            for (std::size_t r = 0; r < rows.size(); ++r) {
                double left = panel.x + (panel.width - (12 * (key + gap) - gap)) / 2;
                const double top = panel.y + 230 + static_cast<double>(r) * (height + gap);
                for (const auto& value : rows[r]) {
                    const double width = value == "enter" ? 2 * key + gap : key;
                    Control control{"address-key-" + value,
                                    value == "esc"     ? "Esc"
                                    : value == "left"  ? "←"
                                    : value == "right" ? "→"
                                    : value == "enter" ? "Enter"
                                                       : value,
                                    {left, top, width, height}};
                    if (value == "backspace") {
                        control.label = "Backspace";
                        control.icon = Icon::Backspace;
                    }
                    add({ControlKind::AddressKey, 0, value}, control);
                    left += width + gap;
                }
            }
        }
        return result;
    }
    // The shortcut editor's screen in place of the toolbar and keys; or,
    // while one of its fields is typed or keys are recorded, a strip.
    if (editor_screen()) {
        const double width = editor_width(geometry);
        append_editor_controls(result, {(panel_width - width) / 2, body.y, width, body.height});
        append_move_handle();
        return result;
    }
    if (field_) {
        append_field_controls(result, body);
        append_move_handle();
        return result;
    }
    // One row: Settings, Recenter, Pin, passthrough, Keep open, swipe, sounds,
    // language. Compact: Settings, Recenter, Pin, language, with the rest below.
    const bool compact = compact_toolbar(geometry);
    const double x = body.x + 18;
    // A composing layout's reading line takes the second row's place, its
    // switches at the line's left, in every view of the layout.
    auto slot = [&](int row_one, int compact_column, int compact_row) {
        return compact ? std::pair{x + compact_column * 70.0, compact_row ? second_row_top : 12.0}
                       : std::pair{x + row_one * 70.0, 12.0};
    };
    auto button = [&](int row_one, int compact_column, int compact_row, double width = 60) {
        const auto [left, top] = slot(row_one, compact_column, compact_row);
        return Rect{left, top, width, 42};
    };
    // A shell may hide chrome; the Settings view stays reachable through it.
    if (host_.chrome.settings) {
        add({ControlKind::Settings},
            {"settings", tr("tooltip.settings"), button(0, 0, 0), false, Icon::Settings});
        // Listening goes on under Settings; it waits only while Send runs.
        result.back().enabled = !(dictation_open_ && (sending_ || send_wait_since_));
        // A shell decides about updates itself.
        result.back().badge = updates_ && updates_->offered() && !hosted();
    }
    // The language button waits while dictation listens and until every phrase
    // is recognized and typed: their joining and context follow the language.
    const bool listening = capturing_ || send_wait_since_ || phrases_pending() || direct_pending();
    add({ControlKind::Recenter},
        {"recenter", tr("tooltip.recenter"), button(1, 1, 0), false, Icon::Recenter});
    add({ControlKind::Pin}, {"pin", tr(settings_.pinned ? "tooltip.unpin" : "tooltip.pin"),
                             button(2, 2, 0), false, settings_.pinned ? Icon::PinOn : Icon::PinOff});
    // Under a shell the shell decides when the panel shows.
    if (!hosted()) {
        add({ControlKind::Passthrough},
            {"passthrough", tr(passthrough() ? "tooltip.close-with-dashboard" : "tooltip.stay-open"),
             // Like Pin, only its icon shows the state.
             button(3, 0, 1), false, passthrough() ? Icon::PassthroughOn : Icon::PassthroughOff});
    }
    // Without replacement no request closes the panel, so the button would do nothing.
    const bool keep_button = focus_mode_button();
    if (keep_button) {
        add({ControlKind::KeepOpen},
            {"keep-open", tr(settings_.keep_open ? "tooltip.focus-mode-leave" : "tooltip.focus-mode"),
             button(4, 1, 1), false, settings_.keep_open ? Icon::KeepOpenOn : Icon::KeepOpenOff});
        result.back().warning = settings_.keep_open && hidden_focus_;
    }
    int next_slot = keep_button ? 5 : 4, next_column = keep_button ? 2 : 1;
    // Swipe typing in Settings decides whether the button exists; the button is
    // a switch of its own within that. With no language that can swipe it only
    // shakes, a flick layout never swipes at all, and a language that can't
    // dims it while it still works for those that can. The editor takes no
    // swipes while it can't be typed in; Type as I speak's keyboard still does.
    if (settings_.swipe_typing) {
        const bool here = swipe_known(word_language());
        const bool flick = !profiles_.languages.at(settings_.active.language).flick.empty();
        const bool blocked = (flick && (!quick_english() || !composition_.empty())) ||
                             (dictation_open_ && (listening || sending_ || reveal_));
        const bool on = settings_.swipe_switch && !blocked && (swipe_in_cycle_ || here);
        // A password or PIN field takes no swipes, and suggests nothing: the
        // button says why with a lock, and its press only shakes it.
        const bool locked = hint_private() && !blocked;
        add({ControlKind::SwipeToggle}, {"swipe-toggle",
                                         tr(locked ? "tooltip.swipe-password"
                                            : on   ? "tooltip.swipe-off"
                                                   : "tooltip.swipe-on"),
                                         button(next_slot++, next_column++, 1), false,
                                         locked ? Icon::Lock
                                         : on   ? Icon::Swipe
                                                : Icon::SwipeOff});
        result.back().enabled = !blocked;
        result.back().dimmed = !here && !locked;
    }
    // A switch of its own too, with nothing to do while Settings has sounds off.
    // The second row of a compact toolbar holds three: a fourth would sit on the
    // dictation editor, so it joins the first, still before the language.
    // So does the key flicks' switch after it.
    int top_column = 3; // The first row's next place, before the language.
    const bool sounds_button = settings_.haptic_sounds != "off";
    if (sounds_button) {
        const bool on = settings_.haptic_sounds_switch && !capturing_;
        const bool on_top = compact && next_column == 3;
        add({ControlKind::SoundsToggle},
            {"sounds-toggle", tr(on ? "tooltip.sounds-off" : "tooltip.sounds-on"),
             on_top ? button(0, top_column++, 0) : button(next_slot, next_column++, 1), false,
             on ? Icon::HapticSound : Icon::HapticSoundOff});
        ++next_slot;
        // Waits with the language button. Crossed only while the microphone
        // keeps keys silent, whatever the switch says.
        result.back().enabled = !listening;
    }
    if (settings_.key_flicks) {
        const bool on = settings_.key_flicks_switch;
        const bool on_top = compact && next_column == 3;
        add({ControlKind::KeyFlicksToggle},
            {"key-flicks-toggle", tr(on ? "tooltip.key-flicks-off" : "tooltip.key-flicks-on"),
             on_top ? button(0, top_column++, 0) : button(next_slot, next_column++, 1), false,
             on ? Icon::KeyFlick : Icon::KeyFlickOff});
        ++next_slot;
    }
    // The shortcut bar's switch (docs/shortcut-bar-design.md, Toolbar
    // button), after Pull for Shift: the fourth of a compact second row,
    // which dictation's editor needs, so it hides there with the bar.
    if (shortcuts_enabled() && !dictation_open_) {
        const bool on = profile_choice_.button_on();
        add({ControlKind::ShortcutsToggle},
            {"bar-toggle", tr(on ? "tooltip.shortcuts-hide" : "tooltip.shortcuts-show"),
             compact ? button(next_slot, next_column++, 1) : button(next_slot, 0, 0), false,
             on ? Icon::ShortcutBar : Icon::ShortcutBarOff});
        ++next_slot;
    }
    if (cycle_entries_.size() > 1 && host_.chrome.favorites) {
        add({ControlKind::LanguageCycle},
            {"language-cycle", language_short_name(profiles_.languages.at(settings_.active.language)),
             button(next_slot, top_column, 0, 100)});
        // The picker belongs to the language it was opened from.
        result.back().enabled = !emoji_open_ && !listening;
    }
    // Where the first row's fixed buttons end; suggestions start after it.
    double toolbar_end = x;
    for (const auto& control : result) {
        if (control.bounds.y == 12) {
            toolbar_end = std::max(toolbar_end, control.bounds.x + control.bounds.width);
        }
    }
    if (cjk_ && cjk_->chinese() && !emoji_open_) {
        add({ControlKind::ImeToggle},
            {"ime-toggle", cjk_latin_ ? "英 / 中" : "中 / 英", {toolbar_end + 10, 12, 90, 42}});
        result.back().enabled = !listening;
        toolbar_end += 100;
    }
    if (host_.chrome.close) {
        add({ControlKind::Close}, {"close",
                                   tr(resident_replacement() ? "tooltip.hide" : "tooltip.close"),
                                   {body.x + body.width - 78, 12, 60, 42},
                                   false,
                                   Icon::Close});
    }
    if (sink_on()) {
        // While a shell receives the typing, the user can take it back here.
        add({ControlKind::SinkOff},
            {"sink-off", tr("button.sink-off"), {body.x + body.width - 288, 12, 200, 42}});
    }
    if (dictation_open_ && confirm_discard_ && !settings_open_) {
        // The answers sit at the right of the band the question shows in.
        const auto editor = panel_rect(geometry, dictation_layout_.editor);
        const double y = editor.y + editor.height - dictation_notice_height + 5;
        const double right = editor.x + editor.width - 12;
        add({ControlKind::DictationKeep},
            {"dictation-keep", tr("button.dictation-keep"), {right - 110, y, 110, 36}});
        add({ControlKind::DictationDiscard},
            {"dictation-discard", tr("button.dictation-discard"), {right - 230, y, 110, 36}});
    }
    const auto ime_start = result.size();
    // Full layouts type kana only, as Japanese keyboards do; English has its
    // own layouts, and a JIS keyboard's 半/全 and かな keys still switch. A
    // flick layout without 「あA1」 switches here.
    if (japanese() && !emoji_open_ && !has_mode_key() &&
        profiles_.languages.at(settings_.active.language).input_method == "japanese-flick") {
        add({ControlKind::ImeToggle},
            {"ime-toggle", japanese_latin_ ? "A / あ" : "あ / A", {680, 12, 115, 42}});
    }
    // A / あ is placed on the full panel; the toolbar keeps its button sizes
    // when the numpad is hidden, and A / あ keeps its own on the narrower
    // flick case.
    const double scale = body.width / panel_width;
    for (std::size_t i = ime_start; i < result.size(); ++i) {
        result[i].bounds.x = body.x + result[i].bounds.x * scale;
    }
    // ∨ shows while the candidates have more than their row shows.
    if (geometry.ime_more && !settings_open_ && candidates_.shown() && candidate_more_) {
        add({ControlKind::CandidateList},
            {"ime-more", tr(candidate_list_ ? "tooltip.candidates-close" : "tooltip.candidates-more"),
             *candidate_more_, false, candidate_list_ ? Icon::ChevronUp : Icon::ChevronDown});
        if (candidate_list_ && candidate_tone_area_ && candidate_tone_.mask) {
            const auto& r = *candidate_tone_area_;
            const double pitch = (r.width + CandidateStrip::chip_spacing) / 6;
            for (int tone = 1; tone <= 5; ++tone) {
                add({ControlKind::PinyinTone, tone},
                    {"pinyin-tone-" + std::to_string(tone),
                     std::to_string(tone) + " " + marked_syllable(candidate_tone_.syllable, tone),
                     {r.x + (tone - 1) * pitch, r.y, pitch - CandidateStrip::chip_spacing, r.height},
                     candidate_tone_.selected == tone});
                result.back().enabled = (candidate_tone_.mask & (1u << tone)) != 0;
            }
            add({ControlKind::PinyinTone, 0},
                {"pinyin-tone-reset",
                 tr("button.cancel"),
                 {r.x + 5 * pitch, r.y, pitch - CandidateStrip::chip_spacing, r.height},
                 false,
                 Icon::Reset});
            result.back().enabled = candidate_tone_.selected != 0;
        }
    }
    // Swipe suggestions scale the same way, but never start before the end of
    // the first toolbar row or reach the close button; many share the room.
    // In dictation mode the counter sits left of the close button, and while a
    // shell takes the typing, its Stop button.
    const double chips_end =
        body.x + body.width - 78 - 10 - std::max(dictation_open_ ? 156 : 0, sink_on() ? 210 : 0);
    if (!swipe_candidates_.empty()) {
        const double start = std::max(body.x + 610 * scale, toolbar_end + 10);
        const double end = chips_end;
        const double pitch = std::min(180 * scale, (end - start + 10 * scale) /
                                                       static_cast<double>(swipe_candidates_.size()));
        for (std::size_t i = 0; i < swipe_candidates_.size(); ++i) {
            add({ControlKind::SwipeCandidate, static_cast<int>(i)},
                {"swipe-candidate-" + std::to_string(i),
                 swipe_candidates_[i],
                 {start + static_cast<double>(i) * pitch, 12, pitch - 10 * scale, 42},
                 static_cast<int>(i) == swipe_selected_});
        }
    } else if (!typing_suggestions_.empty() && suggesting()) {
        // Completions take the same places; none is chosen until picked.
        // They wait out the emoji picker, the editor and Settings.
        const double start = std::max(body.x + 610 * scale, toolbar_end + 10);
        const double end = chips_end;
        const double pitch = std::min(180 * scale, (end - start + 10 * scale) /
                                                       static_cast<double>(typing_suggestions_.size()));
        for (std::size_t i = 0; i < typing_suggestions_.size(); ++i) {
            add({ControlKind::TypingSuggestion, static_cast<int>(i)},
                {"typing-suggestion-" + std::to_string(i),
                 typing_suggestions_[i],
                 {start + static_cast<double>(i) * pitch, 12, pitch - 10 * scale, 42}});
        }
    }
    append_move_handle();

    return result;
}
void App::refresh_runners() {
    // Probe on settings/capture transitions, not in the per-frame mic check.
    runners_ = options_.dictation_helper.empty() ? Dictation::runners() : Dictation::Runners{true, true};
}

void App::update_settings_ui() {
    refresh_runners();
    auto field = [](ControlKind kind, SettingField value) {
        value.action.kind = kind;
        return value;
    };
    auto choices = [](const auto& profiles) {
        std::vector<SettingChoice> result;
        for (const auto& [id, profile] : profiles) {
            result.push_back({id, profile.name});
        }
        return result;
    };
    // Labels have no trailing colon: every row reads label left, control right.
    auto dropdown = [](std::string id, std::string label, std::string value,
                       std::vector<SettingChoice> list) {
        return SettingField{std::move(id), std::move(label), std::move(value), ControlStyle::Dropdown,
                            false,         std::move(list)};
    };
    // Theme's row: looks like a dropdown, opens the picker (open_themes).
    auto picker = [&](std::string id, std::string label, std::string value,
                      std::vector<SettingChoice> list) {
        auto result = dropdown(std::move(id), std::move(label), std::move(value), std::move(list));
        result.pops = true;
        return result;
    };
    auto checkbox = [](std::string id, std::string label, bool checked, bool enabled = true,
                       std::string note = {}) {
        return SettingField{
            std::move(id),  std::move(label), "", ControlStyle::Checkbox, checked, {}, enabled, {},
            std::move(note)};
    };
    const bool swipe = pending_can_swipe();
    const bool suggest = pending_can_suggest();
    // Languages the pending layout cannot type stay listed but dimmed.
    auto language_choices = choices(profiles_.languages);
    for (auto& choice : language_choices) {
        choice.name = profiles_.languages.at(choice.id).native_name;
        choice.enabled = fits(profiles_, {pending_.layout, choice.id, pending_.theme});
    }
    // Send types one character at a time, slower keeping the order under
    // load, or pastes through the clipboard.
    std::vector<SettingChoice> send_choices;
    if (pc_desktop()) {
        send_choices.push_back({"0", tr("setting.send-gap.fast")});
    }
    for (const long long gap : {10, 20, 30, 40}) {
        send_choices.push_back(
            {std::to_string(gap),
             tr(!pc_desktop() && gap == 20 ? "setting.send-gap.type-default" : "setting.send-gap.type",
                {{"ms", gap}})});
    }
    const bool portal = options_.input == InputBackend::DesktopPortal;
    if (!portal) {
        send_choices.push_back({"paste", tr("setting.send-gap.paste")});
    }
    auto send_gap =
        field(ControlKind::ChooseSendGap, dropdown("send-gap", tr("setting.send-gap"),
                                                   pending_dictation_send_paste_ && !portal
                                                       ? "paste"
                                                       : std::to_string(pending_dictation_send_gap_),
                                                   std::move(send_choices)));
    // Dictation (docs/dictation.md, Settings): the mode, the user's own
    // server, a connection check and how Send delivers.
    auto server =
        field(ControlKind::DictationServer,
              SettingField{"dictation-server", tr("setting.dictation-server"),
                           pending_dictation_server_.empty() ? tr("setting.dictation-server.not-set")
                                                             : pending_dictation_server_,
                           ControlStyle::TextField});
    auto test = field(ControlKind::DictationTest,
                      SettingField{"dictation-test", tr("setting.dictation-test"),
                                   tr("button.dictation-test"), ControlStyle::Button});
    const auto& address = pending_dictation_server_;
    // A successful card Test can authorize editor context. Bind that
    // permission to the address visible when the user pressed the button.
    test.action.value = address;
    if (address.empty()) {
        test.note = tr("setting.dictation-test.no-server");
    } else if (address != server_test_.address) {
        test.note = tr("setting.dictation-test.not-tested");
    } else {
        test.note = tr(server_test_.pending() ? "setting.dictation-test.testing" : server_test_.result);
    }
    test.enabled =
        !address.empty() && !server_test_.pending() && (!dictation_ || dictation_->ready_to_start());
    // On device (docs/dictation.md, On-device recognition): the model's row
    // and its development format.
    const auto local_label = pc_desktop() ? tr("setting.dictation.pc") : tr("setting.dictation.device");
    std::vector<SettingField> dictation_fields{field(
        ControlKind::ChooseDictation, dropdown("dictation", tr("setting.dictation"), pending_dictation_,
                                               {{"off", tr("setting.dictation.off")},
                                                {"device", local_label},
                                                {"server", tr("setting.dictation.server")}}))};
    const bool device = pending_dictation_ == "device", server_mode = pending_dictation_ == "server";
    if (server_mode) {
        dictation_fields.push_back(server);
        dictation_fields.push_back(test);
        dictation_fields.push_back(
            field(ControlKind::DictationFallback,
                  checkbox("dictation-fallback",
                           pc_desktop() ? tr("setting.dictation-fallback-pc")
                                        : tr("setting.dictation-fallback"),
                           pending_dictation_fallback_, runners_.whisper || pending_dictation_fallback_,
                           tr("setting.dictation-fallback.note"))));
    }
    if (needs_model(pending_dictation_, pending_dictation_fallback_)) {
        const auto& model = pending_dictation_device_model_;
        auto row = field(ControlKind::ModelDownload,
                         SettingField{"model-action", tr("setting.model-action"),
                                      tr("button.model-download"), ControlStyle::Button});
        // Capture intent on press. Completion can change this same row to
        // Delete before the controller is released.
        row.action.value = model;
        ModelFiles removable;
        if (download_) {
            row.action = {ControlKind::ModelCancel, 0, download_->model};
            row.value = tr("button.model-cancel");
            row.note = download_note();
        } else if (!runners_.whisper) {
            row.enabled = false;
            row.note = tr("dictation.problem.device-failed");
            removable = model_files(model);
        } else if (const auto sizes = model_sizes(model); sizes.download == 0) {
            row.action.kind = ControlKind::ModelDelete;
            row.value = tr("button.model-delete");
            row.note = tr("setting.model-action.ready");
        } else {
            // 4-bit downloads more than it keeps, which a lone size makes look odd.
            const auto download = sizes.download, kept = sizes.kept;
            removable = model_files(model);
            row.note = download == kept ? tr("setting.model-action.size", {{"download", download}})
                                        : tr("setting.model-action.size-kept",
                                             {{"download", download}, {"kept", kept}});
        }
        dictation_fields.push_back(row);
        if (settings_.developer_options) {
            auto format = dropdown("device-model", tr("setting.device-model"), model,
                                   {{"small-q8_0", tr("setting.device-model.q8")},
                                    {"small-q5_1", tr("setting.device-model.q5")},
                                    {"small-q4_0", tr("setting.device-model.q4")}});
            // The in-flight transfer supplies only the format the user confirmed.
            format.enabled = !download_;
            dictation_fields.push_back(field(ControlKind::ChooseDeviceModel, std::move(format)));
        }
        // Cleanup follows file presence, not readiness. A damaged file may
        // occupy the last space needed for its verified replacement.
        if (removable.whisper || removable.nano) {
            auto remove =
                field(ControlKind::ModelDelete,
                      SettingField{"model-remove", removable.whisper ? "Whisper small" : "Cohere Nano",
                                   tr("button.model-delete"), ControlStyle::Button});
            if (removable.whisper && removable.nano) {
                remove.note = "Cohere Nano";
            }
            remove.action.value = model;
            dictation_fields.push_back(std::move(remove));
        }
    }
    // With dictation off, the card shows only the mode.
    if (device || server_mode) {
        dictation_fields.push_back(send_gap);
        dictation_fields.push_back(
            field(ControlKind::DictationDirect,
                  checkbox("dictation-direct", tr("setting.dictation-direct"), pending_dictation_direct_,
                           true, tr("setting.dictation-direct.note"))));
    }
    // Semi-transparent and Invisible keep the case's laser area; Disabled
    // lets it through between key groups (docs/configuration.md, Background).
    auto background_surface = field(
        ControlKind::ChooseBackgroundSurface,
        dropdown("background-surface", tr("setting.background-surface"), pending_background_surface_,
                 {{"visible", tr("setting.background-surface.visible")},
                  {"semi-transparent", tr("setting.background-surface.semi-transparent")},
                  {"invisible", tr("setting.background-surface.invisible")},
                  {"disabled", tr("setting.background-surface.disabled")}}));
    background_surface.width = 250; // "Semi-transparent" and the label, both whole
    auto haptic_sounds =
        field(ControlKind::ChooseHapticSounds,
              dropdown("haptic-sounds", tr("setting.haptic-sounds"), pending_haptic_sounds_,
                       {{"off", tr("setting.haptic-sounds.off")},
                        {"press", tr("setting.haptic-sounds.press")},
                        {"release", tr("setting.haptic-sounds.release")},
                        {"both", tr("setting.haptic-sounds.both")}}));
    haptic_sounds.width = 232; // Lines up with the Haptic effect and volume rows.
    auto segmented = [&](ControlKind kind, std::string id, std::string label, std::string value,
                         std::vector<SettingChoice> options) {
        auto row = field(kind, SettingField{std::move(id), std::move(label), std::move(value),
                                            ControlStyle::Segment});
        row.choices = std::move(options);
        row.width = 232; // The label stays whole.
        return row;
    };
    // Stored by letter; only key_sounds.cpp knows what each sounds like. The
    // segments show icons: their letters and percentages are only names.
    auto haptic_effect = segmented(ControlKind::ChooseHapticEffect, "haptic-effect",
                                   tr("setting.haptic-effect"), pending_haptic_effect_,
                                   {{"a", "A", true, Icon::PopHigh},
                                    {"b", "B", true, Icon::PopHighClick},
                                    {"c", "C", true, Icon::PopMiddle},
                                    {"d", "D", true, Icon::PopMiddleClick},
                                    {"e", "E", true, Icon::PopLow},
                                    {"f", "F", true, Icon::PopLowClick}});
    auto haptic_volume = segmented(ControlKind::ChooseHapticVolume, "haptic-volume",
                                   tr("setting.haptic-volume"), std::to_string(pending_haptic_volume_),
                                   {{"25", "25%", true, Icon::Volume25},
                                    {"50", "50%", true, Icon::Volume50},
                                    {"75", "75%", true, Icon::Volume75},
                                    {"100", "100%", true, Icon::Volume100}});
    // SteamOS's Desktop cannot take emoji and other non-ASCII text from
    // Gamescope; it is typed as Unicode entry or pasted (docs/architecture.md).
    auto desktop_unicode = field(ControlKind::ChooseDesktopUnicode,
                                 dropdown("desktop-unicode", tr("setting.desktop-unicode"),
                                          pending_desktop_unicode_paste_ ? "paste" : "type",
                                          {{"type", tr("setting.desktop-unicode.type")},
                                           {"paste", tr("setting.desktop-unicode.paste")}}));
    desktop_unicode.narrow = true;
    SettingField desktop_unicode_note{"desktop-unicode-note",
                                      tr(pending_desktop_unicode_paste_
                                             ? "setting.desktop-unicode.note-paste"
                                             : "setting.desktop-unicode.note-type"),
                                      "", ControlStyle::Note};
    desktop_unicode_note.plain = true;
    // Too long for a switch's second line: a wrapped row of its own.
    SettingField focus_tooltip_note{"focus-tooltip-note", tr("setting.focus-tooltip.note"), "",
                                    ControlStyle::Note};
    focus_tooltip_note.plain = true;
    focus_tooltip_note.enabled = pending_replace_native_keyboard_;
    // Streaming support needs the replacement's helper, and a release that
    // carries the library. Once on, it shows so and can be turned off even
    // when a piece of it or Steam's library has gone since (R251).
    const bool streaming_on = pending_streaming_support_ && pending_replace_native_keyboard_;
    const bool streaming_offered =
        pending_replace_native_keyboard_ && (stream_status_.supported || streaming_on);
    std::vector<SettingField> streaming_fields{
        field(ControlKind::StreamingSupport,
              checkbox("streaming-support", tr("setting.streaming-support"), streaming_on,
                       streaming_offered, tr("setting.streaming-support.note")))};
    // While it is on and the running Steam was started without it, a line
    // under it says when it takes effect, or that the library failed its
    // check when this Steam started, which a restart alone won't change.
    // While it is on but no longer available, the line says that instead.
    if (streaming_on && (!stream_status_.supported || !stream_status_.active)) {
        SettingField note{"streaming-support-note",
                          tr(!stream_status_.supported ? "streaming.unavailable"
                             : stream_status_.failed   ? "streaming.library-failed"
                                                       : "setting.streaming-support.restart-note"),
                          "", ControlStyle::Note};
        note.plain = true;
        streaming_fields.push_back(std::move(note));
    }
    auto themes = choices(profiles_.themes);
    for (auto& theme : themes) {
        if (theme.id == shell_theme_id) {
            theme.name = tr("setting.theme.shell"); // A shell's own theme has no name of its own.
        }
    }
    std::vector<SettingField> general_fields{
        field(ControlKind::OpenThemes, picker("theme", tr("setting.theme"), pending_.theme, themes)),
        background_surface,
        field(ControlKind::HoverFade,
              checkbox("hover-fade", tr("setting.hover-fade"), pending_hover_fade_, true,
                       tr("setting.hover-fade.note"))),
        field(ControlKind::CurvedKeyboard,
              checkbox("curved-keyboard", tr("setting.curved-keyboard"), pending_curved_keyboard_, true,
                       tr("setting.curved-keyboard.note"))),
        field(ControlKind::HideNumpad,
              checkbox("hide-numpad", tr("setting.hide-numpad"), pending_hide_numpad_)),
        field(ControlKind::UseDragToMove,
              checkbox("use-drag-to-move", tr("setting.use-drag-to-move"), pending_use_drag_to_move_,
                       true, tr("setting.use-drag-to-move.note"))),
        field(ControlKind::AutoLeveling,
              checkbox("auto-leveling", tr("setting.auto-leveling"), pending_auto_leveling_))};
    if (!hosted()) {
        // The shortcut bar's switch after Hide numpad; not under a shell,
        // where the feature is off. An unreadable shortcuts.json is noted
        // under it, by position; it stays until a save keeps it aside.
        auto at = std::find_if(general_fields.begin(), general_fields.end(),
                               [](const SettingField& row) { return row.id == "hide-numpad"; });
        std::vector<SettingField> rows{field(
            ControlKind::Shortcuts, checkbox("shortcuts", tr("setting.shortcuts"), pending_shortcuts_,
                                             true, tr("setting.shortcuts.note")))};
        if (!shortcuts_invalid_.empty()) {
            rows.push_back(SettingField{
                "invalid-shortcuts", tr("setting.shortcuts.invalid", {{"reason", shortcuts_invalid_}}),
                "", ControlStyle::Note});
        }
        if (pending_shortcuts_) {
            rows.push_back(field(ControlKind::HideEmptyProfiles,
                                 checkbox("hide-empty-profiles", tr("setting.hide-empty-profiles"),
                                          pending_hide_empty_profiles_, true,
                                          tr("setting.hide-empty-profiles.note"))));
        }
        general_fields.insert(at == general_fields.end() ? at : at + 1, rows.begin(), rows.end());
    }
    std::vector<SettingField> typing_fields{haptic_sounds};
    if (pending_haptic_sounds_ != "off") {
        typing_fields.push_back(haptic_effect);
        typing_fields.push_back(haptic_volume);
    }
    typing_fields.push_back(field(ControlKind::Vibration,
                                  checkbox("vibration", tr("setting.vibration"), pending_vibration_)));
    typing_fields.insert(typing_fields.end(),
                         {field(ControlKind::EmojiCloseOnSelect,
                                checkbox("emoji-close-on-select", tr("setting.emoji-close-on-select"),
                                         pending_emoji_close_on_select_)),
                          desktop_unicode, desktop_unicode_note,
                          field(ControlKind::ExtendedKeyCollision,
                                checkbox("extended-key-collision", tr("setting.extended-key-collision"),
                                         pending_extended_key_collision_, true,
                                         tr("setting.extended-key-collision.note")))});
    if (pc_desktop()) {
        // Gamescope's nested Desktop routing does not apply to a PC.
        std::erase_if(typing_fields, [](const SettingField& row) {
            return row.id == "desktop-unicode" || row.id == "desktop-unicode-note";
        });
    }
    // The popup edits the same main language as the two dropdowns.
    const auto additional = additional_pairs().size();
    auto languages = field(
        ControlKind::OpenLanguages,
        SettingField{"additional-languages", "",
                     tr("button.additional-languages", {{"count", static_cast<long long>(additional)}}),
                     ControlStyle::Button});
    languages.width = 412;
    auto language_fields = std::vector<SettingField>{
        field(ControlKind::ChooseLayout,
              dropdown("layout", tr("setting.layout"), pending_.layout,
                       [&] {
                           // Without companion layouts, which are other layouts' English pages.
                           auto list = choices(profiles_.layouts);
                           std::erase_if(list, [&](const SettingChoice& choice) {
                               return profiles_.layouts.at(choice.id).companion;
                           });
                           return list;
                       }())),
        field(ControlKind::ChooseLanguage,
              dropdown("language", tr("setting.language"), pending_.language, language_choices)),
        languages,
        field(ControlKind::RememberLastLanguage,
              checkbox("remember-last-language", tr("setting.remember-last-language"),
                       pending_remember_last_language_, true,
                       tr("setting.remember-last-language.note"))),
        field(ControlKind::SwipeTyping,
              checkbox("swipe-typing", tr("setting.swipe-typing"), pending_swipe_typing_ && swipe, swipe,
                       tr("setting.swipe-typing.note")))};
    // How swiped words meet typed text, under the switch while it is on.
    if (pending_swipe_typing_ && swipe) {
        language_fields.push_back(
            field(ControlKind::SwipeAutoSpace,
                  checkbox("swipe-auto-space", tr("setting.swipe-auto-space"), pending_swipe_auto_space_,
                           true, tr("setting.swipe-auto-space.note"))));
        language_fields.push_back(field(
            ControlKind::SwipeBackspaceWord,
            checkbox("swipe-backspace-word", tr("setting.swipe-backspace-word"),
                     pending_swipe_backspace_word_, true, tr("setting.swipe-backspace-word.note"))));
    }
    language_fields.push_back(field(ControlKind::TypingSuggestions,
                                    checkbox("typing-suggestions", tr("setting.typing-suggestions"),
                                             pending_typing_suggestions_ && suggest, suggest,
                                             tr("setting.typing-suggestions.note"))));
    {
        auto clear =
            field(ControlKind::ClearLearning,
                  SettingField{"clear-learning", "", tr("button.clear-learning"), ControlStyle::Button});
        clear.width = 412;
        // Nothing to clear, or Anthy restarting: it can't be pressed.
        clear.enabled = anything_learned() && !restarting_anthy() && !clear_queued_;
        clear.busy = clearing_learning_ || clear_queued_;
        language_fields.push_back(std::move(clear));
    }
    // Pull for Shift's distance, in key heights. Only while the option is on.
    language_fields.push_back(field(ControlKind::KeyFlicks,
                                    checkbox("key-flicks", tr("setting.key-flicks"), pending_key_flicks_,
                                             true, tr("setting.key-flicks.note"))));
    if (pending_key_flicks_) {
        auto distance = segmented(ControlKind::ChooseKeyFlickDistance, "key-flick-distance",
                                  tr("setting.key-flick-distance"),
                                  key_flick_distance_id(pending_key_flick_distance_),
                                  {{"0.5", "0.5x"}, {"1", "1.0x"}, {"1.5", "1.5x"}, {"2", "2.0x"}});
        language_fields.push_back(std::move(distance));
    }
    const auto pairs = additional_pairs();
    // Flick only, with the flick layout as the main language or an additional one.
    const auto flick_language = [&](const std::string& id) {
        const auto found = profiles_.languages.find(id);
        return found != profiles_.languages.end() && found->second.input_method == "japanese-flick";
    };
    if (flick_language(pending_.language) ||
        std::any_of(pairs.begin(), pairs.end(),
                    [&](const Selection& pair) { return flick_language(pair.language); })) {
        language_fields.push_back(field(
            ControlKind::FlickOnly, checkbox("flick-only", tr("setting.flick-only"), pending_flick_only_,
                                             true, tr("setting.flick-only.note"))));
        language_fields.push_back(
            field(ControlKind::FlickKatakana,
                  checkbox("flick-katakana", tr("setting.flick-katakana"), pending_flick_katakana_, true,
                           tr("setting.flick-katakana.note"))));
    }
    std::vector<SettingsCard> cards{
        {{"languages", tr("card.languages"), language_fields},
         {"general", tr("card.general"), general_fields},
         {"typing", tr("card.typing"), typing_fields},
         {"dictation", tr("card.dictation"), dictation_fields},
         {"integration",
          tr("card.integration"),
          {field(ControlKind::ReplaceNativeKeyboard,
                 checkbox("replace-native-keyboard", tr("setting.replace-native-keyboard"),
                          pending_replace_native_keyboard_)),
           field(ControlKind::StartWithSteamos,
                 checkbox("start-with-steamos", tr("setting.start-with-steamos"),
                          pending_start_with_steamos_ && pending_replace_native_keyboard_,
                          pending_replace_native_keyboard_)),
           // Focus mode, and so its amber cue, exists only with replacement.
           field(ControlKind::FocusTooltip,
                 checkbox("focus-tooltip", tr("setting.focus-tooltip"),
                          pending_focus_tooltip_ && pending_replace_native_keyboard_,
                          pending_replace_native_keyboard_)),
           focus_tooltip_note}}}};
    {
        // After Start with SteamOS, before the tooltip's switch and its note.
        auto& integration = cards.back().fields;
        integration.insert(integration.begin() + 2, streaming_fields.begin(), streaming_fields.end());
    }
    if (hosted() || pc_desktop()) {
        // Replacement and boot start belong to the SteamOS dashboard; under a
        // shell they are unavailable, and their saved values stay as they are.
        cards.pop_back();
    }
#ifdef FRAMEKEYBOARD_DEBUG_MODE
    // Last, after everything a release shows. Not saved (App::debug_mark_anthy_).
    if (debug_card(options_)) {
        // By English name, for this run (docs/localization-design.md).
        std::vector<SettingChoice> interface_languages{{"system", "System"}};
        for (const auto& locale : localization_.locales()) {
            interface_languages.push_back({locale.tag, locale.name});
        }
        cards.push_back(
            {"debug",
             "Debug",
             {field(ControlKind::DebugMarkAnthy,
                    checkbox("debug-mark-anthy", "Mark Anthy suggestions", pending_debug_mark_anthy_)),
              field(
                  ControlKind::DebugKeyCollision,
                  checkbox("debug-key-collision", "Display key collision", pending_debug_key_outlines_)),
              field(ControlKind::DebugInterfaceLanguage,
                    dropdown("debug-interface-language", "Interface",
                             pending_debug_interface_language_.empty()
                                 ? "system"
                                 : pending_debug_interface_language_,
                             interface_languages))}});
        // Bars to try the shortcut bar with before its editor exists; saved
        // at once, and only while there are none.
        auto samples = field(ControlKind::DebugSampleShortcuts,
                             SettingField{"debug-sample-shortcuts", "Shortcut profiles",
                                          "Add sample shortcuts", ControlStyle::Button});
        samples.width = 300;
        samples.enabled = shortcuts_.profiles.empty();
        cards.back().fields.push_back(std::move(samples));
    }
#endif
    // Rows that belong to the switch or dropdown above them, shown or usable
    // only through it, are marked so Settings groups them under it: all of
    // Dictation's after its mode.
    {
        static const std::set<std::string> children{
            "swipe-auto-space", "swipe-backspace-word", "key-flick-distance", "haptic-effect",
            "haptic-volume",    "start-with-steamos",   "streaming-support",  "streaming-support-note",
            "focus-tooltip",    "focus-tooltip-note",   "hide-empty-profiles"};
        for (auto& card : cards) {
            for (std::size_t i = 0; i < card.fields.size(); ++i) {
                card.fields[i].child =
                    children.contains(card.fields[i].id) || (card.id == "dictation" && i > 0);
            }
        }
    }
    if (device_sync_) {
        cards.push_back(device_sync_->card(true));
    }
    settings_ui_.set_cards(std::move(cards));
    if (languages_) {
        // Removing rows shortens the list; keep its end in place.
        const double limit = languages_limit(LanguagesPopup::Which::Additional);
        languages_->additional.scroll = std::min(languages_->additional.scroll, limit);
        languages_->additional.target = std::min(languages_->additional.target, limit);
    }
    themes_reloaded();
}
// Plays what the keys would, by the choices still pending in Settings. Like a
// key, it stays silent while muted or the microphone is listening.
void App::preview_sound() {
    const auto& sounds = pending_haptic_sounds_;
    if (!capturing_ && settings_.haptic_sounds_switch && sounds != "off") {
        sound_preview_ = SoundPreview{sounds != "release", sounds != "press", pending_haptic_effect_,
                                      pending_haptic_volume_};
    }
}
PanelView App::geometry() const {
    PanelView v;
    v.layout = &shown_layout();
    v.theme = &shown_theme();
    v.language = &profiles_.languages.at(settings_.active.language);
    v.interface_font = localization_.fonts();
    v.hide_numpad = numpad_hidden();
    v.case_opacity = case_opacity();
    v.settings = settings_open_;
    v.composing = (japanese_typing() && (!japanese_latin_ || !composition_.empty())) || cjk_;
    v.ime_band = ime_band_shown();
    v.ime_room = ime_room_kept();
    v.reading_room = reading_room();
    v.ime_more = band_more();
    v.flick_latin = flick_mode() == FlickMode::Latin;
    v.flick_digits = flick_mode() == FlickMode::Digits;
    v.flick_script_key = settings_.flick_katakana;
    v.flick_katakana = katakana_;
    if (emoji_open_) {
        v.layout = &emoji_layout_.layout;
        v.composing = false;
        v.emoji.emplace().width = emoji_width_;
    }
    v.dictation_available = dictation_available();
    if (download_) {
        v.dictation_download = model_download_share();
    }
    if (dictation_open_) {
        v.layout = &dictation_layout_.layout;
        v.composing = false;
        set_dictation_view(v);
    }
    if (editor_screen()) {
        const double width = editor_width(v);
        v.shortcut_editor.emplace().width = width;
    }
    return v;
}
std::string App::game_sound_message() const {
    // Written in the dictation language for those dictating Japanese or Korean,
    // whatever the interface language.
    const auto& language = profiles_.languages.at(settings_.active.language).dictation_language;
    return tr(language == "ja"   ? "dictation.game-sounds-ja"
              : language == "ko" ? "dictation.game-sounds-ko"
                                 : "dictation.game-sounds");
}
// What the composing line says before anything is typed. Japanese hints
// are written in Japanese for everyone typing it.
std::string App::composition_hint(const PanelView& v) const {
    const auto& method = v.language->input_method;
    if (v.chinese_latin) {
        return tr("ime.hint.chinese-latin");
    }
    if (v.ime_band && !v.composing) {
        // The flick layout switches with its 「あA1」 key, a JIS keyboard with
        // 半/全. A tap on 「あA1」 goes English → digits → kana; a left flick
        // picks kana.
        if (method != "japanese-flick") {
            return tr("ime.hint.jis-latin");
        }
        return tr(v.flick_digits ? "ime.hint.flick-digits" : "ime.hint.flick-latin");
    }
    // Two-set Korean has nothing to explain: only its open syllable waits.
    return method == "korean-2set"          ? ""
           : method == "chinese-zhuyin"     ? tr("ime.hint.zhuyin")
           : method == "chinese-cangjie"    ? tr("ime.hint.cangjie")
           : method == "chinese-quick"      ? tr("ime.hint.quick")
           : method.starts_with("chinese-") ? tr("ime.hint.pinyin")
           : method == "japanese-kana"      ? tr("ime.hint.kana")
           : method == "japanese-flick"     ? tr("ime.hint.flick")
                                            : tr("ime.hint.romaji");
}
PanelView App::build_view(bool picker) const {
    PanelView v;
    v.layout = &shown_layout();
    v.theme = &shown_theme();
    v.language = &profiles_.languages.at(settings_.active.language);
    v.interface_font = localization_.fonts();
    v.keymap = keymap_.get();
    v.keyboard = &keyboard_;
    v.hide_numpad = numpad_hidden();
    v.case_opacity = case_opacity();
    v.hover_fade = settings_.hover_fade;
    v.controls = controls();
    v.focus_shake_since = focus_shake_since_;
    v.swipe_shake_since = swipe_shake_since_;
    // Keep open's amber cue: a tooltip above it names the hidden window
    // (Integration's Hidden window tooltip).
    if (settings_.focus_tooltip &&
        std::any_of(v.controls.begin(), v.controls.end(),
                    [](const Control& c) { return c.id == "keep-open" && c.warning; })) {
        v.focus_tooltip = hidden_window_.empty() ? tr("tooltip.hidden-window") : hidden_window_;
    }
    if (settings_open_) {
        settings_ui_.append(v);
        // Every Whisper format shares Nano. Even a pending fallback may
        // still need the files, including while capture(false) is in flight.
        if (model_in_use()) {
            for (auto& control : v.controls) {
                if (control.action.kind == ControlKind::ModelDelete) {
                    control.enabled = false;
                }
            }
        }
        append_languages(v);
        append_themes(v);
    }
    v.status = !status_.empty()            ? status_
               : capturing_ && game_sound_ ? game_sound_message()
               : sink_on() ? host_.sink_client.empty()
                                 ? tr("status.shell-typing-unnamed")
                                 : tr("status.shell-typing", {{"client", host_.sink_client}})
               : !debug_status_.empty() ? debug_status_
                                        : startup_warning();
    v.status_card = !v.status.empty() && v.status == send_status_;
    if (direct_focus_pause_ && direct_active()) {
        v.status = direct_pause_error_ + tr(direct_focus_pause_);
        v.status_card = true;
    }
    // The context's Enter hint is a legend only; the key still sends Enter.
    if (host_.context && host_.hints.enter != "enter") {
        // In the interface language: App's words, not the layout's legends.
        static const std::map<std::string, const char*> legends{{"go", "key.enter.go"},
                                                                {"search", "key.enter.search"},
                                                                {"send", "key.enter.send"},
                                                                {"next", "key.enter.next"},
                                                                {"done", "key.enter.done"}};
        const auto legend = tr(legends.at(host_.hints.enter));
        for (const auto& key : v.layout->keys) {
            if (key.action_kind == ActionKind::Key &&
                (key.action == "Enter" || key.action == "NumpadEnter")) {
                v.key_labels[key.id] = legend;
            }
        }
    }
    if (settings_open_ && updates_) {
        v.version = "v" + updates_->version();
    }
    if (settings_open_ && updates_ && !updates_->failure_reason().key.empty()) {
        v.status = tr(updates_->failure_reason());
    }
    if (settings_open_ && v.status.empty() && settings_ui_.open_field() == "language" &&
        std::any_of(profiles_.languages.begin(), profiles_.languages.end(), [&](const auto& item) {
            return !fits(profiles_, {pending_.layout, item.first, pending_.theme});
        })) {
        v.status = tr("status.dimmed-languages");
    }
    // Image exports show the layout without the interactive preview's input notice.
    const bool image_export = options_.mode == Mode::Render || options_.mode == Mode::RenderSettings ||
                              options_.mode == Mode::RenderEmoji ||
                              options_.mode == Mode::RenderDictation;
    if (v.status.empty() && !typing_ready_ && !image_export) {
        // External JIS sends physical keys to a system IME, which a replaced
        // Steam keyboard request cannot receive.
        v.status = tr(preview_input()                     ? "status.preview-only"
                      : native_session_ && external_jis() ? "status.external-jis"
                                                          : "status.typing-disabled");
    }
    v.settings = settings_open_;
    if (settings_open_ && settings_.replace_native_keyboard && !replacement_available_ &&
        v.status.empty()) {
        // The replacement's own reason, before App's closing words.
        v.status = replacement_unavailable_reason_.key.empty()
                       ? tr("status.replacement-unavailable")
                       : tr("status.replacement-unavailable-reason",
                            {{"reason", tr(replacement_unavailable_reason_)}});
    }
    // The digits page composes once it holds a reading; before that its band
    // says it is the digits page.
    v.composing = japanese_typing() && (!japanese_latin_ || !composition_.empty());
    v.ime_band = ime_band_shown();
    v.ime_room = ime_room_kept();
    v.reading_room = reading_room();
    v.ime_more = band_more();
    v.flick_latin = flick_mode() == FlickMode::Latin;
    v.flick_digits = flick_mode() == FlickMode::Digits;
    v.flick_script_key = settings_.flick_katakana;
    v.flick_katakana = katakana_;
    if (v.ime_band) {
        // The band underlines the converting segment.
        v.preedit = composition_.preedit();
        std::tie(v.preedit_active_begin, v.preedit_active_end) = composition_.active_range();
        if (!composition_.empty() && !composition_.converting()) {
            v.preedit_cursor = composition_.cursor();
        }
        if (candidates_.shown()) {
            v.candidates = candidates_.view();
            v.candidates->fallback = candidates_fell_back();
        }
    }
    if (v.composing) {
        if (v.language->input_method == "japanese-kana") {
            const auto mods = keyboard_.modifiers();
            const bool shifted =
                mods.contains(key_code("ShiftLeft")) || mods.contains(key_code("ShiftRight"));
            for (const auto& key : v.layout->keys) {
                const auto& map = shifted && v.language->kana_shift.contains(key.action)
                                      ? v.language->kana_shift
                                      : v.language->kana;
                if (auto it = map.find(key.action); it != map.end()) {
                    v.key_labels[key.id] = it->second;
                }
            }
        }
    }
    if (!v.language->flick.empty()) {
        // Flick keys show their tap kana, or digits in digit mode. A kana
        // grid shown in Latin mode composes again when pressed.
        const auto& table = flick_keys();
        for (const auto& key : v.layout->keys) {
            if (const auto it = table.find(key.action);
                key.action_kind == ActionKind::Flick && it != table.end()) {
                v.key_labels[key.id] = it->second.tap.front();
            } else if (v.composing && !composition_.empty() && key.action == "Space") {
                v.key_labels[key.id] = composition_.converting() ? "次候補" : "変換";
            } else if (v.composing && !composition_.empty() && key.action == "Enter") {
                v.key_labels[key.id] = "確定";
            }
        }
        // Only a key with flicks shows their cross; ↶, with a tap alone, and
        // the script key, a switch whose texts are only its legends, do not.
        const auto flicks = [](const FlickKey& key) {
            return !key.left.empty() || !key.up.empty() || !key.right.empty() || !key.down.empty();
        };
        if (flick_track_ && flick_track_->slot != flick_script_slot &&
            flicks(table.at(flick_track_->slot))) {
            const auto& key = table.at(flick_track_->slot);
            auto tap = *flick_track_;
            tap.direction = FlickDirection::Tap;
            // The mode key shows its own legends.
            const bool kana = flick_track_->slot != flick_mode_slot;
            const auto shown = [&](const std::string& text) { return kana ? flick_kana(text) : text; };
            v.flick_preview = PanelView::FlickPreview{flick_track_->key,
                                                      {shown(flick_text(tap)), shown(key.left),
                                                       shown(key.up), shown(key.right), shown(key.down)},
                                                      static_cast<int>(flick_track_->direction)};
        }
    }
    if (cjk_) {
        v.chinese_latin = cjk_latin_ && cjk_->chinese();
        v.composing = !v.chinese_latin;
        v.preedit = cjk_->preedit();
        if (v.ime_band && !v.settings && interaction_active_ && options_.background_chinese &&
            !v.preedit.empty() && !v.candidates && cjk_->ranking_pending()) {
            // The reading and its feedback follow the input method even when
            // the interface language differs. Expansion keeps the first page.
            v.conversion_label = cjk_->traditional_phonetic() ? "轉換中" : "转换中";
        }
        // The active Zhuyin or Pinyin correction and its caret.
        if (const auto shown = cjk_->highlight()) {
            v.preedit_active_begin = shown->begin;
            v.preedit_active_end = shown->end;
            v.preedit_cursor = shown->caret;
        } else if (((candidate_list_ && candidate_tone_area_) || candidate_tone_.selected) &&
                   candidate_tone_.end <= v.preedit.size() &&
                   v.preedit.compare(candidate_tone_.begin, candidate_tone_.syllable.size(),
                                     candidate_tone_.syllable) == 0) {
            v.preedit_active_begin = candidate_tone_.begin;
            v.preedit_active_end = candidate_tone_.end;
            if (candidate_tone_.selected) {
                // The accent belongs to the keyboard display only. Enter still
                // delivers the original raw keys.
                const auto text = marked_syllable(candidate_tone_.syllable, candidate_tone_.selected);
                v.preedit.replace(candidate_tone_.begin, candidate_tone_.syllable.size(), text);
                v.preedit_active_end = candidate_tone_.begin + text.size();
            }
        }
    }
    if (cjk_ && !cjk_latin_) {
        const auto mods = keyboard_.modifiers();
        const bool shifted =
            mods.contains(key_code("ShiftLeft")) || mods.contains(key_code("ShiftRight"));
        for (const auto& key : v.layout->keys) {
            const auto& map = shifted && v.language->composition_shift.contains(key.action)
                                  ? v.language->composition_shift
                                  : v.language->composition_keys;
            if (const auto it = map.find(key.action); it != map.end()) {
                v.key_labels[key.id] = it->second;
            }
        }
    }
    v.key_flick_hints = settings_.key_flicks && settings_.key_flicks_switch; // not while paused
    if (key_flick_ && key_flick_->shifts && key_flick_->pull > 0) {
        const auto& keys = v.layout->keys;
        if (const auto key = std::find_if(keys.begin(), keys.end(),
                                          [&](const Key& k) { return k.id == key_flick_->key; });
            key != keys.end()) {
            v.key_flick = PanelView::KeyFlick{key->id, key_flick_legend(*key), key_flick_->pull};
        }
    }
    if (!backend_ready_) {
        v.status = tr(backend_can_resume_      ? "status.keyboard-paused"
                      : resident_replacement() ? "status.connection-lost-resident"
                                               : "status.connection-lost");
    } else if ((unicode_mode() || japanese() || cjk_) && !preview_input() && !text_ready_) {
        v.status = tr("status.text-delivery-unavailable");
    }
    if (swipe_track_ && swipe_track_->swiping) {
        v.swipe_trail = swipe_track_->trail;
    }
    if (emoji_open_) {
        // The picker has its own keys; composition was committed on opening.
        v.layout = &emoji_layout_.layout;
        v.composing = false;
        v.preedit.clear();
        v.key_labels.clear();
        v.flick_preview.reset();
        if (picker) {
            v.emoji = emoji_.view(
                {tr("emoji.loading"), tr("emoji.recent-empty"), tr("emoji.favorites-empty")});
            v.emoji_glyphs = emoji_glyphs_.get();
            if (emoji_glyphs_) {
                auto mark = [&](std::vector<EmojiPickerView::Cell>& cells) {
                    for (auto& cell : cells) {
                        cell.ready = !cell.clear && emoji_glyphs_->image(cell.text);
                    }
                };
                mark(v.emoji->cells);
                if (v.emoji->popup) {
                    mark(v.emoji->popup->choices);
                }
                if (v.emoji->lifted) {
                    v.emoji->lifted->ready = emoji_glyphs_->image(v.emoji->lifted->text) != nullptr;
                }
            }
        } else {
            v.emoji.emplace(); // Only its width, which sets the case.
        }
        v.emoji->width = emoji_width_;
        if (!picker) {
            // Where its tabs and grid take the laser (pointer_bounds, R380).
            v.emoji->tabs = panel_rect(v, emoji_layout_.tabs);
            v.emoji->grid = panel_rect(v, emoji_layout_.grid);
        }
    } else if (!emoji_available()) {
        for (const auto& key : v.layout->keys) {
            if (key.action_kind == ActionKind::Emoji) {
                v.disabled_keys.insert(key.id);
            }
        }
    }
    // A Cut, Copy or Paste key that sends nothing to the focused app shows
    // disabled: Cut in a terminal, and all three in xterm.
    if (const auto keys = edit_keys(); keys != EditKeys::Standard) {
        for (const auto& key : v.layout->keys) {
            if (key.action_kind == ActionKind::Shortcut &&
                !edit_chord(edit_action(key.action), keys).sends()) {
                v.disabled_keys.insert(key.id);
            }
        }
    }
    // The script switch acts on the kana page alone; the digits page has none.
    if (flick_mode() != FlickMode::Kana) {
        for (const auto& key : v.layout->keys) {
            if (key.action_kind == ActionKind::Flick && key.action == flick_script_slot) {
                v.disabled_keys.insert(key.id);
            }
        }
    }
    v.dictation_available = dictation_available();
    v.dictation_capturing = capturing_;
    v.dictation_recognizing = recognizing();
    if (v.dictation_available || download_) {
        v.dictation_where = recognition_place();
    }
    if (download_) {
        // The download never blocks the keyboard: the mic key waits and shows
        // its progress, and the status line says what it is.
        v.dictation_download = model_download_share();
        for (const auto& key : v.layout->keys) {
            if (key.action_kind == ActionKind::Dictation && key.action == "mic") {
                v.disabled_keys.insert(key.id);
            }
        }
        if (v.status.empty()) {
            v.status = download_->quantizing
                           ? tr("dictation.model-preparing")
                           : tr("dictation.model-downloading",
                                {{"percent", static_cast<long long>(*v.dictation_download * 100)}});
        }
    }
    if ((direct_ && (direct_blocked_ || output_.retry_available())) ||
        (dictation_open_ && settings_.dictation == "server" && settings_.dictation_server.empty())) {
        v.disabled_keys.insert("Dictation");
    }
    v.dictation_levels = mic_levels_;
    v.dictation_level_since = mic_level_since_;
    if (dictation_open_) {
        // The mode has its own keys, with the composers' labels and flick
        // preview. The reading shows in the editor.
        v.layout = &dictation_layout_.layout;
        v.composing = false;
        v.preedit.clear();
        set_dictation_view(v);
        if (candidates_.shown()) {
            v.candidates = candidates_.view(); // Japanese, over the editor's foot
            v.candidates->fallback = candidates_fell_back();
        }
        if (!can_send()) {
            v.disabled_keys.insert("Dictation-send");
        }
        if (sending_ || confirm_discard_ || !editor_.can_undo()) {
            v.disabled_keys.insert("Dictation-undo");
        }
        const bool locked = sending_ || confirm_discard_ || capturing_ || send_wait_since_;
        if (locked || v.dictation->selection_begin == v.dictation->selection_end) {
            v.disabled_keys.insert("Dictation-copy");
            v.disabled_keys.insert("Dictation-cut");
        }
        if (locked || !editor_.can_paste()) {
            v.disabled_keys.insert("Dictation-paste");
        }
    }
    if (settings_open_) {
        append_dialog_text(v);
    }
    for (const auto& [pointer, target] : hovered_) {
        (void)pointer;
        v.status_hovered |= target.kind == HoverTarget::Kind::Status;
        if (target.kind == HoverTarget::Kind::Key) {
            v.hovered_keys.insert(target.id);
        } else if (target.kind == HoverTarget::Kind::Control) {
            v.hovered_controls.insert(target.id);
        }
    }
    // One tooltip at a time: with both lasers on the toolbar, the first
    // button's. It goes as soon as the laser leaves, and the panel shows
    // focus_tooltip instead while there is one.
    if (v.modal_prefix().empty()) {
        const auto hovered = std::find_if(v.controls.begin(), v.controls.end(), [&](const Control& c) {
            return c.enabled && toolbar_icon_button(c) && v.hovered_controls.contains(c.id);
        });
        if (hovered != v.controls.end()) {
            v.hover_tooltip = hovered->id;
        }
    }
    v.key_areas = key_areas(v);
    // Background Disabled: the laser passes between key groups, the keys
    // taking it as Extended key collision does whether or not it is on
    // (R380).
    if (settings_.background_surface == "disabled") {
        v.click_through = true;
        v.laser_key_areas = &all_key_areas(v);
        v.pointer_held = whole_case_held();
    }
    v.key_outlines = debug_card(options_) && debug_key_outlines_;
    // Between letters a press can start a swipe whenever one on a letter
    // would. With Extended key collision the letters' areas already reach
    // there, and a swipe starts where a press does.
    if (!v.key_areas && swipe_starts(keyboard_.modifiers()) &&
        (!dictation_open_ || (editor_editable() && !phrases_pending()))) {
        v.swipe_reach = &swipe_keyboard_->reach;
    }
    v.composition_hint = composition_hint(v);
    if (field_) {
        append_field_view(v);
    }
    if (editor_screen()) {
        const double width = editor_width(v);
        v.shortcut_editor.emplace().width = width;
        append_shortcut_editor(v);
    }
    append_shortcut_bar(v);
    return v;
}
void App::hold_laser(unsigned pointer, bool held) {
    // While any press that began on the keyboard goes on, the whole case
    // takes the laser, so a swipe past a block's edge stays on it (R380).
    // The mask follows through take_mask_change(), not a repaint (R386).
    if (held) {
        laser_presses_.insert(pointer);
    } else {
        laser_presses_.erase(pointer);
    }
}
bool App::whole_case_held() const {
    // The skin tone popup, left open after its press, holds the case too,
    // and so do the bar's Profiles menu and the open candidate list: a
    // click beside them closes them (down), as under the other Backgrounds,
    // instead of reaching the window behind while they stay open (R387).
    return !laser_presses_.empty() || (emoji_open_ && emoji_.popup_open()) || bar_menu_ ||
           (candidate_list_ && candidates_.open());
}
bool App::take_mask_change() {
    const bool held = settings_.background_surface == "disabled" && whole_case_held();
    return std::exchange(mask_held_, held) != held;
}
const std::vector<KeyArea>* App::key_areas(const PanelView& view) const {
    // The flick page keeps its gaps, and so do its picker and dictation mode.
    if (!settings_.extended_key_collision || flick_page(shown_layout())) {
        return nullptr;
    }
    return &all_key_areas(view);
}
const std::vector<KeyArea>& App::all_key_areas(const PanelView& view) const {
    // Hidden keys take no area, as if absent; Settings, which covers the
    // keys, does not count (hidden_key).
    const bool numpad = view.hide_numpad;
    const bool mic = !view.dictation_available && !view.dictation && !view.dictation_download;
    const bool script = !view.flick_script_key;
    if (!key_areas_ || key_areas_->layout != view.layout || key_areas_->rebuilt != layouts_rebuilt_ ||
        key_areas_->numpad_hidden != numpad || key_areas_->mic_hidden != mic ||
        key_areas_->script_hidden != script) {
        auto probe = view;
        probe.settings = false;
        std::vector<bool> absent;
        absent.reserve(view.layout->keys.size());
        for (const auto& key : view.layout->keys) {
            absent.push_back(hidden_key(probe, key));
        }
        key_areas_ =
            KeyAreasFor{view.layout, layouts_rebuilt_, numpad,
                        mic,         script,           framekeyboard::key_areas(*view.layout, absent)};
    }
    return key_areas_->areas;
}
bool App::scroll(unsigned pointer, double dx, double dy) {
    if (address_ || confirm_ != Confirm::None) {
        return false; // nothing under a popup scrolls
    }
    if (editor_screen()) {
        return editor_scroll(pointer, dx, dy);
    }
    if (settings_open_ && languages_) {
        return languages_scroll(pointer, dy); // Only the list under the laser.
    }
    if (settings_open_ && themes_) {
        return themes_scroll(pointer, dy);
    }
    if (!settings_open_) {
        if (const auto moved = bar_scroll(pointer, dx, dy)) {
            return *moved; // Over the bar or its menu, moved or not.
        }
    }
    if (candidates_.shown() && !settings_open_ && interaction_active_ && !dragging_ &&
        pointer_positions_.contains(pointer)) {
        const auto [x, y] = pointer_positions_.at(pointer);
        // The row only scrolls sideways; an up/down stick scrolls it too.
        if (candidates_.contains(x, y)) {
            const bool moved = candidates_.scroll(x, y, std::abs(dx) > std::abs(dy) ? dx : dy);
            dirty |= moved;
            return moved;
        }
    }
    if (dictation_open_ && !settings_open_ && interaction_active_ && !dragging_ &&
        pointer_positions_.contains(pointer) && std::isfinite(dy)) {
        const auto [x, y] = pointer_positions_.at(pointer);
        const auto v = geometry();
        if (v.dictation && v.dictation->bounds.contains(x, y)) {
            // One step is one line, as in a desktop editor.
            const double old = editor_scroll_;
            editor_scroll_ =
                std::clamp(editor_scroll_ + dy * editor_line_height(), 0.0, editor_scroll_limit());
            dirty |= editor_scroll_ != old;
            return editor_scroll_ != old;
        }
    }
    if (emoji_open_ && interaction_active_ && !dragging_ && pointer_positions_.contains(pointer)) {
        const auto [x, y] = pointer_positions_.at(pointer);
        // The grid only scrolls sideways; an up/down stick scrolls it too.
        if (!emoji_.scroll(x, y, std::abs(dx) > std::abs(dy) ? dx : dy)) {
            return false;
        }
        dirty = true;
        return true;
    }
    if (!settings_open_ || !interaction_active_ || dragging_ || !pointer_positions_.contains(pointer)) {
        return false;
    }
    const auto [x, y] = pointer_positions_.at(pointer);
    if (!settings_ui_.scroll(x, y, dx, dy)) {
        return false;
    }
    // A scroll must never put a different action under a held trigger.
    pressed_controls_.clear();
    hovered_.clear();
    dirty = true;
    return true;
}
bool App::move(unsigned pointer, double x, double y) {
    observe_japanese_context();
    observe_composition_focus();
    if (!interaction_active_) {
        return false;
    }
    if (!replaying_input_ && held_pointers_.contains(pointer)) {
        hold_input(HeldInput::pointer_event(HeldInput::Kind::Move, pointer, x, y));
        return false;
    }
    note_aiming(pointer, x, y);
    pointer_positions_[pointer] = {x, y};
    if (chips_drag_move(pointer, x)) {
        return false; // Scrolling recorded combinations: nothing under the laser counts.
    }
    if (editor_drag_move(pointer, x, y)) {
        return false; // a lifted row or button follows the laser
    }
    if (editor_drag_ && editor_drag_->pointer == pointer) {
        // Past a small dead zone the text follows the laser.
        if (!editor_drag_->scrolling && std::abs(y - editor_drag_->y) > 8) {
            editor_drag_->scrolling = true;
        }
        if (editor_drag_->scrolling) {
            const double scroll =
                std::clamp(editor_drag_->scroll - (y - editor_drag_->y), 0.0, editor_scroll_limit());
            if (scroll != editor_scroll_) {
                editor_scroll_ = scroll;
                dirty = true;
            }
        }
        return false;
    }
    if (swipe_track_ && swipe_track_->pointer == pointer) {
        swipe_move(x, y);
    }
    if (flick_track_ && flick_track_->pointer == pointer) {
        flick_move(x, y);
    }
    if (key_flick_ && key_flick_->pointer == pointer && key_flick_move(x, y)) {
        return true; // Pulled into a flick: VR ticks as for a new key.
    }
    if (languages_move(pointer, x, y) || themes_move(pointer, x, y)) {
        return false;
    }
    if (settings_open_ && settings_ui_.move(pointer, x, y)) {
        pressed_controls_.clear();
        hovered_.clear();
        dirty = true;
        return false;
    }
    // The picker gives no haptics: buzzing every emoji under a sweeping laser
    // turns into a constant rattle.
    if (emoji_open_) {
        dirty |= emoji_.move(pointer, x, y, monotonic_seconds()).redraw;
        if (emoji_.pressed(pointer)) {
            return false; // Scrolling or choosing a tone: keys under the laser don't count.
        }
    }
    if (candidates_.shown() || candidates_.pressed(pointer)) {
        dirty |= candidates_.move(pointer, x, y, monotonic_seconds()).redraw;
        if (candidates_.pressed(pointer)) {
            return false; // Scrolling or picking: keys under the laser don't count.
        }
    }
    if (bar_move(pointer, x)) {
        return false; // Dragging the bar sideways: nothing under the laser counts.
    }
    const auto v = input_view();
    HoverTarget target;
    // The shortcut bar and its menu lie over everything else they reach.
    if (const auto part = bar_hit(v, x, y)) {
        target = {HoverTarget::Kind::Bar, *part};
    }
    for (auto it = v.controls.rbegin();
         target.kind == HoverTarget::Kind::None && it != v.controls.rend(); ++it) {
        if (v.popup && it->style != ControlStyle::MenuItem &&
            it->action.kind != ControlKind::ScrollMenu) {
            continue;
        }
        if (const auto prefix = v.modal_prefix(); !prefix.empty() && !it->id.starts_with(prefix)) {
            continue; // a popup over Settings is modal
        }
        if (it->hit(x, y)) {
            target = {HoverTarget::Kind::Control, it->id};
            break;
        }
    }
    if (target.kind == HoverTarget::Kind::None) {
        if (const auto* key = renderer.hit_key(v, x, y)) {
            target = {HoverTarget::Kind::Key, key->id};
        }
    }
    if (target.kind == HoverTarget::Kind::None && v.dictation && !v.status.empty() &&
        dictation_status_bounds(v).contains(x, y)) {
        target = {HoverTarget::Kind::Status, {}};
    }
    if (hovered_[pointer] != target) {
        hovered_[pointer] = target;
        dirty = true;
        if (target.kind == HoverTarget::Kind::Bar && target.id.starts_with("button-") && !dragging_ &&
            !pointer_pressed(pointer) && v.shortcut_bar) {
            // A bar button the laser enters ticks as a key does, if it can act.
            const auto* bar = shown_profile();
            const auto index = static_cast<std::size_t>(std::stoul(target.id.substr(7)));
            return bar && index < bar->buttons.size() && shortcut_button_enabled(bar->buttons[index]);
        }
        if (target.kind == HoverTarget::Kind::Control && target.id.starts_with("shortcuts-popup-key-")) {
            return !pointer_pressed(pointer); // a mini key the laser enters ticks as a key does
        }
        return target.kind == HoverTarget::Kind::Key && !dragging_ &&
               !keyboard_.pointer_pressed(pointer) && !v.disabled_keys.contains(target.id);
    }
    return false;
}

namespace {
// Only these navigation commands depend on the highlighted choice. Zhuyin
// horizontal movement changes the reading cursor independently of the row.
bool navigates_choice(std::string_view code, bool zhuyin) {
    if (code == "ArrowUp" || code == "ArrowDown") {
        return true;
    }
    return zhuyin ? code == "Space" || code == "Escape"
                  : code == "Home" || code == "End" || code == "ArrowLeft" || code == "ArrowRight";
}
} // namespace

bool App::down(unsigned pointer, double x, double y, double now) {
    const auto pressed_chip = chinese_chip_press();
    observe_japanese_context();
    observe_composition_focus(true);
    // An app identity can arrive on this very press. Only a fresh press
    // on a settled row owns a label. Replays already belong to the queue.
    CjkComposer::NumberedRow previous_row;
    const bool bind = cjk_ && !replaying_input_ && !chinese_wait_ && !japanese_holding() &&
                      !key_flick_ && !swipe_track_ && !local_text() && !candidate_list_;
    observe_table_context(bind ? &previous_row : nullptr);
    discard_lost_chip_input();
    // Observing the target can itself invalidate the chip. This press
    // cannot authorize a conversion from the replacement row.
    if (pressed_chip && pressed_chip != candidates_.press_id()) {
        return false;
    }
    if (dragging_ || !interaction_active_) {
        return false;
    }
    // A press on the panel takes SteamVR's laser, whatever it presses
    // (cancel_pointer): Shift, a gap or a button as much as a letter.
    last_presser_ = pointer;
    hold_laser(pointer, true);
    std::optional<std::string> candidate;
    if (!previous_row.choices.empty()) {
        const auto view = input_view();
        const auto* key = renderer.hit_key(view, x, y);
        if (key && key->action_kind == ActionKind::Key) {
            const auto& code = key->action;
            const auto mods = keyboard_.modifiers();
            const bool plain = mods.empty();
            const bool zhuyin = previous_row.zhuyin_chooser;
            const bool navigate = navigates_choice(code, zhuyin) &&
                                  (plain || (!zhuyin && std::all_of(mods.begin(), mods.end(), [](int m) {
                                       return m == KEY_LEFTSHIFT || m == KEY_RIGHTSHIFT;
                                   })));
            std::optional<std::size_t> slot;
            if (plain && code.size() == 6 && code.starts_with("Digit") && code.back() >= '1' &&
                code.back() <= '5') {
                slot = static_cast<std::size_t>(code.back() - '1');
            } else if (navigate || (plain && (zhuyin ? code == "Enter" || code == "NumpadEnter"
                                                     : code == "Space"))) {
                slot = previous_row.highlighted;
            }
            if (slot) {
                candidate =
                    *slot < previous_row.choices.size() ? previous_row.choices[*slot] : std::string{};
            }
        }
    }
    if (!candidate && hold_press(pointer, x, y, now)) {
        return true; // Replay it in order once conversion finishes.
    }
    active_at_ = mozc_clock_;
    move(pointer, x, y);
    // A button dropped on another profile waits for Move or Copy: a press
    // anywhere else closes the popover, the button back in its place, and
    // does nothing more.
    if (carry_ && editor_screen() &&
        !(hovered_[pointer].kind == HoverTarget::Kind::Control &&
          hovered_[pointer].id.starts_with("shortcuts-carry-"))) {
        carry_.reset();
        pressed_controls_.erase(pointer);
        dirty = true;
        return false;
    }
    // While one hand presses a row, a button, a step or recorded chips, as
    // soon as the press, before it lifts, or holds a wait's or Repeat's − or
    // +, the editor waits for it: another hand's press could change the
    // selection the drag or the repeat acts on (R335).
    if (editor_screen() && ((shortcut_drag_ && shortcut_drag_->pointer != pointer) ||
                            (chips_drag_ && chips_drag_->pointer != pointer) ||
                            (value_repeat_ && value_repeat_->pointer != pointer))) {
        return false;
    }
    const auto v = input_view();
    const auto* hit = renderer.hit_key(v, x, y);
    // Any press but ↶ ends the chance to bring the last phrase back, except
    // a key pressed while the other hand holds ↶: ↶ was pressed first, and
    // press_key() lets it act before the key.
    if ((!hit || hit->action_kind != ActionKind::Flick || hit->action != flick_undo_slot) &&
        !(hit && undo_held(pointer))) {
        reopen_.reset();
    }
    // While ↶'s Backspaces are on their way, candidates wait too (keys wait
    // in press_key()): the reading comes back first, in the mode it left.
    finish_reopen();
    if (reopening_ && candidates_.contains(x, y)) {
        return false;
    }
    if (settings_open_ && languages_ && !address_ && confirm_ == Confirm::None) {
        languages_press(pointer, x, y);
    }
    if (settings_open_ && themes_ && !address_ && confirm_ == Confirm::None) {
        themes_press(pointer, x, y);
    }
    if (settings_open_ && !address_ && confirm_ == Confirm::None && !languages_ && !themes_ &&
        settings_ui_.down(pointer, x, y)) {
        pressed_controls_.clear();
        dirty = true;
        return false;
    }
    if (v.popup && !v.popup->contains(x, y)) {
        settings_ui_.close_popup();
        pressed_controls_.clear();
        hovered_.clear();
        dirty = true;
        return false; // Dismissal consumes the click instead of hitting through.
    }
    // The bar's open menu closes on a click outside it, which it consumes;
    // the picker's own button closes it on release.
    if (bar_menu_) {
        const auto& hit = hovered_[pointer];
        const bool inside = hit.kind == HoverTarget::Kind::Bar &&
                            (hit.id == "menu" || hit.id == "manage" || hit.id == "picker" ||
                             hit.id.starts_with("row-") || hit.id.starts_with("assign-"));
        if (!inside) {
            bar_menu_ = false;
            pressed_controls_.clear();
            dirty = true;
            return false;
        }
    }
    if (hovered_[pointer].kind == HoverTarget::Kind::Bar) {
        return bar_down(pointer, hovered_[pointer].id, x, now);
    }
    // The open candidate list takes the laser, as a dropdown does: a
    // candidate, tone button or ∧ takes the press, anything else only closes the list,
    // choosing nothing.
    if (candidate_list_ && candidates_.open() && !candidates_.contains(x, y) &&
        std::none_of(v.controls.begin(), v.controls.end(), [&](const Control& c) {
            return (c.action.kind == ControlKind::CandidateList ||
                    c.action.kind == ControlKind::PinyinTone) &&
                   c.bounds.contains(x, y);
        })) {
        // The menu's own margin, around the lines, is still the menu.
        const auto strip = candidates_.view();
        const auto& list = *strip.list;
        if (Rect{list.x - 8, list.y, list.width + 16, list.height + 8}.contains(x, y)) {
            return false;
        }
        candidate_list_ = false;
        sync_candidates();
        pressed_controls_.clear();
        hovered_.clear();
        dirty = true;
        return false;
    }
    // A press anywhere but the candidates and their ∨ ends what a commit
    // offered next.
    if (follow_up_ && !candidates_.contains(x, y) &&
        std::none_of(v.controls.begin(), v.controls.end(), [&](const Control& c) {
            return c.action.kind == ControlKind::CandidateList && c.bounds.contains(x, y);
        })) {
        follow_up_.reset();
        sync_candidates();
    }
    // A press on recorded combinations may drag them sideways.
    if (hovered_[pointer].kind != HoverTarget::Kind::Control && chips_press(pointer, x, y)) {
        return false;
    }
    if (hovered_[pointer].kind == HoverTarget::Kind::Control) {
        const auto control =
            std::find_if(v.controls.rbegin(), v.controls.rend(),
                         [&](const Control& item) { return item.id == hovered_[pointer].id; });
        if (control != v.controls.rend()) {
            pressed_controls_[pointer] = {control->id, control->action};
            if (editor_screen()) {
                editor_press(pointer, control->id, x, y); // a row or button may be dragged
            }
            if (control->id.starts_with("shortcuts-step-minus-") ||
                control->id.starts_with("shortcuts-step-plus-") ||
                control->id == "shortcuts-count-minus" || control->id == "shortcuts-count-plus") {
                // A wait's or Repeat's − and + step on press, and on while
                // held, as a key repeats.
                pressed_controls_[pointer].action = {};
                action(control->action);
                value_repeat_ = ValueRepeat{pointer, control->id, control->action, now + .4};
                return false;
            }
            if (control->id.starts_with("shortcuts-popup-key-")) {
                // The mini keyboard's keys act on press, as keys do, and feel
                // like them; the release only ends the press.
                pressed_controls_[pointer].action = {};
                popup_key(control->id.substr(std::string_view("shortcuts-popup-key-").size()), pointer,
                          now);
                return true;
            }
            if (control->id.starts_with("address-")) {
                // The popup's keys act on press, Enter included; the release
                // only ends the press.
                pressed_controls_[pointer].action = {};
                const auto key = control->action.value;
                action(control->action);
                if (address_ && (key == "backspace" || key == "left" || key == "right")) {
                    address_repeat_ = AddressRepeat{pointer, key, now + .5};
                }
            }
        }
        return false;
    }
    // Open skin tones take the click anywhere in the picker, keys included:
    // one on a tone types it, any other only closes them.
    if (emoji_open_ && (emoji_.contains(x, y) || emoji_.popup_open())) {
        dirty |= emoji_.down(pointer, x, y, now).redraw;
        return false;
    }
    // Japanese candidates, also over the dictation editor's foot; none under
    // the shortcut editor (R333).
    if (!shortcut_editor_ && candidates_.contains(x, y)) {
        dirty |= candidates_.down(pointer, x, y, now).redraw;
        return false;
    }
    if (dictation_open_ && !settings_open_ && v.dictation && v.dictation->bounds.contains(x, y)) {
        if (!sending_ && !confirm_discard_ && !editor_drag_) {
            // Swiping over a notice can scroll, but a tap cannot edit text behind it.
            editor_drag_ =
                EditorDrag{pointer, x, y, editor_scroll_, editor_viewport(*v.dictation).contains(x, y)};
        }
        return false;
    }
    if (const auto* key = renderer.hit_key(v, x, y)) {
        return press_key(pointer, key, x, y, now, v, false, std::move(candidate));
    }
    // A miss between letters can still start a swipe. It is no key press:
    // no haptic, and a tap there types nothing.
    if (const auto* key = renderer.swipe_key(v, x, y)) {
        press_key(pointer, key, x, y, now, v, true);
    }
    return false;
}

// A key pressed on the keyboard.
bool App::press_key(unsigned pointer, const Key* key, double x, double y, double now, const PanelView& v,
                    bool gap, std::optional<std::string> candidate) {
    // This down has already left the queue. Finishing the other hand's
    // mode gesture may change the page before the down reaches the keys.
    if (replaying_input_ && flick_track_ && flick_track_->pointer != pointer &&
        flick_track_->slot == flick_mode_slot) {
        const auto page = flick_mode();
        finish_flick();
        if (page != flick_mode()) {
            return false;
        }
    }
    // Finishing the other hand's tap can enable Send. Only a key that was
    // already enabled at the original press can start a gesture.
    if (key->action_kind == ActionKind::Dictation && v.disabled_keys.contains(key->id)) {
        return false;
    }
    stop_shortcut_run("a key was pressed"); // Any key stops a button's run.
    if (undo_held(pointer)) {
        finish_flick(); // In press order, as for any held flick below.
    }
    // While ↶'s Backspaces are on their way, every key waits, the band's
    // arrows too: the reading comes back first, where it was.
    finish_reopen();
    if (reopening_) {
        return false;
    }
    if (replay_suppress_plain_tap_ && keyboard_.modifiers().empty()) {
        // An earlier queued Shift has now had its turn. Without it, only
        // a pull can turn this competing tap into an independent symbol.
        // The empty choice makes a plain release a no-op.
        return key_flick_key(*key, {}) &&
               key_flick_down(pointer, *key, x, y, now, {}, false, std::string{});
    }
    if (dictation_open_) {
        return dictation_down(pointer, *key, x, y, now, gap);
    }
    if (field_) {
        return field_down(pointer, *key, x, y, now, gap); // nothing reaches the app
    }
    if (sink_on() && !host_.context && !(direct_active() && key->action == "Escape")) {
        return false; // Esc may still discard a paused phrase without a field.
    }
    // Taps and flicks type on release, so the other hand often presses
    // before this one lets go. A character it holds types first, in press
    // order, before anything this press opens or sends, such as dictation or
    // a retried phrase.
    const bool recheck = cjk_ && options_.background_chinese && (key_flick_ || swipe_track_);
    finish_held_taps(pointer);
    // Finishing the other hand's tap may have started a new conversion
    // after down() checked. Keep this press and its release in the same FIFO,
    // with the original timing and the usual target/cancellation checks.
    if (recheck && hold_press(pointer, x, y, now)) {
        return true;
    }
    if (direct_active() && key->action_kind == ActionKind::Key && key->action == "Escape") {
        // Esc stops Type as I speak, dropping what is not yet typed, and
        // is not sent.
        if (keyboard_.pointer_pressed(pointer) || !keyboard_.down(pointer, *key, now, true, 0)) {
            return false;
        }
        stop_direct("dictation.stopped");
        return true;
    }
    if (direct_blocked_ && key->action_kind == ActionKind::Key && key->action == "Enter") {
        // Tries the refused phrase again; this Enter is not sent.
        if (keyboard_.pointer_pressed(pointer) || !keyboard_.down(pointer, *key, now, true, 0)) {
            return false;
        }
        // Enter stays local while Steam owns the keys. A disabled queue
        // admits local presses, but it cannot authorize a later retry.
        if (!direct_retry_target()) {
            return true;
        }
        // The click that stopped the phrases can also have stopped text
        // queued before them: its rest goes first, and they follow it. Until
        // it can go, as while Steam's page has the keys, they wait with it.
        if (output_.retry_available() && !retry_output()) {
            return true;
        }
        // A guarded native paste can fail before its trigger, leaving no
        // queue retry. A deliberate Enter clears that empty failed run too.
        if (!output_.admit(true, now)) {
            return true;
        }
        direct_rest_.collect();
        if (!direct_rest_.text.empty()) {
            direct_waiting_.push_front(std::move(direct_rest_.text));
        }
        direct_rest_ = {};
        direct_blocked_ = false;
        direct_focus_pause_ = nullptr;
        direct_request_ = native_request_;
        direct_destination_ = output_.focus(); // The user chose where the rest goes.
        status_.clear();
        flush_direct(now);
        return true;
    }
    if (key->action_kind == ActionKind::Dictation) {
        return dictation_key_down(pointer, *key, now);
    }
    if (key->action_kind == ActionKind::Flick) {
        return !v.disabled_keys.contains(key->id) && flick_down(pointer, *key, x, y, now);
    }
    if (key->action_kind == ActionKind::Emoji) {
        // A local press that acts on release, like a toolbar button.
        if (emoji_key_pointer_ || v.disabled_keys.contains(key->id) ||
            keyboard_.pointer_pressed(pointer) || !keyboard_.down(pointer, *key, now, true, 0)) {
            return false;
        }
        emoji_key_pointer_ = pointer;
        dirty = true;
        return true;
    }
    const auto modifiers = keyboard_.modifiers();
    // Pinyin swipes feed the composer.
    // While a word list loads, letters type as without swipe: a swipe would
    // make the next key wait for the whole load on the VR thread.
    if (swipes(*key, modifiers)) {
        const bool down = swipe_down(pointer, *key, x, y, now, modifiers, gap);
        if (down && !gap) {
            clear_passing_status(); // A letter tapped or swiped: typing again.
        }
        return down;
    }
    if (gap) {
        return false;
    }
    // Any other key ends the swiped word: deliver it first, then forget its alternatives.
    if (swipe_track_ && swipe_track_->pointer != pointer) {
        return false; // Only one pointer types while another is swiping.
    }
    const double edit_time = finish_swipe_for_key(now);
    if (const auto deleted = delete_swiped_word(pointer, *key, edit_time)) {
        return *deleted;
    }
    const auto space_before = leave_swiped_word(*key);
    const bool after_swipe = space_before == SwipeSpace::Swiped;
    if (key_flick_key(*key, modifiers)) {
        return key_flick_down(pointer, *key, x, y, now, modifiers, after_swipe, std::move(candidate));
    }
    if (candidate) {
        // Without Pull for Shift the choice acts on press. The ordinary
        // pointer release still owns the key, even if conversion waits.
        if (!backend_ready_ || !keyboard_.down(pointer, *key, now, true, 0)) {
            return false;
        }
        KeyFlickTrack tap;
        tap.pointer = pointer;
        tap.key = key->id;
        tap.modifiers = modifiers;
        tap.candidate = std::move(candidate);
        tap.private_conversion = private_conversion_press();
        type_key_flick(std::move(tap));
        dirty = true;
        return true;
    }
    const bool ime_local = japanese_key(*key, false, modifiers) || cjk_key(*key, false, modifiers);
    const bool text_local = !ime_local && text_key(*key, modifiers);
    // A Hangul letter may finish a syllable, which goes to the target at once.
    const bool sends_text = (text_local && key->action != "CapsLock" && key->action != "NumLock") ||
                            hangul_key(*key, modifiers) || punctuation_key(*key, modifiers);
    const bool cancel_accent = unicode_mode() && keymap_->composing() &&
                               (key->action == "Escape" || key->action == "Backspace");
    const bool retry_text = output_.retry_available() && key->action == "Enter";
    // Cut, Copy and Paste take the target's own keys, such as a terminal's,
    // chosen once at the press: a focus change while held releases exactly
    // what went down. Where no key reaches the clipboard, as in xterm, any
    // key would reach its program instead, so the press stays local.
    std::optional<EditChord> chord;
    if (key->action_kind == ActionKind::Shortcut) {
        chord = edit_chord(edit_action(key->action), edit_keys());
    }
    const bool silent_shortcut = chord && !chord->sends();
    const bool local = ime_local || text_local || cancel_accent || retry_text || silent_shortcut;
    // Korean's Esc goes to the target, dropping the open syllable on its way.
    const bool hangul_escape = key->action == "Escape" && cjk_ && !cjk_->chinese();
    if (!backend_ready_ || keyboard_.pointer_pressed(pointer)) {
        return false;
    }
    // Without a target the key still moves, but sends nothing.
    if (key->action_kind == ActionKind::Shortcut || !is_modifier(key_code(key->action))) {
        if ((!local || sends_text) && !retry_text) {
            refuse_without_target(now);
        }
    }
    if (!output_.admit((!local || sends_text) && !retry_text, now)) {
        if (hangul_escape) {
            cjk_->cancel_open(); // Esc can't go now, but the syllable still goes.
        }
        update_output_status();
        dirty = true;
        return false;
    }
    const bool num_dependent = key->action == "NumpadDecimal" ||
                               (key->action.starts_with("Numpad") && key->action.size() == 7 &&
                                g_ascii_isdigit(key->action.back()));
    if (!unicode_mode() && num_dependent && output_.enabled()) {
        // Never guess a native target's lock state or blindly toggle it at
        // launch. Wait for feedback before forwarding a lock-dependent key.
        const auto target_num = output_.num_lock_state();
        if (target_num && native_num_requested_ == target_num) {
            native_num_requested_.reset();
        }
        if (native_num_requested_ || !target_num || *target_num != keyboard_.num()) {
            if (target_num && !native_num_requested_) {
                output_.send(KEY_NUMLOCK, 1);
                output_.send(KEY_NUMLOCK, 0);
                native_num_requested_ = !*target_num;
            }
            status_ = tr("status.num-lock-wait");
            dirty = true;
            return false;
        }
    }
    const bool sends_action =
        key->action_kind == ActionKind::Shortcut || !is_modifier(key_code(key->action)) || !key->sticky;
    if (hangul_escape) {
        // Esc goes to the target, which may close a chat with it. The open
        // syllable, unfinished, is dropped rather than typed for the user;
        // syllables the target refused before still go in ahead of the Esc.
        cjk_->cancel_open();
    }
    // Enter's retry goes first and leaves an open reading as it is: what it
    // resends was typed before the reading.
    // Chinese punctuation, composed locally, still follows the reading this way.
    if ((!ime_local || punctuation_key(*key, modifiers)) && !retry_text &&
        (!composition_.empty() || (cjk_ && !cjk_->empty())) && sends_action) {
        // Commit before either native events or ordinary Unicode text. Spaces,
        // digits and punctuation must not overtake the unfinished IME word.
        try {
            commit_japanese();
            commit_cjk();
        } catch (const std::exception& error) {
            status_ = tr(error);
        }
        dirty = true;
        if (!composition_.empty() || (cjk_ && !cjk_->empty())) {
            return false; // Failed commit must not lose text or change the target.
        }
        // This key follows the phrase, so nothing offered after it applies.
        follow_up_.reset();
        if (!output_.admit(!local || sends_text, now)) {
            update_output_status();
            return false; // The preedit commit may have filled the final queue slot.
        }
    }
    // Capture the symbol before a tapped Shift/AltGr is consumed by down().
    const auto symbol = text_local ? keymap_->symbol(*key, modifiers, keyboard_.caps(), keyboard_.num())
                                   : XKB_KEY_NoSymbol;
    // A matching desktop key can stay physically down (for games
    // and normal desktop repeat). Keep composition, unmatched characters and
    // generated words on the Unicode path. The two routes are exclusive.
    const bool physical =
        options_.input == InputBackend::DesktopPortal && !local_text() && text_output_ == &output_ &&
        text_local && sends_text && !after_swipe && !keymap_->composing() &&
        std::all_of(modifiers.begin(), modifiers.end(),
                    [](int c) { return c == KEY_LEFTSHIFT || c == KEY_RIGHTSHIFT; }) &&
        !retry_text && !cancel_accent && symbol >= XKB_KEY_space && symbol <= XKB_KEY_asciitilde &&
        output_.matches_plain_key(key_code(key->action), symbol, modifiers);
    const bool old_num = keyboard_.num();
    const int code = physical ? key_code(key->action)
                     : local  ? ime_press_code(*key)
                     : chord  ? chord_code(*chord)
                              : native_code(*key, modifiers);
    const auto typing_target = output_.focus(); // Before text or Backspace can change focus.
    const WordOutput word_output(output_, sends_text || key->action == "Backspace"
                                              ? begin_word_delivery(typing_target)
                                              : nullptr);
    const bool accepted =
        keyboard_.down(pointer, *key, now, local && !physical, code, !latin_toggle(*key),
                       chord ? std::optional(chord->modifiers) : std::nullopt);
    if (accepted) {
        clear_passing_status(); // Typing again: the wait it asked for is over.
        if (!(key->action_kind == ActionKind::Key && is_modifier(key_code(key->action)))) {
            after_digit_ = false; // A latched Shift waits with it, for 10:30.
        }
        try {
            if (retry_text) {
                retry_output();
            } else if (ime_local) {
                japanese_key(*key, true, modifiers);
                cjk_key(*key, true, modifiers);
                start_reading_repeat(pointer, *key, modifiers, now);
            } else if (cancel_accent) {
                keymap_->cancel_compose();
                status_.clear();
            } else if (sends_text) {
                const auto text = keymap_->compose(symbol);
                // The space goes on its own, so a held key repeats only its text.
                const bool spaced = space_after_swipe(after_swipe, text);
                if (spaced && !room_for_space(text)) {
                    swipe_space_ = space_before; // neither went: the next try takes the space
                } else {
                    after_digit_ = text.size() == 1 && g_ascii_isdigit(text[0]);
                    if (preview_input()) {
                        status_.clear();
                    } else if (!physical) {
                        if (spaced) {
                            text_output_->spaced_text(text, pointer, now, swipe_target_);
                        } else {
                            text_output_->text_press(pointer, text, now);
                        }
                    }
                    track_typed(spaced ? " " + text : text, typing_target);
                    held_keys_[pointer] = HeldKey{now}; // It repeats while held.
                    if (keymap_->composing()) {
                        status_ = tr("status.accent-pending");
                    }
                    // A dead key types nothing yet: what follows it still
                    // follows what came before.
                    if (text.empty() && keymap_->composing()) {
                        swipe_space_ = space_before;
                    } else {
                        set_swipe_space(typed_space(text), typing_target);
                    }
                }
            } else if (!local &&
                       !(key->action_kind == ActionKind::Key && is_modifier(key_code(key->action)))) {
                // A latched Shift or AltGr belongs to the accented letter
                // that follows, so only other keys end a pending accent.
                keymap_->cancel_compose();
                status_.clear();
                // The word being typed: Backspace shortens it, and any other
                // key, as an arrow, Tab or a shortcut, may leave it; Enter
                // forgets it unlearned too, as a single-line field keeps its
                // text with no line break for Backspace to take back, or
                // clears it.
                const bool plain = std::none_of(modifiers.begin(), modifiers.end(), [](int held) {
                    return held != key_code("ShiftLeft") && held != key_code("ShiftRight");
                });
                if (plain && key->action_kind == ActionKind::Key && key->action == "Backspace") {
                    track_backspace(typing_target);
                    set_swipe_space(typed_space(typed_text_), typing_target);
                    held_keys_[pointer] = HeldKey{now};
                } else {
                    lose_word();
                }
            }
        } catch (const std::exception& error) {
            status_ = tr(error);
        }
        if (keyboard_.num() != old_num) {
            settings_.num_lock = keyboard_.num();
            save();
        }
    }
    update_output_status();
    dirty |= accepted;
    return accepted;
    return false;
}
bool App::up(unsigned pointer, double x, double y) {
    observe_japanese_context();
    observe_composition_focus();
    hold_laser(pointer, false);
    if (!replaying_input_ && held_pointers_.contains(pointer)) {
        hold_input(HeldInput::pointer_event(HeldInput::Kind::Up, pointer, x, y));
        held_pointers_.erase(pointer);
        return true;
    }
    observe_table_context();
    if (address_repeat_ && address_repeat_->pointer == pointer) {
        address_repeat_.reset();
    }
    if (reading_repeat_ && reading_repeat_->pointer == pointer) {
        reading_repeat_.reset();
    }
    if (popup_repeat_ && popup_repeat_->pointer == pointer) {
        popup_repeat_.reset();
    }
    if (!interaction_active_) {
        return false;
    }
    // A mini key's release: it acted on press; this is its release haptic and pop.
    if (const auto pressed = pressed_controls_.find(pointer);
        pressed != pressed_controls_.end() && pressed->second.id.starts_with("shortcuts-popup-key-")) {
        pressed_controls_.erase(pressed);
        move(pointer, x, y);
        dirty = true;
        return true;
    }
    if (bar_press_ && bar_press_->pointer == pointer) {
        move(pointer, x, y); // Where it was let go: over the same part, it acts.
        return bar_up(pointer);
    }
    if (chips_drag_ && chips_drag_->pointer == pointer) {
        chips_drag_.reset();
        move(pointer, x, y);
        return false;
    }
    if (editor_drag_up(pointer)) {
        pressed_controls_.erase(pointer); // a drag's release clicks nothing
        move(pointer, x, y);
        return false;
    }
    if (editor_drag_ && editor_drag_->pointer == pointer) {
        const auto drag = *std::exchange(editor_drag_, std::nullopt);
        // A tap places the cursor, unless the editor is locked: listening,
        // sending, asking or showing a phrase. Retire a stale tap if the
        // other hand has since started conversion or queued a selection.
        if (!drag.scrolling && drag.on_text && editor_editable() && !chinese_input_pending()) {
            // A notice can also appear between the press and release.
            const auto current = geometry();
            if (!current.dictation || !editor_viewport(*current.dictation).contains(drag.x, drag.y)) {
                return false;
            }
            if (!commit_composition()) {
                return false; // Keep the reading anchored where it was typed.
            }
            finish_swipe(true); // A swiped word stays there too.
            discard_swipe();
            swipe_space_ = SwipeSpace::None; // the cursor moved away from it
            const auto v = geometry();
            const auto area = editor_text_area(v);
            const auto index = editor_index_at(v, drag.x - area.x, drag.y - area.y + drag.scroll);
            const auto mods = keyboard_.modifiers();
            if (mods.contains(key_code("ShiftLeft")) || mods.contains(key_code("ShiftRight"))) {
                editor_.select_to(index);
                keyboard_.use_modifiers();
            } else {
                editor_.set_cursor(index);
            }
            editor_goal_x_.reset();
            follow_cursor();
            dirty = true;
        }
        return false;
    }
    if (languages_release(pointer) || themes_release(pointer)) {
        return false;
    }
    if (settings_open_ && settings_ui_.up(pointer)) {
        pressed_controls_.erase(pointer);
        dirty = true;
        return false;
    }
    if (emoji_open_ && emoji_.pressed(pointer)) {
        const auto event = emoji_.up(pointer, x, y, monotonic_seconds());
        apply_emoji_event(event);
        move(pointer, x, y);
        return false;
    }
    if (candidates_.pressed(pointer)) {
        const auto press = candidates_.press_id();
        const auto event = candidates_.up(pointer, x, y, monotonic_seconds());
        dirty |= event.redraw;
        // The other hand may have queued a selection since this chip was pressed.
        if (event.chosen && !chinese_wait_) {
            pick_candidate(*event.chosen, press);
        }
        if (press && waiting_chip_ == press && confirmed_chip_ == press) {
            waiting_chip_ = 0;
            // Zhuyin or a partial choice may start another lookup. The
            // regular replay path checks it before admitting each command.
            replay_input();
        } else {
            discard_lost_chip_input();
        }
        move(pointer, x, y);
        return false;
    }
    if (swipe_track_ && swipe_track_->pointer == pointer) {
        return swipe_up(pointer, x, y);
    }
    if (flick_track_ && flick_track_->pointer == pointer) {
        return flick_up(pointer, x, y);
    }
    if (key_flick_ && key_flick_->pointer == pointer) {
        key_flick_move(x, y);
        finish_key_flick();
        move(pointer, x, y);
        return true;
    }
    const bool key_released = keyboard_.up(pointer);
    held_keys_.erase(pointer); // its repeats end with it, whatever the pointer presses next (R456)
    move(pointer, x, y);
    if (editor_repeat_ && editor_repeat_->pointer == pointer) {
        editor_repeat_.reset();
    }
    if (dictation_press_ && dictation_press_->pointer == pointer) {
        const auto press = std::exchange(dictation_press_, std::nullopt);
        const auto& hovered = hovered_[pointer];
        const auto view = input_view();
        const auto key =
            std::find_if(view.layout->keys.begin(), view.layout->keys.end(),
                         [&](const Key& k) { return k.id == hovered.id && press->matches(k, *this); });
        if (hovered.kind == HoverTarget::Kind::Key && key != view.layout->keys.end() &&
            !view.disabled_keys.contains(key->id)) {
            dictation_key_up(*key, press->destination);
        }
    }
    if (emoji_key_pointer_ == pointer) {
        emoji_key_pointer_.reset();
        const auto& hovered = hovered_[pointer];
        if (hovered.kind == HoverTarget::Kind::Key && emoji_key(hovered.id)) {
            if (emoji_open_) {
                close_emoji();
            } else {
                open_emoji();
            }
        }
    }
    const auto it = pressed_controls_.find(pointer);
    if (it != pressed_controls_.end()) {
        const auto pressed = it->second;
        pressed_controls_.erase(it);
        if (hovered_[pointer] == HoverTarget{HoverTarget::Kind::Control, pressed.id}) {
            try {
                action(pressed.action);
            } catch (const std::exception& error) {
                status_ = tr(error);
            }
        }
    }
    dirty = true;
    return key_released;
}

// SteamVR may already be watching this trigger off the panel. When the
// repeat ends, that watch ends too, so there may never be an up event.
template <class Repeat> void App::stop_local_repeat(std::optional<Repeat>& repeat) {
    if (!repeat) {
        return;
    }
    const auto pointer = repeat->pointer;
    repeat.reset();
    keyboard_.cancel_pointer(pointer);
    held_keys_.erase(pointer);
    hold_laser(pointer, false);
    dirty = true;
}

void App::cancel_pointer(unsigned pointer, bool clicked) {
    if (clicked) {
        // A changed caret invalidates the waiting edit even if this pointer's
        // down is itself queued. Do not replay that down before the cancel.
        cancel_swipe_followups();
        // Invalidate pending pair links before a held Japanese event can defer
        // its cancellation. Individual confirmed selections can still learn.
        break_japanese_adjacency();
        output_.cancel_caret_edits();
        if (reading_repeat_ && reading_repeat_->swipe) {
            stop_local_repeat(reading_repeat_);
        }
        discard_word_learning();
        reopening_.reset(); // Its reading cannot return at a new caret.
    }
    hold_laser(pointer, false);
    if (!replaying_input_ && held_pointers_.contains(pointer)) {
        auto input = HeldInput::pointer_event(HeldInput::Kind::Cancel, pointer);
        input.clicked = clicked;
        hold_input(std::move(input));
        held_pointers_.erase(pointer);
        return;
    }
    if (editor_drag_ && editor_drag_->pointer == pointer) {
        editor_drag_.reset();
    }
    if (bar_press_ && bar_press_->pointer == pointer) {
        if (bar_press_->deferred) {
            bar_press_->deferred->canceled = true;
        }
        bar_press_.reset(); // A press that left the panel does nothing.
    }
    if (chips_drag_ && chips_drag_->pointer == pointer) {
        chips_drag_.reset();
    }
    if (shortcut_drag_ && shortcut_drag_->pointer == pointer) {
        shortcut_drag_.reset(); // A row or button carried off the panel stays where it was put.
    }
    if (address_repeat_ && address_repeat_->pointer == pointer) {
        address_repeat_.reset();
    }
    if (reading_repeat_ && reading_repeat_->pointer == pointer) {
        reading_repeat_.reset();
    }
    if (swipe_track_ && swipe_track_->pointer == pointer) {
        swipe_track_.reset();
    }
    // The laser left the keyboard: the field's cursor may move before it
    // comes back. Unless the other hand pressed the panel since, any key,
    // Shift and a gap included, which took SteamVR's laser: the word, the
    // space the next word takes and a word the other hand swiped go on.
    // SteamVR's cancel can come a quarter second late, after a quick tap was
    // let go, so a press since counts as much as one held now. A click off
    // the keyboard may move the cursor whichever hand typed, so it always
    // ends them; so does a cancel of the hand that pressed last, as when the
    // other hand takes the laser to click the app.
    const bool other_hand =
        !clicked && (other_hand_on_keys(pointer) || (last_presser_ && *last_presser_ != pointer) ||
                     (chinese_chip_press() && !candidates_.pressed(pointer)));
    if (!other_hand) {
        // This also cancels every candidate capture. A laser handoff only
        // retires the departing pointer below and keeps acknowledged text.
        cancel_swipe_followups();
        clear_table_context();
        lose_word();
        if (key_flick_) {
            key_flick_->after_swipe = false; // the other hand's held key: no space at a new cursor
        }
    }
    if (flick_track_ && flick_track_->pointer == pointer) {
        flick_track_.reset(); // A flick that left the panel types nothing.
    }
    if (key_flick_ && key_flick_->pointer == pointer) {
        key_flick_.reset(); // As a Japanese flick: nothing.
    }
    held_keys_.erase(pointer);
    // The laser may now click elsewhere in the target, so replacing is unsafe,
    // and the next swiped word may start a new field without a space. A word
    // still being decoded is discarded when ready (Pinyin still composes).
    discard_swipe();
    if (!other_hand) {
        swipe_space_ = SwipeSpace::None;
    }
    if (swipe_waiting_ && !other_hand) {
        swipe_detached_ = true;
    }
    settings_ui_.cancel_pointer(pointer);
    candidates_.cancel_pointer(pointer);
    discard_lost_chip_input();
    // The laser may click into the field next, moving the cursor: ↶, what
    // may follow the phrase and the next phrase's pair all end. A laser that
    // only points away with its trigger at rest is not canceled while they
    // exist (holds_typing_state), so they last until a pull or the other hand.
    reopen_.reset();
    follow_up_.reset();
    last_commit_.reset();
    if (languages_ && languages_->drag && languages_->drag->pointer == pointer) {
        languages_->drag.reset();
    }
    if (themes_ && themes_->drag && themes_->drag->pointer == pointer) {
        themes_->drag.reset();
    }
    emoji_.cancel_pointer(pointer);
    if (emoji_key_pointer_ == pointer) {
        emoji_key_pointer_.reset();
    }
    if (dictation_press_ && dictation_press_->pointer == pointer) {
        dictation_press_.reset();
    }
    if (editor_repeat_ && editor_repeat_->pointer == pointer) {
        editor_repeat_.reset();
    }
    pointer_positions_.erase(pointer);
    keyboard_.cancel_pointer(pointer);
    pressed_controls_.erase(pointer);
    hovered_.erase(pointer);
    dirty = true;
}
void App::cancel(bool discard_composition, const char* run_end) {
    end_input(discard_composition, true, run_end);
}
void App::release_input(bool discard_composition) {
    end_input(discard_composition, false);
}
void App::desktop_pointer_changed() {
    // A laser switch ends captures, not a composition or a queued commit.
    // Pump first so a portal reset or an activation still cancels stale input.
    const auto before = output_.focus();
    refresh_typing();
    const auto current = output_.focus();
    if (output_.enabled() && current.window && current == before &&
        (!direct_active() || direct_destination_ == current) &&
        (!sending_ || sending_->destination == current)) {
        release_input(false);
    } else {
        if (direct_active()) {
            pause_direct_for_target(window_status);
        }
        cancel(true, "desktop pointer mode changed");
    }
}
void App::finish_held_taps(std::optional<unsigned> keep, bool undo) {
    if (key_flick_ && key_flick_->pointer != keep) {
        finish_key_flick();
    }
    if (flick_track_ && flick_track_->pointer != keep &&
        (undo || flick_track_->slot != flick_undo_slot)) {
        finish_flick();
    }
    if (swipe_track_ && swipe_track_->pointer != keep && !swipe_track_->swiping) {
        auto track = std::move(*swipe_track_);
        swipe_track_.reset();
        finish_swipe_tap(track);
    }
}
void App::end_input(bool discard_composition, bool cancel_delivery, const char* run_end) {
    if (cancel_delivery) {
        discard_word_learning();
        discard_chinese_learning();
    }
    if (!cancel_delivery) {
        // The target stays, so a held tap or flick types as if let go, in
        // order. ↶ is dropped: its Backspaces could outlive the reading.
        finish_held_taps(std::nullopt, false);
    }
    settings_ui_.cancel();
    if (languages_) {
        languages_->drag.reset();
    }
    if (themes_) {
        themes_->drag.reset();
    }
    emoji_.cancel();
    candidates_.cancel();
    lose_word();
    clear_table_context();
    reopen_.reset();
    follow_up_.reset();
    last_commit_.reset(); // a pair is learned within one field session
    // Backspaces still being delivered come back as the reading, unless the
    // composition or the delivery itself is given up.
    if (discard_composition || cancel_delivery) {
        reopening_.reset();
    }
    emoji_key_pointer_.reset();
    dictation_press_.reset();
    editor_repeat_.reset();
    address_repeat_.reset();
    reading_repeat_.reset();
    editor_drag_.reset();
    pointer_positions_.clear();
    // An unfinished swipe or flick and an undelivered decode are discarded like preedit.
    flick_track_.reset();
    key_flick_.reset();
    flick_toggle_.reset();
    if (!laser_presses_.empty()) {
        laser_presses_.clear(); // the case gives the gaps back (R380)
        dirty = true;
    }
    swipe_track_.reset();
    cancel_swipe_followups();
    if (pinyin_swipe_pending_ && cjk_ && !discard_composition) {
        cjk_->type_pinyin_swipe(nullptr);
    }
    pinyin_swipe_pending_ = false;
    swipe_waiting_ = false;
    ++swipe_request_;
    discard_swipe();
    swipe_space_ = SwipeSpace::None;
    last_presser_.reset();
    drop_held_input(discard_composition, cancel_delivery);
    if (discard_composition) {
        if (keymap_) {
            keymap_->cancel_compose();
        }
        composition_.cancel();
        if (cjk_) {
            cjk_->cancel();
        }
    }
    if (cancel_delivery) {
        // Hiding or losing a target will cancel the backend along with the keys.
        if (sending_ && sending_->in_flight) {
            stop_send(true);
        }
        keyboard_.cancel_all();
    } else {
        keyboard_.release_all();
    }
    pressed_controls_.clear();
    hovered_.clear();
    bar_press_.reset();
    bar_menu_ = false;
    shortcut_drag_.reset();
    chips_drag_.reset();
    if (cancel_delivery) {
        stop_shortcut_run(run_end); // Hiding, sleep, a target that went: sends nothing more.
    }
    dirty = true;
}
void App::suspend_input(bool asleep) {
    pause_editor_input(); // asleep or taken off: the editor's popup and field stay (R409)
    const char* reason = asleep ? "dictation.stopped-asleep" : "dictation.stopped-taken-off";
    // stop_send needs the existing retry suffix before cancel clears it. An
    // unacknowledged in-flight piece stays here marked uncertain, as on Esc.
    if (sending_) {
        stop_send(sending_->in_flight);
    }
    send_wait_since_.reset();
    if (direct_) {
        stop_direct(reason);
    } else {
        stop_listening(reason);
    }
    // Release actual backend holds and queued actions. The editor and settings
    // drafts remain available; the VR gate retains its existing preedit policy.
    cancel(false, asleep ? "asleep" : "taken off");
    after_digit_ = false; // Taken off or asleep, the field may change (R158).
}
void App::start_device_sync() {
    if (options_.mode != Mode::Vr || hosted() || device_sync_) {
        return;
    }
    std::error_code ec;
    auto worker = fs::canonical("/proc/self/exe", ec).parent_path().parent_path() /
                  "share/framekeyboard/sync/keyboard_sync.py";
    if (!ec && fs::is_regular_file(worker, ec)) {
        device_sync_ = std::make_unique<SettingsSync>(worker, options_.config_dir, models_dir_,
                                                      pc_desktop(), localization_);
        update_settings_ui();
    }
}
bool App::tick(double now) {
    if (device_sync_) {
        device_sync_->poll(*this, now);
    }
    discard_lost_chip_input();
    observe_japanese_context();
    observe_composition_focus();
    renderer.release_idle_layers(now);
    if (status_is(no_reading_status) && (!cjk_ || cjk_->empty())) {
        status_.clear(); // The toolbar's Cancel or a hide ended the reading.
        dirty = true;
    }
    // Cut, Copy and Paste show what the focused app takes; the focus watcher
    // changes that on its own thread, with nothing else to redraw the keys.
    if (const auto keys = edit_keys(); keys != shown_edit_keys_) {
        shown_edit_keys_ = keys;
        if (cjk_) {
            observe_table_context(); // Retire private-field state even with no key pending.
        }
        dirty = true;
    }
    if (updates_) {
        if (updates_->tick(now)) {
            // A new async label must not turn an already-held press into installation.
            std::erase_if(pressed_controls_, [](const auto& entry) {
                return entry.second.action.kind == ControlKind::Updates;
            });
            dirty = true;
        }
        // A hosted update waits for idleness and the shell's handover
        // (docs/integration.md, Idle); the VR loop activates it.
        if (updates_->prepared() && !hosted()) {
            end_dictation_for_update();
            set_interaction_active(false);
            quit_ = true;
        }
        if (!hosted()) {
            timespec boot{};
            clock_gettime(CLOCK_BOOTTIME, &boot);
            updates_->check_periodically(static_cast<double>(boot.tv_sec));
        }
    }
    // A candidate being pressed keeps its row until it is let go, so the
    // release picks from the row the press began on: answers wait.
    if (!candidates_.pressing()) {
        take_japanese_answers();
    }
    if (now - mozc_checked_ >= 2) {
        mozc_checked_ = now;
        sync_mozc();
    }
    tick_mozc_save(now);
    update_save_status();
    if (reload_requested_ && !quit_ && settings_writer_.idle()) {
        try {
            reload();
        } catch (const std::exception& error) {
            status_ = tr(error);
            dirty = true;
        }
    }
    refresh_typing();
    update_emoji(now);
    tick_next_words();
    tick_passing_status();
    load_word_list(now);
    const auto window = output_.focused_window();
    if (const auto focus = output_.focus_serial(); window != word_window_ || focus != word_focus_) {
        word_window_ = window; // Another window has its own cursor.
        word_focus_ = focus;
        // The space the next swiped word takes stays with the window it was
        // set in (swiped_here()), so focus that only passes through, as over
        // the dashboard's bar, keeps it.
        const auto space = swipe_space_;
        lose_word();
        swipe_space_ = space;
    }
    // Text a streaming client can't take as keys goes through the clipboard,
    // made only once one has the keys.
    if (!stream_paste_routed_ && output_.stream_focused()) {
        stream_paste_routed_ = true;
        output_.set_stream_paste(clipboard());
    }
    // A key held into its repeat types or deletes more than its one press
    // told: the word being typed is no longer known.
    for (auto held = held_keys_.begin(); held != held_keys_.end();) {
        if (!keyboard_.pointer_pressed(held->first)) {
            held = held_keys_.erase(held);
            continue;
        }
        if (now - held->second.at >= key_repeats_after && !std::exchange(held->second.repeating, true)) {
            // Just before its first repeat the word is no longer known; the
            // space the next swiped word takes waits for the repeat itself
            // (retire_swipe_on_repeat), as one let go before it keeps it (R453).
            const auto space = swipe_space_;
            lose_word();
            swipe_space_ = space;
        }
        ++held;
    }
    // Appending choices relays out the strip. Finish a press on the settled
    // first page before publishing the longer list.
    bool page_unavailable = false;
    try {
        if (cjk_ && !cjk_latin_ && options_.background_chinese &&
            !(candidate_list_ && candidates_.pressing()) && cjk_->poll_ranking(&page_unavailable)) {
            if (pending_model_choice_ != ModelChoice::None && !language_hint_in_place()) {
                if (std::exchange(pending_model_choice_, ModelChoice::None) == ModelChoice::Toolbar) {
                    remember_toolbar_choice();
                }
            }
            if (page_unavailable && chinese_wait_) {
                // The queued keys were addressed to another page. Keep the reading
                // editable instead of applying those keys to the first five.
                drop_held_input(true, false);
            }
            dirty = true;
        }
    } catch (const UiError& error) {
        // A failed cold load must not replay a number, Space or a shortcut
        // as plain input. A later reading may retry the local model.
        drop_held_input(true, false);
        status_ = tr(error);
        if (error.message().key == "ime.engine-unavailable" && !language_hint_in_place() &&
            std::exchange(pending_model_choice_, ModelChoice::None) == ModelChoice::Restore &&
            !same_pair(default_, settings_.active)) {
            // Discard held gestures too. An automatic switch must not finish
            // a tap or flick aimed at the unavailable composer.
            key_flick_.reset();
            flick_track_.reset();
            swipe_track_.reset();
            try {
                auto main = default_;
                main.theme = settings_.active.theme;
                activate(std::move(main));
            } catch (const std::exception& failure) {
                status_ = tr(failure);
            }
        }
        dirty = true;
    }
    if (pinyin_swipe_pending_ && cjk_ && !cjk_->ranking_pending()) {
        observe_composition_focus();
        if (pinyin_swipe_pending_) {
            continue_pinyin_swipe("");
        }
    }
    if (chinese_wait_ && !swipe_waiting_ &&
        (!cjk_ || (!cjk_->ranking_pending() && !cjk_->zhuyin_table_pending()))) {
        observe_composition_focus();
        // The worker has published the new page, but the strip still
        // displays the previous one until sync_candidates(). Its presses
        // cannot acquire the commands that were waiting for the new page.
        if (candidates_.pressing()) {
            candidates_.cancel();
        }
        chinese_wait_ = false;
        if (pending_tap_) {
            auto track = std::exchange(pending_tap_, std::nullopt);
            if (auto* swipe = std::get_if<SwipeTap>(&*track)) {
                type_swipe_tap(*swipe);
            } else {
                type_key_flick(std::get<KeyFlickTrack>(std::move(*track)));
            }
        }
        replay_input();
    }
    tick_japanese(now);
    if (dictation_open_) {
        // Type as I speak never uses the editor: turning it on returns to
        // the main keyboard. The editor's text stays in memory, as on Esc.
        if (!dictation_available(true) || settings_.dictation_direct) {
            close_dictation(); // the profile or settings no longer allow it
        } else {
            refresh_dictation_layout();
        }
    }
    tick_direct(now);
    tick_passthrough_message(now);
    if (editor_repeat_ && !sending_ && !send_wait_since_) {
        // A deferred tap or flick can start a reading between ticks. Its
        // preview has different byte offsets from the underlying draft.
        if (!editor_editable() || reading_open() ||
            !keyboard_.pointer_pressed(editor_repeat_->pointer)) {
            stop_local_repeat(editor_repeat_);
        } else if (now >= editor_repeat_->next) {
            if (editor_repeat_->text.empty()) {
                run_editor_command(editor_repeat_->command, editor_repeat_->extend);
            } else {
                editor_.type(editor_repeat_->text);
                follow_cursor();
            }
            forget_swiped_word(); // the caret moved, or text came after the word
            // Repeats never catch up after a stall, like the output queue's.
            editor_repeat_->next = now + .04;
            dirty = true;
        }
    }
    if (reading_repeat_ && dictation_open_ && !editor_editable() && !sending_ && !send_wait_since_) {
        stop_local_repeat(reading_repeat_);
    }
    if (reading_repeat_ && reading_repeat_->swipe) {
        auto& deletion = *reading_repeat_->swipe;
        if (!deletion.current(output_) || reading_open()) {
            stop_local_repeat(reading_repeat_);
        } else if (deletion.waiting) {
            // A slow field can still be receiving the word's Backspace taps.
            reading_repeat_->next = now + .5;
            deletion.waiting = output_.text_pending();
        }
    }
    if (reading_repeat_ && now >= reading_repeat_->next && !japanese_holding()) {
        if (!keyboard_.pointer_pressed(reading_repeat_->pointer) ||
            (!reading_open() && !reading_repeat_->continues)) {
            stop_local_repeat(reading_repeat_);
        } else if (reading_repeat_->continues) {
            // A new reading stops the handoff. A shortcut label stays local
            // even when Backspace continues past a word or Korean syllable.
            if (field_typing() && !reading_open() && field_->cursor > 0 && field_replace(1, {})) {
                lose_word();
                forget_swiped_word();
                reading_repeat_->next = now + key_repeat_gap;
            } else {
                if (!field_typing() && !reading_open() && continue_held_backspace(now)) {
                    reading_repeat_.reset(); // The native key or editor owns this press now.
                } else {
                    stop_local_repeat(reading_repeat_);
                }
            }
            dirty = true;
        } else {
            try {
                japanese_key(reading_repeat_->key, true, reading_repeat_->modifiers);
                cjk_key(reading_repeat_->key, true, reading_repeat_->modifiers);
            } catch (const std::exception& error) {
                status_ = tr(error);
            }
            if (dictation_open_) {
                editor_goal_x_.reset();
                follow_cursor();
            }
            reading_repeat_->next = now + .04; // no catching up, as in the editor
            if (!reading_open() && cjk_ && !cjk_->chinese()) {
                reading_repeat_->continues = true;
                reading_repeat_->next = now + .5; // a fresh delay at the syllable's end
            }
            dirty = true;
        }
    }
    if (address_repeat_ && now >= address_repeat_->next) {
        const auto held = pressed_controls_.find(address_repeat_->pointer);
        if (!address_ || held == pressed_controls_.end() ||
            held->second.id != "address-key-" + address_repeat_->key) {
            address_repeat_.reset();
        } else {
            address_key(address_repeat_->key);
            address_repeat_->next = now + .04; // no catching up, as in the editor
            dirty = true;
        }
    }
    finish_swipe(false);
    dirty |= keyboard_.tick(now); // a held modifier locks
    dirty |= output_.tick(now);
    observe_word_delivery();
    observe_japanese_learning();
    observe_chinese_learning();
    // After the output's repeats and a word decoded this tick, both seen
    // together (R452).
    retire_swipe_on_repeat();
    tick_shortcut_bar(now);
    tick_shortcut_editor(now);
    if (table_context_.waiting()) {
        observe_table_context();
    }
    finish_reopen(); // Its last Backspace may have just been delivered.
    expire_reopen(now);
    dirty |= tick_dictation(now);
    if (settings_open_) {
        dirty |= settings_ui_.tick(now);
    }
    if ((settings_open_ || desktop_settings_) && languages_) {
        tick_languages(now);
    }
    if ((settings_open_ || desktop_settings_) && themes_) {
        tick_themes(now);
    }
    dirty |= tick_send(now);
    forget_failed_swipe();
    update_output_status();
    host_tick(now);
    return dirty || renderer.animating();
}
bool App::paint(double now) {
    if (!dirty && renderer.animating() && now < renderer.next_change()) {
        return false; // between the steps of a 30 fps animation
    }
    frames_ += dirty;
    dirty = false;
    return renderer.paint(view(), now);
}
void App::set_interaction_active(bool active) {
    if (active == interaction_active_) {
        return;
    }
    // Release through the still-open gate; disabling first would strand held
    // modifiers in the compositor. Also discard preedit and queued UI clicks.
    // The keyboard always reopens on its main layout. Under a shell the view
    // is the shell's to choose, and an open composition stays pending for the
    // same context; a context change or the lease running out discards it
    // (docs/integration.md, Presentation).
    // The shortcut editor's popup and field stay open as they are, with
    // what was typed or recorded in them (R409); only what a pointer holds
    // ends, below and in pause_editor_input.
    pause_editor_input();
    if (!hosted()) {
        close_emoji();
        // Reopened, it likely types into another field: quotes open again (R144).
        punctuation_turns_.clear();
    }
    // Hidden or shown, the next field starts with no digit before (R137);
    // a move, Pin or Settings keeps it, as they keep the field (R158).
    after_digit_ = false;
    if (!active) {
        // A shell can preserve the reading on hide. Stop ranking before
        // cancel clears field context, so that cannot launch a hidden lookup.
        sync_chinese_rank_cache(false);
    }
    cancel(!hosted());
    // Hover fades and the swipe trail end with the panel's use: shown again,
    // it shows none of them (R179).
    renderer.settle();
    candidate_list_ = false; // Reopens over the keys, as it does on its main layout.
    sync_candidates();
    interaction_active_ = active;
    if (active) {
        sync_chinese_rank_cache(true);
        refresh_typing();
        load_visible_pictures();
    } else {
        output_.set_enabled(false);
        if (themes_ && !desktop_settings_) {
            themes_->previews.clear(); // loaded again when shown (tick_themes)
            themes_->filled = false;
        }
        theme_store_.flush();
        if (owns_anthy() && !mozc_server_.empty()) {
            save_mozc(); // Hidden, whatever Mozc learned is saved.
        }
        save_chinese();
    }
}
void App::set_dragging(bool dragging, bool resizing) {
    if (dragging && settings_.pinned) {
        return;
    }
    if (dragging_ == dragging) {
        return;
    }
    // Moving the panel leaves the target's focus alone, so an unfinished
    // reading stays, as when the laser leaves the panel.
    release_input(false);
    dragging_ = dragging;
    resizing_ = dragging && resizing;
    status_.clear();
}
void App::report_status(const UiText& message) {
    status_ = message.key.empty() ? std::string() : tr(message);
    dirty = true;
}
void App::show_passing_status(const std::string& message) {
    status_ = message;
    passing_status_ = {message, monotonic_seconds()};
    dirty = true;
}
void App::clear_passing_status() {
    if (passing_status_ && status_ == passing_status_->first) {
        status_.clear();
        dirty = true;
    }
    passing_status_.reset();
}
void App::tick_passing_status() {
    if (!passing_status_) {
        return;
    }
    if (status_ != passing_status_->first) {
        passing_status_.reset(); // Another message took its place.
    } else if (monotonic_seconds() - passing_status_->second >= passing_status_time &&
               output_.can_queue(OutputController::capacity)) {
        clear_passing_status(); // Shown a while, and the typing it waited for is out.
    }
}
void App::show_settings() {
    stop_shortcut_run("Settings opened"); // The bar hides in Settings.
    close_emoji();                        // Settings returns to the keyboard, not the picker.
    // An unfinished reading is in no field yet and the target keeps its
    // focus: it waits, out of sight, for the user to come back and go on.
    release_input(false);
    // Presses held behind a pending 変換 were aimed at the keys, which
    // Settings now covers: replayed, they would land on its controls.
    held_input_.clear();
    waiting_chip_ = 0;
    pending_tap_.reset();
    chinese_wait_ = false;
    held_pointers_.clear();
    // Chinese learning waiting for a pause is written now, so Clear learned
    // words finds it: nothing is learned while Settings is open (R155).
    save_chinese();
    settings_open_ = true;
    if (!desktop_settings_) {
        begin_settings_draft();
    }
    dirty = true;
}
void App::show_desktop_settings() {
    if (!pc_desktop() || desktop_settings_) {
        return;
    }
    if (!settings_open_) {
        begin_settings_draft();
    }
    desktop_settings_ = true;
}
void App::close_desktop_settings() {
    if (!desktop_settings_) {
        return;
    }
    if (settings_open_) {
        leave_settings();
    } else {
        desktop_settings_ = false;
        address_.reset();
        confirm_ = Confirm::None;
        languages_.reset();
        themes_.reset();
        leave_saves_languages_.reset();
    }
    dirty = true;
}
App::DesktopPage App::desktop_page() const {
    if (!desktop_settings_) {
        return DesktopPage::Fields;
    }
    if (confirm_ != Confirm::None) {
        return DesktopPage::Confirm;
    }
    if (address_) {
        return DesktopPage::Address;
    }
    if (languages_) {
        return DesktopPage::Languages;
    }
    if (themes_) {
        return DesktopPage::Themes;
    }
    return DesktopPage::Fields;
}
void App::append_confirmation_controls(std::vector<Control>& result) const {
    auto add = [&](ControlAction action, Control control) {
        control.action = std::move(action);
        result.push_back(std::move(control));
    };
    if (confirm_ != Confirm::None) {
        const bool learned = confirm_ == Confirm::ClearLearning;
        const bool streaming = confirm_ == Confirm::EnableStreaming;
        const bool leaving = confirm_ == Confirm::LeaveStreaming;
        const Rect panel = learned     ? learned_popup_bounds()
                           : streaming ? streaming_popup_bounds
                                       : confirm_popup_bounds;
        const bool save = confirm_ == Confirm::SaveLanguages;
        for (std::size_t i = 0; learned && i < learned_rows_.size(); ++i) {
            Control row{"confirm-row-" + std::to_string(i), learned_rows_[i].title,
                        learned_row_bounds(i), learned_rows_[i].on};
            row.style = ControlStyle::Checkbox;
            add({ControlKind::ClearLearnedRow, static_cast<int>(i)}, std::move(row));
        }
        add(confirmation_action(ControlKind::ConfirmCancel),
            {"confirm-cancel",
             tr(dictation_question() ? "popup.dictation-active.cancel"
                : save               ? "popup.save-languages.discard"
                : leaving            ? "popup.streaming-leave.cancel"
                                     : "button.cancel"),
             {panel.x + 40, panel.y + panel.height - 80, 210, 52}});
        Control accept{"confirm-accept",
                       tr(confirm_ == Confirm::ClearLanguages ? "popup.clear-languages.confirm"
                          : learned                           ? "popup.clear-learned.confirm"
                          : save                              ? "popup.save-languages.confirm"
                          : streaming                         ? "popup.streaming-on.confirm"
                          : leaving                           ? "popup.streaming-leave.confirm"
                          : dictation_question()              ? "popup.dictation-active.confirm"
                                                              : "popup.download-model.confirm"),
                       {panel.x + panel.width - 250, panel.y + panel.height - 80, 210, 52},
                       true};
        // Clear learned words needs a language chosen.
        accept.enabled = !learned || std::any_of(learned_rows_.begin(), learned_rows_.end(),
                                                 [](const LearnedRow& row) { return row.on; });
        add(confirmation_action(ControlKind::ConfirmAccept), std::move(accept));
    }
}
// Both surfaces use the same localized model sizes, warnings and confirmation IDs.
void App::append_dialog_text(PanelView& v) const {
    if (confirm_ == Confirm::ClearLanguages) {
        v.confirm = PanelView::ConfirmView{confirm_popup_bounds, tr("popup.clear-languages.title"),
                                           tr("popup.clear-languages.body")};
    } else if (confirm_ == Confirm::ClearLearning) {
        v.confirm = PanelView::ConfirmView{learned_popup_bounds(), tr("popup.clear-learned.title"),
                                           tr("popup.clear-learned.body")};
        for (std::size_t i = 0; i < learned_rows_.size(); ++i) {
            v.confirm->rows.push_back(
                {learned_rows_[i].title, learned_rows_[i].note, learned_row_bounds(i)});
        }
    } else if (confirm_ == Confirm::SaveLanguages) {
        v.confirm = PanelView::ConfirmView{confirm_popup_bounds, tr("popup.save-languages.title"),
                                           tr("popup.save-languages.body")};
    } else if (confirm_ == Confirm::EnableStreaming) {
        // What it is, the restart only when one is needed and would help,
        // then the risk.
        auto body = tr("popup.streaming-on.body");
        if (!stream_status_.active && !stream_status_.failed) {
            body += "\n\n" + tr("popup.streaming-on.restart");
        }
        body += "\n\n" + tr("popup.streaming-on.risk");
        v.confirm = PanelView::ConfirmView{streaming_popup_bounds, tr("popup.streaming-on.title"),
                                           std::move(body), streaming_popup_bounds.height - 78 - 100};
    } else if (confirm_ == Confirm::LeaveStreaming) {
        v.confirm = PanelView::ConfirmView{confirm_popup_bounds, tr("popup.streaming-leave.title"),
                                           tr("popup.streaming-leave.body")};
    } else if (dictation_question()) {
        v.confirm = PanelView::ConfirmView{confirm_popup_bounds, tr("popup.dictation-active.title"),
                                           tr("popup.dictation-active.body")};
    } else if (confirm_ != Confirm::None) {
        const auto& model = pending_dictation_device_model_;
        const auto [download, kept, names] = model_sizes(model);
        v.confirm = PanelView::ConfirmView{
            confirm_popup_bounds, tr("popup.download-model.title"),
            download == kept
                ? tr("popup.download-model.body", {{"models", names}, {"download", download}})
                : tr("popup.download-model.body-kept",
                     {{"models", names}, {"download", download}, {"kept", kept}})};
    }
    if (address_) {
        PanelView::AddressView popup;
        popup.panel = address_popup_bounds;
        // The field leaves room for Clear at its right.
        popup.field = {popup.panel.x + 30, popup.panel.y + 70, popup.panel.width - 132, 60};
        popup.hint = {popup.panel.x + 30, popup.panel.y + 136, popup.panel.width - 60, 28};
        popup.text = address_->text;
        popup.cursor = address_->cursor;
        if (!address_->error.empty()) {
            popup.message = tr(address_->error);
            popup.tone = PanelView::AddressView::Tone::Error;
        } else if (valid_dictation_server(address_->text) && !local_dictation_server(address_->text)) {
            popup.message = tr("dictation.server.outside-network");
            popup.tone = PanelView::AddressView::Tone::Warning;
        } else {
            popup.message = tr("dictation.server.address-hint");
        }
        popup.title = tr("dictation.server.title");
        v.address = std::move(popup);
    }
}
PanelView App::desktop_dialog() const {
    PanelView result;
    if (desktop_page() != DesktopPage::Address && desktop_page() != DesktopPage::Confirm) {
        return result;
    }
    append_dialog_text(result);
    append_confirmation_controls(result.controls);
    if (result.address) {
        for (const auto& server : settings_.dictation_recent_servers) {
            Control c{"recent-" + std::to_string(result.controls.size()), server, {}};
            c.action = {ControlKind::AddressRecent, 0, server};
            result.controls.push_back(std::move(c));
        }
    }
    return result;
}
void App::desktop_settings_action(const ControlAction& command) {
    if (!desktop_settings_) {
        return;
    }
    // The SteamVR card is informational, even when both editors are open.
    if (command.kind == ControlKind::DeviceSync && device_sync_ && pc_desktop()) {
        device_sync_->command(command.value);
        ++desktop_revision_;
        return;
    }
    try {
        action(command);
    } catch (const std::exception& error) {
        status_ = tr(error);
    }
    dirty = true;
}
void App::begin_settings_draft() {
    settings_edited_ = false;
    address_.reset();
    confirm_ = Confirm::None;
    leave_saves_languages_.reset();
    languages_.reset();
    themes_.reset();
    // A few small reads: the drop-in and Steam's environment.
    stream_status_ = options_.stream_support ? options_.stream_support() : StreamSupportStatus{};
    pending_ = main_selection();
    pending_favorites_ = settings_.favorites;
    remember_languages();
    pending_hide_numpad_ = settings_.hide_numpad;
    pending_background_surface_ = settings_.background_surface;
    pending_hover_fade_ = settings_.hover_fade;
    pending_curved_keyboard_ = settings_.curved_keyboard;
    pending_haptic_sounds_ = settings_.haptic_sounds;
    pending_haptic_effect_ = settings_.haptic_effect;
    pending_haptic_volume_ = settings_.haptic_volume;
    pending_use_drag_to_move_ = settings_.use_drag_to_move;
    pending_auto_leveling_ = settings_.auto_leveling;
    pending_vibration_ = settings_.vibration;
    pending_replace_native_keyboard_ = settings_.replace_native_keyboard;
    pending_start_with_steamos_ = settings_.start_with_steamos;
    pending_streaming_support_ = settings_.streaming_support && settings_.replace_native_keyboard;
    streaming_touched_ = false;
    pending_remember_last_language_ = settings_.remember_last_language;
    pending_swipe_typing_ = settings_.swipe_typing;
    pending_typing_suggestions_ = settings_.typing_suggestions;
    pending_key_flicks_ = settings_.key_flicks;
    pending_key_flick_distance_ = settings_.key_flick_distance;
    pending_swipe_auto_space_ = settings_.swipe_auto_space;
    pending_swipe_backspace_word_ = settings_.swipe_backspace_word;
    pending_emoji_close_on_select_ = settings_.emoji_close_on_select;
    pending_flick_only_ = settings_.flick_only;
    pending_flick_katakana_ = settings_.flick_katakana;
    pending_extended_key_collision_ = settings_.extended_key_collision;
    pending_shortcuts_ = settings_.shortcuts;
    pending_hide_empty_profiles_ = settings_.hide_empty_profiles;
    pending_debug_mark_anthy_ = debug_mark_anthy_;
    pending_debug_key_outlines_ = debug_key_outlines_;
    pending_debug_interface_language_ = debug_interface_language_;
    learned_ = anthy_learned() || !next_words_.empty() || !japanese_choices_.empty() ||
               !japanese_completions_.empty() ||
               (!mozc_server_.empty() && mozc_learned(options_.config_dir));
    pending_focus_tooltip_ = settings_.focus_tooltip;
    pending_desktop_unicode_paste_ = settings_.desktop_unicode_paste;
    pending_dictation_send_gap_ = dictation_gap();
    pending_dictation_send_paste_ = settings_.dictation_send_paste;
    pending_dictation_direct_ = settings_.dictation_direct;
    pending_dictation_ = settings_.dictation;
    pending_dictation_server_ = settings_.dictation_server;
    pending_dictation_fallback_ = settings_.dictation_fallback;
    pending_dictation_device_model_ = settings_.dictation_device_model;
    follow_interface_language(); // Steam's language may have changed meanwhile.
    update_settings_ui();
    settings_ui_.reset();
    dirty = true;
}
void App::follow_interface_language() {
    localization_.choose(options_.system_language ? options_.system_language() : SystemLanguage{},
                         debug_interface_language_);
    if (localization_.tag() == interface_shown_) {
        return;
    }
    interface_shown_ = localization_.tag();
    dictation_layout_for_.reset(); // Its Send key's name.
    dirty = true;
    update_settings_ui();
}
void App::back() {
    if (address_ || confirm_ != Confirm::None) {
        // A question asked from the languages popup returns to it.
        address_.reset();
        confirm_ = Confirm::None;
        pressed_controls_.clear();
        hovered_.clear();
    } else if (languages_) {
        close_languages();
    } else if (themes_) {
        close_themes();
    } else if (settings_ui_.popup_open()) {
        settings_ui_.close_popup();
        pressed_controls_.clear();
        hovered_.clear();
    } else if (settings_open_ && languages_changed()) {
        pressed_controls_.clear();
        hovered_.clear();
        leave_saves_languages_.reset();
        confirm_ = Confirm::SaveLanguages;
    } else if (settings_open_ && streaming_turned_on()) {
        pressed_controls_.clear();
        hovered_.clear();
        leave_saves_languages_.reset();
        confirm_ = Confirm::LeaveStreaming;
    } else if (settings_open_) {
        leave_settings();
    }
    dirty = true;
}
void App::leave_settings() {
    release_input(false); // The reading comes back with the keys.
    desktop_settings_ = false;
    settings_open_ = false;
    address_.reset();
    confirm_ = Confirm::None;
    leave_saves_languages_.reset();
    languages_.reset();
    themes_.reset();
}
void App::summon() {
    dismiss_requested_ = false;
    // Release held keys before moving; keep the input connection unchanged.
    close_emoji();
    release_input();
    if (!desktop_settings_) {
        settings_open_ = false;
        address_.reset();
        confirm_ = Confirm::None;
        languages_.reset();
        themes_.reset();
    }
    recenter_ = true;
    status_.clear();
}
std::pair<std::unique_ptr<LanguageMap>, std::unique_ptr<CjkComposer>>
App::prepare_keyboard(const Language& language) {
    return {std::make_unique<LanguageMap>(language),
            prepare_cjk(language, chinese_learning_dir(),
                        options_.background_chinese ? &chinese_models_ : nullptr)};
}

std::string App::startup_warning() const {
    if (startup_theme_warning_.empty()) {
        return startup_keyboard_warning_;
    }
    if (startup_keyboard_warning_.empty()) {
        return startup_theme_warning_;
    }
    return startup_theme_warning_ + " " + startup_keyboard_warning_;
}

void App::refresh_main_warning() {
    // The missing main persists until Apply. The language in use can change
    // with each toolbar switch or temporary field hint.
    if (main_unavailable_) {
        startup_keyboard_warning_ =
            tr("status.main-unavailable",
               {{"language", profiles_.languages.at(settings_.active.language).native_name}});
    }
}

void App::load_startup_keyboard() {
    auto fallback_status = [&](const std::string& message) {
        profiles_.errors.push_back(message);
        if (!startup_keyboard_warning_.empty()) {
            startup_keyboard_warning_ += " ";
        }
        startup_keyboard_warning_ += message;
    };
    if (!profiles_.themes.contains(settings_.active.theme)) {
        startup_theme_warning_ = tr("status.saved-theme-unavailable");
        profiles_.errors.push_back(startup_theme_warning_);
        settings_.active.theme = "graphite";
    }
    if (!profiles_.languages.contains(settings_.active.language)) {
        main_unavailable_ = true;
        fallback_status(tr("status.saved-language-unavailable"));
        settings_.active.language = "en-us";
    }
    auto resolve_main = [&] {
        const auto layout = compatible_layout(profiles_, settings_.active);
        if (layout != settings_.active.layout) {
            main_unavailable_ = true;
            fallback_status(tr("status.saved-layout-unavailable", {{"layout", layout}}));
            settings_.active.layout = layout;
        }
        try {
            validate_selection_profiles(profiles_, settings_.active);
        } catch (const std::exception& error) {
            profiles_.errors.push_back(error.what());
            // Even the default IDs can have user overrides. Restore only their
            // embedded models as a last resort, keeping other profiles and the
            // persisted choice available for repair in Settings.
            settings_.active = {};
            const auto defaults = load_profiles({}, {});
            profiles_.layouts[settings_.active.layout] = defaults.layouts.at(settings_.active.layout);
            profiles_.languages[settings_.active.language] =
                defaults.languages.at(settings_.active.language);
            profiles_.themes[settings_.active.theme] = defaults.themes.at(settings_.active.theme);
            main_unavailable_ = true;
            startup_keyboard_warning_ = tr("status.saved-selection-unavailable");
        }
        default_ = settings_.active;
    };
    resolve_main();
    if (const auto& pair = settings_.remembered_language) {
        // Resolve the main pair independently, but only load the engine we
        // actually need. A temporarily absent favorite stays saved for retry.
        try {
            Selection requested{pair->layout, pair->language, default_.theme};
            validate_selection_profiles(profiles_, requested);
            std::tie(keymap_, profile_cjk_) = prepare_keyboard(profiles_.languages.at(pair->language));
            settings_.active = std::move(requested);
            if (options_.background_chinese && chinese_models_.loader) {
                pending_model_choice_ = ModelChoice::Restore;
            }
            refresh_main_warning();
            return;
        } catch (const std::exception&) {
            // Prepare the recovered main below.
        }
    }
    try {
        std::tie(keymap_, profile_cjk_) =
            prepare_keyboard(profiles_.languages.at(settings_.active.language));
    } catch (const std::exception& error) {
        fallback_status(tr("status.saved-language-failed", {{"error", tr(error)}}));
        main_unavailable_ = true;
        settings_.active.language = "en-us";
        resolve_main();
        keymap_ = std::make_unique<LanguageMap>(profiles_.languages.at("en-us"));
    }
}

void App::activate(Selection selection, bool keep_reading) {
    allow_slow_work();
    validate_selection_profiles(profiles_, selection);
    auto [keymap, cjk] = prepare_keyboard(profiles_.languages.at(selection.language));
    // Hosted selections and same-field language hints also come through here.
    // The helper owns the old target until its current capture ends.
    if (selection.language != settings_.active.language) {
        pause_capture();
    }
    close_emoji();
    release_input(!keep_reading);
    after_digit_ = false; // Another language or layout starts fresh (R137).
    punctuation_turns_.clear();
    if (keep_reading && profile_cjk_) {
        cjk = std::move(profile_cjk_); // The same language's composer, with its reading.
    }
    japanese_latin_ = false;
    flick_digits_ = false;
    if (selection.layout != settings_.active.layout || selection.language != settings_.active.language) {
        katakana_ = false;     // Each language and layout starts in hiragana,
        cjk_latin_ = false;    // and its native script.
    }
    profile_cjk_ = std::move(cjk);
    select_field_composer();
    settings_.active = std::move(selection);
    refresh_main_warning();
    keymap_ = std::move(keymap);
    if (!settings_open_ && !desktop_settings_) {
        pending_ = settings_.active;
    }
    prepare_swipe();
    refresh_typing();
    lose_word();
    status_.clear();
    update_settings_ui();
    dirty = true;
}
void App::remember_toolbar_choice() {
    const auto& chosen = settings_.active;
    if (same_pair(chosen, default_)) {
        settings_.remembered_language.reset();
    } else {
        settings_.remembered_language = LanguagePair{chosen.layout, chosen.language};
    }
    save();
}
void App::save() {
    try {
        auto saved = settings_;
        saved.active = persisted_active_;
        if (saved.active.theme == shell_theme_id) {
            saved.active.theme =
                profiles_.themes.contains(host_.theme_before) ? host_.theme_before : "graphite";
        }
        settings_writer_.enqueue(std::move(saved));
    } catch (const std::exception& error) {
        save_status_is_startup_ = false;
        save_status_ = status_ = tr("status.not-saved", {{"error", tr(error)}});
        if (device_sync_) {
            device_sync_->save_failed();
        }
    }
}
void App::update_save_status() {
    if (const auto result = settings_writer_.take_result()) {
        if (device_sync_ && !result->error.empty()) {
            device_sync_->save_failed();
        }
        if (!result->reconcile && !host_.unsaved_requests.empty()) {
            // Nothing newer is pending, so this covers every protocol write so far.
            auto fields = json_ptr(json_object_new_object());
            auto* requests = json_object_new_array();
            for (const auto request : host_.unsaved_requests) {
                json_object_array_add(requests, json_object_new_int64(request));
            }
            json_object_object_add(fields.get(), "requests", requests);
            json_object_object_add(fields.get(), "ok", json_object_new_boolean(result->error.empty()));
            host_event("saved", std::move(fields));
            host_.unsaved_requests.clear();
        }
        if (result->streaming_support) {
            // Its flag went back on disk; the card and what is saved agree again,
            // and later saves don't quietly try it once more. A Settings visit
            // that has not touched it shows the flag as saved at once (R202);
            // one that has, or that has its question open, keeps the user's
            // choice (R217).
            settings_.streaming_support = *result->streaming_support;
            if (!settings_open_ || (!streaming_touched_ && confirm_ != Confirm::EnableStreaming)) {
                pending_streaming_support_ =
                    settings_.streaming_support && settings_.replace_native_keyboard;
                if (settings_open_) {
                    update_settings_ui();
                }
            }
        }
        if (!result->startup_warning.key.empty()) {
            auto warning = result->startup_warning;
            warning.args.emplace_back("error", tr(result->startup_reason));
            save_status_ = status_ = tr(warning);
            if (!result->streaming_warning.key.empty()) {
                auto streaming = result->streaming_warning;
                streaming.args.emplace_back("error", tr(result->streaming_reason));
                save_status_ = status_ = save_status_ + ' ' + tr(streaming);
            }
            save_status_is_startup_ = true;
        } else if (result->error.empty()) {
            // Reconciliation does not save JSON, so it cannot resolve a prior
            // storage failure merely because Reload configured startup.
            if (!result->reconcile || save_status_is_startup_) {
                if (status_ == save_status_) {
                    status_.clear();
                }
                save_status_.clear();
                save_status_is_startup_ = false;
            }
        } else {
            save_status_is_startup_ = result->reconcile;
            // The error follows a translated lead-in.
            save_status_ = tr(result->reconcile ? "status.startup-not-configured" : "status.not-saved",
                              {{"error", tr(result->error)}});
            status_ = save_status_;
        }
        dirty = true;
    }
}
void App::flush_settings() {
    allow_slow_work();
    settings_writer_.flush();
    update_save_status();
}
Selection App::main_selection() const {
    // Only the theme follows the active keyboard during a temporary hint.
    return {default_.layout, default_.language, settings_.active.theme};
}
void App::allow_slow_work() {
    double unset = 0;
    slow_work_deadline_.compare_exchange_strong(unset, monotonic_seconds() + 30);
}
void App::apply(Selection selection) {
    activate(std::move(selection));
    dismiss_language_hint();
    pending_ = default_ = persisted_active_ = settings_.active;
    pending_model_choice_ = ModelChoice::None;
    settings_.remembered_language.reset();
    main_unavailable_ = false;
    startup_theme_warning_.clear();
    startup_keyboard_warning_.clear();
    rebuild_cycle_entries();
    save();
    sync_mozc();
    sync_chinese();
}
bool App::apply_theme(const std::string& id) {
    if (id == shell_theme_id || !profiles_.themes.contains(id)) {
        return false;
    }
    // A theme-only repair resolves just its own warning. Leave a newer
    // status (such as a failed save) in front of the remaining warnings.
    if (!startup_theme_warning_.empty()) {
        if (status_ == startup_warning()) {
            status_ = startup_keyboard_warning_;
        }
        startup_theme_warning_.clear();
    }
    // Changing the theme must not promote the keyboard currently used by
    // the field or toolbar to the saved main language.
    settings_.active.theme = default_.theme = persisted_active_.theme = pending_.theme = id;
    host_.theme.reset();
    host_.theme_json.clear();
    profiles_.themes.erase(shell_theme_id);
    dictation_layout_for_.reset();
    update_settings_ui();
    save();
    dirty = true;
    return true;
}

void App::rebuild_cycle_entries() {
    std::vector<Selection> entries;
    std::map<std::string, bool> languages;
    auto append = [&](Selection candidate) {
        candidate.theme = settings_.active.theme;
        if (std::any_of(entries.begin(), entries.end(),
                        [&](const Selection& entry) { return same_pair(entry, candidate); })) {
            return;
        }
        try {
            validate_selection_profiles(profiles_, candidate);
            if (!languages.contains(candidate.language)) {
                // Compile each language once during cache rebuilding, never
                // compile the entire favorites list in a cycle click handler.
                languages[candidate.language] = false;
                LanguageMap check(profiles_.languages.at(candidate.language));
                languages[candidate.language] = true;
            }
            if (!languages.at(candidate.language)) {
                return;
            }
            entries.push_back(std::move(candidate));
        } catch (const std::exception&) {
            // A removed/incompatible favorite must not prevent cycling the rest.
        }
    };
    append(default_);
    for (const auto& favorite : settings_.favorites) {
        append(favorite.selection);
    }
    cycle_entries_ = std::move(entries);
    // Only changes to the configured languages trim the cache. Cycling or
    // hiding the panel still keeps configured methods warm for five minutes.
    if (chinese_models_.loader) {
        std::set<std::string> methods{profiles_.languages.at(settings_.active.language).input_method};
        for (const auto& entry : cycle_entries_) {
            methods.insert(profiles_.languages.at(entry.language).input_method);
        }
        chinese_models_.retain(methods);
    }
    swipe_support_.clear(); // Profiles may have changed.
    suggestion_support_.clear();
    swipe_in_cycle_ = std::any_of(cycle_entries_.begin(), cycle_entries_.end(),
                                  [&](const Selection& entry) { return swipe_known(entry.language); });
}
void App::reload() {
    if (!settings_writer_.idle()) {
        reload_requested_ = true;
        status_ = tr("status.waiting-for-save");
        dirty = true;
        return;
    }
    // Only App's thread queues snapshots, so none can appear between the idle
    // check and this read. A newer save while waiting also stays ahead of Reload.
    // Clear the request before preparation so a failed profile is not retried
    // every frame, and consume completion errors before reconciliation queues.
    reload_requested_ = false;
    update_save_status();
    allow_slow_work();
    auto candidate = load_profiles(options_.data_dir, options_.config_dir, &profiles_);
    if (host_.theme) {
        candidate.themes[shell_theme_id] = *host_.theme; // the shell's theme outlives Reload
    }
    const auto before = settings_;
    validate_selection_profiles(candidate, settings_.active);
    // A favorite or field hint can still work after the main profile disappears.
    // Resolve the main separately before publishing the new catalog. A broken
    // override of the fallback must leave the previous catalog intact.
    auto main = main_selection();
    const bool recover_main = !fits(candidate, main);
    if (recover_main) {
        if (candidate.languages.contains(main.language)) {
            main.layout = compatible_layout(candidate, main);
        }
        if (!fits(candidate, main)) {
            main = Selection{};
            main.theme = settings_.active.theme;
        }
        validate_selection(candidate, main);
    }
    // Preparing a keymap can fail. Finish that work before releasing the old model.
    auto [keymap, cjk] = prepare_keyboard(candidate.languages.at(settings_.active.language));
    close_emoji(); // Its layout comes from profiles about to be replaced.
    cancel();
    // Reload may change where phrases go and with which model, but only a new
    // capture configures the helper. Pause listening, as Apply does: the
    // phrase being spoken and those already captured finish where they began.
    pause_capture();
    std::vector<std::string> config_errors, field_errors;
    const auto updated_settings = load_settings(options_.config_dir, config_errors, &field_errors);
    // A pending model choice can survive replacement of the composer.
    // Check the pair beneath any temporary field hint. New preferences on
    // disk must take precedence over the pending result.
    if (pending_model_choice_ != ModelChoice::None) {
        const auto& owner = language_hint_in_place() ? *host_.before_language : settings_.active;
        const bool listed =
            same_pair(owner, main) ||
            std::any_of(updated_settings.favorites.begin(), updated_settings.favorites.end(),
                        [&](const Favorite& entry) { return same_pair(entry.selection, owner); });
        const auto language = candidate.languages.find(owner.language);
        if (!config_errors.empty() || !updated_settings.remember_last_language ||
            updated_settings.remembered_language != before.remembered_language ||
            !same_pair(updated_settings.active, persisted_active_) || !listed ||
            language == candidate.languages.end() ||
            language->second.input_method != profiles_.languages.at(owner.language).input_method) {
            pending_model_choice_ = ModelChoice::None;
        }
    }
    profile_cjk_ = std::move(cjk);
    select_field_composer();
    profiles_ = std::move(candidate);
    default_ = std::move(main);
    main_unavailable_ = main_unavailable_ || recover_main;
    refresh_main_warning();
    if (recover_main) {
        profiles_.errors.push_back(startup_keyboard_warning_);
    }
    if (language_hint_in_place()) {
        auto& resume = *host_.before_language;
        resume.theme = settings_.active.theme;
        if (!fits(profiles_, resume)) {
            resume = default_;
            pending_model_choice_ = ModelChoice::None;
        }
    }
    // The edited profile may have no 한/영 key left to switch back with.
    cjk_latin_ = false;
    ++layouts_rebuilt_;
    dictation_layout_for_.reset(); // An edited layout or theme keeps its ID.
    word_list_id_.clear();         // A word list of the user's own may have changed.
    keymap_ = std::move(keymap);
    if (config_errors.empty()) {
        settings_.favorites = updated_settings.favorites;
        settings_.remember_last_language = updated_settings.remember_last_language;
        settings_.remembered_language = updated_settings.remembered_language;
        settings_.pinned = updated_settings.pinned;
        settings_.passthrough = updated_settings.passthrough;
        if (!hosted() && passthrough_ != settings_.passthrough) {
            set_passthrough(settings_.passthrough); // already saved, so nothing is written
        }
        settings_.keep_open = updated_settings.keep_open;
        settings_.num_lock = updated_settings.num_lock;
        settings_.hide_numpad = updated_settings.hide_numpad;
        settings_.background_surface = updated_settings.background_surface;
        settings_.hover_fade = updated_settings.hover_fade;
        settings_.curved_keyboard = updated_settings.curved_keyboard;
        settings_.haptic_sounds = updated_settings.haptic_sounds;
        settings_.haptic_effect = updated_settings.haptic_effect;
        settings_.haptic_volume = updated_settings.haptic_volume;
        settings_.use_drag_to_move = updated_settings.use_drag_to_move;
        settings_.auto_leveling = updated_settings.auto_leveling;
        settings_.vibration = updated_settings.vibration;
        settings_.replace_native_keyboard = updated_settings.replace_native_keyboard;
        settings_.start_with_steamos = updated_settings.start_with_steamos;
        settings_.streaming_support = updated_settings.streaming_support;
        settings_.swipe_typing = updated_settings.swipe_typing;
        settings_.typing_suggestions = updated_settings.typing_suggestions;
        if (!settings_.typing_suggestions) {
            discard_word_learning();
        }
        settings_.key_flicks = updated_settings.key_flicks;
        settings_.key_flick_distance = updated_settings.key_flick_distance;
        settings_.swipe_auto_space = updated_settings.swipe_auto_space;
        settings_.swipe_backspace_word = updated_settings.swipe_backspace_word;
        settings_.swipe_switch = updated_settings.swipe_switch;
        settings_.haptic_sounds_switch = updated_settings.haptic_sounds_switch;
        settings_.key_flicks_switch = updated_settings.key_flicks_switch;
        settings_.emoji_close_on_select = updated_settings.emoji_close_on_select;
        settings_.flick_only = updated_settings.flick_only;
        settings_.flick_katakana = updated_settings.flick_katakana;
        settings_.extended_key_collision = updated_settings.extended_key_collision;
        settings_.shortcuts = updated_settings.shortcuts;
        settings_.shortcuts_switch = updated_settings.shortcuts_switch;
        settings_.hide_empty_profiles = updated_settings.hide_empty_profiles;
        katakana_ = katakana_ && settings_.flick_katakana;
        apply_learning();
        sync_mozc();
        sync_chinese();
        settings_.focus_tooltip = updated_settings.focus_tooltip;
        settings_.desktop_unicode_paste = updated_settings.desktop_unicode_paste;
        settings_.dictation_send_gap = updated_settings.dictation_send_gap;
        settings_.pc_dictation_gap = updated_settings.pc_dictation_gap;
        settings_.dictation_send_paste = updated_settings.dictation_send_paste;
        settings_.dictation_direct = updated_settings.dictation_direct;
        settings_.dictation = updated_settings.dictation;
        settings_.dictation_server = updated_settings.dictation_server;
        settings_.dictation_model = updated_settings.dictation_model;
        settings_.dictation_recent_servers = updated_settings.dictation_recent_servers;
        settings_.dictation_server_by_shell = updated_settings.dictation_server_by_shell;
        settings_.dictation_fallback = updated_settings.dictation_fallback;
        settings_.dictation_device_model = updated_settings.dictation_device_model;
        settings_.developer_options = updated_settings.developer_options;
        settings_writer_.reconcile(settings_);
        keyboard_.set_num(settings_.num_lock);
    }
    profiles_.errors.insert(profiles_.errors.end(), config_errors.begin(), config_errors.end());
    profiles_.errors.insert(profiles_.errors.end(), field_errors.begin(), field_errors.end());
    // Edited language files can change text in the language already shown.
    localization_.load(options_.data_dir, options_.config_dir);
    profiles_.errors.insert(profiles_.errors.end(), localization_.errors().begin(),
                            localization_.errors().end());
    pending_ = main_selection();
    pending_favorites_ = settings_.favorites;
    remember_languages();
    pending_hide_numpad_ = settings_.hide_numpad;
    pending_background_surface_ = settings_.background_surface;
    pending_hover_fade_ = settings_.hover_fade;
    pending_curved_keyboard_ = settings_.curved_keyboard;
    pending_haptic_sounds_ = settings_.haptic_sounds;
    pending_haptic_effect_ = settings_.haptic_effect;
    pending_haptic_volume_ = settings_.haptic_volume;
    pending_use_drag_to_move_ = settings_.use_drag_to_move;
    pending_auto_leveling_ = settings_.auto_leveling;
    pending_vibration_ = settings_.vibration;
    pending_replace_native_keyboard_ = settings_.replace_native_keyboard;
    pending_start_with_steamos_ = settings_.start_with_steamos;
    pending_streaming_support_ = settings_.streaming_support && settings_.replace_native_keyboard;
    streaming_touched_ = false;
    pending_remember_last_language_ = settings_.remember_last_language;
    pending_swipe_typing_ = settings_.swipe_typing;
    pending_typing_suggestions_ = settings_.typing_suggestions;
    pending_key_flicks_ = settings_.key_flicks;
    pending_key_flick_distance_ = settings_.key_flick_distance;
    pending_swipe_auto_space_ = settings_.swipe_auto_space;
    pending_swipe_backspace_word_ = settings_.swipe_backspace_word;
    pending_emoji_close_on_select_ = settings_.emoji_close_on_select;
    pending_flick_only_ = settings_.flick_only;
    pending_flick_katakana_ = settings_.flick_katakana;
    pending_extended_key_collision_ = settings_.extended_key_collision;
    pending_shortcuts_ = settings_.shortcuts;
    pending_hide_empty_profiles_ = settings_.hide_empty_profiles;
    pending_debug_mark_anthy_ = debug_mark_anthy_;
    pending_debug_key_outlines_ = debug_key_outlines_;
    pending_debug_interface_language_ = debug_interface_language_;
    pending_focus_tooltip_ = settings_.focus_tooltip;
    pending_desktop_unicode_paste_ = settings_.desktop_unicode_paste;
    pending_dictation_send_gap_ = dictation_gap();
    pending_dictation_send_paste_ = settings_.dictation_send_paste;
    pending_dictation_direct_ = settings_.dictation_direct;
    pending_dictation_ = settings_.dictation;
    pending_dictation_server_ = settings_.dictation_server;
    pending_dictation_fallback_ = settings_.dictation_fallback;
    pending_dictation_device_model_ = settings_.dictation_device_model;
    // Settings is rebuilt in the language now, so after the pending choices,
    // or one naming a removed language file would be looked up.
    interface_shown_.clear();
    follow_interface_language();
    // shortcuts.json may have been edited too; once the language is chosen,
    // so a fault is reported in it.
    load_shortcuts(true);
    if (device_sync_) {
        device_sync_->command("profiles-reloaded");
    }
    configure_bar();
    swipe_prepared_.clear(); // Reread an edited word list.
    prepare_swipe();
    rebuild_cycle_entries();
    update_settings_ui();
    settings_ui_.reset();
    if (languages_) {
        languages_->layout_order = layout_order();
        order_languages();
    }
    refresh_typing();
    host_settings_changed(before, "reload");
    status_ = profiles_.errors.empty() ? save_status_ : profiles_.errors.front();
}
// Where Anthy keeps what it learns: the user's home for the user's own
// profile; with another config folder (tests, the simulator, --config-dir),
// that folder, so a profile's learning stays with it.
fs::path App::anthy_home() const {
    if (!options_.anthy_home.empty()) {
        return options_.anthy_home;
    }
    std::error_code error;
    const auto own = fs::weakly_canonical(default_config_dir(), error);
    return !options_.config_dir.empty() && fs::weakly_canonical(options_.config_dir, error) != own
               ? options_.config_dir
               : default_anthy_home();
}
// Anthy is process-wide, and the keyboard that types sets it up. An image
// export, such as a shell's preview built beside the running keyboard, only
// draws, and must not move the running one's learning into its throwaway folder.
bool App::japanese_added() const {
    const auto japanese = [&](const std::string& id) {
        const auto found = profiles_.languages.find(id);
        return found != profiles_.languages.end() && found->second.input_method.starts_with("japanese-");
    };
    return japanese(default_.language) || japanese(settings_.active.language) ||
           std::any_of(settings_.favorites.begin(), settings_.favorites.end(),
                       [&](const Favorite& favorite) { return japanese(favorite.selection.language); });
}
void App::sync_mozc() {
    if (!owns_anthy() || mozc_server_.empty() || options_.config_dir.empty()) {
        return;
    }
    // Starting and stopping go to the worker, and only when the wish
    // changed or a server that went may start again: the check itself
    // waits for nothing. Another start or stop waits for one under way.
    // Without Japanese, nothing was started: no thread is started either.
    const bool wanted = japanese_added();
    if (mozc_starting_ || (mozc_wanted_ == wanted && !(wanted && mozc_needs_start()))) {
        return;
    }
    mozc_wanted_ = wanted;
    mozc_starting_ = true;
    std::function<void()> work = [] { stop_mozc(); };
    if (wanted) {
        work = [server = mozc_server_, profile = options_.config_dir,
                words = data_resource(options_.data_dir, "japanese/mozc-words.tsv")] {
            start_mozc(server, profile, words);
        };
    }
    post_japanese_task(std::move(work), [this] {
        mozc_starting_ = false;
        sync_mozc(); // The wish may have changed meanwhile.
    });
}
void App::sync_chinese() {
    std::set<std::string> methods;
    if (owns_anthy()) {
        const auto add = [&](const std::string& id) {
            const auto found = profiles_.languages.find(id);
            if (found != profiles_.languages.end() && chinese_table(found->second.input_method)) {
                methods.insert(found->second.input_method);
            }
        };
        add(default_.language);
        add(settings_.active.language);
        for (const auto& favorite : settings_.favorites) {
            add(favorite.selection.language);
        }
    }
    std::erase_if(chinese_engines_, [&](const auto& engine) { return !methods.contains(engine.first); });
    for (const auto& method : methods) {
        if (!chinese_engines_.contains(method)) {
            try {
                chinese_engines_[method] = std::make_unique<CjkComposer>(method, chinese_learning_dir());
            } catch (const std::exception&) {
                // Nothing to keep loaded; the language reports why once it is used.
            }
        }
    }
}
fs::path App::chinese_learning_dir() const {
    return owns_anthy() && !options_.config_dir.empty() ? options_.config_dir / "chinese" : fs::path{};
}
bool App::chinese_learned() const {
    std::error_code error;
    const auto dir = chinese_learning_dir();
    if (dir.empty()) {
        return false;
    }
    for (auto entry = fs::recursive_directory_iterator(dir, error);
         !error && entry != fs::recursive_directory_iterator(); entry.increment(error)) {
        if (entry->is_regular_file(error) && entry->file_size(error) > 0) {
            return true;
        }
    }
    return false;
}
// The loaded engines forget what they learned, keeping a reading kept
// through Settings and needing no reload (R145); then the files go.
void App::clear_chinese_learning() {
    discard_chinese_learning();
    chinese_unsaved_ = false;
    const auto dir = chinese_learning_dir();
    if (dir.empty()) {
        return;
    }
    CjkComposer::clear_learning(dir);
    std::error_code error;
    fs::remove_all(dir, error);
}
void App::tick_mozc_save(double now) {
    mozc_clock_ = now;
    if (chinese_unsaved_ && now - active_at_ >= 3) {
        save_chinese();
    }
    if (!owns_anthy() || mozc_server_.empty()) {
        return;
    }
    const auto unsaved = mozc_unsaved_learning();
    if (unsaved != mozc_unsaved_) {
        mozc_unsaved_ = unsaved;
        active_at_ = std::max(active_at_, now); // Learned since: the pause starts again.
    }
    if (unsaved && now - active_at_ >= 3) {
        save_mozc();
    }
}
void App::save_chinese() {
    if (chinese_unsaved_) {
        chinese_unsaved_ = false;
        CjkComposer::save_learning();
    }
}
void App::save_mozc() {
    const auto unsaved = mozc_unsaved_learning();
    if (!unsaved || unsaved == mozc_save_asked_) {
        return;
    }
    mozc_save_asked_ = unsaved;
    post_japanese_task([] { save_mozc_learning(); });
}
void App::post_japanese_task(std::function<void()> work, std::function<void()> done) {
    japanese_worker_.post_task(std::move(work), std::move(done));
    if (options_.wait_for_japanese) {
        japanese_worker_.wait();
        take_japanese_answers();
    }
}
void App::take_japanese_answers() {
    observe_composition_focus();
    for (auto& answer : japanese_worker_.take()) {
        switch (answer.kind) {
        case JapaneseWorker::Kind::Task:
            if (answer.done) {
                answer.done();
            }
            break;
        case JapaneseWorker::Kind::Learn:
            break;
        case JapaneseWorker::Kind::Live:
            if (answer.error.empty()) {
                composition_.adopt_live(std::move(*answer.composer));
                dirty = true;
            } else {
                // A failed conversion brings back no row: its copy holds an
                // older one. What the converter now holds still counts.
                composition_.set_record(answer.composer->record());
            }
            break;
        case JapaneseWorker::Kind::Step:
            if (!japanese_wait_ || japanese_wait_->id != answer.id) {
                // One given up on, as for a discarded reading: only what
                // the converter now holds still counts.
                composition_.set_record(answer.composer->record());
                break;
            }
            auto wait = std::move(*japanese_wait_);
            japanese_wait_.reset();
            dirty = true;
            if (composition_.edits() != wait.edits) {
                // The reading changed meanwhile, as a tap in the dictation
                // editor commits it: the answer, its follow-up and its
                // error belong to a reading that is gone.
                composition_.set_record(answer.composer->record());
                break;
            }
            composition_.adopt(std::move(*answer.composer));
            try {
                if (!answer.error.empty()) {
                    status_ = tr(answer.error);
                } else if (wait.then) {
                    wait.then(answer.result);
                }
            } catch (const std::exception& error) {
                status_ = tr(error);
            }
            break;
        }
    }
    if (japanese_wait_ && japanese_wait_->id == 0 && japanese_settled()) {
        japanese_wait_.reset();
    }
    replay_input();
}
void App::settle_japanese() {
    if (options_.wait_for_japanese) {
        japanese_worker_.wait();
        take_japanese_answers();
    }
}
JapaneseComposer App::japanese_copy() {
    auto copy = composition_;
    // The worker can't read App's own choices, which the VR thread changes
    // as phrases are committed: it reads a snapshot, made again after each
    // change, and the learning permission as it is now.
    if (!choices_snapshot_) {
        japanese_choices_.empty(); // Read in, so the copy reads nothing.
        choices_snapshot_ = std::make_shared<const NextWords>(japanese_choices_);
    }
    const bool learning = learning_allowed();
    copy.set_word_pick([choices = choices_snapshot_, learning](const std::string& reading) {
        return learning ? choices->latest(reading) : std::string{};
    });
    copy.set_preferred([choices = choices_snapshot_, learning,
                        preferred = &japanese_preferred_](const std::string& reading) {
        return preferred_phrases(*preferred, *choices, learning, reading);
    });
    if (!completions_snapshot_) {
        japanese_completions_.empty(); // Read in, as the choices above.
        completions_snapshot_ = std::make_shared<const NextWords>(japanese_completions_);
    }
    copy.set_learned([completions = completions_snapshot_, learning](const std::string& reading) {
        return learning ? completions->beginning(reading, learned_completions)
                        : std::vector<std::string>{};
    });
    return copy;
}
void App::japanese_step(JapaneseWorker::Step step, std::function<void(bool)> then) {
    auto before = composition_;
    bool result = false;
    try {
        result = step(composition_);
    } catch (const JapaneseComposer::Deferred&) {
        // It converts: on the worker, from the composer as it was.
        composition_.adopt(std::move(before));
        const auto edits = composition_.edits();
        const auto id =
            japanese_worker_.post(JapaneseWorker::Kind::Step, japanese_copy(), std::move(step));
        if (id) {
            japanese_wait_ = JapaneseWait{id, edits, std::move(then)};
        }
        settle_japanese();
        return;
    }
    if (then) {
        then(result);
    }
}
void App::drop_live_requests() {
    // Live candidates still waiting for a committed reading are for no one:
    // the worker drops them. Its learning goes on.
    japanese_worker_.drop_waiting();
    live_asked_.clear();
}
void App::learn_japanese(JapaneseComposer* saved) {
    try {
        (saved ? *saved : composition_).learn(); // Nothing to learn, or nothing the converter learns.
    } catch (const JapaneseComposer::Deferred&) {
        // learn() changes nothing before it calls the converter.
        japanese_worker_.post(JapaneseWorker::Kind::Learn, saved ? std::move(*saved) : japanese_copy(),
                              [](JapaneseComposer& copy) {
                                  copy.learn();
                                  return true;
                              });
        settle_japanese();
    }
}
double App::swipe_sample_time() const {
    return replaying_input_ ? replay_sample_time_ : monotonic_seconds();
}
void App::hold_input(HeldInput input) {
    input.private_conversion = private_conversion_press();
    // Resampling a gesture from replay times would collapse its entire path
    // into one frame. A press that waits twice keeps its original sample.
    if (input.kind == HeldInput::Kind::Down || input.kind == HeldInput::Kind::Move ||
        input.kind == HeldInput::Kind::Up) {
        input.sampled_at = swipe_sample_time();
    }
    if (replaying_input_) {
        held_input_.push_front(std::move(input)); // It waits again, still first.
    } else {
        held_input_.push_back(std::move(input));
    }
}
std::uint64_t App::chinese_chip_press() const {
    // The previous row can still be visible while an explicit page request
    // is pending. It must never take ownership of that page's commands.
    if (!candidates_.pressing() || !cjk_ || !(cjk_->syllables() || cjk_->phonetic_keys()) ||
        chinese_wait_ || cjk_->ranking_pending()) {
        return 0;
    }
    return candidates_.press_id();
}
void App::discard_lost_chip_input() {
    if (waiting_chip_ && waiting_chip_ != candidates_.press_id()) {
        // A drag, cancellation or replaced row cannot authorize a default commit.
        drop_held_input(true, false);
    }
}
bool App::chinese_input_pending() const {
    return chinese_chip_press() || chinese_wait_ || (key_flick_ && key_flick_->candidate) ||
           pinyin_swipe_pending_ ||
           (cjk_ && options_.background_chinese && (swipe_waiting_ || cjk_->ranking_pending()));
}
bool App::edits_pending_reading(const Key& key, const std::set<int>& modifiers) const {
    const auto& code = key.action;
    if (code == "ShiftLeft" || code == "ShiftRight") {
        return true;
    }
    if (!modifiers.empty() || keyboard_.caps()) {
        return false;
    }
    // A tone or Space requested validation. Backspace must see the same
    // completed unit (or rejected tone) it would see with a warm table.
    // A genuinely open body has no pending ranking and edits immediately.
    if (code == "Backspace") {
        return !cjk_->zhuyin_table_pending();
    }
    // Raw Enter never consumes a Pinyin candidate.
    if (code == "Escape" || (cjk_->syllables() && (code == "Enter" || code == "NumpadEnter"))) {
        return true;
    }
    if (cjk_->reading_full()) {
        return false;
    }
    if (code.size() == 4 && code.starts_with("Key")) {
        return true;
    }
    if (!cjk_->phonetic_keys()) {
        return code == "Quote";
    }
    return (code.starts_with("Digit") && !cjk_->choosing()) || code == "ArrowLeft" ||
           code == "ArrowRight" || code == "Home" || code == "End" || code == "Delete" ||
           code == "Minus" || code == "Comma" || code == "Period" || code == "Semicolon" ||
           code == "Slash" || (code == "Space" && cjk_->takes_space());
}
bool App::hold_press(unsigned pointer, double x, double y, double now) {
    // Preserve the entire gesture on a flick keyboard, including its
    // direction. A mode change cannot overtake the preceding English word.
    const bool swipe = pinyin_swipe_pending_ ||
                       (swipe_waiting_ && (chinese_wait_ || (cjk_ && options_.background_chinese) ||
                                           (japanese_latin_ && has_mode_key())));
    const bool ranking = cjk_ && options_.background_chinese && cjk_->ranking_pending();
    const bool validating = cjk_ && options_.background_chinese && cjk_->zhuyin_table_pending();
    const auto chip = chinese_chip_press();
    if (!chip && !swipe && !pending_tap_ && !validating &&
        ((!ranking && !japanese_holding()) || (replaying_input_ && !ranking))) {
        return false;
    }
    // Controls act at once. Never replay candidate coordinates on another row.
    const auto v = input_view();
    for (const auto& control : v.controls) {
        if (control.hit(x, y)) {
            return false;
        }
    }
    const auto* key = renderer.hit_key(v, x, y);
    // A tap in the dictation editor's text commits the reading where it
    // was typed: it waits, so it commits what 変換 makes of it.
    const bool editor = dictation_open_ && editor_text_area(v).contains(x, y);
    if (candidates_.contains(x, y)) {
        // A tap on the old row must not overtake a queued acceptance and
        // turn its number or Space into ordinary input.
        return swipe || chinese_wait_;
    }
    if (key && key->action_kind == ActionKind::Dictation && v.disabled_keys.contains(key->id)) {
        return false; // Let press_key reject it now, before a queued edit can enable it.
    }
    if (!key && !editor && !(swipe && renderer.swipe_key(v, x, y))) {
        return false; // Shortcut buttons keep their own identity and delivery checks.
    }
    bool suppress_plain_tap = replay_suppress_plain_tap_;
    if (chip) {
        // A caret tap or mode key has its own release-time validity check.
        // Do not turn it into a click after the selection has settled.
        if (editor || !key || key->action_kind == ActionKind::Emoji ||
            key->action_kind == ActionKind::Dictation || candidate_list_) {
            return false;
        }
        // Editing and navigation still address the open reading. Never
        // replay Backspace, a selection number or Enter as raw input after
        // the candidate has consumed that reading.
        const auto& code = key->action;
        const auto mods = keyboard_.modifiers();
        if (cjk_key(*key, false, mods)) {
            const bool number = code.size() == 6 && code.starts_with("Digit") && code.back() >= '1' &&
                                code.back() <= '5' && (!cjk_->phonetic_keys() || cjk_->choosing());
            const bool page = cjk_->syllables() && (code == "Minus" || code == "Equal");
            // Preserve the pointer events: Shift can itself be queued and
            // a drag can still turn a digit or page key into punctuation.
            suppress_plain_tap = number || page;
            if (code == "Enter" || code == "NumpadEnter" || (code == "Space" && !cjk_->takes_space())) {
                return true; // The chip already owns this choice.
            }
            if (code == "Escape" || code == "Backspace" || code == "Delete" ||
                code.starts_with("Arrow") || code == "Home" || code == "End") {
                candidates_.cancel();
                discard_lost_chip_input();
                return false;
            }
        }
        waiting_chip_ = chip;
    } else if (swipe || pending_tap_ ||
               (validating && key && chinese_punctuation(*key, keyboard_.modifiers()))) {
        chinese_wait_ = true;
    } else if (ranking && (!japanese_holding() || replaying_input_)) {
        // While the candidate list is being calculated, typing and editing can
        // supersede it. A press that accepts this reading must wait in order.
        if (key && edits_pending_reading(*key, keyboard_.modifiers())) {
            return false;
        }
        chinese_wait_ = true;
    } else if (replaying_input_ || !japanese_holding()) {
        // Other open-body edits do not need the table.
        return false;
    }
    if (key && conversion_pending_last()) {
        // ⌫ and Esc go on to leave it (japanese_key()), so a held ⌫ still
        // repeats on the reading after; ↶ leaves it here, as its press.
        if (key->action_kind == ActionKind::Flick && key->action == flick_undo_slot) {
            leave_pending_conversion();
            return true;
        }
        if (key->action == "Backspace" || key->action == "Escape") {
            return false;
        }
    }
    auto input = HeldInput::pointer_event(HeldInput::Kind::Down, pointer, x, y, now);
    input.suppress_plain_tap = suppress_plain_tap;
    if (key && key->action_kind == ActionKind::Dictation) {
        // A press may wait more than once. Keep the original focus even
        // when the editor itself survives a switch of foreground window.
        if (replaying_input_) {
            input.dictation = replay_dictation_;
        } else {
            input.dictation = snapshot_dictation_press(pointer, *key);
        }
    }
    hold_input(std::move(input));
    held_pointers_.insert(pointer);
    return true;
}
void App::replay_input() {
    while (!held_input_.empty() && !japanese_wait_ && !chinese_wait_ && !waiting_chip_) {
        auto input = std::move(held_input_.front());
        held_input_.pop_front();
        replaying_input_ = true;
        ConversionPrivacy privacy(replay_private_conversion_, input.private_conversion);
        replay_sample_time_ = input.sampled_at;
        replay_suppress_plain_tap_ = input.suppress_plain_tap;
        replay_dictation_ = std::move(input.dictation);
        try {
            switch (input.kind) {
            case HeldInput::Kind::Key:
                japanese_key(input.key, true, input.modifiers);
                break;
            case HeldInput::Kind::Pick:
                // Only on the candidates it was for: never another word in
                // the same place, which the user never saw.
                if (japanese_row() == input.row) {
                    pick_candidate(input.index);
                }
                break;
            case HeldInput::Kind::Down:
                down(input.pointer, input.x, input.y, input.now);
                break;
            case HeldInput::Kind::Move:
                move(input.pointer, input.x, input.y);
                break;
            case HeldInput::Kind::Up:
                up(input.pointer, input.x, input.y);
                break;
            case HeldInput::Kind::Cancel:
                cancel_pointer(input.pointer, input.clicked);
                break;
            case HeldInput::Kind::Control:
                action(input.control);
                break;
            case HeldInput::Kind::Shortcut:
                replay_shortcut(input.shortcut);
                break;
            case HeldInput::Kind::ShortcutStop:
                replay_shortcut_stop(input.shortcut);
                break;
            }
        } catch (const std::exception& error) {
            status_ = tr(error);
        }
        replay_suppress_plain_tap_ = false;
        replay_dictation_.reset();
        replaying_input_ = false;
        dirty = true;
    }
    if (held_input_.empty()) {
        held_pointers_.clear(); // What they do now acts at once.
    }
}
void App::cancel_swipe_followups() {
    // Outside native Chinese conversion the only reason for this wait is
    // a released swipe. Its dependent keys are unsafe even in the interval
    // between taking the worker result and replaying them on the next tick.
    if (!chinese_wait_ || (cjk_ && !cjk_latin_)) {
        return;
    }
    for (const auto pointer : held_pointers_) {
        hold_laser(pointer, false);
    }
    if (swipe_waiting_) {
        swipe_waiting_ = false;
        ++swipe_request_;
    }
    drop_held_input(true, false);
    dirty = true;
}
void App::drop_held_input(bool discard_composition, bool cancel_delivery) {
    // Input ending with the reading kept, as for Recenter or a drag, keeps
    // what waits too: those presses never reached the keys, and go in
    // order once the answer is in. A discarded reading takes it all with
    // it, and what the worker has yet to start for it.
    if (!discard_composition && !waiting_chip_) {
        // A key still held may never see its release now: the pointer
        // switched, the headset came off or a grab took it. It ends behind
        // its press where it was last, let go or canceled as the presses
        // that reached the keys, so it never stays down.
        for (const auto pointer : held_pointers_) {
            auto end = HeldInput::pointer_event(
                cancel_delivery ? HeldInput::Kind::Cancel : HeldInput::Kind::Up, pointer);
            bool positioned = false;
            for (auto at = held_input_.rbegin(); at != held_input_.rend(); ++at) {
                if (at->pointer != pointer) {
                    continue;
                }
                if (!positioned &&
                    (at->kind == HeldInput::Kind::Down || at->kind == HeldInput::Kind::Move)) {
                    end.x = at->x;
                    end.y = at->y;
                    end.private_conversion = at->private_conversion;
                    positioned = true;
                }
                if (at->kind == HeldInput::Kind::Down) {
                    // A synthetic release can finish a typing key, but only a
                    // physical release can confirm Send or another mode key.
                    if (at->dictation) {
                        end.kind = HeldInput::Kind::Cancel;
                    }
                    break;
                }
            }
            end.sampled_at = swipe_sample_time();
            held_input_.push_back(end);
        }
        held_pointers_.clear();
        return;
    }
    held_input_.clear();
    waiting_chip_ = 0;
    pending_tap_.reset();
    pinyin_swipe_pending_ = false;
    chinese_wait_ = false;
    held_pointers_.clear();
    japanese_wait_.reset();
    japanese_worker_.drop_waiting();
}
std::vector<std::string> App::japanese_row() const {
    if (composition_.converting()) {
        return composition_.candidates();
    }
    return composition_.live();
}
// A laser aimed over the panel, as from one key to another, is the user
// at work: it moved 60 px, about half a key, within 0.4 s, so at 150 px/s or
// more. A hand's tremor shakes a laser by a few pixels, at most a tenth of
// that, back and forth, and a resting hand's drift is slower.
void App::note_aiming(unsigned pointer, double x, double y) {
    constexpr double distance = 60, time = 0.4;
    const auto [aim, added] = aims_.try_emplace(pointer, Aim{x, y, mozc_clock_});
    if (added) {
        return;
    }
    if (mozc_clock_ - aim->second.at > time) {
        aim->second = {x, y, mozc_clock_};
    } else if (std::hypot(x - aim->second.x, y - aim->second.y) >= distance) {
        active_at_ = mozc_clock_;
        aim->second = {x, y, mozc_clock_};
    }
}
bool App::owns_anthy() const {
    return options_.mode != Mode::Describe && options_.mode != Mode::Render &&
           options_.mode != Mode::RenderSettings && options_.mode != Mode::RenderEmoji &&
           options_.mode != Mode::RenderDictation;
}
// Learning, always on as on Steam's keyboard, where the field may keep what
// is typed: never a password, PIN or terminal, whether the shell's hint or
// the output's own detection says terminal, as suggestions check (R138).
bool App::learning_allowed() const {
    // The desktop portal cannot identify password fields in other processes.
    return options_.input != InputBackend::DesktopPortal && !hint_no_suggestions() &&
           edit_keys() == EditKeys::Standard;
}
void App::apply_learning() {
    if (owns_anthy() && configure_anthy({true, anthy_home()}) && !restarting_anthy()) {
        restart_learning(false);
    }
}
void App::restart_learning(bool clear) {
    if (restarting_anthy()) {
        // A clear confirmed as another restart began goes once it is done.
        clear_queued_ |= clear;
        update_settings_ui();
        return;
    }
    clearing_learning_ = clear;
    anthy_restarting_ = true;
    // On the worker, between conversions, never in the middle of one: a
    // restart can't take Anthy away between a conversion and its learning.
    // Mozc forgets what it learned there too, after any phrase still being
    // learned.
    const bool mozc = clear && !mozc_server_.empty() && !options_.config_dir.empty();
    auto mozc_failed = std::make_shared<bool>(false);
    post_japanese_task(
        [clear, mozc, mozc_failed, profile = options_.config_dir] {
            if (mozc) {
                *mozc_failed = !clear_mozc_learning(profile);
            }
            restart_anthy(clear);
        },
        [this, mozc_failed] {
            mozc_clear_failed_ = *mozc_failed;
            learning_restarted();
        });
    update_settings_ui();
    dirty = true;
}
void App::learning_restarted() {
    anthy_restarting_ = false;
    if (std::exchange(clearing_learning_, false)) {
        report_status(ui(std::exchange(mozc_clear_failed_, false) ? "status.mozc-not-cleared"
                                                                  : "status.learned-cleared"));
    }
    if (std::exchange(clear_queued_, false)) {
        restart_learning(true);
        return;
    }
    learned_ = anthy_learned() || !next_words_.empty() || !japanese_choices_.empty() ||
               !japanese_completions_.empty() ||
               (!mozc_server_.empty() && mozc_learned(options_.config_dir));
    apply_learning(); // learning changed while it restarted
    update_settings_ui();
    dirty = true;
}
namespace {
// The Clear learned words popup: up to four rows in a column, then two
// columns, then three of up to five shorter rows; every word list fits.
struct LearnedGrid {
    std::size_t columns, rows;
    double row_height;
};
LearnedGrid learned_grid(std::size_t count) {
    const std::size_t columns = count <= 4 ? 1 : count <= 8 ? 2 : 3;
    const std::size_t rows = std::max<std::size_t>(1, (count + columns - 1) / columns);
    return {columns, rows, rows <= 4 ? 70.0 : 56.0};
}
constexpr double learned_column_width = 440, learned_column_gap = 30;
} // namespace
std::vector<App::LearnedRow> App::learned_rows() {
    std::vector<LearnedRow> rows;
    std::set<std::string> lexicons;
    for (const auto& [id, language] : profiles_.languages) {
        if (!language.swipe_lexicon.empty()) {
            lexicons.insert(language.swipe_lexicon);
        }
    }
    for (const auto& lexicon : lexicons) {
        std::error_code error;
        // Only a list with a file, or words this run, is read.
        if (options_.config_dir.empty() ||
            (!learned_words_.contains(lexicon) &&
             !std::filesystem::exists(options_.config_dir / "words" / (lexicon + ".tsv"), error))) {
            continue;
        }
        if (const auto count = learned_words(lexicon).size(); count > 0) {
            rows.push_back(
                {lexicon, word_list_name(lexicon),
                 tr("popup.clear-learned.row.words", {{"count", static_cast<long long>(count)}})});
        }
    }
    if (learned_) {
        // Our own Anthy record, Mozc profile, choices and next words; never
        // Steam's keyboard's. Titled like the word lists, by English name.
        rows.push_back({"japanese", "Japanese", tr("popup.clear-learned.row.conversions")});
    }
    if (chinese_learned()) {
        // What the Pinyin and Zhuyin engines learned, in our config folder only.
        rows.push_back({"chinese", "Chinese", tr("popup.clear-learned.row.conversions")});
    }
    std::sort(rows.begin(), rows.end(),
              [](const LearnedRow& a, const LearnedRow& b) { return a.title < b.title; });
    return rows;
}
bool App::anything_learned() {
    // Asked for each Settings update: it reads no words file, only their sizes.
    if (learned_ || chinese_learned()) {
        return true;
    }
    for (const auto& [lexicon, learned] : learned_words_) {
        if (learned.loaded() && !learned.empty()) {
            return true;
        }
    }
    if (options_.config_dir.empty()) {
        return false;
    }
    std::set<std::string> lexicons;
    for (const auto& [id, language] : profiles_.languages) {
        lexicons.insert(language.swipe_lexicon);
    }
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(options_.config_dir / "words", error)) {
        const auto lexicon = entry.path().stem().string();
        const auto known = learned_words_.find(lexicon);
        std::error_code size_error;
        if (entry.path().extension() == ".tsv" && lexicons.contains(lexicon) &&
            (known == learned_words_.end() || !known->second.loaded()) &&
            entry.file_size(size_error) > 0 && !size_error) {
            return true;
        }
    }
    return false;
}
void App::clear_learned(const std::vector<LearnedRow>& rows) {
    bool japanese = false;
    for (const auto& row : rows) {
        if (row.on && row.id == "japanese") {
            japanese = true;
        } else if (row.on && row.id == "chinese") {
            clear_chinese_learning();
        } else if (row.on) {
            std::erase_if(word_learning_, [&](const PendingWordLearning& observation) {
                if (observation.lexicon != row.id) {
                    return false;
                }
                observation.receipt->invalid = true;
                return true;
            });
            const auto active = profiles_.languages.find(word_language());
            if (active != profiles_.languages.end() && active->second.swipe_lexicon == row.id) {
                lose_word();
            }
            learned_words(row.id).clear();
        }
    }
    update_typing_suggestions();
    if (japanese) {
        discard_japanese_learning();
        next_words_.clear();
        japanese_choices_.clear();
        japanese_completions_.clear();
        choices_snapshot_.reset();
        completions_snapshot_.reset();
        last_commit_.reset();
        follow_up_.reset();
        restart_learning(true); // Reports once Anthy and Mozc are done.
    } else {
        report_status(ui("status.learned-cleared"));
        update_settings_ui();
    }
    dirty = true;
}
std::string App::word_list_name(const std::string& lexicon) const {
    std::vector<std::string> names;
    for (const auto& [id, language] : profiles_.languages) {
        if (language.swipe_lexicon == lexicon) {
            names.push_back(language.name);
        }
    }
    if (names.empty()) {
        return lexicon;
    }
    // Keyboards differ after a comma (German, QWERTY), regions in brackets
    // (French (Belgium)); a region all of them share stays: English (UK).
    for (const auto* cut : {", ", " ("}) {
        for (auto& name : names) {
            name = name.substr(0, name.find(cut));
        }
        if (std::all_of(names.begin(), names.end(),
                        [&](const auto& name) { return name == names.front(); })) {
            break;
        }
    }
    return names.front();
}
Rect App::learned_popup_bounds() const {
    const auto grid = learned_grid(learned_rows_.size());
    const auto columns = static_cast<double>(grid.columns);
    const double width = grid.columns == 1
                             ? 660
                             : 80 + columns * learned_column_width + (columns - 1) * learned_column_gap;
    // Title and text, the rows, then the buttons.
    const double height = 235 + static_cast<double>(grid.rows) * grid.row_height;
    return {(panel_width - width) / 2, (panel_height - height) / 2, width, height};
}
Rect App::learned_row_bounds(std::size_t row) const {
    const auto grid = learned_grid(learned_rows_.size());
    const auto panel = learned_popup_bounds();
    const double width = grid.columns == 1 ? panel.width - 80 : learned_column_width;
    return {panel.x + 40 + static_cast<double>(row / grid.rows) * (width + learned_column_gap),
            panel.y + 150 + static_cast<double>(row % grid.rows) * grid.row_height, width,
            grid.row_height - 8};
}
bool App::japanese() const {
    return !hint_private() &&
           profiles_.languages.at(settings_.active.language).input_method.starts_with("japanese-");
}
void App::enter_private_field() {
    // Keep deliberate keys already in the queue, including a held tap.
    // Abandon assistance before closing a view can finish any pending input.
    output_.keep_direct_keys();
    discard_word_learning();
    forget_swiped_word();
    lose_word();
    swipe_waiting_ = false;
    if (swipe_track_) {
        keyboard_.cancel_pointer(swipe_track_->pointer);
        swipe_track_.reset();
    }
    if (key_flick_) {
        key_flick_->after_swipe = false;
    }
    if (flick_track_) {
        keyboard_.cancel_pointer(flick_track_->pointer);
        flick_track_.reset();
    }
    flick_toggle_.reset();
    drop_held_input(true, true);
    stop_local_repeat(reading_repeat_);
    reopen_.reset();
    reopening_.reset();
    last_commit_.reset();
    follow_up_.reset();
    composition_.cancel();
    if (profile_cjk_) {
        profile_cjk_->cancel();
    }
    sync_candidates();
    if (direct_active()) {
        stop_direct({}, false);
    }
    close_dictation();
    close_emoji();
    stop_shortcut_run("the field changed");
}
void App::refresh_typing() {
    const bool ready = output_.pump();
    const bool reset = output_.take_input_reset();
    const bool can_resume = output_.can_resume();
    if (reset || (backend_ready_ && !ready)) {
        native_num_requested_.reset();
        // A portal device may pause or disappear without a window change.
        // Collect the delivered prefix before cancel() clears the queue.
        if (options_.input == InputBackend::DesktopPortal && direct_active()) {
            if (direct_destination_ && destination_moved(*direct_destination_)) {
                pause_direct_for_target(window_status);
            } else {
                pause_direct_for_target();
            }
        }
        // Clear UI holds even if input was already disabled by a hidden dashboard.
        // The backend has released its keys; never replay those holds on resume.
        cancel();
    }
    dirty |= ready != backend_ready_ || can_resume != backend_can_resume_;
    backend_ready_ = ready;
    backend_can_resume_ = can_resume;
    const auto& language = profiles_.languages.at(settings_.active.language);
    text_transport_ready_ = output_.text_available();
    text_ready_ = (unicode_mode() || japanese() || cjk_) && text_transport_ready_;
    // Unicode mode owns character mapping. Only physical-only backends and
    // external JIS still rely on a declared receiving-session keymap.
    const bool matching = target_language_ && same_keymap(*target_language_, language) &&
                          (japanese() || cjk_ || options_.target_language == settings_.active.language);
    // Hidden panels and native handoffs deliberately pause interaction. That is
    // separate from an unavailable typing backend and must not show a warning.
    // With the shell's sink on, typing goes to the sink alone and needs a
    // context to address (docs/integration.md, Typing context).
    const bool typing_ready =
        sink_on()
            ? options_.mode == Mode::Vr && host_.context.has_value() && text_ready_ && backend_ready_
            : options_.start_enabled && options_.mode == Mode::Vr &&
                  options_.input != InputBackend::None &&
                  (unicode_mode() ? text_ready_ : matching && (!(japanese() || cjk_) || text_ready_)) &&
                  backend_ready_ && !(native_session_ && external_jis());
    dirty |= typing_ready_ != typing_ready;
    typing_ready_ = typing_ready;
    if (output_.enabled() && !(interaction_active_ && typing_ready_ && !target_missing())) {
        // Transport loss ends key ownership, but unsent composition stays for
        // an explicit retry once text delivery is available again.
        const auto stop = [&] {
            cancel(false, "no typing target");
            output_.set_enabled(false);
            after_digit_ = false; // The target went: no digit before (R158).
        };
        if (direct_) {
            // So does the rest of a Type as I speak phrase another window
            // stopped: its card asks for Enter, which stays local and retries
            // it once a window has the keys, as when the dashboard is opened
            // to pick that window. Disabling cancels too, so it goes inside.
            output_.keeping_retry(stop);
        } else {
            stop();
        }
    }
    // A panel held open for dictation without a Steam field sends nothing:
    // the focused application did not ask for this text.
    output_.set_enabled(interaction_active_ && typing_ready_ && !target_missing());
    observe_direct_target();
}
void App::convert_japanese() {
    japanese_step([](JapaneseComposer& composer) {
        composer.convert();
        return true;
    });
    if (japanese_wait_ && japanese_wait_->id) {
        japanese_wait_->convert = true;
    }
}
bool App::conversion_pending_last() const {
    if (!japanese_wait_) {
        return false;
    }
    if (japanese_wait_->convert) {
        return held_input_.empty();
    }
    // 変換 waiting for the answers already out before it.
    return japanese_wait_->id == 0 && held_input_.size() == 1 &&
           held_input_.front().kind == HeldInput::Kind::Key;
}
void App::leave_pending_conversion() {
    // Its answer comes back to no one; the reading stays as typed.
    held_input_.clear();
    chinese_wait_ = false;
    japanese_wait_.reset();
    dirty = true;
}
void App::commit_japanese() {
    observe_composition_focus();
    observe_japanese_learning();
    flick_toggle_.reset();
    reopen_.reset();
    const auto text = composition_.commit_text();
    if (text.empty()) {
        return;
    }
    const auto reading = composition_.reopen_reading();
    const auto context = japanese_context();
    const auto destination = context.destination;
    const SwipedOutput committed_destination(output_, destination, false);
    const bool learning = learning_allowed();
    const auto learning_generation = japanese_learning_generation_;
    auto receipt = learning && !local_text() && text_output_ == &output_
                       ? std::make_shared<OutputController::Receipt>()
                       : nullptr;
    if (receipt) {
        receipt->destination = destination;
    }
    const WordOutput delivery(output_, receipt);
    if (preview_output()) {
        composition_.cancel();
        drop_live_requests();
        status_ = tr("status.preview-committed");
    } else if (const auto queued = output_.queued(); text_output_->commit_text(text)) {
        JapaneseLearning observation;
        observation.context = context;
        observation.generation = learning_generation;
        observation.receipt = receipt;
        observation.text = text;
        if (learning) {
            observation.typed = composition_.typed_reading();
            observation.words = composition_.word_choices();
        }
        follow_commit(observation, queued);
        composition_.set_learning(learning);
        admit_japanese_learning(std::move(observation), &composition_);
        composition_.cancel();
        drop_live_requests();
        status_.clear();
        if (learning_generation == japanese_learning_generation_ &&
            (local_text() || japanese_context_is(context))) {
            follow_up_ = text;
            follow_up_context_ = context;
        }
        // ↶ may bring a kana phrase back straight after (Gboard's 確定取り消し).
        if (japanese_typing() && !local_text()) {
            reopen_ = Reopen{
                text, reading, output_.queued(), output_.failures(), output_.cancels(), destination};
        }
    } else {
        commit_failed();
    }
}
namespace {
bool punctuation_only(const std::string& text) {
    for (const char* p = text.c_str(); *p; p = g_utf8_next_char(p)) {
        if (!g_unichar_ispunct(g_utf8_get_char(p))) {
            return false;
        }
    }
    return true;
}
} // namespace
const std::vector<std::string>& App::follow_ups() const {
    const auto after = follow_up_.value_or("");
    const bool learning = follow_up_ && learning_allowed();
    if (follow_ups_ && follow_ups_->after == after && follow_ups_->learning == learning) {
        return follow_ups_->texts; // Scanning the pairs at every tick would cost.
    }
    // What followed this phrase before, then the punctuation that most
    // often follows a phrase, as phones offer it.
    std::vector<std::string> result;
    if (learning) {
        result = next_words_.after(after, 3);
    }
    for (const auto* mark : {"。", "、", "！", "？"}) {
        if (std::find(result.begin(), result.end(), mark) == result.end()) {
            result.emplace_back(mark);
        }
    }
    follow_ups_ = FollowUps{after, learning, std::move(result)};
    return follow_ups_->texts;
}
void App::observe_japanese_context() {
    if (local_text() || (!last_commit_ && !follow_up_)) {
        return;
    }
    const auto destination = output_.focus();
    const auto matches = [&](const JapaneseContext& context) {
        return context.destination == destination && context.field == host_.context;
    };
    if (last_commit_ && !matches(last_commit_->context)) {
        last_commit_.reset();
    }
    if (follow_up_ && (!follow_up_context_ || !matches(*follow_up_context_))) {
        follow_up_.reset();
        follow_up_context_.reset();
        follow_ups_.reset();
        candidates_.cancel(); // A held offer belongs to the phrase's destination too.
        sync_candidates();
        dirty = true;
    }
}
void App::type_follow_up(const std::string& text) {
    observe_japanese_context();
    observe_japanese_learning();
    if (!follow_up_) {
        return;
    }
    const auto context = japanese_context();
    const SwipedOutput committed_destination(output_, context.destination, false);
    const auto learning_generation = japanese_learning_generation_;
    auto receipt = learning_allowed() && !local_text() && text_output_ == &output_
                       ? std::make_shared<OutputController::Receipt>()
                       : nullptr;
    if (receipt) {
        receipt->destination = context.destination;
    }
    const WordOutput delivery(output_, receipt);
    reopen_.reset();
    follow_up_.reset();
    if (preview_output()) {
        status_ = tr("status.preview-committed");
    } else if (const auto queued = output_.queued(); text_output_->commit_text(text)) {
        JapaneseLearning observation;
        observation.context = context;
        observation.generation = learning_generation;
        observation.receipt = receipt;
        observation.text = text;
        follow_commit(observation, queued);
        admit_japanese_learning(std::move(observation));
        // A phrase offers what followed it in turn; punctuation ends the run.
        if (!punctuation_only(text) && learning_generation == japanese_learning_generation_ &&
            (local_text() || japanese_context_is(context))) {
            follow_up_ = text;
            follow_up_context_ = context;
        }
    } else {
        commit_failed();
    }
}
void App::follow_commit(JapaneseLearning& learning, std::uint64_t queued_before) {
    learning.adjacency_generation = japanese_adjacency_generation_;
    follow_ups_.reset();
    if (local_text() || punctuation_only(learning.text) ||
        learning.generation != japanese_learning_generation_ || !japanese_context_is(learning.context) ||
        !learning_allowed()) {
        last_commit_.reset();
        return;
    }
    if (last_commit_ && last_commit_->queued == queued_before &&
        last_commit_->context == learning.context) {
        learning.previous = last_commit_->text;
        learning.previous_receipt = last_commit_->receipt;
    }
    last_commit_ = LastCommit{learning.text, output_.queued(), learning.context, learning.receipt};
}
void App::admit_japanese_learning(JapaneseLearning learning, JapaneseComposer* current) {
    if (learning.generation != japanese_learning_generation_ || !learning_allowed() ||
        (!local_text() && !japanese_context_is(learning.context)) ||
        (learning.receipt && learning.receipt->invalid)) {
        return;
    }
    const bool pending = (learning.receipt && learning.receipt->pending) ||
                         (learning.previous_receipt && learning.previous_receipt->pending);
    if (!pending) {
        // This admission may also have confirmed older queued choices.
        // Record them first so the newest choice remains the newest.
        observe_japanese_learning();
        if (learning.generation == japanese_learning_generation_ && learning_allowed() &&
            (local_text() || japanese_context_is(learning.context))) {
            record_japanese_learning(learning, current);
        }
        return;
    }
    if (current && current->learns_commit()) {
        learning.composer = std::make_unique<JapaneseComposer>(japanese_copy());
    }
    // Every waiting observation owns a queued commit. Keep the bound even
    // for unusual replacement TextOutputs that submit more than one entry.
    if (japanese_learning_.size() < OutputController::capacity) {
        japanese_learning_.push_back(std::move(learning));
    }
}
void App::record_japanese_learning(JapaneseLearning& learning, JapaneseComposer* current) {
    if (learning.adjacency_generation == japanese_adjacency_generation_ && !learning.previous.empty() &&
        (!learning.previous_receipt || !learning.previous_receipt->invalid)) {
        next_words_.record(learning.previous, learning.text);
        next_words_.touch(monotonic_seconds());
        follow_ups_.reset();
        learned_ = true;
        dirty = true;
    }
    const bool listed = !learning.typed.empty() && !japanese_preferred_.exact(learning.typed, 1).empty();
    if (listed) {
        japanese_choices_.record(learning.typed, learning.text);
    }
    for (const auto& [word, form] : learning.words) {
        if (!listed || word != learning.typed || form != learning.text) {
            japanese_choices_.record(word, form); // A whole-phrase choice counts only once.
        }
    }
    if (listed || !learning.words.empty()) {
        choices_snapshot_.reset();
        japanese_choices_.touch(monotonic_seconds());
    }
    if (!learning.typed.empty() && learning.text != learning.typed) {
        japanese_completions_.record(learning.typed, learning.text);
        completions_snapshot_.reset();
        japanese_completions_.touch(monotonic_seconds());
    }
    if (current) {
        learn_japanese(current == &composition_ ? nullptr : current);
    }
}
void App::observe_japanese_learning() {
    if (japanese_learning_.empty()) {
        return; // No focus query, scan, timer or worker task while idle.
    }
    const auto destination = output_.focus();
    const bool allowed = learning_allowed() && !local_text();
    std::vector<JapaneseLearning> confirmed;
    for (auto it = japanese_learning_.begin(); it != japanese_learning_.end();) {
        if (!allowed || it->generation != japanese_learning_generation_ ||
            it->context.destination != destination || it->context.field != host_.context ||
            (it->receipt && it->receipt->invalid)) {
            it = japanese_learning_.erase(it);
            continue;
        }
        if ((it->receipt && it->receipt->pending) ||
            (it->previous_receipt && it->previous_receipt->pending)) {
            ++it;
            continue;
        }
        confirmed.push_back(std::move(*it));
        it = japanese_learning_.erase(it);
    }
    // Engine work can take ready worker answers in synchronous tests. Keep
    // no queue iterator across it, because those answers may accept new input.
    for (auto& learning : confirmed) {
        if (learning.generation == japanese_learning_generation_ && learning_allowed() &&
            !local_text() && japanese_context_is(learning.context)) {
            record_japanese_learning(learning, learning.composer.get());
        }
    }
}
void App::tick_next_words() {
    // Written a little after the last change, not at every commit.
    // One that can't be written, as in a full config folder, waits as long
    // again, rather than trying at every frame.
    const double now = monotonic_seconds();
    for (auto* store : {&next_words_, &japanese_choices_, &japanese_completions_}) {
        if (store->dirty() && now - store->changed_at() >= 2 && !store->save()) {
            store->touch(now);
        }
    }
    for (auto& [lexicon, learned] : learned_words_) {
        if (learned.dirty() && now - learned.changed_at() >= 2 && !learned.save()) {
            learned.touch(now);
        }
    }
}
bool App::japanese_key(const Key& key, bool execute, const std::set<int>& mods) {
    if (!japanese() || key.action_kind != ActionKind::Key) {
        return false;
    }
    const auto& code = key.action;
    if (code == "ZenkakuHankaku" || code == "KanaMode") {
        if (execute) {
            commit_japanese(); // as A / あ does
            if (composition_.empty()) {
                japanese_latin_ = !japanese_latin_;
                flick_digits_ = false;
                script_changed();
                reopen_.reset();
            }
        }
        return true;
    }
    if (!japanese_typing()) {
        return false;
    }
    for (const char* modifier :
         {"ControlLeft", "ControlRight", "AltLeft", "AltRight", "MetaLeft", "MetaRight"}) {
        if (mods.contains(key_code(modifier))) {
            return false;
        }
    }
    const bool shift = mods.contains(key_code("ShiftLeft")) || mods.contains(key_code("ShiftRight"));
    const bool composing = !composition_.empty();
    // → ends a toggle, so the same flick key can type its first kana again.
    if (code == "ArrowRight" && flick_toggle_ && composing) {
        if (execute) {
            flick_toggle_.reset();
        }
        return true;
    }
    if (execute) {
        flick_toggle_.reset();
    }
    if (code == "Convert" || (code == "Space" && composing)) {
        if (execute && !composition_.converting() && !japanese_settled()) {
            // A live request still out may change what 変換 would use: this
            // and what follows wait for every answer, then go in order.
            hold_input(HeldInput::key_press(key, mods));
            japanese_wait_ = JapaneseWait{};
            settle_japanese();
            return true;
        }
        if (execute) {
            if (shift && composition_.converting()) {
                composition_.cycle(-1);
            } else {
                convert_japanese();
            }
        }
        return true;
    }
    if (code == "NonConvert" || (composing && (code == "F6" || code == "F7"))) {
        if (execute) {
            composition_.script(code == "F7");
        }
        return true;
    }
    // ↑ and ↓ step through candidates while converting. Before that, like
    // Tab or Home, they commit the reading and then move the field's cursor.
    if (composing && (code == "Enter" || code == "NumpadEnter" || code == "Backspace" ||
                      code == "Escape" || code == "ArrowLeft" || code == "ArrowRight" ||
                      ((code == "ArrowUp" || code == "ArrowDown") && composition_.converting()))) {
        if (execute && (code == "Backspace" || code == "Escape") && conversion_pending_last()) {
            leave_pending_conversion(); // As it would leave the conversion.
            return true;
        }
        const bool flick =
            profiles_.languages.at(settings_.active.language).input_method == "japanese-flick";
        if (execute) {
            if ((code == "Enter" || code == "NumpadEnter") && flick && composition_.converting()) {
                // As on a phone (Mozc's on-screen Enter), 確定 settles the
                // active segment as shown and moves on; in the last segment
                // it commits the phrase. A PC keyboard's Enter commits it all.
                if (composition_.choose(composition_.selected())) {
                    commit_japanese();
                }
            } else if (code == "Enter" || code == "NumpadEnter") {
                commit_japanese();
            } else if (code == "Backspace") {
                if (flick && composition_.converting() && composition_.active_segment() > 0) {
                    // On a phone the segments 確定 settled are typed already,
                    // so ⌫ never undoes them: it steps back a segment here,
                    // keeping the choices made, and leaves at the first.
                    composition_.segment(-1);
                } else {
                    composition_.backspace();
                }
            } else if (code == "Escape") {
                if (composition_.converting()) {
                    composition_.unconvert();
                } else {
                    composition_.cancel();
                }
            } else if (code == "ArrowLeft" || code == "ArrowRight") {
                // Before conversion the arrows move the cursor in the reading.
                // While converting, phones resize the segment with them and PC
                // IMEs with Shift; the other moves to the next segment.
                const int direction = code == "ArrowLeft" ? -1 : 1;
                if (!composition_.converting()) {
                    composition_.move(direction);
                } else if (flick != shift) {
                    japanese_step([direction](JapaneseComposer& composer) {
                        composer.resize(direction);
                        return true;
                    });
                } else {
                    composition_.segment(direction);
                }
            } else {
                composition_.cycle(code == "ArrowUp" ? -1 : 1);
            }
        }
        return true;
    }
    const auto& language = profiles_.languages.at(settings_.active.language);
    if (language.input_method == "japanese-kana") {
        const auto& map =
            shift && language.kana_shift.contains(code) ? language.kana_shift : language.kana;
        if (auto it = map.find(code); it != map.end()) {
            if (execute) {
                if (composition_.converting()) {
                    commit_japanese();
                    if (!composition_.empty()) {
                        return true;
                    }
                }
                composition_.kana(it->second == "゛"   ? "\u3099"
                                  : it->second == "゜" ? "\u309a"
                                                       : it->second);
            }
            return true;
        }
        return false;
    }
    if (code == "Space") {
        return false; // With no preedit, Space remains ordinary Unicode output.
    }
    // Legends may be cosmetic overrides. Composition follows the actual XKB
    // symbol, including Shift/Caps, independently of the displayed label.
    const auto character =
        xkb_keysym_to_utf32(keymap_->symbol(key, mods, keyboard_.caps(), keyboard_.num()));
    if (character >= 0x20 && character <= 0x7e && !is_modifier(key_code(code))) {
        if (execute) {
            if (composition_.converting()) {
                commit_japanese();
                if (!composition_.empty()) {
                    return true;
                }
            }
            if (flick_mode() == FlickMode::Latin) {
                // The flick layout's English page: as typed, not romaji.
                composition_.kana(std::string(1, static_cast<char>(character)));
            } else {
                composition_.roman(static_cast<char>(character));
            }
        }
        return true;
    }
    // Beyond ASCII, such as the JIS ¥ key's ¥: into the reading as typed,
    // ¥ full-width as romaji's other symbols are (￥; its half-width form is
    // among the candidates).
    if (character > 0x7e && g_unichar_isprint(character) && !is_modifier(key_code(code))) {
        if (execute) {
            if (composition_.converting()) {
                commit_japanese();
                if (!composition_.empty()) {
                    return true;
                }
            }
            char text[8]{};
            const gunichar typed = character == 0xa5 ? 0xffe5 : character;
            composition_.kana(
                std::string(text, static_cast<std::size_t>(g_unichar_to_utf8(typed, text))));
        }
        return true;
    }
    return false;
}
bool App::unicode_mode() const {
    const auto& language = profiles_.languages.at(settings_.active.language);
    // External JIS explicitly delegates conversion to a system IME.
    const bool external_jis = language.input_method == "xkb" && language.keymap == "jp";
    return options_.input != InputBackend::Uinput && !external_jis;
}
bool App::text_key(const Key& key, const std::set<int>& mods) const {
    if (key.action_kind == ActionKind::Key && key.action == "NumLock") {
        return true; // Remember one local preference in every input mode.
    }
    if (!unicode_mode() || key.action_kind != ActionKind::Key) {
        return false;
    }
    if (key.action == "CapsLock" || key.action == "NumLock") {
        return true;
    }
    for (const auto* name : {"ControlLeft", "ControlRight", "AltLeft", "MetaLeft", "MetaRight"}) {
        if (mods.contains(key_code(name))) {
            return false;
        }
    }
    if (mods.contains(key_code("AltRight"))) {
        Key alt;
        alt.action_kind = ActionKind::Key;
        alt.action = "AltRight";
        if (keymap_->symbol(alt, {}, false, false) != XKB_KEY_ISO_Level3_Shift) {
            return false;
        }
    }
    const auto symbol = keymap_->symbol(key, mods, keyboard_.caps(), keyboard_.num());
    return symbol == XKB_KEY_KP_Begin || LanguageMap::printable(symbol);
}
void App::update_output_status() {
    if (auto status = output_.take_status()) {
        // The queue clears its own failure message once it drains again; keep
        // the notice that the swipe alternatives were removed until news.
        if (status->key.empty() && std::exchange(swipe_notice_, false)) {
            return;
        }
        swipe_notice_ = false;
        if (status->key.empty() && passing_status_ && status_ == passing_status_->first) {
            return; // An empty queue must not erase a refusal before it can be read.
        }
        if (status->key == "output.input-not-sent" && !output_.retry_available()) {
            show_passing_status(tr(*status));
        } else {
            status_ = tr(*status);
            dirty = true;
        }
    }
}
bool App::direct_retry_target() const {
    if (!output_.enabled() || target_missing() || hint_private()) {
        return false;
    }
    if (sink_on()) {
        return host_.context.has_value();
    }
    if (native_request_) {
        return true;
    }
    // When Steam loses its field, only explicit Keep open permits routing
    // to a local window. A previously named window must have a successor.
    if (direct_request_ && !keep_open()) {
        return false;
    }
    return (!direct_request_ && (!direct_destination_ || !direct_destination_->window)) ||
           output_.focused_window() != 0;
}

bool App::retry_output() {
    if (direct_) {
        if (!direct_retry_target()) {
            return false;
        }
        direct_request_ = native_request_;
        direct_destination_ = output_.focus(); // The user chose where the rest goes.
    }
    const bool accepted = output_.retry();
    update_output_status();
    return accepted;
}
int App::chord_code(const EditChord& chord) {
    const int fallback = key_code(chord.key);
    return unicode_mode() ? output_.shortcut_code(chord.symbol, fallback) : fallback;
}
std::vector<int> App::paste_keys() {
    const auto chord = edit_chord(EditAction::Paste, edit_keys());
    if (!chord.sends()) {
        return {};
    }
    auto keys = chord.modifiers;
    keys.push_back(chord_code(chord));
    return keys;
}
int App::native_code(const Key& key, const std::set<int>& mods) {
    // A JIS keyboard sends 半/全 as the grave key: XKB's jp keymap puts
    // Zenkaku_Hankaku there (<HZTG> is <TLDE>) and nothing on
    // KEY_ZENKAKUHANKAKU. Local composition takes the key before this.
    if (external_jis() && key.action_kind == ActionKind::Key && key.action == "ZenkakuHankaku") {
        return KEY_GRAVE;
    }
    if (!unicode_mode()) {
        return 0;
    }
    if (key.action_kind == ActionKind::Shortcut) {
        return chord_code(edit_chord(edit_action(key.action), edit_keys()));
    }
    if (key.action.starts_with("Numpad")) {
        // Num Lock is local in Unicode mode. Send explicit navigation codes,
        // so the receiving system's Num Lock cannot turn Home into '7'.
        switch (keymap_->symbol(key, mods, keyboard_.caps(), keyboard_.num())) {
        case XKB_KEY_KP_Home:
            return KEY_HOME;
        case XKB_KEY_KP_End:
            return KEY_END;
        case XKB_KEY_KP_Left:
            return KEY_LEFT;
        case XKB_KEY_KP_Right:
            return KEY_RIGHT;
        case XKB_KEY_KP_Up:
            return KEY_UP;
        case XKB_KEY_KP_Down:
            return KEY_DOWN;
        case XKB_KEY_KP_Prior:
            return KEY_PAGEUP;
        case XKB_KEY_KP_Next:
            return KEY_PAGEDOWN;
        case XKB_KEY_KP_Insert:
            return KEY_INSERT;
        case XKB_KEY_KP_Delete:
            return KEY_DELETE;
        default:
            break;
        }
    }
    auto shortcut_symbol = xkb_keysym_to_lower(keymap_->symbol(key, {}, false, false));
    if (!mods.empty() && (key.action.starts_with("Key") ||
                          (shortcut_symbol >= XKB_KEY_a && shortcut_symbol <= XKB_KEY_z))) {
        auto symbol = shortcut_symbol;
        // Cyrillic and IME shortcuts conventionally retain their Latin physical
        // counterparts; Latin layouts use their displayed letter (AZERTY A, etc.).
        if (symbol < XKB_KEY_a || symbol > XKB_KEY_z) {
            symbol = static_cast<xkb_keysym_t>(g_ascii_tolower(key.action.back()));
        }
        const int fallback = key_code(
            "Key" + std::string(1, static_cast<char>(g_ascii_toupper(static_cast<char>(symbol)))));
        return output_.shortcut_code(symbol, fallback);
    }
    return 0;
}
void App::choose_cjk(int index) {
    if (!cjk_) {
        return;
    }
    cjk_->choose(index);
    if (!cjk_->has_reading()) {
        commit_cjk();
    }
}
void App::observe_chinese_learning() {
    if (chinese_learning_.empty()) {
        return; // No focus queries, engine calls or allocations while idle.
    }
    const auto destination = output_.focus();
    const bool allowed = learning_allowed() && !local_text();
    for (auto it = chinese_learning_.begin(); it != chinese_learning_.end();) {
        if (!allowed || it->generation != chinese_learning_generation_ ||
            it->destination != destination || it->field != host_.context || it->receipt->invalid) {
            it = chinese_learning_.erase(it);
        } else if (it->receipt->pending) {
            ++it;
        } else {
            // Detach before the engine call; its single-use action owns the
            // selected conversion independently of the composer's next reading.
            auto choice = std::move(it->choice);
            it = chinese_learning_.erase(it);
            chinese_unsaved_ |= choice->confirm();
        }
    }
}
void App::commit_cjk() {
    observe_composition_focus();
    observe_chinese_learning();
    if (!cjk_ || cjk_->empty()) {
        return;
    }
    cjk_->settle_ranking();
    const auto text = cjk_->text();
    const auto destination = composition_focus_ ? *composition_focus_ : output_.focus();
    const SwipedOutput committed_destination(output_, destination, false);
    const auto table_delivery = begin_table_delivery();
    if (text.empty()) {
        status_ = tr(no_reading_status); // It stays to be corrected, and the key is refused.
        return;
    }
    const bool learn = !preview_output() && learning_allowed() && !private_conversion_pending();
    const auto field = host_.context;
    const auto generation = chinese_learning_generation_;
    auto receipt = learn && !local_text() && text_output_ == &output_
                       ? std::make_shared<OutputController::Receipt>()
                       : nullptr;
    if (receipt) {
        receipt->destination = destination;
    }
    const WordOutput delivery(output_, receipt);
    // In dictation mode the editor takes the text, even in a preview.
    if (preview_output() || text_output_->commit_text(text)) {
        // Admission can consume an older acknowledgement. Learn that choice
        // first so the newly confirmed pick remains the most recent one.
        observe_chinese_learning();
        if (learn && learning_allowed() && generation == chinese_learning_generation_ &&
            (local_text() || (destination == output_.focus() && field == host_.context)) &&
            (!receipt || !receipt->invalid)) {
            if (!receipt || !receipt->pending) {
                cjk_->committed(true); // Preserve synchronous and older-module behavior.
                chinese_unsaved_ |= cjk_->chinese();
            } else if (chinese_learning_.size() < OutputController::capacity) {
                // Admission transferred text ownership. Only now may the
                // adapter detach its selected context and start a fresh one.
                if (auto choice = cjk_->snapshot_learning()) {
                    chinese_learning_.push_back(
                        {destination, field, generation, receipt, std::move(choice)});
                }
            }
        }
        cjk_->cancel();
        finish_table_delivery(table_delivery, text);
        status_.clear();
    } else {
        observe_table_context();
        commit_failed();
    }
}
bool App::replacing_dictation_selection() const {
    return dictation_open_ && editor_.has_selection() &&
           editor_.length() > DictationEditor::typing_limit;
}

void App::send_finished_syllables() {
    observe_composition_focus();
    observe_chinese_learning();
    const auto text = cjk_->finished();
    if (text.empty()) {
        return;
    }
    // An automatic prefix cannot consume the selection. Only a complete
    // correction can use all its room above the manual typing limit.
    if (replacing_dictation_selection()) {
        cjk_->retain_editor_prefix(DictationEditor::hard_limit);
        return;
    }
    const auto destination = composition_focus_ ? *composition_focus_ : output_.focus();
    const SwipedOutput committed_destination(output_, destination, false);
    const auto table_delivery = begin_table_delivery();
    const bool learn = (cjk_->phonetic_keys() || cjk_->syllables()) && !preview_output() &&
                       learning_allowed() && !private_conversion_pending();
    auto choice = learn ? cjk_->snapshot_finished_learning() : nullptr;
    const auto field = host_.context;
    const auto generation = chinese_learning_generation_;
    auto receipt = choice && !local_text() && text_output_ == &output_
                       ? std::make_shared<OutputController::Receipt>()
                       : nullptr;
    if (receipt) {
        receipt->destination = destination;
    }
    const WordOutput delivery(output_, receipt);
    // Refused, it stays ahead of the open syllable, to go with the next commit.
    if (preview_output() || text_output_->commit_text(text)) {
        observe_chinese_learning();
        if (learn && learning_allowed() && generation == chinese_learning_generation_ &&
            (local_text() || (destination == output_.focus() && field == host_.context)) &&
            (!receipt || !receipt->invalid)) {
            // Only choices carried by this prefix belong to its receipt. The
            // editable tail can still be refused, changed or cancelled later.
            if (choice) {
                if (!receipt || !receipt->pending) {
                    chinese_unsaved_ |= choice->confirm() && cjk_->chinese();
                } else if (chinese_learning_.size() < OutputController::capacity) {
                    chinese_learning_.push_back(
                        {destination, field, generation, receipt, std::move(choice)});
                }
            }
        }
        cjk_->drop_finished();
        finish_table_delivery(table_delivery, text);
    } else {
        observe_table_context();
        commit_failed();
    }
}
bool App::hangul_key(const Key& key, const std::set<int>& mods) {
    return cjk_ && !cjk_->chinese() && key.action_kind == ActionKind::Key &&
           key.action.starts_with("Key") && key.action.size() == 4 && cjk_key(key, false, mods);
}
bool App::latin_toggle(const Key& key) const {
    const auto& toggle = profiles_.languages.at(settings_.active.language).latin_toggle;
    return cjk_ && !toggle.empty() && key.action_kind == ActionKind::Key && key.action == toggle;
}
int App::ime_press_code(const Key& key) const {
    return latin_toggle(key) ? KEY_HANGEUL : 0;
}
void App::tick_japanese(double now) {
    dirty |= candidates_.tick(now).redraw;
    finish_reopen();
    if (!japanese()) {
        sync_candidates(); // A profile change leaves none.
        return;
    }
    composition_.set_learning(learning_allowed());
    if (!japanese_lists_preloaded_ && owns_anthy()) {
        // The worker reads the lists in before it first needs them, and
        // the emoji with them, so no conversion waits for that.
        japanese_lists_preloaded_ = true;
        japanese_worker_.post_task([this] {
            japanese_words_.preload();
            japanese_kaomoji_.preload();
            japanese_preferred_.preload();
            emoji_for({}, 0);
        });
    }
    // While Anthy restarts, or Japanese input waits, live candidates wait;
    // typing goes on. The worker converts: without Anthy, the reading still
    // commits as typed, and 変換 says why.
    std::string reading;
    if (japanese_typing() && !composition_.empty() && !composition_.converting() &&
        !composition_.live_current() && !restarting_anthy() && !japanese_holding() &&
        composition_.live_reading(reading)) {
        // After every kana, or once typing pauses (Options::live_candidate_pause).
        const auto typed = composition_.preedit();
        if (typed != live_typed_) {
            live_typed_ = typed;
            live_due_ = now + options_.live_candidate_pause;
        }
        if (now >= live_due_) {
            live_due_ = std::numeric_limits<double>::infinity(); // Once for each reading.
            if (reading != live_asked_ || composition_.clears() != live_asked_clears_) {
                live_asked_ = reading;
                live_asked_clears_ = composition_.clears();
                japanese_worker_.post(JapaneseWorker::Kind::Live, japanese_copy(),
                                      [](JapaneseComposer& copy) {
                                          copy.prepare_live();
                                          return true;
                                      });
                settle_japanese();
            }
        }
    } else {
        live_typed_.clear();
    }
    sync_candidates();
}
PanelView App::band_geometry() const {
    auto v = geometry();
    v.controls = controls();
    return v;
}
std::optional<Rect> App::candidate_area(const PanelView& v) const {
    if (!(japanese() || cjk_) || emoji_open_ || settings_open_ || shortcut_editor_) {
        return {};
    }
    if (dictation_open_) {
        const auto editor = panel_rect(v, dictation_layout_.editor);
        return Rect{editor.x + 12, editor.y + editor.height - dictation_notice_height + 3,
                    editor.width - 24, dictation_notice_height - 6};
    }
    return ime_band(v).candidates;
}
void App::sync_candidates() {
    const bool had_choices = candidates_.shown();
    update_candidates();
    // Live conversion can finish a frame after the last cursor move.
    if (dictation_open_ && had_choices != candidates_.shown() && !editor_has_notice()) {
        resize_editor_band(had_choices);
    }
}
void App::update_candidates() {
    // Committing a Japanese reading for Send or the mic can also produce
    // punctuation choices. Retire those choices and any held chip when the
    // editor locks, so unlocking cannot revive an offer for the old draft.
    if (dictation_open_ && !editor_editable()) {
        follow_up_.reset();
        follow_up_context_.reset();
        follow_ups_.reset();
        place_candidates({}, -1, false);
        candidate_sync_.reset();
        return;
    }
    std::vector<std::string> owned;
    const std::vector<std::string>* texts = &owned; // The composer's own, where it has them.
    int source = 0, selected = -1;
    // Out of sight in Settings and the shortcut editor, taking no press (R333).
    const bool shown = (japanese() || cjk_) && !emoji_open_ && !settings_open_ && !shortcut_editor_;
    const bool more_available =
        cjk_ && cjk_->set_candidate_list(shown && candidate_list_ && !dictation_open_);
    const auto tone = cjk_ && shown && (candidate_list_ || candidate_tone_.selected) && !dictation_open_
                          ? cjk_->pinyin_tone()
                          : PinyinTone{};
    if (candidate_tone_ != tone) {
        // A held button belongs to the old reading, even at the same location.
        std::erase_if(pressed_controls_, [](const auto& entry) {
            return entry.second.action.kind == ControlKind::PinyinTone;
        });
        candidate_tone_ = tone;
        dirty = true;
    }
    if (shown && cjk_) {
        source = 1;
        owned = cjk_->candidates();
        selected = cjk_->selected();
        if (cjk_->chinese() && (!cjk_->phonetic_keys() || cjk_->choosing())) {
            // 1–5 pick from the five around the selection, as numbered;
            // Zhuyin's digits do only while choosing.
            const auto page = static_cast<std::size_t>(std::max(0, selected) / 5 * 5);
            for (std::size_t i = page; i < std::min(page + 5, owned.size()); ++i) {
                owned[i] = std::to_string(i - page + 1) + " " + owned[i];
            }
        }
    } else if (shown && composition_.converting()) {
        source = 2;
        owned = composition_.candidates();
        selected = composition_.selected();
    } else if (shown && japanese_typing() && !composition_.empty()) {
        // Live candidates. An out-of-date list stays as it is, never dimmed,
        // until the next one replaces it, as on a phone.
        source = 3;
        texts = &composition_.live();
    } else if (shown && japanese_typing() && follow_up_ && !(dictation_open_ && editor_has_notice())) {
        source = 4;
        texts = &follow_ups();
    }
    // The band's place comes from the layout, the panel and the toolbar's
    // buttons, and any change to them paints a frame: without one, and with
    // the same candidates, the strip already shows them.
    if (candidate_sync_ && !dirty && candidate_sync_->frames == frames_ &&
        candidate_sync_->source == source && candidate_sync_->selected == selected &&
        candidate_sync_->list == candidate_list_ && candidate_sync_->shown == candidates_.shown() &&
        candidate_sync_->more_available == more_available && candidate_sync_->texts == *texts) {
        return;
    }
    auto given = *texts;
    place_candidates(texts == &owned ? std::move(owned) : *texts, selected, more_available);
    candidate_sync_ =
        CandidateSync{source,         std::move(given), selected, candidate_list_, candidates_.shown(),
                      more_available, frames_};
}
void App::place_candidates(std::vector<std::string> texts, int selected, bool more_available) {
    candidate_tone_area_.reset();
    if (texts.empty()) {
        if (candidate_more_) {
            candidate_more_.reset();
            dirty = true;
        }
        candidate_list_ = false;
        if (candidates_.shown()) {
            candidates_.clear();
            dirty = true;
        }
        return;
    }
    // Only with candidates to place: the geometry takes the controls.
    const auto geometry = band_geometry();
    const auto area = candidate_area(geometry);
    const auto& font = profiles_.languages.at(settings_.active.language).font;
    const auto measure = [&](const std::string& text) { return candidate_text_width(text, font); };
    // The flick band's row ends with ∨. A full layout's row starts its
    // candidates at the toolbar room's left, so the first stays in one
    // place, and ∨ follows those that overflow.
    auto row = area;
    std::optional<Rect> more;
    if (area && band_more() && !dictation_open_) {
        if (const auto band = ime_band(geometry); band.more) {
            // The flick band's own, while there is more than its row shows.
            if (more_available || candidates_.row_width_of(texts, measure) > area->width) {
                more = band.more;
            }
        } else if (const double width = candidates_.row_width_of(texts, measure);
                   !more_available && width <= area->width) {
            row->width = width;
        } else {
            constexpr double button = 64, gap = 8;
            row->width = std::max(0.0, area->width - button - gap);
            // Keep the button and first five chips stationary as more arrive.
            // Additional candidates wrap onto the scrollable part of the menu.
            if (more_available && texts.size() >= 5) {
                const auto first = std::vector<std::string>(texts.begin(), texts.begin() + 5);
                row->width = std::min(row->width, candidates_.row_width_of(first, measure));
            }
            more = Rect{row->x + row->width + gap, row->y + 3, button, row->height - 6};
        }
    }
    if (more != candidate_more_) {
        candidate_more_ = more;
        dirty = true;
    }
    if (!area) {
        candidates_.clear();
        return;
    }
    if (!more || dictation_open_) {
        candidate_list_ = false;
    }
    const auto before = candidates_.view();
    std::optional<Rect> list;
    if (candidate_list_) {
        list = candidate_list_area(geometry);
        constexpr double gap = CandidateStrip::chip_spacing, height = CandidateStrip::chip_height;
        if (candidate_tone_.mask && list->width >= 6 * CandidateStrip::min_chip + 5 * gap &&
            list->height >= 2 * height + 2 * gap) {
            candidate_tone_area_ = Rect{list->x, list->y + gap, list->width, height};
            list->y += height + gap;
            list->height -= height + gap;
            if (candidates_.row_width_of(texts, measure) <= row->width) {
                list->height = gap; // A tone-only menu needs no blank list below it.
            }
        }
    }
    // A full layout's list ends after its last line; the flick band's
    // takes the keys' place whole.
    candidates_.set(*row, std::move(texts), selected, measure, list,
                    geometry.language->input_method != "japanese-flick");
    dirty |= candidates_.view() != before;
}
void App::pick_candidate(int index, std::uint64_t press) {
    // A release or a replay may arrive after Send captured its byte offsets.
    if (dictation_open_ && !editor_editable()) {
        return;
    }
    stop_shortcut_run("a candidate was picked"); // A commit stops a button's run, as a key does (R324).
    after_digit_ = false;                        // A candidate's text follows the digit (R137).
    try {
        if (cjk_) {
            choose_cjk(index);
            if (cjk_->empty() || cjk_->has_reading()) {
                confirmed_chip_ = press;
            }
            candidate_list_ = false;
            follow_cursor();
            sync_candidates();
            dirty = true;
            return;
        }
        flick_toggle_.reset();
        if (follow_up_ && composition_.empty()) {
            const auto texts = follow_ups();
            if (index >= 0 && index < static_cast<int>(texts.size())) {
                type_follow_up(texts[static_cast<std::size_t>(index)]);
            }
            candidate_list_ = false;
            follow_cursor();
            sync_candidates();
            dirty = true;
            return;
        }
        if ((!japanese_holding() || replaying_input_) && !composition_.converting() &&
            !composition_.live_current()) {
            // A row made for an earlier reading, a kana behind: the pick
            // applies to the part it fits, as on a phone, or waits for the
            // fresh row, which takes the next tap; it never moves to that row.
            pick_earlier_candidate(index);
            candidate_list_ = false;
            follow_cursor();
            sync_candidates();
            dirty = true;
            return;
        }
        if ((japanese_holding() && !replaying_input_) ||
            (!composition_.converting() && !japanese_settled())) {
            // After what waits, or after the answers a live pick may
            // convert from: in order, on these same candidates.
            HeldInput pick;
            pick.kind = HeldInput::Kind::Pick;
            pick.index = index;
            pick.row = japanese_row();
            hold_input(std::move(pick));
            if (!japanese_wait_) {
                japanese_wait_ = JapaneseWait{};
            }
            settle_japanese();
            candidate_list_ = false;
            dirty = true;
            return;
        }
        // A choice in the last segment, or one that completes the phrase, commits it.
        const auto commit = [this](bool complete) {
            if (complete) {
                commit_japanese();
                follow_cursor();
                sync_candidates();
            }
        };
        if (composition_.converting()) {
            commit(composition_.choose(index));
        } else {
            japanese_step([index](JapaneseComposer& composer) { return composer.choose_live(index); },
                          commit);
        }
    } catch (const std::exception& error) {
        status_ = tr(error);
    }
    candidate_list_ = false; // A choice closes the list, as on a phone.
    follow_cursor();         // In dictation mode the reading sits at the cursor.
    sync_candidates();
    dirty = true;
}
void App::pick_earlier_candidate(int index) {
    const auto before = composition_;
    auto phrase = composition_.split_live(index);
    if (!phrase) {
        return;
    }
    // What was typed after the phrase stays composing once it is committed;
    // a refused commit keeps everything as it was.
    auto rest = composition_;
    const auto destination = output_.focus();
    composition_.adopt(std::move(*phrase));
    commit_japanese();
    if (local_text() || output_.focus() == destination) {
        composition_.adopt(composition_.empty() ? std::move(rest) : before);
    } else {
        composition_.cancel(); // A remainder still belongs to the original destination.
    }
}
bool App::composing_text() const {
    return !composition_.empty() || (cjk_ && !cjk_->empty());
}
void App::observe_composition_focus(bool beginning) {
    if (local_text()) {
        composition_focus_.reset(); // The editor owns its reading independently of desktop focus.
        return;
    }
    // Every external swipe starts as a deferred letter tap. The destination
    // captured on down owns it before we know which of the two it will be.
    const bool active = composing_text() || keymap_->composing() || japanese_wait_ || flick_track_ ||
                        reading_repeat_ || ((japanese() || cjk_) && key_flick_) || swipe_track_ ||
                        swipe_waiting_ || chinese_wait_;
    if (!active && !beginning) {
        return; // Idle frames and ordinary pointer moves need no focus query.
    }
    const auto focus = output_.focus();
    if (!active || !composition_focus_ || *composition_focus_ == focus) {
        composition_focus_ = focus;
        return;
    }
    composition_focus_ = focus;
    // Only unfinished input belongs to the old destination. Text already
    // admitted to OutputController keeps its own delivery and retry ownership.
    keymap_->cancel_compose();
    composition_.cancel();
    if (cjk_) {
        cjk_->cancel();
    }
    const bool interrupted_swipe = pinyin_swipe_pending_;
    drop_held_input(true, false);
    drop_live_requests();
    const auto drop_pointer = [&](unsigned pointer) {
        keyboard_.cancel_pointer(pointer);
        held_keys_.erase(pointer);
        hold_laser(pointer, false);
    };
    if (flick_track_) {
        drop_pointer(flick_track_->pointer);
        flick_track_.reset();
    }
    if ((japanese() || cjk_) && key_flick_) {
        drop_pointer(key_flick_->pointer);
        key_flick_.reset();
    }
    if (swipe_track_) {
        drop_pointer(swipe_track_->pointer);
        swipe_track_.reset();
    }
    if (swipe_waiting_ || interrupted_swipe) {
        swipe_waiting_ = false;
        ++swipe_request_;
        status_ = tr("status.swipe-focus-moved");
    }
    stop_local_repeat(reading_repeat_);
    flick_toggle_.reset();
    candidates_.cancel();
    after_digit_ = false;
    sync_candidates();
    dirty = true;
}
bool App::commit_composition() {
    if (!composing_text()) {
        return true;
    }
    try {
        commit_japanese();
        commit_cjk();
    } catch (const std::exception& error) {
        status_ = tr(error);
    }
    dirty = true;
    return !composing_text();
}
void App::commit_failed() {
    if (field_typing()) {
        return; // a shortcut editor field keeps what fits; the rest goes nowhere
    }
    if (!dictation_open_ && refuse_without_target(monotonic_seconds())) {
        return;
    }
    if (dictation_open_) {
        dictation_message(tr(editor_full_notice), true);
        status_ = notice_; // A reading's candidates cover the notice.
    } else {
        status_ = tr("status.text-not-sent");
    }
}
bool App::cjk_key(const Key& key, bool execute, const std::set<int>& mods) {
    if (!cjk_ || key.action_kind != ActionKind::Key) {
        return false;
    }
    if (execute) {
        observe_table_context();
    }
    return cjk_key_for_context(key, execute, mods);
}
bool App::cjk_key_for_context(const Key& key, bool execute, const std::set<int>& mods) {
    if (latin_toggle(key)) {
        if (execute) {
            commit_cjk(); // as the language button does
            if (cjk_->empty()) {
                cjk_latin_ = !cjk_latin_;
                script_changed();
            }
        }
        return true;
    }
    if (cjk_latin_) {
        return false; // The keys type the layout's own letters.
    }
    for (const auto* name :
         {"ControlLeft", "ControlRight", "AltLeft", "AltRight", "MetaLeft", "MetaRight"}) {
        if (mods.contains(key_code(name))) {
            return false;
        }
    }
    const auto& code = key.action;
    const bool composing = !cjk_->empty();
    if (composing && cjk_->syllables() &&
        (code == "ArrowLeft" || code == "ArrowRight" || code == "Home" || code == "End") &&
        cjk_->has_reading()) {
        if (execute) {
            const int step = code == "Home"        ? -1000
                             : code == "End"       ? 1000
                             : code == "ArrowLeft" ? -1
                                                   : 1;
            const bool extend =
                mods.contains(key_code("ShiftLeft")) || mods.contains(key_code("ShiftRight"));
            candidates_.cancel();
            cjk_->move_pinyin_segment(step, extend);
        }
        return true;
    }
    const bool pick_digit = code.size() == 6 && code.starts_with("Digit") && code.back() >= '1' &&
                            code.back() <= '5' && (!cjk_->phonetic_keys() || cjk_->choosing());
    if (execute && composing &&
        (pick_digit || (code == "Space" && !cjk_->takes_space()) || code == "ArrowDown" ||
         code == "ArrowUp" || (!cjk_->phonetic_keys() && (code == "Minus" || code == "Equal")))) {
        cjk_->settle_ranking();
    }
    if (execute && status_is(no_reading_status)) {
        status_.clear();
    }
    if (composing && cjk_->has_cursor() && zhuyin_key(code, execute, mods)) {
        return true;
    }
    if (cjk_->phonetic_keys() && !mods.contains(key_code("ShiftLeft")) &&
        !mods.contains(key_code("ShiftRight"))) {
        // Zhuyin keeps its symbols on the digits and punctuation too.
        const char ch = code.size() == 6 && code.starts_with("Digit") ? code.back()
                        : code == "Minus"                             ? '-'
                        : code == "Comma"                             ? ','
                        : code == "Period"                            ? '.'
                        : code == "Slash"                             ? '/'
                        : code == "Semicolon"                         ? ';'
                                                                      : '\0';
        if (ch) {
            if (execute) {
                cjk_->type(ch);
                send_finished_syllables();
            }
            return true;
        }
        // An open syllable takes Space as its first tone.
        if (code == "Space" && cjk_->takes_space()) {
            if (execute) {
                cjk_->type(' ');
                send_finished_syllables();
            }
            return true;
        }
    } else if (cjk_->chinese() && composing && code.size() == 6 && code.starts_with("Digit") &&
               code.back() >= '1' && code.back() <= '5' && !mods.contains(key_code("ShiftLeft")) &&
               !mods.contains(key_code("ShiftRight")) &&
               (!cjk_->candidates().empty() || cjk_->ranking_pending())) {
        const int index = cjk_->selected() / 5 * 5 + code.back() - '1';
        if (execute && index < static_cast<int>(cjk_->candidates().size())) {
            choose_cjk(index);
        }
        return true;
    }
    // Hangul's Enter commits and goes on, in one press, as on a PC. So does
    // Esc, which only the dictation editor keeps for the open syllable.
    const bool confirms = cjk_->chinese() || local_text();
    if (composing && ((confirms && code == "Escape") || code == "Backspace" ||
                      (cjk_->chinese() && (code == "Enter" || code == "NumpadEnter" || code == "Space" ||
                                           code == "ArrowUp" || code == "ArrowDown")))) {
        if (execute) {
            if (code == "Backspace") {
                cjk_->backspace();
            } else if (code == "Escape") {
                clear_table_context();
                cancel_cjk_reading();
            } else if (code == "ArrowUp" || code == "ArrowDown") {
                cjk_->cycle(code == "ArrowUp" ? -1 : 1);
            } else if (code == "Space" && !cjk_->candidates().empty()) {
                choose_cjk(cjk_->selected());
            } else {
                if (code != "Space") {
                    // Ordinary Pinyin sends raw letters. During segment
                    // correction Enter accepts the visible conversion.
                    cjk_->as_typed();
                }
                commit_cjk();
            }
        }
        return true;
    }
    const bool shift = mods.contains(key_code("ShiftLeft")) || mods.contains(key_code("ShiftRight"));
    // - and = page the candidates, as in PC Pinyin and the IBus tables; in
    // Zhuyin - is ㄦ.
    if (cjk_->chinese() && composing && !cjk_->phonetic_keys() && !shift &&
        (code == "Minus" || code == "Equal") && !cjk_->candidates().empty()) {
        if (execute) {
            page_cjk(code == "Equal" ? 1 : -1);
        }
        return true;
    }
    // Use physical US letter positions for Pinyin and two-set Hangul. Caps Lock
    // does not choose doubled Korean jamo; only Shift does. In Chinese, Shift
    // and Caps Lock letters type themselves, a capital at once, as in Sogou.
    if (code.starts_with("Key") && code.size() == 4) {
        if (cjk_->chinese() && (shift || keyboard_.caps())) {
            return false;
        }
        char ch = g_ascii_tolower(code.back());
        if (!cjk_->chinese() && shift) {
            ch = g_ascii_toupper(ch);
        }
        if (execute) {
            if (!cjk_->chinese() && replacing_dictation_selection()) {
                // The editor checks the selection's exact capacity at commit. Leave
                // an oversized correction intact so Backspace and Escape still work.
                cjk_->type(ch, DictationEditor::hard_limit);
            } else {
                cjk_->type(ch);
            }
            send_finished_syllables();
        }
        return true;
    }
    if (cjk_->syllables() && code == "Quote" && composing && !shift) {
        if (execute) {
            cjk_->type('\'');
            send_finished_syllables();
        }
        return true;
    }
    if (const auto* texts = chinese_punctuation(key, mods)) {
        if (!execute ||
            (composing && cjk_->has_cursor() && insert_punctuation(key, mods, texts->front()))) {
            return true;
        }
        if (composing && cjk_->has_cursor()) {
            // The current engine has no reading for it, or the open syllable can't
            // finish. Typed now it would land after the whole reading, so
            // unless the cursor is at its end it waits for the reading to go
            // (R146); there it follows as text, which a refused commit
            // reports as it does for a press (R159).
            const auto at = cjk_->highlight(); // None while a syllable is open.
            if (!at || at->caret < cjk_->preedit().size()) {
                status_ = tr("ime.commit-first");
                return true;
            }
        }
        type_chinese_punctuation(key.action + (shift ? "+" : ""), *texts);
        return true;
    }
    return false;
}
void App::cancel_cjk_reading() {
    // A deferred selection replacement belongs to the editor as a whole.
    // Outside that case preserve the normal stepped cancellation of refused
    // text, open syllables and Chinese segment corrections.
    if ((replacing_dictation_selection() && !cjk_->finished().empty()) ||
        (!cjk_->chinese() && cjk_->preedit().size() <= cjk_->finished().size())) {
        cjk_->cancel();
    } else {
        cjk_->cancel_open();
    }
}

// Zhuyin's reading keeps its own cursor. The arrows,
// Home and End move the cursor and never leave the reading; Space and ↓
// start choosing for the phrase at the cursor, and while choosing they move
// on, 1–5 and Enter pick, and Esc stops. Space never sends; Enter outside
// choosing does (the caller). Esc takes one step at a time.
bool App::zhuyin_key(const std::string& code, bool execute, const std::set<int>& mods) {
    if (mods.contains(key_code("ShiftLeft")) || mods.contains(key_code("ShiftRight"))) {
        return false;
    }
    const bool down = code == "Space" || code == "ArrowDown", up = code == "ArrowUp";
    if (cjk_->choosing()) {
        if (code.size() == 6 && code.starts_with("Digit") && code.back() >= '1' && code.back() <= '5') {
            const int index = cjk_->selected() / 5 * 5 + code.back() - '1';
            if (execute && index < static_cast<int>(cjk_->candidates().size())) {
                choose_cjk(index);
            }
            return true;
        }
        if (down || up || code == "Enter" || code == "NumpadEnter" || code == "Escape") {
            if (execute) {
                if (down || up) {
                    cjk_->cycle(up ? -1 : 1);
                } else if (code == "Escape") {
                    cjk_->set_choosing(false);
                } else {
                    choose_cjk(cjk_->selected());
                }
            }
            return true;
        }
        // Movement and Delete still edit the reading below. Letting them
        // reach the target here would commit the phrase before moving.
    }
    if (down || up) {
        if (code == "Space" && cjk_->takes_space()) {
            return false; // The open syllable's first tone.
        }
        if (execute) {
            cjk_->set_choosing(true);
        }
        return true;
    }
    const auto moves = code == "ArrowLeft"    ? -1
                       : code == "ArrowRight" ? 1
                       : code == "Home"       ? -1000
                       : code == "End"        ? 1000
                                              : 0;
    if (moves || code == "Delete" || code == "Escape") {
        if (execute) {
            if (moves) {
                cjk_->move(moves);
            } else if (code == "Delete") {
                cjk_->delete_forward();
            } else {
                cancel_cjk_reading();
            }
        }
        return true;
    }
    return false;
}
bool App::insert_punctuation(const Key& key, const std::set<int>& mods, const std::string& text) {
    const auto symbol =
        xkb_keysym_to_utf32(keymap_->symbol(key, mods, keyboard_.caps(), keyboard_.num()));
    if (symbol <= 32 || symbol >= 127 || !cjk_->insert_symbol(static_cast<char>(symbol), text)) {
        return false;
    }
    send_finished_syllables();
    return true;
}
const std::vector<std::string>* App::chinese_punctuation(const Key& key,
                                                         const std::set<int>& mods) const {
    if (!cjk_ || cjk_latin_ || !cjk_->chinese() || key.action_kind != ActionKind::Key) {
        return nullptr;
    }
    for (const auto* name :
         {"ControlLeft", "ControlRight", "AltLeft", "AltRight", "MetaLeft", "MetaRight"}) {
        if (mods.contains(key_code(name))) {
            return nullptr;
        }
    }
    const bool shift = mods.contains(key_code("ShiftLeft")) || mods.contains(key_code("ShiftRight"));
    // After a digit, 3.5, 1,000 and 10:30 keep their plain . , and :; Shift+.
    // and Shift+, still give 》 《 (R136).
    if (after_digit_ && cjk_->empty() &&
        ((!shift && (key.action == "Period" || key.action == "Comma")) ||
         (shift && key.action == "Semicolon"))) {
        return nullptr;
    }
    const auto& language = profiles_.languages.at(settings_.active.language);
    const auto& map = shift ? language.punctuation_shift : language.punctuation;
    const auto it = map.find(key.action);
    return it == map.end() ? nullptr : &it->second;
}
bool App::punctuation_key(const Key& key, const std::set<int>& mods) const {
    // Pinyin's ' between syllables stays a separator, and Zhuyin's
    // punctuation joins its reading.
    const bool shift = mods.contains(key_code("ShiftLeft")) || mods.contains(key_code("ShiftRight"));
    return chinese_punctuation(key, mods) && !(cjk_->has_cursor() && !cjk_->empty()) &&
           !(cjk_->syllables() && !cjk_->empty() && key.action == "Quote" && !shift);
}
void App::type_chinese_punctuation(const std::string& turn_key, const std::vector<std::string>& texts) {
    // The reading goes first, as for any other key; refused, it stays and the
    // key is not typed.
    commit_cjk();
    if (!cjk_->empty()) {
        return;
    }
    auto& turn = punctuation_turns_[turn_key];
    const auto& text = texts[turn % texts.size()];
    const auto delivered = cjk_->engine() == "models" ? begin_table_delivery() : std::nullopt;
    if (preview_output() || text_output_->commit_text(text)) {
        finish_table_delivery(delivered, text);
        turn = (turn + 1) % texts.size();
    } else {
        commit_failed();
    }
}
void App::page_cjk(int direction) {
    if (cjk_->page_pinyin(direction)) {
        return;
    }
    const int count = static_cast<int>(cjk_->candidates().size());
    const int selected = cjk_->selected();
    const int target = std::clamp((selected / 5 + direction) * 5, 0, (count - 1) / 5 * 5);
    cjk_->cycle(target - selected);
}
void App::apply_settings() {
    const auto before = settings_;
    const auto main = pending_;
    const bool main_changed = !same_pair(main, default_);
    const auto pairs = additional_pairs();
    const auto removed = [&](const Selection& selection) {
        const auto matches = [&](const Selection& pair) { return same_pair(pair, selection); };
        return std::any_of(saved_additional_.begin(), saved_additional_.end(), matches) &&
               std::none_of(pairs.begin(), pairs.end(), matches);
    };
    // Settings edits the main pair. A field may temporarily cover a different
    // typing choice, so apply list removals to the pair underneath the hint.
    const bool hinted = language_hint_in_place();
    const auto& previous = hinted ? *host_.before_language : settings_.active;
    const bool replace_choice = main_changed || removed(previous);
    auto resume = replace_choice ? main : previous;
    resume.theme = main.theme;
    auto typing = resume;
    bool keep_hint = hinted && !main_changed;
    if (keep_hint) {
        typing = settings_.active;
        typing.theme = main.theme;
    } else if (hinted && main.language == default_.language) {
        // A layout-only edit can keep the current field's language until blur.
        Selection overlay{main.layout, settings_.active.language, main.theme};
        if (fits(profiles_, overlay)) {
            typing = overlay;
            keep_hint = true;
        }
    }
    // Capture started with these; the rest of Apply leaves listening alone.
    if (typing.language != settings_.active.language || pending_dictation_ != settings_.dictation ||
        pending_dictation_direct_ != settings_.dictation_direct ||
        pending_dictation_server_ != settings_.dictation_server ||
        pending_dictation_fallback_ != settings_.dictation_fallback ||
        pending_dictation_device_model_ != settings_.dictation_device_model) {
        pause_capture();
    }
    // Prepare/activate first. A failed candidate must leave all saved state intact.
    // A reading typed before Settings stays while its language and layout
    // do. Another one discards it rather than type a phrase left unfinished.
    activate(typing,
             typing.language == settings_.active.language && typing.layout == settings_.active.layout);
    if (keep_hint) {
        host_.before_language = resume;
        host_.hinted = typing;
    } else {
        dismiss_language_hint();
    }
    pending_ = main;
    set_additional_pairs(pairs);
    settings_.favorites = pending_favorites_;
    settings_.remember_last_language = pending_remember_last_language_;
    if (!settings_.remember_last_language || replace_choice) {
        pending_model_choice_ = ModelChoice::None;
    }
    const auto& remembered = settings_.remembered_language;
    if (!settings_.remember_last_language || main_changed ||
        (remembered && std::none_of(pairs.begin(), pairs.end(),
                                    [&](const Selection& pair) { return remembered->matches(pair); }))) {
        settings_.remembered_language.reset();
    }
    settings_.hide_numpad = pending_hide_numpad_;
    settings_.background_surface = pending_background_surface_;
    settings_.hover_fade = pending_hover_fade_;
    settings_.curved_keyboard = pending_curved_keyboard_;
    settings_.haptic_sounds = pending_haptic_sounds_;
    settings_.haptic_effect = pending_haptic_effect_;
    settings_.haptic_volume = pending_haptic_volume_;
    settings_.use_drag_to_move = pending_use_drag_to_move_;
    settings_.auto_leveling = pending_auto_leveling_;
    settings_.vibration = pending_vibration_;
    // Told once it is saved: until SteamOS restarts, streams stay as they
    // were. After a failed check the card says why instead (R201).
    const bool streaming_waits =
        streaming_turned_on() && !stream_status_.active && !stream_status_.failed;
    settings_.replace_native_keyboard = pending_replace_native_keyboard_;
    settings_.start_with_steamos = pending_start_with_steamos_;
    settings_.streaming_support = pending_streaming_support_ && pending_replace_native_keyboard_;
    settings_.swipe_typing = pending_swipe_typing_;
    settings_.typing_suggestions = pending_typing_suggestions_;
    if (!settings_.typing_suggestions) {
        discard_word_learning();
    }
    settings_.key_flicks = pending_key_flicks_;
    settings_.key_flick_distance = pending_key_flick_distance_;
    settings_.swipe_auto_space = pending_swipe_auto_space_;
    settings_.swipe_backspace_word = pending_swipe_backspace_word_;
    settings_.emoji_close_on_select = pending_emoji_close_on_select_;
    settings_.flick_only = pending_flick_only_;
    settings_.flick_katakana = pending_flick_katakana_;
    settings_.extended_key_collision = pending_extended_key_collision_;
    settings_.shortcuts = pending_shortcuts_;
    settings_.hide_empty_profiles = pending_hide_empty_profiles_;
    debug_mark_anthy_ = pending_debug_mark_anthy_;
    debug_key_outlines_ = pending_debug_key_outlines_;
    debug_interface_language_ = pending_debug_interface_language_;
    follow_interface_language();
    katakana_ = katakana_ && settings_.flick_katakana; // Without its key, back to hiragana.
    apply_learning();
    sync_mozc();
    sync_chinese();
    settings_.focus_tooltip = pending_focus_tooltip_;
    settings_.desktop_unicode_paste = pending_desktop_unicode_paste_;
    if (pc_desktop()) {
        settings_.pc_dictation_gap = pending_dictation_send_gap_;
    } else {
        settings_.dictation_send_gap = pending_dictation_send_gap_;
    }
    settings_.dictation_send_paste = pending_dictation_send_paste_;
    settings_.dictation_direct = pending_dictation_direct_;
    settings_.dictation = pending_dictation_;
    if (settings_.dictation_server != pending_dictation_server_) {
        settings_.dictation_server_by_shell = false; // the user chose it in the card
    }
    settings_.dictation_server = pending_dictation_server_;
    settings_.dictation_fallback = pending_dictation_fallback_;
    settings_.dictation_device_model = pending_dictation_device_model_;
    prepare_swipe();
    // Explicit Apply commits the main pair displayed in Settings, including
    // a repaired startup fallback. The typing pair may still be different.
    default_ = persisted_active_ = main;
    main_unavailable_ = false;
    startup_theme_warning_.clear();
    startup_keyboard_warning_.clear();
    rebuild_cycle_entries();
    save();
    if (streaming_waits) {
        status_ = tr("status.streaming-restart");
    }
    desktop_settings_ = false;
    settings_open_ = false;
    address_.reset();
    confirm_ = Confirm::None;
    leave_saves_languages_.reset();
    languages_.reset();
    themes_.reset();
    // The shortcut bar on or off. Configuring it again ends the empty bar,
    // so only when one of its switches changed (R322); Settings closed
    // redraws all the same.
    if (settings_.shortcuts != before.shortcuts ||
        settings_.hide_empty_profiles != before.hide_empty_profiles ||
        settings_.shortcuts_switch != before.shortcuts_switch) {
        configure_bar();
    }
    dirty = true;
    if (settings_.shortcuts && !before.shortcuts && shortcuts_.profiles.empty() &&
        !profile_choice_.button_on()) {
        // Turned on with no bars: the empty bar shows once, so its picker,
        // and through it the editor, can be reached.
        apply_bar_changes(profile_choice_.toolbar(shortcuts_));
    }
    host_settings_changed(before, "user");
}
ControlAction App::confirmation_action(ControlKind kind) const {
    const bool download = confirm_ == Confirm::Download || confirm_ == Confirm::DownloadAndApply;
    return {kind, static_cast<int>(confirm_), download ? pending_dictation_device_model_ : ""};
}

void App::action(const ControlAction& command) {
    if (desktop_settings_) {
        ++desktop_revision_;
    }
    if (command.kind == ControlKind::DeviceSync) {
        if (device_sync_ && !pc_desktop() && settings_open_) {
            device_sync_->command(command.value);
            update_settings_ui();
            dirty = true;
        }
        return;
    }
    // A sync may refresh an open, untouched Settings view. Never replace
    // an edit, a dialog or a language-management gesture on either surface.
    if ((settings_open_ || desktop_settings_) && command.kind != ControlKind::Settings &&
        command.kind != ControlKind::ToggleDropdown && command.kind != ControlKind::MoveHandle) {
        settings_edited_ = true;
    }
    // Dialogs reuse the same button IDs. A release or deferred click may
    // answer only the question and model that were displayed on press.
    if ((command.kind == ControlKind::ConfirmAccept || command.kind == ControlKind::ConfirmCancel) &&
        ((!settings_open_ && !desktop_settings_) || command != confirmation_action(command.kind))) {
        return;
    }
    // Any button acted on stops a shortcut button's run, as a key does
    // (design, Macro; R324).
    stop_shortcut_run("a button was pressed");
    const bool commits =
        command.kind == ControlKind::LanguageCycle || command.kind == ControlKind::ImeToggle;
    const bool waits_for_reading =
        commits && (swipe_waiting_ || (cjk_ && options_.background_chinese && cjk_->ranking_pending()));
    if (const auto chip = chinese_chip_press(); commits && chip) {
        waiting_chip_ = chip;
    }
    if (waits_for_reading) {
        chinese_wait_ = true;
    }
    if (waiting_chip_ || waits_for_reading || (japanese_holding() && !replaying_input_)) {
        // A button pressed while Japanese input waits goes in its turn:
        // the language button or Settings after a 変換 and Enter still
        // pressed before it, which would otherwise type or drop the reading.
        HeldInput button;
        button.kind = HeldInput::Kind::Control;
        button.control = command;
        hold_input(std::move(button));
        dirty = true;
        return;
    }
    const auto kind = command.kind;
    // A / あ and another language commit a reading first. Text already on its
    // way still finishes, and the reading queues behind it, as any commit.
    if (reopening_ && (kind == ControlKind::ImeToggle || kind == ControlKind::Settings ||
                       kind == ControlKind::LanguageCycle)) {
        // A reading is coming back; switch once it has. Another language
        // gives up input, which would leave the phrase deleted, and Settings
        // would hide the reading as it comes back.
        return;
    }
    if (kind == ControlKind::CandidateList) {
        candidate_list_ = !candidate_list_ && candidates_.shown();
        if (candidate_list_) {
            // Whatever is still held lets go, choosing nothing: a repeating ⌫,
            // a flick or a swipe, with any word still being decoded, would
            // change the reading the list stands for, and another hand's
            // toolbar button, emoji or mic key would act through the list.
            keyboard_.release_presses();
            reading_repeat_.reset();
            flick_track_.reset();
            key_flick_.reset();
            swipe_track_.reset();
            swipe_waiting_ = false;
            ++swipe_request_;
            pressed_controls_.clear();
            emoji_key_pointer_.reset();
            dictation_press_.reset();
        }
        sync_candidates();
        dirty = true;
        return;
    }
    if (kind == ControlKind::PinyinTone) {
        if (cjk_ && candidate_list_ && candidate_tone_area_ && !candidates_.pressing() &&
            !chinese_wait_ && cjk_->select_pinyin_tone(command.index)) {
            dirty = true;
            sync_candidates();
        }
        return;
    }
    if (kind == ControlKind::ImeToggle && cjk_ && cjk_->chinese()) {
        // Keep the original script if a gesture still owns a key, or the
        // destination refused the reading. The language picker is independent.
        if (!swipe_waiting_ && !swipe_track_ && !key_flick_ && !pending_tap_ && commit_composition() &&
            cjk_ && cjk_->chinese()) {
            cjk_latin_ = !cjk_latin_;
            script_changed();
            after_digit_ = false;
            candidate_list_ = false;
            sync_candidates();
            dirty = true;
        }
        return;
    }
    if (kind == ControlKind::ImeToggle && japanese()) {
        if (swipe_track_) {
            return;
        }
        // The reading is typed first.
        commit_japanese();
        if (composition_.empty()) {
            japanese_latin_ = !japanese_latin_;
            flick_digits_ = false;
            script_changed();
            reopen_.reset(); // Committed to switch, as with 「あA1」.
        }
        follow_cursor();
        return;
    }
    if (kind == ControlKind::Updates && settings_open_) {
        if (hosted()) {
            // The shell updates the keyboard with itself; the button shows status.
        } else if (updates_ && updates_->state() == Updates::State::Available && dictation_at_stake()) {
            // Only installing asks: a check leaves dictation alone.
            pressed_controls_.clear();
            hovered_.clear();
            confirm_ = Confirm::UpdateDictation;
        } else if (updates_) {
            updates_->click(monotonic_seconds());
        } else {
            report_status(ui("status.updates-installed-only"));
        }
    } else if (kind == ControlKind::Close) {
        close_with_x();
    } else if (kind == ControlKind::DictationDiscard && confirm_discard_) {
        discard_dictation();
    } else if (kind == ControlKind::DictationKeep) {
        set_notice_flag(confirm_discard_, false);
    } else if (kind == ControlKind::Quit && resident_replacement()) {
        if (dictation_at_stake()) {
            pressed_controls_.clear();
            hovered_.clear();
            confirm_ = Confirm::QuitDictation;
        } else {
            quit_keyboard();
        }
    } else if (kind == ControlKind::Pin) {
        release_input(false); // like a move: the reading stays
        const auto before = settings_;
        settings_.pinned = !settings_.pinned;
        status_.clear();
        save();
        host_settings_changed(before, "user");
    } else if (kind == ControlKind::SinkOff) {
        set_sink(false); // the user takes typing back from the shell
    } else if (kind == ControlKind::Passthrough) {
        set_passthrough(!passthrough());
    } else if (kind == ControlKind::KeepOpen && resident_replacement() && !hosted()) {
        settings_.keep_open = !settings_.keep_open;
        status_.clear();
        save();
    } else if (kind == ControlKind::LanguageCycle) {
        const auto& entries = cycle_entries_;
        // The reading is typed as it stands, as 半/全 types it; one that
        // cannot be keeps its language.
        if (entries.size() > 1 && commit_composition()) {
            const auto current =
                std::find_if(entries.begin(), entries.end(),
                             [&](const Selection& entry) { return same_pair(entry, settings_.active); });
            const auto index =
                current == entries.end()
                    ? 0
                    : (static_cast<std::size_t>(current - entries.begin()) + 1) % entries.size();
            std::string failure;
            // Wrapping back to the current keyboard is not a choice. Leave
            // the saved pair and any field hint alone if all alternatives fail.
            const auto alternatives = entries.size() - (current != entries.end());
            for (std::size_t offset = 0; offset < alternatives; ++offset) {
                auto candidate = entries[(index + offset) % entries.size()];
                candidate.theme = settings_.active.theme;
                try {
                    activate(std::move(candidate));
                    dismiss_language_hint();
                    pending_model_choice_ = ModelChoice::None;
                    if (settings_.remember_last_language) {
                        // Pinyin and Zhuyin open before their data is ready.
                        // Until the first successful poll, every save (including
                        // Pin) must still use the previous working preference.
                        if (options_.background_chinese && profile_cjk_ &&
                            (profile_cjk_->syllables() || profile_cjk_->phonetic_keys())) {
                            pending_model_choice_ = ModelChoice::Toolbar;
                        } else {
                            remember_toolbar_choice();
                        }
                    }
                    return;
                } catch (const std::exception& error) {
                    // Missing optional engines must not strand the cycle at an
                    // unusable favorite. Keep the current keyboard until one works.
                    failure = tr(error);
                }
            }
            status_ = failure;
        }
    } else if (kind == ControlKind::Settings) {
        if (settings_open_) {
            back();
        } else {
            show_settings();
        }
    } else if (kind == ControlKind::Recenter) {
        release_input(false); // like a move: the reading stays
        recenter_ = true;
    } else if (kind == ControlKind::Apply) {
        if (pending_model_needs_download()) {
            // A different transfer still owns the download worker. Keep the
            // edits open until it ends, including Apply from another dialog.
            if (download_) {
                return;
            }
            // The model is downloaded only once the user agrees; Download
            // then applies the settings too.
            settings_ui_.close_popup();
            confirm_ = Confirm::DownloadAndApply;
            pressed_controls_.clear();
            hovered_.clear();
            return;
        }
        apply_settings();
    } else if (kind == ControlKind::ConfirmAccept &&
               (confirm_ == Confirm::Download || confirm_ == Confirm::DownloadAndApply)) {
        const auto model = pending_dictation_device_model_;
        const bool apply = confirm_ == Confirm::DownloadAndApply;
        confirm_ = Confirm::None;
        if (apply) {
            apply_settings();
        } else {
            update_settings_ui();
        }
        start_download(model);
    } else if (kind == ControlKind::ModelDownload || kind == ControlKind::ModelCancel ||
               kind == ControlKind::ModelDelete) {
        settings_ui_.close_popup();
        pressed_controls_.clear();
        hovered_.clear();
        if (kind == ControlKind::ModelCancel) {
            if (download_ && command.value == download_->model) {
                dictation().cancel_download();
            }
        } else if (download_ || command.value != pending_dictation_device_model_) {
            return;
        } else if (kind == ControlKind::ModelDelete) {
            delete_model(command.value);
            update_settings_ui();
        } else if (model_sizes(command.value).download != 0) {
            confirm_ = Confirm::Download;
        }
    } else if (kind == ControlKind::DictationFallback) {
        pending_dictation_fallback_ = !pending_dictation_fallback_;
        update_settings_ui();
    } else if (kind == ControlKind::ChooseDeviceModel) {
        pressed_controls_.clear();
        hovered_.clear();
        if (!download_) {
            pending_dictation_device_model_ = command.value;
        }
        settings_ui_.close_popup();
        update_settings_ui();
    } else if (kind == ControlKind::Reload) {
        pause_capture();
        reload();
    } else if (kind == ControlKind::ToggleDropdown) {
        pressed_controls_.clear();
        hovered_.clear();
        settings_ui_.toggle(command.value);
    } else if (kind == ControlKind::ChooseLayout || kind == ControlKind::ChooseLanguage ||
               kind == ControlKind::ChooseTheme) {
        pressed_controls_.clear();
        hovered_.clear();
        if (kind == ControlKind::ChooseLayout) {
            pending_.layout = command.value;
            pending_.language = likely_language(profiles_, pending_favorites_, pending_);
        } else if (kind == ControlKind::ChooseLanguage) {
            pending_.language = command.value;
            pending_.layout = compatible_layout(profiles_, pending_);
        } else if (kind == ControlKind::ChooseTheme) {
            pending_.theme = command.value;
        }
        settings_ui_.close_popup();
        update_settings_ui();
    } else if (kind == ControlKind::HideNumpad) {
        pending_hide_numpad_ = !pending_hide_numpad_;
        update_settings_ui();
    } else if (kind == ControlKind::ChooseBackgroundSurface) {
        pressed_controls_.clear();
        hovered_.clear();
        pending_background_surface_ = command.value;
        settings_ui_.close_popup();
        update_settings_ui();
    } else if (kind == ControlKind::ChooseHapticSounds) {
        pressed_controls_.clear();
        hovered_.clear();
        pending_haptic_sounds_ = command.value;
        settings_ui_.close_popup();
        update_settings_ui();
    } else if (kind == ControlKind::ChooseHapticEffect) {
        pending_haptic_effect_ = command.value;
        preview_sound();
        update_settings_ui();
    } else if (kind == ControlKind::ChooseHapticVolume) {
        pending_haptic_volume_ = std::stoi(command.value);
        preview_sound();
        update_settings_ui();
    } else if (kind == ControlKind::UseDragToMove) {
        pending_use_drag_to_move_ = !pending_use_drag_to_move_;
        update_settings_ui();
    } else if (kind == ControlKind::ReplaceNativeKeyboard) {
        pending_replace_native_keyboard_ = !pending_replace_native_keyboard_;
        streaming_touched_ = true;
        if (!pending_replace_native_keyboard_) {
            // Streaming support works through replacement. Turning that back
            // on leaves it off, so it is never enabled without its question.
            pending_streaming_support_ = false;
        }
        std::erase_if(pressed_controls_, [](const auto& entry) {
            return entry.second.action.kind == ControlKind::StartWithSteamos ||
                   entry.second.action.kind == ControlKind::StreamingSupport;
        });
        update_settings_ui();
    } else if (kind == ControlKind::StartWithSteamos && pending_replace_native_keyboard_) {
        pending_start_with_steamos_ = !pending_start_with_steamos_;
        update_settings_ui();
    } else if (kind == ControlKind::StreamingSupport && pending_replace_native_keyboard_ &&
               (stream_status_.supported || pending_streaming_support_)) {
        // Unavailable, it can still be turned off, but not on again (R251).
        streaming_touched_ = true;
        if (pending_streaming_support_ ||
            (settings_.streaming_support && settings_.replace_native_keyboard)) {
            // Off, or back on after ticking it off in this visit: nothing to explain.
            pending_streaming_support_ = !pending_streaming_support_;
            update_settings_ui();
        } else {
            pressed_controls_.clear();
            hovered_.clear();
            confirm_ = Confirm::EnableStreaming;
        }
    } else if (kind == ControlKind::NativeFallback) {
        if (dictation_at_stake()) {
            pressed_controls_.clear();
            hovered_.clear();
            confirm_ = Confirm::SteamKeyboardDictation;
        } else {
            use_steam_keyboard();
        }
    } else if (kind == ControlKind::SwipeToggle &&
               ((!swipe_in_cycle_ && !swipe_known(word_language())) || hint_private())) {
        swipe_shake_since_ = monotonic_seconds(); // Nothing to switch: it says so.
        dirty = true;
    } else if (kind == ControlKind::SwipeToggle) {
        // Saved at once, like Pin; the Settings option stays as it is.
        release_input(false);
        const auto before = settings_;
        settings_.swipe_switch = !settings_.swipe_switch;
        prepare_swipe();
        status_.clear();
        save();
        host_settings_changed(before, "user");
    } else if (kind == ControlKind::SoundsToggle) {
        const auto before = settings_;
        settings_.haptic_sounds_switch = !settings_.haptic_sounds_switch;
        save();
        host_settings_changed(before, "user");
    } else if (kind == ControlKind::KeyFlicksToggle) {
        settings_.key_flicks_switch = !settings_.key_flicks_switch;
        save();
    } else if (kind == ControlKind::ShortcutsToggle) {
        // Its three cases are the bar's own (ShortcutProfileChoice::toolbar).
        apply_bar_changes(profile_choice_.toolbar(shortcuts_));
    } else if (kind == ControlKind::Shortcuts) {
        pending_shortcuts_ = !pending_shortcuts_;
        update_settings_ui();
    } else if (kind == ControlKind::HideEmptyProfiles) {
        pending_hide_empty_profiles_ = !pending_hide_empty_profiles_;
        update_settings_ui();
    } else if (kind == ControlKind::ShortcutEditor) {
        editor_action(command);
    } else if (kind == ControlKind::FieldAction) {
        field_action(command);
#ifdef FRAMEKEYBOARD_DEBUG_MODE
    } else if (kind == ControlKind::DebugSampleShortcuts) {
        add_sample_shortcuts();
        update_settings_ui();
#endif
    } else if (kind == ControlKind::KeyFlicks) {
        pending_key_flicks_ = !pending_key_flicks_;
        update_settings_ui();
    } else if (kind == ControlKind::ChooseKeyFlickDistance) {
        pending_key_flick_distance_ = key_flick_distance_value(command.value);
        update_settings_ui();
    } else if (kind == ControlKind::SwipeAutoSpace) {
        pending_swipe_auto_space_ = !pending_swipe_auto_space_;
        update_settings_ui();
    } else if (kind == ControlKind::SwipeBackspaceWord) {
        pending_swipe_backspace_word_ = !pending_swipe_backspace_word_;
        update_settings_ui();
    } else if (kind == ControlKind::RememberLastLanguage) {
        pending_remember_last_language_ = !pending_remember_last_language_;
        update_settings_ui();
    } else if (kind == ControlKind::SwipeTyping && pending_can_swipe()) {
        pending_swipe_typing_ = !pending_swipe_typing_;
        update_settings_ui();
    } else if (kind == ControlKind::TypingSuggestions && pending_can_suggest()) {
        pending_typing_suggestions_ = !pending_typing_suggestions_;
        update_settings_ui();
    } else if (kind == ControlKind::TypingSuggestion) {
        choose_typing_suggestion(command.index);
    } else if (kind == ControlKind::SwipeCandidate) {
        choose_swipe(command.index);
    } else if (kind == ControlKind::HoverFade) {
        pending_hover_fade_ = !pending_hover_fade_;
        update_settings_ui();
    } else if (kind == ControlKind::CurvedKeyboard) {
        pending_curved_keyboard_ = !pending_curved_keyboard_;
        update_settings_ui();
    } else if (kind == ControlKind::AutoLeveling) {
        pending_auto_leveling_ = !pending_auto_leveling_;
        update_settings_ui();
    } else if (kind == ControlKind::Vibration) {
        pending_vibration_ = !pending_vibration_;
        update_settings_ui();
    } else if (kind == ControlKind::ChooseDictation) {
        pressed_controls_.clear();
        hovered_.clear();
        pending_dictation_ = command.value;
        settings_ui_.close_popup();
        update_settings_ui();
    } else if (kind == ControlKind::DictationTest) {
        if (command.value == pending_dictation_server_) {
            test_dictation_server();
        }
    } else if (kind == ControlKind::DictationServer) {
        settings_ui_.close_popup();
        address_ = AddressEntry{pending_dictation_server_, pending_dictation_server_.size(), {}};
        pressed_controls_.clear();
        hovered_.clear();
    } else if (kind == ControlKind::ConfirmAccept && confirm_ == Confirm::ClearLanguages) {
        confirm_ = Confirm::None;
        pressed_controls_.clear();
        hovered_.clear();
        if (languages_) {
            languages_->drag.reset(); // Whatever the other hand holds went with the list.
        }
        set_additional_pairs({});
    } else if (kind == ControlKind::ConfirmAccept && confirm_ == Confirm::ClearLearning) {
        confirm_ = Confirm::None;
        pressed_controls_.clear();
        hovered_.clear();
        clear_learned(std::exchange(learned_rows_, {}));
    } else if (kind == ControlKind::ClearLearnedRow && confirm_ == Confirm::ClearLearning &&
               command.index >= 0 && command.index < static_cast<int>(learned_rows_.size())) {
        auto& row = learned_rows_[static_cast<std::size_t>(command.index)];
        row.on = !row.on;
    } else if (kind == ControlKind::ClearLearning && anything_learned() && !clearing_learning_) {
        pressed_controls_.clear();
        hovered_.clear();
        learned_rows_ = learned_rows();
        confirm_ = Confirm::ClearLearning;
    } else if (kind == ControlKind::FlickOnly) {
        pending_flick_only_ = !pending_flick_only_;
        update_settings_ui();
    } else if (kind == ControlKind::FlickKatakana) {
        pending_flick_katakana_ = !pending_flick_katakana_;
        update_settings_ui();
    } else if (confirm_ == Confirm::SaveLanguages &&
               (kind == ControlKind::ConfirmAccept || kind == ControlKind::ConfirmCancel)) {
        const bool save = kind == ControlKind::ConfirmAccept;
        confirm_ = Confirm::None;
        if (streaming_turned_on()) {
            // One question after the other: this answer waits for the next.
            pressed_controls_.clear();
            hovered_.clear();
            leave_saves_languages_ = save;
            confirm_ = Confirm::LeaveStreaming;
        } else if (save) {
            action({ControlKind::Apply});
        } else {
            leave_settings();
        }
    } else if (kind == ControlKind::ConfirmAccept && confirm_ == Confirm::EnableStreaming) {
        confirm_ = Confirm::None;
        pressed_controls_.clear();
        hovered_.clear();
        pending_streaming_support_ = true;
        streaming_touched_ = true; // also after a Reload while the question was open (R226)
        update_settings_ui();
    } else if (confirm_ == Confirm::LeaveStreaming &&
               (kind == ControlKind::ConfirmAccept || kind == ControlKind::ConfirmCancel)) {
        const bool turn_on = kind == ControlKind::ConfirmAccept;
        const auto languages = std::exchange(leave_saves_languages_, std::nullopt);
        confirm_ = Confirm::None;
        pending_streaming_support_ = turn_on;
        if (languages == false) {
            // Discarded a moment ago: the languages go back to the saved ones.
            pending_ = main_selection();
            pending_favorites_ = settings_.favorites;
            remember_languages();
        }
        if (turn_on || languages == true) {
            action({ControlKind::Apply});
        } else {
            leave_settings();
        }
    } else if (kind >= ControlKind::OpenLanguages && kind <= ControlKind::ClearLanguages) {
        languages_action(command);
    } else if (kind == ControlKind::OpenThemes) {
        open_themes();
    } else if (kind == ControlKind::CloseThemes) {
        close_themes();
    } else if (kind == ControlKind::ConfirmAccept && dictation_question()) {
        const auto question = std::exchange(confirm_, Confirm::None);
        if (question == Confirm::QuitDictation) {
            quit_keyboard();
        } else if (question == Confirm::SteamKeyboardDictation) {
            if (dictation_open_) {
                discard_dictation();
            } else if (direct_active()) {
                stop_direct({});
            }
            use_steam_keyboard();
        } else if (updates_) {
            // Dictation ends when the update is ready to restart the keyboard
            // (end_dictation_for_update), so a failed download loses nothing.
            pause_capture();
            updates_->click(monotonic_seconds());
        }
    } else if (kind == ControlKind::ConfirmCancel) {
        confirm_ = Confirm::None;
    } else if (kind == ControlKind::AddressKey && address_) {
        address_key(command.value);
    } else if (kind == ControlKind::AddressRecent && address_) {
        address_ = AddressEntry{command.value, command.value.size(), {}};
    } else if (kind == ControlKind::ChooseDesktopUnicode) {
        pressed_controls_.clear();
        hovered_.clear();
        pending_desktop_unicode_paste_ = command.value == "paste";
        settings_ui_.close_popup();
        update_settings_ui();
    } else if (kind == ControlKind::ChooseSendGap) {
        pressed_controls_.clear();
        hovered_.clear();
        pending_dictation_send_paste_ = command.value == "paste";
        if (!pending_dictation_send_paste_) {
            pending_dictation_send_gap_ = std::stoi(command.value);
        }
        settings_ui_.close_popup();
        update_settings_ui();
    } else if (kind == ControlKind::DictationDirect) {
        pending_dictation_direct_ = !pending_dictation_direct_;
        update_settings_ui();
    } else if (kind == ControlKind::EmojiCloseOnSelect) {
        pending_emoji_close_on_select_ = !pending_emoji_close_on_select_;
        update_settings_ui();
    } else if (kind == ControlKind::ExtendedKeyCollision) {
        pending_extended_key_collision_ = !pending_extended_key_collision_;
        update_settings_ui();
    } else if (kind == ControlKind::DebugMarkAnthy && debug_card(options_)) {
        pending_debug_mark_anthy_ = !pending_debug_mark_anthy_;
        update_settings_ui();
    } else if (kind == ControlKind::DebugKeyCollision && debug_card(options_)) {
        pending_debug_key_outlines_ = !pending_debug_key_outlines_;
        update_settings_ui();
    } else if (kind == ControlKind::DebugInterfaceLanguage && debug_card(options_)) {
        pressed_controls_.clear();
        hovered_.clear();
        pending_debug_interface_language_ = command.value == "system" ? "" : command.value;
        settings_ui_.close_popup();
        update_settings_ui();
    } else if (kind == ControlKind::FocusTooltip) {
        pending_focus_tooltip_ = !pending_focus_tooltip_;
        update_settings_ui();
    }
}
bool App::japanese_typing() const {
    return japanese() && (!japanese_latin_ || flick_mode() == FlickMode::Digits ||
                          (flick_mode() == FlickMode::Latin && has_mode_key() && !composition_.empty()));
}
App::FlickMode App::flick_mode() const {
    // The flick layout has a direct-key page for fields without conversion.
    if (hint_private() && !profiles_.layouts.at(settings_.active.layout).latin_layout.empty()) {
        return FlickMode::Latin;
    }
    // The kana grid, unless the mode key moved to English or digits.
    if (!japanese() || !japanese_latin_) {
        return FlickMode::Kana;
    }
    const auto& language = profiles_.languages.at(settings_.active.language);
    return flick_digits_ && !language.flick_digits.empty() ? FlickMode::Digits : FlickMode::Latin;
}
const std::map<std::string, FlickKey>& App::flick_keys() const {
    const auto& language = profiles_.languages.at(settings_.active.language);
    return flick_mode() == FlickMode::Digits ? language.flick_digits : language.flick;
}
bool App::candidates_fell_back() const {
    return debug_card(options_) && debug_mark_anthy_ && japanese_typing() && !composition_.empty() &&
           composition_.fell_back();
}
bool App::band_more() const {
    return ime_band_shown();
}
double App::reading_room() const {
    return reading_case_room(
        profiles_.layouts.at(settings_.active.layout), profiles_.themes.at(settings_.active.theme),
        profiles_.languages.at(settings_.active.language).input_method == "japanese-flick");
}
const Layout& App::shown_layout() const {
    const auto& layout = profiles_.layouts.at(settings_.active.layout);
    if (flick_mode() == FlickMode::Latin && !layout.latin_layout.empty()) {
        if (const auto page = profiles_.layouts.find(layout.latin_layout);
            page != profiles_.layouts.end()) {
            return page->second; // The English page
        }
    }
    return layout;
}
bool App::has_mode_key() const {
    const auto& keys = profiles_.layouts.at(settings_.active.layout).keys;
    return japanese() && std::any_of(keys.begin(), keys.end(), [](const Key& key) {
               return key.action_kind == ActionKind::Flick && key.action == flick_mode_slot;
           });
}
void App::set_flick_mode(FlickMode mode) {
    if (mode != flick_mode() && !held_input_.empty()) {
        // Discard gestures whose down is still queued on the old page.
        // A down already replayed (including the mode key itself) still
        // needs its release to end the key and the laser capture.
        std::set<unsigned> stale;
        std::erase_if(held_input_, [&](const HeldInput& input) {
            using Kind = HeldInput::Kind;
            if (input.kind == Kind::Down) {
                stale.insert(input.pointer);
                return true;
            }
            if (input.kind == Kind::Up || input.kind == Kind::Cancel) {
                return stale.erase(input.pointer) != 0;
            }
            return input.kind == Kind::Move && stale.contains(input.pointer);
        });
        for (auto pointer : stale) {
            hold_laser(pointer, false);
            held_pointers_.erase(pointer);
        }
    }
    // Kana, English and digits share the reading, as on a phone: きょうは,
    // English, then digits, still converts to 今日は3時に.
    japanese_latin_ = mode != FlickMode::Kana;
    flick_digits_ = mode == FlickMode::Digits;
    script_changed();
    flick_toggle_.reset();
    reopen_.reset(); // ↶ would delete past the switch.
    // A Shift latched or locked on the English page must not stay on a page
    // without one, where it would select with the arrows or reach Enter.
    stop_local_repeat(reading_repeat_);
    stop_local_repeat(editor_repeat_);
    keyboard_.release_all();
    status_.clear();
}
std::string App::flick_kana(const std::string& text) const {
    return katakana_ && flick_mode() == FlickMode::Kana ? kana_in_script(text, true) : text;
}
bool App::flick_down(unsigned pointer, const Key& key, double x, double y, double now) {
    const auto& language = profiles_.languages.at(settings_.active.language);
    if ((!backend_ready_ && !local_text()) || keyboard_.pointer_pressed(pointer) || flick_track_ ||
        !language.flick.contains(key.action)) {
        return false;
    }
    if (key.action == flick_mode_slot && (swipe_track_ || swipe_waiting_)) {
        return false; // Don't change the page underneath an active swipe.
    }
    if (hint_private() && (key.action == flick_mode_slot || key.action == flick_undo_slot ||
                           key.action == flick_script_slot)) {
        return false;
    }
    // A kana grid shown in Latin mode (without an English page) composes
    // again when pressed; the mode key keeps the mode it changes.
    if (!hint_private() && key.action != flick_mode_slot && flick_mode() != FlickMode::Digits) {
        japanese_latin_ = false;
    }
    // A local press shows the key and owns the pointer; nothing is sent.
    if (!keyboard_.down(pointer, key, now, true, 0)) {
        return false;
    }
    const auto [lx, ly] = renderer.layout_point(geometry(), x, y);
    flick_track_ = FlickTrack{pointer, key.id, key.action, lx, ly, now};
    dirty = true;
    return true;
}
void App::flick_move(double x, double y) {
    auto& track = *flick_track_;
    const auto [lx, ly] = renderer.layout_point(geometry(), x, y);
    const double dx = lx - track.x, dy = ly - track.y;
    auto direction = FlickDirection::Tap;
    if (std::hypot(dx, dy) >= flick_distance) {
        direction = std::abs(dx) > std::abs(dy) ? (dx < 0 ? FlickDirection::Left : FlickDirection::Right)
                                                : (dy < 0 ? FlickDirection::Up : FlickDirection::Down);
    }
    if (direction != track.direction) {
        track.direction = direction;
        dirty = true;
    }
}
std::string App::flick_text(const FlickTrack& track, bool* cycles) const {
    const auto& key = flick_keys().at(track.slot);
    if (cycles) {
        *cycles = false;
    }
    switch (track.direction) {
    case FlickDirection::Left:
        return key.left;
    case FlickDirection::Up:
        return key.up;
    case FlickDirection::Right:
        return key.right;
    case FlickDirection::Down:
        return key.down;
    case FlickDirection::Tap:
        break;
    }
    // A quick repeated tap replaces the kana the previous tap typed, if it is
    // still the last one in the reading, unless taps never cycle (Flick only).
    if (!settings_.flick_only && flick_toggle_ && flick_toggle_->slot == track.slot &&
        key.tap.size() > 1 && track.pressed - flick_toggle_->at <= flick_toggle_seconds &&
        composition_.last_kana() == flick_kana(key.tap[flick_toggle_->index])) {
        if (cycles) {
            *cycles = true;
        }
        return key.tap[(flick_toggle_->index + 1) % key.tap.size()];
    }
    return key.tap.front();
}
bool App::flick_up(unsigned pointer, double x, double y) {
    finish_flick();
    follow_cursor(); // In dictation mode the reading grows at the cursor.
    move(pointer, x, y);
    dirty = true;
    return true;
}
void App::finish_flick() {
    const auto track = *flick_track_;
    flick_track_.reset();
    keyboard_.up(track.pointer);
    const auto& key = flick_keys().at(track.slot);
    bool cycles = false;
    const auto text = flick_text(track, &cycles);
    if (hint_private()) {
        // A custom flick grid can lack a direct-key page. Send its selected glyph once.
        if (!text.empty() && !preview_output() &&
            !(output_.admit(true) && text_output_->commit_key_text(flick_kana(text)))) {
            text_refused();
        }
        return;
    }
    try {
        if (track.slot == flick_script_slot) {
            // A switch: a press, whichever way it moves, turns the kana typed
            // from now on to the other script.
            katakana_ = !katakana_;
            flick_toggle_.reset();
            dirty = true;
            return;
        }
        if (track.slot == flick_mode_slot && has_mode_key()) {
            // A tap moves on to the next mode; a flick picks one. A profile
            // without digits cycles kana and English only.
            const bool digits = !profiles_.languages.at(settings_.active.language).flick_digits.empty();
            const auto mode = flick_mode();
            const auto next = mode == FlickMode::Kana              ? FlickMode::Latin
                              : mode == FlickMode::Latin && digits ? FlickMode::Digits
                                                                   : FlickMode::Kana;
            switch (track.direction) {
            case FlickDirection::Tap:
                set_flick_mode(next);
                break;
            case FlickDirection::Left:
                set_flick_mode(FlickMode::Kana);
                break;
            case FlickDirection::Up:
                set_flick_mode(FlickMode::Latin);
                break;
            case FlickDirection::Right:
                if (digits) {
                    set_flick_mode(FlickMode::Digits);
                }
                break;
            case FlickDirection::Down:
                break;
            }
            return;
        }
        if (track.slot == flick_undo_slot && japanese()) {
            undo_japanese(track.pressed);
            return;
        }
        if (flick_mode() == FlickMode::Digits) {
            flick_toggle_.reset();
            flick_type(text); // Joins the reading, for 3じに to convert to 3時に.
            return;
        }
        if (cycles) {
            composition_.backspace();
        }
        flick_type(flick_kana(text));
        if (track.direction == FlickDirection::Tap && key.tap.size() > 1 && !composition_.converting()) {
            const auto index = cycles ? (flick_toggle_->index + 1) % key.tap.size() : 0;
            flick_toggle_ = FlickToggle{track.slot, index, track.pressed};
        } else {
            flick_toggle_.reset();
        }
    } catch (const std::exception& error) {
        flick_toggle_.reset();
        status_ = tr(error);
    }
}
namespace {
// Each code point is a character of its own, so one Backspace takes it in any
// field. One drawn from several, such as 🐈‍⬛ or ☺️, takes one Backspace in
// some fields and several in others.
bool one_backspace_each(const std::string& text) {
    std::vector<PangoLogAttr> attributes(static_cast<std::size_t>(g_utf8_strlen(text.c_str(), -1)) + 1);
    pango_get_log_attrs(text.c_str(), static_cast<int>(text.size()), -1, pango_language_get_default(),
                        attributes.data(), static_cast<int>(attributes.size()));
    return std::all_of(attributes.begin(), attributes.end(),
                       [](const PangoLogAttr& attribute) { return attribute.is_cursor_position; });
}
bool one_backspace_at_tail(const std::string& text) {
    if (text.empty()) {
        return true;
    }
    const auto end = text.c_str() + text.size();
    const auto last = g_utf8_find_prev_char(text.c_str(), end);
    const auto previous = g_utf8_find_prev_char(text.c_str(), last);
    // Ordinary ASCII typing needs neither segmentation nor an allocation.
    // A preceding Unicode character can be a grapheme prepend, so check it.
    if (static_cast<unsigned char>(*last) >= 0x20 && static_cast<unsigned char>(*last) < 0x7f &&
        (!previous || static_cast<unsigned char>(*previous) < 0x80)) {
        return true;
    }
    const auto count = static_cast<std::size_t>(g_utf8_strlen(text.c_str(), -1));
    std::vector<PangoLogAttr> attributes(count + 1);
    pango_get_log_attrs(text.c_str(), static_cast<int>(text.size()), -1, pango_language_get_default(),
                        attributes.data(), static_cast<int>(attributes.size()));
    return attributes[count - 1].is_cursor_position && attributes[count].is_cursor_position;
}
constexpr const char* reopen_typing_status = "status.reopen-typing"; // a key, compared as shown
} // namespace
bool App::undo_held(unsigned pointer) const {
    return flick_track_ && flick_track_->pointer != pointer && flick_track_->slot == flick_undo_slot;
}
void App::undo_japanese(double now) {
    if (composition_.converting()) {
        composition_.unconvert(); // Back to the reading.
        return;
    }
    if (!composition_.empty()) {
        // 逆トグル: the last kana steps back through its key's taps, and a
        // tap after it goes on from there.
        const auto last = composition_.last_kana();
        // The kana's own keys, also on the digits page: digits never cycle.
        const auto& table = profiles_.languages.at(settings_.active.language).flick;
        auto slot = table.end();
        if (flick_toggle_ && table.contains(flick_toggle_->slot)) {
            slot = table.find(flick_toggle_->slot);
        }
        // Found by its hiragana: the taps are hiragana, also while the kana
        // are katakana.
        const auto plain = kana_in_script(last, false);
        if (slot == table.end() || std::find(slot->second.tap.begin(), slot->second.tap.end(), plain) ==
                                       slot->second.tap.end()) {
            slot = std::find_if(table.begin(), table.end(), [&](const auto& item) {
                const auto& taps = item.second.tap;
                return taps.size() > 1 && std::find(taps.begin(), taps.end(), plain) != taps.end();
            });
        }
        if (last.empty() || slot == table.end()) {
            return; // Not typed by a tap.
        }
        const auto& taps = slot->second.tap;
        const auto at =
            static_cast<std::size_t>(std::find(taps.begin(), taps.end(), plain) - taps.begin());
        const auto back = (at + taps.size() - 1) % taps.size();
        composition_.backspace();
        composition_.kana(last == plain ? taps[back] : kana_in_script(taps[back], true));
        flick_toggle_ = FlickToggle{slot->first, back, now};
        return;
    }
    reopen_phrase();
}
void App::reopen_phrase() {
    // 確定取り消し: the phrase just committed leaves the field and is a
    // reading again. Only straight after the commit, while the field and
    // its cursor can only be where it left them.
    if (!reopen_ || local_text() || preview_output() || !output_.enabled() || target_missing() ||
        output_.focus() != reopen_->destination) {
        reopen_.reset();
        return;
    }
    if (output_.text_pending() && output_.queued() == reopen_->queued) {
        // The phrase is still on its way, and Backspaces after it could not
        // tell where it lands. The chance stays for a tap once it is in.
        status_ = tr(reopen_typing_status);
        dirty = true;
        return;
    }
    if (status_is(reopen_typing_status)) {
        status_.clear();
    }
    const auto phrase = *reopen_;
    reopen_.reset();
    // Anything queued since, such as a paste or dictated phrases, came after
    // the phrase, so Backspace would delete that instead. A phrase that
    // failed, is kept for a retry or was canceled may not be in the field.
    const auto count = static_cast<std::size_t>(g_utf8_strlen(phrase.text.c_str(), -1));
    // Phrases Type as I speak still has to type came after it too. Nor can
    // Backspaces be counted for a phrase with a character such as 🐈‍⬛.
    if (!one_backspace_each(phrase.text) || output_.queued() != phrase.queued ||
        output_.failures() != phrase.failures || output_.cancels() != phrase.cancels ||
        output_.text_pending() || output_.retry_available() || direct_pending() || count == 0 ||
        !output_.can_queue(count)) {
        return;
    }
    // Keys still held, by either hand, come up first: a repeat must not land
    // between the Backspaces and the reading. Accepted output still finishes,
    // and a locked Shift stays locked for the reopened conversion.
    stop_local_repeat(reading_repeat_);
    stop_local_repeat(editor_repeat_);
    keyboard_.release_presses();
    // The mic and emoji keys act on release; that goes with their press, or
    // letting go of the mic later would commit the reading coming back.
    emoji_key_pointer_.reset();
    dictation_press_.reset();
    reopening_ = Reopening{phrase.reading, output_.completed() + count, output_.failures(),
                           output_.cancels(), phrase.destination};
    const SwipedOutput destination(output_, phrase.destination);
    for (std::size_t i = 0; i < count; ++i) {
        output_.tap({KEY_BACKSPACE}); // One entry each.
    }
    update_output_status();
    finish_reopen();
}
void App::expire_reopen(double now) {
    // A field that stops answering, as a stalled shell might, is given up on
    // after a while without a delivery, so the keys don't wait on it for
    // good; a slow one that still answers gets all the time it needs. The
    // time is the tick's own clock, and the tick runs this after delivery.
    if (!reopening_) {
        return;
    }
    if (reopening_->since < 0 || output_.completed() != reopening_->progress) {
        reopening_->since = now;
        reopening_->progress = output_.completed();
    } else if (now - reopening_->since > reopen_patience) {
        output_.cancel(); // Only the Backspaces: every hold ended when they were queued.
        reopening_.reset();
        status_ = tr("status.reopen-stalled");
        dirty = true;
    }
}
void App::finish_reopen() {
    // The reading returns once every Backspace has arrived. A failure leaves
    // the phrase where it was, typed, rather than in the field and the
    // reading both; so does a cancel, which empties the queue first.
    if (!reopening_) {
        return;
    }
    if (output_.failures() != reopening_->failures || output_.cancels() != reopening_->cancels ||
        output_.focus() != reopening_->destination) {
        reopening_.reset();
    } else if (output_.completed() >= reopening_->completed) {
        composition_.kana(reopening_->reading);
        reopening_.reset();
        dirty = true;
    } else if (!output_.text_pending()) {
        reopening_.reset();
    }
}
void App::flick_type(const std::string& text) {
    if (text.empty()) {
        return; // A direction this key does not use.
    }
    if (text == "゛" || text == "゜" || text == "小" || text == "゛゜小") {
        composition_.mark(text);
        return;
    }
    if (composition_.converting()) {
        // Like typing, a new kana first commits the chosen phrase.
        commit_japanese();
        if (!composition_.empty()) {
            return; // A failed commit keeps the phrase and types nothing.
        }
    }
    composition_.kana(text);
    status_.clear();
}
bool App::has_quick_english(const Selection& selection) const {
    const auto language = profiles_.languages.find(selection.language);
    const auto layout = profiles_.layouts.find(selection.layout);
    if (language == profiles_.languages.end() || layout == profiles_.layouts.end()) {
        return false;
    }
    const auto& profile = language->second;
    if (profile.input_method.starts_with("chinese-")) {
        return true;
    }
    if (profile.input_method == "japanese-flick") {
        return !layout->second.latin_layout.empty();
    }
    if (profile.latin_toggle.empty() && !profile.input_method.starts_with("japanese-")) {
        return false;
    }
    return std::any_of(layout->second.keys.begin(), layout->second.keys.end(), [&](const Key& key) {
        return key.action_kind == ActionKind::Key &&
               ((!profile.latin_toggle.empty() && key.action == profile.latin_toggle) ||
                (profile.input_method.starts_with("japanese-") &&
                 (key.action == "KanaMode" || key.action == "ZenkakuHankaku")));
    });
}
bool App::quick_english() const {
    if (!japanese_latin_ || flick_digits_) {
        return cjk_latin_;
    }
    // A custom flick grid may have no English companion page.
    return profiles_.languages.at(settings_.active.language).flick.empty() ||
           !profiles_.layouts.at(settings_.active.layout).latin_layout.empty();
}
const std::string& App::word_language() const {
    static const std::string english = "en-us";
    return quick_english() ? english : settings_.active.language;
}
void App::script_changed() {
    // A word and its undo/space belong to the script that produced it.
    // Already admitted learning receipts retain their own dictionary.
    forget_swiped_word();
    lose_word();
    prepare_swipe();
    dirty = true;
}
bool App::swipe_supported(const std::string& language_id) const {
    const auto language = profiles_.languages.find(language_id);
    if (language == profiles_.languages.end() || language->second.swipe_lexicon.empty() ||
        (language->second.input_method != "xkb" &&
         !language->second.input_method.starts_with("chinese-pinyin-")) ||
        language->second.keymap == "jp" || options_.input == InputBackend::Uinput) {
        return false; // Swipe words are Unicode text; physical-key modes cannot send them.
    }
    if (!options_.swipe_encoder && !swipe_engine_installed(options_.data_dir)) {
        return false;
    }
    return !swipe_lexicon_path(options_.data_dir, options_.config_dir, language->second.swipe_lexicon)
                .empty();
}
bool App::pending_can_swipe() const {
    auto supported = [&](const Selection& selection) {
        return swipe_known(selection.language) || (has_quick_english(selection) && swipe_known("en-us"));
    };
    return supported(pending_) ||
           std::any_of(pending_favorites_.begin(), pending_favorites_.end(),
                       [&](const Favorite& favorite) { return supported(favorite.selection); });
}
bool App::suggestions_supported(const std::string& language_id) const {
    const auto known = suggestion_support_.find(language_id);
    if (known != suggestion_support_.end()) {
        return known->second;
    }
    // Where swipe typing is offered: a word list, typed as Unicode text.
    // Composition keeps its own candidates. Quick English asks for en-us.
    const auto language = profiles_.languages.find(language_id);
    const bool supported =
        language != profiles_.languages.end() && !language->second.swipe_lexicon.empty() &&
        language->second.input_method == "xkb" && language->second.keymap != "jp" &&
        options_.input != InputBackend::Uinput &&
        !swipe_lexicon_path(options_.data_dir, options_.config_dir, language->second.swipe_lexicon)
             .empty();
    return suggestion_support_[language_id] = supported;
}
bool App::pending_can_suggest() const {
    auto supported = [&](const Selection& selection) {
        return suggestions_supported(selection.language) ||
               (has_quick_english(selection) && suggestions_supported("en-us"));
    };
    return supported(pending_) ||
           std::any_of(pending_favorites_.begin(), pending_favorites_.end(),
                       [&](const Favorite& favorite) { return supported(favorite.selection); });
}
bool App::suggesting() const {
    return !hint_no_suggestions() && settings_.typing_suggestions &&
           suggestions_supported(word_language()) && !(japanese_latin_ && !composition_.empty()) &&
           !dictation_open_ && !field_ && !emoji_open_ && !settings_open_ &&
           edit_keys() == EditKeys::Standard && (sink_on() || output_.edit_keys_known());
}
void App::load_word_list(double now) {
    if (std::exchange(typed_since_tick_, false)) {
        typed_at_ = now;
    }
    const auto language = profiles_.languages.find(word_language());
    const bool wanted = settings_.typing_suggestions && language != profiles_.languages.end() &&
                        suggestions_supported(word_language()) && typed_at_ >= 0 &&
                        now - typed_at_ < word_list_idle;
    if (!wanted) {
        // Off, a language without, or unused for a while: its memory goes back.
        if (!word_list_id_.empty()) {
            word_list_.reset();
            word_list_id_.clear();
            word_list_loader_.take(); // Drops a load that finished meanwhile.
            update_typing_suggestions();
#if defined(__GLIBC__)
            malloc_trim(0);
#endif
        }
        return;
    }
    // Layouts of one language share their list: German, QWERTZ and QWERTY.
    const auto& lexicon = language->second.swipe_lexicon;
    auto id = lexicon;
    for (const auto& [from, to] : language->second.swipe_replace) {
        id += '\n' + from + '\t' + to;
    }
    if (id != word_list_id_) {
        word_list_id_ = id;
        word_list_.reset();
        // Without a thread, there are no suggestions, and typing goes on.
        word_list_loader_.request(
            {id, swipe_lexicon_path(options_.data_dir, options_.config_dir, lexicon),
             swipe_lexicon_path(options_.data_dir, options_.config_dir, lexicon + "-offensive"),
             learned_words_.contains(lexicon) || options_.config_dir.empty()
                 ? std::filesystem::path()
                 : options_.config_dir / "words" / (lexicon + ".tsv"),
             language->second.swipe_replace, turkic_case(language->second.locale)});
    }
    if (auto result = word_list_loader_.take(); result && result->id == word_list_id_) {
        word_list_ = std::move(result->list);
        // Read beside the list, unless one was made meanwhile, as by Clear.
        if (!options_.config_dir.empty()) {
            learned_words_.try_emplace(lexicon, std::move(result->learned));
        }
        update_typing_suggestions();
    }
}
// Layouts of one language share a lexicon, so any of them tells its casing.
bool App::turkic_lexicon(const std::string& lexicon) const {
    return std::any_of(profiles_.languages.begin(), profiles_.languages.end(), [&](const auto& entry) {
        return entry.second.swipe_lexicon == lexicon && turkic_case(entry.second.locale);
    });
}
LearnedWords& App::learned_words(const std::string& lexicon) {
    auto found = learned_words_.find(lexicon);
    if (found == learned_words_.end()) {
        found =
            learned_words_
                .emplace(lexicon, LearnedWords(options_.config_dir.empty()
                                                   ? std::filesystem::path()
                                                   : options_.config_dir / "words" / (lexicon + ".tsv"),
                                               turkic_lexicon(lexicon)))
                .first;
    }
    return found->second;
}
void App::adopt_word_focus(OutputFocus destination) {
    if (!local_text() && destination != OutputFocus{word_window_, word_focus_}) {
        lose_word();
        word_window_ = destination.window;
        word_focus_ = destination.serial;
    }
}
namespace {
bool receipt_invalid(const std::shared_ptr<OutputController::Receipt>& receipt) {
    for (auto part = receipt; part; part = part->prefix) {
        if (part->invalid) {
            return true;
        }
    }
    return false;
}
bool receipt_waiting(const std::shared_ptr<OutputController::Receipt>& receipt) {
    for (auto part = receipt; part; part = part->prefix) {
        if (part->pending) {
            return true;
        }
    }
    return false;
}
void trim_receipt(const std::shared_ptr<OutputController::Receipt>& receipt) {
    if (!receipt || !receipt->prefix) {
        return;
    }
    trim_receipt(receipt->prefix);
    receipt->invalid |= receipt->prefix->invalid;
    if (!receipt->prefix->pending && !receipt->prefix->prefix) {
        receipt->prefix.reset();
    }
}
} // namespace
std::shared_ptr<OutputController::Receipt> App::begin_word_delivery(OutputFocus destination) {
    observe_word_delivery();
    adopt_word_focus(destination);
    if (local_text() || preview_output() || !suggesting() || !learning_allowed()) {
        word_unconfirmed_ = true;
        word_delivery_.reset();
        word_prefix_delivery_.reset();
        return {};
    }
    if (output_.repeat_precedes_edit(typed_repeat_order_)) {
        lose_word();
    }
    if (!word_delivery_) {
        word_delivery_ = std::make_shared<OutputController::Receipt>();
        word_delivery_->destination = destination;
        if (word_prefix_delivery_ && receipt_waiting(word_prefix_delivery_)) {
            word_delivery_->prefix = word_prefix_delivery_;
        }
        word_prefix_delivery_.reset();
    }
    return word_delivery_;
}
void App::record_word(const std::string& lexicon, const std::string& word) {
    auto& learned = learned_words(lexicon);
    learned.record(word);
    learned.touch(monotonic_seconds());
}
void App::observe_word_delivery() {
    // No idle worker or polling source: only the existing output tick and a
    // new deliberate edit observe these bounded receipts.
    if (word_learning_.empty() &&
        (!word_delivery_ || (!word_delivery_->invalid && !word_delivery_->prefix)) &&
        (!word_prefix_delivery_ ||
         (!word_prefix_delivery_->invalid && !word_prefix_delivery_->prefix))) {
        return;
    }
    trim_receipt(word_delivery_);
    trim_receipt(word_prefix_delivery_);
    const bool allowed = word_learning_.empty() || (settings_.typing_suggestions && learning_allowed());
    std::erase_if(word_learning_, [&](const PendingWordLearning& observation) {
        const auto& receipt = observation.receipt;
        trim_receipt(receipt);
        if (!allowed || output_.focus() != receipt->destination || receipt_invalid(receipt)) {
            return true;
        }
        if (receipt_waiting(receipt)) {
            return false;
        }
        record_word(observation.lexicon, observation.word);
        return true;
    });
    if ((word_delivery_ && receipt_invalid(word_delivery_)) ||
        (word_prefix_delivery_ && receipt_invalid(word_prefix_delivery_))) {
        lose_word(); // A later delimiter cannot certify a discarded prefix.
    }
}
void App::track_typed(const std::string& text, OutputFocus destination) {
    if (!text.empty() && !typing_suggestions_.empty()) {
        retire_word_presses(ControlKind::TypingSuggestion);
    }
    if (word_delivery_ && receipt_invalid(word_delivery_)) {
        observe_word_delivery();
        return;
    }
    adopt_word_focus(destination);
    if (hint_private()) {
        return;
    }
    if (!local_text() && output_.repeat_precedes_edit(typed_repeat_order_)) {
        lose_word();
    }
    typed_repeat_order_ = output_.repeats_queued();
    typed_since_tick_ = true;
    for (const char* p = text.c_str(); *p; p = g_utf8_next_char(p)) {
        const auto character = g_utf8_get_char(p);
        static constexpr std::string_view punctuation = ".,!?;:";
        if (character == ' ') {
            // A space ends a word, which is learned, and confirms one that
            // punctuation ended.
            if (pending_word_) {
                const auto [end, word] = *std::exchange(pending_word_, std::nullopt);
                learn_word(word, end);
            }
            end_word(true);
            word_unconfirmed_ = false;
        } else if (character < 0x80 &&
                   punctuation.find(static_cast<char>(character)) != std::string_view::npos) {
            // Punctuation ends a word too, but a password can end so, with
            // Enter next: the word waits for a space (".!" waits as one).
            if (auto word = finished_word(); !word.empty()) {
                pending_word_ = {typed_text_.size(), std::move(word)};
            }
        } else if (!word_character(character) || pending_word_) {
            // A digit, a symbol, or a letter straight after punctuation, as
            // in a password, a code or an address: nothing is learned.
            pending_word_.reset();
        }
        typed_text_.append(p, static_cast<std::size_t>(g_utf8_next_char(p) - p));
    }
    // Only Backspace looks back, and a few words are enough for it.
    constexpr std::size_t kept = 256;
    if (typed_text_.size() > kept) {
        const auto word = current_word();
        typed_text_ = word.size() > kept ? std::string() : word;
        pending_word_.reset();
        counted_.reset(); // Their places in it moved.
    }
    update_typing_suggestions();
}
void App::track_backspace(OutputFocus destination) {
    if (!typing_suggestions_.empty()) {
        retire_word_presses(ControlKind::TypingSuggestion);
    }
    adopt_word_focus(destination);
    if (hint_private()) {
        return;
    }
    if (!local_text() && output_.repeat_precedes_edit(typed_repeat_order_)) {
        lose_word();
    }
    typed_repeat_order_ = output_.repeats_queued();
    typed_since_tick_ = true;
    pending_word_.reset(); // Its punctuation may be what goes.
    // Past what the keys typed, the text is the field's own: typing goes on
    // at a word's start, as after an arrow.
    if (!typed_text_.empty()) {
        if (!local_text() && !one_backspace_at_tail(typed_text_)) {
            // Fields may erase a grapheme or a code point. Without knowing
            // which, the remaining prefix cannot safely suggest or learn.
            lose_word();
            return;
        }
        typed_text_.erase(static_cast<std::size_t>(
            g_utf8_find_prev_char(typed_text_.c_str(), typed_text_.c_str() + typed_text_.size()) -
            typed_text_.c_str()));
    }
    update_typing_suggestions();
}
namespace {
bool apostrophe(gunichar character) {
    return character == '\'' || character == 0x2019; // ’
}
} // namespace
bool App::word_open() const {
    const char* const begin = typed_text_.c_str();
    const char* last = g_utf8_find_prev_char(begin, begin + typed_text_.size());
    return last && word_character(g_utf8_get_char(last));
}
std::string App::current_word() const {
    const char* const begin = typed_text_.c_str();
    const char* start = begin + typed_text_.size();
    while (start > begin) {
        const char* previous = g_utf8_find_prev_char(begin, start);
        if (!previous || !word_character(g_utf8_get_char(previous))) {
            break;
        }
        start = previous;
    }
    // An apostrophe opening a word quotes it: 'hello is hello.
    while (*start && apostrophe(g_utf8_get_char(start))) {
        start = g_utf8_next_char(start);
    }
    return std::string(start, begin + typed_text_.size());
}
std::string App::finished_word() const {
    auto word = current_word();
    // A closing quote isn't part of the word, unless the list spells it so (goin').
    while (!word.empty() && (!word_list_ || !word_list_->find(word_list_->key(word)))) {
        const auto last = g_utf8_find_prev_char(word.c_str(), word.c_str() + word.size());
        if (!last || !apostrophe(g_utf8_get_char(last))) {
            break;
        }
        word.erase(static_cast<std::size_t>(last - word.c_str()));
    }
    return word;
}
void App::end_word(bool learn) {
    if (learn) {
        learn_word(finished_word(), typed_text_.size());
    }
}
void App::learn_word(const std::string& word, std::size_t end) {
    const auto language = profiles_.languages.find(word_language());
    if (word.empty() || !suggesting() || !learning_allowed() || language == profiles_.languages.end()) {
        return;
    }
    if (word_unconfirmed_) {
        // Its visible suggestions may still be useful once the target becomes
        // known, but a receipt for only the new suffix cannot prove the prefix.
        word_prefix_delivery_ = std::move(word_delivery_);
        return;
    }
    // Each word typed counts once: one stepped back into with Backspace and
    // finished again where it ended, or a pick and then its space, did.
    if (counted_ && counted_->first == end && counted_->second == word) {
        return;
    }
    counted_ = {end, word};
    if (!word_delivery_ || receipt_invalid(word_delivery_)) {
        return;
    }
    if (receipt_waiting(word_delivery_)) {
        // Every waiting word owns at least one pending output entry. The
        // queue bounds the ledger; refuse extra observations conservatively.
        if (word_learning_.size() < OutputController::capacity) {
            word_learning_.push_back({language->second.swipe_lexicon, word, word_delivery_});
        }
    } else {
        record_word(language->second.swipe_lexicon, word);
    }
    // Freeze this word's receipt. A failure in a later word cannot revoke
    // an earlier acknowledged word. A shared entry such as " hello" remains
    // a dependency until its result establishes both the space and letters.
    word_prefix_delivery_ = std::move(word_delivery_);
}
void App::lose_word() {
    word_unconfirmed_ = false;
    word_delivery_.reset();
    word_prefix_delivery_.reset();
    pending_word_.reset();
    counted_.reset();
    typed_text_.clear();
    typed_repeat_order_ = output_.repeats_queued();
    // The cursor may have moved: a typed character is no longer known to be
    // before it. A swiped word keeps its own rules.
    if (swipe_space_ == SwipeSpace::Typed) {
        swipe_space_ = SwipeSpace::None;
    }
    update_typing_suggestions();
}
void App::discard_word_learning() {
    for (auto& observation : word_learning_) {
        observation.receipt->invalid = true;
    }
    word_learning_.clear();
    if (word_delivery_) {
        word_delivery_->invalid = true;
    }
    if (word_prefix_delivery_) {
        word_prefix_delivery_->invalid = true;
    }
}
void App::retire_word_presses(ControlKind kind) {
    // A slot can be reused for a different prefix or a new swipe even
    // when its label is identical. Retire both held and deferred choices.
    std::erase_if(pressed_controls_,
                  [kind](const auto& item) { return item.second.action.kind == kind; });
    std::erase_if(held_input_, [kind](const HeldInput& input) {
        return input.kind == HeldInput::Kind::Control && input.control.kind == kind;
    });
}
void App::update_typing_suggestions() {
    std::vector<std::string> suggestions;
    const auto language = profiles_.languages.find(word_language());
    const auto word = current_word();
    if ((local_text() || output_.focus() == OutputFocus{word_window_, word_focus_}) && word_list_ &&
        !word.empty() && swipe_candidates_.empty() && suggesting() &&
        language != profiles_.languages.end()) {
        suggestions = complete_word(*word_list_, learned_words(language->second.swipe_lexicon), word,
                                    typing_suggestion_count);
    }
    if (suggestions != typing_suggestions_) {
        retire_word_presses(ControlKind::TypingSuggestion);
        typing_suggestions_ = std::move(suggestions);
        dirty = true;
    }
}
void App::choose_typing_suggestion(int index) {
    retire_swipe_on_repeat();
    if (index < 0 || index >= static_cast<int>(typing_suggestions_.size()) || !suggesting()) {
        return;
    }
    const OutputFocus destination{word_window_, word_focus_};
    if (!local_text() && output_.focus() != destination) {
        lose_word();
        return;
    }
    const auto word = typing_suggestions_[static_cast<std::size_t>(index)];
    const auto typed = current_word();
    if (!word.starts_with(typed)) {
        lose_word();
        return;
    }
    // Only the rest of the word goes out, and the space after it: nothing
    // typed is deleted, so a wrong guess about the field changes nothing.
    const auto rest = word.substr(typed.size());
    const auto text = rest + (hint_no_autospace() ? "" : " ");
    if (!preview_output()) {
        const auto failures = output_.failures();
        if (!output_.admit(true)) {
            text_refused();
            return;
        }
        // Admission may drain earlier text and observe a different destination.
        if (!local_text() && (output_.focus() != destination || output_.failures() != failures)) {
            lose_word();
            return;
        }
        const WordOutput word_output(output_, begin_word_delivery(destination));
        if (current_word() != typed) {
            return; // Admission discarded the prefix on which this pick depended.
        }
        if (!text_output_->commit_completion_text(text, destination, !hint_no_autospace())) {
            text_refused();
            return;
        }
    }
    status_.clear();
    // A pick counts as a use even without the space.
    retire_word_presses(ControlKind::TypingSuggestion);
    typed_text_ += rest;
    end_word(true);
    typed_text_ += text.substr(rest.size());
    if (text.ends_with(' ')) {
        word_unconfirmed_ = false;
    }
    // It types its own space; where it types none, the field wants none.
    swipe_space_ = SwipeSpace::None;
    update_typing_suggestions();
}
bool App::swipe_known(const std::string& language) const {
    const auto known = swipe_support_.find(language);
    return known != swipe_support_.end() ? known->second
                                         : (swipe_support_[language] = swipe_supported(language));
}
void App::prepare_swipe() {
    swipe_track_.reset();
    discard_swipe();
    if (!settings_.swipe_typing || !settings_.swipe_switch) {
        // Switching swipe off returns the word list's memory. Turning it off
        // in Settings frees the encoder too; the toolbar switch keeps it, so
        // switching back on is quick.
        swipe_keyboard_.reset();
        swipe_prepared_.clear();
        if (swipe_) {
            swipe_->release(!settings_.swipe_typing);
        }
        return;
    }
    if (!swipe_supported(word_language())) {
        // The service keeps its word list, so returning to this language is quick.
        swipe_keyboard_.reset();
        return;
    }
    const auto& layout = shown_layout();
    const auto& language = profiles_.languages.at(word_language());
    const auto lexicon =
        swipe_lexicon_path(options_.data_dir, options_.config_dir, language.swipe_lexicon);
    const auto prepared = layout.id + '\n' + language.id + '\n' + lexicon.string();
    if (swipe_keyboard_ && prepared == swipe_prepared_) {
        return;
    }
    auto keyboard = build_swipe_keyboard(layout, *keymap_);
    if (!keyboard) {
        swipe_keyboard_.reset();
        return;
    }
    keyboard->spelling = language.swipe_replace;
    swipe_keyboard_ = std::make_shared<const SwipeKeyboard>(std::move(*keyboard));
    swipe_prepared_ = prepared;
    if (!swipe_) {
        auto factory = options_.swipe_encoder;
        if (!factory) {
            factory = [data_dir = options_.data_dir] {
                return load_swipe_encoder(swipe_model_path(data_dir));
            };
        }
        swipe_ = std::make_unique<SwipeService>(std::move(factory));
    }
    swipe_->prepare(swipe_keyboard_, lexicon);
}
bool App::swipe_starts(const std::set<int>& modifiers) const {
    return !emoji_open_ && swipe_enabled() && swipe_->ready() && !keymap_->composing() &&
           std::none_of(modifiers.begin(), modifiers.end(), [](int code) {
               return code != key_code("ShiftLeft") && code != key_code("ShiftRight");
           });
}
bool App::swipes(const Key& key, const std::set<int>& modifiers) const {
    return swipe_starts(modifiers) && swipe_keyboard_->key_index.contains(key.id);
}
bool App::swipe_down(unsigned pointer, const Key& key, double x, double y, double now,
                     const std::set<int>& mods, bool gap) {
    // The editor is local, and keeps working without a connection.
    if ((!backend_ready_ && !local_text()) || keyboard_.pointer_pressed(pointer) || swipe_track_) {
        return false;
    }
    if (!gap) {
        after_digit_ = false; // A letter tap or swipe follows the digit (R137, R158).
    }
    // Pinyin letters only reach the local composer, and the editor is local too:
    // neither needs an output slot.
    if (!gap) {
        finish_swipe(true);
        discard_swipe();
        if (!local_text() && !output_.admit(!cjk_ || cjk_latin_, now)) {
            update_output_status();
            dirty = true;
            return false;
        }
    }
    SwipeTrack track;
    track.private_conversion = private_conversion_press();
    track.pointer = pointer;
    track.key = key.id;
    track.bounds = key.bounds;
    track.modifiers = mods;
    // Capture the tap's character before down() consumes a latched Shift.
    track.symbol = keymap_->symbol(key, mods, keyboard_.caps(), keyboard_.num());
    track.shifted = mods.contains(key_code("ShiftLeft")) || mods.contains(key_code("ShiftRight"));
    track.gap = gap;
    // A local press shows the key and owns the pointer; nothing is sent until release.
    if (!gap && !keyboard_.down(pointer, key, now, true, 0)) {
        return false;
    }
    const auto [lx, ly] = renderer.layout_point(geometry(), x, y);
    track.points.push_back({lx, ly, swipe_sample_time()});
    track.trail.emplace_back(x, y);
    swipe_track_ = std::move(track);
    dirty = true;
    return true;
}
void App::swipe_move(double x, double y) {
    auto& track = *swipe_track_;
    const auto [lx, ly] = renderer.layout_point(geometry(), x, y);
    const double now = swipe_sample_time();
    // A pointer at rest keeps reporting its position. Keep only when it
    // arrived and the latest time: the decoder resamples by time, so it sees
    // the same pause, and history stays bounded however long the rest.
    const auto n = track.points.size();
    auto near = [](const SwipePoint& a, double bx, double by) {
        return std::hypot(a.x - bx, a.y - by) < .5;
    };
    if (n >= 2 && near(track.points[n - 1], lx, ly) &&
        near(track.points[n - 2], track.points[n - 1].x, track.points[n - 1].y)) {
        track.points.back().t = now;
        return;
    }
    if (n >= max_swipe_points) {
        swipe_track_.reset();
        status_ = tr("status.swipe-too-long");
        dirty = true;
        return;
    }
    track.points.push_back({lx, ly, now});
    track.trail.emplace_back(x, y);
    const auto& start = track.points.front();
    // A laser trembles, so a tap near a key's edge must not become a swipe:
    // the press has to leave its key by a third of a key, and travel half a key.
    const double margin = swipe_keyboard_->key_width / 3;
    const auto& key = track.bounds;
    const bool left_key = lx < key.x - margin || lx > key.x + key.width + margin ||
                          ly < key.y - margin || ly > key.y + key.height + margin;
    if (!track.swiping && left_key &&
        std::hypot(lx - start.x, ly - start.y) > swipe_keyboard_->key_width / 2) {
        // Leaving the start key turns the press into a swipe. Release only the
        // local visual press; it never sent anything.
        if (track.gap && !begin_gap_swipe()) {
            return; // Refused, and the track is gone.
        }
        track.swiping = true;
        after_digit_ = false; // A swipe from between keys types a word (R158).
        keyboard_.cancel_pointer(track.pointer);
    }
    // Every point feeds the decoder, but the trail only needs repainting once
    // it has visibly moved: about 2 px since the last painted point.
    if (track.swiping &&
        (track.trail.size() < 2 || track.painted >= track.trail.size() ||
         std::hypot(x - track.trail[track.painted].first, y - track.trail[track.painted].second) >= 2)) {
        track.painted = track.trail.size() - 1;
        dirty = true;
    }
}
bool App::begin_gap_swipe() {
    // What the press on the letter itself does at once: deliver the last
    // swiped word, drop its alternatives, check the output and use a held
    // or latched Shift. Until now a tap between keys left all of them alone.
    finish_swipe(true);
    discard_swipe();
    if (!local_text() && !output_.admit(!cjk_ || cjk_latin_, monotonic_seconds())) {
        swipe_track_.reset();
        update_output_status();
        dirty = true;
        return false;
    }
    if (dictation_open_) {
        clear_editor_error();
    }
    keyboard_.use_modifiers();
    return swipe_track_.has_value();
}
bool App::swipe_up(unsigned pointer, double x, double y) {
    auto track = std::move(*swipe_track_);
    swipe_track_.reset();
    if (!track.swiping) {
        finish_swipe_tap(track);
    } else {
        const auto [lx, ly] = renderer.layout_point(geometry(), x, y);
        track.points.push_back({lx, ly, swipe_sample_time()});
        swipe_shifted_ = track.shifted;
        // A locked Shift holds for every letter, so the word is all capitals, as with Caps Lock.
        swipe_caps_ =
            keyboard_.caps() || keyboard_.locked(KEY_LEFTSHIFT) || keyboard_.locked(KEY_RIGHTSHIFT);
        swipe_->decode(++swipe_request_, std::move(track.points));
        swipe_pointer_ = pointer;
        // Where it was swiped: the word goes only there (apply_swipe).
        swipe_decode_target_ = composition_focus_ ? *composition_focus_ : output_.focus();
        swipe_waiting_ = true;
        if (cjk_) {
            candidates_.cancel();
        }
        swipe_detached_ = false;
    }
    move(pointer, x, y);
    dirty = true;
    return track.swiping || !track.gap; // A tap between keys released no key.
}
bool App::key_flick_key(const Key& key, const std::set<int>& modifiers) {
    if (!settings_.key_flicks || !settings_.key_flicks_switch || emoji_open_ ||
        key.action_kind != ActionKind::Key || key.action == "Space" ||
        key.action.starts_with("Numpad") || key.action == "CapsLock" || key.action == "NumLock") {
        return false;
    }
    // Enter, Tab, Backspace and the arrows have no character: they keep
    // acting on press and repeating. Kana keys have theirs in the language,
    // also where the keymap below has none, as for ー and ろ.
    if (!kana_key(key) &&
        !LanguageMap::printable(keymap_->symbol(key, modifiers, keyboard_.caps(), keyboard_.num()))) {
        return false;
    }
    return japanese_key(key, false, modifiers) || cjk_key(key, false, modifiers) ||
           text_key(key, modifiers);
}
bool App::kana_key(const Key& key) const {
    const auto& language = profiles_.languages.at(settings_.active.language);
    return language.input_method == "japanese-kana" && japanese_typing() &&
           language.kana.contains(key.action);
}
bool App::key_flick_shifts(const Key& key) const {
    const auto& language = profiles_.languages.at(settings_.active.language);
    const auto differs = [&](const auto& base, const auto& shifted) {
        const auto a = base.find(key.action), b = shifted.find(key.action);
        return a != base.end() && b != shifted.end() && a->second != b->second;
    };
    // Kana and jamo keys flick through their own tables; the keys those
    // leave out, such as Korean digits and punctuation, as on any keyboard.
    if (kana_key(key)) {
        return differs(language.kana, language.kana_shift);
    }
    if (cjk_ && !cjk_->chinese() && !cjk_latin_ && language.composition_keys.contains(key.action)) {
        return differs(language.composition_keys, language.composition_shift); // ㅂ ㅃ
    }
    const std::set<int> shift{key_code("ShiftLeft")};
    const auto tap = keymap_->symbol(key, {}, false, keyboard_.num());
    const auto shifted = keymap_->symbol(key, shift, false, keyboard_.num());
    if (tap == shifted || !LanguageMap::printable(shifted)) {
        return false;
    }
    const auto letter = xkb_keysym_to_utf32(tap);
    if (g_unichar_isalpha(letter) && g_unichar_toupper(letter) == xkb_keysym_to_utf32(shifted)) {
        // Romaji and Pinyin compose lowercase letters only. A letter swipe
        // typing takes never gets here: swipes() has it first.
        return !(japanese() && flick_mode() != FlickMode::Latin) &&
               !(cjk_ && !cjk_latin_ && cjk_->chinese());
    }
    return true;
}
std::string App::key_flick_legend(const Key& key) const {
    const auto& language = profiles_.languages.at(settings_.active.language);
    const auto& shifted = kana_key(key) ? language.kana_shift
                          : cjk_ && !cjk_->chinese() && !cjk_latin_
                              ? language.composition_shift
                              : std::map<std::string, std::string>{};
    if (const auto found = shifted.find(key.action); found != shifted.end()) {
        return found->second;
    }
    if (cjk_latin_ && cjk_ && cjk_->chinese()) {
        return keymap_->keymap_legend(key, {key_code("ShiftLeft")}, false, keyboard_.num());
    }
    return keymap_->legend(key, {key_code("ShiftLeft")}, false, keyboard_.num());
}
bool App::key_flick_composes(const Key& key, const std::set<int>& modifiers) {
    return (japanese_key(key, false, modifiers) || cjk_key(key, false, modifiers)) &&
           !punctuation_key(key, modifiers);
}
bool App::key_flick_down(unsigned pointer, const Key& key, double x, double y, double now,
                         const std::set<int>& modifiers, bool after_swipe,
                         std::optional<std::string> candidate) {
    if ((!backend_ready_ && !local_text()) || keyboard_.pointer_pressed(pointer) || key_flick_) {
        return false;
    }
    // The composers and the editor are local; text for the target needs a
    // place in its queue, as when it types on press. Where only the tap or
    // only the pull would type (Zhuyin's ㄅ composes, pulled it is ，), the
    // release decides.
    const bool shifts = key_flick_shifts(key);
    const bool tap_composes = candidate.has_value() || key_flick_composes(key, modifiers);
    const bool pull_composes = !shifts || key_flick_composes(key, {key_code("ShiftLeft")});
    if (!tap_composes && !pull_composes && !local_text()) {
        refuse_without_target(now);
        if (!output_.admit(true, now)) {
            update_output_status();
            dirty = true;
            return false;
        }
    }
    KeyFlickTrack track;
    track.private_conversion = private_conversion_press();
    track.candidate = std::move(candidate);
    if (!track.candidate && tap_composes && cjk_ && !modifiers.contains(key_code("ShiftLeft")) &&
        !modifiers.contains(key_code("ShiftRight")) &&
        (cjk_->syllables() || (cjk_->phonetic_keys() && cjk_->choosing())) && key.action.size() == 6 &&
        key.action.starts_with("Digit") && key.action.back() >= '1' && key.action.back() <= '5') {
        const auto choices = cjk_->candidates();
        const auto slot = static_cast<size_t>(cjk_->selected() / 5 * 5 + key.action.back() - '1');
        track.candidate = slot < choices.size() ? choices[slot] : std::string{};
    }
    track.admit_on_release = tap_composes != pull_composes && !local_text();
    track.pointer = pointer;
    track.key = key.id;
    track.modifiers = modifiers;
    track.symbol = keymap_->symbol(key, modifiers, keyboard_.caps(), keyboard_.num());
    track.shifts = shifts;
    track.after_swipe = after_swipe;
    // A local press shows the key and owns the pointer; nothing is typed until release.
    if (!keyboard_.down(pointer, key, now, true, 0)) {
        return false;
    }
    const auto view = geometry();
    track.y = renderer.layout_point(view, x, y).second;
    // In the key's own heights, so a taller key, as on the flick page, takes
    // a longer pull; both are layout units. A laser past the case's foot
    // leaves the keyboard and cancels the press, so a pull that would end
    // there ends a little above it instead, as from the bottom letter row at
    // 2.0x; never shorter than Japanese flicks' distance.
    const auto bounds = panel_case_bounds(view);
    const double foot = renderer.layout_point(view, x, bounds.y + bounds.height).second;
    constexpr double foot_margin = 8;
    track.distance = std::max(flick_distance, std::min(key.bounds.height * settings_.key_flick_distance,
                                                       foot - foot_margin - track.y));
    key_flick_ = std::move(track);
    dirty = true;
    return true;
}
bool App::key_flick_move(double x, double y) {
    auto& track = *key_flick_;
    if (!track.shifts) {
        return false;
    }
    const double pull = std::clamp(
        (renderer.layout_point(geometry(), x, y).second - track.y) / track.distance, 0.0, 1.0);
    if (pull != track.pull) {
        track.pull = pull;
        dirty = true;
    }
    const bool flicked = pull >= 1;
    return flicked != std::exchange(track.flicked, flicked) && flicked;
}
void App::finish_key_flick() {
    auto track = std::move(*key_flick_);
    key_flick_.reset();
    keyboard_.up(track.pointer);
    dirty = true;
    type_key_flick(std::move(track));
}
template <class Tap>
bool App::defer_chinese_tap(Tap& tap, const Key& key, const std::set<int>& modifiers, bool selecting) {
    if (!cjk_) {
        return false;
    }
    // Recheck at release and replay. A new field policy or application
    // identity can start another lookup after the original press.
    observe_table_context();
    // A shift pull can become punctuation only at release. An unsealed
    // Zhuyin body needs the sound table for that implicit first tone.
    const bool punctuation = cjk_->zhuyin_table_pending() && chinese_punctuation(key, modifiers);
    if (!options_.background_chinese ||
        (!punctuation &&
         (!cjk_->ranking_pending() || (!selecting && edits_pending_reading(key, modifiers))))) {
        return false;
    }
    tap.private_conversion |= private_conversion_press();
    pending_tap_ = std::move(tap);
    chinese_wait_ = true;
    dirty = true;
    return true;
}
void App::type_key_flick(KeyFlickTrack track) {
    ConversionPrivacy privacy(replay_private_conversion_, track.private_conversion);
    const auto& keys = geometry().layout->keys;
    const auto key =
        std::find_if(keys.begin(), keys.end(), [&](const Key& k) { return k.id == track.key; });
    if (key == keys.end()) {
        return;
    }
    // A flick types the Shift character the key shows, whatever Shift or
    // Caps Lock do; a latched Shift went with the press, as for any key.
    const std::set<int> shift{key_code("ShiftLeft")};
    const auto& modifiers = track.flicked ? shift : track.modifiers;
    const bool bound_choice = !track.flicked && track.candidate.has_value();
    if (defer_chinese_tap(track, *key, modifiers, bound_choice)) {
        return;
    }
    if (!bound_choice && track.admit_on_release && !key_flick_composes(*key, modifiers)) {
        const auto now = monotonic_seconds();
        refuse_without_target(now);
        if (!output_.admit(true, now)) {
            update_output_status();
            return;
        }
    }
    try {
        // Resolve decimal punctuation before consuming the previous digit's
        // context, just as the ordinary press path does.
        const bool ime_local =
            !bound_choice && (japanese_key(*key, false, modifiers) || cjk_key(*key, false, modifiers));
        after_digit_ = false;
        if (bound_choice) {
            // A field policy change can close Zhuyin's chooser or reorder a
            // Pinyin page. Never reinterpret the press as a phonetic key or
            // commit a replacement that was not under the user's finger.
            if (!cjk_ || track.candidate->empty()) {
                return;
            }
            const auto choices = cjk_->candidates();
            const auto match = std::find(choices.begin(), choices.end(), *track.candidate);
            if (match == choices.end()) {
                return;
            }
            const int index = static_cast<int>(match - choices.begin());
            if (navigates_choice(key->action, cjk_->phonetic_keys())) {
                // Rebuild the chooser only for a command that originally
                // addressed it. A missing choice above leaves the text open.
                if (cjk_->phonetic_keys()) {
                    cjk_->set_choosing(true);
                }
                cjk_->cycle(index - cjk_->selected());
                cjk_key_for_context(*key, true, modifiers);
            } else {
                choose_cjk(index);
            }
        } else if (ime_local) {
            japanese_key(*key, true, modifiers);
            if (cjk_) {
                cjk_key_for_context(*key, true, modifiers);
            }
        } else {
            // An unfinished reading goes first, so the text keeps its order;
            // one that can't be typed keeps the key from overtaking it.
            if (local_text()) {
                if (!commit_composition()) {
                    return;
                }
            } else if (!composition_.empty() || (cjk_ && !cjk_->empty())) {
                commit_japanese();
                commit_cjk();
                if (!composition_.empty() || (cjk_ && !cjk_->empty())) {
                    return;
                }
                follow_up_.reset(); // the character follows the phrase
            }
            const auto symbol =
                track.flicked ? keymap_->symbol(*key, shift, false, keyboard_.num()) : track.symbol;
            const auto text = keymap_->compose(symbol);
            // The space goes on its own, as from a press: a character
            // Gamescope types through a temporary keymap stays one character.
            const bool spaced = space_after_swipe(track.after_swipe, text);
            if (spaced && !room_for_space(text)) {
                swipe_space_ = SwipeSpace::Swiped; // neither went: the next try takes the space
                return;
            }
            after_digit_ = text.size() == 1 && g_ascii_isdigit(text[0]);
            const auto typing_target = output_.focus();
            const WordOutput word_output(output_, begin_word_delivery(typing_target));
            if (preview_input() && !field_typing()) {
                status_.clear();
            } else if (!text.empty() && text_output_ == &output_) {
                // As a press types it, so text the field refuses waits for
                // Enter's retry; let go at once, it never repeats.
                if (spaced) {
                    output_.spaced_text(text, track.pointer, monotonic_seconds(), swipe_target_);
                } else {
                    output_.text_press(track.pointer, text, monotonic_seconds());
                }
                output_.release(track.pointer);
                update_output_status();
            } else if (!text.empty() &&
                       !(spaced ? text_output_->spaced_text(text, {}, monotonic_seconds(), swipe_target_)
                                : text_output_->commit_key_text(text))) {
                text_refused();
            }
            track_typed(spaced ? " " + text : text, typing_target);
            if (!text.empty() || !keymap_->composing()) {
                set_swipe_space(typed_space(text), typing_target);
            } else if (track.after_swipe) {
                swipe_space_ = SwipeSpace::Swiped; // a dead key: the next letter starts the word
            }
            if (keymap_->composing()) {
                status_ = tr("status.accent-pending");
            }
        }
    } catch (const std::exception& error) {
        status_ = tr(error);
    }
    if (dictation_open_) {
        editor_goal_x_.reset();
        follow_cursor();
    }
}
void App::finish_swipe_tap(SwipeTrack& track) {
    keyboard_.up(track.pointer);
    if (!track.gap) {
        type_swipe_tap(track);
    }
}
void App::type_swipe_tap(SwipeTap& track) {
    // A command or a handoff can also finish the tap without an up event.
    if (!local_text() && composition_focus_ && output_.focus() != *composition_focus_) {
        return;
    }
    ConversionPrivacy privacy(replay_private_conversion_, track.private_conversion);
    // A key the composer leaves to the keymap, as a Chinese Shift or Caps Lock
    // letter, types its character as it does without swipe, after the reading.
    bool composed = cjk_ && !cjk_latin_;
    if (composed) {
        // A Pinyin tap types into the composer, as it does without swipe.
        const auto& keys = profiles_.layouts.at(settings_.active.layout).keys;
        const auto key =
            std::find_if(keys.begin(), keys.end(), [&](const Key& k) { return k.id == track.key; });
        if (key != keys.end()) {
            if (defer_chinese_tap(track, *key, track.modifiers, false)) {
                return;
            }
            try {
                composed = cjk_key_for_context(*key, true, track.modifiers);
                if (!composed) {
                    commit_cjk();
                    composed = !cjk_->empty(); // Refused: the reading stays and the key isn't typed.
                }
            } catch (const std::exception& error) {
                status_ = tr(error); // As for presses: the composition is full.
                composed = true;
            }
        }
    }
    if (!composed) {
        // A letter tapped right after a swiped word starts the next word,
        // with Swipe auto-space; without it, it lengthens the swiped one.
        const auto text = keymap_->compose(track.symbol);
        // The space goes on its own: a letter Gamescope types through a
        // temporary keymap stays one character, as without the space.
        const bool spaced = space_after_swipe(swipe_space_ == SwipeSpace::Swiped, text);
        if (spaced && !room_for_space(text)) {
            // Neither goes; the swiped word's space stays for the next try.
        } else {
            const auto typing_target = output_.focus();
            const WordOutput word_output(output_, begin_word_delivery(typing_target));
            if (!text.empty() && !preview_output() &&
                !(spaced ? text_output_->spaced_text(text, {}, monotonic_seconds(), swipe_target_)
                         : text_output_->commit_key_text(text))) {
                // Nothing went: the keys typed nothing, and the swiped word's
                // space, if any, stays for what goes next.
                text_refused();
            } else {
                track_typed(spaced ? " " + text : text, typing_target);
                if (!text.empty() || !keymap_->composing()) {
                    set_swipe_space(typed_space(text), typing_target);
                }
            }
        }
    }
    if (dictation_open_) {
        editor_goal_x_.reset();
        follow_cursor();
    }
    dirty = true;
}
bool App::EditorOutput::fits(const std::string& text, std::size_t freed) const {
    const auto length = static_cast<std::size_t>(g_utf8_strlen(text.c_str(), -1));
    return length <= editor_.typing_room() + freed;
}
void App::text_refused() {
    if (field_typing()) {
        return; // a full label or name takes no more
    }
    if (dictation_open_) {
        dictation_message(tr(editor_full_notice), true);
    } else if (!refuse_without_target(monotonic_seconds())) {
        status_ = tr("status.text-not-sent");
    }
}
double App::finish_swipe_for_key(double now) {
    // A queued press keeps its original time for gesture recognition. Its
    // Backspace delay, however, starts only once the word can be deleted.
    if (replaying_input_) {
        finish_swipe(true);
        return monotonic_seconds();
    }
    if (!swipe_waiting_) {
        return now;
    }
    const auto start = monotonic_seconds();
    finish_swipe(true);
    return now + (monotonic_seconds() - start);
}
void App::finish_swipe(bool wait) {
    if (!swipe_waiting_ || !swipe_) {
        return;
    }
    const auto result = wait ? swipe_->wait_result() : swipe_->take_result();
    if (!result) {
        if (wait) {
            swipe_waiting_ = false;
        }
        return;
    }
    if (result->id != swipe_request_) {
        return; // A canceled request; the current one is still outstanding.
    }
    swipe_waiting_ = false;
    apply_swipe(*result);
}
void App::continue_pinyin_swipe(const char* word) {
    dirty = true;
    try {
        if (!cjk_->type_pinyin_swipe(word)) {
            chinese_wait_ = true;
            return;
        }
    } catch (const std::exception& error) {
        pinyin_swipe_pending_ = false;
        status_ = tr(error);
        return;
    }
    pinyin_swipe_pending_ = false;
    const SwipedOutput swiped(output_, swipe_decode_target_);
    send_finished_syllables();
    status_.clear();
    if (dictation_open_) {
        follow_cursor();
    }
}
void App::apply_swipe(const SwipeService::Result& result) {
    dirty = true;
    if (!result.error.empty()) {
        // The swipe service's reason, after a translated lead-in.
        status_ = tr("status.swipe-unavailable", {{"error", tr(result.error)}});
        return;
    }
    if (result.words.empty()) {
        status_ = tr("status.swipe-no-match");
        return;
    }
    if (!local_text() && hint_private()) {
        return; // The field turned password or PIN while it decoded: none of it goes (R451).
    }
    if (!local_text() && output_.focus() != swipe_decode_target_) {
        // Another window, or SteamOS Desktop window, took the keys while it
        // decoded: the word belongs to the one it was swiped for. Pinyin too: a
        // longer reading can send its finished syllables at once.
        status_ = tr("status.swipe-focus-moved");
        return;
    }
    if (cjk_ && !cjk_latin_) {
        // The decoded Pinyin joins the composition; its own candidate row then
        // offers the characters. Separators only matter after a syllable. A
        // word that does not fit is removed again, so it goes in whole or not at all.
        pinyin_swipe_pending_ = true;
        continue_pinyin_swipe(result.words.front().c_str());
        return;
    }
    if (std::exchange(swipe_detached_, false)) {
        // The laser left before the word was ready; the target's cursor may
        // have moved since, so the word is not typed at all.
        status_ = tr("status.swipe-detached");
        return;
    }
    swipe_candidates_.clear();
    const bool dotted_i = turkic_case(profiles_.languages.at(word_language()).locale);
    for (const auto& word : result.words) {
        std::string cased = word;
        if (swipe_caps_) {
            if (dotted_i) {
                // Keep GLib's full uppercase expansions, but choose the
                // dotted form from the typing language for every ASCII i.
                for (auto at = cased.find('i'); at != std::string::npos; at = cased.find('i', at + 2)) {
                    cased.replace(at, 1, "İ");
                }
            }
            auto* upper = g_utf8_strup(cased.c_str(), -1);
            cased = upper;
            g_free(upper);
        } else if (swipe_shifted_) {
            char first[8]{};
            const auto initial = g_utf8_get_char(word.c_str());
            // The typing language owns casing, independent of the interface or process locale.
            g_unichar_to_utf8(dotted_i && initial == 'i' ? U'İ' : g_unichar_toupper(initial), first);
            cased = first + std::string(g_utf8_next_char(word.c_str()));
        } else {
            cased = hint_case(cased, dotted_i);
        }
        // Case variants of one word (help/Help) are a single choice; keep the better one.
        auto* folded = g_utf8_casefold(cased.c_str(), -1);
        const bool duplicate = std::any_of(swipe_candidates_.begin(), swipe_candidates_.end(),
                                           [&](const std::string& other) {
                                               auto* other_folded = g_utf8_casefold(other.c_str(), -1);
                                               const bool same = g_strcmp0(folded, other_folded) == 0;
                                               g_free(other_folded);
                                               return same;
                                           });
        g_free(folded);
        if (!duplicate) {
            swipe_candidates_.push_back(std::move(cased));
        }
    }
    swipe_selected_ = 0;
    // The editor shows what the word follows, so the space need not be a guess.
    // A selection goes, so the word follows what comes before it.
    const auto start = editor_.selection().first;
    // In a shortcut editor field, after a character other than a space.
    const bool spaced =
        field_typing()    ? field_->cursor > 0 && !g_ascii_isspace(field_->text[field_->cursor - 1])
        : dictation_open_ ? start > 0 && !g_ascii_isspace(editor_.text()[start - 1])
                          : (swipe_space_ == SwipeSpace::Swiped ||
                             (swipe_space_ == SwipeSpace::Typed && settings_.swipe_auto_space)) &&
                                swiped_here() && !hint_no_autospace();
    const auto text = (spaced ? " " : "") + swipe_candidates_.front();
    if (!preview_output() && !local_text() && !output_.admit(true)) {
        text_refused();
        swipe_candidates_.clear();
        return;
    }
    // Admission may have drained the preceding entry and changed focus.
    if (!local_text() && output_.focus() != swipe_decode_target_) {
        status_ = tr("status.swipe-focus-moved");
        swipe_candidates_.clear();
        return;
    }
    const auto failures = output_.failures();
    const SwipedOutput swiped(output_, swipe_decode_target_);
    const WordOutput word_output(output_, begin_word_delivery(swipe_decode_target_));
    if (!preview_output() && !text_output_->commit_swipe_text(text, spaced)) {
        text_refused();
        swipe_candidates_.clear();
        return;
    }
    status_.clear();
    if (dictation_open_) {
        editor_goal_x_.reset();
        follow_cursor();
    }
    swipe_committed_ = swipe_candidates_.front();
    swipe_failures_ = failures;
    // The word's window, for its alternatives and deletion, whatever its
    // space (R455). Fields that take no automatic space, as a terminal,
    // keep none for the next word, so nothing keeps the laser watched for it
    // (R446).
    swipe_target_ = swipe_decode_target_;
    swipe_repeat_order_ = output_.repeats_queued();
    swipe_space_ = local_text() || !hint_no_autospace() ? SwipeSpace::Swiped : SwipeSpace::None;
    // The swiped word is typed text too: letters tapped after it lengthen
    // it, and its space ends the word before it.
    track_typed(text, swipe_decode_target_);
    if (hint_no_suggestions()) {
        swipe_candidates_.clear(); // a terminal or password field gets no alternatives
    }
}
void App::forget_failed_swipe() {
    // The alternatives replace the word this keyboard believes it typed. Once
    // any delivery since then failed or timed out, that word may not be in
    // the target, and replacing by its length could delete text before it.
    if (!swipe_candidates_.empty() && output_.failures() != swipe_failures_) {
        discard_swipe();
        status_ = tr("status.swipe-alternatives-removed");
        swipe_notice_ = true;
        dirty = true;
    }
}
void App::choose_swipe(int index) {
    // Settle earlier deliveries before trusting the typed word: admission can
    // discover that one failed, and it then clears the failure for new input.
    const bool admitted = preview_input() || local_text() || output_.admit(true);
    forget_failed_swipe();
    if (!swiped_here() || hint_private()) {
        // Another window has the keys, the word isn't before its cursor, or
        // the field takes no swipes now, as a password field.
        discard_swipe();
        return;
    }
    if (index < 0 || index >= static_cast<int>(swipe_candidates_.size()) || index == swipe_selected_) {
        return;
    }
    // A copy: refusing below clears the alternatives.
    const std::string word = swipe_candidates_[static_cast<std::size_t>(index)];
    if (!local_text() && !one_backspace_each(swipe_committed_)) {
        // Receivers disagree on combining marks: a code-point count can erase
        // text before the word. Keep it intact rather than guess a replacement.
        discard_swipe();
        return;
    }
    if (!preview_output()) {
        if (!admitted) {
            update_output_status(); // Busy or full; the alternatives stay valid.
            return;
        }
        auto refuse = [&] {
            text_refused();
            discard_swipe();
        };
        // Replace exactly the characters this keyboard just sent.
        const auto count = static_cast<std::size_t>(g_utf8_strlen(swipe_committed_.c_str(), -1));
        const auto failures = output_.failures();
        const SwipedOutput swiped(output_, swipe_target_);
        const WordOutput word_output(output_, begin_word_delivery(swipe_target_));
        if (text_output_->replaces_text()) {
            // Gamescope types text through a temporary keymap. Separate libei
            // Backspace keys could interleave with it and type wrong characters,
            // so deletion travels in the same ordered text request.
            if (!text_output_->replace_text(count, word)) {
                refuse();
                return;
            }
            swap_swiped(word);
            swipe_selected_ = index;
            dirty = true;
            forget_failed_swipe(); // A synchronous rejection already counts.
            if (dictation_open_) {
                follow_cursor();
            }
            return;
        }
        // Steam fields acknowledge each Backspace before the text. Each is one
        // queue entry; refuse rather than leave a partial deletion.
        if (!output_.can_queue(count + 1)) {
            show_passing_status(tr("status.wait-for-typing"));
            return;
        }
        // One sequence: separate presses would each be admitted on their own,
        // and one that found an earlier failure would clear it and still go out.
        const bool queued = text_output_->taps_then_text(KEY_BACKSPACE, count, word);
        if (!queued || output_.failures() != failures) {
            refuse();
            return;
        }
    }
    swap_swiped(word);
    swipe_selected_ = index;
    dirty = true;
}
void App::swap_swiped(const std::string& word) {
    retire_word_presses(ControlKind::SwipeCandidate);
    // Nothing else was typed since, or the alternatives would be gone.
    if (typed_text_.ends_with(swipe_committed_)) {
        typed_text_.replace(typed_text_.size() - swipe_committed_.size(), swipe_committed_.size(), word);
    }
    swipe_committed_ = word;
    update_typing_suggestions();
}
void App::discard_swipe() {
    if (!swipe_candidates_.empty()) {
        retire_word_presses(ControlKind::SwipeCandidate);
        dirty = true;
    }
    swipe_candidates_.clear();
    swipe_committed_.clear();
}
void App::set_swipe_space(SwipeSpace space, OutputFocus target) {
    swipe_space_ = space;
    if (space != SwipeSpace::None) {
        swipe_target_ = target; // Spacing belongs to the destination that received the preceding key.
        swipe_repeat_order_ = output_.repeats_queued();
    }
}
void App::retire_swipe_on_repeat() {
    // A repeat waiting ahead of the word can be acknowledged after decode.
    // Only one ordered after the word can have moved the cursor past it.
    if (!local_text() && (!swipe_candidates_.empty() || swipe_space_ != SwipeSpace::None) &&
        output_.last_repeat_sent() > swipe_repeat_order_) {
        forget_swiped_word();
    }
    if (!local_text() && !typed_text_.empty() && output_.last_repeat_sent() > typed_repeat_order_) {
        // A continuation can have dismissed the alternatives already. The
        // learning buffer still needs its own order relative to repeats.
        lose_word();
    }
}
void App::forget_swiped_word() {
    discard_swipe();
    swipe_space_ = SwipeSpace::None;
}
bool App::room_for_space(const std::string& text) {
    if (field_typing()) {
        // A shortcut editor field's label: whole, or not at all.
        auto next = field_->text;
        next.insert(std::min(field_->cursor, next.size()), " " + text);
        return fits_label(next);
    }
    if (text_output_ == &editor_output_) {
        if (editor_output_.fits(" " + text, 0)) {
            return true;
        }
        text_refused(); // the editor is full
        return false;
    }
    if (preview_input() || text_output_ != &output_ || output_.can_queue(2)) {
        return true;
    }
    show_passing_status(tr("output.queue-full"));
    return false;
}
App::SwipeSpace App::leave_swiped_word(const Key& key) {
    const auto before = swipe_space_;
    // A latching Shift or Caps Lock sends nothing, so the swiped word, its
    // alternatives and the space before the next word all stay valid.
    if (key.action_kind != ActionKind::Key ||
        !((key.sticky && is_modifier(key_code(key.action))) || key.action == "CapsLock")) {
        discard_swipe();
        swipe_space_ = SwipeSpace::None;
    }
    return before;
}
bool App::space_after_swipe(bool after_swipe, const std::string& text) const {
    // Fields for addresses and terminals take no automatic space; the local
    // editors are text.
    if (!after_swipe || !settings_.swipe_auto_space || text.empty() || !swiped_here() ||
        (!local_text() && hint_no_autospace())) {
        return false;
    }
    const auto first = g_utf8_get_char(text.c_str());
    const auto type = g_unichar_type(first);
    return g_unichar_isalnum(first) || type == G_UNICODE_OPEN_PUNCTUATION ||
           type == G_UNICODE_INITIAL_PUNCTUATION || type == G_UNICODE_CURRENCY_SYMBOL ||
           std::u32string_view(U"¿¡&@#").find(first) != std::u32string_view::npos;
}
App::SwipeSpace App::typed_space(const std::string& text) const {
    // Only while a swiped word could follow with its space: otherwise the
    // state would keep the laser watched for nothing (holds_typing_state).
    // Nor in fields that take no automatic space, as a terminal.
    return settings_.swipe_auto_space && swipe_enabled() && (local_text() || !hint_no_autospace())
               ? space_after(text)
               : SwipeSpace::None;
}
App::SwipeSpace App::space_after(const std::string& text) {
    if (text.empty()) {
        return SwipeSpace::None;
    }
    const auto last = g_utf8_get_char(g_utf8_find_prev_char(text.c_str(), text.c_str() + text.size()));
    const auto type = g_unichar_type(last);
    // Arabic writes its own comma, semicolon and question mark.
    const bool ends = g_unichar_isalnum(last) || type == G_UNICODE_CLOSE_PUNCTUATION ||
                      type == G_UNICODE_FINAL_PUNCTUATION ||
                      std::u32string_view(U".,;:!?%…،؛؟").find(last) != std::u32string_view::npos;
    return ends ? SwipeSpace::Typed : SwipeSpace::None;
}
std::optional<bool> App::delete_swiped_word(unsigned pointer, const Key& key, double now) {
    // Only straight after the word: its alternatives go as soon as anything
    // else is typed, the cursor may have moved, or a delivery failed. Ctrl
    // or Alt with Backspace is the target's own word deletion.
    const auto modifiers = keyboard_.modifiers();
    if (!settings_.swipe_backspace_word || key.action_kind != ActionKind::Key ||
        key.action != "Backspace" || swipe_candidates_.empty() || swipe_committed_.empty() ||
        !swiped_here() || hint_private() || keyboard_.pointer_pressed(pointer) ||
        // Without a target, Backspace says so as usual.
        (!local_text() && (!backend_ready_ || target_missing())) ||
        std::any_of(modifiers.begin(), modifiers.end(), [](int held) {
            return held != key_code("ShiftLeft") && held != key_code("ShiftRight");
        })) {
        return std::nullopt;
    }
    // Settle earlier deliveries first, as choose_swipe does: one that failed
    // may have left the word out, and then Backspace takes one character.
    const bool admitted = preview_input() || local_text() || output_.admit(true, now);
    forget_failed_swipe();
    if (!swiped_here()) {
        // The press began as a word deletion in the old window. Its ordinary
        // single-key fallback would be just as misplaced in the new one.
        forget_swiped_word();
        return false;
    }
    if (swipe_candidates_.empty()) {
        return std::nullopt;
    }
    if (!local_text() && !one_backspace_each(swipe_committed_)) {
        discard_swipe();
        return std::nullopt; // The user's ordinary Backspace deletes one unit in their field.
    }
    const auto count = static_cast<std::size_t>(g_utf8_strlen(swipe_committed_.c_str(), -1));
    const bool to_target = !preview_output() && text_output_ == &output_;
    if (to_target && count > OutputController::capacity) {
        return std::nullopt; // Its taps could never fit the queue at once: one character goes.
    }
    if (!admitted || (to_target && !output_.can_queue(count))) {
        // Busy or full: nothing goes, and the word and its alternatives stay.
        if (admitted) {
            show_passing_status(tr("output.queue-full"));
        }
        update_output_status();
        return false;
    }
    // The initial press is local. Arm repetition only after a successful edit.
    if (!keyboard_.down(pointer, key, now, true, 0)) {
        return false;
    }
    if (!preview_output()) {
        // The target takes Backspace taps, as from the key itself; the local
        // editors delete in one edit. One sequence, so it goes whole or not at all.
        const auto failures = output_.failures();
        const SwipedOutput swiped(output_, swipe_target_);
        const WordOutput word_output(output_, begin_word_delivery(swipe_target_));
        const bool deleted = text_output_ != &output_ && text_output_->replaces_text()
                                 ? text_output_->replace_text(count, {})
                                 : text_output_->taps_then_text(KEY_BACKSPACE, count, {});
        if (!deleted || output_.failures() != failures) {
            text_refused();
            discard_swipe();
            update_output_status();
            return true;
        }
    }
    // What the keys typed loses the word; the space before it stays, so the
    // next swiped word needs none.
    if (typed_text_.ends_with(swipe_committed_)) {
        typed_text_.erase(typed_text_.size() - swipe_committed_.size());
        pending_word_.reset();
        update_typing_suggestions();
    } else {
        lose_word();
    }
    discard_swipe();
    swipe_space_ = typed_space(typed_text_); // the deletion stayed in the word's window
    status_.clear();
    if (dictation_open_) {
        stop_local_repeat(editor_repeat_);
        editor_repeat_ = EditorRepeat{pointer, EditorCommand::Backspace, {}, now + .5};
        editor_goal_x_.reset();
        follow_cursor();
    } else if (to_target || field_typing()) {
        stop_local_repeat(reading_repeat_);
        reading_repeat_ =
            ReadingRepeat{pointer,
                          key,
                          modifiers,
                          now + .5,
                          true,
                          SwipeDeletion{swipe_target_, output_.failures(), output_.cancels(),
                                        output_.queued(), to_target && output_.text_pending()}};
    }
    update_output_status();
    dirty = true;
    return true;
}
bool App::replacement_ready() const {
    // Readiness follows the connections, not the profile. A profile that cannot
    // type into the request keeps the panel open with a notice; handing the
    // request back to Steam's keyboard would look like a crash.
    const bool supported =
        options_.input == (pc_desktop() ? InputBackend::DesktopPortal : InputBackend::Ei);
    return options_.mode == Mode::Vr && supported && options_.start_enabled && backend_ready_ &&
           text_transport_ready_;
}
const char* App::replacement_block() const {
    if (!backend_ready_) {
        return "input connection unavailable";
    }
    if (!text_transport_ready_) {
        return "text delivery unavailable";
    }
    return "launch options";
}
bool App::external_jis() const {
    const auto& language = profiles_.languages.at(settings_.active.language);
    return language.input_method == "xkb" && language.keymap == "jp";
}
void App::quit_keyboard() {
    set_interaction_active(false);
    quit_ = true;
}
void App::use_steam_keyboard() {
    cancel();
    native_fallback_ = true;
}
bool App::take_native_fallback() {
    return std::exchange(native_fallback_, false);
}
void App::close_panel() {
    close_emoji();
    set_interaction_active(false);
    if (resident_replacement()) {
        desktop_settings_ = false;
        settings_open_ = false;
        address_.reset();
        confirm_ = Confirm::None;
        languages_.reset();
        themes_.reset();
        dismiss_requested_ = true;
        host_.user_hide = hosted(); // the shell decides whether it shows again
    } else {
        quit_ = true;
    }
}
void App::close_with_x() {
    if (direct_) {
        stop_direct({});
    }
    if (dictation_open_) {
        discard_dictation(); // X discards everything, without asking.
    }
    close_panel();
}
void App::set_passthrough(bool on) {
    const bool was = passthrough();
    passthrough_ = on;
    transfer_passthrough_ = false;
    // The toolbar's state survives a restart, however it was turned on.
    if (settings_.passthrough != on && !hosted()) {
        settings_.passthrough = on;
        save();
    }
    if (!on) {
        dictation_passthrough_ = false;
    }
    if (passthrough() == was) {
        return;
    }
    release_input(false);
    status_.clear();
    dirty = true;
}
bool App::dictation_holds_panel() const {
    return (dictation_open_ &&
            (capturing_ || phrases_pending() || sending_ || send_wait_since_ || !editor_.empty())) ||
           (direct_focus_pause_ && direct_active() && direct_request_);
}
void App::set_field_needed(bool needed) {
    if (needed != field_needed_) {
        if (needed) {
            pause_direct_for_target();
        }
        set_notice_flag(field_needed_, needed);
        dirty = true;
        // Gate output now, before this frame's pointer events, not at the next tick.
        refresh_typing();
    }
}
bool App::refuse_without_target(double now) {
    if (!target_missing()) {
        return false;
    }
    focus_shake_since_ = now;
    // The shake is the answer where its button shows; without it, say what to do.
    status_ = !focus_mode_button() && dashboard_focus_ ? tr(dashboard_keys_status) : "";
    dirty = true;
    return true;
}
void App::set_dashboard_focus(bool focused, bool known) {
    dashboard_focus_known_ = known;
    if (focused != dashboard_focus_) {
        if (focused && !direct_blocked_ && !output_.retry_available()) {
            pause_direct_for_target();
        }
        set_notice_flag(dashboard_focus_, focused);
        if (!focused && status_is(dashboard_keys_status)) {
            status_.clear(); // The click it asked for happened.
        }
        dirty = true;
        refresh_typing();
    }
}
void App::panel_hidden() {
    if (direct_active()) {
        // A field handoff can hide the panel until a suitable target returns.
        if (!direct_focus_pause_) {
            stop_direct({});
        }
        return;
    }
    // Phrases already spoken are still recognized and inserted.
    pause_capture();
}
void App::stop_listening(std::string_view key) {
    if (!capturing_) {
        return;
    }
    if (direct_active()) {
        stop_direct(key);
        return;
    }
    std::cout << "Dictation stopped: " << key << '\n' << std::flush; // the message's key
    pause_capture();
    dictation_message(tr(key), false);
}
namespace {
// Shown for a few seconds when the dashboard closes during dictation, so the
// keyboard staying in view has an explanation.
constexpr const char* passthrough_message = "dictation.stayed-open"; // a key, compared as shown
constexpr double passthrough_message_seconds = 5;
} // namespace

bool App::dashboard_visibility(bool visible) {
    if (visible && passthrough_message_since_) {
        end_passthrough_message(); // Back in the dashboard, nothing needs explaining.
    }
    // Listening in the editor, or Type as I speak until its phrases are typed.
    const bool keep = dictation_open_ ? capturing_ : direct_active();
    if (visible || !keep || !interaction_active_ || passthrough()) {
        return false;
    }
    // The VR loop switches to the passthrough pointer and releases presses.
    dictation_passthrough_ = true;
    if (settings_open_) {
        status_ = tr(passthrough_message); // Settings covers the editor's band.
        dirty = true;
    } else {
        dictation_message(tr(passthrough_message), false);
    }
    passthrough_message_since_ = -1; // Timed from the next tick.
    return true;
}
void App::tick_passthrough_message(double now) {
    if (!passthrough_message_since_) {
        return;
    }
    if (*passthrough_message_since_ < 0) {
        passthrough_message_since_ = now;
    }
    if (const auto message = tr(passthrough_message); status_ != message && notice_ != message) {
        passthrough_message_since_.reset(); // A newer message took its place and stays.
    } else if (!dictation_passthrough_ ||
               now - *passthrough_message_since_ >= passthrough_message_seconds) {
        end_passthrough_message();
    }
}
void App::end_passthrough_message() {
    passthrough_message_since_.reset();
    const auto shown = tr(passthrough_message);
    if (status_ == shown) {
        status_.clear();
        dirty = true;
    }
    if (notice_ == shown) {
        dictation_message({}, false);
    }
}
bool App::take_dismissal() {
    return std::exchange(dismiss_requested_, false);
}
bool App::take_recenter() {
    const bool result = recenter_;
    recenter_ = false;
    return result;
}
std::optional<ScrollRoom> App::scroll_room(unsigned pointer) const {
    const auto position = pointer_positions_.find(pointer);
    if (!interaction_active_ || dragging_ || position == pointer_positions_.end()) {
        return {};
    }
    const auto [x, y] = position->second;
    if (editor_screen()) {
        return editor_scroll_room(x, y);
    }
    if (settings_open_ && languages_) {
        return address_ || confirm_ != Confirm::None ? std::nullopt : languages_scroll_room(x, y);
    }
    if (settings_open_ && themes_) {
        return address_ || confirm_ != Confirm::None ? std::nullopt : themes_scroll_room(x, y);
    }
    if (settings_open_) {
        // Settings rarely overflows; its ends are not worth tracking.
        return settings_ui_.scrolls_at(x, y) ? std::optional{ScrollRoom{true, true}} : std::nullopt;
    }
    if (const auto room = bar_scroll_room(x, y)) {
        return room;
    }
    if (candidates_.contains(x, y)) {
        return candidates_.scroll_room(x, y);
    }
    if (dictation_open_) {
        // Asked every frame for each pointer: build the view and the limit once.
        const auto v = geometry();
        if (v.dictation && v.dictation->bounds.contains(x, y)) {
            const double limit = std::max(0.0, editor_content_height(v) - editor_text_area(v).height);
            if (limit > 0) {
                return ScrollRoom{editor_scroll_ > 0, editor_scroll_ < limit};
            }
        }
        return {};
    }
    return emoji_open_ ? emoji_.scroll_room(x, y) : std::nullopt;
}
double App::editor_scroll_limit() const {
    const auto v = geometry();
    if (!v.dictation) {
        return 0;
    }
    return std::max(0.0, editor_content_height(v) - editor_text_area(v).height);
}
double App::editor_line_height() const {
    const auto v = geometry();
    return v.dictation ? editor_caret(v, 0).height : 25;
}
bool App::emoji_available() const {
    if (!emoji_font_ || hint_private()) {
        return false; // No color emoji font: nothing would draw; or a password.
    }
    // Previews show the picker without typing; the uinput backend and
    // external JIS send only physical keys, which cannot carry an emoji.
    return preview_input() || (unicode_mode() && text_ready_ && backend_ready_);
}
bool App::emoji_key(const std::string& id) const {
    const auto& keys = emoji_open_ ? emoji_layout_.layout.keys : shown_layout().keys;
    return std::any_of(keys.begin(), keys.end(), [&](const Key& key) {
        return key.id == id && key.action_kind == ActionKind::Emoji;
    });
}
void App::open_emoji() {
    // A reading ↶ is bringing back would be given up with the input.
    if (emoji_open_ || settings_open_ || !emoji_available() || reopening_ || chinese_input_pending()) {
        return;
    }
    // A swiped word or composition still in progress goes to the target
    // first; if it can't, the picker stays closed rather than losing it.
    finish_swipe(true);
    finish_held_taps(std::nullopt, false); // a held kana joins the reading
    // Finishing the other hand's letter can itself start a lookup. Opening
    // the picker would force a commit and discard any queued selection.
    if (chinese_input_pending()) {
        return;
    }
    try {
        commit_japanese();
        commit_cjk();
    } catch (const std::exception& error) {
        status_ = tr(error);
    }
    dirty = true;
    if (!composition_.empty() || (cjk_ && !cjk_->empty())) {
        return;
    }
    // Release every held key and latched modifier, and cancel a pending accent.
    release_input();
    const auto main = geometry();
    emoji_width_ = visible_layout_width(main);
    // Over the Japanese band it opens in the same case, at the same scale,
    // taking the band's room for its grid; the keys it keeps stay on their
    // pixels (R374).
    emoji_layout_ =
        emoji_layout(*main.layout, emoji_width_, main.layout->height + band_toolbar_room(main));
    ++layouts_rebuilt_;
    emoji_open_ = true;
    const auto picker = geometry();
    emoji_.set_geometry(panel_rect(picker, emoji_layout_.tabs), panel_rect(picker, emoji_layout_.grid));
    emoji_.reset();
    if (!emoji_glyphs_) {
        emoji_glyphs_ = std::make_unique<EmojiGlyphs>();
    }
    if (!emoji_checked_) {
        std::vector<std::string> texts;
        for (const auto& entry : bundled_emoji().entries) {
            texts.push_back(entry.base);
            if (entry.toned()) {
                texts.insert(texts.end(), entry.tones.begin(), entry.tones.end());
            }
        }
        emoji_glyphs_->check(std::move(texts));
    }
    update_emoji_content();
    status_.clear();
}
void App::close_emoji() {
    if (!emoji_open_) {
        return;
    }
    emoji_open_ = false;
    release_input(); // Space, Backspace and the arrows may be held.
    save_emoji();
    // Stop drawing for a closed picker and free its images, up to 8 MB, all
    // but Recent's and Favorites': they open first, and are a few hundred KB
    // at most. The rest is drawn again in milliseconds. The worker and its
    // fonts stay: destroying Pango font maps leaks fontconfig data each time.
    if (emoji_glyphs_) {
        emoji_glyphs_->release(emoji_.recent_and_favorites());
    }
    emoji_requested_ = {};
    dirty = true;
}
void App::update_emoji_content() {
    std::array<std::vector<const EmojiEntry*>, emoji_group_count> sections;
    if (emoji_checked_) {
        for (const auto& entry : emoji_catalog_.entries) {
            sections[static_cast<std::size_t>(entry.group)].push_back(&entry);
        }
        for (const auto& base : emoji_preferences_.recent) {
            if (sections[0].size() >= emoji_.recent_capacity()) {
                break;
            }
            if (const auto* entry = emoji_catalog_.find(base)) {
                sections[0].push_back(entry);
            }
        }
        for (const auto& base : emoji_preferences_.favorites) {
            if (const auto* entry = emoji_catalog_.find(base)) {
                sections[1].push_back(entry);
            }
        }
    }
    const std::size_t hidden = emoji_preferences_.favorites.size() - sections[1].size();
    emoji_.set_favorite_capacity(EmojiPreferences::max_favorites -
                                 std::min(hidden, EmojiPreferences::max_favorites));
    emoji_.set_content(std::move(sections), emoji_preferences_.tone, !emoji_checked_);
    ++emoji_content_;
    dirty = true;
}
void App::update_emoji(double now) {
    if (emoji_glyphs_) {
        if (!emoji_checked_ && emoji_glyphs_->checked()) {
            emoji_checked_ = true;
            // Keep what the font draws; a toned emoji missing any tone takes none.
            for (const auto& entry : bundled_emoji().entries) {
                if (!emoji_glyphs_->renders(entry.base)) {
                    continue;
                }
                auto& kept = emoji_catalog_.entries.emplace_back(entry);
                if (kept.toned() &&
                    !std::all_of(kept.tones.begin(), kept.tones.end(),
                                 [&](const auto& tone) { return emoji_glyphs_->renders(tone); })) {
                    kept.tones = {};
                }
            }
            emoji_font_ = !emoji_catalog_.entries.empty();
            if (!emoji_font_) {
                status_ = tr("status.emoji-font-missing");
            }
            if (emoji_open_) {
                update_emoji_content();
            }
            dirty = true;
        }
        if (emoji_glyphs_->take_ready()) {
            dirty = true;
        }
    }
    if (!emoji_open_) {
        return;
    }
    if (!emoji_available()) {
        close_emoji(); // Text delivery was lost; the status line says why.
        return;
    }
    dirty |= emoji_.tick(now).redraw;
    // Ask for images when what they show changed, or once the view has moved
    // eight columns: each request draws about three screens around the view.
    const auto wanted = std::tuple{emoji_.glyph_size(), emoji_content_, emoji_preferences_.tone,
                                   emoji_.popup_open(), emoji_.lifted()};
    if (emoji_checked_ &&
        (wanted != emoji_requested_ || std::abs(emoji_.first_column() - emoji_requested_column_) >= 8)) {
        emoji_requested_ = wanted;
        emoji_requested_column_ = emoji_.first_column();
        emoji_glyphs_->request(emoji_.glyph_size(),
                               emoji_.glyph_order(EmojiGlyphs::capacity(emoji_.glyph_size())));
    }
}
void App::apply_emoji_event(const EmojiPicker::Event& event) {
    dirty |= event.redraw;
    if (event.clear) {
        emoji_preferences_.recent.clear();
        update_emoji_content();
        save_emoji();
    }
    if (event.favorites) {
        // The picker knows only the emoji this font draws; keep the others,
        // after it, for a font that may draw them again.
        auto favorites = *event.favorites;
        for (const auto& base : emoji_preferences_.favorites) {
            if (!emoji_catalog_.find(base) &&
                std::find(favorites.begin(), favorites.end(), base) == favorites.end()) {
                favorites.push_back(base);
            }
        }
        favorites.resize(std::min(favorites.size(), EmojiPreferences::max_favorites));
        if (favorites != emoji_preferences_.favorites) {
            emoji_preferences_.favorites = std::move(favorites);
            update_emoji_content();
            // Drops are rare and deliberate: save at once, with Recent, so
            // a headset that powers off with the picker open keeps them.
            save_emoji();
        }
    }
    const bool typed = !event.type.empty() && type_emoji(event.type);
    if (event.tone) {
        // A chosen tone sticks only once its emoji was sent; the picker shows
        // it already, so put the old one back otherwise.
        if (typed) {
            emoji_preferences_.tone = *event.tone;
        }
        emoji_.set_tone(emoji_preferences_.tone);
    }
    if (typed) {
        // Recent shows it at once; choosing from Recent itself keeps its order,
        // so nothing moves under the laser there.
        if (!event.recent) {
            remember_emoji(emoji_preferences_, event.typed->base);
            update_emoji_content();
        }
        if (settings_.emoji_close_on_select) {
            close_emoji();
        }
    }
}
bool App::type_emoji(const std::string& text) {
    stop_shortcut_run("an emoji was typed"); // An emoji stops a button's run, as a key does (R324).
    if (preview_input()) {
        return true; // The preview cannot type; it still remembers the emoji.
    }
    // One commit for the whole sequence, so a family or flag arrives whole.
    lose_word(); // An emoji ends the word, unlearned.
    if (!backend_ready_ || !output_.admit(true) || !text_output_->commit_text(text)) {
        update_output_status();
        dirty = true;
        return false;
    }
    after_digit_ = false; // 3, an emoji, then . is 。 (R161).
    status_.clear();
    return true;
}
void App::save_emoji() {
    if (emoji_preferences_ == emoji_saved_) {
        return;
    }
    try {
        save_emoji_preferences(options_.config_dir / "emoji.json", emoji_preferences_);
        emoji_saved_ = emoji_preferences_;
    } catch (const std::exception& error) {
        status_ = tr("status.recent-emoji-not-saved", {{"error", tr(error)}});
    }
}

bool App::dictation_available(bool keep_editor) const {
    if (options_.mode == Mode::RenderDictation) {
        return true; // image exports show the mode whatever the settings
    }
    const auto& language = profiles_.languages.at(settings_.active.language);
    if (language.dictation_language.empty() || hint_private()) {
        return false; // no dictation into a password or PIN
    }
    // The mic cannot pause a recording while it displays transfer progress.
    // Keep the current editor and previously captured phrases on either route.
    if (download_ && !keep_editor) {
        return false;
    }
    if (settings_.dictation == "device") {
        return model_ready(settings_.dictation_device_model);
    }
    if (settings_.dictation != "server") {
        return false;
    }
    // Losing the server address on Reload blocks new audio, not replies
    // for phrases that were already recorded.
    return keep_editor || !settings_.dictation_server.empty();
}

void App::open_dictation() {
    // A reading ↶ is bringing back would be given up with the input.
    if (dictation_open_ || settings_open_ || !dictation_available() || reopening_) {
        return;
    }
    // A reading in progress goes to the target first, as before any other
    // key, with a kana still held; one that cannot stays, and the mode does
    // not open.
    finish_held_taps(std::nullopt, false);
    if (!commit_composition()) {
        return;
    }
    stop_shortcut_run("dictation mode opened"); // The bar hides in dictation mode.
    close_emoji();
    // A Type as I speak session still recognizing, from before the switch was
    // turned off, ends here: speech in the editor waits for Send, so none of
    // it may take that session's way straight into the application.
    if (direct_) {
        stop_direct({});
    }
    // A swiped word still being decoded goes to the target first, as before
    // any other key; the editor starts from a keyboard with nothing held.
    finish_swipe(true);
    discard_swipe();
    swipe_space_ = SwipeSpace::None;
    release_input();
    after_digit_ = false; // The editor is another field (R161).
    dictation_open_ = true;
    dictation_layout_for_.reset();
    refresh_dictation_layout();
    text_output_ = &editor_output_;
    editor_goal_x_.reset();
    follow_cursor();
    status_.clear();
    dirty = true;
}

void App::close_dictation() {
    if (sending_) {
        stop_send(sending_->in_flight); // A final acknowledgement can already close the editor.
    }
    if (!dictation_open_) {
        return;
    }
    if (capturing_ || phrases_pending()) {
        cancel_capture();
    }
    send_wait_since_.reset();
    reveal_.reset();
    // Dictation's passthrough ends with the mode; with the dashboard closed
    // the panel then hides, unless the user's own toggle is on.
    dictation_passthrough_ = false;
    confirm_discard_ = false;
    notice_.clear();
    notice_error_ = false;
    // Held editor keys must not turn into presses on the keyboard's keys, and
    // a held tap types into the editor, not the app. The text stays in memory
    // until the mode opens again.
    release_input();
    after_digit_ = false; // Back to the app, another field (R161).
    dictation_open_ = false;
    text_output_ = options_.text_output ? options_.text_output : &output_;
    lose_word(); // What was typed went to the editor.
    dirty = true;
}

void App::show_dictation() {
    open_dictation();
    editor_.clear();
    editor_.type(
        "Dictation turns speech into text. You speak, check the text here, and send it to the "
        "focused application in one go.\nA second paragraph shows a line break. Longer text wraps "
        "at the edge and scrolls inside the editor, and the counter shows its length. Phrases join "
        "with a space where one is needed, and the thumbstick or Page Up and Page Down scroll back "
        "through what was said.\nA third paragraph makes the text taller than the editor, so the "
        "scroll indicator appears at its right edge.");
    editor_.set_cursor(editor_.text().find(" in one go"));
    // Composer profiles also show a reading with its candidates.
    if (japanese()) {
        for (const char c : std::string("nihongo")) {
            composition_.roman(c);
        }
        try {
            convert_japanese();
        } catch (const std::exception&) {
            // Without Anthy the reading stays unconverted.
        }
    } else if (cjk_ && cjk_->chinese()) {
        for (const char c : std::string("nihao")) {
            cjk_->type(c);
        }
    }
    follow_cursor();
}

void App::refresh_dictation_layout() {
    const bool hidden = numpad_hidden();
    // English mode's page has a dictation mode of its own.
    if (dictation_layout_for_ && dictation_layout_for_->layout == shown_layout().id &&
        dictation_layout_for_->theme == settings_.active.theme &&
        dictation_layout_for_->language == settings_.active.language &&
        dictation_layout_for_->numpad_hidden == hidden) {
        return;
    }
    PanelView main;
    main.layout = &shown_layout();
    main.theme = &profiles_.themes.at(settings_.active.theme);
    main.language = &profiles_.languages.at(settings_.active.language);
    main.hide_numpad = numpad_hidden();
    main.dictation_available = true; // The mode shows the mic key.
    main.reading_room = reading_room();
    PanelView banded = main;
    banded.ime_band = japanese() || cjk_;
    banded.ime_room = !banded.ime_band;
    dictation_layout_ =
        dictation_layout(*main.layout, visible_layout_width(main), band_toolbar_room(banded));
    for (auto& key : dictation_layout_.layout.keys) {
        if (key.id == "Dictation-send") {
            key.label = tr("dictation.send-key");
        }
    }
    ++layouts_rebuilt_;
    // Placed as the mode shows it: a layout without a function-key row grows
    // taller for the editor.
    main.layout = &dictation_layout_.layout;
    // A layout's own scale can raise the editor into the first toolbar row,
    // which holds the Japanese input buttons: keep a gap under that row.
    auto& editor = dictation_layout_.editor;
    const auto shown = panel_rect(main, editor);
    const double scale = shown.height / editor.height;
    if (const double over = 64 - shown.y; over > 0) {
        editor.y += over / scale;
        editor.height -= over / scale;
    }
    // A compact toolbar's second row, three buttons wide, ends beside it too.
    if (compact_toolbar(main)) {
        const double row_end = panel_case_bounds(main).x + 18 + 3 * 70 - 10;
        if (const double over = row_end + 12 - shown.x; over > 0) {
            editor.x += over / scale;
            editor.width -= over / scale;
        }
    }
    dictation_layout_for_ =
        DictationLayoutFor{shown_layout().id, settings_.active.theme, settings_.active.language, hidden};
    dirty = true;
}

void App::set_dictation_view(PanelView& view) const {
    DictationView editor;
    editor.bounds = panel_rect(view, dictation_layout_.editor);
    editor.text = editor_.text();
    editor.cursor = editor_.cursor();
    if (reveal_ && reveal_->shown <= reveal_->end && reveal_->end <= editor.text.size()) {
        // The caret follows the words as they appear.
        editor.text.erase(reveal_->shown, reveal_->end - reveal_->shown);
        editor.cursor = reveal_->shown;
        editor.revealing = true;
    }
    editor.scroll = editor_scroll_;
    editor.uncertain = editor_.uncertain();
    std::tie(editor.selection_begin, editor.selection_end) = editor_.selection();
    // A composer's reading appears at the cursor, as in a text field, and its
    // candidates take the band over the editor's foot.
    std::string preedit;
    std::pair<std::size_t, std::size_t> active;
    std::optional<std::size_t> caret; // In the reading, before conversion.
    if (!composition_.empty()) {
        preedit = composition_.preedit();
        active = composition_.active_range();
        if (!composition_.converting()) {
            caret = composition_.cursor();
        }
    } else if (cjk_ && !cjk_->empty()) {
        preedit = cjk_->preedit();
        if (const auto shown = cjk_->highlight()) {
            active = {shown->begin, shown->end};
            caret = shown->caret;
        }
    }
    if (!preedit.empty()) {
        // Preview the replacement without removing its selection from the
        // editor. Commit needs that room even above the typing limit, and
        // cancelling a reading must leave the original text selected.
        const auto replaced = editor.selection_end - editor.selection_begin;
        const auto at = replaced ? editor.selection_begin : editor.cursor;
        editor.text.replace(at, replaced, preedit);
        if (editor.uncertain > at) {
            editor.uncertain = replaced ? 0 : editor.uncertain + preedit.size();
        }
        editor.preedit_begin = at;
        editor.preedit_end = at + preedit.size();
        editor.selection_begin = editor.selection_end = editor.preedit_end;
        editor.active_begin = at + active.first;
        editor.active_end = at + active.second;
        editor.cursor = caret ? at + *caret : editor.preedit_end;
    }
    // A follow-up strip still occupies the band after the reading commits.
    editor.candidates = candidates_.shown();
    editor.capturing = capturing_;
    if (confirm_discard_) {
        editor.notice = tr("dictation.discard-question");
    } else if (editor.candidates) {
        // Typing is under way; a notice returns once the reading is committed.
    } else if (!notice_.empty()) {
        editor.notice = notice_;
        editor.notice_error = notice_error_;
    } else if (waiting_) {
        editor.notice = tr("dictation.waiting");
    } else if (field_needed_) {
        editor.notice = tr("dictation.field-closed");
    } else if (dashboard_focus_) {
        editor.notice = tr("dictation.dashboard-focus");
    }
    if (sending_) {
        editor.sending = true;
        // Digits as they are, without grouping, as in the editor counter.
        editor.counter = tr("dictation.counter-sending", {{"done", std::to_string(sending_->done)},
                                                          {"total", std::to_string(sending_->total)}});
    } else {
        const auto count = editor_.length();
        editor.counter = std::to_string(count) + "/" + std::to_string(DictationEditor::typing_limit);
        editor.where = recognition_place();
        editor.at_limit = count >= DictationEditor::typing_limit;
    }
    view.dictation = std::move(editor);
}

bool App::editor_editable() const {
    return dictation_open_ && !sending_ && !reveal_ && !confirm_discard_ && !capturing_ &&
           !send_wait_since_;
}

bool App::dictation_down(unsigned pointer, const Key& key, double x, double y, double now, bool gap) {
    if (keyboard_.pointer_pressed(pointer)) {
        return false;
    }
    // As on the keyboard, a flick held by the other hand types first, so the
    // reading keeps press order whichever hand lets go first.
    const bool recheck = cjk_ && options_.background_chinese && (key_flick_ || swipe_track_);
    if (flick_track_ && flick_track_->pointer != pointer) {
        finish_flick();
        follow_cursor();
    }
    if (swipe_track_ && swipe_track_->pointer != pointer && !swipe_track_->swiping) {
        auto track = std::move(*swipe_track_);
        swipe_track_.reset();
        finish_swipe_tap(track);
    }
    if (key_flick_ && key_flick_->pointer != pointer) {
        finish_key_flick();
    }
    // Local editors use the same deferred Chinese presses as the main keys.
    if (recheck && hold_press(pointer, x, y, now)) {
        return true;
    }
    // Letters swipe here as on the keyboard, while the editor can be typed in.
    // Any other key ends the swiped word first, so its alternatives never
    // replace text they did not type; a latch changes nothing there.
    if (swipe_track_) {
        return false; // Only one pointer types while another is swiping.
    }
    const bool can_type = editor_editable() && !phrases_pending();
    if (const auto held = keyboard_.modifiers(); can_type && swipes(key, held)) {
        if (!gap) {
            clear_editor_error();
        }
        return swipe_down(pointer, key, x, y, now, held, gap);
    }
    if (gap) {
        return false;
    }
    const double edit_time = finish_swipe_for_key(now);
    if (can_type) {
        if (const auto deleted = delete_swiped_word(pointer, key, edit_time)) {
            if (*deleted) {
                clear_editor_error();
            }
            return *deleted;
        }
    }
    const bool after_swipe = leave_swiped_word(key) == SwipeSpace::Swiped;
    if (sending_) {
        // The editor is locked while it sends; Esc stops sending.
        if (key.action_kind != ActionKind::Key || key.action != "Escape" ||
            !keyboard_.down(pointer, key, now, true, 0)) {
            return false;
        }
        stop_send(sending_->in_flight);
        dirty = true;
        return true;
    }
    if (key.action_kind == ActionKind::Dictation) {
        return !input_view().disabled_keys.contains(key.id) && dictation_key_down(pointer, key, now);
    }
    if (reveal_) {
        // Typing waits while a phrase appears; Esc finishes it at once and
        // then acts, as the mode's own keys do on release.
        if (key.action_kind == ActionKind::Key && key.action == "Escape") {
            finish_reveal();
        } else {
            return false;
        }
    }
    if (confirm_discard_) {
        // The question is modal: its buttons answer it, and Esc again discards.
        if (key.action_kind != ActionKind::Key || key.action != "Escape" ||
            !keyboard_.down(pointer, key, now, true, 0)) {
            return false;
        }
        discard_dictation();
        return true;
    }
    // While listening the editor is read-only, and keys only show as pressed.
    const bool editable = editor_editable();
    if (key.action_kind == ActionKind::Flick) {
        if (!editable) {
            return keyboard_.down(pointer, key, now, true, 0);
        }
        // Kana keys compose as on the normal keyboard; the reading commits
        // into the editor.
        clear_editor_error();
        return flick_down(pointer, key, x, y, now);
    }
    if (const auto held = keyboard_.modifiers(); editable && key_flick_key(key, held)) {
        clear_editor_error();
        return key_flick_down(pointer, key, x, y, now, held, after_swipe);
    }
    // Capture the symbol before a latched Shift is consumed by down().
    const auto modifiers = keyboard_.modifiers();
    const auto symbol = key.action_kind == ActionKind::Key
                            ? keymap_->symbol(key, modifiers, keyboard_.caps(), keyboard_.num())
                            : XKB_KEY_NoSymbol;
    // The composers take their keys as on the normal keyboard, Esc included
    // while a reading is in progress; text_output_ commits into the editor.
    const bool ime = editable && (japanese_key(key, false, modifiers) || cjk_key(key, false, modifiers));
    const bool old_num = keyboard_.num();
    // Every key is local here: it shows as pressed and latches, but sends nothing.
    if (!keyboard_.down(pointer, key, now, true, ime ? ime_press_code(key) : 0, !latin_toggle(key))) {
        return false;
    }
    dirty = true;
    if (!(key.action_kind == ActionKind::Key && is_modifier(key_code(key.action)))) {
        after_digit_ = false; // As on the keyboard: only a digit just typed keeps . , : plain.
    }
    if (keyboard_.num() != old_num) {
        settings_.num_lock = keyboard_.num();
        save();
    }
    if (ime) {
        // A second hand starting conversion takes over from a held editor key.
        stop_local_repeat(editor_repeat_);
        clear_editor_error();
        try {
            japanese_key(key, true, modifiers);
            cjk_key(key, true, modifiers);
            start_reading_repeat(pointer, key, modifiers, now);
        } catch (const std::exception& error) {
            status_ = tr(error);
        }
        editor_goal_x_.reset();
        follow_cursor();
        return true;
    }
    if (key.action_kind != ActionKind::Key || is_modifier(key_code(key.action)) ||
        key.action == "CapsLock" || key.action == "NumLock") {
        return true;
    }
    if (key.action == "Escape") {
        keymap_->cancel_compose();
        if (send_wait_since_) {
            send_wait_since_.reset(); // Only the wait ends; phrases still arrive.
        } else if (capturing_ || phrases_pending()) {
            cancel_capture(); // The text stays editable.
        } else if (editor_.empty()) {
            close_dictation();
        } else {
            // A held key must not edit behind the question or resume on Keep.
            stop_local_repeat(editor_repeat_);
            set_notice_flag(confirm_discard_, true);
            sync_candidates();
        }
        return true;
    }
    if (!editable) {
        return true;
    }
    clear_editor_error();
    // Any other key ends the reading first, so the text keeps its order.
    if (!commit_composition()) {
        return true;
    }
    if (const auto command = editor_command(key, symbol); command != EditorCommand::None) {
        keymap_->cancel_compose();
        const bool extend =
            modifiers.contains(key_code("ShiftLeft")) || modifiers.contains(key_code("ShiftRight"));
        run_editor_command(command, extend);
        if (command != EditorCommand::PageUp && command != EditorCommand::PageDown &&
            command != EditorCommand::Newline) {
            stop_local_repeat(editor_repeat_);
            editor_repeat_ = EditorRepeat{pointer, command, {}, now + .5, extend};
        }
        return true;
    }
    // Dead accents have no character of their own, but go on to composition
    // like any letter, as on the keyboard.
    const auto codepoint = xkb_keysym_to_utf32(symbol);
    if (!LanguageMap::printable(symbol) || (codepoint != 0 && g_unichar_iscntrl(codepoint))) {
        return true; // nothing an editor can hold, such as a dead numpad key
    }
    std::string text;
    try {
        text = keymap_->compose(symbol);
    } catch (const std::exception& error) {
        dictation_message(tr(error), true);
        return true;
    }
    // The space goes on its own, so a held key repeats only its text; with
    // room for both, or neither goes.
    const bool spaced = space_after_swipe(after_swipe, text);
    if (spaced && !room_for_space(text)) {
        swipe_space_ = SwipeSpace::Swiped; // the next try takes the space
        return true;
    }
    if (!text.empty() && (spaced ? text_output_->spaced_text(text, pointer, now, swipe_target_)
                                 : text_output_->text_press(pointer, text, now))) {
        after_digit_ = text.size() == 1 && g_ascii_isdigit(text[0]);
        editor_goal_x_.reset();
        follow_cursor();
        stop_local_repeat(editor_repeat_);
        editor_repeat_ = EditorRepeat{pointer, EditorCommand::None, text, now + .5};
    } else if (!text.empty()) {
        text_refused();
    } else if (keymap_->composing() && after_swipe) {
        // A dead key types nothing yet: its letter still follows the swiped
        // word, as on the keyboard (press_key).
        swipe_space_ = SwipeSpace::Swiped;
    }
    return true;
}

void App::clear_editor_error() {
    if (notice_error_) {
        dictation_message({}, false);
    }
    if (status_is(editor_full_notice)) {
        status_.clear();
    }
}

App::DictationPress App::snapshot_dictation_press(unsigned pointer, const Key& key) const {
    return {pointer, output_.focus(), key.id, key.action, route_id_, capturing_};
}

void App::cancel_dictation_press(std::string_view action) {
    // Leave pointer releases in place. A press waiting on conversion must
    // lose its authority to act on replay as well as on physical release.
    const auto cancel_press = [action](std::optional<DictationPress>& press) {
        if (press && press->action == action) {
            press.reset();
        }
    };
    cancel_press(dictation_press_);
    cancel_press(replay_dictation_);
    for (auto& input : held_input_) {
        cancel_press(input.dictation);
    }
}

bool App::dictation_key_down(unsigned pointer, const Key& key, double now) {
    // Coordinates alone cannot authorize a different action on replay or
    // release. Keep a value snapshot because the layout can be rebuilt.
    if (replaying_input_ && (!replay_dictation_ || !replay_dictation_->matches(key, *this))) {
        return false;
    }
    if (dictation_press_ || keyboard_.pointer_pressed(pointer) ||
        !keyboard_.down(pointer, key, now, true, 0)) {
        return false;
    }
    dictation_press_ =
        replaying_input_ ? std::move(*replay_dictation_) : snapshot_dictation_press(pointer, key);
    dirty = true;
    return true;
}

void App::dictation_key_up(const Key& key, OutputFocus destination) {
    if (key.action == "send" && output_.focus() != destination) {
        // Do not even finalize the reading for a stale Send. The user can
        // confirm the draft again once the intended target has focus.
        send_status_ = status_ = tr("dictation.send-stopped-moved");
        return;
    }
    // Send snapshots the draft before it waits for held keys to lift.
    // A pressed candidate is still provisional until its own release,
    // which can also end a drag without choosing anything.
    if (key.action == "send" &&
        (candidates_.pressing() || key_flick_ || flick_track_ || swipe_track_ || swipe_waiting_)) {
        return;
    }
    // The other hand may have started a conversion since this press. The
    // pointer is already released. Never snapshot or send a partial editor.
    if (chinese_input_pending()) {
        if (capturing_ && key.action == "mic") {
            pause_capture();
        }
        return;
    }
    finish_reveal();
    // A refused insertion keeps the draft, selection and undo history
    // intact. The microphone must still be able to stop active capture.
    if (!commit_composition() && !(capturing_ && key.action == "mic")) {
        return;
    }
    if (key.action == "mic") {
        // Start, pause, resume, pause; from the normal keyboard it opens the
        // mode and starts at once.
        if (direct_dictation()) {
            // Type as I speak: the normal keyboard stays; phrases type as
            // they are recognized.
            if (capturing_) {
                pause_capture();
            } else if (dictation_available()) {
                start_capture();
            }
        } else if (!dictation_open_) {
            open_dictation();
            if (dictation_open_) {
                start_capture();
            }
        } else if (capturing_) {
            pause_capture();
        } else {
            start_capture();
        }
    } else if (key.action == "send") {
        // Send waits for the physical release, including off-panel. Freeze
        // edits here so even Escape in this same frame cannot revive them.
        if (editor_repeat_) {
            editor_repeat_->next = std::numeric_limits<double>::infinity();
        }
        if (reading_repeat_) {
            reading_repeat_->next = std::numeric_limits<double>::infinity();
        }
        send_destination_ = destination;
        if (capturing_ || phrases_pending()) {
            // Phrases still being spoken or recognized go in first.
            pause_capture();
            send_wait_since_ = -1; // Timed from the next tick.
            sync_candidates();
        } else {
            start_send();
        }
    } else if (key.action == "undo") {
        if (editor_.undo_phrase()) {
            editor_goal_x_.reset();
            follow_cursor();
        }
    } else if (key.action == "copy") {
        editor_.copy();
    } else if (key.action == "cut" || key.action == "paste") {
        if (key.action == "cut" ? editor_.cut() : editor_.paste()) {
            editor_goal_x_.reset();
            follow_cursor();
        } else if (key.action == "paste" && !editor_.typing_room()) {
            text_refused();
        }
    }
    dirty = true;
}

bool App::start_capture() {
    // Failure to open the editor never authorizes direct delivery.
    if (!dictation_open_ &&
        (!direct_dictation() || direct_blocked_ || (direct_ && output_.retry_available()))) {
        return false;
    }
    refresh_runners();
    if (settings_.dictation == "device" && !runners_.whisper) {
        dictation_message(tr("dictation.problem.device-failed"), true);
        return false;
    }
    if (download_ || capturing_ || sending_ || send_wait_since_ ||
        (settings_.dictation != "device" && settings_.dictation_server.empty())) {
        return false;
    }
    if (dictation_open_ && !editor_.can_dictate()) {
        dictation_message(tr("dictation.editor-full"), true);
        return false;
    }
    const auto& language = profiles_.languages.at(settings_.active.language);
    Dictation::Target target;
    target.language = language.dictation_language;
    target.script = language.dictation_script;
    target.turkic = turkic_case(language.locale);
    target.device_prompt = language.dictation_prompt;
    if (settings_.dictation == "device") {
        target.device = model_path(settings_.dictation_device_model).string();
    } else {
        target.server = settings_.dictation_server;
        target.model = settings_.dictation_model;
        target.withhold_context = settings_.dictation_server_by_shell;
        target.live = !dictation_open_; // Type as I speak types words as they settle
        if (settings_.dictation_fallback && model_ready(settings_.dictation_device_model)) {
            target.device = model_path(settings_.dictation_device_model).string();
            target.fallback = true;
        }
    }
    target.route_id = ++route_id_;
    if (!target.fallback) {
        set_fallback_until(0);
    }
    if (!dictation().configure(target) || !dictation_->capture(true)) {
        invalidate_dictation_route();
        dictation_message(tr("dictation.could-not-start"), true);
        return false;
    }
    // Use the configured route, including fallback only when it is available.
    constexpr double local = 30, server = 10, margin = 5;
    capture_limit_ = margin + (target.device.empty() ? 0 : local) + (target.server.empty() ? 0 : server);
    // Listening again before the last session's phrases are typed continues
    // that session, its spacing and context included.
    const bool new_session = !dictation_open_ && !direct_active();
    capturing_ = true;
    if (dictation_open_) {
        sync_candidates();
    }
    game_sound_ = false;
    if (new_session) {
        // A new Type as I speak session: its own context and spacing, and
        // the field it types into.
        direct_ = true;
        direct_context_.clear();
        direct_typed_ = false;
        direct_request_ = native_request_;
        direct_destination_.reset();
        observe_direct_target();
        direct_failures_ = output_.failures();
        direct_wait_reason_.clear();
        direct_type_only_ = false;
        status_.clear();
        // Diagnostics carry counts and fixed codes only, never text.
        std::cout << "Type as I speak started for request " << native_request_ << ".\n" << std::flush;
    }
    mic_levels_.assign(6, 0);
    mic_incoming_.clear();
    if (dictation_open_) {
        dictation_message({}, false);
    }
    stop_local_repeat(editor_repeat_);
    editor_.mark_uncertain(0);
    dirty = true;
    return true;
}

void App::pause_capture() {
    if (!capturing_) {
        return;
    }
    // The phrase being spoken ends here and is still recognized; Send waits
    // for the helper to confirm, so a phrase it is just announcing is not missed.
    if (dictation_ && dictation_->capture(false)) {
        pause_limits_.push_back(capture_limit_);
    }
    capturing_ = false;
    mic_levels_.clear();
    dirty = true;
}

void App::cancel_capture() {
    if (dictation_) {
        dictation_->cancel();
    }
    live_.reset();
    capturing_ = false;
    mic_levels_.clear();
    pending_phrases_.clear();
    pause_limits_.clear();
    set_notice_flag(waiting_, false);
    send_wait_since_.reset();
    dirty = true;
}

void App::end_dictation_for_update() {
    // An update restarts the keyboard, which loses the editor anyway: discard
    // everything, and let the helper and its recorder start exiting now. The
    // handoff runs only after App is gone, and ~Dictation waits for the
    // helper (docs/dictation.md, Architecture).
    if (dictation_open_) {
        discard_dictation();
    }
    cancel_capture();
    direct_waiting_.clear();
    direct_rest_ = {};
    direct_paste_.reset();
    if (dictation_) {
        dictation_->stop();
    }
}

void App::discard_dictation() {
    if (sending_) {
        stop_send(sending_->in_flight);
    }
    cancel_capture();
    editor_.clear();
    editor_scroll_ = 0;
    status_.clear();
    close_dictation();
}

namespace {
// The last `limit` code points of valid UTF-8 text.
std::string tail(const std::string& text, std::size_t limit) {
    const auto count = static_cast<std::size_t>(g_utf8_strlen(text.c_str(), -1));
    if (count <= limit) {
        return text;
    }
    return g_utf8_offset_to_pointer(text.c_str(), static_cast<glong>(count - limit));
}
} // namespace

void App::set_fallback_until(double deadline) {
    if (deadline == fallback_until_) {
        return;
    }
    fallback_until_ = deadline;
    if (!deadline && status_is("dictation.device-fallback")) {
        status_.clear();
    }
    dirty = true;
}

void App::invalidate_dictation_route() {
    ++route_id_;
    set_fallback_until(0);
}

Icon App::recognition_place() const {
    const bool server = settings_.dictation == "server";
    if (settings_.dictation == "device" ||
        (server && settings_.dictation_fallback && fallback_until_ > 0)) {
        return pc_desktop() ? Icon::Computer : Icon::Headset;
    }
    return server ? Icon::Server : Icon::None;
}

bool App::recognizing() const {
    // Not the phrase still being spoken: only those waiting for their text.
    return std::any_of(pending_phrases_.begin(), pending_phrases_.end(),
                       [&](const auto& phrase) { return !capturing_ || phrase.first != speaking_id_; });
}

bool App::editor_has_notice() const {
    return confirm_discard_ || !notice_.empty() || waiting_ || field_needed_ || dashboard_focus_;
}

void App::set_notice_flag(bool& flag, bool value) {
    const bool was_visible = editor_has_notice();
    flag = value;
    notice_changed(was_visible);
}

void App::notice_changed(bool had_notice) {
    if (!dictation_open_ || had_notice == editor_has_notice()) {
        return;
    }
    if (candidates_.shown()) {
        // A notice replaces optional punctuation without changing the height.
        // Live candidates keep priority until the reading is committed.
        if (follow_up_ && composition_.empty()) {
            sync_candidates();
        }
        return;
    }
    resize_editor_band(had_notice);
}

void App::resize_editor_band(bool was_visible) {
    const auto view = geometry();
    const double height = editor_text_area(view).height;
    if (was_visible) {
        // The editor grew. Remove any blank space left below the last line.
        editor_scroll_ = std::min(editor_scroll_, std::max(0.0, editor_content_height(view) - height));
        return;
    }
    // Only move a caret that was visible before the band appeared. Scrolling
    // back to read earlier lines must survive the notice and subsequent ticks.
    const auto caret = editor_caret(view, view.dictation->cursor);
    const double bottom = caret.y + caret.height;
    if (caret.y >= editor_scroll_ && bottom <= editor_scroll_ + height + dictation_notice_height) {
        editor_scroll_ = std::max(editor_scroll_, bottom - height);
    }
}

void App::dictation_message(std::string text, bool error) {
    if (dictation_open_) {
        const bool was_visible = editor_has_notice();
        notice_ = std::move(text);
        notice_error_ = error;
        notice_changed(was_visible);
    } else {
        if (error && direct_focus_pause_) {
            // The remaining recognized speech can still be retried. Do not
            // let its prompt conceal a failed final recognition.
            direct_pause_error_ = text + " ";
        }
        status_ = std::move(text);
    }
    dirty = true;
}

void App::set_native_request(std::uint64_t request) {
    if (request == native_request_) {
        return;
    }
    native_request_ = request;
    if (direct_active()) {
        std::cout << "Type as I speak sees request " << request << ".\n" << std::flush;
    }
    if (request != direct_request_) {
        pause_direct_for_target();
    }
    // So was the editor's Send, between pieces too, and a Send still waiting
    // for phrases; the rest stays in the editor for the user to send again.
    if (sending_) {
        stop_send(sending_->in_flight);
    }
    send_wait_since_.reset();
}

void App::observe_direct_target() {
    if (!direct_active() || direct_blocked_ || !output_.enabled() || output_.retry_available()) {
        return;
    }
    // Bind the first selected window even if recognition is still running.
    // Pause before the generic output queue can retry unrelated manual input.
    const auto focus = output_.focus();
    if (!direct_destination_ || *direct_destination_ == OutputFocus{}) {
        direct_destination_ = focus;
    } else if (focus != *direct_destination_) {
        pause_direct_for_target(window_status);
    }
}

void App::pause_direct_for_target(const char* prompt) {
    if (!direct_active() || direct_focus_pause_) {
        return;
    }
    pause_capture(); // Finish recognizing the spoken tail, without recording more.
    direct_blocked_ = true;
    direct_focus_pause_ = prompt;
    direct_pause_error_.clear();
    if (direct_paste_) {
        // A shortcut that reached V may already have pasted the phrase.
        // Recover only a paste that was definitely never triggered.
        if (!direct_paste_->chord || !direct_paste_->chord->native_triggered) {
            direct_waiting_.push_front(std::move(direct_paste_->text));
        }
        direct_paste_.reset();
    }
    direct_rest_ = output_.interrupt_dictation();
    dirty = true;
}

void App::stop_direct(std::string_view key, bool cancel_output) {
    // Logged by key: the message is in the interface language.
    std::cout << "Type as I speak stopped: " << (key.empty() ? "panel hidden" : key) << '\n'
              << std::flush;
    cancel_capture();
    if (cancel_output && (output_.text_pending() || output_.retry_available())) {
        output_.cancel(); // the session's queued or failed text, not yet typed
    }
    direct_waiting_.clear();
    direct_paste_.reset();
    direct_blocked_ = false;
    direct_focus_pause_ = nullptr;
    direct_rest_ = {};
    direct_ = false;
    if (!key.empty()) {
        status_ = tr(key);
    }
    dirty = true;
}

void App::direct_phrase(const std::string& phrase, const PendingPhrase& profile) {
    if (!g_utf8_validate(phrase.c_str(), static_cast<gssize>(phrase.size()), nullptr)) {
        return;
    }
    auto text = hint_case(phrase, profile.turkic);
    g_strstrip(text.data());
    text.resize(std::strlen(text.c_str()));
    if (text.empty()) {
        return;
    }
    // In space-separated languages every phrase after the session's first
    // starts with a space; the target's text is never read.
    if (direct_typed_ && profile.spaced) {
        text.insert(0, " ");
    }
    direct_typed_ = true;
    direct_context_ = tail(direct_context_ + text, 200);
    std::cout << "Type as I speak: phrase of " << g_utf8_strlen(text.c_str(), -1)
              << " characters recognized, " << direct_waiting_.size() << " phrases already waiting.\n"
              << std::flush;
    direct_waiting_.push_back(std::move(text));
}

namespace {
// Whether two guesses' words are the same word, ignoring case and the
// punctuation around it, which Whisper often settles only later.
bool same_word(const std::string& a, const std::string& b) {
    auto bare = [](const std::string& word) {
        gchar* lower = g_utf8_strdown(word.c_str(), -1);
        std::string result(lower);
        g_free(lower);
        while (!result.empty()) {
            const char* last = g_utf8_find_prev_char(result.c_str(), result.c_str() + result.size());
            if (!g_unichar_ispunct(g_utf8_get_char(last))) {
                break;
            }
            result.erase(static_cast<std::size_t>(last - result.c_str()));
        }
        while (!result.empty() && g_unichar_ispunct(g_utf8_get_char(result.c_str()))) {
            result.erase(0, static_cast<std::size_t>(g_utf8_next_char(result.c_str()) - result.c_str()));
        }
        return result;
    };
    return bare(a) == bare(b);
}

// Where the typed words end in `words`: the end of the cheapest alignment of
// all of them with a start of `words`, the latest among equals. Besides
// adding, dropping or changing a word, one word may stand for two ("25" for
// "twenty five") at the cost of one change, so a rewritten number or
// compound is neither skipped nor repeated.
std::size_t live_end(const std::vector<std::string>& typed, const std::vector<std::string>& words) {
    const auto n = typed.size(), m = words.size();
    std::vector<std::vector<std::size_t>> cost(n + 1, std::vector<std::size_t>(m + 1));
    for (std::size_t j = 0; j <= m; ++j) {
        cost[0][j] = j;
    }
    for (std::size_t i = 1; i <= n; ++i) {
        cost[i][0] = i;
        for (std::size_t j = 1; j <= m; ++j) {
            auto& best = cost[i][j];
            best = std::min({cost[i - 1][j] + 1, cost[i][j - 1] + 1,
                             cost[i - 1][j - 1] + (same_word(typed[i - 1], words[j - 1]) ? 0 : 1)});
            if (i >= 2) {
                best = std::min(best, cost[i - 2][j - 1] + 1); // two typed words became one
            }
            if (j >= 2) {
                best = std::min(best, cost[i - 1][j - 2] + 1); // one typed word became two
            }
        }
    }
    std::size_t end = 0;
    for (std::size_t j = 1; j <= m; ++j) {
        if (cost[n][j] <= cost[n][end]) {
            end = j;
        }
    }
    return end;
}
} // namespace

std::vector<std::string> App::live_tokens(const std::string& text, bool spaced) const {
    std::vector<std::string> tokens;
    std::string word;
    for (const char* p = text.c_str(); *p; p = g_utf8_next_char(p)) {
        const std::string character(p, static_cast<std::size_t>(g_utf8_next_char(p) - p));
        if (!spaced) {
            tokens.push_back(character);
        } else if (g_unichar_isspace(g_utf8_get_char(p))) {
            if (!word.empty()) {
                tokens.push_back(std::move(word));
                word.clear();
            }
        } else {
            word += character;
        }
    }
    if (!word.empty()) {
        tokens.push_back(std::move(word));
    }
    return tokens;
}

std::string App::live_join(const std::vector<std::string>& tokens, std::size_t from, std::size_t to,
                           bool spaced) const {
    std::string result;
    for (auto i = from; i < to && i < tokens.size(); ++i) {
        if (spaced && !result.empty()) {
            result += ' ';
        }
        result += tokens[i];
    }
    return result;
}

void App::live_partial(std::uint64_t id, const std::string& text, const PendingPhrase& profile) {
    if (!live_ || live_->id != id) {
        live_ = LiveWords{id, {}, {}};
    }
    auto& live = *live_;
    live.guesses.push_back(live_tokens(text, profile.spaced));
    if (live.guesses.size() > 3) {
        live.guesses.pop_front();
    }
    if (live.guesses.size() < 3) {
        return;
    }
    // Words all three guesses agree on exactly, but never the newest guess's
    // last word, which may be cut off mid-word. Measured on test speech,
    // fewer guesses or a looser match locked in early mistakes
    // (docs/dictation.md, Type as I speak).
    const auto& newest = live.guesses.back();
    std::size_t agreed = 0;
    while (agreed + 1 < newest.size() &&
           std::all_of(live.guesses.begin(), live.guesses.end(), [&](const auto& guess) {
               return agreed < guess.size() && guess[agreed] == newest[agreed];
           })) {
        ++agreed;
    }
    // Typed words cannot be revised; typing goes on where they end in the
    // agreed words, which Whisper rewriting an earlier word can move.
    const auto end =
        live_end(live.typed, {newest.begin(), newest.begin() + static_cast<std::ptrdiff_t>(agreed)});
    if (agreed > end) {
        direct_phrase(live_join(newest, end, agreed, profile.spaced), profile);
        live.typed.insert(live.typed.end(), newest.begin() + static_cast<std::ptrdiff_t>(end),
                          newest.begin() + static_cast<std::ptrdiff_t>(agreed));
    }
}

std::string App::live_rest(std::uint64_t id, const std::string& text, bool spaced) {
    if (!live_ || live_->id != id || live_->typed.empty()) {
        live_.reset();
        return text;
    }
    const auto typed = std::move(live_->typed);
    live_.reset();
    // Typed words cannot be revised. The final text continues where the
    // typed words end in it, so a word the final text added, dropped or
    // rewrote is neither repeated nor lost.
    const auto words = live_tokens(text, spaced);
    return live_join(words, live_end(typed, words), words.size(), spaced);
}

void App::flush_direct(double now) {
    // A composer's reading goes first, as before any key; phrases wait for
    // its commit, and for one ↶ is bringing back. They follow keys already
    // queued.
    finish_reopen();
    const bool reading = composing_text() || reopening_;
    // A terminal without a paste key, such as xterm, gets the phrases typed.
    // So does a streaming client, whose computer types pastes itself.
    const bool paste = options_.input != InputBackend::DesktopPortal && settings_.dictation_send_paste &&
                       !direct_type_only_ && !output_.steam_field_target() && !sink_on() &&
                       pastes_clipboard(edit_keys()) && !output_.stream_focused();
    observe_direct_target();
    if (direct_paste_) {
        tick_direct_paste(now, reading);
    } else if (paste && !direct_waiting_.empty() && !direct_blocked_ && !reading && output_.enabled() &&
               !keyboard_.active() && !output_.text_pending() && !output_.retry_available()) {
        // Written, never read: the keyboard owns the clipboard with this text.
        if (!direct_destination_ || *direct_destination_ == OutputFocus{}) {
            direct_destination_ = output_.focus();
        }
        direct_paste_ = DirectPaste{std::move(direct_waiting_.front())};
        direct_waiting_.pop_front();
        direct_paste_->write = begin_paste(direct_paste_->text);
        direct_paste_->at = now;
    }
    // Typing: at most 32 code points per commit, the most the local text
    // path takes at once, so the front phrase goes out in pieces.
    // A paste still going, when focus moved to a terminal without a paste
    // key, finishes first or is typed itself ahead of the rest.
    while (!paste && !direct_paste_ && !direct_waiting_.empty() && !direct_blocked_ && !reading &&
           output_.can_queue(1) && output_.admit(true, now)) {
        // Admission can drain older output and observe a changed focus.
        if (direct_destination_ && destination_moved(*direct_destination_)) {
            pause_direct_for_target(window_status);
            break;
        }
        auto& front = direct_waiting_.front();
        const auto commit = text_commits(front).front();
        if (!direct_gap_) {
            // Typed phrases go out at the Send pace, as Send's text does.
            output_.set_character_gap(dictation_gap() / 1000.0);
            direct_gap_ = true;
        }
        discard_swipe();
        swipe_space_ = SwipeSpace::None; // what comes next follows the phrase
        lose_word();
        if (!direct_destination_ || *direct_destination_ == OutputFocus{}) {
            direct_destination_ = output_.focus(); // the session's first text
        }
        const SwipedOutput destination(output_, *direct_destination_, false);
        if (!output_.commit_dictation_text(commit)) {
            std::cout << "Type as I speak: the target refused a phrase.\n" << std::flush;
            direct_blocked_ = true;
            pause_capture();
            status_ = tr("dictation.phrase-refused");
            dirty = true;
            break;
        }
        // As for a key: only a digit just typed keeps . , : plain (R161).
        after_digit_ = !commit.empty() && g_ascii_isdigit(commit.back());
        front.erase(0, commit.size());
        if (front.empty()) {
            direct_waiting_.pop_front();
            std::cout << "Type as I speak: phrase queued for typing.\n" << std::flush;
        }
        dirty = true;
    }
    long waiting = 0;
    for (const auto& phrase : direct_waiting_) {
        waiting += g_utf8_strlen(phrase.c_str(), -1);
    }
    const std::string reason = direct_waiting_.empty() ? ""
                               : direct_blocked_       ? "refused, waiting for Enter"
                               : direct_paste_         ? "a paste in progress"
                               : reading               ? "composer reading in progress"
                               : !output_.enabled()    ? "output disabled"
                               : paste                 ? "keys or a retry before the paste"
                               : output_.can_queue(1)  ? "output not admitted"
                                                       : "output failed or full";
    if (reason != direct_wait_reason_) {
        direct_wait_reason_ = reason;
        if (!reason.empty()) {
            std::cout << "Type as I speak: " << direct_waiting_.size() << " phrases waiting (" << reason
                      << ").\n"
                      << std::flush;
        }
    }
    if (waiting > max_direct_waiting && capturing_) {
        // What was said still goes out; listening waits for it to catch up.
        pause_capture();
        status_ = tr("dictation.fell-behind");
    }
}

void App::tick_direct_paste(double now, bool reading) {
    auto& p = *direct_paste_;
    // Before Ctrl+V nothing reached the application, so the phrase is typed
    // instead; after it, the phrase may have arrived and is not repeated.
    auto type_instead = [&](const char* why) {
        std::cout << "Type as I speak: " << why << "; typing the phrase instead.\n" << std::flush;
        direct_waiting_.push_front(std::move(p.text));
        direct_paste_.reset();
        direct_type_only_ = true;
    };
    auto give_up = [&](const char* why, const char* message) {
        std::cout << "Type as I speak: " << why << ".\n" << std::flush;
        output_.cancel_tap(p.chord);
        direct_paste_.reset();
        pause_capture();
        // Keep later phrases queued for an explicit Enter, without replaying
        // the uncertain phrase or overwriting its clipboard automatically.
        direct_blocked_ = true;
        status_ = tr(message);
        dirty = true;
    };
    auto retain_unsent = [&] {
        output_.cancel_tap(p.chord);
        direct_waiting_.push_front(std::move(p.text));
        direct_paste_.reset();
        if (direct_destination_ && destination_moved(*direct_destination_)) {
            pause_direct_for_target(window_status);
        } else {
            direct_blocked_ = true;
            pause_capture();
            status_ = tr("dictation.phrase-refused");
            dirty = true;
        }
    };
    if (p.stage < 3 && direct_destination_ && destination_moved(*direct_destination_)) {
        return retain_unsent();
    }
    // Input can start after the clipboard write. A reading can outlive
    // both pointers, and its eventual commit must precede the phrase.
    // Once the chord starts, keep collecting its result even during typing.
    if (p.stage < 3 && (reading || keyboard_.active())) {
        p.queue_since.reset();
        return;
    }
    switch (p.stage) {
    case 1:
        if (const auto owned = paste_ready(p.write)) {
            if (!*owned) {
                return type_instead("the clipboard is not available");
            }
            p.stage = 2;
            p.at = now;
        } else if (now - p.at > 1) {
            return type_instead("the clipboard did not answer");
        }
        return;
    case 2: {
        // Gamescope fetches a new clipboard at once; let that pass, so the
        // next request is the application's paste.
        if (now - p.at < .15) {
            return;
        }
        const auto paste = paste_keys();
        if (paste.empty()) {
            return type_instead("the app has no paste key");
        }
        if (!paste_ready(p.write).value_or(false)) {
            return type_instead("the clipboard changed");
        }
        // As for the side Paste key, lift conflicting kept-down modifiers
        // without clearing the user's latches or locks.
        if (!keyboard_.make_room_for_shortcut(paste)) {
            return;
        }
        // A key typed during the clipboard delay owns its place ahead of
        // the shortcut. Never spend the application's read timeout here.
        if (!p.queue_since) {
            p.queue_since = now;
        }
        if (output_.text_pending() || output_.retry_available()) {
            if (now - *p.queue_since > 2 || output_.retry_available()) {
                retain_unsent();
            }
            return;
        }
        p.chord = std::make_shared<OutputController::Receipt>();
        const WordOutput chord(output_, p.chord);
        const SwipedOutput destination(output_, *direct_destination_, false);
        if (!tap_paste(paste, p.write)) {
            if (now - *p.queue_since > 2) {
                retain_unsent();
            }
            return;
        }
        if (p.write.target == Clipboard::Target::Desktop) {
            output_.protect_desktop_paste(p.chord);
        }
        // The shortcut now has its place in the output queue. Keys pressed
        // during clipboard preparation precede it, and later keys follow it
        // even while we are waiting for readers to finish.
        discard_swipe();
        swipe_space_ = SwipeSpace::None;
        lose_word();
        after_digit_ = !p.text.empty() && g_ascii_isdigit(p.text.back());
        p.stage = p.chord->native_triggered ? 4 : 3;
        p.at = now;
        return;
    }
    case 3:
        // Modifier delivery can itself be asynchronous. An unattempted V
        // is safe to retry, even if the target moved away and back.
        if (!p.chord->native_triggered) {
            if (!p.chord->pending || p.chord->invalid || now - p.at > 2) {
                retain_unsent();
            }
            return;
        }
        p.stage = 4;
        p.at = now;
        [[fallthrough]];
    case 4:
        if (p.chord->invalid) {
            return give_up("Ctrl+V failed", "dictation.paste-uncertain");
        }
        switch (p.paste_watch.check(clipboard(), p.write, now, p.at + 2, p.chord->pending != 0)) {
        case Clipboard::PasteResult::Uncertain:
            return give_up("clipboard transfer interrupted", "dictation.paste-uncertain");
        case Clipboard::PasteResult::NotTaken:
            return give_up("the application did not take the pasted phrase",
                           "dictation.paste-not-taken");
        case Clipboard::PasteResult::Complete:
            std::cout << "Type as I speak: phrase pasted.\n" << std::flush;
            direct_paste_.reset();
            dirty = true;
            return;
        case Clipboard::PasteResult::Waiting:
            return;
        }
    }
}

void App::tick_direct(double now) {
    if (direct_ && capturing_ && !dictation_available()) {
        stop_direct("dictation.stopped"); // the profile or settings no longer allow it
    }
    if (direct_) {
        direct_rest_.collect();
        if (output_.failures() != direct_failures_) {
            // Text may not have arrived. Listening pauses; the output's status
            // asks for Enter, which retries the rest, and waiting phrases follow.
            direct_failures_ = output_.failures();
            std::cout << "Type as I speak: output failure; listening paused.\n" << std::flush;
            pause_capture();
            if (direct_destination_ && destination_moved(*direct_destination_)) {
                // The queue stopped the phrase for it; Enter retries the rest.
                // A key or phrase queued behind it is gone, and the card says so.
                output_.take_status();
                status_ = tr(output_.discarded() ? window_discarded_status : window_status);
                dirty = true;
            }
        }
        flush_direct(now);
        if (!direct_active()) {
            dirty |= direct_focus_pause_ != nullptr;
            direct_focus_pause_ = nullptr;
            direct_rest_ = {};
            direct_blocked_ = false; // No remaining phrase should intercept Enter.
            direct_ = false; // the session is over once its last phrase is queued
        }
    }
    // Ordinary typing returns to its own pace once the session's last
    // character is out, or dropped.
    if (direct_gap_ && !direct_ && !output_.text_pending()) {
        output_.set_character_gap(GamescopeText::default_character_gap);
        direct_gap_ = false;
    }
    // Dictation's passthrough lasts until the last phrase is typed.
    if (!direct_ && !dictation_open_ && dictation_passthrough_ && !output_.text_pending()) {
        dictation_passthrough_ = false;
        dirty = true;
    }
}

namespace {
// The key of what the editor says about a helper error; the codes are fixed.
const char* dictation_problem(const std::string& reason) {
    static const std::map<std::string, const char*> messages{
        {"no-microphone", "dictation.problem.no-microphone"},
        {"capture-stopped", "dictation.problem.capture-stopped"},
        {"not-configured", "dictation.problem.not-configured"},
        {"unreachable", "dictation.problem.unreachable"},
        {"timeout", "dictation.problem.timeout"},
        {"device-timeout", "dictation.problem.device-timeout"},
        {"server-error", "dictation.problem.server-error"},
        {"bad-reply", "dictation.problem.bad-reply"},
        {"rate-limited", "dictation.problem.rate-limited"},
        {"backlog-full", "dictation.problem.backlog-full"},
        {"keyboard-stalled", "dictation.problem.keyboard-stalled"},
        {"helper-exited", "dictation.problem.helper-exited"},
        {"model-missing", "dictation.problem.model-missing"},
        {"device-failed", "dictation.problem.device-failed"},
    };
    const auto found = messages.find(reason);
    return found != messages.end() ? found->second : "dictation.stopped";
}
} // namespace

void App::dictation_event(const Dictation::Event& event, double now) {
    using Kind = Dictation::Event::Kind;
    switch (event.kind) {
    case Kind::Level: {
        if (!capturing_ || mic_levels_.empty()) {
            break;
        }
        mic_incoming_.push_back(std::clamp(event.level * 9 / 256, 0, 8));
        if (mic_incoming_.size() > 3) {
            mic_incoming_.pop_front(); // Fall behind no more than a few bars.
        }
        break;
    }
    case Kind::Route:
        // Python time.monotonic and steady_clock share CLOCK_MONOTONIC on Linux.
        if (event.id == route_id_ && settings_.dictation == "server" && settings_.dictation_fallback) {
            set_fallback_until(event.fallback_until > now ? event.fallback_until : 0);
        }
        break;
    case Kind::Phrase:
        pending_phrases_.try_emplace(event.id, PendingPhrase{announcing_limit()});
        speaking_id_ = event.id;
        break;
    case Kind::Ready: {
        // Answered at once: the profile's prompt, then the text before the
        // cursor now, together within Whisper's 200 code points.
        // Type as I speak uses the phrases of its session instead.
        const auto& prompt = event.text;
        const auto room = 200 - static_cast<std::size_t>(g_utf8_strlen(prompt.c_str(), -1));
        // A server a shell chose gets only the profile's prompt: the text
        // before the cursor is unsent, and leaves the keyboard only by the
        // user's choice (docs/integration.md, Dictation).
        const bool withheld = event.restricted;
        dictation_->prompt(event.id, prompt + (withheld  ? std::string{}
                                               : direct_ ? tail(direct_context_, room)
                                                         : editor_.context(room)));
        // Ready can arrive well after a later capture has begun. Preserve
        // the budget assigned when this phrase was announced.
        auto& phrase =
            pending_phrases_.try_emplace(event.id, PendingPhrase{announcing_limit()}).first->second;
        phrase.started = now;
        phrase.spaced = !event.unspaced;
        phrase.turkic = event.turkic;
        break;
    }
    case Kind::Partial:
        if (direct_ && pending_phrases_.contains(event.id)) {
            live_partial(event.id, event.text, pending_phrases_.at(event.id));
            flush_direct(now);
        }
        break;
    case Kind::Text: {
        const auto pending = pending_phrases_.extract(event.id);
        if (pending.empty()) {
            break; // canceled meanwhile
        }
        send_progress(now);
        if (direct_ && event.device && fallback_until_ > now &&
            !status_is("dictation.device-fallback")) {
            status_ = tr("dictation.device-fallback");
            dirty = true;
        }
        if (direct_) {
            const bool spaced = pending.mapped().spaced;
            direct_phrase(live_rest(event.id, event.text, spaced), pending.mapped());
            flush_direct(now);
            break;
        }
        if (!dictation_open_) {
            break;
        }
        const bool spaced = pending.mapped().spaced;
        finish_reveal();
        // The phrase and its joining spaces go in at the cursor in one piece,
        // so joining and Undo work as usual; the view reveals it word by word.
        const auto start = editor_.selection().first;
        discard_swipe();                 // Its alternatives count back from a cursor that moves.
        swipe_space_ = SwipeSpace::None; // what comes next follows the phrase
        bool clipped = false;
        if (editor_.insert_phrase(hint_case(event.text, pending.mapped().turkic), spaced, &clipped)) {
            reveal_ = Reveal{start, editor_.cursor(), start, now, spaced};
            sync_candidates();
            editor_goal_x_.reset();
            dirty = true;
        }
        if (!editor_.can_dictate()) {
            pause_capture();
            if (clipped) {
                send_wait_since_.reset();
                cancel_dictation_press("send");
                dictation_message(tr("dictation.speech-cut-off"), true);
            }
        }
        break;
    }
    case Kind::Dropped:
        // A later phrase rejected by the detector does not advance the queue head.
        if (!pending_phrases_.empty() && pending_phrases_.begin()->first == event.id) {
            send_progress(now);
        }
        pending_phrases_.erase(event.id);
        if (direct_) {
            std::cout << "Type as I speak: the helper dropped a phrase (" << event.reason << ").\n"
                      << std::flush;
        }
        break;
    case Kind::Stopped:
        // Codes only, in every mode, never text.
        std::cout << (direct_ ? "Type as I speak" : "Dictation") << ": capture stopped (" << event.reason
                  << ").\n"
                  << std::flush;
        capturing_ = false;
        mic_levels_.clear();
        if (event.reason != "silence") {
            dictation_message(tr(dictation_problem(event.reason)), true);
        }
        dirty = true;
        break;
    case Kind::Error: {
        // The helper dropped every pending phrase; text already in stays,
        // and recognized phrases still type.
        const bool active = capturing_ || phrases_pending();
        std::cout << (direct_ ? "Type as I speak" : "Dictation") << ": helper error (" << event.reason
                  << ").\n"
                  << std::flush;
        capturing_ = false;
        mic_levels_.clear();
        pending_phrases_.clear();
        pause_limits_.clear();
        send_wait_since_.reset();
        if (event.reason == "helper-exited") {
            invalidate_dictation_route();
        }
        if (event.reason == "helper-exited" && server_test_.pending()) {
            // No answer will come; Test can start a new helper.
            finish_server_test("setting.dictation-test.helper-stopped");
        }
        if (event.reason == "helper-exited" && download_) {
            // Nothing will report on the download; the mic key and Settings
            // would wait for it until the keyboard restarts.
            std::cout << "Model download failed: helper-exited.\n" << std::flush;
            download_.reset();
            host_download_finished("failed");
            status_ = tr("dictation.download-stopped");
            update_settings_ui();
        }
        if (dictation_open_ || (direct_ && active)) {
            dictation_message(tr(dictation_problem(event.reason)), true);
        }
        dirty = true;
        break;
    }
    case Kind::Paused:
        if (!pause_limits_.empty()) {
            pause_limits_.pop_front();
        }
        dirty |= settings_open_;
        break;
    case Kind::Download:
        if (!download_) {
            break;
        }
        if (event.text == "progress") {
            download_->quantizing = false;
            download_->done = event.done;
            download_->total = event.total;
            settings_ui_.set_note("model-action", download_note());
        } else if (event.text == "quantizing") {
            download_->quantizing = true;
            settings_ui_.set_note("model-action", download_note());
        } else if (event.text == "ready" || event.text == "failed") {
            std::cout << "Model download " << event.text << (event.reason.empty() ? "" : ": ")
                      << event.reason << ".\n"
                      << std::flush;
            status_ = event.reason == "cancelled" && event.text != "ready"
                          ? ""
                          : tr(event.text == "ready"             ? "dictation.model-ready"
                               : event.reason == "device-failed" ? "dictation.problem.device-failed"
                               : event.reason == "checksum"      ? "dictation.download-corrupted"
                               : event.reason == "disk"          ? "dictation.download-disk"
                               : event.reason == "quantize"      ? "dictation.model-not-prepared"
                                                                 : "dictation.download-failed");
            download_.reset();
            host_download_finished(event.text == "ready"         ? "ready"
                                   : event.reason == "cancelled" ? "cancelled"
                                                                 : "failed");
            update_settings_ui();
        }
        dirty = true;
        break;
    case Kind::Microphone:
        // Shown in the status line only while capturing, never blocking.
        if (event.unfiltered) {
            std::cout << (direct_ ? "Type as I speak" : "Dictation")
                      << ": recording the microphone without SteamOS's voice filters.\n"
                      << std::flush;
        }
        game_sound_ = event.unfiltered;
        dirty = true;
        break;
    case Kind::Test:
        {
            if (!server_test_.pending()) {
                break;
            }
            const auto& tested = server_test_.address;
            if (event.ok && !server_test_.by_shell && tested == settings_.dictation_server &&
                settings_.dictation_server_by_shell) {
                settings_.dictation_server_by_shell = false; // tested in the card: the user's now
            }
            if (event.ok && valid_dictation_server(tested)) {
                // A server that answered becomes the first of the recent ones.
                auto& recent = settings_.dictation_recent_servers;
                std::erase(recent, tested);
                recent.insert(recent.begin(), tested);
                recent.resize(std::min<std::size_t>(recent.size(), 5));
                save();
            }
            finish_server_test(
                event.ok                           ? "setting.dictation-test.reachable"
                : event.reason == "busy"           ? "setting.dictation-test.busy"
                : event.reason == "timeout"        ? "setting.dictation-test.no-answer"
                : event.reason == "server-error"   ? "setting.dictation-test.server-error"
                : event.reason == "bad-reply"      ? "setting.dictation-test.bad-reply"
                : event.reason == "helper-exited"  ? "setting.dictation-test.helper-stopped"
                : event.reason == "not-configured" ? "setting.dictation-test.no-server"
                                                   : "setting.dictation-test.unreachable");
            break;
        }
    }
}

double App::recognition_limit() const {
    // The helper assigns increasing phrase IDs and delivers finals in order.
    return pending_phrases_.empty() ? announcing_limit() : pending_phrases_.begin()->second.limit;
}

void App::send_progress(double now) {
    // Send waits for every phrase; each one recognized restarts the limit.
    if (send_wait_since_ && *send_wait_since_ >= 0) {
        send_wait_since_ = now;
    }
}

void App::finish_reveal() {
    if (reveal_) {
        reveal_.reset();
        follow_cursor();
        dirty = true;
    }
}

void App::start_reading_repeat(unsigned pointer, const Key& key, const std::set<int>& modifiers,
                               double now) {
    if (key.action_kind != ActionKind::Key || key.action != "Backspace") {
        return;
    }
    if (reading_open()) {
        stop_local_repeat(reading_repeat_);
        reading_repeat_ = ReadingRepeat{pointer, key, modifiers, now + .5};
    } else if (cjk_ && !cjk_->chinese()) {
        // It took the open syllable's last jamo: held on, it goes on.
        stop_local_repeat(reading_repeat_);
        reading_repeat_ = ReadingRepeat{pointer, key, modifiers, now + .5, true};
    }
}
bool App::continue_held_backspace(double now) {
    const auto pointer = reading_repeat_->pointer;
    if (dictation_open_ && !editor_editable()) {
        return false;
    }
    bool continued = false;
    if (dictation_open_) {
        continued = true;
        clear_editor_error();
        run_editor_command(EditorCommand::Backspace, false);
        follow_cursor();
        stop_local_repeat(editor_repeat_);
        editor_repeat_ = EditorRepeat{pointer, EditorCommand::Backspace, {}, now + .04};
    } else if (output_.admit(true, now)) {
        // Admission drains pending output and can itself change the destination.
        // Keep the original target through dispatch of the first native down.
        std::optional<SwipedOutput> destination;
        if (const auto& swipe = reading_repeat_->swipe) {
            if (!swipe->current(output_)) {
                update_output_status();
                return false;
            }
            destination.emplace(output_, swipe->destination, false);
        }
        if (keyboard_.continue_native(pointer, KEY_BACKSPACE, now)) {
            continued = true;
            lose_word();
            forget_swiped_word();
        }
    }
    update_output_status();
    return continued;
}

void App::desktop_address_text(std::string_view text) {
    if (!desktop_settings_ || !address_ || text.empty()) {
        return;
    }
    auto& entry = *address_;
    // Paths and IPv6 zone names can be case-sensitive. Reject an invalid
    // input event as a whole instead of silently saving a different URL.
    if (text.size() > 256 - entry.text.size() || !std::all_of(text.begin(), text.end(), [](char c) {
            return g_ascii_isalnum(c) || std::string_view(".-:/[]_%~").find(c) != std::string_view::npos;
        })) {
        entry.error = "dictation.server.invalid";
        entry.rejected = true;
    } else {
        entry.text.insert(entry.cursor, text);
        entry.cursor += text.size();
        if (!entry.rejected) {
            entry.error.clear();
        }
    }
    dirty = true;
}

void App::address_key(const std::string& key) {
    auto& entry = *address_;
    if (key == "esc") {
        address_.reset();
    } else if (key == "enter") {
        // Accepted only as the pending setting; Apply saves it as usual.
        if (entry.text.empty()) {
            entry.error = "dictation.server.empty";
        } else if (entry.rejected || !valid_dictation_server(entry.text)) {
            entry.error = "dictation.server.invalid";
        } else {
            pending_dictation_server_ = entry.text;
            address_.reset();
            update_settings_ui();
        }
    } else if (key == "backspace") {
        if (entry.cursor > 0) {
            entry.text.erase(--entry.cursor, 1);
        }
        entry.rejected = false;
        entry.error.clear();
    } else if (key == "clear") {
        entry = AddressEntry{};
    } else if (key == "left") {
        entry.cursor = entry.cursor > 0 ? entry.cursor - 1 : 0;
    } else if (key == "right") {
        entry.cursor = std::min(entry.cursor + 1, entry.text.size());
    } else if (key.size() == 1 && entry.text.size() < 256) { // config.json's text limit
        // Single keys on the VR address keyboard.
        entry.text.insert(entry.cursor++, key);
        entry.error.clear();
    }
}

Dictation& App::dictation() {
    if (!dictation_) {
        dictation_ =
            std::make_unique<Dictation>(options_.dictation_helper, options_.dictation_arguments);
    }
    return *dictation_;
}

std::string App::download_note() const {
    return download_->quantizing
               ? tr("setting.model-action.preparing")
               : tr("setting.model-action.downloaded",
                    {{"percent", static_cast<long long>(model_download_share() * 100)}});
}

double App::model_download_share() const {
    if (!download_ || download_->quantizing) {
        return -1;
    }
    return download_->total
               ? static_cast<double>(download_->done) / static_cast<double>(download_->total)
               : 0;
}

fs::path App::model_path(const std::string& model) const {
    return models_dir_ / device_model_file(model);
}

bool App::model_ready(const std::string& model) const {
    // File size is a cheap readiness check. Hashing belongs on the download worker.
    std::error_code error;
    return runners_.whisper && valid_device_model(model) &&
           fs::file_size(model_path(model), error) ==
               static_cast<std::uintmax_t>(device_model_kept_bytes(model));
}

namespace {
// Match the helper's pinned Nano file. Only Settings needs to check this
// second file. The mic remains available with just Whisper.
constexpr auto nano_file = "cohere-transcribe-456M-v2.0-Q5_K.gguf";
constexpr int nano_bytes = 323258208;
} // namespace

App::ModelFiles App::model_files(const std::string& model) const {
    std::error_code error;
    return {fs::is_regular_file(model_path(model), error),
            fs::is_regular_file(models_dir_ / nano_file, error)};
}

App::ModelSizes App::model_sizes(const std::string& model) const {
    if (!runners_.whisper) {
        return {};
    }
    std::error_code error;
    const bool whisper = model_ready(model);
    const bool installed = fs::file_size(models_dir_ / nano_file, error) == nano_bytes;
    const int nano = runners_.nano && !installed ? nano_bytes : 0;
    const auto mb = [](int bytes) { return (bytes + 500000) / 1000000; };
    return {mb(nano + (whisper ? 0 : device_model_bytes(model))),
            mb(nano + (whisper ? 0 : device_model_kept_bytes(model))),
            nano ? (whisper ? "Cohere Nano" : "Cohere Nano + Whisper small") : "Whisper small"};
}

bool App::pending_model_needs_download() const {
    // Back discards an unapplied format choice without cancelling the file
    // transfer. Only the same format can fulfill a later Apply.
    const bool changed = pending_dictation_ != settings_.dictation ||
                         pending_dictation_fallback_ != settings_.dictation_fallback ||
                         pending_dictation_device_model_ != settings_.dictation_device_model;
    return changed && runners_.whisper && needs_model(pending_dictation_, pending_dictation_fallback_) &&
           (!download_ || download_->model != pending_dictation_device_model_) &&
           !model_ready(pending_dictation_device_model_);
}

void App::start_download(const std::string& model) {
    const auto size = model_sizes(model).download;
    if (download_ || !valid_device_model(model) || size == 0) {
        return;
    }
    pause_capture();
    if (!dictation().download(model, models_dir_)) {
        host_download_finished("failed");
        status_ = tr("dictation.download-no-helper");
        dirty = true;
        return;
    }
    download_ = ModelDownload{model, 0, static_cast<std::uint64_t>(size) * 1000000};
    update_settings_ui();
    std::cout << "Model download started (" << model << ").\n" << std::flush;
    dirty = true;
}

void App::delete_model(const std::string& model) {
    // Recheck on release in case a hosted capture started after the press.
    if (model_in_use()) {
        return;
    }
    std::error_code error;
    const auto files = model_files(model);
    if (files.whisper) {
        fs::remove(model_path(model), error);
    }
    if (files.nano) {
        fs::remove(models_dir_ / nano_file, error);
    }
    if (model == settings_.dictation_device_model) {
        invalidate_dictation_route();
    }
    std::cout << "Model deleted (" << model << ").\n" << std::flush;
    dirty = true;
}

void App::test_dictation_server(bool by_shell) {
    const auto& address = pending_dictation_server_;
    if (address.empty() || server_test_.pending() || (dictation_ && !dictation_->ready_to_start())) {
        return;
    }
    pause_capture();
    dictation();
    // Phrases still waiting keep the target they were spoken for.
    Dictation::Target target;
    target.server = address;
    target.model = settings_.dictation_model;
    target.language = profiles_.languages.at(settings_.active.language).dictation_language;
    server_test_ = {address, by_shell, {}};
    if (!dictation_->test(target)) {
        finish_server_test("setting.dictation-test.helper-stopped");
        return;
    }
    update_settings_ui();
    dirty = true;
}

void App::finish_server_test(const char* result) {
    server_test_.result = result;
    host_test_finished();
    update_settings_ui();
    dirty = true;
}

bool App::tick_dictation(double now) {
    if (!dictation_) {
        return false;
    }
    const bool was_dirty = dirty;
    // The helper watches for the keep-alive only while it captures or has
    // phrases or a test in hand; otherwise neither process needs to wake. It
    // goes on a few seconds longer, so no transition can miss it.
    if (capturing_ || phrases_pending() || send_wait_since_ || server_test_.pending()) {
        alive_until_ = now + 5;
    }
    const bool helper_ready = dictation_->ready_to_start();
    const bool was_in_use = model_in_use();
    dictation_->tick(now, now < alive_until_);
    while (const auto event = dictation_->next()) {
        dictation_event(*event, now);
    }
    if (fallback_until_ > 0 && now >= fallback_until_) {
        set_fallback_until(0);
    }
    // Settings has no mic animation. Even a dropped phrase with no text
    // to reveal can change whether the Delete button should be enabled.
    dirty |= settings_open_ && was_in_use != model_in_use();
    // Turned off, the helper need not stay resident: it exits once Settings,
    // where Test may still use it, has closed and nothing it does is under
    // way. The next use starts it again.
    if (settings_.dictation == "off" && dictation_->running() && !settings_open_ && !capturing_ &&
        !phrases_pending() && !send_wait_since_ && !server_test_.pending() && !download_ && !direct_) {
        std::cout << "Dictation is off: stopping its helper.\n" << std::flush;
        dictation_->stop();
    }
    if (helper_ready != dictation_->ready_to_start()) {
        // EOF reports the failure at once, but Test waits until the old child
        // has actually exited. Re-enable it when normal ticks reap that child.
        update_settings_ui();
        dirty = true;
    }
    // The next level starts sliding in once the previous one has arrived.
    if (capturing_ && mic_levels_.size() == 6 && !mic_incoming_.empty() &&
        now >= mic_level_since_ + dictation_level_period) {
        mic_levels_.erase(mic_levels_.begin());
        mic_levels_.push_back(mic_incoming_.front());
        mic_incoming_.pop_front();
        // On pace, the next starts where this one's slot began; after a pause,
        // now.
        mic_level_since_ = now - mic_level_since_ < 2 * dictation_level_period
                               ? mic_level_since_ + dictation_level_period
                               : now;
        dirty = true;
    }
    // One more word every 20 ms; Japanese and Chinese, without spaces, one
    // more character every 10 ms, about as fast. After a slow frame the
    // missed ones appear at once.
    bool advanced = false;
    while (reveal_ && now >= reveal_->next) {
        advanced = true;
        const auto& text = editor_.text();
        auto& shown = reveal_->shown;
        if (reveal_->spaced) {
            while (shown < reveal_->end && text[shown] == ' ') {
                ++shown;
            }
            while (shown < reveal_->end && text[shown] != ' ') {
                ++shown;
            }
        } else if (shown < reveal_->end) {
            shown = static_cast<std::size_t>(g_utf8_next_char(text.c_str() + shown) - text.c_str());
        }
        reveal_->next += reveal_->spaced ? .02 : .01;
        if (shown >= reveal_->end) {
            reveal_.reset();
        }
    }
    if (advanced) {
        // One layout for this tick, even when several words caught up at once.
        follow_cursor();
        dirty = true;
    }
    const bool waiting =
        std::any_of(pending_phrases_.begin(), pending_phrases_.end(), [&](const auto& phrase) {
            return phrase.second.started > 0 && now - phrase.second.started > 1;
        });
    if (waiting != waiting_) {
        set_notice_flag(waiting_, waiting);
        dirty = true;
    }
    if (send_wait_since_) {
        if (*send_wait_since_ < 0) {
            send_wait_since_ = now;
        }
        if (!phrases_pending()) {
            send_wait_since_.reset();
            start_send();
        } else if (now - *send_wait_since_ > recognition_limit()) {
            send_wait_since_.reset();
            dictation_message(tr("dictation.send-timeout"), true);
        }
        dirty = true;
    }
    return dirty && !was_dirty;
}

namespace {
// Characters a piece adds to Send's counter; a line break counts as one.
std::size_t counted(const SendPiece& piece) {
    switch (piece.kind) {
    case SendPiece::Kind::Text:
    case SendPiece::Kind::Paste:
        return static_cast<std::size_t>(g_utf8_strlen(piece.text.c_str(), -1));
    default:
        return 1;
    }
}
} // namespace

bool App::can_send() const {
    return !sending_ && !send_wait_since_ && !confirm_discard_ && !target_missing() &&
           (editor_.text().find_first_not_of(" \n") != std::string::npos || capturing_ ||
            phrases_pending());
}

void App::start_send() {
    if (!can_send()) {
        return;
    }
    // Sending erases delivered text from the editor; the reveal's offsets
    // would point past it. A Send that waited for the last phrase starts in
    // the tick its text arrived.
    finish_reveal();
    Sending send;
    if (options_.input != InputBackend::DesktopPortal && settings_.dictation_send_paste &&
        !output_.steam_field_target() && !sink_on() && pastes_clipboard(edit_keys()) &&
        !output_.stream_focused()) {
        // Steam's own fields take text directly; the clipboard cannot reach
        // them. A terminal without a paste key, such as xterm, is typed into,
        // and so is a streaming client: its computer types a paste itself,
        // and a Linux one loses characters of a long one.
        send.pieces = paste_pieces(editor_.text(), editor_.continues_sent_text());
    } else {
        send.pieces =
            send_pieces(editor_.text(), !output_.single_line_target(), editor_.continues_sent_text());
    }
    if (send.pieces.empty()) {
        return; // Send may wait for phrases that leave the editor blank.
    }
    for (const auto& piece : send.pieces) {
        send.total += counted(piece);
    }
    // A Send that waited for phrases checks this before its first piece.
    send.destination = send_destination_;
    std::cout << "Send started: " << send.total << " characters in " << send.pieces.size()
              << " pieces.\n"
              << std::flush;
    keymap_->cancel_compose();
    editor_.mark_uncertain(0);
    editor_.clear_selection();
    status_.clear();
    sending_ = std::move(send);
    sync_candidates();
    dirty = true;
}

bool App::tick_send(double now) {
    if (!sending_) {
        return false;
    }
    auto& s = *sending_;
    if (s.since < 0) {
        s.since = now;
    }
    const auto& piece = s.pieces[s.next];
    if (piece.kind == SendPiece::Kind::Paste) {
        return tick_paste(now);
    }
    if (!s.in_flight) {
        // A held key could turn letters into shortcuts, and earlier output
        // must arrive first. Every editor key is ignored meanwhile, so this ends.
        if (keyboard_.active() || output_.text_pending()) {
            return false;
        }
        // Hidden or without a target between pieces: stop, as a cancel does
        // mid-piece, rather than retry into whatever takes input next.
        if (!output_.enabled()) {
            stop_send(false);
            return true;
        }
        // Another window took focus: the rest was for the one before.
        if (destination_moved(s.destination)) {
            stop_send(false, true);
            return true;
        }
        if (s.next == 0 && output_.retry_available()) {
            output_.cancel(); // text the main keyboard failed to send stays unsent
        }
        s.completed = output_.completed();
        s.failures = output_.failures();
        const SwipedOutput destination(output_, s.destination, false);
        bool accepted = false;
        switch (piece.kind) {
        case SendPiece::Kind::Text:
        case SendPiece::Kind::Space:
            // Only Send types at the chosen pace; it is reset when Send ends.
            output_.set_character_gap(dictation_gap() / 1000.0);
            accepted = output_.commit_dictation_text(piece.text);
            break;
        case SendPiece::Kind::Break:
            accepted = output_.tap({KEY_LEFTSHIFT, KEY_ENTER});
            break;
        case SendPiece::Kind::Paste:
            break; // tick_paste
        }
        if (!accepted) {
            // A target briefly busy with an earlier request accepts it later.
            if (output_.failures() != s.failures || now - s.since > 2) {
                stop_send(false);
                return true;
            }
            return false;
        }
        s.acknowledged = 0;
        s.since = now;
        s.in_flight = true;
    }
    // The queue stops a piece itself when another window takes focus.
    if (output_.failures() != s.failures) {
        stop_send(true, destination_moved(s.destination));
        return true;
    }
    if (output_.completed() != s.completed) {
        finish_piece(now);
        return true;
    }
    // Desktop Unicode entry can take more than eight seconds per piece.
    // Only new acknowledgements extend the wait, never polling a stalled target.
    if (piece.kind == SendPiece::Kind::Text) {
        if (const auto progress = output_.pending_text_progress(piece.text);
            progress && progress->delivered > s.acknowledged) {
            s.acknowledged = progress->delivered;
            s.since = now;
        }
    }
    if (!output_.text_pending() || now - s.since > 5) {
        stop_send(true, destination_moved(s.destination));
        return true;
    }
    return false;
}

void App::finish_piece(double now) {
    auto& s = *sending_;
    const auto& piece = s.pieces[s.next];
    editor_.erase_front(piece.end - s.sent);
    s.sent = piece.end;
    s.done += counted(piece);
    s.in_flight = false;
    s.since = now;
    if (++s.next == s.pieces.size()) {
        sending_.reset();
        output_.set_character_gap(GamescopeText::default_character_gap);
        finish_sent_draft();
    } else {
        follow_cursor();
    }
}

void App::finish_sent_draft() {
    editor_.clear();
    editor_scroll_ = 0;
    close_dictation();
}

// General → KDE Desktop Unicode: text SteamOS's Desktop cannot take from
// Gamescope is typed as Unicode entry, or pasted through its clipboard.
void App::route_desktop_text() {
    output_.set_desktop_paste(settings_.desktop_unicode_paste ? clipboard() : nullptr);
}
Clipboard::Write App::begin_paste(const std::string& text) {
    // Both clipboards may publish the draft. Only the intended one can
    // acknowledge it, even if focus changes after the shortcut.
    const auto target =
        output_.desktop_focused() ? Clipboard::Target::Desktop : Clipboard::Target::Gamescope;
    return {clipboard()->write_for_desktop(text, output_.desktop_compositor()), target};
}
std::optional<bool> App::paste_ready(Clipboard::Write write) {
    const bool desktop = write.target == Clipboard::Target::Desktop;
    if (desktop != output_.desktop_focused()) {
        return false;
    }
    return desktop ? clipboard()->desktop_result_for(write.number, output_.desktop_compositor())
                   : clipboard()->gamescope_result(write.number);
}
bool App::tap_paste(const std::vector<int>& keys, Clipboard::Write write) {
    return output_.tap(keys, [this, write](bool trigger) {
        if (!paste_ready(write).value_or(false)) {
            return false;
        }
        if (!trigger) {
            return true;
        }
        // A queued chord can outlive its caller. Find its owner by write
        // number instead of retaining a reference to the old Send or phrase.
        const auto boundary = clipboard()->paste_boundary(write);
        if (!boundary) {
            return false;
        }
        if (sending_ && sending_->paste_write == write) {
            sending_->paste_watch.after = *boundary;
        } else if (direct_paste_ && direct_paste_->write == write) {
            direct_paste_->paste_watch.after = *boundary;
        } else {
            return false;
        }
        return true;
    });
}
Clipboard* App::clipboard() {
    if (options_.clipboard) {
        return options_.clipboard;
    }
    if (!clipboard_) {
        clipboard_ = make_clipboard();
    }
    return clipboard_.get();
}

bool App::tick_paste(double now) {
    auto& s = *sending_;
    const auto& piece = s.pieces[s.next];
    auto give_up = [&](const char* key) {
        stop_send(false);
        status_ = tr(key);
        send_status_ = status_;
        return true;
    };
    if (s.paste_stage < 3 && (!output_.enabled() || destination_moved(s.destination))) {
        stop_send(false, destination_moved(s.destination));
        return true;
    }
    switch (s.paste_stage) {
    case 0:
        // As for typing: nothing held, earlier output delivered.
        if (keyboard_.active() || output_.text_pending()) {
            return false;
        }
        if (output_.retry_available()) {
            output_.cancel();
        }
        // Written, never read: the keyboard owns the clipboard with this text.
        s.paste_write = begin_paste(piece.text);
        s.paste_stage = 1;
        s.paste_at = now;
        return false;
    case 1:
        if (const auto owned = paste_ready(s.paste_write)) {
            if (!*owned) {
                return give_up("dictation.send-clipboard-unavailable");
            }
            s.paste_stage = 2;
            s.paste_at = now;
        } else if (now - s.paste_at > 1) {
            return give_up("dictation.send-clipboard-unavailable");
        }
        return false;
    case 2: {
        // Gamescope fetches a new clipboard at once; let that pass, so the
        // next request is the application's paste.
        if (now - s.paste_at < .15) {
            return false;
        }
        if (destination_moved(s.destination)) {
            return give_up(window_paste_status);
        }
        const auto paste = paste_keys();
        if (paste.empty()) {
            return give_up("dictation.send-paste-failed");
        }
        const auto readers = clipboard()->transfers(s.paste_write);
        if (!readers) {
            return give_up("dictation.send-clipboard-unavailable");
        }
        // A clipboard manager that started before Ctrl+V cannot confirm
        // delivery, even if its transfer outlasts the initial 150 ms.
        if (readers->writing) {
            return now - s.paste_at > 2 ? give_up("dictation.send-clipboard-unavailable") : false;
        }
        if (!paste_ready(s.paste_write).value_or(false)) {
            return give_up("dictation.send-clipboard-unavailable");
        }
        s.completed = output_.completed();
        s.failures = output_.failures();
        const SwipedOutput destination(output_, s.destination, false);
        if (!tap_paste(paste, s.paste_write)) {
            return now - s.paste_at > 2 ? give_up("dictation.send-paste-failed") : false;
        }
        s.paste_stage = 3;
        s.in_flight = true; // From here an interrupted paste may have arrived.
        s.paste_at = now;
        return false;
    }
    default:
        if (output_.failures() != s.failures) {
            return give_up("dictation.send-paste-failed");
        }
        switch (s.paste_watch.check(clipboard(), s.paste_write, now, s.paste_at + 2,
                                    output_.text_pending())) {
        case Clipboard::PasteResult::Uncertain:
            stop_send(true);
            return true;
        case Clipboard::PasteResult::NotTaken:
            return give_up("dictation.send-paste-not-taken");
        case Clipboard::PasteResult::Complete:
            s.since = now;
            finish_piece(now);
            return true;
        case Clipboard::PasteResult::Waiting:
            return false;
        }
        return false;
    }
}

void App::stop_send(bool attempted, bool moved) {
    const auto s = std::move(*sending_);
    sending_.reset();
    const auto& piece = s.pieces[s.next];
    if (piece.kind == SendPiece::Kind::Paste && !s.paste_watch.after) {
        attempted = false; // Only modifiers went down.
    }
    std::size_t keep = piece.begin, uncertain = attempted ? piece.end : piece.begin;
    if (attempted && (piece.kind == SendPiece::Kind::Text || piece.kind == SendPiece::Kind::Space)) {
        // A text sent one character at a time reports which characters were
        // acknowledged: only one in flight, such as one that timed out, may
        // have arrived. None is between characters, or before the piece went out.
        const auto mark_suffix = [&](std::size_t remaining, bool in_flight, bool split) {
            // One space in a single-line target represents the entire run
            // of line breaks and spaces in the editor, never just its last byte.
            if (piece.kind == SendPiece::Kind::Space) {
                keep = remaining ? piece.begin : piece.end;
                uncertain = in_flight ? piece.end : keep;
                return;
            }
            keep = piece.end - remaining;
            if (!in_flight || !remaining) {
                uncertain = keep;
            } else if (split || remaining < piece.text.size()) {
                const auto* first = piece.text.c_str() + piece.text.size() - remaining;
                uncertain = keep + static_cast<std::size_t>(g_utf8_next_char(first) - first);
            }
        };
        if (const auto progress = output_.pending_text_progress(piece.text)) {
            // Teardown can retire the transport before we collect the interruption.
            // Acknowledgements already observed for this piece still stand.
            const auto delivered =
                std::min(std::max(progress->delivered, s.acknowledged), counted(piece));
            const auto* first = piece.text.c_str();
            const auto* rest = g_utf8_offset_to_pointer(first, static_cast<glong>(delivered));
            mark_suffix(piece.text.size() - static_cast<std::size_t>(rest - first), progress->uncertain,
                        progress->one_by_one);
        } else if (output_.completed() != s.completed && output_.failures() == s.failures) {
            keep = uncertain = piece.end;
        } else if (const auto rest = output_.retry_text(); !rest.empty() && piece.text.ends_with(rest)) {
            mark_suffix(rest.size(), output_.retry_uncertain(), output_.retry_per_character());
        }
    }
    // The editor keeps what is left, so the queue must not retry it as well.
    output_.cancel();
    output_.set_character_gap(GamescopeText::default_character_gap);
    output_.take_status();
    // The transport can acknowledge the final piece during a focus change,
    // before the queue would normally collect success on the next tick.
    if (keep == piece.end && s.next + 1 == s.pieces.size()) {
        finish_sent_draft();
        return;
    }
    editor_.erase_front(keep - s.sent);
    editor_.mark_uncertain(uncertain - keep);
    // Another window taking focus is said first, in the same message as the rest.
    status_ = tr(moved              ? uncertain > keep ? "dictation.send-stopped-moved-uncertain"
                                                       : "dictation.send-stopped-moved"
                 : uncertain > keep ? "dictation.send-stopped-uncertain"
                                    : "dictation.send-stopped");
    if (moved) {
        // Counts only, never text: what the editor erased, including the
        // piece's acknowledged characters, and what it marked.
        const auto characters = [&](std::size_t from, std::size_t to) -> std::size_t {
            if (from == to) {
                return 0;
            }
            if (piece.kind != SendPiece::Kind::Text) {
                return counted(piece); // only ever whole
            }
            // The first piece also covers trimmed editor whitespace. Only
            // offsets in its transmitted text count toward delivery progress.
            const auto start = piece.end - piece.text.size();
            from = std::max(from, start);
            if (from >= to) {
                return 0;
            }
            return static_cast<std::size_t>(
                g_utf8_strlen(piece.text.c_str() + (from - start), static_cast<gssize>(to - from)));
        };
        std::cout << "Send stopped: another window took focus, "
                  << s.done + characters(piece.begin, keep) << " of " << s.total << " characters sent";
        if (uncertain > keep) {
            std::cout << ", " << characters(keep, uncertain) << " uncertain";
        }
        std::cout << ".\n" << std::flush;
    }
    send_status_ = status_;
    follow_cursor();
    dirty = true;
}

App::EditorCommand App::editor_command(const Key& key, xkb_keysym_t symbol) const {
    switch (symbol) {
    case XKB_KEY_BackSpace:
        return EditorCommand::Backspace;
    case XKB_KEY_Delete:
    case XKB_KEY_KP_Delete:
        return EditorCommand::Delete;
    case XKB_KEY_Return:
    case XKB_KEY_KP_Enter:
        return EditorCommand::Newline;
    case XKB_KEY_Left:
    case XKB_KEY_KP_Left:
        return EditorCommand::Left;
    case XKB_KEY_Right:
    case XKB_KEY_KP_Right:
        return EditorCommand::Right;
    case XKB_KEY_Up:
    case XKB_KEY_KP_Up:
        return EditorCommand::Up;
    case XKB_KEY_Down:
    case XKB_KEY_KP_Down:
        return EditorCommand::Down;
    case XKB_KEY_Home:
    case XKB_KEY_KP_Home:
        return EditorCommand::Home;
    case XKB_KEY_End:
    case XKB_KEY_KP_End:
        return EditorCommand::End;
    case XKB_KEY_Prior:
    case XKB_KEY_KP_Prior:
        return EditorCommand::PageUp;
    case XKB_KEY_Next:
    case XKB_KEY_KP_Next:
        return EditorCommand::PageDown;
    default:
        break;
    }
    // Keys whose keysym the profile does not report, by their physical name.
    static const std::map<std::string, EditorCommand> by_action{
        {"Backspace", EditorCommand::Backspace}, {"Delete", EditorCommand::Delete},
        {"Enter", EditorCommand::Newline},       {"NumpadEnter", EditorCommand::Newline},
        {"ArrowLeft", EditorCommand::Left},      {"ArrowRight", EditorCommand::Right},
        {"ArrowUp", EditorCommand::Up},          {"ArrowDown", EditorCommand::Down},
        {"Home", EditorCommand::Home},           {"End", EditorCommand::End},
        {"PageUp", EditorCommand::PageUp},       {"PageDown", EditorCommand::PageDown}};
    if (symbol == XKB_KEY_NoSymbol) {
        if (const auto it = by_action.find(key.action); it != by_action.end()) {
            return it->second;
        }
    }
    return EditorCommand::None;
}

void App::run_editor_command(EditorCommand command, bool extend) {
    finish_reveal(); // a held key's repeat edits during a late phrase's reveal
    const auto view = geometry();
    const auto area = editor_text_area(view);
    const double content = editor_content_height(view);
    if (command != EditorCommand::Up && command != EditorCommand::Down) {
        editor_goal_x_.reset();
    }
    auto move_to = [&](std::size_t offset) {
        extend ? editor_.select_to(offset) : editor_.set_cursor(offset);
    };
    // Without Shift, Left and Right end a selection at that edge of it on screen.
    auto step = [&](int direction) {
        const auto [first, last] = editor_.selection();
        move_to(!extend && editor_.has_selection() ? editor_selection_edge(view, first, last, direction)
                                                   : editor_move(view, editor_.cursor(), direction));
    };
    switch (command) {
    case EditorCommand::Backspace:
        editor_.backspace();
        break;
    case EditorCommand::Delete:
        editor_.erase_forward();
        break;
    case EditorCommand::Newline:
        if (!editor_.type("\n")) {
            text_refused();
        }
        break;
    case EditorCommand::Left:
        step(-1);
        break;
    case EditorCommand::Right:
        step(1);
        break;
    case EditorCommand::Up:
    case EditorCommand::Down: {
        const auto caret = editor_caret(view, editor_.cursor());
        const double x = editor_goal_x_.value_or(caret.x);
        editor_goal_x_ = x;
        if (command == EditorCommand::Up) {
            move_to(caret.y < 1 ? 0 : editor_index_at(view, x, caret.y - caret.height / 2));
        } else {
            const double y = caret.y + caret.height * 1.5;
            move_to(y >= content ? editor_.text().size() : editor_index_at(view, x, y));
        }
        break;
    }
    case EditorCommand::Home:
        move_to(editor_line(view, editor_.cursor()).first);
        break;
    case EditorCommand::End:
        move_to(editor_line(view, editor_.cursor()).second);
        break;
    case EditorCommand::PageUp:
    case EditorCommand::PageDown: {
        // Pages scroll the view; the cursor stays where it is.
        const double page = command == EditorCommand::PageUp ? -area.height : area.height;
        editor_scroll_ = std::clamp(editor_scroll_ + page, 0.0, std::max(0.0, content - area.height));
        dirty = true;
        return;
    }
    case EditorCommand::None:
        return;
    }
    follow_cursor();
    dirty = true;
}

void App::follow_cursor() {
    if (!dictation_open_) {
        return;
    }
    const auto view = geometry();
    const auto area = editor_text_area(view);
    const auto caret = editor_caret(view, view.dictation->cursor);
    const double content = editor_content_height(view);
    if (caret.y < editor_scroll_) {
        editor_scroll_ = caret.y;
    } else if (caret.y + caret.height > editor_scroll_ + area.height) {
        editor_scroll_ = caret.y + caret.height - area.height;
    }
    editor_scroll_ = std::clamp(editor_scroll_, 0.0, std::max(0.0, content - area.height));
}
} // namespace framekeyboard

#include "framekeyboard/config.hpp"
#include "framekeyboard/bundled.hpp"
#include "framekeyboard/input.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <glib.h>
#include <json-c/json.h>
#include <memory>
#include <set>
#include <stdexcept>
#include <string_view>
#include <unistd.h>

namespace framekeyboard {
namespace {
using Json = std::unique_ptr<json_object, decltype(&json_object_put)>;
constexpr std::size_t max_file_bytes = 1024 * 1024;

Json decode(const std::string& text) {
    if (text.size() > max_file_bytes) {
        throw std::runtime_error("profile exceeds 1 MiB");
    }
    auto* parser = json_tokener_new_ex(32);
    if (!parser) {
        throw std::bad_alloc();
    }
    json_tokener_set_flags(parser, JSON_TOKENER_STRICT | JSON_TOKENER_VALIDATE_UTF8);
    Json value(json_tokener_parse_ex(parser, text.c_str(), static_cast<int>(text.size() + 1)),
               json_object_put);
    const auto error = json_tokener_get_error(parser);
    json_tokener_free(parser);
    if (error != json_tokener_success || !value || !json_object_is_type(value.get(), json_type_object)) {
        throw std::runtime_error("expected a valid JSON object");
    }
    return value;
}
json_object* field(json_object* object, const char* name, json_type type, bool optional = false) {
    json_object* value = nullptr;
    if (!json_object_object_get_ex(object, name, &value)) {
        if (optional) {
            return nullptr;
        }
        throw std::runtime_error(std::string("missing field: ") + name);
    }
    if (!json_object_is_type(value, type)) {
        throw std::runtime_error(std::string("wrong type: ") + name);
    }
    return value;
}
std::string text(json_object* object, const char* name, const std::string& fallback = "",
                 bool optional = false) {
    auto* value = field(object, name, json_type_string, optional);
    if (!value) {
        return fallback;
    }
    std::string result(json_object_get_string(value),
                       static_cast<std::size_t>(json_object_get_string_len(value)));
    if (result.size() > 256 ||
        std::any_of(result.begin(), result.end(), [](unsigned char c) { return c < 32; })) {
        throw std::runtime_error(std::string("invalid text: ") + name);
    }
    return result;
}
double number(json_object* object, const char* name, double low, double high, double fallback = -1) {
    json_object* value = nullptr;
    if (!json_object_object_get_ex(object, name, &value)) {
        if (fallback >= 0) {
            return fallback;
        }
        throw std::runtime_error(std::string("missing field: ") + name);
    }
    if (!json_object_is_type(value, json_type_double) && !json_object_is_type(value, json_type_int)) {
        throw std::runtime_error(std::string("expected number: ") + name);
    }
    const double result = json_object_get_double(value);
    if (!std::isfinite(result) || result < low || result > high) {
        throw std::runtime_error(std::string("out of range: ") + name);
    }
    return result;
}
std::string identifier(json_object* object, const char* name) {
    auto result = text(object, name);
    if (result.empty() || result.size() > 80 ||
        !std::all_of(result.begin(), result.end(), [](unsigned char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                   c == '-' || c == '_';
        })) {
        throw std::runtime_error(std::string("invalid identifier: ") + name);
    }
    return result;
}
void schema(json_object* object) {
    if (json_object_get_int(field(object, "schema_version", json_type_int)) != 1) {
        throw std::runtime_error("unsupported schema_version");
    }
}
std::string read_file(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        throw std::runtime_error("cannot open file");
    }
    std::string data(max_file_bytes + 1, '\0');
    file.read(data.data(), static_cast<std::streamsize>(data.size()));
    data.resize(static_cast<std::size_t>(file.gcount()));
    if (data.size() > max_file_bytes) {
        throw std::runtime_error("file exceeds 1 MiB");
    }
    return data;
}
Color color(json_object* object, const char* name, const std::string& fallback = "") {
    const auto value = text(object, name, fallback, !fallback.empty());
    if (value.size() != 7 || value[0] != '#' ||
        !std::all_of(value.begin() + 1, value.end(), [](unsigned char c) { return std::isxdigit(c); })) {
        throw std::runtime_error(std::string("expected #rrggbb: ") + name);
    }
    const auto packed = std::stoul(value.substr(1), nullptr, 16);
    return {static_cast<double>((packed >> 16) & 255) / 255,
            static_cast<double>((packed >> 8) & 255) / 255, static_cast<double>(packed & 255) / 255};
}
Selection selection(json_object* object, bool favorite = false) {
    const bool has_theme = field(object, "theme", json_type_string, favorite) != nullptr;
    Selection result{identifier(object, "layout"), identifier(object, "language"),
                     has_theme ? identifier(object, "theme") : "graphite"};
    // The Korean 12-key layout (천지인) is gone; its users keep Korean, as
    // two-set on US QWERTY.
    if (result.language == "ko-cheonjiin" || result.layout == "ko-12key") {
        result.layout = "en-us-full";
        result.language = "ko-kr";
    }
    return result;
}

// Scan a directory as a transaction. Duplicate IDs never win by directory order.
template <class Profile, class Parser>
void scan(const fs::path& directory, const std::string& kind,
          std::map<std::string, Profile>& destination, Profiles& catalog, Parser parse) {
    if (directory.empty() || !fs::exists(directory)) {
        return;
    }
    std::map<std::string, std::pair<Profile, std::string>> candidates;
    std::set<std::string> duplicate;
    std::size_t count = 0;
    for (const auto& item : fs::directory_iterator(directory)) {
        if (item.path().extension() != ".json" || !item.is_regular_file()) {
            continue;
        }
        if (++count > 256) {
            throw std::runtime_error("too many profiles in " + directory.string());
        }
        try {
            auto profile = parse(read_file(item.path()));
            auto id = profile.id;
            if (candidates.contains(id)) {
                duplicate.insert(id);
                catalog.errors.push_back(item.path().filename().string() + ": duplicate profile ID " +
                                         id);
            } else {
                candidates.emplace(id, std::make_pair(std::move(profile), item.path().string()));
            }
        } catch (const std::exception& error) {
            catalog.errors.push_back(item.path().filename().string() + ": " + error.what());
        }
    }
    for (auto& [id, candidate] : candidates) {
        if (duplicate.contains(id)) {
            continue;
        }
        destination[id] = std::move(candidate.first);
        catalog.sources[kind + "/" + id] = candidate.second;
    }
}
} // namespace

Layout parse_layout(const std::string& json) {
    auto document = decode(json);
    auto* object = document.get();
    schema(object);
    Layout result;
    result.id = identifier(object, "id");
    result.name = text(object, "name");
    if (field(object, "language", json_type_string, true)) {
        result.language = identifier(object, "language");
    }
    result.width = number(object, "width", 100, 4096);
    result.height = number(object, "height", 100, 2048);
    if (field(object, "latin_layout", json_type_string, true)) {
        result.latin_layout = identifier(object, "latin_layout");
    }
    if (auto* companion = field(object, "companion", json_type_boolean, true)) {
        result.companion = json_object_get_boolean(companion);
    }
    auto* keys = field(object, "keys", json_type_array);
    const auto count = json_object_array_length(keys);
    if (count == 0 || count > 256) {
        throw std::runtime_error("expected 1 to 256 keys");
    }
    std::set<std::string> ids;
    for (std::size_t i = 0; i < count; ++i) {
        auto* entry = json_object_array_get_idx(keys, i);
        Key key;
        key.id = identifier(entry, "id");
        key.label = text(entry, "label");
        key.secondary_label = text(entry, "secondary_label", "", true);
        const auto icon = text(entry, "icon", "", true);
        if (icon == "copy") {
            key.icon = Icon::Copy;
        } else if (icon == "cut") {
            key.icon = Icon::Cut;
        } else if (icon == "paste") {
            key.icon = Icon::Paste;
        } else if (icon == "steam-frame") {
            key.icon = Icon::SteamFrame;
        } else if (icon == "steam-os") {
            key.icon = Icon::SteamOS;
        } else if (icon == "backspace") {
            key.icon = Icon::Backspace;
        } else if (icon == "delete-left") {
            key.icon = Icon::DeleteLeft;
        } else if (icon == "emoji") {
            key.icon = Icon::Emoji;
        } else if (icon == "mic") {
            key.icon = Icon::Mic;
        } else if (icon == "space") {
            key.icon = Icon::Space;
        } else if (icon == "enter") {
            key.icon = Icon::Enter;
        } else if (!icon.empty()) {
            throw std::runtime_error("unknown key icon");
        }
        key.bounds = {number(entry, "x", 0, result.width), number(entry, "y", 0, result.height),
                      number(entry, "width", 8, result.width),
                      number(entry, "height", 8, result.height)};
        auto* action = field(entry, "action", json_type_object);
        const auto kind = text(action, "kind");
        key.action = text(action, "value");
        if (kind == "key" && key_code(key.action) > 0) {
            key.action_kind = ActionKind::Key;
        } else if (kind == "shortcut" &&
                   (key.action == "copy" || key.action == "cut" || key.action == "paste")) {
            key.action_kind = ActionKind::Shortcut;
        } else if (kind == "flick" && !key.action.empty() && key.action.size() <= 32) {
            key.action_kind = ActionKind::Flick;
        } else if (kind == "emoji" && key.action == "picker") {
            key.action_kind = ActionKind::Emoji;
        } else if (kind == "dictation" && key.action == "mic") {
            key.action_kind = ActionKind::Dictation;
        } else {
            throw std::runtime_error("unknown key action");
        }
        if (auto* sticky = field(entry, "sticky", json_type_boolean, true)) {
            key.sticky = json_object_get_boolean(sticky);
        }
        if (!ids.insert(key.id).second) {
            throw std::runtime_error("duplicate key ID");
        }
        const auto& r = key.bounds;
        if (r.x + r.width > result.width + .001 || r.y + r.height > result.height + .001) {
            throw std::runtime_error("key outside layout bounds");
        }
        for (const auto& other : result.keys) {
            const auto& b = other.bounds;
            if (std::min(r.x + r.width, b.x + b.width) - std::max(r.x, b.x) > .001 &&
                std::min(r.y + r.height, b.y + b.height) - std::max(r.y, b.y) > .001) {
                throw std::runtime_error("overlapping key bounds");
            }
        }
        result.keys.push_back(std::move(key));
    }
    return result;
}
Theme parse_theme(const std::string& json) {
    auto document = decode(json);
    auto* o = document.get();
    schema(o);
    Theme t;
    t.id = identifier(o, "id");
    t.name = text(o, "name");
    t.surface = color(o, "surface");
    t.top = color(o, "key_top");
    t.middle = color(o, "key_middle");
    t.bottom = color(o, "key_bottom");
    t.side_top = color(o, "key_side_top");
    t.side_bottom = color(o, "key_side_bottom");
    t.legend = color(o, "legend");
    t.hover = color(o, "hover", "#969ba3");
    t.latched = color(o, "latched", "#517ca6");
    t.disabled = color(o, "disabled", "#46494d");
    auto optional_color = [&](const char* name, Color fallback) {
        return field(o, name, json_type_string, true) ? color(o, name) : fallback;
    };
    // Light amber and coral read on dark cards; a light theme's dark legend
    // calls for deeper ones.
    const bool light_legend = .2126 * t.legend.r + .7152 * t.legend.g + .0722 * t.legend.b > .5;
    t.warning = optional_color("warning", light_legend ? Color{.96, .72, .35} : Color{.5, .3, 0});
    t.error = optional_color("error", light_legend ? Color{.95, .48, .42} : Color{.66, .21, .16});
    // The deep amber that keeps notice text readable on a light theme is as
    // dark as its legend, so a thin icon stroke would not stand out. A light
    // theme's icons take a saturated orange instead, still 3:1 on its keycaps.
    t.alert = optional_color("alert", light_legend ? t.warning : Color{.85, .42, .02});
    t.latched_top = optional_color("latched_top", t.latched);
    t.latched_bottom = optional_color("latched_bottom", t.latched);
    t.latched_legend = optional_color("latched_legend", t.legend);
    t.latched_finish = text(o, "latched_finish", "flat", true);
    if (t.latched_finish != "flat" && t.latched_finish != "neon") {
        throw std::runtime_error("latched_finish must be flat or neon");
    }
    if (field(o, "edge", json_type_string, true)) {
        t.edge = color(o, "edge");
    }
    if (t.edge || field(o, "edge_hover", json_type_string, true)) {
        t.edge_hover = optional_color("edge_hover", t.edge.value_or(t.legend));
    }
    if (field(o, "pressed", json_type_string, true)) {
        t.pressed = color(o, "pressed");
    }
    // The gradient's ends are used only with a pressed color.
    t.pressed_top = optional_color("pressed_top", t.pressed.value_or(t.legend));
    t.pressed_bottom = optional_color("pressed_bottom", t.pressed.value_or(t.legend));
    t.pressed_legend = optional_color("pressed_legend", t.legend);
    auto maybe_color = [&](const char* name) -> std::optional<Color> {
        if (field(o, name, json_type_string, true)) {
            return color(o, name);
        }
        return std::nullopt;
    };
    t.trail = maybe_color("trail");
    t.comet = maybe_color("comet");
    t.comet_head = maybe_color("comet_head");
    t.comet_tail = maybe_color("comet_tail");
    t.surface_radius = number(o, "surface_radius", 0, 40);
    t.radius = number(o, "key_radius", 0, 25);
    t.depth = number(o, "key_depth", 0, 15);
    t.travel = number(o, "key_press_travel", 0, t.depth);
    t.duration_ms = number(o, "press_duration_ms", 0, 500);
    t.font_size = number(o, "font_size", 8, 48, 20);
    t.small_font_size = number(o, "small_font_size", 8, 30, 13);
    t.padding = number(o, "padding", 4, 60, 20);
    return t;
}
Language parse_language(const std::string& json) {
    auto document = decode(json);
    auto* o = document.get();
    schema(o);
    Language l;
    l.id = identifier(o, "id");
    l.name = text(o, "name");
    l.native_name = text(o, "native_name", l.name, true);
    l.short_name = text(o, "short_name", "", true);
    l.locale = text(o, "locale");
    l.input_method = text(o, "input_method", "xkb", true);
    if (l.input_method != "xkb" && l.input_method != "japanese-romaji" &&
        l.input_method != "japanese-kana" && l.input_method != "japanese-flick" &&
        l.input_method != "korean-2set" && l.input_method != "chinese-pinyin-simplified" &&
        l.input_method != "chinese-pinyin-traditional" && l.input_method != "chinese-zhuyin" &&
        l.input_method != "chinese-cangjie" && l.input_method != "chinese-quick") {
        throw std::runtime_error("unsupported input method");
    }
    auto read_kana = [&](const char* field_name, auto& map) {
        if (auto* entries = field(o, field_name, json_type_object, true)) {
            json_object_object_foreach(entries, key, value) {
                (void)value;
                const auto kana = text(entries, key);
                if (kana.empty() || kana.size() > 12) {
                    throw std::runtime_error("invalid kana mapping");
                }
                map[key] = kana;
            }
        }
    };
    read_kana("kana", l.kana);
    read_kana("kana_shift", l.kana_shift);
    read_kana("composition_keys", l.composition_keys);
    read_kana("composition_shift", l.composition_shift);
    auto read_punctuation = [&](const char* field_name, auto& map) {
        auto* entries = field(o, field_name, json_type_object, true);
        if (!entries) {
            return;
        }
        if (!l.input_method.starts_with("chinese-")) {
            throw std::runtime_error("punctuation needs a Chinese input method");
        }
        json_object_object_foreach(entries, key, value) {
            std::vector<std::string> texts;
            if (json_object_is_type(value, json_type_string)) {
                texts.push_back(text(entries, key));
            } else if (json_object_is_type(value, json_type_array) &&
                       json_object_array_length(value) == 2) {
                for (std::size_t i = 0; i < 2; ++i) {
                    auto* item = json_object_array_get_idx(value, i);
                    if (!json_object_is_type(item, json_type_string)) {
                        throw std::runtime_error("invalid punctuation mapping");
                    }
                    texts.emplace_back(json_object_get_string(item));
                }
            }
            if (texts.empty() || !key_code(key) ||
                std::any_of(texts.begin(), texts.end(), [](const std::string& t) {
                    return t.empty() || t.size() > 12 ||
                           std::any_of(t.begin(), t.end(), [](unsigned char c) { return c < 32; });
                })) {
                throw std::runtime_error("invalid punctuation mapping");
            }
            map[key] = std::move(texts);
        }
    };
    read_punctuation("punctuation", l.punctuation);
    read_punctuation("punctuation_shift", l.punctuation_shift);
    l.latin_toggle = text(o, "latin_toggle", "", true);
    if (!l.latin_toggle.empty() && (l.input_method != "korean-2set" || !key_code(l.latin_toggle))) {
        throw std::runtime_error("latin_toggle needs two-set Korean and a key action name");
    }
    if (l.input_method == "japanese-kana" && l.kana.empty()) {
        throw std::runtime_error("direct Kana needs a kana mapping");
    }
    auto read_flick = [&](const char* name, std::map<std::string, FlickKey>& table) {
        auto* slots = field(o, name, json_type_object, true);
        if (!slots) {
            return;
        }
        auto short_text = [](json_object* object, const char* name, bool optional) {
            auto value = text(object, name, "", optional);
            if ((!optional && value.empty()) || value.size() > 16) {
                throw std::runtime_error("invalid flick text");
            }
            return value;
        };
        json_object_object_foreach(slots, slot, value) {
            if (!json_object_is_type(value, json_type_object) || std::string(slot).empty() ||
                std::string(slot).size() > 32 || table.size() >= 32) {
                throw std::runtime_error("invalid flick key");
            }
            FlickKey key;
            auto* taps = field(value, "tap", json_type_array);
            if (json_object_array_length(taps) == 0 || json_object_array_length(taps) > 16) {
                throw std::runtime_error("expected 1 to 16 flick taps");
            }
            for (std::size_t i = 0; i < json_object_array_length(taps); ++i) {
                auto* tap = json_object_array_get_idx(taps, i);
                if (!json_object_is_type(tap, json_type_string) ||
                    json_object_get_string_len(tap) == 0 || json_object_get_string_len(tap) > 16) {
                    throw std::runtime_error("invalid flick text");
                }
                key.tap.emplace_back(json_object_get_string(tap));
            }
            key.left = short_text(value, "left", true);
            key.up = short_text(value, "up", true);
            key.right = short_text(value, "right", true);
            key.down = short_text(value, "down", true);
            table.emplace(slot, std::move(key));
        }
    };
    read_flick("flick", l.flick);
    read_flick("flick_digits", l.flick_digits);
    // Digits reuse the kana slots, so a layout serving one serves both.
    if (!l.flick_digits.empty() &&
        (l.input_method != "japanese-flick" || l.flick_digits.size() != l.flick.size() ||
         !std::all_of(l.flick_digits.begin(), l.flick_digits.end(),
                      [&](const auto& item) { return l.flick.contains(item.first); }))) {
        throw std::runtime_error("flick_digits needs Japanese flick and the same slots as flick");
    }
    if ((l.input_method == "japanese-flick") != !l.flick.empty()) {
        throw std::runtime_error("flick input needs a flick mapping, and only it uses one");
    }
    auto* map = field(o, "keymap", json_type_object);
    l.rules = text(map, "rules");
    l.model = text(map, "model");
    l.keymap = text(map, "layout");
    l.variant = text(map, "variant");
    // v1 has one active XKB group. Multi-group/IME profiles need a separate backend.
    if (l.keymap.empty() || l.keymap.find(',') != std::string::npos) {
        throw std::runtime_error("expected a single XKB layout");
    }
    auto* options = field(map, "options", json_type_array);
    if (json_object_array_length(options) != 0) {
        throw std::runtime_error("XKB options are not supported in v1");
    }
    auto* legends = field(o, "legends", json_type_object);
    if (text(legends, "source") != "keymap") {
        throw std::runtime_error("unsupported legend source");
    }
    auto* overrides = field(legends, "overrides", json_type_object);
    json_object_object_foreach(overrides, key, value) {
        (void)value;
        l.overrides[key] = text(overrides, key);
    }
    auto* fonts = field(o, "font_families", json_type_array);
    if (json_object_array_length(fonts) == 0 || json_object_array_length(fonts) > 8) {
        throw std::runtime_error("expected 1 to 8 font families");
    }
    for (std::size_t i = 0; i < json_object_array_length(fonts); ++i) {
        auto* font = json_object_array_get_idx(fonts, i);
        if (!json_object_is_type(font, json_type_string) || json_object_get_string_len(font) > 80) {
            throw std::runtime_error("invalid font family");
        }
        if (!l.font.empty()) {
            l.font += ',';
        }
        l.font += json_object_get_string(font);
    }
    if (auto* required = field(o, "required_keys", json_type_array, true)) {
        if (json_object_array_length(required) > 128) {
            throw std::runtime_error("too many required keys");
        }
        for (std::size_t i = 0; i < json_object_array_length(required); ++i) {
            auto* value = json_object_array_get_idx(required, i);
            if (!json_object_is_type(value, json_type_string)) {
                throw std::runtime_error("required key must be a string");
            }
            std::string name = json_object_get_string(value);
            if (!key_code(name)) {
                throw std::runtime_error("unknown required key");
            }
            l.required_keys.push_back(name);
        }
    }
    if (auto* dictation = field(o, "dictation", json_type_object, true)) {
        l.dictation_language = text(dictation, "language");
        if (l.dictation_language.size() < 2 || l.dictation_language.size() > 3 ||
            !std::all_of(l.dictation_language.begin(), l.dictation_language.end(),
                         [](char c) { return c >= 'a' && c <= 'z'; })) {
            throw std::runtime_error("dictation language must be a Whisper language code");
        }
        l.dictation_script = text(dictation, "script", "", true);
        if (!l.dictation_script.empty() &&
            (l.dictation_language != "zh" ||
             (l.dictation_script != "Hans" && l.dictation_script != "Hant"))) {
            throw std::runtime_error("dictation script must be Hans or Hant for zh");
        }
        // The prompt shares Whisper's 200 code points with the editor's context.
        l.dictation_prompt = text(dictation, "prompt", "", true);
        // Both scripts use zh. Carry the profile's writing system to Whisper
        // even when a custom profile leaves its optional prompt unspecified.
        if (l.dictation_prompt.empty() && !l.dictation_script.empty()) {
            l.dictation_prompt = l.dictation_script == "Hant" ? "好的，沒問題。" : "好的，没问题。";
        }
        if (!g_utf8_validate(l.dictation_prompt.c_str(), static_cast<gssize>(l.dictation_prompt.size()),
                             nullptr) ||
            static_cast<std::size_t>(g_utf8_strlen(l.dictation_prompt.c_str(), -1)) >
                max_dictation_prompt) {
            throw std::runtime_error("dictation prompt must be UTF-8 of at most 60 characters");
        }
    }
    if (auto* swipe = field(o, "swipe", json_type_object, true)) {
        // Swipe needs letters it can send as text or Pinyin for the composer.
        if (l.input_method != "xkb" && !l.input_method.starts_with("chinese-pinyin-")) {
            throw std::runtime_error("swipe typing needs an xkb or Pinyin input method");
        }
        l.swipe_lexicon = identifier(swipe, "lexicon");
        if (auto* replace = field(swipe, "replace", json_type_object, true)) {
            json_object_object_foreach(replace, from, to) {
                if (!*from || !json_object_is_type(to, json_type_string)) {
                    throw std::runtime_error("invalid swipe spelling");
                }
                l.swipe_replace[from] = json_object_get_string(to);
            }
        }
    }
    LanguageMap check(l);
    return l;
}
fs::path default_config_dir() {
    if (const char* base = std::getenv("XDG_CONFIG_HOME");
        base && *base && fs::path(base).is_absolute()) {
        return fs::path(base) / "framekeyboard";
    }
    if (const char* home = std::getenv("HOME")) {
        return fs::path(home) / ".config/framekeyboard";
    }
    throw std::runtime_error("HOME is unset; pass --config-dir");
}
Profiles load_profiles(const fs::path& data_dir, const fs::path& user_dir, const Profiles* previous) {
    Profiles p;
    // Each bundled file unzipped as it is parsed; only the parsed profile stays (R436).
    for (const auto& resource : bundled::resources()) {
        if (resource.kind != "layouts" && resource.kind != "languages" && resource.kind != "themes") {
            continue;
        }
        const std::string json = bundled::text(resource);
        if (resource.kind == "layouts") {
            auto v = parse_layout(json);
            p.layouts[v.id] = std::move(v);
        }
        if (resource.kind == "languages") {
            auto v = parse_language(json);
            p.languages[v.id] = std::move(v);
        }
        if (resource.kind == "themes") {
            auto v = parse_theme(json);
            p.themes[v.id] = std::move(v);
        }
    }
    for (const auto& directory : {data_dir, user_dir}) {
        if (directory.empty()) {
            continue;
        }
        // Seed each source from its own last valid files, after lower-priority
        // sources. A malformed user override must not revert to a bundled file.
        if (previous) {
            for (const auto& [key, path] : previous->sources) {
                const auto slash = key.find('/');
                const auto kind = key.substr(0, slash), id = key.substr(slash + 1);
                if (!fs::exists(path) || fs::path(path).parent_path() != directory / kind) {
                    continue;
                }
                if (kind == "layouts") {
                    p.layouts[id] = previous->layouts.at(id);
                }
                if (kind == "languages") {
                    p.languages[id] = previous->languages.at(id);
                }
                if (kind == "themes") {
                    p.themes[id] = previous->themes.at(id);
                }
                p.sources[key] = path;
            }
        }
        try {
            scan(directory / "layouts", "layouts", p.layouts, p, parse_layout);
            scan(directory / "languages", "languages", p.languages, p, parse_language);
            scan(directory / "themes", "themes", p.themes, p, parse_theme);
        } catch (const std::exception& error) {
            p.errors.push_back(error.what());
        }
    }
    return p;
}
namespace {
// The on-device models, as the helper names them (dictation_helper.py, MODELS):
// the file used and the download size in bytes.
// The 4-bit model downloads the 488 MB f16 file and is made on the device.
struct DeviceModel {
    const char *name, *file;
    int bytes, kept_bytes;
};
constexpr DeviceModel device_models[]{{"small-q8_0", "ggml-small-q8_0.bin", 264464607, 264464607},
                                      {"small-q5_1", "ggml-small-q5_1.bin", 190085487, 190085487},
                                      {"small-q4_0", "ggml-small-q4_0.bin", 487601967, 145458015}};
const DeviceModel* device_model(const std::string& model) {
    for (const auto& entry : device_models) {
        if (model == entry.name) {
            return &entry;
        }
    }
    return nullptr;
}
} // namespace
bool valid_device_model(const std::string& model) {
    return device_model(model) != nullptr;
}
std::string device_model_file(const std::string& model) {
    const auto* entry = device_model(model);
    return entry ? entry->file : "";
}
int device_model_bytes(const std::string& model) {
    const auto* entry = device_model(model);
    return entry ? entry->bytes : 0;
}
int device_model_kept_bytes(const std::string& model) {
    const auto* entry = device_model(model);
    return entry ? entry->kept_bytes : 0;
}
bool valid_background_surface(const std::string& surface) {
    return surface == "visible" || surface == "semi-transparent" || surface == "invisible" ||
           surface == "disabled";
}
bool valid_haptic_sounds(const std::string& sounds) {
    return sounds == "off" || sounds == "press" || sounds == "release" || sounds == "both";
}
bool valid_haptic_effect(const std::string& effect) {
    return effect.size() == 1 && effect[0] >= 'a' && effect[0] <= 'f';
}
bool valid_haptic_volume(int volume) {
    return volume == 25 || volume == 50 || volume == 75 || volume == 100;
}
bool valid_key_flick_distance(double distance) {
    return distance == .5 || distance == 1 || distance == 1.5 || distance == 2;
}
namespace {
std::string_view server_without_scheme(std::string_view address) {
    if (address.starts_with("https://")) {
        return address.substr(8);
    }
    return address.starts_with("http://") ? address.substr(7) : address;
}
// Only accept ordinary dotted decimal when the resolver could interpret a
// host as an IPv4 number. Legacy forms include octal, hex and shortened IPs.
bool valid_ipv4_or_name(const std::string& host) {
    in_addr address{};
    if (inet_pton(AF_INET, host.c_str(), &address) == 1) {
        return true;
    }
    return host.find_first_not_of("0123456789.") != std::string::npos &&
           !inet_aton(host.c_str(), &address);
}
bool valid_server_authority(const std::string& server) {
    std::string host = server, port;
    if (server.starts_with('[')) {
        const auto close = server.find(']');
        if (close == std::string::npos) {
            return false;
        }
        host = server.substr(1, close - 1);
        const auto rest = server.substr(close + 1);
        if (!rest.empty() && (rest[0] != ':' || rest.size() == 1)) {
            return false;
        }
        port = rest.empty() ? "" : rest.substr(1);
        // The zone selects a local interface. Check its syntax independently
        // of GLib's version and which interfaces are up while loading settings.
        if (const auto percent = host.find('%'); percent != std::string::npos) {
            const auto zone = host.substr(percent + 1);
            if (zone.empty() || zone.size() > 15 || zone == "." || zone == ".." ||
                !std::all_of(zone.begin(), zone.end(), [](char c) {
                    return g_ascii_isalnum(c) || c == '_' || c == '-' || c == '.';
                })) {
                return false;
            }
            host.resize(percent);
        }
        if (host.find(':') == std::string::npos || !g_hostname_is_ip_address(host.c_str())) {
            return false;
        }
    } else {
        if (const auto colon = server.find(':'); colon != std::string::npos) {
            host = server.substr(0, colon);
            port = server.substr(colon + 1);
            if (port.empty()) {
                return false;
            }
        }
        if (host.empty() || host.size() > 253 || !valid_ipv4_or_name(host) ||
            !std::all_of(host.begin(), host.end(),
                         [](char c) { return g_ascii_isalnum(c) || c == '.' || c == '-'; })) {
            return false;
        }
    }
    if (!port.empty()) {
        if (port.size() > 5 ||
            !std::all_of(port.begin(), port.end(), [](char c) { return g_ascii_isdigit(c); }) ||
            std::stoi(port) < 1 || std::stoi(port) > 65535) {
            return false;
        }
    }
    return true;
}
} // namespace
bool valid_dictation_server(const std::string& address) {
    // Match the helper's server syntax. A path is allowed, but credentials,
    // query strings and fragments must not end up in the recent server list.
    if (address.size() > 256) {
        return false;
    }
    const auto endpoint = server_without_scheme(address);
    const auto slash = endpoint.find('/');
    if (slash != std::string_view::npos) {
        const auto path = endpoint.substr(slash);
        if (!std::all_of(path.begin(), path.end(), [](char c) {
                return g_ascii_isalnum(c) || c == '/' || c == '-' || c == '.' || c == '_' || c == '~';
            })) {
            return false;
        }
    }
    return valid_server_authority(std::string(endpoint.substr(0, slash)));
}
bool local_dictation_server(const std::string& server) {
    const auto rest = server_without_scheme(server);
    std::string host(rest.substr(0, rest.find('/')));
    if (host.starts_with('[')) {
        host = host.substr(1, host.find_first_of("%]") - 1);
    } else if (const auto colon = host.find(':'); colon != std::string::npos) {
        host = host.substr(0, colon);
    }
    std::transform(host.begin(), host.end(), host.begin(), [](char c) { return g_ascii_tolower(c); });
    if (host.find(':') != std::string::npos) {
        // IPv6: loopback, unique local fc00::/7 and link-local fe80::/10.
        return host == "::1" || host.starts_with("fc") || host.starts_with("fd") ||
               host.starts_with("fe8") || host.starts_with("fe9") || host.starts_with("fea") ||
               host.starts_with("feb");
    }
    unsigned char octets[4]{};
    if (inet_pton(AF_INET, host.c_str(), octets) == 1) {
        const int a = octets[0], b = octets[1];
        return a == 10 || a == 127 || (a == 192 && b == 168) || (a == 172 && b >= 16 && b <= 31) ||
               (a == 169 && b == 254) || (a == 100 && b >= 64 && b <= 127);
    }
    if (!valid_ipv4_or_name(host)) {
        return false;
    }
    if (host.find('.') == std::string::npos) {
        return true; // a single-label name only resolves locally
    }
    for (const char* suffix : {".local", ".lan", ".home", ".home.arpa", ".internal", ".ts.net"}) {
        if (host.ends_with(suffix)) {
            return true;
        }
    }
    return false;
}
namespace {
// An older profile could override a dormant server with a different URL.
// Require an explicit server choice before sending any speech in that case.
bool has_retired_destination(json_object* document) {
    json_object* value = nullptr;
    return json_object_object_get_ex(document, "dictation_url", &value) &&
           (!json_object_is_type(value, json_type_string) || json_object_get_string_len(value) != 0);
}
} // namespace
Settings load_settings(const fs::path& user_dir, std::vector<std::string>& errors,
                       std::vector<std::string>* field_errors) {
    auto& field_problems = field_errors ? *field_errors : errors;
    Settings settings;
    const auto path = user_dir / "config.json";
    if (!fs::exists(path)) {
        return settings;
    }
    try {
        auto document = decode(read_file(path));
        schema(document.get());
        settings.active = selection(field(document.get(), "active", json_type_object));
        // Parse each optional field independently so saving a fallback cannot
        // overwrite valid neighboring preferences, and a value of the wrong
        // type resets only its own option to its default.
        auto optional_field = [&](const char* name, auto read) {
            try {
                read();
                return true;
            } catch (const std::exception& error) {
                field_problems.push_back("config.json: " + std::string(name) + ": " + error.what());
                return false;
            }
        };
        auto optional_text = [&](const char* name, std::string& destination, auto valid,
                                 const char* expected) {
            return optional_field(name, [&] {
                const auto value = text(document.get(), name, destination, true);
                if (!valid(value)) {
                    throw std::runtime_error(expected);
                }
                destination = value;
            });
        };
        auto optional_boolean = [&](const char* name, bool& destination) {
            optional_field(name, [&] {
                if (auto* value = field(document.get(), name, json_type_boolean, true)) {
                    destination = json_object_get_boolean(value);
                }
            });
        };
        optional_boolean("remember_last_language", settings.remember_last_language);
        optional_boolean("pinned", settings.pinned);
        optional_boolean("passthrough", settings.passthrough);
        optional_boolean("keep_open", settings.keep_open);
        optional_boolean("num_lock", settings.num_lock);
        optional_boolean("hide_numpad", settings.hide_numpad);
        optional_boolean("hover_fade", settings.hover_fade);
        optional_boolean("curved_keyboard", settings.curved_keyboard);
        optional_boolean("use_drag_to_move", settings.use_drag_to_move);
        optional_boolean("auto_leveling", settings.auto_leveling);
        optional_boolean("vibration", settings.vibration);
        optional_boolean("replace_native_keyboard", settings.replace_native_keyboard);
        optional_boolean("start_with_steamos", settings.start_with_steamos);
        optional_boolean("streaming_support", settings.streaming_support);
        optional_boolean("swipe_typing", settings.swipe_typing);
        optional_boolean("typing_suggestions", settings.typing_suggestions);
        optional_boolean("key_flicks", settings.key_flicks);
        optional_boolean("swipe_auto_space", settings.swipe_auto_space);
        optional_boolean("swipe_backspace_word", settings.swipe_backspace_word);
        optional_boolean("swipe_switch", settings.swipe_switch);
        optional_boolean("haptic_sounds_switch", settings.haptic_sounds_switch);
        optional_boolean("key_flicks_switch", settings.key_flicks_switch);
        optional_boolean("emoji_close_on_select", settings.emoji_close_on_select);
        optional_boolean("extended_key_collision", settings.extended_key_collision);
        optional_boolean("flick_only", settings.flick_only);
        optional_boolean("flick_katakana", settings.flick_katakana);
        optional_boolean("focus_tooltip", settings.focus_tooltip);
        optional_boolean("desktop_unicode_paste", settings.desktop_unicode_paste);
        optional_boolean("developer_options", settings.developer_options);
        if (!optional_text(
                "dictation", settings.dictation,
                [](const auto& value) {
                    return value == "off" || value == "server" || value == "device";
                },
                "must be \"off\", \"server\" or \"device\"; dictation is off")) {
            settings.dictation = "off";
        }
        // An unusable address blocks new requests like an empty one. Keep
        // the mode so Reload can finish a phrase already in the editor.
        optional_text(
            "dictation_server", settings.dictation_server,
            [](const auto& value) { return value.empty() || valid_dictation_server(value); },
            "expected a host, IP address or HTTP(S) server URL");
        optional_field("dictation_model", [&] {
            settings.dictation_model = text(document.get(), "dictation_model", "", true);
        });
        optional_text("dictation_device_model", settings.dictation_device_model, valid_device_model,
                      "must be an on-device model; it is small-q8_0");
        optional_boolean("dictation_fallback", settings.dictation_fallback);
        optional_field("dictation_server_source", [&] {
            settings.dictation_server_by_shell =
                text(document.get(), "dictation_server_source", "user", true) == "shell";
        });
        if (has_retired_destination(document.get())) {
            settings.dictation_server.clear();
            settings.dictation_server_by_shell = false;
        }
        try {
            // A bad value fails on its own, leaving the case visible.
            settings.background_surface = text(document.get(), "background_surface", "visible", true);
            if (!valid_background_surface(settings.background_surface)) {
                throw std::runtime_error("bad value");
            }
        } catch (const std::exception&) {
            field_problems.push_back(
                "config.json: background_surface must be \"visible\", "
                "\"semi-transparent\", \"invisible\" or \"disabled\"; the background "
                "is visible");
            settings.background_surface = "visible";
        }
        try {
            settings.haptic_sounds = text(document.get(), "haptic_sounds", "off", true);
            if (!valid_haptic_sounds(settings.haptic_sounds)) {
                throw std::runtime_error("bad value");
            }
        } catch (const std::exception&) {
            field_problems.push_back("config.json: haptic_sounds must be \"off\", \"press\", "
                                     "\"release\" or \"both\"; they are off");
            settings.haptic_sounds = "off";
        }
        try {
            settings.haptic_effect = text(document.get(), "haptic_effect", "e", true);
            if (!valid_haptic_effect(settings.haptic_effect)) {
                throw std::runtime_error("bad value");
            }
        } catch (const std::exception&) {
            field_problems.push_back("config.json: haptic_effect must be \"a\" to \"f\"; it is \"e\"");
            settings.haptic_effect = "e";
        }
        try {
            if (auto* volume = field(document.get(), "haptic_volume", json_type_int, true)) {
                settings.haptic_volume = json_object_get_int(volume);
                if (!valid_haptic_volume(settings.haptic_volume)) {
                    throw std::runtime_error("bad value");
                }
            }
        } catch (const std::exception&) {
            field_problems.push_back("config.json: haptic_volume must be 25, 50, 75 or 100; it is 75");
            settings.haptic_volume = 75;
        }
        try {
            if (json_object_object_get_ex(document.get(), "key_flick_distance", nullptr)) {
                settings.key_flick_distance = number(document.get(), "key_flick_distance", .5, 2);
                if (!valid_key_flick_distance(settings.key_flick_distance)) {
                    throw std::runtime_error("bad value");
                }
            }
        } catch (const std::exception&) {
            field_problems.push_back(
                "config.json: key_flick_distance must be 0.5, 1, 1.5 or 2; it is 1");
            settings.key_flick_distance = 1;
        }
        optional_field("dictation_send_gap_ms", [&] {
            if (auto* gap = field(document.get(), "dictation_send_gap_ms", json_type_int, true)) {
                const auto value = json_object_get_int(gap);
                if (value != 10 && value != 20 && value != 30 && value != 40) {
                    throw std::runtime_error("must be 10, 20, 30 or 40; it is 20 ms");
                }
                settings.dictation_send_gap = value;
            }
        });
        optional_field("pc_dictation_gap_ms", [&] {
            if (auto* gap = field(document.get(), "pc_dictation_gap_ms", json_type_int, true)) {
                const int value = json_object_get_int(gap);
                if (value >= 0 && value <= 40 && value % 10 == 0) {
                    settings.pc_dictation_gap = value;
                }
            }
        });
        optional_boolean("dictation_send_paste", settings.dictation_send_paste);
        optional_boolean("dictation_direct", settings.dictation_direct);
        optional_boolean("shortcuts", settings.shortcuts);
        optional_boolean("shortcuts_switch", settings.shortcuts_switch);
        optional_boolean("hide_empty_profiles", settings.hide_empty_profiles);
        optional_field("dictation_recent_servers", [&] {
            // Only a convenience list: unusable entries are skipped quietly.
            if (auto* recent =
                    field(document.get(), "dictation_recent_servers", json_type_array, true)) {
                for (std::size_t i = 0; i < json_object_array_length(recent) &&
                                        settings.dictation_recent_servers.size() < 5;
                     ++i) {
                    auto* item = json_object_array_get_idx(recent, i);
                    if (json_object_is_type(item, json_type_string) &&
                        valid_dictation_server(json_object_get_string(item))) {
                        settings.dictation_recent_servers.push_back(json_object_get_string(item));
                    }
                }
            }
        });
        if (auto* favorites = field(document.get(), "favorites", json_type_array, true)) {
            if (json_object_array_length(favorites) > 32) {
                throw std::runtime_error("too many favorites");
            }
            settings.favorites.clear();
            for (std::size_t i = 0; i < json_object_array_length(favorites); ++i) {
                auto* item = json_object_array_get_idx(favorites, i);
                settings.favorites.push_back(
                    {identifier(item, "id"), text(item, "name"), selection(item, true)});
            }
        }
        if (settings.remember_last_language) {
            optional_field("remembered_language", [&] {
                auto* item = field(document.get(), "remembered_language", json_type_object, true);
                if (!item) {
                    return;
                }
                LanguagePair pair{identifier(item, "layout"), identifier(item, "language")};
                if (!pair.matches(settings.active) &&
                    std::any_of(settings.favorites.begin(), settings.favorites.end(),
                                [&](const Favorite& f) { return pair.matches(f.selection); })) {
                    settings.remembered_language = std::move(pair);
                }
            });
        }
    } catch (const std::exception& error) {
        errors.push_back("config.json: " + std::string(error.what()));
        settings = {};
    }
    return settings;
}
void validate_selection_profiles(const Profiles& profiles, const Selection& s) {
    if (!profiles.layouts.contains(s.layout) || !profiles.languages.contains(s.language) ||
        !profiles.themes.contains(s.theme)) {
        throw std::runtime_error("selected profile is unavailable");
    }
    const auto& layout = profiles.layouts.at(s.layout);
    const auto& language = profiles.languages.at(s.language);
    if (layout.companion) {
        throw std::runtime_error("This layout is another layout's English page. Choose that layout.");
    }
    auto flick_key = [&](const std::string& slot) {
        return std::any_of(layout.keys.begin(), layout.keys.end(), [&](const Key& key) {
            return key.action_kind == ActionKind::Flick && key.action == slot;
        });
    };
    // A 12-key layout serves only the language whose slots it shows.
    if (std::any_of(layout.keys.begin(), layout.keys.end(), [&](const Key& key) {
            return key.action_kind == ActionKind::Flick && !language.flick.contains(key.action);
        })) {
        throw std::runtime_error("This 12-key layout types only its own language. Choose it.");
    }
    for (const auto& [slot, key] : language.flick) {
        (void)key;
        // Without a mode key, the toolbar's A / あ switches modes instead;
        // ↶ is optional too.
        if (slot != flick_mode_slot && slot != flick_undo_slot && slot != flick_script_slot &&
            !flick_key(slot)) {
            throw std::runtime_error("Language needs a flick layout. Choose another layout.");
        }
    }
    for (const auto& required : language.required_keys) {
        const bool found = std::any_of(layout.keys.begin(), layout.keys.end(), [&](const Key& key) {
            return key.action_kind == ActionKind::Key && key.action == required;
        });
        if (!found) {
            throw std::runtime_error("Language needs physical key " + required +
                                     ". Choose another layout.");
        }
    }
}
void validate_selection(const Profiles& profiles, const Selection& s) {
    validate_selection_profiles(profiles, s);
    LanguageMap check(profiles.languages.at(s.language));
}
namespace {
void write_settings(const fs::path& user_dir, const Selection& s, const Settings* settings) {
    fs::create_directories(user_dir);
    const auto path = user_dir / "config.json";
    // Preserve favorites and unknown settings. Never overwrite a malformed user file.
    Json document =
        fs::exists(path) ? decode(read_file(path)) : Json(json_object_new_object(), json_object_put);
    if (fs::exists(path)) {
        schema(document.get());
    }
    json_object_object_add(document.get(), "schema_version", json_object_new_int(1));
    auto* active = json_object_new_object();
    json_object_object_add(active, "layout", json_object_new_string(s.layout.c_str()));
    json_object_object_add(active, "language", json_object_new_string(s.language.c_str()));
    json_object_object_add(active, "theme", json_object_new_string(s.theme.c_str()));
    json_object_object_add(document.get(), "active", active);
    if (settings) {
        if (settings->favorites.size() > 32) {
            throw std::runtime_error("too many favorites");
        }
        auto* favorites = json_object_new_array();
        for (const auto& favorite : settings->favorites) {
            auto* item = json_object_new_object();
            json_object_object_add(item, "id", json_object_new_string(favorite.id.c_str()));
            json_object_object_add(item, "name", json_object_new_string(favorite.name.c_str()));
            json_object_object_add(item, "layout",
                                   json_object_new_string(favorite.selection.layout.c_str()));
            json_object_object_add(item, "language",
                                   json_object_new_string(favorite.selection.language.c_str()));
            json_object_object_add(item, "theme",
                                   json_object_new_string(favorite.selection.theme.c_str()));
            json_object_array_add(favorites, item);
        }
        json_object_object_add(document.get(), "favorites", favorites);
        json_object_object_add(document.get(), "remember_last_language",
                               json_object_new_boolean(settings->remember_last_language));
        if (settings->remember_last_language && settings->remembered_language) {
            const auto& pair = *settings->remembered_language;
            auto* item = json_object_new_object();
            json_object_object_add(item, "layout", json_object_new_string(pair.layout.c_str()));
            json_object_object_add(item, "language", json_object_new_string(pair.language.c_str()));
            json_object_object_add(document.get(), "remembered_language", item);
        } else {
            json_object_object_del(document.get(), "remembered_language");
        }
        json_object_object_add(document.get(), "pinned", json_object_new_boolean(settings->pinned));
        json_object_object_add(document.get(), "passthrough",
                               json_object_new_boolean(settings->passthrough));
        json_object_object_add(document.get(), "keep_open",
                               json_object_new_boolean(settings->keep_open));
        json_object_object_add(document.get(), "num_lock", json_object_new_boolean(settings->num_lock));
        json_object_object_add(document.get(), "hide_numpad",
                               json_object_new_boolean(settings->hide_numpad));
        json_object_object_add(document.get(), "background_surface",
                               json_object_new_string(settings->background_surface.c_str()));
        json_object_object_add(document.get(), "hover_fade",
                               json_object_new_boolean(settings->hover_fade));
        json_object_object_add(document.get(), "curved_keyboard",
                               json_object_new_boolean(settings->curved_keyboard));
        json_object_object_add(document.get(), "haptic_sounds",
                               json_object_new_string(settings->haptic_sounds.c_str()));
        json_object_object_add(document.get(), "haptic_effect",
                               json_object_new_string(settings->haptic_effect.c_str()));
        json_object_object_add(document.get(), "haptic_volume",
                               json_object_new_int(settings->haptic_volume));
        json_object_object_add(document.get(), "use_drag_to_move",
                               json_object_new_boolean(settings->use_drag_to_move));
        json_object_object_add(document.get(), "auto_leveling",
                               json_object_new_boolean(settings->auto_leveling));
        json_object_object_add(document.get(), "vibration",
                               json_object_new_boolean(settings->vibration));
        json_object_object_add(document.get(), "replace_native_keyboard",
                               json_object_new_boolean(settings->replace_native_keyboard));
        json_object_object_add(document.get(), "start_with_steamos",
                               json_object_new_boolean(settings->start_with_steamos));
        json_object_object_add(document.get(), "streaming_support",
                               json_object_new_boolean(settings->streaming_support));
        json_object_object_add(document.get(), "swipe_typing",
                               json_object_new_boolean(settings->swipe_typing));
        json_object_object_add(document.get(), "typing_suggestions",
                               json_object_new_boolean(settings->typing_suggestions));
        json_object_object_add(document.get(), "key_flicks",
                               json_object_new_boolean(settings->key_flicks));
        json_object_object_add(document.get(), "key_flick_distance",
                               json_object_new_double(settings->key_flick_distance));
        json_object_object_add(document.get(), "swipe_auto_space",
                               json_object_new_boolean(settings->swipe_auto_space));
        json_object_object_add(document.get(), "swipe_backspace_word",
                               json_object_new_boolean(settings->swipe_backspace_word));
        json_object_object_add(document.get(), "swipe_switch",
                               json_object_new_boolean(settings->swipe_switch));
        json_object_object_add(document.get(), "haptic_sounds_switch",
                               json_object_new_boolean(settings->haptic_sounds_switch));
        json_object_object_add(document.get(), "key_flicks_switch",
                               json_object_new_boolean(settings->key_flicks_switch));
        json_object_object_add(document.get(), "emoji_close_on_select",
                               json_object_new_boolean(settings->emoji_close_on_select));
        json_object_object_add(document.get(), "shortcuts",
                               json_object_new_boolean(settings->shortcuts));
        json_object_object_add(document.get(), "hide_empty_profiles",
                               json_object_new_boolean(settings->hide_empty_profiles));
        json_object_object_add(document.get(), "shortcuts_switch",
                               json_object_new_boolean(settings->shortcuts_switch));
        json_object_object_add(document.get(), "extended_key_collision",
                               json_object_new_boolean(settings->extended_key_collision));
        // Learning is always on now; the old switch goes.
        json_object_object_del(document.get(), "japanese_learning");
        json_object_object_add(document.get(), "flick_only",
                               json_object_new_boolean(settings->flick_only));
        json_object_object_add(document.get(), "flick_katakana",
                               json_object_new_boolean(settings->flick_katakana));
        json_object_object_add(document.get(), "focus_tooltip",
                               json_object_new_boolean(settings->focus_tooltip));
        json_object_object_add(document.get(), "desktop_unicode_paste",
                               json_object_new_boolean(settings->desktop_unicode_paste));
        if (settings->pc_dictation_gap) {
            json_object_object_add(document.get(), "pc_dictation_gap_ms",
                                   json_object_new_int(settings->pc_dictation_gap));
        } else {
            json_object_object_del(document.get(), "pc_dictation_gap_ms");
        }
        json_object_object_add(document.get(), "dictation_send_gap_ms",
                               json_object_new_int(settings->dictation_send_gap));
        json_object_object_add(document.get(), "dictation_send_paste",
                               json_object_new_boolean(settings->dictation_send_paste));
        json_object_object_add(document.get(), "dictation_direct",
                               json_object_new_boolean(settings->dictation_direct));
        json_object_object_add(document.get(), "dictation_fallback",
                               json_object_new_boolean(settings->dictation_fallback));
        json_object_object_add(document.get(), "dictation_device_model",
                               json_object_new_string(settings->dictation_device_model.c_str()));
        json_object_object_add(document.get(), "dictation",
                               json_object_new_string(settings->dictation.c_str()));
        // Preserve the old profile on unrelated saves. A server chosen in
        // Settings or by a shell supersedes the retired override atomically.
        if (!settings->dictation_server.empty() || !has_retired_destination(document.get())) {
            json_object_object_del(document.get(), "dictation_url");
            json_object_object_add(document.get(), "dictation_server",
                                   json_object_new_string(settings->dictation_server.c_str()));
            if (settings->dictation_server_by_shell) {
                json_object_object_add(document.get(), "dictation_server_source",
                                       json_object_new_string("shell"));
            } else {
                json_object_object_del(document.get(), "dictation_server_source");
            }
        }
        auto* recent = json_object_new_array();
        for (const auto& server : settings->dictation_recent_servers) {
            json_object_array_add(recent, json_object_new_string(server.c_str()));
        }
        json_object_object_add(document.get(), "dictation_recent_servers", recent);
    }
    const std::string data =
        std::string(json_object_to_json_string_ext(document.get(), JSON_C_TO_STRING_PRETTY)) + '\n';
    std::string temporary = (user_dir / ".config-XXXXXX").string();
    const int fd = mkstemp(temporary.data());
    if (fd < 0) {
        throw std::runtime_error("cannot create settings temporary file");
    }
    try {
        std::size_t offset = 0;
        while (offset < data.size()) {
            const auto written = write(fd, data.data() + offset, data.size() - offset);
            if (written < 0 && errno == EINTR) {
                continue;
            }
            if (written <= 0) {
                throw std::runtime_error("cannot write settings");
            }
            offset += static_cast<std::size_t>(written);
        }
        if (fsync(fd) != 0) {
            throw std::runtime_error("cannot flush settings");
        }
        fs::rename(temporary, path);
        close(fd);
    } catch (...) {
        close(fd);
        unlink(temporary.c_str());
        throw;
    }
}
} // namespace
std::string compatible_layout(const Profiles& profiles, const Selection& selection) {
    try {
        validate_selection(profiles, selection);
        return selection.layout;
    } catch (const std::exception&) {
        // Prefer the smallest complete geometry, not alphabetical catalog order.
        const Layout* best = nullptr;
        for (const auto& [id, layout] : profiles.layouts) {
            try {
                validate_selection(profiles, {id, selection.language, selection.theme});
                if (!best || layout.keys.size() < best->keys.size()) {
                    best = &layout;
                }
            } catch (const std::exception&) {
            }
        }
        if (best) {
            return best->id;
        }
    }
    return selection.layout; // Apply reports the validation error if none fit.
}
bool fits(const Profiles& profiles, const Selection& selection) {
    try {
        validate_selection_profiles(profiles, selection);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}
void save_selection(const fs::path& user_dir, const Selection& selection) {
    write_settings(user_dir, selection, nullptr);
}
void save_settings(const fs::path& user_dir, const Settings& settings) {
    write_settings(user_dir, settings.active, &settings);
}
} // namespace framekeyboard

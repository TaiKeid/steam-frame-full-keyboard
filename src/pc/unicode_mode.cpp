#include "unicode_mode.hpp"
#include "framekeyboard/private_file.hpp"
#include <algorithm>
#include <glib.h>
#include <json-c/json.h>
#include <memory>
#include <set>
#include <systemd/sd-bus.h>
namespace framekeyboard::pc {
namespace {
bool identifiable(const std::string& id) {
    return !id.empty() && id.size() <= 255 &&
           std::all_of(id.begin(), id.end(),
                       [](unsigned char c) {
                           return g_ascii_isalnum(c) || c == '.' || c == '_' || c == '-' || c == ' ';
                       }) &&
           id != "framekeyboard-pc" && id != "org.framekeyboard.pc" && id != "Full Keyboard";
}
bool compatible(std::string name) {
    std::transform(name.begin(), name.end(), name.begin(), [](char c) { return g_ascii_tolower(c); });
    // KWin's false result alone is insufficient. Games and Qt can bind
    // this chord to a command. Only opt in known GTK/Chromium clients.
    static const std::set<std::string> known{"codex",
                                             "codex-desktop",
                                             "codex-app",
                                             "com.openai.codex",
                                             "openai-codex",
                                             "electron",
                                             "chromium",
                                             "chromium-browser",
                                             "google-chrome",
                                             "google-chrome-stable",
                                             "brave-browser",
                                             "firefox",
                                             "org.mozilla.firefox",
                                             "discord",
                                             "discordcanary",
                                             "discordptb",
                                             "vesktop",
                                             "code",
                                             "code-oss",
                                             "vscodium",
                                             "slack",
                                             "org.gnome.texteditor",
                                             "gedit",
                                             "org.gnome.gedit"};
    return known.contains(name);
}
using Json = std::unique_ptr<json_object, decltype(&json_object_put)>;
} // namespace
UnicodeModes::UnicodeModes(std::filesystem::path directory) {
    if (directory.empty()) {
        return;
    }
    file_ = directory / "input-modes.json";
    std::error_code ec;
    if (!std::filesystem::exists(file_, ec)) {
        invalid_ = bool(ec);
        return;
    }
    invalid_ = true;
    if (std::filesystem::file_size(file_, ec) > 128 * 1024 || ec) {
        return;
    }
    Json doc(json_object_from_file(file_.c_str()), json_object_put);
    if (!json_object_is_type(doc.get(), json_type_object)) {
        return;
    }
    json_object_object_foreach(doc.get(), id, value) {
        if (!identifiable(id) || !json_object_is_type(value, json_type_string)) {
            return;
        }
        const std::string mode = json_object_get_string(value);
        if (mode != "direct" && mode != "compatibility") {
            return;
        }
        overrides_[id] = mode == "direct" ? UnicodeMode::Direct : UnicodeMode::Compatibility;
    }
    invalid_ = false;
}
ModeTarget UnicodeModes::target(const std::string& id, std::optional<bool> supports) const {
    if (!identifiable(id)) {
        return {};
    }
    auto at = overrides_.find(id);
    const auto mode = invalid_ || at == overrides_.end() ? UnicodeMode::Automatic : at->second;
    const bool entry = mode == UnicodeMode::Compatibility ||
                       (mode == UnicodeMode::Automatic && supports == false && compatible(id));
    return {id, mode, entry};
}
bool UnicodeModes::set(const std::string& app, UnicodeMode mode) {
    if (invalid_ || !identifiable(app)) {
        return false;
    }
    auto copy = overrides_;
    if (mode == UnicodeMode::Automatic) {
        copy.erase(app);
    } else {
        copy[app] = mode;
    }
    if (!file_.empty()) {
        Json doc(json_object_new_object(), json_object_put);
        for (auto& [id, choice] : copy) {
            json_object_object_add(
                doc.get(), id.c_str(),
                json_object_new_string(choice == UnicodeMode::Direct ? "direct" : "compatibility"));
        }
        const std::string data = json_object_to_json_string_ext(doc.get(), JSON_C_TO_STRING_PRETTY);
        if (data.size() > 128 * 1024 || !write_private_file(file_, data, true)) {
            return false;
        }
    }
    overrides_.swap(copy);
    return true;
}
TextSupport::~TextSupport() {
    sd_bus_slot_unref(query_);
    sd_bus_close_unref(bus_);
}
void TextSupport::connect() {
    if (bus_ || sd_bus_open_user(&bus_) < 0) {
        return;
    }
    sd_bus_set_method_call_timeout(bus_, 250000);
    auto changed = [](sd_bus_message*, void* userdata, sd_bus_error*) -> int {
        static_cast<TextSupport*>(userdata)->refresh();
        return 0;
    };
    if (sd_bus_match_signal_async(bus_, nullptr, "org.kde.KWin", "/VirtualKeyboard",
                                  "org.kde.kwin.VirtualKeyboard", "activeClientSupportsTextInputChanged",
                                  changed, nullptr, this) < 0) {
        bus_ = sd_bus_close_unref(bus_);
    }
}
void TextSupport::refresh() {
    supported_.reset();
    query_ = sd_bus_slot_unref(query_);
    auto read = [](sd_bus_message* msg, void* userdata, sd_bus_error*) -> int {
        auto* self = static_cast<TextSupport*>(userdata);
        int enabled{};
        if (sd_bus_message_read(msg, "v", "b", &enabled) > 0) {
            self->supported_ = enabled != 0;
        }
        return 0;
    };
    sd_bus_call_method_async(bus_, &query_, "org.kde.KWin", "/VirtualKeyboard",
                             "org.freedesktop.DBus.Properties", "Get", read, this, "ss",
                             "org.kde.kwin.VirtualKeyboard", "activeClientSupportsTextInput");
}
std::optional<bool> TextSupport::poll(std::uint64_t focus) {
    if (!bus_) {
        return {};
    }
    if (focus != focus_) {
        focus_ = focus;
        refresh();
    }
    for (int i = 0; i < 32; i++) {
        auto result = sd_bus_process(bus_, nullptr);
        if (result < 0) {
            query_ = sd_bus_slot_unref(query_);
            bus_ = sd_bus_close_unref(bus_);
            return {};
        }
        if (!result) {
            return supported_;
        }
    }
    return {};
}
} // namespace framekeyboard::pc

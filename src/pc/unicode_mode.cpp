#include "unicode_mode.hpp"
#include "framekeyboard/private_file.hpp"
#include <algorithm>
#include <glib.h>
#include <json-c/json.h>
#include <memory>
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
    // Original files were a flat map of app IDs to mode strings. An
    // object-valued apps entry distinguishes the new format from an old
    // override for an application literally named "apps".
    auto* entries = doc.get();
    bool enabled = default_ctrl_shift_u;
    if (auto* apps = json_object_object_get(doc.get(), "apps");
        json_object_is_type(apps, json_type_object)) {
        auto* setting = json_object_object_get(doc.get(), "ctrl_shift_u");
        if (!json_object_is_type(setting, json_type_boolean)) {
            return;
        }
        enabled = json_object_get_boolean(setting);
        entries = apps;
    }
    ModeOverrides loaded;
    json_object_object_foreach(entries, id, value) {
        if (!identifiable(id) || !json_object_is_type(value, json_type_string)) {
            return;
        }
        const std::string mode = json_object_get_string(value);
        if (mode != "direct" && mode != "compatibility" && mode != "paste") {
            return;
        }
        loaded[id] = mode == "paste"    ? UnicodeMode::ClipboardPaste
                     : mode == "direct" ? UnicodeMode::Direct
                                        : UnicodeMode::Compatibility;
    }
    overrides_.swap(loaded);
    ctrl_shift_u_ = enabled;
    invalid_ = false;
}
ModeTarget UnicodeModes::target(const std::string& id, bool native_text) const {
    auto at = overrides_.find(id);
    const auto mode = at == overrides_.end() ? UnicodeMode::Automatic : at->second;
    const bool entry = mode == UnicodeMode::Compatibility ||
                       (mode == UnicodeMode::Automatic && ctrl_shift_u_ && !native_text);
    return {identifiable(id) ? id : std::string{}, mode, entry};
}
bool UnicodeModes::set_ctrl_shift_u(bool enabled) {
    if (invalid_ || !save(overrides_, enabled)) {
        return false;
    }
    ctrl_shift_u_ = enabled;
    return true;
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
    if (!save(copy, ctrl_shift_u_)) {
        return false;
    }
    overrides_.swap(copy);
    return true;
}
bool UnicodeModes::save(const ModeOverrides& overrides, bool ctrl_shift_u) const {
    if (file_.empty()) {
        return true;
    }
    Json doc(json_object_new_object(), json_object_put);
    json_object_object_add(doc.get(), "ctrl_shift_u", json_object_new_boolean(ctrl_shift_u));
    auto* apps = json_object_new_object();
    json_object_object_add(doc.get(), "apps", apps);
    for (const auto& [id, choice] : overrides) {
        json_object_object_add(apps, id.c_str(),
                               json_object_new_string(choice == UnicodeMode::ClipboardPaste ? "paste"
                                                      : choice == UnicodeMode::Direct
                                                          ? "direct"
                                                          : "compatibility"));
    }
    const std::string data = json_object_to_json_string_ext(doc.get(), JSON_C_TO_STRING_PRETTY);
    return data.size() <= 128 * 1024 && write_private_file(file_, data, true);
}
} // namespace framekeyboard::pc

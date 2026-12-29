#include "framekeyboard/settings_sync.hpp"
#include "framekeyboard/app.hpp"
#include "framekeyboard/private_file.hpp"
#include <algorithm>
#include <csignal>
#include <fstream>
#include <json-c/json.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace framekeyboard {
namespace {
constexpr auto disabled_file = "sync-disabled";
constexpr auto code_prefix = "pair ";
std::int64_t changed(const fs::path& path) {
    struct stat st{};
    if (stat(path.c_str(), &st)) {
        return errno == ENOENT ? 0 : -1;
    }
    return st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
}
bool same_files(const fs::path& config, const std::string& id) {
    const auto request = config / ".sync/incoming/request.json";
    const auto msg = json_ptr(json_object_from_file(request.c_str()));
    if (!msg) {
        return false;
    }
    auto* serial = json_object_object_get(msg.get(), "id");
    auto* marks = json_object_object_get(msg.get(), "marks");
    return json_object_is_type(serial, json_type_string) && id == json_object_get_string(serial) &&
           json_object_is_type(marks, json_type_array) && json_object_array_length(marks) == 2 &&
           changed(config / "config.json") ==
               json_object_get_int64(json_object_array_get_idx(marks, 0)) &&
           changed(config / "shortcuts.json") ==
               json_object_get_int64(json_object_array_get_idx(marks, 1));
}
} // namespace
ShortcutModel merge_profiles(ShortcutModel incoming, const ShortcutModel& local) {
    using Kind = ShortcutAction::Kind;
    for (const auto& profile : incoming.profiles) {
        for (const auto& b : profile.buttons) {
            if (b.action.kind == Kind::Run || !b.action.command.empty() || !b.action.script.empty()) {
                throw std::runtime_error("Invalid synced shortcut");
            }
        }
    }
    for (const auto& p : local.profiles) {
        auto it = std::find_if(incoming.profiles.begin(), incoming.profiles.end(),
                               [&](const auto& other) { return p.id == other.id; });
        for (std::size_t i = 0; i < p.buttons.size(); ++i) {
            const auto& b = p.buttons[i];
            if (b.action.kind != Kind::Run) {
                continue;
            }
            if (it == incoming.profiles.end()) {
                incoming.profiles.push_back({p.id, p.name, {}});
                it = std::prev(incoming.profiles.end());
            }
            it->buttons.insert(
                it->buttons.begin() + static_cast<std::ptrdiff_t>(std::min(i, it->buttons.size())), b);
        }
    }
    incoming.apps = local.apps;
    std::erase_if(incoming.apps, [&](const auto& tie) { return !incoming.profile(tie.profile); });
    incoming.free_profile = local.free_profile;
    incoming.earlier_picks = local.earlier_picks;
    incoming.forget_missing_picks();
    if (validate_shortcuts(incoming) || !shortcuts_fit(incoming)) {
        throw std::runtime_error("Synced shortcuts exceed local limits");
    }
    return incoming;
}

SettingsSync::SettingsSync(fs::path worker, fs::path config, fs::path models, bool pc)
    : worker_(std::move(worker)), config_(std::move(config)), models_(std::move(models)), pc_(pc) {
    enabled_ = changed(config_ / disabled_file) == 0;
    if (enabled_) {
        start();
    }
}
SettingsSync::~SettingsSync() {
    stop();
}
void SettingsSync::stop() {
    if (socket_ >= 0) {
        close(socket_);
        socket_ = -1;
    }
    if (child_ > 0) {
        // This is our own isolated helper. It holds no application input.
        if (waitpid(child_, nullptr, WNOHANG) == 0) {
            kill(child_, SIGTERM);
            while (waitpid(child_, nullptr, 0) < 0 && errno == EINTR) {
            }
        }
        child_ = -1;
    }
    writing_.clear();
    downloads_.clear();
}
void SettingsSync::start() {
    stop();
    state_ = "offline";
    int pair[2]{};
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair)) {
        return;
    }
    posix_spawn_file_actions_t actions;
    if (!posix_spawn_file_actions_init(&actions)) {
        std::string exe = "/usr/bin/python3", isolated = "-I", bytes = "-B", file = worker_,
                    role = pc_ ? "pc" : "frame", dir = config_, models = models_;
        char* args[] = {exe.data(),  isolated.data(), bytes.data(),  file.data(),
                        role.data(), dir.data(),      models.data(), nullptr};
        int pid{};
        if (!posix_spawn_file_actions_adddup2(&actions, pair[1], 3) &&
            !posix_spawn_file_actions_addclosefrom_np(&actions, 4) &&
            !posix_spawn(&pid, exe.c_str(), &actions, nullptr, args, environ)) {
            child_ = pid;
            socket_ = pair[0];
        }
        posix_spawn_file_actions_destroy(&actions);
    }
    close(pair[1]);
    if (socket_ < 0) {
        close(pair[0]);
    }
}
void SettingsSync::send(const std::string& command) {
    if (socket_ >= 0 && ::send(socket_, command.data(), command.size(), MSG_NOSIGNAL | MSG_DONTWAIT) !=
                            static_cast<ssize_t>(command.size())) {
        state_ = "offline";
        stop();
    }
}
std::string SettingsSync::notice() const {
    if (!enabled_) {
        return "Sync off";
    }
    if (state_.starts_with(code_prefix)) {
        return "Compare code  " + state_.substr(5, 5) + "  " + state_.substr(10);
    }
    if (state_ == "direction") {
        return "Choose which settings to copy first";
    }
    if (state_ == "waiting") {
        return pc_ ? "Confirm the code on Frame" : "Waiting for the PC";
    }
    if (state_ == "linked") {
        return "Connected";
    }
    if (state_ == "looking") {
        return "Looking for Steam Frame";
    }
    if (state_ == "ready") {
        return "Waiting for the PC";
    }
    if (state_ == "finish") {
        return "Finish editing and close Settings to sync";
    }
    if (state_ == "peer_busy") {
        return "Waiting for edits on the other device";
    }
    if (state_ == "saving") {
        return "Saving settings";
    }
    if (state_ == "invalid") {
        return "Settings could not be imported";
    }
    return "Sync unavailable";
}
SettingsCard SettingsSync::card() const {
    SettingsCard result{"sync", "Device sync", {}};
    auto add = [&](std::string id, std::string title, std::string label) {
        SettingField f{"sync-" + id, std::move(title), std::move(label), ControlStyle::Button};
        f.action = {ControlKind::DeviceSync, 0, std::move(id)};
        result.fields.push_back(std::move(f));
    };
    add("toggle", "Sync with " + std::string(pc_ ? "Steam Frame" : "PC"), "");
    auto& toggle = result.fields.back();
    toggle.style = ControlStyle::Checkbox;
    toggle.checked = enabled_;
    toggle.note = notice();
    if (enabled_) {
        if (state_.starts_with(code_prefix)) {
            add("accept", "Compare both screens", "Codes match");
            add("reject", "", "Decline");
            for (std::size_t i = 1; i <= 2; i++) {
                result.fields[i].action.value += " " + state_.substr(5);
            }
        } else if (pc_ && state_ == "direction") {
            add("frame", "Use Frame settings", "Frame → PC");
            add("pc", "Use PC settings", "PC → Frame");
        } else {
            SettingField note{
                "sync-note",
                "After the first copy, the latest saved settings and shortcut profiles win. Missing "
                "speech models download locally. Commands and scripts stay on this device.",
                "", ControlStyle::Note};
            note.plain = true;
            result.fields.push_back(note);
        }
        if (changed(config_ / ".sync/peer.json") > 0) {
            add("forget", "Pair with a different device", "Forget pairing");
        }
    }
    return result;
}
void SettingsSync::command(const std::string& op) {
    if (op == "toggle") {
        const auto path = config_ / disabled_file;
        if (enabled_) {
            if (!write_private_file(path, "off\n", true)) {
                return;
            }
            enabled_ = false;
            stop();
        } else {
            std::error_code ec;
            fs::remove(path, ec);
            if (!ec) {
                enabled_ = true;
                start();
            }
        }
    } else if (enabled_ && op == "forget") {
        stop();
        std::error_code ec;
        fs::remove(config_ / ".sync/peer.json", ec);
        start();
    } else if (enabled_ && ((state_ == "direction" && (op == "pc" || op == "frame")) ||
                            (state_.starts_with(code_prefix) && (op == "accept " + state_.substr(5) ||
                                                                 op == "reject " + state_.substr(5))))) {
        send(op);
        if (socket_ >= 0) {
            state_ = "waiting";
        }
    }
}
void SettingsSync::apply(App& app, const std::string& id) {
    const bool editing = app.settings_open_ || app.desktop_settings_;
    const bool draft = editing && (app.settings_edited_ || app.address_ ||
                                   app.confirm_ != App::Confirm::None || app.languages_ || app.themes_ ||
                                   app.settings_ui_.popup_open() || !app.pressed_controls_.empty());
    if (!writing_.empty() || draft || app.shortcut_editor_ || app.dictation_open_ || app.dragging_ ||
        !app.idle_for_update() || !app.settings_writer_.idle() || !same_files(config_, id)) {
        send("busy " + id);
        return;
    }
    try {
        const auto folder = config_ / ".sync/incoming";
        std::vector<std::string> errors;
        auto incoming = load_settings(folder, errors);
        if (!errors.empty() || !fs::exists(folder / "config.json") || !app.shortcuts_invalid_.empty()) {
            throw std::runtime_error("Invalid preferences");
        }
        validate_selection(app.profiles_, incoming.active);
        for (const auto& favorite : incoming.favorites) {
            validate_selection_profiles(app.profiles_, favorite.selection);
        }
        std::ifstream input(folder / "shortcuts.json");
        std::string serialized{std::istreambuf_iterator<char>(input), {}};
        auto shortcuts = merge_profiles(parse_shortcuts(serialized), app.shortcuts_);
        // Never import commands, shell or system settings, server destinations,
        // routing choices, or device-local panel placement and activation.
        const auto current = app.settings_;
        incoming.start_with_steamos = current.start_with_steamos;
        incoming.replace_native_keyboard = current.replace_native_keyboard;
        incoming.streaming_support = current.streaming_support;
        incoming.passthrough = current.passthrough;
        incoming.keep_open = current.keep_open;
        incoming.pinned = current.pinned;
        incoming.num_lock = current.num_lock;
        incoming.focus_tooltip = current.focus_tooltip;
        incoming.desktop_unicode_paste = current.desktop_unicode_paste;
        incoming.dictation_send_paste = current.dictation_send_paste;
        incoming.dictation_server = current.dictation_server;
        incoming.dictation_recent_servers = current.dictation_recent_servers;
        incoming.dictation_server_by_shell = current.dictation_server_by_shell;
        incoming.dictation_model = current.dictation_model;
        if (incoming.dictation == "server" && incoming.dictation_server.empty()) {
            incoming.dictation = current.dictation;
        }
        incoming.developer_options = current.developer_options;
        app.allow_slow_work();
        app.activate(incoming.active);
        app.settings_ = incoming;
        app.default_ = app.persisted_active_ = incoming.active;
        app.main_unavailable_ = false;
        app.rebuild_cycle_entries();
        app.prepare_swipe();
        app.apply_learning();
        app.sync_mozc();
        app.sync_chinese();
        app.host_settings_changed(current, "sync");
        app.shortcuts_ = std::move(shortcuts);
        app.configure_bar();
        if (editing) {
            app.begin_settings_draft();
        }
        writing_ = id;
        failed_ = false;
        app.save();
        app.save_shortcuts();
        app.dirty = true;
        state_ = "saving";
    } catch (const std::exception&) {
        send("invalid " + id);
    }
}
void SettingsSync::poll(App& app, double now) {
    if (!enabled_ || now < next_) {
        return;
    }
    next_ = now + .2;
    const auto old = state_;
    if (socket_ < 0 && now >= retry_) {
        retry_ = now + 15;
        start();
    }
    if (!writing_.empty() && app.settings_writer_.idle()) {
        app.update_save_status();
        app.take_shortcuts_result();
        send((failed_ ? "invalid " : "saved ") + writing_);
        writing_.clear();
    }
    for (int i = 0; i < 10 && socket_ >= 0; ++i) {
        char buf[160];
        const auto count = recv(socket_, buf, sizeof(buf), MSG_DONTWAIT | MSG_TRUNC);
        if (count < 0 && (errno == EAGAIN || errno == EINTR)) {
            break;
        }
        if (count <= 0 || count >= static_cast<ssize_t>(sizeof(buf))) {
            stop();
            state_ = "offline";
            retry_ = now + 15;
            break;
        }
        const std::string event(buf, static_cast<std::size_t>(count));
        if (event.starts_with("model ")) {
            if (valid_device_model(event.substr(6))) {
                downloads_.insert(event.substr(6));
            }
        } else if (event.starts_with("apply ")) {
            apply(app, event.substr(6));
        } else {
            state_ = event;
        }
    }
    if (!downloads_.empty() && !app.download_ && !app.model_in_use() && !app.capturing_ &&
        app.idle_for_update()) {
        auto model = *downloads_.begin();
        downloads_.erase(downloads_.begin());
        app.start_download(model);
    }
    if (old != state_) {
        app.update_settings_ui();
        app.dirty = true;
    }
}
} // namespace framekeyboard

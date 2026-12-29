#include "framekeyboard/settings_sync.hpp"
#include "framekeyboard/app.hpp"
#include "framekeyboard/private_file.hpp"
#include <algorithm>
#include <csignal>
#include <fstream>
#include <json-c/json.h>
#include <spawn.h>
#include <sstream>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace framekeyboard {
namespace {
constexpr auto disabled_file = "sync-disabled";
std::int64_t changed(const fs::path& path) {
    struct stat st{};
    if (stat(path.c_str(), &st)) {
        return errno == ENOENT ? 0 : -1;
    }
    return st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
}
SettingsWriter::Receipt write_receipt(json_object* receipts, const fs::path& folder, const char* name) {
    auto* value = json_object_object_get(receipts, name);
    if (!json_object_is_type(value, json_type_string) || json_object_get_string_len(value) != 32) {
        return {};
    }
    return {folder / (std::string(name) + ".saved"), json_object_get_string(value)};
}
struct ImportReceipts {
    SettingsWriter::Receipt config, shortcuts;
};
bool same_files(const fs::path& config, const std::string& id, bool& setup_device,
                ProfileChanges& changes, ImportReceipts& writes) {
    const auto request = config / ".sync/incoming/request.json";
    const auto msg = json_ptr(json_object_from_file(request.c_str()));
    if (!msg) {
        return false;
    }
    auto* receipts = json_object_object_get(msg.get(), "receipts");
    if (json_object_is_type(receipts, json_type_object)) {
        writes.config = write_receipt(receipts, request.parent_path(), "config");
        writes.shortcuts = write_receipt(receipts, request.parent_path(), "shortcuts");
    }
    auto* serial = json_object_object_get(msg.get(), "id");
    auto* marks = json_object_object_get(msg.get(), "marks");
    auto* setup = json_object_object_get(msg.get(), "setup_device");
    setup_device = json_object_is_type(setup, json_type_boolean) && json_object_get_boolean(setup);
    const auto read_ids = [&](const char* key, std::set<std::string>& ids) {
        const auto list = json_object_object_get(msg.get(), key);
        if (json_object_is_type(list, json_type_array)) {
            for (std::size_t i = 0; i < json_object_array_length(list); ++i) {
                auto* item = json_object_array_get_idx(list, i);
                if (json_object_is_type(item, json_type_string)) {
                    ids.insert(json_object_get_string(item));
                }
            }
        }
    };
    read_ids("returned", changes.returned);
    read_ids("deleted", changes.deleted);
    auto* migrations = json_object_object_get(msg.get(), "migrations");
    if (json_object_is_type(migrations, json_type_object)) {
        json_object_object_foreach(migrations, legacy, guid) {
            if (!json_object_is_type(guid, json_type_string)) {
                return false;
            }
            changes.migrations.emplace(legacy, json_object_get_string(guid));
        }
    }
    // The worker derived these IDs in the original local Run order. Both
    // file stamps are checked below before this correspondence can be used.
    auto* runs = json_object_object_get(msg.get(), "local_runs");
    if (json_object_is_type(runs, json_type_array)) {
        for (std::size_t i = 0; i < json_object_array_length(runs); ++i) {
            auto* row = json_object_array_get_idx(runs, i);
            auto* profile = json_object_object_get(row, "profile");
            auto* identity = json_object_object_get(row, "id");
            if (!json_object_is_type(profile, json_type_string) ||
                !json_object_is_type(identity, json_type_string)) {
                return false;
            }
            ProfileChanges::LocalRun edit{
                json_object_get_string(identity),
                bool(json_object_get_boolean(json_object_object_get(row, "removed")))};
            changes.local_runs[json_object_get_string(profile)].push_back(std::move(edit));
        }
    }
    return json_object_is_type(serial, json_type_string) && id == json_object_get_string(serial) &&
           json_object_is_type(marks, json_type_array) && json_object_array_length(marks) == 2 &&
           changed(config / "config.json") ==
               json_object_get_int64(json_object_array_get_idx(marks, 0)) &&
           changed(config / "shortcuts.json") ==
               json_object_get_int64(json_object_array_get_idx(marks, 1));
}
} // namespace
ShortcutModel merge_profiles(ShortcutModel incoming, const ShortcutModel& local,
                             const ProfileChanges& changes) {
    using Kind = ShortcutAction::Kind;
    for (auto& profile : incoming.profiles) {
        // Older workers sent bare pN IDs. New workers already stage the
        // stable GUID supplied by the original installation.
        if (sequential_profile_id(profile.id)) {
            profile.legacy_id = profile.id;
            if (profile.created_on.empty()) {
                profile.created_on = "frame";
            }
            auto known = std::find_if(local.profiles.begin(), local.profiles.end(), [&](const auto& p) {
                return p.legacy_id == profile.legacy_id && p.created_on == profile.created_on;
            });
            profile.id = known == local.profiles.end() ? new_shortcut_profile_id() : known->id;
        }
        for (const auto& b : profile.buttons) {
            if (b.action.kind == Kind::Run || !b.action.command.empty() || !b.action.script.empty()) {
                throw std::runtime_error("Invalid synced shortcut");
            }
        }
    }
    incoming.apps = local.apps;
    incoming.free_profile = local.free_profile;
    incoming.earlier_picks = local.earlier_picks;
    // Carry confirmed removals to other paired hosts, even if the current
    // sender hasn't seen those removals yet.
    auto removals = std::move(incoming.removed_runs);
    incoming.removed_runs = local.removed_runs;
    for (const auto& tag : removals) {
        incoming.remember_removal(tag);
    }
    const auto remap = [&](const std::string& old, const std::string& id) {
        for (auto& tie : incoming.apps) {
            if (tie.profile == old) {
                tie.profile = id;
            }
        }
        if (incoming.free_profile == old) {
            incoming.free_profile = id;
        }
        std::replace(incoming.earlier_picks.begin(), incoming.earlier_picks.end(), old, id);
    };
    for (const auto& p : local.profiles) {
        const bool legacy = sequential_profile_id(p.id);
        const auto migration = changes.migrations.find(p.id);
        const bool origin = legacy && migration != changes.migrations.end();
        auto it =
            std::find_if(incoming.profiles.begin(), incoming.profiles.end(), [&](const auto& other) {
                // On the original headset a matching number alone cannot
                // distinguish profiles from two different installations.
                if (origin) {
                    return other.id == migration->second;
                }
                return p.id == other.id ||
                       (legacy && other.legacy_id == p.id &&
                        other.created_on == (p.created_on.empty() ? "frame" : p.created_on));
            });
        if (it == incoming.profiles.end() && changes.deleted.contains(p.id)) {
            continue;
        }
        if (it != incoming.profiles.end() && legacy) {
            // A local-only Run bar from an older development install may
            // have reused a sequential ID independently. Keep it separate
            // unless this device's marker came back. Names are editable.
            const bool private_bar =
                !p.buttons.empty() && std::all_of(p.buttons.begin(), p.buttons.end(), [](const auto& b) {
                    return b.action.kind == Kind::Run;
                });
            if (!origin && private_bar && !changes.returned.contains(p.id) &&
                !changes.returned.contains(it->id)) {
                auto kept = p;
                kept.id = new_shortcut_profile_id();
                remap(p.id, kept.id);
                incoming.profiles.push_back(std::move(kept));
                continue;
            }
            remap(p.id, it->id);
        }
        auto edits = changes.local_runs.find(p.id);
        std::size_t ordinal = 0;
        for (std::size_t i = 0; i < p.buttons.size(); ++i) {
            const auto& b = p.buttons[i];
            if (b.action.kind != Kind::Run) {
                continue;
            }
            auto kept = b; // Only a locally loaded action can ever be run.
            if (edits != changes.local_runs.end() && ordinal < edits->second.size()) {
                const auto& edit = edits->second[ordinal++];
                if (!kept.run_id.empty() && kept.run_id != edit.id) {
                    throw std::runtime_error("Local Run button changed during sync");
                }
                if (edit.removed) {
                    continue;
                }
                kept.run_id = edit.id;
            }
            if (it == incoming.profiles.end()) {
                auto local_bar = p;
                local_bar.buttons.clear();
                if (legacy) {
                    local_bar.legacy_id = p.id;
                    local_bar.id = origin ? migration->second : new_shortcut_profile_id();
                    local_bar.created_on = p.created_on.empty() ? "frame" : p.created_on;
                    remap(p.id, local_bar.id);
                }
                incoming.profiles.push_back(std::move(local_bar));
                it = std::prev(incoming.profiles.end());
            }
            it->buttons.insert(it->buttons.begin() +
                                   static_cast<std::ptrdiff_t>(std::min(i, it->buttons.size())),
                               std::move(kept));
        }
    }
    std::erase_if(incoming.apps, [&](const auto& tie) { return !incoming.profile(tie.profile); });
    incoming.forget_missing_picks();
    if (validate_shortcuts(incoming) || !shortcuts_fit(incoming)) {
        throw std::runtime_error("Synced shortcuts exceed local limits");
    }
    return incoming;
}

SettingsSync::SettingsSync(fs::path worker, fs::path config, fs::path models, bool pc,
                           const Localization& locale)
    : worker_(std::move(worker)), config_(std::move(config)), models_(std::move(models)),
      locale_(locale), pc_(pc) {
    enabled_ = changed(config_ / disabled_file) == 0;
    start();
}
SettingsSync::~SettingsSync() {
    stop();
}
void SettingsSync::stop() {
    play_.lost();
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
    setup_link_.clear();
    streaming_ = away_ = sample_requested_ = false;
    desktop_.reset();
    sent_panel_.clear();
    incoming_panel_.reset();
}
void SettingsSync::start() {
    stop();
    state_ = "offline";
    candidates_.clear();
    if (!enabled_ && changed(config_ / ".sync/peers.json") <= 0) {
        return;
    }
    int pair[2]{};
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair)) {
        return;
    }
    posix_spawn_file_actions_t actions;
    if (!posix_spawn_file_actions_init(&actions)) {
        std::string exe = "/usr/bin/python3", isolated = "-I", bytes = "-B", file = worker_,
                    role = pc_ ? "pc" : "frame", dir = config_, models = models_, offline = "--offline";
        char* args[] = {exe.data(),  isolated.data(), bytes.data(),  file.data(),
                        role.data(), dir.data(),      models.data(), enabled_ ? nullptr : offline.data(),
                        nullptr};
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
    } else if (enabled_) {
        if (route_) {
            send("route " + std::to_string(route_) + " " + (headset_.empty() ? "-" : headset_));
        }
        if (pc_ && companion_mode_) {
            send("companion on");
        }
        if (!pc_ && play_pid_) {
            send("play-pid " + std::to_string(play_pid_));
        }
    }
}
void SettingsSync::send(const std::string& command) {
    if (socket_ >= 0 && ::send(socket_, command.data(), command.size(), MSG_NOSIGNAL | MSG_DONTWAIT) !=
                            static_cast<ssize_t>(command.size())) {
        state_ = "offline";
        stop();
    }
}
void SettingsSync::companion_mode(bool on) {
    if (!pc_ || companion_mode_ == on) {
        return;
    }
    companion_mode_ = on;
    if (!on) {
        play_.close();
    }
    if (enabled_) {
        send(on ? "companion on" : "companion off");
    }
}
void SettingsSync::play_client(unsigned pid) {
    if (pc_ || pid == play_pid_) {
        return;
    }
    play_.close();
    play_pid_ = pid;
    if (enabled_) {
        send("play-pid " + std::to_string(pid));
    }
}
void SettingsSync::headset(std::string id) {
    if (headset_ != id) {
        play_.close();
        headset_ = std::move(id);
        ++route_;
        streaming_ = away_ = sample_requested_ = false;
        desktop_.reset();
        sent_panel_.clear();
        incoming_panel_.reset();
        setup_link_.clear();
        if (enabled_) {
            send("route " + std::to_string(route_) + " " + (headset_.empty() ? "-" : headset_));
        }
    }
}
void SettingsSync::depart(const std::optional<PanelSnapshot>& panel) {
    if (enabled_ && !pc_ && (sample_requested_ || away())) {
        const auto op = sample_requested_ ? "sample " : "depart ";
        sample_requested_ = false;
        send(op + std::to_string(route_) + " " + (panel ? panel->encode() : "-"));
    }
}
void SettingsSync::desktop_page(bool selected) {
    if (pc_ && enabled_ && socket_ >= 0 && !headset_.empty() && desktop_ != selected) {
        desktop_ = selected;
        send("page " + std::to_string(route_) + (selected ? " pc" : " frame"));
    }
}
void SettingsSync::publish_panel(const PanelSnapshot& panel) {
    if (!enabled_ || socket_ < 0 || headset_.empty() || (pc_ && !streaming_) || away()) {
        return;
    }
    auto wire = panel.encode();
    if (sent_panel_ != wire) {
        sent_panel_ = wire;
        send("panel " + std::to_string(route_) + " " + wire);
    }
}
std::string SettingsSync::notice() const {
    if (!enabled_) {
        return locale_.text("sync.off");
    }
    if (state_ == "idle" || state_ == "ready") {
        if (peers_.empty()) {
            return locale_.text(pc_ ? "sync.unpaired" : "sync.pc-start");
        }
        return locale_.text("sync.waiting");
    }
    if (state_.starts_with("direction ")) {
        const auto prompt = locale_.text("sync.direction");
        return streaming_ ? locale_.text("sync.connected") + " · " + prompt : prompt;
    }
    if (state_.starts_with("linked ")) {
        return locale_.text("sync.connected");
    }
    static constexpr std::pair<std::string_view, std::string_view> messages[] = {
        {"code", "sync.code"},        {"wrong", "sync.wrong"},       {"reopen", "sync.reopen"},
        {"prompt", "sync.prompt"},    {"discover", "sync.discover"}, {"choose", "sync.choose"},
        {"missing", "sync.missing"},  {"failed", "sync.failed"},     {"cooldown", "sync.cooldown"},
        {"looking", "sync.discover"}, {"finish", "sync.finish"},     {"peer_busy", "sync.busy"},
        {"saving", "sync.saving"},    {"copying", "sync.saving"},    {"invalid", "sync.invalid"}};
    for (const auto& [state, key] : messages) {
        if (state_ == state) {
            return locale_.text(key);
        }
    }
    return locale_.text("sync.unavailable");
}
std::string SettingsSync::pairing_field() const {
    return enabled_ && pc_ && (state_ == "code" || state_ == "wrong" || state_ == "reopen")
               ? "sync-" + state_
               : "";
}
SettingsCard SettingsSync::card(bool in_vr) const {
    SettingsCard result{"sync", locale_.text("sync.title"), {}};
    if (pc_ && in_vr) {
        SettingField note{"sync-pc-note", locale_.text("sync.pc-note"), "", ControlStyle::Note};
        note.plain = true;
        note.enabled = false;
        result.fields.push_back(std::move(note));
        return result;
    }
    auto add = [&](std::string id, std::string title, std::string label) {
        SettingField f{"sync-" + id, std::move(title), std::move(label), ControlStyle::Button};
        f.action = {ControlKind::DeviceSync, 0, std::move(id)};
        result.fields.push_back(std::move(f));
    };
    add("toggle", locale_.text("sync.with", {{"device", pc_ ? "Steam Frame" : "PC"}}), "");
    auto& toggle = result.fields.back();
    toggle.style = ControlStyle::Checkbox;
    toggle.checked = enabled_;
    toggle.note = notice();
    if (enabled_) {
        if (pc_ && state_.starts_with("direction ")) {
            add("frame", locale_.text("sync.use", {{"device", "Steam Frame"}}), "Steam Frame → PC");
            add("pc", locale_.text("sync.use", {{"device", "PC"}}), "PC → Steam Frame");
        } else if (!pairing_field().empty()) {
            add(state_, "", locale_.text("sync.pair"));
            result.fields.back().enabled = false;
            add("cancel", "", locale_.text("button.cancel"));
        } else if (pc_ && (state_ == "discover" || state_ == "choose")) {
            if (state_ == "choose") {
                for (auto& [id, name] : candidates_) {
                    add("select " + id, name, locale_.text("sync.select"));
                }
            }
            add("cancel", "", locale_.text("button.cancel"));
        } else {
            if (pc_) {
                add("start", "", locale_.text("sync.start"));
            }
            SettingField note{"sync-note", locale_.text("sync.note"), "", ControlStyle::Note};
            note.plain = true;
            result.fields.push_back(note);
        }
    }
    for (auto& [id, name] : peers_) {
        const bool active = state_ == "linked " + id || (streaming_ && state_ == "direction " + id);
        add("forget " + id, active ? "✓ " + name : name, locale_.text("sync.unpair"));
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
            start();
        } else {
            std::error_code ec;
            fs::remove(path, ec);
            if (!ec) {
                enabled_ = true;
                start();
            }
        }
    } else if (op == "profiles-reloaded" && enabled_) {
        send(op);
    } else if (op.starts_with("forget ") && peers_.contains(op.substr(7))) {
        send(op);
    } else if (enabled_ && pc_) {
        const bool digits = (state_ == "code" || state_ == "wrong") && op.starts_with("pair ") &&
                            op.size() == 11 &&
                            op.find_first_not_of("0123456789", 5) == std::string::npos;
        if (state_.starts_with("direction ") && (op == "pc" || op == "frame")) {
            send("choose " + state_.substr(10) + " " + op);
        } else if (op == "cancel" || op == "start" || digits || (state_ == "reopen" && op == "retry") ||
                   (state_ == "choose" && op.starts_with("select ") &&
                    candidates_.contains(op.substr(7)))) {
            send(op);
        }
    }
}
bool SettingsSync::can_apply(App& app) const {
    const bool editing = app.settings_open_ || app.desktop_settings_;
    const bool draft = editing && (app.address_ || app.confirm_ != App::Confirm::None ||
                                   app.languages_ || app.themes_ || app.settings_ui_.popup_open() ||
                                   !app.pressed_controls_.empty() || app.settings_draft_changed());
    return writing_.empty() && !draft && !app.shortcut_editor_ && !app.dictation_open_ &&
           !app.dragging_ && app.idle_for_update() && app.settings_writer_.idle();
}
void SettingsSync::apply(App& app, const std::string& id) {
    const bool editing = app.settings_open_ || app.desktop_settings_;
    bool setup_device = false;
    ProfileChanges changes;
    ImportReceipts writes;
    // A gesture or edit can start between the readiness check and staging.
    if (!can_apply(app) || !same_files(config_, id, setup_device, changes, writes)) {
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
        auto shortcuts = merge_profiles(parse_shortcuts(serialized), app.shortcuts_, changes);
        // Never import commands, shell or system settings, server destinations,
        // routing choices, or device-local panel placement and activation.
        const auto current = app.settings_;
        incoming.start_with_steamos = current.start_with_steamos;
        incoming.replace_native_keyboard = current.replace_native_keyboard;
        incoming.streaming_support = current.streaming_support;
        incoming.passthrough = current.passthrough;
        incoming.keep_open = current.keep_open;
        incoming.hide_empty_profiles = current.hide_empty_profiles;
        incoming.pinned = current.pinned;
        incoming.num_lock = current.num_lock;
        incoming.focus_tooltip = current.focus_tooltip;
        incoming.desktop_unicode_paste = current.desktop_unicode_paste;
        incoming.dictation = pc_ && setup_device ? "device" : current.dictation;
        incoming.dictation_direct = current.dictation_direct;
        incoming.dictation_fallback = current.dictation_fallback;
        incoming.dictation_device_model = current.dictation_device_model;
        incoming.dictation_send_gap = current.dictation_send_gap;
        incoming.pc_dictation_gap = current.pc_dictation_gap;
        incoming.dictation_send_paste = current.dictation_send_paste;
        incoming.dictation_server = current.dictation_server;
        incoming.dictation_recent_servers = current.dictation_recent_servers;
        incoming.dictation_server_by_shell = current.dictation_server_by_shell;
        incoming.dictation_model = current.dictation_model;
        incoming.developer_options = current.developer_options;
        // The file describes the main keyboard. A local toolbar selection
        // remains the typing keyboard while the same main and favorite exist.
        const auto main = incoming.active;
        const LanguagePair typing{current.active.layout, current.active.language};
        if (LanguagePair{main.layout, main.language}.matches(app.default_) &&
            std::any_of(incoming.favorites.begin(), incoming.favorites.end(),
                        [&](const Favorite& f) { return typing.matches(f.selection); })) {
            incoming.active = {typing.layout, typing.language, main.theme};
        }
        app.allow_slow_work();
        if (incoming.active != current.active) {
            app.activate(incoming.active);
        }
        app.settings_ = incoming;
        // As with local Apply and Reload, hiding the script switch must
        // leave the next flick in Hiragana even if the layout didn't change.
        app.katakana_ = app.katakana_ && incoming.flick_katakana;
        app.default_ = app.persisted_active_ = main;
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
        app.save(std::move(writes.config));
        app.save_shortcuts(std::move(writes.shortcuts));
        import_submissions_ = app.settings_writer_.submissions();
        app.dirty = true;
        state_ = "saving";
    } catch (const std::exception&) {
        send("invalid " + id);
    }
}
void SettingsSync::poll(App& app, double now) {
    if (now < next_ || (!enabled_ && socket_ < 0)) {
        return;
    }
    play_.tick(now);
    next_ = play_.connected() ? now : now + (streaming_ ? .04 : .2);
    const auto old = state_;
    bool lists_changed = false;
    if (socket_ < 0 && now >= retry_) {
        retry_ = now + 15;
        start();
    }
    if (!writing_.empty() && app.settings_writer_.idle()) {
        app.update_save_status();
        app.take_shortcuts_result();
        const bool edited = app.settings_writer_.submissions() != import_submissions_;
        send(failed_ ? "write-failed " + writing_
                     : "saved " + writing_ + (edited ? " edited" : " clean") + " " +
                           std::to_string(changed(config_ / "config.json")) + " " +
                           std::to_string(changed(config_ / "shortcuts.json")));
        writing_.clear();
    }
    for (int i = 0; i < 10 && socket_ >= 0; ++i) {
        char buf[12 * 1024];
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
        if (event.starts_with("play-")) {
            const auto space = event.find(' ');
            if (space == event.npos) {
                continue;
            }
            const auto op = event.substr(0, space);
            if (op == "play-start") {
                std::istringstream incoming(event.substr(space + 1));
                std::string session, key;
                unsigned generation{}, pid{};
                if (incoming >> generation >> session >> pid >> key && enabled_ &&
                    generation == route_ && session.size() == 16 && peers_.contains(key) &&
                    (pc_ ? companion_mode_ && headset_.empty() && !pid
                         : pid && pid == play_pid_ && !headset_.empty())) {
                    play_.begin(session, now);
                } else if (session.size() == 16) {
                    send("play-send " + session + " stop");
                }
            } else {
                play_.event(op, std::string_view(event).substr(space + 1), now);
            }
            continue;
        }
        if (event.starts_with("transfer ")) {
            const auto prefix = "transfer " + std::to_string(route_) + " ";
            if (enabled_ && !headset_.empty() && event.starts_with(prefix)) {
                const auto value = event.substr(prefix.size());
                // Initial connection samples before the PC acknowledges it.
                // This request alone must never hide or take over the panel.
                sample_requested_ = !pc_ && value == "sample";
                if (sample_requested_) {
                    continue;
                }
                if (value == "end" || value == "away" || value == "stay") {
                    streaming_ = value != "end";
                    away_ = value == "away";
                    incoming_panel_.reset();
                } else {
                    const bool on_link = value.starts_with("home ");
                    if (auto panel = PanelSnapshot::decode(on_link ? value.substr(5) : value)) {
                        streaming_ = on_link || pc_;
                        away_ = false;
                        incoming_panel_ = *panel;
                    }
                }
                sent_panel_.clear();
                lists_changed = true;
            }
        } else if (event == "peers" || event == "candidates") {
            (event == "peers" ? peers_ : candidates_).clear();
            lists_changed = true;
        } else if (event.starts_with("peer ") || event.starts_with("candidate ")) {
            auto& list = event.starts_with("peer ") ? peers_ : candidates_;
            const auto begin = event.find(' ') + 1, end = event.find(' ', begin);
            if (end != std::string::npos) {
                list[event.substr(begin, end - begin)] = event.substr(end + 1);
                lists_changed = true;
            }
        } else if (event.starts_with("setup-download ")) {
            const auto prefix = "setup-download " + std::to_string(route_) + " ";
            if (pc_ && enabled_ && !headset_.empty() && event.starts_with(prefix)) {
                setup_link_ = event.substr(prefix.size());
            }
        } else if (event.starts_with("apply ") || event.starts_with("check ")) {
            // Reject work still in the pipe from a previous VR connection.
            const auto end = event.find(' ', 6);
            if (!enabled_ || headset_.empty() || end == std::string::npos ||
                event.substr(6, end - 6) != std::to_string(route_)) {
                continue;
            }
            const auto id = event.substr(end + 1);
            if (event.starts_with("check ")) {
                send((can_apply(app) ? "accept " : "busy ") + id);
            } else {
                apply(app, id);
            }
        } else {
            if (event == "ready" || event == "idle" || event == "looking" || event == "discover") {
                setup_link_.clear();
            }
            state_ = event;
        }
    }
    if (!setup_link_.empty()) {
        const auto& model = app.settings_.dictation_device_model;
        // Retire the setup request when already satisfied, explicitly
        // superseded, or accepted by the downloader. A busy app can wait.
        bool accepted = app.settings_.dictation != "device" || app.model_sizes(model).download == 0;
        if (!accepted && !app.download_ && !app.model_in_use() && !app.capturing_ &&
            app.idle_for_update()) {
            app.start_download(model);
            // On helper failure, wait for the next offer instead of retrying
            // a failed start on every frame.
            if (!app.download_) {
                setup_link_.clear();
            }
        }
        if (accepted || (app.download_ && app.download_->model == model)) {
            send("download-accepted " + std::to_string(route_) + " " + setup_link_);
            setup_link_.clear();
        }
    }
    if (old != state_ || lists_changed) {
        app.update_settings_ui();
        app.dirty = true;
    }
}
} // namespace framekeyboard

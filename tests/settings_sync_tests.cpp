#include "framekeyboard/app.hpp"
#include "framekeyboard/private_file.hpp"
#include "framekeyboard/settings_sync.hpp"
#include "framekeyboard/shortcut_editor.hpp"
#include <chrono>
#include <iostream>
#include <thread>
#include <unistd.h>
using namespace framekeyboard;
using namespace std::chrono_literals;
namespace {
void check(bool ok, const char* error) {
    if (!ok) {
        throw std::runtime_error(error);
    }
}
struct Temp {
    std::string name = "/tmp/fk-sync-XXXXXX";
    Temp() { check(mkdtemp(name.data()), "mkdtemp"); }
    ~Temp() {
        std::error_code ec;
        fs::remove_all(name, ec);
    }
};
void profiles() {
    ShortcutAction run;
    run.kind = ShortcutAction::Kind::Run;
    run.script = "local.sh";
    ShortcutAction keys;
    keys.chords.push_back({{"ControlLeft"}, "KeyC"});
    ShortcutModel local, remote;
    local.profiles.push_back({"p", "Test", {{"Run", run}}});
    remote.profiles.push_back({"p", "Test", {{"Copy", keys}}});
    auto result = merge_profiles(remote, local);
    check(result.profiles.front().buttons.size() == 2 &&
              result.profiles.front().buttons.front().action == run,
          "local action lost");
    bool rejected = false;
    try {
        merge_profiles(local, remote);
    } catch (const std::exception&) {
        rejected = true;
    }
    check(rejected, "received Run button accepted");
    ShortcutEditor first({}, nullptr), second({}, nullptr);
    first.add_profile("One");
    second.add_profile("Two", true);
    check(first.saved().profiles.front().id != second.saved().profiles.front().id,
          "independent devices allocated the same profile");
    check(first.saved().profiles.front().created_on == "frame" &&
              second.saved().profiles.front().created_on == "pc",
          "creation platform lost");
    local.profiles.front().id = remote.profiles.front().id = "p1";
    local.free_profile = "p1";
    local.apps.push_back({{AppIdentity::Kind::Program, "dummy"}, "Dummy", "p1"});
    auto split = merge_profiles(remote, local);
    check(split.profiles.size() == 2 && split.profiles.front().buttons.size() == 1 &&
              split.profiles.front().buttons.front().action == keys && split.free_profile != "p1" &&
              split.apps.front().profile == split.free_profile &&
              split.profile(split.free_profile)->buttons.front().action == run,
          "legacy profile collision redirected a local button or app");
    check(merge_profiles(remote, split) == split, "same sync must preserve the split");
    // A shared legacy profile can be renamed on either side before or
    // after migration. The first GUID, app tie and picks must survive.
    auto existing = remote;
    existing.profiles.push_back({"other", "Other", {}});
    existing.free_profile = "other";
    existing.earlier_picks = {"p1"};
    existing.apps = local.apps;
    remote.profiles.front().name = "Renamed";
    remote.profiles.push_back(existing.profiles.back());
    const auto upgraded = merge_profiles(remote, existing);
    const auto id = upgraded.profiles.at(0).id;
    check(id.size() == 32 && upgraded.profiles.size() == 2 && upgraded.profiles[0].legacy_id == "p1" &&
              upgraded.profiles[0].created_on == "frame" && upgraded.apps.front().profile == id &&
              upgraded.earlier_picks.front() == id,
          "legacy rename lost profile identity or local assignments");
    auto restarted = parse_shortcuts(serialize_shortcuts(upgraded));
    remote.profiles[0].name = "Again";
    restarted = merge_profiles(remote, restarted);
    auto next = merge_profiles(restarted, existing);
    check(next.profiles.size() == 2 && next.profiles[0].id == id && next.apps.front().profile == id &&
              next.profiles[0].name == "Again" && next.earlier_picks.front() == id,
          "a second PC must adopt the same GUID and keep its own bindings");
    // The other headset also calls its mixed profile p1. A copy of the
    // first headset's profile must not inherit the second one's local Run.
    ProfileChanges second_headset;
    const auto second_id = new_shortcut_profile_id();
    second_headset.migrations["p1"] = second_id;
    auto mixed = local;
    mixed.profiles[0].buttons.push_back({"Copy", keys});
    const auto separate = merge_profiles(upgraded, mixed, second_headset);
    check(separate.profiles.size() == 3 && separate.profile(id)->buttons.size() == 1 &&
              separate.profile(second_id) && separate.profile(second_id)->buttons.size() == 1 &&
              separate.profile(second_id)->buttons[0].action == run &&
              separate.apps[0].profile == second_id && separate.free_profile == second_id,
          "unrelated legacy profiles shared an assignment or local Run");
    second_headset.migrations["p1"] = id;
    const auto returned = merge_profiles(upgraded, mixed, second_headset);
    check(returned.profiles.size() == 2 && returned.profile(id)->buttons.size() == 2 &&
              returned.apps[0].profile == id && returned.free_profile == id,
          "originating headset failed to recognize its own renamed profile");
    // The same program can be assigned differently on each host.
    const AppIdentity app{AppIdentity::Kind::Desktop, "org.example.Editor"};
    ShortcutModel shared;
    shared.profiles = {{"one", "First", {}}, {"two", "Second", {}}};
    auto a = shared, b = shared;
    a.assign(app, "Editor", "one");
    b.assign(app, "Editor", "two");
    check(merge_profiles(a, b).profile_for(app)->id == "two" &&
              merge_profiles(b, a).profile_for(app)->id == "one" &&
              merge_profiles(a, shared).apps.empty(),
          "app assignments must belong to this host");
}
void recover_native_save(const fs::path& worker, const std::string& scenario) {
    const bool keep_local = scenario == "retained";
    Temp temp;
    Options options;
    options.mode = Mode::Vr;
    options.steamvr_desktop = true;
    options.input = InputBackend::DesktopPortal;
    options.config_dir = fs::path(temp.name) / scenario;
    options.models_dir = options.config_dir / "models";
    Settings defaults;
    defaults.hide_numpad = keep_local;
    defaults.dictation = "off";
    save_settings(options.config_dir, defaults);
    ShortcutModel model;
    model.profiles.push_back({"old", "Old", {}});
    if (scenario == "private") {
        // A legacy mixed bar keeps its own Run when the incoming bar is upgraded.
        model.profiles[0].id = "p1";
        ShortcutAction keys;
        keys.chords.push_back({{}, "KeyA"});
        model.profiles[0].buttons.push_back({"Key", keys});
    }
    if (keep_local || scenario == "private") {
        ShortcutAction run;
        run.kind = ShortcutAction::Kind::Run;
        run.script = "private-test.sh";
        ShortcutButton button{"Private", run};
        button.run_id = std::string(32, 'b');
        model.profiles[0].buttons.push_back(button);
    }
    check(write_private_file(shortcuts_path(options.config_dir), serialize_shortcuts(model)),
          "seed previous shortcuts");
    NullSink sink;
    App app(options, sink, [&](const Settings& settings) {
        if (settings.hide_numpad &&
            (scenario == "reverted" || scenario == "edited" || scenario == "private")) {
            throw std::runtime_error("simulated preferences write failure");
        }
        save_settings(options.config_dir, settings);
    });
    app.flush_settings();
    SettingsSync worker_link(worker, options.config_dir, options.models_dir, true, app.localization());
    worker_link.headset(std::string(64, 'b'));
    const auto end = monotonic_seconds() + 8;
    while (!fs::exists(options.config_dir / "recovered")) {
        check(monotonic_seconds() < end, "native sync recovery timed out");
        if (scenario == "private" && fs::exists(options.config_dir / "reload")) {
            app.reload();
            app.flush_settings();
            fs::remove(options.config_dir / "reload");
        }
        worker_link.poll(app, monotonic_seconds());
        std::this_thread::sleep_for(20ms);
    }
}
void session(const fs::path& worker, bool from_frame) {
    Temp temp;
    auto root = fs::path(temp.name);
    const auto favorite =
        from_frame ? LanguagePair{"ja-flick-12", "ja-flick"} : LanguagePair{"en-us-full", "ru-ru"};
    auto make = [&](bool pc) {
        Options o;
        o.mode = Mode::Vr;
        o.input = pc ? InputBackend::DesktopPortal : InputBackend::Ei;
        o.steamvr_desktop = pc;
        o.config_dir = root / (pc ? "pc" : "frame");
        o.models_dir = o.config_dir / "models";
        o.theme_previews_dir = o.config_dir / "themes";
        Settings s;
        s.favorites = {{"extra", "Extra", {favorite.layout, favorite.language, "graphite"}}};
        s.remember_last_language = true;
        s.remembered_language = favorite;
        s.flick_katakana = pc;
        o.wait_for_japanese = true;
        s.use_drag_to_move = pc;
        s.pinned = pc;
        s.hide_empty_profiles = pc;
        s.shortcuts = true;
        s.dictation = pc ? "server" : "off";
        s.dictation_direct = pc;
        s.dictation_send_gap = pc ? 10 : 40;
        s.dictation_server = pc ? "localhost:9001" : "localhost:9002";
        save_settings(o.config_dir, s);
        return o;
    };
    auto pc = make(true), frame = make(false);
    auto bars = parse_shortcuts(
        R"({"schema_version":1,"profiles":[{"id":"test","name":"Example","buttons":[{"label":"Copy","action":{"kind":"keys","chords":[{"modifiers":["ControlLeft"],"key":"KeyC"}]}},{"label":"Local","action":{"kind":"run","script":"private.sh"}}]}],"apps":[]})");
    const auto& source = from_frame ? frame : pc;
    const auto& dest = from_frame ? pc : frame;
    bars.profiles[0].id = "p1";
    bars.apps.push_back({{AppIdentity::Kind::Desktop, "org.example.Owner"}, "Owner", "p1"});
    bars.profiles.push_back({"run-only", "Tools", {bars.profiles.front().buttons.back()}});
    const auto sample = bars.profiles.front().buttons.back();
    bars.profiles.push_back({"edits", "Edit", {sample, sample, sample}});
    for (int i = 0; i < 14; ++i) {
        bars.profiles.push_back({"extra" + std::to_string(i), "Extra", {bars.profiles[0].buttons[0]}});
    }
    bars.free_profile = bars.profiles.back().id;
    check(write_private_file(shortcuts_path(source.config_dir), serialize_shortcuts(bars)),
          "seed profiles");
    NullSink sink;
    App a(pc, sink), b(frame, sink);
    const auto tap = [&](const char* id) {
        const auto view = a.view();
        for (const auto& key : view.layout->keys) {
            if (key.id == id) {
                const auto r = panel_rect(view, key.bounds);
                const double x = r.x + r.width / 2, y = r.y + r.height / 2;
                a.down(1, x, y, monotonic_seconds());
                a.up(1, x, y);
                return;
            }
        }
        throw std::runtime_error("missing flick key");
    };
    if (from_frame) {
        tap("Flick-script");
        check(a.view().flick_katakana, "fixture should start in Katakana");
    }
    SettingsSync server(worker, frame.config_dir, frame.models_dir, false, b.localization());
    std::unique_ptr<SettingsSync> client;
    auto wait = [&](auto match, const char* why) {
        const auto end = monotonic_seconds() + 12;
        for (;;) {
            double now = monotonic_seconds();
            server.poll(b, now);
            if (client) {
                client->poll(a, now);
            }
            if (match()) {
                return;
            }
            check(now < end, why);
            std::this_thread::sleep_for(20ms);
        }
    };
    wait([&] { return fs::exists(root / "port"); }, "test worker not started");
    auto connect = [&] {
        client =
            std::make_unique<SettingsSync>(worker, pc.config_dir, pc.models_dir, true, a.localization());
    };
    connect();
    const std::string headset(64, 'a');
    server.headset(headset);
    auto action = [](auto& service, std::string prefix) {
        for (auto& f : service.card().fields) {
            if (f.action.value.starts_with(prefix)) {
                return f.action.value;
            }
        }
        return std::string{};
    };
    wait([&] { return client->notice() == a.localization().text("sync.unpaired"); }, "idle state");
    check(!fs::exists(root / "window"), "automatic pairing window");
    auto check_pc_vr = [&] {
        const auto card = client->card(true);
        check(card.id == "sync" && card.fields.size() == 1, "PC VR exposes pairing details");
        const auto& row = card.fields.front();
        check(row.style == ControlStyle::Note && !row.enabled &&
                  row.action.kind != ControlKind::DeviceSync && row.value.empty() && row.note.empty() &&
                  row.label == a.localization().text("sync.pc-note"),
              "PC VR must only direct the user to the desktop app");
    };
    check_pc_vr();
    Localization translated;
    translated.load({}, {});
    translated.choose({}, "ru");
    {
        auto profile = root / "translated";
        fs::create_directories(profile);
        check(write_private_file(profile / "sync-disabled", "off"), "disable fixture");
        SettingsSync localized(worker, profile, profile / "models", true, translated);
        check(localized.card().title == "Синхронизация устройств" &&
                  localized.notice() == translated.text("sync.off") &&
                  localized.card(true).fields.front().label == translated.text("sync.pc-note"),
              "desktop, SteamVR and status copy must use the selected language");
    }
    client->command("start");
    auto prompt = [&] { return fs::exists(root / "window") && !action(*client, "code").empty(); };
    wait(prompt, "missing code window");
    check_pc_vr();
    client->command("pair 123456");
    wait([&] { return !action(*client, "wrong").empty(); }, "wrong code not rejected");
    check(fs::exists(root / "window") && action(server, "forget ").empty() &&
              action(*client, "forget ").empty(),
          "wrong code closed prompt or stored a pairing");
    check(a.use_drag_to_move() != b.use_drag_to_move(), "unapproved write");
    check(write_private_file(root / "close", "close"), "mock close");
    wait([&] { return !action(*client, "reopen").empty(); }, "closed prompt cannot be reopened");
    client->command("retry");
    wait(prompt, "Pair did not reopen the window");
    client->command("pair 012345");
    wait([&] { return client->notice() == a.localization().text("sync.direction"); },
         "no direction choice");
    check(a.use_drag_to_move() != b.use_drag_to_move(), "copied before choosing");
    a.show_desktop_settings();
    b.show_settings();
    check_pc_vr();
    check(server.card(true).fields.size() > 1, "Frame must retain its own pairing controls");
    if (from_frame) {
        // Reproduce a saved pairing left at the first-copy prompt across a PC restart.
        client.reset();
        connect();
        wait([&] { return client->notice() == a.localization().text("sync.direction"); },
             "lost pending first copy");
    } else {
        client->command("pc");
        wait([&] { return client->notice() == a.localization().text("sync.waiting"); }, "no idle link");
    }
    check(!fs::exists(root / "window") && a.use_drag_to_move() != b.use_drag_to_move(),
          "pairing required VR or copied without VR");
    check(write_private_file(root / "stream", "connected"), "mock stream");
    PanelSnapshot opening{from_frame, .82, .1,
                          Transform{{{1, 0, 0, .14}, {0, 1, 0, -.2}, {0, 0, 1, .32}}}, true};
    auto cached = opening;
    (*cached.offset)[1][3] = -.48; // Frame bar height differs from the PC Desktop.
    opening.dashboard = false;
    opening.bar_offset = cached.offset;
    (*opening.offset)[1][3] = -.04;
    auto sample_opening = [&] {
        wait([&] { return server.sample_requested(); }, "no fresh initial placement requested");
        check(!server.away() && !client->streaming(), "sampling took over before acknowledgement");
        server.depart(opening);
    };
    server.publish_panel(cached);
    client->headset(std::string(64, 'b'));
    auto until = monotonic_seconds() + .65;
    wait(
        [&] {
            check(a.use_drag_to_move() != b.use_drag_to_move() && client->notice() != "Connected",
                  "wrong headset initiated sync");
            return monotonic_seconds() > until;
        },
        "route timeout");
    check(!server.streaming() && !client->streaming(), "unmatched route took keyboard");
    client->headset(headset);
    sample_opening();
    if (from_frame) {
        wait(
            [&] {
                return server.streaming() && client->streaming() &&
                       client->notice().starts_with("Connected");
            },
            "pending first copy blocked the panel");
        check_pc_vr();
        check(client->take_panel() == opening, "pending copy blocked initial handoff");
        // Switch dashboard tabs repeatedly without ever disconnecting VR.
        auto desktop = opening;
        desktop.width = 1.32;
        (*desktop.offset)[1][3] = -.46;
        client->publish_panel(desktop);
        client->desktop_page(false);
        client->publish_panel({false}); // A late guard dismissal belongs to the outgoing view.
        wait(
            [&] {
                return server.streaming() && client->streaming() && client->away() && !server.away();
            },
            "in-stream handoff to Gamescope");
        check(server.take_panel() == desktop, "lost open PC state or scale when Desktop deselected");
        for (bool open : {false, true}) {
            auto changed = desktop;
            changed.open = open;
            changed.width = open ? .94 : 1.17;
            server.publish_panel(changed);
            client->desktop_page(true);
            wait([&] { return server.away(); }, "missing delayed departure");
            client->desktop_page(false);
            server.depart(changed);
            wait([&] { return !server.away(); }, "rapid reversal did not restore Steam Frame");
            check(client->away() && !client->take_panel() && server.take_panel() == changed,
                  "reversed handoff used a stale PC snapshot");
        }
        auto local = cached;
        local.width = .93;
        local.curvature = .14;
        (*local.offset)[0][3] = .3;
        server.publish_panel(local);
        client->desktop_page(true);
        wait([&] { return server.away(); }, "outgoing Gamescope panel");
        local.dashboard = false;
        local.bar_offset = local.offset;
        (*local.offset)[1][3] = -.06;
        server.depart(local);
        wait([&] { return server.away() && !client->away(); }, "in-stream handoff to Desktop");
        check(client->take_panel() == local, "lost Frame placement on return to Desktop");
        auto pending = opening;
        pending.open = false;
        pending.width = .91;
        client->publish_panel(pending);
        client->desktop_page(false);
        wait([&] { return client->away() && !server.away(); }, "closed return to Gamescope");
        check(server.take_panel() == pending, "closed PC keyboard must stay closed on Gamescope");
        server.publish_panel(pending);
        client->desktop_page(true);
        wait([&] { return server.away() && !client->away(); }, "closed return to Desktop");
        check(client->take_panel() == pending, "closed local keyboard must stay closed on PC");
        client->publish_panel(pending);
        auto heartbeat = monotonic_seconds() + 1.3;
        wait(
            [&] {
                check(a.use_drag_to_move() != b.use_drag_to_move() &&
                          !fs::exists(pc.config_dir / ".sync/incoming/request.json") &&
                          !fs::exists(frame.config_dir / ".sync/incoming/request.json"),
                      "settings transferred without explicit direction");
                return monotonic_seconds() > heartbeat;
            },
            "heartbeat");
        client->headset({});
        fs::remove(root / "stream");
        wait([&] { return !server.streaming() && !client->streaming(); }, "pending stream ended");
        check(server.take_panel() == pending, "pending copy blocked return to Frame");
        server.publish_panel(cached);
        check(write_private_file(root / "stream", "connected"), "resume pending stream");
        client->headset(headset);
        (*opening.offset)[1][3] = .09; // This reconnect needs a new viewer sample.
        sample_opening();
        wait([&] { return client->streaming() && server.streaming(); }, "lost pending pairing");
        // Looking at the language and theme pickers does not edit the
        // draft. A real pending edit must still block the incoming copy.
        for (auto kind : {ControlKind::OpenLanguages, ControlKind::OpenThemes}) {
            a.desktop_settings_action({kind});
            a.back();
        }
        a.desktop_settings_action({ControlKind::Vibration});
        client->command("frame");
        wait([&] { return client->notice() == "Finish editing to sync"; },
             "incoming copy ignored a real desktop edit");
        check(a.use_drag_to_move() != b.use_drag_to_move(), "sync overwrote pending changes");
        a.desktop_settings_action({ControlKind::Vibration});
    }
    wait([&] { return server.notice() == "Connected" && client->notice() == "Connected"; },
         "first copy failed");
    check_pc_vr();
    check(server.streaming() && client->streaming() && client->take_panel() == opening,
          "Frame panel visibility or placement lost on arrival");
    auto returning = opening;
    returning.open = !opening.open;
    returning.width = 1.26;
    (*returning.offset)[0][3] = .42;
    client->publish_panel(returning);
    check(a.use_drag_to_move() == !from_frame && b.use_drag_to_move() == !from_frame,
          "incorrect first direction");
    check(a.desktop_settings_open() && b.view().settings, "untouched editors closed during sync");
    a.close_desktop_settings();
    b.back();
    check(a.pinned() && !b.pinned(), "device-local option changed");
    std::vector<std::string> errors;
    auto saved = load_settings(dest.config_dir, errors);
    check(saved.hide_empty_profiles == from_frame, "empty profile visibility must stay local");
    check(favorite.matches(a.selection()) && favorite.matches(b.selection()) &&
              saved.active.language == "en-us",
          "sync must preserve the active favorite separately from the saved main keyboard");
    if (from_frame) {
        check(!a.view().flick_script_key && !a.view().flick_katakana, "hidden Katakana still active");
        tap("Flick-a");
        check(a.view().preedit == "あ", "first flick after sync must use Hiragana");
        a.cancel();
    }
    check(errors.empty() && saved.dictation_server == (from_frame ? "localhost:9001" : "localhost:9002"),
          "server destination crossed link");
    check(saved.dictation == (from_frame ? "server" : "off") && saved.dictation_direct == from_frame &&
              saved.dictation_send_gap == (from_frame ? 10 : 40),
          "speech preferences crossed the link");
    ShortcutStore store(shortcuts_path(dest.config_dir));
    auto loaded = store.load();
    check(loaded.model.profiles.size() == bars.profiles.size() &&
              loaded.model.profiles[0].buttons.size() == 1 &&
              loaded.model.profiles[0].buttons[0].action.kind == ShortcutAction::Kind::Keys,
          "unsafe shortcut copy");
    const auto shared_id = loaded.model.profiles[0].id;
    check(shared_id.size() == 32 && loaded.model.profiles[0].legacy_id == "p1" &&
              loaded.model.apps.empty(),
          "legacy migration leaked local app assignment");
    ShortcutStore original(shortcuts_path(source.config_dir));
    wait(
        [&] {
            const auto source_copy = original.load().model;
            const auto* first = source_copy.profile(shared_id);
            return first && first->buttons.size() == 2 && first->remote_buttons.empty() &&
                   source_copy.apps.size() == 1 && source_copy.apps.front().profile == shared_id;
        },
        "first copy did not return the profile GUID to the source");
    const auto& empty = loaded.model.profiles[1];
    check(empty.id == "run-only" && empty.name == "Tools" && empty.buttons.empty() &&
              empty.remote_runs.size() == 1,
          "missing remote-only profile or marker");
    // Edit via the same controller as the desktop window.
    a.show_desktop_settings();
    a.desktop_settings_action({ControlKind::UseDragToMove});
    a.desktop_settings_action({ControlKind::Apply});
    wait([&] { return a.use_drag_to_move() == from_frame && b.use_drag_to_move() == from_frame; },
         "later desktop edit did not reach Frame");
    check(favorite.matches(b.selection()), "an unrelated edit reset the typing language");
    auto& owner = from_frame ? b : a;
    const auto picker = owner.view().shortcut_bar.value().picker;
    const double x = picker.x + picker.width / 2, y = picker.y + picker.height / 2;
    owner.move(1, x, y);
    owner.down(1, x, y, monotonic_seconds());
    owner.up(1, x, y);
    check(owner.view().shortcut_bar.value().menu.value().rows.back().shown,
          "open picker should be scrolled to the last row");
    ShortcutEditor edit(store.load().model, nullptr);
    // Remove the rows above the selection without dismissing its picker.
    while (edit.model().profiles.size() > 4) {
        edit.select_profile(3);
        edit.delete_profile();
    }
    edit.select_profile(2);
    check(edit.selected_profile()->buttons.size() == 3, "expected three remote references");
    check(edit.selected_button()->remote && edit.selected_button()->action.command.empty() &&
              edit.selected_button()->action.script.empty(),
          "remote editor must not expose launch data");
    edit.set_command("not-executed");
    check(edit.selected_button()->action.command.empty(), "foreign executable edit");
    edit.set_label("Renamed");
    edit.select_button(1);
    edit.set_kind(ShortcutAction::Kind::Keys);
    edit.set_chords({{{}, "KeyX"}});
    check(edit.selected_button()->action.kind == ShortcutAction::Kind::Run &&
              edit.selected_profile()->buttons[0].label == sample.label,
          "only the owning device can rename or replace a Run action");
    edit.delete_button(2);
    edit.select_profile(1);
    edit.delete_profile();
    check(!store.save(edit.saved()), "save explicit deletion");
    wait(
        [&] {
            auto after = original.load().model;
            auto* p = after.profile("edits");
            return p && p->buttons.size() == 2 && p->buttons[0].label == sample.label &&
                   p->buttons[0].action == sample.action && p->buttons[1].action == sample.action &&
                   !p->buttons[0].run_id.empty() && p->buttons[0].run_id != p->buttons[1].run_id &&
                   !after.profile("run-only") && after.profile(shared_id) &&
                   after.profile(shared_id)->buttons.size() == 2;
        },
        "confirmed deletion should reach the owner and leave other Run buttons alone");
    check(owner.view().shortcut_bar.value().menu.value().rows.size() == 3,
          "stale scroll position hid the remaining profiles");
    client->headset({});
    // SteamVR can close the PC process before VR Link drops its socket.
    std::this_thread::sleep_for(220ms);
    fs::remove(root / "stream");
    wait(
        [&] {
            return server.notice() == b.localization().text("sync.waiting") &&
                   client->notice() == a.localization().text("sync.waiting");
        },
        "stream end");
    wait([&] { return !server.streaming(); }, "return to Frame timed out");
    check(server.take_panel() == returning && !client->streaming(), "PC panel state did not return");
    server.publish_panel(returning);
    check(write_private_file(root / "stream", "connected"), "mock reconnect");
    client.reset();
    wait([&] { return server.notice() == b.localization().text("sync.waiting"); }, "disconnect");
    connect();
    client->headset(headset);
    client->desktop_page(false);
    wait([&] { return client->notice() == "Connected"; }, "trusted reconnect prompted again");
    check(client->away() && !server.away() && !server.sample_requested() && !client->take_panel(),
          "a Gamescope start must stay local");
    client->command("toggle");
    check(!client->streaming() && !client->take_panel(), "disabled panel handoff");
    check(fs::exists(pc.config_dir / "sync-disabled"), "disable did not persist");
    check(!action(*client, "forget ").empty(), "disable lost the pairing");
    client->command("toggle");
    wait([&] { return client->notice() == "Connected"; }, "toggle lost the pairing");
    auto& side = from_frame ? server : *client;
    side.command(action(side, "forget "));
    wait([&] { return action(*client, "forget ").empty() && action(server, "forget ").empty(); },
         "unpair did not propagate");
    check(!fs::exists(root / "window"), "unpair started a new pairing");
}
} // namespace
int main(int argc, char** argv) {
    try {
        check(argc == 2, "missing helper");
        profiles();
        recover_native_save(argv[1], "normalized");
        recover_native_save(argv[1], "retained");
        recover_native_save(argv[1], "repeated");
        recover_native_save(argv[1], "reverted");
        recover_native_save(argv[1], "edited");
        recover_native_save(argv[1], "private");
        session(argv[1], true);
        session(argv[1], false);
        std::cout << "Device sync loopback tests passed.\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}

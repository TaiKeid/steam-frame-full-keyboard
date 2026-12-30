#include "framekeyboard/app.hpp"
#include "framekeyboard/grip.hpp"
#include "framekeyboard/native_replacement.hpp"
#include "framekeyboard/placement.hpp"
#include "pc/desktop_session.hpp"
#include "pc/desktop_view.hpp"
#include "pc/drag_scroll.hpp"
#include "pc/settings_window.hpp"
#include "pc/status_window.hpp"
#include "pc/steamvr_session.hpp"
#include "simulator/field.hpp"
#include <SDL.h>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <unistd.h>

namespace {
using namespace framekeyboard;
using Session = pc::DesktopSession;
using Action = Session::Action;
constexpr Session::Snapshot stock{42, true, true, false, false};
constexpr Session::Snapshot legacy{42, true, false, true, false};
constexpr Session::Snapshot hidden{42, true, false, false, false};
constexpr Session::Snapshot panel{42, true, false, false, true};
void check(bool ok, const char* error) {
    if (!ok) {
        throw std::runtime_error(error);
    }
}

void dashboard_routes() {
    using enum pc::DashboardPage;
    using pc::dashboard_page;
    check(dashboard_page(true, true, false, false) == Desktop, "Desktop keyboard owner");
    check(dashboard_page(true, true, false, true) == Desktop, "Desktop guard must still see stock");
    check(dashboard_page(true, false, true, false) == Steam, "Steam library is a PC page");
    check(dashboard_page(true, false, true, true) == Steam, "Steam search is not Gamescope");
    check(dashboard_page(true, false, false, true) == Steam,
          "stock retains ownership during focus shift");
    check(dashboard_page(true, true, true, true) == Steam, "competing Steam field wins");
    check(dashboard_page(true, false, false, false) == Gamescope, "return to local Gamescope");
    check(dashboard_page(false, false, false, false) == Unknown,
          "missing overlays cannot imply a switch");
    check(pc::pc_page(Desktop) && pc::pc_page(Steam) && !pc::pc_page(Gamescope),
          "only local windows return the panel to Frame");
    for (const auto selected : {Desktop, Steam}) {
        pc::DashboardHandoff handoff;
        check(handoff.observe(selected, true, 1).pc == true, "missing initial PC page");
        DashboardAnchor tracker;
        const auto sample = [&](const Transform& tab) {
            return selected == Desktop ? tracker.update_pc(tab, {}, {}) : tracker.update_pc({}, tab, {});
        };
        const Transform old{{{1, 0, 0, 0}, {0, 1, 0, 1.15}, {0, 0, 1, -1}}};
        const Transform moved{{{0, 0, 1, -.93}, {0, 1, 0, 1.10}, {-1, 0, 0, -.25}}};
        const Transform offset{{{1, 0, 0, .012}, {0, 1, 0, -.29}, {0, 0, 1, .24}}};
        const auto before = *sample(old);
        check(!handoff.observe(Unknown, true, 2).pc, "closing the dashboard changed owners");
        check(!handoff.observe(Gamescope, true, 3).pc && handoff.pending(),
              "reopen without an active tab triggered a false handoff");
        check(!handoff.observe(Gamescope, true, 3.05).pc, "brief tab gap lost the PC mount");
        check(!tracker.update_pc({}, {}, {}), "read an inactive tab during reopen");
        const auto ready = handoff.observe(selected, true, 3.08);
        check(ready.pc == true && !ready.departing_open && !handoff.pending(),
              "reappearing tab did not keep the original placement");
        const auto after = *sample(moved);
        const auto panel = move_with_dashboard(compose(before, offset), before, after);
        const auto actual = relative_to(moved, panel);
        for (std::size_t r = 0; r < 3; ++r) {
            for (std::size_t c = 0; c < 4; ++c) {
                check(std::abs(actual[r][c] - offset[r][c]) < 1e-7,
                      "keyboard stayed behind after dashboard reopened elsewhere");
            }
        }
        check(!handoff.observe(Gamescope, true, 4).pc, "first local observation was final");
        check(!handoff.observe(Unknown, false, 4.1).pc && !handoff.pending(),
              "missing overlay did not interrupt a pending handoff");
        check(!handoff.observe(Gamescope, true, 5).pc, "old handoff deadline survived closure");
        const auto away = handoff.observe(Gamescope, false, 5.2);
        check(away.pc == false && away.departing_open == true && !handoff.pending(),
              "real local window lost visibility to the Desktop guard");
        check(!handoff.observe(Gamescope, false, 6).departing_open, "duplicate departure");
        check(handoff.observe(selected, false, 7).pc == true, "return to PC was delayed");
        handoff.observe(Gamescope, false, 8);
        check(handoff.observe(Gamescope, false, 8.2).departing_open == false,
              "a closed keyboard reopened on the local page");
    }
    check(!pc::dismiss_transfer(Steam, true, false) && !pc::dismiss_transfer(Desktop, true, false),
          "Focus mode keeps a transferred panel across PC tabs");
    check(pc::dismiss_transfer(Steam, false, false) && pc::dismiss_transfer(Steam, true, true) &&
              pc::dismiss_transfer(Desktop, true, true),
          "native keyboards always displace a transfer");
}

void desktop_window() {
    // Captured on Steam Frame in the Desktop app: the tab was visible
    // with a keyboard control, but the dashboard and active tab were off.
    struct Overlays {
        bool visible{true}, active{}, missing{}, bad_flags{};
        vr::VROverlayTransformType transform{vr::VROverlayTransform_DashboardTab};
        std::uint32_t flags{vr::VROverlayFlags_EnableControlBarKeyboard};
        vr::EVROverlayError FindOverlay(const char* name, vr::VROverlayHandle_t* out) {
            if (missing || std::string_view(name) != "valve.steam.desktop") {
                return vr::VROverlayError_UnknownOverlay;
            }
            *out = 42;
            return vr::VROverlayError_None;
        }
        bool IsActiveDashboardOverlay(vr::VROverlayHandle_t) { return active; }
        bool IsOverlayVisible(vr::VROverlayHandle_t) { return visible; }
        vr::EVROverlayError GetOverlayTransformType(vr::VROverlayHandle_t,
                                                    vr::VROverlayTransformType* type) {
            *type = transform;
            return vr::VROverlayError_None;
        }
        vr::EVROverlayError GetOverlayFlags(vr::VROverlayHandle_t, std::uint32_t* out) {
            *out = flags;
            return bad_flags ? vr::VROverlayError_InvalidHandle : vr::VROverlayError_None;
        }
    } overlays;
    auto window = [&] { return pc::desktop_view(&overlays, false); };
    check(window().selected && !pc::desktop_view(&overlays, true).selected,
          "desktop window must not bypass the active tab in the dashboard");
    overlays.active = true;
    check(pc::desktop_view(&overlays, true).selected, "regular Desktop tab lost");
    overlays.active = false;
    overlays.visible = false;
    check(!window().selected, "hidden Desktop window");
    overlays.visible = true;
    overlays.flags = 0;
    check(!window().selected, "missing Desktop keyboard control");
    overlays.flags = vr::VROverlayFlags_EnableControlBarKeyboard;
    overlays.bad_flags = true;
    check(!window().selected, "unreadable Desktop flags");
    overlays.bad_flags = false;
    overlays.transform = vr::VROverlayTransform_Absolute;
    check(!window().selected, "wrong Desktop transform");
    overlays.transform = vr::VROverlayTransform_DashboardTab;
    overlays.missing = true;
    check(!window().handle && !window().selected, "missing Desktop overlay");
    overlays.missing = false;

    Session s;
    s.frame(1, true, 0, 0);
    auto sample = [&](bool stock_visible, bool ours) {
        auto view = window();
        return Session::Snapshot{view.handle, view.selected, stock_visible, false, ours, false};
    };
    s.keyboard(true, 77, 42, .005, 1.01);
    check(!s.busy(), "window took a different owner's keyboard");
    s.keyboard(true, 42, 42, .005, 1.02);
    check(s.step(sample(true, false), 1.03) == Action::HideStock, "standalone Desktop button ignored");
    s.keyboard(false, 42, 42, .001, 1.04);
    s.step(sample(false, false), 1.05);
    check(s.report().open && !s.report().active, "present before typing");
    s.frame(1.06, true, s.report().request, 0);
    s.step(sample(false, true), 1.07);
    check(s.report().active, "standalone Desktop failed to activate");
    auto lost = s;
    lost.stop();
    lost.step(sample(false, false), 1.08);
    check(lost.step(sample(false, false), 1.09) == Action::RestoreStock, "missing window fallback");
    overlays.visible = false;
    check(s.step(sample(false, true), 1.08) == Action::None && !s.busy(),
          "invisible window retained the keyboard");
}

Session closing() {
    Session s;
    s.frame(1, true, 0, 0);
    s.keyboard(true, 42, 42, .002, 1.01);
    check(s.step(stock, 1.02) == Action::HideStock, "cannot start fresh handoff");
    check(s.step(stock, 1.03) == Action::None && !s.report().open, "hide must be one-shot");
    check(s.step(hidden, 1.04) == Action::None && !s.report().open, "wait for close event too");
    return s;
}
Session presenting() {
    auto s = closing();
    s.keyboard(false, 42, 42, 0, 1.05);
    check(s.step(stock, 1.06) == Action::None && !s.report().open, "visible stock forbids preview");
    check(s.step(hidden, 1.07) == Action::None && s.report().open && !s.report().active,
          "present first");
    s.frame(1.08, true, 19, 0);
    s.step(panel, 1.09);
    check(!s.report().active, "stale ack accepted");
    return s;
}
Session active() {
    auto s = presenting();
    s.frame(1.1, true, s.report().request, 0);
    s.step(hidden, 1.11);
    check(!s.report().active, "ack needs compositor visibility");
    s.step(panel, 1.12);
    check(s.report().active, "visible panel should activate");
    return s;
}
void sessions() {
    {
        Session s;
        s.frame(1, true, 0, 0);
        s.keyboard(true, 42, 42, .01, 1.02);
        check(s.step(hidden, 1.02) == Action::None, "wait for a visible keyboard");
        check(s.step(legacy, 1.05) == Action::HideStock, "legacy Desktop request skipped");
        s.keyboard(false, 42, 42, 0, 1.06);
        check(s.step(legacy, 1.07) == Action::None && !s.report().open, "legacy panel still visible");
        s.step(hidden, 1.09);
        check(s.report().open && !s.report().active, "legacy handoff");
        s.frame(1.1, true, s.report().request, 0);
        s.step(panel, 1.12);
        check(s.report().active, "legacy panel acknowledgement");
        s.stop();
        s.step(hidden, 1.2);
        check(s.step(hidden, 1.21) == Action::RestoreStock, "legacy restore");
        s.keyboard(true, 42, 42, .001, 1.22);
        check(s.step(legacy, 2.5) == Action::None && s.returning(),
              "guard drops restored legacy keyboard");
        s.keyboard(false, 42, 42, 0, 2.6);
        check(!s.busy(), "restored legacy session leaked");
    }
    {
        auto s = active();
        check(s.step(legacy, 1.14) == Action::None && !s.busy(), "competing legacy keyboard must win");
    }
    constexpr Session::Snapshot other_page{42, false, false, false, true, true};
    constexpr Session::Snapshot scene{42, false, false, false, true, false};
    {
        auto s = active();
        s.frame(1.15, true, 1, 0, true, false);
        s.step(other_page, 1.18);
        check(s.report().active, "Focus mode lost panel on page switch");
        s.dashboard_closed();
        s.step({42, false, false, false, false, false}, 1.2);
        check(s.report().active, "Focus mode forgot its panel with dashboard hidden");
        s.step(hidden, 1.25);
        check(s.report().open && !s.report().active, "did not wait for panel on re-entry");
        s.step(panel, 1.26);
        check(s.report().active, "Focus mode did not resume");
        s.keyboard(true, 55, 42, 0, 1.27);
        check(!s.busy(), "Focus mode took another keyboard");
    }
    {
        auto s = active();
        s.frame(1.15, true, 1, 0, false, true);
        s.dashboard_closed();
        s.step(scene, 1.2);
        check(s.report().active, "Stay open over apps lost panel");
        s.step(panel, 1.23);
        check(s.report().active, "reopening dashboard dropped panel");
        s.step(other_page, 1.24);
        check(!s.busy(), "Stay open over apps implicitly enabled Focus mode");
    }
    {
        auto s = active();
        s.frame(1.15, true, 1, 0, true, true);
        s.dashboard_closed();
        check(s.step(scene, 1.18) == Action::None && s.report().active, "combined toggles");
        s.stop();
        check(s.step(scene, 1.19) == Action::None && !s.busy(), "restored over an unrelated scene");
    }
    {
        auto s = active();
        s.dashboard_closed();
        check(!s.busy(), "default did not end with dashboard");
    }
    for (const auto& state : {Session::Snapshot{43, true, true, false, false},
                              Session::Snapshot{42, false, true, false, false},
                              Session::Snapshot{42, true, true, true, false}}) {
        Session s;
        s.frame(1, true, 0, 0);
        s.keyboard(true, 42, 42, 0, 1.01);
        check(s.step(state, 1.02) == Action::None && !s.busy(), "wrong owner/renderer accepted");
    }
    {
        Session s;
        s.keyboard(true, 42, 42, 0, 1);
        check(!s.busy(), "takeover before ready");
        s.frame(1, true, 0, 0);
        s.keyboard(true, 43, 42, 0, 1.03);
        check(!s.busy(), "Steam field taken");
        s.keyboard(true, 42, 42, .2, 1.21);
        check(!s.busy(), "stale event taken");
        s.keyboard(true, 42, 42, 0, 1.7);
        check(!s.busy(), "stale renderer taken");
    }
    {
        auto s = closing();
        s.keyboard(true, 88, 42, 0, 1.06);
        check(!s.busy() && s.step(stock, 1.08) == Action::None, "new request during close");
    }
    {
        auto s = closing();
        s.stop();
        s.keyboard(false, 42, 42, 0, 1.09);
        s.step(hidden, 1.1);
        check(s.step(hidden, 1.11) == Action::RestoreStock, "failure while closing lost original owner");
        s.keyboard(true, 42, 42, 0, 1.13);
        s.step(stock, 2.2);
        check(s.returning(), "guard left restored keyboard too early");
        s.step(hidden, 2.3);
        check(!s.busy(), "missing close left an orphaned guard");
    }
    {
        auto s = active();
        s.frame(1.15, true, 1, 1);
        s.step(panel, 1.16);
        check(s.step(hidden, 1.17) == Action::RestoreStock, "explicit fallback while healthy");
        s.keyboard(true, 42, 42, 0, 1.18);
        check(s.returning() && !s.report().open, "recaptured own restore");
    }
    {
        auto s = active();
        s.dismiss(999);
        check(s.report().active, "late X");
        s.dismiss(s.report().request);
        check(!s.busy() && s.step(hidden, 4) == Action::None, "X restores dismissed request");
        s.keyboard(true, 42, 42, 0, 1.2);
        check(s.step(stock, 1.21) == Action::HideStock, "fresh summon after X");
    }
    {
        auto s = active();
        s.keyboard(true, 42, 42, 0, 1.2);
        check(s.step(stock, 1.21) == Action::HideStock, "second press must toggle");
        s.keyboard(false, 42, 42, 0, 1.22);
        s.step(hidden, 1.23);
        check(!s.busy(), "button toggle resurrected");
    }
    {
        auto s = active();
        s.step({42, false, false, false, true}, 1.2);
        check(!s.busy() && s.step(hidden, 2) == Action::None, "reopen after switching away");
    }
    for (int path = 0; path < 4; ++path) {
        auto s = path == 3 ? presenting() : active();
        if (path == 0) {
            s.stop();
        }
        if (path == 1) {
            s.frame(1.2, true, 0, s.report().request);
        }
        if (path == 3) {
            s.frame(2, true, 0, 0);
        }
        s.step(panel, 2.01);
        check(!s.report().open && s.step(hidden, 2.02) == Action::RestoreStock,
              "restore on loss/fallback");
        s.keyboard(true, 42, 42, 0, 2.03);
        check(s.step(stock, 2.04) == Action::None && s.returning(), "must leave stock alone");
        s.keyboard(false, 42, 42, 0, 2.05);
        check(!s.busy(), "restored session leaked");
    }
    auto s = active();
    s.stop();
    s.step(panel, 1.14);
    s.keyboard(true, 43, 42, 0, 1.15);
    check(s.step(stock, 1.16) == Action::None && !s.busy(), "restore over a competitor");
}

void startup(const fs::path& proc) {
    using Watch = pc::SteamVrSession;
    using Phase = Watch::Phase;
    const auto process = [&](unsigned pid, std::string name, int started, char state = 'S') {
        const auto dir = proc / std::to_string(pid);
        fs::create_directories(dir);
        std::ofstream(dir / "comm") << name << '\n';
        std::ofstream stat(dir / "stat");
        stat << pid << " (" << name << ") " << state;
        for (int field = 4; field < 22; ++field) {
            stat << " 0";
        }
        stat << ' ' << started << '\n';
    };
    Watch late(proc);
    check(late.poll(0) == Phase::Waiting, "absent SteamVR closed app");
    process(42, "vrserver-helper", 10);
    process(43, "vrserver", 10, 'Z');
    check(late.poll(3) == Phase::Waiting, "stale process caused connection");
    process(43, "vrserver", 11);
    check(late.poll(5) == Phase::Starting, "server startup ignored");
    process(44, "vrcompositor", 12);
    check(late.poll(6) == Phase::Connect, "late SteamVR launch missed");
    late.retry(6);
    check(late.poll(7) == Phase::Starting && late.poll(8) == Phase::Connect, "OpenVR retry lost");
    late.attached();
    Watch early(proc);
    check(early.poll(9) == Phase::Connect, "already running SteamVR missed");
    early.attached();
    check(late.poll(10) == Phase::Attached && early.poll(10) == Phase::Attached, "duplicate attach");
    Watch companion(proc);
    check(companion.poll(9) == Phase::Connect, "companion missed SteamVR");
    companion.attached();
    companion.wait_for_restart();
    check(companion.poll(10) == Phase::Waiting && !companion.connected(),
          "reattached to the server still quitting");
    process(43, "vrserver", 13);
    check(companion.poll(11) == Phase::Connect, "companion missed a new server at the same PID");
    check(late.poll(11) == Phase::Finished && early.poll(11) == Phase::Finished,
          "server restart recycled old launch");
    Watch clean(proc);
    check(clean.poll(12) == Phase::Connect, "new launch after restart");
    clean.attached();
    fs::remove(proc / "43/stat");
    check(clean.poll(13) == Phase::Finished, "server disappearance ignored");
    companion.attached();
    check(companion.poll(13) == Phase::Finished, "lost server was not detached");
    companion.wait_for_restart();
    check(companion.poll(13.1) == Phase::Waiting, "companion ended between sessions");
    process(43, "vrserver", 14);
    check(clean.poll(14) == Phase::Finished, "session reopened after shutdown");
    check(companion.poll(14) == Phase::Connect, "companion did not reattach after server loss");
}
void receiver() {
    struct Temp {
        std::string path = "/tmp/framekeyboard-pc-test-XXXXXX";
        Temp() { check(mkdtemp(path.data()), "mkdtemp"); }
        ~Temp() {
            std::error_code error;
            fs::remove_all(path, error);
        }
    } temp;
    startup(fs::path(temp.path) / "proc");
    simulator::TextField field;
    simulator::FieldSink sink(field);
    Options opts;
    opts.mode = Mode::Vr;
    opts.steamvr_desktop = true;
    opts.input = InputBackend::DesktopPortal;
    opts.start_enabled = true;
    opts.config_dir = temp.path;
    opts.theme_previews_dir = opts.config_dir / "themes-cache";
    opts.clipboard = &sink;
    NativeReplacement replacement(sink, -1, [] { return -1; });
    App app(opts, replacement);
    app.set_interaction_active(false);
    app.tick(1);
    check(app.background_start() && app.resident_replacement() && app.replacement_ready() &&
              !app.start_with_steamos() && !app.streaming_support() && !app.keep_open() &&
              !app.passthrough(),
          "PC policy");
    app.set_native_session(true);
    app.set_native_request(1);
    app.set_interaction_active(true);
    app.tick(2);
    auto view = app.view();
    const auto toggle = [&](const char* id, double now) {
        const auto it = std::find_if(view.controls.begin(), view.controls.end(),
                                     [&](const auto& c) { return c.id == id; });
        check(it != view.controls.end() && it->enabled, "PC toolbar button missing");
        const auto& b = it->bounds;
        const double x = b.x + b.width / 2, y = b.y + b.height / 2;
        app.down(2, x, y, now);
        app.up(2, x, y);
        app.tick(now + .01);
    };
    toggle("passthrough", 2.01);
    toggle("keep-open", 2.03);
    check(app.keep_open() && app.passthrough(), "PC toolbar toggles");
    bool pressed = false;
    for (int y = 96; y < panel_height && !pressed; y += 5) {
        for (int x = 0; x < panel_width; x += 5) {
            const auto* key = app.renderer.hit_key(view, x, y);
            if (key && key->action == "KeyA") {
                check(app.down(1, x, y, 2.06), "desktop key down");
                app.up(1, x, y);
                pressed = true;
                break;
            }
        }
    }
    app.tick(2.3);
    app.tick(2.5);
    check(pressed && field.text() == "a", "isolated receiver did not receive key");
    {
        pc::StatusWindow host;
        pc::SettingsWindow editor(app);
        check(!app.view().settings && app.desktop_settings_open(), "opening desktop settings opened VR");
        const auto mouse = [&](int x, int y, Uint32 type) {
            SDL_Event e{};
            e.button.windowID = SDL_GetWindowID(editor.handle());
            e.button.button = SDL_BUTTON_LEFT;
            e.button.x = x;
            e.button.y = y;
            e.type = type;
            editor.event(e);
        };
        const auto click = [&](int x, int y) {
            mouse(x, y, SDL_MOUSEBUTTONDOWN);
            mouse(x, y, SDL_MOUSEBUTTONUP);
            editor.tick();
        };
        click(78, 167);  // General
        click(827, 280); // Hover fade
        app.desktop_settings_action({ControlKind::UseDragToMove});
        app.show_settings();
        check(!app.use_drag_to_move(), "draft applied too soon");
        const auto field = [&](const std::string& id) {
            for (auto& card : app.settings_fields().cards()) {
                for (auto& f : card.fields) {
                    if (f.id == id) {
                        return f.checked;
                    }
                }
            }
            throw std::runtime_error("missing shared settings field");
        };
        check(field("use-drag-to-move") && !field("hover-fade"), "opening VR lost the desktop draft");
        view = app.view();
        mouse(827, 280, SDL_MOUSEBUTTONDOWN);
        toggle("hover-fade", 2.56);
        check(field("hover-fade"), "VR edits missing from desktop");
        mouse(827, 280, SDL_MOUSEBUTTONUP);
        check(field("hover-fade"), "desktop release reversed a concurrent VR edit");
        const auto hover = std::find_if(view.controls.begin(), view.controls.end(),
                                        [](const auto& c) { return c.id == "hover-fade"; });
        check(hover != view.controls.end(), "missing hover fade checkbox");
        const double x = hover->bounds.x + hover->bounds.width / 2;
        const double y = hover->bounds.y + hover->bounds.height / 2;
        for (bool initial : {true, false}) {
            check(field("hover-fade") == initial, "wrong starting state");
            app.down(2, x, y, initial ? 2.58 : 2.59);
            click(827, 280);
            check(field("hover-fade") != initial, "desktop toggle did not reach VR");
            app.up(2, x, y);
            check(field("hover-fade") != initial, "VR release reversed a concurrent desktop edit");
        }
        editor.tick();
        click(875, 612);
        check(!editor.tick() && !app.view().settings && app.use_drag_to_move(),
              "desktop Apply did not commit and close both");
    }
    app.show_settings();
    check(!app.desktop_settings_open(), "VR opened a desktop window");
    app.show_desktop_settings();
    app.desktop_settings_action({ControlKind::UseDragToMove});
    view = app.view();
    toggle("apply", 2.61);
    check(!app.use_drag_to_move() && !app.desktop_settings_open() && !app.view().settings,
          "VR Apply failed");
    app.show_desktop_settings();
    app.desktop_settings_action({ControlKind::OpenLanguages});
    check(app.desktop_page() == App::DesktopPage::Languages && !app.view().settings,
          "desktop languages popup");
    app.back();
    app.show_settings();
    app.back();
    check(!app.desktop_settings_open(), "VR back left desktop open");
    app.show_settings();
    app.show_desktop_settings();
    app.close_desktop_settings();
    check(!app.view().settings, "desktop cancel left VR open");
    app.show_desktop_settings();
    app.desktop_settings_action({ControlKind::ChooseSendGap, 0, "30"});
    app.desktop_settings_action({ControlKind::Shortcuts});
    app.desktop_settings_action({ControlKind::HideEmptyProfiles});
    app.desktop_settings_action({ControlKind::Apply});
    app.flush_settings();
    std::vector<std::string> timing_errors;
    auto timing = load_settings(opts.config_dir, timing_errors);
    check(timing.hide_empty_profiles, "desktop profile filter did not persist");
    check(timing_errors.empty() && timing.pc_dictation_gap == 30 && timing.dictation_send_gap == 20,
          "PC speed must not change the Frame default");
    app.show_desktop_settings();
    app.desktop_settings_action({ControlKind::ChooseSendGap, 0, "0"});
    app.desktop_settings_action({ControlKind::Apply});
    app.flush_settings();
    check(load_settings(opts.config_dir, timing_errors).pc_dictation_gap == 0, "Fast did not persist");
    app.show_desktop_settings();
    for (const char* url : {"localhost:9001/Speech_API~", "[fe80::1%eth0]:8100"}) {
        app.desktop_settings_action({ControlKind::DictationServer});
        app.desktop_settings_action({ControlKind::AddressKey, 0, "clear"});
        app.desktop_address_text(url);
        check(app.desktop_dialog().address->text == url, "desktop address changed");
        app.desktop_settings_action({ControlKind::AddressKey, 0, "enter"});
        check(app.desktop_page() == App::DesktopPage::Fields, "valid speech address refused");
    }
    app.desktop_settings_action({ControlKind::DictationServer});
    app.desktop_address_text("?invalid");
    app.desktop_settings_action({ControlKind::AddressKey, 0, "enter"});
    check(app.desktop_dialog().address->tone == PanelView::AddressView::Tone::Error,
          "invalid input must not silently submit an altered URL");
    app.close_desktop_settings();
    app.show_settings();
    auto controls = app.view().controls;
    auto has = [&](const std::string& id) {
        return std::any_of(controls.begin(), controls.end(), [&](const auto& c) { return c.id == id; });
    };
    check(has("quit") && has("native-fallback") && !has("updates"), "PC settings controls");
    app.back();
    app.show_desktop_settings();
    const auto original_drag = app.use_drag_to_move();
    app.desktop_settings_action({ControlKind::UseDragToMove});
    app.desktop_settings_action({ControlKind::DictationServer});
    app.desktop_settings_action({ControlKind::AddressKey, 0, "clear"});
    app.desktop_address_text("localhost:8123");
    check(!app.view().settings, "desktop editor opened VR Settings");
    app.close_with_x();
    check(app.take_dismissal() && !app.quitting(), "PC close should only dismiss");
    check(app.desktop_settings_open() && app.desktop_page() == App::DesktopPage::Address &&
              app.desktop_dialog().address->text == "localhost:8123",
          "panel dismissal lost the desktop dialog");
    app.back();
    app.desktop_settings_action({ControlKind::Apply});
    check(app.use_drag_to_move() != original_drag && !app.desktop_settings_open(),
          "panel dismissal lost the pending toggle");
    app.set_native_request(0);
    app.tick(3);
    app.flush_settings();
    std::vector<std::string> errors;
    const auto settings = load_settings(temp.path, errors);
    check(errors.empty() && settings.passthrough && settings.keep_open, "persist toolbar choices");
    // A failed Apply before SteamVR starts must be recoverable on the PC.
    opts.config_dir = fs::path(temp.path) / "failure";
    bool fail = true;
    App offline(opts, sink, [&](const Settings& desired) {
        if (fail) {
            throw std::runtime_error("test storage failure");
        }
        save_settings(opts.config_dir, desired);
    });
    offline.set_interaction_active(false);
    pc::StatusWindow status(pc::InputStatus::WaitingForVR);
    status.bind(offline);
    offline.show_desktop_settings();
    offline.desktop_settings_action({ControlKind::UseDragToMove});
    offline.desktop_settings_action({ControlKind::Apply});
    offline.flush_settings();
    check(!offline.desktop_settings_open() && !offline.desktop_save_error().empty() &&
              status.poll(false, false, false, pc::InputStatus::WaitingForVR),
          "offline PC lost save warning");
    fail = false;
    offline.retry_desktop_save();
    offline.flush_settings();
    check(offline.desktop_save_error().empty() &&
              status.poll(false, false, false, pc::InputStatus::WaitingForVR) &&
              load_settings(opts.config_dir, errors).use_drag_to_move,
          "desktop retry did not persist current settings");
}
void local_run_buttons() {
    std::string path = "/tmp/fk-pc-local-run-XXXXXX";
    check(mkdtemp(path.data()), "temporary local Run folder");
    struct Temp {
        fs::path root;
        ~Temp() {
            std::error_code error;
            fs::remove_all(root, error);
        }
    } temp{path};
    Settings settings;
    settings.shortcuts = true;
    save_settings(path, settings);
    ShortcutAction action;
    action.kind = ShortcutAction::Kind::Run;
    action.script = "local-only.sh";
    ShortcutModel local;
    local.profiles.push_back({"example", "Example", {{"Local", action}}});
    local.free_profile = "example";
    std::ofstream(shortcuts_path(path)) << serialize_shortcuts(local);
    Options opts;
    opts.mode = Mode::Vr;
    opts.input = InputBackend::DesktopPortal;
    opts.steamvr_desktop = true;
    opts.config_dir = path;
    NullSink sink;
    App app(opts, sink);
    const auto view = app.view();
    check(view.shortcut_bar && view.shortcut_bar->buttons.size() == 1 &&
              view.shortcut_bar->buttons.front().run && view.shortcut_bar->buttons.front().enabled,
          "local PC Run button disabled");
}
void motion() {
    SceneTrigger trigger;
    check(!trigger.sample(true, 1., .5, .5).pressed, "inherited an already held trigger");
    trigger.sample(true, 0., .5, .5);
    check(trigger.sample(true, 1., .5, .5).pressed && !trigger.sample(true, 1., .5, .5).pressed,
          "action press edge");
    check(trigger.sample(true, 0., .5, .5).released, "action release edge");
    trigger.sample(true, 1., .5, .5);
    check(trigger.sample(true, {}, .5, .5).lost, "dropped tracking must cancel the click");
    trigger.sample(true, 0., .5, .5);
    trigger.sample(true, 1., .5, .5);
    check(trigger.sample(false, 0., 5., 3.).lost && !trigger.sample(false, 9., 5., 3.).pressed,
          "switching sources must cancel and rearm");
    pc::DragScroll scroll;
    MoveCapture capture;
    check(!scroll.wanted(capture), "scroll without capture");
    capture.begin(MoveSource::Laser, 3, 1);
    scroll.scroll(capture, 4, 1, 0, 1, true, 1);
    scroll.scroll(capture, 3, 0, 0, 1, true, 1);
    scroll.scroll(capture, 3, 1, -1, .1, true, 1);
    check(scroll.wanted(capture) && scroll.tilt(0, 1) == 0, "unrelated scroll moved panel");
    scroll.scroll(capture, 3, 1, 0, 1, true, 1);
    check(scroll.tilt(0, 1.05) == 1 && scroll.tilt(0, 1.13) == 0, "depth step stuck or lost");
    scroll.scroll(capture, 3, 1, 0, -.02, false, 2);
    check(scroll.tilt(0, 2.01) == -1 && scroll.tilt(0, 2.04) == 0, "smooth depth direction");
    scroll.scroll(capture, 3, 1, 0, 1, true, 3);
    check(scroll.tilt(-.5, 3) == -.5 && scroll.tilt(0, 3.01) == 0 && !scroll.wanted(capture),
          "scroll competed with analog tilt");
    scroll = {};
    for (auto source : {MoveSource::Resize, MoveSource::Curve}) {
        capture.reset();
        capture.begin(source, 3, 1);
        scroll.scroll(capture, 3, 1, 0, 1, true, 4);
        check(!scroll.wanted(capture) && scroll.tilt(0, 4) == 0, "depth while bending or sizing");
    }
    capture.reset();
    capture.begin(MoveSource::Grip, 3);
    scroll.scroll(capture, 3, 1, 0, -1, true, 5);
    check(scroll.tilt(0, 5) == -1, "matching grip scroll");

    TriggerReleaseGuard watch;
    watch.begin(1, true);
    for (int i = 0; i < 240; ++i) {
        check(!watch.update(0, 1 + i / 60.), "neutral-only PC trigger ended a real drag");
    }
    check(!watch.update(8, 5), "unexpected release during pull");
    check(!watch.update(0, 5.01) && !watch.update(0, 5.05) && !watch.update(7, 5.06),
          "brief controller dropout");
    check(!watch.update(0, 5.07) && !watch.update(0, 5.13) && watch.update(0, 5.16),
          "sustained release not recovered");
    watch.begin(6);
    check(!watch.update(0, 6.16) && watch.update(0, 6.23), "changed Frame release behavior");
}
void window() {
    check(SDL_setenv("SDL_VIDEODRIVER", "dummy", 1) == 0, "set dummy video");
    SDL_ResetHint(SDL_HINT_FRAMEBUFFER_ACCELERATION);
    pc::StatusWindow window;
    const auto* acceleration = SDL_GetHint(SDL_HINT_FRAMEBUFFER_ACCELERATION);
    check(!acceleration || std::string_view(acceleration) != "0",
          "disabling framebuffer acceleration breaks SDL's Wayland window surface");
    check(window.poll(false, false, false) && window.poll(true, false, false) &&
              window.poll(true, true, true),
          "status window transitions");
    auto* desktop = SDL_GetKeyboardFocus();
    if (!desktop) {
        desktop = SDL_GetWindowFromID(1);
    }
    check(desktop != nullptr, "status window missing");
    SDL_Event event{};
    event.type = SDL_WINDOWEVENT;
    event.window.windowID = SDL_GetWindowID(desktop);
    event.window.event = SDL_WINDOWEVENT_CLOSE;
    check(SDL_PushEvent(&event) == 1 && !window.poll(true, true, false),
          "window close didn't request quit");
}
void desktop_controls() {
    struct Temp {
        std::string path = "/tmp/fk-settings-XXXXXX";
        Temp() { check(mkdtemp(path.data()), "settings profile"); }
        ~Temp() {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    } temp;
    Settings settings;
    settings.haptic_sounds_switch = false; // No playback into a live audio session.
    save_settings(temp.path, settings);
    Options opts;
    opts.mode = Mode::Vr;
    opts.steamvr_desktop = true;
    opts.input = InputBackend::DesktopPortal;
    opts.config_dir = temp.path;
    opts.theme_previews_dir = opts.config_dir / "previews";
    opts.models_dir = opts.config_dir / "models";
    // A private, scripted progress event only. No network, audio or weights.
    opts.dictation_helper = opts.config_dir / "transfer.py";
    std::ofstream(opts.dictation_helper) << R"PY(
import json, socket
peer=socket.socket(fileno=3)
while data:=peer.recv(65536):
    op=json.loads(data)["op"]
    if op=="download":
        peer.send(b'{"op":"download","state":"progress","done":5,"total":10}')
    elif op=="download-cancel":
        peer.send(b'{"op":"download","state":"failed","reason":"cancelled"}')
        break
)PY";
    NullSink sink;
    App app(opts, sink);
    app.set_interaction_active(false);
    const auto standard_meta_keys = [&] {
        const auto& keys = app.view().layout->keys;
        const auto has = [&](const char* action, Icon icon) {
            return std::any_of(keys.begin(), keys.end(), [&](const Key& key) {
                return key.action_kind == ActionKind::Key && key.action == action && key.icon == icon;
            });
        };
        return has("MetaLeft", Icon::SteamFrame) && has("MetaRight", Icon::SteamOS);
    };
    check(standard_meta_keys(), "PC startup must use the standard Meta key pair");
    app.reload();
    app.tick(1);
    check(standard_meta_keys(), "reloading configs must keep the standard Meta key pair");
    pc::StatusWindow window(pc::InputStatus::WaitingForVR);
    pc::ModeOverrides stored{{"Other", pc::UnicodeMode::Direct}};
    bool global_mode = true;
    pc::ModeControls prefs{{"Example", pc::UnicodeMode::Automatic, true},
                           &stored,
                           [&](const std::string& app, pc::UnicodeMode m) {
                               if (m == pc::UnicodeMode::Automatic) {
                                   stored.erase(app);
                               } else {
                                   stored[app] = m;
                               }
                               return true;
                           },
                           true,
                           [&](bool enabled) {
                               global_mode = enabled;
                               return true;
                           }};
    pc::SettingsWindow editor(app, &prefs);
    auto click = [&](int x, int y) {
        SDL_Event e{};
        e.button.windowID = SDL_GetWindowID(editor.handle());
        e.button.button = SDL_BUTTON_LEFT;
        e.button.x = x;
        e.button.y = y;
        for (auto type : {SDL_MOUSEBUTTONDOWN, SDL_MOUSEBUTTONUP}) {
            e.type = type;
            editor.event(e);
        }
        editor.tick();
    };
    auto drag = [&](int x, int y, int to_x, int to_y, auto during) {
        SDL_Event e{};
        e.button.windowID = SDL_GetWindowID(editor.handle());
        e.button.button = SDL_BUTTON_LEFT;
        e.button.x = x;
        e.button.y = y;
        e.type = SDL_MOUSEBUTTONDOWN;
        editor.event(e);
        SDL_Event move{};
        move.type = SDL_MOUSEMOTION;
        move.motion.windowID = e.button.windowID;
        move.motion.x = to_x;
        move.motion.y = to_y;
        editor.event(move);
        editor.tick();
        during();
        editor.tick();
        e.button.x = to_x;
        e.button.y = to_y;
        e.type = SDL_MOUSEBUTTONUP;
        editor.event(e);
        editor.tick();
    };
    auto key = [&](SDL_Keycode code) {
        SDL_Event e{};
        e.type = SDL_KEYDOWN;
        e.key.windowID = SDL_GetWindowID(editor.handle());
        e.key.keysym.sym = code;
        editor.event(e);
        editor.tick();
    };
    auto value = [&](std::string_view id) {
        for (auto& c : app.settings_fields().cards()) {
            for (auto& f : c.fields) {
                if (f.id == id) {
                    return f.value;
                }
            }
        }
        throw std::runtime_error("missing desktop field");
    };
    auto dictation = [&]() -> const SettingField& {
        for (const auto& card : app.settings_fields().cards()) {
            for (const auto& f : card.fields) {
                if (f.id == "dictation") {
                    return f;
                }
            }
        }
        throw std::runtime_error("missing dictation options");
    };
    const auto& options = dictation().choices;
    check(options.size() == 3 && options[1].id == "device" &&
              options[1].name == app.localization().text("setting.dictation.pc") &&
              options[2].id == "server" &&
              options[2].name == app.localization().text("setting.dictation.server"),
          "PC labels must preserve the saved dictation modes");
    using Page = App::DesktopPage;
    click(760, 125);
    check(app.desktop_page() == Page::Fields, "dropdown navigated away");
    click(862, 613);
    check(app.desktop_settings_open(), "dismissal clicked through to Apply");
    click(760, 125);
    const auto previous = value("layout");
    key(SDLK_DOWN);
    key(SDLK_RETURN);
    check(value("layout") != previous, "dropdown keyboard selection");
    app.desktop_settings_action({ControlKind::ChooseLayout, 0, "en-us-full"});
    click(532, 260);
    check(app.desktop_page() == Page::Languages, "open language manager");
    const auto empty = app.desktop_languages();
    auto unchanged = [] {};
    drag(357, 278, 720, 344, [&] { key(SDLK_ESCAPE); });
    check(app.desktop_languages().additional.empty(), "Esc committed drag");
    drag(357, 278, 720, 344, unchanged);
    drag(357, 330, 720, 260, unchanged);
    auto dropped = app.desktop_languages();
    check(dropped.additional.size() == 2 && dropped.additional.front().title == empty.languages[1].title,
          "drop insertion position");
    drag(715, 278, 720, 342, unchanged);
    check(app.desktop_languages().additional.back().id == dropped.additional.front().id, "drag down");
    drag(715, 342, 720, 278, unchanged);
    check(app.desktop_languages().additional.front().id == dropped.additional.front().id, "drag up");
    drag(715, 278, 710, 151, unchanged);
    check(app.desktop_languages().main.id == dropped.additional.front().id &&
              app.desktop_languages().additional[0].id == empty.main.id,
          "drag to main did not swap");
    drag(715, 278, 710, 151, unchanged);
    drag(715, 278, 124, 185, unchanged);
    check(app.desktop_languages().additional.size() == 2, "outside drop deleted a row");
    drag(715, 278, 710, 342, [&] { app.desktop_edit_cycle(1, App::CycleEdit::Remove); });
    check(app.desktop_languages().additional.size() == 1 &&
              app.desktop_languages().additional[0].id == dropped.additional[0].id,
          "stale drag applied to changed cycle");
    drag(715, 278, 435, 335, unchanged);
    check(app.desktop_languages().additional.empty(), "drag back to remove");
    drag(357, 278, 720, 155, unchanged);
    check(app.desktop_languages().main.title == empty.languages[0].title &&
              app.desktop_languages().additional.front().id == empty.main.id,
          "drag new main lost previous main language");
    drag(715, 278, 710, 151, unchanged);
    drag(715, 278, 435, 335, unchanged);
    click(522, 278);
    click(522, 330);
    auto list = app.desktop_languages();
    check(list.additional.size() == 2, "language add");
    click(865, 281);
    check(app.desktop_languages().additional[1].id == list.additional[0].id, "cycle order");
    click(667, 282);
    check(app.desktop_languages().main.title == list.additional[1].title, "promote language");
    click(895, 282);
    check(app.desktop_languages().additional.size() == 1, "remove language");
    click(889, 210);
    check(app.desktop_page() == Page::Confirm, "clear confirmation");
    click(453, 392);
    check(app.desktop_page() == Page::Languages && app.desktop_languages().additional.size() == 1,
          "cancel clear");
    click(270, 40);
    click(77, 167);
    click(844, 128);
    check(app.desktop_page() == Page::Themes, "preview picker");
    app.desktop_settings_action({ControlKind::HoverFade}); // Unrelated settings refresh.
    for (int i = 0; i < 4; i++) {
        app.tick(2 + i * .1);
        editor.tick();
    }
    auto cards = app.desktop_themes();
    check(!cards.empty() &&
              std::any_of(cards.begin(), cards.end(), [](auto& card) { return bool(card.preview); }),
          "theme previews missing while offline");
    click(765, 165);
    check(app.desktop_page() == Page::Themes && value("theme") != "graphite",
          "select and keep gallery open");
    click(275, 41);
    click(71, 215);
    click(743, 121);
    app.desktop_settings_action({ControlKind::AutoLeveling});
    editor.tick();
    click(744, 287);
    check(value("haptic-sounds") == "both", "popup disappeared on refresh");
    click(674, 194);
    click(677, 259);
    check(value("haptic-effect") == "a" && value("haptic-volume") == "25", "segmented haptic choices");
    click(78, 269);
    click(805, 203);
    check(app.desktop_page() == Page::Confirm && app.desktop_dialog().confirm.has_value(),
          "model confirmation missing");
    key(SDLK_ESCAPE);
    check(app.desktop_page() == Page::Fields && !app.dictation_helper_running(),
          "cancel model download");
    click(805, 203);
    check(!app.desktop_dialog().layout, "desktop confirmation constructed a keyboard");
    click(620, 390);
    const auto wait_for_progress = [&](std::optional<double> expected) {
        const auto deadline = monotonic_seconds() + 3;
        while (app.desktop_download_progress() != expected && monotonic_seconds() < deadline) {
            app.tick(monotonic_seconds());
            editor.tick();
            SDL_Delay(5);
        }
        check(app.desktop_download_progress() == expected, "desktop transfer progress");
    };
    wait_for_progress(.5);
    click(805, 203);
    wait_for_progress({});
    check(std::none_of(app.settings_fields().cards().begin(), app.settings_fields().cards().end(),
                       [](const auto& c) { return c.id == "applications"; }),
          "PC modes appeared in shared settings");
    click(76, 374);
    click(882, 175);
    check(!global_mode && !prefs.ctrl_shift_u && !prefs.target.compatibility && stored.size() == 1,
          "global Unicode switch only changes Automatic");
    click(836, 378);
    check(stored.at("Example") == pc::UnicodeMode::ClipboardPaste && !prefs.target.compatibility,
          "clipboard paste override");
    click(678, 378);
    check(stored.at("Example") == pc::UnicodeMode::Compatibility, "app override");
    click(515, 378);
    check(stored.at("Example") == pc::UnicodeMode::Direct, "direct mode");
    click(882, 175);
    check(global_mode && !prefs.target.compatibility, "keep Direct when enabling the default");
    click(350, 378);
    check(prefs.target.compatibility, "Automatic follows the switch immediately");
    click(836, 520);
    check(stored.at("Other") == pc::UnicodeMode::ClipboardPaste, "clipboard for a saved app");
    click(350, 520);
    check(stored.empty(), "reset current and saved overrides");
    click(745, 610);
    check(!app.desktop_settings_open(), "cancel settings");
}
} // namespace
int main() {
    try {
        dashboard_routes();
        desktop_window();
        sessions();
        motion();
        window();
        desktop_controls();
        local_run_buttons();
        receiver();
        std::cout << "Desktop replacement and isolated typing passed.\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}

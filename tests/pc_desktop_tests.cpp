#include "framekeyboard/app.hpp"
#include "framekeyboard/grip.hpp"
#include "framekeyboard/native_replacement.hpp"
#include "pc/desktop_session.hpp"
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
    process(43, "vrserver", 13);
    check(late.poll(11) == Phase::Finished && early.poll(11) == Phase::Finished,
          "server restart recycled old launch");
    Watch clean(proc);
    check(clean.poll(12) == Phase::Connect, "new launch after restart");
    clean.attached();
    fs::remove(proc / "43/stat");
    check(clean.poll(13) == Phase::Finished, "server disappearance ignored");
    process(43, "vrserver", 14);
    check(clean.poll(14) == Phase::Finished, "session reopened after shutdown");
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
        const auto click = [&](int x, int y) {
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
        toggle("hover-fade", 2.56);
        check(field("hover-fade"), "VR edits missing from desktop");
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
    check(app.desktop_modal_view().languages.has_value() && !app.view().settings,
          "desktop languages popup");
    app.back();
    app.show_settings();
    app.back();
    check(!app.desktop_settings_open(), "VR back left desktop open");
    app.show_settings();
    app.show_desktop_settings();
    app.close_desktop_settings();
    check(!app.view().settings, "desktop cancel left VR open");
    app.show_settings();
    auto controls = app.view().controls;
    auto has = [&](const std::string& id) {
        return std::any_of(controls.begin(), controls.end(), [&](const auto& c) { return c.id == id; });
    };
    check(has("quit") && has("native-fallback") && !has("updates"), "PC settings controls");
    app.back();
    app.close_with_x();
    check(app.take_dismissal() && !app.quitting(), "PC close should only dismiss");
    app.set_native_request(0);
    app.tick(3);
    app.flush_settings();
    std::vector<std::string> errors;
    const auto settings = load_settings(temp.path, errors);
    check(errors.empty() && settings.passthrough && settings.keep_open, "persist toolbar choices");
}
void motion() {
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
void unicode_control() {
    using Status = pc::InputStatus;
    pc::StatusWindow window(Status::Ready);
    auto* desktop = SDL_GetKeyboardFocus();
    if (!desktop) {
        desktop = SDL_GetWindowFromID(1);
    }
    window.target({"test", pc::UnicodeMode::Automatic, false});
    check(desktop && window.current().mode == pc::UnicodeMode::Automatic,
          "compatibility input must be opt-in");
    auto click = [&](int x, int y) {
        SDL_Event event{};
        event.button.windowID = SDL_GetWindowID(desktop);
        event.button.button = SDL_BUTTON_LEFT;
        event.button.x = x;
        event.button.y = y;
        for (const auto type : {SDL_MOUSEBUTTONDOWN, SDL_MOUSEBUTTONUP}) {
            event.type = type;
            check(SDL_PushEvent(&event) == 1, "queue status click");
        }
        check(window.poll(true, false, false, Status::Ready), "status window closed");
    };
    click(50, 80);
    check(!window.take_mode_change(), "unrelated click changed input");
    for (auto [x, mode] :
         {std::pair{300, pc::UnicodeMode::Compatibility}, std::pair{155, pc::UnicodeMode::Direct},
          std::pair{50, pc::UnicodeMode::Automatic}}) {
        click(x, 155);
        check(window.take_mode_change() && window.current().mode == mode, "Unicode mode selection");
    }
}
} // namespace
int main() {
    try {
        sessions();
        motion();
        window();
        unicode_control();
        receiver();
        std::cout << "Desktop replacement and isolated typing passed.\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}

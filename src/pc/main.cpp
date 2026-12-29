#include "desktop_input.hpp"
#include "framekeyboard/app.hpp"
#include "framekeyboard/emoji_words.hpp"
#include "framekeyboard/mozc.hpp"
#include "framekeyboard/native_replacement.hpp"
#include "framekeyboard/settings_sync.hpp"
#include "framekeyboard/vr_runtime.hpp"
#include "guard.hpp"
#include "keyboard_portal.hpp"
#include "openvr.h"
#include "status_window.hpp"
#include "steamvr_session.hpp"
#include <SDL.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace fk = framekeyboard;
namespace fs = std::filesystem;
namespace {
constexpr char app_key[] = "org.framekeyboard.pc.desktop";
void stop(int) {
    fk::interrupted = 1;
}

// Start a separate OpenVR client only once the VR loop is ready. Never invoke
// the Frame's Steam UI bridge from this entry point.
class GuardProcess {
  public:
    int connect() {
        if (child_ > 0) {
            if (waitpid(child_, nullptr, WNOHANG) == 0) {
                return -1;
            }
            child_ = -1;
        }
        int pair[2];
        if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, pair)) {
            return -1;
        }
        posix_spawn_file_actions_t actions;
        int result = posix_spawn_file_actions_init(&actions);
        if (!result) {
            // dup2 clears CLOEXEC on the child endpoint. fd 3 may be either end.
            result = posix_spawn_file_actions_adddup2(&actions, pair[1], 3);
            if (!result) {
                result = posix_spawn_file_actions_addclosefrom_np(&actions, 4);
            }
            // A separate process can still restore Steam after the renderer
            // stalls. Re-exec the same build even if its folder has moved.
            char name[] = "framekeyboard-pc", guard[] = "--desktop-guard";
            char* args[] = {name, guard, nullptr};
            if (!result) {
                result = posix_spawn(&child_, "/proc/self/exe", &actions, nullptr, args, environ);
            }
            posix_spawn_file_actions_destroy(&actions);
        }
        close(pair[1]);
        if (result) {
            close(pair[0]);
            child_ = -1;
            std::cerr << "Could not start the Desktop guard. Steam retains keyboard control.\n";
            return -1;
        }
        return pair[0];
    }
    ~GuardProcess() {
        // A guard serving a restored keyboard must outlive the panel.
        if (child_ > 0) {
            waitpid(child_, nullptr, WNOHANG);
        }
    }

  private:
    pid_t child_{-1};
};

int registration(const fs::path& root, bool enable) {
    vr::EVRInitError error{};
    if (!vr::VR_Init(&error, vr::VRApplication_Background) || error) {
        return 1;
    }
    auto* apps = vr::VRApplications();
    const auto manifest = root / "FullKeyboard.vrmanifest";
    bool ok = false;
    if (apps && fs::is_regular_file(manifest)) {
        if (enable) {
            const bool existed = apps->IsApplicationInstalled(app_key);
            if (apps->AddApplicationManifest(manifest.c_str()) == vr::VRApplicationError_None) {
                ok = apps->SetApplicationAutoLaunch(app_key, true) == vr::VRApplicationError_None &&
                     apps->GetApplicationAutoLaunch(app_key);
                if (!existed && !ok) {
                    apps->RemoveApplicationManifest(manifest.c_str());
                }
            }
        } else if (!apps->IsApplicationInstalled(app_key)) {
            ok = true;
        } else {
            ok = apps->SetApplicationAutoLaunch(app_key, false) == vr::VRApplicationError_None &&
                 apps->RemoveApplicationManifest(manifest.c_str()) == vr::VRApplicationError_None;
        }
    }
    vr::VR_Shutdown();
    std::cout << (ok ? (enable ? "Start with SteamVR enabled." : "Start with SteamVR disabled.")
                     : "SteamVR registration failed.")
              << '\n';
    return ok ? 0 : 1;
}

int run(const fs::path& root, bool check) {
    fk::Options options;
    const auto* home = std::getenv("HOME");
    if (!home || !*home) {
        throw std::runtime_error("No user home.");
    }
    const auto* config = std::getenv("XDG_CONFIG_HOME");
    options.config_dir =
        (config && *config == '/' ? fs::path(config) : fs::path(home) / ".config") / "framekeyboard-pc";
    options.data_dir = root / "share/framekeyboard";
    options.anthy_home = options.config_dir;
    options.models_dir = fs::path(home) / ".local/share/framekeyboard-pc/models";
    options.theme_previews_dir = fs::path(home) / ".cache/framekeyboard-pc/theme-previews";
    options.mode = fk::Mode::Vr;
    options.steamvr_desktop = true;
    options.input = fk::InputBackend::DesktopPortal;
    options.start_enabled = true;
    options.background_chinese = true;
    options.mozc_server = fk::mozc_engine();
    options.system_language = fk::SystemLanguageWatch(home);
    fk::set_anthy_dictionary(root / "share/anthy/anthy.dic");
    fk::set_emoji_dictionary(root / "share/ibus/dicts/emoji-ja.dict");
    fk::set_table_directory(root / "share/ibus-table/tables");
    if (check) {
        fk::NullSink sink;
        options.start_enabled = false;
        fk::App app(options, sink);
        app.paint(fk::monotonic_seconds());
        const bool ok = app.profile_errors().empty() && app.background_start() &&
                        app.replace_native_keyboard() && !app.start_with_steamos() &&
                        fs::is_regular_file(options.data_dir / "framekeyboard.png") &&
                        fs::is_regular_file(options.data_dir / "vr/pc-actions.json") &&
                        fs::is_regular_file(root / "FullKeyboard.vrmanifest");
        std::cout << (ok ? "PC profiles and offscreen render passed." : "PC bundle check failed.")
                  << '\n';
        return ok ? 0 : 1;
    }
    fk::VrInstance instance(fk::VrInstance::runtime_directory(), fk::VrInstance::Launch::Notify);
    if (!instance.is_owner()) {
        std::cout << "Full Keyboard is already running.\n";
        return 0;
    }
    // Settings and portable data are separate from Frame, with no update
    // helper, login service, Steam startup changes or automatic registration.
    using Status = fk::pc::InputStatus;
    using Connection = fk::pc::StatusWindow::Connection;
    using Phase = fk::pc::SteamVrSession::Phase;
    fk::pc::SteamVrSession session;
    // Wayland resolves the task switcher icon from the desktop ID even
    // before the user requests keyboard access.
    fk::pc::KeyboardPortal::ensure_desktop_entry();
    fk::pc::StatusWindow window(Status::WaitingForVR);
    fk::pc::DesktopInput sink(options.config_dir);
    fk::pc::DesktopInput remote_input(sink.modes(), options.config_dir);
    using DesktopAction = fk::Options::DesktopAction;
    options.desktop_window = [&](bool ready, bool visible, bool raise) {
        // This callback runs only after the overlay and its graphics
        // resources exist. Never ask for keyboard access while waiting.
        if (!session.connected()) {
            session.attached();
        }
        if (session.poll(fk::monotonic_seconds()) == Phase::Finished) {
            return DesktopAction::Detach;
        }
        sink.request_access();
        if (!window.focused()) {
            window.target(sink.target());
        }
        return window.poll(ready, visible, raise, sink.status(), Connection::SteamVR)
                   ? DesktopAction::Continue
                   : DesktopAction::Quit;
    };
    options.desktop_accepts_input = [&] { return !window.focused() && sink.focused_window() != 0; };
    options.desktop_wait = [&](int timeout) { return window.wait_for_editor(timeout); };
    GuardProcess guard;
    fk::App app(options, sink);
    fk::CompanionHost companion(remote_input, &app);
    window.bind(
        app, {{},
              &sink.overrides(),
              [&](const std::string& id, fk::pc::UnicodeMode mode) { return sink.set_mode(id, mode); },
              sink.ctrl_shift_u(),
              [&](bool enabled) { return sink.set_ctrl_shift_u(enabled); }});
    app.set_interaction_active(false);
    app.start_device_sync();
    bool prepared = false;
    int result = 0;
    while (!fk::interrupted && !app.quitting()) {
        const auto now = fk::monotonic_seconds();
        const auto phase = session.poll(now);
        const auto request = instance.poll();
        if ((phase == Phase::Finished && !window.companion()) ||
            request == fk::VrInstance::Request::Quit) {
            break;
        }
        auto* sync = app.panel_sync();
        const auto waiting = phase == Phase::Waiting;
        const bool enabled = waiting && window.companion() && sync && sync->enabled();
        const bool playing = enabled && sync->companion().connected();
        const bool needs_access =
            enabled && !remote_input.authorized() && remote_input.status() != Status::Permission;
        if (!window.poll(playing && remote_input.status() == Status::Ready, false,
                         request == fk::VrInstance::Request::Recenter,
                         enabled   ? remote_input.status()
                         : waiting ? Status::WaitingForVR
                                   : Status::StartingVR,
                         playing ? Connection::RemotePlay : Connection::Idle, needs_access)) {
            break;
        }
        if (phase == Phase::Finished) {
            session.wait_for_restart();
        }
        const bool prepare = waiting && window.companion() && sync && sync->enabled();
        const bool authorize = window.take_access_request();
        // A stream appearing never initiates a consent dialog. Restore a
        // remembered grant once at startup or after enabling the mode.
        if (prepare && (authorize || (!prepared && remote_input.remembered()))) {
            remote_input.disconnect();
            remote_input.request_access();
        }
        if (sync) {
            sync->companion_mode(prepare && remote_input.authorized());
        }
        app.tick(now);
        if (prepare && sync->enabled() && remote_input.authorized() && sync->companion().connected()) {
            companion.tick(&sync->companion(), !window.focused(), now);
            if (!window.focused()) {
                window.target(remote_input.target());
            }
        } else {
            companion.stop();
            if (prepare) {
                remote_input.standby();
            } else if (prepared) {
                remote_input.disconnect();
            }
        }
        prepared = prepare;
        if (phase == Phase::Connect) {
            try {
                // Overlay and guard state belong to one runtime, even when
                // the desktop window stays resident across VR restarts.
                fk::NativeReplacement replacement(sink, -1, [&] { return guard.connect(); });
                result = fk::run_vr(app, instance, replacement, 0);
                if (!window.companion() || app.quitting() || fk::interrupted) {
                    break;
                }
                app.set_interaction_active(false);
                app.set_native_session(false);
                app.set_native_request(0);
                app.sync_headset({});
                sink.disconnect();
                session.wait_for_restart();
            } catch (const std::runtime_error& error) {
                if (session.connected()) {
                    throw;
                }
                std::cerr << "SteamVR startup: " << error.what() << "\n";
                session.retry(fk::monotonic_seconds());
            }
        }
        // SDL wakes for settings interactions. No VR render loop or
        // frame-rate process scanning before a session is available.
        const int timeout = companion.delivering_text()   ? 2
                            : companion.typing()          ? 8
                            : app.desktop_settings_open() ? 30
                                                          : 120;
        SDL_WaitEventTimeout(nullptr, timeout);
    }
    companion.stop();
    app.flush_settings();
    return result;
}
} // namespace

int main(int argc, char** argv) {
    try {
        unsetenv("ANTHY_HISTORY_FILE");
        std::signal(SIGINT, stop);
        std::signal(SIGTERM, stop);
        const std::string_view arg = argc > 1 ? argv[1] : "";
        if (argc == 2 && arg == "--desktop-guard") {
            return fk::pc::run_desktop_guard();
        }
        const auto root = fs::canonical("/proc/self/exe").parent_path().parent_path();
        if (argc > 2 || !(arg.empty() || arg == "--check" || arg == "--check-window" ||
                          arg == "--enable-autostart" || arg == "--disable-autostart")) {
            std::cout << "FullKeyboard [--check | --check-window | --enable-autostart | "
                         "--disable-autostart]\n";
            return arg == "--help" ? 0 : 2;
        }
        if (arg == "--check") {
            return run(root, true);
        }
        if (arg == "--check-window") {
            // Exercise actual presentation on the current desktop without
            // requiring a headset, registering an overlay or requesting input.
            fk::pc::StatusWindow window;
            for (int i = 0; i < 50 && !fk::interrupted; ++i) {
                if (!window.poll(i >= 10, false, false, fk::pc::InputStatus::Ready,
                                 fk::pc::StatusWindow::Connection::SteamVR)) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            std::cout << "Desktop status window check passed.\n";
            return 0;
        }
        if (!arg.empty()) {
            fk::require_steamvr();
            return registration(root, arg == "--enable-autostart");
        }
        return run(root, false);
    } catch (const std::exception& e) {
        std::cerr << "Full Keyboard: " << e.what() << '\n';
        return 1;
    }
}

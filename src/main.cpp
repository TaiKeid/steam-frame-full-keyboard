#include "framekeyboard/app.hpp"
#include "framekeyboard/ei_input.hpp"
#include "framekeyboard/mozc.hpp"
#include "framekeyboard/native_replacement.hpp"
#include "framekeyboard/session_environment.hpp"
#include "framekeyboard/shell_protocol.hpp"
#include "framekeyboard/shortcut_editor.hpp"
#include "framekeyboard/startup.hpp"
#include "framekeyboard/stream_support.hpp"
#include "framekeyboard/updates.hpp"
#include "framekeyboard/vr_runtime.hpp"
#include "installer/setup.hpp"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fcntl.h>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <thread>
#include <unistd.h>

namespace fk = framekeyboard;
namespace {
void help() {
    std::cout << "Full Keyboard for Steam Frame " << FRAMEKEYBOARD_VERSION << "\n\n"
              << "  --preview                 Native desktop preview, no system input\n"
              << "  --vr                      Manually launched native VR panel\n"
              << "  --autostart               Start VR replacement hidden, if enabled in Settings\n"
              << "  --render FILE.png         Render the keyboard without a window\n"
              << "  --render-settings FILE    Render the profile selector\n"
              << "  --render-emoji FILE       Render the emoji picker\n"
              << "  --render-dictation FILE   Render dictation mode with sample text\n"
              << "  --check                   Validate and list available profiles\n"
              << "  --describe-layout         Describe the active key geometry\n"
              << "  --input ei|uinput         Use compositor input or a virtual kernel device\n"
              << "  --ei-socket PATH          Override the Gamescope input socket\n"
              << "  --text-socket PATH        Override its Japanese Wayland text socket\n"
              << "  --start-enabled           Enable typing at startup with an explicit backend\n"
              << "  --target-language ID      Physical uinput/external-JIS target keymap\n"
              << "  --config-dir PATH         User profiles/settings directory\n"
              << "  --data-dir PATH           Extra bundled profile directory\n"
              << "  --duration SECONDS        Exit a preview/VR smoke test after this time\n"
              << "  --hosted FD               Run under a shell over an inherited connection\n"
              << "  --protocols               List the shell protocol versions supported\n"
#ifdef FRAMEKEYBOARD_DEBUG_MODE
              << "  --debug                   Debug card in Settings, always on in this build\n"
#endif
              << "\n"
              << "Typing stays disabled unless --start-enabled is supplied.\n"
              << "Native replacement and SteamOS startup are optional in Settings.\n";
}
void signal_handler(int) {
    fk::interrupted = 1;
}
} // namespace
int main(int argc, char** argv) {
    // Anthy would log every conversion to this file: nothing typed is logged.
    unsetenv("ANTHY_HISTORY_FILE");
    try {
        // Private install.sh operation. Do not combine it with preview or VR options.
        if (argc == 3 && std::string_view(argv[1]) == "--install-defaults") {
            fk::installer::install_defaults(argv[2]);
            return 0;
        }
        fk::UpdateStartup startup;
        fk::Updates updates(FRAMEKEYBOARD_VERSION, std::vector<std::string>(argv + 1, argv + argc));
        fk::Options options;
        options.background_chinese = true;
        options.config_dir = fk::default_config_dir();
        // The interface follows Steam's language, else LANG (docs/localization-design.md).
        const char* home = std::getenv("HOME");
        options.system_language = fk::SystemLanguageWatch(home ? home : "");
#ifdef FRAMEKEYBOARD_DEBUG_MODE
        // Every debug build has debug mode on, also launched from the
        // dashboard, whose launcher passes no --debug. Release builds leave
        // it out and never read --debug.
        options.debug = true;
#endif
        bool mode_set = false;
        std::optional<fk::InputBackend> input = fk::InputBackend::None;
        for (int i = 1; i < argc; ++i) {
            const std::string argument = argv[i];
            auto value = [&]() -> std::string {
                if (++i >= argc) {
                    throw std::runtime_error("missing value for " + argument);
                }
                return argv[i];
            };
            auto mode = [&](fk::Mode name) {
                if (mode_set) {
                    throw std::runtime_error("choose one operation");
                }
                options.mode = name;
                mode_set = true;
            };
            if (argument == "--help") {
                help();
                return 0;
            } else if (argument == "--version") {
                std::cout << "framekeyboard " << FRAMEKEYBOARD_VERSION << '\n';
                return 0;
            } else if (argument == "--protocols") {
                // The update helper checks a package against the protocol in use.
                std::cout << fk::shell_protocol_version << '\n';
                return 0;
            } else if (argument == "--hosted") {
                const auto text = value();
                std::size_t end = 0;
                int fd = -1;
                try {
                    fd = std::stoi(text, &end);
                } catch (const std::exception&) {
                }
                if (end != text.size() || fd < 3) {
                    std::cerr << "Full Keyboard: --hosted needs a descriptor number of 3 or more.\n";
                    return fk::hosted_exit::invalid_descriptor;
                }
                options.hosted_fd = fd;
#ifdef FRAMEKEYBOARD_DEBUG_MODE
            } else if (argument == "--debug") {
                options.debug = true;
#endif
            } else if (argument == "--preview") {
                mode(fk::Mode::Preview);
            } else if (argument == "--vr") {
                mode(fk::Mode::Vr);
            } else if (argument == "--render" || argument == "--render-settings" ||
                       argument == "--render-emoji" || argument == "--render-dictation") {
                mode(argument == "--render"            ? fk::Mode::Render
                     : argument == "--render-settings" ? fk::Mode::RenderSettings
                     : argument == "--render-emoji"    ? fk::Mode::RenderEmoji
                                                       : fk::Mode::RenderDictation);
                options.output = value();
            } else if (argument == "--check") {
                mode(fk::Mode::Check);
            } else if (argument == "--describe-layout") {
                mode(fk::Mode::Describe);
            } else if (argument == "--config-dir") {
                options.config_dir = value();
            } else if (argument == "--data-dir") {
                options.data_dir = value();
            } else if (argument == "--ei-socket") {
                options.ei_socket = value();
            } else if (argument == "--text-socket") {
                options.text_socket = value();
                if (options.text_socket.empty()) {
                    throw std::runtime_error("--text-socket requires a nonempty path");
                }
            } else if (argument == "--input") {
                const auto name = value();
                if (name == "none") {
                    input = fk::InputBackend::None;
                } else if (name == "ei") {
                    input = fk::InputBackend::Ei;
                } else if (name == "uinput") {
                    input = fk::InputBackend::Uinput;
                } else {
                    input.reset();
                }
            } else if (argument == "--start-enabled") {
                options.start_enabled = true;
            } else if (argument == "--autostart") {
                options.autostart = true;
            } else if (argument == "--target-language") {
                options.target_language = value();
            } else if (argument == "--duration") {
                const auto seconds = value();
                std::size_t end = 0;
                options.duration = std::stod(seconds, &end);
                if (end != seconds.size() || !std::isfinite(options.duration) || options.duration <= 0) {
                    throw std::runtime_error("duration must be a positive finite number");
                }
            } else {
                throw std::runtime_error("unknown argument: " + argument);
            }
        }
        if (options.mode == fk::Mode::Help) {
            help();
            return 0;
        }
        if (!input) {
            throw std::runtime_error("input must be none, ei or uinput");
        }
        options.input = *input;
        if (options.input != fk::InputBackend::None &&
            (options.mode != fk::Mode::Vr ||
             (options.input == fk::InputBackend::Uinput && options.target_language.empty()))) {
            throw std::runtime_error("typing requires --vr; uinput also requires --target-language; "
                                     "desktop preview never injects input");
        }
        if (!options.text_socket.empty() && options.input != fk::InputBackend::Ei) {
            throw std::runtime_error("--text-socket requires --input ei");
        }
        if (options.start_enabled && options.input == fk::InputBackend::None) {
            throw std::runtime_error("--start-enabled requires an input backend");
        }
        if (options.mode == fk::Mode::Vr) {
            // Before any thread or helper starts, as it changes the environment
            // they inherit. Only a launch from SteamOS's Desktop changes it.
            fk::adopt_session_environment();
        }
        const bool hosted = options.hosted_fd >= 0;
        if (hosted) {
            // Before VR, input or any helper: a bad descriptor ends the launch.
            if (options.mode != fk::Mode::Vr || options.autostart ||
                !fk::adopt_control_descriptor(options.hosted_fd)) {
                std::cerr << "Full Keyboard: the hosted control descriptor is not a connected "
                             "stream socket of this user.\n";
                return fk::hosted_exit::invalid_descriptor;
            }
            if (const char* session = std::getenv("FRAMEKEYBOARD_HOSTED_SESSION")) {
                options.hosted_session = std::max<std::uint64_t>(1, std::strtoull(session, nullptr, 10));
                unsetenv("FRAMEKEYBOARD_HOSTED_SESSION");
            }
            if (const char* failure = std::getenv("FRAMEKEYBOARD_LAST_UPDATE")) {
                options.last_update = std::string(failure).substr(0, 40);
                unsetenv("FRAMEKEYBOARD_LAST_UPDATE");
            }
        }
        options.update_launch = options.mode == fk::Mode::Vr && startup.update_launch();
        options.mozc_server = fk::mozc_engine(); // Japanese with Mozc where it is installed.
        const bool start_hidden = options.autostart || options.update_launch;
        const int deliberate_exit = fk::deliberate_exit_status(options.autostart);
        if (options.autostart) {
            if (options.mode != fk::Mode::Vr) {
                throw std::runtime_error("--autostart requires --vr");
            }
            std::vector<std::string> errors, field_errors;
            const auto settings = fk::load_settings(options.config_dir, errors, &field_errors);
            // Check both persisted preferences before opening input, VR or helpers.
            // A stale unit cannot start replacement after the user disables it. A
            // bad optional field elsewhere falls back on its own and blocks nothing.
            if (!errors.empty() || !settings.replace_native_keyboard || !settings.start_with_steamos) {
                std::cout << "SteamOS keyboard startup is disabled.\n";
                return deliberate_exit;
            }
        }
        int result{};
        int hosted_lock = -1;
        {
            std::unique_ptr<fk::VrInstance> instance;
            if (options.mode == fk::Mode::Vr) {
                const auto directory = fk::VrInstance::runtime_directory();
                // An update successor keeps the lock its predecessor held.
                const char* inherited = hosted ? std::getenv("FRAMEKEYBOARD_INSTANCE_LOCK_FD") : nullptr;
                if (inherited) {
                    const int lock = std::atoi(inherited);
                    unsetenv("FRAMEKEYBOARD_INSTANCE_LOCK_FD");
                    instance = std::make_unique<fk::VrInstance>(directory, lock);
                } else {
                    instance =
                        std::make_unique<fk::VrInstance>(directory,
                                                         hosted         ? fk::VrInstance::Launch::Hosted
                                                         : start_hidden ? fk::VrInstance::Launch::Silent
                                                                        : fk::VrInstance::Launch::Notify,
                                                         hosted);
                }
                switch (instance->outcome()) {
                case fk::VrInstance::Outcome::Owner:
                    break;
                case fk::VrInstance::Outcome::QuitRefused:
                    std::cerr
                        << "Full Keyboard: the running keyboard did not accept the quit request.\n";
                    return fk::hosted_exit::quit_refused;
                case fk::VrInstance::Outcome::LockTaken:
                    std::cerr << "Full Keyboard: another launch started the keyboard first.\n";
                    return fk::hosted_exit::lock_taken;
                case fk::VrInstance::Outcome::ShellManaged:
                    std::cout
                        << "A shell is managing Full Keyboard; it decides where the keyboard shows.\n";
                    return deliberate_exit;
                default:
                    std::cout << (start_hidden ? "Full Keyboard is already running.\n"
                                               : "Recenter requested from the running keyboard.\n");
                    return deliberate_exit;
                }
                fk::require_steamvr();
            }
            if (options.mode == fk::Mode::Describe) {
                // Ask the keyboard itself so geometry follows the same
                // language choice and engine fallback as a render.
                fk::NullSink sink;
                fk::App app(options, sink);
                const auto& layout = *app.view().layout;
                std::cout << layout.name << '\n'
                          << layout.keys.size() << " keys; " << layout.width << " x " << layout.height
                          << " design area\n";
                for (const auto& error : app.profile_errors()) {
                    std::cerr << error << '\n';
                }
                return app.profile_errors().empty() ? 0 : 1;
            }
            if (options.mode == fk::Mode::Check) {
                auto profiles = fk::load_profiles(options.data_dir, options.config_dir);
                const auto settings = fk::load_settings(options.config_dir, profiles.errors);
                fk::validate_selection(profiles, settings.active);
                for (const auto& [id, p] : profiles.layouts) {
                    std::cout << "layout " << id << ": " << p.name << '\n';
                }
                for (const auto& [id, p] : profiles.languages) {
                    std::cout << "language " << id << ": " << p.name << '\n';
                }
                for (const auto& [id, p] : profiles.themes) {
                    std::cout << "theme " << id << ": " << p.name << '\n';
                }
                const auto shortcuts = fk::check_shortcuts(options.config_dir);
                std::cout << shortcuts.line << '\n';
                for (const auto& error : profiles.errors) {
                    std::cerr << error << '\n';
                }
                return profiles.errors.empty() && shortcuts.ok ? 0 : 1;
            }
            std::unique_ptr<fk::KeySink> sink;
            if (options.input != fk::InputBackend::None && !options.target_language.empty()) {
                const auto profiles = fk::load_profiles(options.data_dir, options.config_dir);
                if (!profiles.languages.contains(options.target_language)) {
                    throw std::runtime_error("unknown target-language profile");
                }
            }
            if (options.input == fk::InputBackend::Ei) {
                if (options.ei_socket.empty()) {
                    options.ei_socket =
                        std::string("/run/user/") + std::to_string(getuid()) + "/gamescope-0-ei";
                }
                sink = std::make_unique<fk::EiSink>(options.ei_socket, options.text_socket);
            } else if (options.input == fk::InputBackend::Uinput) {
                sink = std::make_unique<fk::UInputSink>();
            } else {
                sink = std::make_unique<fk::NullSink>();
            }
            fk::NativeReplacement replacement(*sink);
            if (startup.update_launch()) {
                replacement.adopt_update_handoff(fk::monotonic_seconds() + 30);
            }
            fk::SettingsWriter::Write preferences;
            fk::SettingsWriter::Write reconcile_preferences;
            if (options.mode == fk::Mode::Vr) {
                if (home) {
                    std::error_code error;
                    const auto executable = fk::fs::canonical("/proc/self/exe", error);
                    if (!error) {
                        fk::refresh_frame_launcher(home, executable);
                    }
                }
                // The shortcut bar's app names, from Steam's and the
                // Desktop's files (app_names.hpp); read off the VR thread.
                options.app_names = fk::system_app_names();
                // A stream's app, from Steam's streaming client
                // (stream_app.hpp); read off the VR thread too.
                options.stream_clients = fk::system_stream_clients();
                // Names found are kept for when their files are gone (R362).
                options.app_name_record = fk::app_name_record_path();
            }
            // A hosted keyboard never touches the SteamOS boot unit; the saved
            // standalone flags stay as they are for the next standalone launch.
            if (options.mode == fk::Mode::Vr && !hosted) {
                // Streaming support is set up beside the boot unit: both
                // belong to the standalone keyboard on SteamOS.
                const auto executable = fk::fs::canonical("/proc/self/exe");
                const auto stream = fk::stream_support_paths(executable);
                options.stream_support = [stream] { return fk::stream_support_status(stream); };
                preferences = [config = options.config_dir, executable,
                               stream](const fk::Settings& settings) {
                    fk::save_preferences_with_integration(settings, executable, config, stream);
                };
                reconcile_preferences = [config = options.config_dir, executable,
                                         stream](const fk::Settings& settings) {
                    fk::reconcile_integration(settings, executable, config, stream);
                };
            }
            // Under a shell the text sink sits between the output queue and
            // the input backend; off, it passes everything through.
            fk::ShellRouter router(replacement);
            if (hosted) {
                options.shell_router = &router;
            }
            fk::App app(options, hosted ? static_cast<fk::KeySink&>(router) : replacement,
                        std::move(preferences), options.mode == fk::Mode::Vr ? &updates : nullptr,
                        std::move(reconcile_preferences));
            if (options.mode == fk::Mode::Render || options.mode == fk::Mode::RenderSettings ||
                options.mode == fk::Mode::RenderEmoji || options.mode == fk::Mode::RenderDictation) {
                if (options.mode == fk::Mode::RenderDictation) {
                    app.show_dictation();
                } else if (options.mode == fk::Mode::RenderSettings) {
                    app.show_settings();
                } else if (options.mode == fk::Mode::RenderEmoji) {
                    app.show_emoji();
                    // Wait for the worker to check the font and draw what is in view.
                    const double deadline = fk::monotonic_seconds() + 20;
                    while (!app.emoji_settled() && fk::monotonic_seconds() < deadline) {
                        app.tick(fk::monotonic_seconds());
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    }
                    app.tick(fk::monotonic_seconds());
                }
                app.paint(fk::monotonic_seconds());
                app.renderer.write_png(options.output);
                return 0;
            }
            std::signal(SIGINT, signal_handler);
            std::signal(SIGTERM, signal_handler);
            result = options.mode == fk::Mode::Vr
                         ? fk::run_vr(app, *instance, replacement, options.duration)
                         : fk::run_preview(app, options.duration);
            // A watchdog's SIGTERM must still permit service recovery. systemctl
            // stop already suppresses restart independently of our exit status.
            if (options.mode == fk::Mode::Vr && result == 0 &&
                (app.quitting() || options.duration > 0)) {
                result = deliberate_exit;
            }
            app.flush_settings();
            // A hosted update keeps the instance lock across the gap: the
            // update helper hands it to the successor with the connection.
            if (hosted && updates.prepared() && fk::hosted_handover_fd >= 0 && !fk::interrupted) {
                hosted_lock = instance->release_lock();
            }
        } // Destroy VR, replacement helpers, input and the instance lock before handoff.
        if (updates.prepared() && !fk::interrupted) {
            if (hosted && (fk::hosted_handover_fd < 0 || hosted_lock < 0)) {
                return result; // the shell's connection ended before the handover
            }
            if (hosted ? updates.handoff(fk::hosted_handover_fd, hosted_lock, options.hosted_session)
                       : updates.handoff()) {
                return deliberate_exit;
            }
            if (fk::interrupted) {
                return deliberate_exit;
            }
            if (hosted) {
                // The helper is gone: restart this build on the same descriptors.
                for (const int fd : {fk::hosted_handover_fd, hosted_lock}) {
                    fcntl(fd, F_SETFD, 0);
                }
                setenv("FRAMEKEYBOARD_INSTANCE_LOCK_FD", std::to_string(hosted_lock).c_str(), 1);
                setenv("FRAMEKEYBOARD_HOSTED_SESSION",
                       std::to_string(options.hosted_session + 1).c_str(), 1);
                setenv("FRAMEKEYBOARD_LAST_UPDATE", "helper-unavailable", 1);
            }
            // If the prepared helper disappeared, restart the still-current build.
            auto arguments =
                fk::update_restart_arguments(std::vector<std::string>(argv + 1, argv + argc));
            arguments.insert(arguments.begin(), argv[0]);
            std::vector<char*> restart;
            for (auto& argument : arguments) {
                restart.push_back(argument.data());
            }
            restart.push_back(nullptr);
            execv("/proc/self/exe", restart.data());
            throw std::runtime_error("could not restart keyboard after update failure");
        }
        return result;
    } catch (const std::exception& error) {
        std::cerr << "Full Keyboard: " << error.what() << '\n';
        return 1;
    }
}

#include "setup.hpp"
#include "framekeyboard/startup.hpp"
#include "framekeyboard/stream_support.hpp"
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <iostream>
#include <sys/file.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace framekeyboard::installer {

void apply_choices(Settings& settings, const Choices& choices) {
    settings.replace_native_keyboard = settings.start_with_steamos = choices.replace_native;
    settings.swipe_typing = choices.swipe;
    settings.typing_suggestions = choices.suggestions;
    settings.key_flicks = choices.pull_for_shift;
    settings.hide_numpad = !choices.numpad;
    // A page the version offered saves its answer either way, as Finish lists
    // it; one it doesn't have leaves its setting as loaded (R423, R435). The
    // shortcut bar's profiles in shortcuts.json are never touched.
    const auto answer = [](bool& setting, const std::optional<bool>& asked) {
        if (asked) {
            setting = *asked;
        }
    };
    answer(settings.curved_keyboard, choices.curved);
    answer(settings.shortcuts, choices.shortcuts);
    // Asked, it starts off: Finish turns it on once it is set up for Steam.
    if (choices.streaming) {
        settings.streaming_support = false;
    }
}
bool streaming_set_up(const Choices& choices) {
    return choices.replace_native && choices.streaming.value_or(false);
}

static fs::path home() {
    const char* value = std::getenv("HOME");
    if (!value || !*value) {
        throw std::runtime_error("HOME is unset");
    }
    return value;
}
fs::path install_root() {
    return home() / ".local/share/framekeyboard";
}
static fs::path runtime_lock() {
    if (const auto* runtime = std::getenv("FRAMEKEYBOARD_INSTALL_RUNTIME_DIR"); runtime && *runtime) {
        return fs::path(runtime) / "vr.lock";
    }
    return fs::path("/run/user") / std::to_string(getuid()) / "framekeyboard/vr.lock";
}

// Runs a program with stdin and stderr on /dev/null, passing each stdout
// line to `line`. Returns its exit status, or -1 when it didn't exit.
int run(const std::vector<std::string>& arguments, const std::function<void(const std::string&)>& line) {
    // Built before fork: the child of a threaded process may not allocate.
    std::vector<char*> argv;
    for (const auto& argument : arguments) {
        argv.push_back(const_cast<char*>(argument.c_str()));
    }
    argv.push_back(nullptr);
    int output[2];
    if (pipe2(output, O_CLOEXEC) != 0) {
        return -1;
    }
    const pid_t child = fork();
    if (child == 0) {
        const int null = open("/dev/null", O_RDWR);
        dup2(null, 0);
        dup2(output[1], 1);
        dup2(null, 2);
        execvp(argv[0], argv.data());
        _exit(127);
    }
    close(output[1]);
    if (child < 0) {
        close(output[0]);
        return -1;
    }
    std::string pending;
    char buffer[4096];
    for (ssize_t got; (got = read(output[0], buffer, sizeof buffer)) != 0;) {
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        pending.append(buffer, static_cast<std::size_t>(got));
        for (std::size_t end; (end = pending.find('\n')) != std::string::npos;) {
            if (line) {
                line(pending.substr(0, end));
            }
            pending.erase(0, end + 1);
        }
    }
    close(output[0]);
    int status = 0;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

// Starts a program on its own, stdio on /dev/null, and waits up to `seconds`
// for it to exit. Returns its exit status, or nullopt while it still runs:
// it is left running and outlives the installer.
static std::optional<int> launch(const std::vector<std::string>& arguments, double seconds) {
    std::vector<char*> argv; // built before fork, as in run()
    for (const auto& argument : arguments) {
        argv.push_back(const_cast<char*>(argument.c_str()));
    }
    argv.push_back(nullptr);
    const pid_t child = fork();
    if (child == 0) {
        setsid();
        const int null = open("/dev/null", O_RDWR);
        dup2(null, 0);
        dup2(null, 1);
        dup2(null, 2);
        execvp(argv[0], argv.data());
        _exit(127);
    }
    if (child < 0) {
        return -1;
    }
    for (int tries = static_cast<int>(seconds * 10); tries >= 0; --tries) {
        int status = 0;
        const pid_t done = waitpid(child, &status, WNOHANG);
        if (done == child) {
            return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        }
        if (done < 0 && errno != EINTR) {
            return -1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return std::nullopt;
}

// systemctl --user, and again through the main session bus for a nested
// desktop's private runtime directory (docs/runtime.md, as uninstall.sh does).
int manager(std::vector<std::string> arguments) {
    arguments.insert(arguments.begin(), {"systemctl", "--user"});
    const int direct = run(arguments);
    if (direct == 0 || direct == 3) { // 3: is-active's "inactive"
        return direct;
    }
    arguments.insert(arguments.begin(), {"env", "-u", "XDG_RUNTIME_DIR",
                                         "DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/" +
                                             std::to_string(getuid()) + "/bus"});
    return run(arguments);
}

// True while a keyboard holds its instance lock.
static bool keyboard_running(const fs::path& lock) {
    const int fd = open(lock.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        return false;
    }
    const bool held = flock(fd, LOCK_EX | LOCK_NB) != 0;
    close(fd);
    return held;
}
bool wait_for_keyboard(bool running, double seconds) {
    const auto lock = runtime_lock();
    const auto done = [&] { return keyboard_running(lock) == running; };
    for (int tries = static_cast<int>(seconds * 5); tries > 0; --tries) {
        if (done()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    return done();
}

static StreamSupportPaths setup_stream_paths() {
    auto paths = stream_support_paths_in(install_root());
    // Isolated installs must not change a running Steam client's library.
    if (const auto* runtime = std::getenv("FRAMEKEYBOARD_INSTALL_RUNTIME_DIR"); runtime && *runtime) {
        paths.runtime = fs::path(runtime) / "stream";
    }
    return paths;
}

void save_choices(const Choices& choices) {
    const auto config = default_config_dir();
    std::vector<std::string> errors;
    auto settings = load_settings(config, errors);
    apply_choices(settings, choices);
    try {
        save_preferences_with_startup(settings, install_root() / "current/bin/framekeyboard", config);
    } catch (const std::exception&) {
        throw UiError(ui("installer.error.settings"));
    }
    if (!streaming_set_up(choices)) {
        // A setting for Steam's start left by an earlier install would
        // otherwise go on using the library against this answer, or in
        // a version without Streaming support, which neither uses nor
        // removes it; a choice saved before stays for a later update
        // (R435). Best effort: no answer here depends on it.
        try {
            configure_stream_support(false, setup_stream_paths());
        } catch (const std::exception&) {
        }
    } else {
        // The saved flag is still off. Keep the drop-in provisional until
        // the final save succeeds, even if the config directory is now full.
        bool saving = false;
        try {
            configure_stream_support(true, setup_stream_paths(), {}, {}, true, [&] {
                saving = true;
                settings.streaming_support = true;
                save_settings(config, settings);
            });
        } catch (const std::exception&) {
            // Only a streaming setup failure can be retried without streaming.
            throw UiError(ui(saving ? "installer.error.settings" : "installer.error.streaming"));
        }
    }
}

void start_and_show() {
    // The service starts hidden; a second launch then shows it, as a
    // launch of a running keyboard recenters and summons it and exits.
    manager({"start", unit});
    if (!wait_for_keyboard(true, 20)) {
        throw UiError(ui("installer.error.start"));
    }
    // Bounded: if the service's keyboard died in between, this launch
    // becomes the keyboard and keeps running, which is fine too.
    const auto shown = launch({(home() / ".local/bin/framekeyboard").string()}, 10);
    if (shown && *shown != 0) {
        throw UiError(ui("installer.error.start"));
    }
}

void install_defaults(std::string_view version) {
    if (!fs::is_symlink(install_root() / "current") ||
        !fs::is_regular_file(install_root() / "current/bin/framekeyboard")) {
        throw std::runtime_error("Run install.sh from the extracted package.");
    }
    if (!at_least(version, oldest_release)) {
        std::cerr << "This release predates the setup wizard. Launch Full Keyboard manually.\n";
        return;
    }
    const auto config = default_config_dir() / "config.json";
    if (fs::exists(config) || fs::is_symlink(config)) {
        return;
    }
    // install.sh can be used to install an older package too.
    Choices choices;
    if (!at_least(version, curved_release)) {
        choices.curved.reset();
    }
    if (!at_least(version, shortcuts_release)) {
        choices.shortcuts.reset();
    }
    if (!at_least(version, streaming_release)) {
        choices.streaming.reset();
    }
    try {
        save_choices(choices);
    } catch (const UiError& error) {
        if (error.message().key != "installer.error.streaming") {
            throw;
        }
        // Equivalent to the wizard's Finish without it.
        std::cerr << error.what() << '\n';
        choices.streaming = false;
        save_choices(choices);
    }
    if (streaming_set_up(choices) && !stream_support_status(setup_stream_paths()).active) {
        std::cout << "Streaming support starts after the next SteamOS restart.\n";
    }
    start_and_show();
}

} // namespace framekeyboard::installer

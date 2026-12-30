#include "framekeyboard/startup.hpp"
#include "framekeyboard/private_file.hpp"
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <spawn.h>
#include <stdexcept>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

extern char** environ;
namespace framekeyboard {
namespace {
constexpr auto name = "framekeyboard-autostart.service";
constexpr auto marker = "# Managed by Full Keyboard\n";
std::string condition_path(const fs::path& path) {
    std::string result;
    for (const auto c : path.string()) {
        if (static_cast<unsigned char>(c) < 32 || c == 127) {
            throw UiError(ui("startup.control-characters"));
        }
        result += c;
        if (c == '%') {
            result += '%'; // Literal percent, not a systemd specifier.
        }
    }
    return result;
}
std::string quoted(const fs::path& path) {
    std::string result = "\"";
    for (const auto c : condition_path(path)) {
        if (c == '\\' || c == '"') {
            result += '\\';
        }
        result += c;
    }
    return result + '"';
}
void write_atomic(const fs::path& path, const std::string& text) {
    auto temporary = (path.parent_path() / ".framekeyboard-startup-XXXXXX").string();
    const int fd = mkstemp(temporary.data());
    if (fd < 0) {
        throw UiError(ui("startup.prepare-failed"));
    }
    try {
        std::size_t offset = 0;
        while (offset < text.size()) {
            const auto count = write(fd, text.data() + offset, text.size() - offset);
            if (count < 0 && errno == EINTR) {
                continue;
            }
            if (count <= 0) {
                throw UiError(ui("startup.write-failed"));
            }
            offset += static_cast<std::size_t>(count);
        }
        if (fsync(fd) != 0) {
            throw UiError(ui("startup.save-failed"));
        }
        fs::rename(temporary, path);
    } catch (...) {
        close(fd);
        std::error_code ignored;
        fs::remove(temporary, ignored);
        throw;
    }
    close(fd);
}
// Runs one reload client with the original bounded wait. Nullopt means it
// could not be started at all, which is different from a client that failed.
std::optional<bool> reload_with(char* const arguments[]) {
    pid_t pid{};
    if (posix_spawnp(&pid, arguments[0], nullptr, nullptr, arguments, environ) != 0) {
        return std::nullopt;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    int status{};
    while (std::chrono::steady_clock::now() < deadline) {
        const auto result = waitpid(pid, &status, WNOHANG);
        if (result == pid) {
            return WIFEXITED(status) && WEXITSTATUS(status) == 0;
        }
        if (result < 0 && errno != EINTR) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    // This is only our bounded client, never Steam or a shared service.
    kill(pid, SIGKILL);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return false;
}
void reload_manager() {
    char command[] = "systemctl", user[] = "--user", reload[] = "daemon-reload";
    char* args[]{command, user, reload, nullptr};
    const auto systemctl = reload_with(args);
    if (systemctl && *systemctl) {
        return;
    }
    // systemctl --user reaches the manager only through the systemd/private
    // socket in $XDG_RUNTIME_DIR, without falling back to the bus. SteamOS's
    // Desktop gives its apps another runtime directory and a private bus, and
    // a sandbox can hide that socket; the main session bus stays at this path.
    char busctl[] = "busctl", address[] = "--address", call[] = "call",
         service[] = "org.freedesktop.systemd1", path[] = "/org/freedesktop/systemd1",
         interface[] = "org.freedesktop.systemd1.Manager", method[] = "Reload";
    auto bus_address = "unix:path=/run/user/" + std::to_string(getuid()) + "/bus";
    char* busctl_args[]{busctl, address, bus_address.data(), call, service, path, interface,
                        method, nullptr};
    const auto direct = reload_with(busctl_args);
    if (direct && *direct) {
        return;
    }
    if (!systemctl && !direct) {
        throw UiError(ui("startup.manager-unavailable"));
    }
    throw UiError(ui("startup.refresh-failed"));
}
} // namespace
bool persist_launcher_icon(const fs::path& source, const fs::path& destination) {
    std::error_code error;
    const auto size = fs::file_size(source, error);
    if (error || !size || size > 1024 * 1024 || !fs::is_regular_file(source, error)) {
        return false;
    }
    std::ifstream input(source, std::ios::binary);
    std::string png(size, char{});
    if (!input.read(png.data(), static_cast<std::streamsize>(size))) {
        return false;
    }
    const auto status = fs::symlink_status(destination, error);
    if (fs::exists(status)) {
        if (!fs::is_regular_file(status)) {
            return false;
        }
        if (fs::file_size(destination, error) == size) {
            std::ifstream current(destination, std::ios::binary);
            std::string previous(size, char{});
            if (current.read(previous.data(), static_cast<std::streamsize>(size)) && previous == png) {
                return true;
            }
        }
    }
    return write_private_file(destination, png, true);
}

void refresh_frame_launcher(const fs::path& home, const fs::path& executable) {
    if (!home.is_absolute() || home.string().find_first_of("\n\r") != std::string::npos) {
        return;
    }
    const auto share = home / ".local/share";
    const auto root = share / "framekeyboard";
    const auto desktop = share / "applications/framekeyboard.desktop";
    std::error_code error;
    if (!fs::equivalent(executable, root / "current/bin/framekeyboard", error) ||
        !fs::is_regular_file(fs::symlink_status(desktop, error)) ||
        fs::file_size(desktop, error) > 16384) {
        return;
    }
    // Recognize the entire old template: a customized launcher, even one
    // using the old icon name, belongs to the user.
    const auto entry = [&](const std::string& icon) {
        return "[Desktop Entry]\nType=Application\nName=Full Keyboard\n"
               "Comment=Full-size keyboard for Steam Frame dashboard and local apps\nExec=\"" +
               (home / ".local/bin/framekeyboard").string() + "\"\nIcon=" + icon +
               "\nTerminal=false\nCategories=Utility;Accessibility;\n";
    };
    std::ifstream file(desktop);
    const std::string contents{std::istreambuf_iterator<char>(file), {}};
    // Startup can still roll back to a release without a packaged icon.
    // Keep this copy under the install root, outside the release symlink.
    const auto saved = root / "launcher.png";
    const auto updated = entry(saved.string());
    if (contents != updated && contents != entry("input-keyboard")) {
        return;
    }
    if (persist_launcher_icon(root / "current/share/framekeyboard/framekeyboard.png", saved) &&
        contents != updated) {
        write_private_file(desktop, updated);
    }
}

void reload_session_manager() {
    reload_manager();
}
int deliberate_exit_status(bool autostart) {
    const auto service = std::getenv("FRAMEKEYBOARD_SERVICE");
    return autostart || (service && *service) ? 3 : 0;
}
void save_preferences_with_startup(const Settings& settings, const fs::path& executable,
                                   const fs::path& config_dir, fs::path unit_directory,
                                   std::function<void()> reload) {
    // A bad optional field already fell back on its own; only an unreadable file
    // blocks saving, which would otherwise discard what it could not read.
    std::vector<std::string> errors, field_errors;
    const auto previous = load_settings(config_dir, errors, &field_errors);
    if (!errors.empty()) {
        // The parse error stays as config gives it, in English.
        throw UiError(ui("preferences.unreadable", {{"error", errors.front()}}));
    }
    bool persist_failed = false;
    try {
        configure_startup(settings, executable, config_dir, std::move(unit_directory), std::move(reload),
                          [&] {
                              try {
                                  save_settings(config_dir, settings);
                              } catch (...) {
                                  persist_failed = true;
                                  throw;
                              }
                          });
    } catch (const std::exception& error) {
        if (persist_failed) {
            throw; // configure_startup already rolled the unit back after a storage error.
        }
        auto saved = settings;
        saved.replace_native_keyboard = previous.replace_native_keyboard;
        saved.start_with_steamos = previous.start_with_steamos;
        save_settings(config_dir, saved); // A failure here is still a real unsaved-preferences error.
        const bool changed = settings.replace_native_keyboard != previous.replace_native_keyboard ||
                             settings.start_with_steamos != previous.start_with_steamos;
        throw StartupPreferencesWarning(changed ? "startup.saved-without-changes"
                                                : "startup.saved-not-configured",
                                        error_text(error));
    }
}
void configure_startup(const Settings& settings, const fs::path& executable, const fs::path& config_dir,
                       fs::path unit_directory, std::function<void()> reload,
                       std::function<void()> persist) {
    const bool enabled = settings.replace_native_keyboard && settings.start_with_steamos;
    if (unit_directory.empty()) {
        unit_directory = default_config_dir().parent_path() / "systemd/user";
    }
    const auto unit = unit_directory / name;
    const auto link = unit_directory / "steamvr.service.wants" / name;
    const auto legacy_link = unit_directory / "gamescope-session.target.wants" / name;
    const fs::path link_target = fs::path("..") / name;
    std::optional<std::string> previous;
    if (fs::exists(unit) || fs::is_symlink(unit)) {
        if (fs::is_symlink(unit) || !fs::is_regular_file(unit) || fs::file_size(unit) > 65536) {
            throw UiError(ui("startup.custom-unit"));
        }
        std::ifstream stream(unit);
        if (!stream) {
            throw UiError(ui("startup.read-failed"));
        }
        previous = std::string(std::istreambuf_iterator<char>(stream), {});
        if (!previous->starts_with(marker)) {
            throw UiError(ui("startup.custom-unit"));
        }
    }
    auto owned_link = [&](const fs::path& path) {
        const bool linked = fs::is_symlink(path);
        if ((linked && fs::read_symlink(path) != link_target) || (!linked && fs::exists(path))) {
            throw UiError(ui("startup.custom-link"));
        }
        return linked;
    };
    const bool linked = owned_link(link), legacy_linked = owned_link(legacy_link);
    if (!enabled && !previous && !linked && !legacy_linked) {
        if (persist) {
            persist();
        }
        return;
    }
    std::string contents;
    if (enabled) {
        const auto binary = fs::canonical(executable);
        const auto old = binary.parent_path().parent_path();
        const auto root = old.parent_path().parent_path();
        if (binary.filename() != "framekeyboard" || binary.parent_path().filename() != "bin" ||
            old.parent_path().filename() != "releases" || !fs::is_symlink(root / "current") ||
            fs::canonical(root / "current") != old) {
            throw UiError(ui("startup.release-only"));
        }
        const auto current = root / "current";
        contents = std::string(marker) +
                   "[Unit]\nDescription=Full Keyboard background replacement\n"
                   "After=gamescope-session.service steamvr.service\n"
                   "PartOf=graphical-session.target steamvr.service\nStartLimitIntervalSec=0\n"
                   "ConditionPathExists=" +
                   condition_path(current / "bin/framekeyboard") +
                   "\n\n[Service]\nType=exec\nNotifyAccess=all\n"
                   "Environment=FRAMEKEYBOARD_SERVICE=framekeyboard-autostart.service\n"
                   "EnvironmentFile=-/usr/share/deckard/mesavars.sh\nExecStart=" +
                   quoted(current / "bin/framekeyboard") +
                   " --vr --input ei --start-enabled --autostart --data-dir " +
                   quoted(current / "share/framekeyboard") + " --config-dir " +
                   quoted(fs::absolute(config_dir)) +
                   "\nRestart=always\nRestartPreventExitStatus=3\nSuccessExitStatus=3\n"
                   "RestartSec=3\nRestartSteps=5\nRestartMaxDelaySec=60\nTimeoutStopSec=5\n"
                   "# Updater and native-fallback helpers must outlive the parent during handoff.\n"
                   "KillMode=process\n\n[Install]\nWantedBy=steamvr.service\n";
        if (previous == contents && linked && !legacy_linked) {
            if (persist) {
                persist();
            }
            return;
        }
    }
    fs::create_directories(unit_directory);
    try {
        if (enabled) {
            write_atomic(unit, contents);
            fs::create_directories(link.parent_path());
            if (!linked) {
                fs::create_symlink(link_target, link);
            }
        } else {
            fs::remove(link);
            fs::remove(unit);
        }
        fs::remove(legacy_link);
        (reload ? reload : reload_manager)();
        if (persist) {
            persist();
        }
    } catch (...) {
        // Keep a failed toggle from leaving a half-written boot configuration.
        try {
            if (previous) {
                write_atomic(unit, *previous);
            } else {
                fs::remove(unit);
            }
            if (linked && !fs::is_symlink(link)) {
                fs::create_symlink(link_target, link);
            } else if (!linked) {
                fs::remove(link);
            }
            if (legacy_linked && !fs::is_symlink(legacy_link)) {
                fs::create_symlink(link_target, legacy_link);
            } else if (!legacy_linked) {
                fs::remove(legacy_link);
            }
            // A successful provisional reload must not outlive rolled-back files.
            (reload ? reload : reload_manager)();
        } catch (...) {
        }
        throw;
    }
}
} // namespace framekeyboard

#include "framekeyboard/startup.hpp"
#include "framekeyboard/vr_runtime.hpp"
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <unistd.h>
using namespace framekeyboard;
void require(bool value, const char* message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}
std::string read(const fs::path& path) {
    std::ifstream stream(path);
    return {std::istreambuf_iterator<char>(stream), {}};
}
void launcher_upgrade(const fs::path& home) {
    const auto root = home / ".local/share/framekeyboard";
    const auto binary = root / "releases/new/bin/framekeyboard";
    const auto icon = root / "releases/new/share/framekeyboard/framekeyboard.png";
    const auto desktop = home / ".local/share/applications/framekeyboard.desktop";
    fs::create_directories(binary.parent_path());
    fs::create_directories(icon.parent_path());
    fs::create_directories(desktop.parent_path());
    fs::create_directory(root / "releases/old");
    fs::create_symlink("releases/new", root / "current");
    std::ofstream(binary) << "fixture";
    std::ofstream(icon) << "image";
    const std::string original =
        "[Desktop Entry]\nType=Application\nName=Full Keyboard\n"
        "Comment=Full-size keyboard for Steam Frame dashboard and local apps\nExec=\"" +
        (home / ".local/bin/framekeyboard").string() +
        "\"\nIcon=input-keyboard\nTerminal=false\nCategories=Utility;Accessibility;\n";
    const auto custom = original + "X-Custom=true\n";
    std::ofstream(desktop) << custom;
    refresh_frame_launcher(home, binary);
    require(read(desktop) == custom, "changed user launcher");
    std::ofstream(desktop) << original;
    refresh_frame_launcher(home, home / "other");
    require(read(desktop) == original, "inactive release updated the launcher");
    refresh_frame_launcher(home, binary);
    const auto saved = root / "launcher.png";
    require(read(desktop).find("Icon=" + saved.string() + "\n") != std::string::npos &&
                read(saved) == "image",
            "old launcher did not get the new icon");
    std::ofstream(icon) << "updated";
    refresh_frame_launcher(home, binary);
    fs::remove(root / "current");
    fs::create_symlink("releases/old", root / "current");
    require(read(saved) == "updated", "rollback lost the launcher icon");
}
int main(int argc, char** argv) {
    try {
        const auto marker = std::getenv("FRAMEKEYBOARD_SERVICE");
        const std::string saved_marker = marker ? marker : "";
        const bool had_marker = marker != nullptr;
        unsetenv("FRAMEKEYBOARD_SERVICE");
        require(deliberate_exit_status(false) == 0,
                "ordinary manual quit and recenter preserve successful exit status");
        require(deliberate_exit_status(true) == 3,
                "legacy boot units without the new marker still prevent restart on Quit");
        setenv("FRAMEKEYBOARD_SERVICE", "framekeyboard-autostart.service", 1);
        require(deliberate_exit_status(false) == 3,
                "service-managed update successors retain deliberate exit behavior without boot flag");
        setenv("FRAMEKEYBOARD_SERVICE", "", 1);
        require(deliberate_exit_status(false) == 0, "an empty marker does not change manual exits");
        had_marker ? setenv("FRAMEKEYBOARD_SERVICE", saved_marker.c_str(), 1)
                   : unsetenv("FRAMEKEYBOARD_SERVICE");
        char pattern[] = "/tmp/full-keyboard-startup-XXXXXX";
        const fs::path base = argc == 2 ? fs::path(argv[1]) : fs::path(mkdtemp(pattern));
        launcher_upgrade(base / "frame home");
        const auto root = base / "install";
        const auto proc = base / "proc";
        require(!steamvr_running(proc), "missing proc directory cannot imply a running server");
        fs::create_directories(proc / "100");
        std::ofstream(proc / "100/comm") << "vrserver-other\n";
        require(!steamvr_running(proc), "SteamVR check requires an exact process name");
        std::ofstream(proc / "100/comm") << "vrserver\n";
        require(steamvr_running(proc), "SteamVR check finds a running server");
        const auto binary = root / "releases/test/bin/framekeyboard";
        const auto units = base / "units";
        const auto unit = units / "framekeyboard-autostart.service";
        const auto link = units / "steamvr.service.wants/framekeyboard-autostart.service";
        const auto legacy = units / "gamescope-session.target.wants/framekeyboard-autostart.service";
        const auto config = base / "config";
        fs::create_directories(binary.parent_path());
        std::ofstream(binary) << "#!/bin/sh\nexit 0\n";
        fs::permissions(binary, fs::perms::owner_all);
        fs::create_symlink("releases/test", root / "current");
        int reloads = 0;
        auto reload = [&] { ++reloads; };
        Settings settings;
        configure_startup(settings, binary, config, units, reload);
        require(reloads == 0 && !fs::exists(unit), "defaults cannot install a startup unit");
        settings.start_with_steamos = true;
        configure_startup(settings, binary, config, units, reload);
        require(reloads == 0 && !fs::exists(unit), "startup cannot run without replacement");
        settings.replace_native_keyboard = true;
        configure_startup(settings, binary, config, units, reload);
        const auto contents = read(unit);
        require(fs::is_symlink(link) && fs::canonical(link) == unit && reloads == 1,
                "explicit opt-in installs the user-session startup link");
        require(contents.find("--autostart") != std::string::npos &&
                    contents.find("After=gamescope-session.service steamvr.service") !=
                        std::string::npos &&
                    contents.find("KillMode=process") != std::string::npos,
                "boot is hidden, waits for VR and preserves independent recovery/update helpers");
        require(contents.find("Restart=always\nRestartPreventExitStatus=3\nSuccessExitStatus=3") !=
                        std::string::npos &&
                    contents.find("WantedBy=steamvr.service") != std::string::npos,
                "runtime exits restart while deliberate exits pause until the next SteamVR start");
        require(contents.find("RestartSec=3\nRestartSteps=5\nRestartMaxDelaySec=60\n") !=
                    std::string::npos,
                "persistent failures back off to a one-minute restart delay");
        configure_startup(settings, binary, config, units, reload);
        require(reloads == 1, "ordinary preference saves do not reload systemd repeatedly");
        if (argc == 2) {
            std::cout << unit << '\n';
            return 0;
        }
        auto old_contents = contents;
        const auto backoff = old_contents.find("RestartSteps=5\nRestartMaxDelaySec=60\n");
        old_contents.erase(backoff, std::string("RestartSteps=5\nRestartMaxDelaySec=60\n").size());
        std::ofstream(unit) << old_contents;
        int migrations = 0;
        configure_startup(settings, binary, config, units, [&] { ++migrations; });
        configure_startup(settings, binary, config, units, [&] { ++migrations; });
        require(read(unit) == contents && migrations == 1,
                "reconcile migrates a pre-backoff owned unit exactly once");
        fs::create_directories(legacy.parent_path());
        fs::rename(link, legacy);
        bool migration_failed = false;
        try {
            configure_startup(
                settings, binary, config, units, [] {},
                [] { throw std::runtime_error("migration save failed"); });
        } catch (...) {
            migration_failed = true;
        }
        require(migration_failed && fs::is_symlink(legacy) && !fs::is_symlink(link),
                "failed migration restores the original enablement link");
        configure_startup(settings, binary, config, units, [] {});
        require(fs::is_symlink(link) && !fs::is_symlink(legacy),
                "owned legacy startup link migrates to SteamVR enablement");
        // Config and user-unit directories can have different permissions.
        // A failed config write after a successful unit removal must undo it.
        save_settings(config, settings);
        fs::permissions(config, fs::perms::owner_read | fs::perms::owner_exec);
        auto disabled = settings;
        disabled.start_with_steamos = false;
        bool failed = false;
        int transaction_reloads = 0;
        try {
            configure_startup(
                disabled, binary, config, units, [&] { ++transaction_reloads; },
                [&] { save_settings(config, disabled); });
        } catch (...) {
            failed = true;
        }
        fs::permissions(config, fs::perms::owner_all);
        std::vector<std::string> errors;
        const auto saved = load_settings(config, errors);
        require(failed && errors.empty() && saved.start_with_steamos && read(unit) == contents &&
                    fs::is_symlink(link) && transaction_reloads == 2,
                "failed settings save restores the previous unit, link and manager state");
        int saves = 0;
        configure_startup(settings, binary, config, units, reload, [&] { ++saves; });
        require(saves == 1 && reloads == 1,
                "an unchanged unit still saves preferences without reloading the manager");
        settings.replace_native_keyboard = false;
        failed = false;
        bool persisted = false;
        try {
            configure_startup(
                settings, binary, config, units,
                [] { throw std::runtime_error("injected reload error"); }, [&] { persisted = true; });
        } catch (...) {
            failed = true;
        }
        require(failed && !persisted && read(unit) == contents && fs::is_symlink(link),
                "failed changes restore the old unit and link");
        configure_startup(settings, binary, config, units, reload);
        require(!fs::exists(unit) && !fs::is_symlink(link) && reloads == 2,
                "replacement off removes boot startup without stopping the keyboard");
        settings.replace_native_keyboard = true;
        configure_startup(settings, binary, config, units, reload);
        require(fs::is_symlink(link), "replacement on restores an opted-in boot startup");
        settings.start_with_steamos = false;
        configure_startup(settings, binary, config, units, reload);
        require(!fs::exists(unit) && !fs::is_symlink(link), "explicit opt-out removes startup");
        std::ofstream(unit) << "# custom unit\n";
        failed = false;
        settings.start_with_steamos = true;
        try {
            configure_startup(settings, binary, config, units, reload);
        } catch (...) {
            failed = true;
        }
        require(failed && read(unit) == "# custom unit\n", "custom startup units are never overwritten");
        // SteamOS's Desktop hides the manager's private socket from its apps, so
        // systemctl --user fails even though the manager runs on the main
        // session bus. The D-Bus Reload must still reach it there. PATH holds
        // only these stand-ins, so the real manager is never reloaded.
        const auto commands = base / "commands";
        const auto calls = base / "manager-calls";
        fs::create_directories(commands);
        auto client = [&](const char* name, int status) {
            const auto script = commands / name;
            std::ofstream(script) << "#!/bin/sh\necho \"" << name << " $*\" >> \"" << calls.string()
                                  << "\"\nexit " << status << '\n';
            fs::permissions(script, fs::perms::owner_all);
        };
        const char* const path = std::getenv("PATH");
        const std::string saved_path = path ? path : "";
        setenv("PATH", commands.c_str(), 1);
        const auto bus_call = "busctl --address unix:path=/run/user/" + std::to_string(getuid()) +
                              "/bus call org.freedesktop.systemd1 /org/freedesktop/systemd1 "
                              "org.freedesktop.systemd1.Manager Reload\n";
        const auto sandboxed_units = base / "sandboxed-units";
        const auto sandboxed_link =
            sandboxed_units / "steamvr.service.wants/framekeyboard-autostart.service";
        settings.start_with_steamos = true;
        settings.replace_native_keyboard = true;
        client("systemctl", 1);
        client("busctl", 0);
        configure_startup(settings, binary, config, sandboxed_units);
        require(fs::is_symlink(sandboxed_link) &&
                    read(calls) == "systemctl --user daemon-reload\n" + bus_call,
                "a hidden manager socket reloads through the main session bus");
        fs::remove(calls);
        client("systemctl", 0);
        settings.start_with_steamos = false;
        configure_startup(settings, binary, config, sandboxed_units);
        require(!fs::exists(sandboxed_units / "framekeyboard-autostart.service") &&
                    read(calls) == "systemctl --user daemon-reload\n",
                "a reachable manager reloads through systemctl alone");
        fs::remove(calls);
        client("systemctl", 1);
        client("busctl", 1);
        settings.start_with_steamos = true;
        std::string message;
        try {
            configure_startup(settings, binary, config, sandboxed_units);
        } catch (const std::exception& error) {
            message = error.what();
        }
        require(message == "Could not refresh SteamOS startup settings." &&
                    !fs::exists(sandboxed_units / "framekeyboard-autostart.service") &&
                    !fs::is_symlink(sandboxed_link),
                "an unreachable manager leaves startup as it was");
        setenv("PATH", saved_path.c_str(), 1);
        fs::remove_all(base);
        std::cout
            << "Startup opt-in, replacement dependency, rollback and custom-unit preservation passed.\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

// The installer's real work, on a thread of its own. Network, checksums and
// unpacking go through update_helper.py; installing and removing run the
// release's own install.sh and uninstall.sh; the first-install choices are
// saved with the keyboard's own settings and startup code, so they land
// exactly as Settings would save them.
#include "framekeyboard/config.hpp"
#include "framekeyboard/stream_support.hpp"
#include "setup.hpp"
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <glib.h>
#include <json-c/json.h>
#include <mutex>
#include <optional>
#include <thread>
#include <unistd.h>

namespace framekeyboard::installer {

std::vector<std::string> install_command(const fs::path& package, std::string_view version) {
    std::vector<std::string> arguments{"bash", (package / "install.sh").string()};
    if (at_least(version, manual_defaults_release)) {
        arguments.emplace_back("--no-defaults");
    }
    return arguments;
}

namespace {
// Stops the startup service and every installed keyboard, as uninstall.sh
// does: a normal stop gives requests back to Steam's keyboard. Returns
// whether the service was running, to start it again after installing.
bool stop_keyboard() {
    const bool service = manager({"is-active", "--quiet", unit}) == 0;
    if (service) {
        manager({"stop", unit});
    }
    std::error_code error;
    const auto releases = fs::canonical(install_root(), error) / "releases";
    if (!error) {
        for (const auto& entry : fs::directory_iterator("/proc", error)) {
            const auto name = entry.path().filename().string();
            if (name.find_first_not_of("0123456789") != std::string::npos) {
                continue;
            }
            auto exe = fs::read_symlink(entry.path() / "exe", error).string();
            if (error) {
                continue;
            }
            if (exe.ends_with(" (deleted)")) {
                exe.resize(exe.size() - 10);
            }
            const fs::path path(exe);
            if (path.filename() == "framekeyboard" && path.parent_path().filename() == "bin" &&
                path.parent_path().parent_path().parent_path() == releases) {
                kill(std::stoi(name), SIGTERM);
            }
        }
    }
    if (!wait_for_keyboard(false, 10)) {
        if (service) {
            manager({"start", unit}); // Not left without it until the next boot.
        }
        throw UiError(ui("installer.error.running"));
    }
    return service;
}

// The helper's failure reasons (update_helper.failure_reason) by message.
UiText helper_error(const std::string& reason) {
    if (reason == "network-unavailable" || reason == "server-unavailable" || reason == "rate-limit" ||
        reason == "download-timeout" || reason == "download-failed") {
        return ui("installer.error.network");
    }
    if (reason == "disk-full") {
        return ui("installer.error.disk");
    }
    if (reason == "wrong-platform") {
        return ui("installer.error.platform");
    }
    return ui("installer.error.package");
}

std::string string_field(json_object* object, const char* name) {
    json_object* value = nullptr;
    return json_object_object_get_ex(object, name, &value) &&
                   json_object_is_type(value, json_type_string)
               ? json_object_get_string(value)
               : std::string();
}

class SystemBackend : public Backend {
  public:
    SystemBackend(fs::path helper, fs::path local)
        : helper_(std::move(helper)), local_(std::move(local)) {}
    ~SystemBackend() override {
        if (worker_.joinable()) {
            worker_.join();
        }
    }
    void releases() override {
        start(Task::Releases, [this] {
            const bool restart = !stream_support_status(stream_support_paths_in(install_root())).active;
            update([&](Status& s) {
                s.installed = installed_version();
                s.streaming_restart = restart;
            });
            std::vector<Release> found;
            std::string reason = "invalid-release";
            run(with_local({"python3", "-I", helper_.string(), "--installer-releases", oldest_release}),
                [&](const std::string& text) {
                    auto* event = json_tokener_parse(text.c_str());
                    if (!event) {
                        return;
                    }
                    json_object* list = nullptr;
                    if (string_field(event, "event") == "releases" &&
                        json_object_object_get_ex(event, "releases", &list) &&
                        json_object_is_type(list, json_type_array)) {
                        for (std::size_t i = 0; i < json_object_array_length(list); ++i) {
                            auto* item = json_object_array_get_idx(list, i);
                            found.push_back({string_field(item, "tag"), string_field(item, "version")});
                        }
                        reason.clear();
                    } else if (string_field(event, "event") == "error") {
                        reason = string_field(event, "reason");
                    }
                    json_object_put(event);
                });
            if (!reason.empty() || found.empty()) {
                throw UiError(reason.empty() ? ui("installer.error.no-releases") : helper_error(reason));
            }
            update([&](Status& s) { s.releases = std::move(found); });
        });
    }

    void install(const Release& release) override {
        start(Task::Install, [this, release] {
            auto base = fs::path(g_get_user_cache_dir());
            fs::create_directories(base);
            auto pattern = (base / "framekeyboard-installer.XXXXXX").string();
            if (!mkdtemp(pattern.data())) {
                throw UiError(ui("installer.error.disk"));
            }
            const fs::path work(pattern);
            // The download and the unpacked package go with the work folder.
            struct Cleanup {
                fs::path path;
                ~Cleanup() {
                    std::error_code ignored;
                    fs::remove_all(path, ignored);
                }
            } cleanup{work};
            std::string package, reason = "invalid-release";
            run(with_local({"python3", "-I", helper_.string(), "--installer-fetch", release.tag,
                            work.string()}),
                [&](const std::string& text) {
                    auto* event = json_tokener_parse(text.c_str());
                    if (!event) {
                        return;
                    }
                    const auto kind = string_field(event, "event");
                    if (kind == "download") {
                        json_object *done = nullptr, *total = nullptr;
                        json_object_object_get_ex(event, "done", &done);
                        json_object_object_get_ex(event, "total", &total);
                        const double whole = total ? json_object_get_double(total) : 0;
                        update([&](Status& s) {
                            s.download = whole > 0 ? json_object_get_double(done) / whole : 0;
                        });
                    } else if (kind == "verify") {
                        update([](Status& s) { s.stage = Stage::Verify; });
                    } else if (kind == "ready") {
                        package = string_field(event, "package");
                        reason.clear();
                    } else if (kind == "error") {
                        reason = string_field(event, "reason");
                    }
                    json_object_put(event);
                });
            if (!reason.empty() || package.empty()) {
                throw UiError(helper_error(reason));
            }
            update([](Status& s) { s.stage = Stage::Stopping; });
            const bool service = stop_keyboard();
            update([](Status& s) { s.stage = Stage::Install; });
            const int installed = run(install_command(package, release.version));
            if (service) {
                manager({"start", unit}); // Back as it was, also after a failed install.
            }
            if (installed != 0) {
                throw UiError(ui("installer.error.install"));
            }
            // A release older than Streaming support's neither uses nor
            // removes its setting for Steam's start, so a downgrade takes it
            // away, as Finish leaves it out of such a first install. The saved
            // choice stays: updating again sets it up again. Best effort,
            // since the install itself is done.
            if (!at_least(release.version, streaming_release)) {
                try {
                    configure_stream_support(false, stream_support_paths_in(install_root()));
                } catch (const std::exception&) {
                }
            }
            update([&](Status& s) { s.installed = installed_version(); });
        });
    }

    void uninstall(bool keep_settings) override {
        start(Task::Uninstall, [this, keep_settings] {
            const auto script = install_root() / "current/uninstall.sh";
            if (!fs::is_regular_file(script)) {
                throw UiError(ui("installer.error.uninstall"));
            }
            std::vector<std::string> arguments{"bash", script.string(), "--yes"};
            if (!keep_settings) {
                arguments.push_back("--purge");
            }
            if (run(arguments) != 0) {
                throw UiError(ui("installer.error.uninstall"));
            }
            update([](Status& s) { s.installed.clear(); });
        });
    }

    void finish(const Choices& choices, bool restart) override {
        start(Task::Finish, [choices, restart] {
            save_choices(choices);
            if (!choices.replace_native) {
                return;
            }
            if (restart) {
                // SteamOS starts the keyboard itself when it comes back.
                if (run({"systemctl", "reboot"}) != 0 &&
                    run({"busctl", "--system", "call", "org.freedesktop.login1",
                         "/org/freedesktop/login1", "org.freedesktop.login1.Manager", "Reboot", "b",
                         "false"}) != 0) {
                    throw UiError(ui("installer.error.restart"));
                }
                return;
            }
            start_and_show();
        });
    }

    Status status() override {
        std::lock_guard lock(mutex_);
        return status_;
    }

  private:
    static std::string installed_version() {
        const auto binary = install_root() / "current/bin/framekeyboard";
        if (!fs::is_symlink(install_root() / "current") || !fs::is_regular_file(binary)) {
            return {};
        }
        std::string version;
        run({binary.string(), "--version"}, [&](const std::string& text) {
            if (text.starts_with("framekeyboard ")) {
                version = text.substr(14);
            }
        });
        return version;
    }
    void update(const std::function<void(Status&)>& change) {
        std::lock_guard lock(mutex_);
        change(status_);
    }
    void start(Task task, std::function<void()> work) {
        {
            std::lock_guard lock(mutex_);
            if (status_.state == State::Running) {
                return;
            }
            status_.task = task;
            status_.state = State::Running;
            status_.stage = Stage::Download;
            status_.download = 0;
            status_.error = {};
        }
        if (worker_.joinable()) {
            worker_.join();
        }
        worker_ = std::thread([this, work = std::move(work)] {
            UiText error;
            try {
                work();
            } catch (const UiError& failure) {
                error = failure.message();
            } catch (const std::exception&) {
                error = ui("installer.error.files");
            }
            update([&](Status& s) {
                s.state = error.key.empty() ? State::Done : State::Failed;
                s.error = std::move(error);
            });
        });
    }

    // The helper's arguments, with the folder of local packages when there is one.
    std::vector<std::string> with_local(std::vector<std::string> arguments) const {
        if (!local_.empty()) {
            arguments.insert(arguments.end(), {"--local", local_.string()});
        }
        return arguments;
    }

    fs::path helper_, local_;
    std::mutex mutex_;
    Status status_;
    std::thread worker_;
};

} // namespace

std::unique_ptr<Backend> system_backend(fs::path helper, fs::path local_packages) {
    return std::make_unique<SystemBackend>(std::move(helper), std::move(local_packages));
}

} // namespace framekeyboard::installer

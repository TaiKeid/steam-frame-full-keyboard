#include "keyboard_portal.hpp"
#include "framekeyboard/private_file.hpp"
#include "framekeyboard/startup.hpp"
#include <algorithm>
#include <array>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <string_view>
#include <sys/stat.h>
#include <systemd/sd-bus.h>
#include <unistd.h>
#include <utility>

namespace framekeyboard::pc {
namespace fs = std::filesystem;
namespace {
constexpr auto destination = "org.freedesktop.portal.Desktop";
constexpr auto path = "/org/freedesktop/portal/desktop";
constexpr auto remote = "org.freedesktop.portal.RemoteDesktop";
constexpr auto registry = "org.freedesktop.host.portal.Registry";
constexpr auto application = "org.framekeyboard.pc";
constexpr auto restore_file = "keyboard-portal.restore";
constexpr unsigned keyboard = 1;

fs::path desktop_file() {
    const char* data = std::getenv("XDG_DATA_HOME");
    const char* home = std::getenv("HOME");
    fs::path root;
    if (data && *data == '/') {
        root = data;
    } else if (home && *home == '/') {
        root = fs::path(home) / ".local/share";
    }
    if (root.empty()) {
        return {};
    }
    return root / "applications" / "org.framekeyboard.pc.desktop";
}
} // namespace

// A portable host app needs a desktop ID for the portal's Registry.
// This entry neither adds a menu item nor changes login startup.
bool KeyboardPortal::ensure_desktop_entry() {
    const auto file = desktop_file();
    if (file.empty()) {
        return false;
    }
    std::error_code error;
    fs::create_directories(file.parent_path(), error);
    if (error) {
        return false;
    }
    constexpr auto marker = "X-FullKeyboard-Portal=true";
    const auto binary = fs::canonical("/proc/self/exe", error);
    if (error) {
        return false;
    }
    // AppImage runs the payload under a new mount on every launch.
    // Match this process to AppRun before trusting inherited runtime paths.
    const char* appdir = std::getenv("APPDIR");
    const char* image = std::getenv("APPIMAGE");
    const bool mounted = appdir && *appdir == '/' && image && *image == '/' &&
                         fs::equivalent(fs::path(appdir) / "AppRun", binary, error) &&
                         fs::is_regular_file(image, error) && access(image, X_OK) == 0;
    const fs::path executable = mounted ? fs::path(image) : binary;
    std::string command;
    for (char c : executable.string()) {
        if (c == '\n' || c == '\r') {
            return false;
        }
        if (c == '%') {
            command += '%';
        }
        if (c == '"' || c == '`' || c == '$' || c == '\\') {
            command += "\\\\";
        }
        if (c == '\\') {
            command += "\\";
        }
        command += c;
    }
    auto icon = binary.parent_path().parent_path() / "share/framekeyboard/framekeyboard.png";
    if (!fs::is_regular_file(icon, error)) {
        icon = binary.parent_path() / "framekeyboard.png"; // Development build.
    }
    if (mounted) {
        const auto saved = file.parent_path().parent_path() / "org.framekeyboard.pc/launcher.png";
        icon = persist_launcher_icon(icon, saved) ? saved : fs::path{};
    }
    std::string icon_name = "input-keyboard";
    if (fs::is_regular_file(icon, error)) {
        icon_name.clear();
        for (char c : icon.string()) {
            if (c == '\n' || c == '\r') {
                return false;
            }
            if (c == '\\') {
                icon_name += '\\';
            }
            icon_name += c;
        }
    }
    const std::string entry = std::string("[Desktop Entry]\n") + marker +
                              "\nType=Application\nName=Full Keyboard\n"
                              "NoDisplay=true\nTerminal=false\nIcon=" +
                              icon_name + "\nExec=\"" + command + "\"\n";
    if (fs::exists(file, error)) {
        if (!fs::is_regular_file(fs::symlink_status(file, error)) ||
            fs::file_size(file, error) > 16384) {
            return false;
        }
        std::ifstream in(file);
        std::string old{std::istreambuf_iterator<char>(in), {}};
        // Never replace a desktop file managed by the user or a package.
        if (old == entry) {
            return true;
        }
        if (!old.starts_with(std::string("[Desktop Entry]\n") + marker + "\n")) {
            return false;
        }
    }
    return write_private_file(file, entry);
}

namespace {
std::string restore(const fs::path& config) {
    if (config.empty()) {
        return {};
    }
    int fd = open((config / restore_file).c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        return {};
    }
    struct stat info{};
    std::array<char, 4097> buffer{};
    const bool ok = fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_uid == getuid() &&
                    !(info.st_mode & 0077) && info.st_size > 0 && info.st_size <= 4096;
    const auto n = ok ? read(fd, buffer.data(), buffer.size()) : -1;
    close(fd);
    if (n < 1 || n != info.st_size ||
        !std::all_of(
            buffer.begin(), buffer.begin() + n, [](char c) { return c >= 0x21 && c <= 0x7e; })) {
        return {};
    }
    return {buffer.data(), static_cast<std::size_t>(n)};
}
} // namespace

struct KeyboardPortal::State {
    fs::path config;
    sd_bus* bus{};
    int fd{-1};
    Status status{Status::Asking};
    std::string session, request;
    enum class Step { Create, Select, Start } step{Step::Create};
    bool named{};
    ~State() {
        if (fd >= 0) {
            close(fd);
        }
        // The dedicated bus connection owns the session and any outstanding
        // request. Disconnecting it also dismisses an unanswered prompt.
        sd_bus_close_unref(bus);
    }
    void start() {
        if (sd_bus_open_user(&bus) < 0 ||
            sd_bus_match_signal_async(bus, nullptr, destination, nullptr,
                                      "org.freedesktop.portal.Request", "Response", response, nullptr,
                                      this) < 0 ||
            sd_bus_match_signal_async(bus, nullptr, destination, nullptr,
                                      "org.freedesktop.portal.Session", "Closed", closed, nullptr,
                                      this) < 0) {
            status = Status::Denied;
            return;
        }
        // Register on the same connection before any portal method call.
        if (!ensure_desktop_entry() ||
            sd_bus_call_method_async(bus, nullptr, destination, path, registry, "Register", registered,
                                     this, "sa{sv}", application, 0) < 0) {
            status = Status::Denied;
        }
    }
    static int registered(sd_bus_message* msg, void* data, sd_bus_error*) {
        auto& s = *static_cast<State*>(data);
        s.named = !sd_bus_message_is_method_error(msg, nullptr);
        if (!s.named && !sd_bus_message_is_method_error(msg, SD_BUS_ERROR_UNKNOWN_METHOD) &&
            !sd_bus_message_is_method_error(msg, SD_BUS_ERROR_UNKNOWN_INTERFACE)) {
            s.status = Status::Denied;
            return 1;
        }
        s.issue(Step::Create);
        return 1;
    }
    void issue(Step next) {
        step = next;
        const char* unique = nullptr;
        if (sd_bus_get_unique_name(bus, &unique) < 0 || !unique || unique[0] != ':') {
            status = Status::Denied;
            return;
        }
        std::string owner(unique + 1);
        std::replace(owner.begin(), owner.end(), '.', '_');
        const char* token = step == Step::Create   ? "keyboard_create"
                            : step == Step::Select ? "keyboard_devices"
                                                   : "keyboard_start";
        request = std::string(path) + "/request/" + owner + "/" + token;
        int result{};
        if (step == Step::Create) {
            result = sd_bus_call_method_async(bus, nullptr, destination, path, remote, "CreateSession",
                                              submitted, this, "a{sv}", 2, "handle_token", "s", token,
                                              "session_handle_token", "s", "full_keyboard");
        } else if (step == Step::Select) {
            // Persist only a named, keyboard-only grant, and only when
            // KDE returns a replacement token after the user's consent.
            const auto previous = named ? restore(config) : std::string{};
            if (previous.empty()) {
                result = sd_bus_call_method_async(
                    bus, nullptr, destination, path, remote, "SelectDevices", submitted, this, "oa{sv}",
                    session.c_str(), 3, "handle_token", "s", token, "types", "u", keyboard,
                    "persist_mode", "u", named ? 2u : 0u);
            } else {
                result = sd_bus_call_method_async(
                    bus, nullptr, destination, path, remote, "SelectDevices", submitted, this, "oa{sv}",
                    session.c_str(), 4, "handle_token", "s", token, "types", "u", keyboard,
                    "persist_mode", "u", 2u, "restore_token", "s", previous.c_str());
            }
        } else {
            result = sd_bus_call_method_async(bus, nullptr, destination, path, remote, "Start",
                                              submitted, this, "osa{sv}", session.c_str(), "", 1,
                                              "handle_token", "s", token);
        }
        if (result < 0) {
            status = Status::Denied;
        }
    }
    static int submitted(sd_bus_message* msg, void* data, sd_bus_error*) {
        auto& s = *static_cast<State*>(data);
        if (sd_bus_message_is_method_error(msg, nullptr)) {
            s.status = Status::Denied;
        }
        return 1;
    }
    static int response(sd_bus_message* msg, void* data, sd_bus_error*) {
        auto& s = *static_cast<State*>(data);
        if (s.status != Status::Asking || s.request != sd_bus_message_get_path(msg)) {
            return 0;
        }
        s.request.clear();
        uint32_t code{}, devices{};
        std::string replacement;
        if (sd_bus_message_read(msg, "u", &code) <= 0 || code != 0 ||
            sd_bus_message_enter_container(msg, 'a', "{sv}") <= 0) {
            if (s.step == Step::Start && s.named && !s.config.empty()) {
                remove_private_file(s.config / restore_file);
            }
            s.status = Status::Denied;
            return 1;
        }
        while (sd_bus_message_enter_container(msg, 'e', "sv") > 0) {
            const char* key{};
            if (sd_bus_message_read(msg, "s", &key) <= 0) {
                break;
            }
            const std::string_view field(key);
            const char* value{};
            if (field == "session_handle" && s.step == Step::Create) {
                if (sd_bus_message_read(msg, "v", "s", &value) > 0) {
                    s.session = value;
                }
            } else if (field == "devices" && s.step == Step::Start) {
                if (sd_bus_message_read(msg, "v", "u", &devices) <= 0) {
                    break;
                }
            } else if (field == "restore_token" && s.step == Step::Start) {
                if (sd_bus_message_read(msg, "v", "s", &value) > 0) {
                    replacement = value;
                }
            } else if (sd_bus_message_skip(msg, "v") < 0) {
                break;
            }
            if (sd_bus_message_exit_container(msg) < 0) {
                break;
            }
        }
        if (s.step == Step::Create && !s.session.empty()) {
            s.issue(Step::Select);
        } else if (s.step == Step::Select) {
            s.issue(Step::Start);
        } else if (s.step == Step::Start && devices == keyboard) {
            if (s.named && !s.config.empty()) {
                if (replacement.empty() || replacement.size() > 4096 ||
                    !write_private_file(s.config / restore_file, replacement, true)) {
                    remove_private_file(s.config / restore_file);
                }
            }
            s.status = Status::Granted;
        } else {
            s.status = Status::Denied;
        }
        return 1;
    }
    static int closed(sd_bus_message* msg, void* data, sd_bus_error*) {
        auto& s = *static_cast<State*>(data);
        if (!s.session.empty() && s.session == sd_bus_message_get_path(msg)) {
            s.status = Status::Closed;
        }
        return 0;
    }
    static int connected(sd_bus_message* msg, void* data, sd_bus_error*) {
        auto& s = *static_cast<State*>(data);
        int descriptor{};
        if (s.status != Status::Connecting) {
            return 1;
        }
        if (sd_bus_message_read(msg, "h", &descriptor) <= 0 ||
            (s.fd = fcntl(descriptor, F_DUPFD_CLOEXEC, 3)) < 0) {
            s.status = Status::Denied;
        } else {
            s.status = Status::Connected;
        }
        return 1;
    }
};

KeyboardPortal::KeyboardPortal(fs::path config) : state_(std::make_unique<State>()) {
    state_->config = std::move(config);
    state_->start();
}
KeyboardPortal::~KeyboardPortal() = default;
bool KeyboardPortal::remembered(const fs::path& config) {
    return !restore(config).empty();
}
KeyboardPortal::Status KeyboardPortal::poll(bool want_input) {
    auto& s = *state_;
    for (int i = 0; i < 24 && s.bus; ++i) {
        const int result = sd_bus_process(s.bus, nullptr);
        if (result < 0) {
            s.status = Status::Closed;
        }
        if (result <= 0) {
            break;
        }
    }
    if (want_input && s.status == Status::Granted) {
        s.status = Status::Connecting;
        if (sd_bus_call_method_async(s.bus, nullptr, destination, path, remote, "ConnectToEIS",
                                     State::connected, &s, "oa{sv}", s.session.c_str(), 0) < 0) {
            s.status = Status::Denied;
        }
    }
    return s.status;
}
int KeyboardPortal::take_fd() {
    return std::exchange(state_->fd, -1);
}
} // namespace framekeyboard::pc

// Run in a private dbus-run-session. This fake portal never requests desktop access.
#include "pc/keyboard_portal.hpp"
#include "pc/kwin_text_input.hpp"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <sys/stat.h>
#include <systemd/sd-bus.h>
#include <thread>
#include <unistd.h>
using namespace std::chrono_literals;
namespace {
namespace fs = std::filesystem;
using Portal = framekeyboard::pc::KeyboardPortal;
constexpr auto path = "/org/freedesktop/portal/desktop";
constexpr auto registry = "org.freedesktop.host.portal.Registry";
constexpr auto remote = "org.freedesktop.portal.RemoteDesktop";
constexpr auto response = "org.freedesktop.portal.Request";
constexpr auto grant = "/org/freedesktop/portal/desktop/session/test/full_keyboard";

void check(bool ok, const char* message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}
struct Fake {
    sd_bus* bus{};
    unsigned registrations{}, starts{}, connections{}, restores{};
    bool deny{}, persist{true}, valid{true};
    std::string owner, previous;
    unsigned devices{1};

    static int method(sd_bus_message* msg, void* data, sd_bus_error*) {
        auto& self = *static_cast<Fake*>(data);
        const std::string_view name = sd_bus_message_get_member(msg);
        const char* sender = sd_bus_message_get_sender(msg);
        if (name == "Register") {
            const char* id{};
            self.valid &=
                sd_bus_message_read(msg, "s", &id) > 0 && std::string_view(id) == "org.framekeyboard.pc";
            self.owner = sender;
            ++self.registrations;
            return sd_bus_reply_method_return(msg, "");
        }
        self.valid &= self.owner == sender;
        if (name != "CreateSession") {
            const char* session{};
            self.valid &=
                sd_bus_message_read(msg, "o", &session) > 0 && std::string_view(session) == grant;
        }
        if (name == "ConnectToEIS") {
            ++self.connections;
            int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
            int result = sd_bus_reply_method_return(msg, "h", fd);
            close(fd);
            return result;
        }
        if (name == "Start") {
            sd_bus_message_skip(msg, "s");
        }
        std::string token;
        uint32_t types{}, persist{};
        self.valid &= sd_bus_message_enter_container(msg, 'a', "{sv}") > 0;
        while (sd_bus_message_enter_container(msg, 'e', "sv") > 0) {
            const char *key{}, *value{};
            if (sd_bus_message_read(msg, "s", &key) <= 0) {
                break;
            }
            std::string_view field(key);
            if (field == "handle_token" && sd_bus_message_read(msg, "v", "s", &value) > 0) {
                token = value;
            } else if (field == "types") {
                sd_bus_message_read(msg, "v", "u", &types);
            } else if (field == "persist_mode") {
                sd_bus_message_read(msg, "v", "u", &persist);
            } else if (field == "restore_token" && sd_bus_message_read(msg, "v", "s", &value) > 0) {
                self.valid &= self.previous == value;
                ++self.restores;
            } else {
                sd_bus_message_skip(msg, "v");
            }
            sd_bus_message_exit_container(msg);
        }
        if (name == "SelectDevices") {
            self.valid &= types == 1 && persist == 2;
        }
        std::string unique(sender + 1);
        std::replace(unique.begin(), unique.end(), '.', '_');
        std::string handle = std::string(path) + "/request/" + unique + "/" + token;
        sd_bus_reply_method_return(msg, "o", handle.c_str());
        if (name == "CreateSession") {
            sd_bus_emit_signal_to(self.bus, sender, handle.c_str(), response, "Response", "ua{sv}", 0u,
                                  1, "session_handle", "s", grant);
        } else if (name == "Start") {
            ++self.starts;
            self.previous = "test-" + std::to_string(self.starts);
            if (self.deny) {
                sd_bus_emit_signal_to(self.bus, sender, handle.c_str(), response, "Response", "ua{sv}",
                                      1u, 0);
            } else if (self.persist) {
                sd_bus_emit_signal_to(self.bus, sender, handle.c_str(), response, "Response", "ua{sv}",
                                      0u, 2, "devices", "u", self.devices, "restore_token", "s",
                                      self.previous.c_str());
            } else {
                sd_bus_emit_signal_to(self.bus, sender, handle.c_str(), response, "Response", "ua{sv}",
                                      0u, 1, "devices", "u", self.devices);
            }
        } else {
            sd_bus_emit_signal_to(self.bus, sender, handle.c_str(), response, "Response", "ua{sv}", 0u,
                                  0);
        }
        return 1;
    }
    Fake() {
        static const sd_bus_vtable registration[] = {
            SD_BUS_VTABLE_START(0),
            SD_BUS_METHOD("Register", "sa{sv}", "", method, SD_BUS_VTABLE_UNPRIVILEGED),
            SD_BUS_VTABLE_END};
        static const sd_bus_vtable methods[] = {
            SD_BUS_VTABLE_START(0),
            SD_BUS_METHOD("CreateSession", "a{sv}", "o", method, SD_BUS_VTABLE_UNPRIVILEGED),
            SD_BUS_METHOD("SelectDevices", "oa{sv}", "o", method, SD_BUS_VTABLE_UNPRIVILEGED),
            SD_BUS_METHOD("Start", "osa{sv}", "o", method, SD_BUS_VTABLE_UNPRIVILEGED),
            SD_BUS_METHOD("ConnectToEIS", "oa{sv}", "h", method, SD_BUS_VTABLE_UNPRIVILEGED),
            SD_BUS_VTABLE_END};
        check(sd_bus_open_user(&bus) >= 0 &&
                  sd_bus_request_name(bus, "org.freedesktop.portal.Desktop", 0) > 0 &&
                  sd_bus_add_object_vtable(bus, nullptr, path, registry, registration, this) >= 0 &&
                  sd_bus_add_object_vtable(bus, nullptr, path, remote, methods, this) >= 0,
              "mock portal setup");
    }
    ~Fake() { sd_bus_close_unref(bus); }
    void wait(Portal& p, Portal::Status expected, bool input = false) {
        const auto end = std::chrono::steady_clock::now() + 2s;
        while (std::chrono::steady_clock::now() < end) {
            while (sd_bus_process(bus, nullptr) > 0) {
            }
            if (p.poll(input) == expected) {
                return;
            }
            std::this_thread::sleep_for(1ms);
        }
        throw std::runtime_error("mock portal state did not arrive");
    }
};
// Independent of portal approval. KWin emits its own notify signals for
// text input even when activation stays on the same application window.
void text_input_detection() {
    struct Field {
        bool supported{}, active{};
        unsigned reads{};
        static int get(sd_bus*, const char*, const char*, const char* key, sd_bus_message* reply,
                       void* data, sd_bus_error*) {
            auto& field = *static_cast<Field*>(data);
            ++field.reads;
            const bool value = std::string_view(key) == "active" ? field.active : field.supported;
            return sd_bus_message_append(reply, "b", int(value));
        }
    } field;
    constexpr auto object = "/VirtualKeyboard";
    constexpr auto interface = "org.kde.kwin.VirtualKeyboard";
    static const sd_bus_vtable table[] = {
        SD_BUS_VTABLE_START(0),
        SD_BUS_PROPERTY("active", "b", Field::get, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        SD_BUS_PROPERTY("activeClientSupportsTextInput", "b", Field::get, 0,
                        SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        SD_BUS_SIGNAL("activeChanged", "", 0),
        SD_BUS_SIGNAL("activeClientSupportsTextInputChanged", "", 0),
        SD_BUS_VTABLE_END};
    sd_bus* raw{};
    check(sd_bus_open_user(&raw) >= 0, "open test desktop bus");
    std::unique_ptr<sd_bus, decltype(&sd_bus_close_unref)> bus(raw, sd_bus_close_unref);
    check(sd_bus_request_name(raw, "org.kde.KWin", 0) > 0 &&
              sd_bus_add_object_vtable(raw, nullptr, object, interface, table, &field) >= 0,
          "install mock KWin");
    framekeyboard::pc::KWinTextInput monitor;
    std::uint64_t serial = 1;
    auto wait = [&](bool expected) {
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        do {
            while (sd_bus_process(raw, nullptr) > 0) {
            }
            if (monitor.poll(serial) == expected) {
                return;
            }
            std::this_thread::sleep_for(1ms);
        } while (std::chrono::steady_clock::now() < deadline);
        throw std::runtime_error("missing KWin text input update");
    };
    field.supported = true;
    check(!monitor.poll(serial).has_value(), "initial detection must be asynchronous");
    // Kate can accept direct text with client support true and active false.
    wait(true);
    check(field.reads == 1, "query only the focused client's text support");
    for (int i = 0; i < 50; ++i) {
        monitor.poll(serial);
        sd_bus_process(raw, nullptr);
    }
    check(field.reads == 1, "idle polling queried the compositor");
    // The hidden VR panel may not pump the bus for a full 250 ms. Even a
    // prompt reply in the socket must still count when the panel next wakes.
    check(!monitor.poll(++serial).has_value(), "new activation should refresh text support");
    const auto until = std::chrono::steady_clock::now() + 2s;
    while (field.reads == 1 && std::chrono::steady_clock::now() < until) {
        if (sd_bus_process(raw, nullptr) <= 0) {
            std::this_thread::sleep_for(1ms);
        }
    }
    check(field.reads == 2 && sd_bus_flush(raw) >= 0, "KWin did not send the focus reply");
    std::this_thread::sleep_for(275ms);
    check(monitor.poll(serial) == true, "hidden keyboard discarded a queued KWin reply");
    field.active = true;
    sd_bus_emit_signal(raw, object, interface, "activeChanged", "");
    wait(true);
    field.supported = false;
    sd_bus_emit_signal(raw, object, interface, "activeClientSupportsTextInputChanged", "");
    wait(false);
    field.supported = true;
    sd_bus_emit_properties_changed(raw, object, interface, "activeClientSupportsTextInput", nullptr);
    wait(true);
    // Replace an outstanding request before its reply has been collected.
    check(!monitor.poll(++serial).has_value(), "carried an old window's flags into a new one");
    while (sd_bus_process(raw, nullptr) > 0) {
    }
    field.supported = false;
    check(!monitor.poll(++serial).has_value(), "accepted stale focus reply");
    wait(false);
    check(sd_bus_release_name(raw, "org.kde.KWin") >= 0, "release mock KWin");
    ++serial;
    wait(false);
}

void test() {
    struct Temp {
        std::string path = "/tmp/fullkeyboard-portal-XXXXXX";
        Temp() {
            check(mkdtemp(path.data()) && !setenv("XDG_DATA_HOME", path.c_str(), 1), "temporary folder");
        }
        ~Temp() {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    } tmp;
    const auto config = fs::path(tmp.path) / "config";
    const auto entry = fs::path(tmp.path) / "applications/org.framekeyboard.pc.desktop";
    const auto icon = fs::canonical("/proc/self/exe").parent_path() / "framekeyboard.png";
    check(Portal::ensure_desktop_entry() && fs::is_regular_file(icon), "desktop icon missing");
    std::ifstream file(entry);
    const std::string contents{std::istreambuf_iterator<char>(file), {}};
    check(contents.find("\nIcon=" + icon.string() + "\n") != std::string::npos,
          "task switcher must use the packaged icon before any portal request");
    const auto mount = fs::path(tmp.path) / "mount";
    const auto image = fs::path(tmp.path) / "Full Keyboard.AppImage";
    const auto saved = fs::path(tmp.path) / "org.framekeyboard.pc/launcher.png";
    fs::create_directory(mount);
    fs::create_symlink(fs::canonical("/proc/self/exe"), mount / "AppRun");
    std::ofstream(image) << "test";
    fs::permissions(image, fs::perms::owner_all);
    setenv("APPIMAGE", image.c_str(), 1);
    setenv("APPDIR", mount.c_str(), 1);
    check(Portal::ensure_desktop_entry(), "AppImage registration failed");
    fs::rename(mount, mount.parent_path() / "retired");
    std::ifstream portable(entry);
    const std::string updated{std::istreambuf_iterator<char>(portable), {}};
    check(updated.find("\nExec=\"" + image.string() + "\"\n") != std::string::npos &&
              updated.find("\nIcon=" + saved.string() + "\n") != std::string::npos &&
              fs::file_size(saved) == fs::file_size(icon),
          "registration depends on a retired mount");
    check(Portal::ensure_desktop_entry(), "restore unpacked entry");
    std::ifstream restored(entry);
    check(std::string(std::istreambuf_iterator<char>(restored), {}) == contents,
          "unrelated AppImage environment redirected the launcher");
    unsetenv("APPIMAGE");
    unsetenv("APPDIR");
    Fake fake;
    for (unsigned attempt = 1; attempt <= 3; ++attempt) {
        Portal p(config);
        fake.wait(p, Portal::Status::Granted);
        check(fake.valid && fake.starts == attempt && fake.registrations == attempt &&
                  fake.restores == attempt - 1,
              "app ID, restore rotation or keyboard device mask");
        check(fake.connections == attempt - 1 && p.take_fd() < 0, "input opened without a stream");
        check(Portal::remembered(config), "approval not saved");
        struct stat st{};
        check(!stat((config / "keyboard-portal.restore").c_str(), &st) && (st.st_mode & 0777) == 0600,
              "grant must stay private");
        fake.wait(p, Portal::Status::Connected, true);
        int fd = p.take_fd();
        check(fd >= 0 && p.take_fd() < 0, "single EIS connection");
        close(fd);
        for (int i = 0; i < 8; ++i) {
            p.poll(false);
            p.poll(true);
        }
        check(fake.connections == attempt && fake.starts == attempt, "repeated consent on reconnect");
    }
    fake.persist = false;
    {
        Portal p(config);
        fake.wait(p, Portal::Status::Granted);
        check(!Portal::remembered(config), "kept an approval after persistence declined");
        sd_bus_emit_signal_to(fake.bus, fake.owner.c_str(), grant, "org.freedesktop.portal.Session",
                              "Closed", "a{sv}", 0);
        fake.wait(p, Portal::Status::Closed);
    }
    fake.deny = true;
    {
        Portal p(config);
        fake.wait(p, Portal::Status::Denied, true);
        check(p.take_fd() < 0 && !Portal::remembered(config), "denial opened input");
    }
    fake.deny = false;
    fake.devices = 3;
    {
        Portal p(config);
        fake.wait(p, Portal::Status::Denied, true);
        check(p.take_fd() < 0 && fake.valid, "unexpected device grant");
    }
}
} // namespace
int main() {
    try {
        text_input_detection();
        test();
        std::cout << "Private keyboard portal tests passed.\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}

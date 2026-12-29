// Executed only by dbus-run-session with a temporary settings directory.
#include "framekeyboard/app.hpp"
#include "pc/status_window.hpp"
#include <SDL.h>
#include <algorithm>
#include <chrono>
#include <fstream>
#include <iostream>
#include <systemd/sd-bus.h>
#include <thread>
#include <unistd.h>

namespace {
using namespace framekeyboard;
using namespace std::chrono_literals;
constexpr auto watcher = "org.kde.StatusNotifierWatcher";
void check(bool valid, const char* message) {
    if (!valid) {
        throw std::runtime_error(message);
    }
}
int register_item(sd_bus_message* msg, void* data, sd_bus_error*) {
    const char* item{};
    if (sd_bus_message_read(msg, "s", &item) > 0 && std::string_view(item) == "/StatusNotifierItem") {
        *static_cast<std::string*>(data) = sd_bus_message_get_sender(msg);
    }
    return sd_bus_reply_method_return(msg, "");
}
int hosted(sd_bus*, const char*, const char*, const char*, sd_bus_message* reply, void*, sd_bus_error*) {
    return sd_bus_message_append(reply, "b", 1);
}
int icon_reply(sd_bus_message* msg, void* data, sd_bus_error*) {
    if (sd_bus_message_enter_container(msg, 'v', "a(iiay)") <= 0 ||
        sd_bus_message_enter_container(msg, 'a', "(iiay)") <= 0) {
        return 1;
    }
    for (int size : {16, 22, 32, 44, 64}) {
        int w{}, h{};
        const void* bytes{};
        std::size_t length{};
        if (sd_bus_message_enter_container(msg, 'r', "iiay") <= 0 ||
            sd_bus_message_read(msg, "ii", &w, &h) <= 0 || w != size || h != size ||
            sd_bus_message_read_array(msg, 'y', &bytes, &length) <= 0 || length != 4u * size * size ||
            sd_bus_message_exit_container(msg) < 0) {
            return 1;
        }
        // Transparent corner and an opaque blue point below the
        // space bar, in ARGB order on both little- and big-endian hosts.
        auto* pixels = static_cast<const unsigned char*>(bytes);
        auto* blue = pixels + 4 * ((size * 31 / 44) * size + size / 2);
        if (pixels[0] != 0 || blue[0] != 255 || blue[1] > 110 || blue[2] < 180 || blue[3] < 240) {
            return 1;
        }
    }
    *static_cast<bool*>(data) = true;
    return 1;
}
int layout_reply(sd_bus_message* msg, void* data, sd_bus_error*) {
    uint32_t version{};
    const bool valid = sd_bus_message_read(msg, "u", &version) > 0 && version == 1 &&
                       sd_bus_message_enter_container(msg, 'r', "ia{sv}av") > 0 &&
                       sd_bus_message_skip(msg, "ia{sv}") >= 0 &&
                       sd_bus_message_enter_container(msg, 'a', "v") > 0;
    if (!valid) {
        return 1;
    }
    for (int i = 1; i <= 2; ++i) {
        int id{};
        if (sd_bus_message_enter_container(msg, 'v', "(ia{sv}av)") <= 0 ||
            sd_bus_message_enter_container(msg, 'r', "ia{sv}av") <= 0 ||
            sd_bus_message_read(msg, "i", &id) <= 0 || id != i ||
            sd_bus_message_skip(msg, "a{sv}av") < 0 || sd_bus_message_exit_container(msg) < 0 ||
            sd_bus_message_exit_container(msg) < 0) {
            return 1;
        }
    }
    *static_cast<bool*>(data) = true;
    return 1;
}
void exercise() {
    static const sd_bus_vtable table[] = {
        SD_BUS_VTABLE_START(0),
        SD_BUS_PROPERTY("IsStatusNotifierHostRegistered", "b", hosted, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_METHOD("RegisterStatusNotifierItem", "s", "", register_item, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_VTABLE_END};
    sd_bus* raw{};
    check(sd_bus_open_user(&raw) >= 0, "open isolated bus");
    std::unique_ptr<sd_bus, decltype(&sd_bus_close_unref)> bus(raw, sd_bus_close_unref);
    std::string service;
    check(sd_bus_request_name(raw, watcher, 0) > 0 &&
              sd_bus_add_object_vtable(raw, nullptr, "/StatusNotifierWatcher", watcher, table,
                                       &service) >= 0,
          "mock watcher");
    struct Temp {
        std::string path = "/tmp/fk-pc-tray-XXXXXX";
        Temp() { check(mkdtemp(path.data()), "temporary profile"); }
        ~Temp() {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    } tmp;
    Options opts;
    opts.mode = Mode::Vr;
    opts.steamvr_desktop = true;
    opts.input = InputBackend::DesktopPortal;
    opts.config_dir = tmp.path;
    NullSink sink;
    App app(opts, sink);
    pc::StatusWindow window(pc::InputStatus::WaitingForVR);
    window.bind(app);
    auto* desktop = window.handle();
    check(desktop && !window.companion(), "companion must default off");
    using Connection = pc::StatusWindow::Connection;
    Connection connection = Connection::Idle;
    bool needs_access = false;
    const auto subtitle = [&](Connection session, pc::InputStatus input, const char* key) {
        std::vector<LabelFit> labels;
        record_label_fits(&labels);
        const bool open = window.poll(input == pc::InputStatus::Ready, false, false, input, session);
        record_label_fits(nullptr);
        const auto expected = app.localization().text(key);
        check(open && std::any_of(
                          labels.begin(), labels.end(),
                          [&](const LabelFit& label) { return label.text == expected && !label.cut; }),
              "missing or truncated connection subtitle");
    };
    // Permission can be requested before a stream. Changing sessions alone
    // must update the subtitle even when keyboard readiness is unchanged.
    subtitle(Connection::Idle, pc::InputStatus::Permission, "pc.idle");
    subtitle(Connection::SteamVR, pc::InputStatus::Permission, "pc.connected-steamvr");
    subtitle(Connection::SteamVR, pc::InputStatus::Ready, "pc.connected-steamvr");
    subtitle(Connection::RemotePlay, pc::InputStatus::Ready, "pc.connected-remote-play");
    subtitle(Connection::Idle, pc::InputStatus::WaitingForVR, "pc.idle");
    const auto poll = [&]() {
        while (sd_bus_process(raw, nullptr) > 0) {
        }
        return window.poll(false, false, false, pc::InputStatus::WaitingForVR, connection, needs_access);
    };
    auto wait = [&](auto test, const char* message) {
        const auto end = std::chrono::steady_clock::now() + 3s;
        do {
            check(poll(), "unexpected quit");
            if (test()) {
                return;
            }
            std::this_thread::sleep_for(5ms);
        } while (std::chrono::steady_clock::now() < end);
        throw std::runtime_error(message);
    };
    const auto click = [&](int x, int y) {
        SDL_Event e{};
        e.button.windowID = SDL_GetWindowID(desktop);
        e.button.button = SDL_BUTTON_LEFT;
        e.button.x = x;
        e.button.y = y;
        for (auto type : {SDL_MOUSEBUTTONDOWN, SDL_MOUSEBUTTONUP}) {
            e.type = type;
            check(SDL_PushEvent(&e) == 1, "mouse event");
        }
        check(poll(), "window closed by toggle");
    };
    int width{}, height{}, expanded{};
    SDL_GetWindowSize(desktop, &width, &height);
    click(374, 169);
    SDL_GetWindowSize(desktop, &width, &expanded);
    check(expanded > height && !window.companion(), "help toggled companion mode");
    click(374, 169);
    click(50, 171);
    check(window.companion() && fs::is_regular_file(opts.config_dir / "companion-enabled"), "enable");
    needs_access = true;
    check(poll() && !window.take_access_request(), "stream triggered a permission prompt");
    click(100, 104);
    check(window.take_access_request() && !window.take_access_request(), "manual access request");
    needs_access = false;
    connection = Connection::RemotePlay;
    check(poll() && !window.take_access_request(), "stream triggered a second permission prompt");
    connection = Connection::Idle;
    wait([&] { return !service.empty(); }, "registration");
    bool icon{};
    check(sd_bus_call_method_async(raw, nullptr, service.c_str(), "/StatusNotifierItem",
                                   "org.freedesktop.DBus.Properties", "Get", icon_reply, &icon, "ss",
                                   "org.kde.StatusNotifierItem", "IconPixmap") >= 0,
          "request tray icon");
    wait([&] { return icon; }, "tray icon sizes, transparency or ARGB ordering");
    bool layout{};
    check(sd_bus_call_method_async(raw, nullptr, service.c_str(), "/Menu", "com.canonical.dbusmenu",
                                   "GetLayout", layout_reply, &layout, "iias", 0, -1, 0) >= 0,
          "request menu");
    wait([&] { return layout && window.tray_ready(); }, "two tray menu actions and a registered host");
    SDL_Event close{};
    close.type = SDL_WINDOWEVENT;
    close.window.event = SDL_WINDOWEVENT_CLOSE;
    close.window.windowID = SDL_GetWindowID(desktop);
    auto hide = [&] {
        check(SDL_PushEvent(&close) == 1 && poll() && (SDL_GetWindowFlags(desktop) & SDL_WINDOW_HIDDEN),
              "close to tray");
    };
    const auto menu = [&](int id) {
        check(sd_bus_call_method_async(raw, nullptr, service.c_str(), "/Menu", "com.canonical.dbusmenu",
                                       "Event", nullptr, nullptr, "isvu", id, "clicked", "i", 0,
                                       0u) >= 0,
              "click menu");
    };
    hide();
    menu(1);
    wait([&] { return SDL_GetWindowFlags(desktop) & SDL_WINDOW_SHOWN; }, "show from tray");
    hide();
    check(sd_bus_release_name(raw, watcher) >= 0, "remove watcher");
    wait([&] { return SDL_GetWindowFlags(desktop) & SDL_WINDOW_SHOWN; },
         "recover after tray disappears");
    click(50, 171);
    check(!window.companion() && !fs::exists(opts.config_dir / "companion-enabled"), "disable");
    check(sd_bus_request_name(raw, watcher, 0) > 0, "restore watcher");
    service.clear();
    click(50, 171);
    wait([&] { return !service.empty(); }, "re-register");
    menu(2);
    for (int i = 0; i < 100; ++i) {
        if (!poll()) {
            return;
        }
        std::this_thread::sleep_for(5ms);
    }
    throw std::runtime_error("quit from tray");
}
} // namespace
int main() {
    try {
        SDL_setenv("SDL_VIDEODRIVER", "dummy", 1);
        exercise();
        std::cout << "Private tray and desktop lifecycle passed.\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}

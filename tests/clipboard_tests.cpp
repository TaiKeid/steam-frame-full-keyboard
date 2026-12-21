// The nested desktop clipboard against a minimal data-control compositor,
// once with wlroots' protocol and once with the standard ext one (KWin 6.6
// offers only that): a write becomes its selection, a paste request gets
// the text, and the offers it sends back are destroyed without being received.
#include "framekeyboard/clipboard.hpp"

#include "ext-data-control-server.h"
#include "wlr-data-control-server.h"
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <wayland-server.h>

using namespace framekeyboard;
namespace {
void require(bool value, const char* message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

struct Compositor;
Compositor* compositor{};
struct Compositor {
    wl_display* display = wl_display_create();
    wl_resource* device{};
    wl_resource* selection{}; // the client's current source
    std::vector<std::string> types;
    int offers_destroyed{}, received{};
    ~Compositor() {
        // Resource destruction calls back into this fixture. Keep its pointer
        // valid until both the remaining clients and the display are gone.
        wl_display_destroy_clients(display);
        wl_display_destroy(display);
        if (compositor == this) {
            compositor = nullptr;
        }
    }
    void pump() {
        wl_event_loop_dispatch(wl_display_get_event_loop(display), 5);
        wl_display_flush_clients(display);
    }
    template <typename Done> bool pump_until(Done done) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!done() && std::chrono::steady_clock::now() < deadline) {
            pump();
        }
        return done();
    }
};

void destroy(wl_client*, wl_resource* resource) {
    wl_resource_destroy(resource);
}
void unused_seat_object(wl_client*, wl_resource*, std::uint32_t) {
}
const struct wl_seat_interface seat_implementation{unused_seat_object, unused_seat_object,
                                                   unused_seat_object, destroy};

// The two data-control protocols: the same requests and events, so one
// compositor serves either.
struct Wlr {
    static constexpr const wl_interface* manager = &zwlr_data_control_manager_v1_interface;
    static constexpr const wl_interface* device = &zwlr_data_control_device_v1_interface;
    static constexpr const wl_interface* source = &zwlr_data_control_source_v1_interface;
    static constexpr const wl_interface* offer = &zwlr_data_control_offer_v1_interface;
    using Manager = struct zwlr_data_control_manager_v1_interface;
    using Device = struct zwlr_data_control_device_v1_interface;
    using Source = struct zwlr_data_control_source_v1_interface;
    using Offer = struct zwlr_data_control_offer_v1_interface;
    static void send_data_offer(wl_resource* device, wl_resource* offer) {
        zwlr_data_control_device_v1_send_data_offer(device, offer);
    }
    static void send_offer(wl_resource* offer, const char* type) {
        zwlr_data_control_offer_v1_send_offer(offer, type);
    }
    static void send_selection(wl_resource* device, wl_resource* offer) {
        zwlr_data_control_device_v1_send_selection(device, offer);
    }
    static void send_send(wl_resource* source, const char* type, int fd) {
        zwlr_data_control_source_v1_send_send(source, type, fd);
    }
    static void cancel(wl_resource* source) { zwlr_data_control_source_v1_send_cancelled(source); }
};
struct Ext {
    static constexpr const wl_interface* manager = &ext_data_control_manager_v1_interface;
    static constexpr const wl_interface* device = &ext_data_control_device_v1_interface;
    static constexpr const wl_interface* source = &ext_data_control_source_v1_interface;
    static constexpr const wl_interface* offer = &ext_data_control_offer_v1_interface;
    using Manager = struct ext_data_control_manager_v1_interface;
    using Device = struct ext_data_control_device_v1_interface;
    using Source = struct ext_data_control_source_v1_interface;
    using Offer = struct ext_data_control_offer_v1_interface;
    static void send_data_offer(wl_resource* device, wl_resource* offer) {
        ext_data_control_device_v1_send_data_offer(device, offer);
    }
    static void send_offer(wl_resource* offer, const char* type) {
        ext_data_control_offer_v1_send_offer(offer, type);
    }
    static void send_selection(wl_resource* device, wl_resource* offer) {
        ext_data_control_device_v1_send_selection(device, offer);
    }
    static void send_send(wl_resource* source, const char* type, int fd) {
        ext_data_control_source_v1_send_send(source, type, fd);
    }
    static void cancel(wl_resource* source) { ext_data_control_source_v1_send_cancelled(source); }
};

void offer_type(wl_client*, wl_resource*, const char* type) {
    compositor->types.push_back(type);
}
template <typename P> const typename P::Source source_implementation{offer_type, destroy};

void receive(wl_client*, wl_resource*, const char*, std::int32_t fd) {
    ++compositor->received;
    close(fd);
}
template <typename P> const typename P::Offer offer_implementation{receive, destroy};

template <typename P> void set_selection(wl_client* client, wl_resource* device, wl_resource* source) {
    compositor->selection = source;
    // Like a compositor, announce the new selection to every data device,
    // the one that set it included.
    auto* offer = wl_resource_create(client, P::offer, 1, 0);
    wl_resource_set_implementation(offer, &offer_implementation<P>, nullptr,
                                   [](wl_resource*) { ++compositor->offers_destroyed; });
    P::send_data_offer(device, offer);
    P::send_offer(offer, "text/plain;charset=utf-8");
    P::send_selection(device, offer);
}
void unused_primary(wl_client*, wl_resource*, wl_resource*) {
}
template <typename P>
const typename P::Device device_implementation{set_selection<P>, destroy, unused_primary};

template <typename P> void create_source(wl_client* client, wl_resource*, std::uint32_t id) {
    auto* source = wl_resource_create(client, P::source, 1, id);
    wl_resource_set_implementation(source, &source_implementation<P>, nullptr, [](wl_resource* gone) {
        if (compositor->selection == gone) {
            compositor->selection = nullptr;
        }
    });
}
template <typename P> void get_device(wl_client* client, wl_resource*, std::uint32_t id, wl_resource*) {
    compositor->device = wl_resource_create(client, P::device, 1, id);
    wl_resource_set_implementation(compositor->device, &device_implementation<P>, nullptr, nullptr);
}
template <typename P>
const typename P::Manager manager_implementation{create_source<P>, get_device<P>, destroy};

int listen_at(const std::filesystem::path& path) {
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::snprintf(address.sun_path, sizeof address.sun_path, "%s", path.c_str());
    require(fd >= 0 && bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0 &&
                listen(fd, 4) == 0,
            "listen");
    return fd;
}

template <typename P> int request_paste(Compositor& server, int flags = 0) {
    int pipe_fds[2];
    require(pipe2(pipe_fds, flags) == 0, "pipe");
    require(fcntl(pipe_fds[1], F_SETPIPE_SZ, 8192) > 0, "set paste pipe capacity");
    P::send_send(server.selection, "text/plain;charset=utf-8", pipe_fds[1]);
    close(pipe_fds[1]);
    server.pump();
    return pipe_fds[0];
}

// The text a paste request gets, read as an application would.
template <typename P> std::string paste(Compositor& server) {
    const int reader = request_paste<P>(server);
    std::string text;
    char buffer[4096];
    for (;;) {
        server.pump();
        const auto count = read(reader, buffer, sizeof buffer);
        if (count <= 0) {
            break;
        }
        text.append(buffer, static_cast<std::size_t>(count));
    }
    close(reader);
    return text;
}

template <typename P> void nested_desktop() {
    const auto runtime =
        std::filesystem::temp_directory_path() / ("framekeyboard-clipboard-" + std::to_string(getpid()));
    std::filesystem::create_directories(runtime / "nested");
    Compositor server;
    compositor = &server;
    wl_global_create(server.display, &wl_seat_interface, 1, nullptr,
                     [](wl_client* client, void*, std::uint32_t version, std::uint32_t id) {
                         auto* seat = wl_resource_create(client, &wl_seat_interface,
                                                         static_cast<int>(version), id);
                         wl_resource_set_implementation(seat, &seat_implementation, nullptr, nullptr);
                     });
    wl_global_create(
        server.display, P::manager, 1, nullptr,
        [](wl_client* client, void*, std::uint32_t version, std::uint32_t id) {
            auto* manager = wl_resource_create(client, P::manager, static_cast<int>(version), id);
            wl_resource_set_implementation(manager, &manager_implementation<P>, nullptr, nullptr);
        });
    // The compositor's socket sits one directory below the runtime directory
    // the keyboard sees, as SteamOS's Desktop does. No X sockets: the test
    // must not take a real session's clipboard.
    require(wl_display_add_socket_fd(server.display, listen_at(runtime / "nested" / "wayland-0")) == 0,
            "socket");
    std::filesystem::create_directories(runtime / "x11");
    auto clipboard = make_clipboard(runtime / "x11", runtime);
    const auto first = clipboard->write("あいう");
    require(server.pump_until([&] { return clipboard->result(first).has_value(); }), "write finishes");
    require(*clipboard->result(first) && *clipboard->desktop_result(first),
            "the nested desktop takes the clipboard");
    require(server.selection, "the selection is set");
    require(server.types.size() == 4 && server.types[0] == "text/plain;charset=utf-8",
            "text types offered");
    require(paste<P>(server) == "あいう" && clipboard->served() == 1, "a paste gets the text");

    const auto second = clipboard->write("かきく");
    require(server.pump_until([&] { return clipboard->result(second).has_value(); }), "second write");
    require(server.pump_until([&] { return server.offers_destroyed == 2; }),
            "offers are destroyed, our own included");
    require(paste<P>(server) == "かきく" && clipboard->served() == 2, "the new text replaces the old");
    require(server.received == 0, "the clipboard is never read");

    // A long UTF-8 draft crosses the pipe boundary. Linux rounds the pipe
    // size up to a page, so allow for larger pages on other test hosts.
    std::string draft;
    for (int i = 0; i < 4000; ++i) {
        draft += "日";
    }
    while (draft.size() <= static_cast<std::size_t>(getpagesize())) {
        draft += draft;
    }
    const auto third = clipboard->write(draft);
    require(server.pump_until([&] { return clipboard->desktop_result(third).value_or(false); }),
            "the desktop owns the long draft");
    require(!clipboard->transfers(second), "an earlier write cannot acknowledge this draft");
    require(paste<P>(server) == draft, "a clipboard manager can read the entire draft first");
    const int stalled = request_paste<P>(server, O_NONBLOCK);
    require(server.pump_until([&] { return clipboard->transfers(third)->writing; }),
            "a second reader still owns an active transfer");
    const auto pending = clipboard->transfers(third);
    require(pending->complete == 1 && pending->failed == 0 && pending->writing,
            "a complete transfer does not hide a stalled reader");
    require(server.pump_until([&] { return clipboard->transfers(third)->failed == 1; }),
            "a stalled reader times out after a partial write");
    close(stalled);
    require(clipboard->served() == 3 && !clipboard->transfers(third)->writing,
            "a prefix is never a complete paste");
    require(paste<P>(server) == draft && clipboard->served() == 4,
            "a reader that drains the pipe gets the complete multibyte draft after a timeout");
    const auto finished = clipboard->transfers(third);
    require(finished->complete == 2 && finished->failed == 1 && !finished->writing,
            "a later success cannot mask an earlier partial transfer");

    const auto fourth = clipboard->write(draft);
    require(server.pump_until([&] { return clipboard->desktop_result(fourth).value_or(false); }),
            "the same text can be offered again");
    const auto fresh = clipboard->transfers(fourth);
    require(fresh && !fresh->complete && !fresh->failed && !fresh->writing,
            "each write has independent reader state");
    const auto closed_reader = [&](std::uint64_t failures) {
        int fds[2];
        require(pipe(fds) == 0, "create a pipe for a cancelled reader");
        close(fds[0]);
        P::send_send(server.selection, "text/plain;charset=utf-8", fds[1]);
        close(fds[1]);
        require(server.pump_until([&] { return clipboard->transfers(fourth)->failed == failures; }),
                "losing the reader before the first byte is a failed transfer");
    };
    closed_reader(1);
    require(paste<P>(server) == draft, "a separate manager can take the whole offer");
    closed_reader(2);
    const auto mixed = clipboard->transfers(fourth);
    require(mixed->complete == 1 && mixed->failed == 2 && !mixed->writing && clipboard->served() == 5,
            "zero-byte failures remain visible on either side of a complete transfer");
    P::cancel(server.selection);
    require(server.pump_until([&] { return !server.selection; }), "the old source was retired");
    require(clipboard->desktop_result(fourth) == false && clipboard->result(fourth) == false,
            "a lost selection cannot authorize a paste");
    const auto replacement = clipboard->write(draft);
    require(server.pump_until([&] { return clipboard->desktop_result(replacement).value_or(false); }),
            "a later write reacquires the selection");
    require(clipboard->desktop_result(fourth) == false &&
                clipboard->gamescope_result(replacement) == false,
            "ownership belongs to the specific write and destination");
    P::cancel(server.selection);
    const auto newest = clipboard->write(draft);
    require(server.pump_until([&] { return clipboard->desktop_result(newest).value_or(false); }),
            "a late cancellation of an older source cannot revoke its replacement");
    require(paste<P>(server) == draft, "the replacement still serves its text");
    wl_display_destroy_clients(server.display);
    require(server.pump_until([&] { return clipboard->desktop_result(newest) == false; }),
            "a disconnected desktop can no longer authorize a paste");
    const auto reconnected = clipboard->write(draft);
    require(server.pump_until([&] { return clipboard->desktop_result(reconnected).value_or(false); }),
            "a new desktop connection can own a fresh write");
    const int blocked = request_paste<P>(server);
    char first_byte;
    require(read(blocked, &first_byte, 1) == 1, "a blocking pipe has started to fill");
    auto shutdown = std::async(std::launch::async, [&] { clipboard.reset(); });
    const auto done = shutdown.wait_for(std::chrono::milliseconds(700));
    close(blocked); // Even a regression cannot strand the worker in write().
    shutdown.get();
    require(done == std::future_status::ready, "shutdown interrupts a blocked clipboard transfer");
    std::filesystem::remove_all(runtime);
}

// A nested desktop without data-control can't take the clipboard: neither
// counts it, so no Ctrl+V pastes what that desktop held before.
void no_data_control() {
    const auto runtime = std::filesystem::temp_directory_path() /
                         ("framekeyboard-clipboard-none-" + std::to_string(getpid()));
    std::filesystem::create_directories(runtime / "nested");
    Compositor server;
    compositor = &server;
    wl_global_create(server.display, &wl_seat_interface, 1, nullptr,
                     [](wl_client* client, void*, std::uint32_t version, std::uint32_t id) {
                         auto* seat = wl_resource_create(client, &wl_seat_interface,
                                                         static_cast<int>(version), id);
                         wl_resource_set_implementation(seat, &seat_implementation, nullptr, nullptr);
                     });
    require(wl_display_add_socket_fd(server.display, listen_at(runtime / "nested" / "wayland-0")) == 0,
            "socket");
    std::filesystem::create_directories(runtime / "x11");
    auto clipboard = make_clipboard(runtime / "x11", runtime);
    const auto write = clipboard->write("あいう");
    require(server.pump_until([&] { return clipboard->result(write).has_value(); }), "write finishes");
    require(!*clipboard->result(write) && !*clipboard->desktop_result(write),
            "no data-control: the desktop's clipboard isn't ours");
    clipboard.reset();
    std::filesystem::remove_all(runtime);
}
} // namespace

// An X display that refuses us, as the Desktop's own Xwayland does without
// its auth file, isn't tried at every write: libxcb prints each refusal. A new
// server makes its socket anew and is tried again. libxcb connects to the
// abstract socket @/tmp/.X11-unix/X<n> first, so the test serves one there and
// touches nothing in the real /tmp/.X11-unix.
void refused_display() {
    const auto runtime = std::filesystem::temp_directory_path() /
                         ("framekeyboard-clipboard-refused-" + std::to_string(getpid()));
    std::filesystem::create_directories(runtime / "x11");
    const int number = 47000 + getpid() % 1000;
    const auto listen_abstract = [&] {
        const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        const auto name = "/tmp/.X11-unix/X" + std::to_string(number);
        std::copy(name.begin(), name.end(), address.sun_path + 1);
        const auto size = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + name.size());
        require(fd >= 0 && bind(fd, reinterpret_cast<sockaddr*>(&address), size) == 0 &&
                    listen(fd, 4) == 0,
                "abstract listen");
        return fd;
    };
    // The socket file the clipboard lists; a new one stands for a new server.
    const auto socket_file = runtime / "x11" / ("X" + std::to_string(number));
    std::ofstream(socket_file).close();
    int fd = listen_abstract(), attempts = 0;
    auto clipboard = make_clipboard(runtime / "x11", runtime);
    const auto write = [&](const char* text) {
        const auto number = clipboard->write(text);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!clipboard->result(number) && std::chrono::steady_clock::now() < deadline) {
            if (const int peer = accept4(fd, nullptr, nullptr, SOCK_CLOEXEC); peer >= 0) {
                ++attempts;
                close(peer); // refused
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        require(clipboard->result(number).has_value() && !*clipboard->result(number),
                "write finishes unowned");
    };
    write("a");
    require(attempts == 1, "the first write tries the display");
    write("b");
    write("c");
    require(attempts == 1, "a display that refused isn't tried again");
    close(fd);
    // Keep the old inode alive. Immediate reuse would simulate the same server.
    std::filesystem::rename(socket_file, runtime / "old-socket");
    std::ofstream(socket_file).close();
    fd = listen_abstract();
    write("d");
    require(attempts == 2, "a new server's socket is tried");
    clipboard.reset();
    close(fd);
    std::filesystem::remove_all(runtime);
}

int main() {
    try {
        nested_desktop<Wlr>();
        nested_desktop<Ext>();
        no_data_control();
        refused_display();
    } catch (const std::exception& error) {
        std::cerr << "clipboard test failed: " << error.what() << '\n';
        return 1;
    }
    std::cout << "clipboard tests passed\n";
}

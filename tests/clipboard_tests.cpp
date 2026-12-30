// The nested desktop clipboard against a minimal data-control compositor,
// once with wlroots' protocol and once with the standard ext one (KWin 6.6
// offers only that): a write becomes its selection, a paste request gets
// the text, and the offers it sends back are destroyed without being received.
#include "framekeyboard/clipboard.hpp"

#include "ext-data-control-server.h"
#include "wlr-data-control-server.h"
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <wayland-server.h>
#include <xcb/xcb.h>

using namespace framekeyboard;
namespace {
void require(bool value, const char* message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

struct Compositor {
    wl_display* display = wl_display_create();
    wl_resource* device{};
    wl_resource* selection{}; // the client's current source
    std::vector<std::string> types;
    int offers_destroyed{}, received{}, writes{};
    bool refuse{};
    ~Compositor() {
        wl_display_destroy_clients(display);
        wl_display_destroy(display);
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

Compositor& owner(wl_resource* resource) {
    return *static_cast<Compositor*>(wl_resource_get_user_data(resource));
}
void offer_type(wl_client*, wl_resource* source, const char* type) {
    owner(source).types.push_back(type);
}
template <typename P> const typename P::Source source_implementation{offer_type, destroy};

void receive(wl_client*, wl_resource* offer, const char*, std::int32_t fd) {
    ++owner(offer).received;
    close(fd);
}
template <typename P> const typename P::Offer offer_implementation{receive, destroy};

template <typename P> void set_selection(wl_client* client, wl_resource* device, wl_resource* source) {
    auto& server = owner(device);
    ++server.writes;
    if (server.refuse) {
        P::cancel(source);
        return;
    }
    server.selection = source;
    // Like a compositor, announce the new selection to every data device,
    // the one that set it included.
    auto* offer = wl_resource_create(client, P::offer, 1, 0);
    wl_resource_set_implementation(offer, &offer_implementation<P>, &server,
                                   [](wl_resource* gone) { ++owner(gone).offers_destroyed; });
    P::send_data_offer(device, offer);
    P::send_offer(offer, "text/plain;charset=utf-8");
    P::send_selection(device, offer);
}
void unused_primary(wl_client*, wl_resource*, wl_resource*) {
}
template <typename P>
const typename P::Device device_implementation{set_selection<P>, destroy, unused_primary};

template <typename P> void create_source(wl_client* client, wl_resource* manager, std::uint32_t id) {
    auto* source = wl_resource_create(client, P::source, 1, id);
    wl_resource_set_implementation(source, &source_implementation<P>, &owner(manager),
                                   [](wl_resource* gone) {
                                       if (owner(gone).selection == gone) {
                                           owner(gone).selection = nullptr;
                                       }
                                   });
}
template <typename P>
void get_device(wl_client* client, wl_resource* manager, std::uint32_t id, wl_resource*) {
    auto& server = owner(manager);
    server.device = wl_resource_create(client, P::device, 1, id);
    wl_resource_set_implementation(server.device, &device_implementation<P>, &server, nullptr);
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

template <typename P> void start_desktop(Compositor& server, const std::filesystem::path& directory) {
    std::filesystem::create_directories(directory);
    wl_global_create(server.display, &wl_seat_interface, 1, nullptr,
                     [](wl_client* client, void*, std::uint32_t version, std::uint32_t id) {
                         auto* seat = wl_resource_create(client, &wl_seat_interface,
                                                         static_cast<int>(version), id);
                         wl_resource_set_implementation(seat, &seat_implementation, nullptr, nullptr);
                     });
    wl_global_create(
        server.display, P::manager, 1, &server,
        [](wl_client* client, void* data, std::uint32_t version, std::uint32_t id) {
            auto* manager = wl_resource_create(client, P::manager, static_cast<int>(version), id);
            wl_resource_set_implementation(manager, &manager_implementation<P>, data, nullptr);
        });
    // The compositor's socket sits one directory below the runtime directory
    // the keyboard sees, as SteamOS's Desktop does. No X sockets: the test
    // must not take a real session's clipboard.
    require(wl_display_add_socket_fd(server.display, listen_at(directory / "wayland-0")) == 0, "socket");
}

// Plasma's launcher owns the listening socket. Gamescope reports the
// compositor child which inherits it and actually dispatches the requests.
void inherited_desktop() {
    const auto runtime =
        std::filesystem::temp_directory_path() / ("framekeyboard-wrapper-" + std::to_string(getpid()));
    Compositor server;
    start_desktop<Ext>(server, runtime / "nested_plasma");
    int done[2];
    require(pipe2(done, O_NONBLOCK) == 0, "wrapper test pipe");
    const auto child = fork();
    require(child >= 0, "start the compositor");
    if (!child) {
        close(done[1]);
        char byte;
        const bool closed = server.pump_until([&] { return read(done[0], &byte, 1) == 0; });
        _exit(closed && server.writes == 1 ? 0 : 1);
    }
    close(done[0]);
    auto clipboard = make_clipboard(runtime / "x11", runtime);
    const auto number = clipboard->write_for_desktop("draft", static_cast<std::uint32_t>(child));
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!clipboard->desktop_result(number) && std::chrono::steady_clock::now() < limit) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const bool owned = clipboard->desktop_result(number).value_or(false);
    close(done[1]);
    int status{};
    const auto waited = waitpid(child, &status, 0);
    clipboard.reset();
    std::filesystem::remove_all(runtime);
    require(owned && waited == child && status == 0, "the focused compositor inherited its socket");
}

template <typename P> void multiple_desktops() {
    const auto runtime =
        std::filesystem::temp_directory_path() / ("framekeyboard-multiple-" + std::to_string(getpid()));
    for (bool target_first : {true, false}) {
        Compositor target, unrelated;
        const auto start = [&](bool primary) {
            start_desktop<P>(primary ? target : unrelated,
                             runtime / (primary ? "nested_plasma" : "other"));
        };
        start(target_first);
        start(!target_first);
        auto clipboard = make_clipboard(runtime / "x11", runtime);
        const auto write = [&](std::uint32_t pid) {
            const auto number = clipboard->write_for_desktop("draft", pid);
            require(target.pump_until([&] {
                unrelated.pump();
                return clipboard->desktop_result(number).has_value();
            }),
                    "the desktop selection resolved");
            return *clipboard->desktop_result(number);
        };
        target.refuse = true;
        require(!write(0) && target.writes == 1 && unrelated.writes == 0,
                "another desktop cannot accept a refused Plasma selection");
        target.refuse = false;
        require(write(0) && target.writes == 2 && unrelated.writes == 0 && paste<P>(target) == "draft",
                "only Plasma receives the offer in either discovery order");
        require(!write(static_cast<std::uint32_t>(getpid()) + 1) && target.writes == 2,
                "a known different compositor never falls back to the named socket");
        // Both synthetic desktops run here. PID alone cannot distinguish them.
        require(!write(static_cast<std::uint32_t>(getpid())) && target.writes == 2 &&
                    unrelated.writes == 0,
                "two matching peers cannot authorize the shortcut");
        clipboard.reset();
        std::filesystem::remove_all(runtime);
    }
}

// A previous desktop can still be serving its own selection. Requests
// waiting on the current desktop must count while that worker is busy.
template <typename P> void settling_desktop_request() {
    const auto runtime =
        std::filesystem::temp_directory_path() / ("framekeyboard-settling-" + std::to_string(getpid()));
    Compositor previous, current;
    start_desktop<P>(previous, runtime / "first");
    auto clipboard = make_clipboard(runtime / "x11", runtime);
    const auto old =
        clipboard->write_for_desktop(std::string(2 * std::max(getpagesize(), 8192), 'a'), getpid());
    require(previous.pump_until([&] { return clipboard->desktop_result(old).value_or(false); }),
            "own the previous desktop selection");
    start_desktop<P>(current, runtime / "nested_plasma");
    const Clipboard::Write write{clipboard->write("draft"), Clipboard::Target::Desktop};
    require(current.pump_until([&] { return clipboard->desktop_result(write.number).value_or(false); }),
            "own the current desktop selection");
    Clipboard::PasteWatch watch;
    watch.after = clipboard->paste_boundary(write);
    using Result = Clipboard::PasteResult;
    require(watch.after == 0 && paste<P>(current) == "draft" &&
                watch.check(clipboard.get(), write, 0, 2) == Result::Waiting,
            "the first reader starts the quiet interval");
    const int blocked = request_paste<P>(previous);
    char byte;
    require(read(blocked, &byte, 1) == 1, "the worker is serving an earlier desktop");
    close(request_paste<P>(current));
    require(watch.check(clipboard.get(), write, .12, 2) == Result::Waiting,
            "the current desktop has a request waiting for the worker");
    close(blocked);
    require(current.pump_until([&] { return clipboard->transfers(write)->last_failure == 2; }),
            "the worker saw the closed pipe");
    require(watch.check(clipboard.get(), write, .14, 2) == Result::Uncertain,
            "a late Wayland reader failure prevents confirmation");
    clipboard.reset();
    std::filesystem::remove_all(runtime);
}

void host_desktop() {
    const auto runtime =
        std::filesystem::temp_directory_path() / ("framekeyboard-host-" + std::to_string(getpid()));
    Compositor host, other;
    start_desktop<Ext>(host, runtime);
    start_desktop<Wlr>(other, runtime / "nested_plasma");
    unsetenv("WAYLAND_SOCKET");
    setenv("XDG_RUNTIME_DIR", runtime.c_str(), 1);
    for (auto path : {std::filesystem::path("wayland-0"), runtime / "wayland-0"}) {
        setenv("WAYLAND_DISPLAY", path.c_str(), 1);
        auto clipboard = make_host_clipboard();
        require(bool(clipboard), "open host clipboard");
        const auto number = clipboard->write("mixed 文字");
        require(host.pump_until([&] { return clipboard->desktop_result(number).value_or(false); }),
                "own only the host selection");
        require(paste<Ext>(host) == "mixed 文字" && !other.writes &&
                    !clipboard->gamescope_result(number).value_or(false),
                "wrong desktop for PC paste");
    }
    unsetenv("WAYLAND_DISPLAY");
    require(!make_host_clipboard(), "no fallback to another display");
    std::filesystem::remove_all(runtime);
}

template <typename P> void nested_desktop() {
    const auto runtime =
        std::filesystem::temp_directory_path() / ("framekeyboard-clipboard-" + std::to_string(getpid()));
    Compositor server;
    start_desktop<P>(server, runtime / "nested_plasma");
    std::filesystem::create_directories(runtime / "x11");
    auto clipboard = make_clipboard(runtime / "x11", runtime);
    const auto desktop = [&](std::uint64_t number) {
        return clipboard->transfers({number, Clipboard::Target::Desktop});
    };
    const auto first = clipboard->write_for_desktop("あいう", static_cast<std::uint32_t>(getpid()));
    require(server.pump_until([&] { return clipboard->result(first).has_value(); }), "write finishes");
    require(*clipboard->result(first) && *clipboard->desktop_result(first),
            "the nested desktop takes the clipboard");
    require(clipboard->desktop_result_for(first, static_cast<std::uint32_t>(getpid())) == true &&
                clipboard->desktop_result_for(first, static_cast<std::uint32_t>(getpid()) + 1) ==
                    false &&
                clipboard->desktop_result_for(first, 0) == false,
            "another desktop cannot use an earlier compositor's paste authorization");
    require(server.selection, "the selection is set");
    require(server.types.size() == 4 && server.types[0] == "text/plain;charset=utf-8",
            "text types offered");
    require(paste<P>(server) == "あいう" && desktop(first)->last_complete == 1, "a paste gets the text");

    const auto second = clipboard->write("かきく");
    require(server.pump_until([&] { return clipboard->result(second).has_value(); }), "second write");
    require(server.pump_until([&] { return server.offers_destroyed == 2; }),
            "offers are destroyed, our own included");
    require(paste<P>(server) == "かきく" && desktop(second)->last_complete == 1,
            "the new text replaces the old");
    require(server.received == 0, "the clipboard is never read");

    // Hold the first reader while a second request is already on the
    // socket. The trigger must cover both, without waiting for either.
    const auto queued = clipboard->write("queued");
    require(server.pump_until([&] { return clipboard->desktop_result(queued).value_or(false); }),
            "own the offer before queueing requests");
    int fds[2];
    require(pipe2(fds, O_NONBLOCK) == 0, "pipe for a busy reader");
    const int capacity = fcntl(fds[1], F_GETPIPE_SZ);
    require(capacity > 0, "test pipe capacity");
    std::vector<char> buffer(static_cast<std::size_t>(capacity));
    const auto stall = [&](std::uint64_t offer) {
        require(write(fds[1], buffer.data(), buffer.size()) == capacity, "fill the receiver pipe");
        P::send_send(server.selection, "text/plain;charset=utf-8", fds[1]);
        close(fds[1]);
        require(server.pump_until([&] { return desktop(offer)->writing; }), "first reader stalled");
    };
    stall(queued);
    const int early = request_paste<P>(server);
    const auto mark = clipboard->paste_boundary({queued, Clipboard::Target::Desktop});
    require(mark && *mark == 2 && desktop(queued)->writing == 2,
            "both early requests are registered without waiting for the stalled writer");
    server.pump();
    require(read(fds[0], buffer.data(), buffer.size()) == capacity, "unblock the first reader");
    require(server.pump_until([&] { return desktop(queued)->last_complete == 2; }),
            "both earlier requests finish");
    close(fds[0]);
    close(early);
    require(!desktop(queued)->completed_after(*mark), "a second queued read cannot confirm the paste");
    require(paste<P>(server) == "queued" && desktop(queued)->completed_after(*mark),
            "a real read after the trigger still confirms the same paste");

    // The same delay must not hide a cancellation already sent before V.
    const auto revoked = clipboard->write("revoked");
    require(server.pump_until([&] { return clipboard->desktop_result(revoked).value_or(false); }),
            "own the offer before cancellation");
    require(pipe2(fds, O_NONBLOCK) == 0 && fcntl(fds[1], F_GETPIPE_SZ) == capacity,
            "another pipe for a busy reader");
    stall(revoked);
    P::cancel(server.selection);
    wl_display_flush_clients(server.display);
    require(!clipboard->paste_boundary({revoked, Clipboard::Target::Desktop}) &&
                clipboard->desktop_result(revoked) == false && desktop(revoked)->writing,
            "a queued cancellation blocks V while the reader is still stalled");
    require(read(fds[0], buffer.data(), buffer.size()) == capacity,
            "release the cancelled offer's reader");
    require(server.pump_until([&] { return desktop(revoked)->last_complete == 1; }),
            "the request made before cancellation can finish");
    close(fds[0]);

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
    require(!desktop(second), "an earlier write cannot acknowledge this draft");
    require(paste<P>(server) == draft, "a clipboard manager can read the entire draft first");
    const int stalled = request_paste<P>(server, O_NONBLOCK);
    require(server.pump_until([&] { return desktop(third)->writing; }),
            "a second reader still owns an active transfer");
    const auto gamescope = clipboard->transfers({third, Clipboard::Target::Gamescope});
    require(gamescope && !gamescope->last_complete && !gamescope->writing,
            "a successful and a pending Desktop read do not reach Gamescope");
    const auto pending = desktop(third);
    require(pending->last_complete == 1 && pending->last_failure == 0 && pending->writing,
            "a complete transfer does not hide a stalled reader");
    require(server.pump_until([&] { return desktop(third)->last_failure == 2; }),
            "a stalled reader times out after a partial write");
    close(stalled);
    require(desktop(third)->last_complete == 1 && !desktop(third)->writing,
            "a prefix is never a complete paste");
    require(paste<P>(server) == draft && desktop(third)->last_complete == 3,
            "a reader that drains the pipe gets the complete multibyte draft after a timeout");
    const auto finished = desktop(third);
    require(finished->last_complete == 3 && finished->last_failure == 2 && !finished->writing,
            "a later success cannot mask an earlier partial transfer");

    const auto fourth = clipboard->write(draft);
    require(server.pump_until([&] { return clipboard->desktop_result(fourth).value_or(false); }),
            "the same text can be offered again");
    const auto fresh = desktop(fourth);
    require(fresh && !fresh->last_complete && !fresh->last_failure && !fresh->writing,
            "each write has independent reader state");
    const auto closed_reader = [&](std::uint64_t request) {
        int fds[2];
        require(pipe(fds) == 0, "create a pipe for a cancelled reader");
        close(fds[0]);
        P::send_send(server.selection, "text/plain;charset=utf-8", fds[1]);
        close(fds[1]);
        require(server.pump_until([&] { return desktop(fourth)->last_failure == request; }),
                "losing the reader before the first byte is a failed transfer");
    };
    closed_reader(1);
    require(paste<P>(server) == draft, "a separate manager can take the whole offer");
    closed_reader(3);
    const auto mixed = desktop(fourth);
    require(mixed->last_complete == 2 && mixed->last_failure == 3 && !mixed->writing &&
                clipboard->served() == 0,
            "zero-byte failures remain visible on either side of a complete transfer");
    require(!clipboard->transfers({fourth, Clipboard::Target::Gamescope})->last_failure,
            "failed Desktop readers belong only to the Desktop");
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
    const int pending_reader = request_paste<P>(server, O_NONBLOCK);
    require(clipboard->paste_boundary({reconnected, Clipboard::Target::Desktop}) == 2,
            "a busy reader and a queued reader still allow the paste before shutdown");
    auto shutdown = std::async(std::launch::async, [&] { clipboard.reset(); });
    const auto done = shutdown.wait_for(std::chrono::milliseconds(700));
    close(blocked); // Even a regression cannot strand the worker in write().
    shutdown.get();
    require(done == std::future_status::ready, "shutdown interrupts a blocked clipboard transfer");
    require(read(pending_reader, &first_byte, 1) == 0, "shutdown closes the queued reader");
    close(pending_reader);
    std::filesystem::remove_all(runtime);
}

// A nested desktop without data-control can't take the clipboard: neither
// counts it, so no Ctrl+V pastes what that desktop held before.
void no_data_control() {
    const auto runtime = std::filesystem::temp_directory_path() /
                         ("framekeyboard-clipboard-none-" + std::to_string(getpid()));
    std::filesystem::create_directories(runtime / "nested_plasma");
    Compositor server;
    wl_global_create(server.display, &wl_seat_interface, 1, nullptr,
                     [](wl_client* client, void*, std::uint32_t version, std::uint32_t id) {
                         auto* seat = wl_resource_create(client, &wl_seat_interface,
                                                         static_cast<int>(version), id);
                         wl_resource_set_implementation(seat, &seat_implementation, nullptr, nullptr);
                     });
    require(wl_display_add_socket_fd(server.display,
                                     listen_at(runtime / "nested_plasma" / "wayland-0")) == 0,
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

namespace {
template <class Done> void wait_for_x(Done done, const char* message) {
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!done()) {
        require(std::chrono::steady_clock::now() < limit, message);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

// private_x11.py starts a dedicated Xvfb process and passes its number explicitly.
struct XReceiver {
    xcb_connection_t* connection;
    xcb_window_t window, root;
    xcb_atom_t selection, utf8;
    xcb_atom_t atom(const char* name) {
        const auto cookie = xcb_intern_atom(connection, 0, std::strlen(name), name);
        auto* reply = xcb_intern_atom_reply(connection, cookie, nullptr);
        require(reply, "X atom");
        const auto value = reply->atom;
        std::free(reply);
        return value;
    }
    explicit XReceiver(const char* display) : connection(xcb_connect(display, nullptr)) {
        require(!xcb_connection_has_error(connection), "connect to private Xvfb");
        selection = atom("CLIPBOARD");
        utf8 = atom("UTF8_STRING");
        window = xcb_generate_id(connection);
        root = xcb_setup_roots_iterator(xcb_get_setup(connection)).data->root;
        xcb_create_window(connection, XCB_COPY_FROM_PARENT, window, root, 0, 0, 2, 2, 0,
                          XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT, 0, nullptr);
        xcb_map_window(connection, window);
        xcb_flush(connection);
    }
    ~XReceiver() { xcb_disconnect(connection); }
    void focus() {
        xcb_set_input_focus(connection, XCB_INPUT_FOCUS_PARENT, window, XCB_CURRENT_TIME);
        sync();
    }
    void sync() {
        auto* reply = xcb_get_input_focus_reply(connection, xcb_get_input_focus(connection), nullptr);
        require(reply, "private X display round trip");
        std::free(reply);
    }
    void keyboard_display(const char* name) {
        // Include padding as in Gamescope's CARDINAL property.
        std::uint32_t words[4]{};
        require(std::strlen(name) < sizeof words, "private display name fits");
        std::memcpy(words, name, std::strlen(name));
        xcb_change_property(connection, XCB_PROP_MODE_REPLACE, root,
                            atom("GAMESCOPE_KEYBOARD_FOCUS_DISPLAY"), XCB_ATOM_CARDINAL, 32, 4, words);
        sync();
    }
    void request(bool close_before_reply = false) {
        // Keep conversion and closure together on this disposable server.
        // The clipboard worker can reply only after the request window is gone.
        if (close_before_reply) {
            xcb_grab_server(connection);
        }
        xcb_convert_selection(connection, window, selection, utf8, utf8, XCB_CURRENT_TIME);
        if (close_before_reply) {
            xcb_destroy_window(connection, window);
            xcb_ungrab_server(connection);
        }
        xcb_flush(connection);
    }
    bool notified() {
        while (auto* event = xcb_poll_for_event(connection)) {
            const bool success =
                (event->response_type & 0x7f) == XCB_SELECTION_NOTIFY &&
                reinterpret_cast<xcb_selection_notify_event_t*>(event)->property == utf8;
            const auto* bytes = reinterpret_cast<const unsigned char*>(event);
            const bool padded = !success || std::all_of(bytes + sizeof(xcb_selection_notify_event_t),
                                                        bytes + sizeof(xcb_send_event_request_t::event),
                                                        [](unsigned char byte) { return byte == 0; });
            std::free(event);
            require(padded, "unused SelectionNotify bytes are zero");
            if (success) {
                return true;
            }
        }
        return false;
    }
};

void x_transfers(const std::filesystem::path& runtime, const char* display) {
    XReceiver closed(display), live(display);
    auto clipboard = make_clipboard(runtime / "x11", runtime);
    const auto number = clipboard->write("fixture");
    wait_for_x([&] { return clipboard->gamescope_result(number).value_or(false); }, "X selection");
    const Clipboard::Write write{number, Clipboard::Target::Gamescope};
    closed.request(true);
    wait_for_x([&] { return clipboard->transfers(write)->last_failure == 1; }, "lost requestor");
    require(!clipboard->transfers(write)->last_complete && !clipboard->served() &&
                clipboard->readers_since(0)->empty(),
            "failed transfers cannot confirm Send or streaming");
    live.request();
    wait_for_x([&] { return live.notified(); }, "live receiver got a notification");
    wait_for_x([&] { return clipboard->served() == 1; }, "record a successful reader");
    const auto result = clipboard->transfers(write);
    require(result->last_complete == 2 && result->last_failure == 1 && !result->writing,
            "a later successful transfer cannot erase an earlier failure");
}
template <typename P>
void early_x_request(const std::filesystem::path& runtime, const char* display, bool delay) {
    Compositor desktop;
    const auto nested = runtime / "nested_plasma";
    start_desktop<P>(desktop, nested);
    XReceiver manager(display), target(display);
    auto clipboard = make_clipboard(runtime / "x11", runtime);
    const auto number = clipboard->write("fixture");
    const Clipboard::Write x{number, Clipboard::Target::Gamescope};
    const Clipboard::Write wayland{number, Clipboard::Target::Desktop};
    require(desktop.pump_until([&] { return clipboard->gamescope_result(number).value_or(false); }),
            "own the private X selection");
    int pipe_fds[2]{};
    std::vector<char> fill;
    if (delay) {
        require(pipe2(pipe_fds, O_NONBLOCK) == 0, "create a slow unrelated reader");
        const int size = fcntl(pipe_fds[1], F_GETPIPE_SZ);
        require(size > 0, "capacity of the slow reader");
        fill.resize(static_cast<std::size_t>(size));
        require(write(pipe_fds[1], fill.data(), fill.size()) == size, "fill the reader pipe");
        P::send_send(desktop.selection, "text/plain;charset=utf-8", pipe_fds[1]);
        close(pipe_fds[1]);
        require(desktop.pump_until([&] { return clipboard->transfers(wayland)->writing; }),
                "the Wayland reader holds the worker");
    }
    manager.request();
    manager.sync(); // Its SelectionRequest precedes the shortcut, even if not dispatched yet.
    const auto mark = clipboard->paste_boundary(x);
    require(mark.has_value(), "the paste trigger need not wait for the worker");
    if (delay) {
        require(clipboard->transfers(wayland)->writing, "the marker leaves the unrelated reader alone");
        require(read(pipe_fds[0], fill.data(), fill.size()) == static_cast<ssize_t>(fill.size()),
                "release the worker");
        wait_for_x([&] { return clipboard->transfers(wayland)->last_complete == 1; },
                   "the Wayland reader finished");
        close(pipe_fds[0]);
    }
    wait_for_x([&] { return manager.notified(); }, "the early reader still receives its reply");
    wait_for_x([&] { return clipboard->transfers(x)->last_complete == 1; }, "early read completed");
    require(!clipboard->transfers(x)->completed_after(*mark), "the early X read is excluded");
    target.request();
    wait_for_x([&] { return target.notified(); }, "the target receives its reply");
    wait_for_x([&] { return clipboard->transfers(x)->completed_after(*mark); },
               "the later request confirms delivery");
    clipboard.reset();
    std::filesystem::remove_all(nested);
}

// A manager reads after V. Before the field asks for the same offer, a
// Wayland reader stalls the shared worker. The X request has reached the
// server but cannot be answered until the pipe is released.
template <typename P>
void settling_x_request(const std::filesystem::path& runtime, const char* display, bool fail) {
    Compositor desktop;
    const auto nested = runtime / "nested_plasma";
    start_desktop<P>(desktop, nested);
    XReceiver manager(display), field(display);
    auto clipboard = make_clipboard(runtime / "x11", runtime);
    const auto number = clipboard->write(std::string(2 * std::max(getpagesize(), 8192), 'a'));
    const Clipboard::Write x{number, Clipboard::Target::Gamescope};
    require(desktop.pump_until([&] { return clipboard->gamescope_result(number).value_or(false); }),
            "own the X and desktop selections");
    using Result = Clipboard::PasteResult;
    Clipboard::PasteWatch watch;
    watch.after = clipboard->paste_boundary(x);
    require(watch.after == 0, "no early requests before the trigger");
    manager.request();
    wait_for_x([&] { return manager.notified(); }, "manager notified after V");
    wait_for_x([&] { return clipboard->transfers(x)->last_complete == 1; }, "manager read completed");
    const auto check = [&](double now) { return watch.check(clipboard.get(), x, now, 2); };
    require(check(0) == Result::Waiting, "the first reader starts the quiet interval");

    const int pipe = request_paste<P>(desktop);
    char byte;
    require(read(pipe, &byte, 1) == 1, "the worker is writing the unrelated Wayland pipe");
    require(clipboard->paste_quiet(x, 1), "an unrelated slow reader alone does not block X");
    field.request(fail);
    field.sync();
    require(check(.12) == Result::Waiting && check(.14) == Result::Waiting,
            "a field request pending on X prevents premature confirmation");
    close(pipe);
    if (fail) {
        wait_for_x([&] { return clipboard->transfers(x)->last_failure == 2; }, "field reader failed");
        require(check(.16) == Result::Uncertain, "a late failed request keeps the draft");
    } else {
        wait_for_x([&] { return field.notified(); }, "the reserved field request gets its reply");
        wait_for_x([&] { return clipboard->transfers(x)->last_complete == 2; },
                   "field reader completed");
        require(check(.16) == Result::Waiting && check(.28) == Result::Complete,
                "a late success restarts the quiet interval");
    }
    clipboard.reset();
    std::filesystem::remove_all(nested);
}

void two_x_displays(const std::filesystem::path& runtime, const char* first, const char* second) {
    XReceiver other(first), target(second);
    target.focus();
    auto clipboard = make_clipboard(runtime / "x11", runtime);
    const auto publish = [&] {
        const auto number = clipboard->write("fixture");
        wait_for_x([&] { return clipboard->gamescope_result(number).has_value(); }, "X ownership");
        return number;
    };
    const auto number = publish();
    require(*clipboard->gamescope_result(number), "one X display has a concrete focus");
    other.request();
    wait_for_x([&] { return other.notified(); }, "other display still receives its own selection");
    const Clipboard::Write write{number, Clipboard::Target::Gamescope};
    require(!clipboard->transfers(write)->started() && !clipboard->served(),
            "the other display cannot acknowledge delivery");
    xcb_set_selection_owner(other.connection, other.window, other.selection, XCB_CURRENT_TIME);
    other.sync();
    target.request();
    wait_for_x([&] { return target.notified(); }, "the destination still has the draft");
    wait_for_x([&] { return clipboard->served() == 1; }, "the destination confirms the paste");
    require(*clipboard->gamescope_result(number) && clipboard->transfers(write)->last_complete == 1,
            "losing the unrelated selection does not revoke this paste");
    other.focus();
    require(!*clipboard->gamescope_result(publish()), "ambiguous focus cannot authorize Paste");
    other.keyboard_display(second);
    const auto selected = publish();
    require(*clipboard->gamescope_result(selected), "Gamescope chooses the second display");
    other.request();
    wait_for_x([&] { return other.notified(); }, "other display can read without confirming");
    require(!clipboard->transfers({selected, Clipboard::Target::Gamescope})->started(),
            "Gamescope's reported keyboard display takes priority");
    target.request();
    wait_for_x([&] { return clipboard->served() == 2; }, "Gamescope target confirmed");
    other.keyboard_display(":99999");
    require(!*clipboard->gamescope_result(publish()), "a missing target cannot authorize Paste");
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 5 && std::string(argv[1]) == "--private-x11") {
            two_x_displays(argv[2], argv[3], argv[4]);
            return 0;
        }
        if (argc == 4 && std::string(argv[1]) == "--private-x11") {
            x_transfers(argv[2], argv[3]);
            early_x_request<Ext>(argv[2], argv[3], false);
            early_x_request<Ext>(argv[2], argv[3], true);
            early_x_request<Wlr>(argv[2], argv[3], true);
            for (bool fail : {false, true}) {
                settling_x_request<Ext>(argv[2], argv[3], fail);
                settling_x_request<Wlr>(argv[2], argv[3], fail);
            }
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--inherited-desktop") {
            inherited_desktop();
            return 0;
        }
        // Run the isolated fixture with the same launcher name as in Plasma.
        const auto wrapper = fork();
        require(wrapper >= 0, "start the wrapper fixture");
        if (!wrapper) {
            execl("/proc/self/exe", "kwin_wayland_wrapper", "--inherited-desktop", nullptr);
            _exit(1);
        }
        int status{};
        require(waitpid(wrapper, &status, 0) == wrapper && status == 0,
                "an inherited Wayland socket belongs to the focused desktop");
        nested_desktop<Wlr>();
        nested_desktop<Ext>();
        multiple_desktops<Wlr>();
        multiple_desktops<Ext>();
        settling_desktop_request<Wlr>();
        settling_desktop_request<Ext>();
        no_data_control();
        refused_display();
        host_desktop();
    } catch (const std::exception& error) {
        std::cerr << "clipboard test failed: " << error.what() << '\n';
        return 1;
    }
    std::cout << "clipboard tests passed\n";
}

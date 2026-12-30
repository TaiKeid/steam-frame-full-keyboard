// Paste modes only offer our own text. Other clipboard offers are discarded unread.
#include "framekeyboard/clipboard.hpp"
#include "framekeyboard/desktop_focus.hpp"
#include "framekeyboard/desktop_terminal.hpp"

#include "ext-data-control-client.h"
#include "wlr-data-control-client.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <wayland-client.h>
#include <xcb/xcb.h>
#include <xcb/xcbext.h>

namespace framekeyboard {
namespace {
// One X display: its connection, a window to own the selection with, and
// the atoms the answers need.
struct Display {
    std::string name;
    xcb_connection_t* connection{};
    xcb_window_t window{}, root{};
    std::uint32_t selection_sequence{};
    bool acquired{}, destination{};
    xcb_atom_t keyboard_display{};
    xcb_atom_t clipboard{}, targets{}, utf8{}, text{}, atom{};
};

xcb_atom_t intern(xcb_connection_t* connection, const char* name) {
    auto cookie = xcb_intern_atom(connection, 0, static_cast<std::uint16_t>(std::strlen(name)), name);
    auto* reply = xcb_intern_atom_reply(connection, cookie, nullptr);
    xcb_atom_t atom = XCB_ATOM_NONE;
    if (reply) {
        atom = reply->atom;
    }
    std::free(reply);
    return atom;
}

using XEvent = std::unique_ptr<xcb_generic_event_t, decltype(&std::free)>;

// The worker serves requests serially. Each selection retains the exact
// offer it published, including when only the X clipboard is replaced.
struct Offer {
    Offer(const std::string& value, std::uint32_t pid) : text(value), desktop_pid(pid) {}
    const std::string text; // never logged
    const std::uint32_t desktop_pid;
    std::mutex mutex;
    Clipboard::Transfers desktop_reads, gamescope_reads;
    // Borrowed from the destination display while this write is current.
    // Only the worker answers requests. At the trigger, the input thread
    // can reserve events already waiting on this one connection for it.
    xcb_connection_t* x_connection{};
    std::uint32_t x_sequence{};
    // At most one batch is reserved at a time. Only requests collected
    // before the trigger are excluded from delivery confirmation.
    std::vector<XEvent> queued_x;
    bool before_trigger{};
    // Borrowed while the desktop owns this offer. The clipboard mutex
    // serializes dispatch and disconnect once the worker publishes it.
    wl_display* display{};
    bool overflow{};
    // The worker acquires ownership. Either dispatcher can observe its loss.
    std::atomic<bool> desktop{}, gamescope{};
};

// The Wayland socket can be opened by KWin itself or inherited from
// kwin_wayland_wrapper. Resolve the focused process's own launcher on the
// clipboard thread. A wrapper from another session never qualifies.
struct DesktopTarget {
    explicit DesktopTarget(std::uint32_t pid) : compositor(pid) {
        const auto parent = DesktopTerminal::compositor_parent(pid);
        if (parent && DesktopFocus::program(parent) == "kwin_wayland_wrapper") {
            wrapper = parent;
        }
    }
    std::uint32_t compositor{}, wrapper{};
};

// One nested Wayland desktop: its connection and the selection set there.
// Its compositor keeps a clipboard of its own, which data-control sets
// without keyboard focus. Offers it sends back, our own included, are
// destroyed unread. Data-control comes in two protocols with the same
// requests: the standard ext one, which KWin 6.6 offers alone, and wlroots'
// older one; ext_* is used when the compositor offers it.
struct Nested {
    std::string path;
    std::uint32_t pid{};
    bool designated_socket{};
    bool matches(DesktopTarget target) const {
        if (!target.compositor) {
            return designated_socket;
        }
        return pid && (pid == target.compositor || pid == target.wrapper);
    }
    wl_display* display{};
    wl_registry* registry{};
    wl_seat* seat{};
    ext_data_control_manager_v1* ext_manager{};
    ext_data_control_device_v1* ext_device{};
    ext_data_control_source_v1* ext_source{}; // the current selection, ours
    zwlr_data_control_manager_v1* manager{};
    zwlr_data_control_device_v1* device{};
    zwlr_data_control_source_v1* source{}; // the current selection, ours
    std::shared_ptr<Offer> offer;
    std::vector<int> queued; // Pipes for this offer, guarded by its mutex.
    int wake{-1};            // borrowed from XClipboard until its worker joins
    bool finished{};
    Nested() = default;
    Nested(const Nested&) = delete;
    Nested& operator=(const Nested&) = delete;
    void lost_selection() {
        if (offer) {
            std::lock_guard lock(offer->mutex);
            offer->desktop = false;
            offer->display = nullptr;
        }
    }
    // Only the worker replaces a source or tears down its connection.
    // Never leave pending pipes attached to an offer retained by X.
    void retire_source() {
        lost_selection();
        if (offer) {
            std::lock_guard lock(offer->mutex);
            for (int fd : queued) {
                offer->desktop_reads.finish(false);
                close(fd);
            }
            queued.clear();
        }
    }
    ~Nested() {
        retire_source();
        if (ext_source) {
            ext_data_control_source_v1_destroy(ext_source);
        }
        if (ext_device) {
            ext_data_control_device_v1_destroy(ext_device);
        }
        if (ext_manager) {
            ext_data_control_manager_v1_destroy(ext_manager);
        }
        if (source) {
            zwlr_data_control_source_v1_destroy(source);
        }
        if (device) {
            zwlr_data_control_device_v1_destroy(device);
        }
        if (manager) {
            zwlr_data_control_manager_v1_destroy(manager);
        }
        if (seat) {
            wl_seat_destroy(seat);
        }
        if (registry) {
            wl_registry_destroy(registry);
        }
        if (display) {
            wl_display_disconnect(display); // gives up the clipboard
        }
    }
    bool broken() const { return finished || wl_display_get_error(display) != 0; }
};

void bind_global(void* data, wl_registry* registry, std::uint32_t name, const char* interface,
                 std::uint32_t) {
    auto& nested = *static_cast<Nested*>(data);
    if (!nested.seat && std::strcmp(interface, wl_seat_interface.name) == 0) {
        nested.seat = static_cast<wl_seat*>(wl_registry_bind(registry, name, &wl_seat_interface, 1));
    } else if (!nested.ext_manager &&
               std::strcmp(interface, ext_data_control_manager_v1_interface.name) == 0) {
        nested.ext_manager = static_cast<ext_data_control_manager_v1*>(
            wl_registry_bind(registry, name, &ext_data_control_manager_v1_interface, 1));
    } else if (!nested.manager &&
               std::strcmp(interface, zwlr_data_control_manager_v1_interface.name) == 0) {
        // Version 1: no primary selection events.
        nested.manager = static_cast<zwlr_data_control_manager_v1*>(
            wl_registry_bind(registry, name, &zwlr_data_control_manager_v1_interface, 1));
    }
}
void remove_global(void*, wl_registry*, std::uint32_t) {
}
const wl_registry_listener registry_listener{bind_global, remove_global};

// Every offer is followed by a selection naming it; it is destroyed there.
void data_offer(void*, zwlr_data_control_device_v1*, zwlr_data_control_offer_v1*) {
}
void selection(void*, zwlr_data_control_device_v1*, zwlr_data_control_offer_v1* offer) {
    if (offer) {
        zwlr_data_control_offer_v1_destroy(offer);
    }
}
void device_finished(void* data, zwlr_data_control_device_v1*) {
    auto& nested = *static_cast<Nested*>(data);
    nested.finished = true;
    nested.lost_selection();
}
const zwlr_data_control_device_v1_listener device_listener{data_offer, selection, device_finished,
                                                           selection};
void ext_data_offer(void*, ext_data_control_device_v1*, ext_data_control_offer_v1*) {
}
void ext_selection(void*, ext_data_control_device_v1*, ext_data_control_offer_v1* offer) {
    if (offer) {
        ext_data_control_offer_v1_destroy(offer);
    }
}
void ext_device_finished(void* data, ext_data_control_device_v1*) {
    auto& nested = *static_cast<Nested*>(data);
    nested.finished = true;
    nested.lost_selection();
}
const ext_data_control_device_v1_listener ext_device_listener{ext_data_offer, ext_selection,
                                                              ext_device_finished, ext_selection};

// A reader supplies the pipe, which may be blocking and smaller than the
// draft. Bound the entire transfer, including repeated short writes.
std::size_t write_text(int fd, const std::string& text, int wake) {
    const int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || (!(flags & O_NONBLOCK) && fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)) {
        return 0;
    }
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + std::chrono::seconds(1);
    std::size_t done = 0;
    while (done < text.size() && Clock::now() < deadline) {
        const auto written = ::write(fd, text.data() + done, text.size() - done);
        if (written > 0) {
            done += static_cast<std::size_t>(written);
            continue;
        }
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written < 0 && errno == EAGAIN) {
            // Leave the wake event for the main loop. Shutdown or a newer
            // clipboard write must not wait for a stalled reader.
            pollfd wait[]{{fd, POLLOUT, 0}, {wake, POLLIN, 0}};
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
            if (left.count() <= 0) {
                break;
            }
            const int ready = poll(wait, 2, static_cast<int>(left.count()));
            if ((ready < 0 && errno == EINTR) ||
                (ready > 0 && !wait[1].revents && (wait[0].revents & POLLOUT))) {
                continue;
            }
            break;
        }
        if (written < 0 && errno == EPIPE) {
            // Consume SIGPIPE while it is blocked on this worker.
            sigset_t pipe;
            sigemptyset(&pipe);
            sigaddset(&pipe, SIGPIPE);
            const timespec now{};
            sigtimedwait(&pipe, nullptr, &now);
        }
        break;
    }
    return done;
}
// Data-control callbacks may run at the paste boundary. Never wait for a
// reader here. A later cancellation must be visible even while a pipe is full.
void queue_text(Nested& nested, int fd) {
    auto& offer = *nested.offer;
    std::lock_guard lock(offer.mutex);
    if (offer.desktop_reads.writing >= 64) {
        // Stop acknowledging this offer if we could not track every reader.
        offer.overflow = true;
        close(fd);
        return;
    }
    nested.queued.push_back(fd);
    ++offer.desktop_reads.writing;
}

void serve_queued(Nested& nested) {
    if (!nested.offer) {
        return;
    }
    auto& offer = *nested.offer;
    std::vector<int> batch;
    {
        std::lock_guard lock(offer.mutex);
        batch.swap(nested.queued);
    }
    for (int fd : batch) {
        const auto written = write_text(fd, offer.text, nested.wake);
        {
            std::lock_guard lock(offer.mutex);
            offer.desktop_reads.finish(written == offer.text.size());
        }
        close(fd); // Publish the outcome before the reader sees EOF.
    }
}

// This private connection has a single reader at a time, serialized by the
// clipboard mutex. Dispatch only events already available. If input keeps
// arriving past the bounded drain, withhold the paste rather than guessing.
bool dispatch_ready(wl_display* display) {
    pollfd socket{wl_display_get_fd(display), POLLIN, 0};
    for (int batch = 0; batch < 8; ++batch) {
        if (wl_display_dispatch_pending(display) < 0) {
            return false;
        }
        if (wl_display_prepare_read(display) != 0) {
            continue;
        }
        const auto ready = poll(&socket, 1, 0);
        // Read hangups too so libwayland records the disconnect.
        if (ready <= 0 || (socket.revents & POLLNVAL)) {
            wl_display_cancel_read(display);
            return ready == 0 && !wl_display_get_error(display);
        }
        if (wl_display_read_events(display) < 0) {
            return false;
        }
    }
    wl_display_dispatch_pending(display);
    return false;
}

void send_text(void* data, zwlr_data_control_source_v1*, const char*, std::int32_t fd) {
    queue_text(*static_cast<Nested*>(data), fd);
}
void cancelled(void* data, zwlr_data_control_source_v1* source) {
    auto& nested = *static_cast<Nested*>(data);
    if (nested.source == source) {
        nested.source = nullptr; // another copy won
        nested.lost_selection();
    }
    zwlr_data_control_source_v1_destroy(source);
}
const zwlr_data_control_source_v1_listener source_listener{send_text, cancelled};
void ext_send_text(void* data, ext_data_control_source_v1*, const char*, std::int32_t fd) {
    queue_text(*static_cast<Nested*>(data), fd);
}
void ext_cancelled(void* data, ext_data_control_source_v1* source) {
    auto& nested = *static_cast<Nested*>(data);
    if (nested.ext_source == source) {
        nested.ext_source = nullptr; // another copy won
        nested.lost_selection();
    }
    ext_data_control_source_v1_destroy(source);
}
const ext_data_control_source_v1_listener ext_source_listener{ext_send_text, ext_cancelled};

// A roundtrip that gives up: a stopped compositor must not stall the X
// displays this thread also serves.
bool roundtrip(wl_display* display, int milliseconds) {
    bool done = false;
    auto* callback = wl_display_sync(display);
    static const wl_callback_listener listener{
        [](void* data, wl_callback*, std::uint32_t) { *static_cast<bool*>(data) = true; }};
    wl_callback_add_listener(callback, &listener, &done);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    while (!done && wl_display_dispatch_pending(display) >= 0 && !done) {
        if (wl_display_flush(display) < 0 && errno != EAGAIN) {
            break;
        }
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                              deadline - std::chrono::steady_clock::now())
                              .count();
        if (left <= 0) {
            break;
        }
        if (wl_display_prepare_read(display) != 0) {
            continue; // events already queued: dispatched next round
        }
        pollfd readable{wl_display_get_fd(display), POLLIN, 0};
        if (poll(&readable, 1, static_cast<int>(left)) <= 0) {
            wl_display_cancel_read(display);
            break;
        }
        if (wl_display_read_events(display) < 0) {
            break;
        }
    }
    wl_callback_destroy(callback);
    return done;
}

class XClipboard final : public Clipboard {
  public:
    XClipboard(std::filesystem::path x11_sockets, std::filesystem::path runtime,
               std::filesystem::path host_display = {})
        : x11_sockets_(std::move(x11_sockets)), runtime_(std::move(runtime)),
          host_display_(std::move(host_display)), wake_(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)),
          events_(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {}
    ~XClipboard() override {
        running_ = false;
        signal(wake_);
        if (thread_.joinable()) {
            thread_.join();
        }
        nested_.clear();
        for (auto& display : displays_) {
            xcb_disconnect(display.connection); // gives up the clipboard
        }
        if (wake_ >= 0) {
            close(wake_);
        }
        if (events_ >= 0) {
            close(events_);
        }
    }
    std::uint64_t write(const std::string& text) override { return write(text, false, 0); }
    std::uint64_t write_gamescope(const std::string& text) override { return write(text, true, 0); }
    std::uint64_t write_for_desktop(const std::string& text, std::uint32_t pid) override {
        return write(text, false, pid);
    }
    std::uint64_t write(const std::string& text, bool gamescope_only, std::uint32_t pid) {
        auto offer = std::make_shared<Offer>(text, pid);
        std::uint64_t number;
        {
            std::lock_guard lock(mutex_);
            offer_ = std::move(offer);
            gamescope_only_ = gamescope_only;
            number = ++requested_;
        }
        if (!thread_.joinable() && wake_ >= 0) {
            thread_ = std::thread([this] { run(); });
        }
        if (wake_ < 0) {
            done_ = number; // Neither destination acquired the offer.
        }
        signal(wake_);
        return number;
    }
    std::optional<bool> result(std::uint64_t number) const override {
        return owns(number, Destination::Any);
    }
    std::optional<bool> desktop_result(std::uint64_t number) const override {
        return owns(number, Destination::Desktop);
    }
    std::optional<bool> desktop_result_for(std::uint64_t number, std::uint32_t pid) const override {
        return owns(number, Destination::Desktop, pid);
    }
    std::optional<bool> gamescope_result(std::uint64_t number) const override {
        return owns(number, Destination::Gamescope);
    }
    std::uint64_t served() const override { return served_.load(); }
    std::optional<Transfers> transfers(Write write) const override {
        std::lock_guard lock(mutex_);
        if (!offer_ || requested_ != write.number) {
            return {};
        }
        std::lock_guard status(offer_->mutex);
        if (write.target == Target::Gamescope) {
            return offer_->gamescope_reads;
        }
        if (offer_->overflow) {
            return {};
        }
        return offer_->desktop_reads;
    }
    std::optional<std::uint64_t> paste_boundary(Write write) override {
        std::lock_guard lock(mutex_);
        if (!offer_ || requested_ != write.number || done_ != write.number) {
            return {};
        }
        auto& offer = *offer_;
        if (write.target == Target::Gamescope) {
            std::lock_guard status(offer.mutex);
            if (!reserve_x(offer, true) || !offer.gamescope) {
                return {};
            }
            return offer.gamescope_reads.started();
        }
        // The worker may still be serving an earlier request. Process the
        // ownership events before V, without a round trip or any pipe I/O.
        if (!offer.display || !offer.desktop || events_ < 0) {
            return {};
        }
        const bool drained = dispatch_ready(offer.display);
        std::lock_guard status(offer.mutex);
        signal(events_); // Serve any registered pipes and flush protocol replies.
        if (!drained || !offer.desktop || offer.overflow) {
            return {};
        }
        return offer.desktop_reads.started();
    }
    bool paste_quiet(Write write, std::uint64_t completed) override {
        std::lock_guard lock(mutex_);
        if (!offer_ || requested_ != write.number || done_ != write.number) {
            return false;
        }
        auto& offer = *offer_;
        // A pipe on another display can stall the worker beyond the quiet
        // interval. Check the destination itself, including buffered events.
        if (write.target == Target::Desktop) {
            if (offer.display) {
                const bool drained = dispatch_ready(offer.display);
                signal(events_);
                if (!drained) {
                    return false;
                }
            }
            std::lock_guard status(offer.mutex);
            return !offer.overflow && offer.desktop_reads.started() == completed;
        }
        std::lock_guard status(offer.mutex);
        // Any change since the snapshot (even a completed failure) needs
        // another observation before the draft can be retired.
        return offer.gamescope_reads.started() == completed && reserve_x(offer, false) &&
               offer.queued_x.empty();
    }
    std::optional<std::vector<std::uint64_t>> readers_since(std::uint64_t since) const override {
        std::vector<std::uint64_t> found;
        std::lock_guard lock(readers_mutex_);
        for (const auto& [serial, reader] : readers_) {
            if (serial > since) {
                found.push_back(reader);
            }
        }
        return found;
    }

  private:
    // Snapshot the X event queue, including events XCB already buffered
    // while waiting for a reply. Never flush or wait for X on the UI thread.
    // A full batch cannot establish a boundary. Leave it for the worker.
    bool reserve_x(Offer& offer, bool before_trigger) {
        if (!offer.x_connection || events_ < 0 || !offer.queued_x.empty()) {
            return false;
        }
        offer.before_trigger = before_trigger;
        constexpr std::size_t limit = 64;
        while (offer.queued_x.size() < limit) {
            XEvent event(xcb_poll_for_event(offer.x_connection), std::free);
            if (!event) {
                break;
            }
            if ((event->response_type & 0x7f) == XCB_SELECTION_CLEAR &&
                static_cast<std::int32_t>(event->full_sequence - offer.x_sequence) >= 0) {
                offer.gamescope = false;
            }
            offer.queued_x.push_back(std::move(event));
        }
        std::reverse(offer.queued_x.begin(), offer.queued_x.end());
        // Polling for events can also move a pending X reply from the socket
        // into XCB's buffer. Wake that waiter even if no event was returned.
        // A separate fd leaves stalled Wayland writes alone.
        if (!offer.queued_x.empty() || offer.gamescope_reads.writing) {
            signal(events_);
        }
        return offer.queued_x.size() < limit && !xcb_connection_has_error(offer.x_connection);
    }

    enum class Destination { Any, Desktop, Gamescope };
    std::optional<bool> owns(std::uint64_t number, Destination destination,
                             std::optional<std::uint32_t> pid = {}) const {
        std::lock_guard lock(mutex_);
        if (!offer_ || requested_ != number) {
            return false;
        }
        if (pid && offer_->desktop_pid != *pid) {
            return false;
        }
        if (done_ != number) {
            return {};
        }
        return (destination != Destination::Gamescope && offer_->desktop) ||
               (destination != Destination::Desktop && offer_->gamescope);
    }
    static void signal(int fd) {
        if (fd >= 0) {
            while (eventfd_write(fd, 1) < 0 && errno == EINTR) {
            }
        }
    }
    void connect() {
        // Every X display Gamescope runs has a socket here.
        std::error_code error;
        for (const auto& entry : std::filesystem::directory_iterator(x11_sockets_, error)) {
            const auto file = entry.path().filename().string();
            if (file.size() < 2 || file[0] != 'X') {
                continue;
            }
            const auto name = ":" + file.substr(1);
            bool known = false;
            for (const auto& display : displays_) {
                known |= display.name == name;
            }
            if (known) {
                continue;
            }
            // A display that refused us, such as the Desktop's own Xwayland,
            // which wants its auth file, is tried again only once a new
            // server makes its socket anew: libxcb prints every refusal.
            struct stat status{};
            const auto socket = ::stat(entry.path().c_str(), &status) == 0
                                    ? std::pair{status.st_dev, status.st_ino}
                                    : std::pair<dev_t, ino_t>{};
            if (const auto refused = refused_.find(name);
                refused != refused_.end() && refused->second == socket) {
                continue;
            }
            int screen_number = 0;
            auto* connection = xcb_connect(name.c_str(), &screen_number);
            if (xcb_connection_has_error(connection)) {
                xcb_disconnect(connection);
                refused_[name] = socket;
                continue;
            }
            refused_.erase(name);
            auto iterator = xcb_setup_roots_iterator(xcb_get_setup(connection));
            for (int i = 0; i < screen_number && iterator.rem; ++i) {
                xcb_screen_next(&iterator);
            }
            Display display{name, connection};
            display.root = iterator.data->root;
            display.keyboard_display = intern(connection, "GAMESCOPE_KEYBOARD_FOCUS_DISPLAY");
            display.window = xcb_generate_id(connection);
            xcb_create_window(connection, XCB_COPY_FROM_PARENT, display.window, iterator.data->root, 0,
                              0, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, 0, nullptr);
            display.clipboard = intern(connection, "CLIPBOARD");
            display.targets = intern(connection, "TARGETS");
            display.utf8 = intern(connection, "UTF8_STRING");
            display.text = intern(connection, "TEXT");
            display.atom = XCB_ATOM_ATOM;
            displays_.push_back(display);
        }
    }
    void connect_wayland(const std::string& path, bool standard, DesktopTarget target) {
        auto nested = std::make_unique<Nested>();
        nested->path = path;
        nested->wake = wake_;
        nested->display = wl_display_connect(path.c_str()); // absolute: used as is
        if (!nested->display) {
            return;
        }
        // Match the peer before offering any data. A different compositor
        // may accept the selection even when the focused one refuses it.
        nested->designated_socket = standard;
        ucred peer{};
        socklen_t size = sizeof(peer);
        if (getsockopt(wl_display_get_fd(nested->display), SOL_SOCKET, SO_PEERCRED, &peer, &size) == 0 &&
            peer.pid > 0) {
            nested->pid = static_cast<std::uint32_t>(peer.pid);
        }
        if (!nested->matches(target)) {
            return;
        }
        nested->registry = wl_display_get_registry(nested->display);
        wl_registry_add_listener(nested->registry, &registry_listener, nested.get());
        if (!roundtrip(nested->display, 500) || !nested->seat ||
            (!nested->ext_manager && !nested->manager)) {
            return;
        }
        if (nested->ext_manager) {
            if (nested->manager) {
                zwlr_data_control_manager_v1_destroy(nested->manager);
                nested->manager = nullptr;
            }
            nested->ext_device =
                ext_data_control_manager_v1_get_data_device(nested->ext_manager, nested->seat);
            ext_data_control_device_v1_add_listener(nested->ext_device, &ext_device_listener,
                                                    nested.get());
        } else {
            nested->device = zwlr_data_control_manager_v1_get_data_device(nested->manager, nested->seat);
            zwlr_data_control_device_v1_add_listener(nested->device, &device_listener, nested.get());
        }
        nested_.push_back(std::move(nested));
    }
    // Nested desktops put their Wayland socket in a subdirectory of the
    // runtime directory (SteamOS: nested_plasma/wayland-0). Only compositors
    // offering data-control are kept; others are tried again on a later write.
    void connect_nested(DesktopTarget target) {
        if (!host_display_.empty()) {
            if (nested_.empty()) {
                connect_wayland(host_display_.string(), true, target);
            }
            return;
        }
        auto runtime = runtime_;
        if (runtime.empty()) {
            const char* variable = std::getenv("XDG_RUNTIME_DIR");
            if (!variable) {
                return;
            }
            runtime = variable;
        }
        std::error_code error;
        for (const auto& directory : std::filesystem::directory_iterator(runtime, error)) {
            if (!directory.is_directory(error) || directory.is_symlink(error)) {
                continue;
            }
            const bool plasma = directory.path().filename() == "nested_plasma";
            if (!target.compositor && !plasma) {
                continue;
            }
            for (const auto& entry : std::filesystem::directory_iterator(directory.path(), error)) {
                const auto file = entry.path().filename().string();
                const auto path = entry.path().string();
                const bool standard = plasma && file == "wayland-0";
                if ((!target.compositor && !standard) || !file.starts_with("wayland-") ||
                    !entry.is_socket(error) ||
                    std::any_of(nested_.begin(), nested_.end(),
                                [&](const auto& nested) { return nested->path == path; })) {
                    continue;
                }
                connect_wayland(path, standard, target);
            }
        }
    }
    // Replaces our selection in a nested desktop; true unless it was refused
    // or the compositor did not answer.
    static bool own(Nested& nested, const std::shared_ptr<Offer>& offer) {
        nested.retire_source();
        if (nested.ext_manager) {
            auto* source = ext_data_control_manager_v1_create_data_source(nested.ext_manager);
            for (const char* type : {"text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "TEXT"}) {
                ext_data_control_source_v1_offer(source, type);
            }
            ext_data_control_source_v1_add_listener(source, &ext_source_listener, &nested);
            ext_data_control_device_v1_set_selection(nested.ext_device, source);
            if (nested.ext_source) {
                ext_data_control_source_v1_destroy(nested.ext_source);
            }
            nested.ext_source = source;
            nested.offer = offer;
            return roundtrip(nested.display, 500) && !nested.broken() && nested.ext_source == source;
        }
        auto* source = zwlr_data_control_manager_v1_create_data_source(nested.manager);
        for (const char* type : {"text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "TEXT"}) {
            zwlr_data_control_source_v1_offer(source, type);
        }
        zwlr_data_control_source_v1_add_listener(source, &source_listener, &nested);
        zwlr_data_control_device_v1_set_selection(nested.device, source);
        // The old source goes now, so a late request cannot get the new text from it.
        if (nested.source) {
            zwlr_data_control_source_v1_destroy(nested.source);
        }
        nested.source = source;
        nested.offer = offer;
        return roundtrip(nested.display, 500) && !nested.broken() && nested.source == source;
    }
    // Gamescope publishes the keyboard display name on its root window.
    // The name is a byte string, even on versions that label the property
    // CARDINAL/32. Ignore any padding after the first terminating NUL.
    Display* keyboard_display() {
        std::string name;
        for (const auto& display : displays_) {
            const auto cookie =
                xcb_get_property(display.connection, false, display.root, display.keyboard_display,
                                 XCB_GET_PROPERTY_TYPE_ANY, 0, 16);
            auto* reply = xcb_get_property_reply(display.connection, cookie, nullptr);
            if (!reply) {
                return nullptr;
            }
            const bool known = reply->type != XCB_ATOM_NONE;
            const auto* bytes = static_cast<const char*>(xcb_get_property_value(reply));
            const auto size = static_cast<std::size_t>(xcb_get_property_value_length(reply));
            const std::string current(bytes, strnlen(bytes, size));
            std::free(reply);
            if (known) {
                if (current.empty() || (!name.empty() && name != current)) {
                    return nullptr;
                }
                name = current;
            }
        }
        if (!name.empty()) {
            for (auto& display : displays_) {
                if (display.name == name) {
                    return &display;
                }
            }
            return nullptr; // The intended display is not one we own.
        }
        if (displays_.size() == 1) {
            return &displays_.front();
        }
        // Outside Gamescope, X window IDs are local to each server. Only a
        // single concrete input focus identifies a destination across servers.
        Display* focused = nullptr;
        for (auto& display : displays_) {
            auto* reply = xcb_get_input_focus_reply(display.connection,
                                                    xcb_get_input_focus(display.connection), nullptr);
            if (!reply) {
                return nullptr;
            }
            const auto window = reply->focus;
            std::free(reply);
            if (window > XCB_INPUT_FOCUS_POINTER_ROOT && window != display.root) {
                if (focused) {
                    return nullptr;
                }
                focused = &display;
            }
        }
        return focused;
    }
    // A Gamescope-only write leaves nested desktops' selections alone.
    void own(const std::shared_ptr<Offer>& offer, bool gamescope_only) {
        if (!gamescope_only) {
            const DesktopTarget desktop(offer->desktop_pid);
            connect_nested(desktop);
            Nested* target = nullptr;
            for (const auto& nested : nested_) {
                if (!nested->matches(desktop)) {
                    continue;
                }
                if (target) {
                    target = nullptr; // Ambiguous. Never let discovery order decide.
                    break;
                }
                target = nested.get();
            }
            if (target) {
                if (own(*target, offer)) {
                    std::lock_guard lock(offer->mutex);
                    offer->display = target->display;
                    offer->desktop = true;
                }
            }
        }
        // Continue publishing to both X clipboards, but pin the receipt
        // and ownership checks to the display chosen for this write.
        const auto* destination = keyboard_display();
        for (auto& display : displays_) {
            display.destination = &display == destination;
            display.selection_sequence = xcb_set_selection_owner(display.connection, display.window,
                                                                 display.clipboard, XCB_CURRENT_TIME)
                                             .sequence;
            auto cookie = xcb_get_selection_owner(display.connection, display.clipboard);
            auto* reply = xcb_get_selection_owner_reply(display.connection, cookie, nullptr);
            display.acquired = reply && reply->owner == display.window;
            if (display.acquired && display.destination) {
                offer->x_connection = display.connection;
                offer->x_sequence = display.selection_sequence;
                offer->gamescope = true;
            }
            std::free(reply);
        }
    }
    // A checked void request needs a later reply to prove success. Wait on
    // the worker with a deadline and a wake-up for shutdown or replacement.
    bool accepted(const Display& display, xcb_void_cookie_t request) {
        auto* connection = display.connection;
        const auto fence = xcb_get_input_focus(connection);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        if (xcb_flush(connection) > 0) {
            while (!xcb_connection_has_error(connection)) {
                void* reply = nullptr;
                xcb_generic_error_t* error = nullptr;
                if (xcb_poll_for_reply(connection, fence.sequence, &reply, &error)) {
                    const bool answered = reply && !error;
                    std::free(reply);
                    std::free(error);
                    if (answered) {
                        auto* failure = xcb_request_check(connection, request);
                        const bool ok = !failure && !xcb_connection_has_error(connection);
                        std::free(failure);
                        return ok;
                    }
                    break;
                }
                const auto left = std::chrono::ceil<std::chrono::milliseconds>(
                                      deadline - std::chrono::steady_clock::now())
                                      .count();
                if (left <= 0) {
                    break;
                }
                pollfd fds[]{{xcb_get_file_descriptor(connection), POLLIN, 0},
                             {wake_, POLLIN, 0},
                             {display.destination ? events_ : -1, POLLIN, 0}};
                const auto ready = poll(fds, 3, static_cast<int>(left));
                if (ready < 0 && errno == EINTR) {
                    continue;
                }
                if (ready <= 0 || fds[1].revents) {
                    break;
                }
                if (fds[2].revents & POLLIN) {
                    eventfd_t count;
                    eventfd_read(events_, &count);
                    continue; // Recheck XCB's reply buffer before sleeping again.
                }
                if (!(fds[0].revents & POLLIN)) {
                    break;
                }
            }
        }
        xcb_discard_reply(connection, request.sequence);
        xcb_discard_reply(connection, fence.sequence);
        return false;
    }

    void answer(Display& display, const xcb_selection_request_event_t& request, Offer& offer) {
        auto* connection = display.connection;
        const bool text = request.target == display.utf8 || request.target == display.text;
        xcb_atom_t property = request.property == XCB_ATOM_NONE ? request.target : request.property;
        if (request.target == display.targets) {
            const xcb_atom_t offered[]{display.targets, display.utf8, display.text};
            xcb_change_property(connection, XCB_PROP_MODE_REPLACE, request.requestor, property,
                                display.atom, 32, 3, offered);
        } else if (text) {
            const auto change = xcb_change_property_checked(
                connection, XCB_PROP_MODE_REPLACE, request.requestor, property, display.utf8, 8,
                static_cast<std::uint32_t>(offer.text.size()), offer.text.data());
            if (!accepted(display, change)) {
                property = XCB_ATOM_NONE;
            }
        } else {
            property = XCB_ATOM_NONE; // a format we do not offer
        }
        xcb_selection_notify_event_t notify{};
        notify.response_type = XCB_SELECTION_NOTIFY;
        notify.time = request.time;
        notify.requestor = request.requestor;
        notify.selection = request.selection;
        notify.target = request.target;
        notify.property = property;
        // XCB sends the full event field even though SelectionNotify is shorter.
        char event[sizeof(xcb_send_event_request_t::event)]{};
        static_assert(sizeof(notify) <= sizeof(event));
        std::memcpy(event, &notify, sizeof(notify));
        if (!text || !display.destination || property == XCB_ATOM_NONE) {
            xcb_send_event(connection, 0, request.requestor, XCB_EVENT_MASK_NO_EVENT, event);
            xcb_flush(connection);
            if (text && display.destination) {
                std::lock_guard lock(offer.mutex);
                offer.gamescope_reads.finish(false);
            }
            return;
        }
        // A window can disappear between the property change and SelectionNotify.
        const bool delivered = accepted(display, xcb_send_event_checked(connection, 0, request.requestor,
                                                                        XCB_EVENT_MASK_NO_EVENT, event));
        {
            std::lock_guard lock(offer.mutex);
            offer.gamescope_reads.finish(delivered);
        }
        if (delivered) {
            // Who asked: a display and its window, never what was asked for.
            const auto reader = std::hash<std::string>{}(display.name) * 31 + request.requestor;
            std::lock_guard lock(readers_mutex_);
            readers_.emplace_back(++served_, reader);
            if (readers_.size() > 64) {
                readers_.pop_front();
            }
        }
    }
    void dispatch_x(Display& display, Offer& offer) {
        while (running_) {
            xcb_selection_request_event_t request{};
            {
                // Dequeue and register each writer as one operation with respect
                // to the trigger, without locking during the server round trips.
                std::lock_guard lock(offer.mutex);
                const bool reserved = display.destination && !offer.queued_x.empty();
                XEvent event(nullptr, std::free);
                if (reserved) {
                    event = std::move(offer.queued_x.back());
                    offer.queued_x.pop_back();
                } else {
                    event.reset(xcb_poll_for_event(display.connection));
                }
                if (!event) {
                    break;
                }
                // A new selection can overtake a clear or request in XCB's queue.
                if (!display.acquired ||
                    static_cast<std::int32_t>(event->full_sequence - display.selection_sequence) < 0) {
                    continue;
                }
                const auto type = event->response_type & 0x7f;
                if (type == XCB_SELECTION_CLEAR) {
                    display.acquired = false;
                    if (display.destination) {
                        offer.gamescope = false;
                    }
                }
                if (type != XCB_SELECTION_REQUEST) {
                    continue;
                }
                request = *reinterpret_cast<xcb_selection_request_event_t*>(event.get());
                if (display.destination &&
                    (request.target == display.utf8 || request.target == display.text)) {
                    auto& reads = offer.gamescope_reads;
                    ++reads.writing;
                    if (reserved && offer.before_trigger) {
                        reads.excluded = reads.started();
                    }
                }
            }
            answer(display, request, offer);
        }
    }
    void run() {
        sigset_t pipe;
        sigemptyset(&pipe);
        sigaddset(&pipe, SIGPIPE);
        pthread_sigmask(SIG_BLOCK, &pipe, nullptr); // write_text() consumes it
        std::uint64_t handled = 0;
        while (running_) {
            // Process callbacks queued by either thread before going idle.
            for (const auto& nested : nested_) {
                serve_queued(*nested);
            }
            std::vector<pollfd> fds{{wake_, POLLIN, 0}};
            for (const auto& display : displays_) {
                fds.push_back({xcb_get_file_descriptor(display.connection), POLLIN, 0});
            }
            for (const auto& nested : nested_) {
                wl_display_flush(nested->display);
                fds.push_back({wl_display_get_fd(nested->display), POLLIN, 0});
            }
            fds.push_back({events_, POLLIN, 0});
            poll(fds.data(), fds.size(), -1);
            if (fds.back().revents) {
                std::uint64_t count;
                [[maybe_unused]] const auto drained = ::read(events_, &count, sizeof count);
            }
            for (std::size_t i = 0; i < nested_.size(); ++i) {
                if (fds[1 + displays_.size() + i].revents) {
                    std::lock_guard lock(mutex_);
                    // The trigger check may have consumed this readiness.
                    dispatch_ready(nested_[i]->display);
                }
            }
            std::uint64_t count;
            [[maybe_unused]] const auto read_bytes = ::read(wake_, &count, sizeof count);
            std::shared_ptr<Offer> offer;
            std::uint64_t requested;
            bool gamescope_only = false;
            {
                std::lock_guard lock(mutex_);
                offer = offer_;
                requested = requested_;
                gamescope_only = gamescope_only_;
            }
            if (requested != handled && running_) {
                if (host_display_.empty()) {
                    connect();
                }
                own(offer, gamescope_only);
                done_ = requested;
                handled = requested;
            }
            for (auto& display : displays_) {
                dispatch_x(display, *offer);
            }
            // A display that went away is dropped and found again on the next write.
            {
                std::lock_guard lock(mutex_);
                std::erase_if(nested_, [](const auto& nested) { return nested->broken(); });
            }
            std::erase_if(displays_, [&](const Display& display) {
                if (!xcb_connection_has_error(display.connection)) {
                    return false;
                }
                if (display.destination) {
                    std::lock_guard lock(offer->mutex);
                    offer->gamescope = false;
                    offer->x_connection = nullptr;
                }
                xcb_disconnect(display.connection);
                return true;
            });
        }
    }
    std::filesystem::path x11_sockets_, runtime_, host_display_;
    int wake_, events_;
    std::thread thread_;
    mutable std::mutex mutex_;
    std::shared_ptr<Offer> offer_;
    bool gamescope_only_{};
    std::uint64_t requested_{};
    // The latest X reads: served()'s count after each, and its reader.
    mutable std::mutex readers_mutex_;
    std::deque<std::pair<std::uint64_t, std::uint64_t>> readers_;
    std::atomic<std::uint64_t> done_{}, served_{};
    std::atomic<bool> running_{true};
    std::vector<Display> displays_;               // the thread's own
    std::vector<std::unique_ptr<Nested>> nested_; // the thread's own
    // The thread's own: each display that refused us, and its socket then.
    std::map<std::string, std::pair<dev_t, ino_t>> refused_;
};
} // namespace

Clipboard::PasteResult Clipboard::PasteWatch::check(Clipboard* clipboard, Write write, double now,
                                                    double deadline, bool chord_pending) {
    const auto readers = clipboard ? clipboard->transfers(write) : std::nullopt;
    // A clipboard manager can finish first. Watch the offer through the whole
    // quiet interval and restart that interval on each later completion.
    if (!readers || (after && readers->failed_after(*after))) {
        return PasteResult::Uncertain;
    }
    if (after && readers->completed_after(*after)) {
        after = readers->last_complete;
        last_read = now;
    }
    if (last_read && !readers->writing && now - *last_read >= .1 && !chord_pending &&
        clipboard->paste_quiet(write, readers->last_complete)) {
        return PasteResult::Complete;
    }
    // One deadline for the chord, including readers that never finish.
    if (now >= deadline) {
        const bool active = after && readers->writing_after(*after);
        return last_read || active ? PasteResult::Uncertain : PasteResult::NotTaken;
    }
    return PasteResult::Waiting;
}

std::unique_ptr<Clipboard> make_clipboard(std::filesystem::path x11_sockets,
                                          std::filesystem::path runtime) {
    return std::make_unique<XClipboard>(std::move(x11_sockets), std::move(runtime));
}

std::unique_ptr<Clipboard> make_host_clipboard() {
    // Never consume a single-use Wayland fd handed to the window toolkit.
    const char* display = std::getenv("WAYLAND_DISPLAY");
    if (!display || !*display || std::getenv("WAYLAND_SOCKET")) {
        return {};
    }
    std::filesystem::path path(display);
    if (!path.is_absolute()) {
        const char* runtime = std::getenv("XDG_RUNTIME_DIR");
        if (!runtime || *runtime != '/') {
            return {};
        }
        path = std::filesystem::path(runtime) / path;
    }
    return std::make_unique<XClipboard>("", "", std::move(path));
}
} // namespace framekeyboard

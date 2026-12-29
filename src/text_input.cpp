#include "framekeyboard/text_input.hpp"
#include "framekeyboard/local_socket.hpp"
#include "gamescope-input-method-client.h"
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <glib.h>
#include <poll.h>
#include <stdexcept>
#include <wayland-client.h>

namespace framekeyboard {
struct GamescopeText::State {
    enum class Phase { Registry, Input, Ready, Dead } phase{Phase::Registry};
    enum class Result { None, Waiting, Success, Failure } result{Result::None};
    Clock clock;
    std::function<bool()> continuation_guard;
    wl_display* display{};
    wl_registry* registry{};
    wl_seat* seat{};
    gamescope_input_method_manager* manager{};
    gamescope_input_method* input{};
    wl_callback* sync{};
    std::uint32_t serial{};
    bool available{}, completed{};
    std::shared_ptr<bool> interrupted_ack;
    double deadline{};
    std::string submitted;
    std::size_t submitted_deletions{};
    // Per-character text not yet sent. Each character follows the previous
    // one's acknowledgement and at least character_gap after it was sent: an
    // asynchronous X input method (IBus through XIM) under load reordered keys
    // that were only an acknowledgement (about 5 ms) apart.
    double character_gap = default_character_gap;
    std::string remaining;
    std::size_t acknowledged{}; // Characters of `submitted`, kept after its result is consumed.
    double next_character{};
    bool between_characters{}, per_character{};
    ~State() {
        if (sync) {
            wl_callback_destroy(sync);
        }
        if (input) {
            gamescope_input_method_destroy(input);
        }
        if (manager) {
            gamescope_input_method_manager_destroy(manager);
        }
        if (seat) {
            wl_seat_destroy(seat);
        }
        if (registry) {
            wl_registry_destroy(registry);
        }
        if (display) {
            wl_display_disconnect(display);
        }
    }
    void synchronize() {
        completed = false;
        sync = wl_display_sync(display);
        static const wl_callback_listener listener{[](void* data, wl_callback*, std::uint32_t) {
            static_cast<State*>(data)->completed = true;
        }};
        wl_callback_add_listener(sync, &listener, this);
        deadline = clock() + 1;
    }
    static void global(void* data, wl_registry* registry, std::uint32_t name, const char* interface,
                       std::uint32_t) {
        auto& s = *static_cast<State*>(data);
        if (std::strcmp(interface, "wl_seat") == 0 && !s.seat) {
            s.seat = static_cast<wl_seat*>(wl_registry_bind(registry, name, &wl_seat_interface, 1));
        }
        if (std::strcmp(interface, "gamescope_input_method_manager") == 0 && !s.manager) {
            s.manager = static_cast<gamescope_input_method_manager*>(
                wl_registry_bind(registry, name, &gamescope_input_method_manager_interface, 1));
        }
    }
    static void removed(void*, wl_registry*, std::uint32_t) {}
    static void unavailable(void* data, gamescope_input_method*) {
        auto& s = *static_cast<State*>(data);
        s.available = false;
        s.phase = Phase::Dead;
    }
    static void done(void* data, gamescope_input_method*, std::uint32_t serial) {
        auto& s = *static_cast<State*>(data);
        if (s.phase != Phase::Dead) {
            s.serial = serial;
            s.available = true;
        }
    }
    void send_next() {
        const char* end = g_utf8_next_char(remaining.c_str());
        const std::string character(remaining.c_str(), end);
        remaining.erase(0, character.size());
        gamescope_input_method_set_string(input, character.c_str());
        gamescope_input_method_commit(input, serial);
        next_character = clock() + character_gap;
        synchronize();
        if (wl_display_flush(display) < 0 && errno != EAGAIN) {
            phase = Phase::Dead;
        }
    }
    bool dispatch() {
        // Prepare/read avoids a blocking dispatch if readiness changes between
        // poll and read. This connection has exactly one reader.
        while (wl_display_prepare_read(display) != 0) {
            if (wl_display_dispatch_pending(display) < 0) {
                return false;
            }
        }
        if (wl_display_flush(display) < 0 && errno != EAGAIN) {
            wl_display_cancel_read(display);
            return false;
        }
        pollfd fd{wl_display_get_fd(display), POLLIN, 0};
        if (poll(&fd, 1, 0) <= 0) {
            wl_display_cancel_read(display);
        } else if (wl_display_read_events(display) < 0) {
            return false;
        }
        return wl_display_dispatch_pending(display) >= 0 && !wl_display_get_error(display);
    }
};
GamescopeText::GamescopeText(const std::string& socket, Clock clock, std::uint32_t expected_pid)
    : state_(std::make_unique<State>()) {
    auto& s = *state_;
    s.clock = clock ? std::move(clock) : Clock([] {
        return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch())
            .count();
    });
    const int fd = connect_local_socket(socket);
    if (fd < 0) {
        throw std::runtime_error("Unicode text connection unavailable");
    }
    if (expected_pid) {
        ucred peer{};
        socklen_t size = sizeof(peer);
        if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) != 0 || size != sizeof(peer) ||
            peer.uid != getuid() || peer.pid <= 0 ||
            static_cast<std::uint32_t>(peer.pid) != expected_pid) {
            close(fd);
            throw std::runtime_error("Different Gamescope compositor");
        }
    }
    s.display = wl_display_connect_to_fd(fd);
    if (!s.display) {
        throw std::runtime_error("Unicode text connection unavailable");
    }
    s.registry = wl_display_get_registry(s.display);
    static const wl_registry_listener registry_listener{State::global, State::removed};
    wl_registry_add_listener(s.registry, &registry_listener, &s);
    s.synchronize();
    wl_display_flush(s.display);
}
GamescopeText::~GamescopeText() = default;
bool GamescopeText::ready() {
    auto& s = *state_;
    if (s.phase == State::Phase::Dead) {
        return false;
    }
    if (!s.dispatch()) {
        s.phase = State::Phase::Dead;
        return false;
    }
    if (s.completed) {
        wl_callback_destroy(s.sync);
        s.sync = nullptr;
        s.completed = false;
        // This sync is still the ordering barrier after cancel() clears
        // the submitted text. A subsequent commit cannot claim its reply.
        if (s.interrupted_ack) {
            *s.interrupted_ack = true;
            s.interrupted_ack.reset();
        }
        if (s.phase == State::Phase::Registry) {
            if (!s.manager || !s.seat) {
                s.phase = State::Phase::Dead;
                return false;
            }
            s.input = gamescope_input_method_manager_create_input_method(s.manager, s.seat);
            static const gamescope_input_method_listener input_listener{State::unavailable, State::done};
            gamescope_input_method_add_listener(s.input, &input_listener, &s);
            s.phase = State::Phase::Input;
            s.synchronize();
            wl_display_flush(s.display);
        } else if (s.phase == State::Phase::Input) {
            s.phase = s.available ? State::Phase::Ready : State::Phase::Dead;
        } else if (s.result == State::Result::Waiting) {
            // A focus change can cancel the queue after this sync but
            // before commit() collects the result. Report the entire batch.
            if (s.per_character) {
                ++s.acknowledged;
            } else {
                s.acknowledged = static_cast<std::size_t>(g_utf8_strlen(s.submitted.c_str(), -1));
            }
            if (!s.remaining.empty()) {
                s.between_characters = true;
            } else {
                s.result = State::Result::Success;
            }
        }
    }
    if (s.between_characters && s.clock() >= s.next_character) {
        s.between_characters = false;
        if (s.result == State::Result::Waiting && !s.remaining.empty()) {
            if (s.continuation_guard && !s.continuation_guard()) {
                // Keep the original request and its acknowledged prefix for
                // result collection. Only an explicit retry may send its rest.
                s.remaining.clear();
                s.result = State::Result::Failure;
            } else {
                s.send_next();
            }
        }
    }
    if (s.sync && s.clock() >= s.deadline) {
        if (s.phase != State::Phase::Ready) {
            s.phase = State::Phase::Dead;
        } else if (s.result == State::Result::Waiting) {
            // Delivery is unknown, not disconnected. Keep sync as a barrier to
            // further text/native downs until the late acknowledgement arrives.
            // Unsent characters are dropped rather than typed late.
            s.result = State::Result::Failure;
            s.remaining.clear();
            s.between_characters = false;
        }
    }
    return s.phase == State::Phase::Ready;
}
bool GamescopeText::failed() const {
    return state_->phase == State::Phase::Dead;
}
bool GamescopeText::pending() const {
    return state_->result != State::Result::None;
}
void GamescopeText::set_character_gap(double seconds) {
    state_->character_gap = seconds;
}
void GamescopeText::set_continuation_guard(std::function<bool()> guard) {
    state_->continuation_guard = std::move(guard);
}
std::size_t GamescopeText::acknowledged() const {
    return state_->acknowledged;
}
bool GamescopeText::per_character_delivery() const {
    return pending() && state_->per_character;
}
bool GamescopeText::in_flight() const {
    // A transport failure can leave a submitted character unacknowledged.
    // Startup syncs have no pending commit and never count as text.
    return state_->sync && (state_->phase == State::Phase::Ready || pending());
}
std::shared_ptr<const bool> GamescopeText::pending_ack() {
    if (!state_->sync || state_->result != State::Result::Waiting) {
        return {};
    }
    if (!state_->interrupted_ack) {
        state_->interrupted_ack = std::make_shared<bool>(false);
    }
    return state_->interrupted_ack;
}
bool GamescopeText::busy() const {
    return state_->phase == State::Phase::Ready && (state_->sync || pending());
}
void GamescopeText::cancel() {
    state_->result = State::Result::None;
    state_->submitted.clear();
    state_->submitted_deletions = 0;
    state_->remaining.clear();
    state_->between_characters = false;
}
void GamescopeText::finish() {
    auto& s = *state_;
    s.remaining.clear();
    s.between_characters = false;
    if (s.result == State::Result::Waiting && !s.sync) {
        s.result = State::Result::Success;
    }
}
bool GamescopeText::commit(const std::string& text, std::size_t delete_before, bool per_character) {
    auto& s = *state_;
    if (!ready()) {
        return false;
    }
    if (pending()) {
        if (text != s.submitted || delete_before != s.submitted_deletions ||
            s.result == State::Result::Waiting) {
            return false;
        }
        const bool ok = s.result == State::Result::Success;
        cancel();
        return ok;
    }
    if (busy() || text.empty() || text.find('\0') != std::string::npos ||
        !g_utf8_validate(text.c_str(), static_cast<gssize>(text.size()), nullptr) ||
        g_utf8_strlen(text.c_str(), -1) > 32 || delete_before > 64) {
        return false;
    }
    if (s.continuation_guard && !s.continuation_guard()) {
        return false;
    }
    // Each action is its own double-buffered commit; one sync covers them all.
    for (std::size_t i = 0; i < delete_before; ++i) {
        gamescope_input_method_set_action(s.input, GAMESCOPE_INPUT_METHOD_ACTION_DELETE_LEFT);
        gamescope_input_method_commit(s.input, s.serial);
    }
    if (per_character) {
        // A multi-character string always switches Gamescope to a temporary
        // keymap, and resets it 100 ms later; a busy X client can apply either
        // change late and read keys with the wrong keymap ("word235"). Keys
        // pressed back to back can also be reordered by an asynchronous X input
        // method (IBus through XIM). So each character is its own commit, sent
        // after the previous one is acknowledged and a short gap, starting with
        // the first here.
        s.remaining = text;
        const char* end = g_utf8_next_char(text.c_str());
        const std::string character(text.c_str(), end);
        s.remaining.erase(0, character.size());
        gamescope_input_method_set_string(s.input, character.c_str());
        gamescope_input_method_commit(s.input, s.serial);
        s.next_character = s.clock() + s.character_gap;
    } else {
        // Gamescope's temporary Unicode keymap holds at most 32 characters.
        gamescope_input_method_set_string(s.input, text.c_str());
        gamescope_input_method_commit(s.input, s.serial);
    }
    s.submitted = text;
    s.per_character = per_character;
    s.submitted_deletions = delete_before;
    s.acknowledged = 0;
    s.result = State::Result::Waiting;
    s.synchronize();
    if (wl_display_flush(s.display) < 0 && errno != EAGAIN) {
        s.phase = State::Phase::Dead;
    }
    return false;
}
} // namespace framekeyboard

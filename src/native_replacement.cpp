#include "framekeyboard/native_replacement.hpp"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <glib.h>
#include <iostream>
#include <json-c/json.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <spawn.h>
#include <string_view>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>

extern char** environ;
namespace framekeyboard {
namespace {
// stream_key_on_the_way (input.hpp) counts the library's longer kSameKeyOnTheWayMs for every key-down,
// so a text's wait never falls short of the library's.
// The key-downs the stream library types for a text's ASCII: one a character, two with Shift.
double stream_typed_downs(const std::string& text) {
    static const std::string shifted = "~!@#$%^&*()_+{}|:\"<>?";
    double downs = 0;
    for (const unsigned char c : text) {
        if ((c >= ' ' && c <= '~') || c == '\n' || c == '\r' || c == '\b' || c == '\t') {
            downs +=
                1 + ((c >= 'A' && c <= 'Z') || shifted.find(static_cast<char>(c)) != std::string::npos);
        }
    }
    return downs;
}
// The key the stream library types an ASCII character with on a US layout (ascii_key in
// stream/openvr_passthrough.c), as its Linux key code, and whether with Shift; 0 for a character it
// doesn't type as a key.
int stream_typed_key(unsigned char c, bool& shift) {
    static const std::string plain = "-=[]\\;'`,./", shifted = "_+{}|:\"~<>?";
    static const char* const names[] = {"Minus",     "Equal",     "BracketLeft", "BracketRight",
                                        "Backslash", "Semicolon", "Quote",       "Backquote",
                                        "Comma",     "Period",    "Slash"};
    static const std::string digits_shifted = "!@#$%^&*()";
    shift = false;
    if (c >= 'a' && c <= 'z') {
        return key_code(std::string("Key") + static_cast<char>(c - 'a' + 'A'));
    }
    if (c >= 'A' && c <= 'Z') {
        shift = true;
        return key_code(std::string("Key") + static_cast<char>(c));
    }
    if (c >= '0' && c <= '9') {
        return key_code(std::string("Digit") + static_cast<char>(c));
    }
    if (const auto at = digits_shifted.find(static_cast<char>(c)); at != std::string::npos) {
        shift = true;
        return key_code("Digit" + std::to_string((at + 1) % 10));
    }
    if (const auto at = plain.find(static_cast<char>(c)); at != std::string::npos) {
        return key_code(names[at]);
    }
    if (const auto at = shifted.find(static_cast<char>(c)); at != std::string::npos) {
        shift = true;
        return key_code(names[at]);
    }
    switch (c) {
    case ' ':
        return KEY_SPACE;
    case '\n':
    case '\r':
        return KEY_ENTER;
    case '\b':
        return KEY_BACKSPACE;
    case '\t':
        return KEY_TAB;
    default:
        return 0;
    }
}
using Json = std::unique_ptr<json_object, decltype(&json_object_put)>;
std::string encoded(const std::string& text) {
    Json value(json_object_new_string_len(text.data(), static_cast<int>(text.size())), json_object_put);
    return json_object_to_json_string_ext(value.get(), JSON_C_TO_STRING_PLAIN);
}
std::string named_key(int code) {
    switch (code) {
    case KEY_BACKSPACE:
        return "Backspace";
    case KEY_ENTER:
    case KEY_KPENTER:
        return "Enter";
    case KEY_TAB:
        return "Tab";
    case KEY_LEFT:
        return "ArrowLeft";
    case KEY_RIGHT:
        return "ArrowRight";
    case KEY_UP:
        return "ArrowUp";
    case KEY_DOWN:
        return "ArrowDown";
    case KEY_ESC:
        return "VKClose";
    default:
        return {};
    }
}
const char* session_code(const char* code) {
    if (code) {
        for (const auto* allowed :
             {"begin", "acknowledged", "release-dismissed", "release-fallback", "competing-owner",
              "target-changed", "target-cleared", "lease-expired", "request-timeout", "steam-closed",
              "restore-complete", "restore-failed", "owner-changed", "owner-hidden", "button-toggle",
              "button-summon", "update-native-close", "status-store", "status-notification",
              "status-order-bridge-first", "status-order-steam-first",
              // Status diagnostics: a field's unexpected type, a field differing
              // from the store (on a close), an argument count other than six.
              "status-shape-open-undefined", "status-shape-open-null", "status-shape-open-number",
              "status-shape-open-string", "status-shape-open-other", "status-shape-flags-undefined",
              "status-shape-flags-null", "status-shape-flags-boolean", "status-shape-flags-number",
              "status-shape-flags-string", "status-shape-flags-other", "status-shape-dispatch-undefined",
              "status-shape-dispatch-null", "status-shape-dispatch-number",
              "status-shape-dispatch-string", "status-shape-dispatch-other",
              "status-shape-key-undefined", "status-shape-key-null", "status-shape-key-boolean",
              "status-shape-key-number", "status-shape-key-other", "status-differs-open",
              "status-differs-open-closed", "status-differs-flags", "status-differs-flags-closed",
              "status-differs-dispatch", "status-differs-dispatch-closed", "status-differs-key",
              "status-differs-key-closed", "status-arguments-0", "status-arguments-1",
              "status-arguments-2", "status-arguments-3", "status-arguments-4", "status-arguments-5",
              "status-arguments-more"}) {
            if (std::string_view(code) == allowed) {
                return allowed;
            }
        }
    }
    return nullptr;
}
} // namespace
void NativeReplacement::wait_until(std::chrono::steady_clock::time_point deadline,
                                   const std::function<bool(int)>& desktop_wait) {
    const auto previous = state_;
    while (std::chrono::steady_clock::now() < deadline) {
        if (fd_ < 0 && !desktop_wait) {
            std::this_thread::sleep_until(deadline);
            return;
        }
        const auto remaining =
            std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (remaining.count() <= 0) {
            return;
        }
        pollfd endpoint{fd_, POLLIN, 0};
        const int timeout = static_cast<int>(remaining.count());
        const int pending = ::poll(&endpoint, 1, desktop_wait ? 0 : timeout);
        if (desktop_wait && !pending) {
            // SDL pumps events on the owning thread. Bound only the gap
            // between guard checks, not the hidden overlay's frame rate.
            if (desktop_wait(std::min(30, timeout))) {
                return;
            }
            continue;
        }
        if (pending <= 0) {
            return;
        }
        const auto now =
            std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        poll(now);
        if (fd_ < 0 || state_.request != previous.request || state_.open != previous.open ||
            state_.eligible != previous.eligible || state_.active != previous.active ||
            state_.available != previous.available || state_.local != previous.local ||
            state_.steam != previous.steam || state_.stream != previous.stream) {
            return;
        }
        // Ordinary idle replies may arrive faster than hidden frames. Drain
        // them without starting another frame or extending the sleep deadline.
    }
}
NativeReplacement::~NativeReplacement() {
    stop();
    // Waits are permitted during shutdown, never during a VR frame.
    for (int i = 0; child_ > 0 && i < 100; ++i) {
        if (waitpid(child_, nullptr, WNOHANG) != 0) {
            child_ = -1;
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    if (child_ > 0) {
        kill(child_, SIGKILL);
        waitpid(child_, nullptr, 0);
    }
    if (watchdog_read_ >= 0) {
        close(watchdog_read_);
    }
    if (watchdog_write_ >= 0) {
        close(watchdog_write_);
    }
}
bool NativeReplacement::prepare_watchdog() {
    if (watchdog_read_ >= 0) {
        return true;
    }
    int descriptors[2];
    if (pipe2(descriptors, O_CLOEXEC | O_NONBLOCK) != 0) {
        return false;
    }
    watchdog_read_ = descriptors[0];
    watchdog_write_ = descriptors[1];
    return true;
}
void NativeReplacement::watchdog_tick(double now, double slow_work_deadline) const {
    if (watchdog_write_ >= 0) {
        // One fixed-size write is atomic and never waits for the helper. This
        // proves watchdog progress, not render/input readiness for takeover.
        const double health[] = {now, slow_work_deadline, runtime_until_.load()};
        const auto ignored = write(watchdog_write_, health, sizeof(health));
        (void)ignored;
    }
}
void NativeReplacement::begin_runtime_wait(double now) {
    if (runtime_depth_++ == 0) {
        if (runtime_frame_deadline_ == 0) {
            runtime_frame_deadline_ = now + 30;
        }
        runtime_until_.store(runtime_frame_deadline_);
    }
}
void NativeReplacement::end_runtime_wait(double now) {
    if (--runtime_depth_ == 0) {
        runtime_until_.store(std::min(runtime_frame_deadline_, now + 3));
    }
}
void NativeReplacement::frame_completed() {
    runtime_frame_deadline_ = 0;
    runtime_until_.store(0);
}
bool NativeReplacement::packet(const std::string& data) {
    if (fd_ < 0 || data.size() > 32768) {
        return false;
    }
    return ::send(fd_, data.data(), data.size(), MSG_NOSIGNAL | MSG_DONTWAIT) ==
           static_cast<ssize_t>(data.size());
}
UiText NativeReplacement::unavailable_reason() const {
    switch (failure_) {
    case Failure::DebuggerUnavailable:
        return ui("replacement.debugger-unavailable");
    case Failure::DebuggerBlocked:
        return ui("replacement.debugger-blocked");
    case Failure::SteamIncompatible:
        return ui("replacement.steam-incompatible");
    case Failure::InstallTimeout:
        return ui("replacement.install-timeout");
    case Failure::ReplyTimeout:
        return ui("replacement.reply-timeout");
    case Failure::ReplacementBusy:
        return ui("replacement.busy");
    case Failure::HelperUnavailable:
        return ui("replacement.helper-unavailable");
    case Failure::ConnectionLost:
        return ui("replacement.connection-lost");
    case Failure::None:
        return {};
    }
    return {};
}
const char* NativeReplacement::failure_code() const {
    switch (failure_) {
    case Failure::DebuggerUnavailable:
        return "debugger-unavailable";
    case Failure::DebuggerBlocked:
        return "debugger-blocked";
    case Failure::SteamIncompatible:
        return "steam-incompatible";
    case Failure::InstallTimeout:
        return "install-timeout";
    case Failure::ReplyTimeout:
        return "reply-timeout";
    case Failure::ReplacementBusy:
        return "replacement-busy";
    case Failure::ConnectionLost:
        return "connection-lost";
    default:
        return "helper-unavailable";
    }
}
void NativeReplacement::diagnostic(const char* code, double now, std::uint64_t request, int retry) {
    if (now < log_window_ || now - log_window_ >= 1) {
        log_window_ = now;
        log_lines_ = 0;
    }
    if (log_lines_ >= 8) {
        return;
    }
    ++log_lines_;
    // Callers pass only literal allowlisted codes and numeric metadata. Never
    // forward helper stderr, packet text, field data or arbitrary exceptions.
    std::cout << "[native-replacement] " << code;
    if (request) {
        std::cout << " request=" << request;
    }
    if (retry) {
        std::cout << " retry=" << retry << 's';
    }
    std::cout << std::endl;
}
void NativeReplacement::retry_now(double now) {
    retry_delay_ = 5;
    next_start_ = now;
}
void NativeReplacement::schedule_retry(double now) {
    const bool persistent =
        !state_.available &&
        (failure_ == Failure::DebuggerUnavailable || failure_ == Failure::DebuggerBlocked ||
         failure_ == Failure::SteamIncompatible || failure_ == Failure::InstallTimeout ||
         failure_ == Failure::HelperUnavailable);
    next_start_ = now + (persistent ? retry_delay_ : 5);
    const auto delay = next_start_ - now;
    if (failure_ != logged_failure_ || delay != logged_retry_ || now - last_failure_log_ >= 60 ||
        now < last_failure_log_) {
        diagnostic(failure_code(), now, 0, static_cast<int>(delay));
        logged_failure_ = failure_;
        logged_retry_ = delay;
        last_failure_log_ = now;
    }
    retry_delay_ = persistent ? std::min(60.0, retry_delay_ * 2) : 5;
}
bool NativeReplacement::start(double now) {
    next_start_ = now + 5;
    const auto previous_failure = failure_;
    failure_ = Failure::HelperUnavailable;
    if (connect_) {
        fd_ = connect_();
        if (fd_ < 0) {
            return false;
        }
        failure_ = previous_failure;
        last_reply_ = now;
        install_until_ = now + 3;
        event_sequence_ = 0;
        diagnostic("helper-start", now);
        return true;
    }
    if (watchdog_read_ < 0) {
        return false;
    }
    auto directory = fs::canonical("/proc/self/exe").parent_path();
    auto helper = directory.parent_path() / "share/framekeyboard/bridge/native_bridge.py";
    if (!fs::is_regular_file(helper)) {
        helper = directory / "bridge/native_bridge.py";
    }
    if (!fs::is_regular_file(helper)) {
        return false;
    }
    int pair[2]{};
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair) < 0) {
        return false;
    }
    // Preserve the health descriptor before spawn actions can overwrite fd 3/4.
    const int health = fcntl(watchdog_read_, F_DUPFD_CLOEXEC, 5);
    if (health < 0) {
        close(pair[0]);
        close(pair[1]);
        return false;
    }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addclose(&actions, pair[0]);
    posix_spawn_file_actions_adddup2(&actions, pair[1], 3);
    if (pair[1] != 3) {
        posix_spawn_file_actions_addclose(&actions, pair[1]);
    }
    posix_spawn_file_actions_adddup2(&actions, health, 4);
    posix_spawn_file_actions_addclosefrom_np(&actions, 5);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    std::string path = helper.string();
    char python[] = "python3", isolated[] = "-I", fd_option[] = "--fd", fd_number[] = "3";
    char health_option[] = "--health-fd", health_number[] = "4", adopt_option[] = "--adopt-open";
    char* arguments[] = {
        python,    isolated,      path.data(),   fd_option,
        fd_number, health_option, health_number, now < adopt_until_ ? adopt_option : nullptr,
        nullptr};
    const int error = posix_spawnp(&child_, python, &actions, nullptr, arguments, environ);
    posix_spawn_file_actions_destroy(&actions);
    close(pair[1]);
    close(health);
    if (error) {
        close(pair[0]);
        child_ = -1;
        return false;
    }
    fd_ = pair[0];
    failure_ = previous_failure;
    last_reply_ = now;
    install_until_ = now + 3;
    event_sequence_ = 0;
    diagnostic("helper-start", now);
    return true;
}
void NativeReplacement::shutdown_for_update() {
    // Steam reopens its keyboard for the retained request; the update successor
    // adopts it within its handoff window, so the panel returns by itself.
    stop(true);
}
void NativeReplacement::stop(bool restore_native) {
    packet(restore_native ? "{\"op\":\"stop\"}" : "{\"op\":\"stop\",\"restore\":false}");
    if (fd_ >= 0) {
        close(std::exchange(fd_, -1));
    }
    state_ = {};
    install_until_ = 0;
    if (remote_) {
        reset_ = true;
    }
    // Do not change the route until App has released through its old sink.
}
void NativeReplacement::poll(double now) {
    now_ = now;
    const bool child_exited = child_ > 0 && waitpid(child_, nullptr, WNOHANG) != 0;
    if (child_exited) {
        child_ = -1;
    }
    if (fd_ < 0) {
        return;
    }
    // Startup includes connection/guard setup and a bounded two-second install.
    // Neither queued frames nor a state sent after this deadline can extend it,
    // but a state sent in time counts even when a slow frame reads it late, so
    // what is queued is read first. The helper stamps its first state with its
    // send time on this same monotonic clock.
    for (int count = 0; count < 64; ++count) {
        char buffer[32769];
        const auto size = recv(fd_, buffer, sizeof(buffer), MSG_DONTWAIT);
        if (size < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        }
        if (size <= 0 || size > 32768) {
            failure_ = Failure::ConnectionLost;
            schedule_retry(now);
            stop();
            break;
        }
        Json value(json_tokener_parse(std::string(buffer, static_cast<std::size_t>(size)).c_str()),
                   json_object_put);
        if (!value || json_object_get_type(value.get()) != json_type_object) {
            failure_ = Failure::HelperUnavailable;
            schedule_retry(now);
            stop();
            break;
        }
        auto field = [&](const char* name) { return json_object_object_get(value.get(), name); };
        const auto* operation = json_object_get_string(field("op"));
        if (!operation) {
            failure_ = Failure::HelperUnavailable;
            schedule_retry(now);
            stop();
            break;
        }
        const std::string op(operation);
        if (op == "state" && json_object_get_int(field("version")) == 1) {
            if (install_until_ > 0) {
                auto* at = field("at");
                const auto type = at ? json_object_get_type(at) : json_type_null;
                const double sent =
                    type == json_type_double || type == json_type_int ? json_object_get_double(at) : now;
                if (sent >= install_until_) {
                    failure_ = Failure::InstallTimeout;
                    schedule_retry(now);
                    stop();
                    break;
                }
            }
            if (!state_.available) {
                diagnostic("available", now);
                adopt_until_ = 0; // The handoff is installed; later restarts never adopt.
            }
            state_ = {json_object_get_uint64(field("request")),
                      json_object_get_boolean(field("open")) != 0,
                      json_object_get_boolean(field("eligible")) != 0,
                      json_object_get_boolean(field("active")) != 0,
                      true,
                      json_object_get_boolean(field("local")) != 0,
                      json_object_get_boolean(field("multiline")) != 0,
                      json_object_get_boolean(field("steam")) != 0,
                      json_object_get_boolean(field("stream")) != 0};
            if (auto* pid = field("streamPid");
                json_object_is_type(pid, json_type_int) && json_object_get_int(pid) > 0) {
                state_.stream_pid = static_cast<unsigned>(json_object_get_int(pid));
            }
            // Another streaming client, or none: the library's queue went with the last one, so
            // nothing sent before is still on its way (R433). A panel reopened in the same stream
            // keeps its client, and the estimates. A helper without the number sends none.
            const auto* client = field("streamClient");
            const std::uint64_t stream_client = client && json_object_get_type(client) == json_type_int
                                                    ? json_object_get_uint64(client)
                                                    : 0;
            if (stream_client != stream_client_) {
                stream_client_ = stream_client;
                stream_keys_through_ = stream_paced_through_ = 0;
                stream_last_down_ = -1;
            }
            last_reply_ = now;
            install_until_ = 0;
            failure_ = Failure::None;
            logged_failure_ = Failure::None;
            retry_delay_ = 5;
            next_start_ = now + 5;
            const auto* events = field("events");
            if (events && json_object_get_type(events) == json_type_array) {
                for (std::size_t i = 0; i < std::min<std::size_t>(32, json_object_array_length(events));
                     ++i) {
                    auto* event = json_object_array_get_idx(events, i);
                    if (!event || json_object_get_type(event) != json_type_object) {
                        continue;
                    }
                    auto* id = json_object_object_get(event, "id");
                    if (!id || json_object_get_type(id) != json_type_int ||
                        json_object_get_int64(id) <= 0 ||
                        json_object_get_uint64(id) <= event_sequence_) {
                        continue;
                    }
                    // The bridge numbers events consecutively but keeps only its
                    // latest 32. A gap means some rotated out unread, such as a
                    // button press while this end stalled; record that it happened.
                    const auto sequence = json_object_get_uint64(id);
                    if (event_sequence_ && sequence > event_sequence_ + 1) {
                        diagnostic("events-lost", now);
                    }
                    event_sequence_ = sequence;
                    auto* request = json_object_object_get(event, "request");
                    const auto* code =
                        session_code(json_object_get_string(json_object_object_get(event, "code")));
                    if (!code || !request || json_object_get_type(request) != json_type_int ||
                        json_object_get_int64(request) <= 0) {
                        continue;
                    }
                    // Status codes describe the bridge's Steam interface, not a request.
                    const bool status = std::string_view(code).starts_with("status-");
                    diagnostic(code, now, status ? 0 : json_object_get_uint64(request));
                    if (std::string_view(code) == "button-toggle") {
                        button_.toggle = json_object_get_uint64(request);
                    } else if (std::string_view(code) == "button-summon") {
                        button_.summon = json_object_get_uint64(request);
                    }
                }
            }
        } else if (op == "unavailable") {
            // Map only known codes. Never display arbitrary helper/exception text.
            const char* code = json_object_get_string(field("reason"));
            const std::string reason = code ? code : "";
            if (reason == "debugger-unavailable") {
                failure_ = Failure::DebuggerUnavailable;
            } else if (reason == "debugger-blocked") {
                failure_ = Failure::DebuggerBlocked;
            } else if (reason == "steam-incompatible") {
                failure_ = Failure::SteamIncompatible;
            } else if (reason == "install-timeout") {
                failure_ = Failure::InstallTimeout;
            } else if (reason == "reply-timeout") {
                failure_ = Failure::ReplyTimeout;
            } else if (reason == "replacement-busy") {
                failure_ = Failure::ReplacementBusy;
            } else if (reason == "connection-lost") {
                failure_ = Failure::ConnectionLost;
            } else {
                failure_ = Failure::HelperUnavailable;
            }
            schedule_retry(now);
            stop();
            break;
        } else if (op == "text-result") {
            if (pending_id_ && json_object_get_uint64(field("id")) == pending_id_) {
                pending_result_ = json_object_get_boolean(field("ok")) != 0;
            }
        } else if (op == "key-result") {
            const auto id = json_object_get_uint64(field("id"));
            if (native_id_ && id == native_id_) {
                native_result_ = json_object_get_boolean(field("ok")) != 0;
                if (!*native_result_) {
                    diagnostic("key-rejected", now, state_.request);
                }
                force_fallback_ |= !*native_result_;
            }
            const auto key = std::find_if(remote_keys_.begin(), remote_keys_.end(),
                                          [id](const auto& held) { return held.second.id == id; });
            if (key != remote_keys_.end()) {
                key->second.pending = false;
                if (!json_object_get_boolean(field("ok"))) {
                    force_fallback_ = reset_ = true;
                }
            }
        } else {
            failure_ = Failure::HelperUnavailable;
            schedule_retry(now);
            stop();
            break;
        }
    }
    if (fd_ >= 0 && install_until_ > 0 && now >= install_until_) {
        failure_ = Failure::InstallTimeout; // No state was sent in time.
        schedule_retry(now);
        stop();
    }
    if (fd_ >= 0 && (child_exited || (install_until_ == 0 && now - last_reply_ > .8))) {
        failure_ = Failure::ConnectionLost;
        schedule_retry(now);
        stop();
    }
    // The helper waits up to 0.8 s for Steam to confirm a delivery, through
    // a half-second UI stall; its answer then needs a moment to arrive. A
    // stream's text waits until it is typed (pending_limit_).
    if (pending_id_ && !pending_result_ && now - pending_since_ > pending_limit_ &&
        !pending_text_confirmed()) {
        diagnostic("text-timeout", now, state_.request);
        pending_result_ = false;
        if (companion_text_) {
            companion_.cancel();
        } else {
            force_fallback_ = true;
        }
    }
    if (native_id_ && !native_result_ && now - native_since_ > 1.0) {
        diagnostic("key-timeout", now, state_.request);
        native_result_ = false;
        force_fallback_ = true;
    }
}
void NativeReplacement::update(bool enabled, bool ready, std::uint64_t acknowledgement, bool fallback,
                               double now, bool watch_main_loop, bool standby, bool shown) {
    if (enabled != enabled_) {
        enabled_ = enabled;
        retry_now(now);
    }
    if (!enabled) {
        stop();
        failure_ = Failure::None;
        return;
    }
    if (fd_ < 0 && child_ < 0 && now >= next_start_) {
        if (!start(now)) {
            schedule_retry(now);
        }
    }
    const bool use_fallback = fallback || std::exchange(force_fallback_, false);
    const auto frame =
        "{\"op\":\"frame\",\"sent\":" + std::to_string(now) +
        ",\"progress\":" + std::to_string(++progress_) + ",\"ready\":" + (ready ? "true" : "false") +
        ",\"ack\":" + std::to_string(acknowledgement) +
        ",\"watch\":" + (watch_main_loop ? "true" : "false") +
        ",\"standby\":" + (standby ? "true" : "false") + ",\"shown\":" + (shown ? "true" : "false") +
        ",\"stream\":" + (streaming_support_ ? "true" : "false") +
        (desktop_keep_ ? ",\"desktopKeep\":true" : "") + (desktop_stay_ ? ",\"desktopStay\":true" : "") +
        ",\"fallbackRequest\":" + std::to_string(state_.request) +
        ",\"fallback\":" + (use_fallback ? "true}" : "false}");
    // Dropped heartbeats never extend a lease. A dropped explicit fallback closes
    // IPC; with no helper connected there is nothing to close or to report.
    if (fd_ >= 0 && !packet(frame) && use_fallback) {
        failure_ = Failure::ConnectionLost;
        schedule_retry(now);
        stop();
    }
}
bool NativeReplacement::take_input_reset() {
    const bool local_reset = local_.take_input_reset();
    const bool reset = std::exchange(reset_, false);
    return local_reset || reset;
}
void NativeReplacement::dismiss_request() {
    if (state_.open &&
        !packet("{\"op\":\"dismiss\",\"request\":" + std::to_string(state_.request) + "}")) {
        force_fallback_ = true;
    }
}
bool NativeReplacement::take_unsupported_control() {
    return std::exchange(unsupported_control_, false);
}
NativeReplacement::ButtonPress NativeReplacement::take_button_press() {
    return std::exchange(button_, {});
}
void NativeReplacement::pace_stream_down(int code) {
    // As key_pushed_at in the library: the same key again waits for the one before only while that
    // can still be on its way; a burst starts after the relay to the library.
    const bool queued = stream_paced_through_ > now_;
    stream_paced_through_ =
        (queued ? stream_paced_through_ : now_ + stream_relay_slack) +
        (queued && code == stream_last_down_ ? stream_key_on_the_way : stream_other_key_on_the_way);
    stream_last_down_ = code;
}
void NativeReplacement::pace_stream_text(const std::string& text) {
    for (std::size_t i = 0; i < text.size();) {
        const auto c = static_cast<unsigned char>(text[i]);
        if (c < 0x80) {
            bool shift = false;
            if (const int key = stream_typed_key(c, shift)) {
                if (shift) {
                    pace_stream_down(KEY_LEFTSHIFT);
                }
                pace_stream_down(key);
            }
            ++i;
            continue;
        }
        // A run of other characters is one text, which waits until the keys before it are through
        // and the library's default text-after-key more; the next key then starts afresh. With the
        // library's developer switches (a longer text-after-key, or unicode-keys typing each
        // character as key presses) it takes longer than this.
        while (i < text.size() && static_cast<unsigned char>(text[i]) >= 0x80) {
            ++i;
        }
        stream_paced_through_ =
            std::max(stream_paced_through_, now_ + stream_relay_slack) + stream_text_after_keys;
        stream_last_down_ = -1;
    }
}
void NativeReplacement::companion(CompanionLink* link, double now) {
    companion_.update(link, stream_session_target() ? state_.request : 0, now);
    if (companion_.take_reset()) {
        // The host releases its own holds on a target/session change.
        // Never forward a late release or queued text to another target.
        companion_keys_.clear();
        reset_ = true;
    }
    if (companion_text_ && !pending_result_) {
        if (auto reply = companion_.result(pending_id_)) {
            pending_result_ = *reply;
        } else if (!companion_.ready()) {
            pending_result_ = false;
        }
    }
}
bool NativeReplacement::stream_key(std::uint64_t request, int code, int value) {
    if (value != 0) {
        // A press or a repeat's fresh press: on the way to the PC a while (R369).
        stream_keys_through_ =
            (stream_keys_through_ > now_ ? stream_keys_through_ : now_) + stream_key_on_the_way;
        pace_stream_down(code);
    }
    return packet("{\"op\":\"stream-key\",\"request\":" + std::to_string(request) +
                  ",\"code\":" + std::to_string(code) + ",\"value\":" + std::to_string(value) + "}");
}
bool NativeReplacement::paragraph_shift(int code) const {
    return remote_ && state_.active && state_.multiline &&
           (code == KEY_LEFTSHIFT || code == KEY_RIGHTSHIFT);
}
void NativeReplacement::send(int code, int value) {
    const auto held = remote_keys_.find(code);
    if (value == 0 && held != remote_keys_.end()) {
        const auto release = "{\"op\":\"key-up\",\"request\":" + std::to_string(held->second.request) +
                             ",\"id\":" + std::to_string(held->second.id) + "}";
        remote_keys_.erase(held);
        // With no helper the release has nowhere to go and nothing can repeat
        // the key, so the failure that ended the helper stays the reason.
        if (fd_ >= 0 && !packet(release)) {
            // A lost release must not leave queued repeats in a live helper.
            force_fallback_ = reset_ = true;
            failure_ = Failure::ConnectionLost;
            schedule_retry(now_);
            stop();
        }
        return;
    }
    if (value == 2 && held != remote_keys_.end()) {
        auto& key = held->second;
        if (remote_ && state_.active && state_.request == key.request &&
            (modifiers_.empty() || key.text == "ShiftEnter") && !key.pending) {
            if (packet("{\"op\":\"key\",\"request\":" + std::to_string(key.request) + ",\"id\":" +
                       std::to_string(key.id) + ",\"value\":2,\"text\":" + encoded(key.text) + "}")) {
                key.pending = true;
            } else {
                force_fallback_ = reset_ = true;
            }
        }
        return;
    }
    if (value == 2 && local_keys_.contains(code)) {
        if (!remote_) {
            local_.send(code, value);
        }
        return;
    }
    if (value == 0 && local_keys_.erase(code)) {
        modifiers_.erase(code);
        local_.send(code, value);
        return;
    }
    if (companion_keys_.contains(code)) {
        if (value == 0) {
            companion_keys_.erase(code);
            companion_.key(code, 0);
        }
        return;
    }
    // A streamed game takes real key presses, so every key and shortcut works there, unlike in a
    // Steam field. A key goes up through the session it went down in, whatever is routed by then.
    if (const auto pressed = stream_keys_.find(code); pressed != stream_keys_.end()) {
        const auto request = pressed->second;
        if (value == 0) {
            stream_keys_.erase(pressed);
            if (fd_ >= 0 && !stream_key(request, code, 0)) {
                force_fallback_ = reset_ = true;
            }
        } else if (value == 2 && remote_ && state_.stream && state_.active &&
                   state_.request == request) {
            stream_key(request, code, 2);
        }
        return;
    }
    if (remote_ && state_.stream) {
        if (state_.active && stream_keys_.empty() && companion_.ready()) {
            if (value == 1 && companion_.key(code, 1)) {
                companion_keys_.insert(code);
            }
            return;
        }
        if (value == 1 && state_.active && stream_key(state_.request, code, 1)) {
            stream_keys_.emplace(code, state_.request);
        }
        return;
    }
    if (is_modifier(code)) {
        if (value == 0) {
            modifiers_.erase(code);
        } else if (value == 1) {
            modifiers_.insert(code);
        }
    }
    if (value == 1 && paragraph_shift(code)) {
        return; // Sends nothing; only a following Enter uses it.
    }
    auto key = named_key(code);
    if (!modifiers_.empty()) {
        // Any other modified control stays unsupported in Steam fields.
        const bool shifted = std::all_of(modifiers_.begin(), modifiers_.end(),
                                         [this](int held) { return paragraph_shift(held); });
        key = key == "Enter" && shifted ? "ShiftEnter" : "";
    }
    if (remote_ && !key.empty()) {
        if (value != 1 || held != remote_keys_.end()) {
            return;
        }
        const auto id = ++sequence_;
        if (!state_.active ||
            !packet("{\"op\":\"key\",\"request\":" + std::to_string(state_.request) +
                    ",\"id\":" + std::to_string(id) + ",\"value\":1,\"text\":" + encoded(key) + "}")) {
            force_fallback_ = reset_ = true;
            return;
        }
        remote_keys_.emplace(code, RemoteKey{id, state_.request, true, key});
        return;
    }
    if (remote_) {
        // A retained Steam field is not the compositor's focused application.
        // Unsupported physical controls must never escape through local input.
        if (value == 1) {
            unsupported_control_ = true;
        }
        return;
    }
    if (value == 1) {
        local_keys_.insert(code);
    }
    local_.send(code, value);
}
Delivery NativeReplacement::deliver_key(int code, int value) {
    if (value == 0) {
        send(code, value);
        return Delivery::Success;
    }
    if (!remote_) {
        send(code, value); // Retain route ownership for a later release during handoff.
        return Delivery::Success;
    }
    if (state_.stream) {
        // The streaming client gives no answer per key, so a key that went out counts as delivered,
        // as on the local route. Reporting it as failed would discard the rest of a shortcut.
        send(code, value);
        return value != 1 || stream_keys_.contains(code) || companion_keys_.contains(code)
                   ? Delivery::Success
                   : Delivery::Failure;
    }
    if (native_id_) {
        if (native_code_ != code || native_value_ != value) {
            return Delivery::Failure;
        }
        if (!native_result_) {
            return Delivery::Waiting;
        }
        const bool ok = *native_result_;
        native_id_ = 0;
        native_result_.reset();
        return ok ? Delivery::Success : Delivery::Failure;
    }
    send(code, value);
    if (value == 1 && paragraph_shift(code)) {
        return Delivery::Success;
    }
    const auto held = remote_keys_.find(code);
    if (held == remote_keys_.end()) {
        return Delivery::Failure;
    }
    native_id_ = held->second.id;
    native_code_ = code;
    native_value_ = value;
    native_since_ = now_;
    return Delivery::Waiting;
}
Delivery NativeReplacement::deliver_shortcut(const std::vector<int>& codes,
                                             std::optional<std::uint64_t> layout) {
    if (!chord_id_) {
        const auto id = ++sequence_;
        if (!acknowledges_shortcuts() || !companion_.chord(id, codes, layout)) {
            return Delivery::Failure;
        }
        chord_id_ = id;
        chord_deadline_ = now_ + 1.5;
        return Delivery::Waiting;
    }
    if (const auto result = companion_.result(chord_id_)) {
        chord_id_ = 0;
        return *result ? Delivery::Success : Delivery::Failure;
    }
    if (!acknowledges_shortcuts() || now_ >= chord_deadline_) {
        companion_.cancel();
        chord_id_ = 0;
        return Delivery::Failure;
    }
    return Delivery::Waiting;
}
void NativeReplacement::cancel_delivery() {
    native_id_ = 0;
    native_result_.reset();
    if (companion_text_ || chord_id_) {
        companion_.cancel();
    }
    chord_id_ = 0;
    companion_text_ = false;
    pending_id_ = 0;
    pending_result_.reset();
    pending_text_.clear();
    local_.cancel_delivery();
}
std::size_t NativeReplacement::delivered_characters() const {
    // The sync worker can deliver a receipt and disconnect in one App
    // tick. Interruption needs that prefix before the next companion poll.
    if (pending_id_) {
        return pending_text_confirmed()
                   ? static_cast<std::size_t>(g_utf8_strlen(pending_text_.c_str(), -1))
                   : 0;
    }
    return remote_ ? 0 : local_.delivered_characters();
}
bool NativeReplacement::commit_text(const std::string& text) {
    if (pending_id_) {
        if (text != pending_text_ || !pending_result_.has_value()) {
            return false;
        }
        const bool ok = *pending_result_;
        cancel_text();
        return ok;
    }
    if (!remote_) {
        return local_.commit_text(text);
    }
    if (!state_.active || text.size() > 8192) {
        return false;
    }
    const auto id = ++sequence_;
    if (state_.stream && stream_keys_.empty() && companion_.ready()) {
        if (!companion_.text(id, text, private_text_)) {
            return false;
        }
        companion_text_ = true;
        pending_id_ = id;
        pending_since_ = now_;
        pending_limit_ = 3.5 + .1 * static_cast<double>(text.size());
        pending_result_.reset();
        pending_text_ = text;
        return false;
    }
    // "sent": the helper counts a stream text's wait from here, on the clock frames use (R257).
    if (!packet("{\"op\":\"text\",\"request\":" + std::to_string(state_.request) +
                ",\"id\":" + std::to_string(id) + ",\"sent\":" + std::to_string(now_) +
                ",\"text\":" + encoded(text) + "}")) {
        return false;
    }
    pending_id_ = id;
    pending_since_ = now_;
    // A stream's text also waits for our keys before it, and its own ASCII typed as keys (R369).
    double keys_wait = 0;
    if (state_.stream) {
        const double lead = stream_keys_through_ > now_ ? stream_keys_through_ - now_ : 0;
        const double taps = stream_key_on_the_way * stream_typed_downs(text);
        stream_keys_through_ = (stream_keys_through_ > now_ ? stream_keys_through_ : now_) + taps;
        keys_wait = lead + taps;
        pace_stream_text(text);
    }
    pending_limit_ = state_.stream ? 3.5 + .1 * static_cast<double>(text.size()) + keys_wait : 1.0;
    pending_text_ = text;
    return false;
}
void NativeReplacement::cancel_text() {
    if (companion_text_) {
        companion_.cancel();
    }
    companion_text_ = false;
    local_.cancel_text();
    pending_id_ = 0;
    pending_result_.reset();
    pending_text_.clear();
}
} // namespace framekeyboard

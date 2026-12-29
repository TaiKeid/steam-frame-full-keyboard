#include "framekeyboard/app.hpp"
#include "framekeyboard/native_guard.hpp"
#include "framekeyboard/native_replacement.hpp"
#include "framekeyboard/vr_runtime.hpp"
#include <cerrno>
#include <chrono>
#include <fstream>
#include <future>
#include <iostream>
#include <json-c/json.h>
#include <linux/input-event-codes.h>
#include <sstream>
#include <stdexcept>
#include <sys/socket.h>
#include <thread>
#include <tuple>
#include <unistd.h>

using namespace framekeyboard;
namespace {
void require(bool ok, const char* message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}
struct Local : KeySink {
    std::vector<std::pair<int, int>> keys;
    std::vector<std::string> text;
    void send(int code, int value) override { keys.emplace_back(code, value); }
    bool text_available() override { return true; }
    bool commit_text(const std::string& value) override {
        text.push_back(value);
        return true;
    }
};
void put(int fd, const std::string& text) {
    require(::send(fd, text.data(), text.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(text.size()),
            "fixture packet send");
}
std::string take(int fd) {
    char data[32769];
    const auto size = recv(fd, data, sizeof(data), MSG_DONTWAIT);
    require(size > 0, "fixture packet receive");
    return {data, static_cast<std::size_t>(size)};
}
void activate(int fd, NativeReplacement& replacement, double now = 10) {
    put(fd, R"({"op":"state","version":1,"request":2,"open":true,"eligible":true,"active":true})");
    replacement.poll(now);
    require(replacement.state().active && replacement.state().request == 2,
            "versioned session metadata");
    replacement.route(true);
}
void update_shutdown() {
    Local local;
    int pair[2];
    require(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair) == 0,
            "private replacement shutdown transport");
    {
        NativeReplacement replacement(local, pair[0]);
        activate(pair[1], replacement);
        replacement.shutdown_for_update();
        const auto packet = take(pair[1]);
        json_object* message = json_tokener_parse(packet.c_str());
        require(message, "shutdown control is a valid protocol message");
        require(std::string(json_object_get_string(json_object_object_get(message, "op"))) == "stop" &&
                    !json_object_object_get(message, "restore"),
                "prepared update hands the open request back to Steam for the successor to adopt");
        json_object_put(message);
        require(!replacement.state().open && !replacement.state().active,
                "retired replacement no longer owns a typing session");
    }
    close(pair[1]);
}
void hidden_session_wakeup() {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    Local local;
    int pair[2];
    require(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair) == 0, "wakeup socketpair");
    {
        NativeReplacement replacement(local, pair[0]);
        const std::string idle =
            R"({"op":"state","version":1,"request":1,"open":false,"eligible":false,"active":false})";
        put(pair[1], idle);
        replacement.poll(monotonic_seconds());
        {
            int waits = 0;
            const auto start = Clock::now();
            replacement.wait_until(start + 250ms, [&](int timeout) {
                require(timeout > 0 && timeout <= 30, "editor delayed a guard check");
                return ++waits == 2;
            });
            require(waits == 2 && Clock::now() - start < 150ms,
                    "editor event did not wake a hidden overlay");
        }
        {
            std::jthread helper([&] {
                std::this_thread::sleep_for(20ms);
                put(pair[1], idle);
                std::this_thread::sleep_for(40ms);
                put(pair[1],
                    R"({"op":"state","version":1,"request":2,"open":true,"eligible":false,"active":false})");
            });
            const auto start = Clock::now();
            replacement.wait_until(start + 250ms);
            require(replacement.state().open && !replacement.state().eligible,
                    "pending native close wakes the hidden loop before eligibility");
            require(Clock::now() - start < 200ms,
                    "summon cannot consume a second 250 ms idle sleep from its 400 ms ack budget");
        }
        {
            std::jthread helper([&] {
                std::this_thread::sleep_for(20ms);
                put(pair[1],
                    R"({"op":"state","version":1,"request":2,"open":true,"eligible":true,"active":false})");
            });
            replacement.wait_until(Clock::now() + 250ms);
            require(replacement.state().eligible, "native close completion also wakes the hidden loop");
        }
        char byte;
        require(recv(pair[1], &byte, 1, MSG_DONTWAIT) < 0 && errno == EAGAIN,
                "idle waiting never renews progress, readiness or presentation acknowledgements");
        put(pair[1], idle);
        replacement.poll(monotonic_seconds());
        {
            std::jthread helper([&] {
                std::this_thread::sleep_for(20ms);
                put(pair[1], idle);
            });
            const auto start = Clock::now();
            replacement.wait_until(start + 100ms);
            require(Clock::now() - start >= 100ms,
                    "unchanged idle replies retain the original frame deadline");
        }
        {
            std::jthread helper([&] {
                std::this_thread::sleep_for(20ms);
                put(pair[1], R"({"op":"unavailable","reason":"reply-timeout"})");
            });
            replacement.wait_until(Clock::now() + 250ms);
            require(!replacement.state().available, "helper loss wakes the idle loop for fallback");
        }
        require(local.keys.empty() && local.text.empty(), "idle wakeup never delivers input");
    }
    close(pair[1]);
}
// A streamed game takes real key presses: every key and shortcut goes to the helper as a key
// event by Linux key code, with no Steam-field notice, and never to the local input backend.
void stream_keys() {
    Local local;
    int pair[2];
    require(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair) == 0, "fixture socketpair");
    {
        NativeReplacement replacement(local, pair[0]);
        put(pair[1],
            R"({"op":"state","version":1,"request":2,"open":true,"eligible":true,"active":true,)"
            R"("stream":true})");
        replacement.poll(10);
        replacement.route(true);
        require(replacement.state().stream && replacement.state().active,
                "a stream session is reported");
        auto key = [](int code, int value, int request = 2) {
            return "{\"op\":\"stream-key\",\"request\":" + std::to_string(request) +
                   ",\"code\":" + std::to_string(code) + ",\"value\":" + std::to_string(value) + "}";
        };
        replacement.send(KEY_LEFTCTRL, 1);
        replacement.send(KEY_C, 1);
        replacement.send(KEY_C, 2);
        replacement.send(KEY_C, 0);
        replacement.send(KEY_LEFTCTRL, 0);
        for (const auto& expected :
             {key(KEY_LEFTCTRL, 1), key(KEY_C, 1), key(KEY_C, 2), key(KEY_C, 0), key(KEY_LEFTCTRL, 0)}) {
            require(take(pair[1]) == expected,
                    "a shortcut goes to the stream as real key events, in order");
        }
        // The output queue delivers a shortcut key by key and stops at the first failure, so each
        // key that went out has to count as delivered.
        require(replacement.deliver_key(KEY_LEFTSHIFT, 1) == Delivery::Success &&
                    replacement.deliver_key(KEY_LEFT, 1) == Delivery::Success &&
                    replacement.deliver_key(KEY_LEFT, 0) == Delivery::Success &&
                    replacement.deliver_key(KEY_LEFTSHIFT, 0) == Delivery::Success,
                "a queued shortcut is delivered whole");
        for (const auto& expected :
             {key(KEY_LEFTSHIFT, 1), key(KEY_LEFT, 1), key(KEY_LEFT, 0), key(KEY_LEFTSHIFT, 0)}) {
            require(take(pair[1]) == expected, "and reaches the stream in order");
        }
        replacement.send(KEY_F5, 1);
        require(take(pair[1]) == key(KEY_F5, 1), "any key goes to the stream");
        // The session ends with the key still down: its release is still sent, to the old request.
        put(pair[1],
            R"({"op":"state","version":1,"request":3,"open":true,"eligible":true,"active":true})");
        replacement.poll(10.1);
        replacement.send(KEY_F5, 2);
        replacement.send(KEY_F5, 0);
        require(take(pair[1]) == key(KEY_F5, 0),
                "a held key is released through the session it was pressed in");
        char byte;
        require(recv(pair[1], &byte, 1, MSG_DONTWAIT) < 0 && errno == EAGAIN,
                "and it never repeats elsewhere");
        require(local.keys.empty() && !replacement.take_unsupported_control(),
                "stream keys never reach local input and raise no Steam-field notice");
        // A text into a stream is reported only once the streaming client has typed it (R164), so it
        // may wait longer than the second a text into Steam may: 3.5 s and a tenth of a second per
        // byte, the helper's limits from the send time the text carries (R257) and half a second.
        const auto stream_state =
            R"({"op":"state","version":1,"request":4,"open":true,"eligible":true,"active":true,)"
            R"("stream":true})";
        put(pair[1], stream_state);
        replacement.poll(11);
        require(!replacement.commit_text("hello") && replacement.text_pending(),
                "a text goes to the stream");
        const auto sent = take(pair[1]);
        const auto at = sent.find("\"id\":");
        require(sent.find("\"op\":\"text\"") != std::string::npos && at != std::string::npos &&
                    sent.find("\"sent\":11.") != std::string::npos,
                "as a text with its id and the time it was sent");
        const auto id = std::stoull(sent.substr(at + 5));
        for (double now = 11.4; now < 13.7; now += .4) {
            put(pair[1], stream_state); // the helper keeps answering meanwhile
            replacement.poll(now);
        }
        require(replacement.text_pending() && !replacement.commit_text("hello"),
                "it still waits after two and a half seconds");
        put(pair[1], R"({"op":"text-result","id":)" + std::to_string(id) + R"(,"ok":true})");
        replacement.poll(13.8);
        require(replacement.commit_text("hello"), "and is delivered once typed");
        require(!replacement.commit_text("again") && replacement.text_pending(), "a second text goes");
        take(pair[1]);
        for (double now = 14.2; now < 17.4; now += .4) {
            put(pair[1], stream_state);
            replacement.poll(now);
        }
        require(replacement.text_pending(), "unanswered, it still waits after three seconds");
        for (double now = 17.4; now < 18.7; now += .4) {
            put(pair[1], stream_state);
            replacement.poll(now);
        }
        // Its five ASCII letters go as keys, which the library lets through before any text that
        // follows (R369): 140 ms each more.
        require(!replacement.commit_text("again") && !replacement.text_pending(),
                "and fails past its limit (4 s for five bytes, 0.7 s for its five keys)");
        // R369: keys before a text hold it back in the library until they are through, so its wait
        // grows by 140 ms a key-down: ten presses, 1.4 s.
        put(pair[1], stream_state);
        replacement.poll(19);
        for (int i = 0; i < 10; ++i) {
            replacement.send(KEY_F5, 1);
            take(pair[1]);
            replacement.send(KEY_F5, 0);
            take(pair[1]);
        }
        require(!replacement.commit_text("\xd0\x91") && replacement.text_pending(),
                "a text after ten keys");
        take(pair[1]);
        for (double now = 19.4; now < 23.2; now += .4) {
            put(pair[1], stream_state);
            replacement.poll(now);
        }
        require(!replacement.commit_text("\xd0\x91") && replacement.text_pending(),
                "the keys before it lengthen its wait past 3.7 s");
        for (double now = 23.2; now < 24.4; now += .4) {
            put(pair[1], stream_state);
            replacement.poll(now);
        }
        require(!replacement.commit_text("\xd0\x91") && !replacement.text_pending(),
                "and it still fails once their time is up too (5.1 s)");
    }
    close(pair[1]);
}
// R360: a shortcut bar run on Steam's route ends when its request changes
// or ends, as it does when another window takes the keys: nothing more of
// it goes to the new target, and every key it pressed went up through the
// request it went down in.
void stream_run_target_change() {
    struct Key {
        std::uint64_t request{};
        int code{}, value{};
    };
    // Every stream key packet waiting on the helper's end.
    const auto stream_keys_sent = [](int fd) {
        std::vector<Key> keys;
        char data[4096];
        for (ssize_t size; (size = recv(fd, data, sizeof(data), MSG_DONTWAIT)) > 0;) {
            auto* message =
                json_tokener_parse(std::string(data, static_cast<std::size_t>(size)).c_str());
            if (message && std::string(json_object_get_string(json_object_object_get(message, "op"))) ==
                               "stream-key") {
                keys.push_back({json_object_get_uint64(json_object_object_get(message, "request")),
                                json_object_get_int(json_object_object_get(message, "code")),
                                json_object_get_int(json_object_object_get(message, "value"))});
            }
            json_object_put(message);
        }
        return keys;
    };
    ShortcutAction macro;
    macro.kind = ShortcutAction::Kind::Macro;
    macro.steps = {{MacroStep::Kind::Keys, {{{"ControlLeft"}, "KeyK"}}, 0},
                   {MacroStep::Kind::Wait, {}, 300},
                   {MacroStep::Kind::Keys, {{{}, "KeyS"}}, 0}};
    const char* stream_state =
        R"({"op":"state","version":1,"request":2,"open":true,"eligible":true,"active":true,)"
        R"("stream":true})";
    const std::string next_states[] = {
        R"({"op":"state","version":1,"request":3,"open":true,"eligible":true,"active":true,)"
        R"("stream":true})",
        R"({"op":"state","version":1,"request":3,"open":true,"eligible":true,"active":true})"};
    for (const auto& next : next_states) {
        Local local;
        int pair[2];
        require(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair) == 0, "fixture socketpair");
        {
            NativeReplacement replacement(local, pair[0]);
            put(pair[1], stream_state);
            replacement.poll(10);
            replacement.route(true);
            OutputController output(replacement);
            output.set_enabled(true);
            QueuedShortcutOutput shortcuts(output, [] { return true; });
            ShortcutRunner runner(shortcuts);
            double now = 20;
            require(runner.start(macro, now), "a macro starts in a stream");
            for (int i = 0; i < 6; ++i) {
                output.tick(now += .016);
                runner.tick(now);
            }
            const auto first = stream_keys_sent(pair[1]);
            require(first.size() == 4 && first[0].code == KEY_LEFTCTRL && first[1].code == KEY_K &&
                        std::all_of(first.begin(), first.end(),
                                    [](const Key& key) { return key.request == 2; }),
                    "its first combination goes to the stream");
            // Another stream, or one of Steam's fields, during the wait.
            put(pair[1], next);
            replacement.poll(now);
            for (int i = 0; i < 40; ++i) {
                output.tick(now += .016);
                runner.tick(now);
            }
            const auto later = stream_keys_sent(pair[1]);
            require(!runner.running() && runner.end() == ShortcutRunner::End::Canceled,
                    "the run ends when the request on Steam's route changes");
            require(later.empty() && !replacement.take_unsupported_control() && local.keys.empty(),
                    "nothing of it reaches the new target");
            // Each key that went down came up, through request 2.
            for (const auto code : {KEY_LEFTCTRL, KEY_K}) {
                require(std::count_if(first.begin(), first.end(),
                                      [&](const Key& key) {
                                          return key.code == code && key.value == 1;
                                      }) == std::count_if(first.begin(), first.end(),
                                                          [&](const Key& key) {
                                                              return key.code == code && key.value == 0;
                                                          }),
                        "every key it pressed went up through its own request");
            }
        }
        close(pair[1]);
    }
}
// R420: a held editing or navigation key repeats into a stream session no faster than the stream
// passes the same key again (stream_key_on_the_way), so when it is let go at most one tap is still on
// the way and a text right after it waits no longer than that. A key that types a character keeps 40
// ms there, and into any other target every key does.
void stream_repeat_pace() {
    // The one list, by logical key: editing and navigation keys, the numpad's while Num Lock is off.
    for (const int code : {KEY_BACKSPACE, KEY_DELETE, KEY_LEFT, KEY_RIGHT, KEY_UP, KEY_DOWN, KEY_HOME,
                           KEY_END, KEY_PAGEUP, KEY_PAGEDOWN}) {
        require(stream_paced_key(code, true) && stream_paced_key(code, false),
                "editing and navigation keys are paced into a stream");
    }
    for (const int code :
         {KEY_KP1, KEY_KP2, KEY_KP3, KEY_KP4, KEY_KP6, KEY_KP7, KEY_KP8, KEY_KP9, KEY_KPDOT}) {
        require(stream_paced_key(code, false) && !stream_paced_key(code, true),
                "the numpad's keys only while Num Lock is off");
    }
    for (const int code : {KEY_A, KEY_1, KEY_SPACE, KEY_COMMA, KEY_ENTER, KEY_TAB, KEY_KP5, KEY_KP0}) {
        require(!stream_paced_key(code, false), "keys that type a character, Enter and Tab are not");
    }
    // The stream-key packets waiting on the helper's end: the times of presses and repeats, and
    // the count of releases.
    const auto take_keys = [](int fd, double now, std::vector<double>& downs,
                              std::vector<double>& repeats, int& ups) {
        char data[4096];
        for (ssize_t size; (size = recv(fd, data, sizeof(data), MSG_DONTWAIT)) > 0;) {
            auto* message =
                json_tokener_parse(std::string(data, static_cast<std::size_t>(size)).c_str());
            if (message && std::string(json_object_get_string(json_object_object_get(message, "op"))) ==
                               "stream-key") {
                const int value = json_object_get_int(json_object_object_get(message, "value"));
                if (value == 1) {
                    downs.push_back(now);
                } else if (value == 2) {
                    repeats.push_back(now);
                } else {
                    ++ups;
                }
            }
            json_object_put(message);
        }
    };
    const char* stream_state =
        R"({"op":"state","version":1,"request":2,"open":true,"eligible":true,"active":true,)"
        R"("stream":true})";
    // A key of the layout, pressed through the key state as the panel presses it.
    const auto key = [](const char* action) {
        Key result;
        result.id = action;
        result.action = action;
        result.action_kind = ActionKind::Key;
        return result;
    };
    for (const auto& [action, paced] :
         std::initializer_list<std::pair<const char*, bool>>{{"Backspace", true},
                                                             {"ArrowLeft", true},
                                                             {"Delete", true},
                                                             {"Numpad4", true},
                                                             {"KeyA", false},
                                                             {"Space", false}}) {
        Local local;
        int pair[2];
        require(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair) == 0, "pace socketpair");
        {
            NativeReplacement replacement(local, pair[0]);
            put(pair[1], stream_state);
            replacement.poll(10);
            replacement.route(true);
            OutputController output(replacement);
            output.set_enabled(true);
            KeyboardState keyboard(output); // Num Lock off
            std::vector<double> downs, repeats;
            int ups = 0;
            double now = 10, answered = 10;
            require(keyboard.down(1, key(action), now), "a key goes down");
            // Held two seconds at about 90 frames a second; the helper answers every tenth of one.
            for (const double until = now + 2; now < until;) {
                now += .011;
                if (now - answered >= .1) {
                    put(pair[1], stream_state);
                    answered = now;
                }
                replacement.poll(now);
                keyboard.tick(now);
                output.tick(now);
                take_keys(pair[1], now, downs, repeats, ups);
            }
            keyboard.up(1);
            take_keys(pair[1], now, downs, repeats, ups);
            require(downs.size() == 1 && ups == 1, "a held key goes down once and up once");
            require(!repeats.empty() && repeats.front() - downs.front() >= .5 - .011,
                    "the first repeat still waits half a second");
            if (!paced) {
                // About 1.5 s / 44 ms.
                require(repeats.size() >= 30 && repeats[1] - repeats[0] < key_repeat_gap + .012,
                        "a key that types a character keeps its speed into a stream");
                close(pair[1]);
                continue;
            }
            // One a same-key time after the first: the press and 1.5 s / 0.14 s, about 12 taps.
            const auto taps = static_cast<double>(1 + repeats.size());
            require(std::abs(taps - (1 + 1.5 / stream_key_on_the_way)) <= 1.5,
                    "a held editing key into a stream sends about one tap a same-key time");
            for (std::size_t i = 1; i < repeats.size(); ++i) {
                require(repeats[i] - repeats[i - 1] >= stream_key_on_the_way - 1e-9,
                        "and never repeats faster than the stream passes the same key");
            }
            require(replacement.stream_keys_through() <= now + stream_key_on_the_way + 1e-9,
                    "when it is let go, the estimate is at most one tap ahead");
            // A text with no ASCII adds no taps of its own: it may wait 3.7 s and what is still on
            // the way, so past 3.7 s and one tap it has failed.
            require(!replacement.commit_text("\xd0\x91") && replacement.text_pending(),
                    "a text right after it goes out");
            const double sent = now;
            for (answered = now; now < sent + 3.7 + stream_key_on_the_way + .05;) {
                now += .05;
                if (now - answered >= .1) {
                    put(pair[1], stream_state);
                    answered = now;
                }
                replacement.poll(now);
            }
            require(!replacement.commit_text("\xd0\x91") && !replacement.text_pending(),
                    "and is not held back longer than one tap more");
        }
        close(pair[1]);
    }
    // R434: a held key going on as Backspace (continue_native, a held ↶ past its reading) repeats at
    // once, its first repeat into a stream after the paced gap as any Backspace's.
    {
        Local local;
        int pair[2];
        require(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair) == 0,
                "continue socketpair");
        {
            NativeReplacement replacement(local, pair[0]);
            put(pair[1], stream_state);
            replacement.poll(10);
            replacement.route(true);
            OutputController output(replacement);
            output.set_enabled(true);
            KeyboardState keyboard(output);
            double now = 10, answered = 10;
            require(keyboard.down(1, key("Backspace"), now, true), "a key held for a local reading");
            require(keyboard.continue_native(1, KEY_BACKSPACE, now), "goes on as Backspace");
            std::vector<double> downs, repeats;
            int ups = 0;
            for (const double until = now + 1; now < until;) {
                now += .011;
                if (now - answered >= .1) {
                    put(pair[1], stream_state);
                    answered = now;
                }
                replacement.poll(now);
                keyboard.tick(now);
                output.tick(now);
                take_keys(pair[1], now, downs, repeats, ups);
            }
            keyboard.up(1);
            require(downs.size() == 1 && !repeats.empty() &&
                        repeats.front() - downs.front() >= stream_key_on_the_way - .011,
                    "its first repeat into a stream waits the paced gap");
        }
        close(pair[1]);
    }
    // Any other target: every key every 40 ms, after the same half second.
    for (const char* action : {"Backspace", "ArrowLeft"}) {
        Local local;
        OutputController output(local);
        output.set_enabled(true);
        KeyboardState keyboard(output);
        double now = 10;
        require(keyboard.down(1, key(action), now), "a key goes down locally");
        std::vector<double> repeats;
        for (const double until = now + 2; now < until;) {
            now += .011;
            const auto before = local.keys.size();
            keyboard.tick(now);
            output.tick(now);
            for (auto i = before; i < local.keys.size(); ++i) {
                if (local.keys[i].second == 2) {
                    repeats.push_back(now);
                }
            }
        }
        keyboard.up(1);
        require(repeats.size() >= 30 && repeats[1] - repeats[0] < key_repeat_gap + .012,
                "a local target still repeats every 40 ms");
    }
}
// R421: a shortcut bar run into a stream, replayed through the logged sequence against the
// replacement and the App, with the frame loop's part (vr.cpp) done here: a stream session's request
// with a macro running, the dashboard's laser taking over, the session's owner changing (no request
// active) and then one of Steam's fields. The run ends with the dashboard taking over, it never
// sends a combination while one before it is still estimated on the way, and nothing of it reaches
// the field.
// R434: the same with Stay open over apps ending instead of the dashboard opening, which ends the
// run as well, its journal line saying so.
void stream_run_replay(bool dashboard_opens) {
    const auto directory =
        fs::temp_directory_path() / ("framekeyboard-run-replay-tests-" + std::to_string(getpid()));
    fs::remove_all(directory);
    Settings settings;
    settings.replace_native_keyboard = true;
    settings.shortcuts = true;
    save_settings(directory, settings);
    // W, S and a fifth of a second, ten times: twenty combinations over some three seconds.
    ShortcutModel model;
    ShortcutButton button;
    button.label = "M";
    button.action.kind = ShortcutAction::Kind::Macro;
    button.action.steps = {{MacroStep::Kind::Keys, {{{}, "KeyW"}}, 0},
                           {MacroStep::Kind::Keys, {{{}, "KeyS"}}, 0},
                           {MacroStep::Kind::Wait, {}, 200}};
    button.action.repeat = {MacroRepeat::Mode::Times, 10};
    model.profiles.push_back({"a", "Free", {button}});
    model.free_profile = "a";
    std::ofstream(shortcuts_path(directory)) << serialize_shortcuts(model);
    Options options;
    options.mode = Mode::Vr;
    options.input = InputBackend::Uinput;
    options.start_enabled = true;
    options.target_language = "en-us";
    options.config_dir = directory;
    options.stream_clients = []() -> std::optional<std::vector<std::vector<std::string>>> {
        return std::nullopt;
    };
    Local local;
    int pair[2];
    require(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair) == 0, "replay socketpair");
    // The journal's lines, kept from here on, until the end of this test however it ends.
    std::ostringstream journal;
    struct Restore {
        std::streambuf* kept;
        ~Restore() { std::cout.rdbuf(kept); }
    } restore{std::cout.rdbuf(journal.rdbuf())};
    {
        NativeReplacement replacement(local, pair[0]);
        App app(options, replacement);
        app.set_replacement_available(true);
        app.set_interaction_active(true);
        std::string state =
            R"({"op":"state","version":1,"request":11,"open":true,"eligible":true,"active":true,)"
            R"("stream":true})";
        bool dashboard = false;
        std::uint64_t last_request = 0;
        bool routed = false;
        double now = 1000, answered = 0;
        // What reached the helper, by kind.
        int stream_downs = 0, field_keys = 0;
        double worst_lead = 0;
        // One frame, as vr.cpp's loop runs it.
        const auto frame = [&] {
            now += .011;
            if (now - answered >= .1) {
                put(pair[1], state);
                answered = now;
            }
            replacement.poll(now);
            const auto native = replacement.state();
            app.set_native_session(native.open);
            app.set_native_request(native.open ? native.request : 0);
            const bool remote = native.open && native.active;
            if (native.request != last_request || remote != routed) {
                // VrLifecycle's cancel_input, then its route_input.
                app.cancel(true, "the request, its route or the focus changed");
                replacement.route(remote);
                last_request = native.request;
                routed = remote;
            }
            app.set_dashboard_focus(dashboard && !replacement.remote(), true);
            app.tick(now);
            char data[4096];
            for (ssize_t size; (size = recv(pair[1], data, sizeof(data), MSG_DONTWAIT)) > 0;) {
                const std::string packet(data, static_cast<std::size_t>(size));
                if (packet.find("\"op\":\"stream-key\"") != std::string::npos &&
                    packet.find("\"value\":1") != std::string::npos) {
                    ++stream_downs;
                } else if (packet.find("\"op\":\"key\"") != std::string::npos) {
                    ++field_keys;
                }
            }
            if (replacement.stream_session_target()) {
                worst_lead = std::max(worst_lead, replacement.stream_keys_through() - now);
            }
        };
        const auto running = [&] {
            const auto view = app.view();
            return view.shortcut_bar && !view.shortcut_bar->buttons.empty() &&
                   view.shortcut_bar->buttons[0].running;
        };
        // The session's app is read off the VR thread: its answer is in before the button is pressed.
        for (int i = 0; i < 50; ++i) {
            usleep(2000);
            frame();
        }
        require(replacement.stream_session_target(), "a stream session has the keys");
        const auto at = app.view().shortcut_bar->buttons[0].bounds;
        app.move(0, at.x + at.width / 2, at.y + at.height / 2);
        app.down(0, at.x + at.width / 2, at.y + at.height / 2, now);
        app.up(0, at.x + at.width / 2, at.y + at.height / 2);
        // In the game a second.
        for (int i = 0; i < 90; ++i) {
            frame();
        }
        require(running() && stream_downs >= 2, "the macro runs into the stream");
        // Each combination waits until the one before it is estimated through: never more than one
        // key-down's time on the way.
        require(worst_lead <= stream_key_on_the_way + 1e-6,
                "a combination never follows one still on the way");
        // The dashboard opens over the stream, or Stay open over apps ends: SteamVR's laser takes
        // over (vr.cpp: release_input).
        dashboard = dashboard_opens;
        app.release_input(false);
        app.scene_pointer_ended(dashboard_opens);
        const int downs_before_dashboard = stream_downs;
        for (int i = 0; i < 45; ++i) {
            frame();
        }
        require(!running() && stream_downs == downs_before_dashboard,
                "the dashboard taking over ends the run: nothing more goes to the stream");
        // The session's owner changes: no request is active.
        state = R"({"op":"state","version":1,"request":12,"open":false,"eligible":true,"active":false})";
        answered = 0;
        const int downs_before_owner = stream_downs;
        for (int i = 0; i < 90; ++i) {
            frame();
        }
        require(stream_downs == downs_before_owner, "nor after the session's owner changed");
        // One of Steam's fields.
        state = R"({"op":"state","version":1,"request":13,"open":true,"eligible":true,"active":true})";
        answered = 0;
        const int downs_before_field = stream_downs;
        for (int i = 0; i < 300; ++i) {
            frame();
        }
        require(!running() && stream_downs == downs_before_field && field_keys == 0 &&
                    !replacement.take_unsupported_control() && local.keys.empty(),
                "and nothing of it reaches a Steam field");
    }
    close(pair[1]);
    fs::remove_all(directory);
    // R421: a run's start and end, with fixed words only.
    const auto lines = journal.str();
    require(
        lines.find("Shortcut bar run started: macro, 10 times, into a stream session.\n") !=
                std::string::npos &&
            lines.find(dashboard_opens
                           ? "Shortcut bar run stopped: the dashboard opened over the stream.\n"
                           : "Shortcut bar run stopped: Stay open over apps ended over the stream.\n") !=
                std::string::npos,
        "the journal says when the run started, into what, and why it ended");
}
// R432: a bar run waits for what the stream really holds, by the library's own pacing (75 ms a key,
// 140 ms for the same key again), not by the longer estimate a text's deadline keeps. A long text
// before a macro delays its second combination only as long as the library takes for the text.
void stream_run_after_text() {
    const char* stream_state =
        R"({"op":"state","version":1,"request":2,"open":true,"eligible":true,"active":true,)"
        R"("stream":true})";
    // Every stream-key press waiting on the helper's end, by key code, at `now`.
    const auto take_downs = [](int fd, double now, std::vector<std::pair<int, double>>& downs) {
        char data[4096];
        for (ssize_t size; (size = recv(fd, data, sizeof(data), MSG_DONTWAIT)) > 0;) {
            auto* message =
                json_tokener_parse(std::string(data, static_cast<std::size_t>(size)).c_str());
            if (message &&
                std::string(json_object_get_string(json_object_object_get(message, "op"))) ==
                    "stream-key" &&
                json_object_get_int(json_object_object_get(message, "value")) == 1) {
                downs.emplace_back(json_object_get_int(json_object_object_get(message, "code")), now);
            }
            json_object_put(message);
        }
    };
    const auto macro = [](std::vector<std::string> keys, int times) {
        ShortcutAction action;
        action.kind = ShortcutAction::Kind::Macro;
        for (auto& key : keys) {
            action.steps.push_back({MacroStep::Kind::Keys, {{{}, std::move(key)}}, 0});
        }
        action.repeat = {MacroRepeat::Mode::Times, times};
        return action;
    };
    for (const bool same_key : {false, true}) {
        Local local;
        int pair[2];
        require(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair) == 0, "text socketpair");
        {
            NativeReplacement replacement(local, pair[0]);
            double now = 10, answered = 10;
            put(pair[1], stream_state);
            replacement.poll(now);
            replacement.route(true);
            OutputController output(replacement);
            output.set_enabled(true);
            QueuedShortcutOutput shortcuts(output, [] { return true; });
            ShortcutRunner runner(shortcuts);
            std::vector<std::pair<int, double>> downs;
            const auto frame = [&] {
                now += .011;
                if (now - answered >= .1) {
                    put(pair[1], stream_state);
                    answered = now;
                }
                replacement.poll(now);
                output.tick(now);
                runner.tick(now);
                take_downs(pair[1], now, downs);
            };
            // 200 characters of lowercase words: 200 different keys in a row, so 200 x 75 ms by the
            // library's rule against 200 x 140 ms for the text's deadline.
            std::string text;
            while (text.size() < 200) {
                text += "the quick brown fox jumps over the lazy dog ";
            }
            text.resize(200);
            require(!replacement.commit_text(text), "a long text goes to the stream");
            const double sent = now;
            require(std::abs(replacement.stream_paced_through() - sent -
                             (stream_relay_slack + 200 * stream_other_key_on_the_way)) < 1e-6,
                    "the library's estimate counts 75 ms a key for the text");
            require(replacement.stream_keys_through() - sent > 200 * stream_key_on_the_way - 1e-6,
                    "the text's deadline keeps the longer one");
            frame();
            const auto action = same_key ? macro({"KeyJ"}, 4) : macro({"KeyJ", "KeyL"}, 3);
            require(runner.start(action, now), "a macro starts right after the text");
            double worst_lead = 0;
            for (int i = 0; i < 2600 && runner.running(); ++i) {
                frame();
                // After its first combination, which the text's keys hold back anyway, nothing of
                // the run is more than one combination ahead of the stream.
                if (downs.size() >= 2) {
                    worst_lead = std::max(worst_lead, replacement.stream_paced_through() - now);
                }
            }
            require(!runner.running() && runner.end() == ShortcutRunner::End::Finished,
                    "the macro runs to its end");
            const auto expected = static_cast<std::size_t>(same_key ? 4 : 6);
            require(downs.size() == expected, "every combination went to the stream");
            // The second combination follows when the text and the first are through by the
            // library's rule: about 15 s after the text, not the 28 s its deadline counts.
            const double second = downs[1].second - sent;
            require(second > 200 * stream_other_key_on_the_way && second < 16,
                    "the second combination follows by the library's estimate");
            for (std::size_t i = 2; i < downs.size(); ++i) {
                const double gap = downs[i].second - downs[i - 1].second;
                require(gap >= (same_key ? stream_key_on_the_way : stream_other_key_on_the_way) - 1e-9,
                        same_key ? "one key again waits 140 ms a tap"
                                 : "a different key waits the library's 75 ms");
            }
            require(worst_lead <= stream_key_on_the_way + stream_relay_slack + 1e-6,
                    "a stop leaves at most one combination on its way");
        }
        close(pair[1]);
    }
}
// R433: the stream estimates belong to the streaming client the helper reports: a panel reopened
// in the same stream keeps them, and another client, or none, starts them again.
void stream_estimates_follow_the_client() {
    const auto state = [](int request, int client) {
        return R"({"op":"state","version":1,"request":)" + std::to_string(request) +
               R"(,"open":true,"eligible":true,"active":true,"stream":true,"streamClient":)" +
               std::to_string(client) + "}";
    };
    Local local;
    int pair[2];
    require(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair) == 0, "client socketpair");
    {
        NativeReplacement replacement(local, pair[0]);
        put(pair[1], state(2, 1));
        replacement.poll(10);
        replacement.route(true);
        require(!replacement.commit_text("a long enough text") &&
                    replacement.stream_keys_through() > 12 && replacement.stream_paced_through() > 11,
                "a text in the stream moves both estimates ahead");
        // The panel closed and opened again in the same stream: the same client, another request.
        put(pair[1], state(3, 1));
        replacement.poll(10.1);
        require(replacement.stream_keys_through() > 12 && replacement.stream_paced_through() > 11,
                "the same stream keeps them: its keys are still on their way");
        // Another stream: another client, with nothing of the last one's queue.
        put(pair[1], state(4, 2));
        replacement.poll(10.2);
        require(replacement.stream_keys_through() == 0 && replacement.stream_paced_through() == 0,
                "another stream starts them again");
        replacement.send(KEY_A, 1);
        replacement.send(KEY_A, 0);
        require(replacement.stream_paced_through() > 10.2, "and its own keys count from there");
        // The client gone, as when the stream ends: nothing of it is on its way any more.
        put(pair[1],
            R"({"op":"state","version":1,"request":5,"open":false,"eligible":true,"active":false,)"
            R"("streamClient":0})");
        replacement.poll(10.3);
        require(replacement.stream_keys_through() == 0 && replacement.stream_paced_through() == 0,
                "a client gone takes them with it");
    }
    close(pair[1]);
}
// One frame's packet, as update() sends it.
std::string take_frame(NativeReplacement& replacement, int fd, double now) {
    replacement.update(true, true, 2, false, now, true);
    return take(fd);
}
void transport() {
    Local local;
    int pair[2];
    require(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair) == 0, "fixture socketpair");
    {
        NativeReplacement replacement(local, pair[0]);
        require(replacement.commit_text("local"), "ordinary text bypasses bridge");
        activate(pair[1], replacement);
        require(!replacement.commit_text("café 世界") && replacement.text_pending(),
                "commit waits for acknowledgement");
        auto* message = json_tokener_parse(take(pair[1]).c_str());
        require(std::string(json_object_get_string(json_object_object_get(message, "text"))) ==
                    "café 世界",
                "Unicode retained by transport");
        const auto id = json_object_get_uint64(json_object_object_get(message, "id"));
        json_object_put(message);
        require(!replacement.commit_text("other"), "pending text cannot be overwritten");
        put(pair[1], "{\"op\":\"text-result\",\"id\":" + std::to_string(id + 1) + ",\"ok\":true}");
        replacement.poll(10.1);
        require(!replacement.commit_text("café 世界") && replacement.character_in_flight() &&
                    replacement.delivered_characters() == 0,
                "stale result ignored");
        put(pair[1], "{\"op\":\"text-result\",\"id\":" + std::to_string(id) + ",\"ok\":true}");
        replacement.poll(10.2);
        require(replacement.text_pending() && !replacement.character_in_flight() &&
                    replacement.delivered_characters() == 7,
                "an accepted request counts Unicode characters before collection");
        require(replacement.commit_text("café 世界") && !replacement.text_pending() &&
                    replacement.delivered_characters() == 0,
                "success consumed once");
        require(local.text.size() == 1, "remote text never leaks to the focused local app");
        replacement.send(KEY_ENTER, 1);
        replacement.send(KEY_ENTER, 0);
        require(take(pair[1]).find("Enter") != std::string::npos && local.keys.empty(),
                "native field Enter uses Steam session");
        require(take(pair[1]).find("key-up") != std::string::npos,
                "release cancels helper repeats without sending local input");
        replacement.dismiss_request();
        require(take(pair[1]) == "{\"op\":\"dismiss\",\"request\":2}",
                "panel dismissal is scoped to the current native request");
        replacement.send(KEY_LEFTCTRL, 1);
        replacement.send(KEY_ENTER, 1);
        replacement.send(KEY_LEFTCTRL, 0);
        replacement.send(KEY_ENTER, 2);
        replacement.send(KEY_ENTER, 0);
        for (const auto code : {KEY_W, KEY_C, KEY_V}) {
            replacement.send(KEY_LEFTCTRL, 1);
            replacement.send(code, 1);
            replacement.send(code, 2);
            replacement.send(KEY_LEFTCTRL, 0);
            replacement.send(code, 0);
        }
        replacement.send(KEY_LEFTMETA, 1);
        replacement.send(KEY_LEFTMETA, 0);
        replacement.send(KEY_DELETE, 1);
        replacement.send(KEY_DELETE, 0);
        char byte;
        require(local.keys.empty() && recv(pair[1], &byte, 1, MSG_DONTWAIT) < 0 && errno == EAGAIN,
                "Steam fields block shortcuts and unsupported controls on both input routes");
        require(replacement.take_unsupported_control() && !replacement.take_unsupported_control(),
                "unsupported controls produce a consumable user notice");
        replacement.route(false);
        replacement.send(KEY_LEFTCTRL, 1);
        replacement.send(KEY_ENTER, 1);
        replacement.send(KEY_LEFTCTRL, 0);
        replacement.route(true);
        replacement.send(KEY_ENTER, 2);
        replacement.send(KEY_ENTER, 0);
        require(local.keys ==
                    std::vector<std::pair<int, int>>{
                        {KEY_LEFTCTRL, 1}, {KEY_ENTER, 1}, {KEY_LEFTCTRL, 0}, {KEY_ENTER, 0}},
                "local shortcuts remain supported, with release preserved across a route change");
        require(!replacement.commit_text("unsent"), "begin next commit");
        take(pair[1]);
        activate(pair[1], replacement, 10.9);
        // Sent at 10.2. The helper may still be waiting on a stalled Steam at
        // 0.8 s, so the text is unanswered, not failed, until a second has passed.
        replacement.poll(11.1);
        require(!replacement.commit_text("unsent") && replacement.text_pending(),
                "a text answered within a second is still awaited");
        replacement.poll(11.3);
        require(!replacement.commit_text("unsent") && !replacement.text_pending(),
                "timeout consumes failure without success");
        replacement.update(true, true, 2, false, 11.3);
        require(take(pair[1]).find("\"fallback\":true") != std::string::npos,
                "timeout requests native restoration");
        replacement.update(true, true, 2, false, 11.4, true, true);
        require(take(pair[1]).find("\"standby\":true") != std::string::npos,
                "the bridge hears of standby");
        replacement.update(true, true, 2, false, 11.5, true);
        require(take(pair[1]).find("\"standby\":false") != std::string::npos,
                "and of waking, in every frame");
        replacement.update(true, true, 2, false, 11.6, true, false, true);
        require(take(pair[1]).find("\"shown\":true") != std::string::npos,
                "the bridge hears that the panel shows");
        replacement.update(true, true, 2, false, 11.7, true);
        require(take(pair[1]).find("\"shown\":false") != std::string::npos, "and that it does not");
        // The helper keeps the streaming client's socket only while Streaming support is on (R176).
        require(take_frame(replacement, pair[1], 11.8).find("\"stream\":false") != std::string::npos,
                "the bridge hears that Streaming support is off");
        replacement.set_streaming_support(true);
        require(take_frame(replacement, pair[1], 11.9).find("\"stream\":true") != std::string::npos,
                "and that it is on, in every frame");
    }
    close(pair[1]);
}
void ordered_transport() {
    Local local;
    int pair[2];
    require(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair) == 0, "ordered socketpair");
    {
        NativeReplacement replacement(local, pair[0]);
        activate(pair[1], replacement);
        OutputController output(replacement);
        output.set_enabled(true);
        auto packet_id = [&](const char* operation) {
            auto* message = json_tokener_parse(take(pair[1]).c_str());
            require(message && std::string(json_object_get_string(
                                   json_object_object_get(message, "op"))) == operation,
                    "ordered fixture operation");
            const auto id = json_object_get_uint64(json_object_object_get(message, "id"));
            json_object_put(message);
            return id;
        };
        auto empty = [&] {
            char byte;
            return recv(pair[1], &byte, 1, MSG_DONTWAIT) < 0 && errno == EAGAIN;
        };
        auto result = [&](const char* op, std::uint64_t id, bool ok, double now) {
            put(pair[1], std::string("{\"op\":\"") + op + "-result\",\"id\":" + std::to_string(id) +
                             ",\"ok\":" + (ok ? "true}" : "false}"));
            replacement.poll(now);
            output.tick(now);
        };
        output.native_press(0, {KEY_BACKSPACE}, KEY_BACKSPACE, 10);
        const auto first = packet_id("key");
        output.release(0);
        packet_id("key-up");
        require(output.text_press(1, "b", 10), "text accepted behind native action");
        output.release(1);
        require(empty(), "native acknowledgement orders text even after early release");
        result("key", first, true, 10.1);
        const auto text = packet_id("text");
        result("text", text, true, 10.2);
        require(empty(), "each confirmed action is delivered once");

        output.native_press(0, {KEY_BACKSPACE}, KEY_BACKSPACE, 10.2);
        const auto failed = packet_id("key");
        output.release(0);
        packet_id("key-up");
        output.text_press(1, "discard", 10.2);
        output.release(1);
        result("key", failed, false, 10.3);
        require(empty(), "failed native action cannot leak queued text after release");

        output.cancel();
        output.text_press(0, "old", 10.3);
        const auto old = packet_id("text");
        output.release(0);
        output.text_press(1, "queued-old", 10.3);
        output.release(1);
        output.cancel();
        put(pair[1],
            R"({"op":"state","version":1,"request":3,"open":true,"eligible":true,"active":true})");
        replacement.poll(10.4);
        output.text_press(0, "new", 10.4);
        const auto fresh = packet_id("text");
        output.release(0);
        result("text", old, true, 10.4);
        require(empty() && output.text_pending(), "late old acknowledgement cannot unlock new work");
        result("text", fresh, true, 10.5);
        require(empty() && !output.text_pending() && local.keys.empty() && local.text.empty(),
                "request change never replays queued input or escapes to compositor input");
    }
    close(pair[1]);
}
void delivered_local_route() {
    Local local;
    NativeReplacement replacement(local);
    require(replacement.deliver_key(KEY_LEFTCTRL, 1) == Delivery::Success,
            "local delivery retains wrapper ownership");
    replacement.route(true);
    require(replacement.deliver_key(KEY_LEFTCTRL, 0) == Delivery::Success &&
                local.keys == std::vector<std::pair<int, int>>{{KEY_LEFTCTRL, 1}, {KEY_LEFTCTRL, 0}},
            "a local down always releases locally after route change");
}
void helper_retry_backoff() {
    Local local;
    int peer = -1;
    unsigned attempts = 0;
    NativeReplacement replacement(local, -1, [&] {
        int pair[2];
        require(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair) == 0,
                "retry fixture socketpair");
        if (peer >= 0) {
            close(peer);
        }
        peer = pair[1];
        ++attempts;
        return pair[0];
    });
    double now = 100;
    auto update = [&](double time) { replacement.update(true, false, 0, false, time); };
    auto fail = [&](const std::string& reason) {
        put(peer, "{\"op\":\"unavailable\",\"reason\":\"" + reason + "\"}");
        replacement.poll(now);
    };
    auto expect_delay = [&](double delay) {
        const auto previous = attempts;
        update(now + delay - .01);
        require(attempts == previous, "helper retry must wait for backoff");
        now += delay;
        update(now);
        require(attempts == previous + 1, "helper retries when backoff expires");
    };
    update(now);
    for (double delay : {5, 10, 20, 40, 60, 60}) {
        fail("debugger-unavailable");
        expect_delay(delay);
    }
    put(peer, R"({"op":"state","version":1,"open":false})");
    replacement.poll(now);
    fail("debugger-unavailable");
    expect_delay(5); // A successful state resets consecutive failures.
    fail("debugger-blocked");
    expect_delay(5);
    fail("steam-incompatible");
    expect_delay(10);
    fail("helper-unavailable");
    replacement.update(false, false, 0, false, now);
    update(now);
    fail("helper-unavailable");
    expect_delay(5); // Re-enable resets the delay.
    fail("debugger-unavailable");
    const auto previous = attempts;
    replacement.retry_now(++now);
    update(now);
    require(attempts == previous + 1, "explicit summon retries promptly");
    for (const auto* reason : {"replacement-busy", "connection-lost"}) {
        for (int i = 0; i < 3; ++i) {
            fail(reason);
            expect_delay(5);
        }
    }
    replacement.update(false, false, 0, false, now);
    close(peer);

    unsigned failures = 0;
    NativeReplacement missing(local, -1, [&] {
        ++failures;
        return -1;
    });
    missing.update(true, false, 0, false, 0);
    missing.update(true, false, 0, false, 4.9);
    require(failures == 1, "spawn failure waits five seconds");
    missing.update(true, false, 0, false, 5);
    missing.update(true, false, 0, false, 14.9);
    require(failures == 2, "consecutive spawn failures also back off");
    missing.update(true, false, 0, false, 15);
    require(failures == 3, "spawn failure retry uses doubled delay");
}
void installation_budget() {
    for (bool complete : {false, true}) {
        Local local;
        int peer = -1;
        NativeReplacement replacement(local, -1, [&] {
            int pair[2];
            require(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair) == 0,
                    "installation fixture socketpair");
            peer = pair[1];
            return pair[0];
        });
        replacement.update(true, false, 0, false, 100);
        take(peer);
        const auto waiting = replacement.unavailable_reason();
        replacement.poll(102.2);
        require(replacement.unavailable_reason() == waiting && !replacement.state().available,
                "startup survives ordinary freshness timeout without claiming availability");
        if (complete) {
            put(peer, R"({"op":"state","version":1,"open":false})");
            replacement.poll(102.3);
            require(replacement.state().available, "slow installation reaches normal operation");
            replacement.poll(103.11);
            require(!replacement.state().available,
                    "first state restores the ordinary 800 ms freshness limit");
        } else {
            replacement.update(true, false, 0, false, 102.9);
            put(peer, R"({"op":"state","version":1,"open":false})");
            replacement.poll(103.01);
            require(!replacement.state().available &&
                        replacement.unavailable_reason().key == "replacement.install-timeout",
                    "startup has a fixed deadline, including late state and repeated updates");
        }
        replacement.update(false, false, 0, false, 104);
        close(peer);
    }
    // The helper stamps its first state with its send time: one sent in time
    // counts even when a slow frame reads it after the deadline; one sent
    // after it does not.
    for (double sent : {102.8, 103.2}) {
        Local local;
        int peer = -1;
        NativeReplacement replacement(local, -1, [&] {
            int pair[2];
            require(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair) == 0,
                    "installation fixture socketpair");
            peer = pair[1];
            return pair[0];
        });
        replacement.update(true, false, 0, false, 100);
        take(peer);
        put(peer, R"({"op":"state","version":1,"open":false,"at":)" + std::to_string(sent) + "}");
        replacement.poll(103.5);
        if (sent < 103) {
            require(replacement.state().available, "a state sent in time counts though read late");
        } else {
            require(!replacement.state().available &&
                        replacement.unavailable_reason().key == "replacement.install-timeout",
                    "a state sent after the deadline does not");
        }
        replacement.update(false, false, 0, false, 104);
        close(peer);
    }
}
void sanitized_diagnostics() {
    std::ostringstream output;
    struct Capture {
        std::streambuf* previous;
        explicit Capture(std::ostream& out) : previous(std::cout.rdbuf(out.rdbuf())) {}
        ~Capture() { std::cout.rdbuf(previous); }
    } capture(output);
    Local local;
    int peer = -1;
    NativeReplacement replacement(local, -1, [&] {
        int pair[2];
        require(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair) == 0,
                "diagnostic fixture socketpair");
        if (peer >= 0) {
            close(peer);
        }
        peer = pair[1];
        return pair[0];
    });
    auto update = [&](double now) { replacement.update(true, false, 0, false, now); };
    auto state = [&](double now, const std::string& events) {
        put(peer,
            "{\"op\":\"state\",\"version\":1,\"events\":" + events + ",\"text\":\"PRIVATE_SENTINEL\"}");
        replacement.poll(now);
    };
    update(100);
    const std::string events =
        R"([{"id":1,"request":2,"code":"begin"},{"id":2,"request":2,"code":"acknowledged"},{"id":3,"request":3,"code":"owner-changed"},{"id":4,"request":4,"code":"owner-hidden"},{"id":5,"request":4,"code":"PRIVATE_SENTINEL"}])";
    state(100, events);
    const auto first = output.str();
    require(first.find("[native-replacement] owner-changed") != std::string::npos &&
                first.find("[native-replacement] owner-hidden") != std::string::npos,
            "frame-switch session events reach the sanitized diagnostic log");
    state(100.1, events);
    require(output.str() == first, "repeated event sequences log each transition once");
    state(100.1, R"([null,42,"PRIVATE_SENTINEL",{"id":6,"request":4,"code":"PRIVATE_SENTINEL"}])");
    require(output.str() == first, "unknown and malformed diagnostic events are ignored");
    for (int i = 0; i < 3; ++i) {
        put(peer, R"({"op":"unavailable","reason":"debugger-unavailable","text":"PRIVATE_SENTINEL"})");
        replacement.poll(100.2);
        replacement.retry_now(100.2);
        update(100.2);
    }
    const auto failed = output.str();
    const auto failure = failed.find("debugger-unavailable retry=5s");
    require(failure != std::string::npos &&
                failed.find("debugger-unavailable", failure + 1) == std::string::npos,
            "identical failures and retry delays are logged once within the repeat window");
    std::string flood = "[";
    for (int i = 1; i <= 100; ++i) {
        if (i > 1) {
            flood += ',';
        }
        flood += "{\"id\":" + std::to_string(i) + ",\"request\":2,\"code\":\"begin\"}";
    }
    flood += ']';
    state(101.5, flood);
    const auto limited = output.str();
    state(101.6, flood);
    require(output.str() == limited, "event replays cannot bypass the per-second log limit");
    put(peer, R"({"op":"unavailable","reason":"PRIVATE_SENTINEL"})");
    replacement.poll(103);
    const auto all = output.str();
    require(all.find("PRIVATE_SENTINEL") == std::string::npos,
            "diagnostics never echo packet text or unknown codes");
    std::istringstream lines(all);
    std::string line;
    std::size_t count = 0;
    while (std::getline(lines, line)) {
        std::istringstream fields(line);
        std::string prefix, code;
        fields >> prefix >> code;
        require(prefix == "[native-replacement]" &&
                    std::set<std::string>{"helper-start", "available", "begin", "acknowledged",
                                          "owner-changed", "owner-hidden", "debugger-unavailable",
                                          "helper-unavailable"}
                        .contains(code),
                "every logged code belongs to the fixed diagnostic set");
        ++count;
    }
    require(count <= 17, "rapid event and failure bursts produce bounded log output");
    replacement.update(false, false, 0, false, 104);
    close(peer);
}
// The bridge keeps only its latest 32 events. Events that rotated out while the
// keyboard was not reading leave a gap in their numbers, which is logged.
void lost_bridge_events_are_logged() {
    std::ostringstream output;
    struct Capture {
        std::streambuf* previous;
        explicit Capture(std::ostream& out) : previous(std::cout.rdbuf(out.rdbuf())) {}
        ~Capture() { std::cout.rdbuf(previous); }
    } capture(output);
    Local local;
    int peer = -1;
    NativeReplacement replacement(local, -1, [&] {
        int pair[2];
        require(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair) == 0,
                "lost-event fixture socketpair");
        peer = pair[1];
        return pair[0];
    });
    replacement.update(true, false, 0, false, 200);
    auto state = [&](double now, const std::string& events) {
        put(peer, R"({"op":"state","version":1,"events":)" + events + "}");
        replacement.poll(now);
    };
    state(200,
          R"([{"id":1,"request":2,"code":"begin"},{"id":2,"request":2,"code":"PRIVATE_SENTINEL"}])");
    state(200.1, R"([{"id":3,"request":2,"code":"acknowledged"}])");
    require(output.str().find("events-lost") == std::string::npos,
            "consecutive events, unknown codes included, are no gap");
    state(200.2, R"([{"id":40,"request":3,"code":"begin"}])");
    require(output.str().find("[native-replacement] events-lost\n") != std::string::npos &&
                output.str().find("[native-replacement] begin request=3") != std::string::npos,
            "a gap is logged and the events after it are still handled");
    replacement.update(false, false, 0, false, 201);
    close(peer);
}
// The bridge's status codes describe its Steam interface, not a request: the
// source each install uses, and a notification that differed from the store.
void status_codes_are_logged_without_a_request() {
    std::ostringstream output;
    struct Capture {
        std::streambuf* previous;
        explicit Capture(std::ostream& out) : previous(std::cout.rdbuf(out.rdbuf())) {}
        ~Capture() { std::cout.rdbuf(previous); }
    } capture(output);
    Local local;
    int peer = -1;
    NativeReplacement replacement(local, -1, [&] {
        int pair[2];
        require(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair) == 0,
                "status-code fixture socketpair");
        peer = pair[1];
        return pair[0];
    });
    replacement.update(true, false, 0, false, 300);
    auto state = [&](double now, const std::string& events) {
        put(peer, R"({"op":"state","version":1,"events":)" + events + "}");
        replacement.poll(now);
    };
    state(300, "[]"); // The first state logs "available".
    int id = 0;
    for (const std::string code :
         {"status-store", "status-notification", "status-shape-dispatch-undefined",
          "status-differs-key-closed", "status-arguments-0", "status-order-bridge-first",
          "status-order-steam-first"}) {
        const auto before = output.str();
        ++id;
        state(300 + 2 * id,
              R"([{"id":)" + std::to_string(id) + R"(,"request":1,"code":")" + code + R"("}])");
        require(output.str() == before + "[native-replacement] " + code + "\n",
                (code + " is logged without a request").c_str());
    }
    replacement.update(false, false, 0, false, 310);
    close(peer);
}
// A key held in a Steam field when the helper fails: releasing it afterwards
// has no helper to reach, and must not replace the reason the helper gave.
void failure_reason_survives_a_late_release() {
    Local local;
    int pair[2];
    require(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair) == 0, "release socketpair");
    NativeReplacement replacement(local, pair[0]);
    activate(pair[1], replacement);
    replacement.update(true, false, 0, false, 10.05); // enabled while the helper is connected
    take(pair[1]);                                    // its frame
    replacement.send(KEY_BACKSPACE, 1);
    take(pair[1]); // the key, held in the Steam field
    put(pair[1], R"({"op":"unavailable","reason":"steam-incompatible"})");
    replacement.poll(10.2);
    const auto reason = replacement.unavailable_reason();
    require(reason.key == "replacement.steam-incompatible", "the helper's reason is shown");
    replacement.send(KEY_BACKSPACE, 0);
    replacement.update(true, false, 0, true, 10.3);
    require(replacement.unavailable_reason() == reason,
            "a release or fallback with no helper keeps the helper's own reason");
    close(pair[1]);
}
void named_key_repeats() {
    Local local;
    int pair[2];
    require(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair) == 0, "repeat socketpair");
    {
        NativeReplacement replacement(local, pair[0]);
        activate(pair[1], replacement);
        const auto read_id = [&](const char* kind, int value) {
            auto* message = json_tokener_parse(take(pair[1]).c_str());
            require(std::string(json_object_get_string(json_object_object_get(message, "op"))) == kind,
                    "key operation");
            if (value) {
                require(json_object_get_int(json_object_object_get(message, "value")) == value,
                        "key distinguishes initial press from repeat");
            }
            const auto id = json_object_get_uint64(json_object_object_get(message, "id"));
            json_object_put(message);
            return id;
        };
        const auto empty = [&] {
            char byte;
            require(recv(pair[1], &byte, 1, MSG_DONTWAIT) < 0 && errno == EAGAIN,
                    "unacknowledged repeats do not accumulate");
        };
        const auto ack = [&](std::uint64_t id) {
            put(pair[1], "{\"op\":\"key-result\",\"id\":" + std::to_string(id) + ",\"ok\":true}");
            replacement.poll(10.1);
        };
        replacement.send(KEY_BACKSPACE, 1);
        const auto first = read_id("key", 1);
        for (int i = 0; i < 10; ++i) {
            replacement.send(KEY_BACKSPACE, 2);
        }
        empty();
        ack(first);
        replacement.send(KEY_BACKSPACE, 2);
        require(read_id("key", 2) == first, "repeat belongs to its initial hold");
        replacement.send(KEY_BACKSPACE, 2);
        empty();
        replacement.route(false); // App cancellation releases through the original hold.
        replacement.send(KEY_BACKSPACE, 0);
        require(read_id("key-up", 0) == first && local.keys.empty(),
                "route change releases remote hold");
        replacement.route(true);
        replacement.send(KEY_BACKSPACE, 1);
        const auto second = read_id("key", 1);
        require(second != first, "separate rapid clicks have distinct identities");
        ack(first);
        replacement.send(KEY_BACKSPACE, 2);
        empty();
        ack(second);
        replacement.send(KEY_LEFTCTRL, 1);
        replacement.send(KEY_BACKSPACE, 2);
        empty();
        replacement.send(KEY_LEFTCTRL, 0);
        replacement.send(KEY_BACKSPACE, 2);
        require(read_id("key", 2) == second, "remote repeat resumes after modifier release");
        ack(second);
        put(pair[1],
            R"({"op":"state","version":1,"request":3,"open":true,"eligible":true,"active":true})");
        replacement.poll(10.2);
        replacement.send(KEY_BACKSPACE, 2);
        empty();
        close(pair[1]);
        replacement.send(KEY_BACKSPACE, 0);
        require(!replacement.state().available && replacement.take_input_reset(),
                "a lost release withdraws the helper instead of leaving repeats live");
    }
}
// Shift+Enter is a paragraph break only where the retained Steam field is a
// textarea; everywhere else it stays an unsupported shortcut.
void paragraph_breaks() {
    Local local;
    int pair[2];
    require(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair) == 0, "paragraph socketpair");
    {
        NativeReplacement replacement(local, pair[0]);
        const auto state = [&](int request, bool multiline) {
            put(pair[1], R"({"op":"state","version":1,"request":)" + std::to_string(request) +
                             R"(,"open":true,"eligible":true,"active":true,"multiline":)" +
                             (multiline ? "true" : "false") + "}");
            replacement.poll(10);
            replacement.route(true);
        };
        const auto read = [&](const char* kind, int value, const char* text) {
            auto* message = json_tokener_parse(take(pair[1]).c_str());
            require(std::string(json_object_get_string(json_object_object_get(message, "op"))) == kind &&
                        json_object_get_int(json_object_object_get(message, "value")) == value &&
                        std::string(json_object_get_string(json_object_object_get(message, "text"))) ==
                            text,
                    "paragraph break key packet");
            const auto id = json_object_get_uint64(json_object_object_get(message, "id"));
            json_object_put(message);
            return id;
        };
        const auto empty = [&](const char* message) {
            char byte;
            require(recv(pair[1], &byte, 1, MSG_DONTWAIT) < 0 && errno == EAGAIN, message);
        };
        state(2, true);
        require(replacement.state().multiline, "multiline session metadata");
        require(replacement.deliver_key(KEY_LEFTSHIFT, 1) == Delivery::Success,
                "Shift in a multiline field is held without a packet");
        empty("Shift alone sends nothing to Steam");
        require(replacement.deliver_key(KEY_ENTER, 1) == Delivery::Waiting, "Shift+Enter is delivered");
        const auto id = read("key", 1, "ShiftEnter");
        put(pair[1], "{\"op\":\"key-result\",\"id\":" + std::to_string(id) + ",\"ok\":true}");
        replacement.poll(10.1);
        require(replacement.deliver_key(KEY_ENTER, 1) == Delivery::Success, "Shift+Enter acknowledged");
        replacement.send(KEY_ENTER, 2);
        require(read("key", 2, "ShiftEnter") == id, "a held paragraph break repeats as itself");
        replacement.send(KEY_ENTER, 0);
        replacement.send(KEY_LEFTSHIFT, 0);
        require(take(pair[1]).find("key-up") != std::string::npos, "paragraph break release");
        replacement.send(KEY_ENTER, 1);
        read("key", 1, "Enter");
        replacement.send(KEY_ENTER, 0);
        take(pair[1]);
        replacement.send(KEY_LEFTSHIFT, 1);
        replacement.send(KEY_TAB, 1);
        replacement.send(KEY_TAB, 0);
        replacement.send(KEY_LEFTCTRL, 1);
        replacement.send(KEY_ENTER, 1);
        replacement.send(KEY_ENTER, 0);
        replacement.send(KEY_LEFTCTRL, 0);
        replacement.send(KEY_LEFTSHIFT, 0);
        empty("Shift+Tab and Ctrl+Shift+Enter stay unsupported in a multiline field");
        require(replacement.take_unsupported_control(), "other shifted controls show the notice");
        state(3, false);
        require(replacement.deliver_key(KEY_LEFTSHIFT, 1) == Delivery::Failure &&
                    replacement.take_unsupported_control(),
                "a single-line field keeps refusing Shift");
        replacement.send(KEY_ENTER, 1);
        replacement.send(KEY_ENTER, 0);
        replacement.send(KEY_LEFTSHIFT, 0);
        empty("a single-line field never receives a paragraph break");
        require(local.keys.empty(), "paragraph breaks never reach the local sink");
    }
    close(pair[1]);
}
struct Deferred : Local {
    bool pending{}, done{}, success{};
    std::string held;
    int deliveries{};
    bool commit_text(const std::string& value) override {
        if (pending) {
            if (value != held || !done) {
                return false;
            }
            pending = false;
            return success;
        }
        held = value;
        pending = true;
        done = false;
        ++deliveries;
        return false;
    }
    bool text_pending() const override { return pending; }
    void cancel_text() override { pending = false; }
};
void app_commit() {
    Deferred sink;
    Options options;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.config_dir =
        fs::temp_directory_path() / ("framekeyboard-bridge-test-" + std::to_string(getpid()));
    fs::remove_all(options.config_dir);
    {
        App app(options, sink);
        auto press = [&](const std::string& action, double now) {
            const auto view = app.view();
            for (int y = 96; y < panel_height; y += 4) {
                for (int x = 0; x < panel_width; x += 4) {
                    const auto* key = app.renderer.hit_key(view, x, y);
                    if (!key || key->action != action) {
                        continue;
                    }
                    const bool accepted = app.down(1, x, y, now);
                    if (accepted) {
                        require(app.pointer_pressed(1), "accepted queued key owns its pressed visual");
                    }
                    app.up(1, x, y);
                    return accepted;
                }
            }
            throw std::runtime_error("fixture key missing");
        };
        require(!app.replace_native_keyboard(), "replacement defaults off");
        // Further apart than a double tap, which would lock it instead.
        require(press("AltLeft", .2) && press("AltLeft", .7), "tap and unlatch Left Alt");
        require(sink.keys.empty() && sink.deliveries == 0 && !app.take_native_fallback(),
                "Left Alt alone emits no input and does not request native fallback");
        require(press("KeyA", 1) && sink.held == "a", "App queues printable Unicode");
        require(press("KeyB", 1.1) && sink.deliveries == 1,
                "another key is accepted without overtaking pending text");
        sink.done = true;
        sink.success = false;
        app.tick(1.2);
        press("Enter", 1.3);
        require(sink.deliveries == 2 && sink.held == "a", "failure preserves text for explicit retry");
        sink.done = sink.success = true;
        app.tick(1.4);
        require(sink.pending && sink.held == "b", "one retry preserves the queued character too");
        sink.done = true;
        app.tick(1.45);
        require(!sink.pending && press("KeyB", 1.5) && sink.held == "b",
                "acknowledgement unlocks next text");
        require(press("KeyC", 1.6), "queued character accepted before target cancellation");
        app.cancel();
        require(!sink.pending, "target cancellation invalidates deferred text");
        const auto view = app.view();
        for (int y = 96; y < panel_height; y += 4) {
            bool found = false;
            for (int x = 0; x < panel_width; x += 4) {
                const auto* key = app.renderer.hit_key(view, x, y);
                if (!key || key->action != "KeyA") {
                    continue;
                }
                require(app.down(2, x, y, 2), "held printable key starts async commit");
                sink.done = sink.success = true;
                app.tick(2.1);
                const int before = sink.deliveries;
                app.tick(2.6);
                require(sink.pending && sink.deliveries == before + 1 && sink.held == "a",
                        "held printable key repeats without losing async commit ownership");
                app.up(2, x, y);
                sink.done = sink.success = true;
                app.tick(2.7);
                require(!sink.pending, "final repeat acknowledgement is consumed after release");
                found = true;
                break;
            }
            if (found) {
                break;
            }
        }
        require(press("KeyA", 3) && press("KeyB", 3.1), "hide fixture has pending and queued text");
        const auto before_hide = sink.deliveries;
        app.set_interaction_active(false);
        sink.done = true;
        app.tick(3.2);
        require(!sink.pending && sink.deliveries == before_hide,
                "hiding discards queued output before any late result can deliver it");
        app.set_interaction_active(true);
        app.apply({"en-us-full", "ja-romaji", "graphite"});
        require(press("KeyA", 4) && press("Enter", 4.1) && app.view().preedit.empty(),
                "accepted IME commit transfers preedit to the controller");
        require(press("KeyA", 4.2) && app.view().preedit == "あ",
                "new local preedit can start while the previous commit waits");
        sink.done = true;
        sink.success = false;
        app.tick(4.3);
        const auto before_retry = sink.deliveries;
        require(press("Enter", 4.4) && sink.deliveries == before_retry + 1 && app.view().preedit == "あ",
                "retrying earlier IME text never consumes identical newly typed preedit");
        sink.done = sink.success = true;
        app.tick(4.5);
        require(press("Enter", 4.6) && sink.deliveries == before_retry + 2 && app.view().preedit.empty(),
                "new preedit remains independently available after retry");
        app.cancel();
    }
    fs::remove_all(options.config_dir);
}
void handoff_status() {
    const auto directory =
        fs::temp_directory_path() / ("framekeyboard-handoff-tests-" + std::to_string(getpid()));
    fs::remove_all(directory);
    Settings settings;
    settings.replace_native_keyboard = true;
    save_settings(directory, settings);
    Options options;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.config_dir = directory;
    struct Availability : Local {
        bool ready{true}, text_ready{true};
        bool pump() override { return ready; }
        bool text_available() override { return text_ready; }
    } sink;
    {
        App app(options, sink);
        ReplacementPresentation presentation;
        NativeReplacement::State state{2, true, true, false, true};
        presentation.update(true, state);
        app.set_interaction_active(presentation.interactive());
        require(presentation.show() && app.replacement_ready(), "handoff prepares a ready panel");
        require(app.view().status.empty(), "healthy handoff must not flash a typing-disabled warning");
        std::optional<std::pair<double, double>> point;
        const auto view = app.view();
        for (int y = 96; y < panel_height && !point; y += 4) {
            for (int x = 0; x < panel_width; x += 4) {
                const auto* key = app.renderer.hit_key(view, x, y);
                if (key && key->action == "KeyA") {
                    point = {x, y};
                    break;
                }
            }
        }
        require(point.has_value(), "handoff fixture key exists");
        const auto [x, y] = *point;
        require(!app.down(1, x, y, 1) && sink.keys.empty() && sink.text.empty(),
                "quiet handoff still blocks input before acknowledgement");
        state.active = true;
        presentation.update(true, state);
        app.set_interaction_active(presentation.interactive());
        require(app.view().status.empty() && app.down(1, x, y, 2),
                "acknowledged handoff enables typing without changing the notice");
        app.up(1, x, y);
        require(sink.text == std::vector<std::string>{"a"}, "typing resumes after acknowledgement");
        state = {state.request + 1, false, false, false, true, false};
        presentation.update(true, state);
        app.set_interaction_active(presentation.interactive());
        require(!presentation.show() && !presentation.interactive() && !presentation.remote(),
                "cleared Steam targets hide the managed panel without selecting local input");
        require(!app.down(1, x, y, 2.1) && sink.keys.empty() &&
                    sink.text == std::vector<std::string>{"a"},
                "field loss cannot deliver text or controls into the focused local receiver");
        app.set_interaction_active(false);
        sink.ready = false;
        app.tick(3);
        require(app.view().status.starts_with("Keyboard connection lost."),
                "a real backend failure remains visible during the handoff");
        require(app.view().status.find("Settings > Quit Full Keyboard") != std::string::npos,
                "unrecoverable resident failure explains how to exit the instance");
        sink.ready = true;
        sink.text_ready = false;
        app.tick(4);
        require(app.view().status.starts_with("Text delivery unavailable."),
                "missing text transport still shows the typing warning");
        app.paint(4);
        sink.text_ready = true;
        require(app.tick(5) && app.view().status.empty(),
                "transport recovery repaints the warning while input remains paused");
        require(!app.down(1, x, y, 5), "recovery cannot bypass the handoff input gate");
        app.report_status(ui("status.native-grip-unavailable"));
        require(app.view().status == "Native grip unavailable; use Recenter to recover the keyboard.",
                "handoff preserves explicit errors");
    }
    {
        Options disabled = options;
        disabled.start_enabled = false;
        App app(disabled, sink);
        app.set_interaction_active(false);
        require(app.view().status.starts_with("Typing disabled:"),
                "an input-disabled launch still shows its warning");
    }
    {
        options.mode = Mode::Preview;
        options.input = InputBackend::None;
        options.start_enabled = false;
        App app(options, sink);
        app.set_interaction_active(false);
        require(app.view().status.starts_with("Preview only:"), "preview retains its input notice");
    }
    fs::remove_all(directory);
}
void dictation_hold() {
    ReplacementPresentation view;
    view.update(true, {2, true, true, true, true});
    require(view.show() && view.interactive() && view.remote(), "a Steam field shows the panel");
    view.hold(true);
    view.update(true, {2, false, false, false, true});
    require(view.show() && view.interactive() && !view.remote() && view.held_without_field(),
            "dictation keeps the panel after the field closes, with nothing routed to Steam");
    view.update(true, {3, true, true, false, true});
    require(view.show() && !view.interactive() && !view.held_without_field(),
            "a new field takes over through the usual handoff");
    view.update(true, {3, true, true, true, true});
    require(view.interactive() && view.remote(), "and receives the text once Steam acknowledges it");
    view.update(true, {3, false, false, false, true});
    view.hold(false);
    require(!view.show() && !view.interactive(), "without dictation the closed field hides the panel");
    view.hold(true);
    view.update(true, {4, true, true, true, true});
    view.fallback();
    require(!view.show() && !view.held_without_field(),
            "the stock keyboard's fallback wins over the hold");
    view.update(true, {4, false, false, false, true});
    require(view.show() && view.held_without_field() && !view.remote(),
            "once Steam's keyboard closes that request, an editor with text holds the panel again");
}
void resident_visibility() {
    {
        ReplacementPresentation background(true);
        background.update(true, {});
        require(!background.show() && !background.interactive(),
                "boot remains hidden before bridge readiness");
        background.update(true, {1, false, false, false, true});
        require(!background.show(), "bridge readiness does not summon a boot resident");
        background.update(true, {2, true, true, false, true});
        require(background.show() && !background.interactive(),
                "a native request reveals the boot resident");
        background.update(true, {2, true, true, true, true});
        require(background.interactive(), "boot resident follows ordinary takeover readiness");
        background.dismiss();
        background.update(true, {3, false, false, false, true});
        require(!background.show(), "boot resident dismisses normally");
        background.summon();
        require(background.show(), "manual relaunch can summon a boot resident");
        ReplacementPresentation unavailable(true);
        unavailable.update(true, {});
        unavailable.summon();
        require(unavailable.show(), "manual launch reaches Settings even if the bridge is unavailable");
    }
    ReplacementPresentation view;
    NativeReplacement::State state{1, false, false, false, true};
    view.update(true, state);
    require(view.show(), "first launch can show the manual panel");
    view.dismiss();
    view.update(true, state);
    require(!view.show() && !view.interactive(), "manual X remains hidden while resident");
    state = {2, true, true, false, true};
    view.update(true, state);
    require(view.show() && !view.interactive(), "native summon prepares the hidden resident panel");
    state.active = true;
    view.update(true, state);
    require(view.interactive() && view.remote(), "acknowledged summon enables session input");
    state.local = true;
    view.update(true, state);
    require(view.show() && view.interactive() && !view.remote(),
            "Gamescope takeover uses local libei and Unicode rather than Steam's field manager");
    state.local = false;
    view.update(true, state);
    view.dismiss();
    view.update(true, state);
    require(!view.show() && !view.remote(), "X cannot reopen the still-cached native request");
    state = {3, false, false, false, true};
    view.update(true, state);
    require(!view.show(), "native close acknowledgement keeps the resident panel hidden");
    state = {4, true, true, false, true};
    view.update(true, state);
    require(view.show(), "a later native request reopens ours without relaunch");
    view.dismiss();
    view.update(true, {});
    require(!view.show(), "helper loss cannot reopen a dismissed manual panel");
    view.update(true, {1, false, false, false, true});
    view.summon();
    require(view.show() && view.interactive(), "manual relaunch can reach Settings while resident");
    view.dismiss();
    view.update(false, state);
    require(view.show() && view.interactive() && !view.remote(),
            "disable returns to ordinary app behavior");
    view.update(true, {5, true, false, false, true});
    require(!view.show(), "unknown requests stay native");
}
void idle_wakeups() {
    require(native_guard_poll_ms(true, false) == 25 && native_guard_poll_ms(false, true) == 25,
            "armed or restored guards keep their short deadline/event timer");
    require(native_guard_poll_ms(false, false) == 250, "an idle guard does not wake at 40 Hz");
    require(native_guard_poll_ms(false, true, false, 1) == 25,
            "a restore waits closely for its keyboard to open");
    require(native_guard_poll_ms(false, true, true, 1) == 250 &&
                native_guard_poll_ms(false, true, true, 60) == 250,
            "an open restored keyboard is watched for its close at the idle pace");
    require(native_guard_poll_ms(true, true, true, 60) == 25,
            "arming during a restored keyboard keeps the short deadline timer");
    require(native_guard_poll_ms(false, true, false, native_guard_open_wait + 1) == 250,
            "an open report that never comes leaves the guard watching at the idle pace");

    using namespace std::chrono;
    WatchdogSchedule schedule;
    {
        // Disabled: block until enabled, regardless of the period.
        std::stop_source stop;
        auto waiting = std::async(std::launch::async,
                                  [&] { return schedule.wait(stop.get_token(), milliseconds(1)); });
        require(waiting.wait_for(milliseconds(150)) == std::future_status::timeout,
                "disabled watchdog does not poll");
        schedule.set_enabled(true);
        require(waiting.wait_for(seconds(2)) == std::future_status::ready && waiting.get(),
                "enabling replacement wakes the watchdog");
    }
    {
        // Enabled: wait one period, then tick again.
        std::stop_source stop;
        const auto started = steady_clock::now();
        require(schedule.wait(stop.get_token(), milliseconds(30)), "enabled watchdog keeps ticking");
        require(steady_clock::now() - started >= milliseconds(25), "enabled watchdog keeps its period");
    }
    schedule.set_enabled(false);
    for (const milliseconds period : {milliseconds(1), milliseconds(seconds(60))}) {
        // Shutdown interrupts both a disabled block and a long enabled period.
        schedule.set_enabled(period == seconds(60));
        std::stop_source stop;
        auto waiting =
            std::async(std::launch::async, [&] { return schedule.wait(stop.get_token(), period); });
        std::this_thread::sleep_for(milliseconds(20));
        stop.request_stop();
        require(waiting.wait_for(seconds(2)) == std::future_status::ready && !waiting.get(),
                "stop ends the watchdog wait");
    }
}
void tracking_recovery() {
    TrackingReadiness tracking;
    ReplacementPresentation view;
    require(!tracking.should_sample(true, false, false, 0),
            "idle resident does not poll tracking without a request or tracking loss");
    view.update(true, {2, true, true, true, true, true});
    require(tracking.should_sample(true, view.show(), true, 10), "visible replacement checks tracking");
    tracking.sampled(false, 10);
    // A lost pose withdraws readiness. The lease expires and native takes over.
    view.update(true, {3, false, false, false, true});
    require(tracking.waiting() && !view.show(), "tracking loss survives native fallback");
    require(!tracking.should_sample(true, view.show(), false, 10.1),
            "hidden recovery retains the bounded tracking cadence");
    require(!tracking.should_sample(false, view.show(), false, 11),
            "closed dashboard does not poll tracking");
    require(tracking.should_sample(true, view.show(), false, 11),
            "hidden replacement still checks whether tracking recovered after lease expiry");
    tracking.sampled(false, 11);
    require(tracking.waiting(), "another invalid pose cannot restore readiness");
    require(tracking.should_sample(true, view.show(), false, 11.25),
            "hidden replacement keeps checking after another invalid pose");
    tracking.sampled(true, 11.25);
    require(!tracking.waiting() && !view.show() && !view.interactive(),
            "valid tracking restores readiness without reopening the expired request");
    view.update(true, {4, true, true, false, true, true});
    require(view.show() && !view.interactive(), "fresh summon still needs acknowledgement");
    view.update(true, {4, true, true, true, true, true});
    require(view.interactive(), "a new request can type after tracking recovers");
    for (bool fallback : {false, true}) {
        ReplacementPresentation hidden;
        hidden.update(true, {5, true, true, true, true, true});
        if (fallback) {
            hidden.fallback();
        } else {
            hidden.dismiss();
        }
        tracking.sampled(false, 12);
        require(tracking.should_sample(true, hidden.show(), false, 13),
                "dismissal and explicit fallback allow tracking recovery");
        tracking.sampled(true, 13);
        require(!hidden.show() && !hidden.interactive(),
                "tracking recovery preserves dismissal and explicit native fallback");
    }
    tracking.sampled(false, 20);
    require(!tracking.should_sample(true, true, false, 20.1), "hidden checks remain throttled");
    tracking.request_sample();
    require(tracking.should_sample(true, true, false, 20.1) && tracking.waiting(),
            "recenter can request an immediate check without inventing a valid pose");
}
// Switching to external JIS during a replaced request must keep our panel: it
// reports ready, blocks typing and explains why, instead of handing back to Steam.
void external_jis_keeps_panel() {
    const auto directory =
        fs::temp_directory_path() / ("framekeyboard-jis-tests-" + std::to_string(getpid()));
    fs::remove_all(directory);
    Settings settings;
    settings.replace_native_keyboard = true;
    save_settings(directory, settings);
    Options options;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.config_dir = directory;
    Local sink;
    App app(options, sink);
    app.set_replacement_available(true);
    app.set_native_session(true);
    app.tick(1);
    require(app.replacement_ready(), "an ordinary profile serves the request");
    app.apply({"ja-jis-full", "ja-jis", "graphite"});
    app.tick(2);
    require(app.replacement_ready(), "external JIS keeps the replaced request on our panel");
    require(app.view().status == "External JIS cannot type into this request. Choose another language.",
            "the panel explains why it cannot type");
    const auto view = app.view();
    for (int y = 96; y < panel_height; y += 4) {
        for (int x = 0; x < panel_width; x += 4) {
            if (const auto* key = app.renderer.hit_key(view, x, y); key && key->action == "KeyA") {
                app.down(0, x, y, 3);
                app.up(0, x, y);
                y = panel_height;
                break;
            }
        }
    }
    require(sink.keys.empty() && sink.text.empty(), "external JIS sends nothing into the request");
    app.set_native_session(false);
    app.tick(4);
    require(app.view().status != "External JIS cannot type into this request. Choose another language.",
            "the notice belongs to replaced requests only");
    fs::remove_all(directory);
}
void resident_close() {
    const auto directory =
        fs::temp_directory_path() / ("framekeyboard-resident-tests-" + std::to_string(getpid()));
    fs::remove_all(directory);
    Settings settings;
    settings.replace_native_keyboard = true;
    save_settings(directory, settings);
    Options options;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.config_dir = directory;
    Local sink;
    auto has = [](App& app, const std::string& id) {
        for (const auto& c : app.view().controls) {
            if (c.id == id) {
                return true;
            }
        }
        return false;
    };
    auto click = [](App& app, const std::string& id) {
        // The Integration card is cut off at the right until the row scrolls.
        const auto shown = app.view();
        if (std::none_of(shown.controls.begin(), shown.controls.end(),
                         [&](const Control& c) { return c.id == id; })) {
            app.move(3, 800, 300);
            app.scroll(3, 1000, 0);
            static double now = 100;
            for (int i = 0; i < 40; ++i) {
                app.tick(now += .05);
            }
        }
        for (const auto& c : app.view().controls) {
            if (c.id != id) {
                continue;
            }
            const auto r = c.bounds;
            app.down(3, r.x + r.width / 2, r.y + r.height / 2, 1);
            app.up(3, r.x + r.width / 2, r.y + r.height / 2);
            return;
        }
        throw std::runtime_error("resident fixture control missing");
    };
    {
        App app(options, sink);
        auto hold = [&](const std::string& action, unsigned pointer) {
            const auto view = app.view();
            for (int y = 96; y < panel_height; y += 4) {
                for (int x = 0; x < panel_width; x += 4) {
                    const auto* key = app.renderer.hit_key(view, x, y);
                    if (key && key->action == action) {
                        require(app.down(pointer, x, y, 1), "resident fixture key accepted");
                        return;
                    }
                }
            }
            throw std::runtime_error("resident fixture key missing");
        };
        require(!has(app, "quit"), "Quit is absent from the main toolbar");
        hold("ControlLeft", 1);
        hold("KeyC", 2);
        click(app, "close");
        require(!app.quitting() && app.take_dismissal() && !app.take_dismissal(),
                "replacement X dismisses once without exiting");
        require(app.replacement_ready(),
                "a dismissed resident retains backend readiness for new summons");
        require(sink.keys ==
                    std::vector<std::pair<int, int>>{
                        {KEY_LEFTCTRL, 1}, {KEY_C, 1}, {KEY_C, 0}, {KEY_LEFTCTRL, 0}},
                "dismissal releases both controllers through the original input gate");
        app.summon();
        app.set_interaction_active(true);
        app.show_settings();
        require(has(app, "quit"), "Quit is available in Settings while replacement is enabled");
        app.set_replacement_available(true);
        app.set_native_session(true);
        app.paint(1);
        app.renderer.write_png("/tmp/framekeyboard-resident-settings.png");
        click(app, "quit");
        require(app.quitting() && !app.take_dismissal(), "Settings Quit exits the resident app");
    }
    settings.replace_native_keyboard = false;
    save_settings(directory, settings);
    {
        App app(options, sink);
        app.show_settings();
        require(!has(app, "quit"), "Quit is absent with replacement disabled");
        click(app, "replace-native-keyboard");
        require(!has(app, "quit"), "pending enable does not expose Quit before Apply");
        click(app, "apply");
        app.show_settings();
        require(has(app, "quit"), "applied enable exposes Settings Quit");
        click(app, "replace-native-keyboard");
        require(has(app, "quit"), "pending disable retains Quit until Apply");
        click(app, "apply");
        app.show_settings();
        require(!has(app, "quit"), "applied disable removes Settings Quit");
        app.back();
        click(app, "close");
        require(app.quitting() && !app.take_dismissal(), "ordinary X retains its quit behavior");
    }
    settings.replace_native_keyboard = true;
    save_settings(directory, settings);
    {
        Options preview = options;
        preview.mode = Mode::Preview;
        preview.input = InputBackend::None;
        preview.start_enabled = false;
        App app(preview, sink);
        app.show_settings();
        require(!has(app, "quit"), "desktop preview does not enter resident replacement mode");
        app.back();
        click(app, "close");
        require(app.quitting() && !app.take_dismissal(),
                "preview X still exits with a saved replacement preference");
    }
    fs::remove_all(directory);
}
void unavailable_reasons() {
    const auto directory =
        fs::temp_directory_path() / ("framekeyboard-reason-tests-" + std::to_string(getpid()));
    Settings settings;
    settings.replace_native_keyboard = true;
    save_settings(directory, settings);
    Options options;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.config_dir = directory;
    Local local;
    {
        App app(options, local);
        app.show_settings();
        for (const auto& [code, key, message] :
             std::vector<std::tuple<std::string, std::string, std::string>>{
                 {"debugger-unavailable", "replacement.debugger-unavailable",
                  "Steam debugger is unavailable."},
                 {"debugger-blocked", "replacement.debugger-blocked",
                  "Local Steam debugger access is blocked."},
                 {"steam-incompatible", "replacement.steam-incompatible",
                  "Steam keyboard interfaces are incompatible."},
                 {"install-timeout", "replacement.install-timeout",
                  "Steam keyboard bridge installation timed out."},
                 {"reply-timeout", "replacement.reply-timeout", "Steam debugger stopped responding."},
                 {"replacement-busy", "replacement.busy", "Another keyboard replacement is active."},
                 {"connection-lost", "replacement.connection-lost", "Replacement connection was lost."},
                 {"private fixture", "replacement.helper-unavailable",
                  "Replacement helper is unavailable."}}) {
            int pair[2];
            require(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair) == 0,
                    "failure reason fixture socketpair");
            NativeReplacement replacement(local, pair[0]);
            put(pair[1], "{\"op\":\"unavailable\",\"reason\":\"" + code + "\"}");
            close(pair[1]); // The last status must survive helper EOF.
            replacement.poll(1);
            require(!replacement.state().available && replacement.unavailable_reason().key == key,
                    "unavailable metadata maps only to fixed user-facing reasons");
            app.dirty = false;
            app.set_replacement_available(false, replacement.unavailable_reason());
            require(app.dirty && app.view().status == message + " Steam keyboard remains available.",
                    "a changed unavailable reason repaints Settings without changing availability");
            require(app.view().status.find("private fixture") == std::string::npos,
                    "unrecognized helper text is never displayed");
        }
        app.set_replacement_available(true);
        require(app.view().status.empty(), "restored availability clears the failure notice");
    }
    fs::remove_all(directory);
}
void slow_work_allowance() {
    const auto directory =
        fs::temp_directory_path() / ("framekeyboard-slow-work-" + std::to_string(getpid()));
    Options options;
    options.config_dir = directory;
    NullSink sink;
    {
        App app(options, sink);
        require(app.slow_work_deadline() == 0, "ordinary frames have no slow-work allowance");
        const auto before = monotonic_seconds();
        app.apply({});
        const auto deadline = app.slow_work_deadline();
        require(deadline >= before + 30 && deadline <= monotonic_seconds() + 30,
                "profile activation grants a bounded deadline");
        app.flush_settings();
        app.reload();
        require(app.slow_work_deadline() == deadline,
                "nested or repeated storage/profile work cannot extend a frame's allowance");
        app.frame_completed();
        require(app.slow_work_deadline() == 0, "only a completed frame clears slow-work state");
        app.flush_settings();
        require(app.slow_work_deadline() > 0, "a storage barrier explicitly declares slow work");
        app.frame_completed();
        app.reload();
        require(app.slow_work_deadline() > 0, "profile reload explicitly declares slow work");
    }
    fs::remove_all(directory);
}
void runtime_wait_allowance() {
    NullSink local;
    NativeReplacement replacement(local);
    replacement.begin_runtime_wait(10);
    require(replacement.runtime_wait_deadline() == 40, "runtime waits get a fixed deadline");
    replacement.begin_runtime_wait(12);
    replacement.end_runtime_wait(15);
    require(replacement.runtime_wait_deadline() == 40, "nested runtime calls keep their outer scope");
    replacement.end_runtime_wait(20);
    require(replacement.runtime_wait_deadline() == 23,
            "returning leaves a short frame-completion margin");
    replacement.begin_runtime_wait(25);
    require(replacement.runtime_wait_deadline() == 40, "repeated calls cannot extend the frame limit");
    replacement.end_runtime_wait(39);
    require(replacement.runtime_wait_deadline() == 40, "completion margin cannot extend the hard limit");
    replacement.frame_completed();
    require(replacement.runtime_wait_deadline() == 0, "completed frames clear runtime wait state");
    replacement.begin_runtime_wait(100);
    require(replacement.runtime_wait_deadline() == 130, "a later frame can wait for runtime recovery");
    replacement.end_runtime_wait(101);
}
} // namespace
int main(int argc, char** argv) {
    try {
        if (argc == 3 && std::string(argv[1]) == "--instance-fixture") {
            VrInstance instance(argv[2]);
            require(instance.is_owner(), "a recovered process must release the instance lock");
            std::cout << "Recovered instance lock acquired.\n";
            return 0;
        }
        if (argc == 3 && (std::string(argv[1]) == "--stalled-main-fixture" ||
                          std::string(argv[1]) == "--runtime-wait-fixture" ||
                          std::string(argv[1]) == "--stopped-runtime-fixture")) {
            VrInstance instance(argv[2]);
            require(instance.is_owner(), "isolated stalled process owns its instance lock");
            NullSink local;
            NativeReplacement replacement(local);
            require(replacement.prepare_watchdog(), "private recovery health pipe");
            std::jthread watchdog([&](std::stop_token stop) {
                while (!stop.stop_requested()) {
                    replacement.watchdog_tick(monotonic_seconds());
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
            });
            replacement.update(true, false, 0, false, monotonic_seconds(), true);
            if (std::string(argv[1]) != "--stalled-main-fixture") {
                replacement.begin_runtime_wait(monotonic_seconds());
                if (std::string(argv[1]) == "--stopped-runtime-fixture") {
                    replacement.watchdog_tick(monotonic_seconds());
                    std::cout << "Runtime wait ready.\n" << std::flush;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(4200));
                replacement.end_runtime_wait(monotonic_seconds());
                replacement.update(true, false, 0, false, monotonic_seconds(), true);
                replacement.frame_completed();
                std::cout << "Main loop resumed after a runtime delay longer than three seconds.\n";
                return 0;
            }
            // The independent watchdog stays live; the main loop never polls or
            // handles recenter again. No Steam, VR or input endpoint is used.
            for (;;) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
        if (argc == 2 &&
            (std::string(argv[1]) == "--steam-unarmed" || std::string(argv[1]) == "--helper-fixture" ||
             std::string(argv[1]) == "--helper-error-fixture")) {
            NullSink local;
            NativeReplacement replacement(local);
            require(replacement.prepare_watchdog(), "private health pipe available");
            const auto start = monotonic_seconds();
            while (monotonic_seconds() - start < 3) {
                const double now = monotonic_seconds();
                replacement.poll(now);
                replacement.watchdog_tick(now);
                replacement.update(true, false, 0, false, now);
                if (std::string(argv[1]) == "--helper-error-fixture") {
                    if (replacement.unavailable_reason().key == "replacement.debugger-blocked") {
                        std::cout << "Exited helper failure reason preserved.\n";
                        return 0;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                }
                if (replacement.state().available) {
                    require(!replacement.state().active, "unarmed bridge must not take over");
                    replacement.update(false, false, 0, false, now);
                    std::cout
                        << (std::string(argv[1]) == "--helper-fixture"
                                ? "Private helper spawn, health pipe and detach passed.\n"
                                : "C++ helper spawn, unarmed Steam handshake and detach passed.\n");
                    return 0;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            throw std::runtime_error("unarmed Steam handshake unavailable: " +
                                     english_text(replacement.unavailable_reason()));
        }
        if (argc == 2 && std::string(argv[1]) == "--helper-adopt-fixture") {
            // The first helper after an in-app update adopts an open native
            // keyboard. A restart, or a start after the window, never does.
            NullSink local;
            NativeReplacement replacement(local);
            require(replacement.prepare_watchdog(), "private health pipe available");
            replacement.adopt_update_handoff(monotonic_seconds() + 30);
            for (int run = 0; run < 3; ++run) {
                if (run == 2) {
                    replacement.adopt_update_handoff(monotonic_seconds() - 1);
                }
                replacement.retry_now(monotonic_seconds());
                const auto start = monotonic_seconds();
                bool available = false;
                while (!available && monotonic_seconds() - start < 3) {
                    const double now = monotonic_seconds();
                    replacement.poll(now);
                    replacement.watchdog_tick(now);
                    replacement.update(true, false, 0, false, now);
                    available = replacement.state().available;
                    if (available) {
                        replacement.update(false, false, 0, false, now);
                    } else {
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    }
                }
                require(available, "fixture helper became available");
            }
            std::cout << "Only the first helper start after an update adopts native.\n";
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--helper-adopt-retry-fixture") {
            // A first helper that fails before it is available, as an install
            // timeout under startup load does, leaves the adoption to its retry.
            NullSink local;
            NativeReplacement replacement(local);
            require(replacement.prepare_watchdog(), "private health pipe available");
            replacement.adopt_update_handoff(monotonic_seconds() + 30);
            const auto start = monotonic_seconds();
            bool available = false;
            while (!available && monotonic_seconds() - start < 6) {
                const double now = monotonic_seconds();
                replacement.poll(now);
                replacement.watchdog_tick(now);
                replacement.retry_now(now); // no 5 s backoff between attempts here
                replacement.update(true, false, 0, false, now);
                available = replacement.state().available;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            require(available, "the retried helper became available");
            replacement.update(false, false, 0, false, monotonic_seconds());
            std::cout << "A failed first helper leaves the adoption to its retry.\n";
            return 0;
        }
        require(argc == 1, "unknown test option");
        update_shutdown();
        hidden_session_wakeup();
        transport();
        stream_keys();
        stream_run_target_change();
        stream_repeat_pace();
        stream_run_replay(true);
        stream_run_replay(false);
        stream_run_after_text();
        stream_estimates_follow_the_client();
        ordered_transport();
        delivered_local_route();
        helper_retry_backoff();
        installation_budget();
        sanitized_diagnostics();
        failure_reason_survives_a_late_release();
        lost_bridge_events_are_logged();
        status_codes_are_logged_without_a_request();
        named_key_repeats();
        paragraph_breaks();
        app_commit();
        handoff_status();
        resident_visibility();
        dictation_hold();
        tracking_recovery();
        idle_wakeups();
        resident_close();
        external_jis_keeps_panel();
        slow_work_allowance();
        unavailable_reasons();
        runtime_wait_allowance();
        std::cout << "Native replacement transport and commit ownership passed.\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}

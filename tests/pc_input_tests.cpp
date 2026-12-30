#include "framekeyboard/app.hpp"
#include "framekeyboard/native_replacement.hpp"
#include "framekeyboard/settings_sync.hpp"
#include "pc/desktop_input.hpp"
#ifdef FRAMEKEYBOARD_TEST_WAYLAND_SERVER
#include "gamescope_text_server.hpp"
#endif
#include <chrono>
#include <cstring>
#include <fstream>
#include <glib.h>
#include <initializer_list>
#include <iostream>
#include <json-c/json.h>
#include <libeis.h>
#include <linux/input-event-codes.h>
#include <memory>
#include <spawn.h>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace {
using namespace framekeyboard;
using namespace std::chrono_literals;
using Input = pc::DesktopInput;
using Keys = std::vector<std::pair<unsigned, bool>>;
void check(bool ok, const char* message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}

// Only a private EIS socket pair; never connect to a desktop bus or open
// an OS input device in this test. No key or text payloads in diagnostics.
struct Receiver {
    const char* layout{"de"};
    const char* variant{""};
    const char* options{""};
    eis* server{eis_new(nullptr)};
    eis_client* client{};
    eis_seat* seat{};
    eis_device* keyboard{};
    eis_device* text{};
    Input::Focus focus{1, true};
    Keys keys;
    std::vector<std::string> commits;
    std::vector<char> order;
    bool closed{};
    int resumed{};
    int connect() {
        check(server && eis_set_flag(server, EIS_FLAG_DEVICE_READY) == 0 &&
                  eis_setup_backend_fd(server) == 0,
              "private EIS setup");
        int fd = eis_backend_fd_add_client(server);
        check(fd >= 0, "private EIS pair");
        return fd;
    }
    void add_keyboard() {
        keyboard = eis_seat_new_device(seat);
        eis_device_configure_capability(keyboard, EIS_DEVICE_CAP_KEYBOARD);
        eis_device_configure_name(keyboard, "Private keyboard");
        auto* context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        xkb_rule_names names{};
        names.layout = layout;
        names.variant = variant;
        names.options = options;
        auto* map = xkb_keymap_new_from_names(context, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
        check(map, "test keymap");
        char* data = xkb_keymap_get_as_string(map, XKB_KEYMAP_FORMAT_TEXT_V1);
        const auto len = std::strlen(data) + 1;
        const int fd = memfd_create("pc-test-map", MFD_CLOEXEC);
        check(fd >= 0 && write(fd, data, len) == static_cast<ssize_t>(len), "keymap fd");
        auto* km = eis_device_new_keymap(keyboard, EIS_KEYMAP_TYPE_XKB, fd, len);
        check(km, "EIS keymap");
        eis_keymap_add(km);
        eis_keymap_unref(km);
        close(fd);
        free(data);
        xkb_keymap_unref(map);
        xkb_context_unref(context);
        eis_device_add(keyboard);
    }
    // libeis replies to a sync when its event is released. Tests may
    // hold one to model feedback delivered over separate host polls.
    using Sync = std::unique_ptr<eis_event, decltype(&eis_event_unref)>;
    Sync dispatch(bool stop_at_sync = false) {
        eis_dispatch(server);
        while (auto* e = eis_get_event(server)) {
            if (stop_at_sync && eis_event_get_type(e) == EIS_EVENT_SYNC) {
                return Sync(e, eis_event_unref);
            }
            switch (eis_event_get_type(e)) {
            case EIS_EVENT_CLIENT_CONNECT:
                client = eis_client_ref(eis_event_get_client(e));
                eis_client_connect(client);
                seat = eis_client_new_seat(client, "isolated");
                eis_seat_configure_capability(seat, EIS_DEVICE_CAP_KEYBOARD);
                eis_seat_configure_capability(seat, EIS_DEVICE_CAP_TEXT);
                eis_seat_add(seat);
                break;
            case EIS_EVENT_SEAT_BIND:
                if (!keyboard && eis_event_get_seat(e) == seat) {
                    check(eis_event_seat_has_capability(e, EIS_DEVICE_CAP_KEYBOARD),
                          "no keyboard binding");
                    check(eis_event_seat_has_capability(e, EIS_DEVICE_CAP_TEXT), "no text binding");
                    add_keyboard();
                    text = eis_seat_new_device(seat);
                    eis_device_configure_name(text, "Private text");
                    eis_device_configure_capability(text, EIS_DEVICE_CAP_TEXT);
                    eis_device_add(text);
                }
                break;
            case EIS_EVENT_DEVICE_READY:
                eis_device_resume(eis_event_get_device(e));
                ++resumed;
                break;
            case EIS_EVENT_KEYBOARD_KEY:
                order.push_back('K');
                keys.emplace_back(eis_event_keyboard_get_key(e), eis_event_keyboard_get_key_is_press(e));
                break;
            case EIS_EVENT_TEXT_UTF8:
                order.push_back('T');
                commits.emplace_back(eis_event_text_get_utf8(e));
                break;
            case EIS_EVENT_CLIENT_DISCONNECT:
                closed = true;
                break;
            default:
                break;
            }
            eis_event_unref(e);
        }
        return Sync(nullptr, eis_event_unref);
    }
    template <class Check> void until(Check done) {
        auto deadline = std::chrono::steady_clock::now() + 3s;
        while (std::chrono::steady_clock::now() < deadline) {
            dispatch();
            if (done()) {
                return;
            }
            std::this_thread::sleep_for(1ms);
        }
        throw std::runtime_error("private receiver timeout");
    }
    void ready(Input& input) {
        until([&] { return input.pump(); });
        check(input.text_available(), "UTF-8 unavailable");
        input.take_input_reset();
    }
    ~Receiver() {
        if (keyboard) {
            eis_device_unref(keyboard);
        }
        if (text) {
            eis_device_unref(text);
        }
        if (seat) {
            eis_seat_unref(seat);
        }
        if (client) {
            eis_client_unref(client);
        }
        eis_unref(server);
    }
};

#ifdef FRAMEKEYBOARD_TEST_WAYLAND_SERVER
void nested_gamescope() {
    struct Temp {
        std::string path = "/tmp/fullkeyboard-game-XXXXXX";
        const char* old = std::getenv("XDG_RUNTIME_DIR");
        std::string previous = old ? old : "";
        Temp() {
            check(mkdtemp(path.data()) && !setenv("XDG_RUNTIME_DIR", path.c_str(), 1),
                  "temporary runtime");
        }
        ~Temp() {
            if (previous.empty()) {
                unsetenv("XDG_RUNTIME_DIR");
            } else {
                setenv("XDG_RUNTIME_DIR", previous.c_str(), 1);
            }
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    } tmp;
    TextServer game(fs::path(tmp.path) / "gamescope-3");
    // An old Compatibility request cannot authorize either hex entry or
    // a new IME submission when the user returns to Automatic.
    for (const bool verified : {false, true}) {
        for (const bool delayed : {false, true}) {
            Receiver pending;
            pending.focus.app = "gamescope";
            pending.focus.gamescope_pid = verified ? static_cast<std::uint32_t>(getpid()) : 0;
            pending.focus.native_text = false;
            Input backend(pending.connect(), [&] { return pending.focus; });
            pending.ready(backend);
            check(backend.set_mode("gamescope", pc::UnicodeMode::Compatibility), "game override");
            eis_device_keyboard_send_xkb_modifiers(pending.keyboard, 1, 0, 0, 0);
            pending.until([&] { return backend.pump() && backend.matches_plain_key(KEY_A, XKB_KEY_A); });
            OutputController queue(backend);
            queue.set_enabled(true);
            check(queue.commit_text("é") && backend.text_pending() && !backend.delivered_characters(),
                  "expected an unsent game request");
            check(backend.set_mode("gamescope", pc::UnicodeMode::Automatic), "remove game override");
            if (delayed) {
                pending.focus.native_text.reset();
            }
            eis_device_keyboard_send_xkb_modifiers(pending.keyboard, 0, 0, 0, 0);
            pending.dispatch();
            queue.tick(1);
            pending.focus.native_text = false;
            pending.until([&] {
                game.pump();
                queue.tick(1.01);
                return !queue.text_pending();
            });
            pending.dispatch();
            check(queue.retry_text() == "é" && pending.keys.empty() && pending.commits.empty() &&
                      game.commits.empty(),
                  "removed game override still sent the waiting input");
        }
    }
    Receiver r;
    r.focus.app = "gamescope";
    r.focus.native_text = true; // Nested Gamescope wins even with a native field.
    r.focus.gamescope_pid = static_cast<std::uint32_t>(getpid()) + 1;
    Input input(r.connect(), [&] { return r.focus; });
    r.ready(input);
    check(!input.commit_text("я") && !input.text_pending(), "bound a different Gamescope instance");
    game.pump();
    check(!game.connections && r.keys.empty(), "mismatched process received input");
    ++r.focus.serial;
    r.focus.gamescope_pid = static_cast<std::uint32_t>(getpid());
    r.ready(input);
    const std::string phrase = std::string(31, 'A') + "😄こんにちはя";
    r.until([&] {
        game.pump();
        return input.commit_text(phrase);
    });
    check(game.commits.size() == 2 && game.commits[0] + game.commits[1] == phrase &&
              g_utf8_strlen(game.commits[0].data(), -1) == 32 && input.delivered_characters() == 38 &&
              r.commits.empty() && r.keys.empty(),
          "direct game input, chunk boundary or duplicate");
    check(!input.commit_text(phrase) && input.character_in_flight(), "asynchronous game commit");
    ++r.focus.serial;
    r.focus.app = "org.example.Receiver";
    r.focus.gamescope_pid = 0;
    check(input.pump() && input.take_input_reset(), "game focus loss");
    input.cancel_text();
    game.pump();
    check(game.commits.size() <= 3 && !input.text_pending(), "continued a game commit after focus loss");
    // Interrupt between Wayland dispatch and output queue collection.
    for (const bool paced : {false, true}) {
        for (const bool acknowledged : {true, false}) {
            r.focus.app = "gamescope";
            r.focus.gamescope_pid = static_cast<std::uint32_t>(getpid());
            ++r.focus.serial;
            r.ready(input);
            OutputController output(input);
            output.set_enabled(true);
            output.set_character_gap(paced ? .02 : 0);
            const std::string sample = "я😄";
            check(output.commit_dictation_text(sample), "enqueue game speech");
            double now = 1;
            r.until([&] {
                game.pump();
                output.tick(now += .016);
                return input.character_in_flight();
            });
            if (acknowledged) {
                game.pump();
                check(input.pump(), "collect game receipt");
            }
            ++r.focus.serial;
            check(input.pump() && input.take_input_reset(), "game target change");
            const auto progress = output.pending_text_progress(sample);
            const auto count = paced ? 1U : 2U;
            check(progress && progress->delivered == (acknowledged ? count : 0) &&
                      progress->uncertain == !acknowledged && !input.text_failed_unsent(),
                  "lost Gamescope progress at focus change");
            const auto rest = output.interrupt_dictation();
            check(rest.text == (acknowledged ? (paced ? "😄" : "") : sample) &&
                      rest.awaiting_bytes == (acknowledged ? 0 : (paced ? 2 : sample.size())),
                  "wrong Gamescope dictation suffix");
        }
    }
    // A method change before an IME submission also requires a new
    // request. No text from the unsubmitted request may reach Direct.
    {
        Receiver waiting;
        waiting.focus.app = "gamescope";
        waiting.focus.gamescope_pid = static_cast<std::uint32_t>(getpid());
        Input backend(waiting.connect(), [&] { return waiting.focus; });
        waiting.ready(backend);
        const auto before = game.commits.size();
        check(!backend.commit_text("é") && backend.text_pending() && !backend.character_in_flight(),
              "expected pending IME discovery");
        check(backend.set_mode("gamescope", pc::UnicodeMode::Direct) && !backend.commit_text("é") &&
                  !backend.text_pending(),
              "kept an obsolete IME request");
        game.pump();
        waiting.dispatch();
        check(game.commits.size() == before && waiting.keys.empty() && waiting.commits.empty(),
              "unsent IME text escaped during method change");
    }
    check(input.set_mode("gamescope", pc::UnicodeMode::Direct), "game mode override");
    r.focus.app = "gamescope";
    r.focus.gamescope_pid = static_cast<std::uint32_t>(getpid());
    ++r.focus.serial;
    r.ready(input);
    check(input.commit_text("й"), "explicit Direct mode ignored");
    r.until([&] { return r.commits.size() == 1; });
    check(r.commits.front() == "й", "wrong explicit direct route");
}
#endif

// A disposable PC process. Leave without running any destructors once
// the private receiver has a modifier down, as with an unexpected PC exit.
void exit_during_hold(const fs::path& worker, const fs::path& root) {
    Options options;
    options.mode = Mode::Vr;
    options.steamvr_desktop = true;
    options.config_dir = root / "pc";
    options.models_dir = root / "models";
    NullSink sink;
    App desktop(options, sink);
    Receiver receiver;
    Input input(receiver.connect(), [&] { return receiver.focus; });
    receiver.ready(input);
    CompanionHost host(input);
    SettingsSync pc(worker, options.config_dir, options.models_dir, true, desktop.localization());
    pc.companion_mode(true);
    receiver.until([&] {
        const auto now = monotonic_seconds();
        pc.poll(desktop, now);
        host.tick(&pc.companion(), true, now);
        return !receiver.keys.empty();
    });
    check(receiver.keys == Keys{{KEY_LEFTALT, true}}, "unexpected key before abrupt exit");
    _exit(42);
}

void companion_loopback(const fs::path& worker) {
    struct Temp {
        std::string path = "/tmp/fk-companion-XXXXXX";
        Temp() { check(mkdtemp(path.data()), "temporary companion profile"); }
        ~Temp() {
            std::error_code error;
            fs::remove_all(path, error);
        }
    } tmp;
    const fs::path root(tmp.path);
    std::ofstream(root / "test-companion") << "loopback";
    Options options;
    options.mode = Mode::Vr;
    options.config_dir = root / "frame";
    options.models_dir = root / "models";
    NullSink sink;
    Settings settings;
    settings.shortcuts = true;
    save_settings(options.config_dir, settings);
    ShortcutAction keys;
    keys.chords.push_back({{}, "KeyA"});
    ShortcutAction run;
    run.kind = ShortcutAction::Kind::Run;
    run.script = "not-executed.sh";
    const std::string host_run(32, 'c'), other_run(32, 'd');
    const AppIdentity app{AppIdentity::Kind::Desktop, "org.test.Editor"};
    ShortcutModel bars;
    bars.profiles = {{"first", "First", {{"Headset", run, std::string(32, 'e')}, {"Shared", keys}}},
                     {"second", "Second", {{"Other key", keys}}}};
    bars.profiles[0].remote_runs = {std::string(32, 'a'), std::string(32, 'b')};
    bars.profiles[0].remote_buttons = {{host_run, std::string(32, 'a'), "Host", "Host action"},
                                       {other_run, std::string(32, 'b'), "Other", "Other action"}};
    bars.free_profile = "first";
    check(bars.assign(app, "Editor", "second"), "seed local tie");
    ShortcutStore headset_store(shortcuts_path(options.config_dir));
    check(!headset_store.save(bars), "seed headset profiles");
    App remote(options, sink);
    SettingsSync frame(worker, options.config_dir, options.models_dir, false, remote.localization());
    frame.headset(std::string(64, 'a'));
    frame.play_client(123);
    options.steamvr_desktop = true;
    options.config_dir = root / "pc";
    options.input = InputBackend::DesktopPortal;
    save_settings(options.config_dir, settings);
    bars.apps.clear();
    bars.profiles[0].remote_runs.clear();
    bars.profiles[0].remote_buttons.clear();
    bars.profiles[0].buttons[0] = {"Host action", run, host_run};
    bars.free_profile = "second";
    check(bars.assign(app, "Editor", "first"), "seed host tie");
    ShortcutStore pc_store(shortcuts_path(options.config_dir));
    check(!pc_store.save(bars), "seed PC profiles");
    App desktop(options, sink);
    Receiver receiver;
    receiver.focus.app = app.id;
    Input input(receiver.connect(), [&] { return receiver.focus; });
    check(input.set_mode(app.id, pc::UnicodeMode::Direct), "test override");
    receiver.ready(input);
    CompanionHost host(input, &desktop);
    // One stream and one open keyboard throughout. The socket stands in
    // for Steam's ordinary route, independent of the paired TLS workers.
    int pair[2]{};
    check(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, pair), "mock stream");
    NativeReplacement keyboard(sink, pair[0]);
    keyboard.route(true);
    constexpr std::string_view state =
        R"({"op":"state","version":1,"request":17,"open":true,"eligible":true,"active":true,)"
        R"("stream":true,"streamPid":123})";
    std::optional<SettingsSync> pc;
    auto wait = [&](auto done) {
        receiver.until([&] {
            const auto now = monotonic_seconds();
            check(send(pair[1], state.data(), state.size(), 0) > 0, "stream heartbeat");
            keyboard.poll(now);
            if (pc) {
                pc->poll(desktop, now);
                host.tick(&pc->companion(), true, now);
            }
            frame.poll(remote, now);
            keyboard.companion(&frame.companion(), now);
            remote.update_companion(keyboard.active_companion());
            return done();
        });
    };
    auto stream_packet = [&](const char* op) {
        char buffer[512]{};
        check(recv(pair[1], buffer, sizeof(buffer) - 1, MSG_DONTWAIT) > 0, "missing Steam packet");
        std::unique_ptr<json_object, decltype(&json_object_put)> msg(json_tokener_parse(buffer),
                                                                     json_object_put);
        auto* name = json_object_get_string(json_object_object_get(msg.get(), "op"));
        check(name && std::string_view(name) == op &&
                  json_object_get_int(json_object_object_get(msg.get(), "request")) == 17,
              "wrong Steam operation or keyboard request");
        return msg;
    };
    auto stream_key = [&](int code, int value) {
        keyboard.send(code, value);
        auto packet = stream_packet("stream-key");
        check(json_object_get_int(json_object_object_get(packet.get(), "code")) == code &&
                  json_object_get_int(json_object_object_get(packet.get(), "value")) == value,
              "wrong regular stream key");
    };
    auto regular = [&] {
        check(!keyboard.active_companion(), "stale PC target");
        stream_key(KEY_F3, 1);
        stream_key(KEY_F3, 0);
        check(!keyboard.commit_text("ok") && keyboard.text_pending(), "submit regular Steam text");
        auto msg = stream_packet("text");
        const auto id = json_object_get_uint64(json_object_object_get(msg.get(), "id"));
        const auto ack = R"({"op":"text-result","id":)" + std::to_string(id) + R"(,"ok":true})";
        check(id && send(pair[1], ack.data(), ack.size(), 0) > 0, "Steam text acknowledgment");
        keyboard.poll(monotonic_seconds());
        check(keyboard.commit_text("ok") && !keyboard.text_pending(), "regular text failed");
    };
    auto start_pc = [&] {
        pc.emplace(worker, options.config_dir, options.models_dir, true, desktop.localization());
        wait([&] { return pc->notice() == desktop.localization().text("sync.waiting"); });
    };
    auto enable = [&] {
        pc->companion_mode(true);
        wait([&] {
            auto* client = keyboard.active_companion();
            return client && client->profiles().app == receiver.focus.app;
        });
    };
    wait([&] { return fs::exists(root / "port"); });
    regular(); // No PC app.
    start_pc();
    regular(); // Running with Companion mode off.
    stream_key(KEY_LEFTSHIFT, 1);
    enable();
    // Finish the regular chord on its original route.
    stream_key(KEY_F1, 1);
    stream_key(KEY_F1, 0);
    stream_key(KEY_LEFTSHIFT, 0);
    auto& source = *keyboard.active_companion();
    check(source.profiles().assigned == "first" && source.profiles().selected == "first",
          "PC app assignment");
    // An existing Run can keep its ID after the PC replaces both the
    // label and the action. Until the next sync, never offer the stale label.
    auto stale = headset_store.load().model;
    stale.profiles.front().remote_buttons.front().label = "Before edit";
    const auto stale_bar = source.profiles().project(stale);
    check(stale_bar.profiles.front().buttons.size() == 1 &&
              stale_bar.profiles.front().buttons.front().label == "Shared",
          "repurposed PC Run still offered under the old label");
    const auto projected = remote.view().shortcut_bar.value();
    check(projected.buttons.size() == 2 && projected.buttons.front().run &&
              projected.buttons.front().label == "Host action" &&
              projected.buttons.back().label == "Shared",
          "wrong Run owner or order");
    check(!frame.streaming() && !pc->streaming(), "companion took over the VR panel");
    const std::string sample = "  Test 😄日本語\n";
    check(!keyboard.commit_text(sample) && keyboard.text_pending(), "submit to paired host");
    wait([&] { return keyboard.commit_text(sample); });
    wait([&] { return !receiver.commits.empty(); });
    check(receiver.commits == std::vector<std::string>{sample}, "mismatched companion text");
    receiver.focus.app = "org.test.Second";
    ++receiver.focus.serial;
    wait([&] { return source.profiles().app == receiver.focus.app; });
    check(source.profiles().selected == "second" && source.profiles().assigned.empty(),
          "PC free profile");
    source.choose("first", true);
    wait([&] { return source.profiles().assigned == "first"; });
    desktop.flush_settings();
    const auto assigned = pc_store.load().model;
    const AppIdentity second{AppIdentity::Kind::Desktop, receiver.focus.app};
    check(assigned.profile_for(second) && assigned.profile_for(second)->id == "first",
          "PC assignment lost");
    const auto unchanged = headset_store.load().model;
    check(!unchanged.profile_for(second) && unchanged.profile_for(app) &&
              unchanged.profile_for(app)->id == "second",
          "companion modified headset ties");
    source.choose("second", false);
    wait([&] { return source.profiles().selected == "second"; });
    check(remote.view().shortcut_bar->buttons.front().label == "Other key", "PC pick mismatch");
    const auto before_dialog = source.profiles().version;
    ++receiver.focus.serial;
    wait([&] { return source.profiles().version > before_dialog; });
    check(source.profiles().selected == "second" && source.profiles().assigned == "first",
          "same-app activation lost temporary companion choice");
    auto hold = [&] {
        receiver.keys.clear();
        keyboard.send(KEY_LEFTCTRL, 1);
        wait([&] { return !receiver.keys.empty(); });
        check(receiver.keys == Keys{{KEY_LEFTCTRL, true}}, "wrong companion key");
    };
    auto released = [&] {
        wait([&] { return !source.ready() && receiver.keys.size() >= 2; });
        check(keyboard.take_input_reset() &&
                  receiver.keys == Keys{{KEY_LEFTCTRL, true}, {KEY_LEFTCTRL, false}},
              "lost target stranded a modifier");
        keyboard.send(KEY_LEFTCTRL, 0); // A late release must not leak into Steam.
    };
    check(keyboard.take_input_reset() && source.ready(), "focus change lost active companion");
    for (int repeat = 0; repeat < 2; ++repeat) {
        hold();
        pc->companion_mode(false);
        released();
        regular();
        enable();
        check(source.profiles().selected == "first", "temporary choice survived reconnect");
    }
    // An in-flight message cannot safely be retried. Toggle off and
    // straight back on before either side has polled the old session.
    const auto previous = frame.companion().session();
    check(!keyboard.commit_text(sample) && keyboard.text_pending(), "pending PC text");
    pc->companion_mode(false);
    pc->companion_mode(true);
    wait([&] { return frame.companion().session() != previous && source.ready(); });
    check(keyboard.take_input_reset() && !keyboard.commit_text(sample) && !keyboard.text_pending(),
          "replayed unconfirmed text or left the old delivery pending");
    check(input.set_mode(receiver.focus.app, pc::UnicodeMode::Direct), "second test override");
    check(!keyboard.commit_text(sample) && keyboard.text_pending(), "fresh PC text");
    wait([&] { return keyboard.commit_text(sample); });
    wait([&] { return receiver.commits.size() >= 2; });
    check(receiver.commits == std::vector<std::string>{sample, sample}, "wrong PC text count");
    hold();
    host.stop();
    pc.reset(); // Normal PC exit.
    released();
    regular();

    // Only the test child disappears. The stream and the headset worker
    // stay up and must both survive losing the PC without a goodbye.
    std::string exe = "/proc/self/exe", mode = "--exit-during-hold";
    std::string script = worker, directory = root;
    char* args[]{exe.data(), mode.data(), script.data(), directory.data(), nullptr};
    pid_t child{};
    check(!posix_spawn(&child, exe.c_str(), nullptr, nullptr, args, environ), "launch test PC");
    wait([&] { return source.ready(); });
    keyboard.send(KEY_LEFTALT, 1);
    int status{};
    wait([&] { return waitpid(child, &status, WNOHANG) == child; });
    check(WIFEXITED(status) && WEXITSTATUS(status) == 42, "PC did not exit during hold");
    wait([&] { return !frame.companion().connected(); });
    check(keyboard.take_input_reset(), "abrupt PC exit left keyboard holds active");
    keyboard.send(KEY_LEFTALT, 0);
    regular();
    start_pc();
    enable();
    hold();
    frame.play_client(0);
    released();
    wait([&] { return !pc->companion().connected(); });
    char unexpected{};
    check(recv(pair[1], &unexpected, 1, MSG_DONTWAIT) < 0 && errno == EAGAIN,
          "duplicate delivery to Steam");
    close(pair[1]);
    check(!fs::exists(root / "pc/.sync/revision.json"), "companion initiated a settings copy");
    check(remote.view().shortcut_bar->buttons.front().label == "Headset", "local bar was not restored");
}

void clipboard_mode() {
    using Mode = pc::UnicodeMode;
    struct TestClipboard final : Clipboard {
        std::string text;
        std::uint64_t serial{}, reads{};
        std::optional<bool> owned;
        bool revoked{};
        std::uint64_t write(const std::string& s) override {
            text = s;
            return ++serial;
        }
        std::uint64_t served() const override { return reads; }
        std::optional<bool> result(std::uint64_t n) const override {
            return n == serial ? owned : std::optional<bool>{false};
        }
        std::optional<std::uint64_t> paste_boundary(Write w) override {
            return revoked || w.number != serial || w.target != Target::Desktop
                       ? std::nullopt
                       : std::optional<std::uint64_t>{reads};
        }
    };
    Receiver r;
    r.focus.app = "org.test.Editor";
    auto fake = std::make_unique<TestClipboard>();
    auto& clipboard = *fake;
    Input input(r.connect(), [&] { return r.focus; }, std::move(fake));
    r.focus.native_text = true;
    r.ready(input);
    const std::string phrase = "Test я😄";
    check(input.commit_text(phrase), "automatic native commit");
    r.until([&] { return !r.commits.empty(); });
    check(r.commits == std::vector<std::string>{phrase} && !clipboard.serial,
          "Automatic used the clipboard");
    r.commits.clear();
    check(input.set_mode(r.focus.app, Mode::ClipboardPaste), "select clipboard mode");
    check(input.commit_text("ascii"), "ASCII should remain direct");
    input.set_private_text(true);
    check(input.commit_text(phrase), "private text must stay direct");
    input.set_private_text(false);
    r.until([&] { return r.commits.size() == 2; });
    check(!clipboard.serial && r.commits == std::vector<std::string>{"ascii", phrase},
          "unexpected clipboard use");
    check(!input.commit_text(phrase) && input.text_pending() && clipboard.text == phrase,
          "mixed commit must use one offer");
    check(!input.commit_text(phrase) && !input.character_in_flight() && clipboard.serial == 1,
          "trigger before ownership");
    clipboard.owned = true;
    check(!input.commit_text(phrase) && input.character_in_flight(), "trigger paste");
    r.until([&] { return r.keys.size() >= 4; });
    const Keys paste{{KEY_LEFTCTRL, true}, {KEY_V, true}, {KEY_V, false}, {KEY_LEFTCTRL, false}};
    check(r.keys == paste && !input.commit_text(phrase) && clipboard.serial == 1,
          "duplicate shortcut or replaced unread offer");
    ++clipboard.reads;
    r.until([&] { return input.commit_text(phrase); });
    check(!input.text_pending() && input.delivered_characters() == 7 && clipboard.serial == 1,
          "wrong paste acknowledgment");
    clipboard.revoked = true;
    check(!input.commit_text(phrase) && !input.commit_text(phrase) && !input.text_pending(),
          "ownership lost before Ctrl+V");
    clipboard.revoked = false;
    check(!input.commit_text(phrase) && input.text_pending(), "queue before focus change");
    ++r.focus.serial;
    check(!input.commit_text(phrase) && !input.text_pending() && input.take_input_reset(),
          "focus change did not cancel paste");
    check(!input.commit_text(phrase) && input.text_pending(), "queue before mode change");
    check(input.set_mode(r.focus.app, Mode::Direct) && !input.commit_text(phrase) &&
              !input.text_pending(),
          "disabled paste still triggered");
    check(input.set_mode(r.focus.app, Mode::ClipboardPaste), "re-enable paste");
    const auto before = clipboard.serial;
    input.set_text_guard([] { return false; });
    check(!input.commit_text(phrase) && !input.text_pending(), "ignored blocked output");
    input.set_text_guard({});
    ++r.focus.serial;
    r.focus.edit = EditKeys::SelectionOnly;
    r.ready(input);
    check(!input.commit_text(phrase) && !input.text_pending() && clipboard.serial == before,
          "overwrote clipboard without a paste shortcut");
    r.dispatch();
    check(r.keys == paste && r.commits.size() == 2, "leaked input after paste cancellation");
    ++r.focus.serial;
    r.focus.edit = EditKeys::CtrlShift;
    r.ready(input);
    check(!input.commit_dictation_text(phrase) && !input.commit_dictation_text(phrase) &&
              input.character_in_flight(),
          "dictation paste");
    r.until([&] { return r.keys.size() >= 10; });
    check(Keys(r.keys.begin() + 4, r.keys.end()) == Keys{{KEY_LEFTCTRL, true},
                                                         {KEY_LEFTSHIFT, true},
                                                         {KEY_V, true},
                                                         {KEY_V, false},
                                                         {KEY_LEFTSHIFT, false},
                                                         {KEY_LEFTCTRL, false}},
          "terminal paste shortcut");
    input.cancel_text();
    // Switch to Dvorak, withholding the group report and pong until
    // after text is submitted. The old V and U positions now give K and G.
    for (const auto mode : {Mode::Direct, Mode::Compatibility, Mode::ClipboardPaste}) {
        Receiver mapped;
        mapped.layout = "us,us";
        mapped.variant = ",dvorak";
        mapped.options = "grp:alt_shift_toggle";
        mapped.focus.app = "test.layout";
        auto test = std::make_unique<TestClipboard>();
        auto& offer = *test;
        offer.owned = true;
        Input target(mapped.connect(), [&] { return mapped.focus; }, std::move(test));
        mapped.ready(target);
        check(target.set_mode(mapped.focus.app, mode), "typing method");
        const Keys toggle{
            {KEY_LEFTALT, true}, {KEY_LEFTSHIFT, true}, {KEY_LEFTSHIFT, false}, {KEY_LEFTALT, false}};
        auto switch_layout = [&] {
            for (const auto& [code, down] : toggle) {
                target.send(static_cast<int>(code), down);
            }
            check(!target.preserves_shortcut_layout({}, KEY_A), "layout change did not start");
        };
        switch_layout();
        const std::string sample = "é";
        if (mode == Mode::Direct) {
            check(target.commit_text(sample), "layout gate blocked direct text");
            mapped.until([&] { return mapped.commits.size() == 1; });
            check(mapped.keys == toggle && !offer.serial, "shortcut used for direct text");
            continue;
        }
        check(!target.commit_text(sample) && !target.commit_text(sample) && target.text_pending() &&
                  !target.character_in_flight() && !offer.serial,
              "text shortcut used the old layout or replaced the clipboard early");
        // The group changes on Shift down. Its reply covers the first
        // two edges only, with Alt (Mod1) still down at the compositor.
        auto group_sync = mapped.dispatch(true);
        check(group_sync && mapped.keys.size() == 2, "layout sync was not between key edges");
        constexpr unsigned alt = 1u << 3;
        eis_device_keyboard_send_xkb_modifiers(mapped.keyboard, alt, 0, 0, 1);
        group_sync.reset();
        eis_dispatch(mapped.server);
        check(target.pump() && target.preserves_shortcut_layout({}, KEY_A),
              "layout confirmation did not reach the PC");
        check(!target.commit_text(sample) && target.text_pending() && !offer.serial,
              "layout confirmation was mistaken for final key releases");
        eis_device_keyboard_send_xkb_modifiers(mapped.keyboard, 0, 0, 0, 1);
        mapped.until([&] {
            const bool done = target.commit_text(sample);
            return done || target.character_in_flight();
        });
        const bool paste_mode = mode == Mode::ClipboardPaste;
        mapped.until([&] { return mapped.keys.size() >= toggle.size() + (paste_mode ? 4 : 12); });
        check(std::equal(toggle.begin(), toggle.end(), mapped.keys.begin()) &&
                  mapped.keys.size() == toggle.size() + (paste_mode ? 4 : 12) &&
                  mapped.keys[toggle.size() + (paste_mode ? 1 : 2)] ==
                      Keys::value_type(paste_mode ? KEY_DOT : KEY_F, true) &&
                  mapped.commits.empty() && offer.serial == (paste_mode ? 1U : 0U),
              "wrong Dvorak shortcut or duplicate offer");
        if (paste_mode) {
            ++offer.reads;
            mapped.until([&] { return target.commit_text(sample); });
        }
        mapped.keys.clear();
        switch_layout();
        check(!target.commit_text(sample) && target.text_pending(), "held modifier layout wait");
        eis_device_keyboard_send_xkb_modifiers(mapped.keyboard, alt, 0, 0, 0);
        mapped.until([&] {
            check(!target.commit_text(sample), "typed through held Alt");
            return !target.text_pending();
        });
        check(mapped.keys == toggle && offer.serial == (paste_mode ? 1U : 0U),
              "a genuine held modifier allowed a shortcut");
        eis_device_keyboard_send_xkb_modifiers(mapped.keyboard, 0, 0, 0, 0);
        mapped.ready(target);
        mapped.keys.clear();
        switch_layout();
        check(!target.commit_text(sample) && target.text_pending(), "mode change layout wait");
        check(target.set_mode(mapped.focus.app, Mode::Direct), "change method during wait");
        eis_device_keyboard_send_xkb_modifiers(mapped.keyboard, 0, 0, 0, 1);
        mapped.until([&] { return target.pump() && target.preserves_shortcut_layout({}, KEY_A); });
        check(!target.commit_text(sample) && !target.text_pending(), "old method survived a change");
        mapped.dispatch();
        check(mapped.keys == toggle && mapped.commits.empty() && offer.serial == (paste_mode ? 1U : 0U),
              "changed method still triggered a shortcut");
    }

    // Hebrew and Georgian expose Latin V under Shift, while Russian and
    // Greek keep their own letter. Exercise both groups and single layouts.
    for (const char* layout : {"us,ru", "us,ua", "us,gr", "ru", "us,il", "il", "us,ge", "ge"}) {
        Receiver mapped;
        mapped.layout = layout;
        mapped.focus.app = "test.editor";
        auto test = std::make_unique<TestClipboard>();
        auto& offer = *test;
        offer.owned = true;
        Input target(mapped.connect(), [&] { return mapped.focus; }, std::move(test));
        mapped.ready(target);
        if (std::strchr(layout, ',')) {
            const auto revision = target.shortcut_layout_revision();
            eis_device_keyboard_send_xkb_modifiers(mapped.keyboard, 0, 0, 0, 1);
            mapped.until([&] { return target.pump() && target.shortcut_layout_revision() != revision; });
        }
        check(target.set_mode(mapped.focus.app, Mode::ClipboardPaste), "paste override");
        for (const auto keys : {EditKeys::Standard, EditKeys::CtrlShift}) {
            mapped.focus.edit = keys;
            const auto writes = offer.serial;
            check(!target.commit_text(phrase) && offer.serial == writes + 1 &&
                      !target.commit_text(phrase) && target.character_in_flight(),
                  "paste rejected the non-Latin shortcut position");
            const auto expected =
                keys == EditKeys::Standard ? paste : Keys{{KEY_LEFTCTRL, true},   {KEY_LEFTSHIFT, true},
                                                          {KEY_V, true},          {KEY_V, false},
                                                          {KEY_LEFTSHIFT, false}, {KEY_LEFTCTRL, false}};
            mapped.until([&] { return mapped.keys.size() >= expected.size(); });
            check(mapped.keys == expected, "unbalanced non-Latin paste");
            target.cancel_text();
            mapped.keys.clear();
        }
        check(target.set_mode(mapped.focus.app, Mode::Compatibility) && !target.commit_text("я"),
              "hex entry must still require literal Latin keys");
        mapped.dispatch();
        check(mapped.keys.empty(), "typed codes with a non-Latin layout");
    }
    for (bool swap : {true, false}) {
        Receiver mapped;
        mapped.layout = "us,ru";
        mapped.options = swap ? "ctrl:swapcaps" : "grp:ctrl_shift_toggle";
        mapped.focus.app = "test.terminal";
        mapped.focus.edit = swap ? EditKeys::Standard : EditKeys::CtrlShift;
        auto test = std::make_unique<TestClipboard>();
        auto& offer = *test;
        offer.owned = true;
        Input target(mapped.connect(), [&] { return mapped.focus; }, std::move(test));
        mapped.ready(target);
        check(target.set_mode(mapped.focus.app, Mode::ClipboardPaste), "paste override");
        check(!target.commit_text(phrase), "paste should require ownership");
        if (swap) {
            check(offer.serial == 1 && !target.commit_text(phrase), "alternate Ctrl paste");
            mapped.until([&] { return mapped.keys.size() >= 4; });
            check(mapped.keys ==
                      Keys{{KEY_RIGHTCTRL, true}, {KEY_V, true}, {KEY_V, false}, {KEY_RIGHTCTRL, false}},
                  "Caps Lock was used instead of Ctrl");
        } else {
            check(!offer.serial && !target.text_pending(), "unsafe chord replaced the clipboard");
            mapped.focus.edit = EditKeys::Standard;
            check(!target.commit_text(phrase) && offer.serial == 1, "standard safe offer");
            mapped.focus.edit = EditKeys::CtrlShift;
            check(!target.commit_text(phrase) && !target.text_pending(), "unsafe trigger after offer");
            mapped.dispatch();
            check(mapped.keys.empty(), "paste switched layout");
        }
    }
}

void companion_group_switch() {
    for (const bool toggle : {false, true}) {
        Receiver r;
        r.layout = "us,fr";
        r.options = toggle ? "grp:ctrl_shift_toggle" : "";
        Input input(r.connect(), [&] { return r.focus; });
        r.ready(input);
        CompanionHost host(input);
        CompanionClient client;
        CompanionLink* other{};
        CompanionLink frame([&](auto& data) { other->event("play-data", data.substr(10), 1); });
        CompanionLink pc([&](auto& data) { frame.event("play-data", data.substr(10), 1); });
        other = &pc;
        frame.begin("test", 1);
        pc.begin("test", 1);
        auto pump = [&] {
            client.update(&frame, 9, 1);
            host.tick(&pc, true, 1);
            client.update(&frame, 9, 1);
            r.dispatch();
        };
        pump();
        const auto a = client.shortcut_code(XKB_KEY_a, KEY_A);
        const auto layout = client.key_layout(a);
        check(layout && client.chord(1, {KEY_LEFTCTRL, KEY_LEFTSHIFT, a}, layout),
              "submit mapped shortcut");
        // Deliberately provide no modifier feedback until after the batch.
        pump();
        check(client.result(1) == !toggle && !host.busy(), "wrong group-switch receipt");
        const Keys chord{{KEY_LEFTCTRL, true}, {KEY_LEFTSHIFT, true},  {KEY_A, true},
                         {KEY_A, false},       {KEY_LEFTSHIFT, false}, {KEY_LEFTCTRL, false}};
        if (!toggle) {
            r.until([&] { return r.keys.size() >= chord.size(); });
            check(r.keys == chord, "ordinary Ctrl+Shift+A was altered");
        } else {
            check(r.keys.empty(), "rejected chord still switched the layout");
        }
        r.keys.clear();

        // A user can still physically hold and release Ctrl+Shift. Do not
        // send A into the resulting group before EIS has reported it.
        for (auto [code, down] : chord) {
            check(client.key(static_cast<int>(code), down), "physical companion chord");
        }
        pump();
        const auto expected = toggle ? Keys{{KEY_LEFTCTRL, true},
                                            {KEY_LEFTSHIFT, true},
                                            {KEY_LEFTSHIFT, false},
                                            {KEY_LEFTCTRL, false}}
                                     : chord;
        r.until([&] { return r.keys.size() >= expected.size(); });
        check(r.keys == expected && !host.busy() && client.ready(),
              "wrong mapped letter or stranded modifier");

        if (toggle) {
            // Switch back and forth with physical Ctrl+Shift alone. The
            // receiver delays its report until both a recorded and a manual
            // shortcut have reached the PC, after all switches are released.
            eis_device_keyboard_send_xkb_modifiers(r.keyboard, 0, 0, 0, 1);
            r.until([&] {
                pump();
                return client.shortcut_code(XKB_KEY_a, KEY_A) == KEY_Q;
            });
            for (const auto group : {0U, 1U}) {
                const int old = client.shortcut_code(XKB_KEY_a, KEY_A);
                const int next = group ? KEY_Q : KEY_A;
                check(old != next, "missing layout transition");
                r.keys.clear();
                for (const auto& [code, down] : expected) {
                    check(client.key(static_cast<int>(code), down), "physical layout switch");
                }
                check(client.chord(2, {KEY_LEFTCTRL, old}, client.key_layout(old)),
                      "submit shortcut before group feedback");
                for (const int code : {KEY_LEFTCTRL, old, -old, -KEY_LEFTCTRL, KEY_F3, -KEY_F3}) {
                    check(client.key(std::abs(code), code > 0), "follow-up key");
                }
                host.tick(&pc, true, 1);
                client.update(&frame, 9, 1);
                check(client.result(2) == false && client.ready() && !host.busy(),
                      "accepted a chord before group feedback");
                // As on the real compositor, the new group is reported
                // before the pong for the switching key.
                eis_device_keyboard_send_xkb_modifiers(r.keyboard, 0, 0, 0, group);
                Keys want = expected;
                want.insert(
                    want.end(),
                    {{KEY_LEFTCTRL, true}, {KEY_LEFTCTRL, false}, {KEY_F3, true}, {KEY_F3, false}});
                r.until([&] {
                    pump();
                    return r.keys.size() >= want.size() &&
                           client.shortcut_code(XKB_KEY_a, KEY_A) == next &&
                           input.preserves_shortcut_layout({}, next);
                });
                check(r.keys == want, "letter crossed a pending switch or physical controls were lost");
                check(client.chord(3, {KEY_LEFTCTRL, next}, client.key_layout(next)), "fresh shortcut");
                pump();
                check(client.result(3) == true && !host.busy(), "fresh layout still blocked");
                r.until([&] { return r.keys.size() >= want.size() + 4; });
                check(r.keys[want.size() + 1] == Keys::value_type(static_cast<unsigned>(next), true),
                      "wrong position after layout feedback");
            }
        } else {
            check(client.chord(2, {KEY_LEFTCTRL, a}, layout), "follow-up shortcut");
            pump();
            check(client.result(2) == true && !host.busy(), "safe follow-up refused");
        }
    }
}

void companion_copy_after_shift() {
    enum class Case {
        Copy,
        LateShift,
        Mirrored,
        PcShift,
        PcSwitch,
        Cancel,
        Focus,
        Layout,
        Timeout,
        Disconnect,
        Request
    };
    for (auto scenario :
         {Case::Copy, Case::LateShift, Case::Mirrored, Case::PcShift, Case::Cancel, Case::PcSwitch,
          Case::Focus, Case::Layout, Case::Timeout, Case::Disconnect, Case::Request}) {
        const bool mirrored = scenario == Case::Mirrored;
        const bool chord = mirrored || scenario == Case::PcShift || scenario == Case::Cancel;
        Receiver r;
        r.layout = "us,fr";
        r.options = mirrored ? "grp:lctrl_lshift_toggle" : "grp:ctrl_shift_toggle";
        Input input(r.connect(), [&] { return r.focus; });
        r.ready(input);
        CompanionHost host(input);
        CompanionClient client;
        CompanionLink* other{};
        CompanionLink frame([&](auto& data) { other->event("play-data", data.substr(10), 1); });
        CompanionLink pc([&](auto& data) { frame.event("play-data", data.substr(10), 1); });
        other = &pc;
        frame.begin("test", 1);
        pc.begin("test", 1);
        double now = 1;
        std::uint64_t request = 9;
        const auto tick = [&] {
            client.update(&frame, request, now);
            host.tick(&pc, true, now);
            client.update(&frame, request, now);
        };
        const auto send = [&](int code) {
            check(client.key(std::abs(code), code > 0), "queue companion selection or shortcut");
        };
        constexpr unsigned ctrl = 1u << 2, shift = 1u;
        const auto report = [&](unsigned mods, unsigned group) {
            eis_device_keyboard_send_xkb_modifiers(r.keyboard, mods, 0, 0, group);
            r.dispatch();
        };
        tick();
        client.take_reset();
        const bool unchanged_target = scenario == Case::Timeout || scenario == Case::Layout;
        if (mirrored) {
            // PC Ctrl turns Left Shift into a selector. Right Shift owns
            // the reported bit. Left Ctrl is itself a selector with Shift.
            report(ctrl, 0);
            send(KEY_RIGHTSHIFT);
            tick();
            report(ctrl | shift, 0);
            send(KEY_LEFTSHIFT);
            tick();
            report(ctrl | shift, 1);
            r.until([&] {
                tick();
                return input.preserves_shortcut_layout({}, KEY_Q) &&
                       client.shortcut_code(XKB_KEY_a, 0) == KEY_Q;
            });
            report(shift, 1);
            send(-KEY_RIGHTSHIFT);
            send(-KEY_LEFTSHIFT);
        } else {
            send(KEY_LEFTSHIFT);
            send(KEY_RIGHT);
            tick();
            if (scenario != Case::LateShift) {
                report(shift, 0);
            }
            send(-KEY_RIGHT);
            send(-KEY_LEFTSHIFT);
        }
        // All releases and the next shortcut reach the host in a single batch.
        const int letter = mirrored ? KEY_Q : KEY_C;
        if (chord) {
            check(client.chord(17, {KEY_LEFTCTRL, letter}, client.key_layout(letter)),
                  "submit recorded shortcut after Shift");
        } else {
            for (const int edge : {KEY_LEFTCTRL, KEY_C, -KEY_C, -KEY_LEFTCTRL}) {
                send(edge);
            }
            if (unchanged_target || scenario == Case::Request || scenario == Case::Focus) {
                send(KEY_F3);
                send(-KEY_F3);
            }
        }
        tick();
        if (mirrored) {
            auto earlier = r.dispatch(true);
            check(earlier != nullptr, "missing shared release check");
        }
        auto sync = r.dispatch(true);
        check(sync && host.busy(), "shortcut did not wait for release feedback");
        const Keys selection = mirrored ? Keys{{KEY_RIGHTSHIFT, true},
                                               {KEY_LEFTSHIFT, true},
                                               {KEY_RIGHTSHIFT, false},
                                               {KEY_LEFTSHIFT, false}}
                                        : Keys{{KEY_LEFTSHIFT, true},
                                               {KEY_RIGHT, true},
                                               {KEY_RIGHT, false},
                                               {KEY_LEFTSHIFT, false}};
        if (scenario == Case::LateShift) {
            report(shift, 0);
        }
        tick();
        r.dispatch();
        check(r.keys == selection && host.busy(), "sent Ctrl before the release reply");
        if (scenario == Case::Focus) {
            ++r.focus.serial;
        } else if (scenario == Case::Cancel) {
            client.cancel();
        } else if (scenario == Case::Timeout) {
            now += .15;
            tick();
        } else if (scenario == Case::Disconnect) {
            pc.lost();
        } else if (scenario == Case::Request) {
            request = 10;
            client.update(&frame, request, now);
        }
        const bool pc_shift = scenario == Case::PcShift || scenario == Case::PcSwitch;
        report(pc_shift ? shift : 0, mirrored || scenario == Case::Layout ? 1 : 0);
        sync.reset();
        r.until([&] {
            tick();
            return !host.busy();
        });
        r.dispatch();
        const bool delivered = mirrored || scenario == Case::Copy || scenario == Case::LateShift;
        Keys expected = selection;
        if (delivered) {
            expected.insert(
                expected.end(),
                {{KEY_LEFTCTRL, true}, {letter, true}, {letter, false}, {KEY_LEFTCTRL, false}});
        } else if (scenario == Case::PcSwitch) {
            // Physical Ctrl can intentionally switch the layout, but a
            // letter mapped for the previous layout must not follow it.
            expected.insert(expected.end(), {{KEY_LEFTCTRL, true}, {KEY_LEFTCTRL, false}});
        } else if (unchanged_target) {
            check(client.ready() && !client.take_reset(), "cancelled Copy reset the focused target");
            expected.insert(expected.end(), {{KEY_F3, true}, {KEY_F3, false}});
        }
        check(r.keys == expected, "wrong shortcut or stray key after delayed Shift feedback");
        if (chord && scenario != Case::Cancel) {
            check(client.result(17) == delivered, "wrong delayed shortcut result");
        }
    }
}

// A private PC seat with both ends of the Companion link. The caller
// controls when EIS reports and ordered replies reach the host.
struct CompanionKeys {
    Receiver r;
    Input input{r.connect(), [this] { return r.focus; }};
    CompanionHost host{input};
    CompanionClient client;
    CompanionLink frame{[this](const auto& data) { pc.event("play-data", data.substr(10), 1); }};
    CompanionLink pc{[this](const auto& data) { frame.event("play-data", data.substr(10), 1); }};
    explicit CompanionKeys(const char* options) {
        r.layout = "us,fr";
        r.options = options;
        r.ready(input);
        frame.begin("test", 1);
        pc.begin("test", 1);
        tick();
        client.take_reset();
    }
    void tick(double now = 1) {
        client.update(&frame, 9, now);
        host.tick(&pc, true, now);
        client.update(&frame, 9, now);
    }
    void keys(std::initializer_list<int> edges) {
        for (const int edge : edges) {
            check(client.key(std::abs(edge), edge > 0), "queue companion key");
        }
    }
    void report(unsigned depressed, unsigned group = 0, unsigned latched = 0) {
        eis_device_keyboard_send_xkb_modifiers(r.keyboard, depressed, latched, 0, group);
        r.dispatch();
    }
    void select() {
        keys({KEY_LEFTSHIFT, KEY_RIGHT, -KEY_RIGHT});
        tick();
        report(1u);
        r.keys.clear();
        keys({-KEY_LEFTSHIFT});
    }
};

void later_shortcut_modifier() {
    for (const bool real_shift : {false, true}) {
        CompanionKeys k("grp:ctrl_shift_toggle");
        k.select();
        check(k.client.chord(11, {KEY_LEFTALT, KEY_LEFTCTRL, KEY_C}, k.client.key_layout(KEY_C)),
              "submit Alt then Ctrl");
        k.tick();
        auto sync = k.r.dispatch(true);
        check(sync && k.r.keys == Keys{{KEY_LEFTSHIFT, false}},
              "saved tap sent Alt before checking Ctrl");
        k.report(real_shift ? 1u : 0);
        sync.reset();
        k.r.until([&] {
            k.tick();
            return !k.host.busy();
        });
        k.r.dispatch();
        Keys expected{{KEY_LEFTSHIFT, false}};
        if (!real_shift) {
            expected.insert(expected.end(), {{KEY_LEFTALT, true},
                                             {KEY_LEFTCTRL, true},
                                             {KEY_C, true},
                                             {KEY_C, false},
                                             {KEY_LEFTCTRL, false},
                                             {KEY_LEFTALT, false}});
        }
        check(k.client.result(11) == !real_shift && k.r.keys == expected,
              "wrong saved shortcut after delayed or real Shift");
    }
    {
        CompanionKeys k("grp:ctrl_shift_toggle");
        k.report(0, 0, 1u);
        check(k.client.chord(12, {KEY_LEFTCTRL, KEY_A}, k.client.key_layout(KEY_A)),
              "submit Ctrl+A with latched Shift");
        k.tick();
        k.r.dispatch();
        check(k.client.result(12) == false && k.r.keys.empty(),
              "latched PC Shift allowed a recorded layout switch");
    }
    for (const bool disconnect : {false, true}) {
        CompanionKeys k("grp:alt_shift_toggle");
        k.select();
        k.keys({KEY_LEFTCTRL, KEY_LEFTALT, KEY_C, -KEY_C, -KEY_LEFTALT, -KEY_LEFTCTRL});
        k.tick();
        auto sync = k.r.dispatch(true);
        Keys expected{{KEY_LEFTSHIFT, false}, {KEY_LEFTCTRL, true}};
        check(sync && k.r.keys == expected, "physical Alt did not wait after Ctrl");
        if (disconnect) {
            k.pc.lost();
        }
        k.report(1u << 2);
        sync.reset();
        k.r.until([&] {
            k.tick();
            return !k.host.busy();
        });
        k.r.dispatch();
        if (!disconnect) {
            expected.insert(expected.end(),
                            {{KEY_LEFTALT, true}, {KEY_C, true}, {KEY_C, false}, {KEY_LEFTALT, false}});
        }
        expected.emplace_back(KEY_LEFTCTRL, false);
        check(k.r.keys == expected, "lost physical shortcut or stranded Ctrl during Alt wait");
    }
}

void ordered_modifier_releases() {
    for (const bool newer : {false, true}) {
        CompanionKeys k("grp:ctrl_shift_toggle,grp:menu_toggle");
        k.select();
        k.keys({KEY_COMPOSE, -KEY_COMPOSE});
        k.tick();
        auto menu = k.r.dispatch(true);
        check(menu != nullptr, "missing Menu check after selection");
        k.report(0, 1);
        if (newer) {
            // The new Shift down renews the layout check, but its up is
            // later than both pings. Neither reply can cover that release.
            k.keys({KEY_LEFTSHIFT, -KEY_LEFTSHIFT});
            k.tick();
            auto down = k.r.dispatch(true);
            check(down != nullptr, "missing Shift check during Menu switch");
            menu.reset();
            k.report(1u, 1);
            down.reset();
        } else {
            menu.reset();
        }
        k.r.until([&] {
            k.tick();
            return k.input.preserves_shortcut_layout({}, KEY_C) &&
                   k.client.shortcut_code(XKB_KEY_a, 0) == KEY_Q;
        });
        k.r.keys.clear();
        k.keys({KEY_LEFTCTRL, KEY_C, -KEY_C, -KEY_LEFTCTRL});
        k.tick();
        auto release = k.r.dispatch(true);
        check(bool(release) == newer && k.host.busy() == newer,
              "layout reply settled the wrong Shift release");
        if (newer) {
            check(k.r.keys.empty(), "Ctrl preceded the newer Shift clear");
            k.report(0, 1);
            release.reset();
            k.r.until([&] {
                k.tick();
                return !k.host.busy();
            });
            k.r.dispatch();
        }
        check(k.r.keys ==
                  Keys{{KEY_LEFTCTRL, true}, {KEY_C, true}, {KEY_C, false}, {KEY_LEFTCTRL, false}},
              "Copy lost after Menu confirmation");
    }

    CompanionKeys k("grp:ctrl_shift_toggle");
    k.select();
    check(k.client.chord(13, {KEY_LEFTCTRL, KEY_A}, k.client.key_layout(KEY_A)),
          "queue shortcut before cancellation");
    k.tick();
    auto release = k.r.dispatch(true);
    check(release != nullptr, "missing cancellable Shift wait");
    k.client.cancel();
    k.keys({KEY_LEFTMETA, -KEY_LEFTMETA});
    k.tick();
    k.r.dispatch();
    check(!k.host.busy() &&
              k.r.keys == Keys{{KEY_LEFTSHIFT, false}, {KEY_LEFTMETA, true}, {KEY_LEFTMETA, false}},
          "cancelled Ctrl wait delayed an unrelated Meta tap");
}

void cancelled_companion_modifiers() {
    CompanionKeys k("grp:alt_shift_toggle");
    k.select();
    k.keys({KEY_LEFTCTRL, KEY_LEFTALT});
    k.tick();
    auto sync = k.r.dispatch(true);
    check(sync && k.host.busy(), "missing Alt wait with Ctrl held");
    // The layout changes before Alt is sent. Meta joins the failed
    // chord, but the earlier Ctrl already went down and needs a real up.
    k.report(1u << 2, 1);
    k.keys({KEY_LEFTMETA, KEY_C, -KEY_C, -KEY_LEFTALT, -KEY_LEFTCTRL});
    k.tick();
    k.r.dispatch();
    Keys expected{{KEY_LEFTSHIFT, false}, {KEY_LEFTCTRL, true}, {KEY_LEFTCTRL, false}};
    check(k.r.keys == expected && k.host.busy(), "lost Ctrl up or forgot the second missing modifier");
    // Meta outlives Alt across host ticks. Drop its dependent key, then
    // allow an independent control and a fresh press of that same key.
    k.keys({KEY_F2, -KEY_F2, -KEY_LEFTMETA, KEY_F3, -KEY_F3, KEY_F2, -KEY_F2});
    k.tick();
    k.r.dispatch();
    expected.insert(expected.end(), {{KEY_F3, true}, {KEY_F3, false}, {KEY_F2, true}, {KEY_F2, false}});
    check(k.r.keys == expected && !k.host.busy() && !k.client.take_reset(),
          "cancelled modifiers escaped their gesture or swallowed a fresh control");
}

void cancelled_menu_remaps() {
    enum class Menu { Plain, Super, SharedSuper, Temporary, WithCtrl };
    for (const auto role :
         {Menu::Plain, Menu::Super, Menu::SharedSuper, Menu::Temporary, Menu::WithCtrl}) {
        for (const bool timeout : {false, true}) {
            // Ctrl+Menu selects the last layout, so start that case on
            // the first layout and cancel without changing groups.
            if (role == Menu::WithCtrl && !timeout) {
                continue;
            }
            const char* options = "grp:ctrl_shift_toggle";
            if (role == Menu::Super || role == Menu::SharedSuper) {
                options = "grp:ctrl_shift_toggle,altwin:menu_win";
            } else if (role == Menu::Temporary) {
                options = "grp:ctrl_shift_toggle,grp:menu_switch";
            } else if (role == Menu::WithCtrl) {
                options = "grp:ctrl_shift_toggle,grp:lctrl_lwin_rctrl_menu";
            }
            CompanionKeys k(options);
            k.select();
            k.keys({KEY_LEFTCTRL});
            k.tick();
            auto sync = k.r.dispatch(true);
            check(sync && k.host.busy(), "missing Ctrl wait before skipped Menu");
            if (role == Menu::SharedSuper) {
                // Menu would add a second owner of the same Mod4 bit.
                k.keys({KEY_LEFTMETA, KEY_COMPOSE, -KEY_LEFTMETA});
            } else {
                k.keys({KEY_COMPOSE});
            }
            k.keys({-KEY_LEFTCTRL, KEY_F3, -KEY_F3});
            if (!timeout) {
                k.report(0, 1);
            }
            const double now = timeout ? 1.15 : 1.01;
            k.tick(now);
            k.r.dispatch();
            Keys expected{{KEY_LEFTSHIFT, false}};
            if (role == Menu::Plain) {
                expected.insert(expected.end(), {{KEY_F3, true}, {KEY_F3, false}});
            }
            check(k.r.keys == expected && k.host.busy() == (role != Menu::Plain),
                  "skipped Menu lost its remap or blocked an independent control");

            // A late reply cannot replace the missing Menu down. Only
            // its real up ends the cancellation, even across host ticks.
            k.report(0, timeout ? 0 : 1);
            sync.reset();
            k.r.until([&] {
                k.tick(now);
                return !k.input.modifier_release_pending();
            });
            check(k.host.busy() == (role != Menu::Plain), "late reply changed skipped hold ownership");
            k.keys({-KEY_COMPOSE, KEY_F3, -KEY_F3});
            k.tick(now);
            k.r.dispatch();
            expected.insert(expected.end(), {{KEY_F3, true}, {KEY_F3, false}});
            check(k.r.keys == expected && !k.host.busy() && !k.client.take_reset(),
                  "skipped Menu suppressed a fresh F3 or reset the target");
        }
    }
}

void shortcut_while_arrow_held() {
    enum class Case { SameBatch, Later, StillHeld, PcShift, Timeout, Disconnect };
    for (const auto scenario : {Case::SameBatch, Case::Later, Case::StillHeld, Case::PcShift,
                                Case::Timeout, Case::Disconnect}) {
        CompanionKeys k("grp:ctrl_shift_toggle");
        k.keys({KEY_LEFTSHIFT, KEY_RIGHT});
        k.tick();
        k.report(1u);
        k.r.keys.clear();

        // One controller lets go of Shift and manually enters Ctrl+C
        // while the other still holds Right Arrow.
        k.keys({-KEY_LEFTSHIFT, KEY_LEFTCTRL, KEY_C, -KEY_C, -KEY_LEFTCTRL});
        if (scenario == Case::SameBatch) {
            // Only the first up belongs to the original arrow press.
            k.keys({-KEY_RIGHT, KEY_RIGHT, -KEY_RIGHT});
        }
        k.tick();
        auto sync = k.r.dispatch(true);
        check(sync && k.host.busy(), "held arrow bypassed the Shift release check");
        k.r.dispatch();
        Keys expected{{KEY_LEFTSHIFT, false}};
        if (scenario == Case::SameBatch) {
            expected.emplace_back(KEY_RIGHT, false);
        }
        check(k.r.keys == expected, "wrong keys before the Shift reply");

        if (scenario == Case::Later || scenario == Case::PcShift || scenario == Case::Timeout) {
            k.keys({-KEY_RIGHT});
            k.tick();
            k.r.dispatch();
            expected.emplace_back(KEY_RIGHT, false);
            check(k.r.keys == expected && k.host.busy(), "arrow repeat continued during the wait");
        }
        if (scenario == Case::Disconnect) {
            k.pc.lost();
            expected.emplace_back(KEY_RIGHT, false);
        } else if (scenario == Case::Timeout) {
            k.keys({KEY_F3, -KEY_F3});
            expected.insert(expected.end(), {{KEY_F3, true}, {KEY_F3, false}});
        } else {
            k.report(scenario == Case::PcShift ? 1u : 0);
            sync.reset();
            k.r.until([&] {
                k.tick();
                return !k.input.modifier_release_pending();
            });
            expected.emplace_back(KEY_LEFTCTRL, true);
            if (scenario != Case::PcShift) {
                expected.insert(expected.end(), {{KEY_C, true}, {KEY_C, false}});
            }
            expected.emplace_back(KEY_LEFTCTRL, false);
            if (scenario == Case::SameBatch) {
                expected.insert(expected.end(), {{KEY_RIGHT, true}, {KEY_RIGHT, false}});
            } else if (scenario == Case::StillHeld) {
                check(k.host.busy(), "shortcut released an arrow still held on the headset");
                k.keys({-KEY_RIGHT});
                expected.emplace_back(KEY_RIGHT, false);
            }
        }
        k.tick(1.15);
        k.r.dispatch();
        check(!k.host.busy() && k.r.keys == expected, "wrong shortcut or stranded arrow after Shift");
    }
}

void remapped_menu_during_shortcut() {
    // Menu supplies Super on this PC. Only the ordinary arrow may
    // leave the queue early, even if Menu up arrived before Arrow up.
    for (const bool arrow : {false, true}) {
        CompanionKeys k("grp:ctrl_shift_toggle,altwin:menu_win");
        k.select();
        k.keys({KEY_COMPOSE});
        Keys expected{{KEY_LEFTSHIFT, false}, {KEY_COMPOSE, true}};
        if (arrow) {
            k.keys({KEY_RIGHT});
            expected.emplace_back(KEY_RIGHT, true);
        }
        k.keys({KEY_LEFTCTRL, KEY_Q, -KEY_Q, -KEY_LEFTCTRL, -KEY_COMPOSE});
        if (arrow) {
            k.keys({-KEY_RIGHT});
            expected.emplace_back(KEY_RIGHT, false);
        }
        k.tick();
        auto sync = k.r.dispatch(true);
        k.r.dispatch();
        check(sync && k.host.busy() && k.r.keys == expected,
              "remapped Menu came up early or prevented Arrow release");
        k.report(1u << 6); // Shift is up, Mod4 is still held.
        sync.reset();
        k.r.until([&] {
            k.tick();
            return !k.host.busy();
        });
        k.r.dispatch();
        expected.insert(expected.end(), {{KEY_LEFTCTRL, true},
                                         {KEY_Q, true},
                                         {KEY_Q, false},
                                         {KEY_LEFTCTRL, false},
                                         {KEY_COMPOSE, false}});
        check(k.r.keys == expected, "Super did not span the entire Ctrl+Q shortcut");
    }

    // Menu can also select French only while held. Its down has no
    // modifier bit, but its up would change the meaning of the letter.
    CompanionKeys k("grp:ctrl_shift_toggle,grp:menu_switch");
    k.keys({KEY_COMPOSE});
    k.tick();
    k.report(0, 1);
    k.r.until([&] {
        k.tick();
        return k.input.preserves_shortcut_layout({}, KEY_Q) &&
               k.client.shortcut_code(XKB_KEY_a, 0) == KEY_Q;
    });
    k.keys({KEY_LEFTSHIFT, KEY_RIGHT, -KEY_RIGHT});
    k.tick();
    k.report(1u, 1);
    k.r.keys.clear();
    k.keys({-KEY_LEFTSHIFT, KEY_LEFTCTRL, KEY_Q, -KEY_Q, -KEY_LEFTCTRL, -KEY_COMPOSE});
    k.tick();
    auto sync = k.r.dispatch(true);
    k.r.dispatch();
    check(sync && k.r.keys == Keys{{KEY_LEFTSHIFT, false}},
          "temporary layout ended during the Shift wait");
    k.report(0, 1);
    sync.reset();
    k.r.until([&] {
        k.tick();
        return !k.host.busy();
    });
    k.r.dispatch();
    check(k.r.keys == Keys{{KEY_LEFTSHIFT, false},
                           {KEY_LEFTCTRL, true},
                           {KEY_Q, true},
                           {KEY_Q, false},
                           {KEY_LEFTCTRL, false},
                           {KEY_COMPOSE, false}} &&
              !k.input.preserves_shortcut_layout({}, KEY_Q),
          "Menu failed to preserve the temporary layout through Ctrl+A");
}

void layout_switch_after_pause() {
    for (bool ctrl : {false, true}) {
        for (bool pause : {false, true}) {
            Receiver r;
            r.layout = "us,fr";
            r.options = ctrl ? "grp:ctrl_shift_toggle" : "grp:rshift_toggle";
            Input input(r.connect(), [&] { return r.focus; });
            r.ready(input);
            auto hold = [&] {
                if (ctrl) {
                    input.send(KEY_LEFTCTRL, 1);
                }
                input.send(KEY_RIGHTSHIFT, 1);
            };
            auto release = [&] {
                input.send(KEY_RIGHTSHIFT, 0);
                if (ctrl) {
                    input.send(KEY_LEFTCTRL, 0);
                }
            };
            auto report = [&](unsigned group) {
                eis_device_keyboard_send_xkb_modifiers(r.keyboard, 0, 0, 0, group);
                r.until([&] {
                    return input.pump() && input.preserves_shortcut_layout({}, KEY_A) &&
                           input.shortcut_code(XKB_KEY_a, KEY_A) == (group ? KEY_Q : KEY_A);
                });
            };

            hold();
            report(1);
            if (pause) {
                // The compositor returns the paused keyboard to neutral.
                // Resume this very device with the same keymap object.
                const auto presses = r.keys.size();
                eis_device_pause(r.keyboard);
                r.until([&] { return !input.pump(); });
                eis_device_resume(r.keyboard);
                r.ready(input);
                check(r.keys.size() == presses, "pause sent redundant releases");
            } else {
                release();
            }
            report(0);
            r.keys.clear();

            const auto revision = input.shortcut_layout_revision();
            hold();
            release();
            check(!input.preserves_shortcut_layout({}, KEY_A) &&
                      input.deliver_shortcut({KEY_LEFTCTRL, KEY_A}, revision) == Delivery::Failure,
                  "repeated switch after resume allowed a stale Ctrl+A");
            report(1);
            check(r.keys.size() == (ctrl ? 4U : 2U), "unexpected keys during pending switch");
            check(input.deliver_shortcut({KEY_LEFTCTRL, KEY_Q}, input.shortcut_layout_revision()) ==
                      Delivery::Success,
                  "fresh shortcut refused after resume");
            r.until([&] { return r.keys.size() >= (ctrl ? 8U : 6U); });
            check(r.keys[r.keys.size() - 3] == Keys::value_type(KEY_Q, true),
                  "wrong position for A after the new layout was confirmed");
        }
    }
}

void external_layout_change_during_hold() {
    for (const unsigned initial : {0U, 1U}) {
        Receiver r;
        r.layout = "us,fr";
        r.options = "grp:win_menu_select";
        Input input(r.connect(), [&] { return r.focus; });
        r.ready(input);
        const auto report = [&](unsigned group) {
            eis_device_keyboard_send_xkb_modifiers(r.keyboard, 0, 0, 0, group);
            r.until([&] {
                return input.pump() && input.preserves_shortcut_layout({}, KEY_A) &&
                       input.shortcut_code(XKB_KEY_a, 0) == (group ? KEY_Q : KEY_A);
            });
        };

        report(initial);
        input.send(KEY_F3, 1);
        // The PC changes groups while the headset still has a key down.
        report(1 - initial);
        const auto revision = input.shortcut_layout_revision();
        const int old_a = input.shortcut_code(XKB_KEY_a, 0);
        const int selector = initial ? KEY_RIGHTMETA : KEY_LEFTMETA;
        input.send(selector, 1);
        input.send(selector, 0);
        input.send(KEY_F3, 0);
        check(input.deliver_shortcut({KEY_LEFTCTRL, old_a}, revision) == Delivery::Failure,
              "a held key hid a second layout switch and allowed stale Ctrl+A");
        report(initial);
        check(r.keys == Keys{{KEY_F3, true}, {selector, true}, {selector, false}, {KEY_F3, false}},
              "stale chord leaked or the held key was not released");
        const auto current_a = input.shortcut_code(XKB_KEY_a, 0);
        check(old_a != current_a &&
                  input.deliver_shortcut({KEY_LEFTCTRL, current_a}, input.shortcut_layout_revision()) ==
                      Delivery::Success,
              "fresh Ctrl+A failed after overlapping switches");
        r.until([&] { return r.keys.size() >= 8; });
        check(r.keys[5] == Keys::value_type(static_cast<unsigned>(current_a), true),
              "wrong A position after an external switch");

        // The reported group can also change before a previous sync has
        // been collected. A repeat of the selector must then own a new reply.
        report(1 - initial);
        input.send(KEY_F3, 1);
        input.send(selector, 1);
        input.send(selector, 0);
        auto previous = r.dispatch(true);
        check(previous != nullptr, "missing first selector sync");
        eis_device_keyboard_send_xkb_modifiers(r.keyboard, 0, 0, 0, initial);
        eis_device_keyboard_send_xkb_modifiers(r.keyboard, 0, 0, 0, 1 - initial);
        const auto before = input.shortcut_layout_revision();
        r.until([&] {
            return input.pump() && input.shortcut_layout_revision() > before &&
                   input.shortcut_code(XKB_KEY_a, 0) == old_a;
        });
        input.send(selector, 1);
        input.send(selector, 0);
        input.send(KEY_F3, 0);
        previous.reset();
        eis_dispatch(r.server);
        check(input.pump() && !input.preserves_shortcut_layout({}, old_a),
              "first reply cleared the guard for the repeated selector");
        report(initial);
    }
}

void momentary_layout_release() {
    for (bool external : {false, true}) {
        for (unsigned initial : {0U, 1U}) {
            Receiver r;
            r.layout = "us,fr";
            r.options = "grp:rctrl_switch";
            Input input(r.connect(), [&] { return r.focus; });
            r.ready(input);
            const auto report = [&](unsigned group) {
                eis_device_keyboard_send_xkb_modifiers(r.keyboard, 0, 0, 0, group);
                r.until([&] {
                    return input.pump() && input.preserves_shortcut_layout({}, KEY_A) &&
                           input.shortcut_code(XKB_KEY_a, 0) == (group ? KEY_Q : KEY_A);
                });
            };
            report(initial);
            input.send(KEY_RIGHTCTRL, 1);
            report(1 - initial);
            if (external) {
                // The PC switches the underlying group while Right Ctrl
                // is still selecting the other layout temporarily.
                report(initial);
            }
            const auto revision = input.shortcut_layout_revision();
            const auto stale = input.shortcut_code(XKB_KEY_a, 0);
            input.send(KEY_RIGHTCTRL, 0);
            check(input.deliver_shortcut({KEY_LEFTCTRL, stale}, revision) == Delivery::Failure,
                  "a temporary layout release allowed stale Ctrl+A");
            report(external ? 1 - initial : initial);
            check(r.keys == Keys{{KEY_RIGHTCTRL, true}, {KEY_RIGHTCTRL, false}},
                  "temporary selector leaked a shortcut or lost its release");
            const auto current = input.shortcut_code(XKB_KEY_a, 0);
            check(current != stale &&
                      input.deliver_shortcut({KEY_LEFTCTRL, current},
                                             input.shortcut_layout_revision()) == Delivery::Success,
                  "fresh Ctrl+A refused after releasing temporary layout");
        }
    }
}

void layout_change_before_ctrl_report() {
    for (bool timely : {true, false}) {
        Receiver r;
        r.layout = "us,fr";
        r.options = "grp:ctrl_shift_toggle";
        Input input(r.connect(), [&] { return r.focus; });
        r.ready(input);
        input.send(KEY_LEFTCTRL, 1);
        // The compositor switched to French just before processing Ctrl.
        // Its group report can reach the PC before its Ctrl report.
        eis_device_keyboard_send_xkb_modifiers(r.keyboard, 0, 0, 0, 1);
        if (timely) {
            eis_device_keyboard_send_xkb_modifiers(r.keyboard, 1u << 2, 0, 0, 1);
        }
        r.until([&] { return input.pump() && input.shortcut_code(XKB_KEY_a, 0) == KEY_Q; });
        const auto french = input.shortcut_layout_revision();
        input.send(KEY_LEFTSHIFT, 1);
        input.send(KEY_LEFTSHIFT, 0);
        input.send(KEY_LEFTCTRL, 0);
        check(input.deliver_shortcut({KEY_LEFTCTRL, KEY_Q}, french) == Delivery::Failure,
              "an older group report hid the Ctrl+Shift layout switch");
        eis_device_keyboard_send_xkb_modifiers(r.keyboard, 0, 0, 0, 0);
        r.until([&] {
            return input.pump() && input.preserves_shortcut_layout({}, KEY_A) &&
                   input.shortcut_code(XKB_KEY_a, 0) == KEY_A;
        });
        check(r.keys == Keys{{KEY_LEFTCTRL, true},
                             {KEY_LEFTSHIFT, true},
                             {KEY_LEFTSHIFT, false},
                             {KEY_LEFTCTRL, false}},
              "stale shortcut or stranded modifier after Ctrl+Shift");
        check(input.deliver_shortcut({KEY_LEFTCTRL, KEY_A}, input.shortcut_layout_revision()) ==
                  Delivery::Success,
              "fresh shortcut failed after Ctrl feedback");
    }
}

// The stock US/French map uses the Control modifier bit for all
// three forms of Ctrl. The PC may change any of them without a remote key.
void report_pc_ctrl(Receiver& r, xkb_state_component component) {
    constexpr unsigned ctrl = 1u << 2;
    eis_device_keyboard_send_xkb_modifiers(r.keyboard, component == XKB_STATE_MODS_DEPRESSED ? ctrl : 0,
                                           component == XKB_STATE_MODS_LATCHED ? ctrl : 0,
                                           component == XKB_STATE_MODS_LOCKED ? ctrl : 0, 0);
    r.dispatch();
}

void pc_modifier_released_during_remote_hold(xkb_state_component component) {
    for (const int key : {KEY_F5, KEY_LEFTSHIFT}) {
        Receiver r;
        r.layout = "us,fr";
        r.options = "grp:ctrl_shift_toggle";
        Input input(r.connect(), [&] { return r.focus; });
        r.ready(input);
        input.send(KEY_F4, 1);
        report_pc_ctrl(r, component);
        check(input.pump(), "missing PC Ctrl");
        input.send(key, 1);
        input.send(key, 0);
        const bool switched = key == KEY_LEFTSHIFT;
        check(input.preserves_shortcut_layout({}, KEY_A) != switched,
              "wrong layout decision with PC Ctrl held");

        // The PC lets Ctrl go without a matching key-up from us. Shift
        // alone must no longer be interpreted as a layout switch.
        eis_device_keyboard_send_xkb_modifiers(r.keyboard, 0, 0, 0, switched ? 1 : 0);
        r.until([&] { return input.pump() && input.preserves_shortcut_layout({}, KEY_A); });
        input.send(KEY_LEFTSHIFT, 1);
        input.send(KEY_LEFTSHIFT, 0);
        input.send(KEY_F4, 0);
        check(input.preserves_shortcut_layout({}, KEY_A),
              "a released PC modifier blocked a later key during the same remote hold");
    }
}

void pc_modifier_during_remote_hold(xkb_state_component component) {
    for (const bool hold : {false, true}) {
        Receiver r;
        r.layout = "us,fr";
        r.options = "grp:ctrl_shift_toggle";
        Input input(r.connect(), [&] { return r.focus; });
        r.ready(input);
        if (hold) {
            input.send(KEY_F4, 1);
            r.until([&] { return r.keys.size() == 1; });
        }
        // A Ctrl pressed on the PC is reported before remote Shift. The
        // group itself has not changed yet. No Ctrl release is ours to send.
        report_pc_ctrl(r, component);
        check(input.pump(), "PC modifier report interrupted input");
        const auto old = input.shortcut_layout_revision();
        input.send(KEY_LEFTSHIFT, 1);
        input.send(KEY_LEFTSHIFT, 0);
        if (hold) {
            input.send(KEY_F4, 0);
        }
        check(input.deliver_shortcut({KEY_LEFTCTRL, KEY_A}, old) == Delivery::Failure,
              "PC Ctrl plus remote Shift allowed Ctrl+A on a stale layout");
        eis_device_keyboard_send_xkb_modifiers(r.keyboard, 0, 0, 0, 1);
        r.until([&] {
            return input.pump() && input.preserves_shortcut_layout({}, KEY_Q) &&
                   input.shortcut_code(XKB_KEY_a, KEY_A) == KEY_Q;
        });
        const Keys expected =
            hold ? Keys{{KEY_F4, true}, {KEY_LEFTSHIFT, true}, {KEY_LEFTSHIFT, false}, {KEY_F4, false}}
                 : Keys{{KEY_LEFTSHIFT, true}, {KEY_LEFTSHIFT, false}};
        check(r.keys == expected, "extra key or missing remote release");
        check(input.deliver_shortcut({KEY_LEFTCTRL, KEY_Q}, input.shortcut_layout_revision()) ==
                  Delivery::Success,
              "new layout unusable after PC Ctrl release");
    }
}

void confirmed_layout_modifier(bool overlap, bool tap_right_shift) {
    for (const bool menu : {false, true}) {
        Receiver r;
        r.layout = "us,fr";
        const bool left_only = overlap || tap_right_shift;
        r.options = left_only
                        ? (menu ? "grp:lctrl_lshift_toggle,grp:menu_toggle" : "grp:lctrl_lshift_toggle")
                        : (menu ? "grp:ctrl_shift_toggle,grp:menu_toggle" : "grp:ctrl_shift_toggle");
        Input input(r.connect(), [&] { return r.focus; });
        r.ready(input);
        report_pc_ctrl(r, XKB_STATE_MODS_DEPRESSED);
        check(input.pump(), "PC Ctrl before remote Shift");
        constexpr unsigned ctrl = 1u << 2, shift = 1u;
        if (overlap) {
            eis_device_keyboard_send_xkb_modifiers(r.keyboard, ctrl | shift, 0, 0, 0);
            r.dispatch();
            check(input.pump(), "PC Right Shift press");
        }
        input.send(KEY_LEFTSHIFT, 1);
        // Remote Left Shift acts as a selector. A separate Right Shift
        // on the PC can supply the same Shift bit at confirmation.
        eis_device_keyboard_send_xkb_modifiers(r.keyboard, ctrl | (overlap ? shift : 0), 0, 0, 1);
        r.until([&] {
            return input.pump() && input.preserves_shortcut_layout({}, KEY_Q) &&
                   input.shortcut_code(XKB_KEY_a, 0) == KEY_Q;
        });
        if (overlap) {
            eis_device_keyboard_send_xkb_modifiers(r.keyboard, ctrl, 0, 0, 1);
            r.dispatch();
            check(input.pump(), "PC Right Shift release");
        }
        eis_device_keyboard_send_xkb_modifiers(r.keyboard, 0, 0, 0, 1);
        r.dispatch();
        check(input.pump(), "PC Ctrl release");
        if (tap_right_shift) {
            // The PC has already reported zero. A new Shift tap must not
            // revive the selector still held on the headset.
            for (const bool down : {true, false}) {
                input.send(KEY_RIGHTSHIFT, down);
                eis_device_keyboard_send_xkb_modifiers(r.keyboard, down ? shift : 0, 0, 0, 1);
                r.until([&] { return input.pump() && input.preserves_shortcut_layout({}, KEY_Q); });
            }
        }
        const auto french = input.shortcut_layout_revision();
        // With no active Shift, Menu toggles the group, Ctrl does not.
        const int next = menu ? KEY_COMPOSE : (left_only ? KEY_LEFTCTRL : KEY_RIGHTCTRL);
        input.send(next, 1);
        input.send(next, 0);
        input.send(KEY_LEFTSHIFT, 0);
        const bool sent = input.deliver_shortcut({KEY_LEFTCTRL, KEY_Q}, french) == Delivery::Success;
        check(sent != menu,
              menu ? "stale Shift hid the Menu switch" : "stale Shift blocked valid Ctrl+A");
        eis_device_keyboard_send_xkb_modifiers(r.keyboard, 0, 0, 0, menu ? 0 : 1);
        Keys expected{{KEY_LEFTSHIFT, true}};
        if (tap_right_shift) {
            expected.insert(expected.end(), {{KEY_RIGHTSHIFT, true}, {KEY_RIGHTSHIFT, false}});
        }
        expected.insert(expected.end(), {{next, true}, {next, false}, {KEY_LEFTSHIFT, false}});
        if (!menu) {
            expected.insert(
                expected.end(),
                {{KEY_LEFTCTRL, true}, {KEY_Q, true}, {KEY_Q, false}, {KEY_LEFTCTRL, false}});
        }
        r.until([&] {
            return input.pump() && input.preserves_shortcut_layout({}, KEY_A) &&
                   r.keys.size() >= expected.size();
        });
        check(r.keys == expected && input.shortcut_code(XKB_KEY_a, 0) == (menu ? KEY_A : KEY_Q),
              "unexpected shortcut or layout after Shift release");
    }
}

void overlapping_remote_shifts() {
    enum class Sequence { BothBeforeReply, ReplyBetween, OnlyRightSwitches };
    for (auto sequence :
         {Sequence::BothBeforeReply, Sequence::ReplyBetween, Sequence::OnlyRightSwitches}) {
        for (bool menu : {false, true}) {
            Receiver r;
            r.layout = "us,fr";
            const bool both = sequence != Sequence::OnlyRightSwitches;
            r.options = both ? "grp:ctrl_shift_toggle,grp:menu_toggle"
                             : "grp:rctrl_rshift_toggle,grp:menu_toggle";
            Input input(r.connect(), [&] { return r.focus; });
            r.ready(input);
            constexpr unsigned ctrl = 1u << 2, shift = 1u;
            const auto report = [&](unsigned mods, unsigned group) {
                eis_device_keyboard_send_xkb_modifiers(r.keyboard, mods, 0, 0, group);
                r.dispatch();
                check(input.pump(), "missing overlapping Shift report");
            };
            // PC Ctrl makes either both Shifts or just Right Shift switch
            // layouts. In the latter case Left Shift stays a real modifier.
            report(ctrl, both ? 1 : 0);
            input.send(KEY_LEFTSHIFT, 1);
            auto first = r.dispatch(true);
            check(bool(first) == both, "unexpected first Shift sync");
            report(both ? ctrl : ctrl | shift, 0);
            if (sequence == Sequence::ReplyBetween) {
                first.reset();
                r.until([&] { return input.pump() && input.preserves_shortcut_layout({}, KEY_A); });
            }
            input.send(KEY_RIGHTSHIFT, 1);
            auto second = r.dispatch(true);
            check(second != nullptr, "missing second Shift sync");
            report(both ? ctrl : ctrl | shift, 1);
            first.reset();
            second.reset();
            r.until([&] {
                return input.pump() && input.preserves_shortcut_layout({}, KEY_Q) &&
                       input.shortcut_code(XKB_KEY_a, 0) == KEY_Q;
            });
            report(both ? 0 : shift, 1); // Release PC Ctrl.
            input.send(KEY_LEFTSHIFT, 0);
            report(0, 1);
            r.until([&] { return input.pump() && input.preserves_shortcut_layout({}, KEY_Q); });
            // Retapping Left Shift must not revive the count for Right Shift.
            input.send(KEY_LEFTSHIFT, 1);
            report(shift, 1);
            input.send(KEY_LEFTSHIFT, 0);
            report(0, 1);
            const auto french = input.shortcut_layout_revision();
            const int next = menu ? KEY_COMPOSE : KEY_RIGHTCTRL;
            input.send(next, 1);
            input.send(next, 0);
            input.send(KEY_RIGHTSHIFT, 0);
            const auto result = input.deliver_shortcut({KEY_LEFTCTRL, KEY_Q}, french);
            check(result == (menu ? Delivery::Failure : Delivery::Success),
                  menu ? "overlapping Shifts hid Menu switch" : "overlapping Shifts blocked Ctrl+A");
            r.dispatch();
            Keys expected{{KEY_LEFTSHIFT, true}, {KEY_RIGHTSHIFT, true}, {KEY_LEFTSHIFT, false},
                          {KEY_LEFTSHIFT, true}, {KEY_LEFTSHIFT, false}, {next, true},
                          {next, false},         {KEY_RIGHTSHIFT, false}};
            if (!menu) {
                expected.insert(
                    expected.end(),
                    {{KEY_LEFTCTRL, true}, {KEY_Q, true}, {KEY_Q, false}, {KEY_LEFTCTRL, false}});
            }
            check(r.keys == expected, "unexpected key or lost release after overlapping Shifts");
        }
    }
}

enum class AfterShiftRelease { Shortcut, ToggleMenu, HoldToggle, HoldTemporary };

void delayed_shared_shift_release(AfterShiftRelease action) {
    for (const bool pending : {false, true}) {
        Receiver r;
        r.layout = "us,fr";
        const bool temporary = action == AfterShiftRelease::HoldTemporary;
        r.options = temporary ? "grp:rctrl_rshift_toggle,grp:menu_switch"
                              : "grp:rctrl_rshift_toggle,grp:menu_toggle";
        Input input(r.connect(), [&] { return r.focus; });
        r.ready(input);
        constexpr unsigned shift = 1u, ctrl = 1u << 2;
        const auto report = [&](unsigned mods, unsigned group) {
            eis_device_keyboard_send_xkb_modifiers(r.keyboard, mods, 0, 0, group);
            r.dispatch();
            check(input.pump(), "missing mixed Shift report");
        };
        // Only Left Shift supplies the Shift bit. PC Ctrl turns Right Shift
        // into a selector, even though both count as Shift in the local probe.
        report(ctrl, 0);
        input.send(KEY_LEFTSHIFT, 1);
        report(ctrl | shift, 0);
        input.send(KEY_RIGHTSHIFT, 1);
        auto selector = r.dispatch(true);
        check(selector != nullptr, "missing Right Shift sync");
        report(ctrl | shift, 1);
        if (!pending) {
            selector.reset();
            r.until([&] { return input.pump() && input.preserves_shortcut_layout({}, KEY_Q); });
        }
        report(shift, 1);
        check(input.shortcut_code(XKB_KEY_a, 0) == KEY_Q, "missing French layout");
        const auto french = input.shortcut_layout_revision();
        input.send(KEY_LEFTSHIFT, 0);
        auto release = r.dispatch(true);
        check(release != nullptr, "mixed Shift release had no sync");
        selector.reset();
        eis_dispatch(r.server);
        check(input.pump() && !input.preserves_shortcut_layout({}, KEY_Q),
              "selector reply cleared the newer release guard");

        if (action == AfterShiftRelease::Shortcut) {
            // Neither key-up changes the layout. A check solely for Shift
            // can end now, but an earlier unconfirmed switch still matters.
            input.send(KEY_RIGHTSHIFT, 0);
            const auto result = input.deliver_shortcut({KEY_LEFTCTRL, KEY_Q}, french);
            check(result == (pending ? Delivery::Failure : Delivery::Success),
                  pending ? "final release discarded an earlier switch"
                          : "final release blocked a confirmed shortcut");
            report(0, 1);
            release.reset();
            r.until([&] { return input.pump() && input.preserves_shortcut_layout({}, KEY_Q); });
            if (pending) {
                check(input.deliver_shortcut({KEY_LEFTCTRL, KEY_Q}, french) == Delivery::Success,
                      "confirmed shortcut still blocked after release reply");
            }
            r.dispatch();
            check(r.keys == Keys{{KEY_LEFTSHIFT, true},
                                 {KEY_RIGHTSHIFT, true},
                                 {KEY_LEFTSHIFT, false},
                                 {KEY_RIGHTSHIFT, false},
                                 {KEY_LEFTCTRL, true},
                                 {KEY_Q, true},
                                 {KEY_Q, false},
                                 {KEY_LEFTCTRL, false}},
                  "lost Shift release or unexpected French shortcut");
            continue;
        }

        // Menu reaches the compositor before the Shift clear reaches us.
        input.send(KEY_COMPOSE, 1);
        auto menu = r.dispatch(true);
        check(menu != nullptr, "Menu did not renew the mixed Shift guard");
        const auto release_keys = [&] {
            input.send(KEY_COMPOSE, 0);
            input.send(KEY_RIGHTSHIFT, 0);
        };
        const bool tap = action == AfterShiftRelease::ToggleMenu;
        if (tap) {
            release_keys();
        }
        report(0, 1);
        release.reset();
        eis_dispatch(r.server);
        check(input.pump() && !input.preserves_shortcut_layout({}, KEY_Q),
              "Shift release reply cleared the Menu guard");
        if (tap) {
            check(input.deliver_shortcut({KEY_LEFTCTRL, KEY_Q}, french) == Delivery::Failure,
                  "release reply allowed stale French Ctrl+A after Menu");
        }
        report(0, 0);
        menu.reset();
        r.until([&] { return input.pump() && input.preserves_shortcut_layout({}, KEY_A); });
        check(input.shortcut_code(XKB_KEY_a, 0) == KEY_A, "Menu did not select US");
        if (!tap) {
            // The US mapping can reach the headset while Menu is held.
            // Only a momentary selector changes layout again on release.
            const auto us = input.shortcut_layout_revision();
            release_keys();
            auto up = r.dispatch(true);
            check(bool(up) == temporary, "wrong layout sync on Menu release");
            if (temporary) {
                check(input.deliver_shortcut({KEY_LEFTCTRL, KEY_A}, us) == Delivery::Failure,
                      "temporary Menu release allowed stale US Ctrl+A");
                report(0, 1);
                up.reset();
                r.until([&] { return input.pump() && input.preserves_shortcut_layout({}, KEY_Q); });
            }
        }
        const int current = temporary ? KEY_Q : KEY_A;
        check(input.shortcut_code(XKB_KEY_a, 0) == current &&
                  input.deliver_shortcut({KEY_LEFTCTRL, current}, input.shortcut_layout_revision()) ==
                      Delivery::Success,
              "fresh Ctrl+A blocked after Menu reply");
        r.dispatch();
        check(r.keys == Keys{{KEY_LEFTSHIFT, true},
                             {KEY_RIGHTSHIFT, true},
                             {KEY_LEFTSHIFT, false},
                             {KEY_COMPOSE, true},
                             {KEY_COMPOSE, false},
                             {KEY_RIGHTSHIFT, false},
                             {KEY_LEFTCTRL, true},
                             {current, true},
                             {current, false},
                             {KEY_LEFTCTRL, false}},
              "stale shortcut or missing release during mixed Shift switch");
    }
}

void ordinary_shared_shift_release() {
    Receiver r;
    r.layout = "us,fr";
    r.options = "grp:rwin_toggle";
    Input input(r.connect(), [&] { return r.focus; });
    r.ready(input);
    input.send(KEY_LEFTSHIFT, 1);
    input.send(KEY_RIGHTSHIFT, 1);
    // An unrelated layout switch confirms both genuine Shift presses.
    input.send(KEY_RIGHTMETA, 1);
    input.send(KEY_RIGHTMETA, 0);
    eis_device_keyboard_send_xkb_modifiers(r.keyboard, 1u, 0, 0, 1);
    r.until([&] {
        return input.pump() && input.preserves_shortcut_layout({}, KEY_Q) &&
               input.shortcut_code(XKB_KEY_a, 0) == KEY_Q;
    });
    input.send(KEY_LEFTSHIFT, 0);
    input.send(KEY_RIGHTSHIFT, 0);
    check(!r.dispatch(true) && input.preserves_shortcut_layout({}, KEY_Q),
          "ordinary Shift release started an unnecessary layout sync");
}

void overlapping_shift_after_confirmation() {
    Receiver r;
    r.layout = "us,fr";
    r.options = "grp:lctrl_lshift_toggle,grp:menu_toggle";
    Input input(r.connect(), [&] { return r.focus; });
    r.ready(input);
    constexpr unsigned shift = 1u, ctrl = 1u << 2;
    const auto report = [&](unsigned depressed) {
        eis_device_keyboard_send_xkb_modifiers(r.keyboard, depressed, 0, 0, 1);
        r.dispatch();
        check(input.pump(), "modifier report during overlapping Shift presses");
    };
    eis_device_keyboard_send_xkb_modifiers(r.keyboard, ctrl | shift, 0, 0, 0);
    r.dispatch();
    input.send(KEY_LEFTSHIFT, 1); // Selector. PC Right Shift owns the reported Shift bit.
    report(ctrl | shift);
    r.until([&] { return input.pump() && input.preserves_shortcut_layout({}, KEY_Q); });
    const auto french = input.shortcut_layout_revision();
    // A new remote Shift can claim that bit while the PC's release
    // report is still in transit. Only the new reply covers this press.
    input.send(KEY_RIGHTSHIFT, 1);
    auto newer = r.dispatch(true);
    check(newer != nullptr, "same-bit Shift press had no confirmation");
    report(0);
    check(!input.preserves_shortcut_layout({}, KEY_Q), "old PC release retired a newer Shift");
    report(shift);
    newer.reset();
    r.until([&] { return input.pump() && input.preserves_shortcut_layout({}, KEY_Q); });
    input.send(KEY_RIGHTSHIFT, 0);
    report(0);
    input.send(KEY_COMPOSE, 1);
    input.send(KEY_COMPOSE, 0);
    input.send(KEY_LEFTSHIFT, 0);
    check(input.deliver_shortcut({KEY_LEFTCTRL, KEY_Q}, french) == Delivery::Failure,
          "released overlapping Shift still hid a layout switch");
}

void modifier_after_layout_ping() {
    Receiver r;
    r.layout = "us,fr";
    r.options = "grp:ctrl_shift_toggle,grp:menu_toggle";
    Input input(r.connect(), [&] { return r.focus; });
    r.ready(input);
    input.send(KEY_COMPOSE, 1);
    input.send(KEY_COMPOSE, 0);
    auto first = r.dispatch(true);
    check(first != nullptr, "missing Menu layout sync");
    eis_device_keyboard_send_xkb_modifiers(r.keyboard, 0, 0, 0, 1);
    r.until([&] { return input.pump() && input.shortcut_code(XKB_KEY_a, 0) == KEY_Q; });

    // The Menu confirmation says no modifiers, but does not cover Ctrl.
    // Ctrl must still combine with Shift even before its own report arrives.
    input.send(KEY_LEFTCTRL, 1);
    first.reset();
    eis_dispatch(r.server);
    check(input.pump() && !input.preserves_shortcut_layout({}, KEY_Q),
          "old layout reply retired a newer Ctrl press");
    const auto french = input.shortcut_layout_revision();
    input.send(KEY_LEFTSHIFT, 1);
    input.send(KEY_LEFTSHIFT, 0);
    input.send(KEY_LEFTCTRL, 0);
    check(input.deliver_shortcut({KEY_LEFTCTRL, KEY_Q}, french) == Delivery::Failure,
          "pending Ctrl was lost during layout reconciliation");
    eis_device_keyboard_send_xkb_modifiers(r.keyboard, 0, 0, 0, 0);
    r.until([&] {
        return input.pump() && input.preserves_shortcut_layout({}, KEY_A) &&
               input.shortcut_code(XKB_KEY_a, 0) == KEY_A;
    });
    check(r.keys.size() == 6, "unexpected keys during overlapping confirmations");
}

void layout_reply_across_pause() {
    // Right Meta selects French, Left Meta selects US. Unlike a toggle,
    // selecting group zero on a fresh, unseeded XKB state looks like a no-op.
    for (const bool late_report : {false, true}) {
        Receiver r;
        r.layout = "us,fr";
        r.options = "grp:win_menu_select";
        Input input(r.connect(), [&] { return r.focus; });
        r.ready(input);
        input.send(KEY_RIGHTMETA, 1);
        input.send(KEY_RIGHTMETA, 0);
        auto old_sync = r.dispatch(true);
        check(old_sync && !input.preserves_shortcut_layout({}, KEY_A), "missing first layout sync");
        if (!late_report) {
            eis_device_keyboard_send_xkb_modifiers(r.keyboard, 0, 0, 0, 1);
        }
        eis_device_pause(r.keyboard);
        r.until([&] { return !input.pump(); });
        eis_device_resume(r.keyboard);
        if (!late_report) {
            eis_device_keyboard_send_xkb_modifiers(r.keyboard, 0, 0, 0, 1);
        }
        r.ready(input);
        if (late_report) {
            eis_device_keyboard_send_xkb_modifiers(r.keyboard, 0, 0, 0, 1);
        }
        r.until([&] { return input.pump() && input.shortcut_code(XKB_KEY_a, KEY_A) == KEY_Q; });
        check(!input.preserves_shortcut_layout({}, KEY_Q), "pause dropped layout guard");
        const auto french = input.shortcut_layout_revision();
        input.send(KEY_LEFTMETA, 1);
        input.send(KEY_LEFTMETA, 0);
        old_sync.reset();
        eis_dispatch(r.server); // Flush only the old reply. Leave the second sync queued.
        check(input.pump() && !input.preserves_shortcut_layout({}, KEY_Q) &&
                  input.deliver_shortcut({KEY_LEFTCTRL, KEY_Q}, french) == Delivery::Failure,
              "pre-pause reply allowed Ctrl+A to land as Ctrl+Q");
        eis_device_keyboard_send_xkb_modifiers(r.keyboard, 0, 0, 0, 0);
        r.until([&] {
            return input.pump() && input.preserves_shortcut_layout({}, KEY_A) &&
                   input.shortcut_code(XKB_KEY_a, KEY_A) == KEY_A;
        });
        check(r.keys.size() == 4 && input.shortcut_layout_revision() != french,
              "wrong physical keys or layout after resume");
        check(input.deliver_shortcut({KEY_LEFTCTRL, KEY_A}, input.shortcut_layout_revision()) ==
                  Delivery::Success,
              "fresh shortcut still blocked after layout report");
    }
}

void companion_retiring_receipt() {
    enum class End { Close, Peer, Timeout, Reconnect };
    for (const auto end : {End::Close, End::Peer, End::Timeout, End::Reconnect}) {
        for (const bool confirmed : {false, true}) {
            CompanionLink link([](const std::string&) {});
            CompanionClient source;
            link.begin("old", 1);
            link.event("play-data", "old focus 9 1 0", 1);
            source.update(&link, 9, 1);
            check(source.text(14, "test", false), "submit before stream ends");
            if (confirmed) {
                link.event("play-data", "old result 9 14 1", 1);
            }
            switch (end) {
            case End::Close:
                link.close();
                break;
            case End::Peer:
                link.event("play-end", "old", 1);
                break;
            case End::Timeout:
                link.tick(4);
                break;
            case End::Reconnect:
                link.begin("new", 1);
                break;
            }
            link.event("play-data", "old result 9 14 1", 4);
            link.event("play-data", "new result 9 14 1", 4);
            source.update(&link, 0, 4);
            check(!source.ready() && source.result(14) == confirmed && !source.result(14),
                  "lost confirmation or accepted a result after link retirement");
        }
    }
    for (const auto& [reply, accepted] :
         std::vector<std::pair<std::string, bool>>{{"session result 9 14 1", true},
                                                   {"session result 9 14 0", false},
                                                   {"session result 8 14 1", false},
                                                   {"session result 9 15 1", false},
                                                   {"other result 9 14 1", false}}) {
        CompanionLink link([](const std::string&) {});
        CompanionClient source;
        link.begin("session", 1);
        link.event("play-data", "session focus 9 1 0", 1);
        source.update(&link, 9, 1);
        check(source.text(14, "test", false), "submit before request closure");
        link.event("play-data", reply, 1);
        source.update(&link, 0, 1);
        link.event("play-data", "session result 9 14 1", 1);
        source.update(&link, 10, 1);
        check(source.result(14) == accepted && !source.result(14),
              "receipt crossed requests or was discarded at closure");
    }
}

void companion_input() {
    Receiver r;
    r.layout = "fr,us";
    r.variant = ",dvorak";
    Input input(r.connect(), [&] { return r.focus; });
    input.set_unicode_entry(false);
    r.ready(input);
    CompanionHost host(input);
    struct Local : NullSink {
        bool text_available() override { return true; }
    } local;
    int pair[2]{};
    check(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, pair), "mock stream");
    NativeReplacement keyboard(local, pair[0]);
    const std::string state =
        R"({"op":"state","version":1,"request":9,"open":true,"eligible":true,"active":true,)"
        R"("stream":true,"streamPid":123})";
    check(send(pair[1], state.data(), state.size(), 0) > 0, "test stream session");
    keyboard.poll(1);
    keyboard.route(true);
    check(keyboard.state().stream_pid == 123, "missing Steam client");
    double now = 1;
    auto relay = [&](CompanionLink& other, const std::string& message) {
        check(message.starts_with("play-send "), "unexpected transport");
        other.event("play-data", message.substr(10), now);
    };
    CompanionLink* remote{};
    CompanionLink frame([&](auto& data) { relay(*remote, data); });
    CompanionLink pc([&](auto& data) { relay(frame, data); });
    remote = &pc;
    frame.begin("session", now);
    pc.begin("session", now);
    const auto pump = [&] {
        now += .005;
        keyboard.companion(&frame, now);
        host.tick(&pc, true, now);
        keyboard.companion(&frame, now);
        r.dispatch();
    };
    pump();
    check(host.typing() && keyboard.compositor_repeats(), "ready target");
    for (const bool disconnect : {false, true}) {
        // The PC accepts the first chunk, then the bridge closes the Steam
        // request before the headset polls the already queued result.
        OutputController queue(keyboard);
        queue.set_enabled(true);
        const std::string phrase(64, 'x');
        check(queue.commit_dictation_text(phrase), "queue stream dictation");
        queue.tick(now += .005);
        host.tick(&pc, true, now);
        r.until([&] { return !r.commits.empty(); });
        check(r.commits.size() == 1 && r.commits.front().size() == 32, "wrong first speech chunk");
        const std::string closed = R"({"op":"state","version":1,"open":false,"streamPid":123})";
        check(send(pair[1], closed.data(), closed.size(), 0) > 0, "close Steam request");
        keyboard.poll(now);
        if (disconnect) {
            frame.close(); // SettingsSync::play_client(0) before the client poll
        }
        keyboard.companion(&frame, now);
        check(queue.interrupt_dictation().text == phrase.substr(32), "retry repeated confirmed speech");
        check(send(pair[1], state.data(), state.size(), 0) > 0, "resume Steam request");
        keyboard.poll(now);
        if (disconnect) {
            frame.begin("resumed", now);
            pc.begin("resumed", now);
        }
        pump();
        check(keyboard.active_companion() && keyboard.take_input_reset(), "did not resume stream");
        r.commits.clear();
    }
    {
        // The headset gets a new PC target before the release event, while
        // its Steam request and dashboard state stay the same.
        struct Temp {
            std::string path = "/tmp/fk-companion-app-XXXXXX";
            Temp() { check(mkdtemp(path.data()), "temporary app profile"); }
            ~Temp() {
                std::error_code error;
                fs::remove_all(path, error);
            }
        } temp;
        Options options;
        options.mode = Mode::Vr;
        options.config_dir = temp.path;
        options.anthy_home = temp.path;
        options.start_enabled = true;
        options.input = InputBackend::Ei;
        Settings settings;
        settings.key_flicks = true;
        save_settings(options.config_dir, settings);
        App app(options, keyboard);
        app.set_native_session(true);
        app.set_native_request(9);
        app.set_interaction_active(true);
        auto tick = [&] {
            pump();
            app.update_companion(keyboard.active_companion());
            app.tick(now);
        };
        tick();
        auto point = [&](std::string_view action) {
            const auto view = app.view();
            for (const auto& key : view.layout->keys) {
                if (key.action == action) {
                    const auto rect = panel_rect(view, key.bounds);
                    return std::pair{rect.x + rect.width / 2, rect.y + rect.height / 2};
                }
            }
            throw std::runtime_error("missing test key");
        };
        const auto [x, y] = point("Digit2");
        check(app.down(1, x, y, now), "hold Pull for Shift");
        tick();
        check(r.keys.empty() && r.commits.empty(), "tap was not deferred");
        ++r.focus.serial;
        pump();
        pump();
        check(keyboard.active_companion(), "new focus not ready");
        app.update_companion(keyboard.active_companion());
        app.up(1, x, y);
        tick(); // The PC processes any release before the usual UI tick.
        tick();
        check(r.keys.empty() && r.commits.empty(), "deferred tap reached another window");

        // A loss of PC focus can briefly hand typing back to Steam. The
        // press begins during this gap, so the first reset cannot cancel it.
        host.tick(&pc, false, now);
        keyboard.companion(&frame, now);
        check(!keyboard.active_companion(), "expected fallback route");
        app.update_companion(nullptr);
        app.tick(now);
        check(app.down(1, x, y, now), "hold tap on fallback route");
        app.tick(now);
        ++r.focus.serial;
        pump(); // The private EIS receiver reports its own input reset first.
        pump();
        check(keyboard.active_companion(), "companion did not reacquire focus");
        app.update_companion(keyboard.active_companion());
        app.up(1, x, y);
        tick();
        tick();
        check(r.keys.empty() && r.commits.empty(), "fallback tap transferred to the new PC window");
        check(app.down(1, x, y, now), "fresh press after focus change");
        app.up(1, x, y);
        r.until([&] {
            tick();
            return !r.commits.empty() || !r.keys.empty();
        });
        tick();
        tick();
        r.keys.clear();
        r.commits.clear();
    }
    const int a = keyboard.shortcut_code(XKB_KEY_a, KEY_A);
    check(a == KEY_Q, "companion ignored PC AZERTY layout");
    keyboard.send(KEY_LEFTCTRL, 1);
    keyboard.send(a, 1);
    pump();
    eis_device_keyboard_send_xkb_modifiers(r.keyboard, 0, 0, 0, 1);
    r.until([&] {
        pump();
        return keyboard.shortcut_code(XKB_KEY_v, KEY_V) == KEY_DOT;
    });
    keyboard.send(a, 0); // Release the position captured before the group change.
    const auto paste = edit_chord(EditAction::Paste, keyboard.edit_keys());
    const int v = keyboard.shortcut_code(paste.symbol, KEY_V);
    keyboard.send(v, 1);
    keyboard.send(v, 0);
    keyboard.send(KEY_LEFTCTRL, 0);
    pump();
    r.until([&] { return r.keys.size() >= 6; });
    check(r.keys == Keys{{KEY_LEFTCTRL, true},
                         {KEY_Q, true},
                         {KEY_Q, false},
                         {KEY_DOT, true},
                         {KEY_DOT, false},
                         {KEY_LEFTCTRL, false}},
          "wrong Dvorak Paste or mismatched AZERTY release");
    r.keys.clear();

    // Let the host switch to French but keep the new map in transit. The
    // old Dvorak A position would activate Ctrl+Q. A physical function key
    // and the Ctrl release must still reach the host during this interval.
    const auto stale_a = keyboard.shortcut_code(XKB_KEY_a, KEY_A);
    check(stale_a == KEY_A, "expected Dvorak A position");
    eis_device_keyboard_send_xkb_modifiers(r.keyboard, 0, 0, 0, 0);
    r.until([&] {
        host.tick(&pc, true, now);
        return input.shortcut_code(XKB_KEY_a, KEY_A) == KEY_Q;
    });
    keyboard.send(KEY_LEFTCTRL, 1);
    keyboard.send(stale_a, 1);
    keyboard.send(stale_a, 0);
    keyboard.send(KEY_LEFTCTRL, 0);
    keyboard.send(KEY_F3, 1);
    keyboard.send(KEY_F3, 0);
    host.tick(&pc, true, now);
    r.until([&] { return r.keys.size() >= 4; });
    check(r.keys == Keys{{KEY_LEFTCTRL, true}, {KEY_LEFTCTRL, false}, {KEY_F3, true}, {KEY_F3, false}} &&
              !host.busy(),
          "stale shortcut ran or left a hold");
    pump();
    check(keyboard.shortcut_code(XKB_KEY_a, KEY_A) == KEY_Q, "did not adopt updated map");
    r.keys.clear();
    // A rejected Ctrl+A must not let Delete run by itself. Exercise
    // replies on both sides of the normal inter-step delay.
    for (bool delayed : {false, true}) {
        OutputController queue(keyboard);
        queue.set_enabled(true);
        QueuedShortcutOutput shortcuts(queue);
        ShortcutRunner runner(shortcuts);
        ShortcutAction action;
        action.chords = {{{"ControlLeft"}, "KeyA"}, {{}, "Delete"}};
        if (delayed) {
            action.kind = ShortcutAction::Kind::Macro;
            action.steps = {{MacroStep::Kind::Keys, {action.chords.front()}},
                            {MacroStep::Kind::Keys, {action.chords.back()}}};
            action.chords.clear();
        }
        const auto group = delayed ? 0U : 1U;
        const auto previous = input.shortcut_layout_revision();
        eis_device_keyboard_send_xkb_modifiers(r.keyboard, 0, 0, 0, group);
        r.until([&] {
            host.tick(&pc, true, now);
            return input.shortcut_layout_revision() != previous;
        });
        check(runner.start(action, now), "start stale shortcut");
        host.tick(&pc, true, now);
        if (delayed) {
            queue.tick(now += .05);
            runner.tick(now);
            check(runner.running(), "advanced without a receipt");
        }
        pump();
        queue.tick(now);
        runner.tick(now);
        pump();
        check(runner.end() == ShortcutRunner::End::Failed && queue.failures() == 1 && r.keys.empty() &&
                  !host.busy(),
              "rejected shortcut continued");

        // The next deliberate run uses the new layout. A successful step
        // is also acknowledged only after its releases have been sent.
        const auto letter = static_cast<unsigned>(keyboard.shortcut_code(XKB_KEY_a, KEY_A));
        check(runner.start(action, now), "fresh shortcut refused");
        pump();
        queue.tick(now);
        runner.tick(now);
        check(runner.running() && !host.busy(), "unfinished PC tap");
        runner.tick(now += .05);
        pump();
        queue.tick(now);
        runner.tick(now);
        r.until([&] { return r.keys.size() >= 6; });
        check(runner.end() == ShortcutRunner::End::Finished && !host.busy() &&
                  r.keys == Keys{{KEY_LEFTCTRL, true},
                                 {letter, true},
                                 {letter, false},
                                 {KEY_LEFTCTRL, false},
                                 {KEY_DELETE, true},
                                 {KEY_DELETE, false}},
              "successful shortcut was repeated or out of order");
        r.keys.clear();
    }
    std::string mixed = std::string(253, 'a') + "😄й日本語";
    check(!keyboard.commit_text(mixed) && keyboard.text_pending(), "UTF-8 acknowledgment");
    r.until([&] {
        pump();
        return keyboard.commit_text(mixed);
    });
    r.until([&] { return r.commits.size() == 2; });
    check(r.commits.at(0) + r.commits.at(1) == mixed, "UTF-8 split or duplicate");
    keyboard.send(KEY_LEFTCTRL, 1);
    keyboard.send(KEY_C, 1);
    keyboard.send(KEY_C, 2);
    keyboard.send(KEY_C, 0);
    keyboard.send(KEY_LEFTCTRL, 0);
    pump();
    r.until([&] { return r.keys.size() >= 4; });
    check(r.keys == Keys{{KEY_LEFTCTRL, true}, {KEY_C, true}, {KEY_C, false}, {KEY_LEFTCTRL, false}},
          "companion chord or repeat");
    keyboard.send(KEY_LEFTALT, 1);
    pump();
    ++r.focus.serial;
    keyboard.send(KEY_F1, 1);
    pump();
    check(keyboard.take_input_reset(), "did not revoke the old target");
    r.until([&] { return r.keys.size() >= 6; });
    check(r.keys.size() == 6 && r.keys.back() == Keys::value_type(KEY_LEFTALT, false),
          "delivered to next window or stranded Alt");
    pump();
    keyboard.send(KEY_LEFTSHIFT, 1);
    pump();
    check(host.busy(), "held key missing");
    keyboard.route(false);
    pump();
    r.until([&] { return r.keys.size() >= 8; });
    check(!host.typing() && r.keys.back() == Keys::value_type(KEY_LEFTSHIFT, false),
          "hide did not release");
    keyboard.take_input_reset();
    keyboard.route(true);
    pump();
    input.set_unicode_entry(true);
    check(!keyboard.commit_text("😄"), "Unicode expected async");
    r.until([&] {
        pump();
        return keyboard.commit_text("😄");
    });
    check(r.commits.size() == 2 && r.keys.size() > 8, "compatibility route");
    for (const auto& event : r.keys) {
        check(event.first != KEY_ENTER, "companion submitted a form");
    }
    keyboard.set_private_text(true);
    check(!keyboard.commit_text("あ"), "private direct route expected async");
    pump();
    check(keyboard.commit_text("あ"), "private text failed");
    r.until([&] { return r.commits.size() == 3; });
    check(r.commits.back() == "あ", "private text was converted");
    keyboard.set_private_text(false);
    // A single sync poll can retire and replace the transport between
    // keyboard updates. Its new host has not supplied a focus target yet.
    auto* prior = keyboard.active_companion();
    check(prior, "missing PC before fast reconnect");
    frame.begin("next", now);
    pc.begin("next", now);
    check(!prior->key(KEY_F1, 1) && !keyboard.active_companion(),
          "old focus accepted a key on a new companion connection");
    for (int value : {1, 0}) {
        keyboard.send(KEY_F1, value);
        char packet[256]{};
        const auto count = recv(pair[1], packet, sizeof(packet) - 1, MSG_DONTWAIT);
        check(count > 0 && std::string_view(packet).find("stream-key") != std::string_view::npos,
              "Steam did not cover the reconnect gap");
    }
    pump();
    check(keyboard.take_input_reset() && keyboard.active_companion(), "fresh focus was not acquired");
    keyboard.send(KEY_F2, 1);
    pump();
    check(host.busy(), "missing hold before stall");
    host.tick(&pc, true, now + 2.);
    r.until([&] { return r.keys.back() == Keys::value_type(KEY_F2, false); });
    check(!pc.connected() && !host.busy(), "renderer timeout");
    char buffer[256]{};
    check(recv(pair[1], buffer, sizeof(buffer), MSG_DONTWAIT) < 0 && errno == EAGAIN,
          "duplicate Steam delivery");
    frame.lost();
    keyboard.companion(&frame, now + 2.);
    keyboard.send(KEY_F2, 0);
    keyboard.send(KEY_F3, 1);
    check(recv(pair[1], buffer, sizeof(buffer), MSG_DONTWAIT) > 0 &&
              std::string_view(buffer).find("stream-key") != std::string_view::npos,
          "missing Steam fallback");
    keyboard.send(KEY_F3, 0);
    close(pair[1]);
}

void transport() {
    Receiver r;
    Input input(r.connect(), [&] { return r.focus; });
    input.set_unicode_entry(false); // Exercise the explicit Direct override.
    check(!input.commit_text("x"), "input before connection");
    r.ready(input);
    check(input.shortcut_code(XKB_KEY_z, KEY_Z) == KEY_Y, "map shortcut to target layout");
    check(!input.matches_plain_key(KEY_Z, XKB_KEY_z) && input.matches_plain_key(KEY_A, XKB_KEY_a),
          "target keymap");
    check(input.matches_plain_key(KEY_W, XKB_KEY_W, {KEY_LEFTSHIFT}) &&
              !input.matches_plain_key(KEY_W, XKB_KEY_w, {KEY_LEFTSHIFT}),
          "shifted target symbol");
    check(!input.commit_text("") && !input.commit_text(std::string(255, 'x')) &&
              !input.commit_text(std::string("a\0b", 3)) && !input.commit_text("\xff"),
          "invalid UTF-8 frame");
    const std::string mixed = "Å語 🙂 Кириллица 한글";
    check(input.commit_text(mixed), "UTF-8 commit");
    input.send(KEY_LEFTCTRL, 1);
    input.send(KEY_C, 1);
    input.send(KEY_C, 2);
    input.send(KEY_C, 1);
    check(!input.commit_text("x"), "no text into a held chord");
    input.send(KEY_C, 0);
    input.send(KEY_LEFTCTRL, 0);
    check(input.commit_text(mixed), "text after chord");
    r.until([&] { return r.commits.size() == 2; });
    check(r.commits.front() == mixed && r.commits.back() == mixed &&
              r.order == std::vector<char>{'T', 'K', 'K', 'K', 'K', 'T'} &&
              r.keys == Keys{{KEY_LEFTCTRL, true}, {KEY_C, true}, {KEY_C, false}, {KEY_LEFTCTRL, false}},
          "ordered input and repeat");
    input.send(KEY_LEFTSHIFT, 1);
    input.send(KEY_LEFT, 1);
    ++r.focus.serial;
    check(input.pump() && input.take_input_reset(), "window activation resets holds");
    r.until([&] { return r.keys.size() >= 8; });
    check(r.keys[6] == Keys::value_type(KEY_LEFT, false) &&
              r.keys[7] == Keys::value_type(KEY_LEFTSHIFT, false),
          "release on focus change");
    input.send(KEY_BACKSPACE, 1);
    r.until([&] { return r.keys.size() == 9; });
    eis_device_pause(r.text);
    r.until([&] { return !input.pump(); });
    check(input.take_input_reset() && !input.text_available(), "pause resets output");
    r.until([&] { return r.keys.size() == 10; });
    check(r.keys.back() == Keys::value_type(KEY_BACKSPACE, false), "text loss must release held key");
    eis_device_resume(r.text);
    r.ready(input);
    eis_seat_remove(r.seat);
    r.keyboard = eis_device_unref(r.keyboard);
    r.text = eis_device_unref(r.text);
    r.seat = eis_seat_unref(r.seat);
    r.until([&] { return !input.pump(); });
    check(!input.text_available(), "removed seat kept input enabled");
    r.seat = eis_client_new_seat(r.client, "replacement");
    eis_seat_configure_capability(r.seat, EIS_DEVICE_CAP_KEYBOARD);
    eis_seat_configure_capability(r.seat, EIS_DEVICE_CAP_TEXT);
    eis_seat_add(r.seat);
    r.until([&] { return input.pump(); });
    check(!input.commit_text("x") && input.take_input_reset() && input.commit_text("x"),
          "replacement must bind and keep the input reset barrier");
    r.until([&] { return r.commits.size() == 3; });
    // Advertise two candidates before losing the original. Neither is
    // usable until the receiver withdraws the extra one.
    const auto add_seat = [&](const char* name) {
        auto* candidate = eis_client_new_seat(r.client, name);
        eis_seat_configure_capability(candidate, EIS_DEVICE_CAP_KEYBOARD);
        eis_seat_configure_capability(candidate, EIS_DEVICE_CAP_TEXT);
        eis_seat_add(candidate);
        return candidate;
    };
    auto* early = add_seat("early");
    auto* extra = add_seat("extra");
    eis_seat_remove(r.seat);
    r.keyboard = eis_device_unref(r.keyboard);
    r.text = eis_device_unref(r.text);
    eis_seat_unref(r.seat);
    r.seat = early;
    r.until([&] { return !input.pump(); });
    r.dispatch();
    check(!r.keyboard && !input.text_available(), "ambiguous seat bound");
    eis_seat_remove(extra);
    eis_seat_unref(extra);
    r.until([&] { return input.pump(); });
    check(!input.commit_text("x") && input.take_input_reset(), "early seat lost reset barrier");
    input.send(KEY_F2, 1);
    r.until([&] { return r.keys.size() == 11; });
    eis_client_disconnect(r.client);
    r.until([&] { return !input.pump(); });
    check(input.take_input_reset() && !input.commit_text("x"), "disconnect gate");
}
void overlapping_devices() {
    for (bool keyboard : {true, false}) {
        Receiver r;
        Input input(r.connect(), [&] { return r.focus; });
        r.ready(input);
        auto* original = keyboard ? r.keyboard : r.text;
        const int before = r.resumed;
        if (keyboard) {
            r.layout = "us";
            r.add_keyboard();
        } else {
            r.text = eis_seat_new_device(r.seat);
            eis_device_configure_name(r.text, "Replacement text");
            eis_device_configure_capability(r.text, EIS_DEVICE_CAP_TEXT);
            eis_device_add(r.text);
        }
        r.until([&] {
            check(input.pump(), "early device interrupted current input");
            return r.resumed > before;
        });
        if (keyboard) {
            eis_device_keyboard_send_xkb_modifiers(r.keyboard, 1, 0, 0, 0);
        }
        r.dispatch();
        check(input.pump() && !input.take_input_reset(), "replacement took over early");
        eis_device_remove(original);
        eis_device_unref(original);
        r.until([&] { return input.pump() && input.take_input_reset(); });
        if (keyboard) {
            check(input.matches_plain_key(KEY_Z, XKB_KEY_Z), "lost new keymap or modifier mask");
        }
        check(input.commit_text("x"), "replacement unable to type");
        r.until([&] { return r.commits.size() == 1; });
    }
}
void automatic_during_modifier_wait() {
    Receiver r;
    r.layout = "us";
    r.focus.app = "test.automatic";
    r.focus.native_text = false;
    Input input(r.connect(), [&] { return r.focus; });
    r.ready(input);
    CompanionHost host(input);
    CompanionClient client;
    CompanionLink* other{};
    CompanionLink frame([&](auto& data) { other->event("play-data", data.substr(10), 1); });
    CompanionLink pc([&](auto& data) { frame.event("play-data", data.substr(10), 1); });
    other = &pc;
    frame.begin("test", 1);
    pc.begin("test", 1);
    auto pump = [&] {
        client.update(&frame, 9, 1);
        host.tick(&pc, true, 1);
        client.update(&frame, 9, 1);
    };
    pump();
    const auto shift_down = [&] {
        eis_device_keyboard_send_xkb_modifiers(r.keyboard, 1, 0, 0, 0);
        r.until([&] { return input.pump() && input.matches_plain_key(KEY_A, XKB_KEY_A); });
    };

    // The previous scalar's Shift report arrived, but its release is
    // still coming. KWin updates the same window's native text capability.
    check(client.text(1, "é界", false), "submit two-character companion text");
    pump();
    r.until([&] { return r.keys.size() == 12; });
    check(input.text_pending() && input.delivered_characters() == 1, "missing first scalar");
    shift_down();
    pump();
    check(input.text_pending() && !client.result(1), "did not wait for Shift release");
    r.focus.native_text = true;
    eis_device_keyboard_send_xkb_modifiers(r.keyboard, 0, 0, 0, 0);
    std::optional<bool> result;
    r.until([&] {
        pump();
        result = client.result(1);
        return result.has_value();
    });
    check(*result && input.delivered_characters() == 2 && !input.take_input_reset(),
          "native support refresh truncated an in-flight companion commit");
    check(client.text(2, "é", false), "submit after refresh");
    pump();
    r.until([&] { return !r.commits.empty(); });
    check(client.result(2) == true && r.keys.size() == 28 && r.commits.size() == 1,
          "did not keep the first route and use Direct for the next commit");

    // Disabling the shortcut while the first scalar waits must still
    // cancel the unsent request, even with a later Shift release.
    r.focus.native_text = false;
    shift_down();
    check(!input.commit_text("é") && input.text_pending(), "missing initial modifier check");
    check(input.set_ctrl_shift_u(false), "disable Unicode shortcut");
    eis_device_keyboard_send_xkb_modifiers(r.keyboard, 0, 0, 0, 0);
    r.until([&] {
        check(!input.commit_text("é"), "disabled shortcut still ran");
        return !input.text_pending();
    });
    r.dispatch();
    check(r.keys.size() == 28 && r.commits.size() == 1, "disabled shortcut emitted input");
}

void remove_compatibility_during_wait() {
    using Mode = pc::UnicodeMode;
    for (const bool started : {false, true}) {
        Receiver r;
        r.layout = "us";
        r.focus.app = "test.override";
        r.focus.native_text = true;
        Input input(r.connect(), [&] { return r.focus; });
        r.ready(input);
        check(input.ctrl_shift_u() && input.set_mode(r.focus.app, Mode::Compatibility),
              "enable Compatibility with global fallback on");
        const std::string phrase = "яя";
        if (started) {
            check(!input.commit_text(phrase) && input.delivered_characters() == 1,
                  "missing prefix before override removal");
        }
        eis_device_keyboard_send_xkb_modifiers(r.keyboard, 1, 0, 0, 0);
        r.until([&] { return input.pump() && input.matches_plain_key(KEY_A, XKB_KEY_A); });
        check(!input.commit_text(phrase) && input.text_pending() &&
                  input.delivered_characters() == (started ? 1U : 0U),
              "request did not wait for Shift release");
        check(input.set_mode(r.focus.app, Mode::Automatic), "remove Compatibility override");
        eis_device_keyboard_send_xkb_modifiers(r.keyboard, 0, 0, 0, 0);
        bool delivered{};
        r.until([&] {
            delivered = input.commit_text(phrase);
            return !input.text_pending();
        });
        check(!input.target().compatibility && delivered == started,
              "override removal kept an unsent shortcut or split an in-flight commit");
        check(input.commit_text("é"), "next request did not use native input");
        r.until([&] { return !r.commits.empty(); });
        check(r.keys.size() == (started ? 28U : 0U) && r.commits.size() == 1 && r.commits.front() == "é",
              "old shortcut triggered after removal or phrase was silently replayed");
    }
}

void override_removal_during_native_refresh() {
    using Mode = pc::UnicodeMode;
    for (const auto support : {std::optional{true}, std::optional{false}, std::optional<bool>{}}) {
        Receiver r;
        r.layout = "us";
        r.focus.app = "test.removal";
        r.focus.native_text = true;
        Input input(r.connect(), [&] { return r.focus; });
        r.ready(input);
        check(input.set_mode(r.focus.app, Mode::Compatibility), "Compatibility override");
        eis_device_keyboard_send_xkb_modifiers(r.keyboard, 1, 0, 0, 0);
        r.until([&] { return input.pump() && input.matches_plain_key(KEY_A, XKB_KEY_A); });
        const std::string text = "é";
        check(!input.commit_text(text) && input.text_pending() && !input.delivered_characters(),
              "missing wait before override removal");
        check(input.set_mode(r.focus.app, Mode::Automatic), "remove pending override");
        r.focus.native_text.reset();
        eis_device_keyboard_send_xkb_modifiers(r.keyboard, 0, 0, 0, 0);
        r.dispatch();
        check(!input.commit_text(text) && input.text_pending() && !input.delivered_characters(),
              "unresolved native support authorized the removed shortcut");
        r.focus.native_text = support;
        bool delivered{};
        r.until([&] {
            delivered = input.commit_text(text);
            return !input.text_pending();
        });
        r.dispatch();
        const bool fallback = support == false;
        check(delivered == fallback && r.keys.size() == (fallback ? 12U : 0U) && r.commits.empty(),
              "unexpected delivery after the capability refresh");
        r.focus.native_text = true;
        check(input.commit_text(text), "fresh Automatic request blocked");
        r.until([&] { return r.commits.size() == 1; });
    }
}

void automatic_unicode() {
    using Mode = pc::UnicodeMode;
    Receiver r;
    r.focus.app = "org.test.Editor";
    r.focus.native_text = std::nullopt;
    Input input(r.connect(), [&] { return r.focus; });
    r.ready(input);
    const std::string letter = "я";
    check(input.commit_text("a"), "ASCII blocked on KWin");
    check(!input.commit_text(letter) && input.text_pending() && !input.character_in_flight(),
          "unknown field sent input during detection");
    r.focus.native_text = true;
    check(input.commit_text(letter) && !input.text_pending(), "native field did not select Direct");
    r.until([&] { return r.commits.size() >= 2; });
    check(r.keys.empty() && r.commits == std::vector<std::string>{"a", letter},
          "unexpected retry or shortcut on a native field");

    // A field change within one window affects the next commit, never a
    // prefix already sent on the current route.
    r.focus.native_text = false;
    check(!input.commit_text(letter + letter) && input.delivered_characters() == 1,
          "missing shortcut fallback");
    r.focus.native_text = true;
    check(input.commit_text(letter + letter), "field change split an in-flight commit");
    check(input.commit_text(letter), "same-window native field was not detected again");
    r.until([&] { return r.commits.size() >= 3; });
    check(r.keys.size() == 28 && r.commits.size() == 3 && r.commits.back() == letter,
          "route was not stable through a commit");

    check(input.set_mode(r.focus.app, Mode::Compatibility) && input.commit_text(letter),
          "Compatibility override lost to KWin");
    r.until([&] { return r.keys.size() >= 42; });
    r.focus.native_text = false;
    check(input.set_mode(r.focus.app, Mode::Direct) && input.commit_text(letter),
          "Direct override ignored");
    check(input.set_mode(r.focus.app, Mode::Automatic) && input.set_ctrl_shift_u(false) &&
              input.commit_text(letter),
          "disabled fallback still sent a shortcut");
    r.until([&] { return r.commits.size() >= 5; });
    check(r.keys.size() == 42 && r.commits.size() == 5, "unexpected fallback keys");

    r.focus.native_text.reset();
    check(input.set_ctrl_shift_u(true) && !input.commit_text(letter) && input.text_pending(),
          "missing pending snapshot");
    ++r.focus.serial;
    check(!input.commit_text(letter) && !input.text_pending() && input.take_input_reset(),
          "forwarded text after changing windows");
    check(!input.commit_text(letter) && input.text_pending(), "start another detection");
    check(input.set_mode(r.focus.app, Mode::ClipboardPaste) && !input.commit_text(letter) &&
              !input.text_pending(),
          "mode change rerouted a queued commit");
    r.dispatch();
    check(r.keys.size() == 42 && r.commits.size() == 5, "late emission after cancellation");
}

void unicode_entry() {
    Receiver r;
    Input input(r.connect(), [&] { return r.focus; });
    r.ready(input);
    const std::string single = "🙂", joined = "👩‍💻";
    check(input.ctrl_shift_u(), "Linux defaults to Unicode entry");
    input.set_private_text(true);
    check(input.commit_text(joined), "private commits must stay direct");
    input.set_private_text(false);
    check(input.commit_text("abc"), "ASCII should stay direct");
    check(input.commit_text(single) && !input.text_pending(), "single scalar entry");
    const auto sequence = [](std::initializer_list<int> digits) {
        Keys keys{{KEY_LEFTCTRL, true}, {KEY_LEFTSHIFT, true},  {KEY_U, true},
                  {KEY_U, false},       {KEY_LEFTSHIFT, false}, {KEY_LEFTCTRL, false}};
        for (const auto code : digits) {
            keys.emplace_back(code, true);
            keys.emplace_back(code, false);
        }
        keys.emplace_back(KEY_SPACE, true);
        keys.emplace_back(KEY_SPACE, false);
        return keys;
    };
    auto want = sequence({KEY_1, KEY_F, KEY_6, KEY_4, KEY_2});
    r.until([&] { return r.keys.size() >= want.size(); });
    check(r.keys == want && r.commits == std::vector<std::string>{joined, "abc"},
          "direct and compatibility routes must be exclusive");
    check(!input.commit_text(joined) && input.text_pending() && input.delivered_characters() == 1,
          "first joined scalar");
    check(input.deliver_key(KEY_A, 1) == Delivery::Failure, "physical key interleaved during entry");
    check(!input.commit_text(joined) && input.delivered_characters() == 2 && input.commit_text(joined) &&
              !input.text_pending(),
          "joined sequence progress");
    for (auto part :
         {sequence({KEY_1, KEY_F, KEY_4, KEY_6, KEY_9}), sequence({KEY_2, KEY_0, KEY_0, KEY_D}),
          sequence({KEY_1, KEY_F, KEY_4, KEY_B, KEY_B})}) {
        want.insert(want.end(), part.begin(), part.end());
    }
    r.until([&] { return r.keys.size() >= want.size(); });
    check(r.keys == want && r.commits.size() == 2, "balanced joined sequence");
    const std::string mixed = "a" + single;
    check(!input.commit_text(mixed) && input.text_pending(), "ASCII prefix");
    ++r.focus.serial;
    check(!input.commit_text(mixed) && !input.text_pending() && input.take_input_reset(),
          "new window must not receive suffix");
    check(!input.commit_text(mixed), "cancellable prefix");
    input.cancel_delivery();
    check(!input.text_pending() && !input.commit_text(mixed), "new request after cancellation");
    input.finish_delivery();
    check(input.commit_text(mixed) && !input.text_pending(), "collect retired request");
    input.set_text_guard([] { return false; });
    check(!input.commit_text(single) && !input.text_pending(), "queue owner lost");
    input.set_text_guard({});
    input.set_unicode_entry(false);
    check(input.commit_text(single), "direct delivery restored");
    r.until([&] { return r.commits.size() >= 6; });
    check(r.keys == want && r.commits.back() == single, "entry sent after cancellation");

    // Exercise the real poll/guard path too, including retiring a partial
    // commit when the overlay hides. Only the first scalar may have gone.
    OutputController output(input);
    output.set_enabled(true);
    input.set_unicode_entry(true);
    check(output.commit_text(joined), "queue joined sequence");
    for (int tick = 0; tick < 8 && output.text_pending(); ++tick) {
        output.tick(1 + tick * .02);
    }
    check(!output.text_pending() && !output.failures() && output.completed() == 1,
          "queue did not collect compatibility result");
    const auto queued = want.size() - sequence({KEY_1, KEY_F, KEY_6, KEY_4, KEY_2}).size();
    r.until([&] { return r.keys.size() >= want.size() + queued; });
    output.tick(2);
    check(output.commit_text(mixed) && input.text_pending(), "queue prefix before hide");
    output.set_enabled(false);
    check(!input.text_pending(), "suffix survived hide");
    output.set_enabled(true);
    output.tick(3);
    check(output.commit_text("x"), "receiver fence after hide");
    output.tick(3.2);
    r.until([&] { return r.commits.size() >= 8; });
    check(r.keys.size() == want.size() + queued && r.commits.back() == "x",
          "hidden suffix replayed after resume");
}
void paced_override_removal() {
    for (const bool started : {false, true}) {
        for (const bool mixed : {true, false}) {
            Receiver r;
            r.layout = "us";
            r.focus.app = "test.pacing";
            r.focus.native_text = true;
            Input input(r.connect(), [&] { return r.focus; });
            r.ready(input);
            check(input.set_mode(r.focus.app, pc::UnicodeMode::Compatibility), "Compatibility");
            OutputController output(input);
            output.set_enabled(true);
            output.set_character_gap(.04);
            // A previous chunk leaves a pacing delay before the next one starts.
            if (!started) {
                check(output.commit_dictation_text(".") && !output.text_pending(), "prime pacing");
            }
            const std::string phrase = mixed ? "aé" : "ab";
            check(output.commit_dictation_text(phrase) && input.text_pending() &&
                      input.delivered_characters() == (started ? 1U : 0U),
                  "wrong paced prefix");
            check(input.set_mode(r.focus.app, pc::UnicodeMode::Automatic), "remove override");
            double now = 1;
            r.until([&] {
                output.tick(now += .001);
                return !output.text_pending();
            });
            r.dispatch();
            if (mixed && !started) {
                check(output.retry_text() == phrase && !input.delivered_characters() && r.keys.empty() &&
                          r.commits == std::vector<std::string>{"."},
                      "mixed text started after the shortcut was disabled");
            } else {
                check(!output.failures() && input.delivered_characters() == 2 &&
                          r.keys.size() == (mixed ? 12U : 0U) &&
                          r.commits.size() == (started ? 0U : 1U) + (mixed ? 1U : 2U),
                      "plain ASCII or an already-started phrase was interrupted");
            }
        }
    }
}

void enable_fallback_during_refresh() {
    // Automatic already chose Direct. Enabling the fallback while KWin
    // refreshes should wait for the real answer before deciding on retry.
    for (const auto support : {std::optional{true}, std::optional{false}, std::optional<bool>{}}) {
        Receiver r;
        r.focus.app = "test.refresh";
        r.focus.native_text = true;
        Input input(r.connect(), [&] { return r.focus; });
        r.ready(input);
        OutputController output(input);
        output.set_enabled(true);
        output.set_character_gap(.04);
        const std::string phrase = "aé";
        check(input.set_ctrl_shift_u(false) && output.commit_dictation_text(".") &&
                  !output.text_pending() && output.commit_dictation_text(phrase) &&
                  input.text_pending() && !input.delivered_characters(),
              "queue a paced direct phrase");
        check(input.set_ctrl_shift_u(true), "enable fallback during detection");
        r.focus.native_text.reset();
        double now = 1;
        output.tick(now);
        check(output.text_pending() && !input.delivered_characters() && !output.failures(),
              "provisional fallback interrupted a native field");
        // A second pending poll must not turn this into initial discovery.
        output.tick(now += .001);
        r.focus.native_text = support;
        r.until([&] {
            output.tick(now += .001);
            return !output.text_pending();
        });
        r.dispatch();
        check(r.keys.empty(), "pending Direct text turned into a Unicode shortcut");
        if (support == true) {
            check(!output.failures() && !output.retry_available() &&
                      r.commits == std::vector<std::string>{".", "a", "é"},
                  "unchanged Direct route required retry or duplicated text");
        } else {
            check(output.failures() == 1 && output.retry_text() == phrase &&
                      r.commits == std::vector<std::string>{"."},
                  "route change or timeout did not preserve the unsent phrase");
        }
    }
}

void change_direct_before_paced_text() {
    using Mode = pc::UnicodeMode;
    // With no native text support, enabling the global fallback changes
    // Automatic's route even though the per-app mode stays the same.
    for (const bool mixed : {false, true}) {
        Receiver r;
        r.focus.app = "test.fallback";
        r.focus.native_text = false;
        Input input(r.connect(), [&] { return r.focus; });
        r.ready(input);
        input.set_character_gap(.04);
        const std::string phrase = mixed ? "1é" : "12";
        check(input.set_ctrl_shift_u(false) && input.commit_dictation_text(".") &&
                  !input.commit_dictation_text(phrase) && !input.delivered_characters(),
              "queue a direct phrase while the fallback is off");
        check(input.set_ctrl_shift_u(true), "enable fallback");
        bool sent{};
        r.until([&] {
            sent = input.commit_dictation_text(phrase);
            return !input.text_pending();
        });
        r.dispatch();
        check(sent != mixed && r.keys.empty() && r.commits.size() == (mixed ? 1U : 3U),
              "changing fallback affected ASCII or rerouted pending mixed text");
    }
    for (const auto initial : {Mode::Direct, Mode::Automatic}) {
        for (const auto next : {Mode::Compatibility, Mode::ClipboardPaste}) {
            for (const bool started : {false, true}) {
                Receiver r;
                r.layout = "us";
                r.focus.app = "test.direct";
                r.focus.native_text = initial == Mode::Automatic;
                Input input(r.connect(), [&] { return r.focus; });
                r.ready(input);
                check(input.set_mode(r.focus.app, initial), "initial direct method");
                OutputController queue(input);
                queue.set_enabled(true);
                queue.set_character_gap(.04);
                if (!started) {
                    check(queue.commit_dictation_text(".") && !queue.text_pending(),
                          "prime direct pace");
                }
                const std::string phrase = "aé";
                check(queue.commit_dictation_text(phrase) && input.text_pending() &&
                          input.delivered_characters() == (started ? 1U : 0U),
                      "initial direct prefix");
                check(input.set_mode(r.focus.app, next), "change away from Direct");
                double now = 1;
                r.until([&] {
                    queue.tick(now += .001);
                    return !queue.text_pending();
                });
                r.dispatch();
                if (started) {
                    check(!queue.failures() && r.commits == std::vector<std::string>{"a", "é"},
                          "method change split a direct commit");
                } else {
                    check(queue.retry_text() == phrase && r.commits == std::vector<std::string>{"."} &&
                              !input.delivered_characters(),
                          "unsent mixed phrase used the old Direct method");
                }
                check(r.keys.empty(), "method change triggered a new shortcut");
            }
        }
    }
}

void dictation_pace() {
    using Clock = std::chrono::steady_clock;
    for (bool compatibility : {false, true}) {
        Receiver r;
        Input input(r.connect(), [&] { return r.focus; });
        r.ready(input);
        input.set_unicode_entry(compatibility);
        check(input.commit_dictation_text("abc"), "fast dictation should batch ASCII");
        input.set_character_gap(.03);
        {
            OutputController output(input);
            output.set_enabled(true);
            const auto start = Clock::now();
            check(output.commit_dictation_text("x🙂y") && input.text_pending() &&
                      input.delivered_characters() == 1,
                  "paced dictation prefix");
            r.until([&] {
                output.tick(std::chrono::duration<double>(Clock::now() - start).count());
                return !output.text_pending() && !r.commits.empty() && r.commits.back() == "y";
            });
            check(Clock::now() - start >= 60ms && !output.failures() &&
                      r.commits.size() == (compatibility ? 3 : 4) &&
                      r.keys.size() == (compatibility ? 18 : 0),
                  "paced Unicode route");
        }
        check(input.commit_text("abc"), "normal typing must ignore speech timing");
        check(!input.commit_dictation_text("abc") && input.text_pending(), "pending timed request");
        ++r.focus.serial;
        check(!input.commit_dictation_text("abc") && !input.text_pending() && input.take_input_reset(),
              "timed suffix must not follow focus");
    }
}
void application_identity() {
    Receiver r;
    Input input(r.connect(), [&] { return r.focus; });
    r.ready(input);
    const auto focus = [&](const char* id) {
        ++r.focus.serial;
        r.focus.app = id;
        r.focus.active = *id;
        check(input.pump() && input.take_input_reset(), "activation must release existing holds");
        return input.focused_app();
    };
    const auto first = focus("org.example.First");
    check(first.app && first.app->kind == AppIdentity::Kind::Desktop &&
              first.app->id == "org.example.First",
          "desktop app identity");
    check(focus("org.example.First").app == first.app, "another window of the same app");
    check(focus("org.example.Second").app != first.app, "another app must change the profile");
    check(!focus("").app && !focus("org.framekeyboard.pc").app && !focus("Full Keyboard").app &&
              !focus("Steam").app && focus("steamwebhelper").steam,
          "non-app shortcut assignment");
}
void shifted_digits() {
    for (const char* layout : {"fr", "be"}) {
        Receiver r;
        r.layout = layout;
        Input input(r.connect(), [&] { return r.focus; });
        r.ready(input);
        check(input.commit_text("é"), "AZERTY accent");
        r.until([&] { return r.keys.size() >= 14; });
        const Keys suffix{{KEY_LEFTSHIFT, true},  {KEY_9, true},     {KEY_9, false},
                          {KEY_LEFTSHIFT, false}, {KEY_SPACE, true}, {KEY_SPACE, false}};
        check(std::equal(suffix.begin(), suffix.end(), r.keys.begin() + 8), "shifted digit balance");
        check(input.commit_text("🙂"), "AZERTY emoji");
        input.set_private_text(true);
        check(input.commit_text("é"), "AZERTY private text");
        r.until([&] { return !r.commits.empty(); });
        check(r.keys.size() == 40 && r.commits.size() == 1, "unexpected AZERTY delivery path");
    }
}
void remapped_modifiers() {
    {
        Receiver r;
        r.layout = "us,ru";
        r.options = "grp:rshift_toggle";
        Input input(r.connect(), [&] { return r.focus; });
        r.ready(input);
        check(input.matches_plain_key(KEY_W, XKB_KEY_W, {KEY_LEFTSHIFT}) &&
                  !input.matches_plain_key(KEY_W, XKB_KEY_W, {KEY_RIGHTSHIFT}) &&
                  !input.matches_plain_key(KEY_W, XKB_KEY_W, {KEY_LEFTSHIFT, KEY_RIGHTSHIFT}),
              "only genuine Shift keys may stand in for shifted text");
    }
    for (bool swap : {false, true}) {
        Receiver r;
        r.layout = "us,ru";
        r.options = swap ? "ctrl:swapcaps" : "grp:ctrl_shift_toggle";
        Input input(r.connect(), [&] { return r.focus; });
        r.ready(input);
        check(input.commit_text("é") == swap, "unsafe Ctrl+Shift sequence");
        check(input.commit_text("x"), "direct fence");
        r.until([&] { return !r.commits.empty(); });
        if (swap) {
            check(r.keys.size() == 12 && r.keys[0] == Keys::value_type(KEY_RIGHTCTRL, true) &&
                      r.keys[5] == Keys::value_type(KEY_RIGHTCTRL, false),
                  "must use a balanced alternate Ctrl");
        } else {
            check(r.keys.empty(), "layout switch should refuse before the first key");
        }
    }
}
void unicode_modifiers() {
    Receiver r;
    Input input(r.connect(), [&] { return r.focus; });
    r.ready(input);
    input.set_unicode_entry(true);
    const auto shift = [&](bool down) {
        eis_device_keyboard_send_xkb_modifiers(r.keyboard, down ? 1 : 0, 0, 0, 0);
        r.until([&] {
            return input.pump() && input.matches_plain_key(KEY_A, down ? XKB_KEY_A : XKB_KEY_a);
        });
    };
    // The first letter's Shift-down report can arrive without its release.
    // Choosing a different candidate meanwhile must queue its Backspaces
    // behind the complete first word and keep the replacement in order.
    OutputController output(input);
    output.set_enabled(true);
    output.set_swipe_target(output.focus());
    check(output.commit_swipe_text("кот", false), "swipe commit");
    check(input.delivered_characters() == 1 && input.text_pending(), "first scalar submitted");
    shift(true);
    output.tick(1);
    check(input.text_pending() && input.delivered_characters() == 1 && !output.failures(),
          "incomplete modifier reports should wait");
    check(output.taps_then_text(KEY_BACKSPACE, 3, "кит"), "queue alternative during sync");
    // Release before replying to the pending sync, as required by libeis.
    eis_device_keyboard_send_xkb_modifiers(r.keyboard, 0, 0, 0, 0);
    r.until([&] {
        output.tick(1.1);
        return !output.text_pending();
    });
    check(output.completed() == 5 && !output.failures(), "candidate replacement failed");
    output.set_swipe_target({});
    check(output.commit_text("x"), "receiver fence");
    r.until([&] { return !r.commits.empty(); });
    std::vector<int> order;
    for (const auto& [code, pressed] : r.keys) {
        check(code != KEY_ENTER && code != KEY_KPENTER, "Unicode must never submit a form");
        if (pressed && (code == KEY_SPACE || code == KEY_BACKSPACE)) {
            order.push_back(code);
        }
    }
    check(order == std::vector<int>{KEY_SPACE, KEY_SPACE, KEY_SPACE, KEY_BACKSPACE, KEY_BACKSPACE,
                                    KEY_BACKSPACE, KEY_SPACE, KEY_SPACE, KEY_SPACE},
          "partial word deleted, double entry, or dropped alternative");
    // A real held modifier remains down across the round trip. Never send
    // the shortcut into it, even if the user subsequently releases it.
    const auto before = r.keys.size();
    shift(true);
    check(output.commit_text("я") && input.text_pending(), "held modifier sync");
    r.until([&] {
        output.tick(2);
        return !output.text_pending();
    });
    shift(false);
    output.tick(2.1);
    check(output.failures() == 1 && r.keys.size() == before, "held modifier allowed a shortcut");
    // Cancelling a waiting request also revokes its eventual pong.
    output.cancel();
    shift(true);
    check(output.commit_text("ю") && input.text_pending(), "second sync");
    output.cancel();
    shift(false);
    output.tick(3);
    check(!input.text_pending() && r.keys.size() == before, "cancelled sync replayed input");
}
void app_input() {
    struct Temp {
        std::string path = "/tmp/fk-pc-input-XXXXXX";
        Temp() { check(mkdtemp(path.data()), "profile"); }
        ~Temp() {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    } temp;
    using namespace framekeyboard::pc;
    DesktopInput waiting(temp.path);
    check(waiting.status() == InputStatus::WaitingForVR && !waiting.pump() &&
              !waiting.text_available() && !waiting.commit_text("x") &&
              waiting.deliver_key(KEY_A, 1) == Delivery::Failure,
          "offline input must stay dormant");
    Options offline;
    offline.mode = Mode::Vr;
    offline.input = InputBackend::DesktopPortal;
    offline.start_enabled = true;
    offline.steamvr_desktop = true;
    offline.config_dir = temp.path;
    offline.theme_previews_dir = offline.config_dir / "previews";
    {
        App idle(offline, waiting);
        idle.set_interaction_active(false);
        idle.show_desktop_settings();
        idle.desktop_settings_action({ControlKind::AutoLeveling});
        idle.tick(.5);
        idle.desktop_settings_action({ControlKind::Apply});
        idle.flush_settings();
        check(!idle.auto_leveling() && !idle.replacement_ready() && !idle.desktop_settings_open(),
              "offline settings depend on VR or input");
    }
    std::vector<std::string> errors;
    check(!load_settings(temp.path, errors).auto_leveling && errors.empty() &&
              waiting.status() == InputStatus::WaitingForVR,
          "offline edit not persisted");
    UnicodeModes modes(temp.path);
    check(modes.ctrl_shift_u() && modes.target("codex").compatibility &&
              modes.target("unrecognized").compatibility && modes.target("unlisted/app").compatibility,
          "Automatic must use the Linux default regardless of app ID");
    const auto file = std::filesystem::path(temp.path) / "input-modes.json";
    std::ofstream(file) << R"({"codex":"direct","other":"compatibility"})";
    UnicodeModes existing(temp.path);
    check(!existing.target("codex").compatibility && existing.target("other").compatibility &&
              existing.target("new").compatibility,
          "old app overrides");
    check(existing.set_ctrl_shift_u(false), "disable Unicode shortcut");
    UnicodeModes restored(temp.path);
    check(!restored.ctrl_shift_u() && !restored.target("new").compatibility &&
              restored.target("other").compatibility && !restored.target("codex").compatibility,
          "saved global choice and forced modes");
    check(restored.set("codex", UnicodeMode::Automatic) &&
              !UnicodeModes(temp.path).target("codex").compatibility &&
              restored.set_ctrl_shift_u(true) && UnicodeModes(temp.path).target("codex").compatibility,
          "clear override and restore Linux default");
    check(restored.set("vrchat.exe", UnicodeMode::Direct) &&
              !UnicodeModes(temp.path).target("vrchat.exe").compatibility,
          "an explicit Direct override wins");
    check(restored.set("steam_app_438100", UnicodeMode::ClipboardPaste) &&
              UnicodeModes(temp.path).target("steam_app_438100").mode == UnicodeMode::ClipboardPaste &&
              !UnicodeModes(temp.path).target("steam_app_438100").compatibility &&
              UnicodeModes(temp.path).target("another").compatibility,
          "paste is local to the selected app");
    std::ofstream(file) << R"({"apps":{},"ctrl_shift_u":"invalid"})";
    UnicodeModes broken(temp.path);
    check(!broken.set_ctrl_shift_u(false) && !broken.set("codex", UnicodeMode::Direct),
          "malformed preferences must not be overwritten");
    Receiver r;
    Input input(r.connect(), [&] { return r.focus; });
    r.ready(input);
    Options opts;
    opts.mode = Mode::Vr;
    opts.input = InputBackend::DesktopPortal;
    opts.steamvr_desktop = true;
    opts.start_enabled = true;
    opts.config_dir = temp.path;
    opts.theme_previews_dir = opts.config_dir / "cache";
    App app(opts, input);
    app.set_native_session(true);
    app.set_native_request(1);
    app.tick(1);
    check(app.replacement_ready(), "desktop session not ready");
    double now = 1;
    const auto down = [&](const char* name, unsigned id) {
        auto view = app.view();
        for (int y = 96; y < panel_height; y += 5) {
            for (int x = 0; x < panel_width; x += 5) {
                auto* key = app.renderer.hit_key(view, x, y);
                if (key && key->action == name) {
                    check(app.down(id, x, y, now += .1), "key down");
                    return std::pair{x, y};
                }
            }
        }
        throw std::runtime_error("key missing");
    };
    auto [x, y] = down("KeyA", 1);
    app.tick(now += 1);
    r.until([&] { return !r.keys.empty(); });
    check(r.keys == Keys{{KEY_A, true}} && r.commits.empty(), "matching letter is one real hold");
    app.up(1, x, y);
    auto [zx, zy] = down("KeyZ", 1);
    app.up(1, zx, zy);
    r.until([&] { return r.commits.size() == 1; });
    check(r.commits[0] == "z" && r.keys == Keys{{KEY_A, true}, {KEY_A, false}},
          "mismatched key goes as text");
    auto [cx, cy] = down("ControlLeft", 1);
    auto [ax, ay] = down("KeyA", 2);
    app.up(2, ax, ay);
    r.until([&] { return r.keys.size() >= 5; });
    check(r.keys[2] == Keys::value_type(KEY_LEFTCTRL, true) &&
              r.keys[3] == Keys::value_type(KEY_A, true) && r.keys[4] == Keys::value_type(KEY_A, false),
          "held shortcut");
    app.up(1, cx, cy);
    down("Backspace", 3);
    app.set_interaction_active(false);
    r.until([&] { return r.keys.size() >= 8; });
    check(r.keys[5] == Keys::value_type(KEY_LEFTCTRL, false) &&
              r.keys[6] == Keys::value_type(KEY_BACKSPACE, true) &&
              r.keys[7] == Keys::value_type(KEY_BACKSPACE, false),
          "release on hide");
    app.set_interaction_active(true);
    down("ShiftLeft", 4);
    down("KeyW", 5);
    app.tick(now += .9);
    r.until([&] { return r.keys.size() >= 10; });
    check(r.keys.size() == 10 && r.keys[8] == Keys::value_type(KEY_LEFTSHIFT, true) &&
              r.keys[9] == Keys::value_type(KEY_W, true),
          "physical shifted hold");
    ++r.focus.serial;
    app.tick(now += .02);
    r.until([&] { return r.keys.size() >= 12; });
    check(r.keys[10] == Keys::value_type(KEY_W, false) &&
              r.keys[11] == Keys::value_type(KEY_LEFTSHIFT, false) && !app.pointer_pressed(5),
          "new window cancels shifted hold");
    input.set_unicode_entry(false); // Test physical chords alongside Direct text.
    // A Cyrillic legend commits its own character even on the receiver's
    // German layout. Ctrl+Z instead uses the target layout's Z position.
    app.apply({"en-us-full", "ru-ru", "graphite"});
    auto [qx, qy] = down("KeyQ", 6);
    app.up(6, qx, qy);
    r.until([&] { return r.commits.size() >= 2; });
    check(r.commits[1] == "й" && r.keys.size() == 12, "Cyrillic text crossed the layout boundary");
    down("ControlLeft", 7);
    down("KeyZ", 8);
    r.until([&] { return r.keys.size() >= 14; });
    check(r.keys[12] == Keys::value_type(KEY_LEFTCTRL, true) &&
              r.keys[13] == Keys::value_type(KEY_Y, true),
          "German shortcut mapping from Cyrillic layout");
    app.set_dashboard_focus(true);
    r.until([&] { return r.keys.size() >= 16; });
    check(r.keys[14] == Keys::value_type(KEY_Y, false) &&
              r.keys[15] == Keys::value_type(KEY_LEFTCTRL, false),
          "leaving Desktop must release chord");
    app.set_dashboard_focus(false);
    down("F1", 9);
    app.suspend_input(true);
    r.until([&] { return r.keys.size() >= 18; });
    check(r.keys[16] == Keys::value_type(KEY_F1, true) && r.keys[17] == Keys::value_type(KEY_F1, false),
          "suspend releases function key");
    r.focus.active = false;
    input.pump();
    check(input.take_input_reset() && !input.commit_text("test") &&
              input.deliver_key(KEY_A, 1) == Delivery::Failure,
          "missing window blocks text and keys");
}
} // namespace
int main(int argc, char** argv) {
    try {
        if (argc == 4 && std::string_view(argv[1]) == "--exit-during-hold") {
            exit_during_hold(argv[2], argv[3]);
            return 1;
        }
        if (argc == 2) {
            companion_loopback(argv[1]);
            std::cout << "Paired companion loopback passed.\n";
            return 0;
        }
        transport();
#ifdef FRAMEKEYBOARD_TEST_WAYLAND_SERVER
        nested_gamescope();
#endif
        clipboard_mode();
        companion_group_switch();
        companion_copy_after_shift();
        later_shortcut_modifier();
        ordered_modifier_releases();
        cancelled_companion_modifiers();
        cancelled_menu_remaps();
        shortcut_while_arrow_held();
        remapped_menu_during_shortcut();
        layout_switch_after_pause();
        external_layout_change_during_hold();
        momentary_layout_release();
        layout_change_before_ctrl_report();
        for (auto component :
             {XKB_STATE_MODS_DEPRESSED, XKB_STATE_MODS_LATCHED, XKB_STATE_MODS_LOCKED}) {
            pc_modifier_during_remote_hold(component);
            pc_modifier_released_during_remote_hold(component);
        }
        for (const bool overlap : {false, true}) {
            confirmed_layout_modifier(overlap, false);
            confirmed_layout_modifier(overlap, true);
        }
        overlapping_remote_shifts();
        delayed_shared_shift_release(AfterShiftRelease::Shortcut);
        delayed_shared_shift_release(AfterShiftRelease::ToggleMenu);
        delayed_shared_shift_release(AfterShiftRelease::HoldToggle);
        delayed_shared_shift_release(AfterShiftRelease::HoldTemporary);
        ordinary_shared_shift_release();
        overlapping_shift_after_confirmation();
        modifier_after_layout_ping();
        layout_reply_across_pause();
        companion_retiring_receipt();
        companion_input();
        overlapping_devices();
        automatic_during_modifier_wait();
        remove_compatibility_during_wait();
        override_removal_during_native_refresh();
        automatic_unicode();
        unicode_entry();
        unicode_modifiers();
        remapped_modifiers();
        shifted_digits();
        application_identity();
        paced_override_removal();
        enable_fallback_during_refresh();
        change_direct_before_paced_text();
        dictation_pace();
        app_input();
        std::cout << "Isolated desktop EIS and App checks passed.\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}

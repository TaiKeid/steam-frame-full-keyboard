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
        layout_switch_after_pause();
        layout_reply_across_pause();
        companion_retiring_receipt();
        companion_input();
        overlapping_devices();
        automatic_unicode();
        unicode_entry();
        unicode_modifiers();
        remapped_modifiers();
        shifted_digits();
        application_identity();
        dictation_pace();
        app_input();
        std::cout << "Isolated desktop EIS and App checks passed.\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}

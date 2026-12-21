#include "framekeyboard/app.hpp"
#include "framekeyboard/clipboard.hpp"
#include "framekeyboard/ei_input.hpp"
#include "framekeyboard/native_replacement.hpp"
#ifdef FRAMEKEYBOARD_TEST_WAYLAND_SERVER
#include "gamescope-input-method-server.h"
#include <wayland-server.h>
#endif
#include <chrono>
#include <cstring>
#include <future>
#include <iostream>
#include <libeis.h>
#include <linux/input-event-codes.h>
#include <map>
#include <poll.h>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

using namespace framekeyboard;
using namespace std::chrono_literals;
namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}
// This compositor exists only inside the test. Its keys never reach the desktop.
struct Server {
    eis* context{eis_new(nullptr)};
    eis_client* client{};
    eis_seat* seat{};
    eis_device* device{};
    std::vector<std::pair<unsigned, bool>> keys;
    fs::path directory, socket;
    std::string keyboard_layout;
    explicit Server(const std::string& socket_name = "input", const std::string& layout = "us",
                    const fs::path& existing_socket = {})
        : keyboard_layout(layout) {
        if (existing_socket.empty()) {
            std::string temporary = "/tmp/full-keyboard-eis-XXXXXX";
            require(mkdtemp(temporary.data()), "temporary directory");
            directory = temporary;
            socket = directory / socket_name;
        } else {
            socket = existing_socket;
            directory = socket.parent_path();
            fs::create_directories(directory);
        }
        require(context && eis_set_flag(context, EIS_FLAG_DEVICE_READY) == 0, "device-ready protocol");
        require(eis_setup_backend_socket(context, socket.c_str()) == 0, "isolated EIS socket");
    }
    ~Server() {
        if (device) {
            eis_device_remove(device);
            eis_device_unref(device);
        }
        if (seat) {
            eis_seat_remove(seat);
            eis_seat_unref(seat);
        }
        if (client) {
            eis_client_unref(client);
        }
        eis_unref(context);
        fs::remove_all(directory);
    }
    void pump() {
        eis_dispatch(context);
        while (auto* event = eis_get_event(context)) {
            switch (eis_event_get_type(event)) {
            case EIS_EVENT_CLIENT_CONNECT:
                client = eis_client_ref(eis_event_get_client(event));
                eis_client_connect(client);
                seat = eis_client_new_seat(client, "test");
                eis_seat_configure_capability(seat, EIS_DEVICE_CAP_KEYBOARD);
                eis_seat_add(seat);
                break;
            case EIS_EVENT_SEAT_BIND: {
                if (device || !eis_event_seat_has_capability(event, EIS_DEVICE_CAP_KEYBOARD)) {
                    break;
                }
                device = eis_seat_new_device(seat);
                eis_device_configure_name(device, "isolated test keyboard");
                eis_device_configure_capability(device, EIS_DEVICE_CAP_KEYBOARD);
                auto* xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
                xkb_rule_names names{};
                names.layout = keyboard_layout.c_str();
                auto* map = xkb_keymap_new_from_names(xkb, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
                char* text = xkb_keymap_get_as_string(map, XKB_KEYMAP_FORMAT_TEXT_V1);
                const auto size = std::strlen(text) + 1;
                const int fd = memfd_create("test-keymap", MFD_CLOEXEC);
                require(fd >= 0 && write(fd, text, size) == static_cast<ssize_t>(size), "keymap file");
                auto* keymap = eis_device_new_keymap(device, EIS_KEYMAP_TYPE_XKB, fd, size);
                require(keymap, "EIS keymap");
                eis_keymap_add(keymap);
                eis_keymap_unref(keymap);
                close(fd);
                free(text);
                xkb_keymap_unref(map);
                xkb_context_unref(xkb);
                eis_device_add(device);
                break;
            }
            case EIS_EVENT_DEVICE_READY:
                eis_device_resume(eis_event_get_device(event));
                break;
            case EIS_EVENT_KEYBOARD_KEY:
                keys.emplace_back(eis_event_keyboard_get_key(event),
                                  eis_event_keyboard_get_key_is_press(event));
                break;
            default:
                break;
            }
            eis_event_unref(event);
        }
    }
    template <class Condition> void until(Condition condition) {
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (std::chrono::steady_clock::now() < deadline) {
            pump();
            if (condition()) {
                return;
            }
            std::this_thread::sleep_for(1ms);
        }
        throw std::runtime_error("EIS test timed out");
    }
};
} // namespace
namespace {
struct TextListener {
    int fd{-1};
    explicit TextListener(const fs::path& path) {
        fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        require(fd >= 0, "text listener socket");
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        const auto name = path.string();
        require(name.size() < sizeof(address.sun_path), "text listener path length");
        std::memcpy(address.sun_path, name.c_str(), name.size() + 1);
        require(bind(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0 &&
                    listen(fd, 4) == 0,
                "text listener bind");
    }
    ~TextListener() {
        if (fd >= 0) {
            close(fd);
        }
    }
    bool contacted() const {
        pollfd pending{fd, POLLIN, 0};
        return poll(&pending, 1, 0) > 0 && (pending.revents & POLLIN);
    }
};
void socket_routing_tests() {
    require(gamescope_text_socket("/run/user/1000/gamescope-7-ei") == "/run/user/1000/gamescope-7",
            "numbered compositor mapping");
    require(gamescope_text_socket("gamescope-12-ei") == "gamescope-12",
            "relative socket mapping retains runtime-directory semantics");
    for (const auto* name :
         {"input", "", "gamescope-ei", "gamescope--ei", "gamescope-wrong-ei", "gamescope-1-ei.backup"}) {
        require(gamescope_text_socket(name).empty(), "unknown socket must not guess a target");
    }
    require(gamescope_text_socket("input", "custom-display") == "custom-display",
            "explicit text socket takes priority");
    for (int scenario = 0; scenario < 3; ++scenario) {
        Server server(scenario == 0 ? "gamescope-7-ei" : "input");
        TextListener default_display(server.directory / "gamescope-0");
        const auto text_path = server.directory / (scenario == 0 ? "gamescope-7" : "custom-display");
        TextListener selected_display(text_path);
        auto connecting = std::async(std::launch::async, [&] {
            return std::make_unique<EiSink>(server.socket, scenario == 1 ? text_path : fs::path{});
        });
        server.until([&] { return connecting.wait_for(0ms) == std::future_status::ready; });
        auto input = connecting.get();
        // Deliberately no Wayland protocol server: the bounded handshake fails,
        // but accept queues reveal exactly which compositor was contacted.
        require(!input->text_available(), "dummy text listener has no protocol support");
        require(selected_display.contacted() == (scenario != 2), "text socket routing");
        require(!default_display.contacted(), "must never contact unrelated gamescope-0");
    }
}
#ifdef FRAMEKEYBOARD_TEST_WAYLAND_SERVER
// An isolated protocol peer, pumped explicitly so sync replies can be delayed.
struct TextServer {
    wl_display* display{wl_display_create()};
    wl_resource* input{};
    std::string pending;
    std::uint32_t action{};
    std::vector<std::string> commits; // A delete_left action commit is recorded as "\b".
    unsigned connections{};
    explicit TextServer(const fs::path& socket) {
        require(display && wl_display_add_socket(display, socket.c_str()) == 0,
                "isolated Wayland socket");
        wl_global_create(display, &wl_seat_interface, 1, this,
                         [](wl_client* client, void*, std::uint32_t, std::uint32_t id) {
                             wl_resource_create(client, &wl_seat_interface, 1, id);
                         });
        wl_global_create(
            display, &gamescope_input_method_manager_interface, 1, this,
            [](wl_client* client, void* data, std::uint32_t, std::uint32_t id) {
                auto* resource =
                    wl_resource_create(client, &gamescope_input_method_manager_interface, 1, id);
                static const struct gamescope_input_method_manager_interface implementation{
                    [](wl_client*, wl_resource* resource) { wl_resource_destroy(resource); },
                    [](wl_client* client, wl_resource* manager, wl_resource*, std::uint32_t id) {
                        auto& self = *static_cast<TextServer*>(wl_resource_get_user_data(manager));
                        ++self.connections;
                        self.input =
                            wl_resource_create(client, &gamescope_input_method_interface, 1, id);
                        static const struct gamescope_input_method_interface implementation{
                            [](wl_client*, wl_resource* resource) { wl_resource_destroy(resource); },
                            [](wl_client*, wl_resource* resource, std::uint32_t) {
                                auto& self =
                                    *static_cast<TextServer*>(wl_resource_get_user_data(resource));
                                self.commits.push_back(self.action ==
                                                               GAMESCOPE_INPUT_METHOD_ACTION_DELETE_LEFT
                                                           ? "\b"
                                                           : self.pending);
                                self.pending.clear();
                                self.action = 0;
                            },
                            [](wl_client*, wl_resource* resource, const char* text) {
                                static_cast<TextServer*>(wl_resource_get_user_data(resource))->pending =
                                    text;
                            },
                            [](wl_client*, wl_resource* resource, std::uint32_t action) {
                                static_cast<TextServer*>(wl_resource_get_user_data(resource))->action =
                                    action;
                            },
                            nullptr,
                            nullptr,
                            nullptr,
                            nullptr};
                        wl_resource_set_implementation(
                            self.input, &implementation, &self, [](wl_resource* resource) {
                                auto& self =
                                    *static_cast<TextServer*>(wl_resource_get_user_data(resource));
                                if (self.input == resource) {
                                    self.input = nullptr;
                                }
                            });
                        gamescope_input_method_send_done(self.input, 1);
                    }};
                wl_resource_set_implementation(resource, &implementation, data, nullptr);
            });
    }
    ~TextServer() {
        wl_display_destroy_clients(display);
        wl_display_destroy(display);
    }
    void pump() {
        wl_event_loop_dispatch(wl_display_get_event_loop(display), 0);
        wl_display_flush_clients(display);
    }
};
void asynchronous_text() {
    Server server;
    TextServer text(server.directory / "text");
    double now = 10;
    auto connecting = std::async(std::launch::async, [&] {
        return std::make_unique<EiSink>(server.socket, server.directory / "text", [&] { return now; });
    });
    server.until([&] {
        text.pump();
        return connecting.wait_for(0ms) == std::future_status::ready;
    });
    auto sink = connecting.get();
    server.until([&] {
        text.pump();
        return sink->text_available();
    });
    sink->take_input_reset();
    NativeReplacement wrapper(*sink);
    const auto start = std::chrono::steady_clock::now();
    require(!wrapper.commit_text("slow") && wrapper.text_pending() && wrapper.per_character_delivery(),
            "the wrapper reports paced Gamescope text before the first acknowledgement");
    require(std::chrono::steady_clock::now() - start < 16ms, "commit does not wait for compositor");
    sink->send(30, 1);
    now += 2;
    sink->pump();
    require(sink->text_available() && !wrapper.commit_text("slow") && !wrapper.text_pending(),
            "timeout reports failure without killing text connection");
    sink->send(31, 1);
    server.pump();
    require(server.keys.empty(), "native downs cannot overtake unresolved text after timeout");
    // Deliver the old sync, then retry explicitly on the same connection.
    for (int i = 0; i < 10; ++i) {
        text.pump();
        sink->pump();
    }
    require(!wrapper.commit_text("retry") && wrapper.text_pending(), "same connection accepts retry");
    for (int i = 0; i < 5; ++i) {
        text.pump(); // The compositor acknowledges, but our side has not read it.
    }
    require(text.commits == std::vector<std::string>{"s", "r"} && wrapper.character_in_flight(),
            "the next character waits for the previous acknowledgement, still in flight");
    for (int i = 0; i < 5; ++i) {
        text.pump();
        sink->pump(); // Acknowledged, but still within the gap.
    }
    require(text.commits == std::vector<std::string>{"s", "r"},
            "the next character also waits for the minimum gap");
    require(wrapper.text_pending() && !wrapper.character_in_flight(),
            "between characters, none is in flight");
    now += .02;
    server.until([&] {
        text.pump();
        sink->pump();
        now += .005;
        return wrapper.commit_text("retry");
    });
    // Text the target keymap can type arrives one character per commit, each
    // after the previous acknowledgement, so Gamescope never switches keymaps
    // and keys arrive spaced apart. The timed-out "slow" stopped after its
    // first character instead of typing the rest late.
    const std::vector<std::string> first{"s", "r", "e", "t", "r", "y"};
    require(text.commits == first, "no automatic duplicate commit, one character per commit");
    // A swipe alternative deletes and inserts through the same ordered stream.
    require(wrapper.replaces_text(), "local Gamescope text can replace a word");
    require(!wrapper.replace_text(3, "help") && wrapper.text_pending(), "replacement is asynchronous");
    server.until([&] {
        text.pump();
        sink->pump();
        now += .005;
        return wrapper.replace_text(3, "help");
    });
    auto replaced = first;
    replaced.insert(replaced.end(), {"\b", "\b", "\b", "h", "e", "l", "p"});
    require(text.commits == replaced, "deletions precede the replacement text in one request stream");
    // Send slows the gap; the next character waits for the longer one.
    wrapper.set_character_gap(.04);
    require(!wrapper.commit_text("ab") && wrapper.text_pending(), "a slower commit starts");
    now += .03;
    for (int i = 0; i < 5; ++i) {
        text.pump();
        sink->pump();
    }
    require(text.commits.back() == "a", "the next character waits for the longer gap");
    now += .011;
    server.until([&] {
        text.pump();
        sink->pump();
        now += .005;
        return wrapper.commit_text("ab");
    });
    require(text.commits.back() == "b", "and follows once it has passed");
    wrapper.set_character_gap(GamescopeText::default_character_gap);
    // Characters missing from the keymap still need Gamescope's temporary
    // keymap; splitting them would only add keymap switches.
    require(!wrapper.commit_text("日本") && wrapper.text_pending() &&
                wrapper.delivered_characters() == 0 && wrapper.character_in_flight(),
            "a whole CJK commit is uncertain until acknowledged");
    server.until([&] {
        text.pump();
        return sink->text_available() && !wrapper.character_in_flight();
    });
    require(wrapper.text_pending() && wrapper.delivered_characters() == 2,
            "a whole commit counts before the queue consumes its result");
    require(wrapper.commit_text("日本"), "the owner can still collect the acknowledged commit");
    require(text.commits.back() == "日本", "text outside the keymap stays one commit");
    text.commits.resize(2);
    sink->send(32, 1);
    sink->send(32, 0);
    server.until([&] { return server.keys.size() == 2; });
    require(!wrapper.commit_text("cancel") && wrapper.text_pending(), "local pending is forwarded");
    wrapper.cancel_text();
    require(!wrapper.text_pending(), "local cancellation is forwarded");
    sink->send(33, 1);
    server.pump();
    require(server.keys.size() == 2, "cancel retains outstanding text ordering barrier");
    for (int i = 0; i < 10; ++i) {
        text.pump();
        sink->pump();
    }
    const auto connections = text.connections;
    gamescope_input_method_send_unavailable(text.input);
    text.pump();
    require(!sink->text_available(), "unavailable retires connection");
    require(sink->replaces_text() && !sink->replace_text(3, "help"),
            "a swipe alternative waits for local text instead of sending libei Backspace");
    now += .9;
    text.pump();
    require(!sink->text_available() && text.connections == connections, "reconnect respects backoff");
    now += .2;
    server.until([&] {
        text.pump();
        return sink->text_available();
    });
    require(text.connections == connections + 1, "text reconnect restores readiness");
    {
        OutputController output(wrapper);
        output.set_enabled(true);
        for (const std::string phrase : {"abc", "日本語"}) {
            const auto before = text.commits.size();
            require(output.admit(true, now) && output.commit_dictation_text(phrase),
                    "submit speech before interrupting");
            require(output.commit_text("manual") && output.tap({KEY_ENTER}) &&
                        output.commit_dictation_text(" next"),
                    "mix manual actions and later speech behind the submitted text");
            auto rest = output.interrupt_dictation();
            require(rest.text == phrase + " next" && !output.text_pending(),
                    "retain speech alone until the pending reply arrives");
            server.until([&] {
                text.pump();
                now += .01;
                return sink->text_available() && !sink->output_blocked();
            });
            rest.collect();
            rest.collect();
            require(rest.text == (phrase == "abc" ? "bc next" : " next") &&
                        text.commits.size() == before + 1,
                    "a late reply retires the confirmed unit exactly once without typing more");
        }
    }
    for (bool between : {true, false}) {
        wrapper.set_character_gap(.1);
        require(!wrapper.commit_dictation_text("abc") && wrapper.text_pending(),
                "start a paced commit before disconnection");
        server.until([&] {
            text.pump();
            return sink->text_available() && wrapper.delivered_characters() == 1;
        });
        if (!between) {
            now += .11;
            require(sink->text_available() && wrapper.character_in_flight(), "next character pending");
        }
        wl_display_destroy_clients(text.display);
        server.until([&] { return !sink->text_available(); });
        require(wrapper.delivered_characters() == 1 && wrapper.character_in_flight() == !between,
                "disconnect retains only confirmed progress and the outstanding character");
        wrapper.cancel_text();
        require(!wrapper.character_in_flight() && wrapper.delivered_characters() == 0,
                "the next request inherits no disconnected progress");
        now += 2;
        server.until([&] {
            text.pump();
            return sink->text_available();
        });
    }
}
// Text the nested Desktop cannot take from Gamescope goes as IBus Unicode
// entry: plain, paced key events, never Gamescope's temporary keymap.
void desktop_entry() {
    Server server;
    TextServer text(server.directory / "text");
    double now = 10;
    auto connecting = std::async(std::launch::async, [&] {
        return std::make_unique<EiSink>(server.socket, server.directory / "text", [&] { return now; });
    });
    server.until([&] {
        text.pump();
        return connecting.wait_for(0ms) == std::future_status::ready;
    });
    auto sink = connecting.get();
    server.until([&] {
        text.pump();
        return sink->text_available();
    });
    sink->take_input_reset();
    bool desktop = true;
    sink->set_desktop_focus([&] { return desktop; });
    sink->pump();
    // Runs the entry to its end, one key event per gap.
    const auto finish = [&] {
        for (int i = 0; i < 200 && sink->output_blocked(); ++i) {
            now += EiSink::entry_gap;
            sink->pump();
        }
        server.until([&] {
            text.pump();
            return true;
        });
        server.pump();
    };
    require(!sink->commit_text("あ 😀") && sink->text_pending() && sink->output_blocked(),
            "Desktop entry is asynchronous");
    sink->pump();
    sink->pump();
    server.pump();
    require(server.keys.size() == 1, "one key event per gap");
    // A character is in flight from its first key to its last: あ's 16.
    require(sink->per_character_delivery() && sink->character_in_flight(),
            "the Desktop is partway through its first Unicode character");
    for (int i = 0; i < 15; ++i) {
        now += EiSink::entry_gap;
        sink->pump();
    }
    require(!sink->character_in_flight(), "あ is in and the space not begun: none in flight");
    now += EiSink::entry_gap;
    sink->pump();
    require(sink->character_in_flight(), "the space's key is down");
    sink->send(30, 1);
    finish();
    require(!sink->character_in_flight() && sink->delivered_characters() == 3,
            "a finished Unicode entry counts all characters even before collection");
    require(sink->commit_text("あ 😀") && !sink->text_pending(), "the same call reports success");
    using Keys = std::vector<std::pair<unsigned, bool>>;
    const auto tap = [](unsigned code) { return Keys{{code, true}, {code, false}}; };
    const auto entry = [&](std::initializer_list<unsigned> hex) {
        Keys keys{{29, true}, {42, true}, {22, true}, {22, false}, {42, false}, {29, false}};
        for (const auto code : hex) {
            const auto pressed = tap(code);
            keys.insert(keys.end(), pressed.begin(), pressed.end());
        }
        const auto space = tap(57);
        keys.insert(keys.end(), space.begin(), space.end());
        return keys;
    };
    Keys expected = entry({4, 11, 5, 3});                           // U+3042
    for (const auto& keys : {tap(57), entry({2, 33, 7, 11, 11})}) { // Space, U+1F600
        expected.insert(expected.end(), keys.begin(), keys.end());
    }
    require(server.keys == expected, "Ctrl+Shift+U, hex code, Space for each character");
    require(text.commits.empty(), "nothing goes through Gamescope's temporary keymap");

    // Printable ASCII still goes through Gamescope, which types it on the
    // ordinary keymap the Desktop shares.
    require(!sink->commit_text("o") && text.commits.empty(), "ASCII is a Gamescope commit");
    server.until([&] {
        text.pump();
        sink->pump();
        return !sink->text_pending() || sink->commit_text("o");
    });
    require(text.commits == std::vector<std::string>{"o"}, "ASCII typed through Gamescope");

    // Canceling (hiding, a target change) sends nothing more and releases
    // at once what the entry holds: U, then Ctrl and Shift.
    const auto run = [&](int steps) {
        for (int i = 0; i < steps; ++i) {
            now += EiSink::entry_gap;
            sink->pump();
        }
    };
    server.keys.clear();
    require(!sink->replace_text(1, "日本"), "replacement starts");
    run(4);
    sink->cancel_text();
    require(!sink->text_pending() && !sink->output_blocked(), "cancel ends the entry at once");
    run(20);
    server.until([&] { return server.keys.size() >= 8; });
    server.pump();
    require(server.keys == Keys{{14, true},
                                {14, false},
                                {29, true},
                                {42, true},
                                {22, true},
                                {22, false},
                                {29, false},
                                {42, false}},
            "the held keys are released and nothing new is pressed");

    // The Desktop losing focus mid-entry stops it the same way, as a failure.
    server.keys.clear();
    require(!sink->commit_text("日"), "an entry starts");
    run(2);
    desktop = false;
    run(1);
    require(!sink->output_blocked() && !sink->commit_text("日") && !sink->text_pending() &&
                sink->delivered_characters() == 0,
            "focus lost: the entry fails with nothing delivered");
    run(20);
    server.until([&] { return server.keys.size() >= 6; });
    server.pump();
    require(server.keys ==
                Keys{{29, true}, {42, true}, {22, true}, {22, false}, {29, false}, {42, false}},
            "and its keys are released");
    desktop = true;
    sink->pump();

    // Through the output gate and the replacement route, as the app hides and
    // a Steam field takes over: nothing reaches the local target afterwards.
    {
        NativeReplacement wrapper(*sink);
        OutputController output(wrapper);
        output.set_enabled(true);
        server.keys.clear();
        require(output.admit(true, now) && output.commit_text("日本"), "queued through the gate");
        for (int i = 0; i < 3; ++i) {
            now += EiSink::entry_gap;
            output.tick(now);
            sink->pump();
        }
        server.until([&] { return server.keys.size() >= 3; });
        desktop = false;
        output.set_enabled(false);
        wrapper.route(true);
        server.pump();
        const auto at_cancel = server.keys.size();
        for (int i = 0; i < 16; ++i) {
            now += .25; // the hidden panel's pace
            output.tick(now);
            sink->pump();
            server.pump();
        }
        const auto downs = std::count_if(server.keys.begin() + static_cast<std::ptrdiff_t>(at_cancel),
                                         server.keys.end(), [](const auto& key) { return key.second; });
        std::map<unsigned, int> held;
        for (const auto& [code, down] : server.keys) {
            held[code] += down ? 1 : -1;
        }
        require(downs == 0 && std::all_of(held.begin(), held.end(),
                                          [](const auto& key) { return key.second == 0; }),
                "no key-down after the hide, and every entry key released");
        require(!sink->output_blocked(), "and no barrier left behind");
        desktop = true;
        sink->pump();
    }

    // With Paste chosen, the clipboard takes the text and Ctrl+V follows once
    // it holds it; the entry ends when an application asks for the text.
    struct TestClipboard : Clipboard {
        std::vector<std::string> written;
        std::optional<bool> owned;
        std::uint64_t taken{};
        std::uint64_t write(const std::string& value) override {
            written.push_back(value);
            return written.size();
        }
        std::optional<bool> result(std::uint64_t) const override { return owned; }
        // Taken on Gamescope's X displays but not in the Desktop's own clipboard.
        bool elsewhere_only{};
        std::optional<bool> desktop_result(std::uint64_t) const override {
            return elsewhere_only ? std::optional<bool>(false) : owned;
        }
        bool revoked_at_trigger{};
        std::optional<std::uint64_t> paste_boundary(Write write) override {
            return revoked_at_trigger ? std::nullopt : Clipboard::paste_boundary(write);
        }
        std::uint64_t older{}, failed{};
        bool writing{};
        std::uint64_t served() const override { return taken + older; }
        std::optional<Transfers> transfers(Write write) const override {
            if (write.number != written.size() || write.target != Target::Desktop) {
                return {};
            }
            return Transfers{taken, failed, writing};
        }
    } clipboard;
    sink->set_desktop_paste(&clipboard);
    server.keys.clear();
    require(!sink->commit_text("😀") && clipboard.written == std::vector<std::string>{"😀"},
            "Paste writes the clipboard");
    for (int i = 0; i < 5; ++i) {
        now += EiSink::entry_gap;
        sink->pump();
    }
    server.pump();
    require(server.keys.empty() && sink->output_blocked() && !sink->character_in_flight(),
            "Ctrl+V waits for the clipboard, so nothing can have arrived");
    clipboard.owned = true;
    for (int i = 0; i < 10; ++i) {
        now += EiSink::entry_gap;
        sink->pump();
    }
    server.until([&] { return server.keys.size() == 4; });
    require(server.keys == Keys{{29, true}, {47, true}, {47, false}, {29, false}}, "then Ctrl+V");
    require(sink->output_blocked() && !sink->commit_text("😀") && sink->character_in_flight() &&
                !sink->per_character_delivery(),
            "waiting for an application, which may take the text any time");
    ++clipboard.older;
    sink->pump();
    require(sink->output_blocked(), "an old offer cannot confirm this Desktop paste");
    ++clipboard.taken;
    sink->pump();
    require(!sink->output_blocked() && sink->commit_text("😀"), "taken: the paste succeeded");
    require(!sink->commit_text("😀😀"), "a second paste starts");
    for (int i = 0; i < 10; ++i) {
        now += EiSink::entry_gap;
        sink->pump();
    }
    now += EiSink::paste_wait;
    sink->pump();
    require(!sink->commit_text("😀😀") && !sink->text_pending() && sink->delivered_characters() == 0,
            "nobody took it: failed, with nothing known to have arrived");
    server.until([&] { return server.keys.size() == 8; }); // two Ctrl+V so far
    server.keys.clear();
    for (bool pending : {false, true}) {
        require(!sink->commit_text("😀"), "Ctrl begins a Desktop paste");
        server.until([&] { return server.keys.size() == 1; });
        require(!sink->character_in_flight(), "Ctrl alone cannot deliver anything");
        // A manager requests this offer after Ctrl. Its write can finish
        // before V, or after all four key events have been delivered.
        if (pending) {
            clipboard.writing = true;
        } else {
            ++clipboard.taken;
        }
        for (int i = 0; i < 5; ++i) {
            now += EiSink::entry_gap;
            sink->pump();
        }
        server.until([&] { return server.keys.size() == 4; });
        if (pending) {
            ++clipboard.taken;
            clipboard.writing = false;
        }
        sink->pump();
        require(sink->output_blocked() && sink->character_in_flight(),
                "the manager's earlier request does not confirm this paste");
        if (pending) {
            ++clipboard.taken;
            sink->pump();
            require(sink->commit_text("😀"), "a new request after V confirms delivery");
        } else {
            now += EiSink::paste_wait;
            sink->pump();
            require(!sink->commit_text("😀") && !sink->text_pending(),
                    "without a later request the paste times out");
        }
        server.keys.clear();
    }
    clipboard.owned.reset();
    require(!sink->commit_text("😀"), "a paste starts");
    sink->cancel_text();
    clipboard.owned = true;
    for (int i = 0; i < 10; ++i) {
        now += EiSink::entry_gap;
        sink->pump();
    }
    server.pump();
    require(server.keys.empty() && !sink->output_blocked(), "cancelled before Ctrl+V: no keys");
    require(!sink->commit_text("😀"), "the new paste begins with Ctrl");
    server.until([&] { return server.keys.size() == 1; });
    clipboard.elsewhere_only = true;
    now += EiSink::entry_gap;
    sink->pump();
    server.until([&] { return server.keys.size() == 2; });
    require(server.keys == Keys{{29, true}, {29, false}} && !sink->commit_text("😀") &&
                !sink->text_pending(),
            "revoked after Ctrl releases it without V");
    clipboard.elsewhere_only = false;
    server.keys.clear();
    require(!sink->commit_text("😀"), "start a paste with ownership still reported");
    server.until([&] { return server.keys.size() == 1; });
    clipboard.revoked_at_trigger = true;
    now += EiSink::entry_gap;
    sink->pump();
    server.until([&] { return server.keys.size() == 2; });
    require(server.keys == Keys{{29, true}, {29, false}} && !sink->commit_text("😀") &&
                !sink->text_pending(),
            "ownership lost at the trigger releases Ctrl without V");
    clipboard.revoked_at_trigger = false;
    server.keys.clear();
    // A display that never answers leaves the clipboard unset: the paste gives
    // up after the same wait, rather than holding every later key back.
    clipboard.owned.reset();
    require(!sink->commit_text("😀"), "a paste starts");
    for (int i = 0; i < 10; ++i) {
        now += EiSink::entry_gap;
        sink->pump();
    }
    require(sink->output_blocked(), "it waits while the clipboard is being set");
    now += EiSink::paste_wait;
    sink->pump();
    require(!sink->commit_text("😀") && !sink->text_pending() && !sink->output_blocked() &&
                sink->delivered_characters() == 0,
            "a clipboard that never answers fails the paste and holds nothing back");
    server.pump();
    require(server.keys.empty(), "and no Ctrl+V was sent");
    // Taken only on Gamescope's X displays, the Desktop's clipboard still
    // holds what it did before: Ctrl+V would paste that, so none is sent.
    clipboard.owned = true;
    clipboard.elsewhere_only = true;
    require(!sink->commit_text("😀"), "a paste starts");
    for (int i = 0; i < 10; ++i) {
        now += EiSink::entry_gap;
        sink->pump();
    }
    require(!sink->commit_text("😀") && !sink->text_pending() && !sink->output_blocked() &&
                sink->delivered_characters() == 0,
            "the Desktop's clipboard isn't ours: the paste fails");
    server.pump();
    require(server.keys.empty(), "without a Ctrl+V");
    clipboard.elsewhere_only = false;
    // Gamescope can't show the Desktop's own focus; a shell's terminal hint
    // makes the paste Ctrl+Shift+V, as in Konsole.
    sink->set_terminal_hint(true);
    clipboard.taken = 0;
    require(!sink->commit_text("😀"), "a terminal paste starts");
    for (int i = 0; i < 10; ++i) {
        now += EiSink::entry_gap;
        sink->pump();
    }
    server.until([&] { return server.keys.size() == 6; });
    require(server.keys ==
                Keys{{29, true}, {42, true}, {47, true}, {47, false}, {42, false}, {29, false}},
            "Ctrl+Shift+V");
    ++clipboard.taken;
    sink->pump();
    require(!sink->output_blocked() && sink->commit_text("😀"), "taken: the terminal paste succeeded");
    sink->set_terminal_hint(false);
    // A manager can complete before the intended application asks for the
    // same dictated chunk. Do not retire that piece on the first read.
    for (bool fail : {true, false}) {
        server.keys.clear();
        clipboard.taken = clipboard.failed = 0;
        require(!sink->commit_dictation_text("日本語"), "a dictation paste starts");
        for (int i = 0; i < 8; ++i) {
            now += EiSink::entry_gap;
            sink->pump();
        }
        server.until([&] { return server.keys.size() == 4; });
        ++clipboard.taken;
        sink->pump();
        require(sink->text_pending() && sink->output_blocked() && sink->delivered_characters() == 0,
                "the manager read alone does not finish a dictated chunk");
        now += .01667;
        if (fail) {
            clipboard.failed = 2;
            sink->pump();
            require(!sink->commit_dictation_text("日本語") && !sink->text_pending() &&
                        sink->delivered_characters() == 0,
                    "a late failure retains the whole chunk");
        } else {
            clipboard.writing = true;
            now += .2;
            sink->pump();
            require(sink->output_blocked(), "the next transfer can outlast the quiet interval");
            clipboard.writing = false;
            ++clipboard.taken;
            sink->pump();
            now += .05;
            sink->pump();
            require(sink->output_blocked(), "a second completion restarts the quiet interval");
            now += .06;
            sink->pump();
            require(sink->text_pending() && !sink->character_in_flight() &&
                        sink->delivered_characters() == 3,
                    "all settled characters count before collecting the desktop paste");
            require(sink->commit_dictation_text("日本語"), "the settled chunk succeeds");
        }
    }
    // The output queue must distinguish losing the offer before V from
    // losing a reader after V, even when the same desktop keeps focus.
    for (bool revoked : {true, false}) {
        server.keys.clear();
        clipboard.taken = clipboard.failed = 0;
        clipboard.revoked_at_trigger = revoked;
        NativeReplacement wrapper(*sink);
        OutputController output(wrapper);
        output.set_enabled(true);
        output.set_desktop_paste(&clipboard);
        require(output.admit(true, now) && output.commit_dictation_text("日本語"),
                "queue a dictated desktop paste");
        server.until([&] {
            now += EiSink::entry_gap;
            if (!revoked && server.keys.size() == 4) {
                clipboard.failed = 1;
            }
            output.pump();
            output.tick(now);
            return output.retry_available();
        });
        server.until([&] { return server.keys.size() == (revoked ? 2u : 4u); });
        require(output.retry_text() == "日本語" && output.retry_uncertain() == !revoked,
                "only a triggered paste can have reached the field");
    }
    clipboard.revoked_at_trigger = false;
    // A terminal with no paste key: nothing is written or pressed.
    sink->set_edit_keys([] { return EditKeys::SelectionOnly; });
    server.keys.clear();
    const auto written = clipboard.written.size();
    require(!sink->commit_text("😀") && !sink->text_pending() && clipboard.written.size() == written,
            "no paste key: refused, the clipboard untouched");
    server.pump();
    require(server.keys.empty(), "and no key");
    sink->set_edit_keys({});
    sink->set_desktop_paste(nullptr);

    // Outside the Desktop, CJK stays one Gamescope commit.
    desktop = false;
    sink->pump();
    require(!sink->commit_text("日本") && sink->text_pending(), "Gamescope commit");
    server.until([&] {
        text.pump();
        sink->pump();
        return text.commits.size() == 2;
    });
    require(text.commits.back() == "日本", "outside the Desktop, the temporary keymap as before");
    // The Desktop taking focus as it finishes leaves its result to the same
    // call, so it counts as delivered instead of being entered again.
    desktop = true;
    server.until([&] {
        text.pump();
        sink->pump();
        return sink->commit_text("日本");
    });
    server.pump();
    require(text.commits.size() == 2 && !sink->text_pending() && server.keys.empty(),
            "the commit reports its own result, and nothing is entered");
}
// A streaming client, such as Moonlight, forwards Gamescope's keys as physical
// keys: ASCII still goes as Gamescope's keys, other text through the
// clipboard and Moonlight's Ctrl+Alt+Shift+V, and words are replaced with
// Backspace taps, which reach the streamed computer.
void stream_paste() {
    Server server;
    TextServer text(server.directory / "text");
    double now = 10;
    auto connecting = std::async(std::launch::async, [&] {
        return std::make_unique<EiSink>(server.socket, server.directory / "text", [&] { return now; });
    });
    server.until([&] {
        text.pump();
        return connecting.wait_for(0ms) == std::future_status::ready;
    });
    auto sink = connecting.get();
    server.until([&] {
        text.pump();
        return sink->text_available();
    });
    sink->take_input_reset();
    bool streaming = true;
    sink->set_desktop_focus([] { return false; });
    sink->set_stream_focus([&] { return streaming; });
    sink->pump();
    require(sink->stream_focused() && !sink->replaces_text(),
            "a streaming client takes Backspace taps, not Gamescope's replacement");
    require(!sink->commit_text("😀") && !sink->text_pending(),
            "without a clipboard, text beyond its keys is refused");
    struct TestClipboard : Clipboard {
        std::vector<std::string> written;
        std::size_t desktops{}; // Writes that reached a nested desktop too.
        std::optional<bool> owned;
        std::uint64_t taken{};
        std::uint64_t write(const std::string& value) override {
            ++desktops;
            return write_gamescope(value);
        }
        std::uint64_t write_gamescope(const std::string& value) override {
            written.push_back(value);
            return written.size();
        }
        std::optional<bool> result(std::uint64_t) const override { return owned; }
        // Moonlight reads Gamescope's clipboard; the Desktop's doesn't matter.
        std::optional<bool> desktop_result(std::uint64_t) const override { return false; }
        std::uint64_t served() const override { return taken; }
        // Who read, once the test says: Gamescope is 1, Moonlight 2.
        bool tell{};
        std::vector<std::pair<std::uint64_t, std::uint64_t>> reads;
        void read(std::uint64_t reader) { reads.emplace_back(++taken, reader); }
        std::optional<std::vector<std::uint64_t>> readers_since(std::uint64_t since) const override {
            if (!tell) {
                return {};
            }
            std::vector<std::uint64_t> found;
            for (const auto& [serial, reader] : reads) {
                if (serial > since) {
                    found.push_back(reader);
                }
            }
            return found;
        }
    } clipboard;
    sink->set_stream_paste(&clipboard);
    server.keys.clear();
    using Keys = std::vector<std::pair<unsigned, bool>>;
    require(!sink->commit_text("Привет") && clipboard.written == std::vector<std::string>{"Привет"},
            "the text goes to the clipboard");
    clipboard.owned = true;
    sink->pump();
    ++clipboard.taken; // Gamescope reads every new clipboard itself.
    now += EiSink::stream_quiet;
    sink->pump();
    server.pump();
    require(server.keys.empty() && !sink->character_in_flight(),
            "the shortcut waits until no one has read the clipboard for a moment");
    now += 2 * EiSink::stream_quiet;
    sink->pump(); // One frame, without the gap that paces other keys.
    require(sink->character_in_flight(), "then goes whole");
    server.until([&] { return server.keys.size() == 8; });
    require(server.keys == Keys{{29, true},
                                {56, true},
                                {42, true},
                                {47, true},
                                {47, false},
                                {42, false},
                                {56, false},
                                {29, false}},
            "then Ctrl+Alt+Shift+V, Moonlight's paste");
    ++clipboard.taken;
    sink->pump();
    require(sink->output_blocked() && !sink->commit_text("Привет"),
            "read, it waits for the reads to stop");
    now += EiSink::stream_settle / 2;
    ++clipboard.taken; // SDL asks whether there is text, then for it.
    sink->pump();
    now += EiSink::stream_settle / 2;
    sink->pump();
    require(sink->output_blocked(), "a second read waits again");
    now += 2 * EiSink::stream_settle;
    sink->pump();
    require(!sink->output_blocked() && sink->commit_text("Привет"), "taken: Moonlight read it");
    // ASCII is on its keys: one Gamescope commit, as anywhere else.
    require(!sink->commit_text("abc") && sink->text_pending(), "ASCII is a Gamescope commit");
    server.until([&] {
        now += .05; // Its characters go one by one, paced.
        text.pump();
        sink->pump();
        return sink->commit_text("abc");
    });
    require(text.commits.size() >= 3 &&
                std::vector<std::string>(text.commits.end() - 3, text.commits.end()) ==
                    std::vector<std::string>{"a", "b", "c"} &&
                clipboard.written.size() == 1,
            "typed by Gamescope one by one, with no paste");
    // Focus leaving mid-paste ends it: the rest would reach another window.
    server.keys.clear();
    clipboard.owned.reset();
    require(!sink->commit_text("é"), "a paste starts");
    streaming = false;
    sink->pump();
    require(!sink->commit_text("é") && !sink->output_blocked() && sink->delivered_characters() == 0,
            "Moonlight losing the focus fails it before its keys");
    server.pump();
    require(server.keys.empty(), "with no key sent");
    require(sink->replaces_text(), "other windows take Gamescope's replacement again");
    require(clipboard.desktops == 0, "Moonlight's text never reaches a nested desktop's clipboard");
    streaming = true;
    sink->pump();
    const auto writes = clipboard.written.size();
    require(!sink->replace_text(2, "ab") && clipboard.written.size() == writes && !sink->text_pending(),
            "a replacement while streaming is refused, for Backspace taps instead");
    // Gamescope's own read, even a late one after the shortcut, doesn't
    // count: only a reader new since the shortcut, Moonlight, does.
    const auto settle_paste = [&] {
        for (int i = 0; i < 4; ++i) {
            now += EiSink::stream_quiet;
            sink->pump();
        }
    };
    clipboard.tell = true;
    clipboard.owned = true;
    server.keys.clear();
    require(!sink->commit_text("ж"), "a paste starts");
    sink->pump();
    clipboard.read(1); // Gamescope, at once
    settle_paste();
    server.until([&] { return server.keys.size() == 8; });
    clipboard.read(1); // Gamescope again, late
    sink->pump();
    require(sink->output_blocked() && !sink->commit_text("ж"),
            "Gamescope's late read is not Moonlight's");
    clipboard.read(2);
    sink->pump();
    now += 2 * EiSink::stream_settle;
    sink->pump();
    require(sink->commit_text("ж"), "Moonlight's is");
    // Moonlight's second read landing before the next shortcut, past the
    // settle, still leaves it Moonlight's.
    server.keys.clear();
    require(!sink->commit_text("з"), "the next paste starts");
    sink->pump();
    clipboard.read(1); // Gamescope
    clipboard.read(2); // Moonlight's late second read of "ж"
    settle_paste();
    server.until([&] { return server.keys.size() == 8; });
    clipboard.read(2);
    sink->pump();
    now += 2 * EiSink::stream_settle;
    sink->pump();
    require(sink->commit_text("з"), "Moonlight still counts");
    // A read that wasn't Moonlight's, and none of its: not typed again,
    // since an uncredited read may have been its own.
    server.keys.clear();
    const auto typed = text.commits.size();
    require(!sink->commit_text("з"), "a paste starts");
    settle_paste();
    server.until([&] { return server.keys.size() == 8; });
    clipboard.read(1); // Gamescope, late
    now += EiSink::paste_wait;
    sink->pump();
    require(!sink->output_blocked() && !sink->commit_text("з") && !sink->text_pending() &&
                text.commits.size() == typed,
            "a paste read only by Gamescope fails, with nothing typed");
    // A new streaming focus judges readers anew.
    streaming = false;
    sink->pump();
    streaming = true;
    sink->pump();
    server.keys.clear();
    require(!sink->commit_text("з"), "a paste starts");
    sink->pump();
    clipboard.read(2); // before the shortcut: taken for Gamescope's now
    settle_paste();
    server.until([&] { return server.keys.size() == 8; });
    clipboard.read(1);
    sink->pump();
    now += 2 * EiSink::stream_settle;
    sink->pump();
    require(sink->commit_text("з"), "a reader not seen before the shortcut counts");
    // A clipboard read at every frame never goes quiet: the paste fails
    // rather than holding every key back.
    clipboard.tell = false;
    server.keys.clear();
    require(!sink->commit_text("ж"), "a paste starts");
    for (int i = 0; i < 400 && sink->output_blocked(); ++i) {
        ++clipboard.taken;
        now += .011;
        sink->pump();
    }
    server.pump();
    require(!sink->output_blocked() && !sink->commit_text("ж") && server.keys.empty(),
            "endless reads fail it after the paste wait, with no key sent");
    // Moonlight's own windows ignore its paste shortcut: nothing is read,
    // so the text goes as Gamescope's typing instead.
    server.keys.clear();
    const auto commits = text.commits.size();
    require(!sink->commit_text("ж"), "a paste starts");
    settle_paste();
    server.until([&] { return server.keys.size() == 8; });
    now += EiSink::paste_wait;
    sink->pump();
    require(!sink->output_blocked() && !sink->commit_text("ж") && sink->text_pending(),
            "unread, it goes as Gamescope's typing");
    server.until([&] {
        text.pump();
        sink->pump();
        return sink->commit_text("ж");
    });
    require(text.commits.size() == commits + 1 && text.commits.back() == "ж", "typed once");
    // An unread paste that Gamescope can't take yet reports none delivered,
    // not the count of the commit before.
    server.until([&] {
        now += .05;
        text.pump();
        sink->pump();
        return sink->commit_text("abc");
    });
    require(!sink->commit_text("ж"), "a paste starts");
    settle_paste();
    server.until([&] { return server.keys.size() == 16; });
    now += EiSink::paste_wait;
    sink->pump();
    sink->send(42, 1); // Left Shift, held
    require(!sink->commit_text("ж") && !sink->text_pending() && sink->delivered_characters() == 0,
            "a refused fallback delivered nothing");
    sink->send(42, 0);
    // A fallback still belongs to the paste's original output owner.
    server.pump();
    bool owner_current = true;
    sink->set_text_guard([&] { return owner_current; });
    server.keys.clear();
    const auto before_fallback = text.commits.size();
    require(!sink->commit_text("ж"), "another paste starts in its owner");
    settle_paste();
    server.until([&] { return server.keys.size() == 8; });
    now += EiSink::paste_wait;
    sink->pump();
    owner_current = false;
    require(!sink->commit_text("ж") && !sink->text_pending() && sink->delivered_characters() == 0 &&
                text.commits.size() == before_fallback,
            "an unread paste cannot restart Gamescope typing in a different owner");
    sink->set_text_guard({});
    // A replacement already out as Gamescope's commit still reports its
    // result once a streaming client has the keys.
    streaming = false;
    sink->pump();
    require(!sink->replace_text(1, "ab") && sink->text_pending(), "a replacement goes out");
    streaming = true;
    server.until([&] {
        now += .05; // Its characters go one by one, paced.
        text.pump();
        sink->pump();
        return sink->replace_text(1, "ab");
    });
    require(!sink->text_pending() && !sink->output_blocked(), "and is collected");
}
// Private provenance stays with deferred keys and repeats after a public
// hint or a clipboard-setting refresh (R468). All clipboard data is synthetic.
void private_unicode_avoids_clipboard() {
    for (const bool stream : {false, true}) {
        Server server;
        TextServer text(server.directory / "text");
        double now = 10;
        auto connecting = std::async(std::launch::async, [&] {
            return std::make_unique<EiSink>(server.socket, server.directory / "text",
                                            [&] { return now; });
        });
        server.until([&] { return connecting.wait_for(0ms) == std::future_status::ready; });
        auto sink = connecting.get();
        server.until([&] {
            text.pump();
            return sink->text_available();
        });
        sink->take_input_reset();
        sink->set_desktop_focus([&] { return !stream; });
        sink->set_stream_focus([&] { return stream; });
        sink->set_edit_keys([] { return EditKeys::Standard; });
        struct MemoryClipboard : Clipboard {
            std::vector<std::string> written;
            std::optional<bool> owned{false};
            std::uint64_t taken{};
            std::uint64_t write(const std::string& value) override {
                written.push_back(value);
                return written.size();
            }
            std::optional<bool> result(std::uint64_t) const override { return owned; }
            std::uint64_t served() const override { return taken; }
        } clipboard;
        struct Gate : NativeReplacement {
            using NativeReplacement::NativeReplacement;
            bool block_tab{}, tab_pending{};
            Delivery deliver_key(int code, int value) override {
                if (code == KEY_TAB && value == 1) {
                    if (block_tab) {
                        if (!tab_pending) {
                            NativeReplacement::deliver_key(code, value);
                            tab_pending = true;
                        }
                        return Delivery::Waiting;
                    }
                    if (std::exchange(tab_pending, false)) {
                        return Delivery::Success;
                    }
                }
                return NativeReplacement::deliver_key(code, value);
            }
        } wrapper(*sink);
        OutputController output(wrapper);
        output.set_enabled(true);
        const auto configure_paste = [&] {
            output.set_desktop_paste(&clipboard);
            output.set_stream_paste(&clipboard);
        };
        configure_paste();
        const auto finish = [&] {
            server.until([&] {
                now += .01;
                text.pump();
                output.pump();
                output.tick(now);
                return !output.text_pending();
            });
        };
        for (const bool keyed_private : {false, true}) {
            wrapper.block_tab = true;
            output.native_press(9, {KEY_TAB}, 0, now);
            output.release(9);
            output.set_private_text(keyed_private);
            require(output.commit_key_text("é"), "a synthetic accent waits behind Tab");
            output.set_private_text(!keyed_private);
            configure_paste(); // Settings may restore their configured clipboard pointers at any time.
            wrapper.block_tab = false;
            finish();
            require(clipboard.written.empty() && !output.retry_available(),
                    "private source or destination forbids clipboard delivery and delayed replay");
            output.set_private_text(false);
        }
        output.set_private_text(true);
        require(output.text_press(1, "é", now), "a private accent can be held");
        output.set_private_text(false);
        configure_paste();
        finish();
        now += 1;
        output.tick(now); // A supported key repeats with its original private provenance.
        finish();
        output.release(1);
        require(clipboard.written.empty() && !output.retry_available(),
                "held private input never becomes a clipboard paste after a public hint");
        const auto before_backspace = server.keys.size();
        require(output.tap({KEY_BACKSPACE}), "an explicit Backspace remains usable");
        server.until([&] {
            return server.keys.size() >= before_backspace + 2 &&
                   server.keys.back() == std::pair<unsigned, bool>{KEY_BACKSPACE, false};
        });
        require(server.keys.back() == std::pair<unsigned, bool>{KEY_BACKSPACE, false},
                "the user's Backspace is released normally");
        if (!stream) {
            for (const int phase : {0, 1, 2}) {
                output.set_private_text(false);
                clipboard.owned.reset();
                const auto writes = clipboard.written.size();
                require(output.commit_key_text("é") && clipboard.written.size() == writes + 1,
                        "a public write may already be waiting for clipboard ownership");
                if (phase >= 1) {
                    clipboard.owned = true;
                    now += .01;
                    output.pump(); // Ctrl goes first, then V on a later frame.
                    if (phase == 2) {
                        now += .01;
                        output.pump();
                    }
                    server.pump();
                }
                const auto at_hint = server.keys.size();
                const auto completed = output.completed();
                output.set_private_text(true);
                configure_paste();
                clipboard.owned = true;
                if (phase == 2) {
                    ++clipboard.taken; // The already-pressed paste keeps its original receipt.
                }
                finish();
                server.pump();
                require(clipboard.written.size() == writes + 1 && !output.retry_available() &&
                            std::all_of(server.keys.begin() + static_cast<std::ptrdiff_t>(at_hint),
                                        server.keys.end(), [](const auto& key) { return !key.second; }),
                        "an unsent or partial paste chord stops at the private hint with releases only");
                require(output.completed() == completed + (phase == 2 ? 1 : 0),
                        "only a paste key already pressed can complete its original request");
            }
            // A paste already fully issued retains its actual receipt.
            output.set_private_text(false);
            const auto at_paste = server.keys.size();
            require(output.commit_key_text("é"), "a complete public paste starts");
            server.until([&] {
                now += .01;
                output.pump();
                return server.keys.size() >= at_paste + 4 &&
                       server.keys.back() == std::pair<unsigned, bool>{KEY_LEFTCTRL, false};
            });
            const auto completed = output.completed();
            output.set_private_text(true);
            ++clipboard.taken;
            finish();
            require(output.completed() == completed + 1 && !output.retry_available(),
                    "a published paste acknowledgment remains owned after a private hint");
        }
        if (stream) {
            for (const bool already_unread : {false, true}) {
                output.set_private_text(false);
                clipboard.owned = true;
                const auto writes = clipboard.written.size();
                const auto before_paste = server.keys.size();
                require(output.commit_key_text("é"), "a public stream paste starts");
                server.until([&] {
                    now += .01;
                    output.pump();
                    return server.keys.size() >= before_paste + 8;
                });
                if (already_unread) {
                    now += EiSink::paste_wait;
                    output.pump();
                }
                output.set_private_text(true);
                now += EiSink::paste_wait;
                finish();
                require(text.commits.empty() && clipboard.written.size() == writes + 1 &&
                            !output.retry_available(),
                        "a private hint blocks unread-paste fallback before or after classification");
            }
        }
        // Public accents immediately use the original configured Paste route.
        output.set_private_text(false);
        clipboard.owned = false;
        const auto public_writes = clipboard.written.size();
        require(output.commit_key_text("é"), "ordinary Unicode remains usable after private refusal");
        finish();
        require(clipboard.written.size() == public_writes + 1 && clipboard.written.back() == "é",
                "public input restores the configured Desktop or stream clipboard route");
        output.cancel();
        require(text.commits.empty(),
                "private Unicode never falls back to an unrelated Gamescope target");
    }
}
// The route can know a Desktop activation that the local sink cannot (R464).
// Both direct sink pumps and controller polls must consult that owner.
void paced_text_obeys_owner_focus() {
    for (const int moved : {0, 1, 2}) {
        for (const bool pump_first : {false, true}) {
            Server server;
            TextServer text(server.directory / "text");
            double now = 10;
            auto connecting = std::async(std::launch::async, [&] {
                return std::make_unique<EiSink>(server.socket, server.directory / "text",
                                                [&] { return now; });
            });
            server.until([&] { return connecting.wait_for(0ms) == std::future_status::ready; });
            auto sink = connecting.get();
            server.until([&] {
                text.pump();
                return sink->text_available();
            });
            sink->take_input_reset();
            struct Target : NativeReplacement {
                using NativeReplacement::NativeReplacement;
                std::uint32_t window{7};
                std::uint64_t serial{1};
                std::uint32_t focused_window() const override { return window; }
                std::uint64_t focus_serial() const override { return serial; }
            } wrapper(*sink);
            {
                OutputController output(wrapper);
                output.set_enabled(true);
                output.set_swipe_target(output.focus());
                require(output.commit_text("hello"), "the owner's word is queued");
                output.set_swipe_target({});
                server.until([&] {
                    text.pump();
                    sink->pump();
                    return !sink->character_in_flight();
                });
                require(text.commits == std::vector<std::string>{"h"}, "only h is acknowledged");
                wrapper.window += moved == 1;
                wrapper.serial += moved == 2;
                now += .1;
                if (pump_first) {
                    sink->pump(); // App::refresh_typing also reaches this through the wrappers.
                } else {
                    output.tick(now); // Polling the result can pump too.
                }
                text.pump();
                require(text.commits ==
                            (moved ? std::vector<std::string>{"h"} : std::vector<std::string>{"h", "e"}),
                        "every advancement checks the authoritative route's focus");
                output.tick(now);
                if (moved) {
                    require(output.failures() == 1 && output.retry_text() == "ello" &&
                                !output.retry_uncertain(),
                            "only the certainly unsent suffix waits for an explicit retry");
                    require(output.retry(), "an explicit retry binds the new destination");
                }
                server.until([&] {
                    now += .01;
                    text.pump();
                    output.pump();
                    output.tick(now);
                    return !output.text_pending();
                });
                require(text.commits == std::vector<std::string>{"h", "e", "l", "l", "o"},
                        "the safe suffix is delivered once, with its acknowledged prefix skipped");
                // All of the next request is sent before focus changes. Its
                // final sync still completes successfully in its original owner.
                now += 1;
                output.tick(now);
                require(output.commit_key_text("z"), "one complete character is submitted");
                ++wrapper.serial;
                server.until([&] {
                    text.pump();
                    output.pump();
                    output.tick(now);
                    return !output.text_pending();
                });
                require(!output.retry_available() && output.completed() == 2,
                        "the final acknowledgment remains successful after focus changes");
            }
            // Destruction removes the callback; direct sink users keep their
            // pump-driven progression with their own focus snapshot.
            require(!sink->commit_text("ab"), "a direct request starts after queue teardown");
            server.until([&] {
                now += .01;
                text.pump();
                sink->pump();
                return sink->commit_text("ab");
            });
        }
    }
    // Unicode entry in the nested Desktop also advances from pump().
    Server server;
    TextServer text(server.directory / "text");
    double now = 10;
    auto connecting = std::async(std::launch::async, [&] {
        return std::make_unique<EiSink>(server.socket, server.directory / "text", [&] { return now; });
    });
    server.until([&] { return connecting.wait_for(0ms) == std::future_status::ready; });
    auto sink = connecting.get();
    sink->take_input_reset();
    sink->set_desktop_focus([] { return true; });
    struct Target : NativeReplacement {
        using NativeReplacement::NativeReplacement;
        std::uint32_t focused_window() const override { return 7; }
        std::uint64_t serial{1};
        std::uint64_t focus_serial() const override { return serial; }
    } wrapper(*sink);
    OutputController output(wrapper);
    output.set_enabled(true);
    require(output.commit_text("日本"), "a nested Desktop entry starts");
    server.until([&] { return !server.keys.empty(); });
    const auto before = server.keys.size();
    ++wrapper.serial;
    now += .1;
    sink->pump();
    server.pump();
    require(std::all_of(server.keys.begin() + static_cast<std::ptrdiff_t>(before), server.keys.end(),
                        [](const auto& key) { return !key.second; }),
            "a changed owner permits only releases of the old Unicode entry");
    output.tick(now);
    require(output.retry_text() == "日本" && output.retry_uncertain(),
            "a partial Unicode entry retains its uncertain explicit retry ownership");
}
// A private hint stops the suffix without surrendering the in-flight result
// to the deliberate key queued behind it (R463).
void private_hint_stops_paced_text() {
    for (const bool in_flight : {false, true}) {
        Server server;
        TextServer text(server.directory / "text");
        double now = 10;
        auto connecting = std::async(std::launch::async, [&] {
            return std::make_unique<EiSink>(server.socket, server.directory / "text",
                                            [&] { return now; });
        });
        server.until([&] { return connecting.wait_for(0ms) == std::future_status::ready; });
        auto sink = connecting.get();
        server.until([&] {
            text.pump();
            return sink->text_available();
        });
        sink->take_input_reset();
        NativeReplacement wrapper(*sink);
        OutputController output(wrapper);
        output.set_enabled(true);
        require(output.commit_text("hello"), "the generated word is admitted");
        if (!in_flight) {
            server.until([&] {
                text.pump();
                sink->pump();
                return !wrapper.character_in_flight();
            });
            require(text.commits == std::vector<std::string>{"h"} && wrapper.delivered_characters() == 1,
                    "one acknowledged character precedes the private hint");
        }
        output.keep_direct_keys(); // Both password and PIN select this policy in App.
        require(output.commit_key_text("1"), "the deliberate key retains queue ownership");
        server.until([&] {
            now += .01;
            text.pump();
            output.pump();
            output.tick(now);
            return !output.text_pending();
        });
        for (int i = 0; i < 20; ++i) {
            now += .05;
            text.pump();
            output.pump();
            output.tick(now);
        }
        text.pump();
        require(text.commits == std::vector<std::string>{"h", "1"},
                "only the deliberate digit follows the private hint, with no generated Backspaces");
        require(output.completed() == 2 && !output.retry_available() && output.failures() == 0,
                "each submitted result is collected once without retaining the generated suffix");
        require(output.tap({28}), "Enter is an ordinary control after private truncation");
        server.until([&] { return server.keys.size() == 2; });
        require(text.commits == std::vector<std::string>{"h", "1"},
                "later Enter does not replay private generated text");
    }
}
// Unsupported private Unicode gives a readable notice without retaining or pasting it (R471).
void private_refusal_notice() {
    Server server;
    TextServer text(server.directory / "text");
    auto connecting = std::async(std::launch::async, [&] {
        return std::make_unique<EiSink>(server.socket, server.directory / "text");
    });
    server.until([&] { return connecting.wait_for(0ms) == std::future_status::ready; });
    auto sink = connecting.get();
    server.until([&] {
        text.pump();
        return sink->text_available();
    });
    sink->take_input_reset();
    sink->set_stream_focus([] { return true; });
    sink->set_edit_keys([] { return EditKeys::Standard; });
    struct MemoryClipboard : Clipboard {
        unsigned writes{};
        std::uint64_t write(const std::string&) override { return ++writes; }
        std::optional<bool> result(std::uint64_t) const override { return false; }
        std::uint64_t served() const override { return 0; }
    } clipboard;
    NativeReplacement wrapper(*sink);
    Options options;
    options.config_dir = server.directory / "config";
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.clipboard = &clipboard;
    Settings settings;
    settings.active = {"international-full", "fr-fr", "graphite"};
    save_settings(options.config_dir, settings);
    App app(options, wrapper);
    App::HostHints hints;
    hints.purpose = "password";
    app.set_context("field", hints);
    app.tick(monotonic_seconds()); // Installs Moonlight's clipboard route before the private key.
    const auto tap = [&](const std::string& action) {
        const auto view = app.view();
        for (int y = 96; y < panel_height; y += 4) {
            for (int x = 0; x < panel_width; x += 4) {
                const auto* key = app.renderer.hit_key(view, x, y);
                if (key && key->action == action) {
                    require(app.down(0, x, y, monotonic_seconds()), "private fixture key accepted");
                    app.up(0, x, y);
                    return;
                }
            }
        }
        throw std::runtime_error("missing private fixture key");
    };
    tap("Digit2"); // French AZERTY's unshifted é.
    const auto message = app.view().status;
    require(message == "Input not sent. Queued input was discarded.", "refusal is reported");
    for (int i = 0; i < 10; ++i) {
        server.pump();
        text.pump();
        app.tick(monotonic_seconds());
    }
    require(app.view().status == message && clipboard.writes == 0 && text.commits.empty(),
            "idle ticks preserve the notice with zero clipboard or compositor writes");
    std::this_thread::sleep_for(2100ms);
    app.tick(monotonic_seconds());
    require(app.view().status.empty(), "the ordinary notice timeout clears it");
    app.set_context("field", {});
    tap("Enter");
    for (int i = 0; i < 10; ++i) {
        server.pump();
        text.pump();
        app.tick(monotonic_seconds());
    }
    require(clipboard.writes == 0 && text.commits.empty(),
            "a later public-field Enter cannot retry the discarded private character");
}
void app_ordering_barrier() {
    Server server;
    TextServer text(server.directory / "text");
    double now = 10;
    auto connecting = std::async(std::launch::async, [&] {
        return std::make_unique<EiSink>(server.socket, server.directory / "text", [&] { return now; });
    });
    server.until([&] { return connecting.wait_for(0ms) == std::future_status::ready; });
    auto sink = connecting.get();
    server.until([&] {
        text.pump();
        return sink->text_available();
    });
    NativeReplacement wrapper(*sink);
    Options options;
    options.config_dir = server.directory / "config";
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    App app(options, wrapper);
    auto point = [&](const std::string& action) -> std::pair<int, int> {
        const auto view = app.view();
        for (int y = 96; y < panel_height; y += 4) {
            for (int x = 0; x < panel_width; x += 4) {
                const auto* key = app.renderer.hit_key(view, x, y);
                if (key && key->action == action) {
                    return {x, y};
                }
            }
        }
        throw std::runtime_error("missing barrier fixture key");
    };
    const auto [ax, ay] = point("KeyA");
    require(app.down(0, ax, ay, now), "App starts an asynchronous character commit");
    app.up(0, ax, ay);
    now += 2;
    app.tick(now);
    app.cancel();
    require(!wrapper.text_pending() && wrapper.output_blocked(),
            "cancellation clears retry state but keeps the transport ordering barrier");
    const auto [bx, by] = point("KeyB");
    require(!app.down(0, bx, by, now) && !app.pointer_pressed(0),
            "blocked Unicode press has no accepted capture, pressed visual or haptic");
    app.up(0, bx, by);
    require(app.view().status.starts_with("Waiting for compositor text delivery."),
            "blocked Unicode press explains the outstanding text");
    const auto [cx, cy] = point("CapsLock");
    for (int i = 0; i < 2; ++i) {
        require(app.down(0, cx, cy, now), "local lock toggle is allowed during the barrier");
        app.up(0, cx, cy);
    }
    const auto [x, y] = point("ArrowLeft");
    require(!app.down(0, x, y, now) && !app.pointer_pressed(0),
            "blocked native press has no accepted capture, pressed visual or haptic");
    app.up(0, x, y);
    require(app.view().status.starts_with("Waiting for compositor text delivery."),
            "blocked native press explains the outstanding text");
    server.pump();
    require(server.keys.empty(), "blocked native press never reaches libei");
    for (int i = 0; i < 10; ++i) {
        text.pump();
        app.tick(now);
    }
    require(!wrapper.output_blocked() && app.view().status.empty(),
            "late sync clears the barrier and waiting status");
    require(app.down(0, x, y, now), "same native press is accepted after late sync");
    app.up(0, x, y);
    server.until([&] { return server.keys.size() == 2; });
    require(server.keys == std::vector<std::pair<unsigned, bool>>{{105, true}, {105, false}},
            "unblocked native press reaches libei with balanced release");
    const auto [ex, ey] = point("Enter");
    require(app.down(0, ex, ey, now), "Enter has no rejected Unicode text to retry");
    app.up(0, ex, ey);
    server.until([&] { return server.keys.size() == 4; });
    require(server.keys[2] == std::pair<unsigned, bool>{28, true} &&
                server.keys[3] == std::pair<unsigned, bool>{28, false} &&
                text.commits == std::vector<std::string>{"a"},
            "blocked Unicode press leaves no text queued for Enter or automatic delivery");
    require(app.down(0, bx, by, now), "same Unicode press is accepted after late sync");
    app.up(0, bx, by);
    server.until([&] {
        text.pump();
        app.tick(now);
        return !wrapper.text_pending();
    });
    require(text.commits == std::vector<std::string>{"a", "b"},
            "unblocked Unicode press is delivered exactly once");
    require(app.down(0, ax, ay, now), "start another character commit");
    app.up(0, ax, ay);
    for (int i = 0; i < 10; ++i) {
        text.pump();
        sink->pump();
    }
    require(wrapper.text_pending(), "completed text still awaits App result consumption");
    require(app.down(0, x, y, now),
            "native press can consume an already completed text result without extra rejection");
    app.up(0, x, y);
    server.until([&] { return server.keys.size() == 6; });
}
#endif
void continued_backspace() {
    Server server;
    auto connecting =
        std::async(std::launch::async, [&] { return std::make_unique<EiSink>(server.socket); });
    server.until([&] { return connecting.wait_for(0ms) == std::future_status::ready; });
    auto sink = connecting.get();
    sink->take_input_reset();
    NativeReplacement wrapper(*sink);
    ShellRouter router(wrapper);
    OutputController output(router);
    output.set_enabled(true);
    output.set_swipe_target(output.focus(), false);
    // The app has already paused after the word. An EIS client only sees
    // physical transitions, so verify the wire events for each repeat.
    output.native_press(0, {KEY_BACKSPACE}, KEY_BACKSPACE, 3, key_repeat_gap, true);
    output.set_swipe_target({});
    for (const auto now : {3.05, 3.10}) {
        output.tick(now);
    }
    output.release(0);
    output.tick(4);
    server.until([&] { return server.keys.size() >= 6; });
    const std::vector<std::pair<unsigned, bool>> taps{{KEY_BACKSPACE, true}, {KEY_BACKSPACE, false},
                                                      {KEY_BACKSPACE, true}, {KEY_BACKSPACE, false},
                                                      {KEY_BACKSPACE, true}, {KEY_BACKSPACE, false}};
    require(server.keys == taps, "three separate Backspace taps without a second compositor delay");
    output.native_press(0, {KEY_BACKSPACE}, KEY_BACKSPACE, 5);
    output.tick(5.51);
    server.until([&] { return server.keys.size() >= 7; });
    require(server.keys.size() == 7 && server.keys.back().second,
            "a normal Backspace remains held for the compositor");
    output.release(0);
    server.until([&] { return server.keys.size() == 8; });
    router.set_on(true);
    require(!router.compositor_repeats(), "a hosted text sink accepts explicit repeat events");
    router.set_on(false);
    wrapper.route(true);
    require(!router.compositor_repeats(), "Steam requests keep their own repeat handling");
}
void reconnect() {
    auto server = std::make_unique<Server>();
    const auto socket = server->socket;
    const auto text_socket = server->directory / "text";
#ifdef FRAMEKEYBOARD_TEST_WAYLAND_SERVER
    auto text = std::make_unique<TextServer>(text_socket);
#endif
    double now = 10;
    auto connecting = std::async(std::launch::async, [&] {
        return std::make_unique<EiSink>(socket, text_socket, [&] { return now; });
    });
    server->until([&] { return connecting.wait_for(0ms) == std::future_status::ready; });
    auto sink = connecting.get();
#ifdef FRAMEKEYBOARD_TEST_WAYLAND_SERVER
    server->until([&] {
        text->pump();
        return sink->text_available();
    });
#endif
    sink->take_input_reset();
    sink->send(30, 1);
    server->until([&] { return server->keys.size() == 1; });
#ifdef FRAMEKEYBOARD_TEST_WAYLAND_SERVER
    text.reset();
#endif
    server.reset();
    for (int i = 0; i < 100 && sink->pump(); ++i) {
        std::this_thread::sleep_for(1ms);
    }
    require(!sink->pump() && sink->can_resume() && sink->take_input_reset() && !sink->take_input_reset(),
            "disconnect is recoverable and reports reset once");
    now += 1;
    const auto started = std::chrono::steady_clock::now();
    require(!sink->pump(), "absent socket leaves reconnect pending");
    require(std::chrono::steady_clock::now() - started < 16ms,
            "reconnect never waits for a handshake or missing compositor");
    sink->send(31, 1);
    require(!sink->take_input_reset(), "failed reconnect does not replay reset or holds");
    server = std::make_unique<Server>("input", "us", socket);
#ifdef FRAMEKEYBOARD_TEST_WAYLAND_SERVER
    text = std::make_unique<TextServer>(text_socket);
#endif
    now += 1.9;
    require(!sink->pump(), "second attempt waits for the doubled delay");
    now += .2;
    const auto negotiating = std::chrono::steady_clock::now();
    sink->pump();
    require(std::chrono::steady_clock::now() - negotiating < 16ms,
            "reconnect starts negotiation without waiting for the server");
    server->until([&] { return sink->pump(); });
    sink->send(30, 0);
    sink->send(32, 1);
    sink->send(32, 0);
    server->until([&] { return server->keys.size() == 2; });
    require(server->keys == std::vector<std::pair<unsigned, bool>>{{32, true}, {32, false}},
            "replacement server receives only fresh keys");
#ifdef FRAMEKEYBOARD_TEST_WAYLAND_SERVER
    server->until([&] {
        text->pump();
        return sink->text_available();
    });
    require(text->connections == 1, "native reconnect also recreates Unicode connection");
#endif
}
} // namespace
int main() {
    try {
        socket_routing_tests();
        continued_backspace();
        reconnect();
#ifdef FRAMEKEYBOARD_TEST_WAYLAND_SERVER
        asynchronous_text();
        desktop_entry();
        stream_paste();
        private_unicode_avoids_clipboard();
        paced_text_obeys_owner_focus();
        private_hint_stops_paced_text();
        app_ordering_barrier();
        private_refusal_notice();
#endif
        for (const auto* layout : {"us", "fr"}) {
            Server mapping("input", layout);
            auto connecting =
                std::async(std::launch::async, [&] { return std::make_unique<EiSink>(mapping.socket); });
            mapping.until([&] { return connecting.wait_for(0ms) == std::future_status::ready; });
            auto input = connecting.get();
            require(input->shortcut_code('a', 999) == (std::string(layout) == "fr" ? 16 : 30),
                    "Ctrl+A maps to actual target keymap");
            require(input->shortcut_code('c', 999) == 46, "Copy maps to target C");
            eis_device_keyboard_send_xkb_modifiers(mapping.device, 0, 0, 1u << 4, 0);
            mapping.until([&] {
                input->pump();
                return input->num_lock_state() == std::optional<bool>(true);
            });
            eis_device_keyboard_send_xkb_modifiers(mapping.device, 0, 0, 0, 0);
            mapping.until([&] {
                input->pump();
                return input->num_lock_state() == std::optional<bool>(false);
            });
        }
        Server server;
        auto connecting = std::async(
            std::launch::async, [&] { return std::make_unique<EiSink>(server.directory / "input"); });
        server.until([&] { return connecting.wait_for(0ms) == std::future_status::ready; });
        auto sink = connecting.get();
        sink->take_input_reset();
        sink->send(30, 1);
        server.until([&] { return server.keys.size() == 1; });
        eis_device_pause(server.device);
        server.until([&] { return !sink->pump(); });
        require(sink->can_resume() && sink->take_input_reset(), "pause is recoverable and clears holds");
        sink->send(31, 1);
        eis_device_resume(server.device);
        server.until([&] { return sink->pump(); });
        sink->send(30, 0); // Old key was released by EIS at pause, not replayed.
        sink->send(32, 1);
        sink->send(32, 0);
        server.until([&] { return server.keys.size() >= 3; });
        require(server.keys ==
                    std::vector<std::pair<unsigned, bool>>{{30, true}, {32, true}, {32, false}},
                "resume permits fresh keys but never paused or stale keys");
        eis_device_pause(server.device);
        eis_device_resume(server.device);
        server.pump();
        sink->send(33, 1); // Must not pass the reset barrier before the app clears its UI holds.
        require(sink->take_input_reset(), "same-batch pause/resume retains reset notification");
        require(sink->pump(), "same-batch pause/resume stays usable after reset acknowledgement");
        sink->send(34, 1);
        sink->send(34, 0);
        server.until([&] { return server.keys.size() >= 5; });
        require(server.keys[3] == std::pair<unsigned, bool>{34, true} &&
                    server.keys[4] == std::pair<unsigned, bool>{34, false},
                "output before interruption acknowledgement is suppressed");
        eis_client_disconnect(server.client);
        server.until([&] { return !sink->pump(); });
        require(sink->can_resume() && sink->take_input_reset(), "disconnect schedules reconnect");
        std::cout << "Compositor socket routing, real libei pause/resume, stale-key suppression and "
                     "disconnect passed.\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

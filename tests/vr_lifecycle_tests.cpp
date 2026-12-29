#include "framekeyboard/app.hpp"
#include "framekeyboard/focus_visibility.hpp"
#include "framekeyboard/overlay_discovery.hpp"
#include "framekeyboard/vr_lifecycle.hpp"
#include <algorithm>
#include <iostream>
#include <linux/input-event-codes.h>
#include <set>
#include <stdexcept>
#include <thread>
#include <unistd.h>

using namespace framekeyboard;
namespace {
void require(bool condition, const char* requirement) {
    if (!condition) {
        throw std::runtime_error(requirement);
    }
}

// A private receiving application, not an OS input sink. Keys/text are attributed
// to the selected receiver so releasing through the wrong route is observable.
struct Receiver : KeySink {
    int target{};
    std::map<int, std::set<int>> held;
    std::vector<std::pair<int, std::string>> text;
    std::vector<std::pair<int, int>> downs;
    bool slow_text{}, pending{}, reply{};
    bool text_available() override { return true; }
    void send(int code, int value) override {
        if (value) {
            held[target].insert(code);
            downs.emplace_back(target, code);
        } else {
            held[target].erase(code);
        }
    }
    bool commit_text(const std::string& value) override {
        if (slow_text) {
            if (!pending) {
                pending = true;
                reply = false;
                return false;
            }
            if (!reply) {
                return false;
            }
            pending = false;
        }
        text.emplace_back(target, value);
        return true;
    }
    bool text_pending() const override { return pending; }
    void cancel_text() override { pending = false; }
    bool released() const {
        return std::all_of(held.begin(), held.end(),
                           [](const auto& item) { return item.second.empty(); });
    }
};

struct TemporaryDirectory {
    fs::path path;
    TemporaryDirectory() {
        std::string name = (fs::temp_directory_path() / "framekeyboard-lifecycle-XXXXXX").string();
        require(mkdtemp(name.data()), "create isolated test configuration");
        path = name;
    }
    ~TemporaryDirectory() { fs::remove_all(path); }
};

struct Headset {
    TemporaryDirectory config;
    Receiver receiver;
    std::unique_ptr<App> app;
    std::unique_ptr<VrLifecycle> lifecycle;
    PassthroughRequests passthrough_requests;
    bool dashboard{true}, compositor{}, remote{}, fail_show{};
    std::optional<std::uint32_t> drag_owner;
    std::map<unsigned, std::uint32_t> pointers;
    int next_target{}, presentations{}, dismissals{}, retries{};
    NativeReplacement::ButtonPress button; // reported with the next status
    bool dictation_hold{};                 // a dictation editor with text, which X discards
    bool input_blocked{};
    double now{1};

    explicit Headset(bool background = true, bool replacement = true) {
        Settings settings;
        settings.replace_native_keyboard = replacement;
        save_settings(config.path, settings);
        Options options;
        options.mode = Mode::Vr;
        options.input = InputBackend::Ei;
        options.start_enabled = true;
        options.config_dir = config.path;
        options.autostart = background;
        // No real startup configuration or disk writer is part of this receiver.
        auto no_write = [](const Settings&) {};
        app = std::make_unique<App>(options, receiver, no_write, nullptr, no_write);
        app->set_interaction_active(false);
        lifecycle = std::make_unique<VrLifecycle>(
            background,
            VrLifecycleEffects{
                .stop_drag =
                    [&] {
                        drag_owner.reset();
                        app->set_dragging(false);
                    },
                .cancel_input = [&] { app->cancel(); },
                .clear_pointers = [&] { pointers.clear(); },
                .hide_overlay =
                    [&] {
                        require(receiver.released(),
                                "hiding must release input before removing the panel");
                        require(!drag_owner, "hiding must release movement ownership");
                        compositor = false;
                    },
                .route_input =
                    [&](bool to_steam) {
                        require(receiver.released(),
                                "target changes must release keys to the old receiver first");
                        require(!receiver.pending,
                                "target changes must cancel outstanding text before rerouting");
                        require(!drag_owner, "a target change must end movement before rerouting");
                        remote = to_steam;
                        receiver.target = next_target;
                    },
                .set_interaction =
                    [&](bool active) { app->set_interaction_active(active && !input_blocked); },
                .show_overlay =
                    [&](double) {
                        if (fail_show) {
                            throw std::runtime_error("injected presentation failure");
                        }
                        compositor = true;
                        ++presentations;
                    },
                .retry_bridge = [&](double) { ++retries; },
                .summon = [&] { app->summon(); },
                .dismiss_request =
                    [&] {
                        require(receiver.released() && !compositor,
                                "dismissal must leave no held keys or intercepting panel");
                        ++dismissals;
                    },
                .cancel_device =
                    [&](std::uint32_t device, bool clicked) {
                        for (auto it = pointers.begin(); it != pointers.end();) {
                            if (it->second == device) {
                                app->cancel_pointer(it->first, clicked);
                                it = pointers.erase(it);
                            } else {
                                ++it;
                            }
                        }
                    },
                .sleep_input = [&] { app->suspend_input(); },
            });
    }
    // As in the VR loop: the panel may appear with the dashboard open, or in passthrough.
    bool presentable() const { return dashboard || app->passthrough(); }
    void status(NativeReplacement::State native, bool stalled = false, bool relaunch = false,
                bool reveal = false) {
        next_target = static_cast<int>(native.request);
        app->set_native_session(native.open);
        app->set_replacement_available(native.available);
        lifecycle->begin_frame({.replacement_enabled = app->replace_native_keyboard(),
                                .native = native,
                                .routed_remote = remote,
                                .watchdog_stalled = stalled,
                                .relaunch = relaunch,
                                .reveal = reveal,
                                .dictation_hold = dictation_hold,
                                .keep_open = app->keep_open(),
                                .button = std::exchange(button, {}),
                                .now = now});
        if (lifecycle->take_button_close()) {
            // As the VR loop does: X's own path, which discards dictation.
            app->close_with_x();
            dictation_hold = false;
            require(app->take_dismissal(), "the button closes a resident panel as X does");
            lifecycle->dismiss();
        }
        app->set_field_needed(lifecycle->field_needed());
        if (passthrough_requests.take(app->replace_native_keyboard(), native, dashboard)) {
            app->set_passthrough(true);
        }
        lifecycle->dashboard_visibility(presentable());
        now += .02;
    }
    void request(unsigned id = 1, bool local = true, bool active = true) {
        status({id, true, true, active, true, local});
    }
    void display(bool placement = true) {
        lifecycle->tracking_sampled(true, now);
        lifecycle->present(placement, presentable(), compositor, now);
    }
    VrLifecycle::FrameReport report(bool backend_ready = true) const {
        return lifecycle->frame_report(backend_ready, presentable(), compositor);
    }
    std::pair<double, double> point(const std::string& action) const {
        const auto view = app->view();
        for (int y = 96; y < panel_height; y += 4) {
            for (int x = 0; x < panel_width; x += 4) {
                const auto* key = app->renderer.hit_key(view, x, y);
                if (key && key->action == action) {
                    return {x, y};
                }
            }
        }
        throw std::runtime_error("receiver fixture key missing: " + action);
    }
    bool press(unsigned pointer, const std::string& action, std::uint32_t device = 1) {
        const auto [x, y] = point(action);
        pointers[pointer] = device;
        return app->down(pointer, x, y, now);
    }
    void click(unsigned pointer, const std::string& action) {
        require(press(pointer, action), "fresh input must be accepted in the active field");
        const auto [x, y] = point(action);
        app->up(pointer, x, y);
    }
    void tick() {
        now += 2;
        app->tick(now);
    }
    void grab(std::uint32_t device) {
        drag_owner = device;
        app->set_dragging(true);
    }
    void toolbar(const std::string& id) {
        const auto view = app->view();
        const auto control = std::find_if(view.controls.begin(), view.controls.end(),
                                          [&](const Control& c) { return c.id == id; });
        require(control != view.controls.end(), "toolbar control is shown");
        const double x = control->bounds.x + control->bounds.width / 2;
        const double y = control->bounds.y + control->bounds.height / 2;
        app->down(9, x, y, now);
        app->up(9, x, y);
    }
};

// R370: SteamVR's laser mode is held for the whole stream typing session,
// whatever happens meanwhile, and only then; elsewhere it is on only while a
// passthrough ray points at a floating window.
void the_stream_sink_holds_the_laser() {
    using L = StreamLaser;
    require(L::sink(true, true, true) && !L::sink(false, true, true) && !L::sink(true, false, true) &&
                !L::sink(true, true, false),
            "the sink: passthrough, a stream's request, active");
    // Sink on: held, with or without a ray at a window.
    require(L::window_laser(true, false, true, true, false), "held while typing into a stream");
    // A drag by the handle or by grip, a resize, a bend or a swipe off the
    // panel: the ray is on the keyboard or nowhere, not at a window.
    require(L::window_laser(true, false, true, true, false), "held through a drag inside the sink");
    require(L::window_laser(true, false, true, false, false), "held while the panel is hidden");
    require(L::window_laser(true, false, true, true, true), "held while the headset is blocked");
    // The dashboard opening ends the sink (no passthrough): its own laser.
    require(!L::window_laser(L::sink(false, true, true), false, false, true, false),
            "the dashboard opening ends the hold");
    // Sink off: only while pointing at a window, with the panel shown and
    // the headset worn, as before.
    require(!L::window_laser(false, false, true, true, false), "no stream, not pointing: off");
    require(L::window_laser(false, true, true, true, false), "no stream, pointing at a window: on");
    require(!L::window_laser(false, true, true, false, false) &&
                !L::window_laser(false, true, true, true, true) &&
                !L::window_laser(false, true, false, true, false),
            "no stream: off when hidden, blocked or in the dashboard");
}
void targets_keep_their_own_keys() {
    for (const auto [old_local, new_local] :
         {std::pair{true, false}, {false, true}, {true, true}, {false, false}}) {
        Headset h;
        h.request(10, old_local);
        h.display();
        require(h.press(1, "ControlLeft"), "a held modifier must reach the original field");
        require(h.press(100, "KeyA"), "using a held modifier delivers the chord to the field");
        require(h.receiver.held[10].contains(KEY_LEFTCTRL), "original receiver owns the modifier");
        h.request(10, old_local);
        require(h.receiver.held[10].contains(KEY_LEFTCTRL), "ordinary frames must not break a hold");
        h.request(11, new_local);
        h.display();
        require(h.receiver.released(), "the successor field must inherit no held modifier");
        h.click(2, "KeyA");
        require(h.receiver.text == std::vector<std::pair<int, std::string>>{{11, "a"}},
                "only new typing reaches the successor, without the old modifier");
        // A transport change within one request is also a new input context.
        require(h.press(3, "ControlLeft"), "new target accepts a fresh hold");
        require(h.press(101, "ArrowLeft"), "fresh chord reaches the current transport");
        h.request(11, !new_local);
        require(h.receiver.released(), "changing transport must also release the previous route");
    }
}

// Steam's keyboard serving a field Full Keyboard cannot type into, such as a
// web page's, is a fallback to it: a panel Keep open holds hides and stays
// hidden until the next request, and dictation's hold waits until it closes.
void steams_keyboard_ends_the_holds() {
    Headset h(false);
    h.request(60, false);
    h.display();
    h.toolbar("keep-open");
    h.request(60, false);
    h.display();
    h.status({60, false, false, false, true, false});
    h.display();
    require(h.compositor && h.lifecycle->held_without_field(),
            "Keep open holds the panel without a field");
    const NativeReplacement::State steam{61, true, false, false, true, false, false, true};
    h.status(steam);
    h.display();
    require(!h.compositor, "Steam's keyboard serving another field hides the held panel");
    h.status({61, false, false, false, true, false});
    h.display();
    require(!h.compositor && h.app->keep_open(),
            "it stays hidden once Steam's keyboard closes, with Keep open still on");
    h.request(62, false);
    h.display();
    h.request(62, false);
    h.display();
    require(h.compositor && h.report().acknowledgement == 62, "the next request shows it again");

    h.toolbar("keep-open");
    require(!h.app->keep_open(), "Keep open off for dictation's own hold");
    h.dictation_hold = true;
    h.status({62, false, false, false, true, false});
    h.display();
    require(h.compositor, "dictation holds the panel after its field closes");
    h.status({63, true, false, false, true, false, false, true});
    h.display();
    require(!h.compositor, "Steam's keyboard hides a dictation hold while it is up");
    h.status({63, false, false, false, true, false});
    h.display();
    require(h.compositor && h.dictation_hold,
            "and dictation's panel returns, with its text, once it closes");
}

// Losing the helper during a request is a fallback too: its cleanup reopens
// Steam's keyboard for that field, though no state reports it until a helper
// runs again. Both holds give way; a restart with no request open changes nothing.
void losing_the_helper_ends_the_holds() {
    Headset h(false);
    const NativeReplacement::State lost{};
    h.request(70, false);
    h.display();
    h.toolbar("keep-open");
    h.request(70, false);
    h.display();
    require(h.compositor && h.report().acknowledgement == 70, "Keep open's panel serves a request");
    h.status(lost);
    h.display();
    require(!h.compositor, "losing the helper during a request hides the held panel");
    h.status(lost);
    h.display();
    require(!h.compositor, "it stays hidden while no helper runs");
    h.status({1, true, false, false, true, false, false, true});
    h.display();
    require(!h.compositor, "and while the next helper reports Steam's restored keyboard");
    h.status({1, false, false, false, true, false});
    h.display();
    require(!h.compositor && h.app->keep_open(),
            "it stays hidden once Steam's keyboard closes, with Keep open still on");
    h.request(2, false);
    h.display();
    h.request(2, false);
    h.display();
    require(h.compositor && h.report().acknowledgement == 2, "the next request shows it again");

    h.status({2, false, false, false, true, false});
    h.display();
    const int shown = h.presentations;
    require(h.compositor && h.lifecycle->held_without_field(), "Keep open holds the panel");
    h.status(lost);
    h.display();
    h.status({1, false, false, false, true, false});
    h.display();
    require(h.compositor && h.lifecycle->held_without_field() && h.presentations == shown,
            "a helper restart with no request open leaves the held panel as it was");

    h.toolbar("keep-open");
    require(!h.app->keep_open(), "Keep open off for dictation's own hold");
    h.dictation_hold = true;
    h.request(3, false);
    h.display();
    h.request(3, false);
    h.display();
    require(h.compositor && h.report().acknowledgement == 3, "dictation's panel serves a request");
    h.status(lost);
    h.display();
    require(!h.compositor, "losing the helper hides dictation's hold too");
    h.status({1, true, false, false, true, false, false, true});
    h.display();
    require(!h.compositor, "while Steam's restored keyboard is up");
    h.status({1, false, false, false, true, false});
    h.display();
    require(h.compositor && h.dictation_hold,
            "and dictation's panel returns, with its text, once it closes");
}

void keep_open_holds_the_panel_after_its_request() {
    Headset h(false);
    const NativeReplacement::State closed{40, false, false, false, true, false};
    h.request(40, false);
    h.display();
    h.toolbar("keep-open");
    require(h.app->keep_open(), "the toolbar turns Keep open on");
    h.request(40, false);
    h.display();
    h.status(closed);
    h.display();
    require(h.compositor && h.lifecycle->held_without_field() && !h.lifecycle->field_needed(),
            "a closed Steam field leaves the kept panel open");
    require(!h.remote, "with no request the kept panel types locally");
    h.click(1, "KeyA");
    require(h.receiver.text == std::vector<std::pair<int, std::string>>{{40, "a"}} &&
                h.receiver.released(),
            "without a request the kept panel types into the app with keyboard focus");
    h.receiver.text.clear();
    h.request(41);
    h.display();
    require(h.compositor && h.report().acknowledgement == 41 && !h.lifecycle->held_without_field(),
            "a new request from another app takes over the kept panel");
    h.click(2, "KeyA");
    require(h.receiver.text == std::vector<std::pair<int, std::string>>{{41, "a"}},
            "typing reaches the new request");
    h.status({41, false, false, false, true, true});
    h.display();
    require(h.compositor, "a local request ending keeps the panel too");

    h.app->close_panel();
    require(h.app->take_dismissal(), "X dismisses the kept panel");
    h.lifecycle->dismiss();
    h.status({41, false, false, false, true, true});
    h.display();
    require(!h.compositor && h.app->keep_open(), "X hides the kept panel and leaves Keep open on");
    h.request(42, false);
    h.display();
    h.request(42, false);
    h.display();
    require(h.compositor && h.report().acknowledgement == 42, "the next request shows it again");

    h.lifecycle->fallback();
    h.request(42, false);
    h.display();
    h.status({42, false, false, false, true, false});
    h.display();
    require(!h.compositor, "Use Steam keyboard lets go of the hold");

    h.request(43, false);
    h.display();
    h.request(43, false);
    h.display();
    h.dashboard = false;
    h.status({43, false, false, false, true, false});
    h.display();
    require(!h.compositor, "closing the dashboard still hides the kept panel");
    h.dashboard = true;
    h.status({43, false, false, false, true, false});
    h.display();
    require(h.compositor, "reopening the dashboard brings the kept panel back");

    // The native keyboard button closes the kept panel like X.
    h.button.toggle = 43;
    h.status({43, false, false, false, true, false});
    h.display();
    require(!h.compositor, "the button closes a kept panel without a field");
    h.request(44, false);
    h.display();
    h.request(44, false);
    h.display();
    h.button.toggle = 44;
    h.status({44, false, false, false, true, false});
    h.display();
    require(!h.compositor, "the button that ends the open request closes the kept panel");
    // As the bridge reports it: Steam's keyboard, shown by the press, is
    // still closing when the toggle arrives.
    h.request(60, false);
    h.display();
    h.request(60, false);
    h.display();
    h.button.toggle = 60;
    h.status({60, true, false, false, true, false});
    h.display();
    h.status({60, false, false, false, true, false});
    h.display();
    require(!h.compositor, "a toggle while Steam's keyboard still closes closes the kept panel");
    const int dismissed = h.dismissals;
    h.request(45, false);
    h.display();
    h.request(45, false);
    h.display();
    h.status({45, false, false, false, true, false});
    h.display();
    require(h.compositor, "a closed field still leaves the kept panel open");
    // As the bridge reports it: not eligible while Steam's keyboard closes,
    // then eligible, then active once our panel acknowledged it.
    h.button.summon = 46;
    h.status({46, true, false, false, true, false});
    h.display();
    require(h.compositor && h.dismissals == dismissed,
            "the kept panel waits while Steam's keyboard closes; a refused dismissal would reopen it");
    h.request(46, false, false);
    h.display();
    require(h.compositor && h.dismissals == dismissed && h.report().acknowledgement == 46,
            "the panel acknowledges the button request so the bridge accepts its dismissal");
    h.request(46, false);
    h.display();
    require(!h.compositor && h.dismissals == dismissed + 1,
            "a button summon over the kept panel closes it and ends the new request");
    h.request(46, false);
    h.display();
    require(!h.compositor, "the dismissed request stays closed");
    h.button.summon = 47;
    h.request(47, false);
    h.display();
    require(h.compositor && h.report().acknowledgement == 47,
            "the next button press opens the keyboard again");
    h.request(47, false);
    h.display();
    h.status({47, false, false, false, true, false});
    h.display();
    h.request(48, false);
    h.display();
    require(h.compositor && h.report().acknowledgement == 48,
            "a Steam field focused over the kept panel takes it over");

    // While a new request is not ours yet, nothing goes to the focused window.
    h.status({48, false, false, false, true, false});
    h.display();
    h.receiver.text.clear();
    h.status({49, true, false, false, true, false});
    h.display();
    require(h.compositor && h.lifecycle->field_needed(), "the kept panel waits for the new request");
    h.press(1, "KeyA");
    h.app->up(1, h.point("KeyA").first, h.point("KeyA").second);
    require(h.receiver.text.empty() && h.receiver.downs.empty(),
            "a request still being taken over receives nothing through the local backend");
    h.request(49, false);
    h.display();
    h.request(49, false);
    h.display();
    h.status({49, false, false, false, true, false});
    h.display();
    require(h.compositor && !h.lifecycle->field_needed(), "once it ends, the kept panel types again");

    // Dictation's own hold cannot keep the panel up past the button.
    h.dictation_hold = true;
    h.button.toggle = 49;
    h.status({49, false, false, false, true, false});
    h.display();
    h.status({49, false, false, false, true, false});
    h.display();
    require(!h.compositor && !h.dictation_hold, "the button discards a dictation hold as X does");
    h.request(50, false);
    h.display();
    h.request(50, false);
    h.display();
    h.status({50, false, false, false, true, false});
    h.display();
    h.dictation_hold = true;
    h.button.summon = 51;
    h.status({51, true, false, false, true, false});
    h.display();
    h.request(51, false, false);
    h.display();
    h.request(51, false);
    h.display();
    h.status({51, true, true, true, true, false});
    h.display();
    require(!h.compositor && !h.dictation_hold, "a button summon over a dictation hold closes it too");

    h.request(52, false);
    h.display();
    h.request(52, false);
    h.display();
    // A toggle superseded in the same reply by a newer field request is
    // stale: the field takes the kept panel over, as without the toggle.
    const int before_stale = h.dismissals;
    h.button.toggle = 52;
    h.status({53, true, false, false, true, false});
    h.display();
    h.request(53, false, false);
    h.display();
    require(h.compositor && h.dismissals == before_stale && h.report().acknowledgement == 53,
            "a stale button toggle cannot close a newer field request");
    h.request(53, false);
    h.display();
    h.status({53, false, false, false, true, false});
    h.display();
    require(h.compositor, "the kept panel stays after that field closes");

    h.toolbar("keep-open");
    h.status({53, false, false, false, true, false});
    h.display();
    require(!h.app->keep_open() && !h.compositor, "turning Keep open off closes a panel with no field");
    require(h.receiver.released(), "no key stays held");
}

void a_hidden_focused_window_is_flagged() {
    constexpr std::uint32_t kate = 0x4200007, desktop = 0x4000000, game = 0x4400001, browser = 0x4600001;
    FocusVisibility v;
    v.update({kate, {}, {263}});
    require(!v.hidden(), "the first sample learns nothing: the user may be looking elsewhere");
    v.update({desktop, {}, {263}});
    v.update({kate, {}, {265}});
    require(!v.hidden(), "a window that takes focus is the one in sight");
    v.update({kate, {}, {263}});
    require(v.hidden(), "another window shown while focus stays: typing goes out of sight");
    v.update({kate, {}, {}});
    require(v.hidden(), "no app window in sight at all");
    v.update({kate, {}, {263, 265}});
    require(!v.hidden(), "the learned window in sight again, among others");
    v.update({browser, {}, {263, 265}});
    v.update({browser, {}, {265}});
    require(!v.hidden(), "focus taken with several windows in sight stays unknown, so no warning");
    v.update({game, false, {265}});
    require(v.hidden(), "a Steam game's own overlay decides for it");
    v.update({game, true, {}});
    require(!v.hidden(), "a visible game is in sight");
    v.update({0, {}, {}});
    require(!v.hidden(), "unknown focus is never flagged");

    // A pinned window stays in sight beside the one clicked: the laser tells
    // which overlay took focus, so leaving the dashboard flags the browser.
    constexpr std::uint32_t pinned = 0x4200009;
    FocusVisibility w;
    w.update({pinned, {}, {263, 270}});
    w.update({browser, {}, {263, 270}, 270});
    require(!w.hidden(), "the clicked browser is in sight");
    w.update({browser, {}, {263}});
    require(w.hidden(), "the dashboard closed: only the pinned window is in sight");
    w.update({pinned, {}, {263, 270}, 999});
    w.update({browser, {}, {263, 270}, 999});
    require(!w.hidden(), "a laser on no visible window overlay teaches nothing new");

    // Gamescope names a window's overlay after its title: that link needs no
    // click, as when SteamOS's Desktop takes focus as it opens.
    constexpr std::uint32_t nested = 0x4800000;
    FocusVisibility n;
    n.update({nested, {}, {263, 286}, {}, 286});
    require(!n.hidden(), "the Desktop's own overlay is in sight");
    n.update({nested, {}, {263}, {}, 286});
    require(n.hidden(),
            "the dashboard closed: the Desktop is out of sight, the pinned window is not it");

    // Windows come and go: links stay bounded on either path, and the
    // focused window keeps its own even with the lowest X window id.
    FocusVisibility many;
    for (std::uint32_t i = 0; i < 100; ++i) {
        many.update({0x5000000 - i, {}, {263, 300 + i}, {}, 300 + i});
    }
    require(many.links() == 16, "named links are bounded like learned ones");
    many.update({0x5000000 - 99, {}, {263}});
    require(many.hidden(), "the focused window kept its link");

    // Focus read for the first time, or again after a reconnect or a hidden
    // spell, is not a click: it teaches nothing and keeps what was learned.
    constexpr std::uint32_t editor = 100;
    FocusVisibility u;
    u.update({0, {}, {263}});
    u.update({editor, {}, {263}});
    u.update({editor, {}, {265}});
    require(!u.hidden(), "a first known focus learns nothing from an unrelated window");
    u.update({editor, {}, {263}});
    require(!u.hidden(), "nor warns when that unrelated window is shown");
    u.update({desktop, {}, {263}});
    u.update({editor, {}, {265}});
    u.update({0, {}, {265}});
    u.update({editor, {}, {263}});
    require(u.hidden(), "a reconnect keeps the learned window");
    u.pause();
    u.update({desktop, {}, {265}});
    u.update({desktop, {}, {263}});
    require(!u.hidden(), "focus first seen after a hidden spell learns nothing");
    u.update({editor, {}, {265}});
    require(!u.hidden(), "the learned window in sight");

    // Two windows of one editor can carry the same title, such as two empty
    // documents, and Gamescope names their overlays alike. The dashboard
    // shows one at a time; the other's overlay is hidden behind it.
    constexpr std::uint32_t first = 0x4400007, second = 0x4600007;
    for (const bool seen : {true, false}) {
        FocusVisibility t;
        t.update({first, {}, {1}, {}, 1, "Notes — Editor", 1, .5});
        if (seen) {
            // Clicks between them: each title is known with its window.
            t.update({second, {}, {2}, {}, {}, "Untitled — Editor", 2, 1.5});
            t.update({first, {}, {1}, {}, {}, "Notes — Editor", 3, 2.5});
        }
        require(!t.hidden(), "the clicked window is in sight");
        // The first window's text is deleted: its title becomes the second's.
        // Names read before Gamescope renamed its overlay list that title for
        // the second window's overlay alone: just before, or, with a slow
        // rename, after the wait.
        t.update({first, {}, {1}, {}, 2, "Untitled — Editor", 4, seen ? 4.5 : 3.5});
        require(!t.hidden(), seen ? "a title another window has names neither window's overlay"
                                  : "a name read before the overlay was renamed teaches nothing");
        // Renamed, both overlays have the title: the name matches none.
        t.update({first, {}, {1}, {}, {}, "Untitled — Editor", 4.6, 4.5});
        require(!t.hidden(), "the window keeps the link it had");
        t.update({first, {}, {1}, {}, 1, "Notes again — Editor", 6, 5.5});
        t.update({first, {}, {1}, {}, 1, "Notes again — Editor", 7, 6.5});
        require(!t.hidden(), "a title of its own, once its overlay has it, names it again");
    }
    // While the panel is hidden, the first window closes and a new one opens
    // with focus and the same title: the closed window's title names nothing.
    FocusVisibility c;
    c.update({first, {}, {1}, {}, 1, "Untitled — Editor", 1, .5});
    c.pause();
    c.windows({second});
    c.update({second, {}, {1, 2}, {}, 2, "Untitled — Editor", 5, 4.5});
    c.update({second, {}, {1}, {}, {}, "Untitled — Editor", 6, 5.5});
    require(c.hidden(), "a new window takes a closed window's title as its own");

    Headset h(false);
    h.request(70, false);
    h.display();
    h.app->set_hidden_focus(true);
    const auto keep = [&] {
        const auto view = h.app->view();
        return *std::find_if(view.controls.begin(), view.controls.end(),
                             [](const Control& c) { return c.id == "keep-open"; });
    };
    require(!keep().warning, "with Keep open off the icon stays normal");
    h.toolbar("keep-open");
    require(keep().warning, "Keep open's icon turns amber while typing goes to a hidden window");
    h.app->set_hidden_window("New Tab - Brave");
    require(h.app->view().focus_tooltip == "New Tab - Brave",
            "a tooltip above it names the hidden window");
    h.app->set_hidden_window("");
    require(h.app->view().focus_tooltip == "A window out of sight", "even when its title is unknown");
    h.app->set_hidden_window("i");
    h.app->paint(h.now); // A one-letter title still fits the card's corners and pointer.
    require(h.app->view().focus_tooltip == "i", "a title of one narrow letter is shown");
    h.app->set_hidden_focus(false);
    require(!keep().warning, "and normal again once it is in sight");
    require(h.app->view().focus_tooltip.empty(), "the tooltip goes with the cue");
    Headset off(false);
    Settings quiet;
    quiet.replace_native_keyboard = quiet.keep_open = true;
    quiet.focus_tooltip = false;
    save_settings(off.config.path, quiet);
    off.app->reload();
    // Reload waits for a save still in progress; a slower machine can be there.
    for (int i = 0; i < 400 && !off.app->keep_open(); ++i) {
        off.app->tick(monotonic_seconds());
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    off.request(71, false);
    off.display();
    off.app->set_hidden_focus(true);
    off.app->set_hidden_window("New Tab - Brave");
    require(off.app->keep_open() && off.app->view().focus_tooltip.empty(),
            "Hidden window tooltip off keeps only the amber cue");
}

void the_dashboard_with_the_keys_types_nothing() {
    constexpr std::uint32_t kate = 0x4400007, brave = 0x4600001;
    DashboardFocus d;
    constexpr auto page = DashboardFocus::Keys::page, app = DashboardFocus::Keys::app;
    d.update(true, app, kate, 1, 1);
    require(!d.focused(), "an app with Gamescope's keys is typed into");
    d.update(true, page, kate, 2, 2);
    require(d.focused(), "a click on the dashboard gives a Steam window the keys");
    d.update(true, app, kate, 3, 3);
    require(d.focused(), "using our keyboard moves the keys on to the app: not the user's choice");
    d.click(4);
    d.update(true, page, kate, 4.1, 4.1);
    d.update(true, app, kate, 4.5, 4.5);
    require(d.focused(), "a click elsewhere in the dashboard keeps it; the fallback after it too");
    d.click(5);
    d.update(true, app, kate, 5.1, 5.1);
    require(d.focused(), "a click waits for Gamescope to move the keys");
    d.update(true, app, kate, 5.1 + DashboardFocus::settle, 5.1 + DashboardFocus::settle);
    require(!d.focused(), "a click that leaves an app with the keys chose that app");
    d.click(6);
    d.update(true, app, kate, 7, 7);
    require(!d.focused(), "a click without the dashboard changes nothing");
    d.update(true, page, kate, 8, 8);
    d.update(true, app, brave, 8.5, 8.5);
    require(!d.focused(), "another app taking focus, such as one just launched, has the keys");
    d.update(true, page, brave, 9, 9);
    d.update(false, page, brave, 10, 10);
    require(!d.focused(), "a closed dashboard has no keys");

    // A local app's field stays open while the dashboard is chosen: its keys
    // would reach that hidden app.
    Headset h(false);
    h.request(80);
    h.display();
    h.app->set_dashboard_focus(true);
    h.press(1, "KeyA");
    h.app->up(1, h.point("KeyA").first, h.point("KeyA").second);
    require(h.receiver.text.empty() && h.receiver.downs.empty(),
            "nothing reaches the app while the dashboard has the keys");
    require(h.app->view().focus_shake_since == h.now && h.app->view().status.empty(),
            "the Focus mode icon shakes instead of a message");
    h.app->set_dashboard_focus(false);
    h.click(2, "KeyA");
    require(h.receiver.text == std::vector<std::pair<int, std::string>>{{80, "a"}},
            "typing reaches the app again once it has the keys");

    // Without replacement there is no Focus mode button to shake: the status
    // says what to do, and the click it asks for clears it again.
    Headset plain(false, false);
    plain.status({});
    plain.display();
    plain.app->set_dashboard_focus(true);
    plain.press(1, "KeyA");
    plain.app->up(1, plain.point("KeyA").first, plain.point("KeyA").second);
    require(plain.receiver.text.empty() && plain.receiver.downs.empty(),
            "nothing reaches the app without replacement either");
    require(plain.app->view().status == "Click the window you want to type into first.",
            "without the Focus mode button the refusal explains itself");
    plain.app->set_dashboard_focus(false);
    require(plain.app->view().status.empty(), "the hint ends once the window has the keys");
    plain.click(2, "KeyA");
    require(plain.receiver.text == std::vector<std::pair<int, std::string>>{{0, "a"}},
            "and typing reaches it");
}

void stale_focus_samples_cannot_erase_app_clicks() {
    constexpr std::uint32_t kate = 0x4400007, brave = 0x4600001;
    DashboardFocus d;
    constexpr auto page = DashboardFocus::Keys::page, app = DashboardFocus::Keys::app;
    d.update(true, page, kate, 10, 10);
    d.click(10.05);
    // This query started before the click, even if its reply arrives later.
    d.update(true, page, kate, 10.1, 10);
    d.update(true, page, kate, 10.2, 10);
    require(d.focused(), "the app click still waits for focus to settle");
    d.update(true, app, kate, 10.4, 10.3);
    require(!d.focused(), "a pre-click dashboard sample cannot erase the later app click");

    d.update(true, page, kate, 20, 20);
    d.click(20.05);
    d.update(true, page, kate, 20.2, 20.1);
    d.update(true, app, kate, 20.5, 20.4);
    require(d.focused(), "fresh dashboard evidence cancels a click before app fallback");

    d.click(21);
    d.update(true, app, kate, 21.5, 20.9);
    require(d.focused(), "a pre-click app sample cannot authorize typing after a stall");
    d.update(true, app, 0, 21.6, 0);
    require(d.focused(), "an invalidated probe sample cannot clear the dashboard block");
    d.update(true, app, 0, 21.7, 21.7);
    require(d.focused(), "an unknown app is not a newly selected app or a settled click");
    d.update(true, app, kate, 21.8, 21.8);
    require(!d.focused(), "fresh known app focus completes the deliberate click");

    d.update(true, page, kate, 30, 30);
    d.click(30.05);
    d.suspend();
    d.update(true, app, kate, 31, 31);
    require(d.focused(), "sleep discards old click intent while retaining dashboard protection");
    d.click(31.1);
    d.update(true, app, kate, 31.2, 31.2);
    require(d.focused(), "the new wake click still observes the settling period");
    d.update(true, app, kate, 31.5, 31.4);
    require(!d.focused(), "a new deliberate click into the same app recovers after wake");

    d.update(true, page, kate, 40, 40);
    d.update(true, app, 0, 41, 41);
    d.update(true, app, kate, 42, 42);
    require(d.focused(), "unknown app IDs cannot turn fallback into an app selection");
    d.update(true, app, brave, 43, 43);
    require(!d.focused(), "a known different app can still take focus without a sampled click");
}

void window_clicks_outlast_the_steam_page() {
    constexpr std::uint32_t kate = 0x4400007;
    DashboardFocus d;
    constexpr auto page = DashboardFocus::Keys::page, app = DashboardFocus::Keys::app;
    constexpr auto window = DashboardFocus::Target::window;
    // The pull is seen as the trigger starts to rise, before SteamVR clicks
    // the window and Gamescope moves the keys: Steam's page until then.
    d.update(true, page, kate, 10, 10);
    d.click(10.05, window);
    require(d.wants_visibility(), "a window click asks whether the app shows");
    d.update(true, page, kate, 10.15, 10.1);
    require(d.focused() && d.click_pending(), "Steam's page before the keys move keeps a window click");
    d.update(true, app, kate, 10.4, 10.3, true);
    require(!d.focused(), "the window click into the app that had focus chose it");

    // The same samples after a pull anywhere else stay blocked.
    d.update(true, page, kate, 20, 20);
    d.click(20.05);
    d.update(true, page, kate, 20.15, 20.1);
    d.update(true, app, kate, 20.4, 20.3);
    require(d.focused(), "Steam's page after a pull on the dashboard cancels it");

    d.update(true, page, kate, 30, 30);
    d.click(30.05, window);
    for (int step = 1; step < 10; ++step) {
        d.update(true, page, kate, 30 + step * .1 + .01, 30 + step * .1);
    }
    d.update(true, app, kate, 31.1, 31, true);
    require(!d.focused(), "a slow squeeze on the window still chooses it");

    d.update(true, page, kate, 40, 40);
    d.click(40.05, window);
    d.update(true, page, kate, 41.2, 41.1);
    require(!d.click_pending(), "a window click that never moved the keys expires");
    d.update(true, app, kate, 41.5, 41.4, true);
    require(d.focused(), "the fallback after an expired window click stays blocked");

    d.click(50.05, window);
    d.update(true, app, kate, 50.15, 50.1, true);
    require(d.focused(), "a window click still waits for Gamescope to move the keys");
    d.update(true, app, kate, 50.4, 50.35, true);
    require(!d.focused(), "and then chose the app");

    // A light pull on a window W floating in sight clicks nothing. Once the
    // laser is on our keyboard, the keys fall back to Kate, hidden behind
    // Steam's page.
    d.update(true, page, kate, 60, 60);
    d.click(60.05, window);
    d.update(true, page, kate, 60.15, 60.1);
    d.update(true, app, kate, 60.5, 60.45, false);
    d.update(true, app, kate, 60.9, 60.85, false);
    require(d.focused() && d.click_pending(), "a hidden app is not chosen by a pull on another window");
    d.update(true, app, kate, 61.5, 61.45, false);
    require(!d.click_pending(), "a window click that chose nothing expires");
    d.update(true, app, kate, 61.6, 61.55, true);
    require(d.focused(), "and later sights of the app need a click of their own");

    // Whether the app is in sight, from what the VR loop reads.
    DashboardFocus s;
    s.click(1, window);
    require(!s.shown({.named = false, .titled = true, .pulled_shows = true, .pulled_named = true}),
            "the overlay named after the app decides: hidden");
    require(s.shown({.named = true, .titled = true}), "or in sight");
    require(s.shown({.titled = true, .pulled_shows = true, .pulled_named = true}),
            "with several overlays of that title, the window pulled on is one of them");
    require(!s.shown({.titled = true, .new_window = true, .pulled_shows = true}),
            "another window pulled on is not the app, nor is a window just shown");
    require(!s.shown({.titled = true, .pulled_named = true}), "the window pulled on, now hidden");
    require(s.shown({.pulled_shows = true}),
            "a title no overlay name can tell: the window pulled on, in sight, counts");
    s.click(2, DashboardFocus::Target::bar);
    require(s.shown({.titled = true, .new_window = true}) &&
                !s.shown({.titled = true, .pulled_shows = true, .pulled_named = true}),
            "a bar click: a window shown since the pull");
}

void bar_clicks_choose_only_a_shown_app() {
    constexpr std::uint32_t kate = 0x4400007, brave = 0x4600001;
    constexpr auto page = DashboardFocus::Keys::page, steam = DashboardFocus::Keys::steam,
                   app = DashboardFocus::Keys::app;
    constexpr auto bar = DashboardFocus::Target::bar;
    DashboardFocus d;
    // Kate's icon on the dashboard's bar, as seen on the headset: Steam's page
    // until SteamVR clicks, the bar, then Kate once the dashboard shows it.
    d.update(true, page, kate, 10, 10);
    d.click(10.05, bar);
    require(d.wants_visibility(), "a bar click asks whether the app shows");
    d.update(true, page, kate, 10.1, 10.08);
    require(d.focused() && d.click_pending(), "Steam's page before the bar takes the keys is left over");
    d.update(true, steam, kate, 10.2, 10.15);
    d.update(true, app, kate, 10.3, 10.25, true);
    require(!d.focused(), "the app a bar click showed has the keys, however soon the laser is back");

    // Steam's icon: the bar, then Steam's page.
    d.update(true, page, kate, 20, 20);
    d.click(20.05, bar);
    d.update(true, page, kate, 20.1, 20.08);
    d.update(true, steam, kate, 20.2, 20.15);
    d.update(true, page, kate, 20.3, 20.25);
    require(d.focused() && !d.click_pending(), "Steam's page after the bar ends the click");
    d.update(true, app, kate, 20.6, 20.55, false);
    require(d.focused(), "the fallback after Steam's icon stays blocked");

    // The bar's keyboard button, then our keyboard: the keys fall back to an
    // app hidden behind Steam's page.
    d.click(30.05, bar);
    d.update(true, steam, kate, 30.15, 30.1);
    d.update(true, app, kate, 30.3, 30.25, false);
    d.update(true, app, kate, 30.6, 30.55, false);
    require(d.focused() && d.click_pending(), "a hidden app is not chosen");
    d.update(true, app, kate, 32.2, 32.1, false);
    require(!d.click_pending(), "a bar click that showed no app expires");
    d.update(true, app, kate, 32.4, 32.3, true);
    require(d.focused(), "and later sights of the app need a click of their own");

    d.click(40.05, bar);
    d.update(true, steam, kate, 40.15, 40.1);
    d.update(true, app, kate, 40.3, 40.25);
    require(d.focused(), "a bar click with no word of a shown app chooses nothing");

    // The bar having the keys is no choice, nor is another app's focus behind it.
    d.update(true, page, kate, 50, 50);
    d.click(50.05);
    d.update(true, steam, kate, 50.5, 50.4);
    require(d.focused(), "the bar with the keys chose nothing");
    d.update(true, steam, brave, 51, 51);
    d.update(true, app, brave, 51.2, 51.2);
    require(!d.focused(), "another app that took focus while the bar had the keys");

    // Steam's icon then Kate's, both pulls seen even while typing was allowed.
    DashboardFocus e;
    e.update(true, app, kate, 1, 1);
    e.click(1.05, bar);
    e.update(true, steam, kate, 1.15, 1.1);
    e.update(true, page, kate, 1.3, 1.25);
    require(e.focused() && !e.click_pending(), "Steam's icon blocks typing");
    e.click(1.35, bar);
    e.update(true, page, kate, 1.45, 1.4);
    e.update(true, steam, kate, 1.55, 1.5);
    e.update(true, app, kate, 1.7, 1.65, true);
    require(!e.focused(), "Kate's icon right after Steam's chooses Kate");
}

void the_other_hands_twitch_keeps_a_click() {
    constexpr std::uint32_t kate = 0x4400007;
    constexpr auto page = DashboardFocus::Keys::page, steam = DashboardFocus::Keys::steam,
                   app = DashboardFocus::Keys::app;
    using Target = DashboardFocus::Target;
    constexpr unsigned left = 0, right = 1;
    DashboardFocus d;
    // Kate's icon with the right hand, then the left trigger twitches 1° with
    // its laser on nothing known: Kate is chosen as after a lone pull.
    d.update(true, page, kate, 10, 10);
    d.click(10.05, Target::bar, right);
    d.click(10.1, Target::other, left);
    d.update(true, page, kate, 10.15, 10.12);
    d.update(true, steam, kate, 10.25, 10.2);
    d.update(true, app, kate, 10.35, 10.3, true);
    require(!d.focused(), "the other hand's twitch after Kate's icon still lets Kate be chosen");
    // A click into Kate's window, then the left laser on Steam's page.
    d.update(true, page, kate, 20, 20);
    d.click(20.05, Target::window, right);
    require(!d.click(20.1, Target::page, left),
            "a pull that can choose nothing leaves the click waiting");
    d.update(true, page, kate, 20.15, 20.12);
    d.update(true, app, kate, 20.4, 20.35, true);
    require(!d.focused(), "the window click into Kate still chooses it");

    // The same hand pulling again replaces its click, as before.
    d.update(true, page, kate, 30, 30);
    d.click(30.05, Target::bar, right);
    require(d.click(30.1, Target::other, right), "the same hand's next pull replaces its click");
    d.update(true, page, kate, 30.2, 30.15);
    d.update(true, app, kate, 30.5, 30.45, true);
    require(d.focused(), "and Steam's page after it ends it");
    d.click(31.05, Target::bar, right);
    require(d.click(31.1, Target::window, left), "the other hand's pull on a window replaces it");
    d.click(40.05, Target::bar, right);
    require(d.click(42.1, Target::other, left), "and any pull replaces an expired click");

    // The other hand's pull, placed by its own ray: the nearest overlay it meets.
    require(DashboardFocus::nearest({}, {}, {}) == Target::other, "a ray that meets nothing");
    require(DashboardFocus::nearest(2.0, {}, 1.5) == Target::page, "Steam's page in front of a window");
    require(DashboardFocus::nearest(1.2, 1.4, 1.5) == Target::window, "a window floating in front");
    require(DashboardFocus::nearest({}, 1.4, 1.5) == Target::bar, "the bar in front of Steam's page");
}

void overlay_discovery_spreads_its_lookups() {
    // Gamescope's window overlays: two low ones, and 9000, above the first
    // round's range and the range above the highest.
    std::set<std::uint32_t> overlays{3, 300, 9000};
    std::size_t lookups = 0;
    const auto find = [&](std::uint32_t number) -> OverlayDiscovery::Handle {
        ++lookups;
        return overlays.contains(number) ? number + 1000 : 0;
    };
    OverlayDiscovery d;
    double now = 10;
    // Runs a round frame by frame at 90 Hz; the most lookups in one frame.
    const auto round = [&] {
        std::size_t most = 0, frames = 0;
        for (bool done = false; !done; now += 1. / 90) {
            lookups = 0;
            done = d.advance(now, find);
            const auto first = lookups;
            require(!d.advance(now, find) && lookups == first,
                    "a second caller in a frame looks up nothing");
            most = std::max(most, first);
            require(++frames < 200, "a round ends");
        }
        return std::pair{most, frames};
    };
    require(!d.ready(), "nothing is found before a round");
    const auto [most, frames] = round();
    // A lookup costs about a microsecond: no frame spends more than about 1 ms.
    require(most <= 1000, "no frame looks up more than about 1 ms's worth");
    require(frames == 20, "the first round's 10k lookups are spread over frames");
    require(d.ready() &&
                d.known() == std::map<std::uint32_t, OverlayDiscovery::Handle>{{3, 1003}, {300, 1300}},
            "the first round finds the low windows");
    lookups = 0;
    d.advance(now, find);
    require(lookups == 0, "between rounds a frame looks up nothing");
    // A window closes and a new one opens above the highest.
    overlays.erase(3);
    overlays.insert(301);
    now = 11;
    const auto [next_most, next_frames] = round();
    require(next_most <= 1000 && next_frames == 5,
            "each round a second rechecks the known, the range above them and a sweep");
    require(d.known() == std::map<std::uint32_t, OverlayDiscovery::Handle>{{300, 1300}, {301, 1301}},
            "it forgets the closed window and finds the new one");
    for (int second = 12; !d.known().contains(9000); ++second) {
        now = second;
        round();
        require(second < 20, "the slow sweep finds an older window");
    }
}

void late_work_cannot_cross_targets() {
    Headset h;
    h.request(20);
    h.display();
    h.receiver.slow_text = true;
    h.click(1, "KeyA");
    h.click(2, "Backspace");
    h.click(3, "KeyB");
    require(h.receiver.pending && h.receiver.downs.empty(),
            "fixture has text with editing queued behind it");
    h.request(21);
    h.display();
    h.receiver.reply = true; // A reply arriving after cancellation belongs to the old field.
    h.tick();
    require(h.receiver.downs.empty() && h.receiver.text.empty(),
            "late completion must not replay the old edit or text into another field");
    h.receiver.slow_text = false;
    h.click(4, "KeyC");
    require(h.receiver.text == std::vector<std::pair<int, std::string>>{{21, "c"}},
            "the successor remains usable for fresh input");
}

// Moving the panel, switching between the dashboard laser and the passthrough
// pointer, opening Settings or recentering keeps the target. Text already accepted for it,
// such as a Type as I speak phrase still being typed, must still arrive.
void same_target_changes_keep_accepted_text() {
    Headset h;
    h.request(30);
    h.display();
    h.receiver.slow_text = true;
    h.click(1, "KeyA");
    h.click(2, "Backspace");
    h.click(3, "KeyB");
    require(h.receiver.pending && h.receiver.downs.empty(),
            "fixture has text in flight with editing queued behind it");
    h.app->set_dragging(true);
    h.app->set_dragging(false);
    h.app->release_input(false); // the VR loop's dashboard/passthrough pointer switch
    h.app->show_settings();
    h.app->summon(); // a relaunch to recenter, which also leaves Settings
    h.receiver.slow_text = false;
    h.tick();
    h.tick();
    require(h.receiver.text == std::vector<std::pair<int, std::string>>{{30, "a"}, {30, "b"}} &&
                h.receiver.downs == std::vector<std::pair<int, int>>{{30, KEY_BACKSPACE}},
            "accepted text and keys still reach the same target in order");
    require(h.receiver.released(), "nothing stays held after the changes");
}

void a_closed_dashboard_delivers_nothing() {
    Headset h;
    h.request();
    h.display();
    require(h.press(1, "Backspace"), "fixture starts with a repeatable held key");
    h.dashboard = false;
    h.lifecycle->dashboard_visibility(false);
    const auto delivered = h.receiver.downs;
    h.tick();
    require(!h.press(2, "KeyA") && h.receiver.released() && h.receiver.downs == delivered,
            "dashboard closing releases holds and blocks queued pointer input and repeats");
    require(h.report().acknowledgement == 0 && !h.compositor,
            "a hidden dashboard cannot claim successful presentation");
    h.dashboard = true;
    h.request();
    h.display();
    h.click(3, "KeyB");
    require(h.receiver.text == std::vector<std::pair<int, std::string>>{{1, "b"}},
            "dashboard reopening accepts fresh input without replay");
    h.receiver.slow_text = true;
    h.click(4, "KeyA");
    h.click(5, "Backspace");
    h.dashboard = false;
    h.lifecycle->dashboard_visibility(false);
    h.receiver.reply = true;
    h.tick();
    require(h.receiver.downs == delivered && h.receiver.text.size() == 1,
            "late text cannot deliver a queued edit after dashboard closure");
}

void a_pinned_window_request_opens_passthrough() {
    Headset h;
    h.dashboard = false;
    h.request(30);
    h.display();
    require(h.app->passthrough() && h.compositor && h.report().acknowledgement == 30,
            "a local request with the dashboard closed turns passthrough on and is acknowledged");
    h.click(1, "KeyA");
    require(h.receiver.text == std::vector<std::pair<int, std::string>>{{30, "a"}},
            "typing reaches the window that asked for the keyboard");
    h.app->set_passthrough(false);
    h.request(30);
    h.display();
    require(!h.app->passthrough() && !h.compositor,
            "turning passthrough off during the same request is respected");
    require(PassthroughRequests::ends_request(true, {30, true, true, true, true, true}),
            "turning passthrough off outside the dashboard ends the open request");
    h.app->close_panel();
    if (h.app->take_dismissal()) {
        h.lifecycle->dismiss();
    }
    require(h.dismissals == 1, "the hidden request is dismissed, not left open for Steam to toggle");
    h.request(34);
    h.display();
    require(h.app->passthrough() && h.compositor && h.report().acknowledgement == 34,
            "the next button press opens the keyboard at once");
    h.app->set_passthrough(false);
    h.app->close_panel();
    h.app->take_dismissal();
    h.lifecycle->dismiss();
    require(!PassthroughRequests::ends_request(true, {34, false, false, false, true, true}),
            "with no open request there is nothing to end");
    h.request(31, false);
    require(!h.app->passthrough(), "a Steam request never turns passthrough on");
    {
        // A game streamed with Steam Link is in a pinned window's position: its request can arrive
        // with the dashboard closed, where the panel only appears in passthrough.
        PassthroughRequests requests;
        NativeReplacement::State stream{40, true, true, true, true, false};
        stream.stream = true;
        require(requests.take(true, stream, false),
                "a streamed game's request outside the dashboard opens passthrough");
        require(!requests.take(true, stream, false), "only once for the same request");
        const NativeReplacement::State field{41, true, true, true, true, false};
        require(!requests.take(true, field, false), "a Steam field's request still does not");
    }
    // A request opened in the dashboard stays the dashboard's when it closes.
    h.dashboard = true;
    h.request(35);
    h.display();
    h.dashboard = false;
    h.request(35);
    h.display();
    require(!h.app->passthrough(), "closing the dashboard over its own request keeps passthrough off");
    h.dashboard = true;
    h.request(32);
    require(!h.app->passthrough(), "a request with the dashboard open never turns passthrough on");
    // After Steam's UI reloads, the bridge numbers requests from 1 again.
    Headset reloaded;
    reloaded.dashboard = false;
    reloaded.request(1);
    reloaded.app->set_passthrough(false);
    reloaded.status({1, false, false, false, true, true});
    reloaded.request(1);
    require(reloaded.app->passthrough(),
            "a reused request number after a close turns passthrough on again");
    Headset manual(false, false);
    manual.dashboard = false;
    manual.request(33);
    require(!manual.app->passthrough(), "without replacement no request turns passthrough on");
}

void closing_and_native_fallback_have_different_meanings() {
    for (bool use_native : {false, true}) {
        Headset h;
        h.request(30);
        h.display();
        h.receiver.slow_text = true;
        h.click(1, "KeyA");
        h.click(2, "Backspace");
        h.click(3, "KeyB");
        require(h.receiver.pending && h.receiver.downs.empty(),
                "dismissal and native handoff begin with text and edits still queued");
        h.lifecycle->request_recenter();
        if (use_native) {
            h.lifecycle->fallback();
        } else {
            h.app->close_panel();
            require(h.app->take_dismissal(), "replacement X is a resident dismissal");
            h.lifecycle->dismiss();
        }
        require(!h.app->quitting() && !h.compositor && !h.press(1, "KeyA"),
                "closing or fallback leaves the resident process alive without typing");
        require(h.dismissals == (use_native ? 0 : 1) && h.report().fallback == use_native,
                "native fallback preserves the native request; X dismisses it");
        h.receiver.reply = true;
        h.tick();
        require(h.receiver.text.empty() && h.receiver.downs.empty(),
                "late completion after dismissal or native handoff must discard queued input");
        h.receiver.slow_text = false;
        h.request(30);
        h.display();
        require(!h.compositor && h.report().acknowledgement == 0,
                "late status cannot reopen or acknowledge a finished request");
        h.request(31);
        h.display();
        h.click(2, "KeyA");
        require(h.report().acknowledgement == 31 &&
                    h.receiver.text == std::vector<std::pair<int, std::string>>{{31, "a"}},
                "a new request restores presentation and typing without relaunch");
    }
}

void success_requires_real_presentation_and_takeover() {
    Headset h;
    h.request(40, true, false);
    require(h.report().acknowledgement == 0, "a request alone is not a presented keyboard");
    h.display(false);
    require(h.report().acknowledgement == 0, "missing placement cannot acknowledge a request");
    h.display();
    require(h.report().acknowledgement == 40 && !h.press(1, "KeyA"),
            "presentation can acknowledge readiness but typing waits for takeover");
    require(h.report(false).acknowledgement == 0,
            "an unavailable backend cannot acknowledge input readiness");
    h.compositor = false;
    require(h.report().acknowledgement == 0,
            "a cached visible flag cannot replace compositor visibility");
    h.display();
    h.request(40);
    h.click(2, "KeyA");
    require(h.receiver.text.size() == 1, "typing works once takeover is acknowledged");
    h.lifecycle->tracking_sampled(false, h.now);
    require(!h.compositor && !h.report().ready && h.report().acknowledgement == 0,
            "lost tracking hides the panel and withdraws readiness");
}

void pending_shows_survive_runtime_obstacles() {
    Headset h(false, false);
    h.status({});
    h.display();
    const auto shown = h.presentations;
    h.lifecycle->request_recenter();
    h.dashboard = false;
    h.lifecycle->present(true, false, true, h.now);
    require(h.presentations == shown, "a pending show cannot open outside the dashboard");
    h.dashboard = true;
    h.lifecycle->tracking_sampled(false, h.now);
    h.lifecycle->present(true, true, false, h.now);
    require(h.presentations == shown, "missing tracking must defer presentation");
    h.lifecycle->tracking_sampled(true, h.now);
    h.fail_show = true;
    try {
        h.lifecycle->present(true, true, false, h.now);
        throw std::logic_error("fixture failed to reject presentation");
    } catch (const std::runtime_error&) {
    }
    require(!h.lifecycle->visible(), "failed presentation must not advertise a visible panel");
    h.fail_show = false;
    h.lifecycle->present(true, true, false, h.now);
    require(h.presentations == shown + 1, "a failed show remains retryable when the runtime recovers");
    h.lifecycle->request_recenter();
    h.lifecycle->present(true, true, true, h.now);
    require(h.presentations == shown + 2, "explicit recenter refreshes an already visible panel");
    h.lifecycle->present(true, true, true, h.now);
    require(h.presentations == shown + 2, "ordinary frames do not resubmit an unchanged panel");
    h.lifecycle->request_recenter();
    h.fail_show = true;
    try {
        h.lifecycle->present(true, true, true, h.now);
        throw std::logic_error("fixture failed to reject recenter presentation");
    } catch (const std::runtime_error&) {
    }
    h.fail_show = false;
    h.lifecycle->present(true, true, true, h.now);
    require(h.presentations == shown + 3,
            "failed recenter presentation retries without requiring another user action");
}

void sleep_recovery_does_not_resurrect_old_input() {
    Headset h;
    h.status({1, false, false, false, true});
    h.display();
    require(h.presentations == 0, "background startup stays hidden until requested");
    h.request(50);
    h.display();
    require(h.press(1, "Backspace"), "fixture holds input before tracking loss");
    h.lifecycle->tracking_sampled(false, h.now);
    h.status({51, false, false, false, true});
    require(h.lifecycle->should_sample_tracking(true, h.now + 1),
            "a hidden resident must still detect tracking recovery");
    h.lifecycle->tracking_sampled(true, h.now + 1);
    h.lifecycle->present(true, true, false, h.now + 1);
    h.tick();
    require(!h.compositor && h.receiver.released(),
            "tracking recovery must not reopen an expired request or replay its hold");
    h.request(52);
    h.display();
    h.click(2, "KeyA");
    require(h.receiver.text == std::vector<std::pair<int, std::string>>{{52, "a"}},
            "a fresh request works after tracking recovers");
    h.status({}, false, true);
    h.display();
    require(h.compositor && h.retries == 1,
            "explicit relaunch remains a recovery path when the bridge is unavailable");
}

void physical_sleep_cancels_input_before_resume() {
    // The runtime can retain valid tracking throughout a real system suspend.
    // No tracking-loss or native-request-change event is needed for this reset.
    HeadsetInputGuard guard(10);
    require(!guard.update(10, true) && !guard.blocked(), "normal frames accept input");
    require(guard.update(10, false) && guard.blocked(), "standby entry cancels and blocks input");
    require(!guard.update(10, false) && guard.blocked(),
            "standby stays blocked without repeated resets");
    require(guard.update(10, true) && guard.blocked(), "first wake frame discards old pointer events");
    require(!guard.update(10, true) && !guard.blocked(), "fresh input can resume on the next frame");
    require(guard.update(40, true) && guard.resumed() && guard.blocked(),
            "a suspend-clock jump resets input even if no standby frame was observed");
    require(!guard.update(40, true) && !guard.blocked(), "a consumed suspend jump cannot repeat");
    require(guard.detect_suspend(50) && guard.blocked(),
            "suspend inside an iteration blocks its remaining input and repeats");
    require(!guard.detect_suspend(50) && guard.blocked(),
            "a later check cannot reopen the same resumed iteration");
    require(!guard.update(50, true) && !guard.blocked(),
            "only the next fresh frame can reopen the input gate");

    for (const bool native_chord : {false, true}) {
        Headset h;
        h.request();
        h.display();
        if (native_chord) {
            require(h.press(1, "ControlLeft"), "hold the native modifier before sleep");
        }
        require(h.press(2, "KeyE"), "hold the reported letter before physical sleep");
        if (native_chord) {
            require(!h.receiver.released(), "the fixture actually delivered a held native chord");
        } else {
            require(!h.receiver.text.empty(), "the fixture actually delivered the held letter");
        }
        h.drag_owner = 7;
        HeadsetInputGuard sleep(0);
        require(sleep.update(30, true), "a missed standby transition still detects real suspend");
        h.input_blocked = sleep.blocked();
        h.lifecycle->suspend_input();
        require(h.receiver.released() && !h.receiver.pending && h.pointers.empty() && !h.drag_owner,
                "physical sleep releases all owned keys, pending text and pointer captures");
        const auto delivered = h.receiver.text.size();
        const auto downs = h.receiver.downs.size();
        h.receiver.target = 99; // SteamOS's sleep UI or the newly focused app.
        h.request();
        h.display(); // Presentation cannot reopen the blocked output gate.
        h.now += 10;
        h.tick();
        require(h.receiver.text.size() == delivered && h.receiver.downs.size() == downs,
                "a visible panel cannot resume the old key while its input is blocked");
        require(!sleep.update(30, true), "wake cancellation is consumed once");
        h.input_blocked = sleep.blocked();
        h.request();
        h.display();
        h.tick();
        require(h.receiver.text.size() == delivered && h.receiver.released(),
                "restoring fresh input does not restart the pre-sleep hold");
        h.click(3, "KeyA");
        require(h.receiver.text.size() == delivered + 1 && h.receiver.text.back().second == "a",
                "a deliberate new press works normally after wake");
        require(h.receiver.text.back().first == 99,
                "only fresh deliberate input reaches the newly focused receiver");
    }

    Headset late;
    late.request();
    late.display();
    late.receiver.slow_text = true;
    late.click(1, "KeyE");
    require(late.receiver.pending, "fixture has an unacknowledged letter before sleep");
    late.lifecycle->suspend_input();
    require(!late.receiver.pending, "sleep cancels the old transport request");
    late.receiver.reply = true;
    late.receiver.slow_text = false;
    late.request();
    late.display();
    late.now += 10;
    late.tick();
    require(late.receiver.text.empty() && late.receiver.released(),
            "a late pre-sleep text result cannot be replayed after wake");
}

void scene_pointers_reach_both_hands() {
    TemporaryDirectory config;
    Receiver receiver;
    Options options;
    options.mode = Mode::Vr;
    options.config_dir = config.path;
    const auto no_write = [](const Settings&) {};
    const auto hands = [](App& app, bool turn_off = false) {
        std::vector<std::size_t> visited;
        NativePointerInputPolicy::for_each_scene_hand(app, 2, [&](std::size_t hand) {
            visited.push_back(hand);
            if (turn_off && hand == 0) {
                app.set_passthrough(false);
            }
        });
        return visited;
    };
    const std::vector<std::size_t> both{0, 1};
    {
        options.hosted_fd = 99; // Only the launch mode is needed, no shell connection.
        App app(options, receiver, no_write);
        require(!app.passthrough() && hands(app) == both,
                "hosted native input reaches the right hand even with standalone passthrough off");
        app.set_forwarded(true);
        require(hands(app).empty(), "a forwarding shell owns both pointers");
        app.set_forwarded(false);
        require(hands(app) == both, "returning to native input restores both hands");
    }
    options.hosted_fd = -1;
    App app(options, receiver, no_write);
    app.set_passthrough(true);
    require(hands(app) == both, "standalone passthrough handles both controllers");
    require(hands(app, true) == std::vector<std::size_t>{0},
            "turning off passthrough with the left hand suppresses a simultaneous right press");
    require(hands(app).empty(), "the following off-key trigger pass stays stopped too");
}

void native_overlay_mouse_ownership_follows_sleep() {
    using Policy = NativePointerInputPolicy;
    require(Policy::wants_mouse(true, false, false, false),
            "a visible native dashboard keyboard can receive runtime mouse input");
    for (const auto blocked : {false, true}) {
        require(!Policy::wants_mouse(false, blocked, false, false),
                "a logically hidden/fading keyboard cannot retain runtime mouse ownership");
        require(!Policy::wants_mouse(true, blocked, true, false),
                "scene pointers own input without SteamVR mouse capture");
        require(!Policy::wants_mouse(true, blocked, false, true),
                "forwarded pointers own input without SteamVR mouse capture");
    }
    require(!Policy::wants_mouse(true, true, false, false),
            "standby and wake quarantine disable the runtime gate, not only App delivery");

    Policy panel;
    std::vector<bool> applied;
    auto runtime = [&](bool enabled) {
        applied.push_back(enabled);
        return true;
    };
    require(panel.apply(false, runtime), "initially disabled overlay is configured explicitly");
    require(panel.apply(false, runtime) && applied == std::vector<bool>{false},
            "stationary hidden frames make no repeated runtime calls");
    require(panel.apply(true, runtime), "native visibility enables the runtime mouse gate");
    require(panel.apply(false, runtime, true), "standby forcibly drops native ownership");
    require(panel.apply(false, runtime, true), "wake quarantine reapplies None despite the local cache");
    require(panel.apply(false, runtime), "blocked frames keep the gate closed");
    require(applied == std::vector<bool>({false, true, false, false}),
            "sleep and wake do not accidentally reopen runtime mouse input");
    require(panel.apply(true, runtime) && applied.back(),
            "only fresh native mode after quarantine restores mouse input");

    bool fail = true;
    auto transient = [&](bool enabled) {
        applied.push_back(enabled);
        return !fail;
    };
    const auto before = applied.size();
    require(!panel.apply(false, transient), "a refused runtime update is observable");
    fail = false;
    require(panel.apply(false, transient) && applied.size() == before + 2,
            "the same requested state retries after failure instead of trusting a false cache");
    panel.reset();
    require(panel.apply(false, runtime) && applied.size() == before + 3,
            "a newly created overlay handle cannot inherit another handle's cached state");
    fail = true;
    require(!panel.apply(false, transient, true),
            "a forced wake reconciliation may fail even for the previously cached state");
    fail = false;
    const auto failed_wake = applied.size();
    require(panel.apply(false, transient) && applied.size() == failed_wake + 1,
            "failed forced updates invalidate the old cache so ordinary frames retry");
}

// After an update with replacement on, the panel starts hidden and is then
// revealed where it is: no request, no recentring, no bridge retry.
void an_update_reveals_the_hidden_panel() {
    Headset h;
    h.status({.available = true});
    h.display();
    require(!h.compositor, "an update launch with replacement starts hidden");
    h.lifecycle->begin_frame({.replacement_enabled = true,
                              .native = {.available = true},
                              .reveal = true,
                              .keep_open = h.app->keep_open(),
                              .button = {},
                              .now = h.now});
    h.display();
    require(h.compositor && h.retries == 0, "revealing shows it without retrying the bridge");
    h.status({.available = true});
    h.display();
    require(h.compositor, "and it stays up with no request");
}

void an_update_reveals_without_a_native_target() {
    for (const auto native :
         {NativeReplacement::State{71, true, false, false, true},
          NativeReplacement::State{71, true, true, false, true},
          NativeReplacement::State{71, false, false, false, true}, NativeReplacement::State{}}) {
        Headset h;
        h.status(native, false, false, true);
        h.display(false);
        require(!h.compositor, "update reveal waits for placement");
        h.status(native);
        h.display();
        require(h.compositor, "an update shows even when the native session cannot be adopted");
        require(h.report().acknowledgement == (native.open && native.eligible ? native.request : 0),
                "revealing acknowledges only an eligible native request");
        require(h.lifecycle->field_needed(), "revealing alone grants no typing target");
        h.click(1, "KeyA");
        h.tick();
        require(h.receiver.text.empty() && h.receiver.downs.empty(),
                "the revealed panel must not type into compositor focus");
        h.status({71, false, false, false, true});
        h.display();
        require(h.compositor && h.lifecycle->field_needed(),
                "native closing after a refused adoption neither hides nor authorizes the panel");
        h.request(72, false);
        h.display();
        h.click(2, "KeyB");
        h.tick();
        require(h.receiver.text == std::vector<std::pair<int, std::string>>{{72, "b"}},
                "an acquired field resumes ordinary typing");
        h.status({72, false, false, false, true});
        h.display();
        require(!h.compositor, "after takeover, closing the field follows ordinary visibility");
    }
    for (const bool fallback : {false, true}) {
        Headset h;
        h.dashboard = false;
        h.status({81, true, false, false, true}, false, false, true);
        h.display();
        require(!h.compositor, "update reveal respects a closed dashboard");
        h.dashboard = true;
        h.status({81, true, false, false, true});
        h.display();
        require(h.compositor, "update reveal survives until the dashboard can present it");
        if (fallback) {
            h.lifecycle->fallback();
        } else {
            h.lifecycle->dismiss();
        }
        h.status({81, false, false, false, true});
        h.display();
        require(!h.compositor, "dismissal and native fallback cancel the update visibility hold");
    }
}

void cancellation_respects_device_ownership() {
    Headset h;
    h.request();
    h.display();
    require(h.press(1, "ArrowLeft", 7) && h.press(2, "ArrowRight", 8),
            "two controllers can own independent held keys");
    h.lifecycle->pointer_left(99, false);
    require(h.receiver.held[1].size() == 2, "an unidentified laser leave must not release either hand");
    h.lifecycle->device_lost(7, {});
    require(!h.receiver.held[1].contains(KEY_LEFT) && h.receiver.held[1].contains(KEY_RIGHT),
            "losing one controller releases only its input");
    h.lifecycle->pointer_left(8, false);
    require(h.receiver.released(), "the remaining controller's laser leave releases its own hold");
    h.grab(7);
    h.lifecycle->pointer_left(7, true);
    h.lifecycle->device_lost(8, h.drag_owner);
    require(h.drag_owner == 7, "laser leave or unrelated device loss must not steal movement ownership");
    h.lifecycle->device_lost(7, h.drag_owner);
    require(!h.drag_owner, "losing the movement owner must end the capture");
    require(h.press(3, "Backspace"), "input remains usable after device cancellation");
    h.lifecycle->focus_lost();
    require(h.receiver.released(), "focus or tracking-space loss must release input");
    h.grab(7);
    h.lifecycle->focus_lost();
    require(!h.drag_owner, "focus or tracking-space loss must end movement");
    h.grab(7);
    h.request(2);
    require(!h.drag_owner, "changing target must end movement before routing the successor");
    h.grab(7);
    h.lifecycle->hide();
    require(!h.drag_owner && h.pointers.empty(), "hiding must forget movement and pointer captures");
}

void paired_handoff() {
    Headset frame;
    frame.request();
    frame.display();
    frame.lifecycle->set_stream_away(true);
    require(!frame.compositor && frame.report().ready && frame.dismissals == 1,
            "Frame must release the old request and remain ready for Gamescope");
    frame.request();
    frame.display();
    require(!frame.compositor, "a stale request must not resurrect a transferred panel");
    frame.status({});
    frame.request(2, true, false);
    frame.display();
    require(frame.compositor && frame.report().acknowledgement == 2 && !frame.remote,
            "Gamescope must get a fresh local panel during a paired stream");
    frame.request(2);
    frame.click(4, "KeyA");
    require(frame.receiver.text == std::vector<std::pair<int, std::string>>{{2, "a"}},
            "the in-stream Gamescope request must keep its own input target");
    frame.lifecycle->dismiss();
    frame.status({});
    frame.display();
    require(!frame.compositor && frame.report().ready, "a local dismissal must not disable the bridge");
    frame.lifecycle->set_stream_away(false);
    frame.display();
    require(!frame.compositor, "a closed PC keyboard must leave Frame closed");
    frame.lifecycle->accept_transfer();
    frame.display();
    require(frame.compositor && !frame.report().acknowledgement,
            "return must not forge a native target");
    frame.lifecycle->dismiss();
    frame.status({});
    frame.display();
    require(!frame.compositor, "dismissed transfer must stay closed");
    Headset pc;
    pc.status({});
    pc.lifecycle->accept_transfer();
    pc.dashboard = false;
    pc.display();
    require(!pc.compositor, "the handoff still respects dashboard visibility");
    pc.app->transfer_passthrough(true);
    pc.display();
    require(pc.compositor && pc.app->passthrough(), "scene arrival should be visible");
    pc.dashboard = true;
    pc.app->transfer_passthrough(false);
    require(!pc.app->passthrough(), "arrival must not persist the scene preference");
    pc.display();
    require(pc.compositor && pc.lifecycle->transferred(), "missing transferred presentation");
    pc.lifecycle->cancel_transfer();
    require(!pc.compositor, "unpair must end a transfer-only panel");
    pc.lifecycle->accept_transfer();
    pc.display();
    pc.request(31);
    pc.lifecycle->cancel_transfer();
    require(pc.compositor && !pc.lifecycle->transferred(), "fresh local request wins");
}
void overlay_watchdog_slows_in_standby() {
    require(overlay_watchdog_poll_ms(true, true) == 50,
            "a watched panel stays responsive while the headset is worn");
    require(overlay_watchdog_poll_ms(true, false) == 250,
            "a watched panel uses the idle watchdog period while the headset is off");
    require(overlay_watchdog_poll_ms(false, true) == 250 &&
                overlay_watchdog_poll_ms(false, false) == 250,
            "an unwatched panel keeps the idle watchdog period in either headset state");
}

// R405: every overlay made is registered, and a stall hides them all
// through the registry alone; an owner's shown state reads hidden after it,
// so its next decision shows it again.
void overlay_registry_hides_every_overlay() {
    OverlayRegistry registry;
    require(registry.add(11) && registry.add(12) && registry.add(13) && registry.size() == 3,
            "made overlays are registered");
    require(!registry.add(0) && registry.size() == 3, "handle 0 is no overlay");
    registry.remove(12);
    require(registry.size() == 2, "a destroyed overlay is unregistered");
    std::vector<std::uint64_t> hidden;
    registry.hide_all([&](std::uint64_t handle) { hidden.push_back(handle); });
    std::sort(hidden.begin(), hidden.end());
    require(hidden == std::vector<std::uint64_t>{11, 13} && registry.hides() == 1,
            "a stall hides every registered overlay, and only those");
    require(registry.add(12) && registry.size() == 3, "a place freed is taken again");
    OverlayRegistry full;
    for (std::uint64_t handle = 1; handle <= OverlayRegistry::capacity; ++handle) {
        require(full.add(handle), "up to its capacity");
    }
    require(!full.add(99) && full.size() == OverlayRegistry::capacity, "past it, refused");
    // Re-sync: shown, hidden behind the owner's back, then shown again.
    OverlayRegistry made;
    OverlayShown laser{made}, dot{made};
    laser = true;
    require(laser && !dot, "shown as its owner set it");
    made.hide_all([](std::uint64_t) {});
    require(!laser && !dot, "after a stall's hide its owner sees it hidden");
    laser = true;
    require(laser, "the owner's next show counts again");
    laser = false;
    require(!laser, "and a hide too");
}
// R405: the stall check runs whenever the window laser holds SteamVR's laser
// mode, also with replacement off or the panel hidden under a shell.
void stall_check_arms_for_the_window_laser() {
    require(stall_watched(true, true, false) && !stall_watched(true, false, false) &&
                !stall_watched(false, true, false) && !stall_watched(false, false, false),
            "without the window laser: a keyboard shown under replacement or a shell");
    require(stall_watched(false, true, true) && stall_watched(true, false, true) &&
                stall_watched(false, false, true),
            "the window laser on: always, replacement off or the panel hidden");
    require(watchdog_enabled(true, false) && watchdog_enabled(false, true) &&
                !watchdog_enabled(false, false),
            "the watchdog runs for replacement, a shell or the window laser");
    // After the stall: Steam's keyboard takes over only from a keyboard that
    // replacement or a shell watched; a stall the laser alone armed restores.
    require(stall_recovery(true, false) == StallRecovery::Fallback,
            "replacement on and the keyboard shown: fallback");
    require(stall_recovery(false, true) == StallRecovery::Restore,
            "the window laser alone: everything shows again as it was");
    require(stall_recovery(true, true) == StallRecovery::Fallback, "both: fallback");
}

void watchdog_fallback_is_request_scoped() {
    Headset h;
    h.request(60);
    h.display();
    require(h.press(1, "ControlLeft"), "fixture holds a modifier before watchdog recovery");
    require(h.press(2, "ArrowLeft"), "using the modifier delivers the watchdog fixture chord");
    h.status({60, true, true, true, true, true}, true);
    h.display();
    require(!h.compositor && h.receiver.released() && h.report().fallback,
            "a stalled frame must give native input back without retaining held keys");
    h.request(60);
    h.display();
    require(!h.compositor, "a late healthy frame must not reclaim the failed request");
    h.request(61);
    h.display();
    h.click(3, "KeyA");
    require(h.receiver.text == std::vector<std::pair<int, std::string>>{{61, "a"}},
            "watchdog recovery must allow fresh requests to type");
}
} // namespace

int main() {
    try {
        paired_handoff();
        overlay_watchdog_slows_in_standby();
        overlay_registry_hides_every_overlay();
        stall_check_arms_for_the_window_laser();
        the_stream_sink_holds_the_laser();
        targets_keep_their_own_keys();
        late_work_cannot_cross_targets();
        same_target_changes_keep_accepted_text();
        a_closed_dashboard_delivers_nothing();
        a_pinned_window_request_opens_passthrough();
        an_update_reveals_the_hidden_panel();
        an_update_reveals_without_a_native_target();
        keep_open_holds_the_panel_after_its_request();
        steams_keyboard_ends_the_holds();
        losing_the_helper_ends_the_holds();
        a_hidden_focused_window_is_flagged();
        the_dashboard_with_the_keys_types_nothing();
        stale_focus_samples_cannot_erase_app_clicks();
        window_clicks_outlast_the_steam_page();
        bar_clicks_choose_only_a_shown_app();
        the_other_hands_twitch_keeps_a_click();
        overlay_discovery_spreads_its_lookups();
        closing_and_native_fallback_have_different_meanings();
        success_requires_real_presentation_and_takeover();
        pending_shows_survive_runtime_obstacles();
        sleep_recovery_does_not_resurrect_old_input();
        physical_sleep_cancels_input_before_resume();
        scene_pointers_reach_both_hands();
        native_overlay_mouse_ownership_follows_sleep();
        cancellation_respects_device_ownership();
        watchdog_fallback_is_request_scoped();
        std::cout << "VR lifecycle requirements passed.\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

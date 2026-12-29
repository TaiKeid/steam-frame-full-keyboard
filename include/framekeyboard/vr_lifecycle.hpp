#pragma once
#include "native_replacement.hpp"
#include "vr_runtime.hpp"
#include <cstddef>
#include <functional>
#include <optional>
#include <utility>

namespace framekeyboard {
// Runtime effects stay in the OpenVR shell. The coordinator owns their ordering;
// host receivers can exercise the same transitions without a headset or OS input.
struct VrLifecycleEffects {
    std::function<void()> stop_drag, cancel_input, clear_pointers, hide_overlay;
    std::function<void(bool)> route_input, set_interaction;
    std::function<void(double)> show_overlay, retry_bridge;
    std::function<void()> summon, dismiss_request;
    // `clicked`: the device's trigger was pulled off the keyboard, so the
    // field's cursor may have moved (App::cancel_pointer).
    std::function<void(std::uint32_t, bool clicked)> cancel_device;
    // Sleep additionally stops input producers, while keeping local drafts.
    std::function<void()> sleep_input;
};

// CLOCK_BOOTTIME advances during system suspend; CLOCK_MONOTONIC does not.
// Standby also needs an input gate when the system itself keeps running.
class HeadsetInputGuard {
  public:
    explicit HeadsetInputGuard(double initial_suspended, bool initial_worn = true)
        : suspended_(initial_suspended), worn_(initial_worn), blocked_(!initial_worn) {}
    // True requests cancellation before dispatching this frame's old events.
    bool update(double suspended, bool worn) {
        resumed_ = suspended > suspended_ + 1;
        const bool transition = worn != worn_;
        suspended_ = suspended;
        worn_ = worn;
        blocked_ = !worn || resumed_ || transition;
        return resumed_ || transition;
    }
    // A suspend can interrupt an iteration after its initial check. Late
    // checks only escalate the gate, never reopen it within the same frame.
    bool detect_suspend(double suspended) {
        const bool gap = suspended > suspended_ + 1;
        suspended_ = suspended;
        if (gap) {
            resumed_ = true;
            blocked_ = true;
        }
        return gap;
    }
    bool blocked() const { return blocked_; }
    bool resumed() const { return resumed_; }

  private:
    double suspended_;
    bool worn_, blocked_, resumed_{};
};

// SteamVR's system-wide laser mode outside the dashboard (R370). It is on only
// while a visible overlay with mouse input asks for it; while it is off, the
// controllers are a gamepad for a stream from a PC, and the PC's desktop layout
// turns a trigger pull into a mouse click there. The keyboard's window-laser
// overlay asks for it.
struct StreamLaser {
    // Typing into a stream with the keyboard's own pointer: the panel takes
    // SteamVR's laser too, so a key press is never also the stream's click.
    static bool sink(bool scene_input, bool stream_request, bool request_active) {
        return scene_input && stream_request && request_active;
    }
    // Whether the window-laser overlay shows: for the sink's whole duration,
    // whatever else happens meanwhile (a drag, a resize, a bend, a swipe off the
    // panel, a hand that stops pointing, the panel hidden, the headset blocked);
    // otherwise only while a passthrough ray points at a floating window, with
    // the panel showing, the headset worn and the dashboard closed.
    static bool window_laser(bool sink, bool pointing_window, bool scene_input, bool visible,
                             bool blocked) {
        return sink || (pointing_window && scene_input && visible && !blocked);
    }
};

// App-side cancellation must be mirrored by the runtime overlay's mouse gate.
// Each overlay handle owns a cache; a failed runtime update is never remembered
// as applied, and wake can explicitly reapply None after runtime recovery.
class NativePointerInputPolicy {
  public:
    static bool wants_mouse(bool visible, bool blocked, bool scene, bool forwarded) {
        return visible && !blocked && !scene && !forwarded;
    }
    // Outside the dashboard the shell chooses the pointer source. The
    // standalone Stay open over apps switch stays off under a shell.
    template <class Keyboard> static bool wants_scene(const Keyboard& app) {
        return app.hosted() ? !app.forwarded() : app.passthrough();
    }
    template <class Keyboard, class Visit>
    static void for_each_scene_hand(const Keyboard& app, std::size_t count, const Visit& visit) {
        // Recheck before each hand. A standalone press can turn off
        // passthrough before the other hand's press in the same frame.
        for (std::size_t hand = 0; hand < count && wants_scene(app); ++hand) {
            visit(hand);
        }
    }
    template <class Setter> bool apply(bool enabled, const Setter& setter, bool force = false) {
        if (!force && applied_ && *applied_ == enabled) {
            return true;
        }
        if (!setter(enabled)) {
            applied_.reset();
            return false;
        }
        applied_ = enabled;
        return true;
    }
    void reset() { applied_.reset(); }

  private:
    std::optional<bool> applied_;
};

// A keyboard button under a window pinned in the world asks for a keyboard
// while the dashboard is closed; our panel can only appear there in
// passthrough. Turn it on once per such request, so turning it off again
// during that request sticks. Passthrough turned on this way stays on after
// the request ends, like the toolbar toggle.
class PassthroughRequests {
  public:
    bool take(bool replacement_enabled, const NativeReplacement::State& native, bool dashboard_visible) {
        if (!native.open) {
            // The bridge numbers requests from 1 again after Steam's UI reloads.
            handled_ = 0;
        }
        // A streamed game's request is in the same position as a pinned window's.
        if (!replacement_enabled || !native.available || !native.open ||
            !(native.local || native.stream) || native.request == handled_) {
            return false;
        }
        // A request seen in the dashboard is the dashboard's: closing the
        // dashboard while it is still open must not turn passthrough on.
        handled_ = native.request;
        return !dashboard_visible;
    }

    // Turning passthrough off with the dashboard closed hides our panel. Steam
    // still counts its request as open, and would treat the next keyboard
    // button press as closing it; end the request as X does instead.
    static bool ends_request(bool replacement_enabled, const NativeReplacement::State& native) {
        return replacement_enabled && native.available && native.open;
    }

  private:
    std::uint64_t handled_{};
};

class VrLifecycle {
  public:
    VrLifecycle(bool background_start, VrLifecycleEffects effects);
    struct Frame {
        bool replacement_enabled{};
        NativeReplacement::State native;
        bool routed_remote{}, watchdog_stalled{}, relaunch{};
        bool reveal{};         // An update requests visibility independently of native eligibility.
        bool dictation_hold{}; // App::dictation_holds_panel()
        bool keep_open{};      // App::keep_open()
        NativeReplacement::ButtonPress button; // NativeReplacement::take_button_press()
        double now{};
    };
    void begin_frame(const Frame& frame);
    // A handoff owns presentation only. It cannot acknowledge a Steam request.
    void set_stream_away(bool away);
    void accept_transfer();
    void cancel_transfer();
    bool transferred() const { return transferred_; }
    void dashboard_visibility(bool visible);
    void hide();
    void dismiss();
    void fallback();
    void focus_lost();
    // Release before disabling delivery, then forget pointer/capture history.
    // Presentation/session ownership stays intact for normal wake recovery.
    void suspend_input();
    void device_lost(std::uint32_t device, std::optional<std::uint32_t> drag_owner);
    // `clicked`: it left with its trigger pulled, perhaps clicking the app.
    void pointer_left(std::uint32_t device, bool dragging, bool clicked = false);
    void request_recenter();
    bool should_sample_tracking(bool dashboard_visible, double now) const;
    void tracking_sampled(bool valid, double now);
    bool waiting_for_tracking() const { return tracking_.waiting(); }
    bool panel_requested() const { return requested(); }
    // Hosted mode (docs/integration.md, Presentation): only the shell shows
    // the panel, and replacement never runs.
    void set_hosted(bool hosted) { hosted_ = hosted; }
    void set_shell_visible(bool visible) {
        if (visible && !shell_visible_) {
            show_pending_ = true;
        }
        shell_visible_ = visible;
    }
    bool held_without_field() const { return presentation_.held_without_field(); }
    // Dictation's hold sends nothing without a field. Keep open's sends to the
    // app with compositor keyboard focus, as without replacement: the user
    // chose to keep typing there (docs/configuration.md).
    // An open request that is not ours yet (Steam's keyboard still closing,
    // or awaiting acknowledgement) is no reason to type into the focused
    // window: its target is being prepared.
    bool field_needed() const {
        return (update_revealed_ && !native_.active) ||
               (held_without_field() && (!keep_armed_ || native_.open));
    }
    // The native keyboard button asked to close a panel Keep open holds;
    // the shell closes it as X does, then calls dismiss().
    bool take_button_close() { return std::exchange(button_close_, false); }
    bool visible() const { return visible_; }
    // Call after placement work; only successful runtime presentation consumes a pending show.
    void present(bool placement_ready, bool dashboard_visible, bool compositor_visible, double now);
    bool ready(bool backend_ready, bool dashboard_visible) const;
    struct FrameReport {
        bool ready{}, fallback{};
        std::uint64_t acknowledgement{};
    };
    FrameReport frame_report(bool backend_ready, bool dashboard_visible, bool compositor_visible) const;

  private:
    VrLifecycleEffects effects_;
    ReplacementPresentation presentation_;
    TrackingReadiness tracking_;
    NativeReplacement::State native_;
    bool requested() const {
        return hosted_ ? shell_visible_
                       : !transfer_hidden_ && (transferred_ || update_revealed_ || presentation_.show());
    }
    bool interactive() const {
        return hosted_ ? shell_visible_
                       : transferred_ || update_revealed_ || presentation_.interactive();
    }
    std::uint64_t last_request_{};
    bool visible_{}, show_pending_{};
    bool transferred_{}, away_{}, transfer_hidden_{};
    // A user-started update must show even without an adoptable native request.
    // Keep it up until a presented panel acquires a field, X or native fallback.
    // field_needed() gates typing separately while the panel's controls remain usable.
    bool update_revealed_{};
    // Keep open holds the panel only once it has been shown, and X or a
    // native fallback lets go until a request or summon shows it again.
    bool keep_armed_{};
    // The helper was lost while a request was open (begin_frame).
    bool lost_session_{};
    // A button summon over the held panel, dismissed once acknowledged.
    std::uint64_t close_when_acknowledged_{};
    bool button_close_{};
    bool hosted_{}, shell_visible_{};
};
} // namespace framekeyboard

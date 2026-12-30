#include "framekeyboard/app.hpp"
#include "framekeyboard/curve_bars.hpp"
#include "framekeyboard/desktop_focus.hpp"
#include "framekeyboard/focus_visibility.hpp"
#include "framekeyboard/grip.hpp"
#include "framekeyboard/held_keys.hpp"
#include "framekeyboard/key_sounds.hpp"
#include "framekeyboard/native_replacement.hpp"
#include "framekeyboard/overlay_discovery.hpp"
#include "framekeyboard/panel_motion.hpp"
#include "framekeyboard/placement_store.hpp"
#include "framekeyboard/resizer.hpp"
#include "framekeyboard/shell_host.hpp"
#include "framekeyboard/updates.hpp"
#include "framekeyboard/vr_haptics.hpp"
#include "framekeyboard/vr_lifecycle.hpp"
#include "framekeyboard/vr_runtime.hpp"
#include "framekeyboard/vr_texture.hpp"
#include "openvr.h"
#include "pc/desktop_session.hpp"
#include "pc/desktop_view.hpp"
#include "pc/drag_scroll.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <glib.h>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <poll.h>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <time.h>

namespace framekeyboard {
static_assert(max_laser_areas == vr::k_unMaxOverlayIntersectionMaskPrimitivesCount,
              "laser_areas fits SteamVR's intersection mask");
namespace {
// Seconds the system has spent suspended since boot.
double suspended_seconds() {
    timespec boot{}, steady{};
    clock_gettime(CLOCK_BOOTTIME, &boot);
    clock_gettime(CLOCK_MONOTONIC, &steady);
    return static_cast<double>(boot.tv_sec - steady.tv_sec) +
           static_cast<double>(boot.tv_nsec - steady.tv_nsec) / 1e9;
}
// Only the VR/main thread installs this binding. The overlay watchdog never
// writes main-loop runtime state, even when its own OpenVR call blocks.
thread_local NativeReplacement* runtime_watch = nullptr;
class RuntimeBinding {
  public:
    explicit RuntimeBinding(NativeReplacement& watch) : previous_(runtime_watch) {
        runtime_watch = &watch;
    }
    ~RuntimeBinding() { runtime_watch = previous_; }

  private:
    NativeReplacement* previous_;
};
class RuntimeWait {
  public:
    RuntimeWait() : watch_(runtime_watch) {
        if (watch_) {
            watch_->begin_runtime_wait(monotonic_seconds());
        }
    }
    ~RuntimeWait() {
        if (watch_) {
            watch_->end_runtime_wait(monotonic_seconds());
        }
    }
    RuntimeWait(const RuntimeWait&) = delete;
    RuntimeWait& operator=(const RuntimeWait&) = delete;

  private:
    NativeReplacement* watch_;
};
// Start the scope before fetching the interface. It lasts through the complete
// API expression, and also covers methods using a retained local interface.
template <typename Interface> class RuntimeInterface {
  public:
    explicit RuntimeInterface(Interface* (*get)()) : value_(get()) {}
    Interface* operator->() const { return value_; }
    explicit operator bool() const { return value_ != nullptr; }

  private:
    RuntimeWait wait_;
    Interface* value_;
};
auto vr_system() {
    return RuntimeInterface<vr::IVRSystem>(vr::VRSystem);
}
// Steam Link presents Frame's local HMD serial on the streaming PC. Only a
// live remote HMD can select a PC link. Never send the raw serial to the worker.
std::string sync_headset(bool pc) {
    constexpr auto hmd = vr::k_unTrackedDeviceIndex_Hmd;
    vr::ETrackedPropertyError error{};
    if (pc && (!vr_system()->IsTrackedDeviceConnected(hmd) ||
               !vr_system()->GetUint64TrackedDeviceProperty(hmd, vr::Prop_SteamRemoteClientID_Uint64,
                                                            &error) ||
               error != vr::TrackedProp_Success)) {
        return {};
    }
    char serial[512]{};
    vr_system()->GetStringTrackedDeviceProperty(hmd, vr::Prop_SerialNumber_String, serial,
                                                sizeof(serial), &error);
    if (error != vr::TrackedProp_Success || !serial[0]) {
        return {};
    }
    auto* hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, serial, -1);
    std::string result(hash);
    g_free(hash);
    return result;
}
auto vr_overlay() {
    return RuntimeInterface<vr::IVROverlay>(vr::VROverlay);
}
auto vr_input() {
    return RuntimeInterface<vr::IVRInput>(vr::VRInput);
}
auto vr_models() {
    return RuntimeInterface<vr::IVRRenderModels>(vr::VRRenderModels);
}
auto vr_compositor() {
    return RuntimeInterface<vr::IVRCompositor>(vr::VRCompositor);
}
// Every overlay made goes through these two, so the stall watchdog can hide
// it (R405); constant-initialized, so neither thread waits on its setup.
constinit OverlayRegistry overlays_made;
vr::EVROverlayError create_overlay(const char* key, const char* name, vr::VROverlayHandle_t* handle) {
    const auto error = vr_overlay()->CreateOverlay(key, name, handle);
    if (error == vr::VROverlayError_None && !overlays_made.add(*handle)) {
        std::cerr << "Too many overlays for the stall watchdog to hide.\n";
    }
    return error;
}
void destroy_overlay(vr::VROverlayHandle_t handle) {
    overlays_made.remove(handle);
    vr_overlay()->DestroyOverlay(handle);
}
// OpenVR's intersection query for a laser in the standing universe.
vr::VROverlayIntersectionParams_t intersection_params(const Ray& ray) {
    vr::VROverlayIntersectionParams_t params{};
    params.eOrigin = vr::TrackingUniverseStanding;
    for (std::size_t i = 0; i < 3; ++i) {
        params.vSource.v[i] = static_cast<float>(ray.origin[i]);
        params.vDirection.v[i] = static_cast<float>(ray.direction[i]);
    }
    return params;
}
// Gamescope's per-window SteamVR overlays, gamescope.gamescope-0.window.<N>,
// found a share each frame by OverlayDiscovery while something needs them:
// Focus mode's out-of-sight cue, the passthrough window laser and pulls in
// the dashboard (DashboardFocus). A round's lookups stay near 2 ms a second.
class WindowOverlays {
  public:
    // This frame's share of finding them. Each user calls it every frame it
    // needs them; only a frame's first call looks anything up.
    void discover(double now) {
        if (discovery_.advance(now, find)) {
            read_names();
            names_read_ = now;
        }
    }
    // Whether a first round finished: until then visible() may leave some out.
    bool ready() const { return discovery_.ready(); }
    // The known ones that show now. It finds none: discover() does.
    std::vector<std::uint32_t> visible() const {
        std::vector<std::uint32_t> result;
        for (const auto& [number, handle] : known()) {
            if (vr_overlay()->IsOverlayVisible(handle)) {
                result.push_back(number);
            }
        }
        return result;
    }
    // Which of these window overlays a laser meets, the nearest, and how far
    // along the laser.
    struct Hit {
        std::uint32_t number{};
        float distance{};
    };
    std::optional<Hit> hit(const Ray& ray, const std::vector<std::uint32_t>& numbers) const {
        const auto params = intersection_params(ray);
        std::optional<Hit> hit;
        for (const auto number : numbers) {
            const auto it = known().find(number);
            vr::VROverlayIntersectionResults_t result{};
            if (it != known().end() &&
                vr_overlay()->ComputeOverlayIntersection(it->second, &params, &result) &&
                (!hit || result.fDistance < hit->distance)) {
                hit = Hit{number, result.fDistance}; // The nearest, as SteamVR's laser stops there.
            }
        }
        return hit;
    }
    // Only which one.
    std::optional<std::uint32_t> pointed(const Ray& ray,
                                         const std::vector<std::uint32_t>& numbers) const {
        const auto found = hit(ray, numbers);
        return found ? std::optional(found->number) : std::nullopt;
    }
    // Whether SteamVR's laser is on this window overlay. Its hover target is
    // the last overlay the laser moved over, wherever it is now, so ask only
    // about one the laser meets; it is also the overlay in front.
    bool hover_target(std::uint32_t number) const {
        const auto it = known().find(number);
        return it != known().end() && vr_overlay()->IsHoverTargetOverlay(it->second);
    }
    // For trace_focus: the known window overlay that is the hover target,
    // whether or not the laser meets it now, and how many are known.
    std::optional<std::uint32_t> hover_target() const {
        for (const auto& [number, handle] : known()) {
            if (vr_overlay()->IsHoverTargetOverlay(handle)) {
                return number;
            }
        }
        return {};
    }
    std::size_t count() const { return known().size(); }
    // Whether the one window overlay Gamescope names after `title` shows, in
    // the dashboard or floating in the world; none when no known overlay, or
    // several, have that name. Names are read now: a title follows its
    // window's contents.
    std::optional<bool> shows(const std::string& title) const {
        std::optional<bool> shown;
        for (const auto& [number, handle] : known()) {
            char name[256]{};
            vr::EVROverlayError error{};
            vr_overlay()->GetOverlayName(handle, name, sizeof(name), &error);
            if (title.empty() || error != vr::VROverlayError_None || title != name) {
                continue;
            }
            if (shown) {
                return {};
            }
            shown = vr_overlay()->IsOverlayVisible(handle);
        }
        return shown;
    }
    // Whether this known window overlay shows now, and whether its name is
    // `title` now.
    struct Seen {
        bool shows{}, named{};
    };
    Seen seen(std::uint32_t number, const std::string& title) const {
        const auto it = known().find(number);
        if (it == known().end()) {
            return {};
        }
        char name[256]{};
        vr::EVROverlayError error{};
        vr_overlay()->GetOverlayName(it->second, name, sizeof(name), &error);
        return {vr_overlay()->IsOverlayVisible(it->second),
                error == vr::VROverlayError_None && title == name};
    }

  private:
    const std::map<std::uint32_t, OverlayDiscovery::Handle>& known() const { return discovery_.known(); }
    static OverlayDiscovery::Handle find(std::uint32_t number) {
        // Built in place, as a round makes thousands of lookups.
        constexpr std::string_view prefix = "gamescope.gamescope-0.window.";
        char key[48];
        prefix.copy(key, prefix.size());
        *std::to_chars(key + prefix.size(), key + sizeof(key) - 1, number).ptr = '\0';
        vr::VROverlayHandle_t handle{};
        return vr_overlay()->FindOverlay(key, &handle) == vr::VROverlayError_None ? handle : 0;
    }
    // Gamescope names each window's overlay after its window's title.
    void read_names() {
        names_.clear();
        for (const auto& [number, handle] : known()) {
            char name[256]{};
            vr::EVROverlayError error{};
            vr_overlay()->GetOverlayName(handle, name, sizeof(name), &error);
            if (error == vr::VROverlayError_None && *name) {
                names_[number] = name;
            }
        }
    }
    std::map<std::uint32_t, std::string> names_;

  public:
    // When named() last read the overlay names; -1 before the first round.
    double names_read() const { return names_read_; }
    // The one window overlay named `title`, as of the last round; none when
    // several share it.
    std::optional<std::uint32_t> named(const std::string& title) const {
        std::optional<std::uint32_t> found;
        for (const auto& [number, name] : names_) {
            if (!title.empty() && name == title) {
                if (found) {
                    return {};
                }
                found = number;
            }
        }
        return found;
    }
    OverlayDiscovery discovery_;
    double names_read_{-1};
};
// Debugging: the status line shows where typing goes, and which window had
// Gamescope's keys when the laser last came onto the keyboard. Code-only;
// keep it false in releases.
constexpr bool show_input_target = false;
// Debugging: the journal gets DashboardFocus's clicks, focus samples and
// decisions with monotonic times, for timing them against each other. Window
// titles, keys and text are never logged. Built only with CMake's
// FRAMEKEYBOARD_FOCUS_TRACE; off in releases.
#ifdef FRAMEKEYBOARD_FOCUS_TRACE
constexpr bool trace_focus = true;
#else
constexpr bool trace_focus = false;
#endif
// Measuring: once a second while the panel is worn, the journal gets the
// loop's frames, its longest gap between frame starts, how many gaps came
// late (over 1.25 of its 60 Hz period, 20.8 ms) and how many missed a
// whole frame (over two periods), for comparing typing with and without
// conversion in the way. Times only. Built only with CMake's FRAMEKEYBOARD_FRAME_TRACE;
// off in releases. The conversion worker logs each conversion's time.
#ifdef FRAMEKEYBOARD_FRAME_TRACE
constexpr bool trace_frames = true;
#else
constexpr bool trace_frames = false;
#endif
// trace_frames' count for one second of smooth frames.
struct FrameTrace {
    std::chrono::steady_clock::time_point started, last;
    std::chrono::steady_clock::duration longest{};
    int frames{}, late{}, missed{};
    void frame(std::chrono::steady_clock::time_point at) {
        using std::chrono::steady_clock;
        if (last != steady_clock::time_point{}) {
            const auto gap = at - last;
            longest = std::max(longest, gap);
            late += gap > std::chrono::microseconds(20833);
            missed += gap > std::chrono::microseconds(33333);
        } else {
            started = at;
        }
        last = at;
        ++frames;
        if (at - started >= std::chrono::seconds(1)) {
            // One write, so the worker's conversion-trace lines never land
            // inside this one.
            std::ostringstream line;
            line << "frame-trace frames=" << frames << " longest="
                 << std::chrono::duration<double, std::milli>(longest).count() << "ms late=" << late
                 << " missed=" << missed << '\n';
            std::cout << line.str() << std::flush;
            *this = {};
            started = last = at;
        }
    }
};
// Whether SteamVR's laser is on one of Steam's dashboard overlays, such as
// valve.steam.gamepadui.bar: its hover target is the last overlay the laser
// moved over.
bool steam_hover_target(const char* key) {
    vr::VROverlayHandle_t handle{};
    return vr_overlay()->FindOverlay(key, &handle) == vr::VROverlayError_None && handle &&
           vr_overlay()->IsHoverTargetOverlay(handle);
}
// How far along a laser it meets one of Steam's dashboard overlays, if that
// overlay shows and the laser meets it.
std::optional<double> steam_ray_hit(const char* key, const Ray& ray) {
    vr::VROverlayHandle_t handle{};
    if (vr_overlay()->FindOverlay(key, &handle) != vr::VROverlayError_None || !handle ||
        !vr_overlay()->IsOverlayVisible(handle)) {
        return {};
    }
    const auto params = intersection_params(ray);
    vr::VROverlayIntersectionResults_t result{};
    if (!vr_overlay()->ComputeOverlayIntersection(handle, &params, &result)) {
        return {};
    }
    return result.fDistance;
}
// "12.345", as trace_focus logs monotonic times and windows.
[[maybe_unused]] std::string trace_time(double seconds) {
    char text[32];
    std::snprintf(text, sizeof(text), "%.3f", seconds);
    return text;
}
[[maybe_unused]] std::string trace_window(std::uint32_t id) {
    char text[16];
    std::snprintf(text, sizeof(text), "%#x", id);
    return text;
}
// The window with Gamescope's keys, by kind: app titles stay out of the
// journal. Other Steam windows go by Steam's own part name, as target_name's.
[[maybe_unused]] std::string trace_keys(const KeyboardFocusProbe::Window& window, bool page) {
    if (page) {
        return "steam-page";
    }
    if (!window.steam) {
        return "window " + trace_window(window.id);
    }
    const auto at = window.title.find("gamepadui.");
    return at == std::string::npos
               ? "steam-other"
               : "steam:" + window.title.substr(at + 10, window.title.find(' ', at) - at - 10);
}
// What one focus sample did to DashboardFocus.
[[maybe_unused]] const char* trace_decision(bool was_focused, bool was_pending,
                                            const DashboardFocus& focus) {
    if (was_focused != focus.focused()) {
        return focus.focused() ? "blocked" : was_pending ? "the click chose the app" : "another app";
    }
    if (focus.click_pending()) {
        return "click kept";
    }
    if (was_pending) {
        return "click cancelled";
    }
    return focus.focused() ? "still blocked" : "open";
}
// A KeyboardFocusProbe window, short: Steam's dashboard windows are named
// "SteamVR - valve.steam.gamepadui.<part> (<handle>)", the main one "SteamVR".
[[maybe_unused]] std::string target_name(const KeyboardFocusProbe::Window& window) {
    if (!window.id) {
        return "unknown";
    }
    if (window.steam) {
        auto part = window.title;
        if (const auto at = part.find("gamepadui."); at != std::string::npos) {
            part = part.substr(at + 10, part.find(' ', at) - at - 10);
        } else if (part == "SteamVR") {
            part = "main";
        }
        return "Steam dashboard (" + part + ")";
    }
    return window.title.empty() ? "untitled window" : window.title;
}
// The Keep open icon turns amber while its panel types into a window out of sight.
struct HiddenFocusCue {
    std::unique_ptr<DesktopFocus> focus;
    WindowOverlays overlays;
    FocusVisibility visibility;
    std::uint32_t last_window{};
    std::uint64_t windows_changed{}; // DesktopFocus's list, as last given to visibility
    // Sampled only while the panel shows; hidden, it costs nothing and keeps
    // what it found and learned.
    // `ray`: the dashboard laser, read only to learn which window overlay was clicked.
    bool update(bool enabled, bool shown, bool typing_to_focus, double now,
                const std::function<std::optional<Ray>()>& ray) {
        if (!enabled) {
            // The overlay cache stays: the window laser reads it with Focus
            // mode off too, and a reset would repeat the first full round.
            visibility.reset();
            return false;
        }
        if (!shown) {
            visibility.pause();
            return false;
        }
        if (!focus) {
            // Gamescope publishes its focus on its first X display, where Steam runs.
            const char* display = std::getenv("DISPLAY");
            focus = std::make_unique<DesktopFocus>(display && *display ? display : ":0");
        }
        // Copied only when Gamescope's window list changed, as windows come and go.
        if (const auto changed = focus->windows_changed(); changed != windows_changed) {
            windows_changed = changed;
            visibility.windows(focus->windows());
        }
        overlays.discover(now);
        if (!overlays.ready()) {
            // A partial list could leave the focused window's overlay out.
            visibility.pause();
            return false;
        }
        const auto window = focus->window();
        FocusVisibility::Sample sample{window.id, {}, overlays.visible()};
        sample.title = focus->title();
        sample.named = overlays.named(sample.title);
        sample.now = now;
        sample.names_read = overlays.names_read();
        // Read only when focus just moved: the click that moved it is under the laser.
        if (window.id != last_window && sample.visible.size() > 1) {
            if (const auto laser = ray()) {
                sample.pointed = overlays.pointed(*laser, sample.visible);
            }
        }
        last_window = window.id;
        if (window.app) {
            // A Steam game shows through its own overlay.
            const auto key = "valve.steam.desktopgame." + std::to_string(window.app);
            vr::VROverlayHandle_t handle{};
            if (vr_overlay()->FindOverlay(key.c_str(), &handle) == vr::VROverlayError_None && handle) {
                sample.app_visible = vr_overlay()->IsOverlayVisible(handle);
            }
        }
        // Learning continues while typing goes elsewhere, so a later switch is known.
        visibility.update(sample);
        return typing_to_focus && visibility.hidden();
    }
    // The focus tooltip's name for the focused app window: SteamOS's Desktop
    // runs nested, and its window's own title is a hint about grabbing input.
    std::string title() const {
        if (!focus) {
            return {};
        }
        return focus->focused() ? "KDE Desktop" : focus->title();
    }
};
void check(vr::EVROverlayError error, const char* operation) {
    if (error != vr::VROverlayError_None) {
        throw std::runtime_error(std::string(operation) + ": " +
                                 vr_overlay()->GetOverlayErrorNameFromEnum(error));
    }
}
Transform from_vr(const vr::HmdMatrix34_t& pose) {
    Transform result{};
    for (std::size_t r = 0; r < 3; ++r) {
        for (std::size_t c = 0; c < 4; ++c) {
            result[r][c] = pose.m[r][c];
        }
    }
    return result;
}
bool pointer_device(vr::TrackedDeviceIndex_t device) {
    if (device >= vr::k_unMaxTrackedDeviceCount) {
        return false;
    }
    const auto kind = vr_system()->GetTrackedDeviceClass(device);
    return kind == vr::TrackedDeviceClass_Controller || kind == vr::TrackedDeviceClass_HMD;
}
std::optional<Transform> read_pointer_pose(vr::TrackedDeviceIndex_t device) {
    if (!pointer_device(device)) {
        return {};
    }
    // Dashboard overlays receive laser events even when legacy controller input
    // is unavailable. Query tracking separately; a missing button state is not
    // evidence that the controller is untracked or its trigger was released.
    vr::TrackedDevicePose_t poses[vr::k_unMaxTrackedDeviceCount]{};
    vr_system()->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseStanding, 0, poses,
                                                 vr::k_unMaxTrackedDeviceCount);
    const auto& pose = poses[device];
    if (!pose.bPoseIsValid || !pose.bDeviceIsConnected) {
        return {};
    }
    return from_vr(pose.mDeviceToAbsoluteTracking);
}
struct GrabSample {
    bool active{}, held{}, pressed{};
    vr::TrackedDeviceIndex_t device{vr::k_unTrackedDeviceIndexInvalid};
    double stick_y{};
    std::array<double, 3> ray_direction{0, 0, -1};
};
class GrabInput {
  public:
    void reset() {
        for (auto& latch : latches_) {
            latch.reset();
        }
    }
    bool connect(bool pc) {
        pc_ = pc;
        auto input = vr_input();
        if (!input || !vr_models()) {
            return false;
        }
        ready_ = input->GetInputSourceHandle("/user/hand/left", &hands_[0]) == vr::VRInputError_None &&
                 input->GetInputSourceHandle("/user/hand/right", &hands_[1]) == vr::VRInputError_None;
        if (pc_ && ready_ &&
            input->GetActionSetHandle("/actions/feedback", &actions_) == vr::VRInputError_None) {
            action_ready_ =
                input->GetActionHandle("/actions/feedback/in/grab", &grab_) == vr::VRInputError_None;
        }
        return ready_;
    }
    std::array<GrabSample, 2> poll(std::optional<vr::TrackedDeviceIndex_t> laser_device = {}) {
        std::array<GrabSample, 2> result{};
        if (!ready_) {
            return result;
        }
        vr::VRActiveActionSet_t active{};
        active.ulActionSet = actions_;
        const bool actions =
            action_ready_ && !laser_device &&
            vr_input()->UpdateActionState(&active, sizeof(active), 1) == vr::VRInputError_None;
        for (std::size_t i = 0; i < hands_.size(); ++i) {
            const auto role =
                i == 0 ? vr::TrackedControllerRole_LeftHand : vr::TrackedControllerRole_RightHand;
            const auto device = vr_system()->GetTrackedDeviceIndexForControllerRole(role);
            if (laser_device && device != *laser_device) {
                latches_[i].reset();
                continue;
            }
            if (device != devices_[i]) {
                latches_[i].reset();
                devices_[i] = device;
                sticks_[i] = {};
            }
            char model[1024]{};
            vr::ETrackedPropertyError error{};
            vr_system()->GetStringTrackedDeviceProperty(device, vr::Prop_RenderModelName_String, model,
                                                        sizeof(model), &error);
            const std::string expected = i == 0 ? "{frame_controller}frame_controller_left"
                                                : "{frame_controller}frame_controller_right";
            const bool frame = !error && model == expected;
            if ((!pc_ && !frame) || device >= vr::k_unMaxTrackedDeviceCount ||
                !vr_system()->IsTrackedDeviceConnected(device)) {
                latches_[i].reset();
                sticks_[i] = {};
                continue;
            }
            vr::RenderModel_ControllerMode_State_t mode{};
            vr::RenderModel_ComponentState_t current{}, neutral{};
            vr::VRControllerState_t released{};
            auto models = vr_models();
            result[i] = {true, false, false, device};
            if (laser_device) {
                latches_[i].reset();
            } else {
                // A streamed controller may have a fully static render model.
                // Read the hand-specific click first, without reserving any
                // system action or overriding the scene's priority.
                std::optional<double> angle;
                vr::InputDigitalActionData_t button{};
                if (actions &&
                    vr_input()->GetDigitalActionData(grab_, &button, sizeof(button), hands_[i]) ==
                        vr::VRInputError_None &&
                    button.bActive) {
                    angle = button.bState ? 9.5 : 0.;
                } else if (pc_) {
                    vr::VRControllerState_t state{};
                    if (vr_system()->GetControllerState(device, &state, sizeof(state))) {
                        angle = (state.ulButtonPressed & vr::ButtonMaskFromId(vr::k_EButton_Grip)) ? 9.5
                                                                                                   : 0.;
                    }
                }
                if (frame && (!angle || *angle == 0.) &&
                    models->GetComponentStateForDevicePath(model, "button_grip", hands_[i], &mode,
                                                           &current) &&
                    models->GetComponentState(model, "button_grip", &released, &mode, &neutral)) {
                    angle = component_rotation_degrees(from_vr(neutral.mTrackingToComponentRenderModel),
                                                       from_vr(current.mTrackingToComponentRenderModel));
                }
                const auto grip = latches_[i].update(angle);
                result[i].held = grip.held;
                result[i].pressed = grip.pressed;
            }
            if (frame && (laser_device || result[i].held)) {
                auto& stick = sticks_[i];
                if (!stick.attempted) {
                    stick.attempted = true;
                    vr::RenderModel_ComponentState_t rest{}, up{}, tip{};
                    vr::VRControllerState_t full_up{};
                    full_up.rAxis[0].y = 1;
                    stick.ready =
                        models->GetComponentState(model, "thumbstick", &released, &mode, &rest) &&
                        models->GetComponentState(model, "thumbstick", &full_up, &mode, &up) &&
                        stick.axis.calibrate(from_vr(rest.mTrackingToComponentRenderModel),
                                             from_vr(up.mTrackingToComponentRenderModel));
                    if (models->GetComponentState(model, "tip", &released, &mode, &tip)) {
                        for (std::size_t r = 0; r < 3; ++r) {
                            stick.ray_direction[r] = -tip.mTrackingToComponentLocal.m[r][2];
                        }
                    }
                }
                vr::RenderModel_ComponentState_t current_stick{};
                if (stick.ready && models->GetComponentStateForDevicePath(model, "thumbstick", hands_[i],
                                                                          &mode, &current_stick)) {
                    result[i].stick_y =
                        stick.axis.read(from_vr(current_stick.mTrackingToComponentRenderModel));
                }
                result[i].ray_direction = stick.ray_direction;
            }
        }
        return result;
    }
    GrabSample laser_sample(vr::TrackedDeviceIndex_t device) {
        GrabSample fallback;
        fallback.device = device;
        // AUX captures the HMD, which has no thumbstick. Never borrow another
        // device's stick, and retain pose-only dragging if sampling is unavailable.
        if (device >= vr::k_unMaxTrackedDeviceCount ||
            vr_system()->GetTrackedDeviceClass(device) != vr::TrackedDeviceClass_Controller) {
            return fallback;
        }
        for (const auto& sample : poll(device)) {
            if (sample.active && sample.device == device) {
                return sample;
            }
        }
        return fallback;
    }

  private:
    bool pc_{}, action_ready_{};
    vr::VRActionSetHandle_t actions_{};
    vr::VRActionHandle_t grab_{};
    struct Stick {
        ComponentAxis axis;
        std::array<double, 3> ray_direction{0, 0, -1};
        bool attempted{}, ready{};
    };
    std::array<Stick, 2> sticks_{};
    std::array<vr::VRInputValueHandle_t, 2> hands_{};
    std::array<GripLatch, 2> latches_{};
    bool ready_{};
    std::array<vr::TrackedDeviceIndex_t, 2> devices_{
        {vr::k_unTrackedDeviceIndexInvalid, vr::k_unTrackedDeviceIndexInvalid}};
};
// Any controller's thumbstick tilt, x right and y up, from its render-model
// component: the dashboard owns the controllers' input actions, but reading
// the model takes nothing from it, as for the grip.
class StickReader {
  public:
    std::optional<std::pair<double, double>> read(vr::TrackedDeviceIndex_t device, double now) {
        if (device >= vr::k_unMaxTrackedDeviceCount ||
            vr_system()->GetTrackedDeviceClass(device) != vr::TrackedDeviceClass_Controller) {
            return {};
        }
        auto models = vr_models();
        auto& stick = sticks_[device];
        vr::RenderModel_ControllerMode_State_t mode{};
        // A controller can appear before its role or model components are
        // known, so a failed setup is retried, at most once a second.
        if (!stick.ready && now >= stick.retry_at) {
            stick.retry_at = now + 1;
            const auto role = vr_system()->GetControllerRoleForTrackedDeviceIndex(device);
            char model[1024]{};
            vr::ETrackedPropertyError error{};
            vr_system()->GetStringTrackedDeviceProperty(device, vr::Prop_RenderModelName_String, model,
                                                        sizeof(model), &error);
            vr::VRControllerState_t released{}, right{}, up{};
            right.rAxis[0].x = 1;
            up.rAxis[0].y = 1;
            vr::RenderModel_ComponentState_t rest{}, full_right{}, full_up{};
            auto input = vr_input();
            stick.model = model;
            stick.ready = !error && models && input &&
                          (role == vr::TrackedControllerRole_LeftHand ||
                           role == vr::TrackedControllerRole_RightHand) &&
                          input->GetInputSourceHandle(role == vr::TrackedControllerRole_LeftHand
                                                          ? "/user/hand/left"
                                                          : "/user/hand/right",
                                                      &stick.source) == vr::VRInputError_None &&
                          models->GetComponentState(model, "thumbstick", &released, &mode, &rest) &&
                          models->GetComponentState(model, "thumbstick", &right, &mode, &full_right) &&
                          models->GetComponentState(model, "thumbstick", &up, &mode, &full_up) &&
                          stick.x.calibrate(from_vr(rest.mTrackingToComponentRenderModel),
                                            from_vr(full_right.mTrackingToComponentRenderModel)) &&
                          stick.y.calibrate(from_vr(rest.mTrackingToComponentRenderModel),
                                            from_vr(full_up.mTrackingToComponentRenderModel));
        }
        vr::RenderModel_ComponentState_t current{};
        if (!stick.ready || !models->GetComponentStateForDevicePath(stick.model.c_str(), "thumbstick",
                                                                    stick.source, &mode, &current)) {
            return {};
        }
        const auto pose = from_vr(current.mTrackingToComponentRenderModel);
        return std::pair{stick.x.read(pose), stick.y.read(pose)};
    }
    // Controllers came, went or changed hands.
    void forget() { sticks_ = {}; }

  private:
    struct Stick {
        bool ready{};
        double retry_at{};
        std::string model;
        vr::VRInputValueHandle_t source{};
        ComponentAxis x, y;
    };
    std::array<Stick, vr::k_unMaxTrackedDeviceCount> sticks_{};
};
// A Frame controller's laser click, read from its render model, so a capture
// can end on its release even when the laser is off our overlays and SteamVR
// sends us no button event. The dashboard clicks on the trigger and on the
// bumper, so both are read. Other controllers are not watched.
class TriggerWatch {
  public:
    void begin(vr::TrackedDeviceIndex_t device, double now, bool require_observed_hold = false) {
        neutral_.reset();
        bumper_.reset();
        release_.begin(now, require_observed_hold);
        auto models = vr_models();
        auto input = vr_input();
        if (!models || !input) {
            return;
        }
        const auto role = vr_system()->GetControllerRoleForTrackedDeviceIndex(device);
        if (role != vr::TrackedControllerRole_LeftHand && role != vr::TrackedControllerRole_RightHand) {
            return;
        }
        const bool left = role == vr::TrackedControllerRole_LeftHand;
        char model[1024]{};
        vr::ETrackedPropertyError error{};
        vr_system()->GetStringTrackedDeviceProperty(device, vr::Prop_RenderModelName_String, model,
                                                    sizeof(model), &error);
        const std::string expected = left ? "{frame_controller}frame_controller_left"
                                          : "{frame_controller}frame_controller_right";
        if (error || model != expected ||
            input->GetInputSourceHandle(left ? "/user/hand/left" : "/user/hand/right", &hand_) !=
                vr::VRInputError_None) {
            return;
        }
        vr::VRControllerState_t released{};
        vr::RenderModel_ControllerMode_State_t mode{};
        vr::RenderModel_ComponentState_t neutral{}, bumper{};
        if (models->GetComponentState(model, "trigger", &released, &mode, &neutral)) {
            model_ = model;
            neutral_ = from_vr(neutral.mTrackingToComponentRenderModel);
            // A model without a bumper component watches the trigger alone.
            if (models->GetComponentState(model, "bumper", &released, &mode, &bumper)) {
                bumper_ = from_vr(bumper.mTrackingToComponentRenderModel);
            }
        }
    }
    void reset() {
        neutral_.reset();
        bumper_.reset();
    }
    bool watching() const { return neutral_.has_value(); }
    bool released(double now) { return release_.update(angle(), now); }
    // The trigger's pull from rest in degrees, or the bumper's 2.6 degree
    // travel while it is pressed, whichever is further; none while either
    // cannot be read.
    std::optional<double> angle() const {
        if (!neutral_) {
            return {};
        }
        const auto pull = rotation("trigger", *neutral_);
        if (!pull || !bumper_) {
            return pull;
        }
        const auto bumper = rotation("bumper", *bumper_);
        if (!bumper) {
            return {};
        }
        return std::max(*pull, *bumper);
    }

  private:
    std::optional<double> rotation(const char* component, const Transform& neutral) const {
        vr::RenderModel_ControllerMode_State_t mode{};
        vr::RenderModel_ComponentState_t current{};
        if (!vr_models()->GetComponentStateForDevicePath(model_.c_str(), component, hand_, &mode,
                                                         &current)) {
            return {};
        }
        return component_rotation_degrees(neutral, from_vr(current.mTrackingToComponentRenderModel));
    }

    std::string model_;
    vr::VRInputValueHandle_t hand_{};
    std::optional<Transform> neutral_, bumper_;
    TriggerReleaseGuard release_;
};
class LaserDrag {
  public:
    explicit LaserDrag(bool pc) : pc_(pc) {}
    bool start(const GrabSample& input, const PanelPlacement& placement, double now, MoveSource source,
               unsigned pointer = 0) {
        const auto pose = read_pointer_pose(input.device);
        if (!pose || !capture_.begin(source, input.device, pointer)) {
            return false;
        }
        started_ = updated_ = now;
        transform_.begin(*pose, placement.transform(), input.ray_direction);
        scroll_ = {};
        trigger_.reset();
        if (source == MoveSource::Laser) {
            trigger_.begin(input.device, now, pc_);
        }
        return true;
    }
    // A corner resizer press: the panel scales with the holding laser's ray.
    bool start_resize(vr::TrackedDeviceIndex_t device, unsigned pointer, const PanelResize& resize,
                      double now) {
        if (!capture_.begin(MoveSource::Resize, device, pointer)) {
            return false;
        }
        resize_ = resize;
        started_ = updated_ = now;
        trigger_.begin(device, now, pc_);
        return true;
    }
    // A curve bar held by this controller: the ends follow the hand's pull
    // and its laser's twist (PanelBend). Held by the grip, or by the trigger
    // like a resize, with the pointer that pressed it. `panel`, `width` and
    // `curvature` as shown, so the pull follows the face in sight; `handle`
    // is the held bar's middle and `ray` its laser now.
    bool start_bend(vr::TrackedDeviceIndex_t device, unsigned pointer, bool by_grip,
                    const Transform& panel, double width, double curvature, const Vector3& handle,
                    const Ray& ray, double now) {
        const auto pose = read_pointer_pose(device);
        if (!pose || !capture_.begin(MoveSource::Curve, device, pointer, by_grip)) {
            return false;
        }
        bend_.begin(panel, width, curvature, handle, position(*pose), ray.origin, ray.direction);
        started_ = updated_ = now;
        trigger_.reset();
        if (!by_grip) {
            trigger_.begin(device, now, pc_);
        }
        return true;
    }
    // A lost hand or laser, or the movement time limit, ends the bend,
    // keeping the curve reached; a laser grazing the twist's plane keeps it
    // for now. `pose` and `ray` come from the frame's one pose query.
    bool bend(PanelPlacement& placement, double now, const std::optional<Transform>& pose,
              const std::optional<Ray>& ray) {
        if (!pose || !ray || now - started_ > 30) {
            stop();
            return false;
        }
        if (const auto curvature = bend_.update(position(*pose), ray->direction)) {
            placement.set_curvature(*curvature);
        }
        return true;
    }
    // A lost ray or the movement time limit ends the resize; a ray off the
    // panel plane keeps the last size.
    bool resize(PanelPlacement& placement, double now, const std::optional<Ray>& ray) {
        if (!ray || now - started_ > 30) {
            stop();
            return false;
        }
        if (const auto width = resize_.update(*ray)) {
            placement.set_width(*width);
        }
        return true;
    }
    bool wants_scroll() const {
        return pc_ && device() != vr::k_unTrackedDeviceIndex_Hmd && scroll_.wanted(capture_);
    }
    void scroll(const vr::VREvent_t& event, double now) {
        if (wants_scroll() && event.eventAgeSeconds >= 0 && event.eventAgeSeconds < .15f) {
            const auto& s = event.data.scroll;
            scroll_.scroll(capture_, event.trackedDeviceIndex, s.cursorIndex, s.xdelta, s.ydelta,
                           event.eventType == vr::VREvent_ScrollDiscrete, now);
        }
    }
    bool update(PanelPlacement& placement, double now, double stick_y) {
        const auto pose = read_pointer_pose(device());
        if (!pose || now - started_ > 30) {
            stop();
            return false;
        }
        transform_.move_depth(pc_ ? scroll_.tilt(stick_y, now) : stick_y, now - updated_);
        updated_ = now;
        placement.set_transform(transform_.update(*pose));
        return true;
    }
    bool active() const { return capture_.active(); }
    // Held by the grip: grab-to-move, or a curve bar taken with the grip.
    bool by_grip() const { return capture_.by_grip(); }
    vr::TrackedDeviceIndex_t device() const { return capture_.device(); }
    std::optional<MoveSource> source() const { return capture_.source(); }
    bool owns_pointer(unsigned device, unsigned pointer) const {
        return capture_.owns_pointer(device, pointer);
    }
    // The narrow curve/resize overlay can move away from its laser during
    // the gesture. PC controllers retain capture even with no animated model.
    bool retain_on_leave() const {
        return laser_held() &&
               (trigger_.watching() || (pc_ && device() != vr::k_unTrackedDeviceIndex_Hmd));
    }
    bool trigger_released(double now) { return laser_held() && trigger_.released(now); }
    double held_for(double now) const { return now - started_; }
    void stop() { capture_.reset(); }

  private:
    bool laser_held() const { return active() && !capture_.by_grip(); }
    static std::array<double, 3> position(const Transform& pose) {
        return {pose[0][3], pose[1][3], pose[2][3]};
    }
    PanelDrag transform_;
    PanelResize resize_;
    PanelBend bend_;
    MoveCapture capture_;
    pc::DragScroll scroll_;
    bool pc_{};
    double started_{}, updated_{};
    TriggerWatch trigger_;
};
// Passthrough pointer. Outside the dashboard SteamVR sends overlay mouse events
// only to overlays that claim scene input, which takes input from the focused
// app. Instead read each Frame controller's pose, trigger and bumper components:
// no read takes anything away, so the app receives the trigger and bumper too.
// A trigger while its laser rests off the keyboard. It enters at rest, or still springing back
// from a release just before, and stays at rest until it rises 1°
// (TriggerReleaseGuard's "held") above the lowest angle seen there: the
// window behind may take that as a click.
struct GapTrigger {
    static constexpr double rise_degrees = 1, release_grace = .25;
    double lowest{};
    static std::optional<GapTrigger> enter(std::optional<double> angle, bool just_released) {
        if (!angle || (*angle >= rise_degrees && !just_released)) {
            return {};
        }
        return GapTrigger{*angle};
    }
    bool rests(std::optional<double> angle) {
        if (!angle) {
            return false;
        }
        lowest = std::min(lowest, *angle);
        return *angle < lowest + rise_degrees;
    }
};
struct SceneSample {
    vr::TrackedDeviceIndex_t device{vr::k_unTrackedDeviceIndexInvalid};
    std::optional<PanelHit> hit;
    std::optional<Ray> ray;
    // lost: the hand or its trigger stopped reporting while held; cancel, don't release.
    bool pressed{}, released{}, lost{};
    // The trigger's angle from rest, for GapTrigger: the app behind reads the
    // raw trigger and may take a pull well short of `pressed` as a click.
    std::optional<double> trigger;
};
class ScenePointer {
  public:
    bool connect(bool pc) {
        auto input = vr_input();
        ready_ =
            input && (pc || vr_models()) &&
            input->GetInputSourceHandle("/user/hand/left", &hands_[0].source) == vr::VRInputError_None &&
            input->GetInputSourceHandle("/user/hand/right", &hands_[1].source) == vr::VRInputError_None;
        bound_ = pc && ready_ &&
                 input->GetActionSetHandle("/actions/scene", &set_) == vr::VRInputError_None &&
                 input->GetActionHandle("/actions/scene/in/aim", &aim_) == vr::VRInputError_None &&
                 input->GetActionHandle("/actions/scene/in/click", &click_) == vr::VRInputError_None;
        return ready_;
    }
    // Forget presses without reporting them; the caller has already canceled input.
    void reset() {
        for (auto& hand : hands_) {
            hand.trigger = {};
        }
    }
    // `poses`: this frame's tracking poses, from LaserRays, which queries
    // them once a frame for every reader.
    std::array<SceneSample, 2> poll(const PanelPlacement& panel, double height_over_width,
                                    const vr::TrackedDevicePose_t* poses) {
        std::array<SceneSample, 2> result{};
        if (!ready_ || !panel.ready()) {
            return result;
        }
        vr::VRActiveActionSet_t active{};
        active.ulActionSet = set_;
        const bool actions =
            bound_ && vr_input()->UpdateActionState(&active, sizeof(active), 1) == vr::VRInputError_None;
        for (std::size_t i = 0; i < hands_.size(); ++i) {
            auto& hand = hands_[i];
            auto& sample = result[i];
            const auto device = vr_system()->GetTrackedDeviceIndexForControllerRole(
                i == 0 ? vr::TrackedControllerRole_LeftHand : vr::TrackedControllerRole_RightHand);
            if (device != hand.device) {
                // A different controller never inherits the old one's press.
                sample.lost = hand.trigger.held();
                sample.device = hand.device;
                const auto source = hand.source;
                const bool warned = hand.warned;
                hand = {};
                hand.source = source;
                hand.device = device;
                hand.warned = warned;
                if (sample.lost) {
                    continue;
                }
            }
            sample.device = device;
            if (device >= vr::k_unMaxTrackedDeviceCount) {
                continue;
            }
            vr::InputPoseActionData_t aim{};
            vr::InputDigitalActionData_t click{};
            const bool action =
                actions &&
                vr_input()->GetPoseActionDataRelativeToNow(aim_, vr::TrackingUniverseStanding, 0, &aim,
                                                           sizeof(aim),
                                                           hand.source) == vr::VRInputError_None &&
                aim.bActive &&
                vr_input()->GetDigitalActionData(click_, &click, sizeof(click), hand.source) ==
                    vr::VRInputError_None &&
                click.bActive;
            const auto& pose = action ? aim.pose : poses[device];
            if (pose.bPoseIsValid && pose.bDeviceIsConnected) {
                if (action) {
                    sample.trigger = click.bState ? 1.0 : 0.0;
                } else if (vr_models()) {
                    if (!hand.calibrated) {
                        calibrate(hand, i == 0);
                    }
                    if (hand.travel > 0) {
                        sample.trigger = click_angle(hand);
                    }
                }
            }
            const auto edges = hand.trigger.sample(action, sample.trigger, action ? .5 : hand.press,
                                                   action ? .5 : hand.release);
            sample.lost = edges.lost;
            if (edges.lost || !sample.trigger) {
                continue;
            }
            sample.pressed = edges.pressed;
            sample.released = edges.released;
            // The bound aim pose already describes the tip in standing space.
            // Render-model poses instead need the controller-local tip offset.
            const auto controller = from_vr(pose.mDeviceToAbsoluteTracking);
            const auto tip = action ? controller : compose(controller, hand.tip);
            std::array<double, 3> origin{}, direction{};
            for (std::size_t r = 0; r < 3; ++r) {
                origin[r] = tip[r][3];
                direction[r] = -tip[r][2];
            }
            sample.ray = Ray{origin, direction};
            sample.hit = panel_ray_hit(panel.transform(), panel.width(), height_over_width, origin,
                                       direction, panel.curvature());
        }
        return result;
    }
    // Pointer IDs for the two hands; SteamVR's own cursor indexes stay small.
    static unsigned pointer(std::size_t hand) { return 0x100 + static_cast<unsigned>(hand); }
    // A calibrated hand's thumbstick, x right and y up, from the component's
    // tilt; like the trigger, reading it takes nothing from the app.
    std::optional<std::pair<double, double>> stick(std::size_t index) {
        auto& hand = hands_[index];
        if (!hand.calibrated) {
            return {};
        }
        auto models = vr_models();
        vr::RenderModel_ControllerMode_State_t mode{};
        if (!std::exchange(hand.stick_tried, true)) {
            vr::VRControllerState_t released{}, right{}, up{};
            right.rAxis[0].x = 1;
            up.rAxis[0].y = 1;
            vr::RenderModel_ComponentState_t rest{}, full_right{}, full_up{};
            hand.stick_ready =
                models->GetComponentState(hand.model.c_str(), "thumbstick", &released, &mode, &rest) &&
                models->GetComponentState(hand.model.c_str(), "thumbstick", &right, &mode,
                                          &full_right) &&
                models->GetComponentState(hand.model.c_str(), "thumbstick", &up, &mode, &full_up) &&
                hand.stick_x.calibrate(from_vr(rest.mTrackingToComponentRenderModel),
                                       from_vr(full_right.mTrackingToComponentRenderModel)) &&
                hand.stick_y.calibrate(from_vr(rest.mTrackingToComponentRenderModel),
                                       from_vr(full_up.mTrackingToComponentRenderModel));
        }
        vr::RenderModel_ComponentState_t current{};
        if (!hand.stick_ready || !models->GetComponentStateForDevicePath(
                                     hand.model.c_str(), "thumbstick", hand.source, &mode, &current)) {
            return {};
        }
        const auto pose = from_vr(current.mTrackingToComponentRenderModel);
        return std::pair{hand.stick_x.read(pose), hand.stick_y.read(pose)};
    }

  private:
    struct Hand {
        vr::VRInputValueHandle_t source{};
        vr::TrackedDeviceIndex_t device{vr::k_unTrackedDeviceIndexInvalid};
        std::string model;
        bool warned{}, calibrated{};
        SceneTrigger trigger;
        bool stick_tried{}, stick_ready{};
        ComponentAxis stick_x, stick_y;
        // The laser's origin and -Z direction in controller space.
        Transform tip{{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
        Transform neutral{};
        double travel{}, press{}, release{}; // Trigger rotation in degrees.
        // The bumper's rest pose and travel, when the model animates it.
        std::optional<Transform> bumper;
        double bumper_travel{};
    };
    // Retried each frame until it succeeds: a controller can connect before its model is known.
    void calibrate(Hand& hand, bool left) {
        char model[1024]{};
        vr::ETrackedPropertyError error{};
        vr_system()->GetStringTrackedDeviceProperty(hand.device, vr::Prop_RenderModelName_String, model,
                                                    sizeof(model), &error);
        const std::string expected = left ? "{frame_controller}frame_controller_left"
                                          : "{frame_controller}frame_controller_right";
        if (error || model != expected) {
            return;
        }
        auto models = vr_models();
        vr::VRControllerState_t released{}, pulled{};
        for (auto& axis : pulled.rAxis) {
            axis.x = 1;
        }
        pulled.ulButtonPressed = vr::ButtonMaskFromId(vr::k_EButton_SteamVR_Trigger);
        vr::RenderModel_ControllerMode_State_t mode{};
        vr::RenderModel_ComponentState_t rest{}, full{}, tip{};
        if (!models->GetComponentState(model, "trigger", &released, &mode, &rest) ||
            !models->GetComponentState(model, "trigger", &pulled, &mode, &full)) {
            if (!std::exchange(hand.warned, true)) {
                std::cout << "Passthrough pointer: no trigger component on the "
                          << (left ? "left" : "right") << " controller.\n"
                          << std::flush;
            }
            return;
        }
        hand.calibrated = true;
        if (models->GetComponentState(model, "tip", &released, &mode, &tip)) {
            hand.tip = from_vr(tip.mTrackingToComponentLocal);
        }
        hand.model = model;
        hand.neutral = from_vr(rest.mTrackingToComponentRenderModel);
        hand.travel =
            component_rotation_degrees(hand.neutral, from_vr(full.mTrackingToComponentRenderModel));
        // Click near a full pull like SteamVR's laser; without a measured travel,
        // use the thresholds the line-capture release guard already relies on.
        hand.press = hand.travel >= 2 ? hand.travel * .7 : 1;
        hand.release = hand.travel >= 2 ? hand.travel * .4 : .5;
        if (hand.travel < 2) {
            hand.travel = 1;
        }
        // The dashboard laser clicks on the bumper too. The model animates it
        // from controller button 0; without it the trigger alone clicks.
        vr::VRControllerState_t bumped{};
        bumped.ulButtonPressed = vr::ButtonMaskFromId(vr::k_EButton_System);
        vr::RenderModel_ComponentState_t bumper_rest{}, bumper_down{};
        if (models->GetComponentState(model, "bumper", &released, &mode, &bumper_rest) &&
            models->GetComponentState(model, "bumper", &bumped, &mode, &bumper_down)) {
            const auto rest_pose = from_vr(bumper_rest.mTrackingToComponentRenderModel);
            const double travel = component_rotation_degrees(
                rest_pose, from_vr(bumper_down.mTrackingToComponentRenderModel));
            if (travel >= 1) {
                hand.bumper = rest_pose;
                hand.bumper_travel = travel;
            }
        }
        std::cout << "Passthrough pointer ready on the " << (left ? "left" : "right") << " controller.\n"
                  << std::flush;
    }
    // The trigger's rotation in degrees, or its full travel while the bumper
    // is pressed, whichever is further; none while either cannot be read.
    std::optional<double> click_angle(const Hand& hand) {
        const auto trigger = rotation(hand, "trigger", hand.neutral);
        if (!trigger || !hand.bumper) {
            return trigger;
        }
        const auto bumper = rotation(hand, "bumper", *hand.bumper);
        if (!bumper) {
            return {};
        }
        return std::max(*trigger, *bumper / hand.bumper_travel * hand.travel);
    }
    std::optional<double> rotation(const Hand& hand, const char* component, const Transform& neutral) {
        vr::RenderModel_ControllerMode_State_t mode{};
        vr::RenderModel_ComponentState_t current{};
        if (!vr_models()->GetComponentStateForDevicePath(hand.model.c_str(), component, hand.source,
                                                         &mode, &current)) {
            return {};
        }
        return component_rotation_degrees(neutral, from_vr(current.mTrackingToComponentRenderModel));
    }
    std::array<Hand, 2> hands_{};
    vr::VRActionSetHandle_t set_{};
    vr::VRActionHandle_t aim_{}, click_{};
    bool bound_{};
    bool ready_{};
};
// A dot where each passthrough ray meets the panel, since SteamVR draws no
// laser outside the dashboard. Each is its own small overlay, so moving it
// never repaints the keyboard texture.
class SceneCursors {
  public:
    ~SceneCursors() {
        for (auto& dot : dots_) {
            if (dot.handle) {
                destroy_overlay(dot.handle);
            }
        }
    }
    // `surface`: the face's frame where the ray meets it (curve_frame), its
    // position the point itself, so the dot also lies flat on a curved panel.
    void show(std::size_t hand, const Transform& surface) {
        auto& dot = dots_[hand];
        if (!dot.handle && !create(hand)) {
            return;
        }
        Transform world = surface;
        for (std::size_t r = 0; r < 3; ++r) {
            // Just in front of the face, so the keyboard never covers it.
            world[r][3] += surface[r][2] * .003;
        }
        if (world != dot.placed) {
            vr::HmdMatrix34_t transform{};
            for (std::size_t r = 0; r < 3; ++r) {
                for (std::size_t c = 0; c < 4; ++c) {
                    transform.m[r][c] = static_cast<float>(world[r][c]);
                }
            }
            vr_overlay()->SetOverlayTransformAbsolute(dot.handle, vr::TrackingUniverseStanding,
                                                      &transform);
            dot.placed = world;
        }
        if (!dot.visible) {
            // Recorded first: a stall's hide between the two still reads hidden (R411).
            dot.visible = true;
            vr_overlay()->ShowOverlay(dot.handle);
        }
    }
    void hide(std::size_t hand) {
        auto& dot = dots_[hand];
        if (dot.visible) {
            vr_overlay()->HideOverlay(dot.handle);
            dot.visible = false;
        }
    }
    void hide() {
        for (std::size_t hand = 0; hand < dots_.size(); ++hand) {
            hide(hand);
        }
    }

  private:
    struct Dot {
        vr::VROverlayHandle_t handle{};
        OverlayShown visible{overlays_made}; // false again after a stall hid it
        bool failed{};
        Transform placed{};
    };
    bool create(std::size_t hand) {
        auto& dot = dots_[hand];
        if (dot.failed) {
            return false;
        }
        constexpr int size = 32;
        std::array<std::uint8_t, size * size * 4> pixels{};
        for (int y = 0; y < size; ++y) {
            for (int x = 0; x < size; ++x) {
                const double r = std::hypot(x + .5 - size / 2.0, y + .5 - size / 2.0);
                // White center, dark ring for contrast on light keys, soft edge.
                const double alpha = std::clamp(15.5 - r, 0.0, 1.0);
                const std::uint8_t shade = r < 11 ? 255 : 30;
                auto* p = &pixels[static_cast<std::size_t>((y * size + x) * 4)];
                p[0] = p[1] = p[2] = shade;
                p[3] = static_cast<std::uint8_t>(alpha * 255);
            }
        }
        auto overlay = vr_overlay();
        const std::string key = "org.framekeyboard.cursor." + std::to_string(hand);
        dot.failed = create_overlay(key.c_str(), "Full Keyboard pointer", &dot.handle) !=
                         vr::VROverlayError_None ||
                     overlay->SetOverlayRaw(dot.handle, pixels.data(), size, size, 4) !=
                         vr::VROverlayError_None ||
                     overlay->SetOverlayWidthInMeters(dot.handle, .012f) != vr::VROverlayError_None ||
                     overlay->SetOverlaySortOrder(dot.handle, 1) != vr::VROverlayError_None;
        if (dot.failed && dot.handle) {
            destroy_overlay(dot.handle);
            dot.handle = 0;
        }
        return !dot.failed;
    }
    std::array<Dot, 2> dots_{};
};
// SteamVR's own laser outside the dashboard: while a passthrough ray points
// at a floating window, so a trigger pull there is a real click on
// Gamescope's overlay and focuses that window (our own ray cannot click
// another app's overlay), and for the whole of typing into a stream (R370),
// so a trigger pull on a key never reaches the PC as a gamepad's click.
// SteamVR turns its system-wide laser mode on while any visible overlay with
// mouse input has MakeOverlaysInteractiveIfVisible, as Steam's keyboard over
// games does; this overlay carries that flag, a transparent speck far below
// the floor, so the laser never lands on it. StreamLaser::window_laser
// decides when it shows.
class WindowLaser {
  public:
    // Whether a ray points at a floating window: kept true briefly after the
    // ray leaves, so the laser does not flicker at a window's edge or vanish
    // just before a pull.
    bool pointing(bool at_window, double now) {
        if (at_window) {
            until_ = now + .3;
        }
        return at_window || now < until_;
    }
    void forget_pointing() { until_ = 0; }
    void show(bool shown) { set(shown); }
    bool on() const { return on_; }
    // False once the overlay could not be made: nothing can hold the laser.
    bool available() const { return !failed_; }

  private:
    void set(bool on) {
        if (on == on_ || failed_ || (!handle_ && !create())) {
            return;
        }
        on_ = on;
        if (on) {
            vr_overlay()->ShowOverlay(handle_);
        } else {
            vr_overlay()->HideOverlay(handle_);
        }
    }
    bool create() {
        auto overlay = vr_overlay();
        const std::array<std::uint8_t, 4> pixel{};
        vr::HmdMatrix34_t pose{};
        pose.m[0][0] = pose.m[1][1] = pose.m[2][2] = 1;
        pose.m[1][3] = -100;
        failed_ = create_overlay("org.framekeyboard.window-laser", "Full Keyboard window laser",
                                 &handle_) != vr::VROverlayError_None ||
                  overlay->SetOverlayRaw(handle_, const_cast<std::uint8_t*>(pixel.data()), 1, 1, 4) !=
                      vr::VROverlayError_None ||
                  overlay->SetOverlayWidthInMeters(handle_, .01f) != vr::VROverlayError_None ||
                  overlay->SetOverlayTransformAbsolute(handle_, vr::TrackingUniverseStanding, &pose) !=
                      vr::VROverlayError_None ||
                  overlay->SetOverlayInputMethod(handle_, vr::VROverlayInputMethod_Mouse) !=
                      vr::VROverlayError_None ||
                  overlay->SetOverlayFlag(handle_, vr::VROverlayFlags_MakeOverlaysInteractiveIfVisible,
                                          true) != vr::VROverlayError_None;
        if (failed_) {
            std::cerr << "Window laser unavailable.\n";
            if (handle_) {
                destroy_overlay(handle_);
                handle_ = 0;
            }
        }
        return !failed_;
    }
    vr::VROverlayHandle_t handle_{};
    // Off again after a stall hid it, so a decision to keep it on shows it (R405).
    OverlayShown on_{overlays_made};
    bool failed_{};
    double until_{};
};
// Each pointer's laser in the world: a controller's from its tip component
// along -Z, as SteamVR draws it, and the head cursor's straight ahead.
class LaserRays {
  public:
    // One tracking-pose read per frame serves every ray in it.
    void begin_frame(double now) {
        now_ = now;
        posed_ = false;
        shared_ = {};
    }
    // A ray the passthrough pointer already computed this frame, from the
    // same tip component; reading it needs no second pose query.
    void share(vr::TrackedDeviceIndex_t device, const Ray& ray) {
        for (auto& slot : shared_) {
            if (!slot) {
                slot = std::pair{device, ray};
                return;
            }
        }
    }
    // Device classes, roles and laser tips change only with these device
    // events; until then they are read once instead of every frame.
    static bool invalidates(std::uint32_t event) {
        return event == vr::VREvent_TrackedDeviceActivated ||
               event == vr::VREvent_TrackedDeviceDeactivated ||
               event == vr::VREvent_TrackedDeviceUpdated ||
               event == vr::VREvent_TrackedDeviceRoleChanged;
    }
    void forget() {
        devices_.fill({});
        hands_.reset();
    }
    // The left and right hand controllers' device indices.
    std::array<vr::TrackedDeviceIndex_t, 2> hands() {
        if (!hands_) {
            hands_ = {
                vr_system()->GetTrackedDeviceIndexForControllerRole(vr::TrackedControllerRole_LeftHand),
                vr_system()->GetTrackedDeviceIndexForControllerRole(
                    vr::TrackedControllerRole_RightHand)};
        }
        return *hands_;
    }
    // A device's pose this frame, from the same query as its ray.
    std::optional<Transform> pose(vr::TrackedDeviceIndex_t device) {
        if (device >= vr::k_unMaxTrackedDeviceCount) {
            return {};
        }
        const auto& state = poses()[device];
        if (!state.bPoseIsValid || !state.bDeviceIsConnected) {
            return {};
        }
        return from_vr(state.mDeviceToAbsoluteTracking);
    }
    // This frame's tracking poses, queried on the first call in a frame.
    const vr::TrackedDevicePose_t* poses() {
        if (!posed_) {
            vr_system()->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseStanding, 0, poses_.data(),
                                                         vr::k_unMaxTrackedDeviceCount);
            posed_ = true;
        }
        return poses_.data();
    }
    std::optional<Ray> read(vr::TrackedDeviceIndex_t device) {
        if (device >= vr::k_unMaxTrackedDeviceCount) {
            return {};
        }
        for (const auto& slot : shared_) {
            if (slot && slot->first == device) {
                return slot->second;
            }
        }
        auto& info = devices_[device];
        if (!info || (!info->complete && now_ >= info->retry)) {
            info = describe(device);
        }
        if (info->kind != vr::TrackedDeviceClass_Controller &&
            info->kind != vr::TrackedDeviceClass_HMD) {
            return {};
        }
        const auto& state = poses()[device];
        if (!state.bPoseIsValid || !state.bDeviceIsConnected) {
            return {};
        }
        const auto pose = from_vr(state.mDeviceToAbsoluteTracking);
        Ray ray{};
        ray.direction = {};
        for (std::size_t r = 0; r < 3; ++r) {
            ray.origin[r] = pose[r][3];
            for (std::size_t c = 0; c < 3; ++c) {
                ray.origin[r] += pose[r][c] * info->tip[c][3];
                ray.direction[r] -= pose[r][c] * info->tip[c][2];
            }
        }
        return ray;
    }

  private:
    static constexpr Transform identity{{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
    struct Device {
        vr::ETrackedDeviceClass kind{};
        // A controller's laser origin and -Z direction; the head cursor's is its own pose.
        Transform tip = identity;
        // A controller may connect before its render model is known: retry each second.
        bool complete{};
        double retry{};
    };
    Device describe(vr::TrackedDeviceIndex_t device) const {
        Device result{vr_system()->GetTrackedDeviceClass(device), identity, true, now_ + 1};
        if (result.kind != vr::TrackedDeviceClass_Controller) {
            return result;
        }
        char model[1024]{};
        vr::ETrackedPropertyError error{};
        vr_system()->GetStringTrackedDeviceProperty(device, vr::Prop_RenderModelName_String, model,
                                                    sizeof(model), &error);
        vr::VRControllerState_t released{};
        vr::RenderModel_ControllerMode_State_t mode{};
        vr::RenderModel_ComponentState_t state{};
        result.complete = !error && model[0] && vr_models() &&
                          vr_models()->GetComponentState(model, "tip", &released, &mode, &state);
        if (result.complete) {
            result.tip = from_vr(state.mTrackingToComponentLocal);
        }
        return result;
    }
    std::array<std::optional<Device>, vr::k_unMaxTrackedDeviceCount> devices_{};
    std::array<vr::TrackedDevicePose_t, vr::k_unMaxTrackedDeviceCount> poses_{};
    std::optional<std::array<vr::TrackedDeviceIndex_t, 2>> hands_;
    std::array<std::optional<std::pair<vr::TrackedDeviceIndex_t, Ray>>, 2> shared_{};
    double now_{};
    bool posed_{};
};
ResizeCorner corner_of(std::size_t side) {
    return side == 0 ? ResizeCorner::Left : ResizeCorner::Right;
}
// The bracket follows the case's corner radius, which scales with the panel.
// Quantized to 0.25 mm so a resize redraws the image only now and then.
ResizerShape resizer_shape(const PanelView& view, double width) {
    const double radius = view.theme->surface_radius * width / panel_width;
    return {std::round(radius * 4000) / 4000};
}
// Whether a resizer's square, in panel pixels, overlaps an open dropdown or a
// flick preview. Both may extend past the case, where the resizer, in front of
// the keyboard, would otherwise take their clicks.
bool resizer_covers_popup(const PanelView& view, double width, std::size_t side,
                          const ResizerShape& shape) {
    const auto body = panel_case_bounds(view);
    const double half = shape.half_size() * panel_width / width;
    return covers_popup(view, {(side == 1 ? body.x + body.width : body.x) - half,
                               body.y + body.height - half, 2 * half, 2 * half});
}
// `frame`'s rotation placed at `point`, for a dot lying on that face.
Transform frame_at(Transform frame, const Vector3& point) {
    for (std::size_t r = 0; r < 3; ++r) {
        frame[r][3] = point[r];
    }
    return frame;
}
// A bottom case corner's frame on the face (curve_frame): a resizer sits
// there turned with the bend, so the resizer helpers take it with no offset.
Transform corner_frame(const PanelView& view, const PanelPlacement& panel, std::size_t side) {
    const auto corner = case_corner(view, panel.width(), side == 1, true);
    return curve_frame(panel.transform(), panel.width(), panel.curvature(), corner.right, corner.up);
}
// Two small overlays beside the keyboard, index 0 left and 1 right, each
// fading with a laser's reach and taking SteamVR's laser only while shown:
// the corner resizers and the curve bars. This keeps what both share: the
// creation flags, laser input switched with visibility, event polling with
// one final drain after hiding, and pose, opacity and visibility sent only
// when they change. Each is its own overlay, so fading never repaints the
// keyboard texture. The watchdog thread hides them by their published
// handles, 0 until created.
class SideOverlays {
  public:
    struct Slot {
        vr::VROverlayHandle_t handle{};
        OverlayShown visible{overlays_made}; // false again after a stall hid it (R405)
        bool drain{};
        double shown_alpha{-1};
        Transform placed{};
        ResizerFade fade;
        NativePointerInputPolicy native_input;
    };
    // `key` gets the side's index appended; `name` is SteamVR's, `label` the log's.
    SideOverlays(std::string key, std::string name, std::string label)
        : key_(std::move(key)), name_(std::move(name)), label_(std::move(label)) {}
    ~SideOverlays() {
        for (std::size_t side = 0; side < slots_.size(); ++side) {
            destroy(side);
        }
    }
    SideOverlays(const SideOverlays&) = delete;
    SideOverlays& operator=(const SideOverlays&) = delete;
    Slot& operator[](std::size_t side) { return slots_[side]; }
    const Slot& operator[](std::size_t side) const { return slots_[side]; }
    // The side's overlay, sorted in front of the keyboard, shown in the
    // dashboard, taking several lasers, and none until shown. False, with a
    // line in the log, when SteamVR refuses.
    bool create(std::size_t side) {
        auto& slot = slots_[side];
        auto overlay = vr_overlay();
        const std::string key = key_ + std::to_string(side);
        bool ok = create_overlay(key.c_str(), name_.c_str(), &slot.handle) == vr::VROverlayError_None;
        if (ok) {
            slot.native_input.reset();
            ok = overlay->SetOverlaySortOrder(slot.handle, 1) == vr::VROverlayError_None &&
                 set_native_input(slot, false);
            for (const auto flag :
                 {vr::VROverlayFlags_VisibleInDashboard, vr::VROverlayFlags_MultiCursor}) {
                ok = ok && overlay->SetOverlayFlag(slot.handle, flag, true) == vr::VROverlayError_None;
            }
        }
        if (!ok) {
            fail(side);
            return false;
        }
        return true;
    }
    // Gives the side's overlay up, as when its own setup failed.
    void fail(std::size_t side) {
        destroy(side);
        std::cout << label_ << " unavailable.\n" << std::flush;
    }
    // A hidden overlay receives no laser events: after one final drain its
    // queue is left alone, saving an IPC call per frame, also while idle.
    bool poll(std::size_t side, vr::VREvent_t& event) {
        auto& slot = slots_[side];
        if (!slot.handle || (!slot.visible && !slot.drain)) {
            return false;
        }
        if (vr_overlay()->PollNextOverlayEvent(slot.handle, &event, sizeof(event))) {
            return true;
        }
        slot.drain = slot.visible;
        return false;
    }
    bool set_native_input(bool enabled, bool force = false) {
        preferred_native_input_ = enabled;
        bool ready = true;
        for (auto& slot : slots_) {
            if (slot.handle) {
                ready = set_native_input(slot, enabled && slot.visible, force) && ready;
            }
        }
        return ready;
    }
    // Places the side at `world` with `alpha` opacity and shows it, taking
    // the laser while the keyboard does.
    void show(std::size_t side, const Transform& world, double alpha) {
        auto& slot = slots_[side];
        auto overlay = vr_overlay();
        if (world != slot.placed) {
            vr::HmdMatrix34_t transform{};
            for (std::size_t r = 0; r < 3; ++r) {
                for (std::size_t c = 0; c < 4; ++c) {
                    transform.m[r][c] = static_cast<float>(world[r][c]);
                }
            }
            overlay->SetOverlayTransformAbsolute(slot.handle, vr::TrackingUniverseStanding, &transform);
            slot.placed = world;
        }
        if (std::abs(alpha - slot.shown_alpha) > .004 || (alpha == 1 && slot.shown_alpha != 1)) {
            overlay->SetOverlayAlpha(slot.handle, static_cast<float>(alpha));
            slot.shown_alpha = alpha;
        }
        if (!slot.visible) {
            // Recorded first: a stall's hide between the two still reads hidden (R411).
            slot.visible = true;
            overlay->ShowOverlay(slot.handle);
        }
        set_native_input(slot, preferred_native_input_);
    }
    // Out of sight, its fade left as it is: it faded out, or its image failed.
    void conceal(std::size_t side) {
        auto& slot = slots_[side];
        if (slot.visible) {
            vr_overlay()->HideOverlay(slot.handle);
            slot.visible = false;
            slot.drain = true;
        }
        if (slot.handle) {
            set_native_input(slot, false);
        }
    }
    // At once, without fading, so it never takes the laser meanwhile.
    void hide(std::size_t side) {
        slots_[side].fade.reset();
        conceal(side);
    }
    void hide() {
        for (std::size_t side = 0; side < slots_.size(); ++side) {
            hide(side);
        }
    }
    bool visible(std::size_t side) const { return slots_[side].visible; }

  private:
    void destroy(std::size_t side) {
        auto& slot = slots_[side];
        if (slot.handle) {
            destroy_overlay(slot.handle);
        }
        slot.handle = 0;
        slot.visible = false;
    }
    bool set_native_input(Slot& slot, bool enabled, bool force = false) {
        return slot.native_input.apply(
            enabled,
            [&](bool mouse) {
                return vr_overlay()->SetOverlayInputMethod(slot.handle,
                                                           mouse ? vr::VROverlayInputMethod_Mouse
                                                                 : vr::VROverlayInputMethod_None) ==
                       vr::VROverlayError_None;
            },
            force);
    }
    std::string key_, name_, label_;
    bool preferred_native_input_{};
    std::array<Slot, 2> slots_{};
};
// The two corner resizers. Both are created up front.
class CornerResizers {
  public:
    CornerResizers() {
        for (std::size_t side = 0; side < 2; ++side) {
            overlays_.create(side);
        }
    }
    bool poll(std::size_t side, vr::VREvent_t& event) { return overlays_.poll(side, event); }
    bool set_native_input(bool enabled, bool force = false) {
        return overlays_.set_native_input(enabled, force);
    }
    // Eases toward `target` opacity. A faded-out resizer is hidden, so it never
    // takes the laser; its image is redrawn only when shown at a new radius.
    // A held resizer stays fully opaque and keeps its image: replacing a raw
    // overlay image every few frames of a resize makes it flicker. It is
    // redrawn for the final radius once released.
    void update(std::size_t side, const Transform& world, const ResizerShape& shape, double target,
                double now, bool held = false) {
        auto& slot = overlays_[side];
        const double alpha = held ? slot.fade.hold(now) : slot.fade.update(target, now);
        if (!slot.handle) {
            return;
        }
        if (alpha < .01) {
            overlays_.conceal(side);
            return;
        }
        // Held or fading out, the current image stays: replacing it costs a
        // raw upload and flickers.
        const auto& drawn = images_[side].shape;
        if (drawn != shape && !((held || target == 0) && drawn) && !draw(side, shape)) {
            overlays_.conceal(side);
            return;
        }
        overlays_.show(side, world, alpha);
    }
    bool visible(std::size_t side) const { return overlays_.visible(side); }
    bool contains_mouse(std::size_t side, double x, double y) const {
        const auto& image = images_[side];
        if (!overlays_.visible(side) || !image.shape) {
            return false;
        }
        y = image.shape->pixels() - y; // OpenVR's mouse coordinates start at the bottom.
        for (const auto& rectangle : image.mask.rectangles) {
            if (x >= rectangle[0] && y >= rectangle[1] && x <= rectangle[0] + rectangle[2] &&
                y <= rectangle[1] + rectangle[3]) {
                return true;
            }
        }
        return std::any_of(
            image.mask.circles.begin(), image.mask.circles.end(),
            [&](const auto& circle) { return std::hypot(x - circle[0], y - circle[1]) <= circle[2]; });
    }
    // On screen and opaque enough to be seen: only then may the passthrough
    // pointer press it. A failed overlay or image never counts.
    bool shown(std::size_t side) const {
        const auto& slot = overlays_[side];
        return slot.handle && slot.visible && images_[side].shape && slot.fade.value() > .3;
    }
    void hide() { overlays_.hide(); }
    void hide(std::size_t side) { overlays_.hide(side); }

  private:
    struct Image {
        // The radius the current image was drawn for; none before the first draw.
        std::optional<ResizerShape> shape;
        ResizerMask mask;
    };
    // Image, size, mouse scale and laser mask all depend on the radius.
    bool draw(std::size_t side, const ResizerShape& shape) {
        const auto handle = overlays_[side].handle;
        const int size = shape.pixels();
        auto pixels = resizer_pixels(corner_of(side), shape);
        vr::HmdVector2_t scale{{static_cast<float>(size), static_cast<float>(size)}};
        // At most 2 rectangles and about 8 circles, within OpenVR's 32 primitives.
        std::vector<vr::VROverlayIntersectionMaskPrimitive_t> mask;
        auto area = resizer_mask(corner_of(side), shape);
        for (const auto& r : area.rectangles) {
            auto& primitive = mask.emplace_back();
            primitive.m_nPrimitiveType = vr::OverlayIntersectionPrimitiveType_Rectangle;
            primitive.m_Primitive.m_Rectangle = {r[0], r[1], r[2], r[3]};
        }
        for (const auto& c : area.circles) {
            auto& primitive = mask.emplace_back();
            primitive.m_nPrimitiveType = vr::OverlayIntersectionPrimitiveType_Circle;
            primitive.m_Primitive.m_Circle = {c[0], c[1], c[2]};
        }
        auto overlay = vr_overlay();
        const bool ok =
            overlay->SetOverlayRaw(handle, pixels.data(), static_cast<std::uint32_t>(size),
                                   static_cast<std::uint32_t>(size), 4) == vr::VROverlayError_None &&
            overlay->SetOverlayWidthInMeters(handle, static_cast<float>(2 * shape.half_size())) ==
                vr::VROverlayError_None &&
            overlay->SetOverlayMouseScale(handle, &scale) == vr::VROverlayError_None &&
            overlay->SetOverlayIntersectionMask(
                handle, mask.data(), static_cast<std::uint32_t>(mask.size())) == vr::VROverlayError_None;
        images_[side].shape = ok ? std::optional{shape} : std::nullopt;
        images_[side].mask = ok ? std::move(area) : ResizerMask{};
        return ok;
    }
    SideOverlays overlays_{"org.framekeyboard.resizer.", "Full Keyboard resizer", "Corner resizer"};
    std::array<Image, 2> images_{};
};
// The two curve bars. Each covers the bar's grab area with one white pill in
// its middle, tinted by SetOverlayColor and faded by its alpha, so neither
// lighting nor fading redraws an image. While shown it takes SteamVR's laser,
// like a resizer, so a trigger pull there bends the keyboard instead of
// clicking what lies behind; the grip is read directly. They are created the
// first time Curved keyboard is on (ensure()), so with it off, as by default,
// they cost no overlay or image.
class CurveBars {
  public:
    // Creates both bars the first time it is called, with one image for
    // both. Not tried again after SteamVR refused one.
    void ensure() {
        if (std::exchange(created_, true)) {
            return;
        }
        const auto pixels = curve_bar_pixels();
        for (std::size_t side = 0; side < 2; ++side) {
            if (overlays_.create(side) && !draw(side, pixels)) {
                overlays_.fail(side);
            }
        }
    }
    bool poll(std::size_t side, vr::VREvent_t& event) { return overlays_.poll(side, event); }
    bool set_native_input(bool enabled, bool force = false) {
        return overlays_.set_native_input(enabled, force);
    }
    // Eases toward `target` opacity as a resizer does; `light` runs from the
    // movement handle's idle gray at 0 to white at 1. A held bar stays opaque.
    // `frame` is the bar's middle on the face (curve_bar_frame).
    void update(std::size_t side, const Transform& frame, double width, double target, double light,
                double now, bool held = false) {
        auto& slot = overlays_[side];
        auto& look = looks_[side];
        const double alpha = held ? slot.fade.hold(now) : slot.fade.update(target, now);
        if (!slot.handle) {
            return;
        }
        if (alpha < .01) {
            overlays_.conceal(side);
            return;
        }
        auto overlay = vr_overlay();
        if (width != look.width) {
            overlay->SetOverlayWidthInMeters(
                slot.handle, static_cast<float>(2 * curve_bar_reach_x * width / panel_width));
            look.width = width;
        }
        if (light != look.light) {
            // The movement handle's idle gray, rgb(61, 68, 80), toward white.
            auto channel = [&](double idle) { return static_cast<float>(idle + (1 - idle) * light); };
            overlay->SetOverlayColor(slot.handle, channel(61 / 255.0), channel(68 / 255.0),
                                     channel(80 / 255.0));
            look.light = light;
        }
        Transform world = frame;
        for (std::size_t r = 0; r < 3; ++r) {
            world[r][3] += frame[r][2] * .003; // In front of the face, as a resizer.
        }
        overlays_.show(side, world, alpha);
    }
    void hide() { overlays_.hide(); }
    void hide(std::size_t side) { overlays_.hide(side); }
    bool visible(std::size_t side) const { return overlays_.visible(side); }
    // On screen and opaque enough to be seen: only then may the passthrough
    // pointer press it or draw its dot there.
    bool shown(std::size_t side) const {
        const auto& slot = overlays_[side];
        return slot.handle && slot.visible && slot.fade.value() > .3;
    }

  private:
    struct Look {
        double light{-1}, width{};
    };
    bool draw(std::size_t side, const std::vector<std::uint8_t>& pixels) {
        const auto handle = overlays_[side].handle;
        vr::HmdVector2_t mouse{
            {static_cast<float>(curve_bar_image_width), static_cast<float>(curve_bar_image_height)}};
        // SetOverlayRaw takes a non-const buffer but only reads it.
        auto* data = const_cast<std::uint8_t*>(pixels.data());
        auto overlay = vr_overlay();
        return overlay->SetOverlayRaw(handle, data, static_cast<std::uint32_t>(curve_bar_image_width),
                                      static_cast<std::uint32_t>(curve_bar_image_height),
                                      4) == vr::VROverlayError_None &&
               overlay->SetOverlayMouseScale(handle, &mouse) == vr::VROverlayError_None;
    }
    SideOverlays overlays_{"org.framekeyboard.curve-bar.", "Full Keyboard curve bar", "Curve bar"};
    std::array<Look, 2> looks_{};
    bool created_{};
};
// The curve bars and their state across frames: the last scan of the
// hands' lasers, each bar's reach and the bar a bend holds. The frame loop
// scans before it reads the grips and updates after the drag; what happens
// is decided in curve_bars.cpp (scan_curve_bars, curve_bar_look).
class CurveBarController {
  public:
    bool poll(std::size_t side, vr::VREvent_t& event) { return bars_.poll(side, event); }
    bool set_native_input(bool enabled, bool force = false) {
        return bars_.set_native_input(enabled, force);
    }
    void hide() {
        bars_.hide();
        reach_ = {};
    }
    const CurveBarScan& scan() const { return scan_; }
    // Before the grips are read. While the bars can't be used (`offered`
    // false) no laser is on one; the views are built only when they can.
    void scan(bool offered, const PanelPlacement& panel, LaserRays& rays,
              const std::function<PanelView()>& geometry, const std::function<PanelView()>& full_view) {
        scan_ = {};
        if (!offered) {
            return;
        }
        const auto view = geometry();
        const std::array<Transform, 2> frames{curve_bar_frame(view, panel, 0),
                                              curve_bar_frame(view, panel, 1)};
        const auto hands = rays.hands();
        std::optional<PanelView> full; // Only once a ray is on a bar.
        scan_ = scan_curve_bars(frames, panel.width(), {rays.read(hands[0]), rays.read(hands[1])},
                                [&](std::size_t side) {
                                    if (!full) {
                                        full = full_view();
                                    }
                                    return curve_bar_covers_popup(*full, side);
                                });
    }
    // A bend started on `side`: it stays lit while the other fades.
    void began(std::size_t side) { bend_side_ = side; }
    // After the drag. `shown`: the bars may show now. `bending`: a bend holds
    // the keyboard; `dragging`: any drag does. The views are built only when
    // the bars may show, the full one only when a popup could matter.
    void update(bool shown, bool bending, bool dragging,
                const std::function<const PanelView&()>& geometry, const PanelPlacement& panel,
                const std::function<const PanelView&()>& full_view, double now) {
        if (!shown) {
            hide();
            return;
        }
        bars_.ensure(); // The first time Curved keyboard is on.
        const auto& view = geometry();
        for (std::size_t side = 0; side < 2; ++side) {
            // The reach follows the lasers only while nothing is dragged.
            const bool near = !dragging && reach_[side].update(scan_.distance[side]);
            const auto look = curve_bar_look(side, bending ? std::optional{bend_side_} : std::nullopt,
                                             dragging, near, scan_.lit(side), bars_.visible(side),
                                             [&] { return curve_bar_covers_popup(full_view(), side); });
            if (look.hide) {
                bars_.hide(side);
                continue;
            }
            bars_.update(side, curve_bar_frame(view, panel, side), panel.width(), look.target,
                         look.light, now, bending && side == bend_side_);
        }
    }
    // Passthrough: the shown bar a ray is on, with the face's frame at the
    // ray's point there, for the dot.
    std::optional<std::pair<std::size_t, Transform>>
    ray_on(const PanelView& view, const PanelPlacement& panel, const Ray& ray) const {
        for (std::size_t side = 0; side < 2; ++side) {
            if (!bars_.shown(side)) {
                continue;
            }
            const auto frame = curve_bar_frame(view, panel, side);
            if (const auto reach = curve_bar_reach(frame, panel.width(), ray);
                reach && reach->distance == 0) {
                return std::pair{side, frame_at(frame, reach->point)};
            }
        }
        return {};
    }

  private:
    CurveBars bars_;
    CurveBarScan scan_;
    std::array<ResizerReach, 2> reach_{};
    std::size_t bend_side_ = 1;
};
class VrPanel {
  public:
    ~VrPanel() {
        if (!connected_) {
            return;
        }
        if (handle_) {
            vr_overlay()->HideOverlay(handle_);
            vr_overlay()->ClearOverlayTexture(handle_);
            destroy_overlay(handle_);
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
        }
        // The compositor can retain submitted images. End the VR connection before
        // destroying Vulkan resources, including on partially completed startup.
        vr::VR_Shutdown();
        texture_.destroy();
        vulkan_.destroy();
    }
    void connect() {
        vr::EVRInitError error = vr::VRInitError_None;
        // Connect only once: a background connect/disconnect followed immediately
        // by an overlay connection can leave SteamVR using the old legacy input
        // context. On this Linux-only app, refuse launch if no VR server is running.
        require_steamvr();
        vr::VR_Init(&error, vr::VRApplication_Overlay);
        if (error != vr::VRInitError_None) {
            throw std::runtime_error(vr::VR_GetVRInitErrorAsEnglishDescription(error));
        }
        connected_ = true;
        if (!vr_system() || !vr_compositor() || !vr_overlay()) {
            throw std::runtime_error("required OpenVR interfaces are unavailable");
        }
        auto overlay = vr_overlay();
        check(create_overlay("org.framekeyboard.panel", "Full Keyboard", &handle_), "CreateOverlay");
        check(overlay->SetOverlayWidthInMeters(handle_, static_cast<float>(PanelPlacement{}.width())),
              "SetOverlayWidthInMeters");
        if (!set_native_input(false)) {
            throw std::runtime_error("Could not disable keyboard pointer input.");
        }
        vr::HmdVector2_t scale{{panel_width, texture_height}};
        check(overlay->SetOverlayMouseScale(handle_, &scale), "SetOverlayMouseScale");
        // Scroll events are switched on only where something scrolls; see accept_scroll().
        for (const auto flag : {vr::VROverlayFlags_VisibleInDashboard, vr::VROverlayFlags_MultiCursor}) {
            check(overlay->SetOverlayFlag(handle_, flag, true), "SetOverlayFlag");
        }
        std::string message;
        if (!vulkan_.init(message) || !texture_.create(vulkan_, handle_, message)) {
            throw std::runtime_error(message);
        }
    }
    bool read_head(Transform& head) {
        vr::TrackedDevicePose_t pose{};
        vr_system()->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseStanding, 0, &pose, 1);
        if (!pose.bPoseIsValid) {
            return false;
        }
        for (std::size_t row = 0; row < 3; ++row) {
            for (std::size_t col = 0; col < 4; ++col) {
                head[row][col] = pose.mDeviceToAbsoluteTracking.m[row][col];
            }
        }
        return true;
    }
    std::optional<Transform> read_dashboard(const char* key, bool bottom_center,
                                            vr::VROverlayHandle_t desktop_window = 0) {
        auto overlay = vr_overlay();
        vr::VROverlayHandle_t dashboard{};
        if ((!desktop_window && !overlay->IsDashboardVisible()) ||
            overlay->FindOverlay(key, &dashboard) != vr::VROverlayError_None ||
            (desktop_window && desktop_window != dashboard) || !overlay->IsOverlayVisible(dashboard)) {
            return {};
        }
        vr::HmdVector2_t scale{};
        if (overlay->GetOverlayMouseScale(dashboard, &scale) != vr::VROverlayError_None ||
            !std::isfinite(scale.v[0]) || !std::isfinite(scale.v[1]) || scale.v[0] <= 0 ||
            scale.v[1] <= 0) {
            return {};
        }
        // Invisible tabs return a valid but frozen transform, so reject them
        // above. Coordinates use mouse pixels and include overlay scale.
        vr::HmdVector2_t bottom{{scale.v[0] / 2, bottom_center ? 0 : scale.v[1] / 2}};
        vr::HmdMatrix34_t world{};
        if (overlay->GetTransformForOverlayCoordinates(dashboard, vr::TrackingUniverseStanding, bottom,
                                                       &world) != vr::VROverlayError_None) {
            return {};
        }
        return dashboard_anchor(from_vr(world));
    }
    // `rise` moves the panel along its own up axis, for its entrance and exit.
    void place(const PanelPlacement& placement, double rise = 0) {
        const auto world = placement.transform();
        vr::HmdMatrix34_t transform{};
        for (std::size_t row = 0; row < 3; ++row) {
            for (std::size_t col = 0; col < 4; ++col) {
                transform.m[row][col] =
                    static_cast<float>(world[row][col] + (col == 3 ? rise * world[row][1] : 0));
            }
        }
        check(
            vr_overlay()->SetOverlayTransformAbsolute(handle_, vr::TrackingUniverseStanding, &transform),
            "Place keyboard");
        const auto width = static_cast<float>(placement.width());
        if (width != sent_width_) {
            sent_width_ = width;
            sent_mask_count_ = static_cast<std::size_t>(-1); // sent again after a size change
        }
        check(vr_overlay()->SetOverlayWidthInMeters(handle_, width), "Resize keyboard");
        // Curved keyboard: the bend is set only when it changes. A runtime
        // that refuses it leaves the panel flat for good, said once, and
        // curves() tells the rest to treat it as flat.
        const auto curvature = static_cast<float>(placement.curvature());
        if (curvature != curvature_ && curves()) {
            const auto error = vr_overlay()->SetOverlayCurvature(handle_, curvature);
            if (error == vr::VROverlayError_None) {
                curvature_ = curvature;
            } else {
                curvature_refused_ = true;
                std::cout << "Keyboard curvature unavailable: "
                          << vr_overlay()->GetOverlayErrorNameFromEnum(error) << ".\n"
                          << std::flush;
            }
        }
    }
    bool curves() const { return !curvature_refused_; }
    std::uint64_t universe() const {
        vr::ETrackedPropertyError error{};
        const auto id = vr_system()->GetUint64TrackedDeviceProperty(
            vr::k_unTrackedDeviceIndex_Hmd, vr::Prop_CurrentUniverseId_Uint64, &error);
        return error == vr::TrackedProp_Success ? id : 0;
    }
    void submit(PanelRenderer& renderer, const PanelView& view) {
        RuntimeWait runtime_wait;
        mask(view);
        std::string error;
        if (!texture_.update(renderer, error)) {
            throw std::runtime_error(error);
        }
        const bool native = texture_.native_pixels();
        if (!reported_native_ || *reported_native_ != native) {
            std::cout << (native ? "Using native BGRA overlay texture.\n"
                                 : "Using RGBA compatibility overlay texture.\n")
                      << std::flush;
            reported_native_ = native;
        }
    }
    // The panel areas of the last mask, for the passthrough pointer.
    const std::vector<Rect>& mask_areas() const { return mask_areas_; }
    // A grip move or a handle drag holds the keyboard as a press does: the
    // whole case takes the laser until it ends (R380). Masks again at once.
    bool held() const { return held_; }
    void set_held(bool held, const PanelView& view) {
        held_ = held;
        mask(view);
    }
    void mask(const PanelView& view) {
        mask_areas_.clear();
        // The enlarged texture has transparent popup margins. Restrict laser
        // intersection to the case, movement handle, open menu and flick preview so unused pixels cannot
        // steal focus from the dashboard.
        std::array<vr::VROverlayIntersectionMaskPrimitive_t,
                   vr::k_unMaxOverlayIntersectionMaskPrimitivesCount>
            primitives{};
        std::size_t count = 0;
        auto rectangle = [&](Rect bounds) {
            primitives[count].m_nPrimitiveType = vr::OverlayIntersectionPrimitiveType_Rectangle;
            primitives[count].m_Primitive.m_Rectangle = {
                static_cast<float>(bounds.x), static_cast<float>(bounds.y + popup_margin),
                static_cast<float>(bounds.width), static_cast<float>(bounds.height)};
            mask_areas_.push_back(bounds);
            ++count;
        };
        const auto handle = panel_move_handle_bounds(view);
        if (handle) {
            rectangle(*handle);
        }
        // The case, an open menu, the flick preview a flick may leave the
        // case over, and the shortcut bar's plates and menu above the case;
        // under Background Disabled only the key groups and what takes input
        // (pointer_bounds).
        const auto areas = laser_areas(view, handle ? 1 : 0, held_);
        if (areas.fallback && !reported_fallback_) {
            std::cout << (areas.fallback == 1
                              ? "Laser areas: too many for the mask; using each group's bounds.\n"
                              : "Laser areas: too many for the mask; using the whole case.\n")
                      << std::flush;
            reported_fallback_ = true;
        }
        for (const auto& area : areas.areas) {
            if (count < primitives.size()) {
                rectangle(area);
            }
        }
        // Sent only when it changed: most painted frames keep the same areas.
        // A change of size sends it again (place), to be sure.
        if (count == sent_mask_count_ &&
            std::memcmp(primitives.data(), sent_mask_.data(), count * sizeof primitives[0]) == 0) {
            return;
        }
        check(vr_overlay()->SetOverlayIntersectionMask(handle_, primitives.data(),
                                                       static_cast<std::uint32_t>(count)),
              "Set keyboard intersection mask");
        sent_mask_ = primitives;
        sent_mask_count_ = count;
    }
    vr::VROverlayHandle_t handle() const { return handle_; }
    // The Frame controller's dashboard binding turns the stick into discrete
    // scroll steps, each with a haptic tick, or into smooth scrolling. Taking
    // no scroll events did not stop the ticks, so the panel asks for discrete
    // steps only while a laser is over something that scrolls, and smooth
    // scrolling elsewhere, whose events it ignores.
    void accept_scroll(bool scroll) {
        if (scroll_ == scroll) {
            return;
        }
        auto overlay = vr_overlay();
        // Drop the old mode before taking the new one, so both are never set.
        const auto old = scroll ? vr::VROverlayFlags_SendVRSmoothScrollEvents
                                : vr::VROverlayFlags_SendVRDiscreteScrollEvents;
        const auto now = scroll ? vr::VROverlayFlags_SendVRDiscreteScrollEvents
                                : vr::VROverlayFlags_SendVRSmoothScrollEvents;
        // Recorded even if the runtime refuses, so a refusal costs two calls
        // per change rather than two every frame; the next change tries again.
        scroll_ = scroll;
        if (overlay->SetOverlayFlag(handle_, old, false) != vr::VROverlayError_None ||
            overlay->SetOverlayFlag(handle_, now, true) != vr::VROverlayError_None) {
            std::cout << "Keyboard scroll mode not changed.\n" << std::flush;
        }
    }
    bool set_native_input(bool enabled, bool force = false) {
        return native_input_.apply(
            enabled,
            [&](bool mouse) {
                return vr_overlay()->SetOverlayInputMethod(
                           handle_, mouse ? vr::VROverlayInputMethod_Mouse
                                          : vr::VROverlayInputMethod_None) == vr::VROverlayError_None;
            },
            force);
    }

  private:
    bool connected_{};
    vr::VROverlayHandle_t handle_{};
    VulkanContext vulkan_;
    PanelTexture texture_;
    std::optional<bool> reported_native_;
    std::optional<bool> scroll_;
    NativePointerInputPolicy native_input_;
    std::vector<Rect> mask_areas_;
    // The mask SteamVR has for handle_, as last sent; none sent yet.
    std::array<vr::VROverlayIntersectionMaskPrimitive_t,
               vr::k_unMaxOverlayIntersectionMaskPrimitivesCount>
        sent_mask_{};
    std::size_t sent_mask_count_ = static_cast<std::size_t>(-1);
    float sent_width_{-1};
    bool held_{};
    bool reported_fallback_{}; // said once per run
    float curvature_{}; // As SteamVR has it; overlays start flat.
    bool curvature_refused_{};
};
} // namespace
int run_vr(App& app, VrInstance& instance, NativeReplacement& replacement, double duration) {
    RuntimeBinding runtime_binding(replacement);
    app.set_interaction_active(false);
    VrPanel panel;
    panel.connect();
    CornerResizers resizers;
    CurveBarController bars;
    bool native_input_failed = false;
    // The panel's SteamVR mouse input as last applied (R370's log lines).
    bool native_mouse = false;
    auto set_native_input = [&](bool enabled, bool force = false) {
        const bool panel_ready = panel.set_native_input(enabled, force);
        const bool corners_ready = resizers.set_native_input(enabled, force);
        const bool bars_ready = bars.set_native_input(enabled, force);
        if (!panel_ready || !corners_ready || !bars_ready) {
            if (!std::exchange(native_input_failed, true)) {
                std::cerr << "Native pointer input could not be updated; retrying.\n";
            }
        } else {
            native_input_failed = false;
        }
        native_mouse = enabled && panel_ready;
    };
    std::atomic<double> replacement_progress{monotonic_seconds()};
    std::atomic<bool> replacement_watched{false}, replacement_stalled{false}, replacement_worn{true};
    // Why the stall check watches this frame: replacement or a shell with the
    // keyboard shown, or the window laser; and a stall the laser alone armed,
    // after which the keyboard shows again as it was.
    std::atomic<bool> keyboard_watched{false}, laser_watched{false}, laser_stalled{false};
    replacement.prepare_watchdog();
    // Steam restores stock independently. This thread removes a frozen panel that could
    // otherwise cover or intercept the recovered native keyboard. Apart from the
    // atomic slow-work deadline, it never touches App/input state.
    // Declared before the thread so it outlives the thread's final wait.
    WatchdogSchedule watchdog_schedule;
    std::jthread replacement_watchdog([&](std::stop_token stop) {
        // Hidden or unworn, a quarter second still keeps the helper's health
        // heartbeat within 3 s and removes a stalled panel within about 1 s.
        while (watchdog_schedule.wait(stop, std::chrono::milliseconds(overlay_watchdog_poll_ms(
                                                replacement_watched.load(), replacement_worn.load())))) {
            replacement.watchdog_tick(monotonic_seconds(), app.slow_work_deadline());
            if (replacement_watched.load() && monotonic_seconds() - replacement_progress.load() > .7) {
                // Every overlay this process made: the panel, its resizers and
                // curve bars, the pointer dots and the window laser, whose
                // laser mode would otherwise keep a streamed game from its
                // controller until the process ends (R405).
                overlays_made.hide_all(
                    [](vr::VROverlayHandle_t handle) { vr_overlay()->HideOverlay(handle); });
                if (stall_recovery(keyboard_watched.load(), laser_watched.load()) ==
                    StallRecovery::Fallback) {
                    replacement_stalled.store(true);
                } else {
                    laser_stalled.store(true);
                }
            }
        }
    });
    VrHaptics haptics;
    KeySounds key_sounds(app.pc_desktop() ? KeySounds::Output::Pc : KeySounds::Output::Frame);
    KeySoundActivity sound_activity;
    std::optional<SoundPreview> delayed_release;
    double delayed_release_at = 0, next_worn_check = 0;
    bool worn = vr_system()->GetTrackedDeviceActivityLevel(vr::k_unTrackedDeviceIndex_Hmd) !=
                vr::k_EDeviceActivityLevel_Standby;
    double last_suspended = suspended_seconds();
    HeadsetInputGuard headset_input(last_suspended, worn);
    // FocusLeave identifies a device, but not its cursor. Separate surfaces
    // preserve a hand crossing between the main panel and a corner overlay.
    constexpr std::uint64_t sound_main = 1, sound_resize_left = 2, sound_resize_right = 3,
                            sound_scene = 4, sound_forwarded = 5;
    auto sound_pointer_id = [](std::uint64_t surface, std::uint64_t pointer) {
        return (surface << 32) | pointer;
    };
    std::map<std::uint64_t, vr::TrackedDeviceIndex_t> sound_devices;
    auto sound_pointer = [&](std::uint64_t token, vr::TrackedDeviceIndex_t device, bool inside,
                             double now) {
        sound_activity.pointer(token, inside, now);
        if (inside) {
            sound_devices.insert_or_assign(token, device);
        } else {
            sound_devices.erase(token);
        }
    };
    auto forget_sound_device = [&](vr::TrackedDeviceIndex_t device, double now) {
        for (auto it = sound_devices.begin(); it != sound_devices.end();) {
            if (it->second == device) {
                sound_activity.pointer(it->first, false, now);
                it = sound_devices.erase(it);
            } else {
                ++it;
            }
        }
    };
    auto forget_sound_surface = [&](std::uint64_t surface, double now) {
        for (auto it = sound_devices.begin(); it != sound_devices.end();) {
            if ((it->first >> 32) == surface) {
                sound_activity.pointer(it->first, false, now);
                it = sound_devices.erase(it);
            } else {
                ++it;
            }
        }
    };
    auto reset_sound_activity = [&] {
        sound_activity.reset();
        sound_devices.clear();
        key_sounds.set_awake(false);
        delayed_release.reset();
    };
    auto clear_sound_pointers = [&](double now) {
        sound_activity.clear_pointers(now);
        sound_devices.clear();
        delayed_release.reset();
    };
    auto manifest = fs::canonical("/proc/self/exe").parent_path().parent_path() /
                    "share/framekeyboard/vr/actions.json";
    if (!fs::is_regular_file(manifest)) {
        manifest = fs::canonical("/proc/self/exe").parent_path() / "vr/actions.json";
    }
    if (app.pc_desktop()) {
        manifest.replace_filename("pc-actions.json");
    }
    haptics.connect(manifest);
    app.start_device_sync();
    double next_sync_check = 0;
    KeyHaptics feedback;
    std::optional<vr::TrackedDeviceIndex_t> last_pressed; // Controller of the last laser press.
    bool was_listening = false;
    bool reveal_pending = app.reveal_after_update();
    bool reveal_requested = false;
    GrabInput grip_input;
    if (!grip_input.connect(app.pc_desktop()) && app.use_drag_to_move()) {
        app.report_status(ui("status.native-grip-unavailable"));
    }
    ScenePointer scene_pointer;
    double stick_scrolled = 0; // When the passthrough stick last scrolled the emoji grid.
    if (!scene_pointer.connect(app.pc_desktop())) {
        std::cout << "Passthrough pointer unavailable.\n" << std::flush;
    }
    SceneCursors cursors;
    LaserRays laser_rays;
    StickReader sticks;
    StickScrollDirection stick_direction;
    StickStepRate stick_rate;
    std::map<unsigned, int> stick_leaning; // Last prediction per pointer, for hysteresis.
    std::array<ResizerReach, 2> resizer_reach{};
    // The dashboard's pointing device: the head cursor counts as a laser while it is.
    vr::TrackedDeviceIndex_t dashboard_pointer = vr::k_unTrackedDeviceIndexInvalid;
    double dashboard_pointer_checked = -1;
    // The corner being resized; it stays shown while the other fades.
    std::size_t resize_side = 1;
    // Passthrough with the dashboard closed: the panel takes no SteamVR laser
    // events and the passthrough pointer drives it.
    bool scene_input = false;
    // Typing into a stream from a PC with the keyboard's own pointer: the panel
    // also takes SteamVR's laser, unused (see where it is set).
    bool stream_sink = false;
    PassthroughRequests passthrough_requests;
    HiddenFocusCue hidden_focus;
    WindowLaser window_laser;
    // A passthrough ray at a floating window, with its linger (WindowLaser).
    bool window_pointing = false;
    // SteamVR's laser mode held for the stream sink, as last logged (R370).
    bool laser_held = false;
    // Whether the sink's line about the panel's input has been logged for the
    // input's state (native_mouse).
    std::optional<bool> sink_input_logged;
    // Gamescope's keyboard focus while the panel shows in the dashboard.
    std::unique_ptr<KeyboardFocusProbe> focus_probe;
    DashboardFocus dashboard_focus;
    // DashboardFocus: a trigger pull with the laser off the keyboard may click
    // another window. Each Frame controller's trigger is read at 20 Hz while
    // the panel shows in the dashboard, so a pull just before Steam's page
    // takes the keys still counts.
    struct ClickWatch {
        vr::TrackedDeviceIndex_t device{vr::k_unTrackedDeviceIndexInvalid};
        TriggerWatch watch;
        std::optional<GapTrigger> rest;
        bool reported{}; // trace_focus: the pull under way was counted or reported
    };
    std::array<ClickWatch, 2> click_watches;
    // Devices whose laser is over the keyboard (grip moves; the click watch skips them).
    std::array<bool, vr::k_unMaxTrackedDeviceCount> hovered_devices{};
    // Devices whose laser is on one of the keyboard's own corner resizers or
    // curve bars, a bit for each (resizers 0 and 1, bars 2 and 3), from
    // SteamVR's focus events there: the click watch counts them as on the
    // keyboard, so a pull there never reads as a click on another window.
    std::array<std::uint8_t, vr::k_unMaxTrackedDeviceCount> on_own_controls{};
    auto track_own_controls = [&](const vr::VREvent_t& event, unsigned control) {
        const auto device = event.trackedDeviceIndex;
        if (device >= on_own_controls.size()) {
            return;
        }
        const auto bit = static_cast<std::uint8_t>(1u << control);
        if (event.eventType == vr::VREvent_MouseEnter) {
            on_own_controls[device] |= bit;
        } else if (event.eventType == vr::VREvent_MouseLeave) {
            on_own_controls[device] &= static_cast<std::uint8_t>(~bit);
        }
    };
    bool hidden_window_shown = false; // Keep open's amber cue
    double clicks_checked = -1;
    // Whether the focused app's window is in sight, read once per focus sample
    // while a bar or window click waits on it (DashboardFocus::Sight): its
    // overlay, by the app's title, shows. Without one overlay of that name,
    // for a bar click a window overlay that did not show at the last pull
    // shows now, as the dashboard switched to an app; for a window click the
    // overlay it began on shows, named like the app.
    // Before a first round of discovery finished, an overlay found after the
    // pull may have shown at it already: none counts as new then.
    std::vector<std::uint32_t> pull_windows;
    bool pull_complete = false;
    std::optional<std::uint32_t> pull_pointed; // a window click's overlay
    const char* shown_by = "";                 // trace_focus
    double visibility_sample = 0;
    std::optional<bool> app_visible;
    // What a pull off the keyboard begins on (DashboardFocus::Target), and
    // the window overlays in sight then. The primary dashboard device's laser
    // clicks, and SteamVR's hover target is the last overlay it moved over.
    // An app window counts only while the ray meets it, as the hover target
    // may be an overlay the laser has since left; with the ray on a window
    // behind Steam's page, the hover target is the page. A pull by another
    // hand, which may take the laser over, is placed by its own ray instead:
    // read only at the pull, never each frame.
    struct Pull {
        DashboardFocus::Target target{};
        std::vector<std::uint32_t> windows;
        std::optional<std::uint32_t> pointed; // a window click's overlay
        bool complete{};                      // windows lists every window overlay
    };
    auto pull_target = [&](vr::TrackedDeviceIndex_t device) {
        using Target = DashboardFocus::Target;
        const bool primary = device == vr_overlay()->GetPrimaryDashboardDevice();
        const auto ray = laser_rays.read(device);
        Pull pull{Target::other, hidden_focus.overlays.visible(), {}, hidden_focus.overlays.ready()};
        const auto hit = ray ? hidden_focus.overlays.hit(*ray, pull.windows) : std::nullopt;
        const auto pointed = hit ? std::optional(hit->number) : std::nullopt;
        auto& target = pull.target;
        const char* steam = nullptr;
        if (!primary) {
            if (ray) {
                const auto bar = steam_ray_hit("valve.steam.gamepadui.bar", *ray);
                const auto popup = steam_ray_hit("valve.steam.gamepadui.barpopup", *ray);
                const auto page = steam_ray_hit("valve.steam.gamepadui.main", *ray);
                const auto bars = bar && popup ? std::min(bar, popup) : bar ? bar : popup;
                target = DashboardFocus::nearest(
                    hit ? std::optional<double>(hit->distance) : std::nullopt, bars, page);
                steam = target == Target::bar    ? (bars == bar ? "bar" : "barpopup")
                        : target == Target::page ? "page"
                                                 : nullptr;
            }
        } else if (pointed && hidden_focus.overlays.hover_target(*pointed)) {
            target = Target::window;
        } else if (steam_hover_target("valve.steam.gamepadui.bar")) {
            target = Target::bar;
            steam = "bar";
        } else if (steam_hover_target("valve.steam.gamepadui.barpopup")) {
            target = Target::bar;
            steam = "barpopup";
        } else if (steam_hover_target("valve.steam.gamepadui.main")) {
            target = Target::page;
            steam = "page";
        }
        if (target == Target::window) {
            pull.pointed = pointed;
        }
        if constexpr (trace_focus) {
            std::cout << "focus-trace pull target="
                      << (target == Target::window ? "window:" + std::to_string(*pointed)
                          : steam                  ? std::string(steam)
                                                   : std::string("none"))
                      << " primary=" << (primary ? "yes" : "no") << " ray=" << (ray ? "yes" : "no")
                      << " windows=" << pull.windows.size() << "/" << hidden_focus.overlays.count()
                      << " ray-hits=" << (pointed ? std::to_string(*pointed) : std::string("none"))
                      << "\n"
                      << std::flush;
        }
        return pull;
    };
    // trace_focus: every focus sample begun before this time gets a line,
    // later ones only when they change something.
    double trace_samples_until = 0, traced_sample = 0;
    bool traced_block = false, traced_on_panel = false;
    std::uint32_t traced_window = 0;
    std::string traced_keys;
    // A hand whose laser is on the keyboard presses keys there; the other
    // hand is still watched, as its pull may choose an app window.
    auto watch_clicks = [&](double now) {
        if (now - clicks_checked < .05) {
            return;
        }
        clicks_checked = now;
        for (std::size_t hand = 0; hand < click_watches.size(); ++hand) {
            auto& click = click_watches[hand];
            const auto device = vr_system()->GetTrackedDeviceIndexForControllerRole(
                hand ? vr::TrackedControllerRole_RightHand : vr::TrackedControllerRole_LeftHand);
            if (device < hovered_devices.size() &&
                (hovered_devices[device] || on_own_controls[device])) {
                click = {};
                continue;
            }
            if (device != click.device) {
                click = {};
                click.device = device;
                if (device != vr::k_unTrackedDeviceIndexInvalid) {
                    click.watch.begin(device, now);
                }
            }
            const auto angle = click.watch.angle();
            if (!angle) {
                click.rest.reset(); // Missing input is not a deliberate app click.
            } else if (!click.rest) {
                click.rest = GapTrigger::enter(angle, false); // Waits for the trigger to rest.
                if constexpr (trace_focus) {
                    if (!click.rest && !click.reported) {
                        std::cout << "focus-trace pull not counted " << trace_time(now)
                                  << (hand ? " right" : " left") << ": the trigger was not at rest\n"
                                  << std::flush;
                    }
                    click.reported = !click.rest;
                }
            } else if (!click.rest->rests(angle)) {
                // A focus query can start after this frame's cached `now` but
                // before the click is observed. Timestamp the observation itself.
                const double at = monotonic_seconds();
                if constexpr (trace_focus) {
                    std::cout << "focus-trace click " << trace_time(at) << (hand ? " right" : " left")
                              << "\n";
                    trace_samples_until = at + 2;
                    click.reported = true;
                }
                auto pull = pull_target(device);
                if (dashboard_focus.click(at, pull.target, static_cast<unsigned>(hand))) {
                    pull_windows = std::move(pull.windows);
                    pull_pointed = pull.pointed;
                    pull_complete = pull.complete;
                } else if constexpr (trace_focus) {
                    std::cout << "focus-trace pull ignored: the other hand's click waits\n"
                              << std::flush;
                }
                click.rest.reset();
            }
        }
    };
    // show_input_target only.
    std::string entry_target;
    bool laser_on_panel = false;
    std::array<bool, 2> scene_inside{};
    // Each hand's trigger while its ray rests off the keys after leaving
    // them, and when it last released a press (GapTrigger).
    std::array<std::optional<GapTrigger>, 2> scene_gap{};
    // The trigger of a hand off the keys while the other hand's rests there:
    // its pull may click the app too.
    std::array<std::optional<GapTrigger>, 2> scene_idle{};
    std::array<double, 2> scene_released{-1, -1};
    std::array<std::pair<double, double>, 2> scene_last{};
    std::map<unsigned, vr::TrackedDeviceIndex_t> pointer_devices;
    // Repeating keys held after their laser left the panel (held_keys.hpp).
    OffPanelHolds<TriggerWatch> key_holds;
    // Whether leaving the panel keeps the device's repeating key held. The
    // passthrough pointer reads its trigger itself; a SteamVR laser needs a
    // Frame controller's trigger to watch, or the key is released as before.
    auto keeps_held_key = [&](vr::TrackedDeviceIndex_t device, double now, bool passthrough) {
        for (const auto& [pointer, owner] : pointer_devices) {
            if (owner != device || !app.holds_repeat(pointer)) {
                continue;
            }
            if (passthrough) {
                return true;
            }
            TriggerWatch trigger;
            trigger.begin(device, now);
            if (!trigger.watching()) {
                return false;
            }
            key_holds.hold(pointer, trigger, now);
            return true;
        }
        return false;
    };
    // A SteamVR laser that left our overlay, off the keyboard. Its hover ends, but swipe
    // suggestions, the next word's space, ↶ and the follow-up offers stay
    // (App::cancel_pointer) until its trigger moves, the other hand takes the
    // laser or the panel hides: a pull off the keys may click the window
    // behind. Only while App holds such state (holds_typing_state): the watch
    // reads the trigger every frame. Back on a key, SteamVR's events take over.
    struct GapWatch {
        TriggerWatch watch;
        GapTrigger trigger;
    };
    std::map<vr::TrackedDeviceIndex_t, GapWatch> gap_watches;
    // When each device last released a press over the panel (GapTrigger).
    std::map<vr::TrackedDeviceIndex_t, double> released_at;
    // The other hand's trigger takes SteamVR's laser, and its pull may click
    // the window behind; the watched hand then no longer points. Checked at
    // 4 Hz, like the resizers' dashboard pointer: no tap follows that fast.
    double gap_pointer_checked = -1;
    auto cancel_device = [&](vr::TrackedDeviceIndex_t device, bool clicked = false) {
        for (auto it = pointer_devices.begin(); it != pointer_devices.end();) {
            if (it->second == device) {
                app.cancel_pointer(it->first, clicked);
                feedback.cancel_pointer(it->first);
                it = pointer_devices.erase(it);
            } else {
                ++it;
            }
        }
    };
    struct ReleaseBeforeVrShutdown {
        App& app;
        ~ReleaseBeforeVrShutdown() {
            try {
                app.cancel(true, "Full Keyboard is closing");
            } catch (...) {
            }
        }
    } release{app};
    const double start = monotonic_seconds();
    bool done = false;
    // Under a shell the placement is its own, so neither mode moves the other's keyboard.
    const bool hosted = app.hosted();
    const auto placement_path = app.config_dir() / (hosted ? "placement-hosted.json" : "placement.json");
    // A shell's own placement: a pose it set may be left unleveled, and an
    // anchor holds the panel relative to another overlay.
    bool shell_level = true;
    std::optional<std::pair<std::string, Transform>> anchor; // overlay key, pose relative to it
    std::optional<SavedPlacement> saved;
    try {
        saved = load_placement(placement_path);
    } catch (const std::exception& error) {
        std::cerr << "Saved placement ignored: " << error.what() << '\n';
    }
    bool recenter_pending = !saved, transform_dirty = false;
    std::uint64_t placement_universe = 0;
    PanelPlacement placement, displayed;
    // A pointer position no key or control reaches: the hover of a laser
    // resting off the keys ends without canceling its pointer.
    constexpr std::pair<double, double> off_panel{-1e4, -1e4};
    // The panel's fade in and out (panel_motion.hpp). An exit keeps the overlay
    // shown, without input, until it has faded; fallback and shutdown cut it.
    PanelMotion motion;
    bool cut_exit = false;
    auto end_exit = [&] {
        motion.cut();
        check(vr_overlay()->HideOverlay(panel.handle()), "Hide keyboard");
    };
    if (saved) {
        // Size survives tracking-space changes, including a reset event before
        // the first valid head pose. Restore the world pose only after checking its universe.
        placement.set_width(saved->width);
        placement.set_curvature(saved->curvature);
    }
    HorizonAlignment horizon;
    bool auto_leveling = app.auto_leveling();
    std::optional<Transform> previous_dashboard;
    DashboardAnchor dashboard_anchor;
    if (saved && (!saved->universe || !panel.universe() || saved->universe == panel.universe())) {
        dashboard_anchor.restore(saved->dashboard, saved->dashboard_bar, saved->dashboard_full_rotation,
                                 saved->tabs);
    }
    // The placement as placement.json keeps it: the pose shown, with the saved
    // bend also while Curved keyboard is off and the panel shows flat. It is
    // saved at exit, and in the background once it settles after a change, so
    // a crash or a kill, which skip the exit, lose nothing that ended (R301).
    auto placement_to_save = [&] {
        SavedPlacement now{displayed.transform(), displayed.width(), placement_universe};
        now.set_dashboard(previous_dashboard, dashboard_anchor);
        now.curvature = placement.curvature();
        return now;
    };
    PlacementWriter placement_writer(placement_path);
    PlacementSettle placement_settle;
    LaserDrag drag(app.pc_desktop());
    // The room's leveling reference: facing the viewer's head, horizontally, as
    // seen from where the keyboard was released, recentered or restored. It is
    // taken only then, so the keyboard does not swivel after a walking user.
    std::optional<Transform> room_facing;
    // Set once the keyboard was shown with the dashboard closed (passthrough):
    // it then stays leveled to the room, even when the dashboard opens again,
    // until it is moved or recentered.
    bool room_until_moved = false;
    auto face_viewer = [](const Transform& head, const Transform& panel) -> std::optional<Transform> {
        double x = head[0][3] - panel[0][3], z = head[2][3] - panel[2][3];
        const double length = std::hypot(x, z);
        if (!std::isfinite(length) || length < .05) {
            return {};
        }
        x /= length;
        z /= length;
        // Columns: right = up x toward, room up, toward the viewer.
        return Transform{{{z, 0, x, panel[0][3]}, {0, 1, 0, panel[1][3]}, {-x, 0, z, panel[2][3]}}};
    };
    auto stop_drag = [&](bool align_after_release = false, const char* reason = nullptr) {
        if (app.pc_desktop() && drag.active()) {
            // Movement only. No key events or controller coordinates.
            std::cout << "Desktop drag ended ("
                      << (reason                ? reason
                          : align_after_release ? "release"
                                                : "cancel")
                      << ") after " << static_cast<long>(drag.held_for(monotonic_seconds()) * 1000)
                      << " ms.\n"
                      << std::flush;
        }
        // A resize or a bend changes only the panel's size or shape.
        const bool bending = drag.active() && drag.source() == MoveSource::Curve;
        const bool resizing = bending || (drag.active() && drag.source() == MoveSource::Resize);
        if (bending) {
            // Let go within a few millimetres of flat, it becomes flat.
            placement.set_curvature(settled_curvature(placement.width(), placement.curvature()));
        }
        feedback.cancel();
        // Tracking loss or timeout may already have stopped LaserDrag. Always
        // release the app's input gate as well; repeated cleanup is harmless.
        drag.stop();
        app.set_dragging(false);
        if (resizing) {
            // A resize keeps the pose: no re-facing, and the room or dashboard
            // leveling reference stays as it was. Keep the width or bend reached.
            transform_dirty = true;
        } else if (align_after_release) {
            // Release may arrive without another movement sample. Schedule the
            // first alignment frame even when the hand was completely still.
            horizon.reset();
            transform_dirty = true;
            room_until_moved = false;
            if (Transform head{}; placement.ready() && panel.read_head(head)) {
                room_facing = face_viewer(head, placement.transform());
            }
        } else {
            if (displayed.ready()) {
                placement.restore(displayed.transform(), displayed.width());
            }
            horizon.reset();
        }
    };
    VrLifecycle lifecycle(
        app.background_start(),
        {
            .stop_drag = [&] { stop_drag(); },
            .cancel_input = [&] { app.cancel(true, "the request, its route or the focus changed"); },
            .clear_pointers =
                [&] {
                    set_native_input(false);
                    reset_sound_activity();
                    hovered_devices.fill(false);
                    on_own_controls.fill(0);
                    pointer_devices.clear();
                    key_holds = {};
                    gap_watches.clear();
                    released_at.clear();
                    click_watches = {};
                    grip_input.reset();
                    scene_pointer.reset();
                    scene_inside.fill(false);
                    scene_gap.fill(std::nullopt);
                    scene_idle.fill(std::nullopt);
                    scene_released.fill(-1);
                    scene_last = {};
                    cursors.hide();
                    resizers.hide();
                    bars.hide();
                },
            .hide_overlay =
                [&] {
                    std::cout << "Full Keyboard overlay hidden.\n" << std::flush;
                    app.panel_hidden();
                    resizers.hide();
                    bars.hide();
                    // On PC a different stock request can already be visible.
                    // Drop our geometry immediately on handoff or dismissal.
                    if (cut_exit || app.pc_desktop()) {
                        end_exit();
                    } else {
                        motion.hide(monotonic_seconds());
                    }
                },
            .route_input = [&](bool remote) { replacement.route(remote); },
            .set_interaction =
                [&](bool active) { app.set_interaction_active(active && !headset_input.blocked()); },
            .show_overlay =
                [&](double now) {
                    app.paint(now);
                    panel.submit(app.renderer, app.view());
                    // The entrance starts once the first image is up, not when
                    // this frame began; a slow first paint must not use it up.
                    const double shown = monotonic_seconds();
                    motion.show(shown);
                    vr_overlay()->SetOverlayAlpha(panel.handle(),
                                                  static_cast<float>(motion.alpha(shown)));
                    if (displayed.ready()) {
                        panel.place(displayed, motion.offset(shown));
                    }
                    check(vr_overlay()->ShowOverlay(panel.handle()), "Show keyboard");
                    std::cout << "Full Keyboard overlay visible.\n" << std::flush;
                },
            .retry_bridge = [&](double now) { replacement.retry_now(now); },
            .summon =
                [&] {
                    std::cout << "Launch request received.\n" << std::flush;
                    app.summon();
                },
            .dismiss_request = [&] { replacement.dismiss_request(); },
            .cancel_device = [&](std::uint32_t device, bool clicked) { cancel_device(device, clicked); },
            // A system resume was a sleep; a worn-state change, the headset coming off.
            .sleep_input = [&] { app.suspend_input(headset_input.resumed()); },
        });
    auto hide_panel = [&] { lifecycle.hide(); };
    auto* link = app.panel_sync();
    bool linked = false, panel_away = false;
    pc::DashboardHandoff handoff;
    PanelHandoff panel_handoff(app.pc_desktop());
    unsigned panel_route = 0;
    bool waiting_for_dashboard = false;
    std::optional<Transform> incoming_head;
    std::optional<SavedPlacement> mirrored_pose;
    std::optional<PanelSnapshot> mirrored_panel;
    double publish_at = 0;
    bool published_open = false;
    std::optional<PanelSnapshot> pending_panel;
    bool have_scene_placement = false;
    // The viewer provides the initial distance and height. Both dashboards
    // share a centerline even if the user turns during the handoff.
    auto page_pose = [&](bool open) -> std::optional<PanelSnapshot> {
        if (!displayed.ready() && !saved) {
            return {};
        }
        Transform head{};
        if (!panel.read_head(head)) {
            return {};
        }
        auto local = displayed.ready() ? placement_to_save() : *saved;
        if (!displayed.ready() && local.universe && local.universe != panel.universe()) {
            return {};
        }
        // A closed Steam Frame keyboard can still have a saved pose in
        // another room. Use the current bar for the first viewer sample.
        if (!open && !app.pc_desktop() && local.dashboard_bar && local.dashboard_full_rotation) {
            if (auto bar = panel.read_dashboard("valve.steam.gamepadui.bar", false)) {
                local.transform = move_with_dashboard(local.transform, *local.dashboard_bar, *bar);
                local.dashboard_bar = bar;
            }
        }
        return panel_handoff.snapshot(open, local, head);
    };
    auto stock_visible = [] {
        for (const auto* key : {"valve.steam.gamepadui.keyboard", "system.keyboard"}) {
            vr::VROverlayHandle_t handle{};
            if (vr_overlay()->FindOverlay(key, &handle) == vr::VROverlayError_None &&
                vr_overlay()->IsOverlayVisible(handle)) {
                return true;
            }
        }
        return false;
    };
    // The streamed Desktop window uses Steam's laser and has its own
    // visible mount. Recheck that exact handle before taking pointer input.
    vr::VROverlayHandle_t desktop_window{};
    auto dashboard_present = [&] {
        return vr_overlay()->IsDashboardVisible() ||
               (desktop_window && vr_overlay()->IsOverlayVisible(desktop_window));
    };
    auto presentable = [&] { return hosted || app.passthrough() || dashboard_present(); };
    lifecycle.set_hosted(hosted);
    auto update_native_input = [&](bool allow_enable = false) {
        const bool wanted = NativePointerInputPolicy::wants_mouse(
            lifecycle.visible(), headset_input.blocked(), scene_input && !stream_sink, app.forwarded());
        if (!wanted || allow_enable) {
            set_native_input(wanted);
        }
    };
    auto update_key_sounds = [&](double now) {
        const bool awake = sound_activity.update(now, lifecycle.visible(), app.haptic_sounds(),
                                                 worn && !headset_input.blocked());
        if (!lifecycle.visible() || !worn || headset_input.blocked()) {
            sound_devices.clear();
        }
        key_sounds.set_awake(awake);
        if (!awake) {
            delayed_release.reset();
        }
        return awake;
    };
    // Update before delivery too: a down/up can be the first pointer event of
    // this frame, or can mute sounds/start capture in App.
    auto key_pop = [&](KeyFeedback kind, double now) {
        if (update_key_sounds(now) && app.pops(kind)) {
            key_sounds.play(kind, app.haptic_effect(), app.haptic_volume());
        }
    };
    double next_sound_tracking_check = 0;
    // Near the visible dashboard the panel lines up with the dashboard itself,
    // which is often slightly rolled; elsewhere, with the dashboard closed, and
    // after being shown without it, it lines up with the room facing the viewer.
    std::optional<Transform> level_dashboard;
    enum class LevelReference { None, Room, Dashboard } leveled_to = LevelReference::None;
    auto level_reference = [&]() -> std::pair<LevelReference, std::optional<Transform>> {
        if (!room_until_moved && level_dashboard && placement.ready()) {
            const auto pose = placement.transform();
            const auto& dashboard = *level_dashboard;
            // The default place is about 0.35 m from the dashboard's bottom center.
            if (std::hypot(pose[0][3] - dashboard[0][3], pose[1][3] - dashboard[1][3],
                           pose[2][3] - dashboard[2][3]) <= .6) {
                return {LevelReference::Dashboard, dashboard};
            }
        }
        return {room_facing ? LevelReference::Room : LevelReference::None, room_facing};
    };
    // The bend shown: the saved one while Curved keyboard is on and SteamVR
    // curves the panel, else flat. `placement` keeps the saved bend either way.
    // While it is on, the keyboard never shows exactly flat: SteamVR draws a
    // flat overlay apart from a curved one, and the first frame after the
    // switch jitters the keys, so a bend starting from flat would. This much
    // (a radius of about 150 m on a 0.95 m keyboard, the ends 0.7 mm closer)
    // keeps it on the curved path and looks flat; the saved bend stays 0.
    // Flat while a shell forwards its pointer: its texture coordinates come
    // from a flat quad (docs/integration.md).
    constexpr double resting_curvature = .001;
    auto shown_curvature = [&] {
        return app.curved_keyboard() && panel.curves() && !app.forwarded()
                   ? std::max(placement.curvature(), resting_curvature)
                   : 0.0;
    };
    auto place_panel = [&](double now) {
        const auto [level_to, reference] = level_reference();
        if (level_to != leveled_to) {
            // A change of reference eases from the correction shown. Checked here,
            // so a reference that changes in the same frame as a placement eases too.
            leveled_to = level_to;
            horizon.retarget(now);
        }
        const bool moving =
            drag.active() && drag.source() != MoveSource::Resize && drag.source() != MoveSource::Curve;
        const auto aligned = horizon.update(placement.transform(), now, moving,
                                            auto_leveling && shell_level && !anchor, reference);
        if (!displayed.ready() || aligned != displayed.transform() ||
            placement.width() != displayed.width() || shown_curvature() != displayed.curvature() ||
            transform_dirty) {
            displayed.restore(aligned, placement.width());
            displayed.set_curvature(shown_curvature());
            panel.place(displayed, motion.offset(now));
            transform_dirty = false;
        }
    };
    if (app.background_start()) {
        // The first texture upload can consume much of the summon deadline.
        // Prepare it while hidden, before the helper can advertise readiness.
        app.paint(monotonic_seconds());
        panel.submit(app.renderer, app.view());
        std::cout << (hosted ? "Full Keyboard started hidden; its shell decides when it shows.\n"
                             : "Full Keyboard started in background.\n")
                  << std::flush;
    }
    replacement.frame_completed();
    bool replacement_was_ready = false;
    // The shell's session (docs/integration.md). Requests are handled at the
    // start of a frame; events, telemetry and pings go out at its end.
    std::unique_ptr<ShellConnection> shell;
    int exit_status = 0;
    bool shell_shown = false, ready_sent = false, was_visible = false, shell_haptics = false;
    std::string hide_reason = "shell", geometry_source = "user";
    std::optional<std::tuple<Transform, double>> reported_geometry;
    double geometry_at = -1;
    std::string reported_regions;
    std::string update_when = "idle";
    UpdateHandover handover;
    Updates::State reported_update = Updates::State::Idle;
    std::uint64_t reported_bytes = 0;
    std::string reported_update_error;
    std::array<bool, 2> forwarded_inside{};
    std::array<int, 2> forwarded_moves{};
    std::optional<PreviewRenderer> previews;
    std::optional<std::int64_t> preview_request, check_request;
    if (hosted) {
        const bool installed = [] {
            std::error_code error;
            const auto executable = fs::canonical("/proc/self/exe", error);
            return !error &&
                   executable.parent_path().parent_path().parent_path().filename() == "releases";
        }();
        shell = std::make_unique<ShellConnection>(
            app.options().hosted_fd, FRAMEKEYBOARD_VERSION, app.options().hosted_session,
            [&app, installed] {
                std::vector<std::string> features{"pointer", "sink", "render"};
                const auto state = app.host_state();
                if (json_object_get_boolean(json_object_object_get(state.get(), "swipe"))) {
                    features.emplace_back("swipe");
                }
                features.emplace_back("dictation.server");
                if (app.dictation_model_ready()) {
                    features.emplace_back("dictation.device");
                }
                if (installed && app.updates()) {
                    features.emplace_back("update");
                }
                return features;
            });
        try {
            previews.emplace(VrInstance::runtime_directory());
        } catch (const std::exception& error) {
            std::cerr << "Preview renders unavailable: " << error.what() << '\n';
        }
        std::cout << "Full Keyboard is hosted by a shell; session " << app.options().hosted_session
                  << ".\n"
                  << std::flush;
    }
    auto shell_hide = [&](const char* reason) {
        hide_reason = reason;
        shell_shown = false;
        lifecycle.set_shell_visible(false);
        hide_panel();
    };
    // Pulses the controller in `hand`, or tells a shell that plays its own.
    auto forwarded_haptic = [&](std::size_t hand, unsigned pointer, KeyFeedback kind) {
        if (shell_haptics) {
            // Key vibration off: the shell plays nothing either.
            if (!app.vibration()) {
                return;
            }
            auto fields = json_ptr(json_object_new_object());
            json_object_object_add(fields.get(), "hand",
                                   json_object_new_string(hand == 0 ? "left" : "right"));
            json_object_object_add(fields.get(), "kind",
                                   json_object_new_string(kind == KeyFeedback::Press     ? "press"
                                                          : kind == KeyFeedback::Release ? "release"
                                                                                         : "hover"));
            shell->event("haptic", std::move(fields));
            return;
        }
        const auto device = vr_system()->GetTrackedDeviceIndexForControllerRole(
            hand == 0 ? vr::TrackedControllerRole_LeftHand : vr::TrackedControllerRole_RightHand);
        if (device == vr::k_unTrackedDeviceIndexInvalid) {
            return;
        }
        if (kind == KeyFeedback::Press) {
            feedback.press(pointer, device);
        } else if (kind == KeyFeedback::Release) {
            feedback.release(pointer);
        } else {
            feedback.hover(device);
        }
    };
    // Forwarded pointers use their own IDs, apart from SteamVR's cursors.
    auto forwarded_pointer = [](std::size_t hand) { return 200u + static_cast<unsigned>(hand); };
    auto end_forwarded = [&] {
        for (std::size_t hand = 0; hand < 2; ++hand) {
            app.cancel_pointer(forwarded_pointer(hand)); // a cancel never releases into a press
            feedback.cancel_pointer(forwarded_pointer(hand));
            forwarded_inside[hand] = false;
            sound_activity.pointer(sound_pointer_id(sound_forwarded, hand), false, monotonic_seconds());
        }
    };
    auto suspend_headset_input = [&] {
        lifecycle.suspend_input();
        dashboard_focus.suspend();
        if (focus_probe) {
            focus_probe->set_active(false);
        }
        // Runtime mouse capture is separate from App's held-key state. Reapply
        // None on wake even if the last successful local state was already off.
        set_native_input(false, true);
        end_forwarded();
        last_pressed.reset();
        was_listening = app.listening();
    };
    auto detect_headset_suspend = [&] {
        // A runtime call can be interrupted by sleep after this frame began.
        // Escalate the gate without consuming the frame's wake quarantine.
        if (headset_input.detect_suspend(suspended_seconds())) {
            suspend_headset_input();
        }
    };
    auto forward = [&](json_object* body, double now) {
        detect_headset_suspend();
        json_object* value = nullptr;
        const std::string hand_name = json_object_object_get_ex(body, "hand", &value) &&
                                              json_object_is_type(value, json_type_string)
                                          ? json_object_get_string(value)
                                          : "";
        const std::string phase = json_object_object_get_ex(body, "phase", &value) &&
                                          json_object_is_type(value, json_type_string)
                                      ? json_object_get_string(value)
                                      : "";
        if ((hand_name != "left" && hand_name != "right") || !app.forwarded() || !lifecycle.visible() ||
            headset_input.blocked()) {
            return;
        }
        const std::size_t hand = hand_name == "left" ? 0 : 1;
        const auto pointer = forwarded_pointer(hand);
        auto number = [&](const char* key) {
            json_object* field = nullptr;
            return json_object_object_get_ex(body, key, &field) ? json_object_get_double(field) : 0.0;
        };
        if (phase == "cancel") {
            app.cancel_pointer(pointer);
            feedback.cancel_pointer(pointer);
            forwarded_inside[hand] = false;
            sound_activity.pointer(sound_pointer_id(sound_forwarded, hand), false, now);
            return;
        }
        if (phase == "scroll") {
            if (forwarded_inside[hand]) {
                app.scroll(pointer, number("dx"), number("dy"));
            }
            return;
        }
        const auto [x, y] = uv_to_panel(number("u"), number("v"));
        const bool inside = takes_pointer(app.input_view(), x, y);
        detect_headset_suspend();
        if (headset_input.blocked()) {
            return;
        }
        if (!inside) {
            sound_activity.pointer(sound_pointer_id(sound_forwarded, hand), false, now);
            if (std::exchange(forwarded_inside[hand], false)) {
                // Leaving the accepted areas cancels the press, as focus leave does.
                app.cancel_pointer(pointer);
                feedback.cancel_pointer(pointer);
            }
            return;
        }
        forwarded_inside[hand] = true;
        sound_activity.pointer(sound_pointer_id(sound_forwarded, hand), true, now);
        update_key_sounds(now);
        if (phase == "move") {
            // Moves during a press are kept for swipe, up to 8 per hand a frame.
            if (app.pointer_pressed(pointer) && ++forwarded_moves[hand] > 8) {
                return;
            }
            if (app.move(pointer, x, y)) {
                forwarded_haptic(hand, pointer, KeyFeedback::Hover);
            }
        } else if (phase == "down") {
            app.move(pointer, x, y);
            if (app.down(pointer, x, y, now)) {
                key_pop(KeyFeedback::Press, now);
                forwarded_haptic(hand, pointer, KeyFeedback::Press);
            }
        } else if (phase == "up") {
            if (app.up(pointer, x, y)) {
                key_pop(KeyFeedback::Release, now);
                forwarded_haptic(hand, pointer, KeyFeedback::Release);
            }
        }
    };
    auto read_hints = [](json_object* body, App::HostHints& hints) {
        json_object* object = nullptr;
        if (!json_object_object_get_ex(body, "hints", &object) || !object) {
            return true;
        }
        if (!json_object_is_type(object, json_type_object)) {
            return false;
        }
        for (const auto& [key, field] : {std::pair{"purpose", &hints.purpose},
                                         {"enter", &hints.enter},
                                         {"autocapitalize", &hints.autocapitalize},
                                         {"language", &hints.language}}) {
            json_object* value = nullptr;
            if (json_object_object_get_ex(object, key, &value)) {
                if (!json_object_is_type(value, json_type_string)) {
                    return false;
                }
                *field = json_object_get_string(value);
            }
        }
        return true;
    };
    // `context` in a request: absent, null or a string of at most 64 bytes.
    auto read_context = [](json_object* body, std::optional<std::optional<std::string>>& context) {
        json_object* value = nullptr;
        if (!json_object_object_get_ex(body, "context", &value)) {
            return true;
        }
        if (!value) {
            context = std::optional<std::string>{};
            return true;
        }
        if (!json_object_is_type(value, json_type_string) || json_object_get_string_len(value) > 64) {
            return false;
        }
        context = std::optional<std::string>{json_object_get_string(value)};
        return true;
    };
    auto shell_state = [&] {
        auto state = app.host_state();
        json_object_object_add(state.get(), "visible", json_object_new_boolean(lifecycle.visible()));
        json_object_object_add(state.get(), "reason", json_object_new_string(hide_reason.c_str()));
        json_object_object_add(state.get(), "pointer_mode",
                               json_object_new_string(app.forwarded() ? "forwarded" : "native"));
        if (displayed.ready()) {
            auto* geometry = json_object_new_object();
            json_object_object_add(geometry, "width", json_object_new_double(displayed.width()));
            json_object_object_add(geometry, "matrix", matrix_json(displayed.transform()));
            json_object_object_add(state.get(), "geometry", geometry);
        }
        if (auto* updates = app.updates()) {
            auto* update = json_object_new_object();
            json_object_object_add(update, "state",
                                   json_object_new_string(update_state_name(updates->state())));
            json_object_object_add(state.get(), "update", update);
        }
        return state;
    };
    // Back to prepared: the connection stays with this process, which reads
    // again, and the shell is asked again later.
    auto postpone_handover = [&](double now, const char* why) {
        if (why) {
            std::cout << why << '\n' << std::flush;
        }
        if (handover.draining()) {
            shell->unhold();
            shell->resume_reading(now);
        }
        handover.postpone(now);
        auto fields = json_ptr(json_object_new_object());
        json_object_object_add(fields.get(), "state", json_object_new_string("prepared"));
        shell->event("update", std::move(fields));
    };
    // After `quiesced`, once a frame: the replies drain, then `restarting`,
    // then the descriptor passes. The loop keeps running meanwhile, so input,
    // releases and the watchdog are never held up by a shell slow to read.
    auto continue_handover = [&](double now) {
        if (!handover.draining()) {
            return;
        }
        if (!app.update_waiting()) {
            // The update ended meanwhile; its own state event says how.
            shell->unhold();
            shell->resume_reading(now);
            handover.end();
            return;
        }
        // A summon or new work since `quiesced` postpones an idle update.
        if (!UpdateHandover::ready(update_when, shell_shown, lifecycle.visible() || motion.leaving(),
                                   app.idle_for_update())) {
            postpone_handover(now, nullptr);
            return;
        }
        if (!shell->flush()) {
            if (handover.drain_expired(now)) {
                postpone_handover(now,
                                  handover.restarting()
                                      ? "The shell did not read the handover in time; the update waits."
                                      : "The shell did not read before the handover; the update waits.");
            }
            return;
        }
        if (!handover.restarting()) {
            // Every reply is read: `restarting` is the last line this
            // process sends.
            auto fields = json_ptr(json_object_new_object());
            json_object_object_add(fields.get(), "state", json_object_new_string("restarting"));
            shell->event("update", std::move(fields));
            shell->hold();
            handover.restart(now);
        }
        hosted_handover_fd = shell->release();
        if (hosted_handover_fd < 0) {
            return; // `restarting` drains over the next frames
        }
        handover.end();
        app.activate_update();
    };
    auto handle_request = [&](ShellRequest& request, double now) {
        detect_headset_suspend();
        json_object* body = request.body.get();
        const auto id = request.id.value_or(-1);
        auto get = [&](const char* key) -> json_object* {
            json_object* value = nullptr;
            return json_object_object_get_ex(body, key, &value) ? value : nullptr;
        };
        auto text = [&](const char* key) {
            auto* value = get(key);
            return value && json_object_is_type(value, json_type_string)
                       ? std::string(json_object_get_string(value))
                       : std::string{};
        };
        auto ok = [&](JsonPtr fields = json_ptr(nullptr)) { shell->respond(id, std::move(fields)); };
        auto fail = [&](const std::string& code, const std::string& message) {
            shell->fail(id, code, message);
        };
        const auto& op = request.op;
        auto* router = app.options().shell_router;
        if (op == "pointer") {
            forward(body, now);
        } else if (op == "ack" || op == "reject") {
            auto* seq = get("seq");
            if (router && seq && json_object_is_type(seq, json_type_int)) {
                const auto number = static_cast<std::uint64_t>(json_object_get_int64(seq));
                op == "ack" ? router->acknowledge(text("context"), number)
                            : router->reject(text("context"), number);
            }
        } else if (op == "quiesced") {
            if (!handover.asking() || !app.update_waiting()) {
                return;
            }
            // A `show` or new work may have arrived after the request: check again.
            if (!UpdateHandover::ready(update_when, shell_shown, lifecycle.visible() || motion.leaving(),
                                       app.idle_for_update())) {
                postpone_handover(now, nullptr);
                return;
            }
            // Everything asked before `quiesced` is answered by this process:
            // pings now, a render or check in progress as failed.
            shell->answer_pings();
            if (preview_request) {
                shell->fail(*preview_request, "failed", "The keyboard is restarting for an update.");
                preview_request.reset();
            }
            if (check_request) {
                shell->fail(*check_request, "failed", "The keyboard is restarting for an update.");
                check_request.reset();
            }
            // Nothing after `quiesced` is read. Every reply goes out before
            // `restarting`; a shell that does not read them in time postpones
            // the update instead. Usually all of it completes here.
            shell->stop_reading();
            handover.quiesced(now);
            continue_handover(now);
        } else if (op == "state") {
            ok(shell_state());
        } else if (op == "show" || op == "context") {
            std::optional<std::optional<std::string>> context;
            App::HostHints hints;
            if (!read_context(body, context) || !read_hints(body, hints)) {
                fail("bad_request", "Invalid context or hints.");
                return;
            }
            if (const auto [code, field] = app.check_hints(hints); !code.empty()) {
                fail(code, field);
                return;
            }
            if (op == "context" && !context) {
                fail("bad_request", "context is required.");
                return;
            }
            if (context) {
                app.set_context(*context, hints);
            }
            if (op == "show") {
                const auto view = text("view");
                if (const auto error = app.show_view(view.empty() ? "keyboard" : view); !error.empty()) {
                    fail(error, error == "composing" ? "The view would commit unfinished input."
                                                     : "That view is not available now.");
                    return;
                }
                hide_reason = "shell";
                shell_shown = true;
                lifecycle.set_shell_visible(true);
            }
            ok();
        } else if (op == "hide") {
            shell_hide("shell");
            if (auto* end = get("end_context"); end && json_object_get_boolean(end)) {
                app.set_context(std::nullopt);
            }
            ok();
        } else if (op == "recenter") {
            anchor.reset();
            stop_drag();
            saved.reset();
            recenter_pending = true;
            geometry_source = "recenter";
            lifecycle.request_recenter();
            ok();
        } else if (op == "set_width") {
            auto* meters = get("meters");
            const double width = meters ? json_object_get_double(meters) : 0;
            if (!meters ||
                !(width >= PanelPlacement::minimum_width && width <= PanelPlacement::maximum_width)) {
                fail("bad_request", "meters must be 0.45 to 2.0.");
                return;
            }
            stop_drag();
            placement.set_width(width);
            geometry_source = "shell";
            transform_dirty = true;
            ok();
        } else if (op == "set_pose") {
            const auto matrix = json_matrix(get("matrix"));
            if (!matrix) {
                fail("bad_request", "matrix must be 3x4, row-major.");
                return;
            }
            stop_drag();
            anchor.reset();
            auto* level = get("level");
            shell_level = !level || json_object_get_boolean(level);
            placement.set_transform(*matrix);
            horizon.reset();
            room_facing.reset();
            recenter_pending = false;
            saved.reset();
            geometry_source = "shell";
            transform_dirty = true;
            ok();
        } else if (op == "anchor") {
            auto* overlay = get("overlay");
            if (!overlay) {
                anchor.reset();
                ok();
                return;
            }
            const auto matrix = json_matrix(get("matrix"));
            if (!json_object_is_type(overlay, json_type_string) || !matrix) {
                fail("bad_request", "anchor needs an overlay key and a 3x4 matrix.");
                return;
            }
            stop_drag();
            anchor = std::pair{std::string(json_object_get_string(overlay)), *matrix};
            recenter_pending = false;
            saved.reset();
            geometry_source = "shell";
            ok();
        } else if (op == "lock") {
            auto flag = [&](const char* key, bool current) {
                auto* value = get(key);
                return value ? static_cast<bool>(json_object_get_boolean(value)) : current;
            };
            app.set_locks(flag("move", app.locked_move()), flag("resize", app.locked_resize()));
            if (drag.active() && !app.allows_movement(*drag.source())) {
                stop_drag();
            }
            ok();
        } else if (op == "chrome") {
            App::HostChrome chrome;
            for (const auto& [key, field] : {std::pair{"close", &chrome.close},
                                             {"settings", &chrome.settings},
                                             {"move", &chrome.move},
                                             {"resize", &chrome.resize},
                                             {"favorites", &chrome.favorites}}) {
                if (auto* value = get(key)) {
                    *field = json_object_get_boolean(value);
                }
            }
            app.set_chrome(chrome);
            ok();
        } else if (op == "pointer_mode") {
            const auto mode = text("mode");
            if (mode != "forwarded" && mode != "native") {
                fail("bad_request", "mode must be forwarded or native.");
                return;
            }
            const auto haptics_owner = text("haptics");
            shell_haptics = haptics_owner == "shell";
            // Every switch releases keys and clears pointers.
            stop_drag();
            set_native_input(false);
            clear_sound_pointers(now);
            end_forwarded();
            hovered_devices.fill(false);
            on_own_controls.fill(0);
            pointer_devices.clear();
            scene_pointer.reset();
            scene_inside.fill(false);
            scene_gap.fill(std::nullopt);
            scene_idle.fill(std::nullopt);
            cursors.hide();
            resizers.hide();
            app.set_forwarded(mode == "forwarded");
            reported_regions.clear();
            ok();
        } else if (op == "sink") {
            auto* on = get("on");
            if (!on || !json_object_is_type(on, json_type_boolean)) {
                fail("bad_request", "on must be a boolean.");
                return;
            }
            app.set_sink(json_object_get_boolean(on), shell->client());
            ok();
        } else if (op == "theme.select") {
            if (const auto error = app.host_theme_select(text("theme"), id); !error.empty()) {
                fail(error, "Unknown theme.");
                return;
            }
            ok();
        } else if (op == "theme.set") {
            auto* theme = get("theme");
            if (!theme || !json_object_is_type(theme, json_type_object)) {
                fail("invalid_theme", "theme must be an object.");
                return;
            }
            const auto [code, message] =
                app.host_theme_set(json_object_to_json_string_ext(theme, JSON_C_TO_STRING_PLAIN));
            if (!code.empty()) {
                fail(code, message);
                return;
            }
            ok();
        } else if (op == "theme.reset") {
            app.host_theme_reset();
            ok();
        } else if (op == "settings.get") {
            auto fields = json_ptr(json_object_new_object());
            json_object_object_add(fields.get(), "values", json_object_get(app.host_settings().get()));
            ok(std::move(fields));
        } else if (op == "settings.set") {
            const auto [code, key] = app.host_settings_set(get("values"), id);
            if (!code.empty()) {
                fail(code, key);
                return;
            }
            ok();
        } else if (op == "select") {
            if (const auto error =
                    app.host_select(text("layout"), text("language"), text("favorite"), id);
                !error.empty()) {
                fail(error, "That layout and language cannot be selected together.");
                return;
            }
            ok();
        } else if (op == "reload") {
            try {
                app.reload();
                ok();
            } catch (const std::exception& error) {
                fail("failed", error.what());
            }
        } else if (op == "profiles.list") {
            ok(app.host_profiles());
        } else if (op.starts_with("dictation.")) {
            if (op == "dictation.start" && headset_input.blocked()) {
                fail("unavailable", "Dictation needs an active headset.");
                return;
            }
            auto [code, fields] = app.host_dictation_request(op, body);
            if (!code.empty()) {
                fail(code, code == "composing" ? "Dictation would commit unfinished input."
                                               : "Dictation cannot do that now.");
                return;
            }
            ok(std::move(fields));
        } else if (op == "update.check" || op == "update.install" || op == "update.cancel") {
            auto* updates = app.updates();
            if (!updates) {
                fail("unavailable", "Updates need an installed release.");
                return;
            }
            if (op == "update.check") {
                if (check_request || !updates->check(now)) {
                    fail("busy", "An update is already in progress.");
                    return;
                }
                check_request = id; // answered with the result
                return;
            } else if (op == "update.install") {
                const auto when = text("when");
                if (!when.empty() && when != "idle" && when != "now") {
                    fail("bad_request", "when must be idle or now.");
                    return;
                }
                update_when = when.empty() ? "idle" : when;
                if (!updates->install(now, text("version"), shell_protocol_version)) {
                    fail("busy", "An update is already in progress.");
                    return;
                }
            } else {
                handover.end();
                if (!updates->cancel(now)) {
                    fail("unavailable", "No update is waiting to be activated.");
                    return;
                }
            }
            ok();
        } else if (op == "render") {
            if (!previews) {
                fail("unavailable", "Preview renders are unavailable.");
                return;
            }
            PreviewRenderer::Request render;
            render.id = id;
            render.view = text("view").empty() ? "keyboard" : text("view");
            const auto& selection = app.selection();
            render.layout = text("layout").empty() ? selection.layout : text("layout");
            render.language = text("language").empty() ? selection.language : text("language");
            render.theme = text("theme").empty() ? selection.theme : text("theme");
            render.data_dir = app.options().data_dir;
            if (render.theme == "shell") {
                render.theme_json = app.host_theme_json();
            }
            if (auto* width = get("width")) {
                render.width =
                    json_object_is_type(width, json_type_int) ? json_object_get_int(width) : -1;
            }
            if ((render.theme == "shell" && render.theme_json.empty()) || render.width < 0 ||
                (render.width > 0 && (render.width < 64 || render.width > 2048)) ||
                (render.view != "keyboard" && render.view != "settings" && render.view != "emoji" &&
                 render.view != "dictation")) {
                fail("bad_request", "Render a known view and theme, 64 to 2048 pixels wide.");
                return;
            }
            if (preview_request || !previews->start(render)) {
                fail("busy", "Another preview is being rendered.");
                return;
            }
            preview_request = id; // answered when the worker finishes
        } else {
            fail("unknown_op", "Unknown operation.");
        }
    };
    auto dismiss_panel = [&] {
        if (app.take_dismissal()) {
            if (hosted) {
                // X hides; the shell decides whether to show the panel again.
                app.take_user_hide();
                hide_reason = "user";
                shell_shown = false;
                lifecycle.set_shell_visible(false);
                hide_panel();
                return;
            }
            lifecycle.dismiss();
        }
    };
    while (!done && !app.quitting() && !interrupted) {
        const auto frame_started = std::chrono::steady_clock::now();
        const double now = monotonic_seconds();
        if (now >= next_sync_check && app.sync_enabled()) {
            next_sync_check = now + (app.pc_desktop() ? .5 : 10.);
            app.sync_headset(sync_headset(app.pc_desktop()));
        }
        laser_rays.begin_frame(now);
        // Sleep can consume the release event. End every held/captured action
        // before reading forwarded or native input from this frame. Boot time
        // advances during suspend; monotonic time (and our polling timer) does not.
        const double suspended = suspended_seconds();
        if (now >= next_worn_check || suspended > last_suspended + 1) {
            next_worn_check = now + .25;
            worn = vr_system()->GetTrackedDeviceActivityLevel(vr::k_unTrackedDeviceIndex_Hmd) !=
                   vr::k_EDeviceActivityLevel_Standby;
        }
        last_suspended = suspended;
        if (headset_input.update(suspended, worn)) {
            suspend_headset_input();
        }
        if (duration > 0 && now - start >= duration) {
            break;
        }
        forwarded_moves.fill(0);
        if (shell) {
            // An update successor reports `ready` only once the update is committed.
            if (!ready_sent && update_committed()) {
                shell->ready(now);
                ready_sent = true;
            }
            for (auto& request : shell->poll(now)) {
                handle_request(request, now);
                if (shell->fd() < 0 || hosted_handover_fd >= 0 || handover.draining()) {
                    break; // handing over: nothing after `quiesced` is read
                }
            }
            if (hosted_handover_fd < 0) {
                switch (shell->status(now)) {
                case ShellConnection::Status::Open:
                    break;
                case ShellConnection::Status::Closed:
                case ShellConnection::Status::Violated:
                    // The shell's connection is the session: it ends the keyboard.
                    std::cout << "The shell closed its connection.\n" << std::flush;
                    app.request_quit();
                    break;
                case ShellConnection::Status::NoHello:
                case ShellConnection::Status::LeaseGone:
                    std::cout << "The shell stopped answering; exiting.\n" << std::flush;
                    exit_status = hosted_exit::shell_gone;
                    app.request_quit();
                    break;
                }
                if (shell->take_lease_lapsed(now)) {
                    // Hung, perhaps only stalled: input stops, host state stays.
                    std::cout << "The shell's lease expired.\n" << std::flush;
                    shell_hide("lease");
                    end_forwarded();
                    app.set_context(std::nullopt);
                    app.cancel(true, "the shell's lease expired");
                }
            }
            if (app.quitting()) {
                break;
            }
        }
        replacement.poll(now);
        if (replacement.take_unsupported_control()) {
            app.report_status(ui("status.shortcuts-steam-fields"));
        }
        const auto native = replacement.state();
        if (!app.pc_desktop()) {
            auto* sync = app.panel_sync();
            if (sync) {
                sync->play_client(app.streaming_support() ? native.stream_pid : 0);
            }
            replacement.companion(sync ? &sync->companion() : nullptr, now);
            app.update_companion(replacement.active_companion());
        }
        app.set_replacement_available(native.available, replacement.unavailable_reason());
        app.set_native_session(native.open);
        // Before the lifecycle routes input to a new request's owner.
        app.set_native_request(native.open ? native.request : 0);
        const bool replace = app.replace_native_keyboard();
        // Wake the watchdog before this frame can start the helper that reads
        // its health. A hosted panel is watched too.
        watchdog_schedule.set_enabled(watchdog_enabled(replace || hosted, window_laser.on()));
        const auto instance_request = instance.poll();
        const bool relaunch = instance_request == VrInstance::Request::Recenter;
        if (app.options().desktop_window) {
            const auto action =
                app.options().desktop_window(native.available, lifecycle.visible(), relaunch);
            if (action == Options::DesktopAction::Quit ||
                instance_request == VrInstance::Request::Quit) {
                app.request_quit();
                break;
            }
            if (action == Options::DesktopAction::Detach) {
                break;
            }
        }
        if (instance_request == VrInstance::Request::Quit) {
            // Another launch takes over, as Settings → Quit would end this one.
            std::cout << "Quit requested by another launch.\n" << std::flush;
            app.request_quit();
            break;
        }
        if (instance_request == VrInstance::Request::Launched && shell) {
            // The user tapped the launcher; the shell decides whether to show.
            auto fields = json_ptr(json_object_new_object());
            json_object_object_add(fields.get(), "source", json_object_new_string("launcher"));
            shell->event("launch", std::move(fields));
        }
        // The user started this update: request visibility on the first frame,
        // independently of native eligibility. The bridge closes the handed-back
        // native presentation; the lifecycle gates typing separately from visibility.
        // A stall the window laser alone armed hid everything, and nothing
        // took over: the keyboard shows again as it was, its place and state
        // unchanged. Its dots, bars and the window laser show again at their
        // owners' next decision (OverlayShown).
        if (laser_stalled.exchange(false)) {
            // Said once per stall, so a log shows how often it happens (R412).
            std::cout << "A stall hid the keyboard's overlays; they show again.\n" << std::flush;
            if (lifecycle.visible()) {
                check(vr_overlay()->ShowOverlay(panel.handle()), "Show keyboard");
            }
        }
        const bool reveal = reveal_pending && !reveal_requested;
        reveal_requested |= reveal;
        // Decide which device owns the page before the Desktop guard
        // retires its old request. Never treat Steam Search as Gamescope.
        // A closed dashboard alone is not a switch (passthrough).
        const bool steam_dashboard = vr_overlay()->IsDashboardVisible();
        desktop_window = 0;
        pc::DesktopView desktop;
        if (app.pc_desktop() &&
            (steam_dashboard || (native.open && native.local) || (link && link->streaming()))) {
            desktop = pc::desktop_view(vr_overlay(), steam_dashboard);
            if (!steam_dashboard && desktop.selected) {
                desktop_window = desktop.handle;
            }
        }
        const bool dashboard_visible = steam_dashboard || desktop_window;
        auto page = pc::DashboardPage::Unknown;
        bool native_page_keyboard = false;
        if (app.pc_desktop() && dashboard_visible) {
            const bool on_desktop = desktop.selected;
            vr::VROverlayHandle_t main{};
            const bool on_steam = steam_dashboard &&
                                  vr_overlay()->FindOverlay("valve.steam.gamepadui.main", &main) ==
                                      vr::VROverlayError_None &&
                                  vr_overlay()->IsActiveDashboardOverlay(main) &&
                                  vr_overlay()->IsOverlayVisible(main);
            native_page_keyboard = (!on_desktop || on_steam) && stock_visible();
            page = pc::dashboard_page(desktop.handle != 0, on_desktop, on_steam, native_page_keyboard);
        }
        if (link) {
            const unsigned route = link->enabled() ? link->panel_route() : 0;
            if (route != panel_route) {
                panel_route = route;
                panel_handoff.reset();
                mirrored_pose.reset();
                mirrored_panel.reset();
                pending_panel.reset();
            }
        }
        if (app.pc_desktop() && link) {
            // Only transfer ownership waits for a stable page. Input,
            // Steam's native keyboard and visibility use the live state.
            const auto decision =
                handoff.observe(page, lifecycle.visible() || lifecycle.transferred(), now);
            if (linked && !panel_away && decision.departing_open) {
                if (auto current = page_pose(*decision.departing_open)) {
                    link->publish_panel(*current);
                }
            }
            if (decision.pc) {
                link->desktop_page(*decision.pc);
            }
        }
        lifecycle.begin_frame({.replacement_enabled = replace,
                               .native = native,
                               .routed_remote = replacement.remote(),
                               .watchdog_stalled = replacement_stalled.exchange(false),
                               .relaunch = relaunch && !app.options().desktop_window,
                               .reveal = reveal,
                               .dictation_hold = !app.pc_desktop() && app.dictation_holds_panel(),
                               // The PC guard owns continuation so a native request
                               // from another application always displaces the panel.
                               .keep_open = !app.pc_desktop() && app.keep_open(),
                               .button = replacement.take_button_press(),
                               .now = now});
        if (link) {
            const bool active = link->streaming();
            if (link->sample_requested()) {
                link->depart(page_pose(lifecycle.visible() || lifecycle.transferred()));
            }
            if (active != linked || panel_away != link->away()) {
                const bool leaving_page = linked && active && !panel_away && link->away();
                linked = active;
                panel_away = link->away();
                publish_at = 0;
                mirrored_pose.reset();
                mirrored_panel.reset();
                if (leaving_page && !app.pc_desktop()) {
                    link->depart(page_pose(lifecycle.visible() || lifecycle.transferred()));
                }
                cut_exit = panel_away;
                lifecycle.set_stream_away(panel_away);
                cut_exit = false;
                if (panel_away) {
                    pending_panel.reset();
                    app.transfer_passthrough(false);
                }
                if (app.pc_desktop() && !linked) {
                    // Only the transfer ends. The local dashboard still owns
                    // the same placement reference after a disconnect.
                    lifecycle.cancel_transfer();
                    pending_panel.reset();
                }
            }
            if (auto incoming = link->take_panel()) {
                if (incoming->width > 0 && !drag.active()) {
                    pending_panel = *incoming;
                    waiting_for_dashboard = false;
                    mirrored_pose.reset();
                    mirrored_panel.reset();
                    incoming_head.reset();
                    Transform head{};
                    if (!incoming->dashboard && incoming->offset && panel.read_head(head)) {
                        incoming_head = head;
                    }
                    // A closed keyboard may never render another frame before
                    // exit. Persist the new dimensions and rebase the offset
                    // on its last local anchor without showing the overlay.
                    if (!incoming->open && !lifecycle.visible() && (displayed.ready() || saved)) {
                        auto local = displayed.ready() ? placement_to_save() : *saved;
                        // A hidden dashboard can still be at its old location.
                        // Only the first live sample may establish calibration.
                        auto preview = panel_handoff;
                        if (auto pose = preview.restore(*incoming, local.dashboard, local.dashboard_bar,
                                                        incoming_head)) {
                            local.transform = *pose;
                        }
                        local.width = incoming->width;
                        local.curvature = incoming->curvature;
                        if (displayed.ready()) {
                            displayed.restore(local.transform, local.width);
                            placement.restore(local.transform, local.width);
                            placement.set_curvature(local.curvature);
                            transform_dirty = true;
                        } else {
                            saved = local;
                        }
                        placement_writer.save(local);
                    }
                }
                if (incoming->open && !lifecycle.visible()) {
                    lifecycle.accept_transfer();
                    // A stream can start or end with its dashboard closed.
                    // Allow this one presentation until the dashboard opens.
                    if (lifecycle.transferred() && !dashboard_visible) {
                        app.transfer_passthrough(true);
                    }
                }
            }
            if (app.pc_desktop() && lifecycle.transferred() &&
                pc::dismiss_transfer(page, app.keep_open(), native_page_keyboard || stock_visible())) {
                lifecycle.cancel_transfer();
            }
        }
        if (lifecycle.take_button_close()) {
            // The keyboard button closes a Keep open panel as X does.
            app.close_with_x();
            dismiss_panel();
        }
        app.set_field_needed(lifecycle.field_needed());
        if (dashboard_visible || !lifecycle.transferred()) {
            app.transfer_passthrough(false);
        }
        // Whether Steam's dashboard has the keys, watched only while the panel
        // shows in the dashboard: the probe polls X then only.
        const bool on_panel =
            std::any_of(hovered_devices.begin(), hovered_devices.end(), [](bool on) { return on; });
        // A PC request belongs to the Desktop overlay, not a Gamescope X11 window.
        const bool in_dashboard =
            !hosted && !app.pc_desktop() && lifecycle.visible() && dashboard_visible && !scene_input;
        const bool sample_focus = in_dashboard && !headset_input.blocked();
        bool focus_known = false;
        if (!sample_focus) {
            if (focus_probe) {
                focus_probe->set_active(false);
            }
        } else {
            if (!focus_probe) {
                // Gamescope's first X display, where Steam runs, as for HiddenFocusCue.
                const char* display = std::getenv("DISPLAY");
                focus_probe = std::make_unique<KeyboardFocusProbe>(display && *display ? display : ":0");
            }
            focus_probe->set_active(true);
        }
        if (sample_focus) {
            // Pulls only read what is found: discovery never runs at a pull.
            hidden_focus.overlays.discover(now);
            watch_clicks(now);
            // Only the dashboard's own page window: hovering its bottom bar
            // gives the bar and its popups ("X Close") the keys for a moment,
            // with no choice made. Steam names that window "SteamVR".
            const auto focus = focus_probe->sample();
            focus_known = focus.started > 0 && focus.window.id > 1 && focus.app.id > 1;
            if (focus_known) {
                using Keys = DashboardFocus::Keys;
                const bool page = focus.window.steam && focus.window.title == "SteamVR";
                const auto keys = page ? Keys::page : focus.window.steam ? Keys::steam : Keys::app;
                const bool asks = keys == Keys::app && dashboard_focus.wants_visibility();
                if (!asks) {
                    app_visible.reset();
                } else if (focus.started != visibility_sample) {
                    visibility_sample = focus.started;
                    const auto& title = focus.app.title;
                    const auto visible = hidden_focus.overlays.visible();
                    DashboardFocus::Sight sight;
                    sight.named = hidden_focus.overlays.shows(title);
                    sight.titled = !title.empty() && title.size() < vr::k_unVROverlayMaxNameLength;
                    sight.new_window =
                        pull_complete &&
                        std::any_of(visible.begin(), visible.end(), [&](std::uint32_t number) {
                            return std::find(pull_windows.begin(), pull_windows.end(), number) ==
                                   pull_windows.end();
                        });
                    if (pull_pointed) {
                        const auto pulled = hidden_focus.overlays.seen(*pull_pointed, title);
                        sight.pulled_shows = pulled.shows;
                        sight.pulled_named = pulled.named;
                    }
                    app_visible = dashboard_focus.shown(sight);
                    shown_by = sight.named    ? "by title"
                               : pull_pointed ? "window pulled on"
                                              : "new window";
                }
                const bool was_focused = dashboard_focus.focused();
                const bool was_pending = dashboard_focus.click_pending();
                dashboard_focus.update(true, keys, focus.app.id, now, focus.started, app_visible);
                if constexpr (trace_focus) {
                    const auto described = trace_keys(focus.window, page);
                    const bool changed = dashboard_focus.focused() != was_focused ||
                                         dashboard_focus.click_pending() != was_pending ||
                                         described != traced_keys;
                    if (focus.started != traced_sample &&
                        (changed || focus.started < trace_samples_until)) {
                        traced_sample = focus.started;
                        traced_keys = described;
                        std::cout << "focus-trace sample " << trace_time(focus.started) << " seen "
                                  << trace_time(now) << " keys=" << described
                                  << " app=" << trace_window(focus.app.id)
                                  << (!asks          ? ""
                                      : *app_visible ? " app-shown=yes"
                                                     : " app-shown=no")
                                  << (asks ? std::string(" (") + shown_by + ")" : std::string())
                                  << " -> " << trace_decision(was_focused, was_pending, dashboard_focus)
                                  << "\n"
                                  << std::flush;
                    }
                }
            }
        } else if (!in_dashboard) {
            dashboard_focus.reset();
            click_watches = {};
        }
        // A Steam field's own route still types; anything else would reach the
        // app Gamescope falls back to, not the dashboard the user is in.
        bool dashboard_block =
            in_dashboard && (!focus_known || dashboard_focus.focused()) && !replacement.remote();
        if (app.options().input == InputBackend::DesktopPortal) {
            // Focus mode may keep the panel visible over other Steam pages.
            // Only Desktop (or explicitly staying over the scene) can type.
            // An explicitly transferred panel has no native field to adopt.
            // It still requires the local portal and a valid Desktop target.
            const bool local_panel =
                (native.active && native.local) ||
                (linked && lifecycle.transferred() && native.available && !native.open);
            bool destination = !dashboard_visible && app.passthrough();
            if (dashboard_visible && lifecycle.visible() && local_panel) {
                destination = page == pc::DashboardPage::Desktop;
            }
            dashboard_block = !local_panel || !destination || !app.options().desktop_accepts_input ||
                              !app.options().desktop_accepts_input();
        }
        // The bar takes only an answer as a change of focus (R343).
        app.set_dashboard_focus(dashboard_block, !in_dashboard || focus_known || replacement.remote());
        if constexpr (trace_focus) {
            if (dashboard_block != traced_block) {
                traced_block = dashboard_block;
                std::cout << "focus-trace dashboard block " << (dashboard_block ? "on " : "off ")
                          << trace_time(now) << "\n"
                          << std::flush;
            }
            if (in_dashboard && on_panel != traced_on_panel) {
                traced_on_panel = on_panel;
                std::cout << "focus-trace laser " << (on_panel ? "on" : "off") << " keyboard "
                          << trace_time(now) << "\n"
                          << std::flush;
            }
        }
        // The Keep open cue: typing goes to Gamescope's focused window, held
        // without a field or into a local app's field, and it is out of sight.
        hidden_window_shown = hidden_focus.update(
            !hosted && !app.pc_desktop() && app.keep_open(), lifecycle.visible(),
            !replacement.remote() && !lifecycle.field_needed() && !dashboard_block, now,
            [&]() -> std::optional<Ray> {
                return dashboard_visible ? laser_rays.read(vr_overlay()->GetPrimaryDashboardDevice())
                                         : std::nullopt;
            });
        app.set_hidden_focus(hidden_window_shown);
        app.set_hidden_window(hidden_window_shown ? hidden_focus.title() : std::string());
        if constexpr (show_input_target) {
            if (focus_probe && in_dashboard) {
                const auto keys = target_name(focus_probe->window());
                if (on_panel && !laser_on_panel) {
                    entry_target = keys; // Before SteamVR moves input focus to our overlay.
                }
                const auto target = replacement.remote() ? std::string("Steam field")
                                    : lifecycle.field_needed()
                                        ? std::string("nothing (waiting for a field)")
                                    : dashboard_block ? std::string("nothing (dashboard)")
                                                      : target_name(focus_probe->app());
                app.set_debug_status("To: " + target + " | keys now: " + keys +
                                     (entry_target.empty() ? "" : " | on entry: " + entry_target));
            }
            laser_on_panel = on_panel;
        }
        if (!hosted && !app.pc_desktop() &&
            passthrough_requests.take(replace, native, dashboard_visible)) {
            std::cout << "Passthrough turned on for a request outside the dashboard.\n" << std::flush;
            app.set_passthrough(true);
        }
        if (!hosted && !app.pc_desktop() && app.dashboard_visibility(dashboard_visible)) {
            std::cout << "Passthrough turned on to keep dictation listening.\n" << std::flush;
        }
        // Under a shell the panel shows where the shell decides, dashboard or
        // not; outside the dashboard the keyboard reads the controllers itself,
        // unless the shell forwards its own pointer.
        // The Steam UI owns the search field. Yield immediately, including
        // a Focus-mode panel held over from Desktop, without hiding Steam.
        const bool panel_presentable =
            !native_page_keyboard && (hosted || dashboard_visible || app.passthrough());
        lifecycle.dashboard_visibility(panel_presentable);
        const bool scene = !dashboard_visible && NativePointerInputPolicy::wants_scene(app);
        if (scene != scene_input) {
            // SteamVR's laser and the passthrough pointer never share a press:
            // release everything held, keeping unfinished composition and
            // text already accepted for the same target.
            stop_drag();
            if (app.options().input == InputBackend::DesktopPortal) {
                app.desktop_pointer_changed();
            } else {
                app.release_input(false);
            }
            if (!scene) {
                app.scene_pointer_ended(dashboard_visible);
            }
            clear_sound_pointers(now);
            hovered_devices.fill(false);
            on_own_controls.fill(0);
            pointer_devices.clear();
            scene_pointer.reset();
            scene_inside.fill(false);
            scene_gap.fill(std::nullopt);
            scene_idle.fill(std::nullopt);
            cursors.hide();
            scene_input = scene;
            std::cout << (scene ? "Passthrough pointer active.\n" : "Dashboard laser active.\n")
                      << std::flush;
        }
        if constexpr (trace_focus) {
            // Where typed text goes (OutputController's window check), in
            // passthrough too, so a dashboard close that moves it shows. Ids only.
            const auto window = replacement.focused_window();
            if (lifecycle.visible() && window != traced_window) {
                traced_window = window;
                std::cout << "focus-trace window " << trace_window(window) << " " << trace_time(now)
                          << (scene_input ? " passthrough" : " dashboard") << "\n"
                          << std::flush;
            }
        }
        // While SteamVR's laser is on no overlay, a controller's buttons go on
        // to a stream as a gamepad's, and outside a game the PC turns a trigger
        // pull into a mouse click where its cursor is. The keyboard's own
        // pointer leaves the laser on nothing, so a key press also clicked on
        // the PC. While it types into a stream the panel takes the laser too,
        // as Steam's keyboard does; its events stay unused, since the loop
        // below skips them while the keyboard's own pointer has the input.
        if (const bool sink = StreamLaser::sink(scene_input, native.stream, native.active);
            sink != stream_sink) {
            stream_sink = sink;
            update_native_input(true);
            if (sink) {
                // SteamVR's laser mode is held from this frame on (R370).
                window_laser.show(true);
            } else {
                std::cout << "Panel leaves SteamVR's laser.\n" << std::flush;
            }
            sink_input_logged.reset();
        }
        // Disable after this frame's dashboard/scene/forwarded mode is known.
        // Only fresh presentation below may re-enable the SDK mouse path.
        update_native_input();
        // Hidden panels cannot be grabbed. Do not query both render models in
        // standby; require a released grip sample again when the panel returns.
        if (!lifecycle.visible()) {
            grip_input.reset();
        }
        // Which curve bar each hand's laser is on, by the pose shown: a grip
        // there bends the keyboard, and wins over grab-to-move. Only hands:
        // the head cursor has no grip.
        bars.scan(
            !headset_input.blocked() && lifecycle.visible() && displayed.ready() && !drag.active() &&
                panel.curves() && app.allows_movement(MoveSource::Curve),
            displayed, laser_rays, [&] { return app.geometry(); }, [&] { return app.input_view(); });
        const auto& on_bar = bars.scan().on_bar;
        const bool on_any_bar = bars.scan().any();
        // A grab starts only from a hand whose laser is on the panel, and a grip
        // drag follows its own hand. Otherwise reading both controllers' render
        // models each frame finds nothing to do; a reset latch then needs a
        // released sample again, so a grip held while pointing in starts nothing.
        const bool grip_wanted =
            drag.by_grip() || on_any_bar ||
            std::any_of(hovered_devices.begin(), hovered_devices.end(), [](bool on) { return on; });
        if (!grip_wanted) {
            grip_input.reset();
        }
        // Grab-to-move reads the grip over the keys; Curved keyboard over its bars.
        const bool grip_used = app.use_drag_to_move() || drag.by_grip() || on_any_bar;
        const auto grips = grip_wanted && !headset_input.blocked() && lifecycle.visible() && grip_used
                               ? grip_input.poll()
                               : std::array<GrabSample, 2>{};
        detect_headset_suspend();
        if (!grip_used) {
            grip_input.reset();
        }
        if (drag.active() && !app.allows_movement(*drag.source())) {
            stop_drag();
        }
        vr::VREvent_t event{};
        while (vr_system()->PollNextEvent(&event, sizeof(event))) {
            if (event.eventType == vr::VREvent_Quit) {
                vr_system()->AcknowledgeQuit_Exiting();
                done = true;
            }
            if (event.eventType == vr::VREvent_SeatedZeroPoseReset ||
                event.eventType == vr::VREvent_ChaperoneUniverseHasChanged) {
                clear_sound_pointers(now);
                lifecycle.focus_lost();
                recenter_pending = true;
                saved.reset();
                previous_dashboard.reset();
                have_scene_placement = false;
                mirrored_pose.reset();
                mirrored_panel.reset();
                dashboard_anchor = {};
                panel_handoff.reset();
                incoming_head.reset();
            }
            if (event.eventType == vr::VREvent_VRInputFocusChanged) {
                clear_sound_pointers(now);
                lifecycle.focus_lost();
            }
            if (LaserRays::invalidates(event.eventType)) {
                laser_rays.forget();
                sticks.forget();
            }
            if (event.eventType == vr::VREvent_TrackedDeviceDeactivated) {
                forget_sound_device(event.trackedDeviceIndex, now);
                lifecycle.device_lost(event.trackedDeviceIndex,
                                      drag.active() ? std::optional{drag.device()} : std::nullopt);
            }
        }
        // SteamVR laser events and the passthrough pointer share these handlers.
        auto pointer_move = [&](unsigned pointer, vr::TrackedDeviceIndex_t device, double x, double y,
                                bool controller) {
            detect_headset_suspend();
            if (headset_input.blocked()) {
                return;
            }
            if (device < hovered_devices.size()) {
                // The last mask: pointer_bounds() and the move handle, so a
                // laser on the shortcut bar or an open menu counts as on the
                // keyboard for the click watch and grabbing (R319).
                const auto& areas = panel.mask_areas();
                hovered_devices[device] = std::any_of(
                    areas.begin(), areas.end(), [&](const Rect& area) { return area.contains(x, y); });
            }
            if (!drag.active()) {
                if (app.move(pointer, x, y) && controller) {
                    feedback.hover(device);
                }
            }
        };
        // A second down from the owner proves an off-panel release was
        // missed. Consume it as cancellation, never as a stray key press.
        auto recover_drag = [&](vr::TrackedDeviceIndex_t device, unsigned pointer) {
            if (app.pc_desktop() && drag.owns_pointer(device, pointer)) {
                stop_drag(true, "next press");
                return true;
            }
            return false;
        };
        auto pointer_down = [&](unsigned pointer, vr::TrackedDeviceIndex_t device, double x, double y,
                                bool controller, bool tracked_pointer) {
            detect_headset_suspend();
            if (headset_input.blocked()) {
                return;
            }
            if (recover_drag(device, pointer) || drag.active()) {
                return;
            }
            const auto view = app.input_view();
            const auto handle = panel_move_handle_bounds(view);
            if (app.allows_movement(MoveSource::Laser) && !view.popup && handle &&
                handle->contains(x, y)) {
                const auto input = grip_input.laser_sample(device);
                if (tracked_pointer && placement.ready() &&
                    drag.start(input, displayed, now, MoveSource::Laser, pointer)) {
                    placement.restore(displayed.transform(), displayed.width());
                    horizon.reset();
                    feedback.cancel();
                    app.set_dragging(true);
                    std::cout << "Keyboard movement started: "
                              << (controller ? "controller" : "head cursor") << ".\n"
                              << std::flush;
                } else if (!tracked_pointer) {
                    // Source metadata for a handle click only. Never log
                    // coordinates or pointer/key events over typed keys.
                    std::cout << "Keyboard movement ignored: untracked pointer device " << device
                              << ", cursor " << pointer << ".\n"
                              << std::flush;
                }
                return; // A handle press must never also reach a key.
            }
            // Grabbing cannot also type if grip and trigger arrive together.
            // Only with Grab to move on: otherwise grips are read just for the
            // curve bars, and a bend already keeps presses off the keys.
            const bool grabbing =
                app.use_drag_to_move() && std::any_of(grips.begin(), grips.end(), [&](const auto& grip) {
                    return grip.active && grip.held && grip.device == device;
                });
            if (app.pinned() || !grabbing) {
                const bool key_pressed = app.down(pointer, x, y, now);
                if (key_pressed) {
                    key_pop(KeyFeedback::Press, now);
                }
                if (key_pressed && controller) {
                    feedback.press(pointer, device);
                }
                if (controller) {
                    last_pressed = device;
                }
            }
        };
        // Either corner scales the keyboard about its center.
        auto start_resize = [&](std::size_t side, vr::TrackedDeviceIndex_t device, unsigned pointer) {
            detect_headset_suspend();
            if (headset_input.blocked()) {
                return;
            }
            if (drag.active() || !displayed.ready() || !app.allows_movement(MoveSource::Resize)) {
                return;
            }
            const auto ray = laser_rays.read(device);
            // On a curved keyboard the resize follows the laser on the plane
            // through the bent corners, which have come forward by the bend.
            auto plane = displayed.transform();
            const double forward = curve_depth(displayed.width(), displayed.curvature());
            for (std::size_t r = 0; r < 3; ++r) {
                plane[r][3] += plane[r][2] * forward;
            }
            PanelResize resize;
            if (!ray || !resize.begin(plane, displayed.width(), *ray) ||
                !drag.start_resize(device, pointer, resize, now)) {
                return;
            }
            // Only the width changes, so leveling keeps running on the same pose.
            resize_side = side;
            resizers.hide(1 - side);
            feedback.cancel();
            app.set_dragging(true, true);
            std::cout << "Keyboard resize started.\n" << std::flush;
        };
        // A curve bar bends the keyboard, held by the trigger like a resizer or
        // by the grip; it wins over grab-to-move. Only the bend changes.
        auto start_bend = [&](std::size_t side, vr::TrackedDeviceIndex_t device, unsigned pointer,
                              bool by_grip) {
            detect_headset_suspend();
            if (headset_input.blocked() || drag.active() || !displayed.ready() || !panel.curves() ||
                !app.allows_movement(MoveSource::Curve)) {
                return false;
            }
            const auto ray = laser_rays.read(device);
            const auto handle = curve_bar_frame(app.geometry(), displayed, side);
            // From the saved bend, not the shown one: a flat keyboard shows the
            // resting bend, and a grab let go unmoved must keep it at 0.
            if (!ray || !drag.start_bend(device, pointer, by_grip, displayed.transform(),
                                         displayed.width(), placement.curvature(),
                                         {handle[0][3], handle[1][3], handle[2][3]}, *ray, now)) {
                return false;
            }
            bars.began(side);
            feedback.cancel();
            app.set_dragging(true, true);
            std::cout << "Keyboard bend started: " << (by_grip ? "grip" : "trigger") << ".\n"
                      << std::flush;
            return true;
        };
        auto pointer_up = [&](unsigned pointer, vr::TrackedDeviceIndex_t device, double x, double y) {
            detect_headset_suspend();
            if (headset_input.blocked()) {
                return;
            }
            if (drag.owns_pointer(device, pointer)) {
                stop_drag(true);
                app.move(pointer, x, y);
            } else if (!drag.active() && app.up(pointer, x, y)) {
                key_pop(KeyFeedback::Release, now);
                feedback.release(pointer);
            }
        };
        // Resizer events come first: a press there and a quick release over
        // the keyboard in the same frame must start the capture before it ends.
        for (std::size_t side = 0; side < 2; ++side) {
            while (resizers.poll(side, event)) {
                track_own_controls(event, static_cast<unsigned>(side));
                detect_headset_suspend();
                if (headset_input.blocked() || !lifecycle.visible() || scene_input ||
                    !dashboard_visible || done || app.quitting() || app.forwarded()) {
                    continue;
                }
                const auto device = event.trackedDeviceIndex;
                const auto surface = side == 0 ? sound_resize_left : sound_resize_right;
                const auto sound_device =
                    device < vr::k_unMaxTrackedDeviceCount ? device : vr::k_unTrackedDeviceIndexInvalid;
                const auto token = sound_pointer_id(surface, sound_device);
                if (event.eventType == vr::VREvent_MouseLeave) {
                    if (device < vr::k_unMaxTrackedDeviceCount) {
                        sound_pointer(sound_pointer_id(surface, vr::k_unTrackedDeviceIndexInvalid),
                                      vr::k_unTrackedDeviceIndexInvalid, false, now);
                        sound_pointer(token, device, false, now);
                    } else {
                        forget_sound_surface(surface, now);
                    }
                    // Without a trigger to watch (the head cursor), a release
                    // away from our overlays would never arrive: leaving the
                    // resizer ends the resize, keeping the size reached.
                    if (drag.active() && drag.source() == MoveSource::Resize &&
                        drag.device() == device && !drag.retain_on_leave()) {
                        stop_drag(true);
                    }
                    continue;
                }
                if (event.eventType == vr::VREvent_MouseEnter) {
                    if (device < vr::k_unMaxTrackedDeviceCount) {
                        sound_pointer(sound_pointer_id(surface, vr::k_unTrackedDeviceIndexInvalid),
                                      vr::k_unTrackedDeviceIndexInvalid, false, now);
                        sound_pointer(token, device, true, now);
                        update_key_sounds(now);
                    }
                } else if (event.eventType == vr::VREvent_MouseMove ||
                           event.eventType == vr::VREvent_MouseButtonDown ||
                           event.eventType == vr::VREvent_MouseButtonUp) {
                    if (device < vr::k_unMaxTrackedDeviceCount) {
                        sound_pointer(sound_pointer_id(surface, vr::k_unTrackedDeviceIndexInvalid),
                                      vr::k_unTrackedDeviceIndexInvalid, false, now);
                    }
                    sound_pointer(token, sound_device,
                                  resizers.contains_mouse(side, event.data.mouse.x, event.data.mouse.y),
                                  now);
                    update_key_sounds(now);
                } else if (event.eventType == vr::VREvent_OverlayHidden ||
                           event.eventType == vr::VREvent_Modal_Cancel) {
                    forget_sound_surface(surface, now);
                }
                const bool left_button = (event.eventType == vr::VREvent_MouseButtonDown ||
                                          event.eventType == vr::VREvent_MouseButtonUp) &&
                                         event.data.mouse.button == vr::VRMouseButton_Left;
                if (!left_button) {
                    continue;
                }
                const auto pointer = event.data.mouse.cursorIndex;
                if (event.eventType == vr::VREvent_MouseButtonDown) {
                    if (!recover_drag(device, pointer) && pointer_device(device)) {
                        start_resize(side, device, pointer);
                    }
                } else if (drag.owns_pointer(device, pointer)) {
                    stop_drag(true);
                }
            }
        }
        // Curve bar clicks, before the keyboard's like the resizers': a trigger
        // pressed on a bar holds a bend until it is released.
        for (std::size_t side = 0; side < 2; ++side) {
            while (bars.poll(side, event)) {
                track_own_controls(event, 2 + static_cast<unsigned>(side));
                detect_headset_suspend();
                if (headset_input.blocked() || !lifecycle.visible() || scene_input ||
                    !dashboard_visible || done || app.quitting() || app.forwarded()) {
                    continue;
                }
                const auto device = event.trackedDeviceIndex;
                if (event.eventType == vr::VREvent_MouseLeave) {
                    // As for a resizer: without a trigger to watch (the head
                    // cursor), leaving the bar ends the bend, keeping it.
                    if (drag.active() && drag.source() == MoveSource::Curve && !drag.by_grip() &&
                        drag.device() == device && !drag.retain_on_leave()) {
                        stop_drag(true);
                    }
                    continue;
                }
                if ((event.eventType != vr::VREvent_MouseButtonDown &&
                     event.eventType != vr::VREvent_MouseButtonUp) ||
                    event.data.mouse.button != vr::VRMouseButton_Left) {
                    continue;
                }
                const auto pointer = event.data.mouse.cursorIndex;
                if (event.eventType == vr::VREvent_MouseButtonDown) {
                    if (!recover_drag(device, pointer) && pointer_device(device)) {
                        start_bend(side, device, pointer, false);
                    }
                } else if (drag.owns_pointer(device, pointer)) {
                    stop_drag(true);
                }
            }
        }
        while (vr_overlay()->PollNextOverlayEvent(panel.handle(), &event, sizeof(event))) {
            detect_headset_suspend();
            // Recheck before every pointer event, not just once per batch. A
            // closing dashboard must not deliver queued clicks to a local app.
            if (!presentable()) {
                hide_panel();
            }
            if (event.eventType == vr::VREvent_OverlayClosed) {
                app.close_panel();
                dismiss_panel();
                if (app.quitting()) {
                    done = true;
                    break;
                }
            }
            // Laser events queued before the dashboard closed belong to the
            // old pointer; the passthrough pointer owns input until it reopens.
            // A forwarding shell owns every pointer; SteamVR's laser is off.
            if (headset_input.blocked() || !lifecycle.visible() || scene_input || !dashboard_present() ||
                app.forwarded()) {
                continue;
            }
            // OpenVR reports bottom-left coordinates; Cairo uses top-left.
            const double x = event.data.mouse.x, y = texture_height - event.data.mouse.y - popup_margin;
            const auto pointer = event.data.mouse.cursorIndex;
            const auto device = event.trackedDeviceIndex;
            const auto sound_device =
                device < vr::k_unMaxTrackedDeviceCount ? device : vr::k_unTrackedDeviceIndexInvalid;
            const auto sound_token = sound_pointer_id(sound_main, sound_device);
            const bool controller =
                device < vr::k_unMaxTrackedDeviceCount &&
                vr_system()->GetTrackedDeviceClass(device) == vr::TrackedDeviceClass_Controller;
            const bool tracked_pointer = pointer_device(device);
            if (tracked_pointer && (event.eventType == vr::VREvent_MouseMove ||
                                    event.eventType == vr::VREvent_MouseButtonDown ||
                                    event.eventType == vr::VREvent_MouseButtonUp)) {
                pointer_devices[pointer] = device;
                gap_watches.erase(device); // Back on the keyboard.
            }
            switch (event.eventType) {
            case vr::VREvent_MouseEnter:
                if (device < vr::k_unMaxTrackedDeviceCount) {
                    sound_pointer(sound_pointer_id(sound_main, vr::k_unTrackedDeviceIndexInvalid),
                                  vr::k_unTrackedDeviceIndexInvalid, false, now);
                    sound_pointer(sound_token, device, true, now);
                    update_key_sounds(now);
                }
                break;
            case vr::VREvent_MouseMove:
            case vr::VREvent_MouseButtonDown:
            case vr::VREvent_MouseButtonUp: {
                // The submitted mask already includes case, toolbar, Settings,
                // popup, flick preview and handle geometry. Reuse it instead
                // of building another full view for every mouse movement.
                const auto& areas = panel.mask_areas();
                const bool inside = std::any_of(areas.begin(), areas.end(),
                                                [&](const Rect& area) { return area.contains(x, y); });
                if (device < vr::k_unMaxTrackedDeviceCount) {
                    sound_pointer(sound_pointer_id(sound_main, vr::k_unTrackedDeviceIndexInvalid),
                                  vr::k_unTrackedDeviceIndexInvalid, false, now);
                }
                sound_pointer(sound_token, sound_device, inside, now);
                update_key_sounds(now);
                if (event.eventType == vr::VREvent_MouseMove) {
                    pointer_move(pointer, device, x, y, controller);
                } else if (event.data.mouse.button == vr::VRMouseButton_Left &&
                           event.eventType == vr::VREvent_MouseButtonDown) {
                    pointer_down(pointer, device, x, y, controller, tracked_pointer);
                } else if (event.data.mouse.button == vr::VRMouseButton_Left) {
                    pointer_up(pointer, device, x, y);
                    released_at[device] = now;
                }
                break;
            }
            case vr::VREvent_ScrollSmooth:
            case vr::VREvent_ScrollDiscrete:
                if (drag.active()) {
                    drag.scroll(event, now);
                } else if (event.eventType == vr::VREvent_ScrollDiscrete) {
                    const double dx = -event.data.scroll.xdelta, dy = -event.data.scroll.ydelta;
                    // Learn which way this stick scrolls, as App::scroll reads the step.
                    // And how fast SteamVR repeats steps, for passthrough to match.
                    if (const auto stick = sticks.read(device, now)) {
                        stick_direction.learn(stick->first, stick->second,
                                              std::abs(dx) > std::abs(dy) ? dx : dy);
                        const double tilt = std::max(std::abs(stick->first), std::abs(stick->second));
                        if (stick_rate.step(now, tilt)) {
                            std::cout << "Dashboard stick scrolls " << stick_rate.rate()
                                      << " steps a second at full tilt.\n"
                                      << std::flush;
                        }
                    }
                    app.scroll(event.data.scroll.cursorIndex, dx, dy);
                }
                break;
            case vr::VREvent_MouseLeave:
                if (device < vr::k_unMaxTrackedDeviceCount) {
                    sound_pointer(sound_pointer_id(sound_main, vr::k_unTrackedDeviceIndexInvalid),
                                  vr::k_unTrackedDeviceIndexInvalid, false, now);
                    sound_pointer(sound_token, device, false, now);
                } else {
                    forget_sound_surface(sound_main, now);
                }
                if (event.trackedDeviceIndex < hovered_devices.size()) {
                    hovered_devices[event.trackedDeviceIndex] = false;
                } else {
                    hovered_devices.fill(false);
                    on_own_controls.fill(0);
                }
                // Off the keys with the trigger at rest: only the hover ends,
                // also over the strips between key groups that Background
                // Disabled leaves open. Without typing state there is nothing
                // to keep, nor to watch.
                if (!drag.active() && app.holds_typing_state() &&
                    !std::any_of(pointer_devices.begin(), pointer_devices.end(), [&](const auto& item) {
                        return item.second == device && app.pointer_pressed(item.first);
                    })) {
                    // A pointer without a readable trigger leaves as before.
                    // A swipe released just before still has its trigger
                    // springing back (GapTrigger).
                    TriggerWatch watch;
                    watch.begin(device, now);
                    const auto released = released_at.find(device);
                    if (const auto trigger = GapTrigger::enter(
                            watch.angle(), released != released_at.end() &&
                                               now - released->second < GapTrigger::release_grace)) {
                        for (const auto& [pointer, owner] : pointer_devices) {
                            if (owner == device) {
                                app.move(pointer, off_panel.first, off_panel.second);
                            }
                        }
                        gap_watches.insert_or_assign(device, GapWatch{watch, *trigger});
                        break;
                    }
                }
                // Focus events do not contain cursorIndex. The runtime adapter
                // resolves the device through actual pointer events only.
                lifecycle.pointer_left(device, drag.active() || keeps_held_key(device, now, false));
                break;
            case vr::VREvent_OverlayHidden:
            case vr::VREvent_Modal_Cancel:
                reset_sound_activity();
                hovered_devices.fill(false);
                on_own_controls.fill(0);
                lifecycle.focus_lost();
                break;
            default:
                break;
            }
            dismiss_panel();
        }
        // A laser resting off the keys: pulling its trigger, or the other
        // hand taking the laser, is leaving the keyboard, as FocusLeave was.
        if (!gap_watches.empty()) {
            const bool away =
                !lifecycle.visible() || scene_input || !dashboard_visible || app.forwarded();
            std::optional<vr::TrackedDeviceIndex_t> pointing;
            if (!away && now - gap_pointer_checked >= .25) {
                pointing = vr_overlay()->GetPrimaryDashboardDevice();
                gap_pointer_checked = now;
            }
            for (auto it = gap_watches.begin(); it != gap_watches.end();) {
                auto& [watch, trigger] = it->second;
                // Its own trigger moving may click the app; the other hand
                // taking the laser or nothing left to keep is a plain leave.
                const bool pulled = !trigger.rests(watch.angle());
                if (away || (pointing && *pointing != it->first) || !app.holds_typing_state() ||
                    pulled) {
                    if (!away) {
                        lifecycle.pointer_left(it->first, false, pulled);
                    }
                    it = gap_watches.erase(it);
                } else {
                    ++it;
                }
            }
        }
        if (!headset_input.blocked() && scene_input && lifecycle.visible() && !done && !app.quitting()) {
            const auto view = app.input_view();
            // The same areas as the intersection mask, built from the full view
            // (the input view has no emoji grid): transparent margins never take
            // the ray.
            auto accepts = [&](double x, double y) {
                const auto& areas = panel.mask_areas();
                return std::any_of(areas.begin(), areas.end(),
                                   [&](const Rect& r) { return r.contains(x, y); });
            };
            // The bar scan above may have read the poses already this frame.
            auto samples = scene_pointer.poll(
                displayed, static_cast<double>(texture_height) / panel_width, laser_rays.poses());
            detect_headset_suspend();
            if (headset_input.blocked()) {
                samples = {};
            }
            for (const auto& sample : samples) {
                if (sample.ray && !sample.lost) {
                    laser_rays.share(sample.device, *sample.ray);
                }
            }
            // A shown resizer, in front of the keyboard, takes the ray first, as
            // its overlay does SteamVR's laser in the dashboard. Its bend can
            // lie inside the case's sharp corner, outside the rounded case.
            std::array<std::optional<std::pair<std::size_t, Vector3>>, 2> on_resizer{};
            for (std::size_t hand = 0; hand < samples.size(); ++hand) {
                for (std::size_t side = 0; samples[hand].ray && side < 2 && !on_resizer[hand]; ++side) {
                    if (!resizers.shown(side)) {
                        continue;
                    }
                    if (const auto point =
                            resizer_hit(corner_frame(view, displayed, side), {}, corner_of(side),
                                        resizer_shape(view, displayed.width()), *samples[hand].ray)) {
                        on_resizer[hand] = std::pair{side, *point};
                    }
                }
            }
            // A shown curve bar the ray is on, beside the case: its face's
            // frame at the ray's point, for the dot.
            std::array<std::optional<std::pair<std::size_t, Transform>>, 2> on_scene_bar{};
            for (std::size_t hand = 0; hand < samples.size(); ++hand) {
                if (samples[hand].ray && !on_resizer[hand]) {
                    on_scene_bar[hand] = bars.ray_on(view, displayed, *samples[hand].ray);
                }
            }
            // Where each ray meets the panel's accepted areas, if it does.
            std::array<std::optional<std::pair<double, double>>, 2> inside{};
            for (std::size_t hand = 0; hand < samples.size(); ++hand) {
                if (const auto& hit = samples[hand].hit; hit && !on_resizer[hand]) {
                    const double x = hit->u * panel_width;
                    const double y = hit->v * texture_height - popup_margin;
                    if (accepts(x, y)) {
                        inside[hand] = std::pair{x, y};
                    }
                }
            }
            for (std::size_t hand = 0; hand < samples.size(); ++hand) {
                sound_pointer(
                    sound_pointer_id(sound_scene, hand), samples[hand].device,
                    !samples[hand].lost && samples[hand].ray && (inside[hand] || on_resizer[hand]), now);
            }
            update_key_sounds(now);
            // A ray off the keyboard that meets a floating window's overlay
            // brings SteamVR's laser to click it (WindowLaser). A ray on a
            // corner resizer or a curve bar is on the keyboard's own controls:
            // its trigger must not also click the window behind them.
            bool on_window = false;
            for (std::size_t hand = 0; !app.pc_desktop() && hand < samples.size() && !on_window;
                 ++hand) {
                const auto& sample = samples[hand];
                if (sample.ray && !sample.lost && !inside[hand] && !on_resizer[hand] &&
                    !on_scene_bar[hand]) {
                    hidden_focus.overlays.discover(now);
                    const auto visible = hidden_focus.overlays.visible();
                    if (!visible.empty()) {
                        on_window = hidden_focus.overlays.pointed(*sample.ray, visible).has_value();
                        // SteamVR shows a pinned window's controls (Return to
                        // dashboard and others) just below it while its laser
                        // is on the window; they are SteamVR's own, with no
                        // overlay to find. A ray up to 40 cm below a window
                        // keeps the laser, or the controls would vanish on the
                        // way to them.
                        for (int step = 1; step <= 8 && window_laser.on() && !on_window; ++step) {
                            auto raised = *sample.ray;
                            raised.origin[1] += step * .05;
                            on_window = hidden_focus.overlays.pointed(raised, visible).has_value();
                        }
                    }
                }
            }
            window_pointing = window_laser.pointing(on_window, now);
            // A trigger pulled outside the panel may click another field or cursor
            // position in the app, even with a hand that never pointed at the
            // keyboard. Treat it as the laser leaving, before any key from this
            // batch, so swipe suggestions can no longer replace text there.
            for (std::size_t hand = 0; hand < samples.size(); ++hand) {
                if (!samples[hand].lost && samples[hand].pressed && !inside[hand]) {
                    app.cancel_pointer(ScenePointer::pointer(hand), true);
                }
            }
            NativePointerInputPolicy::for_each_scene_hand(app, samples.size(), [&](std::size_t hand) {
                const auto& sample = samples[hand];
                const auto pointer = ScenePointer::pointer(hand);
                if (sample.lost) {
                    // No release was seen: cancel rather than type.
                    cursors.hide(hand);
                    scene_inside[hand] = false;
                    scene_gap[hand].reset();
                    if (drag.owns_pointer(sample.device, pointer)) {
                        stop_drag();
                    }
                    app.cancel_pointer(pointer);
                    feedback.cancel_pointer(pointer);
                    pointer_devices.erase(pointer);
                    return;
                }
                const auto& at = inside[hand];
                if (at) {
                    scene_last[hand] = *at;
                }
                if (at || drag.owns_pointer(sample.device, pointer)) {
                    pointer_devices[pointer] = sample.device;
                }
                if (at) {
                    const double width = displayed.width();
                    const double height = width * texture_height / panel_width;
                    cursors.show(hand, curve_frame(displayed.transform(), width, displayed.curvature(),
                                                   (sample.hit->u - .5) * width,
                                                   (.5 - sample.hit->v) * height));
                    scene_inside[hand] = true;
                    scene_gap[hand].reset();
                    pointer_move(pointer, sample.device, at->first, at->second, true);
                    if (sample.pressed) {
                        pointer_down(pointer, sample.device, at->first, at->second, true, true);
                    }
                } else {
                    // The ray may rest on a shown corner resizer, found above.
                    if (const auto& resizer = on_resizer[hand]) {
                        cursors.show(hand, frame_at(corner_frame(view, displayed, resizer->first),
                                                    resizer->second));
                        if (sample.pressed) {
                            start_resize(resizer->first, sample.device, pointer);
                        }
                    } else if (const auto& bar = on_scene_bar[hand]) {
                        // On a curve bar the trigger or the grip bends.
                        cursors.show(hand, bar->second);
                        if (sample.pressed) {
                            start_bend(bar->first, sample.device, pointer, false);
                        }
                    } else {
                        cursors.hide(hand);
                    }
                    // Off the keys only the hover ends, while the trigger rests:
                    // the app behind may click well before `pressed`.
                    if (scene_inside[hand] && !scene_gap[hand]) {
                        scene_gap[hand] = GapTrigger::enter(
                            sample.trigger, now - scene_released[hand] < GapTrigger::release_grace);
                    }
                    const bool rests = scene_gap[hand] && scene_gap[hand]->rests(sample.trigger);
                    // A watched trigger that moved: a pull that may click the
                    // app. One that can't be read leaves as before.
                    const bool pulled = scene_gap[hand] && !rests;
                    if (!rests) {
                        scene_gap[hand].reset();
                    }
                    if (rests) {
                        // Not over the keyboard for the grip, as after FocusLeave.
                        if (sample.device < hovered_devices.size()) {
                            hovered_devices[sample.device] = false;
                        }
                        app.move(pointer, off_panel.first, off_panel.second);
                    } else if (std::exchange(scene_inside[hand], false)) {
                        // Leaving the panel ends this hand's presses, as SteamVR's FocusLeave does.
                        if (sample.device < hovered_devices.size()) {
                            hovered_devices[sample.device] = false;
                        }
                        lifecycle.pointer_left(sample.device,
                                               drag.active() || keeps_held_key(sample.device, now, true),
                                               pulled);
                    }
                }
                if (sample.released) {
                    pointer_up(pointer, sample.device, scene_last[hand].first, scene_last[hand].second);
                    scene_released[hand] = now;
                }
            });
            // While one hand rests off the keys, the other hand's trigger off
            // them may click the app well before `pressed`: when it moves, the
            // resting hand leaves the keyboard too.
            NativePointerInputPolicy::for_each_scene_hand(app, samples.size(), [&](std::size_t hand) {
                const std::size_t other = 1 - hand;
                if (!scene_gap[other] || scene_gap[hand] || inside[hand] || samples[hand].lost) {
                    scene_idle[hand].reset();
                    return;
                }
                if (!scene_idle[hand]) {
                    scene_idle[hand] = GapTrigger::enter(samples[hand].trigger, false);
                }
                if (scene_idle[hand] && scene_idle[hand]->rests(samples[hand].trigger)) {
                    return;
                }
                scene_idle[hand].reset();
                scene_gap[other].reset();
                scene_inside[other] = false;
                // This hand's trigger moved off the keys: it may click the app.
                lifecycle.pointer_left(samples[other].device, drag.active(), true);
            });
            // The stick scrolls the emoji grid, the dictation editor, the
            // shortcut bar, its menu or the shortcut editor under its hand's
            // ray: outside the dashboard SteamVR sends no scroll events. It
            // scrolls at the rate measured from the dashboard's steps.
            const double stick_seconds = std::clamp(now - std::exchange(stick_scrolled, now), 0.0, .1);
            for (std::size_t hand = 0; app.stick_scrolls() && !drag.active() && hand < samples.size();
                 ++hand) {
                // Read the stick only while its ray is over something that scrolls.
                const auto stick =
                    inside[hand] && !samples[hand].lost && app.scroll_room(ScenePointer::pointer(hand))
                        ? scene_pointer.stick(hand)
                        : std::nullopt;
                if (!stick) {
                    continue;
                }
                // As fast as SteamVR's own steps in the dashboard, continuously.
                const double x = stick_rate.steps_per_second(stick->first);
                const double y = stick_rate.steps_per_second(stick->second);
                if (x != 0 || y != 0) {
                    app.scroll(ScenePointer::pointer(hand), x * stick_seconds, -y * stick_seconds);
                }
            }
            dismiss_panel();
            // Only the passthrough pointer can turn it off with the dashboard closed.
            if (!app.passthrough() && lifecycle.transferred()) {
                lifecycle.cancel_transfer();
            }
            if (!app.passthrough() && PassthroughRequests::ends_request(replace, native)) {
                app.close_panel();
                dismiss_panel();
            }
        }
        if (headset_input.blocked() || !(scene_input && lifecycle.visible()) || done || app.quitting()) {
            // Pointing at a window counts in passthrough only; the dashboard has
            // its own laser. A stream sink's hold stays (R370).
            window_laser.forget_pointing();
            window_pointing = false;
        }
        {
            const bool ending = done || app.quitting();
            const bool held = stream_sink && !ending;
            window_laser.show(!ending &&
                              StreamLaser::window_laser(stream_sink, window_pointing, scene_input,
                                                        lifecycle.visible(), headset_input.blocked()));
            if (held != laser_held) {
                laser_held = held;
                std::cout << (!held ? "SteamVR's laser mode no longer held for a stream.\n"
                              : window_laser.available()
                                  ? "SteamVR's laser mode held for the stream.\n"
                                  : "SteamVR's laser mode can't be held for the stream: "
                                    "no window laser.\n")
                          << std::flush;
            }
            // Whether the panel has SteamVR's laser during the sink, written
            // once each way, after its input method was applied.
            if (stream_sink && sink_input_logged != native_mouse) {
                sink_input_logged = native_mouse;
                std::cout << (native_mouse
                                  ? "Panel takes SteamVR's laser while typing into a stream.\n"
                                  : "Panel doesn't take SteamVR's laser yet: hidden, headset off "
                                    "or input not applied.\n")
                          << std::flush;
            }
        }
        if (done || app.quitting()) {
            break;
        }
        if (auto_leveling != app.auto_leveling()) {
            // Adopt the visible pose before disabling assistance so a partial
            // correction never jumps back to the original roll. Enabling starts
            // a fresh ease from that same pose, including changes via Reload.
            if (displayed.ready()) {
                placement.restore(displayed.transform(), displayed.width());
            }
            horizon.reset();
            auto_leveling = app.auto_leveling();
            transform_dirty = true;
        }
        // A tracked head cursor or controller may hold a key for minutes. Lost
        // tracking releases only the keys belonging to that pointer device.
        std::set<vr::TrackedDeviceIndex_t> lost_devices;
        for (const auto& [pointer, device] : pointer_devices) {
            if (app.pointer_pressed(pointer) && !read_pointer_pose(device)) {
                lost_devices.insert(device);
            }
        }
        for (const auto device : lost_devices) {
            forget_sound_device(device, now);
            lifecycle.device_lost(device, std::nullopt);
        }
        if (drag.active() && !app.allows_movement(*drag.source())) {
            stop_drag();
        }
        if (drag.active() && drag.trigger_released(now)) {
            stop_drag(true, "trigger model");
        }
        for (const auto pointer :
             key_holds.expired(now, [&](unsigned held) { return app.holds_repeat(held); })) {
            app.cancel_pointer(pointer);
            feedback.cancel_pointer(pointer);
            pointer_devices.erase(pointer);
        }
        if (drag.by_grip()) {
            const bool held = std::any_of(grips.begin(), grips.end(), [&](const auto& grip) {
                return grip.active && grip.held && grip.device == drag.device();
            });
            if (!held) {
                stop_drag(true);
            }
        } else if (!headset_input.blocked() && !drag.active() && lifecycle.visible() &&
                   placement.ready() && displayed.ready() && on_any_bar) {
            // A grip on a curve bar bends the keyboard, one bar at a time.
            const auto hands = laser_rays.hands();
            for (std::size_t hand = 0; hand < hands.size(); ++hand) {
                const bool pressed = std::any_of(grips.begin(), grips.end(), [&](const auto& grip) {
                    return grip.active && grip.pressed && grip.device == hands[hand];
                });
                if (on_bar[hand] && pressed && start_bend(*on_bar[hand], hands[hand], 0, true)) {
                    break;
                }
            }
        }
        if (!drag.active() && !headset_input.blocked() && lifecycle.visible() && placement.ready() &&
            app.allows_movement(MoveSource::Grip)) {
            const auto hands = laser_rays.hands();
            for (const auto& grip : grips) {
                // A hand on a curve bar never moves the keyboard instead.
                const bool on_a_bar =
                    (grip.device == hands[0] && on_bar[0]) || (grip.device == hands[1] && on_bar[1]);
                if (grip.active && grip.pressed && !on_a_bar && grip.device < hovered_devices.size() &&
                    hovered_devices[grip.device] && drag.start(grip, displayed, now, MoveSource::Grip)) {
                    // Capture the visible pose, not the uncorrected pose behind
                    // horizon assistance, so regrabbing never snaps the keyboard.
                    placement.restore(displayed.transform(), displayed.width());
                    horizon.reset();
                    feedback.cancel();
                    app.set_dragging(true);
                    break;
                }
            }
        }
        // A stationary native hover may lose tracking without FocusLeave.
        // Query poses once at 4 Hz only while sounds have tracked hover owners;
        // scene pointers already supplied their current poses above.
        if (!headset_input.blocked() && lifecycle.visible() && worn && sound_activity.has_pointers() &&
            !scene_input && !app.forwarded() && app.haptic_sounds() && !sound_devices.empty() &&
            now >= next_sound_tracking_check) {
            next_sound_tracking_check = now + .25;
            vr::TrackedDevicePose_t poses[vr::k_unMaxTrackedDeviceCount]{};
            vr_system()->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseStanding, 0, poses,
                                                         vr::k_unMaxTrackedDeviceCount);
            for (auto it = sound_devices.begin(); it != sound_devices.end();) {
                const auto device = it->second;
                if (device < vr::k_unMaxTrackedDeviceCount &&
                    (!poses[device].bPoseIsValid || !poses[device].bDeviceIsConnected)) {
                    sound_activity.pointer(it->first, false, now);
                    it = sound_devices.erase(it);
                } else {
                    ++it;
                }
            }
        }
        const bool sounds_awake = update_key_sounds(now);
        // With both, a preview plays like a key: press, then release a beat later.
        if (auto preview = app.take_sound_preview(); preview && sounds_awake) {
            if (preview->press) {
                key_sounds.play(KeyFeedback::Press, preview->effect, preview->volume);
            }
            if (preview->release && !preview->press) {
                key_sounds.play(KeyFeedback::Release, preview->effect, preview->volume);
            } else if (preview->release) {
                delayed_release = std::move(preview);
                delayed_release_at = now + .14;
            }
        }
        if (delayed_release && now >= delayed_release_at) {
            key_sounds.play(KeyFeedback::Release, delayed_release->effect, delayed_release->volume);
            delayed_release.reset();
        }
        for (const auto& [device, kind] : feedback.take(now)) {
            if (app.vibration() && !drag.active() && lifecycle.visible()) {
                RuntimeWait runtime_wait;
                haptics.send(device, kind);
            }
        }
        // A modifier that just locked, felt in the hand that held it or, for a
        // double tap, the hand that let go of it a moment ago.
        for (const auto pointer : app.take_new_locks()) {
            auto device = feedback.device(pointer);
            if (const auto owner = pointer_devices.find(pointer);
                !device && owner != pointer_devices.end()) {
                device = owner->second;
            }
            if (device && app.vibration() && !drag.active() && lifecycle.visible()) {
                RuntimeWait runtime_wait;
                haptics.play(*device, lock_pulses());
            }
        }
        // Felt in the hand that last pressed, which started listening.
        if (const bool listening = app.listening(); listening != was_listening) {
            was_listening = listening;
            if (last_pressed && !headset_input.blocked()) {
                RuntimeWait runtime_wait;
                haptics.play(*last_pressed, listening_pulses(listening));
            }
        }
        if (app.take_recenter()) {
            replacement.retry_now(now);
            stop_drag();
            saved.reset();
            recenter_pending = true;
            pending_panel.reset();
            lifecycle.request_recenter();
        }
        if (drag.active()) {
            bool followed = false;
            if (drag.source() == MoveSource::Resize) {
                followed = drag.resize(placement, now, laser_rays.read(drag.device()));
            } else if (drag.source() == MoveSource::Curve) {
                followed = drag.bend(placement, now, laser_rays.pose(drag.device()),
                                     laser_rays.read(drag.device()));
            } else {
                double stick_y = 0;
                if (drag.source() == MoveSource::Laser) {
                    stick_y = grip_input.laser_sample(drag.device()).stick_y;
                } else {
                    for (const auto& input : grips) {
                        if (input.active && input.held && input.device == drag.device()) {
                            stick_y = input.stick_y;
                        }
                    }
                }
                followed = drag.update(placement, now, stick_y);
            }
            if (followed) {
                transform_dirty = true;
            } else {
                stop_drag();
            }
        }
        if (!dashboard_visible) {
            level_dashboard.reset();
            if (lifecycle.visible()) {
                room_until_moved = true;
            }
        }
        // place_panel eases to a new leveling reference; it must run even when
        // nothing moved.
        if (level_reference().first != leveled_to) {
            transform_dirty = true;
        }
        const bool panel_requested = lifecycle.panel_requested();
        if (lifecycle.should_sample_tracking(panel_presentable, now)) {
            Transform head{};
            const bool was_waiting = lifecycle.waiting_for_tracking();
            const bool valid_head = panel.read_head(head);
            lifecycle.tracking_sampled(valid_head, now);
            if (!valid_head) {
                if (recenter_pending && !was_waiting) {
                    std::cout << "Waiting for valid headset pose before recentering.\n" << std::flush;
                }
                // Lifecycle hides input; retain placement through brief tracking loss.
            } else if (panel_requested) {
                // A hidden recovery probe only restores readiness. Placement and
                // presentation still require a fresh summon or manual launch.
                if (recenter_pending && !app.pc_desktop()) {
                    // The PC mount also defines the shared bar across both tabs.
                    dashboard_anchor = {};
                }
                // Dashboard tracking is local, independent of pairing.
                // Only a shell-hosted panel gets its pose from elsewhere.
                // Ignore inactive Desktop overlays lingering behind the Steam tab.
                std::optional<Transform> dashboard;
                if (!hosted && dashboard_visible) {
                    auto bar = panel.read_dashboard("valve.steam.gamepadui.bar", false);
                    if (app.pc_desktop()) {
                        const auto desk =
                            desktop.selected && page != pc::DashboardPage::Steam
                                ? panel.read_dashboard(pc::desktop_key, true, desktop_window)
                                : std::nullopt;
                        const auto steam = page == pc::DashboardPage::Steam
                                               ? panel.read_dashboard("valve.steam.gamepadui.main", true)
                                               : std::nullopt;
                        dashboard = dashboard_anchor.update_pc(desk, steam, bar);
                    } else {
                        dashboard = dashboard_anchor.update(
                            panel.read_dashboard("valve.steam.gamepadui.main", true), bar);
                    }
                }
                level_dashboard = dashboard;
                if (saved) {
                    const auto universe = panel.universe();
                    if (saved->universe && universe && saved->universe != universe) {
                        recenter_pending = true;
                        std::cout << "Tracking space changed; recentering keyboard.\n";
                    } else {
                        placement.restore(saved->transform, saved->width);
                        room_facing = face_viewer(head, saved->transform);
                        placement_universe = universe;
                        previous_dashboard = saved->dashboard;
                        transform_dirty = true;
                        std::cout << "Restored saved keyboard placement.\n" << std::flush;
                    }
                    saved.reset();
                }
                // On Steam Frame the main screen can appear a frame before the bar.
                const bool mount_ready = dashboard && (app.pc_desktop() || dashboard_anchor.bar() ||
                                                       !pending_panel || !pending_panel->bar_offset);
                if (pending_panel && !drag.active() && (!waiting_for_dashboard || mount_ready)) {
                    const auto& incoming = *pending_panel;
                    placement.set_width(incoming.width);
                    placement.set_curvature(incoming.curvature);
                    const auto sample = incoming_head.value_or(head);
                    if (auto pose =
                            panel_handoff.restore(incoming, dashboard, dashboard_anchor.bar(), sample)) {
                        placement.restore(*pose, incoming.width);
                        recenter_pending = false;
                        previous_dashboard = dashboard;
                        have_scene_placement = true;
                        room_facing = face_viewer(head, placement.transform());
                        room_until_moved = false;
                        placement_universe = panel.universe();
                        horizon.reset();
                    }
                    // The first scene frame may have no dashboard. Fall
                    // back to a fresh local recenter, never an old room pose.
                    if (incoming.dashboard && !dashboard && !have_scene_placement) {
                        recenter_pending = true;
                    }
                    transform_dirty = true;
                    // Show the viewer fallback once in passthrough. Reattach
                    // to the bar as soon as the destination dashboard appears.
                    waiting_for_dashboard =
                        incoming.offset && (incoming.dashboard || incoming.bar_offset) && !mount_ready;
                    if (!waiting_for_dashboard) {
                        pending_panel.reset();
                    }
                }
                if (recenter_pending) {
                    have_scene_placement = true;
                    horizon.reset();
                    placement.recenter(head, dashboard ? &*dashboard : nullptr,
                                       static_cast<double>(panel_height) / panel_width);
                    room_facing = face_viewer(head, placement.transform());
                    room_until_moved = false;
                    previous_dashboard = dashboard;
                    placement_universe = panel.universe();
                    recenter_pending = false;
                    transform_dirty = true;
                    std::cout << (dashboard ? "Keyboard recentered below current dashboard.\n"
                                            : "Keyboard recentered below current headset heading.\n")
                              << std::flush;
                }
                if (dashboard) {
                    if (previous_dashboard && *previous_dashboard != *dashboard && placement.ready() &&
                        !drag.active()) {
                        placement.set_transform(
                            move_with_dashboard(placement.transform(), *previous_dashboard, *dashboard));
                        // The room reference turns with it; otherwise a keyboard
                        // carried to a new heading would level toward the old one.
                        if (room_facing) {
                            room_facing = turn_with_dashboard(*room_facing, *previous_dashboard,
                                                              *dashboard, placement.transform());
                        }
                        transform_dirty = true;
                    }
                    // While grabbed the hand owns placement; keep the anchor
                    // current so release preserves the new custom offset.
                    previous_dashboard = dashboard;
                }
                if (transform_dirty) {
                    place_panel(now);
                }
                // Read actual compositor visibility rather than trusting our cached flag.
                // Another UI can hide an overlay without destroying its owner process.
                const bool compositor_visible = vr_overlay()->IsOverlayVisible(panel.handle());
                lifecycle.present(placement.ready(), presentable(), compositor_visible, now);
                detect_headset_suspend();
                update_native_input(true);
            }
        }
        if (anchor && shell_shown) {
            // An anchored panel follows its overlay each frame, without repainting.
            vr::VROverlayHandle_t handle{};
            vr::HmdVector2_t scale{};
            vr::HmdMatrix34_t world{};
            const bool found =
                vr_overlay()->FindOverlay(anchor->first.c_str(), &handle) == vr::VROverlayError_None &&
                vr_overlay()->IsOverlayVisible(handle) &&
                vr_overlay()->GetOverlayMouseScale(handle, &scale) == vr::VROverlayError_None &&
                vr_overlay()->GetTransformForOverlayCoordinates(handle, vr::TrackingUniverseStanding,
                                                                {{scale.v[0] / 2, scale.v[1] / 2}},
                                                                &world) == vr::VROverlayError_None;
            if (!found) {
                std::cout << "The anchor overlay is gone; hiding the keyboard.\n" << std::flush;
                shell_hide("anchor_lost");
            } else {
                Transform parent{};
                for (std::size_t row = 0; row < 3; ++row) {
                    for (std::size_t col = 0; col < 4; ++col) {
                        parent[row][col] = world.m[row][col];
                    }
                }
                const auto pose = compose(parent, anchor->second);
                if (!placement.ready() || pose != placement.transform()) {
                    placement.set_transform(pose);
                    transform_dirty = true;
                }
            }
        }
        // Curved keyboard switched, or SteamVR refused the bend: place it again.
        if (displayed.ready() && shown_curvature() != displayed.curvature()) {
            transform_dirty = true;
        }
        if (lifecycle.visible() && placement.ready() && (transform_dirty || horizon.animating())) {
            place_panel(now);
        }
        // The resizers' and curve bars' views, built at most once a frame:
        // case geometry, and the full view, with its controls and popup, only
        // when a resizer or bar is wanted or shown.
        std::optional<PanelView> case_geometry, full_view;
        const auto case_view = [&]() -> const PanelView& {
            if (!case_geometry) {
                case_geometry = app.geometry();
            }
            return *case_geometry;
        };
        const auto input_view = [&]() -> const PanelView& {
            if (!full_view) {
                full_view = app.input_view();
            }
            return *full_view;
        };
        // Corner resizers fade in wherever any laser comes near: either hand's,
        // and the head cursor while it is the dashboard's pointer. Pinning hides them.
        if (headset_input.blocked() || !lifecycle.visible() || !displayed.ready()) {
            resizers.hide();
        } else {
            const auto& view = case_view();
            const auto shape = resizer_shape(view, displayed.width());
            const std::array<Transform, 2> corner{corner_frame(view, displayed, 0),
                                                  corner_frame(view, displayed, 1)};
            // Nearest laser to each bracket; none counts as infinitely far.
            std::array<double, 2> distance{INFINITY, INFINITY};
            std::array<double, 2> target{};
            const bool resizing = drag.active() && drag.source() == MoveSource::Resize;
            if (resizing) {
                target[resize_side] = 1;
            } else if (!drag.active() && app.allows_movement(MoveSource::Resize)) {
                const auto hands = laser_rays.hands();
                // The dashboard pointer changes only on a deliberate switch; 4 Hz suffices.
                if (!scene_input && now - dashboard_pointer_checked >= .25) {
                    dashboard_pointer = vr_overlay()->GetPrimaryDashboardDevice();
                    dashboard_pointer_checked = now;
                }
                const std::array<vr::TrackedDeviceIndex_t, 3> lasers{
                    hands[0], hands[1],
                    !scene_input && dashboard_pointer == vr::k_unTrackedDeviceIndex_Hmd
                        ? dashboard_pointer
                        : vr::k_unTrackedDeviceIndexInvalid};
                for (const auto device : lasers) {
                    const auto ray = laser_rays.read(device);
                    for (std::size_t side = 0; ray && side < 2; ++side) {
                        const auto bend = resizer_target(corner[side], {}, corner_of(side), shape);
                        distance[side] = std::min(distance[side], ray_distance(*ray, bend));
                    }
                }
            }
            for (std::size_t side = 0; side < 2; ++side) {
                if (resizer_reach[side].update(distance[side])) {
                    target[side] = 1;
                }
            }
            for (std::size_t side = 0; side < 2; ++side) {
                if ((target[side] > 0 || resizers.visible(side)) &&
                    resizer_covers_popup(input_view(), displayed.width(), side, shape)) {
                    resizers.hide(side);
                    continue;
                }
                resizers.update(side, resizer_transform(corner[side], {}), shape, target[side], now,
                                resizing && side == resize_side);
            }
        }
        // Curve bars (Curved keyboard) fade in as a hand's laser comes near,
        // light up while it is on one, and turn white while its grip bends
        // the keyboard; the other bar fades out meanwhile, and so do both
        // while the keyboard moves or resizes. Pinning or the switch hides them.
        // Over an open dropdown or flick preview a bar hides at once, as a
        // resizer does: a fading bar would still take the trigger.
        const bool bending = drag.active() && drag.source() == MoveSource::Curve;
        bars.update(!headset_input.blocked() && lifecycle.visible() && displayed.ready() &&
                        panel.curves() && (bending || app.allows_movement(MoveSource::Curve)),
                    bending, drag.active(), case_view, displayed, input_view, now);
        for (std::size_t side = 0; side < 2; ++side) {
            if (!resizers.visible(side)) {
                forget_sound_surface(side == 0 ? sound_resize_left : sound_resize_right, now);
            }
        }
        // Repeat and text commits share the same gate as pointer presses.
        if (!presentable()) {
            hide_panel();
        }
        detect_headset_suspend();
        const bool repaint = app.tick(now);
        // Ask for SteamVR's ticking scroll steps only while some laser is over
        // something its stick would actually scroll: not at an end it leans toward.
        // The stick matters only at an end: elsewhere both directions move.
        bool scroll_steps = false;
        for (const auto& [pointer, device] : pointer_devices) {
            const auto room = app.scroll_room(pointer);
            int leaning = 0;
            if (room && room->back != room->forward) {
                if (const auto stick = sticks.read(device, now)) {
                    leaning =
                        stick_direction.predict(stick->first, stick->second, stick_leaning[pointer]);
                }
            }
            stick_leaning[pointer] = leaning;
            scroll_steps |= room && wants_scroll_steps(*room, leaning);
        }
        std::erase_if(stick_leaning,
                      [&](const auto& item) { return !pointer_devices.contains(item.first); });
        panel.accept_scroll(scroll_steps || (dashboard_visible && drag.wants_scroll()));
        // A state change that redraws no pixel, like a sub-pixel glide step or
        // an image drawn off-screen, uploads nothing: each upload of the whole
        // texture costs milliseconds.
        // Background Disabled: the whole case starting or stopping to take the
        // laser masks again this frame, painted or not (R386).
        const bool remask = app.take_mask_change();
        if (lifecycle.visible() && repaint && app.paint(now)) {
            panel.submit(app.renderer, app.view());
        } else if (remask && lifecycle.visible()) {
            panel.mask(app.view());
        }
        // A move keeps the whole case under the laser while it lasts (R380).
        if (panel.held() != drag.active()) {
            panel.set_held(drag.active(), app.view());
        }
        bool fallback = app.take_native_fallback();
        if (replacement_stalled.exchange(false)) {
            fallback = true;
        }
        if (fallback) {
            // Steam's own keyboard takes over at once; ours must not linger over it.
            cut_exit = true;
            lifecycle.fallback();
            cut_exit = false;
            if (motion.leaving()) {
                end_exit();
            }
            if (hosted) {
                // The stall watchdog hid the panel; the shell shows it again.
                hide_reason = "stalled";
                shell_shown = false;
                lifecycle.set_shell_visible(false);
            }
        }
        if (motion.gone(now)) {
            end_exit();
        } else if (motion.animating(now) || motion.take_settled(now)) {
            // Settling writes the entrance's end even when no frame fell inside it.
            vr_overlay()->SetOverlayAlpha(panel.handle(), static_cast<float>(motion.alpha(now)));
            if (displayed.ready()) {
                panel.place(displayed, motion.offset(now));
            }
        }
        if (shell && hosted_handover_fd < 0) {
            if (lifecycle.visible() != was_visible) {
                was_visible = lifecycle.visible();
                auto fields = json_ptr(json_object_new_object());
                json_object_object_add(fields.get(), "visible", json_object_new_boolean(was_visible));
                json_object_object_add(fields.get(), "view",
                                       json_object_new_string(app.view_name().c_str()));
                // Hidden while the shell still wants it shown: tracking was lost.
                const char* reason = was_visible   ? "shell"
                                     : shell_shown ? "tracking"
                                                   : hide_reason.c_str();
                json_object_object_add(fields.get(), "reason", json_object_new_string(reason));
                shell->event("visibility", std::move(fields));
            }
            // Committed output for the sink, in order; never dropped.
            if (auto* router = app.options().shell_router) {
                for (const auto& sunk : router->take_events()) {
                    auto fields = json_ptr(json_object_new_object());
                    json_object_object_add(fields.get(), "seq",
                                           json_object_new_int64(static_cast<int64_t>(sunk.seq)));
                    json_object_object_add(fields.get(), "context",
                                           json_object_new_string(sunk.context.c_str()));
                    if (sunk.kind == ShellRouter::Event::Kind::Commit) {
                        json_object_object_add(fields.get(), "text",
                                               json_object_new_string(sunk.text.c_str()));
                        shell->event("commit", std::move(fields));
                    } else {
                        json_object_object_add(fields.get(), "key",
                                               json_object_new_string(sunk.key.c_str()));
                        auto* modifiers = json_object_new_array();
                        for (const auto& modifier : sunk.modifiers) {
                            json_object_array_add(modifiers, json_object_new_string(modifier.c_str()));
                        }
                        json_object_object_add(fields.get(), "modifiers", modifiers);
                        if (sunk.repeat) {
                            json_object_object_add(fields.get(), "repeat",
                                                   json_object_new_boolean(true));
                        }
                        shell->event("key", std::move(fields));
                    }
                }
            }
            for (auto& event : app.take_host_events()) {
                if (event.telemetry) {
                    shell->telemetry(event.name, std::move(event.fields));
                } else {
                    shell->event(event.name, std::move(event.fields));
                }
            }
            // Movement and size, at most ten times a second.
            if (displayed.ready() && now - geometry_at >= .1 &&
                (!reported_geometry ||
                 *reported_geometry != std::tuple{displayed.transform(), displayed.width()})) {
                reported_geometry = std::tuple{displayed.transform(), displayed.width()};
                geometry_at = now;
                const auto view = app.geometry();
                auto fields = json_ptr(json_object_new_object());
                json_object_object_add(fields.get(), "width", json_object_new_double(displayed.width()));
                json_object_object_add(
                    fields.get(), "height",
                    json_object_new_double(displayed.width() * texture_height / panel_width));
                json_object_object_add(fields.get(), "matrix", matrix_json(displayed.transform()));
                json_object_object_add(fields.get(), "keys_uv", rect_uv(panel_case_bounds(view)));
                json_object_object_add(
                    fields.get(), "source",
                    json_object_new_string(drag.active() ? "user" : geometry_source.c_str()));
                shell->telemetry("geometry", std::move(fields));
                geometry_source = "user";
            }
            // The areas a forwarded pointer may use, whenever they change.
            if (app.forwarded() && lifecycle.visible()) {
                auto* rects = json_object_new_array();
                for (const auto& area : pointer_bounds(app.input_view())) {
                    json_object_array_add(rects, rect_uv(area));
                }
                const std::string text = json_object_to_json_string_ext(rects, JSON_C_TO_STRING_PLAIN);
                if (text != reported_regions) {
                    reported_regions = text;
                    auto fields = json_ptr(json_object_new_object());
                    json_object_object_add(fields.get(), "rects", rects);
                    shell->event("regions", std::move(fields));
                } else {
                    json_object_put(rects);
                }
            }
            if (auto* updates = app.updates()) {
                const auto state = updates->state();
                if (state != reported_update || (state == Updates::State::Error &&
                                                 updates->failure_code() != reported_update_error)) {
                    reported_update = state;
                    reported_update_error = updates->failure_code();
                    auto fields = json_ptr(json_object_new_object());
                    json_object_object_add(fields.get(), "state",
                                           json_object_new_string(update_state_name(state)));
                    if (!updates->latest().empty()) {
                        json_object_object_add(fields.get(), "latest",
                                               json_object_new_string(updates->latest().c_str()));
                    }
                    if (state == Updates::State::Error) {
                        json_object_object_add(
                            fields.get(), "error",
                            json_object_new_string(update_error_code(updates->failure_code()).c_str()));
                    }
                    shell->event("update", std::move(fields));
                    if (check_request && state != Updates::State::Checking) {
                        if (state == Updates::State::Error) {
                            shell->fail(*check_request, update_error_code(updates->failure_code()),
                                        "The update check failed.");
                        } else {
                            auto result = json_ptr(json_object_new_object());
                            // Up to date: the newest stable release is this one.
                            json_object_object_add(
                                result.get(), "latest",
                                json_object_new_string(updates->latest().empty()
                                                           ? FRAMEKEYBOARD_VERSION
                                                           : updates->latest().c_str()));
                            json_object_object_add(
                                result.get(), "available",
                                json_object_new_boolean(state == Updates::State::Available));
                            shell->respond(*check_request, std::move(result));
                        }
                        check_request.reset();
                    }
                }
                // Download progress, coalesced to the latest bytes.
                if (const auto [done, total] = updates->downloaded();
                    state == Updates::State::Installing && done != reported_bytes) {
                    reported_bytes = done;
                    auto fields = json_ptr(json_object_new_object());
                    json_object_object_add(fields.get(), "state", json_object_new_string("downloading"));
                    json_object_object_add(fields.get(), "bytes",
                                           json_object_new_int64(static_cast<int64_t>(done)));
                    json_object_object_add(fields.get(), "total",
                                           json_object_new_int64(static_cast<int64_t>(total)));
                    shell->telemetry("update", std::move(fields));
                }
                // Activation waits for idleness, checked just before it, and
                // for the shell's last message (docs/integration.md, Handover).
                if (handover.ask(now, app.update_waiting() &&
                                          UpdateHandover::ready(update_when, shell_shown,
                                                                lifecycle.visible() || motion.leaving(),
                                                                app.idle_for_update()))) {
                    auto fields = json_ptr(json_object_new_object());
                    json_object_object_add(fields.get(), "state", json_object_new_string("quiesce"));
                    shell->event("update", std::move(fields));
                }
                if (handover.expired(now)) {
                    // No `quiesced` in time: postponed, back to prepared.
                    auto fields = json_ptr(json_object_new_object());
                    json_object_object_add(fields.get(), "state", json_object_new_string("prepared"));
                    shell->event("update", std::move(fields));
                }
                continue_handover(now);
            }
            if (previews && preview_request) {
                if (auto rendered = previews->take(*preview_request)) {
                    if (rendered->error.empty()) {
                        auto fields = json_ptr(json_object_new_object());
                        json_object_object_add(fields.get(), "path",
                                               json_object_new_string(rendered->path.c_str()));
                        shell->respond(*preview_request, std::move(fields));
                    } else {
                        shell->fail(*preview_request, "failed", "The preview could not be rendered.");
                    }
                    preview_request.reset();
                }
            }
        }
        const bool panel_open = lifecycle.visible() || lifecycle.transferred();
        if (link && link->enabled() && (!app.pc_desktop() || linked) && !panel_away &&
            !handoff.pending() && (now >= publish_at || panel_open != published_open || drag.active()) &&
            !done && !app.quitting() && !interrupted) {
            if (drag.active()) {
                // A local grab always wins over an offset waiting for a dashboard.
                pending_panel.reset();
            }
            if (now >= publish_at || panel_open != published_open) {
                publish_at = now + (panel_open ? .1 : 1.);
                published_open = panel_open;
                if (pending_panel) {
                    auto waiting = *pending_panel;
                    waiting.open = panel_open;
                    link->publish_panel(waiting);
                } else if (displayed.ready() || saved) {
                    const auto pose = displayed.ready() ? placement_to_save() : *saved;
                    // A disconnect can arrive without a final VR frame.
                    // Resample when the panel moves or gains its bar, never
                    // just because the user looked around.
                    if (mirrored_panel && mirrored_pose &&
                        mirrored_pose->dashboard.has_value() == pose.dashboard.has_value() &&
                        mirrored_pose->dashboard_bar.has_value() == pose.dashboard_bar.has_value() &&
                        !panel_pose_changed(*mirrored_pose, pose)) {
                        mirrored_panel->open = panel_open;
                    } else {
                        mirrored_panel = page_pose(panel_open);
                        if (mirrored_panel) {
                            mirrored_pose = pose;
                        }
                    }
                    link->publish_panel(
                        mirrored_panel.value_or(PanelSnapshot{panel_open, pose.width, pose.curvature}));
                } else {
                    link->publish_panel({panel_open});
                }
            }
        }
        // A hidden resident must remain ready for the next summon, including one that
        // opens the dashboard. Presentation is acknowledged separately for each request.
        const bool backend_ready = app.replacement_ready();
        const bool compositor_visible = lifecycle.ready(backend_ready, panel_presentable) &&
                                        panel_presentable && lifecycle.visible() &&
                                        vr_overlay()->IsOverlayVisible(panel.handle());
        const auto report = lifecycle.frame_report(backend_ready, panel_presentable, compositor_visible);
        if (reveal_pending && compositor_visible) {
            reveal_pending = false;
            std::cout << "Update: Full Keyboard shown.\n" << std::flush;
        }
        const auto completed = monotonic_seconds();
        // Diagnostics with fixed text only. A frame over the 0.9 s lease ends a
        // Steam typing session, so record both causes for later troubleshooting.
        if (completed - now > .5) {
            std::cout << "Slow frame: " << static_cast<int>((completed - now) * 1000) << " ms.\n"
                      << std::flush;
        }
        if (replace && replacement_was_ready && !backend_ready) {
            std::cout << "Native replacement paused: " << app.replacement_block() << ".\n" << std::flush;
        }
        replacement_was_ready = backend_ready;
        // Nobody can type with the headset off: HeadsetInputGuard blocks a shown
        // panel too. So the bridge may poll Steam slowly; `worn` is read at the
        // top of the frame, at least four times a second.
        const bool standby = !worn;
        replacement.set_streaming_support(app.streaming_support());
        if (app.pc_desktop()) {
            replacement.set_desktop_visibility(app.keep_open(), app.passthrough());
        }
        replacement.update(replace, report.ready, report.acknowledgement, fallback || report.fallback,
                           completed, true, standby, lifecycle.visible());
        replacement_progress.store(completed);
        app.frame_completed();
        if (!done && !app.quitting() && !interrupted) {
            update_startup_ready(completed);
        }
        replacement.frame_completed();
        replacement_worn.store(worn);
        keyboard_watched.store((replace || hosted) && lifecycle.visible());
        laser_watched.store(window_laser.on());
        replacement_watched.store(
            stall_watched(replace || hosted, lifecycle.visible(), window_laser.on()));
        watchdog_schedule.set_enabled(watchdog_enabled(replace || hosted, window_laser.on()));
        if (shell) {
            shell->frame_completed(completed); // pings are answered only here
        }
        // Every placement that settles after a change, on the writer's thread,
        // and later again when a save failed (R303). Not while a move, resize
        // or bend holds the keyboard, even one held still (R304).
        switch (placement_writer.take_result()) {
        case PlacementWriter::Result::Failed:
            placement_settle.retry(monotonic_seconds());
            break;
        case PlacementWriter::Result::Worked:
            placement_settle.worked();
            break;
        case PlacementWriter::Result::None:
            break;
        }
        if (displayed.ready() && !drag.active() &&
            placement_settle.due(placement_to_save(), monotonic_seconds())) {
            placement_writer.save(placement_to_save());
        }
        // Follow the dashboard every visible frame, even without a laser over
        // the keys. Budget work inside the 60 Hz period instead of adding a full
        // sleep after it. Hidden panels still idle at 4 Hz; paints are event-driven.
        // So does a shown panel nobody wears, until the headset is back on: the
        // frame that sees it worn again is already smooth.
        const bool smooth = (lifecycle.visible() && worn) || motion.leaving();
        const auto period = std::chrono::microseconds(smooth ? 16667 : 250000);
        if constexpr (trace_frames) {
            static FrameTrace trace;
            if (smooth) {
                trace.frame(frame_started);
            } else {
                trace = {}; // A pause in wearing isn't a slow frame.
            }
        }
        if (smooth) {
            std::this_thread::sleep_until(frame_started + period);
        } else if (shell && shell->fd() >= 0) {
            // Hidden under a shell: a request wakes the loop at once.
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                frame_started + period - std::chrono::steady_clock::now());
            pollfd descriptor{shell->fd(), POLLIN, 0};
            ::poll(&descriptor, 1, static_cast<int>(std::max<std::int64_t>(0, remaining.count())));
        } else if (app.desktop_settings_open() && app.options().desktop_wait) {
            replacement.wait_until(frame_started + period, app.options().desktop_wait);
        } else {
            replacement.wait_until(frame_started + period);
        }
    }
    cut_exit = true;
    app.update_companion(nullptr);
    if (app.pc_desktop()) {
        // A deliberate exit ends the active Desktop handoff. A crash
        // still leaves the independent guard to restore Steam's keyboard.
        replacement.shutdown_desktop();
    }
    hide_panel();
    if (motion.leaving()) {
        end_exit();
    }
    replacement_watched.store(false);
    if (app.updating() && !interrupted) {
        replacement.shutdown_for_update();
    } else {
        replacement.update(false, false, 0, false, monotonic_seconds());
    }
    app.cancel(true, "Full Keyboard is closing");
    if (displayed.ready()) {
        placement_writer.save(placement_to_save());
    }
    // On disk before the exit continues: an update handoff snapshots it next.
    placement_writer.flush();
    if (!placement.ready()) {
        std::cout << "No valid headset pose; panel was not shown.\n";
    }
    return exit_status;
}
} // namespace framekeyboard

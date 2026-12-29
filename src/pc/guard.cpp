// One process separate from the renderer. This is the only PC code that can
// dismiss Steam's keyboard. No input, text or field values go over this channel.
#include "guard.hpp"
#include "desktop_session.hpp"
#include "desktop_view.hpp"
#include "openvr.h"
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <json-c/json.h>
#include <memory>
#include <poll.h>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>

namespace {
using Session = framekeyboard::pc::DesktopSession;
using Handle = Session::Handle;
using framekeyboard::pc::desktop_key;
volatile std::sig_atomic_t interrupted{};
void stop(int) {
    interrupted = 1;
}
double seconds() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool read_frames(int fd, Session& session) {
    for (int i = 0; i < 64; ++i) {
        char buf[1024]{};
        const auto n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT | MSG_TRUNC);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            return true;
        }
        if (n <= 0 || n >= static_cast<ssize_t>(sizeof(buf))) {
            return false;
        }
        const std::unique_ptr<json_object, decltype(&json_object_put)> msg(json_tokener_parse(buf),
                                                                           json_object_put);
        if (!msg || !json_object_is_type(msg.get(), json_type_object)) {
            return false;
        }
        const auto get = [&](const char* name) { return json_object_object_get(msg.get(), name); };
        if (!json_object_is_type(get("op"), json_type_string)) {
            return false;
        }
        const std::string_view op = json_object_get_string(get("op"));
        if (op == "frame") {
            session.frame(
                json_object_get_double(get("sent")),
                json_object_get_boolean(get("ready")) && !json_object_get_boolean(get("standby")),
                json_object_get_uint64(get("ack")),
                json_object_get_boolean(get("fallback")) ? json_object_get_uint64(get("fallbackRequest"))
                                                         : 0,
                json_object_get_boolean(get("desktopKeep")),
                json_object_get_boolean(get("desktopStay")));
        } else if (op == "dismiss") {
            session.dismiss(json_object_get_uint64(get("request")));
        } else if (op == "stop" && json_object_is_type(get("restore"), json_type_boolean) &&
                   !json_object_get_boolean(get("restore"))) {
            session.cancel();
            return false;
        } else {
            return false; // stop, or an operation the PC receiver never needs
        }
    }
    return true;
}

bool report(int fd, Session::Report state) {
    char data[256];
    auto n = std::snprintf(
        data, sizeof(data),
        R"({"op":"state","version":1,"request":%llu,"open":%d,"eligible":%d,"active":%d,"local":true})",
        static_cast<unsigned long long>(state.request), int(state.open), int(state.open),
        int(state.active));
    return n > 0 && n < static_cast<int>(sizeof(data)) &&
           send(fd, data, static_cast<std::size_t>(n), MSG_DONTWAIT | MSG_NOSIGNAL) == n;
}

class Guard {
  public:
    Guard(vr::IVRSystem& system, vr::IVROverlay& overlay) : system_(system), overlay_(overlay) {}
    int run(int fd) {
        double next_report = 0;
        Session::Report previous{};
        bool connected = true, announced = false;
        while (connected || session_.busy()) {
            if (connected && (interrupted || !read_frames(fd, session_))) {
                connected = false;
                session_.stop();
            }
            drain_events();
            if (quitting_) {
                break;
            }
            if (session_.busy()) {
                update();
            }
            auto state = session_.report();
            auto now = seconds();
            if (connected && (now >= next_report || previous != state)) {
                if (!report(fd, state)) {
                    connected = false;
                    session_.stop();
                }
                if (state.active && !previous.active) {
                    std::puts("Full Keyboard ready on Desktop.");
                }
                previous = state;
                next_report = now + .25;
            }
            if (connected && !announced && session_.fresh(now)) {
                announced = true;
                std::puts("Ready. Press the keyboard button on the SteamVR Desktop.");
            }
            // Sleep on the renderer connection. Only poll OpenVR frequently
            // during handoff. A new request comes via the global event queue.
            pollfd item{connected ? fd : -1, POLLIN, 0};
            const int delay = session_.returning() ? 80 : state.active ? 25 : session_.busy() ? 8 : 25;
            poll(&item, 1, delay);
        }
        return 0;
    }

  private:
    Handle find(const char* key) {
        vr::VROverlayHandle_t h{};
        return overlay_.FindOverlay(key, &h) == vr::VROverlayError_None ? h : 0;
    }
    bool visible(Handle h) { return h && overlay_.IsOverlayVisible(h); }
    bool drain_events() {
        vr::VREvent_t event{};
        bool changed = false;
        while (system_.PollNextEvent(&event, sizeof(event))) {
            switch (event.eventType) {
            case vr::VREvent_Quit:
                system_.AcknowledgeQuit_Exiting();
                quitting_ = true;
                session_.cancel();
                return true;
            case vr::VREvent_DashboardDeactivated:
                session_.dashboard_closed();
                changed = true;
                break;
            case vr::VREvent_EnterStandbyMode:
                session_.cancel();
                changed = true;
                break;
            case vr::VREvent_KeyboardOpened_Global:
            case vr::VREvent_KeyboardClosed_Global:
                session_.keyboard(event.eventType == vr::VREvent_KeyboardOpened_Global,
                                  event.data.keyboard.overlayHandle, find(desktop_key),
                                  event.eventAgeSeconds, seconds());
                changed = true;
                break;
            default:
                break;
            }
        }
        return changed;
    }
    void update() {
        const bool dashboard = overlay_.IsDashboardVisible();
        const auto desktop = framekeyboard::pc::desktop_view(&overlay_, dashboard);
        const auto target = desktop.handle;
        const auto gamepad = find("valve.steam.gamepadui.keyboard");
        const auto legacy = find("system.keyboard");
        if ((!gamepad && !legacy) || !system_.IsTrackedDeviceConnected(vr::k_unTrackedDeviceIndex_Hmd)) {
            session_.cancel();
            return;
        }
        Session::Snapshot sample{target,
                                 desktop.selected,
                                 visible(gamepad),
                                 visible(legacy),
                                 visible(find("org.framekeyboard.panel")),
                                 dashboard};
        // HideKeyboard has no target parameter. Reject any change during the
        // snapshot before acting. Never hide an unrelated/newer keyboard.
        if (drain_events()) {
            return;
        }
        switch (session_.step(sample, seconds())) {
        case Session::Action::HideStock:
            overlay_.HideKeyboard();
            break;
        case Session::Action::RestoreStock: {
            // SteamVR's Desktop button opens this unbuffered, empty request.
            const auto error = overlay_.ShowKeyboardForOverlay(
                target, vr::k_EGamepadTextInputModeNormal, vr::k_EGamepadTextInputLineModeSingleLine,
                vr::KeyboardFlag_Minimal | vr::KeyboardFlag_ShowArrowKeys | vr::KeyboardFlag_HideDoneKey,
                "", 1024, "", 0);
            if (error != vr::VROverlayError_None) {
                std::fprintf(stderr, "Desktop keyboard restore returned %d.\n", int(error));
                session_.cancel();
            } else {
                std::puts("Returned Desktop to the SteamVR keyboard.");
            }
            break;
        }
        case Session::Action::None:
            break;
        }
    }
    vr::IVRSystem& system_;
    vr::IVROverlay& overlay_;
    Session session_;
    bool quitting_{};
};
} // namespace

int framekeyboard::pc::run_desktop_guard() {
    // Launched with an inherited, private socket pair only. No listener.
    constexpr int fd = 3;
    ucred peer{};
    socklen_t size = sizeof(peer);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) != 0 || peer.uid != getuid() ||
        peer.pid != getppid()) {
        return 2;
    }
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::signal(SIGTERM, stop);
    std::signal(SIGINT, stop);
    vr::EVRInitError error{};
    auto* system = vr::VR_Init(&error, vr::VRApplication_Background);
    if (!system || error || !vr::VROverlay()) {
        return 3;
    }
    const int status = Guard(*system, *vr::VROverlay()).run(fd);
    vr::VR_Shutdown();
    return status;
}

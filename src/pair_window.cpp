// A short-lived Frame prompt, independent of keyboard visibility, focus,
// and native replacement. The private pipe is also its lifetime lease.
#include "framekeyboard/desktop_focus.hpp"
#include "framekeyboard/paint.hpp"
#include "framekeyboard/vr_runtime.hpp"
#include "openvr.h"
#include <SDL.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <poll.h>
#include <string>
#include <unistd.h>
#include <vector>

namespace {
using namespace framekeyboard;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr int width = 640, height = 392;
constexpr Rect no{38, 298, 214, 58}, yes{268, 298, 334, 58};
constexpr Color background{.080, .092, .117}, card{.136, .158, .20}, ink{.94, .96, .99},
    muted{.69, .75, .81}, accent{.40, .79, 1};
enum class Answer { None, Accept, Decline };
Answer button(double x, double y) {
    return yes.contains(x, y) ? Answer::Accept : no.contains(x, y) ? Answer::Decline : Answer::None;
}
struct Press {
    Answer held{};
    unsigned source{};
    Answer sample(bool down, unsigned id, double x, double y) {
        auto target = button(x, y);
        if (down) {
            held = target;
            source = id;
        } else if (source == id) {
            const auto before = held;
            held = Answer::None;
            if (before == target) {
                return target;
            }
        }
        return Answer::None;
    }
};
using Surface = std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)>;
Surface draw(const std::string& code) {
    Surface image(cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height), cairo_surface_destroy);
    auto* cr = cairo_create(image.get());
    auto fill = [&](Rect r, Color c, double radius) {
        paint::rounded(cr, r, radius);
        paint::source(cr, c);
        cairo_fill(cr);
    };
    auto label = [&](std::string text, Rect r, double size, Color color = ink,
                     PangoAlignment alignment = PANGO_ALIGN_LEFT,
                     const char* font = "Noto Sans, sans-serif") {
        paint::label(cr, text, r, size, font, color, alignment, true);
    };
    paint::source(cr, background);
    cairo_paint(cr);
    fill({38, 31, 44, 30}, accent, 6);
    for (int row = 0; row < 2; ++row) {
        for (int k = 0; k < 5; ++k) {
            fill({44. + 7 * k, 37. + 7 * row, 5, 5}, background, 1);
        }
    }
    fill({51, 51, 26, 4}, background, 1);
    label("Full Keyboard", {96, 25, 300, 39}, 19);
    label("DEVICE SYNC", {424, 25, 177, 39}, 14, accent, PANGO_ALIGN_RIGHT);
    label("Pair this Frame with your PC?", {38, 74, 570, 47}, 29);
    label("Confirm only if both devices show the same code.", {38, 125, 564, 34}, 19, muted);
    fill({38, 171, 564, 100}, card, 13);
    label(code.substr(0, 5) + "  " + code.substr(5), {38, 171, 564, 100}, 51, ink, PANGO_ALIGN_CENTER,
          "Noto Sans Mono, monospace");
    fill(no, card, 10);
    fill(yes, accent, 10);
    label("Decline", no, 20, ink, PANGO_ALIGN_CENTER);
    label("Codes match", yes, 20, background, PANGO_ALIGN_CENTER);
    cairo_destroy(cr);
    cairo_surface_flush(image.get());
    return image;
}
class Window {
  public:
    ~Window() {
        if (texture_) {
            SDL_DestroyTexture(texture_);
        }
        if (renderer_) {
            SDL_DestroyRenderer(renderer_);
        }
        if (window_) {
            SDL_DestroyWindow(window_);
        }
        SDL_Quit();
    }
    bool open(cairo_surface_t* image) {
        // Full Keyboard runs in the outer session even when the user has
        // SteamOS Desktop open. Only target nested Plasma when focused.
        const auto* dir = std::getenv("XDG_RUNTIME_DIR");
        const auto* display = std::getenv("DISPLAY");
        std::error_code ec;
        if (dir && display && std::getenv("GAMESCOPE_WAYLAND_DISPLAY")) {
            auto nested = std::filesystem::path(dir) / "nested_plasma/wayland-0";
            if (std::filesystem::is_socket(nested, ec)) {
                DesktopFocus focus(display);
                for (int i = 0; i < 10 && !focus.focused(); ++i) {
                    usleep(20000);
                }
                if (focus.focused()) {
                    setenv("WAYLAND_DISPLAY", nested.c_str(), 1);
                    setenv("SDL_VIDEODRIVER", "wayland,x11", 1);
                }
            }
        }
        SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
        SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
        SDL_SetHint("SDL_APP_ID", "org.framekeyboard.pair");
        if (SDL_Init(SDL_INIT_VIDEO) != 0) {
            return false;
        }
        window_ = SDL_CreateWindow("Full Keyboard · Pair with PC", SDL_WINDOWPOS_CENTERED,
                                   SDL_WINDOWPOS_CENTERED, width, height, SDL_WINDOW_ALLOW_HIGHDPI);
        if (!window_) {
            return false;
        }
        SDL_StopTextInput();
        renderer_ = SDL_CreateRenderer(window_, -1, SDL_RENDERER_SOFTWARE);
        if (!renderer_) {
            renderer_ = SDL_CreateRenderer(window_, -1, 0);
        }
        if (!renderer_ || SDL_RenderSetLogicalSize(renderer_, width, height) != 0) {
            return false;
        }
        texture_ = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC,
                                     width, height);
        if (!texture_ || SDL_UpdateTexture(texture_, nullptr, cairo_image_surface_get_data(image),
                                           cairo_image_surface_get_stride(image)) != 0) {
            return false;
        }
        SDL_RaiseWindow(window_);
        return paint();
    }
    Answer poll() {
        SDL_Event event{};
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT ||
                (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_CLOSE) ||
                (event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_ESCAPE)) {
                return Answer::Decline;
            }
            if (event.type == SDL_WINDOWEVENT) {
                if (event.window.event == SDL_WINDOWEVENT_FOCUS_LOST ||
                    event.window.event == SDL_WINDOWEVENT_LEAVE) {
                    press_ = {};
                }
                if (event.window.event == SDL_WINDOWEVENT_EXPOSED ||
                    event.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
                    paint();
                }
            }
            if ((event.type == SDL_MOUSEBUTTONDOWN || event.type == SDL_MOUSEBUTTONUP) &&
                event.button.button == SDL_BUTTON_LEFT) {
                auto result = press_.sample(event.type == SDL_MOUSEBUTTONDOWN, event.button.which,
                                            event.button.x, event.button.y);
                if (result != Answer::None) {
                    return result;
                }
            }
        }
        return Answer::None;
    }

  private:
    bool paint() {
        if (SDL_RenderClear(renderer_) || SDL_RenderCopy(renderer_, texture_, nullptr, nullptr)) {
            return false;
        }
        SDL_RenderPresent(renderer_);
        return true;
    }
    SDL_Window* window_{};
    SDL_Renderer* renderer_{};
    SDL_Texture* texture_{};
    Press press_;
};

class Dashboard {
  public:
    ~Dashboard() {
        if (handle_) {
            overlay_->HideOverlay(handle_);
            overlay_->ClearOverlayTexture(handle_);
            overlay_->DestroyOverlay(handle_);
        }
        if (system_) {
            vr::VR_Shutdown();
        }
    }
    bool open(cairo_surface_t* surface) {
        // Do not start SteamVR, claim scene input, or open the dashboard.
        try {
            require_steamvr();
        } catch (...) {
            return false;
        }
        vr::EVRInitError error{};
        system_ = vr::VR_Init(&error, vr::VRApplication_Overlay);
        if (error || !system_ || !(overlay_ = vr::VROverlay())) {
            return false;
        }
        if (overlay_->CreateOverlay("org.framekeyboard.pair", "Full Keyboard pairing", &handle_)) {
            return false;
        }
        std::vector<unsigned char> rgba(width * height * 4);
        if (SDL_ConvertPixels(width, height, SDL_PIXELFORMAT_ARGB8888,
                              cairo_image_surface_get_data(surface),
                              cairo_image_surface_get_stride(surface), SDL_PIXELFORMAT_RGBA32,
                              rgba.data(), width * 4)) {
            return false;
        }
        vr::HmdVector2_t scale{{width, height}};
        return !overlay_->SetOverlayRaw(handle_, rgba.data(), width, height, 4) &&
               !overlay_->SetOverlayMouseScale(handle_, &scale) &&
               !overlay_->SetOverlayInputMethod(handle_, vr::VROverlayInputMethod_Mouse) &&
               !overlay_->SetOverlaySortOrder(handle_, 10) &&
               !overlay_->SetOverlayFlag(handle_, vr::VROverlayFlags_VisibleInDashboard, true) &&
               !overlay_->SetOverlayWidthInMeters(handle_, .57f);
    }
    Answer poll() {
        vr::VREvent_t event{};
        while (system_->PollNextEvent(&event, sizeof(event))) {
            if (event.eventType == vr::VREvent_Quit) {
                system_->AcknowledgeQuit_Exiting();
                return Answer::Decline;
            }
        }
        const bool dashboard = overlay_->IsDashboardVisible();
        if (!dashboard && shown_) {
            overlay_->HideOverlay(handle_);
            shown_ = false;
            press_ = {};
        }
        if (dashboard && !shown_) {
            // Place once per dashboard opening. A head-locked dialog would
            // move away from the headset cursor as the user tries to aim.
            vr::TrackedDevicePose_t pose{};
            system_->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseStanding, 0, &pose, 1);
            if (pose.bPoseIsValid) {
                auto p = pose.mDeviceToAbsoluteTracking;
                for (int i = 0; i < 3; ++i) {
                    p.m[i][3] -= .88f * p.m[i][2];
                }
                if (!overlay_->SetOverlayTransformAbsolute(handle_, vr::TrackingUniverseStanding, &p)) {
                    shown_ = !overlay_->ShowOverlay(handle_);
                }
            }
        }
        while (overlay_->PollNextOverlayEvent(handle_, &event, sizeof(event))) {
            if (event.eventType == vr::VREvent_MouseLeave) {
                press_ = {};
                continue;
            }
            if (event.eventType == vr::VREvent_OverlayClosed) {
                return Answer::Decline;
            }
            if (!shown_ || event.eventAgeSeconds > .35f ||
                (event.eventType != vr::VREvent_MouseButtonDown &&
                 event.eventType != vr::VREvent_MouseButtonUp)) {
                continue;
            }
            const auto& mouse = event.data.mouse;
            if (mouse.button == vr::VRMouseButton_Left) {
                auto result = press_.sample(event.eventType == vr::VREvent_MouseButtonDown,
                                            event.trackedDeviceIndex, mouse.x, height - mouse.y);
                if (result != Answer::None) {
                    return result;
                }
            }
        }
        return Answer::None;
    }

  private:
    vr::IVRSystem* system_{};
    vr::IVROverlay* overlay_{};
    vr::VROverlayHandle_t handle_{};
    Press press_;
    bool shown_{};
};
} // namespace
int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--check") {
        SDL_setenv("SDL_VIDEODRIVER", "dummy", 1);
        unsetenv("GAMESCOPE_WAYLAND_DISPLAY");
        auto image = draw("0123456789");
        Window w;
        if (!w.open(image.get())) {
            std::fputs(SDL_GetError(), stderr);
            return 1;
        }
        Press press;
        if (press.sample(false, 1, 300, 310) != Answer::None ||
            press.sample(true, 1, 300, 310) != Answer::None ||
            press.sample(false, 2, 300, 310) != Answer::None ||
            press.sample(false, 1, 130, 310) != Answer::None) {
            return 1;
        }
        for (auto [x, expected] : {std::pair{100, Answer::Decline}, std::pair{450, Answer::Accept}}) {
            for (auto type : {SDL_MOUSEBUTTONDOWN, SDL_MOUSEBUTTONUP}) {
                SDL_Event event{};
                event.type = type;
                event.button.button = SDL_BUTTON_LEFT;
                event.button.x = x;
                event.button.y = 312;
                if (SDL_PushEvent(&event) != 1) {
                    return 1;
                }
            }
            auto actual = w.poll();
            for (int i = 0; i < 4 && actual == Answer::None; i++) {
                actual = w.poll();
            }
            if (actual != expected) {
                std::fputs("Pairing button check failed.\n", stderr);
                return 1;
            }
        }
        return 0;
    }
    if (argc != 1 || isatty(STDIN_FILENO)) {
        return 1;
    }
    std::string code(10, ' ');
    if (read(STDIN_FILENO, code.data(), code.size()) != 10 ||
        !std::all_of(code.begin(), code.end(), [](char c) { return c >= '0' && c <= '9'; })) {
        return 1;
    }
    auto image = draw(code);
    Window w;
    Dashboard dashboard;
    const bool window = w.open(image.get());
    const bool vr = dashboard.open(image.get());
    if (!window && !vr) {
        return 1;
    }
    const auto start = Clock::now();
    while (Clock::now() - start < 180s) {
        pollfd parent{STDIN_FILENO, POLLIN, 0};
        if (poll(&parent, 1, vr ? 24 : 60) > 0) {
            return 1;
        }
        const auto answer = window ? w.poll() : Answer::None;
        const auto decision = answer == Answer::None && vr ? dashboard.poll() : answer;
        if (decision == Answer::Decline) {
            return 2;
        }
        // Avoid treating the click that launched the window as approval.
        if (decision == Answer::Accept && Clock::now() - start > 650ms) {
            return 0;
        }
    }
    return 2;
}

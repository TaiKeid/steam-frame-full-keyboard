#include "status_window.hpp"
#include "framekeyboard/paint.hpp"
#include "settings_window.hpp"
#include <SDL.h>
#include <algorithm>
#include <stdexcept>

namespace framekeyboard::pc {
namespace {
constexpr int width = 418, height = 243;
constexpr Rect settings_button{302, 12, 96, 32};
constexpr Rect unicode_toggle{20, 143, 378, 33};
constexpr Color background{.098, .11, .133}, ink{.945, .96, .98}, muted{.685, .73, .79};
constexpr Color active{.34, .86, .69}, accent{.39, .76, 1};

void fill(cairo_t* cr, Rect bounds, double radius, Color color) {
    paint::rounded(cr, bounds, radius);
    paint::source(cr, color);
    cairo_fill(cr);
}
void icon(cairo_t* cr) {
    fill(cr, {0, 0, 44, 44}, 10, {.15, .215, .28});
    fill(cr, {6, 11, 32, 22}, 4, accent);
    for (int row = 0; row < 2; row++) {
        for (int col = 0; col < 5; col++) {
            fill(cr, {9. + col * 5.4, 14. + row * 5, 4, 3.5}, .8, background);
        }
    }
    fill(cr, {13, 25, 18, 4}, 1, background);
}
void require(bool ok) {
    if (!ok) {
        throw std::runtime_error(std::string("Desktop status window: ") + SDL_GetError());
    }
}
} // namespace
StatusWindow::StatusWindow(InputStatus input) : window_(nullptr, SDL_DestroyWindow), input_(input) {
    SDL_SetHint("SDL_APP_ID", "org.framekeyboard.pc");
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    // Cairo draws the pixels on the CPU. Let SDL choose how to present them:
    // Wayland may need an accelerated surface even for this static window.
    require(SDL_Init(SDL_INIT_VIDEO) == 0);
    window_.reset(SDL_CreateWindow("Full Keyboard", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                   width, height, SDL_WINDOW_ALLOW_HIGHDPI));
    require(bool(window_));
    // The window never takes text input or mirrors what the user types in VR.
    SDL_StopTextInput();
    auto* pixels = SDL_CreateRGBSurfaceWithFormat(0, 44, 44, 32, SDL_PIXELFORMAT_ARGB8888);
    if (pixels) {
        auto* image = cairo_image_surface_create_for_data(static_cast<unsigned char*>(pixels->pixels),
                                                          CAIRO_FORMAT_ARGB32, 44, 44, pixels->pitch);
        auto* cr = cairo_create(image);
        icon(cr);
        cairo_destroy(cr);
        cairo_surface_destroy(image);
        SDL_SetWindowIcon(window_.get(), pixels);
        SDL_FreeSurface(pixels);
    }
    paint();
}
StatusWindow::~StatusWindow() {
    editor_.reset();
    window_.reset();
    SDL_Quit();
}
void StatusWindow::target(const ModeTarget& target) {
    if (target.app.empty() || target_ == target) {
        return;
    }
    if (target_.app != target.app) {
        pressed_ = -1;
    }
    target_ = target;
    refresh_ = true;
    failed_ = false;
}
bool StatusWindow::focused() const {
    return (editor_ && editor_->focused()) ||
           (SDL_GetWindowFlags(window_.get()) & SDL_WINDOW_INPUT_FOCUS) != 0;
}
bool StatusWindow::poll(bool ready, bool visible, bool raise, InputStatus input) {
    if (raise) {
        SDL_RestoreWindow(window_.get());
        SDL_RaiseWindow(window_.get());
    }
    const auto next = !ready ? State::Connecting : visible ? State::Visible : State::Ready;
    bool repaint = std::exchange(refresh_, false) || state_ != next || input_ != input;
    input_ = input;
    state_ = next;
    if (app_ && notice_ != app_->sync_notice()) {
        notice_ = app_->sync_notice();
        repaint = true;
    }
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        if (event.type == SDL_QUIT) {
            return false;
        }
        if (editor_) {
            editor_->event(event);
        }
        if (app_ && event.type == SDL_MOUSEBUTTONUP && event.button.button == SDL_BUTTON_LEFT &&
            event.button.windowID == SDL_GetWindowID(window_.get()) &&
            settings_button.contains(event.button.x, event.button.y)) {
            if (editor_) {
                SDL_RaiseWindow(editor_->handle());
            } else {
                try {
                    editor_ = std::make_unique<SettingsWindow>(*app_);
                } catch (const std::exception&) {
                    app_->close_desktop_settings();
                }
            }
            pressed_ = -1;
            continue;
        }
        if ((event.type == SDL_MOUSEBUTTONDOWN || event.type == SDL_MOUSEBUTTONUP) &&
            event.button.windowID == SDL_GetWindowID(window_.get()) &&
            event.button.button == SDL_BUTTON_LEFT) {
            const int choice =
                !target_.app.empty() && unicode_toggle.contains(event.button.x, event.button.y)
                    ? std::clamp((event.button.x - 20) / 126, 0, 2)
                    : -1;
            if (event.type == SDL_MOUSEBUTTONDOWN) {
                pressed_ = choice;
            } else {
                if (pressed_ >= 0 && choice == pressed_) {
                    target_.mode = static_cast<UnicodeMode>(choice);
                    mode_changed_ = true;
                    failed_ = false;
                    repaint = true;
                }
                pressed_ = -1;
            }
            continue;
        }
        if (event.type != SDL_WINDOWEVENT || event.window.windowID != SDL_GetWindowID(window_.get())) {
            continue;
        }
        switch (event.window.event) {
        case SDL_WINDOWEVENT_CLOSE:
            return false;
        case SDL_WINDOWEVENT_FOCUS_LOST:
            pressed_ = -1;
            break;
        case SDL_WINDOWEVENT_EXPOSED:
        case SDL_WINDOWEVENT_SIZE_CHANGED:
        case SDL_WINDOWEVENT_DISPLAY_CHANGED:
        case SDL_WINDOWEVENT_RESTORED:
            repaint = true;
            break;
        default:
            break;
        }
    }
    if (editor_ && !editor_->tick()) {
        editor_.reset();
    }
    if (repaint) {
        paint();
    }
    return true;
}
void StatusWindow::paint() {
    SDL_Surface* surface = SDL_GetWindowSurface(window_.get());
    require(surface != nullptr);
    if (surface->w < 1 || surface->h < 1) {
        return;
    }
    std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)> image(
        cairo_image_surface_create(CAIRO_FORMAT_ARGB32, surface->w, surface->h), cairo_surface_destroy);
    auto* cr = cairo_create(image.get());
    cairo_scale(cr, double(surface->w) / width, double(surface->h) / height);
    paint::source(cr, background);
    cairo_paint(cr);
    cairo_save(cr);
    cairo_translate(cr, 20, 18);
    icon(cr);
    cairo_restore(cr);
    auto text = [&](const char* message, Rect r, double size, Color color) {
        paint::label(cr, message, r, size, "Noto Sans, sans-serif", color, PANGO_ALIGN_LEFT);
    };
    text("Full Keyboard", {78, 15, 200, 27}, 19, ink);
    const bool offline = input_ == InputStatus::WaitingForVR || input_ == InputStatus::StartingVR;
    text(offline ? "SteamVR  ·  Settings" : "SteamVR  ·  PC typing", {78, 40, 205, 22}, 13, muted);
    const bool failed = input_ == InputStatus::Denied || input_ == InputStatus::Unsupported ||
                        input_ == InputStatus::NoFocus || input_ == InputStatus::Lost;
    const bool waiting = input_ != InputStatus::Ready;
    const auto status = failed                     ? "Unavailable"
                        : waiting                  ? "Waiting"
                        : state_ == State::Visible ? "In VR"
                        : state_ == State::Ready   ? "Ready"
                                                   : "Connecting";
    const auto tint = failed                                   ? Color{1, .66, .42}
                      : waiting || state_ == State::Connecting ? muted
                                                               : active;
    const double badge = waiting || state_ == State::Connecting ? 116 : state_ == State::Ready ? 82 : 74;
    fill(cr, {398 - badge, 46, badge, 28}, 14, paint::mix(background, tint, .10));
    fill(cr, {409 - badge, 56, 8, 8}, 4, tint);
    text(status, {424 - badge, 47, badge - 32, 26}, 13, tint);
    fill(cr, settings_button, 7, {.14, .24, .32});
    paint::label(cr, "Settings", settings_button, 14, "Noto Sans, sans-serif", accent);
    fill(cr, {20, 77, 378, 1}, 0, {.21, .235, .27});
    const char* message = state_ == State::Visible ? "Focus a text field in the PC app to start typing."
                          : state_ == State::Ready ? "Press the keyboard button on SteamVR Desktop."
                                                   : "Connecting to SteamVR…";
    switch (input_) {
    case InputStatus::WaitingForVR:
        message = "Start SteamVR to connect. Settings are available.";
        break;
    case InputStatus::StartingVR:
        message = "Waiting for SteamVR to finish starting…";
        break;
    case InputStatus::Permission:
        message = "Allow keyboard access in the desktop permission dialog.";
        break;
    case InputStatus::Connecting:
        message = "Connecting to the desktop keyboard…";
        break;
    case InputStatus::Denied:
        message = "Desktop permission was denied or is unavailable.";
        break;
    case InputStatus::Unsupported:
        message = "The desktop did not provide keyboard and Unicode input.";
        break;
    case InputStatus::NoFocus:
        message = "Cannot follow window focus. Use KDE Plasma on Wayland.";
        break;
    case InputStatus::Lost:
        message = "Desktop keyboard access ended. Restart to reconnect.";
        break;
    default:
        break;
    }
    text(message, {20, 87, 378, 22}, 14, ink);
    text(offline               ? "Application modes are available in VR"
         : target_.app.empty() ? "Focus an app to choose its Unicode mode"
                               : target_.app.c_str(),
         {20, 114, 377, 24}, 14, accent);
    const char* labels[]{"Automatic", "Direct", "Compatibility"};
    for (int i = 0; i < 3; ++i) {
        Rect r{20. + 126 * i, 143, 123, 33};
        bool selected = !offline && int(target_.mode) == i;
        fill(cr, r, 6, selected ? accent : Color{.16, .18, .22});
        paint::label(cr, labels[i], r, 13, "Noto Sans, sans-serif",
                     selected  ? background
                     : offline ? muted
                               : ink,
                     PANGO_ALIGN_CENTER);
    }
    text(offline   ? "Keyboard access will be requested after connecting."
         : failed_ ? "Could not save this preference."
         : target_.mode == UnicodeMode::Compatibility ||
                 (target_.mode == UnicodeMode::Automatic && target_.compatibility)
             ? "Ctrl+Shift+U entry  ·  Requires app support"
             : "Direct Unicode  ·  Saved per application",
         {20, 180, 378, 21}, 13, muted);
    text(notice_.empty() ? "Close this window to quit Full Keyboard."
                         : ("Device sync  ·  " + notice_).c_str(),
         {20, 209., 378, 21}, 13, muted);
    cairo_destroy(cr);
    cairo_surface_flush(image.get());
    if (cairo_surface_status(image.get()) != CAIRO_STATUS_SUCCESS) {
        throw std::runtime_error("Cannot draw status window");
    }
    require(SDL_LockSurface(surface) == 0);
    const int result = SDL_ConvertPixels(surface->w, surface->h, SDL_PIXELFORMAT_ARGB8888,
                                         cairo_image_surface_get_data(image.get()),
                                         cairo_image_surface_get_stride(image.get()),
                                         surface->format->format, surface->pixels, surface->pitch);
    SDL_UnlockSurface(surface);
    require(result == 0);
    require(SDL_UpdateWindowSurface(window_.get()) == 0);
}
} // namespace framekeyboard::pc

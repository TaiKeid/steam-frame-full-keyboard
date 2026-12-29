#include "status_window.hpp"
#include "app_icon.hpp"
#include "framekeyboard/paint.hpp"
#include "framekeyboard/private_file.hpp"
#include "settings_window.hpp"
#include <SDL.h>
#include <algorithm>
#include <stdexcept>

namespace framekeyboard::pc {
namespace {
constexpr int width = 418, base_height = 203, help_height = 154;
constexpr Rect companion_toggle{16, 149, 335, 41};
constexpr Rect help_button{358, 153, 34, 34};
constexpr Rect settings_button{295, 89, 103, 37};
constexpr Rect access_button{20, 89, 258, 37};
Rect retry_button(bool help) {
    return {277, base_height + (help ? double(help_height) : 0.) + 11, 121, 37};
}
constexpr int error_height = 62;
constexpr Color background{.098, .11, .133}, ink{.945, .96, .98}, muted{.685, .73, .79};
constexpr Color active{.34, .86, .69}, accent{.39, .76, 1};

void fill(cairo_t* cr, Rect bounds, double radius, Color color) {
    paint::rounded(cr, bounds, radius);
    paint::source(cr, color);
    cairo_fill(cr);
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
    // We handle window close explicitly, including closing to the tray.
    SDL_SetHint(SDL_HINT_QUIT_ON_LAST_WINDOW_CLOSE, "0");
    require(SDL_Init(SDL_INIT_VIDEO) == 0);
    window_.reset(SDL_CreateWindow("Full Keyboard", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                   width, base_height, SDL_WINDOW_ALLOW_HIGHDPI));
    require(bool(window_));
    // The window never takes text input or mirrors what the user types in VR.
    SDL_StopTextInput();
    app_icon::set_window(window_.get());
    paint();
}
StatusWindow::~StatusWindow() {
    editor_.reset();
    tray_.reset();
    window_.reset();
    SDL_Quit();
}
int StatusWindow::height() const {
    return base_height + (help_ ? help_height : 0) + (save_error_.empty() ? 0 : error_height);
}
void StatusWindow::bind(App& app, ModeControls modes) {
    app_ = &app;
    modes_ = std::move(modes);
    const auto& dir = app.options().config_dir;
    std::error_code error;
    companion_ = !dir.empty() && fs::is_regular_file(dir / "companion-enabled", error);
    language_ = app.localization().tag();
    sync_tray();
    paint();
}
void StatusWindow::sync_tray() {
    tray_.reset();
    if (companion_ && app_) {
        tray_ = std::make_unique<Tray>(app_->localization().text("pc.show"),
                                       app_->localization().text("button.quit"));
    }
}
void StatusWindow::toggle_companion() {
    const auto& dir = app_->options().config_dir;
    if (dir.empty()) {
        return;
    }
    const auto file = dir / "companion-enabled";
    std::error_code error;
    if (companion_) {
        fs::remove(file, error);
        save_failed_ = bool(error);
    } else {
        save_failed_ = !write_private_file(file, "1\n", true);
    }
    if (!save_failed_) {
        companion_ = !companion_;
        sync_tray();
    }
}
void StatusWindow::restore() {
    hidden_ = false;
    SDL_ShowWindow(window_.get());
    SDL_RestoreWindow(window_.get());
    SDL_RaiseWindow(window_.get());
    if (editor_) {
        SDL_ShowWindow(editor_->handle());
        SDL_RaiseWindow(editor_->handle());
    }
}
void StatusWindow::target(const ModeTarget& target) {
    if (!target.app.empty()) {
        modes_.target = target;
    }
}
bool StatusWindow::wait_for_editor(int timeout) const {
    const bool animate = editor_ && editor_->animating();
    return SDL_WaitEventTimeout(nullptr, animate ? std::min(timeout, 16) : timeout) || animate;
}
bool StatusWindow::focused() const {
    return (editor_ && editor_->focused()) ||
           (SDL_GetWindowFlags(window_.get()) & SDL_WINDOW_INPUT_FOCUS) != 0;
}
bool StatusWindow::poll(bool ready, bool visible, bool raise, InputStatus input, Connection connection,
                        bool needs_access) {
    const auto tray_action = tray_ ? tray_->poll() : Tray::Action::None;
    if (tray_action == Tray::Action::Quit) {
        return false;
    }
    if (raise || tray_action == Tray::Action::Show || (hidden_ && !tray_ready())) {
        restore();
        raise = true;
    }
    const auto next = !ready ? State::Connecting : visible ? State::Visible : State::Ready;
    bool repaint = raise || state_ != next || input_ != input || connection_ != connection;
    connection_ = connection;
    if (needs_access_ != needs_access) {
        needs_access_ = needs_access;
        access_pressed_ = false;
        repaint = true;
    }
    if (app_ && language_ != app_->localization().tag()) {
        language_ = app_->localization().tag();
        sync_tray();
        repaint = true;
    }
    if (app_ && app_->desktop_save_error() != save_error_) {
        save_error_ = app_->desktop_save_error();
        retry_pressed_ = false;
        SDL_SetWindowSize(window_.get(), width, height());
        repaint = true;
    }
    input_ = input;
    state_ = next;
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        if (event.type == SDL_QUIT) {
            return false;
        }
        if (editor_) {
            editor_->event(event);
            // Establish a newly opened text field before draining the next
            // event in the same batch.
            if (event.type == SDL_MOUSEBUTTONUP && !editor_->tick()) {
                editor_.reset();
            }
        }
        if (app_ && (event.type == SDL_MOUSEBUTTONDOWN || event.type == SDL_MOUSEBUTTONUP) &&
            event.button.button == SDL_BUTTON_LEFT &&
            event.button.windowID == SDL_GetWindowID(window_.get())) {
            const bool inside = settings_button.contains(event.button.x, event.button.y);
            const bool retry =
                !save_error_.empty() && retry_button(help_).contains(event.button.x, event.button.y);
            const bool authorize =
                needs_access_ && access_button.contains(event.button.x, event.button.y);
            const bool toggle = companion_toggle.contains(event.button.x, event.button.y);
            const bool help = help_button.contains(event.button.x, event.button.y);
            if (event.type == SDL_MOUSEBUTTONDOWN) {
                access_pressed_ = authorize;
                pressed_ = inside;
                retry_pressed_ = retry;
                companion_pressed_ = toggle;
                help_pressed_ = help;
            } else if (std::exchange(access_pressed_, false) && authorize) {
                access_request_ = true;
            } else if (std::exchange(companion_pressed_, false) && toggle) {
                toggle_companion();
                repaint = true;
            } else if (std::exchange(help_pressed_, false) && help) {
                help_ = !help_;
                SDL_SetWindowSize(window_.get(), width, height());
                repaint = true;
            } else if (std::exchange(retry_pressed_, false) && retry) {
                app_->retry_desktop_save();
            } else if (std::exchange(pressed_, false) && inside) {
                if (editor_) {
                    SDL_RaiseWindow(editor_->handle());
                } else {
                    try {
                        editor_ = std::make_unique<SettingsWindow>(*app_, &modes_);
                    } catch (const std::exception&) {
                        app_->close_desktop_settings();
                    }
                }
            }
            continue;
        }
        if (event.type != SDL_WINDOWEVENT || event.window.windowID != SDL_GetWindowID(window_.get())) {
            continue;
        }
        switch (event.window.event) {
        case SDL_WINDOWEVENT_CLOSE:
            if (!companion_) {
                return false;
            }
            if (tray_ready()) {
                if (editor_) {
                    SDL_HideWindow(editor_->handle());
                }
                SDL_HideWindow(window_.get());
                hidden_ = true;
            } else {
                SDL_MinimizeWindow(window_.get());
            }
            break;
        case SDL_WINDOWEVENT_FOCUS_LOST:
            access_pressed_ = pressed_ = retry_pressed_ = companion_pressed_ = help_pressed_ = false;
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
    cairo_scale(cr, double(surface->w) / width, double(surface->h) / height());
    paint::source(cr, background);
    cairo_paint(cr);
    cairo_save(cr);
    cairo_translate(cr, 20, 18);
    app_icon::draw(cr);
    cairo_restore(cr);
    auto tr = [&](const char* key) {
        return app_ ? app_->localization().text(key) : english_text(ui(key));
    };
    auto text = [&](const std::string& message, Rect r, double size, Color color) {
        paint::label(cr, message, r, size, "Noto Sans, sans-serif", color, PANGO_ALIGN_LEFT);
    };
    text("Full Keyboard", {78, 15, 188, 27}, 19, ink);
    // The PC can request permission before connecting to either service.
    // The subtitle identifies the session. The badge reports input readiness.
    const auto subtitle = connection_ == Connection::RemotePlay ? "pc.connected-remote-play"
                          : connection_ == Connection::SteamVR  ? "pc.connected-steamvr"
                                                                : "pc.idle";
    const bool idle = connection_ == Connection::Idle && input_ == InputStatus::WaitingForVR;
    text(tr(subtitle), {78, 40, 188, 22}, 13, muted);
    const bool failed = input_ == InputStatus::Denied || input_ == InputStatus::Unsupported ||
                        input_ == InputStatus::NoFocus || input_ == InputStatus::Lost;
    const bool waiting = input_ != InputStatus::Ready;
    const auto status = failed                     ? "pc.unavailable"
                        : waiting                  ? "pc.waiting"
                        : state_ == State::Visible ? "pc.in-vr"
                        : state_ == State::Ready   ? "installer.stage.done"
                                                   : "pc.connecting";
    const auto tint = failed                                   ? Color{1, .66, .42}
                      : waiting || state_ == State::Connecting ? muted
                                                               : active;
    const double badge = 128;
    if (!idle) {
        fill(cr, {398 - badge, 26, badge, 28}, 14, paint::mix(background, tint, .10));
        fill(cr, {409 - badge, 36, 8, 8}, 4, tint);
        text(tr(status), {424 - badge, 27, badge - 32, 26}, 13, tint);
    }
    fill(cr, settings_button, 7, {.14, .24, .32});
    paint::label(cr, tr("tooltip.settings"), settings_button, 14, "Noto Sans, sans-serif", accent);
    fill(cr, {20, 77, 378, 1}, 0, {.21, .235, .27});
    const char* message = connection_ == Connection::RemotePlay || state_ == State::Visible ? "pc.focus"
                          : state_ == State::Ready ? "pc.open"
                                                   : "pc.connect-vr";
    switch (input_) {
    case InputStatus::WaitingForVR:
        message = !idle                                        ? "pc.connect-keyboard"
                  : companion_ && app_ && app_->sync_enabled() ? "pc.wait-play"
                                                               : "pc.start";
        break;
    case InputStatus::StartingVR:
        message = "pc.starting";
        break;
    case InputStatus::Permission:
        message = "pc.allow";
        break;
    case InputStatus::Connecting:
        message = "pc.connect-keyboard";
        break;
    case InputStatus::Denied:
        message = "pc.denied";
        break;
    case InputStatus::Unsupported:
        message = "pc.unsupported";
        break;
    case InputStatus::NoFocus:
        message = "pc.no-focus";
        break;
    case InputStatus::Lost:
        message = "pc.lost";
        break;
    default:
        break;
    }
    if (needs_access_) {
        fill(cr, access_button, 7, accent);
        paint::label(cr, tr("pc.authorize"), access_button, 14, "Noto Sans, sans-serif", background,
                     PANGO_ALIGN_CENTER, true);
    } else {
        paint::label(cr, tr(message), {20, 84, 260, 48}, 14, "Noto Sans, sans-serif", ink,
                     PANGO_ALIGN_LEFT, true);
    }
    fill(cr, {20, 139, 378, 1}, 0, {.21, .235, .27});
    fill(cr, {21, 159, 22, 22}, 5, companion_ ? accent : muted);
    if (companion_) {
        paint::source(cr, background);
        cairo_set_line_width(cr, 2.5);
        cairo_move_to(cr, 26, 170);
        cairo_line_to(cr, 30, 174);
        cairo_line_to(cr, 38, 165);
        cairo_stroke(cr);
    } else {
        fill(cr, {23, 161, 18, 18}, 3, background);
    }
    text(tr(save_failed_ ? "pc.error" : "pc.companion"), {54, 149, 290, 42}, 15,
         save_failed_ ? Color{1, .66, .42} : ink);
    fill(cr, help_button, 17, help_ ? accent : Color{.14, .24, .32});
    paint::label(cr, "?", help_button, 16, "Noto Sans, sans-serif", help_ ? background : accent);
    if (help_) {
        paint::label(cr, tr("pc.companion-help"), {21, 196, 376, help_height - 2}, 13,
                     "Noto Sans, sans-serif", muted, PANGO_ALIGN_LEFT, true);
    }
    if (app_ && !save_error_.empty()) {
        const auto retry = retry_button(help_);
        fill(cr, {20, retry.y - 11, 378, 1}, 0, {.21, .235, .27});
        paint::label(cr, save_error_, {20, retry.y - 7, 248, 54}, 13, "Noto Sans, sans-serif",
                     {1, .66, .42}, PANGO_ALIGN_LEFT, true);
        fill(cr, retry, 7, {.14, .24, .32});
        paint::label(cr, tr("installer.retry"), retry, 14, "Noto Sans, sans-serif", accent);
    }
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

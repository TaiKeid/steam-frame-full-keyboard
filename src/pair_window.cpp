// A short-lived Frame prompt, independent of keyboard visibility, focus,
// and native replacement. The private pipe is also its lifetime lease.
#include "app_icon.hpp"
#include "framekeyboard/localization.hpp"
#include "installer/artwork.hpp"
#include <SDL.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <memory>
#include <poll.h>
#include <string>
#include <unistd.h>

namespace {
using namespace framekeyboard;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr int width = 680, height = 352;
constexpr Rect cancel{230, 258, 220, 58};
enum class Answer { None, Decline };
Answer button(double x, double y) {
    return cancel.contains(x, y) ? Answer::Decline : Answer::None;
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
Surface draw(const std::string& code, const Localization& locale) {
    const auto profiles = load_profiles({}, {});
    const auto& theme = profiles.themes.at("graphite");
    Surface image(cairo_image_surface_create(CAIRO_FORMAT_RGB24, width, height), cairo_surface_destroy);
    installer::artwork::backdrop(image.get(), theme, width, height, height * .45);
    auto* cr = cairo_create(image.get());
    const auto font = locale.fonts();
    paint::label(cr, locale.text("sync.pair-title"), {0, 36, width, 46}, 32, font, theme.legend);
    paint::label(cr, locale.text("sync.pair-hint"), {20, 80, width - 40, 54}, 18, font,
                 paint::mix(theme.legend, theme.surface, .26), PANGO_ALIGN_CENTER, true);
    for (int i = 0; i < 6; ++i) {
        const Rect cell{112. + i * 74 + (i >= 3 ? 22 : 0), 142, 64, 80};
        paint::latched(cr, theme, cell, theme.radius);
        paint::label(cr, code.substr(i, 1), cell, 45, font, theme.latched_legend);
    }
    paint::cap(cr, theme, cancel, false, false, true);
    paint::label(cr, locale.text("button.cancel"), cancel, 20, font, theme.legend);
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
    bool open(cairo_surface_t* image, const Localization& locale) {
        // One regular Gamescope window, even with nested Plasma or VR running.
        if (std::getenv("GAMESCOPE_WAYLAND_DISPLAY") && std::getenv("DISPLAY")) {
            SDL_setenv("SDL_VIDEODRIVER", "x11", 1);
        }
        SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
        SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
        SDL_SetHint("SDL_APP_ID", "framekeyboard");
        if (SDL_Init(SDL_INIT_VIDEO) != 0) {
            return false;
        }
        window_ = SDL_CreateWindow(locale.text("sync.pair-title").c_str(), SDL_WINDOWPOS_CENTERED,
                                   SDL_WINDOWPOS_CENTERED, width, height, SDL_WINDOW_ALLOW_HIGHDPI);
        if (!window_) {
            return false;
        }
        app_icon::set_window(window_);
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

} // namespace
int main(int argc, char** argv) {
    Localization locale;
    locale.load({}, {});
    if (argc == 2 && std::string_view(argv[1]) == "--check") {
        locale.choose({}, "ja");
        SDL_setenv("SDL_VIDEODRIVER", "dummy", 1);
        unsetenv("GAMESCOPE_WAYLAND_DISPLAY");
        auto image = draw("012345", locale);
        Window w;
        if (!w.open(image.get(), locale)) {
            std::fputs(SDL_GetError(), stderr);
            return 1;
        }
        Press press;
        if (press.sample(false, 1, 340, 287) != Answer::None ||
            press.sample(true, 1, 340, 287) != Answer::None ||
            press.sample(false, 2, 340, 287) != Answer::None ||
            press.sample(false, 1, 130, 287) != Answer::None) {
            return 1;
        }
        for (auto type : {SDL_MOUSEBUTTONDOWN, SDL_MOUSEBUTTONUP}) {
            SDL_Event event{};
            event.type = type;
            event.button.button = SDL_BUTTON_LEFT;
            event.button.x = 340;
            event.button.y = 287;
            if (SDL_PushEvent(&event) != 1) {
                return 1;
            }
        }
        for (int i = 0; i < 5; i++) {
            if (w.poll() == Answer::Decline) {
                return 0;
            }
        }
        return 1;
    }
    if (argc != 1 || isatty(STDIN_FILENO)) {
        return 1;
    }
    std::string code(6, ' ');
    if (read(STDIN_FILENO, code.data(), code.size()) != 6 ||
        !std::all_of(code.begin(), code.end(), [](char c) { return c >= '0' && c <= '9'; })) {
        return 1;
    }
    const char* home = std::getenv("HOME");
    locale.choose(system_language(home ? home : ""));
    auto image = draw(code, locale);
    Window w;
    if (!w.open(image.get(), locale)) {
        return 1;
    }
    const auto start = Clock::now();
    while (Clock::now() - start < 180s) {
        pollfd parent{STDIN_FILENO, POLLIN, 0};
        if (poll(&parent, 1, 60) > 0 || w.poll() == Answer::Decline) {
            break;
        }
    }
    return 2;
}

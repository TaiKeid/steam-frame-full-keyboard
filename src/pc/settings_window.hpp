#pragma once
#include "framekeyboard/app.hpp"
#include <SDL.h>
namespace framekeyboard::pc {
class SettingsWindow {
  public:
    explicit SettingsWindow(App& app);
    bool focused() const;
    void event(const SDL_Event& event);
    bool tick();
    SDL_Window* handle() const { return window_.get(); }

  private:
    struct Hit {
        Rect rect;
        std::string id;
        ControlAction action{};
        bool operator==(const Hit&) const = default;
    };
    void draw();
    void draw_content(cairo_t* cr);
    void activate(const Hit& hit);
    std::optional<Hit> at(double x, double y) const;
    App& app_;
    std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)> window_{nullptr, SDL_DestroyWindow};
    std::unique_ptr<PanelRenderer> modal_renderer_;
    bool redraw_{true}, modal_{};
    std::string tab_{"languages"}, menu_;
    double offset_{}, limit_{}, next_paint_{};
    std::uint64_t revision_{};
    std::vector<Hit> hits_;
    std::optional<Hit> pressed_;
    int hover_{-1};
};
} // namespace framekeyboard::pc

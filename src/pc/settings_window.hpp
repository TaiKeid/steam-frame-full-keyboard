#pragma once
#include "framekeyboard/app.hpp"
#include "framekeyboard/key_sounds.hpp"
#include "unicode_mode.hpp"
#include <SDL.h>

namespace framekeyboard::pc {
class SettingsWindow {
  public:
    explicit SettingsWindow(App& app, ModeControls* modes = nullptr);
    ~SettingsWindow();
    bool focused() const;
    void event(const SDL_Event& event);
    bool tick();
    bool animating() const { return language_drag_.has_value() || release_.has_value(); }
    SDL_Window* handle() const { return window_.get(); }

  private:
    using Page = App::DesktopPage;
    struct Hit {
        Rect rect;
        std::string id;
        ControlAction action{};
        // Releasing a checkbox must not toggle a value changed since press.
        bool checked{};
        bool operator==(const Hit&) const = default;
    };
    struct Scroll {
        Rect bounds{}, thumb{};
        double offset{}, limit{};
        void move(double amount);
    };
    void draw();
    void draw_content(cairo_t*);
    void navigation(cairo_t*);
    void fields(cairo_t*, const SettingsCard&);
    void modes(cairo_t*);
    void languages(cairo_t*);
    using Languages = PanelView::LanguagesView;
    struct LanguageDrag {
        double x{}, y{}, last_tick{};
        std::string id, title, layout, main;
        std::vector<std::string> cycle;
        bool lifted{};
        std::optional<std::size_t> from;
    };
    struct Destination {
        bool main{}, remove{};
        std::optional<std::size_t> slot;
    };
    std::optional<LanguageDrag> language_drag_;
    void press_language(const Hit& item);
    bool drag_current(const Languages& data) const;
    Destination destination() const;
    void finish_language_drag();
    void drag_feedback(cairo_t* cr);
    void scroll_during_drag(double now);
    void cancel_drag();

    void themes(cairo_t*);
    void dialog(cairo_t*);
    void dropdown(cairo_t*, const SettingField&, Rect);
    void draw_menu(cairo_t*);
    void segment(cairo_t*, const SettingField&, Rect);
    void begin_list(cairo_t*, Scroll&, Rect, double);
    void end_list(cairo_t*, Scroll&);
    void activate(const Hit& hit);
    std::optional<Hit> at(double x, double y) const;
    bool hit(Rect r, std::string id, ControlAction action = {}, bool enabled = true,
             bool checked = false);
    void button(cairo_t*, Rect, const std::string& label, std::string id, ControlAction action = {},
                bool primary = false, bool enabled = true);
    void text_input(bool enabled);
    void submit_pairing();
    std::string pairing_, digits_;
    void key(SDL_Keycode);
    void page_change(Page next);
    void play_preview();
    App& app_;
    ModeControls* modes_{};
    ModeTarget last_target_;
    bool save_error_{};
    std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)> window_{nullptr, SDL_DestroyWindow};
    bool redraw_{true}, typing_{}, search_focus_{};
    Page page_{Page::Fields};
    std::string tab_{"languages"}, menu_, search_, hover_;
    Scroll body_, available_, cycle_, gallery_, choices_, dialog_rows_;
    std::vector<Scroll*> scrolls_;
    Scroll* drag_{};
    double grab_{}, mouse_x_{-1}, mouse_y_{-1};
    std::optional<Rect> clip_;
    std::optional<SettingField> dropdown_;
    Rect anchor_{};
    bool center_choice_{}, center_theme_{};
    int highlighted_{-1};
    std::uint64_t revision_{}, desktop_revision_{};
    std::vector<Hit> hits_;
    std::optional<Hit> pressed_;
    KeySounds sounds_{KeySounds::Output::Pc};
    std::optional<SoundPreview> release_;
    double release_at_{}, quiet_at_{};
};
} // namespace framekeyboard::pc

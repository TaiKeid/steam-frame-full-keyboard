#pragma once

#include "field.hpp"
#include "framekeyboard/app.hpp"
#include "sequence.hpp"
#include <cairo.h>
#include <map>
#include <memory>
#include <optional>

namespace framekeyboard::simulator {
// What a run starts with. Without a layout, language or theme the saved
// selection stays; with them it is applied and saved, as Settings would.
struct Setup {
    fs::path config_dir, data_dir, models_dir;
    std::optional<std::string> layout, language, theme;
    bool slow{};
    // Tests replace Japanese conversion; empty loads Anthy, as the keyboard does.
    JapaneseComposer::Factory japanese_converter;
    // The tour: each conversion's answer is in before the next step, so a
    // picture never catches one on its way (Options::wait_for_japanese).
    bool wait_for_japanese{};
};

// The simulator's window contents, without the window: the keyboard's own
// App typing into a TextField, drawn on one canvas with the field above the
// keyboard and the simulator's controls below it.
//
// Canvas coordinates are the keyboard texture's (panel_width x
// texture_height): the keyboard's case starts at y = popup_margin, and the
// field fills the margin above it, where only an open dropdown draws. A
// pointer counts as on the keyboard over the case or an open dropdown, as
// the VR panel's laser mask does; leaving it is the laser leaving the panel.
//
// The window system adapter (main.cpp) only converts its events to these
// calls and shows the canvas, so another platform needs only a new adapter.
class Simulator {
  public:
    static constexpr int width = panel_width, height = texture_height;
    // Pointer IDs: the mouse, the held second pointer (toggle_hold), and
    // touch screen fingers from first_finger up.
    static constexpr unsigned mouse = 0, held = 1, first_finger = 2;
    // Above the keyboard's messages, which show over the case as on the
    // headset (a card as tall as the focus tooltip, 60 px over the case).
    static constexpr Rect field_bounds{16, 12, panel_width - 32, popup_margin - 80};
    // Throws when the setup's layout, language or theme cannot be used.
    explicit Simulator(const Setup& setup);
    void pointer_down(unsigned pointer, double x, double y, double now);
    void pointer_move(unsigned pointer, double x, double y);
    void pointer_up(unsigned pointer, double x, double y);
    // The pointer is gone without a release, as when the window loses focus.
    void pointer_cancel(unsigned pointer);
    // The mouse left the window with its button up. Nothing outside the
    // window reaches the simulator's field, so only the hover ends: ↶ can
    // still bring a phrase back once the mouse is on the keys again, and
    // coming back over the field ends that chance, as leaving the keys does.
    void pointer_exit(unsigned pointer);
    // Presses the second pointer at (x, y) and keeps it there until the next
    // call releases it: a second hand holding Shift or a key, for a mouse.
    void toggle_hold(double x, double y, double now);
    void scroll(double x, double y, double dx, double dy);
    // Advances the keyboard and the field; true when the canvas changed.
    bool tick(double now);
    // Redraw everything on the next tick, as after the window was exposed.
    void invalidate() { redraw_ = true; }
    cairo_surface_t* canvas() const { return canvas_.get(); }
    bool quitting() const { return app_->quitting(); }
    // Ends input and saves pending settings, before the process exits.
    void shutdown();
    App& app() { return *app_; }
    TextField& field() { return field_; }
    FieldSink& sink() { return sink_; }
    std::optional<std::pair<double, double>> hold() const { return hold_; }
    static Rect slow_button();
    static Rect clear_button();
    static Rect sequence_bounds();
    static Rect sequence_button();
    bool sequence_focused() const { return sequence_focused_; }
    bool sequence_running() const { return replay_.has_value(); }
    const TextField& sequence_editor() const { return sequence_; }
    const std::string& sequence_status() const { return sequence_status_; }
    void sequence_text(const std::string& text);
    void sequence_paste(std::string text);
    void sequence_key(const std::string& key, bool shift, bool control, double now);
    bool start_sequence(double now);
    void cancel_sequence();
    void window_focus_lost();
    // App: <name> stands for another app taking the keys, going round a
    // fixed list of made-up apps: each another window and identity, with its
    // name from the simulator, never the computer's own files. Steam is
    // Steam's dashboard, which has none.
    static Rect app_button();
    void next_app();
    std::string app_label() const;

  private:
    struct Pointer {
        bool inside{};   // Last seen on the keyboard.
        bool on_close{}; // Pressed on the ×, which does nothing here.
    };
    bool on_close(double x, double y) const;
    bool on_keyboard(double x, double y) const;
    // The laser left the panel (vr.cpp, VREvent_FocusLeave).
    void leave(unsigned pointer);
    void press_outside(unsigned pointer, double x, double y);
    void compose();
    void draw_sequence(cairo_t* cr);
    std::optional<std::pair<double, double>> sequence_key_point(const std::string& action);
    void advance_sequence(double now);
    std::string locale() const;
    Profiles profiles_;
    TextField field_;
    FieldSink sink_{field_};
    std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)> canvas_;
    std::map<unsigned, Pointer> pointers_;
    std::optional<std::pair<double, double>> hold_;
    double field_scroll_{}; // Pixels of field text above its top edge.
    std::uint64_t drawn_revision_{~std::uint64_t{}};
    std::size_t app_entry_{}; // the App button's
    bool redraw_{true};
    TextField sequence_;
    bool sequence_focused_{};
    double sequence_scroll_{};
    std::string sequence_status_;
    static constexpr unsigned replay_pointer = ~0u, replay_shift_pointer = ~0u - 1;
    struct Replay {
        std::vector<SequenceKey> keys;
        Selection selection;
        Layout layout;
        std::size_t index{};
        double due{}, started{};
        std::optional<std::pair<double, double>> pressed, shift;
    };
    std::optional<Replay> replay_;
    // Last, so it is destroyed first: App's cleanup still sends to the sink.
    std::unique_ptr<App> app_;
};
} // namespace framekeyboard::simulator

#include "settings_window.hpp"
#include "settings_paint.hpp"
#include <algorithm>
#include <cmath>
#include <glib.h>
#include <stdexcept>

namespace framekeyboard::pc {
using namespace ui;
SettingsWindow::SettingsWindow(App& app, ModeControls* modes) : app_(app), modes_(modes) {
    window_.reset(SDL_CreateWindow(
        ("Full Keyboard · " + app_.localization().text("tooltip.settings")).c_str(),
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, width, height, SDL_WINDOW_ALLOW_HIGHDPI));
    if (!window_) {
        throw std::runtime_error("Cannot open Settings");
    }
    SDL_StopTextInput();
    app.show_desktop_settings();
    tick();
}
SettingsWindow::~SettingsWindow() {
    text_input(false);
}
bool SettingsWindow::focused() const {
    return SDL_GetWindowFlags(window_.get()) & SDL_WINDOW_INPUT_FOCUS;
}
void SettingsWindow::text_input(bool enabled) {
    if (enabled == typing_) {
        return;
    }
    typing_ = enabled;
    if (enabled) {
        SDL_StartTextInput();
    } else {
        SDL_StopTextInput();
    }
}
void SettingsWindow::page_change(Page next) {
    cancel_drag();
    hover_.clear();
    drag_ = nullptr;
    menu_.clear();
    search_focus_ = false;
    if (next == Page::Languages && page_ != Page::Confirm) {
        available_ = {};
        cycle_ = {};
        search_.clear();
    }
    if (next == Page::Themes) {
        gallery_ = {};
        center_theme_ = true;
    }
    if (next == Page::Confirm || next == Page::Address) {
        dialog_rows_ = {};
    }
    page_ = next;
    redraw_ = true;
}
bool SettingsWindow::tick() {
    if (!app_.desktop_settings_open()) {
        return false;
    }
    auto now = monotonic_seconds();
    if (release_ && now >= release_at_) {
        if (!app_.listening()) {
            sounds_.play(KeyFeedback::Release, release_->effect, release_->volume);
        }
        release_.reset();
    }
    if (quiet_at_ && now >= quiet_at_) {
        sounds_.set_awake(false);
        quiet_at_ = 0;
    }
    scroll_during_drag(now);
    const auto page = app_.desktop_page();
    if (page != page_) {
        page_change(page);
    }
    std::string pairing;
    if (page_ == Page::Fields && tab_ == "sync" && app_.panel_sync()) {
        pairing = app_.panel_sync()->pairing_field();
    }
    if (pairing != pairing_) {
        pairing_ = pairing;
        digits_.clear();
        if (!pairing_.empty()) {
            body_.offset = 0;
        }
        redraw_ = true;
    }
    // Enable the input method before a search-field click. The event handler
    // still accepts text only while the field actually owns focus.
    text_input(focused() && (page_ == Page::Address || page_ == Page::Languages ||
                             (!pairing_.empty() && pairing_ != "sync-reopen")));
    // Content updates (including sync, previews and download progress) are
    // not navigation. Keep a valid menu, scroll position and active page.
    if (app_.settings_fields().revision() != revision_ || app_.desktop_revision() != desktop_revision_) {
        redraw_ = true;
    }
    if (modes_ && modes_->target != last_target_) {
        last_target_ = modes_->target;
        if (tab_ == "applications") {
            redraw_ = true;
        }
    }
    if (redraw_) {
        draw();
    }
    return true;
}
void SettingsWindow::Scroll::move(double amount) {
    offset = std::clamp(offset + amount, 0., limit);
}
std::optional<SettingsWindow::Hit> SettingsWindow::at(double x, double y) const {
    for (auto& item : hits_) {
        if (item.rect.contains(x, y)) {
            return item;
        }
    }
    return {};
}
void SettingsWindow::submit_pairing() {
    if (pairing_ == "sync-reopen") {
        app_.desktop_settings_action({ControlKind::DeviceSync, 0, "retry"});
    } else if (!pairing_.empty() && digits_.size() == 6) {
        app_.desktop_settings_action({ControlKind::DeviceSync, 0, "pair " + digits_});
    }
    digits_.clear();
    redraw_ = true;
}
void SettingsWindow::key(SDL_Keycode k) {
    if (language_drag_) {
        if (k == SDLK_ESCAPE) {
            cancel_drag();
        }
        return;
    }
    if (k == SDLK_ESCAPE) {
        if (!pairing_.empty()) {
            digits_.clear();
            app_.desktop_settings_action({ControlKind::DeviceSync, 0, "cancel"});
        } else if (!menu_.empty()) {
            menu_.clear();
        } else if (search_focus_) {
            search_focus_ = false;
            search_.clear();
            available_.offset = 0;
        } else if (page_ != Page::Fields) {
            app_.back();
        } else {
            app_.close_desktop_settings();
        }
    } else if (!pairing_.empty()) {
        if (k == SDLK_BACKSPACE && !digits_.empty()) {
            digits_.pop_back();
        } else if (k == SDLK_RETURN || k == SDLK_KP_ENTER) {
            submit_pairing();
        }
    } else if (!menu_.empty() && dropdown_) {
        const auto& list = dropdown_->choices;
        if (k == SDLK_RETURN || k == SDLK_KP_ENTER) {
            if (highlighted_ >= 0 && highlighted_ < int(list.size()) && list[highlighted_].enabled) {
                auto a = dropdown_->action;
                a.value = list[highlighted_].id;
                menu_.clear();
                app_.desktop_settings_action(a);
            }
        } else if (k == SDLK_UP || k == SDLK_DOWN) {
            const int step = k == SDLK_UP ? -1 : 1;
            for (int i = highlighted_ + step; i >= 0 && i < int(list.size()); i += step) {
                if (list[i].enabled) {
                    highlighted_ = i;
                    center_choice_ = true;
                    break;
                }
            }
        }
    } else if (page_ == Page::Address) {
        std::string value;
        if (k == SDLK_LEFT) {
            value = "left";
        }
        if (k == SDLK_RIGHT) {
            value = "right";
        }
        if (k == SDLK_BACKSPACE) {
            value = "backspace";
        }
        if (k == SDLK_RETURN || k == SDLK_KP_ENTER) {
            value = "enter";
        }
        if (!value.empty()) {
            app_.desktop_settings_action({ControlKind::AddressKey, 0, value});
        }
    } else if (search_focus_ && k == SDLK_BACKSPACE && !search_.empty()) {
        search_.resize(static_cast<std::size_t>(g_utf8_prev_char(search_.data() + search_.size()) -
                                                search_.data()));
        available_.offset = 0;
    } else if (k == SDLK_PAGEDOWN || k == SDLK_PAGEUP) {
        for (auto* s : scrolls_) {
            if (s->bounds.contains(mouse_x_, mouse_y_) || scrolls_.size() == 1) {
                s->move(s->bounds.height * (k == SDLK_PAGEUP ? -1 : 1));
            }
        }
    }
    redraw_ = true;
}
void SettingsWindow::event(const SDL_Event& e) {
    if (!app_.desktop_settings_open()) {
        return;
    }
    const auto id = SDL_GetWindowID(window_.get());
    if (e.type == SDL_WINDOWEVENT && e.window.windowID == id) {
        if (e.window.event == SDL_WINDOWEVENT_CLOSE) {
            app_.close_desktop_settings();
        }
        if (e.window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
            cancel_drag();
            drag_ = nullptr;
            text_input(false);
        }
        redraw_ = true;
        return;
    }
    if (page_ != app_.desktop_page()) {
        cancel_drag();
        redraw_ = true;
        return;
    }
    if (e.type == SDL_KEYDOWN && e.key.windowID == id) {
        if (!e.key.repeat || e.key.keysym.sym == SDLK_BACKSPACE || e.key.keysym.sym == SDLK_UP ||
            e.key.keysym.sym == SDLK_DOWN) {
            key(e.key.keysym.sym);
        }
        return;
    }
    if (e.type == SDL_TEXTINPUT && e.text.windowID == id && typing_ && focused()) {
        if (page_ == Page::Address) {
            for (const char c : std::string_view(e.text.text)) {
                if (g_ascii_isalnum(c) || std::string_view(".-:/[]").find(c) != std::string_view::npos) {
                    app_.desktop_settings_action(
                        {ControlKind::AddressKey, 0, std::string(1, g_ascii_tolower(c))});
                }
            }
        } else if (!pairing_.empty() && pairing_ != "sync-reopen") {
            for (char c : std::string_view(e.text.text)) {
                if (c >= '0' && c <= '9' && digits_.size() < 6) {
                    digits_.push_back(c);
                }
            }
        } else if (search_focus_ && search_.size() < 128 && g_utf8_validate(e.text.text, -1, nullptr)) {
            search_ += e.text.text;
            available_.offset = 0;
        }
        redraw_ = true;
        return;
    }
    if (e.type == SDL_MOUSEWHEEL && e.wheel.windowID == id) {
        double dy = e.wheel.preciseY ? double(e.wheel.preciseY) : double(e.wheel.y);
        if (e.wheel.direction != SDL_MOUSEWHEEL_FLIPPED) {
            dy = -dy;
        }
        for (auto* s : scrolls_) {
            if (s->bounds.contains(mouse_x_, mouse_y_) || scrolls_.size() == 1) {
                s->move(dy * 44.);
                break;
            }
        }
        if (!language_drag_ || !language_drag_->lifted) {
            cancel_drag();
        }
        hover_.clear();
        redraw_ = true;
        return;
    }
    if (e.type == SDL_MOUSEMOTION && e.motion.windowID == id) {
        mouse_x_ = e.motion.x;
        mouse_y_ = e.motion.y;
        if (drag_) {
            const auto& s = *drag_;
            const double distance = s.bounds.height - s.thumb.height;
            if (distance > 0) {
                drag_->offset =
                    std::clamp((mouse_y_ - s.bounds.y - grab_) * s.limit / distance, 0., s.limit);
            }
            redraw_ = true;
            return;
        }
        if (language_drag_) {
            auto& d = *language_drag_;
            if (d.lifted || std::hypot(mouse_x_ - d.x, mouse_y_ - d.y) >= 6) {
                if (!d.lifted) {
                    d.last_tick = monotonic_seconds();
                }
                d.lifted = true;
                pressed_.reset();
                hover_.clear();
                redraw_ = true;
                return;
            }
        }
        auto item = at(mouse_x_, mouse_y_);
        auto over = item ? item->id : "";
        if (hover_ != over) {
            hover_ = over;
            redraw_ = true;
        }
        return;
    }
    if ((e.type != SDL_MOUSEBUTTONDOWN && e.type != SDL_MOUSEBUTTONUP) || e.button.windowID != id ||
        e.button.button != SDL_BUTTON_LEFT) {
        return;
    }
    mouse_x_ = e.button.x;
    mouse_y_ = e.button.y;
    const bool down = e.type == SDL_MOUSEBUTTONDOWN;
    if (!down && language_drag_) {
        if (language_drag_->lifted) {
            finish_language_drag();
            return;
        }
        language_drag_.reset();
    }
    if (!down && drag_) {
        drag_ = nullptr;
        return;
    }
    // Re-evaluate the release against the new enabled state, target and
    // command. An old Download press must never become a Delete.
    if (redraw_ || revision_ != app_.settings_fields().revision() ||
        desktop_revision_ != app_.desktop_revision()) {
        draw();
    }
    const auto item = at(mouse_x_, mouse_y_);
    if (down) {
        cancel_drag();
        for (auto* s : scrolls_) {
            if (s->limit > 0 && s->thumb.contains(mouse_x_, mouse_y_)) {
                drag_ = s;
                grab_ = mouse_y_ - s->thumb.y;
                return;
            }
        }
        if (!menu_.empty() && !item) {
            menu_.clear();
            redraw_ = true;
            return;
        }
        search_focus_ = item && item->id == "search";
        pressed_ = item;
        if (item && page_ == Page::Languages) {
            press_language(*item);
        }
    } else if (item && pressed_ == item) {
        activate(*item);
        hover_.clear();
    }
    if (!down) {
        pressed_.reset();
    }
    redraw_ = true;
}
void SettingsWindow::play_preview() {
    auto sound = app_.take_sound_preview();
    if (!sound) {
        return;
    }
    sounds_.set_awake(true);
    const double now = monotonic_seconds();
    if (sound->press) {
        sounds_.play(KeyFeedback::Press, sound->effect, sound->volume);
    }
    if (sound->release) {
        release_ = sound;
        release_at_ = now + (sound->press ? .14 : 0.);
    } else {
        release_.reset();
    }
    quiet_at_ = now + .7;
}
void SettingsWindow::activate(const Hit& item) {
    const auto& id = item.id;
    if (id == "close") {
        app_.close_desktop_settings();
    } else if (id == "back") {
        app_.back();
    } else if (id == "pair") {
        submit_pairing();
    } else if (id == "search") {
        search_focus_ = true;
    } else if (id == "clear-search") {
        search_.clear();
        available_.offset = 0;
        search_focus_ = true;
    } else if (id.starts_with("tab/")) {
        if (page_ == Page::Languages || page_ == Page::Themes) {
            app_.back();
        }
        tab_ = id.substr(4);
        body_.offset = 0;
        menu_.clear();
    } else if (id.starts_with("list/")) {
        menu_ = id.substr(5);
        center_choice_ = true;
        highlighted_ = -1;
        choices_.offset = 0;
    } else if (id == "ctrl-shift-u" && modes_ && modes_->set_ctrl_shift_u) {
        const bool enabled = !modes_->ctrl_shift_u;
        save_error_ = !modes_->set_ctrl_shift_u(enabled);
        if (!save_error_) {
            modes_->ctrl_shift_u = enabled;
            if (modes_->target.mode == UnicodeMode::Automatic) {
                modes_->target.compatibility = enabled;
            }
        }
    } else if (id.starts_with("mode/") && modes_ && modes_->set) {
        const auto& app = item.action.value;
        auto mode = static_cast<UnicodeMode>(item.action.index);
        save_error_ = !modes_->set(app, mode);
        if (!save_error_ && modes_->target.app == app) {
            modes_->target.mode = mode;
            modes_->target.compatibility = mode == UnicodeMode::Compatibility ||
                                           (mode == UnicodeMode::Automatic && modes_->ctrl_shift_u);
        }
    } else if (id.starts_with("cycle/")) {
        auto edit = id.starts_with("cycle/main/")   ? App::CycleEdit::MakeMain
                    : id.starts_with("cycle/up/")   ? App::CycleEdit::Earlier
                    : id.starts_with("cycle/down/") ? App::CycleEdit::Later
                                                    : App::CycleEdit::Remove;
        app_.desktop_edit_cycle(static_cast<std::size_t>(item.action.index), edit);
        if (edit == App::CycleEdit::Earlier) {
            cycle_.move(-64);
        }
        if (edit == App::CycleEdit::Later) {
            cycle_.move(64);
        }
    } else {
        menu_.clear();
        if (item.action.kind == ControlKind::LanguagesLayout) {
            available_.offset = 0;
        }
        app_.desktop_settings_action(item.action);
        if (item.action.kind == ControlKind::ChooseHapticEffect ||
            item.action.kind == ControlKind::ChooseHapticVolume) {
            play_preview();
        }
    }
}
bool SettingsWindow::hit(Rect r, std::string id, ControlAction action, bool enabled) {
    if (!enabled) {
        return false;
    }
    if (clip_) {
        double top_edge = std::max(r.y, clip_->y);
        r.height = std::min(r.y + r.height, clip_->y + clip_->height) - top_edge;
        if (r.height <= 0) {
            return false;
        }
        r.y = top_edge;
    }
    hits_.push_back({r, std::move(id), std::move(action)});
    return hits_.back().id == hover_;
}
void SettingsWindow::button(cairo_t* cr, Rect r, const std::string& name, std::string id,
                            ControlAction action, bool primary, bool enabled) {
    bool over = hit(r, std::move(id), std::move(action), enabled);
    fill(cr, r,
         primary && enabled ? (over ? paint::mix(accent, ink, .22) : accent)
         : over             ? hover
                            : box,
         8);
    label(cr, name, {r.x + 5, r.y, r.width - 10, r.height}, 15,
          !enabled  ? dim
          : primary ? background
                    : ink,
          PANGO_ALIGN_CENTER);
}
void SettingsWindow::begin_list(cairo_t* cr, Scroll& s, Rect bounds, double total) {
    s.bounds = bounds;
    s.limit = std::max(0., total - bounds.height);
    s.move(0);
    scrolls_.push_back(&s);
    clip_ = bounds;
    cairo_save(cr);
    cairo_rectangle(cr, bounds.x, bounds.y, bounds.width, bounds.height);
    cairo_clip(cr);
}
void SettingsWindow::end_list(cairo_t* cr, Scroll& s) {
    cairo_restore(cr);
    clip_.reset();
    if (!s.limit) {
        s.thumb = {};
        return;
    }
    auto r = s.bounds;
    double length = std::max(32., r.height * r.height / (r.height + s.limit));
    double y = r.y + s.offset / s.limit * (r.height - length);
    s.thumb = {r.x + r.width - 12, y, 12, length};
    fill(cr, {s.thumb.x + 4, y, 5, length}, drag_ == &s ? accent : Color{.30, .34, .40}, 2.5);
}
void SettingsWindow::dropdown(cairo_t* cr, const SettingField& f, Rect r) {
    const bool open = menu_ == f.id;
    if (open && f.enabled && !f.choices.empty()) {
        anchor_ = r;
        dropdown_ = f;
    }
    std::string value = f.value;
    for (auto& c : f.choices) {
        if (c.id == f.value) {
            value = c.name.empty() ? c.id : c.name;
        }
    }
    const bool over = hit(r, "list/" + f.id, {}, f.enabled && !f.choices.empty());
    fill(cr, r, well, 7);
    if (open || over) {
        outline(cr, r, open ? accent : line, 7);
    }
    label(cr, value, {r.x + 13, r.y, r.width - 55, r.height}, 14, f.enabled ? ink : dim);
    arrow(cr, r.x + r.width - 20, r.y + r.height / 2, open, f.enabled ? accent : dim);
}
void SettingsWindow::draw_menu(cairo_t* cr) {
    if (!dropdown_) {
        menu_.clear();
        return;
    }
    const auto& f = *dropdown_;
    const int count = static_cast<int>(f.choices.size());
    if (highlighted_ < 0 || highlighted_ >= count) {
        highlighted_ = 0;
        for (int i = 0; i < count; i++) {
            if (f.choices[i].id == f.value) {
                highlighted_ = i;
            }
        }
    }
    constexpr double step = 39;
    const double below = height - anchor_.y - anchor_.height - 24, above = anchor_.y - 24;
    const double list_h =
        std::min({double(count), 8., std::floor(std::max(below, above) / step)}) * step;
    const double w = std::max(300., anchor_.width);
    const Rect box_rect{anchor_.x + anchor_.width - w,
                        below >= list_h ? anchor_.y + anchor_.height + 5 : anchor_.y - list_h - 17, w,
                        list_h + 12};
    cairo_save(cr);
    for (int i = 10; i > 0; --i) {
        paint::rounded(
            cr, {box_rect.x - i, box_rect.y + 4 - i, box_rect.width + 2 * i, box_rect.height + 2 * i},
            10 + i);
        cairo_set_source_rgba(cr, 0, 0, 0, .045);
        cairo_fill(cr);
    }
    cairo_restore(cr);
    fill(cr, box_rect, side, 10);
    outline(cr, box_rect, line, 10);
    // While the menu is open the first outside click only dismisses it.
    hits_.clear();
    scrolls_.clear();
    if (center_choice_) {
        choices_.offset = std::round((highlighted_ - std::floor(list_h / step / 2)) * step);
        center_choice_ = false;
    }
    begin_list(cr, choices_, {box_rect.x, box_rect.y + 6, w, list_h}, count * step);
    for (int i = 0; i < count; ++i) {
        const auto& c = f.choices[i];
        Rect r{box_rect.x + 6, box_rect.y + 6 + i * step - choices_.offset, w - 19, step - 1};
        if (r.y + r.height < clip_->y || r.y > clip_->y + clip_->height) {
            continue;
        }
        auto a = f.action;
        a.value = c.id;
        const bool over = hit(r, "option/" + c.id, a, c.enabled);
        bool active = c.id == f.value;
        if (over || active || i == highlighted_) {
            fill(cr, r, over ? hover : active ? selected : box, 6);
        }
        if (active) {
            label(cr, "✓", {r.x + 6, r.y, 19, r.height}, 15, accent);
        }
        label(cr, c.name.empty() ? c.id : c.name, {r.x + 30, r.y, r.width - 39, r.height}, 14,
              !c.enabled ? dim
              : active   ? accent
                         : ink);
    }
    end_list(cr, choices_);
}
void SettingsWindow::segment(cairo_t* cr, const SettingField& f, Rect r) {
    if (f.choices.empty()) {
        return;
    }
    const auto& theme = app_.shown_theme();
    const int n = static_cast<int>(f.choices.size());
    const double w = r.width / n;
    for (int i = 0; i < n; ++i) {
        const auto& c = f.choices[i];
        Control control{f.id + "/" + c.id, c.name, {r.x + w * i, r.y, w, r.height},
                        c.id == f.value,   c.icon, ControlStyle::Segment};
        control.action = {f.action.kind, i, c.id};
        control.segments = n;
        control.enabled = f.enabled && c.enabled;
        bool over = hit(control.bounds, control.id, control.action, control.enabled);
        const auto color =
            control.enabled ? (control.selected ? theme.latched_legend : theme.legend) : dim;
        paint::segment(cr, theme, control, over, color, "Noto Sans, sans-serif");
    }
}
void SettingsWindow::fields(cairo_t* cr, const SettingsCard& card) {
    auto row_height = [](const SettingField& f) {
        return f.note.empty() && f.style != ControlStyle::Note ? 66. : 93.;
    };
    double total = 14;
    for (auto& f : card.fields) {
        total += row_height(f);
    }
    begin_list(cr, body_, {232, top, 724, bottom - top}, total);
    double y = top + 8 - body_.offset;
    for (const auto& f : card.fields) {
        const auto step = row_height(f);
        double x = f.child ? 275 : 256;
        Rect r{x, y, 931 - x, step - 7};
        y += step;
        if (r.y > bottom || r.y + r.height < top) {
            continue;
        }
        if (!pairing_.empty() && f.id == pairing_) {
            const bool reopen = pairing_ == "sync-reopen";
            fill(cr, r, box, 10);
            label(cr, app_.localization().text(reopen ? "sync.new-code" : "sync.pair-code"),
                  {x + 18, r.y, 255, r.height}, 16);
            if (!reopen) {
                for (std::size_t i = 0; i < 6; ++i) {
                    Rect cell{526. + static_cast<double>(i) * 38 + (i >= 3 ? 10 : 0), r.y + 8, 32, 43};
                    fill(cr, cell, well, 6);
                    if (i < digits_.size()) {
                        label(cr, digits_.substr(i, 1), cell, 21, ink, PANGO_ALIGN_CENTER);
                    } else if (i == digits_.size() && focused()) {
                        outline(cr, cell, accent, 6);
                    }
                }
            }
            button(cr, {784, r.y + 9, 128, 41}, app_.localization().text("sync.pair"), "pair", {}, true,
                   reopen || digits_.size() == 6);
            continue;
        }
        bool note = f.style == ControlStyle::Note;
        bool check = f.style == ControlStyle::Checkbox;
        bool single =
            check || f.style == ControlStyle::Button || f.style == ControlStyle::TextField || f.pops;
        bool over = single && hit(r, "field/" + f.id, f.action, f.enabled);
        fill(cr, r, over ? hover : box, 10);
        if (f.child) {
            fill(cr, {259, r.y + 8, 2, r.height - 16}, line, 1);
        }
        auto color = f.enabled ? ink : dim;
        if (note) {
            label(cr, f.label.empty() ? f.value : f.label,
                  {x + 18, r.y + 8, r.width - 36, r.height - 16}, 14, f.plain ? dim : warning);
            continue;
        }
        if (f.label.empty()) {
            label(cr, f.value, r, 16, f.enabled ? accent : dim, PANGO_ALIGN_CENTER);
            continue;
        }
        const double title_width = r.width - (check ? 106. : 316.);
        label(cr, f.label, {x + 18, r.y + 6, title_width, f.note.empty() ? r.height - 12 : 30}, 16,
              color);
        if (!f.note.empty()) {
            label(cr, f.note, {x + 18, r.y + 36, title_width, 42}, 13, dim);
        }
        Rect selector{655, r.y + (r.height - 40) / 2, 257, 40};
        if (check) {
            const double cy = r.y + r.height / 2;
            fill(cr, {861, cy - 12, 46, 24}, f.checked ? accent : line, 12);
            fill(cr, {f.checked ? 886. : 864., cy - 9, 18, 18}, f.checked ? background : ink, 9);
        } else if (f.style == ControlStyle::Segment) {
            segment(cr, f, selector);
        } else if (f.style == ControlStyle::Dropdown && !f.pops) {
            dropdown(cr, f, selector);
        } else {
            std::string value = f.value;
            for (auto& c : f.choices) {
                if (c.id == f.value) {
                    value = c.name.empty() ? c.id : c.name;
                }
            }
            fill(cr, selector, well, 7);
            label(cr, value, {selector.x + 14, selector.y, selector.width - 48, selector.height}, 14,
                  f.enabled ? accent : dim);
            if (f.pops || f.style == ControlStyle::TextField) {
                label(cr, "›", {882, selector.y, 18, 40}, 21, dim);
            }
            if (f.action.kind == ControlKind::ModelCancel) {
                if (auto progress = app_.desktop_download_progress(); progress && *progress >= 0) {
                    fill(cr, {x + 18, r.y + r.height - 8, r.width - 36, 4}, line, 2);
                    fill(cr,
                         {x + 18, r.y + r.height - 8, (r.width - 36) * std::clamp(*progress, 0., 1.), 4},
                         accent, 2);
                }
            }
        }
    }
    end_list(cr, body_);
}
void SettingsWindow::navigation(cairo_t* cr) {
    fill(cr, {0, 0, 231, height}, side);
    label(cr, "Full Keyboard", {24, 23, 188, 29}, 21);
    label(cr, "STEAMVR   /   PC", {25, 50, 170, 21}, 12, accent);
    const SettingsCard* card = nullptr;
    double pos = top + 7;
    auto tab = [&](const std::string& id, const std::string& name) {
        Rect r{13, pos, 205, 45};
        bool over = hit(r, "tab/" + id);
        const bool active = tab_ == id;
        if (active || over) {
            fill(cr, r, active ? selected : hover, 9);
        }
        if (active) {
            fill(cr, {13, pos + 12, 3, 21}, accent, 1);
        }
        label(cr, name, {32, pos, 174, 45}, 16, active ? accent : ink);
        pos += 51;
    };
    for (auto& c : app_.settings_fields().cards()) {
        if (tab_ == c.id) {
            card = &c;
        }
        tab(c.id, c.title);
    }
    fill(cr, {24, pos + 10, 181, 1}, line);
    label(cr, app_.localization().text("setting.dictation.pc"), {30, pos + 20, 169, 25}, 12, dim);
    pos += 52;
    tab("applications", app_.localization().text("pc.modes"));
    fill(cr, {231, top - 4, 729, 1}, line);
    fill(cr, {231, bottom + 3, 729, 1}, line);
    const bool picker = page_ == Page::Languages || page_ == Page::Themes;
    if (picker) {
        button(cr, {256, 23, 46, 44}, "←", "back");
    }
    if (page_ == Page::Languages) {
        languages(cr);
    } else if (page_ == Page::Themes) {
        themes(cr);
    } else if (tab_ == "applications") {
        modes(cr);
    } else if (card) {
        label(cr, card->title, {263, 21, 638, 50}, 24);
        if (card->id == "sync" && app_.panel_sync()) {
            fields(cr, app_.panel_sync()->card());
        } else {
            fields(cr, *card);
        }
    }
    button(cr, {257, 591, 155, 40}, app_.localization().text("pc.reload"), "reload",
           {ControlKind::Reload});
    button(cr, {683, 591, 118, 40}, app_.localization().text("button.cancel"), "close");
    button(cr, {813, 591, 118, 40}, app_.localization().text("pc.apply"), "apply", {ControlKind::Apply},
           true, app_.desktop_apply_enabled());
}
void SettingsWindow::draw_content(cairo_t* cr) {
    hits_.clear();
    scrolls_.clear();
    dropdown_.reset();
    clip_.reset();
    revision_ = app_.settings_fields().revision();
    desktop_revision_ = app_.desktop_revision();
    fill(cr, {0, 0, width, height}, background);
    navigation(cr);
    if (language_drag_ && language_drag_->lifted) {
        drag_feedback(cr);
    }
    if (page_ == Page::Confirm || page_ == Page::Address) {
        dialog(cr);
    } else if (!menu_.empty()) {
        draw_menu(cr);
    }
}
void SettingsWindow::draw() {
    auto* surface = SDL_GetWindowSurface(window_.get());
    if (!surface || !surface->w || !surface->h) {
        return;
    }
    std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)> data(
        cairo_image_surface_create(CAIRO_FORMAT_ARGB32, surface->w, surface->h), cairo_surface_destroy);
    auto* cr = cairo_create(data.get());
    cairo_scale(cr, double(surface->w) / width, double(surface->h) / height);
    draw_content(cr);
    cairo_destroy(cr);
    cairo_surface_flush(data.get());
    if (SDL_LockSurface(surface) == 0) {
        const int result = SDL_ConvertPixels(surface->w, surface->h, SDL_PIXELFORMAT_ARGB8888,
                                             cairo_image_surface_get_data(data.get()),
                                             cairo_image_surface_get_stride(data.get()),
                                             surface->format->format, surface->pixels, surface->pitch);
        SDL_UnlockSurface(surface);
        if (result == 0) {
            SDL_UpdateWindowSurface(window_.get());
        }
    }
    redraw_ = false;
}
} // namespace framekeyboard::pc

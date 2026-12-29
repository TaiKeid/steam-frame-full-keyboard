#include "settings_window.hpp"
#include "framekeyboard/paint.hpp"
#include <algorithm>
#include <stdexcept>
namespace framekeyboard::pc {
namespace {
constexpr int width = 960, height = 650;
constexpr double top = 91, bottom = 571;
constexpr double zoom = double(width) / panel_width, y0 = (height - panel_height * zoom) / 2.;
constexpr Color background{.077, .087, .108}, side{.105, .118, .145}, box{.133, .15, .18},
    hover{.19, .223, .27}, line{.21, .23, .275}, ink{.946, .961, .984}, dim{.66, .71, .78},
    accent{.40, .79, 1}, accent_darker{.13, .249, .34};
void fill(cairo_t* cr, Rect rect, Color color, double radius = 0) {
    if (radius) {
        paint::rounded(cr, rect, radius);
    } else {
        cairo_rectangle(cr, rect.x, rect.y, rect.width, rect.height);
    }
    paint::source(cr, color);
    cairo_fill(cr);
}
void label(cairo_t* cr, const std::string& name, Rect r, double size = 15, Color color = ink,
           PangoAlignment align = PANGO_ALIGN_LEFT) {
    paint::label(cr, name, r, size, "Noto Sans, sans-serif", color, align, true);
}
} // namespace
SettingsWindow::SettingsWindow(App& app) : app_(app) {
    window_.reset(SDL_CreateWindow("Full Keyboard Settings", SDL_WINDOWPOS_CENTERED,
                                   SDL_WINDOWPOS_CENTERED, width, height, SDL_WINDOW_ALLOW_HIGHDPI));
    if (!window_) {
        throw std::runtime_error("Cannot open Settings");
    }
    SDL_StopTextInput();
    app.show_desktop_settings();
    draw();
}
bool SettingsWindow::focused() const {
    return SDL_GetWindowFlags(window_.get()) & SDL_WINDOW_INPUT_FOCUS;
}
bool SettingsWindow::tick() {
    if (!app_.desktop_settings_open()) {
        return false;
    }
    const bool modal = app_.desktop_modal();
    if (app_.settings_fields().revision() != revision_ || modal != modal_) {
        pressed_.reset();
        menu_.clear();
        redraw_ = true;
    }
    if (redraw_ || (modal && monotonic_seconds() >= next_paint_)) {
        draw();
    }
    return true;
}
std::optional<SettingsWindow::Hit> SettingsWindow::at(double x, double y) const {
    for (auto& hit : hits_) {
        if (hit.rect.contains(x, y)) {
            return hit;
        }
    }
    return {};
}
void SettingsWindow::event(const SDL_Event& e) {
    if (!app_.desktop_settings_open()) {
        return;
    }
    const auto id = SDL_GetWindowID(window_.get());
    const auto close = [&] { app_.close_desktop_settings(); };
    if (e.type == SDL_WINDOWEVENT && e.window.windowID == id) {
        if (e.window.event == SDL_WINDOWEVENT_CLOSE) {
            close();
        }
        if (e.window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
            app_.desktop_modal_pointer(App::DesktopPointer::Cancel, 0, 0);
            pressed_.reset();
        }
        redraw_ = true;
        return;
    }
    if (e.type == SDL_KEYDOWN && e.key.windowID == id && !e.key.repeat &&
        e.key.keysym.sym == SDLK_ESCAPE) {
        if (!menu_.empty()) {
            menu_.clear();
            offset_ = 0;
        } else if (app_.desktop_modal()) {
            app_.back();
        } else {
            close();
        }
        redraw_ = true;
        return;
    }
    if (e.type == SDL_MOUSEWHEEL && e.wheel.windowID == id) {
        int x, y;
        SDL_GetMouseState(&x, &y);
        double dy = e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? e.wheel.preciseY : -e.wheel.preciseY;
        if (!dy) {
            dy = -e.wheel.y;
        }
        if (modal_) {
            app_.desktop_modal_pointer(App::DesktopPointer::Scroll, x / zoom, (y - y0) / zoom, dy);
        } else {
            offset_ = std::clamp(offset_ + dy * 44., 0., limit_);
        }
        pressed_.reset();
        redraw_ = true;
        return;
    }
    if (e.type == SDL_MOUSEMOTION && e.motion.windowID == id) {
        if (modal_) {
            app_.desktop_modal_pointer(App::DesktopPointer::Move, e.motion.x / zoom,
                                       (e.motion.y - y0) / zoom);
        }
        int over = -1;
        for (std::size_t i = 0; i < hits_.size(); ++i) {
            if (hits_[i].rect.contains(e.motion.x, e.motion.y)) {
                over = int(i);
                break;
            }
        }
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
    if (revision_ != app_.settings_fields().revision() || modal_ != app_.desktop_modal()) {
        pressed_.reset();
        redraw_ = true;
        return;
    }
    const double x = e.button.x, y = e.button.y;
    auto hit = at(x, y);
    const bool down = e.type == SDL_MOUSEBUTTONDOWN;
    const bool dragged =
        modal_ && app_.desktop_modal_pointer(down ? App::DesktopPointer::Down : App::DesktopPointer::Up,
                                             x / zoom, (y - y0) / zoom);
    if (down) {
        pressed_ = hit;
    } else if (!dragged && hit && hit == pressed_) {
        activate(*hit);
    }
    if (!down) {
        pressed_.reset();
    }
    redraw_ = true;
}
void SettingsWindow::activate(const Hit& hit) {
    if (hit.id == "close") {
        app_.close_desktop_settings();
    } else if (hit.id == "back") {
        menu_.clear();
        offset_ = 0;
    } else if (hit.id.starts_with("tab/")) {
        tab_ = hit.id.substr(4);
        menu_.clear();
        offset_ = 0;
    } else if (hit.id.starts_with("list/")) {
        menu_ = hit.id.substr(5);
        offset_ = 0;
    } else {
        if (!menu_.empty()) {
            menu_.clear();
            offset_ = 0;
        }
        app_.desktop_settings_action(hit.action);
    }
}
void SettingsWindow::draw_content(cairo_t* cr) {
    hits_.clear();
    const auto& cards = app_.settings_fields().cards();
    revision_ = app_.settings_fields().revision();
    modal_ = app_.desktop_modal();
    fill(cr, {0, 0, width, height}, background);
    if (modal_) {
        if (!modal_renderer_) {
            modal_renderer_ = std::make_unique<PanelRenderer>();
        }
        auto view = app_.desktop_modal_view();
        modal_renderer_->paint(view, monotonic_seconds());
        auto prefix = view.modal_prefix();
        if (!prefix.empty()) {
            for (auto& c : view.controls) {
                if (!c.enabled || !c.id.starts_with(prefix)) {
                    continue;
                }
                auto r = c.bounds;
                if (c.clip) {
                    auto t = std::max(r.y, c.clip->y);
                    r.height = std::min(r.y + r.height, c.clip->y + c.clip->height) - t;
                    r.y = t;
                    if (r.height <= 0) {
                        continue;
                    }
                }
                hits_.push_back(
                    {{r.x * zoom, y0 + r.y * zoom, r.width * zoom, r.height * zoom}, c.id, c.action});
            }
        }
        cairo_save(cr);
        cairo_translate(cr, 0, y0 - popup_margin * zoom);
        cairo_scale(cr, zoom, zoom);
        cairo_set_source_surface(cr, modal_renderer_->surface(), 0, 0);
        cairo_paint(cr);
        cairo_restore(cr);
        label(cr, "Esc    Back", {28, 584, 300, 34}, 14, dim);
        return;
    }
    modal_renderer_.reset();
    auto hit = [&](Rect r, std::string id, ControlAction action = ControlAction{}) {
        const bool over = int(hits_.size()) == hover_;
        hits_.push_back({r, std::move(id), std::move(action)});
        return over;
    };
    fill(cr, {0, 0, 231, height}, side);
    label(cr, "Full Keyboard", {24, 23, 188, 29}, 21);
    label(cr, "STEAMVR   /   PC", {25, 50, 170, 21}, 12, accent);
    const SettingsCard* card = nullptr;
    double pos = top + 7;
    for (auto& c : cards) {
        Rect r{13, pos, 205, 45};
        bool over = hit(r, "tab/" + c.id);
        bool selected = c.id == tab_;
        if (selected) {
            card = &c;
        }
        if (selected || over) {
            fill(cr, r, selected ? accent_darker : hover, 9);
        }
        if (selected) {
            fill(cr, {13, pos + 12, 3, 21}, accent, 1);
        }
        label(cr, c.title, {32, pos, 174, 45}, 16, selected ? accent : ink);
        pos += 51;
    }
    if (!card) {
        return;
    }
    const SettingField* menu = nullptr;
    for (auto& f : card->fields) {
        if (f.id == menu_) {
            menu = &f;
        }
    }
    if (!menu) {
        menu_.clear();
    }
    if (menu) {
        Rect r{260, 24, 44, 42};
        fill(cr, r, hit(r, "back") ? hover : box, 8);
        label(cr, "←", r, 22, ink, PANGO_ALIGN_CENTER);
    }
    label(cr, menu ? menu->label : card->title, {menu ? 320. : 263., 21, 590, 50}, 24);
    fill(cr, {231, top - 4, 729, 1}, line);
    auto row_height = [](const SettingField& f) {
        return f.note.empty() && f.style != ControlStyle::Note ? 66. : 93.;
    };
    double total = 14;
    if (menu) {
        total += menu->choices.size() * 51.;
    } else {
        for (auto& f : card->fields) {
            total += row_height(f);
        }
    }
    limit_ = std::max(0., total - (bottom - top));
    offset_ = std::min(offset_, limit_);
    cairo_save(cr);
    cairo_rectangle(cr, 232, top, 727, bottom - top);
    cairo_clip(cr);
    double y = top + 8 - offset_;
    auto row_hit = [&](Rect r, std::string id, ControlAction a) {
        if (r.y >= bottom || r.y + r.height <= top) {
            return false;
        }
        const double t = std::max(r.y, top);
        r.height = std::min(r.y + r.height, bottom) - t;
        r.y = t;
        return hit(r, id, a);
    };
    if (menu) {
        for (auto& c : menu->choices) {
            Rect r{256, y, 675, 46};
            y += 51;
            if (r.y > bottom || r.y + r.height < top) {
                continue;
            }
            auto a = menu->action;
            a.value = c.id;
            if (a.kind == ControlKind::OpenThemes) {
                a.kind = ControlKind::ChooseTheme;
            }
            bool over = c.enabled && row_hit(r, "option/" + c.id, a);
            bool selected = c.id == menu->value;
            fill(cr, r, selected ? accent_darker : over ? hover : box, 8);
            label(cr, c.name.empty() ? c.id : c.name, {274, r.y, 577, r.height}, 16,
                  selected    ? accent
                  : c.enabled ? ink
                              : dim);
            if (selected) {
                label(cr, "✓", {884, r.y, 34, r.height}, 19, accent);
            }
        }
    } else {
        for (auto& f : card->fields) {
            const auto row = row_height(f);
            double x = f.child ? 275 : 256;
            Rect r{x, y, 931 - x, row - 7};
            y += row;
            if (r.y > bottom || r.y + r.height < top) {
                continue;
            }
            bool note = f.style == ControlStyle::Note;
            bool check = f.style == ControlStyle::Checkbox;
            const bool list = !f.choices.empty();
            bool over = f.enabled && !note && row_hit(r, (list ? "list/" : "field/") + f.id, f.action);
            fill(cr, r, over ? hover : box, 10);
            if (f.child) {
                fill(cr, {259, r.y + 8, 2, r.height - 16}, line, 1);
            }
            auto color = f.enabled ? ink : dim;
            if (note) {
                label(cr, f.label.empty() ? f.value : f.label,
                      {x + 18, r.y + 8, r.width - 36, r.height - 16}, 14,
                      f.plain ? dim : Color{1, .74, .46});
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
            if (check) {
                const double cy = r.y + r.height / 2;
                fill(cr, {861, cy - 12, 46, 24}, f.checked ? accent : line, 12);
                fill(cr, {f.checked ? 886. : 864., cy - 9, 18, 18}, f.checked ? background : ink, 9);
            } else {
                std::string selected = f.value;
                for (auto& c : f.choices) {
                    if (c.id == f.value) {
                        selected = c.name.empty() ? c.id : c.name;
                    }
                }
                Rect b{655, r.y + (r.height - 38) / 2, 257, 38};
                fill(cr, b, background, 7);
                label(cr, selected, {668, b.y, 218, 38}, 14, f.enabled ? accent : dim);
                if (list) {
                    label(cr, "›", {887, b.y, 21, 38}, 22, dim);
                }
            }
        }
    }
    cairo_restore(cr);
    if (limit_ > 0) {
        double h = (bottom - top) * (bottom - top) / total;
        fill(cr, {945, top + offset_ / limit_ * (bottom - top - h), 5, h}, line, 2.5);
    }
    fill(cr, {231, bottom + 3, 729, 1}, line);
    auto button = [&](double x, const char* title, const char* id, ControlKind kind, bool main = false) {
        Rect r{x, 591, 118, 40};
        bool over = hit(r, id, {kind});
        fill(cr, r, main ? accent : over ? hover : box, 8);
        label(cr, title, r, 15, main ? background : ink, PANGO_ALIGN_CENTER);
    };
    button(257, "Reload", "reload", ControlKind::Reload);
    button(683, "Cancel", "close", ControlKind::None);
    button(813, "Apply", "apply", ControlKind::Apply, true);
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
    next_paint_ = monotonic_seconds() + .08;
    redraw_ = false;
}
} // namespace framekeyboard::pc

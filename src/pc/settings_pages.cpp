#include "settings_paint.hpp"
#include "settings_window.hpp"
#include <algorithm>
#include <cmath>
#include <glib.h>

namespace framekeyboard::pc {
using namespace ui;
namespace {
std::string fold(const std::string& text) {
    auto* folded = g_utf8_casefold(text.c_str(), -1);
    std::string result = folded;
    g_free(folded);
    return result;
}
void keyboard_picture(cairo_t* cr, const PanelView::ThemesView::Card& card, Rect r) {
    cairo_save(cr);
    paint::rounded(cr, r, 7);
    cairo_clip(cr);
    paint::source(cr, card.surface);
    cairo_paint(cr);
    if (card.preview) {
        auto* image = card.preview.get();
        const double scale = std::min(r.width / cairo_image_surface_get_width(image),
                                      r.height / cairo_image_surface_get_height(image));
        cairo_translate(cr, r.x + (r.width - scale * cairo_image_surface_get_width(image)) / 2,
                        r.y + (r.height - scale * cairo_image_surface_get_height(image)) / 2);
        cairo_scale(cr, scale, scale);
        cairo_set_source_surface(cr, image, 0, 0);
        cairo_paint(cr);
    }
    cairo_restore(cr);
}
} // namespace
void SettingsWindow::themes(cairo_t* cr) {
    label(cr, app_.localization().text("setting.theme"), {320, 20, 420, 50}, 24);
    label(cr, app_.localization().text("pc.preview"), {603, 25, 326, 42}, 14, dim, PANGO_ALIGN_RIGHT);
    const auto cards = app_.desktop_themes();
    constexpr double pitch = 197;
    if (center_theme_) {
        for (std::size_t i = 0; i < cards.size(); ++i) {
            if (cards[i].selected) {
                gallery_.offset = double(i / 2) * pitch;
            }
        }
        center_theme_ = false;
    }
    begin_list(cr, gallery_, {241, top, 715, bottom - top}, double((cards.size() + 1) / 2) * pitch + 6);
    for (std::size_t i = 0; i < cards.size(); ++i) {
        const auto& card = cards[i];
        Rect tile{256. + 343 * double(i % 2), top + 8 + pitch * double(i / 2) - gallery_.offset, 332,
                  185};
        if (tile.y + tile.height <= top || tile.y >= bottom) {
            continue;
        }
        const bool over = hit(tile, "theme/" + card.id, {ControlKind::ChooseTheme, 0, card.id});
        fill(cr, tile, card.selected ? selected : over ? hover : box, 11);
        if (card.selected || over) {
            outline(cr, tile, card.selected ? accent : line, 11, card.selected ? 2 : 1);
        }
        keyboard_picture(cr, card, {tile.x + 8, tile.y + 8, 316, 135});
        label(cr, card.name, {tile.x + 15, tile.y + 144, 267, 39}, 15, card.selected ? accent : ink);
        if (card.selected) {
            label(cr, "✓", {tile.x + 289, tile.y + 144, 27, 39}, 18, accent, PANGO_ALIGN_CENTER);
        }
    }
    end_list(cr, gallery_);
}

namespace {
constexpr double cycle_pitch = 62;
constexpr Rect main_target{600, 125, 331, 52};
constexpr Rect cycle_target{600, 254, 345, 304};
constexpr Rect remove_target{256, 254, 312, 304};
std::string selected_layout(const PanelView::LanguagesView& data) {
    for (auto& layout : data.layouts) {
        if (layout.selected) {
            return layout.id;
        }
    }
    return {};
}
} // namespace
void SettingsWindow::cancel_drag() {
    language_drag_.reset();
    pressed_.reset();
    redraw_ = true;
}
void SettingsWindow::press_language(const Hit& item) {
    const bool cycle = item.id.starts_with("cycle/main/");
    if (!cycle && !item.id.starts_with("add/")) {
        return;
    }
    auto data = app_.desktop_languages();
    auto& source = cycle ? data.additional : data.languages;
    const auto found = std::find_if(source.begin(), source.end(),
                                    [&](const auto& row) { return row.id == item.action.value; });
    if (found == source.end() || !found->enabled) {
        return;
    }
    auto& d = language_drag_.emplace();
    d.x = mouse_x_;
    d.y = mouse_y_;
    d.id = found->id;
    d.title = found->title;
    d.layout = selected_layout(data);
    d.main = data.main.id;
    if (cycle) {
        d.from = static_cast<std::size_t>(found - source.begin());
    }
    for (auto& row : data.additional) {
        d.cycle.push_back(row.id);
    }
}
bool SettingsWindow::drag_current(const Languages& data) const {
    // A second controller can edit the shared draft during a mouse drag.
    // Ignore unrelated updates, but never drop against a different list.
    const auto& d = *language_drag_;
    return d.layout == selected_layout(data) && d.main == data.main.id &&
           std::equal(d.cycle.begin(), d.cycle.end(), data.additional.begin(), data.additional.end(),
                      [](const auto& id, const auto& row) { return id == row.id; });
}
SettingsWindow::Destination SettingsWindow::destination() const {
    Destination result;
    const auto& d = *language_drag_;
    if (main_target.contains(mouse_x_, mouse_y_)) {
        result.main = true;
    } else if (cycle_target.contains(mouse_x_, mouse_y_)) {
        // Existing rows exchange places once the pointer enters a new row.
        // An addition instead goes on the nearer side of the hovered row.
        const auto y = mouse_y_ - cycle_target.y + cycle_.offset;
        const auto row = static_cast<std::size_t>((y + (d.from ? 0. : cycle_pitch / 2)) / cycle_pitch);
        result.slot = std::min(row, d.cycle.size() - (d.from ? 1 : 0));
    } else if (d.from && remove_target.contains(mouse_x_, mouse_y_)) {
        result.remove = true;
    }
    return result;
}
void SettingsWindow::finish_language_drag() {
    const auto& d = *language_drag_;
    const auto to = destination();
    if ((to.main || to.remove || (to.slot && to.slot != d.from)) &&
        drag_current(app_.desktop_languages())) {
        app_.desktop_drop_language(d.id, d.from.has_value(), to.main, to.slot);
        if (to.slot) {
            const auto y = double(*to.slot) * cycle_pitch;
            cycle_.offset = std::max(y + 56 - cycle_target.height, std::min(cycle_.offset, y));
        }
    }
    cancel_drag();
}
void SettingsWindow::scroll_during_drag(double now) {
    if (!language_drag_ || !language_drag_->lifted) {
        return;
    }
    auto& d = *language_drag_;
    auto dt = std::clamp(now - d.last_tick, 0., .08);
    d.last_tick = now;
    if (!cycle_target.contains(mouse_x_, mouse_y_)) {
        return;
    }
    const double y = mouse_y_ - cycle_target.y;
    const double direction = y < 30 ? -1 : y > cycle_target.height - 30 ? 1 : 0;
    auto old = cycle_.offset;
    cycle_.move(direction * dt * 320.);
    redraw_ |= old != cycle_.offset;
}
void SettingsWindow::drag_feedback(cairo_t* cr) {
    const auto& d = *language_drag_;
    const auto to = destination();
    if (to.main) {
        outline(cr, main_target, accent, 8, 2);
    } else if (to.remove) {
        fill(cr, remove_target, well, 9);
        outline(cr, remove_target, warning, 8, 2);
        label(cr, app_.localization().text("pc.drop"), {273, 365, 278, 66}, 16, warning,
              PANGO_ALIGN_CENTER);
    } else if (to.slot) {
        auto gap = *to.slot;
        if (d.from && gap > *d.from) {
            ++gap;
        }
        const auto y =
            std::clamp(cycle_target.y + double(gap) * cycle_pitch - 3 - cycle_.offset, 252., 557.);
        fill(cr, {600, y - 1.5, 331, 3}, accent, 1.5);
        fill(cr, {597, y - 5, 10, 10}, accent, 5);
    }
    const double x = std::clamp(mouse_x_ + 14, 10., width - 244.);
    const double y = mouse_y_ + 74 < height ? mouse_y_ + 13 : mouse_y_ - 64;
    Rect floating{x, y, 232, 48};
    fill(cr, {x - 2, y + 4, 236, 50}, well, 9);
    fill(cr, floating, selected, 9);
    outline(cr, floating, accent, 9);
    label(cr, d.title, {x + 12, y, 208, 48}, 15, ink);
}

void SettingsWindow::languages(cairo_t* cr) {
    auto data = app_.desktop_languages();
    if (language_drag_ && !drag_current(data)) {
        cancel_drag();
    }
    label(cr, data.title, {320, 20, 592, 50}, 24);
    // Desktop lists have independent scrolling. A layout changes the list
    // on the left, without changing the main language on the right.
    label(cr, data.layouts_caption, {257, 97, 315, 24}, 13, dim);
    SettingField layout{"available-layout", data.layouts_caption, ""};
    layout.action.kind = ControlKind::LanguagesLayout;
    for (auto& row : data.layouts) {
        layout.choices.push_back({row.id, row.title});
        if (row.selected) {
            layout.value = row.id;
        }
    }
    dropdown(cr, layout, {256, 125, 312, 41});
    label(cr, data.main_caption, {601, 97, 174, 24}, 13, dim);
    if (hit({831, 96, 99, 26}, "reset-main", {ControlKind::ResetMainLanguage})) {
        fill(cr, {831, 96, 99, 26}, hover, 5);
    }
    label(cr, app_.localization().text("pc.reset"), {833, 96, 92, 26}, 13, accent, PANGO_ALIGN_RIGHT);
    auto row_text = [&](const PanelView::LanguagesView::Row& row, double x, double y, double w,
                        Color color) {
        if (row.swipe) {
            paint::icon(cr, *row.swipe ? Icon::Swipe : Icon::SwipeOff, {x, y, 22, 43},
                        *row.swipe ? accent : dim, 18);
            x += 29;
            w -= 29;
        }
        bool second = !row.note.empty() && row.title != row.note;
        label(cr, row.title, {x, y, w, second ? 25. : 43.}, 14, color);
        if (second) {
            label(cr, row.note, {x, y + 23, w, 19}, 12, dim);
        }
    };
    fill(cr, main_target, selected, 8);
    row_text(data.main, 614, 129, 275, ink);
    label(cr, "★", {885, 125, 39, 52}, 18, accent, PANGO_ALIGN_CENTER);
    fill(cr, {583, 101, 1, 453}, line);
    const Rect search{256, 178, 312, 38};
    hit({256, 178, 268, 38}, "search");
    fill(cr, search, well, 7);
    outline(cr, search, search_focus_ ? accent : line, 7);
    label(cr,
          search_.empty() && !search_focus_ ? app_.localization().text("pc.find")
                                            : search_ + (search_focus_ ? "│" : ""),
          {269, 178, 254, 38}, 14, search_.empty() ? dim : ink);
    if (!search_.empty()) {
        button(cr, {528, 181, 34, 32}, "×", "clear-search");
    } else {
        hit({524, 178, 44, 38}, "search");
    }
    auto query = fold(search_);
    std::erase_if(data.languages, [&](const auto& row) {
        return !query.empty() &&
               fold(row.title + " " + row.note + " " + row.id).find(query) == std::string::npos;
    });
    label(cr, data.languages_caption, {257, 224, 165, 25}, 13, dim);
    label(cr, app_.localization().text("pc.add"), {399, 224, 169, 25}, 12, dim, PANGO_ALIGN_RIGHT);
    fill(cr, remove_target, well, 8);
    begin_list(cr, available_, {256, 257, 312, 298}, double(data.languages.size()) * 52.);
    double y = 257 - available_.offset;
    for (const auto& row : data.languages) {
        Rect r{260, y, 294, 51};
        y += 52;
        if (r.y > 555 || r.y + r.height < 257) {
            continue;
        }
        bool over = hit(r, "add/" + row.id, {ControlKind::AddLanguage, 0, row.id}, row.enabled);
        if (row.checked || over) {
            fill(cr, r, row.checked ? selected : hover, 6);
        }
        row_text(row, 269, r.y + 4, 230, row.enabled || row.checked ? ink : dim);
        if (row.checked || row.enabled) {
            label(cr, row.checked ? "✓" : "+", {510, r.y, 42, 51}, 19, accent, PANGO_ALIGN_CENTER);
        }
        if (!row.enabled && !row.checked) {
            label(cr, "–", {510, r.y, 42, 51}, 16, dim, PANGO_ALIGN_CENTER);
        }
    }
    if (data.languages.empty()) {
        label(cr, app_.localization().text("pc.nomatch"), {265, 263, 286, 80}, 14, dim,
              PANGO_ALIGN_CENTER);
    }
    end_list(cr, available_);
    label(cr, app_.localization().text("pc.order") + "  ·  " + std::to_string(data.additional.size()),
          {601, 194, 201, 29}, 15);
    if (!data.additional.empty()) {
        if (hit({833, 192, 98, 33}, "clear-languages", {ControlKind::ClearLanguages})) {
            fill(cr, {833, 192, 98, 33}, hover, 6);
        }
        label(cr, app_.localization().text("pc.clear-all"), {837, 192, 89, 33}, 13, accent,
              PANGO_ALIGN_RIGHT);
    }
    label(cr, app_.localization().text("pc.reorder"), {601, 222, 330, 26}, 13, dim);
    begin_list(cr, cycle_, cycle_target, double(data.additional.size()) * cycle_pitch);
    y = 254 - cycle_.offset;
    for (std::size_t i = 0; i < data.additional.size(); ++i) {
        const auto& row = data.additional[i];
        Rect r{600, y, 331, 56};
        y += cycle_pitch;
        if (r.y > 558 || r.y + 56 < 254) {
            continue;
        }
        ControlAction action{ControlKind::None, int(i), row.id};
        bool over = hit({600, r.y, 213, 56}, "cycle/main/" + row.id, action, row.enabled);
        bool lifted = language_drag_ && language_drag_->lifted && language_drag_->from == i;
        fill(cr, r, lifted ? well : over ? hover : box, 8);
        for (int column = 0; column < 2; ++column) {
            for (int dot = 0; dot < 3; ++dot) {
                fill(cr, {608. + 4 * column, r.y + 20. + 6 * dot, 2.5, 2.5}, dim, 1.);
            }
        }
        row_text(row, 622, r.y + 6, 184, lifted ? dim : over ? accent : ink);
        for (int j = 0; j < 3; ++j) {
            Rect b{814. + j * 36, r.y + 11, 33, 34};
            const char* names[]{"cycle/up/", "cycle/down/", "cycle/remove/"};
            bool enabled = j == 0 ? i > 0 : j == 1 ? i + 1 < data.additional.size() : true;
            bool hot = hit(b, names[j] + row.id, action, enabled);
            if (hot) {
                fill(cr, b, line, 7);
            }
            label(cr,
                  j == 0   ? "↑"
                  : j == 1 ? "↓"
                           : "×",
                  b, 18, enabled ? (j == 2 && hot ? warning : ink) : line, PANGO_ALIGN_CENTER);
        }
    }
    if (data.additional.empty()) {
        fill(cr, {600, 254, 331, 112}, box, 9);
        label(cr, app_.localization().text("pc.add"), {620, 266, 291, 88}, 15, dim, PANGO_ALIGN_CENTER);
    }
    end_list(cr, cycle_);
}

void SettingsWindow::modes(cairo_t* cr) {
    label(cr, app_.localization().text("pc.modes"), {263, 21, 644, 50}, 24);
    const auto& app = last_target_.app;
    const auto* overrides = modes_ ? modes_->saved : nullptr;
    const auto other = overrides ? overrides->size() - overrides->count(app) : 0;
    begin_list(cr, body_, {232, top, 724, bottom - top}, 388 + double(other) * 102.);
    const auto y = top + 12 - body_.offset;
    label(cr, app_.localization().text("pc.unicode"), {257, y, 415, 26}, 16);
    label(cr, app_.localization().text("pc.immediate"), {625, y, 305, 26}, 13, accent,
          PANGO_ALIGN_RIGHT);
    const bool enabled = modes_ ? modes_->ctrl_shift_u : default_ctrl_shift_u;
    Rect toggle{256, y + 36, 675, 72};
    const bool over_toggle = hit(toggle, "ctrl-shift-u", {}, modes_ && modes_->set_ctrl_shift_u);
    fill(cr, toggle, over_toggle ? hover : box, 9);
    label(cr, app_.localization().text("pc.shortcut"), {274, y + 44, 550, 26}, 16);
    label(cr,
          enabled ? app_.localization().text("pc.shortcut-on")
                  : app_.localization().text("pc.shortcut-off"),
          {274, y + 71, 557, 24}, 13, dim);
    fill(cr, {861, y + 60, 46, 24}, enabled ? accent : line, 12);
    fill(cr, {enabled ? 886. : 864., y + 63, 18, 18}, enabled ? background : ink, 9);
    label(cr, app_.localization().text("pc.mode-help"), {257, y + 116, 659, 56}, 14, dim);
    auto row = [&](double top_y, const std::string& target, UnicodeMode mode) {
        fill(cr, {256, top_y, 675, 92}, box, 9);
        label(cr, target, {272, top_y + 3, 643, 32}, 15);
        fill(cr, {266, top_y + 35, 655, 47}, well, 8);
        static constexpr const char* names[]{"pc.auto", "pc.direct", "pc.compatible",
                                             "pc.clipboard-paste"};
        for (int i = 0; i < int(std::size(names)); ++i) {
            Rect r{269. + 162.5 * i, top_y + 38, 161.5, 41};
            bool over =
                hit(r, "mode/" + std::to_string(i) + "/" + target, {ControlKind::None, i, target});
            if (int(mode) == i || over) {
                fill(cr, r, int(mode) == i ? selected : hover, 6);
            }
            label(cr, app_.localization().text(names[i]), r, 14, int(mode) == i ? accent : ink,
                  PANGO_ALIGN_CENTER);
        }
    };
    label(cr, app_.localization().text("pc.last"), {257, y + 184, 657, 26}, 14, dim);
    if (!app.empty()) {
        row(y + 218, app, last_target_.mode);
    } else {
        fill(cr, {256, y + 218, 675, 64}, box, 9);
        label(cr, app_.localization().text("pc.focus-app"), {271, y + 223, 644, 54}, 14, dim);
    }
    label(cr, app_.localization().text("pc.overrides"), {257, y + 326, 350, 26}, 14, dim);
    label(cr, app_.localization().text("pc.remove"), {530, y + 326, 399, 26}, 13, dim,
          PANGO_ALIGN_RIGHT);
    double pos = y + 360;
    if (overrides) {
        for (const auto& [id, mode] : *overrides) {
            if (id == app) {
                continue;
            }
            if (pos < bottom && pos + 92 > top) {
                row(pos, id, mode);
            }
            pos += 102;
        }
    }
    if (!other) {
        label(cr, app_.localization().text("pc.empty"), {258, pos, 656, 35}, 14, dim);
    }
    end_list(cr, body_);
    if (save_error_) {
        label(cr, app_.localization().text("pc.error"), {425, 590, 244, 42}, 13, warning);
    }
}
void SettingsWindow::dialog(cairo_t* cr) {
    const auto view = app_.desktop_dialog();
    // Match by control identity only. Desktop geometry, drawing and input
    // are independent of the VR keyboard texture and its pointer capture.
    hits_.clear();
    scrolls_.clear();
    cairo_set_source_rgba(cr, 0, 0, 0, .62);
    cairo_paint(cr);
    auto control = [&](const std::string& id) -> const Control* {
        for (auto& c : view.controls) {
            if (c.id == id) {
                return &c;
            }
        }
        return nullptr;
    };
    auto box_frame = [&](Rect r) {
        fill(cr, r, side, 16);
        outline(cr, r, line, 16);
    };
    if (view.confirm) {
        const auto& ask = *view.confirm;
        const auto list_h = std::min(268., double(ask.rows.size()) * 56.);
        const double h = 234 + list_h, y = (height - h) / 2;
        box_frame({209, y, 542, h});
        label(cr, ask.title, {240, y + 23, 477, 42}, 21);
        label(cr, ask.body, {240, y + 68, 477, 60}, 15, dim);
        if (list_h > 0) {
            begin_list(cr, dialog_rows_, {239, y + 130, 483, list_h}, double(ask.rows.size()) * 56.);
            for (std::size_t i = 0; i < ask.rows.size(); ++i) {
                auto id = "confirm-row-" + std::to_string(i);
                const auto* c = control(id);
                if (!c) {
                    continue;
                }
                const auto& opt = ask.rows[i];
                Rect r{240, y + 130 + double(i) * 56 - dialog_rows_.offset, 466, 51};
                bool hot = hit(r, id, c->action, c->enabled, c->selected);
                fill(cr, r, hot ? hover : box, 7);
                label(cr, opt.title, {254, r.y + 3, 381, 25}, 14);
                label(cr, opt.note, {254, r.y + 27, 381, 20}, 12, dim);
                label(cr, c->selected ? "✓" : "○", {646, r.y, 44, 51}, 18, c->selected ? accent : dim,
                      PANGO_ALIGN_CENTER);
            }
            end_list(cr, dialog_rows_);
        }
        const auto* cancel = control("confirm-cancel");
        const auto* accept = control("confirm-accept");
        if (cancel) {
            button(cr, {389, y + h - 72, 151, 43}, cancel->label, cancel->id, cancel->action, false,
                   cancel->enabled);
        }
        if (accept) {
            button(cr, {554, y + h - 72, 166, 43}, accept->label, accept->id, accept->action, true,
                   accept->enabled);
        }
    } else if (view.address) {
        const auto& a = *view.address;
        box_frame({167, 118, 626, 414});
        label(cr, a.title, {198, 139, 562, 45}, 22);
        fill(cr, {198, 202, 491, 45}, well, 7);
        outline(cr, {198, 202, 491, 45}, accent);
        auto text = a.text;
        text.insert(std::min(text.size(), a.cursor), "│");
        label(cr, text, {211, 202, 463, 45}, 15);
        button(cr, {699, 202, 64, 45}, app_.localization().text("dictation.server.clear"), "clear",
               {ControlKind::AddressKey, 0, "clear"});
        label(cr, a.message, {198, 255, 565, 59}, 14,
              a.tone == PanelView::AddressView::Tone::Quiet ? dim : warning);
        begin_list(cr, dialog_rows_, {195, 324, 574, 125}, 40. * double(view.controls.size()));
        double y = 326 - dialog_rows_.offset;
        for (auto& c : view.controls) {
            if (c.action.kind == ControlKind::AddressRecent) {

                button(cr, {198, y, 550, 35}, c.label, c.id, c.action);
                y += 40;
            }
        }
        end_list(cr, dialog_rows_);
        button(cr, {475, 465, 135, 42}, app_.localization().text("button.cancel"), "dismiss",
               {ControlKind::AddressKey, 0, "esc"});
        button(cr, {622, 465, 141, 42}, app_.localization().text("pc.address"), "use",
               {ControlKind::AddressKey, 0, "enter"}, true);
    }
}
} // namespace framekeyboard::pc

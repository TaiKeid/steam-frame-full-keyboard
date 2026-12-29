#pragma once
#include "framekeyboard/paint.hpp"
namespace framekeyboard::pc::ui {
constexpr int width = 960, height = 650;
constexpr double top = 91, bottom = 571;
constexpr Color background{.077, .087, .108}, side{.105, .118, .145}, box{.133, .15, .18},
    hover{.19, .223, .27}, line{.21, .23, .275}, ink{.946, .961, .984}, dim{.66, .71, .78},
    accent{.40, .79, 1}, selected{.13, .249, .34}, well{.052, .063, .08}, warning{1, .74, .46};
inline void fill(cairo_t* cr, Rect r, Color color, double radius = 0) {
    if (radius) {
        paint::rounded(cr, r, radius);
    } else {
        cairo_rectangle(cr, r.x, r.y, r.width, r.height);
    }
    paint::source(cr, color);
    cairo_fill(cr);
}
inline void outline(cairo_t* cr, Rect r, Color color, double radius = 8, double weight = 1) {
    paint::rounded(cr, r, radius);
    paint::source(cr, color);
    cairo_set_line_width(cr, weight);
    cairo_stroke(cr);
}
inline void label(cairo_t* cr, const std::string& name, Rect r, double size = 15, Color color = ink,
                  PangoAlignment align = PANGO_ALIGN_LEFT) {
    paint::label(cr, name, r, size, "Noto Sans, sans-serif", color, align, true);
}
inline void arrow(cairo_t* cr, double x, double y, bool up, Color color) {
    double h = up ? -3. : 3.;
    cairo_move_to(cr, x - 5, y - h);
    cairo_line_to(cr, x, y + h);
    cairo_line_to(cr, x + 5, y - h);
    paint::source(cr, color);
    cairo_set_line_width(cr, 1.8);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_stroke(cr);
}
} // namespace framekeyboard::pc::ui

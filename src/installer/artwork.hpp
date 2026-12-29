#pragma once
#include "framekeyboard/paint.hpp"
#include <algorithm>
#include <cmath>

namespace framekeyboard::installer::artwork {
inline void backdrop(cairo_surface_t* image, const Theme& theme_, int width, int height, double glow_y,
                     double offset_x_ = 0, double offset_y_ = 0) {
    const int canvas_width_ = cairo_image_surface_get_width(image);
    const int canvas_height_ = cairo_image_surface_get_height(image);
    auto* pixels = cairo_image_surface_get_data(image);
    const int stride = cairo_image_surface_get_stride(image);
    // Lighter than the keyboard's case above, so the case stands out, and
    // darker toward the bottom; a faint glow of the latched color behind the
    // keyboard; and corners that fall off into the case's dark. Closing is
    // the window's own (KDE, Gamescope).
    const auto top = paint::mix(theme_.surface, theme_.middle, .55);
    const auto bottom = paint::mix(theme_.surface, theme_.bottom, .12);
    const double cx = width / 2.0, dark_y = height * .42;
    // Shades this dark band on a headset's panels: each pixel is rounded
    // with a little noise, the same for its three channels.
    std::uint32_t noise = 0x9e3779b9;
    const auto random = [&] {
        noise ^= noise << 13;
        noise ^= noise >> 17;
        noise ^= noise << 5;
        return (noise >> 8) / 16777216.0;
    };
    for (int row_index = 0; row_index < canvas_height_; ++row_index) {
        auto* row = reinterpret_cast<std::uint32_t*>(pixels + row_index * stride);
        const double y = row_index - offset_y_;
        for (int column = 0; column < canvas_width_; ++column) {
            const double x = column - offset_x_;
            Color c = paint::mix(top, bottom, std::clamp(y / (height - 1.0), 0.0, 1.0));
            const double glow =
                std::clamp(1 - std::hypot(x - cx, y - glow_y) / (.5625 * width), 0.0, 1.0);
            c = paint::mix(c, theme_.latched, .2 * glow * glow * (3 - 2 * glow));
            const double dark = std::clamp(
                (std::hypot(x - cx, y - dark_y) - .296875 * width) / (.46875 * width), 0.0, 1.0);
            c = paint::mix(c, theme_.surface, .75 * dark);
            const double dither = random() + random() - 1;
            const auto channel = [&](double value) {
                return static_cast<std::uint32_t>(
                    std::clamp(std::lround(value * 255 + dither), 0L, 255L));
            };
            row[column] = channel(c.r) << 16 | channel(c.g) << 8 | channel(c.b);
        }
    }
    cairo_surface_mark_dirty(image);
}

} // namespace framekeyboard::installer::artwork

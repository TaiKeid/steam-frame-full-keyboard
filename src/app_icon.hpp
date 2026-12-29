#pragma once
#include "framekeyboard/paint.hpp"
#include <SDL.h>
#include <cstdint>
#include <memory>

namespace framekeyboard::app_icon {
// The original 44 px status-window mark. Render at the requested size so
// the tray and window manager don't have to enlarge a small bitmap.
inline void draw(cairo_t* cr) {
    constexpr Color key{.098, .11, .133};
    auto fill = [&](Rect bounds, double radius, Color color) {
        paint::rounded(cr, bounds, radius);
        paint::source(cr, color);
        cairo_fill(cr);
    };
    fill({0, 0, 44, 44}, 10, {.15, .215, .28});
    fill({6, 11, 32, 22}, 4, {.39, .76, 1});
    for (int row = 0; row < 2; ++row) {
        for (int col = 0; col < 5; ++col) {
            fill({9. + col * 5.4, 14. + row * 5, 4, 3.5}, .8, key);
        }
    }
    fill({13, 25, 18, 4}, 1, key);
}

inline auto render(int size) {
    std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)> image(
        cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size), cairo_surface_destroy);
    auto* cr = cairo_create(image.get());
    cairo_scale(cr, size / 44., size / 44.);
    draw(cr);
    cairo_destroy(cr);
    cairo_surface_flush(image.get());
    return image;
}

// Cairo premultiplies alpha. SDL and StatusNotifierItem use straight ARGB.
// Only the rounded outer plate is translucent, so reuse its solid color.
inline auto pixels(int size) {
    auto image = render(size);
    if (cairo_surface_status(image.get()) != CAIRO_STATUS_SUCCESS) {
        image.reset();
        return image;
    }
    auto* data = cairo_image_surface_get_data(image.get());
    const int stride = cairo_image_surface_get_stride(image.get());
    const auto plate = reinterpret_cast<std::uint32_t*>(data)[size / 2] & 0x00ffffffu;
    for (int y = 0; y < size; ++y) {
        auto* row = reinterpret_cast<std::uint32_t*>(data + y * stride);
        for (int x = 0; x < size; ++x) {
            const auto alpha = row[x] & 0xff000000u;
            if (alpha && alpha != 0xff000000u) {
                row[x] = alpha | plate;
            }
        }
    }
    return image;
}

inline void set_window(SDL_Window* window) {
    constexpr int size = 128;
    if (auto image = pixels(size)) {
        auto* surface = SDL_CreateRGBSurfaceWithFormatFrom(
            cairo_image_surface_get_data(image.get()), size, size, 32,
            cairo_image_surface_get_stride(image.get()), SDL_PIXELFORMAT_ARGB8888);
        if (surface) {
            SDL_SetWindowIcon(window, surface);
            SDL_FreeSurface(surface);
        }
    }
}
} // namespace framekeyboard::app_icon

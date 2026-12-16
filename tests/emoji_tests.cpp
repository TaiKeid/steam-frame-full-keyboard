#include "framekeyboard/app.hpp"
#include "framekeyboard/cjk.hpp"
#include "framekeyboard/config.hpp"
#include "framekeyboard/grip.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <thread>
#include <unistd.h>

using namespace framekeyboard;
namespace {
void require(bool ok, const char* message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}
struct TemporaryDirectory {
    fs::path path;
    TemporaryDirectory() {
        std::string name = "/tmp/framekeyboard-emoji-tests-XXXXXX";
        require(mkdtemp(name.data()) != nullptr, "temporary directory");
        path = name;
    }
    ~TemporaryDirectory() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};
bool overlaps(const Rect& a, const Rect& b) {
    return std::min(a.x + a.width, b.x + b.width) - std::max(a.x, b.x) > .001 &&
           std::min(a.y + a.height, b.y + b.height) - std::max(a.y, b.y) > .001;
}
std::pair<double, double> center(const Rect& r) {
    return {r.x + r.width / 2, r.y + r.height / 2};
}

void table_tests() {
    const auto& catalog = bundled_emoji();
    require(catalog.entries.size() == 1923, "bundled table has every fully-qualified emoji");
    const auto* thumb = catalog.find("\U0001FAF9");
    require(thumb && thumb->group == EmojiGroup::People && thumb->toned() &&
                thumb->text(5) == "\U0001FAF9\U0001F3FF",
            "Emoji 18 leftwards thumb retains its group and skin tones");
    require(catalog.entries.front().base == "😀" && catalog.entries.front().group == EmojiGroup::Smileys,
            "table starts in CLDR order");
    require(catalog.entries.back().group == EmojiGroup::Flags, "flags come last");
    const auto* wave = catalog.find("👋");
    require(wave && wave->toned() && wave->text(3) == "👋🏽" && wave->text(0) == "👋",
            "toned emoji keep all five tones");
    const auto* holding = catalog.find("🧑‍🤝‍🧑");
    require(holding && holding->text(5) == "🧑🏿‍🤝‍🧑🏿", "people share one tone");
    require(!catalog.find("😀")->toned() && catalog.find("😀")->text(4) == "😀", "untoned ignores tone");
    for (const auto* bad : {"0\t😀\n", "1\n", "1\t😀\t🏻\n", "1\t\n"}) {
        bool threw = false;
        try {
            parse_emoji_table(bad);
        } catch (const std::exception&) {
            threw = true;
        }
        require(threw, "malformed table lines are rejected");
    }
}

void preference_tests() {
    TemporaryDirectory directory;
    const auto path = directory.path / "emoji.json";
    require(load_emoji_preferences(path) == EmojiPreferences{}, "missing file gives defaults");
    EmojiPreferences preferences;
    for (const auto* emoji : {"😀", "👍", "❤️", "😀"}) {
        remember_emoji(preferences, emoji);
    }
    require((preferences.recent == std::vector<std::string>{"😀", "❤️", "👍"}),
            "a typed emoji moves to the front once");
    for (int i = 0; i < 100; ++i) {
        remember_emoji(preferences, std::string("x") + std::to_string(i));
    }
    require(preferences.recent.size() == EmojiPreferences::max_recent, "recent list is capped");
    preferences.tone = 4;
    save_emoji_preferences(path, preferences);
    require(load_emoji_preferences(path) == preferences, "preferences round trip");
    preferences.favorites = {"👍", "❤️"};
    save_emoji_preferences(path, preferences);
    require(load_emoji_preferences(path) == preferences, "favorites round trip in order");
    std::ofstream(path) << R"({"schema_version":1,"tone":2,"recent":["😀"]})";
    require(load_emoji_preferences(path).recent.size() == 1 &&
                load_emoji_preferences(path).favorites.empty(),
            "a file from before favorites keeps its recent emoji");
    std::ofstream(path) << R"({"schema_version":1,"tone":2,"recent":[],"favorites":["😀","😀",7]})";
    require(load_emoji_preferences(path) == EmojiPreferences{}, "invalid favorites give defaults");
    std::ofstream(path) << R"({"schema_version":1,"tone":2,"recent":[],"favorites":["😀","😀"]})";
    require(load_emoji_preferences(path).favorites == std::vector<std::string>{"😀"},
            "a favorite listed twice loads once");
    std::ofstream(path) << R"({"schema_version":1,"tone":9,"recent":[]})";
    require(load_emoji_preferences(path) == EmojiPreferences{}, "an invalid tone gives defaults");
    std::ofstream(path) << "not json";
    require(load_emoji_preferences(path) == EmojiPreferences{}, "a damaged file gives defaults");
}

void layout_tests() {
    const auto profiles = load_profiles({}, {});
    for (const auto& [id, main] : profiles.layouts) {
        for (const double visible : {main.width, main.width - 260}) {
            const auto picker = emoji_layout(main, visible);
            const auto& keys = picker.layout.keys;
            require(picker.layout.width == main.width && picker.layout.height == main.height,
                    "the picker shares the keyboard's scale");
            auto find = [&](const std::string& action) {
                return std::find_if(keys.begin(), keys.end(),
                                    [&](const Key& key) { return key.action == action; });
            };
            for (const auto* action : {"Space", "Backspace", "Enter", "ArrowUp", "ArrowLeft",
                                       "ArrowDown", "ArrowRight", "copy", "cut", "paste", "picker"}) {
                require(find(action) != keys.end(), "picker has its keys");
            }
            require(find("picker")->icon == Icon::Back, "the emoji key turns into Back");
            for (std::size_t i = 0; i < keys.size(); ++i) {
                require(keys[i].bounds.x + keys[i].bounds.width <= visible + .001,
                        "keys stay within the visible width");
                require(!overlaps(keys[i].bounds, picker.grid) && !overlaps(keys[i].bounds, picker.tabs),
                        "keys stay clear of the grid and tabs");
                for (std::size_t j = i + 1; j < keys.size(); ++j) {
                    require(!overlaps(keys[i].bounds, keys[j].bounds), "picker keys do not overlap");
                }
            }
            require(!overlaps(picker.grid, picker.tabs), "tabs sit above the grid");
        }
    }
    // The flick layout's emoji key sits beside the kana: Back moves into the
    // side column's top slot, which the hidden script key doesn't take, the
    // column's own size, and the grid moves beside the column. The column's
    // keys stay in their slots, the picker's extra height above them.
    const auto& flick = profiles.layouts.at("ja-flick-12");
    const double taller = flick.height + 40;
    const auto picker = emoji_layout(flick, flick.width, taller);
    const auto find_key = [&](const std::string& action) {
        return std::find_if(picker.layout.keys.begin(), picker.layout.keys.end(),
                            [&](const Key& key) { return key.action == action; });
    };
    const auto back = find_key("picker");
    const auto script = std::find_if(flick.keys.begin(), flick.keys.end(),
                                     [](const Key& key) { return key.id == "Flick-script"; });
    require(back != picker.layout.keys.end() && script != flick.keys.end() &&
                back->bounds == Rect{script->bounds.x, script->bounds.y + 40, script->bounds.width,
                                     script->bounds.height} &&
                picker.grid.x < 120,
            "on the flick layout, Back takes the side column's top slot and the grid moves beside it");
    for (const auto& key : flick.keys) {
        if (key.action_kind == ActionKind::Shortcut) {
            const auto copy = find_key(key.action);
            require(copy != picker.layout.keys.end() &&
                        copy->bounds ==
                            Rect{key.bounds.x, key.bounds.y + 40, key.bounds.width, key.bounds.height},
                    "the flick picker keeps Cut, Copy and Paste in their slots");
        }
    }
}

EmojiCatalog sample_catalog() {
    EmojiCatalog catalog;
    auto add = [&](EmojiGroup group, std::string base, bool toned) {
        EmojiEntry entry;
        entry.group = group;
        entry.base = base;
        if (toned) {
            for (int i = 0; i < 5; ++i) {
                entry.tones[static_cast<std::size_t>(i)] = base + std::to_string(i + 1);
            }
        }
        catalog.entries.push_back(entry);
    };
    for (int i = 0; i < 40; ++i) {
        add(EmojiGroup::Smileys, "s" + std::to_string(i), false);
    }
    add(EmojiGroup::People, "wave", true);
    for (int i = 0; i < 30; ++i) {
        add(EmojiGroup::Flags, "f" + std::to_string(i), false);
    }
    return catalog;
}
std::array<std::vector<const EmojiEntry*>, emoji_group_count> sections(const EmojiCatalog& catalog,
                                                                       std::size_t recent = 0) {
    std::array<std::vector<const EmojiEntry*>, emoji_group_count> result;
    for (const auto& entry : catalog.entries) {
        result[static_cast<std::size_t>(entry.group)].push_back(&entry);
    }
    for (std::size_t i = 0; i < recent; ++i) {
        result[0].push_back(&catalog.entries[i % catalog.entries.size()]);
    }
    return result;
}
const EmojiPickerView::Cell* cell(const EmojiPickerView& view, const std::string& text) {
    const auto found = std::find_if(view.cells.begin(), view.cells.end(),
                                    [&](const auto& c) { return c.text == text; });
    return found == view.cells.end() ? nullptr : &*found;
}

void stick_tests() {
    StickScrollDirection direction;
    require(direction.predict(.05, -.05) == 0, "a centered stick steps nowhere");
    require(direction.predict(.5, 0) == 1 && direction.predict(0, .5) == -1,
            "until learned, right goes forward and up goes back");
    direction.learn(0, .8, 1);
    require(direction.predict(0, .5) == 1 && direction.predict(0, -.5) == -1, "a step teaches the axis");
    direction.learn(0, .2, -1);
    require(direction.predict(0, .5) == 1, "a slight tilt teaches nothing");
    direction.learn(-.9, .1, 1);
    require(direction.predict(.5, .1) == -1, "each axis learns on its own");
    require(wants_scroll_steps({true, true}, 0) && wants_scroll_steps({false, true}, 0),
            "a centered stick takes steps where anything moves");
    require(!wants_scroll_steps({false, false}, 0), "but not where nothing does");
    require(direction.predict(0, -.08, 0) == 0 && direction.predict(0, -.08, -1) == -1,
            "a leaning stick must come back further to count as centered");
    require(wants_scroll_steps({false, true}, 1) && !wants_scroll_steps({false, true}, -1),
            "leaning toward an end it is at takes no steps");
    require(wants_scroll_steps({true, false}, -1) && !wants_scroll_steps({true, false}, 1),
            "at either end");
    StickStepRate rate;
    require(rate.rate() == StickStepRate::default_rate, "a default until measured");
    require(rate.steps_per_second(.05) == 0 && rate.steps_per_second(-1) == -StickStepRate::default_rate,
            "nothing inside SteamVR's dead zone, the full rate at full tilt");
    bool settled = false;
    for (int i = 0; i < 20; ++i) {
        settled |= rate.step(10 + i * .1, .95); // A held push stepping ten times a second.
    }
    require(settled && std::abs(rate.rate() - 10) < .01, "the rate is measured from held steps");
    rate.step(20, .95);
    rate.step(20.05, .3);
    rate.step(30, .95);
    require(std::abs(rate.rate() - 10) < .01, "a light tilt or a new push measures nothing");
    require(std::abs(rate.steps_per_second(.55) - 5) < .01,
            "half way past the dead zone, half the rate");
}

// The hints App gives the picker, as in English.
const EmojiPickerWords words{"Loading emoji…", "Recently used emoji\nappear here",
                             "Drag and drop from Recent to add a favorite, drop outside to remove."};

void picker_tests() {
    const auto catalog = sample_catalog();
    const Rect tabs{100, 100, 900, 50}, grid{100, 170, 700, 290};
    EmojiPicker picker;
    picker.set_geometry(tabs, grid);
    picker.set_content(sections(catalog), 0, true);
    auto view = picker.view(words);
    require(view.cells.empty() && view.hint == "Loading emoji…", "loading shows only a hint");
    require(view.tab_list.size() == emoji_group_count, "every tab shows while loading");

    picker.set_content(sections(catalog), 0, false);
    view = picker.view(words);
    require(view.hint.find("Recently used") == 0, "an empty Recent explains itself");
    require(view.tab_list.size() == 5, "empty categories have no tab; Favorites always has one");
    require(view.tab_list[1].icon == Icon::Favorites, "Favorites comes after Recent");
    require(view.favorites_hint.find("Drag and drop from Recent") == 0,
            "an empty Favorites explains itself");
    require(view.dividers.size() == 2 && view.dividers[0] > grid.x + 6 * 58 &&
                view.dividers[0] < grid.x + 6 * 58 + 29 && view.dividers[1] > view.dividers[0] + 3 * 58,
            "lines sit in the gaps after Recent and after Favorites");
    require(view.tab_list.front().icon == Icon::Recent && view.tab_list.front().active,
            "Recent comes first");
    require((picker.scroll_room(grid.x + 5, grid.y + 5) == ScrollRoom{false, true}),
            "the grid scrolls forward from its start");
    require(!picker.scroll_room(view.tab_list[1].bounds.x + 5, view.tab_list[1].bounds.y + 5),
            "tabs that fit do not scroll");
    require(!picker.scroll_room(tabs.x + tabs.width - 5, tabs.y + 5),
            "nor does the tab row's empty space");
    require(!picker.scroll_room(grid.x + 5, grid.y - 5), "nor the gap above the grid");
    const auto* first = cell(view, "s0");
    const auto* second = cell(view, "s1");
    const auto* sixth = cell(view, "s5");
    require(first && second && sixth, "smileys are in view");
    require(second->bounds.x == first->bounds.x && second->bounds.y > first->bounds.y,
            "cells fill down each column");
    require(sixth->bounds.x > first->bounds.x && sixth->bounds.y == first->bounds.y, "then across");

    // A tap types on release, over the same cell.
    auto [x, y] = center(first->bounds);
    require(picker.down(1, x, y, 0).redraw, "pressing a cell shows it");
    auto event = picker.up(1, x, y, 0);
    require(event.type == "s0" && event.typed == &catalog.entries[0], "a released cell types");
    picker.down(1, x, y, 0);
    picker.move(1, x, y + first->bounds.height, 0);
    require(picker.up(1, x, y + first->bounds.height, 0).type.empty(),
            "releasing elsewhere types nothing");

    // A drag scrolls and types nothing.
    picker.down(1, x, y, 0);
    picker.move(1, x - 5, y, 0);
    require(picker.scroll_offset() == 0, "a few pixels still count as a tap");
    picker.move(1, x - 20, y, 0);
    require(picker.scroll_offset() == 0, "so does an unsteady hand's 20 px");
    picker.move(1, x - 120, y, 0);
    require(picker.scroll_offset() == 120, "dragging scrolls the grid");
    require(picker.up(1, x - 120, y, 0).type.empty(), "a drag types nothing");
    picker.down(1, x, y, 0);
    picker.move(1, x + 1000, y, 0);
    picker.up(1, x + 1000, y, 0);
    require(picker.scroll_offset() == 0, "scrolling stops at the start");

    // An emoji without tones starts scrolling sooner than one being held for its tones.
    picker.down(1, x, y, 0.5);
    picker.move(1, x - 28, y, 0.6);
    picker.up(1, x - 28, y, 0.7);
    require(picker.scroll_offset() == 28, "a small move on a plain emoji scrolls");
    picker.down(1, x + 28, y, 0.8);
    picker.move(1, x + 56, y, 0.9);
    picker.up(1, x + 56, y, 1.0);
    require(picker.scroll_offset() == 0, "and back");

    // A quick drag glides on after release, slowing until it stops; a press catches it.
    picker.down(1, x, y, 1);
    for (int i = 1; i <= 6; ++i) {
        picker.move(1, x - 24.0 * i, y, 1 + .02 * i); // 1200 pixels a second.
    }
    picker.up(1, x - 144, y, 1.12);
    require(picker.gliding(), "a quick drag glides");
    require(picker.scroll_offset() == 144, "the release itself does not jump");
    // The VR loop's frame time can precede the release's own time.
    picker.tick(1.11);
    picker.tick(1.12);
    require(picker.gliding() && picker.scroll_offset() == 144, "a tick no later than the release waits");
    picker.tick(1.12 + 1.0 / 60);
    const double after_frame = picker.scroll_offset();
    require(after_frame > 160 && after_frame < 170, "the glide starts at the release speed");
    for (int frame = 2; frame < 300 && picker.gliding(); ++frame) {
        picker.tick(1.12 + frame / 60.0);
    }
    require(!picker.gliding(), "the glide stops by itself");
    const double glided = picker.scroll_offset() - 144;
    require(glided > 380 && glided < 430, "it covers about a third of a second of the release speed");
    {
        // Near its end the glide moves less than a pixel a frame; the view shows whole pixels.
        picker.reset();
        picker.down(1, x, y, 80);
        picker.move(1, x - 30, y, 80.075);
        picker.up(1, x - 30, y, 80.08);
        int unchanged = 0, frames = 0;
        auto last = picker.view();
        for (double now = 80.08 + 1.0 / 60; picker.gliding() && frames < 600;
             now += 1.0 / 60, ++frames) {
            picker.tick(now);
            const auto next = picker.view();
            unchanged += next == last;
            last = next;
        }
        require(unchanged >= 5, "sub-pixel glide frames leave the view as it was");
    }
    picker.reset();
    picker.down(1, x, y, 10);
    picker.move(1, x - 100, y, 10.1);
    picker.move(1, x - 100, y, 10.25);
    picker.up(1, x - 100, y, 10.3);
    require(!picker.gliding(), "pausing before release leaves nothing to glide");
    picker.reset();
    picker.down(1, x, y, 20);
    picker.move(1, x - 150, y, 20.05);
    picker.up(1, x - 150, y, 20.06);
    picker.tick(20.1);
    require(picker.gliding(), "glides again");
    event = picker.down(1, x, y, 20.12);
    require(!picker.gliding(), "a press catches the glide");
    require(picker.up(1, x, y, 20.15).type.empty(), "and its release types nothing");
    picker.down(1, x, y, 21);
    picker.move(1, x - 150, y, 21.05);
    picker.up(1, x - 150, y, 21.06);
    require(picker.scroll(x, y, 1) && !picker.gliding(), "the stick stops a glide");
    picker.down(1, x, y, 22);
    picker.move(1, x - 150, y, 22.05);
    picker.up(1, x - 150, y, 22.06);
    picker.cancel();
    require(!picker.gliding(), "cancelling stops a glide");
    picker.reset();
    // A glide past either end overshoots a little and settles back on it.
    for (const bool forward : {true, false}) {
        picker.reset();
        const double limit = picker.scroll_limit();
        // Two cells from the end it will run past.
        picker.scroll(x, y, forward ? limit / (2 * grid.height / 5) - 1 : 1);
        const double start = picker.scroll_offset();
        const double step = forward ? -40 : 40; // 2000 pixels a second toward the end.
        picker.down(1, x, y, 40);
        for (int i = 1; i <= 5; ++i) {
            picker.move(1, x + step * i, y, 40 + .02 * i);
        }
        picker.up(1, x + step * 5, y, 40.1);
        require(picker.gliding() || picker.scroll_offset() != start, "the fling glides");
        const double end = forward ? limit : 0;
        double furthest = 0;
        for (int frame = 1; frame < 600 && picker.gliding(); ++frame) {
            picker.tick(40.1 + frame / 60.0);
            furthest = std::max(furthest,
                                forward ? picker.scroll_offset() - end : end - picker.scroll_offset());
        }
        require(furthest > 20 && furthest < 70, "it runs a little past the end");
        require(!picker.gliding() && picker.scroll_offset() == end, "and settles exactly on it");
        require((picker.scroll_room(grid.x + 5, grid.y + 5) == ScrollRoom{forward, !forward}),
                "at an end the grid only scrolls back");
    }
    // A fast fling, or one ticked late, overshoots no more than a slow one.
    for (const double frame : {1.0 / 60, .1}) {
        picker.reset();
        picker.scroll(x, y, 1); // 116 px from the start.
        picker.down(1, x, y, 90);
        picker.move(1, x + 100, y, 90.0167);
        picker.up(1, x + 100, y, 90.017); // About 5900 px a second toward the start.
        double furthest = 0;
        for (double now = 90.017 + frame; picker.gliding() && now < 100; now += frame) {
            picker.tick(now);
            furthest = std::max(furthest, -picker.scroll_offset());
        }
        require(furthest > 20 && furthest < 70, "a fast fling bounces no further than a slow one");
        require(!picker.gliding() && picker.scroll_offset() == 0, "and settles on the end");
    }
    // A press during the bounce puts the grid back on its end.
    picker.reset();
    picker.scroll(x, y, 1);
    picker.down(1, x, y, 50);
    picker.move(1, x + 60, y, 50.02);
    picker.up(1, x + 100, y, 50.04);
    double now = 50.04;
    while (picker.gliding() && picker.scroll_offset() >= 0 && now < 51) {
        picker.tick(now += 1.0 / 60);
    }
    require(picker.gliding() && picker.scroll_offset() < 0, "bouncing past the start");
    picker.down(1, x, y, now);
    require(picker.scroll_offset() == 0 && !picker.gliding(), "a press puts it back at the start");
    picker.up(1, x, y, now);
    // A drag from empty grid space, here the empty Recent, scrolls too, and a tap there types nothing.
    picker.reset();
    picker.down(1, grid.x + 5, grid.y + 5, 60);
    require(picker.up(1, grid.x + 5, grid.y + 5, 60.1).type.empty(), "empty space types nothing");
    picker.down(1, grid.x + 5, grid.y + 5, 61);
    picker.move(1, grid.x - 95, grid.y + 5, 61.5);
    picker.up(1, grid.x - 95, grid.y + 5, 62);
    require(picker.scroll_offset() == 100, "a drag from empty space scrolls");
    // The tab row never glides.
    const auto tabs_center = center(picker.view().tab_list[1].bounds);
    picker.down(1, tabs_center.first, tabs_center.second, 30);
    picker.move(1, tabs_center.first - 150, tabs_center.second, 30.05);
    picker.up(1, tabs_center.first - 150, tabs_center.second, 30.06);
    require(!picker.gliding(), "the tab row does not glide");

    // Only one press at a time.
    picker.down(1, x, y, 0);
    require(!picker.down(2, x, y, 0).redraw, "another hand's press waits");
    picker.cancel_pointer(1);
    require(picker.up(1, x, y, 0).type.empty(), "a cancelled press types nothing");

    // A stick step keeps the hover, on whatever is now under the laser.
    {
        picker.reset();
        const auto hovered_before = picker.view();
        const auto [hx, hy] = center(hovered_before.cells[2].bounds);
        picker.move(1, hx, hy, 0);
        picker.scroll(hx, hy, 1);
        const auto after = picker.view();
        require(std::count_if(after.cells.begin(), after.cells.end(),
                              [&](const auto& c) { return c.hovered && c.bounds.contains(hx, hy); }) ==
                    1,
                "the cell now under the laser is hovered");
        picker.cancel();
    }
    // Stick notches scroll; tabs jump to their category.
    require(picker.scroll(x, y, 1) && picker.scroll_offset() > 0, "the stick scrolls the grid");
    require(!picker.scroll(x, y, -1000) || picker.scroll_offset() == 0, "and stops at the start");
    view = picker.view();
    const auto flags = std::find_if(view.tab_list.begin(), view.tab_list.end(),
                                    [](const auto& tab) { return tab.icon == Icon::Flags; });
    std::tie(x, y) = center(flags->bounds);
    picker.down(1, x, y, 0);
    picker.up(1, x, y, 0);
    view = picker.view();
    require(picker.scroll_offset() == picker.scroll_limit() && cell(view, "f29"),
            "a tab jumps to its category");
    require(std::find_if(
                view.tab_list.begin(), view.tab_list.end(),
                [](const auto& tab) {
                    return tab.active;
                })->icon == Icon::Flags,
            "the chosen tab stays active at the end of the strip");

    // Holding a toned emoji opens its tones; the choice types and becomes the tone.
    picker.reset();
    picker.scroll(grid.x + 1, grid.y + 1, 7);
    view = picker.view();
    const auto* wave = cell(view, "wave");
    require(wave, "the toned emoji is in view");
    std::tie(x, y) = center(wave->bounds);
    picker.down(1, x, y, 10);
    picker.move(1, x + 14, y - 14, 10.2);
    require(!picker.tick(10.3).redraw, "a short hold does nothing");
    event = picker.tick(10.6);
    require(event.redraw && picker.popup_open(),
            "a long hold opens the tones, despite a slightly unsteady hand");
    require(!picker.scroll_room(x, y), "nothing scrolls while choosing a tone");
    view = picker.view();
    require(view.popup && view.popup->choices.size() == 6 && view.popup->choices[0].text == "wave" &&
                view.popup->choices[5].text == "wave5",
            "default first, then light to dark");
    // Releasing the hold, even on a tone, leaves the tones open; a click on one types it.
    const auto choice = center(view.popup->choices[3].bounds);
    require(picker.move(1, choice.first, choice.second, 10.7).redraw,
            "moving onto a tone highlights it");
    event = picker.up(1, choice.first, choice.second, 10.8);
    require(event.type.empty() && !event.tone && picker.popup_open(),
            "releasing the hold keeps the tones open");
    require(picker.view().popup->choices[3].hovered, "the tone under the laser stays highlighted");
    require(!picker.scroll(x, y, 1), "the grid stays put under open tones");
    picker.down(1, choice.first, choice.second, 11);
    event = picker.up(1, choice.first, choice.second, 11.1);
    require(event.type == "wave3" && event.tone == 3 && !picker.popup_open(),
            "a click on a tone types it, keeps it and closes the tones");
    require(cell(picker.view(), "wave3"), "the grid shows the new tone");
    auto tone_at = [&](std::size_t choice) {
        return center(picker.view().popup->choices[choice].bounds);
    };
    auto open_tones = [&](double at) {
        picker.down(1, x, y, at);
        picker.tick(at + .6);
        picker.up(1, x, y, at + .7);
        require(picker.popup_open(), "a hold opens the tones");
    };
    // A click anywhere else only closes them.
    open_tones(20);
    picker.down(1, grid.x + grid.width - 1, grid.y + grid.height - 1, 21);
    require(!picker.popup_open() && !picker.pressed(1), "a click outside the tones closes them");
    require(picker.up(1, grid.x + grid.width - 1, grid.y + grid.height - 1, 21.1).type.empty() &&
                picker.scroll_offset() > 0,
            "and does nothing else");
    // A click starts and ends on the same tone.
    open_tones(22);
    const auto [three_x, three_y] = tone_at(3);
    const auto [five_x, five_y] = tone_at(5);
    picker.down(1, three_x, three_y, 23);
    picker.move(1, five_x, five_y, 23.05);
    event = picker.up(1, five_x, five_y, 23.1);
    require(event.type.empty() && picker.popup_open(), "a press slid to another tone types nothing");
    picker.down(1, five_x, five_y, 24);
    event = picker.up(1, five_x, five_y, 24.1);
    require(event.type == "wave5" && event.tone == 5, "a click on another tone types that one");
    // Outside Recent and Favorites, moving the held laser does not lift.
    picker.down(1, x, y, 25);
    picker.tick(25.6);
    picker.move(1, x + 100, y + 40, 25.7);
    require(picker.popup_open() && !picker.lifted(), "a held move keeps the tones of a category emoji");
    picker.up(1, x + 100, y + 40, 25.8);
    picker.cancel();
    require(!picker.popup_open(), "cancelling closes the tones");
    view = picker.view();
    const auto* plain = cell(view, "s39");
    if (plain) {
        std::tie(x, y) = center(plain->bounds);
        picker.down(1, x, y, 30);
        require(!picker.tick(31).redraw, "an untoned emoji has no tones");
        require(picker.up(1, x, y, 0).type == "s39", "and types once on release");
    }

    // New content, such as an emoji joining Recent, keeps another press and its tone popup.
    picker.set_content(sections(catalog), 0, false);
    picker.reset();
    picker.scroll(grid.x + 1, grid.y + 1, 7);
    {
        const auto held_view = picker.view();
        const auto [hx, hy] = center(cell(held_view, "wave")->bounds);
        picker.down(2, hx, hy, 70);
        picker.tick(70.6);
        require(picker.popup_open(), "the other hand holds a tone popup");
        picker.set_content(sections(catalog, 1), 0, false);
        require(picker.popup_open() && picker.pressed(2), "Recent gaining an emoji keeps it");
        require(picker.view().popup->choices[0].text == "wave", "on the same emoji");
        picker.cancel();
    }

    // Images are asked for in view first, then outward, each once, up to a limit.
    {
        picker.set_content(sections(catalog, 3), 0, false);
        picker.reset();
        picker.scroll(grid.x + 1, grid.y + 1, 3);
        const auto in_view = picker.view();
        const auto all = picker.glyph_order(10000);
        std::vector<std::string> visible;
        for (const auto& c : in_view.cells) {
            if (!c.clear) {
                visible.push_back(c.text);
            }
        }
        require(std::equal(visible.begin(), visible.end(), all.begin()),
                "cells in view come first, in order");
        require(all.size() == catalog.entries.size() + 3, "then every other emoji, Recent's too");
        require(picker.glyph_order(7).size() == 7, "no more than the limit");
        const auto& next = all[visible.size()];
        require(next != all.back(), "outward from the view, not to one end first");
    }

    // Recent: reserved width, column order, Clear in its bottom-right cell.
    picker.set_content(sections(catalog), 0, false);
    picker.reset();
    const auto empty_start = cell(picker.view(), "s0")->bounds;
    for (const std::size_t count : {std::size_t{1}, std::size_t{17}, std::size_t{29}, std::size_t{40}}) {
        picker.set_content(sections(catalog, count), 0, false);
        picker.reset();
        view = picker.view();
        const auto clear =
            std::find_if(view.cells.begin(), view.cells.end(), [](const auto& c) { return c.clear; });
        require(clear != view.cells.end(), "Recent has Clear");
        require(std::next(clear) != view.cells.end() && std::next(clear)->bounds == empty_start,
                "Recent keeps its width however full it is");
        const double cell_size = view.cells.front().bounds.width;
        const int column = static_cast<int>(std::lround((clear->bounds.x - grid.x) / cell_size));
        require(clear->bounds.y + clear->bounds.height == grid.y + grid.height,
                "Clear sits on the bottom row");
        require(column == EmojiPicker::recent_columns - 1, "Clear sits in Recent's last column");
        const auto shown =
            std::count_if(view.cells.begin(), clear, [](const auto& c) { return !c.clear; });
        require(static_cast<std::size_t>(shown) == std::min(count, picker.recent_capacity()),
                "Recent shows what fits beside Clear");
        std::tie(x, y) = center(clear->bounds);
        picker.down(1, x, y, 0);
        require(picker.up(1, x, y, 0).clear, "Clear empties Recent");
    }
    require(picker.recent_capacity() == 29, "Recent holds six columns less Clear");
}

// Favorites: hold an emoji in Recent to lift it, drop it into Favorites to
// add it, drag a favorite within them to reorder or out of them to remove it.
void favorites_tests() {
    const auto catalog = sample_catalog();
    const Rect tabs{100, 100, 900, 50}, grid{100, 170, 700, 290};
    const double size = 58; // 290 / 5 rows
    auto content = [&](std::vector<std::string> favorites, bool toned_recent = false) {
        auto result = sections(catalog, 3); // s0, s1, s2 in Recent
        if (toned_recent) {
            result[0].insert(result[0].begin(), catalog.find("wave"));
        }
        for (const auto& base : favorites) {
            result[1].push_back(catalog.find(base));
        }
        return result;
    };
    EmojiPicker picker;
    picker.set_geometry(tabs, grid);
    picker.set_content(content({}), 0, false);
    // Favorites start after Recent's six columns and a half-cell gap.
    const double favorites_x = grid.x + 6 * size + size / 2;
    auto slot_center = [&](int index) {
        return std::pair{favorites_x + (index / 5) * size + size / 2,
                         grid.y + (index % 5) * size + size / 2};
    };
    auto recent = [&](const std::string& text) { return center(cell(picker.view(), text)->bounds); };
    auto lift = [&](std::pair<double, double> at, double now) {
        picker.down(1, at.first, at.second, now);
        picker.move(1, at.first + 10, at.second + 10, now + .1); // An unsteady hand.
        picker.tick(now + .6);
    };
    double now = 100;

    // A short press types as before; a hold lifts it.
    auto [x, y] = recent("s0");
    picker.down(1, x, y, now);
    require(picker.up(1, x, y, now + .2).type == "s0", "a tap in Recent types");
    lift({x, y}, now += 1);
    require(picker.lifted(), "a hold in Recent lifts the emoji");
    auto view = picker.view(words);
    require(view.lifted && view.lifted->text == "s0" && !view.lifted->removing, "it follows the laser");
    require(cell(view, "s0")->pressed, "its place in Recent stays lit");
    require(!view.favorites_hint.empty(), "the hint stays until it would land");
    auto [fx, fy] = slot_center(0);
    picker.move(1, fx, fy, now + .7);
    view = picker.view(words);
    require(std::count_if(view.cells.begin(), view.cells.end(), [](const auto& c) { return c.slot; }) ==
                    1 &&
                view.favorites_hint.empty(),
            "over Favorites a slot shows where it lands");
    auto event = picker.up(1, fx, fy, now + .8);
    require(event.type.empty() && event.favorites == std::vector<std::string>{"s0"},
            "dropping it there adds it and types nothing");
    require(!picker.lifted() && !picker.view().lifted, "the drop ends the lift");

    // A drop before the first favorite inserts it there.
    picker.set_content(content({"s0"}), 0, false);
    lift(recent("s1"), now += 1);
    std::tie(fx, fy) = slot_center(0);
    picker.move(1, fx, fy, now + .7);
    event = picker.up(1, fx, fy, now + .8);
    require((event.favorites == std::vector<std::string>{"s1", "s0"}),
            "a drop on a favorite goes before it");
    // A drop past the end lands at the end.
    picker.set_content(content({"s1", "s0"}), 0, false);
    lift(recent("s2"), now += 1);
    std::tie(fx, fy) = slot_center(14);
    picker.move(1, fx, fy, now + .7);
    event = picker.up(1, fx, fy, now + .8);
    require((event.favorites == std::vector<std::string>{"s1", "s0", "s2"}),
            "a drop past the end appends");
    // Released anywhere else, an emoji from Recent changes nothing.
    picker.set_content(content({"s1", "s0", "s2"}), 0, false);
    lift(recent("s0"), now += 1);
    picker.move(1, grid.x + grid.width - 10, grid.y + 10, now + .7);
    require(!picker.view().lifted->removing, "an emoji from Recent is never removed");
    event = picker.up(1, grid.x + grid.width - 10, grid.y + 10, now + .8);
    require(!event.favorites && event.type.empty(), "dropping it outside Favorites does nothing");
    // From Recent onto its own favorite elsewhere, it moves rather than doubles.
    lift(recent("s2"), now += 1);
    std::tie(fx, fy) = slot_center(0);
    picker.move(1, fx, fy, now + .7);
    event = picker.up(1, fx, fy, now + .8);
    require((event.favorites == std::vector<std::string>{"s2", "s1", "s0"}), "a favorite appears once");

    // Reorder within Favorites.
    picker.set_content(content({"s2", "s1", "s0"}), 0, false);
    lift(slot_center(0), now += 1);
    view = picker.view();
    require(view.lifted && view.lifted->text == "s2", "a held favorite lifts");
    require(!cell(view, "s2")->pressed, "and lights nothing in Recent");
    require(std::none_of(view.cells.begin(), view.cells.end(),
                         [&](const auto& c) { return c.text == "s2" && c.bounds.x == favorites_x; }) &&
                std::any_of(view.cells.begin(), view.cells.end(),
                            [&](const auto& c) { return c.slot && c.bounds.x == favorites_x; }),
            "and leaves its place to a slot under the laser");
    std::tie(fx, fy) = slot_center(2);
    picker.move(1, fx, fy, now + .7);
    event = picker.up(1, fx, fy, now + .8);
    require((event.favorites == std::vector<std::string>{"s1", "s0", "s2"}), "dropping it reorders");
    // Remove by dropping outside Favorites.
    picker.set_content(content({"s1", "s0", "s2"}), 0, false);
    lift(slot_center(1), now += 1);
    picker.move(1, grid.x + grid.width - 10, grid.y + 10, now + .7);
    require(picker.view().lifted->removing, "outside Favorites it shows it would go");
    event = picker.up(1, grid.x + grid.width - 10, grid.y + 10, now + .8);
    require((event.favorites == std::vector<std::string>{"s1", "s2"}),
            "and dropping it there removes it");
    // A tap on a favorite types it.
    picker.set_content(content({"s1", "s2"}), 0, false);
    std::tie(fx, fy) = slot_center(0);
    picker.down(1, fx, fy, now += 1);
    event = picker.up(1, fx, fy, now + .1);
    require(event.type == "s1" && !event.recent && !event.favorites, "a tap on a favorite types it");

    // Canceling a lift, as hiding or losing the laser does, changes nothing.
    lift(slot_center(0), now += 1);
    picker.cancel_pointer(1);
    view = picker.view();
    require(!picker.lifted() && !view.lifted && cell(view, "s1") &&
                std::none_of(view.cells.begin(), view.cells.end(), [](const auto& c) { return c.slot; }),
            "a cancelled lift puts the favorite back");
    require(!picker.up(1, fx, fy, now + 1).favorites, "and its release does nothing");
    lift(recent("s0"), now += 1);
    picker.cancel();
    require(!picker.lifted(), "cancelling everything ends a lift");

    // The dead zones: a move past 32 px before the hold scrolls instead.
    picker.set_content(content({}), 0, false);
    std::tie(x, y) = recent("s0");
    picker.down(1, x, y, now += 1);
    picker.move(1, x - 28, y, now + .1);
    picker.tick(now + .6);
    require(picker.lifted(), "28 px still holds an emoji in Recent");
    picker.cancel_pointer(1);
    picker.down(1, x, y, now += 1);
    picker.move(1, x - 40, y, now + .1);
    picker.tick(now + .6);
    require(!picker.lifted() && picker.scroll_offset() == 40, "40 px scrolls the grid");
    picker.up(1, x - 40, y, now + .7);
    picker.reset();
    // Other categories only type and show tones.
    {
        const auto at = center(cell(picker.view(), "s5")->bounds);
        picker.down(1, at.first, at.second, now += 1);
        picker.tick(now + .6);
        require(!picker.lifted(), "an emoji outside Recent and Favorites does not lift");
        picker.cancel();
    }

    // A toned emoji in Recent: its hold opens the tones; still holding, a move
    // closes them and lifts it, while a release leaves them open for a click.
    picker.set_content(content({}, true), 0, false);
    std::tie(x, y) = recent("wave");
    picker.down(1, x, y, now += 1);
    picker.tick(now + .6);
    require(picker.popup_open() && !picker.lifted(), "holding a toned emoji in Recent opens its tones");
    const auto choice = center(picker.view().popup->choices[4].bounds);
    picker.move(1, x + 20, y - 20, now + .7);
    require(picker.popup_open() && !picker.lifted(), "a held hand may wobble");
    picker.move(1, choice.first, choice.second, now + .8);
    require(!picker.popup_open() && picker.lifted(),
            "moving on while held lifts it, even toward the tones");
    picker.move(1, slot_center(0).first, slot_center(0).second, now + .9);
    event = picker.up(1, slot_center(0).first, slot_center(0).second, now + 1);
    require(event.favorites == std::vector<std::string>{"wave"} && event.type.empty(),
            "a toned emoji is kept without its tone");
    picker.down(1, x, y, now += 2);
    picker.tick(now + .6);
    event = picker.up(1, x, y, now + .7);
    require(picker.popup_open() && !event.favorites && event.type.empty(),
            "released, the tones stay open");
    const auto tone = center(picker.view().popup->choices[4].bounds);
    picker.down(1, tone.first, tone.second, now + 1);
    event = picker.up(1, tone.first, tone.second, now + 1.1);
    require(event.type == "wave4" && event.recent && !event.favorites, "and a click on one types it");

    // A full Favorites takes no new emoji, but still reorders.
    {
        std::vector<std::string> full;
        for (std::size_t i = 0; i < EmojiPreferences::max_favorites; ++i) {
            full.push_back("s" + std::to_string(3 + i % 37));
        }
        full.resize(37); // the sample has 37 smileys besides Recent's three
        for (std::size_t i = 0; full.size() < EmojiPreferences::max_favorites; ++i) {
            full.push_back("f" + std::to_string(i));
        }
        picker.set_content(content(full), 0, false);
        picker.reset();
        lift(recent("s0"), now += 1);
        std::tie(fx, fy) = slot_center(0);
        picker.move(1, fx, fy, now + .7);
        require(!picker.up(1, fx, fy, now + .8).favorites, "a full Favorites takes nothing new");
        // Favorites kept but not drawn by this font count too: with one of
        // them, 39 shown is full, so no new emoji displaces it.
        full.pop_back();
        picker.set_content(content(full), 0, false);
        picker.set_favorite_capacity(EmojiPreferences::max_favorites - 1);
        lift(recent("s0"), now += 1);
        picker.move(1, fx, fy, now + .7);
        require(!picker.up(1, fx, fy, now + .8).favorites, "a hidden favorite counts toward the limit");
        picker.set_favorite_capacity(EmojiPreferences::max_favorites);
        lift(recent("s0"), now += 1);
        picker.move(1, fx, fy, now + .7);
        require(picker.up(1, fx, fy, now + .8).favorites.has_value(), "with room, it is added");
    }

    // The carried emoji is drawn first, wherever the grid scrolls.
    picker.set_content(content({"f29"}), 0, false);
    picker.reset();
    lift(slot_center(0), now += 1);
    require(picker.lifted() && picker.glyph_order(1) == std::vector<std::string>{"f29"},
            "a lifted favorite's glyph comes first");
    for (int i = 0; i < 10; ++i) {
        picker.scroll(grid.x + 100, grid.y + 100, 1);
    }
    require(picker.glyph_order(1) == std::vector<std::string>{"f29"},
            "and stays first after the grid scrolls away from it");
    picker.cancel();

    // Near the grid's edge a lifted emoji scrolls the grid, and the stick moves it too.
    picker.set_content(content({}), 0, false);
    picker.reset();
    lift(recent("s0"), now += 1);
    picker.move(1, grid.x + grid.width - 2, grid.y + 100, now + .7);
    for (int i = 0; i < 10; ++i) {
        picker.tick(now + .7 + i * .05);
    }
    require(picker.scroll_offset() > 100, "the right edge scrolls the grid toward it");
    const double edge = picker.scroll_offset();
    require(picker.scroll(grid.x + 100, grid.y + 100, -1) && picker.scroll_offset() < edge,
            "the stick still scrolls under a lifted emoji");
    picker.cancel();
}
struct TextSink : KeySink {
    std::vector<std::pair<int, int>> events;
    std::vector<std::string> text;
    bool reject{}; // The target refuses text.
    void send(int code, int value) override { events.emplace_back(code, value); }
    bool text_available() override { return true; }
    bool commit_text(const std::string& value) override {
        if (reject) {
            return false;
        }
        text.push_back(value);
        return true;
    }
};
std::pair<double, double> key_center(const App& app, const std::string& action) {
    const auto view = app.view();
    for (const auto& key : view.layout->keys) {
        if (key.action == action) {
            return center(panel_rect(view, key.bounds));
        }
    }
    throw std::runtime_error("key not found");
}
void wait_for_emoji(App& app) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
        app.tick(monotonic_seconds());
        if (!app.emoji_open() || app.emoji_settled()) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    throw std::runtime_error("emoji images never finished");
}

// Emoji type through App's text output, so a local editor can receive them.
struct RecordedText : TextOutput {
    std::vector<std::string> commits;
    bool text_press(unsigned, const std::string&, double) override { return false; }
    bool commit_text(const std::string& text) override {
        commits.push_back(text);
        return true;
    }
    bool replaces_text() override { return false; }
    bool replace_text(std::size_t, const std::string&) override { return false; }
    bool taps_then_text(int, std::size_t, const std::string&) override { return false; }
};
void text_output_tests() {
    TemporaryDirectory directory;
    TextSink sink;
    RecordedText recorded;
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    options.text_output = &recorded;
    App app(options, sink);
    const auto [px, py] = key_center(app, "picker");
    app.down(0, px, py, 1);
    app.up(0, px, py);
    wait_for_emoji(app);
    if (!app.emoji_open()) {
        std::cout << "No color emoji font here; skipping the emoji text output check.\n";
        return;
    }
    const auto view = app.view();
    const auto* grin = cell(*view.emoji, "😀");
    require(grin, "the first smiley is in view");
    const auto [x, y] = center(grin->bounds);
    app.down(0, x, y, 2);
    app.up(0, x, y);
    require(recorded.commits == std::vector<std::string>{"😀"} && sink.text.empty(),
            "an emoji types through the text output and nothing reaches the target past it");
}

// Through App: a lifted Recent emoji dropped into Favorites is saved in
// emoji.json when the picker closes and shows again after a restart; a lift
// cut short by closing changes nothing.
void app_favorites_tests() {
    TemporaryDirectory directory;
    std::ofstream(directory.path / "emoji.json")
        << R"({"schema_version":1,"tone":0,"recent":["😀","❤️"]})";
    TextSink sink;
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    auto open = [&](App& app) {
        const auto [x, y] = key_center(app, "picker");
        app.down(0, x, y, 1);
        app.up(0, x, y);
        wait_for_emoji(app);
        return app.emoji_open();
    };
    {
        App app(options, sink);
        if (!open(app)) {
            std::cout << "No color emoji font here; skipping the favorites round trip.\n";
            return;
        }
        auto view = app.view();
        const auto heart = center(cell(*view.emoji, "❤️")->bounds);
        const double size = view.emoji->cells.front().bounds.width;
        const auto& grid = view.emoji->grid;
        const double fx = grid.x + 6.5 * size + size / 2, fy = grid.y + size / 2;
        double now = monotonic_seconds();
        app.down(0, heart.first, heart.second, now);
        app.tick(now + .6);
        require(app.view().emoji->lifted.has_value(), "holding a recent emoji lifts it");
        app.move(0, fx, fy);
        app.up(0, fx, fy);
        require(sink.text.empty(), "dropping it types nothing");
        require(load_emoji_preferences(directory.path / "emoji.json").favorites ==
                    std::vector<std::string>{"❤️"},
                "a drop is saved at once, before the picker closes");
        view = app.view();
        require(std::any_of(view.emoji->cells.begin(), view.emoji->cells.end(),
                            [&](const auto& c) {
                                return c.text == "❤️" && std::abs(c.bounds.x - fx + size / 2) < 1;
                            }),
                "it shows in Favorites at once");
        // Summoning mid-lift closes the picker, as hiding does, and puts the emoji back.
        const auto grin = center(cell(*view.emoji, "😀")->bounds);
        now = monotonic_seconds();
        app.down(0, grin.first, grin.second, now);
        app.tick(now + .6);
        require(app.view().emoji->lifted.has_value(), "a second lift");
        app.summon();
        require(!app.emoji_open() && !app.pointer_pressed(0), "closing ends the press");
    }
    const auto saved = load_emoji_preferences(directory.path / "emoji.json");
    require(saved.favorites == std::vector<std::string>{"❤️"}, "favorites are saved beside recent emoji");
    App app(options, sink);
    require(open(app), "the picker opens again");
    const auto view = app.view();
    const double size = view.emoji->cells.front().bounds.width;
    require(std::any_of(view.emoji->cells.begin(), view.emoji->cells.end(),
                        [&](const auto& c) {
                            return c.text == "❤️" &&
                                   std::abs(c.bounds.x - (view.emoji->grid.x + 6.5 * size)) < 1;
                        }),
            "and Favorites shows it after a restart");
}
// With FRAMEKEYBOARD_TEST_RENDER_DIR, an image of a held emoji's skin tones.
void tone_render() {
    const auto* render = std::getenv("FRAMEKEYBOARD_TEST_RENDER_DIR");
    if (!render) {
        return;
    }
    TemporaryDirectory directory;
    TextSink sink;
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    App app(options, sink);
    const auto [px, py] = key_center(app, "picker");
    app.down(0, px, py, 1);
    app.up(0, px, py);
    wait_for_emoji(app);
    if (!app.emoji_open()) {
        return;
    }
    const auto [tx, ty] =
        center(app.view().emoji->tab_list[3].bounds); // after Recent, Favorites, Smileys
    app.down(0, tx, ty, monotonic_seconds());
    app.up(0, tx, ty);
    // The grid glides to the tab; a press during the glide only stops it.
    for (const double until = monotonic_seconds() + 1.5; monotonic_seconds() < until;) {
        app.tick(monotonic_seconds());
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    wait_for_emoji(app);
    // Waving hands are among the people, a little way down the tab.
    const auto people = app.view();
    const auto* wave = cell(*people.emoji, "👋");
    require(wave, "the people tab shows a waving hand");
    const auto [x, y] = center(wave->bounds);
    const double now = monotonic_seconds();
    app.down(0, x, y, now);
    app.tick(now + .6);
    wait_for_emoji(app);
    require(app.view().emoji->popup.has_value(), "holding it opens its skin tones");
    app.paint(monotonic_seconds());
    app.renderer.write_png(fs::path(render) / "framekeyboard-emoji-tones.png");
    app.cancel_pointer(0);
}
// The keys the picker takes from the keyboard stay where they were as it
// opens, also over a reading line: Japanese romaji, Chinese and Korean.
// The keys the picker keeps (the emoji key as Back, Cut, Copy, Paste and
// any other) stand on the normal layout's whole pixels as it opens (draw_key
// rounds each key's corner), in every shipped layout and the band's
// languages, numpad shown and hidden, bar on and off (R374).
void side_keys_stay() {
    const auto profiles = load_profiles({}, {});
    std::vector<std::pair<std::string, std::string>> cases;
    for (const auto& [id, layout] : profiles.layouts) {
        cases.emplace_back(id, profiles.languages.contains(layout.language) ? layout.language : "en-us");
    }
    cases.emplace_back("en-us-full", "ja-romaji");
    cases.emplace_back("en-us-full", "ko-kr");
    cases.emplace_back("en-us-full", "zh-cn-pinyin");
    // Only the keys the picker carries over from the layout: Cut, Copy and
    // Paste, and the emoji key as Back. Its own arrows, Enter and Space are
    // laid out anew, and a flick layout's emoji key moves into the side column.
    using Pixels = std::map<std::string, std::array<double, 4>>;
    const auto pixels = [](const PanelView& view) {
        Pixels result;
        for (const auto& key : view.layout->keys) {
            if (!hidden_key(view, key) &&
                (key.action_kind == ActionKind::Shortcut || key.action_kind == ActionKind::Emoji)) {
                const auto r = panel_rect(view, key.bounds);
                result[key.id] = {std::round(r.x), std::round(r.y), r.width, r.height};
            }
        }
        return result;
    };
    for (const auto& [layout, language] : cases) {
        for (const bool hide : {false, true}) {
            for (const bool bar : {false, true}) {
                TemporaryDirectory directory;
                std::ofstream(directory.path / "config.json")
                    << R"({"schema_version":1,"active":{"layout":")" << layout << R"(","language":")"
                    << language << R"(","theme":"graphite"},"hide_numpad":)" << (hide ? "true" : "false")
                    << R"(,"shortcuts":)" << (bar ? "true" : "false") << "}";
                TextSink sink;
                Options options;
                options.config_dir = directory.path;
                options.mode = Mode::Vr;
                options.input = InputBackend::Ei;
                options.start_enabled = true;
                App app(options, sink);
                const std::string name = layout + " with " + language + (hide ? ", numpad hidden" : "") +
                                         (bar ? ", bar on" : "");
                const auto normal = pixels(app.view());
                const auto [x, y] = key_center(app, "picker");
                app.down(0, x, y, 1);
                app.up(0, x, y);
                wait_for_emoji(app);
                if (!app.emoji_open()) {
                    std::cout << "No color emoji font here; skipping the side keys check.\n";
                    return;
                }
                std::size_t shared = 0;
                for (const auto& [id, r] : pixels(app.view())) {
                    const auto before = normal.find(id);
                    if (before == normal.end()) {
                        continue;
                    }
                    if (id == "Emoji" && before->second[0] != r[0]) {
                        continue; // moved into the side column as Back, by design
                    }
                    ++shared;
                    if (before->second != r) {
                        throw std::runtime_error("the picker's " + id +
                                                 " stands on the normal layout's pixels: " + name);
                    }
                }
                if (shared < 1) {
                    throw std::runtime_error("the picker keeps the side keys: " + name);
                }
            }
        }
    }
}
void app_tests() {
    TemporaryDirectory directory;
    TextSink sink;
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    App app(options, sink);
    auto toggle = [&] {
        const auto [x, y] = key_center(app, "picker");
        require(app.down(0, x, y, 1), "the emoji key presses");
        app.up(0, x, y);
    };
    // Shift latched before opening must not reach the emoji or later keys.
    const auto [sx, sy] = key_center(app, "ShiftLeft");
    app.down(0, sx, sy, 1);
    app.up(0, sx, sy);
    require(!app.view().keyboard->modifiers().empty(), "Shift latches");
    toggle();
    require(app.emoji_open(), "the emoji key opens the picker");
    require(app.view().keyboard->modifiers().empty(), "opening releases latched modifiers");
    wait_for_emoji(app);
    if (!app.emoji_open()) {
        std::cout << "No color emoji font here; skipping picker typing checks.\n";
        return;
    }
    auto view = app.view();
    require(view.emoji && view.layout->keys.size() == 11, "the picker has its own keys");
    require(view.emoji->width == app.geometry().emoji->width, "geometry keeps the case width");
    const auto input = app.input_view();
    require(input.emoji && input.emoji->cells.empty() && input.emoji->width == view.emoji->width &&
                panel_case_bounds(input) == panel_case_bounds(view),
            "the input view skips the cells but keeps the case");
    const auto* grin = cell(*view.emoji, "😀");
    require(grin, "the first smiley is in view");
    auto [x, y] = center(grin->bounds);
    const auto [key_x, key_y] = key_center(app, "Enter");
    app.move(0, key_x, key_y);
    require(!app.scroll_room(0), "no scroll events over the picker's keys");
    const auto tab_row = app.view().emoji->tabs;
    app.move(0, tab_row.x + tab_row.width - 5, tab_row.y + 5);
    require(!app.scroll_room(0), "no scroll events over empty tab-row space");

    require(!app.move(0, x, y) && !app.down(0, x, y, 2), "emoji neither buzz on hover nor on press");
    require(app.scroll_room(0).has_value(), "scroll events over the grid");
    require(sink.text.empty(), "nothing types on press");
    app.up(0, x, y);
    require((sink.text == std::vector<std::string>{"😀"}), "the emoji types once on release, whole");
    require(app.emoji_open(), "the picker stays open");
    view = app.view();
    require(view.emoji->cells.front().text == "😀" && view.emoji->cells[1].clear,
            "an emoji from a category appears in Recent at once");
    // Another one goes first; choosing from Recent keeps its order.
    const auto* second = cell(*view.emoji, "😃");
    std::tie(x, y) = center(second->bounds);
    app.down(0, x, y, 2);
    app.up(0, x, y);
    view = app.view();
    require(view.emoji->cells[0].text == "😃" && view.emoji->cells[1].text == "😀",
            "the newest emoji from a category goes first");
    std::tie(x, y) = center(view.emoji->cells[1].bounds);
    app.down(0, x, y, 2);
    app.up(0, x, y);
    view = app.view();
    require(sink.text.back() == "😀" && view.emoji->cells[0].text == "😃" &&
                view.emoji->cells[1].text == "😀",
            "choosing from Recent does not reorder it");
    require(sink.events.empty(), "no key events reach the target");
    // Space types through the usual path.
    const auto [space_x, space_y] = key_center(app, "Space");
    app.down(0, space_x, space_y, 3);
    app.up(0, space_x, space_y);
    require(sink.text.back() == " ", "the picker's space bar types");
    toggle();
    require(!app.emoji_open(), "Back returns to the keyboard");
    require((load_emoji_preferences(directory.path / "emoji.json").recent ==
             std::vector<std::string>{"😃", "😀"}),
            "recent emoji are saved on closing");
    toggle();
    wait_for_emoji(app);
    view = app.view();
    require(view.emoji->cells[0].text == "😃" && view.emoji->cells[1].text == "😀" &&
                view.emoji->cells[2].clear,
            "Recent reopens as it was, then Clear");
    app.set_interaction_active(false);
    require(!app.emoji_open(), "hiding returns to the keyboard");
    app.set_interaction_active(true);
    app.show_settings();
    const auto card = app.view().cards.front().bounds;
    app.move(0, card.x + card.width / 2, card.y + card.height - 40);
    // Four cards no longer fit: the row scrolls toward the cut-off fourth.
    require(app.scroll_room(0).has_value(), "the settings row takes scroll events");
    app.back();

    // Tone images that arrive after the popup opens are drawn, even above the
    // grid's top row, outside the grid's own repaint area.
    {
        toggle();
        wait_for_emoji(app);
        const auto opened = app.view();
        const auto people = std::find_if(opened.emoji->tab_list.begin(), opened.emoji->tab_list.end(),
                                         [](const auto& tab) { return tab.icon == Icon::People; });
        const auto [tab_x, tab_y] = center(people->bounds);
        app.down(0, tab_x, tab_y, 5);
        app.up(0, tab_x, tab_y);
        const auto people_view = app.view();
        const auto* wave = cell(*people_view.emoji, "👋");
        require(wave && wave->bounds.y == people_view.emoji->grid.y,
                "the waving hand starts the People columns");
        const auto [wave_x, wave_y] = center(wave->bounds);
        app.down(0, wave_x, wave_y, 6);
        require(app.pointer_pressed(0), "an emoji press counts as pressed, so lost tracking cancels it");
        app.tick(6.6);
        wait_for_emoji(app);
        auto before = app.view();
        require(before.emoji->popup &&
                    before.emoji->popup->bounds.y + before.emoji->popup->bounds.height <
                        before.emoji->grid.y,
                "the top row's tones open above the grid");
        // As if no tone image had arrived yet.
        before.emoji_glyphs = nullptr;
        for (auto* cells : {&before.emoji->cells, &before.emoji->popup->choices}) {
            for (auto& c : *cells) {
                c.ready = false;
            }
        }
        PanelRenderer partial, full;
        partial.paint(before, 7, true);
        auto after = app.view();
        partial.paint(after, 7);
        full.paint(after, 7, true);
        require(partial.rgba() == full.rgba(), "late tone images reach the popup");
        // A tone whose emoji the target refuses does not stick.
        const auto [choice_x, choice_y] = center(after.emoji->popup->choices[3].bounds);
        app.move(0, choice_x, choice_y);
        app.up(0, choice_x, choice_y);
        require(app.view().emoji->popup.has_value(), "releasing the hold keeps the tones open");
        sink.reject = true;
        const auto typed = sink.text.size();
        app.down(0, choice_x, choice_y, 7.5);
        app.up(0, choice_x, choice_y);
        sink.reject = false;
        const auto rejected = app.view();
        require(sink.text.size() == typed && cell(*rejected.emoji, "👋") &&
                    !cell(*rejected.emoji, "👋🏽"),
                "a refused emoji leaves the tone as it was");
        app.down(0, wave_x, wave_y, 8);
        app.tick(8.6);
        app.up(0, wave_x, wave_y);
        app.down(0, choice_x, choice_y, 9);
        app.up(0, choice_x, choice_y);
        const auto toned = app.view();
        require(sink.text.back() == "👋🏽" && cell(*toned.emoji, "👋🏽"), "a sent one changes it");
        app.down(0, wave_x, wave_y, 9);
        app.cancel_pointer(0);
        require(!app.pointer_pressed(0) && !app.view().emoji->popup, "cancelling ends a press");
        toggle();
    }

    // An image arriving repaints only its own cell; one off-screen repaints nothing.
    {
        toggle();
        wait_for_emoji(app);
        auto missing = app.view();
        require(std::all_of(missing.emoji->cells.begin(), missing.emoji->cells.end(),
                            [](const auto& c) { return c.clear || c.ready; }),
                "every cell in view has its image once settled");
        missing.emoji->cells[5].ready = false;
        PanelRenderer partial;
        partial.paint(missing, 30, true);
        const auto arrived = app.view();
        require(partial.paint(arrived, 30), "a visible image arriving repaints");
        PanelRenderer full;
        full.paint(arrived, 30, true);
        require(partial.rgba() == full.rgba(), "and its cell matches a full repaint");
        require(!partial.paint(app.view(), 30), "with nothing new in view, nothing repaints");
        toggle();
    }

    // Hover redraws only the changed cells and tabs, matching a full repaint.
    {
        toggle();
        wait_for_emoji(app);
        PanelRenderer partial;
        partial.paint(app.view(), 20, true);
        const auto opened = app.view();
        for (const auto& target : {opened.emoji->cells[3].bounds, opened.emoji->cells[4].bounds,
                                   opened.emoji->tab_list[2].bounds, opened.emoji->cells[3].bounds}) {
            const auto [hx, hy] = center(target);
            app.move(0, hx, hy);
            const auto view = app.view();
            partial.paint(view, 20);
            PanelRenderer full;
            full.paint(view, 20, true);
            require(partial.rgba() == full.rgba(), "a hover repaint matches a full repaint");
        }
        toggle();
    }

    // Close after choosing.
    Settings settings = load_settings(directory.path, *std::make_unique<std::vector<std::string>>());
    settings.emoji_close_on_select = true;
    save_settings(directory.path, settings);
    TextSink closing_sink;
    App closing(options, closing_sink);
    const auto [ex, ey] = key_center(closing, "picker");
    closing.down(0, ex, ey, 1);
    closing.up(0, ex, ey);
    wait_for_emoji(closing);
    view = closing.view();
    const auto first = std::find_if(view.emoji->cells.begin(), view.emoji->cells.end(),
                                    [](const auto& c) { return !c.clear; });
    std::tie(x, y) = center(first->bounds);
    closing.down(0, x, y, 2);
    closing.up(0, x, y);
    require(closing_sink.text.size() == 1 && !closing.emoji_open(), "choosing can close the picker");
}

void paint_tests() {
    // An unchanged frame draws nothing, so VR skips the texture upload.
    TemporaryDirectory directory;
    TextSink sink;
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    App app(options, sink);
    require(app.paint(1), "the first frame draws");
    require(!app.paint(1), "an unchanged frame draws nothing");
    const auto [x, y] = key_center(app, "KeyA");
    app.move(0, x, y);
    require(app.paint(1.5), "a hover draws");
    require(!app.paint(1.5), "and only once");
}

// Images come from the font's own bitmaps, centered and filling their cells,
// and a release keeps only the images it names.
void glyph_cache_tests() {
    EmojiGlyphs glyphs;
    const std::vector<std::string> texts{"😀", "🍁", "🏰", "👋🏽"};
    glyphs.check(texts);
    auto settle = [&] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!(glyphs.checked() && glyphs.idle()) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    };
    settle();
    if (!std::all_of(texts.begin(), texts.end(),
                     [&](const auto& text) { return glyphs.renders(text); })) {
        std::cout << "No color emoji font here; skipping the glyph cache.\n";
        return;
    }
    constexpr int size = 42;
    glyphs.request(size, texts);
    settle();
    for (const auto& text : texts) {
        auto* image = glyphs.image(text);
        require(image && cairo_image_surface_get_width(image) == size &&
                    cairo_image_surface_get_height(image) == size,
                "each emoji has an image of the cell size");
        const auto* data = cairo_image_surface_get_data(image);
        const int stride = cairo_image_surface_get_stride(image);
        // The box of drawn pixels, which centering places in the middle.
        int left = size, right = 0, top = size, bottom = 0;
        for (int y = 0; y < size; ++y) {
            for (int x = 0; x < size; ++x) {
                // ARGB32 is native-endian: alpha is the top byte of each pixel.
                std::uint32_t pixel;
                std::memcpy(&pixel, data + y * stride + x * 4, sizeof pixel);
                if (pixel >> 24) {
                    left = std::min(left, x);
                    right = std::max(right, x + 1);
                    top = std::min(top, y);
                    bottom = std::max(bottom, y + 1);
                }
            }
        }
        require(right - left > size * 3 / 4 && bottom - top > size * 3 / 4,
                "each image nearly fills its cell");
        require(std::abs(left + right - size) <= 3 && std::abs(top + bottom - size) <= 3,
                "and is centered in it");
    }
    auto* maple = glyphs.image("🍁");
    glyphs.release({"🍁", "🏰"});
    require(glyphs.image("🍁") == maple && glyphs.image("🏰") && !glyphs.image("😀") &&
                !glyphs.image("👋🏽"),
            "a release keeps only the images it names");
    glyphs.request(size, {"🍁", "😀"});
    require(glyphs.image("🍁") == maple && !glyphs.image("🏰"),
            "a request keeps a kept image without drawing it again, and frees one it does not want");
    settle();
    require(glyphs.image("😀") != nullptr, "and draws the others again");
    // The worker may redraw a requested image at once, so check the size of
    // what comes back rather than its absence.
    glyphs.request(size - 2, {"🍁"});
    settle();
    auto* resized = glyphs.image("🍁");
    require(resized && cairo_image_surface_get_width(resized) == size - 2,
            "a new size draws its images again");
    require(!glyphs.image("😀"), "and frees the others");
    glyphs.release({"😀"});
    require(!glyphs.image("🍁") && !glyphs.image("😀"), "a release keeps nothing it does not hold");
}

// A closed picker keeps Recent's and Favorites' images, toned as shown, and
// frees the rest; opening again shows the kept ones at once.
void closed_picker_cache_tests() {
    TemporaryDirectory directory;
    std::ofstream(directory.path / "emoji.json")
        << R"({"schema_version":1,"tone":2,"recent":["😀","👋"],"favorites":["🍁"]})";
    TextSink sink;
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    App app(options, sink);
    auto toggle = [&] {
        const auto [x, y] = key_center(app, "picker");
        require(app.down(0, x, y, 1), "the emoji key presses");
        app.up(0, x, y);
    };
    toggle();
    wait_for_emoji(app);
    if (!app.emoji_open()) {
        std::cout << "No color emoji font here; skipping the closed picker's images.\n";
        return;
    }
    const auto view = app.view();
    const auto* glyphs = view.emoji_glyphs;
    const auto& wave = bundled_emoji().find("👋")->text(2);
    std::vector<std::string> others;
    for (const auto& c : view.emoji->cells) {
        if (!c.clear && c.text != "😀" && c.text != wave && c.text != "🍁") {
            others.push_back(c.text);
        }
    }
    require(glyphs && glyphs->image("😀") && glyphs->image(wave) && glyphs->image("🍁") &&
                !others.empty() && glyphs->image(others.front()),
            "the open picker has its images");
    const auto* grin = glyphs->image("😀");
    toggle();
    require(!app.emoji_open(), "the emoji key closes the picker");
    require(glyphs->image("😀") == grin && glyphs->image(wave) && glyphs->image("🍁"),
            "a closed picker keeps Recent and Favorites, toned as shown");
    require(std::none_of(others.begin(), others.end(),
                         [&](const auto& text) { return glyphs->image(text); }),
            "and frees the rest");
    toggle();
    app.tick(monotonic_seconds());
    require(glyphs->image("😀") == grin, "opening again shows a kept image without drawing it");
    wait_for_emoji(app);
    require(glyphs->image(others.front()) != nullptr, "and draws the rest again");
    toggle();
}

// In Chinese, 3, an emoji, then . types 。: the emoji ends the digit's
// exception (R161).
void after_digit_tests() {
    if (!CjkComposer::supported("chinese-pinyin-simplified")) {
        return;
    }
    TemporaryDirectory directory;
    TextSink sink;
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    App app(options, sink);
    app.apply({"en-us-full", "zh-cn-pinyin", "graphite"});
    const auto tap = [&](const std::string& action) {
        const auto [x, y] = key_center(app, action);
        app.down(0, x, y, 1);
        app.up(0, x, y);
    };
    tap("Digit3");
    tap("picker");
    wait_for_emoji(app);
    if (!app.emoji_open()) {
        std::cout << "No color emoji font here; skipping the emoji after a digit.\n";
        return;
    }
    const auto view = app.view();
    const auto [x, y] = center(cell(*view.emoji, "😀")->bounds);
    app.down(0, x, y, 2);
    app.up(0, x, y);
    tap("picker");
    tap("Period");
    require((sink.text == std::vector<std::string>{"3", "😀", "。"}),
            "after an emoji, . is Chinese punctuation again");
}

void shutdown_tests() {
    // Quitting with the picker open still saves what was chosen.
    TemporaryDirectory directory;
    TextSink sink;
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    {
        App app(options, sink);
        const auto [x, y] = key_center(app, "picker");
        app.down(0, x, y, 1);
        app.up(0, x, y);
        wait_for_emoji(app);
        const auto view = app.view();
        const auto [cx, cy] = center(cell(*view.emoji, "😀")->bounds);
        app.down(0, cx, cy, 2);
        app.up(0, cx, cy);
        require(app.emoji_open(), "the picker is still open at quit");
    }
    require(load_emoji_preferences(directory.path / "emoji.json").recent ==
                std::vector<std::string>{"😀"},
            "recent emoji are saved when the app ends with the picker open");
}

void unavailable_tests() {
    TemporaryDirectory directory;
    NullSink sink;
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Uinput;
    options.target_language = "en-us";
    options.start_enabled = true;
    App app(options, sink);
    const auto view = app.view();
    require(view.disabled_keys.contains("Emoji"), "physical-key input disables the emoji key");
    const auto [x, y] = key_center(app, "picker");
    require(!app.down(0, x, y, 1), "a disabled emoji key ignores the laser");
    app.up(0, x, y);
    require(!app.emoji_open(), "and never opens the picker");
}
} // namespace

// R325: the shortcut bar's open menu takes the scrolling over it, at its
// end too; the emoji grid under it never moves.
void shortcut_menu_over_grid() {
    TemporaryDirectory directory;
    Settings settings;
    settings.shortcuts = true;
    save_settings(directory.path, settings);
    ShortcutModel model;
    // Enough rows to reach down over the grid.
    model.profiles = {{"a", "A", {}}, {"b", "B", {}}, {"c", "C", {}}, {"d", "D", {}}};
    model.free_profile = "a";
    std::ofstream(shortcuts_path(directory.path)) << serialize_shortcuts(model);
    TextSink sink;
    Options options;
    options.config_dir = directory.path;
    options.mode = Mode::Vr;
    options.input = InputBackend::Ei;
    options.start_enabled = true;
    App app(options, sink);
    const auto [px, py] = key_center(app, "picker");
    app.down(0, px, py, 1);
    app.up(0, px, py);
    wait_for_emoji(app);
    if (!app.emoji_open()) {
        std::cout << "No color emoji font here; skipping the menu over the grid.\n";
        return;
    }
    auto tap = [&](const Rect& r) {
        const auto [x, y] = center(r);
        app.move(1, x, y);
        app.down(1, x, y, monotonic_seconds());
        app.up(1, x, y);
    };
    tap(app.view().shortcut_bar->picker);
    const auto menu = app.view().shortcut_bar->menu->bounds;
    const auto grid = app.view().emoji->grid;
    require(overlaps(menu, grid), "the menu lies over the grid");
    const double x = std::max(menu.x, grid.x) + 10, y = std::max(menu.y, grid.y) + 10;
    auto first = [&] {
        wait_for_emoji(app);
        for (int i = 0; i < 40; ++i) {
            app.tick(monotonic_seconds() + i * .05);
        }
        return app.view().emoji->cells.front().bounds.x;
    };
    const double before = first();
    app.move(0, x, y);
    app.scroll(0, 3, 0);
    require(first() == before && app.view().shortcut_bar->menu,
            "scrolling past the menu's end leaves the grid in place");
    tap(app.view().shortcut_bar->picker);
    require(!app.view().shortcut_bar->menu, "the picker closes the menu");
    app.move(0, x, y);
    app.scroll(0, 3, 0);
    require(first() != before, "with the menu closed the same scroll moves the grid");
}
int main() {
    try {
        table_tests();
        preference_tests();
        layout_tests();
        stick_tests();
        picker_tests();
        favorites_tests();
        app_tests();
        after_digit_tests();
        side_keys_stay();
        app_favorites_tests();
        tone_render();
        text_output_tests();
        paint_tests();
        glyph_cache_tests();
        closed_picker_cache_tests();
        shutdown_tests();
        unavailable_tests();
        shortcut_menu_over_grid();
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
    std::cout << "Emoji tests passed\n";
    return 0;
}

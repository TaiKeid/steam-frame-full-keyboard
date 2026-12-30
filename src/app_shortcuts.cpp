// The shortcut bar (docs/shortcut-bar-design.md): a bar of the user's own
// buttons above the case, the picker and its menu, and which profile shows.
// App builds the bar's view and takes its presses here; ShortcutRunner alone
// sends a button's keys, and drawing code acts on nothing.
#include "framekeyboard/app.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>

namespace framekeyboard {
namespace {
// A pressed button dragged sideways this far scrolls the bar instead.
constexpr double drag_threshold = 12;
// The index in a target named prefix + N, or none.
std::optional<std::size_t> target_index(const std::string& target, std::string_view prefix) {
    if (!target.starts_with(prefix)) {
        return {};
    }
    try {
        return static_cast<std::size_t>(std::stoul(target.substr(prefix.size())));
    } catch (const std::exception&) {
        return {};
    }
}
#ifdef FRAMEKEYBOARD_DEBUG_MODE
// Builders for the Debug card's sample bars (App::add_sample_shortcuts).
ShortcutChord chord(std::vector<std::string> modifiers, std::string key) {
    return {std::move(modifiers), std::move(key)};
}
ShortcutButton keys(std::string label, std::vector<ShortcutChord> chords) {
    ShortcutButton button;
    button.label = std::move(label);
    button.action.kind = ShortcutAction::Kind::Keys;
    button.action.chords = std::move(chords);
    return button;
}
MacroStep keys_step(std::vector<ShortcutChord> chords) {
    MacroStep step;
    step.kind = MacroStep::Kind::Keys;
    step.keys = std::move(chords);
    return step;
}
MacroStep wait_step(int ms) {
    MacroStep step;
    step.kind = MacroStep::Kind::Wait;
    step.wait_ms = ms;
    return step;
}
ShortcutButton macro(std::string label, std::vector<MacroStep> steps, MacroRepeat repeat) {
    ShortcutButton button;
    button.label = std::move(label);
    button.action.kind = ShortcutAction::Kind::Macro;
    button.action.steps = std::move(steps);
    button.action.repeat = repeat;
    return button;
}
#endif
} // namespace

void App::update_companion(CompanionClient* client) {
    const auto revision = client && client->ready() ? client->revision() : 0;
    const auto previous = std::exchange(companion_revision_, revision);
    if (previous != revision) {
        // A word begun on one route cannot be learned by completing it on
        // the other. Set the conversion policy before any new pointer press.
        lose_word();
        composition_.set_learning(learning_allowed());
    }
    if (previous && previous != revision) {
        // The Steam request can close in the same poll. Its new state
        // no longer identifies the stream that owns the queued phrase.
        if (!revision) {
            pause_direct_for_target();
        }
        // NativeReplacement has invalidated the previous target. Collect its
        // reset now, before a deferred tap can be released into a new window.
        refresh_typing();
    }
    companion_bar(client);
}
void App::companion_bar(CompanionClient* client) {
    // This is a transient view of the paired host. Neither its selection
    // nor its application ties may enter the headset's shortcuts file.
    if (client && (!client->ready() || !shortcuts_enabled() || shortcut_editor_)) {
        client = nullptr;
    }
    if (!client && !play_bar_) {
        return;
    }
    if (client && play_bar_ && play_bar_->client == client &&
        play_bar_->revision == client->bar_revision() &&
        play_bar_->local_revision == shortcut_revision_) {
        return;
    }
    stop_shortcut_run("companion focus changed");
    bar_press_.reset();
    bar_menu_ = false;
    play_bar_.reset();
    if (client) {
        auto& view = play_bar_.emplace();
        view.client = client;
        view.revision = client->bar_revision();
        view.local_revision = shortcut_revision_;
        const auto& host = client->profiles();
        view.model = host.project(shortcuts_);
        view.choice.configure(view.model, true, settings_.shortcuts_switch, host.hide_empty);
        if (!host.app.empty()) {
            view.choice.focus(view.model, AppIdentity{AppIdentity::Kind::Desktop, host.app});
        }
        if (settings_.shortcuts_switch && view.model.profile(host.selected)) {
            view.choice.pick(view.model, host.selected);
        }
    }
    reconcile_bar_scroll();
    dirty = true;
}
void App::toggle_bar() {
    if (!play_bar_) {
        apply_bar_changes(profile_choice_.toolbar(shortcuts_));
        return;
    }
    auto& play = *play_bar_;
    const auto changes = play.choice.toolbar(play.model);
    if (changes.shortcuts_switch) {
        settings_.shortcuts_switch = play.choice.switch_on();
        profile_choice_.configure(shortcuts_, shortcuts_enabled(), settings_.shortcuts_switch,
                                  settings_.hide_empty_profiles);
        save();
    }
    bar_menu_ = false;
    bar_press_.reset();
    dirty = true;
}
bool App::bar_shown() const {
    // The editor's screen takes the keys' place, and its fields show the
    // editor's own bar (append_field_bar).
    return shortcuts_enabled() && !settings_open_ && !dictation_open_ && !shortcut_editor_ &&
           (bar_choice().shown() || bar_choice().empty_bar());
}
const ShortcutProfile* App::shown_profile() const {
    const auto* id = bar_choice().shown();
    return id ? bar_model().profile(*id) : nullptr;
}
void App::load_shortcuts(bool reloading) {
    auto loaded = settings_writer_.load_shortcuts();
    // The load waited for any save under way: its result is taken first, so
    // it never clears the note this load sets.
    take_shortcuts_result();
    shortcuts_invalid_ = loaded.state == ShortcutsLoad::State::Invalid ? loaded.reason : "";
    if (reloading && loaded.state == ShortcutsLoad::State::Invalid) {
        // A hand edit with a fault: the profiles already loaded stay, and the
        // next save keeps the file as shortcuts.json.bad.
        // Reload's status shows its errors.
        profiles_.errors.push_back(tr("status.shortcuts-invalid", {{"reason", shortcuts_invalid_}}));
        dirty = true;
        return;
    }
    shortcuts_ = std::move(loaded.model);
    // A file loaded anew may lack the profile a run or a press was on.
    stop_shortcut_run("shortcuts reloaded");
    bar_press_.reset();
    bar_menu_ = false;
}
void App::reconcile_bar_scroll() {
    // Only revisit stored positions when the model changes. A shorter bar
    // must not retain invisible space at the end of the drag or stick range.
    for (auto it = bar_scroll_.begin(); it != bar_scroll_.end();) {
        const auto* bar = bar_model().profile(it->first);
        if (!bar) {
            it = bar_scroll_.erase(it);
            continue;
        }
        auto& scroll = it->second;
        const double limit = bar_geometry(bar->buttons.size()).scroll_limit;
        scroll.shown = std::clamp(scroll.shown, 0., limit);
        scroll.target = std::clamp(scroll.target, 0., limit);
        scroll.remainder = 0;
        ++it;
    }
}
void App::configure_bar() {
    ++shortcut_revision_;
    reconcile_bar_scroll();
    profile_choice_.configure(shortcuts_, shortcuts_enabled(), settings_.shortcuts_switch,
                              settings_.hide_empty_profiles);
    if (!bar_shown()) {
        bar_menu_ = false;
    } else if (bar_menu_) {
        // Sync can remove rows or make them empty while the picker is open.
        // Both hit testing and rendering use the same bounded scroll state.
        const auto* bar = shown_profile();
        const auto menu = shortcut_menu_geometry(bar_geometry(bar ? bar->buttons.size() : 0),
                                                 bar_choice().rows().size());
        menu_scroll_.target = std::clamp(menu_scroll_.target, 0., menu.scroll_limit);
        menu_scroll_.shown = std::clamp(menu_scroll_.shown, 0., menu.scroll_limit);
        menu_scroll_.remainder = 0;
    }
    dirty = true;
}
void App::save_shortcuts(SettingsWriter::Receipt receipt) {
    ++shortcut_revision_;
    settings_writer_.save_shortcuts(shortcuts_, std::move(receipt));
}
void App::apply_bar_changes(const ShortcutProfileChoice::Changes& changes) {
    if (changes.shortcuts_switch) {
        // Saved at once, as the toolbar's other switches are.
        settings_.shortcuts_switch = profile_choice_.switch_on();
        save();
    }
    if (changes.free_profile) {
        save_shortcuts();
    }
    if (!bar_shown()) {
        bar_menu_ = false;
        bar_press_.reset();
    }
    dirty = true;
}
bool App::shortcut_button_enabled(const ShortcutButton& button) const {
    if (button.remote) {
        return play_bar_ && play_bar_->client->ready();
    }
    if (shortcut_action_empty(button.action)) {
        return false;
    }
    // Run entries belong to this installation. Sync strips them on export
    // and rejects executable payloads on import. No typing target is needed.
    if (button.action.kind == ShortcutAction::Kind::Run) {
        return true;
    }
    // A Steam field takes only a few named keys, so no combination can go
    // there. A stream from a PC takes the keyboard's own key presses, so
    // its combinations go as theirs do (R357).
    return !output_.steam_field_target() || output_.stream_session_target();
}
ShortcutBarGeometry App::bar_geometry(std::size_t buttons) const {
    // From the keyboard's own keys: the emoji picker keeps its case and
    // scale, and the bar stays as it was over it.
    auto view = geometry();
    if (emoji_open_) {
        view.layout = &shown_layout();
        view.emoji.reset();
    }
    return shortcut_bar_geometry(view, buttons);
}
Rect App::bar_button_bounds(const ShortcutBarGeometry& bar, std::size_t count, std::size_t index,
                            double scroll) const {
    // One button sits centered in the two slots.
    const double x = count == 1 ? bar.strip.x + (bar.strip.width - bar.button_width) / 2
                                : bar.strip.x + static_cast<double>(index) * bar.pitch - scroll;
    return {x, bar.button_top, bar.button_width, bar.button_height};
}
void App::append_shortcut_bar(PanelView& v) const {
    if (field_) {
        append_field_bar(v); // the editor's bar, over a field or a recording
        return;
    }
    if (!bar_shown()) {
        return;
    }
    const auto* bar = shown_profile();
    const std::size_t count = bar ? bar->buttons.size() : 0;
    const auto g = bar_geometry(count);
    const auto scrolled = bar ? bar_scroll_.find(bar->id) : bar_scroll_.end();
    const double scroll =
        scrolled == bar_scroll_.end() ? 0 : std::clamp(scrolled->second.shown, 0.0, g.scroll_limit);
    const auto hovered = [&](const std::string& target) {
        return std::any_of(hovered_.begin(), hovered_.end(), [&](const auto& entry) {
            return entry.second == HoverTarget{HoverTarget::Kind::Bar, target};
        });
    };
    const auto pressed = [&](const std::string& target) {
        return bar_press_ && bar_press_->target == target && !bar_press_->dragging &&
               !bar_press_->stopped;
    };
    ShortcutBarView view;
    view.plate = g.plate;
    view.strip = g.strip;
    view.scale = g.button_width / 69.5;
    view.slots = count == 0;
    for (std::size_t i = 0; i < count; ++i) {
        const auto r = bar_button_bounds(g, count, i, scroll);
        if (r.x + r.width <= g.strip.x || r.x >= g.strip.x + g.strip.width) {
            continue;
        }
        const auto& button = bar->buttons[i];
        const auto target = "button-" + std::to_string(i);
        ShortcutBarView::Button shown;
        shown.label = button.label;
        shown.bounds = r;
        shown.enabled = shortcut_button_enabled(button);
        shown.run = button.action.kind == ShortcutAction::Kind::Run;
        shown.hovered = hovered(target);
        shown.pressed = pressed(target);
        shown.running = shortcut_run_ && shortcut_runner_.running() &&
                        shortcut_run_->profile == bar->id && shortcut_run_->button == i;
        shown.progress_px = shown.running ? run_progress_px_ : -1;
        view.buttons.push_back(std::move(shown));
    }
    view.more_before = scroll > .5;
    view.more_after = scroll < g.scroll_limit - .5;
    view.picker = g.picker;
    view.picker_hovered = hovered("picker");
    view.picker_pressed = pressed("picker");
    if (bar_menu_) {
        const auto m = shortcut_menu_geometry(g, bar_choice().rows().size());
        ShortcutBarView::Menu menu;
        menu.bounds = m.bounds;
        menu.header = m.header;
        menu.list = m.list;
        menu.manage = m.manage;
        menu.title = tr("shortcuts.menu.title");
        // The menu doesn't name the focused app; the assign buttons' tooltips
        // do (design, Picker menu).
        const auto app_name = play_bar_ ? play_bar_->client->profiles().app : focused_app_name();
        const auto* tie = !play_bar_ && bar_focus_.app ? shortcuts_.tie(*bar_focus_.app) : nullptr;
        const bool assignable = assign_unavailable().empty();
        const auto* showing = bar_choice().shown();
        for (std::size_t row_index = 0; row_index < bar_choice().rows().size(); ++row_index) {
            const auto i = bar_choice().rows()[row_index];
            const auto r = m.row(row_index, menu_scroll_.shown);
            if (r.y + r.height <= m.list.y || r.y >= m.list.y + m.list.height) {
                continue;
            }
            const auto& listed = bar_model().profiles[i];
            ShortcutBarView::Menu::Row row;
            row.name = listed.name;
            row.bounds = r;
            row.assign = m.assign(r);
            row.shown = showing && *showing == listed.id;
            row.hovered = hovered("row-" + std::to_string(i));
            row.pressed = pressed("row-" + std::to_string(i));
            row.assign_enabled = assignable;
            row.assigned = assignable && (play_bar_ ? play_bar_->client->profiles().assigned == listed.id
                                                    : tie && tie->profile == listed.id);
            row.assign_hovered = hovered("assign-" + std::to_string(i));
            if (row.assign_hovered) {
                // What a press will do, naming the profile and the app; on a
                // disabled button, why it is.
                v.bar_tooltip = assignable ? tr(row.assigned ? "tooltip.shortcuts-unassign"
                                                             : "tooltip.shortcuts-assign",
                                                {{"profile", listed.name}, {"app", app_name}})
                                           : assign_unavailable();
                v.bar_tooltip_at = row.assign;
            }
            menu.rows.push_back(std::move(row));
        }
        if (m.scroll_limit > 0) {
            const double length = m.list.height * m.list.height / (m.list.height + m.scroll_limit);
            menu.thumb = Rect{m.bounds.x + m.bounds.width - 6,
                              m.list.y + menu_scroll_.shown / m.scroll_limit * (m.list.height - length),
                              3, length};
        }
        menu.manage_label = tr("shortcuts.menu.manage");
        menu.manage_enabled = true;
        menu.manage_hovered = hovered("manage");
        menu.manage_pressed = pressed("manage");
        if (menu.manage_hovered) {
            v.bar_tooltip = tr("tooltip.shortcuts-manage");
            v.bar_tooltip_at = menu.manage;
        }
        view.menu = std::move(menu);
    }
    if (view.picker_hovered && !bar_menu_) {
        v.bar_tooltip = tr("tooltip.shortcuts-picker");
        v.bar_tooltip_at = g.picker;
    }
    v.shortcut_bar = std::move(view);
}
std::optional<std::string> App::bar_hit(const PanelView& view, double x, double y) const {
    // Over a field or a recording the bar only shows what is being edited.
    if (!view.shortcut_bar || view.settings || field_) {
        return {};
    }
    const auto& bar = *view.shortcut_bar;
    if (bar.menu) {
        const auto& menu = *bar.menu;
        if (menu.list.contains(x, y)) {
            const auto g = bar_geometry(shown_profile() ? shown_profile()->buttons.size() : 0);
            const auto m = shortcut_menu_geometry(g, bar_choice().rows().size());
            for (std::size_t row_index = 0; row_index < bar_choice().rows().size(); ++row_index) {
                const auto i = bar_choice().rows()[row_index];
                const auto row = m.row(row_index, menu_scroll_.shown);
                if (row.contains(x, y)) {
                    return (m.assign(row).contains(x, y) ? "assign-" : "row-") + std::to_string(i);
                }
            }
        }
        if (menu.manage.contains(x, y)) {
            return "manage";
        }
        if (menu.bounds.contains(x, y)) {
            return "menu"; // Its margins take the laser too, choosing nothing.
        }
    }
    if (bar.picker.contains(x, y)) {
        return "picker";
    }
    if (bar.strip.contains(x, y)) {
        const auto* shown = shown_profile();
        const std::size_t count = shown ? shown->buttons.size() : 0;
        const auto g = bar_geometry(count);
        const auto scrolled = shown ? bar_scroll_.find(shown->id) : bar_scroll_.end();
        const double scroll =
            scrolled == bar_scroll_.end() ? 0 : std::clamp(scrolled->second.shown, 0.0, g.scroll_limit);
        for (std::size_t i = 0; i < count; ++i) {
            if (bar_button_bounds(g, count, i, scroll).contains(x, y)) {
                return "button-" + std::to_string(i);
            }
        }
    }
    if (bar.plate.contains(x, y) || bar.picker.contains(x, y)) {
        return "plate";
    }
    return {};
}
bool App::bar_down(unsigned pointer, const std::string& target, double x, double now) {
    if (target == "plate" || target == "menu") {
        return false; // Nothing there acts; the press goes nowhere else.
    }
    if (const auto index = target_index(target, "button-")) {
        const auto* bar = shown_profile();
        if (!bar || *index >= bar->buttons.size()) {
            return false;
        }
        const auto scrolled = bar_scroll_.find(bar->id);
        const double scroll =
            scrolled == bar_scroll_.end()
                ? 0
                : std::clamp(scrolled->second.shown, 0., bar_geometry(bar->buttons.size()).scroll_limit);
        const auto& button = bar->buttons[*index];
        const bool enabled = shortcut_button_enabled(button);
        const bool while_held = enabled && button.action.kind == ShortcutAction::Kind::Macro &&
                                button.action.repeat.mode == MacroRepeat::Mode::WhileHeld;
        // Another button stops the run under way; its own button pressed
        // again only stops it (design, Macro). A While held button's run,
        // only finishing its pass once let go, takes this press as its hold
        // again, so quick taps each act and nothing is sent twice (R342).
        bool stopped = false, rehold = false;
        // A queued macro has not reached ShortcutRunner yet. Keep this
        // interruption in the same FIFO and decide stop/rehold at replay.
        bool pending_macro = false;
        for (const auto& input : held_input_) {
            if (input.kind == HeldInput::Kind::ShortcutStop) {
                pending_macro = false;
            } else if (input.kind == HeldInput::Kind::Shortcut && input.shortcut &&
                       !input.shortcut->canceled) {
                pending_macro = input.shortcut->action.kind == ShortcutAction::Kind::Macro;
            }
        }
        std::shared_ptr<HeldShortcut> delayed;
        if (pending_macro) {
            delayed = shortcut_intent(bar->id, *index, button.action);
            HeldInput stop;
            stop.kind = HeldInput::Kind::ShortcutStop;
            stop.shortcut = delayed;
            hold_input(std::move(stop));
        } else if (enabled && button.action.kind != ShortcutAction::Kind::Run && cjk_ &&
                   (cjk_->syllables() || cjk_->phonetic_keys())) {
            // A tap on the other hand can finish before this button is
            // released. Bind the destination and button while both are known.
            delayed = shortcut_intent(bar->id, *index, button.action);
        }
        if (shortcut_run_ && shortcut_runner_.running()) {
            const bool own = shortcut_run_->profile == bar->id && shortcut_run_->button == *index;
            if (own && while_held && shortcut_runner_.hold()) {
                rehold = true;
            } else {
                stopped = own;
                stop_shortcut_run(own ? "its button was pressed again" : "another button was pressed");
            }
        }
        // A While held macro starts on press and runs while this press holds;
        // its release only lets it go.
        const bool held = while_held && !stopped;
        bar_press_ =
            BarPress{pointer, target, x, scroll, now, false, stopped || held, bar->id, held, delayed};
        if (held && !rehold) {
            press_shortcut_button(*index, std::max(now, mozc_clock_), delayed);
        }
        dirty = true;
        // A key's press haptic and pop, for a button that can act.
        return enabled;
    }
    if (const auto row = target_index(target, "assign-")) {
        // A disabled button takes the press, which goes nowhere else.
        if (*row >= bar_model().profiles.size() || !assign_unavailable().empty()) {
            return false;
        }
    }
    // The picker, a menu row, an assign button or Manage: any press
    // on the bar that acts stops a run, as a key does (R340).
    if (std::any_of(held_input_.begin(), held_input_.end(), [](const HeldInput& input) {
            return input.kind == HeldInput::Kind::Shortcut && input.shortcut &&
                   input.shortcut->action.kind == ShortcutAction::Kind::Macro;
        })) {
        HeldInput stop;
        stop.kind = HeldInput::Kind::ShortcutStop;
        stop.shortcut = shortcut_intent({}, 0, {});
        hold_input(std::move(stop));
    }
    stop_shortcut_run("the bar was pressed");
    bar_press_ = BarPress{pointer, target, x, 0, now, false, false, {}, false, {}};
    dirty = true;
    return false;
}
bool App::bar_move(unsigned pointer, double x) {
    if (!bar_press_ || bar_press_->pointer != pointer || !bar_press_->target.starts_with("button-")) {
        return false;
    }
    const auto* bar = shown_profile();
    if (!bar || bar->id != bar_press_->profile) {
        return false;
    }
    auto& press = *bar_press_;
    if (press.held) {
        return false; // A held macro's press never drags the bar.
    }
    const auto g = bar_geometry(bar->buttons.size());
    if (!press.dragging) {
        // Only a bar that overflows scrolls; a button released elsewhere
        // simply does nothing.
        if (g.scroll_limit <= 0 || std::abs(x - press.x) <= drag_threshold) {
            return false;
        }
        press.dragging = true;
    }
    auto& scroll = bar_scroll_[bar->id];
    const double to = std::clamp(press.scroll - (x - press.x), 0.0, g.scroll_limit);
    if (to != scroll.shown || to != scroll.target) {
        scroll.shown = scroll.target = to;
        scroll.remainder = 0;
        dirty = true;
    }
    return true;
}
bool App::bar_up(unsigned pointer) {
    const auto press = *std::exchange(bar_press_, std::nullopt);
    dirty = true;
    if (press.held) {
        shortcut_runner_.release(); // the pass under way finishes
    }
    const auto index = target_index(press.target, "button-");
    const auto* bar = shown_profile();
    // Only on the profile it began on: another that showed meanwhile has other
    // buttons in the same places (R321).
    const bool button = index && bar && bar->id == press.profile && *index < bar->buttons.size();
    if (press.deferred) {
        press.deferred->released = true;
        press.deferred->canceled |= !button || press.dragging;
    }
    // A key's release haptic and pop, as for any button pressed.
    const bool felt = button && shortcut_button_enabled(bar->buttons[*index]);
    if (press.dragging || press.stopped) {
        return felt;
    }
    const auto hovered = hovered_.find(pointer);
    if (hovered == hovered_.end() ||
        hovered->second != HoverTarget{HoverTarget::Kind::Bar, press.target}) {
        return felt; // Let go elsewhere: nothing happens.
    }
    if (button) {
        press_shortcut_button(*index, std::max(press.at, mozc_clock_), press.deferred);
    } else if (!index) {
        bar_action(press.target);
    }
    return felt;
}
void App::bar_action(const std::string& target) {
    if (target == "picker") {
        bar_menu_ = !bar_menu_;
        menu_scroll_ = {};
        if (bar_menu_ && !play_bar_) {
            look_up_focused_name();
        }
        // The chosen profile's row in view.
        if (const auto* id = bar_choice().shown(); bar_menu_ && id) {
            const auto* bar = shown_profile();
            const auto m = shortcut_menu_geometry(bar_geometry(bar ? bar->buttons.size() : 0),
                                                  bar_choice().rows().size());
            for (std::size_t row_index = 0; row_index < bar_choice().rows().size(); ++row_index) {
                const auto i = bar_choice().rows()[row_index];
                if (bar_model().profiles[i].id == *id) {
                    const double below =
                        static_cast<double>(row_index + 1) * m.row_height - m.list.height;
                    menu_scroll_.shown = menu_scroll_.target = std::clamp(below, 0.0, m.scroll_limit);
                }
            }
        }
    } else if (const auto row = target_index(target, "assign-")) {
        assign_profile(*row); // The menu stays open.
    } else if (const auto row = target_index(target, "row-");
               row && *row < bar_model().profiles.size()) {
        // A choice closes the menu; a free profile becomes the one returned to.
        bar_menu_ = false;
        if (play_bar_) {
            play_bar_->client->choose(bar_model().profiles[*row].id, false);
        } else {
            const auto changes = profile_choice_.pick(shortcuts_, shortcuts_.profiles[*row].id);
            apply_bar_changes(changes);
        }
    } else if (target == "manage") {
        bar_menu_ = false;
        open_shortcut_editor(); // on the profile showing
    }
    dirty = true;
}
std::optional<bool> App::bar_scroll(unsigned pointer, double dx, double dy) {
    if (!bar_shown() || !interaction_active_ || dragging_) {
        return {};
    }
    const auto position = pointer_positions_.find(pointer);
    if (position == pointer_positions_.end()) {
        return {};
    }
    const auto [x, y] = position->second;
    const auto* bar = shown_profile();
    const auto g = bar_geometry(bar ? bar->buttons.size() : 0);
    // A step moves a button, or a row, at a time: whole steps from the
    // dashboard, and the passthrough pointer's stick in fractions that add up.
    const double delta = std::isfinite(dx) && std::abs(dx) > std::abs(dy) ? dx : dy;
    const bool on_menu =
        bar_menu_ && shortcut_menu_geometry(g, bar_choice().rows().size()).bounds.contains(x, y);
    // The menu and the plates take every scroll over them, at an end too:
    // the candidates, the dictation editor or the emoji grid under the menu
    // never move (R325).
    if (!on_menu && !g.plate.contains(x, y) && !g.picker.contains(x, y)) {
        return {};
    }
    if (!std::isfinite(delta)) {
        return false;
    }
    auto step = [&](BarScroll& scroll, double size, double limit) {
        if (limit <= 0) {
            return false;
        }
        scroll.remainder += delta;
        const double old = scroll.target;
        while (std::abs(scroll.remainder) >= 1) {
            const double sign = scroll.remainder > 0 ? 1 : -1;
            scroll.target = std::clamp(scroll.target + sign * size, 0.0, limit);
            scroll.remainder -= sign;
        }
        if ((scroll.target <= 0 && scroll.remainder < 0) ||
            (scroll.target >= limit && scroll.remainder > 0)) {
            scroll.remainder = 0; // Nothing builds up past an end.
        }
        dirty |= scroll.target != old;
        return scroll.target != old;
    };
    if (on_menu) {
        const auto m = shortcut_menu_geometry(g, bar_choice().rows().size());
        return step(menu_scroll_, m.row_height, m.scroll_limit);
    }
    if (bar && g.plate.contains(x, y)) {
        return step(bar_scroll_[bar->id], g.pitch, g.scroll_limit);
    }
    return false;
}
std::optional<ScrollRoom> App::bar_scroll_room(double x, double y) const {
    // Asked every frame: only over the bar, above the case, or an open menu.
    if (!bar_shown() || (y >= 0 && !bar_menu_)) {
        return {};
    }
    const auto* bar = shown_profile();
    const auto g = bar_geometry(bar ? bar->buttons.size() : 0);
    if (bar_menu_) {
        const auto m = shortcut_menu_geometry(g, bar_choice().rows().size());
        if (m.bounds.contains(x, y)) {
            return m.scroll_limit > 0 ? std::optional{ScrollRoom{menu_scroll_.target > 0,
                                                                 menu_scroll_.target < m.scroll_limit}}
                                      : std::nullopt;
        }
    }
    if (!bar || !g.plate.contains(x, y) || g.scroll_limit <= 0) {
        return {};
    }
    const auto scrolled = bar_scroll_.find(bar->id);
    const double target = scrolled == bar_scroll_.end() ? 0 : scrolled->second.target;
    return ScrollRoom{target > 0, target < g.scroll_limit};
}
void App::track_stream_session() {
    const auto session = !play_bar_ && output_.stream_session_target()
                             ? std::optional<std::uint64_t>(native_request_)
                             : std::nullopt;
    if (session != stream_session_) {
        // A stream began, ended or another took its place: the last one's
        // app goes with it, and a run stops, as for another app (R359).
        stream_session_ = session;
        stream_app_.reset();
        stop_shortcut_run("the stream session changed");
        if (session) {
            stream_apps_.request(++stream_token_);
        }
    }
    while (auto answer = stream_apps_.take()) {
        // Only this session's: one for a session that ended is dropped.
        if (stream_session_ && answer->session == stream_token_ && !stream_app_) {
            stream_app_ = std::move(answer->app);
            dirty = true;
            // Steam keeps a streamed game's manifest only while it streams:
            // its name is looked up now, unless one is known (R362). A tie
            // saved under its ID's own name takes one kept before.
            const auto* tie = shortcuts_.tie(*stream_app_);
            const bool unnamed = !tie || tie->name == fallback_app_name(tie->app);
            // Once per run of the keyboard, as from the menu (R376): a game
            // whose name is never found isn't looked up at every request.
            if (const auto kept = recorded_app_name(name_record_, *stream_app_); kept.empty()) {
                if (recorded_kind(*stream_app_) && unnamed &&
                    looked_up_names_.insert({static_cast<int>(stream_app_->kind), stream_app_->id})
                        .second) {
                    app_names_.request(*stream_app_);
                }
            } else if (tie && unnamed && !shortcut_editor_ && rename_ties(*stream_app_, kept)) {
                save_shortcuts();
            }
        }
    }
}
void App::idle_shortcut_bar(double now) {
    bar_tick_ = now;
    stop_shortcut_run("the shortcut bar is off");
    shortcut_runner_.release();
    bar_menu_ = false;
    bar_press_.reset();
    // Answers asked for before the bar went off are dropped: nothing is
    // renamed or kept for it.
    while (stream_apps_.take()) {
    }
    while (auto answer = app_names_.take()) {
        // Dropped, so asked again once the bar is on (R413).
        looked_up_names_.erase({static_cast<int>(answer->app.kind), answer->app.id});
    }
    // Forgotten, so the bar turned on asks for the stream's app once. Its
    // focus stays the one last taken: turned on, it is compared with the
    // focus then, as at any tick.
    stream_session_.reset();
    stream_app_.reset();
    stream_focus_held_ = false;
    take_shortcuts_result();
    take_started();
}
void App::tick_shortcut_bar(double now) {
    // The bar off, hosted mode included: no stream's app is asked for, no
    // name looked up or kept, and the focus isn't read (R398).
    if (!shortcuts_enabled()) {
        idle_shortcut_bar(now);
        return;
    }
    const double elapsed = bar_tick_ < 0 ? 0 : now - bar_tick_;
    bar_tick_ = now;
    track_stream_session();
    // A While held macro runs only while a press holds it: whatever ended
    // the press (a release, a cancel, the hold's limit, another profile), the
    // pass under way finishes and no other starts.
    if (!bar_press_ || !bar_press_->held) {
        shortcut_runner_.release();
    }
    if (shortcut_runner_.tick(now)) {
        // Ended by itself (R421): how, never what it sent.
        const auto end = shortcut_runner_.end();
        std::cout << "Shortcut bar run "
                  << (end == ShortcutRunner::End::Finished ? "finished"
                      : end == ShortcutRunner::End::Failed
                          ? "failed: a combination could not be sent"
                          : "canceled: the output dropped it or the keys "
                            "went to another target")
                  << ".\n"
                  << std::flush;
        dirty = true; // Its button goes dark.
    }
    // A long run's progress, in whole pixels of its button's border: a redraw only when the stroke's
    // end moves by one (R372), and at most once per progress_repaint_interval while it moves (R375).
    // It shows, closes and goes at once.
    int progress_px = -1, full_px = -1;
    if (const auto* bar = shown_profile(); bar && shortcut_run_ && shortcut_runner_.running()) {
        if (const auto progress = shortcut_runner_.progress(now)) {
            const auto g = bar_geometry(bar->buttons.size());
            const double border = bar_border_pixels({0, 0, g.button_width, g.button_height});
            progress_px = static_cast<int>(*progress * border);
            full_px = static_cast<int>(border);
        }
    }
    const bool due = progress_px < 0 || run_progress_px_ < 0 || progress_px == full_px ||
                     now - run_progress_painted_ >= progress_repaint_interval;
    if (progress_px != run_progress_px_ && due) {
        run_progress_px_ = progress_px;
        run_progress_painted_ = now;
        dirty = true;
    }
    if (shortcut_run_ && !shortcut_runner_.running()) {
        shortcut_run_.reset();
        dirty = true;
    }
    // Another window or another app has the keys: a run stops, as nothing
    // between its combinations would catch it, and which profile shows is
    // decided again. Inside SteamOS's Desktop another app is a change of
    // identity in the same window. Both come in one snapshot, so a new
    // window never shows the last app's profile.
    // Until the dashboard probe answers, as each time the keyboard opens in
    // the dashboard, the focus is unknown: the bar keeps the one it had, so
    // a pick or the empty bar survives the opening (R343).
    // So is a stream's app until its session's answer is in, and after its
    // session ends while nothing local has the keys (R364).
    const bool stream = output_.stream_session_target();
    auto focus = focused_app();
    const bool nothing_local = !stream && !dashboard_focus_ && focus.window == 0 && !focus.app;
    if (!nothing_local) {
        stream_focus_held_ = false;
    }
    if (play_bar_ || !dashboard_focus_known_ || stream_app_pending() || stream_focus_held_) {
        // nothing to compare
    } else if (focus.window != bar_focus_.window || focus.app != bar_focus_.app) {
        bar_focus_ = std::move(focus);
        bar_focus_serial_ = output_.focus_serial();
        stop_shortcut_run("another app has the keys");
        adopt_long_program_tie();
        adopt_remote_play_tie();
        profile_choice_.focus(shortcuts_, bar_focus_.app);
        if (bar_menu_) {
            look_up_focused_name(); // for the header of the menu still open
        }
        dirty = true;
    }
    if (stream && stream_app_ && bar_focus_.app == stream_app_) {
        stream_focus_held_ = true; // kept once the session ends, while nothing local has the keys
    }
    // Another window of the same app, such as a dialog inside the Desktop,
    // took the keys: only a run stops. The bar and a profile picked for this
    // app stay (R320).
    if (const auto serial = output_.focus_serial();
        dashboard_focus_known_ && serial != bar_focus_serial_) {
        bar_focus_serial_ = serial;
        stop_shortcut_run("another window has the keys");
        dirty = true;
    }
    if (!bar_shown()) {
        bar_menu_ = false;
        bar_press_.reset();
    }
    // A button's press belongs to the profile it began on: another profile showing
    // drops it, so its release sends nothing (R321).
    if (bar_press_ && bar_press_->target.starts_with("button-") &&
        (!shown_profile() || shown_profile()->id != bar_press_->profile)) {
        bar_press_.reset();
        dirty = true;
    }
    if (const auto* bar = shown_profile()) {
        auto& scroll = bar_scroll_[bar->id];
        if (!bar_press_ || !bar_press_->dragging) {
            dirty |= ease_scroll(scroll.shown, scroll.target, elapsed);
        }
    }
    dirty |= ease_scroll(menu_scroll_.shown, menu_scroll_.target, elapsed);
    take_shortcuts_result();
    take_app_names();
    take_started();
}
FocusedApp App::focused_app() const {
    auto focus = output_.focused_app();
    if (output_.stream_session_target()) {
        // Gamescope reports nothing for a stream: its app is the streaming
        // client's answer for this session, and it has no window (R359).
        focus = {0, stream_session_ ? stream_app_ : std::nullopt, {}};
    }
    if (dashboard_focus_) {
        // Steam's dashboard has the keys: it is no app, whatever window
        // Gamescope would fall back to.
        focus.app.reset();
        focus.program.clear();
    }
    return focus;
}
std::string App::focused_app_name() const {
    if (!bar_focus_.app) {
        return {};
    }
    const auto& app = *bar_focus_.app;
    if (app.kind == AppIdentity::Kind::Stream) {
        return tr("shortcuts.app.stream-sentence"); // its own words, in any language
    }
    if (const auto* tie = shortcuts_.tie(app); tie && !tie->name.empty()) {
        return tie->name; // stored with the tie, not looked up again
    }
    if (app_name_ && app_name_->app == app && !app_name_->name.empty()) {
        return app_name_->name;
    }
    if (auto kept = recorded_app_name(name_record_, app); !kept.empty()) {
        return kept; // found before, when its files were there (R362)
    }
    return fallback_app_name(app, bar_focus_.program);
}
void App::adopt_long_program_tie() {
    // The editor holds its own copy of the model; its ✓ would put the old
    // tie back.
    if (shortcut_editor_ || !bar_focus_.app || bar_focus_.app->kind != AppIdentity::Kind::Program ||
        shortcuts_.tie(*bar_focus_.app)) {
        return;
    }
    const auto& app = *bar_focus_.app;
    const auto prefix = app.id + " ";
    // Only flags follow the name: a Wine game's file name keeps its spaces
    // (R346), so "Game" must not take "Game Launcher.exe"'s tie (R366).
    const auto old =
        std::find_if(shortcuts_.apps.begin(), shortcuts_.apps.end(), [&](const AppTie& tie) {
            return tie.app.kind == AppIdentity::Kind::Program && tie.app.id.starts_with(prefix) &&
                   tie.app.id.size() > prefix.size() && tie.app.id[prefix.size()] == '-';
        });
    if (old == shortcuts_.apps.end()) {
        return;
    }
    const auto before = shortcuts_;
    // The name saved with it was the same long line.
    if (old->name.starts_with(prefix) || old->name.empty()) {
        old->name = fallback_app_name(app);
    }
    old->app = app; // its profile shows at the focus that follows (tick_shortcut_bar)
    if (!shortcuts_fit(shortcuts_)) {
        shortcuts_ = before; // past 512 KB it stays as it was (R410)
        return;
    }
    save_shortcuts();
}
void App::adopt_remote_play_tie() {
    // The editor holds its own copy of the model; its ✓ would put the old tie back.
    if (shortcut_editor_ || bar_focus_.app != pc_stream_identity()) {
        return;
    }
    const AppIdentity old_app{AppIdentity::Kind::Steam, std::to_string(remote_play_client_app_id)};
    const auto old = std::find_if(shortcuts_.apps.begin(), shortcuts_.apps.end(),
                                  [&](const AppTie& tie) { return tie.app == old_app; });
    if (old == shortcuts_.apps.end()) {
        return;
    }
    const auto before = shortcuts_;
    if (shortcuts_.tie(pc_stream_identity())) {
        shortcuts_.apps.erase(old); // the stream's own tie stands
    } else {
        old->app = pc_stream_identity();
        old->name = tr("shortcuts.app.stream");
    }
    if (!shortcuts_fit(shortcuts_)) {
        shortcuts_ = before; // past 512 KB it stays as it was (R410)
        return;
    }
    save_shortcuts(); // its profile shows at the focus that follows (tick_shortcut_bar)
}
bool App::rename_ties(const AppIdentity& app, const std::string& name) {
    // Only a name that differs is a change: the same one kept again would
    // rewrite the file at every menu open (R406).
    auto renamed_model = shortcuts_;
    bool renamed = false;
    for (auto& each : renamed_model.apps) {
        if (each.app == app && each.name != name) {
            each.name = name;
            renamed = true;
        }
    }
    // A longer name that would take the file past 512 KB stays out (R410).
    if (!renamed || !shortcuts_fit(renamed_model)) {
        return false;
    }
    shortcuts_ = std::move(renamed_model);
    return true;
}
void App::look_up_focused_name() {
    if (!bar_focus_.app || bar_focus_.app->kind == AppIdentity::Kind::Stream) {
        return;
    }
    const auto& app = *bar_focus_.app;
    const auto* tie = shortcuts_.tie(app);
    // A tie saved under its identity's own name, such as a window class,
    // still wants the real one (R362, R363).
    const bool named = tie && !tie->name.empty() && tie->name != fallback_app_name(app);
    if (named) {
        return;
    }
    // A name kept before shows at once (focused_app_name), and a tie still
    // under its identity's name takes it.
    if (const auto kept = recorded_app_name(name_record_, app);
        !kept.empty() && tie && !shortcut_editor_ && rename_ties(app, kept)) {
        save_shortcuts();
        dirty = true;
    }
    // Looked up once per run of the keyboard, a class's scan through the
    // desktop files included (R363), so a renamed app or a wrong match gets
    // its name again without a scan at every menu open (R376).
    if (looked_up_names_.insert({static_cast<int>(app.kind), app.id}).second) {
        app_names_.request(app);
    }
}
void App::take_app_names() {
    // A tie's name changes only in the model the editor doesn't hold: its ✓
    // would put the old one back. Lookups wait until it closes.
    if (shortcut_editor_) {
        return;
    }
    bool renamed = false;
    std::optional<ShortcutModel> before; // the model before the first rename, kept until checked
    const auto keep = [&] {
        if (!before) {
            before = shortcuts_;
        }
    };
    while (auto result = app_names_.take()) {
        keep();
        // A name found is kept, in place of one kept before; none found falls
        // back on that one. A tie that took the old kept name takes the new.
        if (!result->name.empty()) {
            const auto before = recorded_app_name(name_record_, result->app);
            keep_found_name(result->app, result->name);
            for (auto& tie : shortcuts_.apps) {
                if (tie.app == result->app && !before.empty() && tie.name == before &&
                    before != result->name) {
                    tie.name = result->name;
                    renamed = true;
                }
            }
        } else {
            result->name = recorded_app_name(name_record_, result->app);
        }
        if (bar_focus_.app == result->app) {
            app_name_ = AppName{result->app, result->name};
            dirty = true;
        }
        // A tie saved with the name its identity gives, such as "App" and a
        // Steam ID, takes the real one whenever it is found (R362).
        for (auto& tie : shortcuts_.apps) {
            if (tie.app == result->app && !result->name.empty() && tie.name != result->name &&
                tie.name == fallback_app_name(tie.app)) {
                tie.name = result->name;
                renamed = true;
            }
        }
        // A tie saved with the identity's own name takes the one found, once,
        // unless it changed since.
        for (auto fix = name_fixes_.begin(); fix != name_fixes_.end();) {
            if (fix->app != result->app) {
                ++fix;
                continue;
            }
            for (auto& tie : shortcuts_.apps) {
                if (tie.app == fix->app && tie.name == fix->name && !result->name.empty() &&
                    tie.name != result->name) {
                    tie.name = result->name;
                    renamed = true;
                }
            }
            fix = name_fixes_.erase(fix);
        }
    }
    // Names that would take the file past 512 KB stay out (R410).
    if (renamed && before && !shortcuts_fit(shortcuts_)) {
        shortcuts_ = std::move(*before);
        renamed = false;
    }
    if (renamed) {
        save_shortcuts();
        dirty = true;
    }
}
void App::keep_found_name(const AppIdentity& app, const std::string& name) {
    if (options_.app_name_record.empty() || !record_app_name(name_record_, app, name)) {
        return;
    }
    settings_writer_.save_private(options_.app_name_record, serialize_app_name_record(name_record_));
}
std::string App::assign_unavailable() const {
    if (play_bar_) {
        return play_bar_->client->profiles().app.empty() ? tr("tooltip.shortcuts-assign-unknown")
                                                         : std::string{};
    }
    if (dashboard_focus_) {
        return tr("tooltip.shortcuts-assign-dashboard");
    }
    // A stream is no Steam field; with no app reported for it, it is unknown (R357).
    if (output_.steam_field_target() && !output_.stream_session_target()) {
        return tr("tooltip.shortcuts-assign-steam-field");
    }
    if (bar_focus_.steam && !stream_app_pending()) {
        return tr("tooltip.shortcuts-assign-steam");
    }
    // A stream's app is unknown until its session's answer is in: the bar
    // still holds the last one's.
    if (!bar_focus_.app || stream_app_pending()) {
        return tr("tooltip.shortcuts-assign-unknown");
    }
    if (!shortcuts_.can_assign(*bar_focus_.app)) {
        return tr("tooltip.shortcuts-assign-full");
    }
    return {};
}
void App::assign_profile(std::size_t row) {
    if (row >= bar_model().profiles.size() || !assign_unavailable().empty()) {
        return;
    }
    const auto id = bar_model().profiles[row].id;
    if (play_bar_) {
        play_bar_->client->choose(id, true);
        return;
    }
    const auto app = *bar_focus_.app;
    const auto* tie = shortcuts_.tie(app);
    ShortcutProfileChoice::Changes changes;
    if (tie && tie->profile == id) {
        // Untied: the bar stays as it is until the focus changes.
        shortcuts_.unassign(app);
        std::erase_if(name_fixes_, [&](const AppName& fix) { return fix.app == app; });
        changes = profile_choice_.model_changed(shortcuts_);
    } else {
        // Saved with the name known now; until a lookup lands, the one the
        // identity gives, updated once it does (take_app_names).
        // A stream from a PC is saved with the editor's words for it; no
        // lookup names it.
        const bool stream = app.kind == AppIdentity::Kind::Stream;
        const bool known = stream || (tie && !tie->name.empty()) || (app_name_ && app_name_->app == app);
        const auto name = stream ? tr("shortcuts.app.stream") : focused_app_name();
        // Tried on copies first: a tie that would take the file past what
        // the next start reads changes nothing (R410).
        {
            auto saving = shortcuts_;
            auto choice = profile_choice_;
            if (!saving.assign(app, name, id)) {
                return;
            }
            choice.model_changed(saving);
            choice.pick(saving, id);
            if (!shortcuts_fit(saving)) {
                status_ = tr("status.shortcuts-too-large");
                dirty = true;
                return;
            }
        }
        if (!shortcuts_.assign(app, name, id)) {
            return;
        }
        if (!known) {
            std::erase_if(name_fixes_, [&](const AppName& fix) { return fix.app == app; });
            name_fixes_.push_back({app, name});
            app_names_.request(app);
        }
        // Its other tie is gone; the profile just tied shows at once.
        changes = profile_choice_.model_changed(shortcuts_);
        const auto picked = profile_choice_.pick(shortcuts_, id);
        changes.shortcuts_switch |= picked.shortcuts_switch;
    }
    // Saved at once, the free profile with it.
    save_shortcuts();
    changes.free_profile = false;
    apply_bar_changes(changes);
}
void App::take_shortcuts_result() {
    const auto result = settings_writer_.take_shortcuts_result();
    if (!result) {
        return;
    }
    // The file is in place whether or not its folder's sync worked: only a
    // power loss soon after could still lose it (R336).
    const auto& problem = result->problem;
    const bool saved = !problem || *problem == ShortcutStore::unsynced;
    if (!saved && device_sync_) {
        device_sync_->save_failed();
    }
    if (result->too_large) {
        status_ = tr("status.shortcuts-too-large"); // in the interface's words (R410)
        dirty = true;
    } else if (problem) {
        status_ = tr(saved ? "status.shortcuts-unsynced" : "status.shortcuts-not-saved",
                     {{"error", *problem}});
        dirty = true;
    }
    if (saved && !shortcuts_invalid_.empty()) {
        // The save kept the unreadable file as shortcuts.json.bad and wrote
        // a valid one: the note goes, in Settings and the editor (R323).
        shortcuts_invalid_.clear();
        update_settings_ui();
        dirty = true;
    }
}
std::shared_ptr<App::HeldShortcut> App::shortcut_intent(const std::string& profile, std::size_t index,
                                                        const ShortcutAction& action) const {
    auto intent = std::make_shared<HeldShortcut>();
    intent->profile = profile;
    intent->index = index;
    intent->action = action;
    intent->destination = output_.focus();
    intent->field = host_.context;
    intent->composer = cjk_;
    intent->cancels = output_.cancels();
    intent->candidate_press = chinese_chip_press();
    intent->while_held =
        action.kind == ShortcutAction::Kind::Macro && action.repeat.mode == MacroRepeat::Mode::WhileHeld;
    return intent;
}
void App::replay_shortcut_stop(const std::shared_ptr<HeldShortcut>& intent) {
    if (!intent || intent->destination != output_.focus() || intent->field != host_.context ||
        intent->composer != cjk_ || intent->cancels != output_.cancels()) {
        return;
    }
    const bool own = shortcut_run_ && shortcut_runner_.running() &&
                     shortcut_run_->profile == intent->profile && shortcut_run_->button == intent->index;
    if (!intent->canceled && own && intent->while_held && shortcut_runner_.hold()) {
        intent->start_consumed = true;
        if (intent->released) {
            shortcut_runner_.release();
        }
        return;
    }
    intent->start_consumed = own;
    stop_shortcut_run(own ? "its button was pressed again" : "another bar button was pressed");
}
bool App::held_shortcut_valid(const HeldShortcut& shortcut) const {
    const auto* bar = shown_profile();
    return (!shortcut.candidate_press || shortcut.candidate_press == confirmed_chip_ ||
            shortcut.candidate_press == candidates_.press_id()) &&
           !shortcut.canceled && !shortcut.start_consumed && interaction_active_ && bar_shown() && bar &&
           bar->id == shortcut.profile && shortcut.index < bar->buttons.size() &&
           bar->buttons[shortcut.index].action == shortcut.action &&
           shortcut_button_enabled(bar->buttons[shortcut.index]) &&
           shortcut.destination == output_.focus() && shortcut.field == host_.context &&
           shortcut.composer == cjk_ && shortcut.cancels == output_.cancels() &&
           (!shortcut.while_held || shortcut.released ||
            (bar_press_ && bar_press_->held && bar_press_->deferred.get() == &shortcut));
}
void App::replay_shortcut(const std::shared_ptr<HeldShortcut>& shortcut) {
    if (shortcut && !shortcut->start_consumed && held_shortcut_valid(*shortcut)) {
        press_shortcut_button(shortcut->index, mozc_clock_, shortcut);
    }
}
void App::press_shortcut_button(std::size_t index, double now, std::shared_ptr<HeldShortcut> deferred) {
    const auto* bar = shown_profile();
    if (!bar || index >= bar->buttons.size() || !shortcut_button_enabled(bar->buttons[index])) {
        return;
    }
    // Copied: what follows may change the model's storage.
    const auto profile_id = bar->id;
    auto action = bar->buttons[index].action;
    if (action.kind == ShortcutAction::Kind::Run) {
        if (play_bar_) {
            if (const auto& ref = bar->buttons[index].remote) {
                play_bar_->client->press(profile_id, ref->id);
            }
            return;
        }
        start_run_button(profile_id, index, bar->buttons[index]);
        return;
    }
    if (deferred && !held_shortcut_valid(*deferred)) {
        return;
    }
    // Without a target, as a key: Focus mode's icon shakes.
    if (refuse_without_target(now) || !backend_ready_) {
        return;
    }
    // As on the main keyboard, finish the earlier tap in press order.
    // This can commit a choice, defer a pull, or start another lookup.
    if (cjk_ && (cjk_->syllables() || cjk_->phonetic_keys()) && (key_flick_ || swipe_track_)) {
        finish_held_taps(std::nullopt, false);
        if (deferred && !held_shortcut_valid(*deferred)) {
            return;
        }
    }
    // A pending swiped word and an unfinished reading go out first, as
    // before any raw shortcut.
    finish_swipe(true);
    discard_swipe();
    swipe_space_ = SwipeSpace::None;
    const bool ranking = cjk_ && options_.background_chinese && cjk_->ranking_pending();
    const bool queued = cjk_ && options_.background_chinese && !replaying_input_ && japanese_holding();
    const auto chip = chinese_chip_press();
    if (chip || ranking || queued) {
        if (chip) {
            waiting_chip_ = chip;
        }
        if (!deferred) {
            deferred = shortcut_intent(profile_id, index, action);
            if (deferred->while_held && bar_press_) {
                bar_press_->deferred = deferred;
            }
        }
        HeldInput pending;
        pending.kind = HeldInput::Kind::Shortcut;
        pending.shortcut = std::move(deferred);
        hold_input(std::move(pending));
        chinese_wait_ |= ranking;
        dirty = true;
        return;
    }
    if (!commit_composition()) {
        dirty = true;
        return;
    }
    if (deferred && !held_shortcut_valid(*deferred)) {
        drop_held_input(true, false);
        return; // Admission may have observed a target or field change.
    }
    if (!output_.admit(true, now)) {
        update_output_status();
        dirty = true;
        return;
    }
    // Only the button's own modifiers: latched ones clear, held or locked
    // ones come up first (a lock stays locked).
    if (!keyboard_.clear_for_shortcut()) {
        return;
    }
    if (deferred && !held_shortcut_valid(*deferred)) {
        drop_held_input(true, false);
        return;
    }
    // A shortcut may move the cursor: the word being typed is forgotten.
    lose_word();
    if (shortcut_runner_.start(action, now, !(deferred && deferred->while_held && deferred->released))) {
        shortcut_run_ = ShortcutRun{profile_id, index};
        // What kind of run, into what kind of target (R421): no label, key, app or profile.
        std::cout << "Shortcut bar run started: ";
        if (action.kind == ShortcutAction::Kind::Keys) {
            std::cout << "shortcut";
        } else if (action.repeat.mode == MacroRepeat::Mode::Times) {
            std::cout << "macro, " << action.repeat.count << " times";
        } else {
            std::cout << (action.repeat.mode == MacroRepeat::Mode::WhileHeld ? "macro, while held"
                                                                             : "macro, once");
        }
        std::cout << ", into "
                  << (output_.stream_session_target() ? "a stream session"
                      : output_.steam_field_target()  ? "a Steam field"
                                                      : "a local window")
                  << ".\n"
                  << std::flush;
    } else {
        // Refused as a key would be: its status, or a queue too full for
        // the whole sequence. Without typing the status already says why.
        update_output_status();
        if (output_.enabled() && output_.can_queue(1)) {
            status_ = tr("output.queue-full");
        }
    }
    dirty = true;
}
void App::start_run_button(const std::string& profile, std::size_t index, const ShortcutButton& button) {
    // One start at a time for a button: its next press waits for the report.
    if (std::any_of(pending_starts_.begin(), pending_starts_.end(), [&](const PendingStart& start) {
            return start.profile == profile && start.button == index;
        })) {
        return;
    }
    // A preview has no side effects, and its config folder may be the user's
    // own: its Run buttons start nothing. The simulator, a VR run, keeps
    // them (R408).
    if (options_.mode == Mode::Preview) {
        std::cerr << "Preview: Run buttons start no program\n";
        return;
    }
    LaunchRequest request;
    request.script = button.action.script;
    request.command = button.action.command;
    // Absolute now, from the keyboard's working folder: the program runs in
    // the home folder (R356).
    std::error_code error;
    request.scripts = fs::absolute(scripts_folder(config_dir()), error);
    if (error) {
        request.scripts = scripts_folder(config_dir()); // launch() makes it absolute or fails
    }
    const char* home = std::getenv("HOME");
    request.home = home && *home ? home : "/";
    request.environment = child_environment(current_environment());
    const auto id = ++next_start_;
    auto label = button.label;
    std::replace(label.begin(), label.end(), '\n', ' ');
    pending_starts_.push_back({id, profile, index, std::move(label)});
    launcher_.start(id, std::move(request));
}
void App::take_started() {
    while (const auto result = launcher_.take()) {
        const auto start = std::find_if(pending_starts_.begin(), pending_starts_.end(),
                                        [&](const PendingStart& item) { return item.id == result->id; });
        if (start == pending_starts_.end()) {
            continue;
        }
        if (result->failure != LaunchFailure::None) {
            // Only the kind, as a number: never the label, script or command.
            std::cerr << "Shortcut bar: a Run button did not start (failure "
                      << static_cast<int>(result->failure) << ")\n";
            // A button without a label has a sentence of its own (R353).
            status_ = start->label.find_first_not_of(' ') == std::string::npos
                          ? tr("status.shortcuts-run-failed-unlabeled")
                          : tr("status.shortcuts-run-failed", {{"button", start->label}});
            dirty = true;
        }
        pending_starts_.erase(start);
    }
}
void App::scene_pointer_ended(bool dashboard) {
    if (output_.stream_session_target()) {
        stop_shortcut_run(dashboard ? "the dashboard opened over the stream"
                                    : "Stay open over apps ended over the stream");
    }
}
void App::stop_shortcut_run(const char* reason) {
    if (shortcut_runner_.running() || shortcut_run_) {
        if (shortcut_runner_.running()) {
            std::cout << "Shortcut bar run stopped: " << reason << ".\n" << std::flush;
        }
        shortcut_runner_.stop();
        shortcut_run_.reset();
        dirty = true;
    }
}
#ifdef FRAMEKEYBOARD_DEBUG_MODE
void App::add_sample_shortcuts() {
    if (!shortcuts_.profiles.empty()) {
        return;
    }
    // Profiles to try the bar with: everyday editing with two macros, enough
    // keys to scroll, and a terminal's keys assigned to an app.
    ShortcutProfile editing{
        "sample-editing",
        "Sample editing",
        {keys("Undo", {chord({"ControlLeft"}, "KeyZ")}), keys("Redo", {chord({"ControlLeft"}, "KeyY")}),
         keys("Save", {chord({"ControlLeft"}, "KeyS")}), keys("Find", {chord({"ControlLeft"}, "KeyF")}),
         keys("Select\nall", {chord({"ControlLeft"}, "KeyA")}),
         keys("Close\ntab", {chord({"ControlLeft"}, "KeyW")}),
         // Two macros: one repeated three times, one while held.
         macro("Line end,\ndown ×3",
               {keys_step({chord({}, "End")}), wait_step(200), keys_step({chord({}, "ArrowDown")})},
               {MacroRepeat::Mode::Times, 3}),
         macro("Page down\nheld", {keys_step({chord({}, "PageDown")}), wait_step(300)},
               {MacroRepeat::Mode::WhileHeld, 0})}};
    ShortcutProfile many{
        "sample-keys",
        "Sample keys",
        {keys("Home", {chord({}, "Home")}), keys("End", {chord({}, "End")}),
         keys("Page\nup", {chord({}, "PageUp")}), keys("Page\ndown", {chord({}, "PageDown")}),
         keys("←", {chord({}, "ArrowLeft")}), keys("→", {chord({}, "ArrowRight")}),
         keys("↑", {chord({}, "ArrowUp")}), keys("↓", {chord({}, "ArrowDown")}),
         keys("Tab", {chord({}, "Tab")}), keys("Shift\nTab", {chord({"ShiftLeft"}, "Tab")}),
         keys("Esc", {chord({}, "Escape")}), keys("Ctrl\nHome", {chord({"ControlLeft"}, "Home")}),
         keys("Ctrl\nEnd", {chord({"ControlLeft"}, "End")}),
         keys("Word\nleft", {chord({"ControlLeft"}, "ArrowLeft")}),
         keys("Word\nright", {chord({"ControlLeft"}, "ArrowRight")}),
         keys("Copy", {chord({"ControlLeft"}, "KeyC")}), keys("Paste", {chord({"ControlLeft"}, "KeyV")}),
         keys("Save,\nthen close", {chord({"ControlLeft"}, "KeyS"), chord({"ControlLeft"}, "KeyW")})}};
    // A terminal's own keys, for the simulator's made-up Terminal (its App
    // button), assigned to it.
    ShortcutProfile terminal{"sample-terminal",
                             "Sample terminal",
                             {keys("Copy", {chord({"ControlLeft", "ShiftLeft"}, "KeyC")}),
                              keys("Paste", {chord({"ControlLeft", "ShiftLeft"}, "KeyV")}),
                              keys("Stop", {chord({"ControlLeft"}, "KeyC")}),
                              keys("Clear", {chord({"ControlLeft"}, "KeyL")}),
                              keys("Tab", {chord({}, "Tab")}), keys("Esc", {chord({}, "Escape")})}};
    shortcuts_.profiles = {std::move(editing), std::move(many), std::move(terminal)};
    shortcuts_.free_profile = shortcuts_.profiles.front().id; // shows wherever no app has a profile
    shortcuts_.apps = {
        {{AppIdentity::Kind::Desktop, "org.example.Terminal"}, "Terminal", "sample-terminal"}};
    save_shortcuts();
    // Shown at once, in place of the empty bar the toolbar may have opened.
    configure_bar();
}
#endif
} // namespace framekeyboard

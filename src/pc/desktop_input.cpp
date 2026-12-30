#include "desktop_input.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstdlib>
#include <fcntl.h>
#include <glib.h>
#include <linux/input-event-codes.h>
#include <unistd.h>

namespace framekeyboard::pc {
namespace {
using Clock = std::chrono::steady_clock;
constexpr auto negotiation_limit = std::chrono::seconds(5);
constexpr auto native_wait = std::chrono::milliseconds(150);

// Try the actual modifier sequence on a private XKB state. Remapped keys
// may toggle a lock or group on either edge. XKB keycodes add 8 to evdev.
std::optional<std::pair<int, int>> control_chord(xkb_state* active, int trigger, xkb_keysym_t symbol,
                                                 EditKeys keys,
                                                 std::optional<xkb_keysym_t> alternate = {}) {
    if (!trigger || !active || keys == EditKeys::SelectionOnly) {
        return {};
    }
    auto* map = xkb_state_get_keymap(active);
    const bool shift = keys == EditKeys::CtrlShift;
    const char* extra_name = shift ? XKB_MOD_NAME_SHIFT : XKB_MOD_NAME_ALT;
    const auto group = xkb_state_serialize_layout(active, XKB_STATE_LAYOUT_EFFECTIVE);
    const auto locks = xkb_state_serialize_mods(active, XKB_STATE_MODS_LOCKED);
    for (const int ctrl : {KEY_LEFTCTRL, KEY_RIGHTCTRL}) {
        for (const int side : {0, 1}) {
            if (side && keys == EditKeys::Standard) {
                break;
            }
            const int extra = keys == EditKeys::Standard ? 0
                              : shift                    ? (side ? KEY_RIGHTSHIFT : KEY_LEFTSHIFT)
                                                         : (side ? KEY_RIGHTALT : KEY_LEFTALT);
            std::unique_ptr<xkb_state, decltype(&xkb_state_unref)> trial(xkb_state_new(map),
                                                                         xkb_state_unref);
            if (!trial) {
                return {};
            }
            auto* state = trial.get();
            xkb_state_update_mask(state, 0, 0, locks, 0, 0, group);
            auto stable = [&] {
                return xkb_state_serialize_layout(state, XKB_STATE_LAYOUT_EFFECTIVE) == group &&
                       xkb_state_serialize_mods(state, XKB_STATE_MODS_LOCKED) == locks &&
                       !xkb_state_serialize_mods(state, XKB_STATE_MODS_LATCHED);
            };
            const auto press = [&](int code, xkb_key_direction direction) {
                xkb_state_update_key(state, static_cast<xkb_keycode_t>(code + 8), direction);
                return stable();
            };
            const auto held = [&](const char* name) {
                return xkb_state_mod_names_are_active(state, XKB_STATE_MODS_DEPRESSED,
                                                      XKB_STATE_MATCH_ALL, XKB_MOD_NAME_CTRL, name,
                                                      nullptr);
            };
            if (!press(ctrl, XKB_KEY_DOWN) || !held(nullptr) ||
                (extra && (!press(extra, XKB_KEY_DOWN) || !held(extra_name)))) {
                continue;
            }
            const auto actual = xkb_keysym_to_lower(xkb_state_key_get_one_sym(state, trigger + 8));
            if (actual != symbol && actual != alternate) {
                continue;
            }
            if (press(trigger, XKB_KEY_DOWN) && press(trigger, XKB_KEY_UP) &&
                (!extra || press(extra, XKB_KEY_UP)) && press(ctrl, XKB_KEY_UP) &&
                !xkb_state_serialize_mods(state, XKB_STATE_MODS_DEPRESSED)) {
                return std::pair{ctrl, extra};
            }
        }
    }
    return {};
}
// Rehearse the actual left/right sequence for a shifted printable key.
// A layout switch or lock must never masquerade as a regular Shift key.
using KeyState = std::unique_ptr<xkb_state, decltype(&xkb_state_unref)>;
KeyState shifted_state(xkb_state* active, const std::set<int>& shifts) {
    KeyState probe(xkb_state_new(xkb_state_get_keymap(active)), xkb_state_unref);
    const auto group = xkb_state_serialize_layout(active, XKB_STATE_LAYOUT_EFFECTIVE);
    const auto locks = xkb_state_serialize_mods(active, XKB_STATE_MODS_LOCKED);
    if (!probe || xkb_state_serialize_mods(active, XKB_STATE_MODS_LATCHED)) {
        return {nullptr, xkb_state_unref};
    }
    xkb_state_update_mask(probe.get(), xkb_state_serialize_mods(active, XKB_STATE_MODS_DEPRESSED), 0,
                          locks, 0, 0, group);
    for (int code : shifts) {
        const auto key = static_cast<xkb_keycode_t>(code + 8);
        const auto sym = xkb_state_key_get_one_sym(probe.get(), key);
        if (sym != XKB_KEY_Shift_L && sym != XKB_KEY_Shift_R) {
            return {nullptr, xkb_state_unref};
        }
        xkb_state_update_key(probe.get(), key, XKB_KEY_DOWN);
        if (xkb_state_serialize_layout(probe.get(), XKB_STATE_LAYOUT_EFFECTIVE) != group ||
            xkb_state_serialize_mods(probe.get(), XKB_STATE_MODS_LOCKED) != locks ||
            !xkb_state_mod_name_is_active(probe.get(), XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_DEPRESSED)) {
            return {nullptr, xkb_state_unref};
        }
    }
    return probe;
}
} // namespace
DesktopInput::DesktopInput(std::filesystem::path directory)
    : config_(directory), modes_(std::move(directory)) {
}
void DesktopInput::request_access() {
    if (portal_ || status_ != Status::WaitingForVR) {
        return;
    }
    status_ = Status::Permission;
    portal_ = std::make_unique<KeyboardPortal>(config_);
}

DesktopInput::DesktopInput(int fd, FocusReader reader, std::unique_ptr<Clipboard> clipboard)
    : clipboard_(std::move(clipboard)), read_focus_(std::move(reader)) {
    connect(fd);
}

DesktopInput::~DesktopInput() {
    end(Status::Lost);
}

void DesktopInput::connect(int fd) {
    if (fd < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 || !(connection_ = ei_new_sender(nullptr))) {
        if (fd >= 0) {
            close(fd);
        }
        end(Status::Lost);
        return;
    }
    ei_configure_name(connection_, "Full Keyboard");
    ei_log_set_handler(connection_, [](ei*, ei_log_priority, const char*, ei_log_context*) {});
    // libei consumes the fd even on error. Keep the portal session alive.
    if (ei_setup_backend_fd(connection_, fd) != 0) {
        end(Status::Lost);
        return;
    }
    deadline_ = Clock::now() + negotiation_limit;
    status_ = Status::Connecting;
}

void DesktopInput::portal_events(bool want_input) {
    using Phase = KeyboardPortal::Status;
    const auto phase = portal_->poll(want_input);
    if (phase == Phase::Denied || phase == Phase::Closed) {
        end(granted_ ? Status::Lost : Status::Denied);
        return;
    }
    if (phase == Phase::Asking) {
        return;
    }
    granted_ = true;
    if (!want_input) {
        return;
    }
    if (phase != Phase::Connected) {
        status_ = Status::Connecting;
        return;
    }
    if (!connection_) {
        connect(portal_->take_fd());
        if (!connection_) {
            return;
        }
    }
    if (!terminal_) {
        const char* bus = std::getenv("DBUS_SESSION_BUS_ADDRESS");
        terminal_ = std::make_unique<DesktopTerminal>();
        if (!bus || !terminal_->attach(bus)) {
            end(Status::NoFocus);
            return;
        }
        deadline_ = Clock::now() + negotiation_limit;
        status_ = Status::Connecting;
        text_input_.emplace();
        read_focus_ = [this] {
            terminal_->process();
            const auto serial = terminal_->activations();
            return Focus{serial,
                         terminal_->reported() && !terminal_->app().empty(),
                         terminal_->edit_keys(),
                         terminal_->app(),
                         terminal_->gamescope_pid(),
                         text_input_->poll(serial)};
        };
    }
}

void DesktopInput::standby() {
    // Only the user-approved portal session survives the gap between
    // streams. Stop input, the Gamescope IME and the KWin focus listener.
    if (terminal_ || keys_live_ || text_live_) {
        cancel_text();
        gamescope_.reset();
        release_all();
        for (auto& [device, state] : devices_) {
            if (state.emulating) {
                ei_device_stop_emulating(device);
                state.emulating = false;
            }
        }
        keys_live_ = text_live_ = false;
        read_focus_ = {};
        text_input_.reset();
        terminal_.reset();
        focus_ = {};
        target_ = {};
        reset_ = false;
    }
    if (portal_) {
        portal_events(false);
    }
    if (connection_) {
        dispatch_events();
    }
    if (granted_) {
        status_ = Status::WaitingForVR;
    }
}

void DesktopInput::key(int code, bool pressed) {
    ei_device_keyboard_key(keyboard_, static_cast<std::uint32_t>(code), pressed);
    ei_device_frame(keyboard_, ei_now(connection_));
}

std::uint64_t DesktopInput::send_ping() {
    // libei assigns increasing IDs at creation. Issue all pings here
    // immediately so ID order matches the order of requests on this seat.
    auto* ping = ei_new_ping(connection_);
    last_ping_ = ei_ping_get_id(ping);
    ei_ping(ping);
    ei_ping_unref(ping);
    return *last_ping_;
}

void DesktopInput::note_release(xkb_mod_mask_t modifiers) {
    released_mods_ |= modifiers;
    release_sync_.reset();
    for (auto bits = modifiers; bits; bits &= bits - 1) {
        released_after_[static_cast<std::size_t>(std::countr_zero(bits))] = last_ping_;
    }
}

void DesktopInput::confirm_releases(std::uint64_t reply) {
    for (auto bits = released_mods_; bits; bits &= bits - 1) {
        const auto bit = static_cast<std::size_t>(std::countr_zero(bits));
        const auto before = released_after_[bit];
        if (!before || reply > *before) {
            released_mods_ &= ~(xkb_mod_mask_t{1} << bit);
        }
    }
    if (release_sync_ && reply >= *release_sync_) {
        release_sync_.reset();
    }
}

void DesktopInput::reconcile_physical_state(xkb_mod_mask_t depressed_mods, bool first) {
    auto* probe = physical_state_.get();
    // A mask update alone leaves XKB's per-key modifier counts intact.
    // Retire disproved downs in the probe before another key can bring
    // the same bit back. The actual key stays held on the EIS device.
    const auto dropped = xkb_state_serialize_mods(probe, XKB_STATE_MODS_DEPRESSED) & ~depressed_mods;
    if (!first && dropped) {
        for (auto& [code, press] : held_) {
            if (!press.probe_released && (press.modifiers & dropped) &&
                !(press.modifiers & depressed_mods)) {
                xkb_state_update_key(probe, static_cast<xkb_keycode_t>(code + 8), XKB_KEY_UP);
                press.probe_released = true;
            }
        }
    }
    // EIS reports only the effective group. Preserve temporary and
    // latched contributions during a hold so key-up still changes groups.
    const auto depressed = first ? 0 : xkb_state_serialize_layout(probe, XKB_STATE_LAYOUT_DEPRESSED);
    const auto latched = first ? 0 : xkb_state_serialize_layout(probe, XKB_STATE_LAYOUT_LATCHED);
    const auto groups = xkb_keymap_num_layouts(keymap_.get());
    const auto locked = (group_ + groups - (depressed + latched) % groups) % groups;
    xkb_state_update_mask(
        probe, depressed_mods, xkb_state_serialize_mods(state_.get(), XKB_STATE_MODS_LATCHED),
        xkb_state_serialize_mods(state_.get(), XKB_STATE_MODS_LOCKED), depressed, latched, locked);
}

xkb_mod_mask_t DesktopInput::held_selector_modifiers(int released_code) const {
    // Normal delivery extracts the released key first. release_all walks the map in place.
    xkb_mod_mask_t modifiers = 0;
    for (const auto& [code, held] : held_) {
        if (code != released_code && held.possible_selector && !held.probe_released) {
            modifiers |= held.modifiers;
        }
    }
    return modifiers;
}

bool DesktopInput::probe_layout_key(xkb_keycode_t position, xkb_mod_mask_t depressed,
                                    PhysicalPress& press) const {
    KeyState trial(xkb_state_new(keymap_.get()), xkb_state_unref);
    if (!trial) {
        press.layout_release = true;
        return true;
    }
    xkb_state_update_mask(trial.get(), depressed,
                          xkb_state_serialize_mods(state_.get(), XKB_STATE_MODS_LATCHED),
                          xkb_state_serialize_mods(state_.get(), XKB_STATE_MODS_LOCKED), 0, 0, group_);
    const auto down = xkb_state_update_key(trial.get(), position, XKB_KEY_DOWN);
    const auto up = xkb_state_update_key(trial.get(), position, XKB_KEY_UP);
    if (down || up) {
        press.independent_release = false;
    }
    // Keep the release requirement from any plausible interpretation of this press.
    if (up & XKB_STATE_LAYOUT_EFFECTIVE) {
        press.layout_release = true;
    }
    return down & XKB_STATE_LAYOUT_EFFECTIVE;
}

void DesktopInput::physical_key(int code, bool pressed, PhysicalPress& press) {
    key(code, pressed);
    // A resumed device may report its group separately from the resume
    // event. Seed the new probe on first use, even if a pre-pause ping
    // is still pending. Only an existing probe can predict past a ping.
    const bool fresh = !physical_state_;
    if (fresh) {
        if (!pressed || !state_ || xkb_keymap_num_layouts(keymap_.get()) < 2) {
            return;
        }
        physical_state_.reset(xkb_state_new(keymap_.get()));
        if (!physical_state_) {
            return;
        }
    }
    auto* probe = physical_state_.get();
    // The PC can switch groups even while we hold another key. Reconcile
    // the probe before the next edge, keeping its key-down history for
    // releases. An outstanding ping means our own events may be ahead
    // of the last report, so do not rewind the prediction in that case.
    const bool different_group = xkb_state_serialize_layout(probe, XKB_STATE_LAYOUT_EFFECTIVE) != group_;
    const bool first = fresh || (pressed && held_.size() == 1);
    const auto reported = xkb_state_serialize_mods(state_.get(), XKB_STATE_MODS_DEPRESSED);
    const auto latched_mods = xkb_state_serialize_mods(state_.get(), XKB_STATE_MODS_LATCHED);
    const auto locked_mods = xkb_state_serialize_mods(state_.get(), XKB_STATE_MODS_LOCKED);
    const auto predicted = first ? 0 : xkb_state_serialize_mods(probe, XKB_STATE_MODS_DEPRESSED);
    // Sticky modifiers can be set or cleared independently of the
    // physical keys and the group. Keep pending local downs intact.
    const bool sticky_changed =
        latched_mods != xkb_state_serialize_mods(probe, XKB_STATE_MODS_LATCHED) ||
        locked_mods != xkb_state_serialize_mods(probe, XKB_STATE_MODS_LOCKED);
    if (fresh || (!layout_sync_ && (different_group || first || sticky_changed))) {
        reconcile_physical_state(predicted, first);
    }
    const auto position = static_cast<xkb_keycode_t>(code + 8);
    if (pressed) {
        // Use the key's role at press time. For example, the PC can map
        // Menu to Super or to a temporary group, even on a standard layout.
        press.independent_release = !is_modifier(code);
    }
    // XKB counts both Shift keys even though the second down doesn't
    // change the mask. Track shared bits even before the first reply.
    bool sync_modifiers = false;
    if (first) {
        confirmed_mods_ = 0;
    } else if (pressed && predicted) {
        KeyState trial(xkb_state_new(keymap_.get()), xkb_state_unref);
        if (trial) {
            // Put the active modifiers in the trial's locked mask to
            // select the same key level with an empty depressed mask.
            xkb_state_update_mask(trial.get(), 0, 0,
                                  xkb_state_serialize_mods(probe, XKB_STATE_MODS_EFFECTIVE), 0, 0,
                                  xkb_state_serialize_layout(probe, XKB_STATE_LAYOUT_EFFECTIVE));
            xkb_state_update_key(trial.get(), position, XKB_KEY_DOWN);
            press.modifiers =
                predicted & xkb_state_serialize_mods(trial.get(), XKB_STATE_MODS_DEPRESSED);
            // Only a previously confirmed bit needs protection from a
            // delayed clear. Pending pings are renewed below on every down.
            sync_modifiers = (press.modifiers & confirmed_mods_) != 0;
        } else {
            press.independent_release = false;
            sync_modifiers = confirmed_mods_ != 0;
        }
    }
    auto disputed = layout_sync_ ? layout_sync_->disputed : 0;
    bool external_switch = press.layout_release;
    if (pressed) {
        // PC-only modifiers have no matching local release. Keep them
        // out of the persistent probe and try their effects separately.
        const auto combined = reported | predicted;
        if ((reported & ~predicted) || (layout_sync_ && sticky_changed)) {
            external_switch = probe_layout_key(position, combined, press);
        }
        // Both masks can still say Shift after its real owner went up.
        // Plain Menu can select a temporary layout where Shift+Menu cannot.
        if (combined & disputed) {
            external_switch |= probe_layout_key(position, combined & ~disputed, press);
        }
    }
    const auto changed =
        press.probe_released
            ? 0
            : xkb_state_update_key(probe, position, pressed ? XKB_KEY_DOWN : XKB_KEY_UP);
    if (pressed) {
        if (changed &
            (XKB_STATE_LAYOUT_DEPRESSED | XKB_STATE_LAYOUT_LATCHED | XKB_STATE_LAYOUT_LOCKED)) {
            // Keep real layout actions until their matching release.
            press.modifiers = 0;
        } else if (changed & XKB_STATE_MODS_DEPRESSED) {
            press.modifiers |= xkb_state_serialize_mods(probe, XKB_STATE_MODS_DEPRESSED) & ~predicted;
        }
        press.possible_selector = press.modifiers && (external_switch || press.layout_release);
        // A shared modifier can have a zero mask delta. Conversely, a
        // group action may change state without contributing any modifier.
        if (changed || press.modifiers || external_switch || press.layout_release) {
            press.independent_release = false;
        }
    } else if (confirmed_mods_ || press.modifiers) {
        const auto remaining = xkb_state_serialize_mods(probe, XKB_STATE_MODS_DEPRESSED);
        confirmed_mods_ &= remaining;
        if (!press.probe_released && (press.modifiers & ~remaining)) {
            note_release(press.modifiers & ~remaining);
        }
        // A report can confirm Shift without telling us which Shift supplied it.
        // The remaining Shift might only be a layout selector. Cover this release
        // even if the previous ping is still in flight, before Menu can switch groups.
        const auto shared = press.probe_released ? 0 : press.modifiers & remaining;
        if (shared || disputed) {
            disputed = (disputed | shared) & remaining & held_selector_modifiers(code);
            sync_modifiers = (shared & disputed) != 0;
        }
        press.possible_selector = false;
    }
    const bool layout_changed = external_switch || (changed & XKB_STATE_LAYOUT_EFFECTIVE);
    if (sync_modifiers || layout_changed || (pressed && layout_sync_)) {
        // While a switch is in flight, cover each new down with the
        // latest ping. An earlier pong cannot retire a newer modifier.
        const bool release_only =
            !pressed && !layout_changed && (!layout_sync_ || layout_sync_->release_only);
        layout_sync_ = LayoutSync{send_ping(), disputed, release_only};
    } else if (layout_sync_) {
        layout_sync_->disputed = disputed;
        // No intervening down or layout-changing release. Once the last
        // possible selector is up, the confirmed layout is safe to use.
        if (layout_sync_->release_only && !disputed) {
            layout_sync_.reset();
        }
    }
}

void DesktopInput::release_all() {
    if (keys_live_ && !held_.empty()) {
        for (bool modifiers : {false, true}) {
            for (auto& [code, press] : held_) {
                if (is_modifier(code) == modifiers) {
                    physical_key(code, false, press);
                }
            }
        }
        ei_dispatch(connection_);
    }
    held_.clear();
    confirmed_mods_ = 0;
    released_mods_ = 0;
    release_sync_.reset();
}
void DesktopInput::disconnect() {
    cancel_text();
    end(Status::WaitingForVR);
    read_focus_ = {};
    target_ = {};
}
void DesktopInput::end(Status reason) {
    gamescope_.reset();
    reset_ |= ready() || !held_.empty();
    status_ = reason;
    release_all();
    if (keys_live_) {
        ei_device_stop_emulating(keyboard_);
    }
    if (text_live_ && text_ != keyboard_) {
        ei_device_stop_emulating(text_);
    }
    if (connection_) {
        ei_dispatch(connection_);
    }
    keys_live_ = text_live_ = false;
    keyboard_ = text_ = nullptr;
    devices_.clear();
    seat_ = nullptr;
    seats_.clear();
    if (connection_) {
        connection_ = ei_unref(connection_);
    }
    physical_state_.reset();
    layout_sync_.reset();
    last_ping_.reset();
    state_.reset();
    keymap_.reset();
    focus_ = {};
    portal_.reset();
    granted_ = false;
    text_input_.reset();
    terminal_.reset();
}
void DesktopInput::device_event(ei_event* event) {
    if (ei_event_get_type(event) == EI_EVENT_PONG) {
        const auto id = ei_ping_get_id(ei_event_pong_get_ping(event));
        confirm_releases(id);
        if (layout_sync_ && layout_sync_->id == id) {
            layout_sync_.reset();
            if (physical_state_ && !held_.empty()) {
                // The compositor may have used a held key as a selector
                // instead of a modifier. This pong covers every down so far.
                // Drop disproved predictions without importing PC-only
                // modifiers or restoring keys we have already released.
                const auto predicted =
                    xkb_state_serialize_mods(physical_state_.get(), XKB_STATE_MODS_DEPRESSED);
                const auto reported = xkb_state_serialize_mods(state_.get(), XKB_STATE_MODS_DEPRESSED);
                confirmed_mods_ = predicted & reported;
                reconcile_physical_state(confirmed_mods_, false);
            }
        }
        if (entry_ && entry_->modifier_sync == id) {
            entry_->synced = true;
        }
        return;
    }
    auto* d = ei_event_get_device(event);
    switch (ei_event_get_type(event)) {
    case EI_EVENT_SEAT_ADDED: {
        auto* seat = ei_event_get_seat(event);
        if (ei_seat_has_capability(seat, EI_DEVICE_CAP_KEYBOARD) &&
            ei_seat_has_capability(seat, EI_DEVICE_CAP_TEXT)) {
            seats_.push_back(Seat(ei_seat_ref(seat), ei_seat_unref));
        }
        break;
    }
    case EI_EVENT_SEAT_REMOVED:
        if (seat_ && ei_event_get_seat(event) == seat_) {
            // libei has already removed the devices. Drop this seat too,
            // keeping the authorized connection for its replacement.
            seat_ = nullptr;
            reset_ = true;
            status_ = Status::Connecting;
            deadline_ = Clock::now() + negotiation_limit;
        }
        std::erase_if(seats_, [&](const Seat& seat) { return seat.get() == ei_event_get_seat(event); });
        break;
    case EI_EVENT_DEVICE_ADDED:
        if (seat_ && ei_device_get_seat(d) == seat_ &&
            (ei_device_has_capability(d, EI_DEVICE_CAP_KEYBOARD) ||
             ei_device_has_capability(d, EI_DEVICE_CAP_TEXT))) {
            devices_.try_emplace(d, d);
        }
        break;
    case EI_EVENT_KEYBOARD_MODIFIERS:
        if (auto it = devices_.find(d); it != devices_.end()) {
            // The compositor may send a replacement's current modifiers
            // before retiring the previous keyboard.
            auto& info = it->second;
            info.group = ei_event_keyboard_get_xkb_group(event);
            info.depressed = ei_event_keyboard_get_xkb_mods_depressed(event);
            info.latched = ei_event_keyboard_get_xkb_mods_latched(event);
            info.locked = ei_event_keyboard_get_xkb_mods_locked(event);
            if (d == keyboard_ && state_) {
                if (group_ != info.group) {
                    ++layout_revision_;
                    group_ = info.group;
                }
                xkb_state_update_mask(state_.get(), info.depressed, info.latched, info.locked, 0, 0,
                                      group_);
                // A PC-held key can temporarily supply the same bit as a
                // remote selector. Honor a later clear only for bits the
                // last reply covered, never an unconfirmed local down.
                const auto cleared = confirmed_mods_ & ~info.depressed;
                // A release-only ping covers no new downs and may be
                // retired without a pong. Don't lose clears in that gap.
                if (cleared && (!layout_sync_ || layout_sync_->release_only) && physical_state_) {
                    const auto predicted =
                        xkb_state_serialize_mods(physical_state_.get(), XKB_STATE_MODS_DEPRESSED);
                    confirmed_mods_ &= info.depressed;
                    reconcile_physical_state(predicted & ~cleared, false);
                }
            }
        }
        break;
    case EI_EVENT_DEVICE_RESUMED:
        if (auto it = devices_.find(d); it != devices_.end()) {
            it->second.resumed = true;
        }
        break;
    case EI_EVENT_DEVICE_PAUSED:
    case EI_EVENT_DEVICE_REMOVED:
        if (auto it = devices_.find(d); it != devices_.end()) {
            auto& info = it->second;
            info.resumed = info.emulating = false;
            info.depressed = info.latched = info.locked = 0;
            if (d == keyboard_ || d == text_) {
                reset_ = true;
                // A paused keyboard has already dropped its keys. Losing
                // just the text device still requires releasing our holds.
                if (d == keyboard_) {
                    keys_live_ = false;
                    // A pause neutralizes the device without individual ups.
                    // Updating the XKB mask cannot clear its key-down history.
                    // Keep any outstanding layout ping until its reply arrives.
                    physical_state_.reset();
                }
                if (d == text_) {
                    text_live_ = false;
                }
                release_all();
                status_ = Status::Connecting;
                deadline_ = Clock::now() + negotiation_limit;
            }
            if (ei_event_get_type(event) == EI_EVENT_DEVICE_REMOVED) {
                if (d == keyboard_) {
                    keyboard_ = nullptr;
                    layout_sync_.reset();
                    state_.reset();
                    keymap_.reset();
                }
                if (d == text_) {
                    text_ = nullptr;
                }
                devices_.erase(it);
            }
        }
        break;
    case EI_EVENT_DISCONNECT:
        keys_live_ = text_live_ = false;
        status_ = Status::Lost;
        reset_ = true;
        break;
    default:
        break;
    }
}

void DesktopInput::select_devices() {
    // Keep an existing assignment through a pause. After removal, use
    // only a single eligible survivor, regardless of announcement order.
    auto select = [&](ei_device*& current, ei_device_capability capability) {
        if (!current) {
            ei_device* candidate = nullptr;
            for (const auto& [d, info] : devices_) {
                if (info.resumed && ei_device_has_capability(d, capability)) {
                    if (candidate) {
                        return false;
                    }
                    candidate = d;
                }
            }
            if (!candidate) {
                return false;
            }
            current = candidate;
            if (capability == EI_DEVICE_CAP_KEYBOARD) {
                read_ei_keymap(current, context_, keymap_);
                ++layout_revision_;
                state_.reset(keymap_ ? xkb_state_new(keymap_.get()) : nullptr);
                layout_sync_.reset();
            }
        }
        auto& info = devices_.at(current);
        if (!info.resumed) {
            return false;
        }
        if (capability == EI_DEVICE_CAP_KEYBOARD && state_) {
            if (group_ != info.group) {
                ++layout_revision_;
                group_ = info.group;
            }
            xkb_state_update_mask(state_.get(), info.depressed, info.latched, info.locked, 0, 0, group_);
        }
        if (!info.emulating) {
            ei_device_start_emulating(current, ++sequence_);
            info.emulating = true;
        }
        return true;
    };
    if (!keys_live_) {
        keys_live_ = select(keyboard_, EI_DEVICE_CAP_KEYBOARD);
    }
    if (!text_live_) {
        text_live_ = select(text_, EI_DEVICE_CAP_TEXT);
    }
}

void DesktopInput::dispatch_events() {
    ei_dispatch(connection_);
    while (auto* event = ei_get_event(connection_)) {
        device_event(event);
        ei_event_unref(event);
        if (status_ == Status::Lost) {
            end(status_);
            return;
        }
    }
}
bool DesktopInput::pump() {
    if (portal_) {
        portal_events(true);
    }
    if (!connection_) {
        return false;
    }
    dispatch_events();
    if (!connection_) {
        return false;
    }
    // A replacement can arrive before its predecessor leaves. Process the
    // entire batch before binding, without guessing between eligible seats.
    if (!seat_ && seats_.size() == 1) {
        seat_ = seats_.front().get();
        ei_seat_bind_capabilities(seat_, EI_DEVICE_CAP_KEYBOARD, EI_DEVICE_CAP_TEXT, nullptr);
    }
    if (seat_ && (!keys_live_ || !text_live_)) {
        select_devices();
    }
    auto next = read_focus_();
    if (portal_ && (!terminal_->attached() || (!terminal_->reported() && Clock::now() >= deadline_))) {
        end(Status::NoFocus);
        return false;
    }
    if (focus_.serial && (next.serial != focus_.serial || next.active != focus_.active ||
                          next.app != focus_.app || next.gamescope_pid != focus_.gamescope_pid)) {
        gamescope_.reset();
        release_all();
        reset_ = true;
    }
    focus_ = std::move(next);
    if (gamescope_) {
        gamescope_->ready();
    }
    if (terminal_ || !focus_.app.empty()) {
        if (focus_.active) {
            target_ = (mode_source_ ? *mode_source_ : modes_)
                          .target(focus_.app, focus_.native_text.value_or(false));
        }
        // An in-progress request owns its route until completed or cancelled.
        if (!entry_) {
            unicode_entry_ = target_.compatibility;
        }
    }
    if (keys_live_ && text_live_ && (!portal_ || terminal_->reported())) {
        status_ = Status::Ready;
    } else if (Clock::now() >= deadline_) {
        end(Status::Unsupported);
    }
    return ready();
}

FocusedApp DesktopInput::focused_app() const {
    // The modes editor keeps the last target even when focus goes away.
    // Only a currently focused app can own a local shortcut assignment.
    FocusedApp result{focused_window(), {}, {}};
    if (!ready() || !focus_.active || target_.app.empty()) {
        return result;
    }
    const auto& id = target_.app;
    if (g_ascii_strcasecmp(id.c_str(), "steam") == 0 ||
        g_ascii_strcasecmp(id.c_str(), "steamwebhelper") == 0 ||
        g_ascii_strcasecmp(id.c_str(), "com.valvesoftware.Steam") == 0) {
        result.steam = true;
        return result;
    }
    if (AppIdentity app{AppIdentity::Kind::Desktop, id}; app_identity_valid(app)) {
        result.app = std::move(app);
    }
    return result;
}

bool DesktopInput::can_release_before_shortcut(int code) const {
    const auto held = held_.find(code);
    return held != held_.end() && held->second.independent_release;
}

bool DesktopInput::modifies_following_keys(std::span<const int> skipped, int code) const {
    if (!state_ || !keymap_) {
        return true;
    }
    const auto reported = xkb_state_serialize_mods(state_.get(), XKB_STATE_MODS_DEPRESSED);
    const auto latched = xkb_state_serialize_mods(state_.get(), XKB_STATE_MODS_LATCHED);
    const auto locked = xkb_state_serialize_mods(state_.get(), XKB_STATE_MODS_LOCKED);
    const auto local = physical_state_ && !held_.empty()
                           ? xkb_state_serialize_mods(physical_state_.get(), XKB_STATE_MODS_DEPRESSED)
                           : 0;
    const auto changes_state = [&](xkb_mod_mask_t depressed) {
        // Reconstruct the level and group the skipped keys would select
        // without changing the live probe or emitting any physical keys.
        KeyState sequence(xkb_state_new(keymap_.get()), xkb_state_unref);
        KeyState trial(xkb_state_new(keymap_.get()), xkb_state_unref);
        if (!sequence || !trial) {
            return true;
        }
        xkb_state_update_mask(sequence.get(), depressed, latched, locked, 0, 0, group_);
        for (const int prior : skipped) {
            xkb_state_update_key(sequence.get(), static_cast<xkb_keycode_t>(prior + 8), XKB_KEY_DOWN);
        }
        // Start with those modifiers locked so the candidate can still
        // depress a shared bit, e.g. Menu and Super both contributing Mod4.
        xkb_state_update_mask(trial.get(), 0, 0,
                              xkb_state_serialize_mods(sequence.get(), XKB_STATE_MODS_EFFECTIVE), 0, 0,
                              xkb_state_serialize_layout(sequence.get(), XKB_STATE_LAYOUT_EFFECTIVE));
        const auto position = static_cast<xkb_keycode_t>(code + 8);
        const auto down = xkb_state_update_key(trial.get(), position, XKB_KEY_DOWN);
        const auto up = xkb_state_update_key(trial.get(), position, XKB_KEY_UP);
        return down || up;
    };
    // Feedback can cover some releases but not others. Check the reported
    // combination as well as the two ends of the pending release sequence.
    const auto base = local | (reported & ~released_mods_);
    const auto current = local | reported;
    const auto possible = base | released_mods_;
    return changes_state(base) || (current != base && changes_state(current)) ||
           (possible != current && changes_state(possible));
}

bool DesktopInput::wait_for_modifier_release(std::span<const int> codes) {
    if (codes.empty() || !released_mods_ || layout_sync_ || !state_) {
        return false;
    }
    // The selector may be later in a saved tap, or a separate physical
    // down after modifiers we have already sent. Keep those holds in
    // both trials even if the compositor hasn't reported them yet.
    const auto reported = xkb_state_serialize_mods(state_.get(), XKB_STATE_MODS_DEPRESSED);
    const auto latched = xkb_state_serialize_mods(state_.get(), XKB_STATE_MODS_LATCHED);
    const auto local = physical_state_ && !held_.empty()
                           ? xkb_state_serialize_mods(physical_state_.get(), XKB_STATE_MODS_DEPRESSED)
                           : 0;
    const auto modifiers = codes.first(codes.size() - 1);
    if (shortcut_stable(modifiers, codes.back(), local | reported | released_mods_, latched) ==
        shortcut_stable(modifiers, codes.back(), local | (reported & ~released_mods_), latched)) {
        return false;
    }
    // A cancelled tap can leave a ping in flight. Reuse it only when
    // this new sequence actually depends on the disputed modifiers.
    if (!release_sync_) {
        release_sync_ = send_ping();
        ei_dispatch(connection_);
    }
    return true;
}

bool DesktopInput::preserves_shortcut_layout(std::span<const int> held, int trigger) const {
    if (layout_sync_) {
        return false;
    }
    if (held.empty()) {
        return true;
    }
    if (!state_ || !keymap_) {
        return false;
    }
    // Physical holds already contributed to the PC report. Replay them
    // from neutral once, without counting the same modifiers twice.
    if (!shortcut_stable(held, trigger, 0, 0)) {
        return false;
    }
    if (!held_.empty()) {
        return true;
    }
    // A recorded tap hasn't sent anything yet. Account for the PC's
    // own modifiers on every edge, including a latched Shift by itself.
    const auto depressed = xkb_state_serialize_mods(state_.get(), XKB_STATE_MODS_DEPRESSED);
    const auto latched = xkb_state_serialize_mods(state_.get(), XKB_STATE_MODS_LATCHED);
    return (!depressed && !latched) || shortcut_stable(held, trigger, depressed, latched);
}

bool DesktopInput::shortcut_stable(std::span<const int> held, int trigger, xkb_mod_mask_t depressed,
                                   xkb_mod_mask_t latched) const {
    KeyState trial(xkb_state_new(keymap_.get()), xkb_state_unref);
    if (!trial) {
        return false;
    }
    const auto locks = xkb_state_serialize_mods(state_.get(), XKB_STATE_MODS_LOCKED);
    const auto group = xkb_state_serialize_layout(state_.get(), XKB_STATE_LAYOUT_EFFECTIVE);
    xkb_state_update_mask(trial.get(), depressed, latched, locks, 0, 0, group);
    const auto stable = [&](int code, xkb_key_direction edge) {
        xkb_state_update_key(trial.get(), static_cast<xkb_keycode_t>(code + 8), edge);
        return xkb_state_serialize_layout(trial.get(), XKB_STATE_LAYOUT_EFFECTIVE) == group &&
               xkb_state_serialize_mods(trial.get(), XKB_STATE_MODS_LOCKED) == locks &&
               !(xkb_state_serialize_mods(trial.get(), XKB_STATE_MODS_LATCHED) & ~latched);
    };
    for (const int code : held) {
        if (is_modifier(code) && !stable(code, XKB_KEY_DOWN)) {
            return false;
        }
    }
    if (!stable(trigger, XKB_KEY_DOWN) || !stable(trigger, XKB_KEY_UP)) {
        return false;
    }
    for (auto it = held.rbegin(); it != held.rend(); ++it) {
        if (is_modifier(*it) && !stable(*it, XKB_KEY_UP)) {
            return false;
        }
    }
    return true;
}

Delivery DesktopInput::deliver_key(int code, int value) {
    return deliver(code, value, {});
}
Delivery DesktopInput::deliver_mapped_key(int code, std::uint64_t revision) {
    return deliver(code, 1, revision);
}
Delivery DesktopInput::deliver(int code, int value, std::optional<std::uint64_t> revision) {
    if (code <= 0 || code > KEY_MAX) {
        return Delivery::Failure;
    }
    // Never gate releases on the new focus or on a pending reset.
    if (value == 0) {
        if (auto held = held_.extract(code); held && keys_live_) {
            physical_key(code, false, held.mapped());
            ei_dispatch(connection_);
        }
        return Delivery::Success;
    }
    if (!pump() || reset_ || !focus_.active || entry_ ||
        (revision && (layout_sync_ || *revision != layout_revision_))) {
        return Delivery::Failure;
    }
    if (gamescope_ && gamescope_->busy()) {
        return Delivery::Waiting;
    }
    // EIS supplies physical transitions. KWin and the receiving application
    // own repeat. A synthetic repeat must never become a second key-down.
    if (value == 2) {
        return held_.contains(code) ? Delivery::Success : Delivery::Failure;
    }
    if (value != 1) {
        return Delivery::Failure;
    }
    if (auto [it, inserted] = held_.try_emplace(code); inserted) {
        physical_key(code, true, it->second);
        ei_dispatch(connection_);
    }
    return Delivery::Success;
}

Delivery DesktopInput::unicode_modifiers() {
    if (!state_ || !keymap_) {
        return Delivery::Failure;
    }
    // A layout ping can precede the key-up reports. Order the text
    // request's own check after every release, including the releases
    // from a previous Ctrl+Shift+U. One bounded round trip covers both.
    const bool modified = xkb_state_serialize_mods(state_.get(), XKB_STATE_MODS_DEPRESSED) ||
                          xkb_state_serialize_mods(state_.get(), XKB_STATE_MODS_LATCHED);
    if (entry_->modifier_sync) {
        if (!entry_->synced || layout_sync_) {
            return Clock::now() < entry_->sync_deadline ? Delivery::Waiting : Delivery::Failure;
        }
        entry_->modifier_sync = 0;
        entry_->synced = false;
        // Never ignore a modifier still down after the round trip.
        return modified ? Delivery::Failure : Delivery::Success;
    }
    if (!modified && !layout_sync_) {
        return Delivery::Success;
    }
    entry_->modifier_sync = send_ping();
    entry_->sync_deadline = Clock::now() + std::chrono::milliseconds(250);
    ei_dispatch(connection_);
    return Delivery::Waiting;
}

bool DesktopInput::enter_unicode(char32_t scalar) {
    // Resolve the whole sequence before pressing anything. A Latin key in
    // some *other* group is not evidence that the focused app will see it.
    const auto code_for = [&](xkb_keysym_t sym) {
        const int code = shortcut_code(sym, 0);
        if (code <= 0 || code > KEY_MAX) {
            return 0;
        }
        const auto actual =
            xkb_state_key_get_one_sym(state_.get(), static_cast<xkb_keycode_t>(code + 8));
        return xkb_keysym_to_lower(actual) == sym ? code : 0;
    };
    const int u = code_for(XKB_KEY_u), space = code_for(XKB_KEY_space);
    char hex[6];
    const auto result = std::to_chars(hex, hex + sizeof(hex), static_cast<unsigned>(scalar), 16);
    if (!u || !space || result.ec != std::errc{}) {
        return false;
    }
    const auto chord = control_chord(state_.get(), u, XKB_KEY_u, EditKeys::CtrlShift);
    if (!chord) {
        return false;
    }
    const auto [ctrl, shift] = *chord;
    struct Digit {
        int code;
        bool shifted;
    };
    Digit digits[6];
    KeyState number_row(nullptr, xkb_state_unref);
    int count = 0;
    for (auto* c = hex; c != result.ptr; ++c) {
        const auto symbol = static_cast<xkb_keysym_t>(*c);
        if (const int code = code_for(symbol)) {
            digits[count++] = {code, false};
            continue;
        }
        // On AZERTY, the number row needs Shift. Search the current group
        // with its actual locks, without changing the compositor layout.
        int shifted = 0;
        if (*c >= '0' && *c <= '9') {
            if (!number_row) {
                number_row = shifted_state(state_.get(), {shift});
                if (!number_row) {
                    return false;
                }
            }
            for (int code = 1; code <= KEY_MAX; ++code) {
                if (xkb_state_key_get_one_sym(number_row.get(), code + 8) == symbol) {
                    shifted = code;
                    break;
                }
            }
        }
        if (!shifted) {
            return false;
        }
        digits[count++] = {shifted, true};
    }
    // One balanced sequence per scalar. No modifier or half-written code
    // is left for another frame, a focus change or a later cancellation.
    const auto tap = [&](int code) {
        key(code, true);
        key(code, false);
    };
    key(ctrl, true);
    key(shift, true);
    tap(u);
    key(shift, false);
    key(ctrl, false);
    for (int i = 0; i < count; ++i) {
        const auto digit = digits[i];
        if (digit.shifted) {
            key(shift, true);
        }
        tap(digit.code);
        if (digit.shifted) {
            key(shift, false);
        }
    }
    tap(space);
    ei_dispatch(connection_);
    return true;
}

void DesktopInput::send_utf8(const char* bytes, std::size_t length) {
    ei_device_text_utf8_with_length(text_, bytes, length);
    ei_device_frame(text_, ei_now(connection_));
    ei_dispatch(connection_);
}

void DesktopInput::set_character_gap(double seconds) {
    dictation_gap_ = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(seconds));
}

bool DesktopInput::gamescope_commit() {
    // The desktop sees a single Gamescope window. Match its PID, never
    // just the first numbered display. Discovery runs once on first use.
    if (!gamescope_) {
        const char* runtime = std::getenv("XDG_RUNTIME_DIR");
        if (runtime && *runtime) {
            std::error_code error;
            for (std::filesystem::directory_iterator it(runtime, error), end; !error && it != end;
                 it.increment(error)) {
                const auto name = it->path().filename().string();
                if (!name.starts_with("gamescope-") || name.size() == 10 ||
                    name.find_first_not_of("0123456789", 10) != std::string::npos) {
                    continue;
                }
                try {
                    gamescope_ = std::make_unique<GamescopeText>(it->path(), GamescopeText::Clock{},
                                                                 focus_.gamescope_pid);
                    break;
                } catch (const std::runtime_error&) {
                    // A display owned by a different game is never bound.
                }
            }
        }
    }
    if (!gamescope_ || gamescope_->failed()) {
        delivered_ = delivered_characters();
        gamescope_.reset();
        entry_.reset();
        return false;
    }
    if (!gamescope_->ready() || (!gamescope_->pending() && gamescope_->busy())) {
        return false;
    }
    auto& entry = *entry_;
    if (Clock::now() < next_character_) {
        return false;
    }
    // Gamescope can represent at most 32 scalars per temporary keymap.
    const char* start = entry.text.data() + entry.offset;
    const char* end = start;
    const int limit = entry.gap > Clock::duration::zero() ? 1 : 32;
    int count = 0;
    while (count < limit && *end) {
        end = g_utf8_next_char(end);
        ++count;
    }
    if (!gamescope_->commit(std::string(start, end))) {
        if (!gamescope_->pending()) {
            entry_.reset();
        } else if (!entry.game_ack) {
            entry.game_ack = gamescope_->pending_ack();
            entry.game_count = static_cast<std::size_t>(count);
        }
        return false;
    }
    entry.game_ack.reset();
    delivered_ += static_cast<std::size_t>(count);
    entry.offset += static_cast<std::size_t>(end - start);
    next_character_ = Clock::now() + entry.gap;
    if (entry.offset < entry.text.size()) {
        return false;
    }
    entry_.reset();
    return true;
}

bool DesktopInput::paste_commit() {
    const auto now = std::chrono::duration<double>(Clock::now().time_since_epoch()).count();
    auto& paste = *entry_->paste;
    const auto fail = [this] {
        entry_.reset();
        return false;
    };
    if (paste.watch.after) {
        // Never replay a possibly delivered paste or let the next offer
        // replace this one while the application is still reading it.
        switch (paste.watch.check(clipboard_.get(), paste.write, now, paste.deadline)) {
        case Clipboard::PasteResult::Waiting:
            return false;
        case Clipboard::PasteResult::Complete:
            delivered_ = static_cast<std::size_t>(g_utf8_strlen(entry_->text.c_str(), -1));
            entry_.reset();
            return true;
        default:
            return fail();
        }
    }
    // commit() has just pumped the focus and checked the queue guard.
    // A settings change while acquiring ownership also cancels the trigger.
    if (target_.mode != UnicodeMode::ClipboardPaste || !pastes_clipboard(edit_keys())) {
        return fail();
    }
    const auto modifiers = unicode_modifiers();
    if (modifiers == Delivery::Waiting) {
        return false;
    }
    if (modifiers != Delivery::Success) {
        return fail();
    }
    if (paste.write.number) {
        const auto owned = clipboard_->desktop_result(paste.write.number);
        if (!owned && now < paste.deadline) {
            return false;
        }
        if (!owned.value_or(false) || now >= paste.deadline) {
            return fail();
        }
    }
    // Validate before replacing the clipboard and again when ownership
    // arrives. The keymap or the terminal's shortcut may have changed.
    const auto paste_keys = edit_chord(EditAction::Paste, edit_keys());
    const int trigger = shortcut_code(paste_keys.symbol, key_code(paste_keys.key));
    // Paste is a physical shortcut. A Cyrillic or Greek layout can have
    // another letter at the Latin V position. Rehearse that letter while
    // still rejecting remapped controls, locks and group switches. Hex
    // entry separately requires a literal U.
    const auto symbol = xkb_keysym_to_lower(xkb_state_key_get_one_sym(state_.get(), trigger + 8));
    if (symbol != paste_keys.symbol) {
        const auto character = xkb_keysym_to_utf32(symbol);
        if (!g_unichar_isalpha(character) || g_unichar_get_script(character) == G_UNICODE_SCRIPT_LATIN) {
            return fail();
        }
    }
    // Shift can expose the Latin V itself on Hebrew and Georgian layouts.
    // Only paste allows both symbols. Hex entry still requires a literal U.
    const auto chord = control_chord(state_.get(), trigger, paste_keys.symbol, edit_keys(), symbol);
    if (!chord) {
        return fail();
    }
    if (!paste.write.number) {
        // An isolated EIS receiver must supply its own test clipboard.
        if (!clipboard_ && portal_) {
            clipboard_ = make_host_clipboard();
        }
        if (!clipboard_ || !(paste.write.number = clipboard_->write(entry_->text))) {
            return fail();
        }
        paste.deadline = now + 1.;
        return false;
    }
    paste.watch.after = clipboard_->paste_boundary(paste.write);
    if (!paste.watch.after) {
        return fail();
    }
    // Send and release the entire shortcut in a single dispatch.
    const auto [ctrl, extra] = *chord;
    key(ctrl, true);
    if (extra) {
        key(extra, true);
    }
    key(trigger, true);
    key(trigger, false);
    if (extra) {
        key(extra, false);
    }
    key(ctrl, false);
    ei_dispatch(connection_);
    paste.deadline = now + 2.;
    return false;
}

bool DesktopInput::commit(const std::string& text, bool dictation) {
    if (entry_ && entry_->stopped) {
        cancel_text();
        return true; // Collect a retired request without sending its suffix.
    }
    if (!entry_) {
        delivered_ = 0;
    }
    if (text.empty() || text.size() > 254 ||
        !g_utf8_validate(text.data(), static_cast<gssize>(text.size()), nullptr) || !pump() || reset_ ||
        !focus_.active || !held_.empty() || (text_guard_ && !text_guard_())) {
        cancel_text();
        return false;
    }
    // Hold the first automatic Unicode commit through a pending KWin
    // snapshot. No input has been sent yet. A mode change must never turn
    // this request into a clipboard write.
    if (entry_ && entry_->discovery_deadline) {
        if (entry_->text != text || entry_->focus != focus_.serial || private_text_ ||
            target_.mode != UnicodeMode::Automatic) {
            cancel_text();
            return false;
        }
        if (!focus_.native_text.has_value() && target_.compatibility &&
            Clock::now() < *entry_->discovery_deadline) {
            return false;
        }
        entry_->discovery_deadline.reset();
        entry_->compatibility = unicode_entry_ = target_.compatibility;
        if (!unicode_entry_ && entry_->gap == Clock::duration::zero()) {
            send_utf8(text.data(), text.size());
            entry_.reset();
            return true;
        }
    }
    // Once delivery starts, keep its route for the whole commit. libei
    // cannot tell us whether an application inserted the first try.
    const auto& policy = mode_source_ ? *mode_source_ : modes_;
    const auto ascii = [](unsigned char c) { return c < 128; };
    const bool automatic_game = target_.mode == UnicodeMode::Automatic &&
                                g_ascii_strcasecmp(focus_.app.c_str(), "gamescope") == 0;
    if (!entry_) {
        const auto gap = dictation ? dictation_gap_ : Clock::duration::zero();
        const bool non_ascii = !std::all_of(text.begin(), text.end(), ascii);
        const auto start = [&] {
            entry_ =
                Entry{text, focus_.serial, target_.mode, policy.ctrl_shift_u(), unicode_entry_, gap};
        };
        if (!private_text_ && target_.mode == UnicodeMode::ClipboardPaste && non_ascii) {
            start();
            entry_->paste.emplace();
        } else if (automatic_game && non_ascii) {
            if (!focus_.gamescope_pid) {
                return false;
            }
            start();
            entry_->gamescope = true;
        } else if (!private_text_ && non_ascii && target_.mode == UnicodeMode::Automatic &&
                   unicode_entry_ && !focus_.native_text.has_value()) {
            start();
            entry_->discovery_deadline = Clock::now() + native_wait;
            return false;
        } else if (private_text_ ||
                   (gap == Clock::duration::zero() && (!unicode_entry_ || !non_ascii))) {
            send_utf8(text.data(), text.size());
            return true;
        } else {
            start();
        }
    }
    if (entry_->text != text || entry_->focus != focus_.serial ||
        (private_text_ && !entry_->gamescope) || entry_->compatibility != unicode_entry_) {
        cancel_text();
        return false;
    }
    if (entry_->paste) {
        return paste_commit();
    }
    if (entry_->gamescope) {
        if (!automatic_game && !entry_->offset && !entry_->game_ack) {
            cancel_text();
            return false;
        }
        return gamescope_commit();
    }
    // Recheck the whole unsent request before even its ASCII prefix can
    // start. A paced phrase may have waited since the previous commit.
    // Plain ASCII needs no shortcut. Once started, keep the chosen route.
    const bool changed = entry_->initial_mode != target_.mode;
    const bool fallback_changed =
        target_.mode == UnicodeMode::Automatic && entry_->initial_fallback != policy.ctrl_shift_u();
    if (!entry_->offset && (changed || fallback_changed) &&
        !std::all_of(text.begin(), text.end(), ascii)) {
        // Only a fresh request may acquire a clipboard or bind Gamescope.
        if (automatic_game || target_.mode == UnicodeMode::ClipboardPaste) {
            cancel_text();
            return false;
        }
        if (target_.mode == UnicodeMode::Automatic && target_.compatibility &&
            !focus_.native_text.has_value()) {
            // Either an override change or enabling the global fallback
            // can select a provisional shortcut during a KWin refresh.
            // Keep the saved route until the capability is known.
            const auto now = Clock::now();
            if (!entry_->recheck_deadline) {
                entry_->recheck_deadline = now + native_wait;
            }
            if (now < *entry_->recheck_deadline) {
                return false;
            }
            cancel_text();
            return false;
        }
        // Do not turn unsent direct text into a shortcut (or vice versa).
        // The queue retains it for the user to retry with the new method.
        if (entry_->compatibility != target_.compatibility) {
            cancel_text();
            return false;
        }
    }
    // Only progress on the output queue's poll. Recheck focus before the
    // next scalar and keep an exact prefix for cancellation and retry.
    auto& offset = entry_->offset;
    const char* first = text.data() + offset;
    const bool paced = entry_->gap > Clock::duration::zero();
    if (paced && Clock::now() < next_character_) {
        return false;
    }
    if (paced && (!entry_->compatibility || ascii(*first))) {
        const auto next = g_utf8_next_char(first);
        send_utf8(first, static_cast<std::size_t>(next - first));
        offset = static_cast<std::size_t>(next - text.data());
        ++delivered_;
    } else if (ascii(*first)) {
        const auto start = offset;
        while (offset < text.size() && ascii(text[offset])) {
            ++offset;
        }
        send_utf8(first, offset - start);
        delivered_ += offset - start;
    } else {
        const auto modifiers = unicode_modifiers();
        if (modifiers == Delivery::Waiting) {
            return false;
        }
        if (modifiers == Delivery::Failure || !enter_unicode(g_utf8_get_char(first))) {
            entry_.reset();
            return false;
        }
        offset = static_cast<std::size_t>(g_utf8_next_char(first) - text.data());
        ++delivered_;
    }
    if (paced) {
        // Keep the minimum gap across chunk boundaries without sleeping
        // or delaying the individual key releases in a Unicode sequence.
        next_character_ = Clock::now() + entry_->gap;
    }
    if (offset < text.size()) {
        return false;
    }
    entry_.reset();
    return true;
}
int DesktopInput::shortcut_code(xkb_keysym_t symbol, int fallback) {
    return ei_shortcut_code(keymap_.get(), group_, symbol, fallback);
}
bool DesktopInput::matches_plain_key(int code, xkb_keysym_t symbol, const std::set<int>& shift) const {
    // Linux evdev -> XKB; shortcuts use the same target keymap in reverse.
    if (!state_) {
        return false;
    }
    const auto probe =
        shift.empty() ? KeyState(nullptr, xkb_state_unref) : shifted_state(state_.get(), shift);
    auto* state = shift.empty() ? state_.get() : probe.get();
    return code > 0 && code <= KEY_MAX && state &&
           xkb_state_key_get_one_sym(state, static_cast<xkb_keycode_t>(code + 8)) == symbol;
}
} // namespace framekeyboard::pc

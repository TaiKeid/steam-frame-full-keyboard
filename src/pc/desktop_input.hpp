#pragma once

#include "framekeyboard/clipboard.hpp"
#include "framekeyboard/desktop_terminal.hpp"
#include "framekeyboard/ei_input.hpp"
#include "input_status.hpp"
#include "keyboard_portal.hpp"
#include "kwin_text_input.hpp"
#include "unicode_mode.hpp"
#include <array>
#include <chrono>
#include <limits>
#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace framekeyboard::pc {
// One keyboard-only RemoteDesktop grant per explicit PC typing launch.
// Key events and UTF-8 share one EIS connection and one seat, but KWin
// advertises them on separate devices.
class DesktopInput final : public KeySink {
  public:
    using Status = InputStatus;
    struct Focus {
        std::uint64_t serial{};
        bool active{};
        EditKeys edit{EditKeys::Standard};
        std::string app{};
        std::uint32_t gamescope_pid{};
        std::optional<bool> native_text{false}; // Empty only while detection is pending.
    };
    using FocusReader = std::function<Focus()>;
    explicit DesktopInput(std::filesystem::path directory = {});
    // The companion has its own portal lifetime and delivery queue. Its
    // per-application choices follow the same PC settings window.
    DesktopInput(const UnicodeModes& modes, std::filesystem::path config)
        : config_(std::move(config)), mode_source_(&modes) {}
    const UnicodeModes& modes() const { return modes_; }
    // For isolated tests: adopt an already connected EIS fd, without opening
    // a portal, attaching to KWin, or accessing any desktop input device.
    DesktopInput(int fd, FocusReader reader, std::unique_ptr<Clipboard> clipboard = {});
    ~DesktopInput() override;
    // The PC can authorize a session before a stream starts. Standby
    // never acquires focus or emulates an input device.
    void request_access();
    void standby();
    bool remembered() const { return KeyboardPortal::remembered(config_); }
    bool authorized() const { return granted_; }
    void disconnect();
    const ModeTarget& target() const { return target_; }
    bool ctrl_shift_u() const { return modes_.ctrl_shift_u(); }
    bool set_ctrl_shift_u(bool enabled) { return modes_.set_ctrl_shift_u(enabled); }
    const ModeOverrides& overrides() const { return modes_.overrides(); }
    bool set_mode(const std::string& app, UnicodeMode mode) { return modes_.set(app, mode); }
    Status status() const { return status_; }
    bool pump() override;
    bool take_input_reset() override { return std::exchange(reset_, false); }
    bool can_resume() const override { return true; }
    bool text_available() override { return ready(); }
    bool commit_text(const std::string& text) override { return commit(text, false); }
    bool commit_dictation_text(const std::string& text) override { return commit(text, true); }
    void set_character_gap(double seconds) override;
    // Direct route selection for isolated receivers without desktop focus metadata.
    void set_unicode_entry(bool enabled) { unicode_entry_ = enabled; }
    void set_private_text(bool value) override { private_text_ = value; }
    void set_text_guard(std::function<bool()> guard) override { text_guard_ = std::move(guard); }
    bool text_pending() const override { return entry_.has_value(); }
    void cancel_text() override {
        delivered_ = delivered_characters();
        if (gamescope_) {
            gamescope_->cancel();
        }
        entry_.reset();
    }
    void finish_delivery() override {
        if (entry_) {
            entry_->stopped = true;
        }
    }
    bool character_in_flight() const override {
        return entry_ && ((entry_->game_ack && !*entry_->game_ack) ||
                          (entry_->paste && entry_->paste->watch.after.has_value()));
    }
    std::shared_ptr<const bool> pending_text_ack() override {
        return entry_ && entry_->game_ack && !*entry_->game_ack ? entry_->game_ack : nullptr;
    }
    bool text_failed_unsent() const override {
        return entry_ && !entry_->game_ack && !character_in_flight();
    }
    bool per_character_delivery() const override {
        return entry_ && !entry_->paste && (!entry_->gamescope || entry_->gap.count() > 0);
    }
    bool output_blocked() const override { return gamescope_ && gamescope_->busy(); }
    std::size_t delivered_characters() const override {
        return delivered_ + (entry_ && entry_->game_ack && *entry_->game_ack ? entry_->game_count : 0);
    }
    void send(int code, int value) override { deliver_key(code, value); }
    Delivery deliver_key(int code, int value) override;
    Delivery deliver_mapped_key(int code, std::uint64_t revision) override;
    bool preserves_shortcut_layout(std::span<const int> held, int trigger) const override;
    bool wait_for_modifier_release(std::span<const int> codes) override;
    bool modifier_release_pending() const override { return release_sync_.has_value(); }
    bool can_release_before_shortcut(int code) const override;
    bool modifies_following_keys(std::span<const int> skipped, int code) const override;
    bool compositor_repeats() const override { return true; }
    std::uint64_t shortcut_layout_revision() const override { return layout_revision_; }
    int shortcut_code(xkb_keysym_t symbol, int fallback) override;
    bool matches_plain_key(int code, xkb_keysym_t symbol,
                           const std::set<int>& shift = {}) const override;
    std::uint32_t focused_window() const override { return focus_.active ? 1 : 0; }
    std::uint64_t focus_serial() const override { return focus_.serial; }
    FocusedApp focused_app() const override;
    EditKeys edit_keys() const override { return focus_.edit; }
    bool edit_keys_known() const override { return focus_.active; }

  private:
    bool ready() const { return status_ == Status::Ready; }
    void connect(int fd);
    void portal_events(bool want_input);
    void dispatch_events();
    void device_event(ei_event* event);
    void select_devices();
    void release_all();
    std::uint64_t send_ping();
    void note_release(xkb_mod_mask_t modifiers);
    void confirm_releases(std::uint64_t reply);
    void key(int code, bool pressed);
    // Keep each key's predicted modifier and layout effects until its real release.
    struct PhysicalPress {
        xkb_mod_mask_t modifiers{};
        bool probe_released{};
        // Only a known ordinary press may come up ahead of a queued shortcut.
        bool independent_release{};
        // The probe saw a modifier, but a PC key could have turned it into a selector.
        bool possible_selector{};
        // A temporary layout can end on key-up, even after the down was confirmed.
        bool layout_release{};
    };
    void physical_key(int code, bool pressed, PhysicalPress& press);
    bool probe_layout_key(xkb_keycode_t position, xkb_mod_mask_t depressed, PhysicalPress& press) const;
    bool shortcut_stable(std::span<const int> held, int trigger, xkb_mod_mask_t depressed,
                         xkb_mod_mask_t latched) const;
    xkb_mod_mask_t held_selector_modifiers(int released_code) const;
    void reconcile_physical_state(xkb_mod_mask_t depressed_mods, bool first);
    Delivery unicode_modifiers();
    bool enter_unicode(char32_t scalar);
    bool commit(const std::string& text, bool dictation);
    Delivery deliver(int code, int value, std::optional<std::uint64_t> revision);
    bool gamescope_commit();
    bool paste_commit();
    std::unique_ptr<Clipboard> clipboard_;
    std::unique_ptr<GamescopeText> gamescope_;
    std::chrono::steady_clock::duration dictation_gap_{};
    std::chrono::steady_clock::time_point next_character_{};
    void send_utf8(const char* bytes, std::size_t length);
    void end(Status reason);
    std::filesystem::path config_;
    std::unique_ptr<KeyboardPortal> portal_;
    bool granted_{};
    std::unique_ptr<DesktopTerminal> terminal_;
    std::optional<KWinTextInput> text_input_;
    UnicodeModes modes_;
    const UnicodeModes* mode_source_{};
    ModeTarget target_;
    FocusReader read_focus_;
    Focus focus_;
    Status status_{Status::WaitingForVR};
    std::chrono::steady_clock::time_point deadline_{};
    ei* connection_{};
    using Seat = std::unique_ptr<ei_seat, decltype(&ei_seat_unref)>;
    std::vector<Seat> seats_;
    ei_seat* seat_{}; // borrowed from seats_ until this seat is removed
    struct Device {
        std::unique_ptr<ei_device, decltype(&ei_device_unref)> handle;
        bool resumed{}, emulating{};
        xkb_mod_mask_t depressed{}, latched{}, locked{};
        xkb_layout_index_t group{};
        explicit Device(ei_device* d) : handle(ei_device_ref(d), ei_device_unref) {}
    };
    std::map<ei_device*, Device> devices_;
    ei_device* keyboard_{}; // both borrowed from devices_, possibly the same device
    ei_device* text_{};
    bool keys_live_{}, text_live_{}, reset_{};
    struct Paste {
        Clipboard::Write write{0, Clipboard::Target::Desktop};
        Clipboard::PasteWatch watch;
        double deadline{};
    };
    struct Entry {
        std::string text;
        std::uint64_t focus;
        UnicodeMode initial_mode;
        bool initial_fallback, compatibility;
        std::chrono::steady_clock::duration gap;
        std::size_t offset{};
        bool stopped{};
        std::uint64_t modifier_sync{};
        std::chrono::steady_clock::time_point sync_deadline{};
        bool synced{};
        bool gamescope{};
        // A receipt outlives the Wayland connection if focus changes before
        // the queue collects the result. Count only this submitted batch.
        std::shared_ptr<const bool> game_ack{};
        std::size_t game_count{};
        // Initial detection can choose the route. A later settings
        // recheck may only confirm the original route or cancel for retry.
        std::optional<std::chrono::steady_clock::time_point> discovery_deadline{};
        std::optional<std::chrono::steady_clock::time_point> recheck_deadline{};
        std::optional<Paste> paste{};
    };
    std::optional<Entry> entry_;
    std::size_t delivered_{};
    std::function<bool()> text_guard_;
    bool unicode_entry_{default_ctrl_shift_u}, private_text_{};
    std::uint32_t sequence_{};
    std::map<int, PhysicalPress> held_;
    EiXkbContext context_{nullptr, xkb_context_unref};
    EiXkbMap keymap_{nullptr, xkb_keymap_unref};
    std::unique_ptr<xkb_state, decltype(&xkb_state_unref)> state_{nullptr, xkb_state_unref};
    // Physical transitions can change the layout before the corresponding
    // EIS report arrives. Never modify the compositor's reported state.
    std::unique_ptr<xkb_state, decltype(&xkb_state_unref)> physical_state_{nullptr, xkb_state_unref};
    // Only an ordered layout reply can confirm a local modifier. A
    // later PC report may then disprove it even if its key is still held.
    xkb_mod_mask_t confirmed_mods_{};
    struct LayoutSync {
        std::uint64_t id;
        xkb_mod_mask_t disputed;
        // Only a check for a shared modifier can end before its reply.
        bool release_only;
    };
    std::optional<LayoutSync> layout_sync_;
    // Any ping ordered after a local up covers it. Each modifier may
    // have been released again while an earlier ping was in flight.
    std::optional<std::uint64_t> last_ping_;
    std::array<std::optional<std::uint64_t>, std::numeric_limits<xkb_mod_mask_t>::digits>
        released_after_{};
    xkb_mod_mask_t released_mods_{};
    std::optional<std::uint64_t> release_sync_;
    xkb_layout_index_t group_{};
    std::uint64_t layout_revision_{};
};
} // namespace framekeyboard::pc

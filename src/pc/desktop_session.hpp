#pragma once
#include <cstdint>

namespace framekeyboard::pc {
// SteamVR Desktop and the Steam library both belong to the streaming PC.
// Only Desktop has a restorable desktop keyboard request. A native keyboard
// can outlive the active-tab flag briefly while Steam moves focus to Search.
enum class DashboardPage { Unknown, Gamescope, Desktop, Steam };
constexpr DashboardPage dashboard_page(bool desktop_known, bool desktop_selected, bool steam_selected,
                                       bool stock_visible) {
    if (steam_selected) {
        return DashboardPage::Steam;
    }
    if (desktop_selected) {
        return DashboardPage::Desktop;
    }
    if (stock_visible) {
        return DashboardPage::Steam;
    }
    return desktop_known ? DashboardPage::Gamescope : DashboardPage::Unknown;
}
constexpr bool pc_page(DashboardPage page) {
    return page == DashboardPage::Desktop || page == DashboardPage::Steam;
}
constexpr bool dismiss_transfer(DashboardPage page, bool focus_mode, bool stock_visible) {
    // Focus mode can keep a purely visual panel over the library. Steam
    // Search and other native keyboards always take priority.
    return stock_visible || (page == DashboardPage::Steam && !focus_mode);
}

// No OS input or OpenVR calls here. The independent guard owns the runtime and
// keeps the exact Desktop handle until dismissal, hand-back or a target change.
class DesktopSession {
  public:
    using Handle = std::uint64_t;
    enum class Action { None, HideStock, RestoreStock };
    struct Snapshot {
        Handle desktop{};
        bool selected{}, gamepad{}, legacy{}, panel{};
        bool dashboard{true};
        bool stock_visible() const { return gamepad || legacy; }
    };
    struct Report {
        std::uint64_t request{};
        bool open{}, active{};
        bool operator==(const Report&) const = default;
    };

    void keyboard(bool opened, Handle owner, Handle desktop, double age, double now);
    void frame(double sent, bool ready, std::uint64_t ack, std::uint64_t fallback, bool keep = false,
               bool stay = false);
    void dashboard_closed();
    void dismiss(std::uint64_t request);
    void cancel();
    void stop();
    Action step(const Snapshot& state, double now);
    Report report() const;
    bool busy() const { return phase_ != Phase::Idle; }
    bool returning() const { return phase_ == Phase::Reopened || phase_ == Phase::Restoring; }
    bool fresh(double now) const { return ready_ && now >= sent_ && now - sent_ < .65; }

  private:
    enum class Phase { Idle, Pending, Closing, Presenting, Active, Returning, Restoring, Reopened };
    Phase phase_{Phase::Idle};
    Handle handle_{};
    std::uint64_t id_{}, ack_{};
    double sent_{}, deadline_{};
    bool ready_{}, stopping_{}, closed_{}, give_back_{}, toggle_{};
    bool keep_{}, stay_{}, parked_{};
};
} // namespace framekeyboard::pc

#pragma once
#include <cstdint>
#include <optional>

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
// SteamVR may announce a reopened dashboard before selecting its tab.
// A short gap must not hand the keyboard to Steam Frame and back, which
// would replace the position carried by the moving dashboard.
class DashboardHandoff {
  public:
    struct Decision {
        std::optional<bool> pc;
        std::optional<bool> departing_open;
    };
    Decision observe(DashboardPage page, bool open, double now) {
        if (page != DashboardPage::Gamescope) {
            missing_since_.reset();
            if (page == DashboardPage::Unknown) {
                return {}; // Closed or no reliable overlay information.
            }
            pc_ = true;
            return {true, {}};
        }
        if (!pc_) {
            return {false, {}};
        }
        if (!missing_since_) {
            missing_since_ = now;
            open_ = open; // The Desktop guard can retire the request while we wait.
        }
        if (now - *missing_since_ < .15) {
            return {};
        }
        pc_ = false;
        missing_since_.reset();
        return {false, open_};
    }
    bool pending() const { return missing_since_.has_value(); }

  private:
    std::optional<double> missing_since_;
    bool pc_{}, open_{};
};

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

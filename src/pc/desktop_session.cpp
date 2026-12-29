#include "desktop_session.hpp"

namespace framekeyboard::pc {
void DesktopSession::cancel() {
    phase_ = Phase::Idle;
    handle_ = 0;
    closed_ = give_back_ = toggle_ = parked_ = false;
}
void DesktopSession::keyboard(bool opened, Handle owner, Handle desktop, double age, double now) {
    if (!opened) {
        if (phase_ == Phase::Closing && owner == handle_ && !closed_) {
            closed_ = true;
        } else {
            cancel();
        }
        return;
    }
    // The recovery request itself also emits a global open. Don't steal it back.
    if (phase_ == Phase::Restoring && owner == handle_ && owner == desktop) {
        phase_ = Phase::Reopened;
        return;
    }
    const bool toggle = phase_ == Phase::Active && owner == handle_;
    const bool accept = phase_ == Phase::Idle || toggle;
    cancel();
    if (!accept || stopping_ || !owner || owner != desktop || !fresh(now) || !(age >= 0 && age < .15)) {
        return;
    }
    ++id_;
    handle_ = owner;
    phase_ = Phase::Pending;
    toggle_ = toggle;
    deadline_ = now + .15 - age;
}
void DesktopSession::frame(double sent, bool ready, std::uint64_t ack, std::uint64_t fallback, bool keep,
                           bool stay) {
    if (sent <= sent_) {
        return;
    }
    sent_ = sent;
    ready_ = ready;
    keep_ = keep;
    stay_ = stay;
    ack_ = ack;
    if (fallback && fallback == id_) {
        give_back_ = true;
    }
}
void DesktopSession::dashboard_closed() {
    if (phase_ != Phase::Active || !(keep_ || stay_)) {
        cancel();
    }
}
void DesktopSession::stop() {
    stopping_ = give_back_ = true;
}
void DesktopSession::dismiss(std::uint64_t request) {
    if (report().open && request == id_) {
        cancel();
    }
}
DesktopSession::Report DesktopSession::report() const {
    return {id_, phase_ == Phase::Presenting || phase_ == Phase::Active, phase_ == Phase::Active};
}
DesktopSession::Action DesktopSession::step(const Snapshot& state, double now) {
    if (!busy()) {
        return Action::None;
    }
    // SteamVR can serve the same Desktop button through either keyboard.
    // Both visible at once is ambiguous. Leave the request with Steam.
    if (handle_ != state.desktop || (state.gamepad && state.legacy)) {
        cancel();
        return Action::None;
    }
    const bool stock = state.stock_visible();
    // A stopped or stalled renderer cannot renew ownership. Stale queued
    // heartbeats carry their original send time, never the time we read them.
    give_back_ |= !fresh(now);
    if (!state.selected) {
        // Only an acknowledged panel can outlive Desktop. Never hide or
        // restore a keyboard on another page or while playing a scene.
        if (phase_ != Phase::Active || stock || give_back_ || !(keep_ || (!state.dashboard && stay_))) {
            cancel();
        } else if (!state.dashboard && !stay_) {
            // Focus mode alone remembers the panel but hides it with the dashboard.
            parked_ = true;
        }
        return Action::None;
    }
    if (parked_) {
        // The renderer can still be asleep when the dashboard reopens.
        parked_ = false;
        phase_ = Phase::Presenting;
        deadline_ = now + .85;
    }
    switch (phase_) {
    case Phase::Pending:
        if (give_back_ || now >= deadline_) {
            cancel();
        } else if (stock) {
            phase_ = Phase::Closing;
            deadline_ = now + .5;
            return Action::HideStock;
        }
        break;
    case Phase::Closing:
        if (closed_ && !stock) {
            if (toggle_) {
                cancel();
            } else {
                phase_ = give_back_ ? Phase::Returning : Phase::Presenting;
                deadline_ = now + .85;
            }
        } else if (now >= deadline_) {
            // Stock still visible, or no confirmation that we closed this request.
            cancel();
        }
        break;
    case Phase::Presenting:
    case Phase::Active:
        if (stock) {
            cancel();
        } else if (give_back_ || (phase_ == Phase::Presenting && now >= deadline_) ||
                   (phase_ == Phase::Active && !state.panel)) {
            phase_ = Phase::Returning;
        } else if (ack_ == id_ && state.panel) {
            phase_ = Phase::Active;
        }
        break;
    case Phase::Returning:
        if (stock) {
            cancel();
        } else {
            phase_ = Phase::Restoring;
            deadline_ = now + 1;
            return Action::RestoreStock;
        }
        break;
    case Phase::Restoring:
        if (now >= deadline_) {
            if (stock) {
                phase_ = Phase::Reopened;
            } else {
                cancel();
            }
        }
        break;
    case Phase::Reopened:
        // Keep this client alive while its restored keyboard is in use.
        // A missed close notification must not leave a detached guard behind.
        if (!stock && now >= deadline_) {
            cancel();
        }
        break;
    case Phase::Idle:
        break;
    }
    return Action::None;
}
} // namespace framekeyboard::pc

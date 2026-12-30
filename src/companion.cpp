#include "framekeyboard/companion.hpp"
#include "framekeyboard/app.hpp"
#include <charconv>
#include <glib.h>

namespace framekeyboard {
namespace {
using Id = std::uint64_t;
std::string_view word(std::string_view& value) {
    const auto split = value.find(' ');
    const auto result = value.substr(0, split);
    value = split == value.npos ? std::string_view{} : value.substr(split + 1);
    return result;
}
bool number(std::string_view& value, Id& output) {
    const auto token = word(value);
    if (token.empty()) {
        return false;
    }
    const auto end = token.data() + token.size();
    const auto result = std::from_chars(token.data(), end, output);
    return result.ec == std::errc{} && result.ptr == end;
}
// Keep the wire reference the same size as a Run ID so mixed versions
// omit unmatched buttons without interrupting typing. Only public metadata
// goes into the comparison. The fixed-length ID belongs to one device.
std::string run_reference(const std::string& id, const std::string& label) {
    const auto value = id + label;
    auto* checksum = g_compute_checksum_for_string(G_CHECKSUM_SHA256, value.c_str(), -1);
    std::string reference(checksum, 32);
    g_free(checksum);
    return reference;
}
std::string prefix(const char* operation, Id target) {
    return operation + std::to_string(target) + " ";
}
} // namespace
void CompanionLink::begin(std::string session, double now) {
    lost();
    session_ = std::move(session);
    expires_ = now + 2;
}
void CompanionLink::lost() {
    session_.clear();
    queue_.clear();
}
void CompanionLink::close() {
    if (connected()) {
        auto previous = std::exchange(session_, {});
        queue_.clear();
        send_("play-send " + previous + " stop");
    }
}
void CompanionLink::tick(double now) {
    if (connected() && now >= expires_) {
        close();
    }
}
void CompanionLink::event(std::string_view op, std::string_view packet, double now) {
    if (!connected() || word(packet) != session_) {
        return;
    }
    if (op == "play-end") {
        lost();
    } else if (op == "play-alive") {
        expires_ = now + 2;
    } else if (op == "play-data") {
        if (packet.empty() || packet.size() > 10 * 1024 || queue_.size() >= 64) {
            close();
        } else {
            queue_.emplace_back(packet);
        }
    }
}
bool CompanionLink::send(const std::string& body) {
    if (!connected()) {
        return false;
    }
    send_("play-send " + session_ + " " + body);
    return connected();
}
std::optional<std::string> CompanionLink::take() {
    if (queue_.empty()) {
        return {};
    }
    auto message = std::move(queue_.front());
    queue_.pop_front();
    return message;
}
// The Steam Frame editor always owns its original model. This short-lived
// view keeps shared keys, replacing private buttons only with known PC refs.
ShortcutModel CompanionProfiles::project(const ShortcutModel& local) const {
    ShortcutModel model;
    for (const auto& profile : local.profiles) {
        ShortcutProfile bar{profile.id, profile.name, {}};
        for (const auto& button : profile.buttons) {
            if (button.action.kind != ShortcutAction::Kind::Run) {
                bar.buttons.push_back(button);
            }
        }
        if (auto found = runs.find(profile.id); found != runs.end()) {
            std::map<std::string, const RemoteRun*> known;
            for (const auto& ref : profile.remote_buttons) {
                known.emplace(run_reference(ref.id, ref.label), &ref);
            }
            for (const auto& run : found->second) {
                const auto it = known.find(run.reference);
                if (it == known.end() || bar.buttons.size() >= shortcut_limits::buttons) {
                    continue;
                }
                ShortcutButton mirror;
                mirror.action.kind = ShortcutAction::Kind::Run;
                mirror.label = it->second->label;
                mirror.remote = *it->second;
                bar.buttons.insert(bar.buttons.begin() + static_cast<std::ptrdiff_t>(
                                                             std::min(run.index, bar.buttons.size())),
                                   std::move(mirror));
            }
        }
        model.profiles.push_back(std::move(bar));
    }
    if (model.profile(selected)) {
        model.free_profile = selected;
    }
    if (!app.empty() && model.profile(assigned)) {
        model.assign({AppIdentity::Kind::Desktop, app}, app, assigned);
    }
    return model;
}
bool CompanionClient::profile_event(std::string_view op, std::string_view body) {
    Id token{};
    if (!number(body, token)) {
        return false;
    }
    if (!target_ || token != target_) {
        return true;
    }
    if (op == "runs") {
        const auto profile = word(body);
        if (profile.empty() || profile.size() > 32 ||
            incoming_.runs.size() >= shortcut_limits::profiles) {
            return false;
        }
        auto& entries = incoming_.runs[std::string(profile)];
        while (!body.empty()) {
            Id index{};
            if (!number(body, index) || index >= shortcut_limits::buttons ||
                (!entries.empty() && index <= entries.back().index)) {
                return false;
            }
            const auto id = word(body);
            if (id.size() != 32 || id.find_first_not_of("0123456789abcdef") != id.npos) {
                return false;
            }
            entries.push_back({static_cast<std::size_t>(index), std::string(id)});
        }
        return true;
    }
    Id hide{};
    if (!number(body, incoming_.version) || !incoming_.version || !number(body, hide) || hide > 1) {
        return false;
    }
    incoming_.hide_empty = hide != 0;
    incoming_.selected = word(body);
    incoming_.assigned = word(body);
    if (incoming_.selected.size() > 32 || incoming_.assigned.size() > 32) {
        return false;
    }
    if (!body.empty() && !app_identity_valid({AppIdentity::Kind::Desktop, std::string(body)})) {
        return false;
    }
    incoming_.app = body;
    profiles_ = std::exchange(incoming_, {});
    ++bar_revision_;
    return true;
}
void CompanionClient::choose(const std::string& profile, bool assign) {
    if (ready()) {
        link_->send(prefix(assign ? "assign " : "pick ", target_) + std::to_string(profiles_.version) +
                    " " + profile);
    }
}
void CompanionClient::press(const std::string& profile, const std::string& button) {
    if (ready()) {
        link_->send(prefix("press ", target_) + std::to_string(profiles_.version) + " " + profile + " " +
                    button);
    }
}
void CompanionHost::publish(CompanionLink& link, bool focus_changed) {
    if (!app_ || !target_) {
        return;
    }
    model_revision_ = app_->shortcut_revision_;
    const auto& bars = app_->shortcuts_;
    const bool enabled = app_->shortcuts_enabled();
    const bool hide = app_->settings_.hide_empty_profiles;
    choice_.configure(bars, enabled, true, hide);
    if (focus_changed) {
        // Window tokens invalidate presses, but a temporary profile belongs
        // to the app and stays selected across its dialogs.
        const auto app = sink_.focused_app().app;
        if (app != focused_) {
            focused_ = app;
            choice_.focus(bars, focused_);
        }
    }
    // Each batch ends with a selection, so the headset sees a complete
    // set of references even when multiple IPC polls are needed.
    if (enabled) {
        for (const auto& bar : bars.profiles) {
            std::string refs;
            for (std::size_t i = 0; i < bar.buttons.size(); ++i) {
                const auto& b = bar.buttons[i];
                if (b.action.kind == ShortcutAction::Kind::Run && !b.run_id.empty() &&
                    !shortcut_action_empty(b.action)) {
                    refs += " " + std::to_string(i) + " " + run_reference(b.run_id, b.label);
                }
            }
            if (!refs.empty() && !link.send(prefix("runs ", target_) + bar.id + refs)) {
                return;
            }
        }
    }
    const auto* selected = choice_.shown();
    const auto* assigned = focused_ && enabled ? bars.profile_for(*focused_) : nullptr;
    link.send(prefix("profiles ", target_) + std::to_string(++published_) + " " + (hide ? "1 " : "0 ") +
              (selected ? *selected : "") + " " + (assigned ? assigned->id : "") + " " +
              (enabled && focused_ ? focused_->id : ""));
}
void CompanionHost::bar_action(CompanionLink& link, std::string_view op, std::string_view body) {
    if (!app_ || !app_->pc_desktop() || !app_->shortcuts_enabled() || app_->shortcut_editor_ ||
        model_revision_ != app_->shortcut_revision_ || !sink_.pump() ||
        sink_.focus_serial() != serial_ || sink_.focused_app().app != focused_) {
        return;
    }
    // Reject presses from an earlier picker snapshot, including a button
    // that has been retargeted or replaced since it was displayed.
    Id version{};
    if (!number(body, version) || version != published_) {
        return;
    }
    auto& bars = app_->shortcuts_;
    const std::string id(word(body));
    const auto* profile = bars.profile(id);
    if (!profile) {
        return;
    }
    if (op == "press") {
        // Only an existing, visible local button can be pressed. Neither
        // the path nor the command nor parameters ever cross the link.
        if (body.size() != 32 || !choice_.shown() || *choice_.shown() != id || busy()) {
            return;
        }
        for (std::size_t i = 0; i < profile->buttons.size(); ++i) {
            const auto& button = profile->buttons[i];
            if (button.action.kind == ShortcutAction::Kind::Run && button.run_id == body &&
                !shortcut_action_empty(button.action)) {
                app_->start_run_button(id, i, button);
                return;
            }
        }
        return;
    }
    if (!body.empty()) {
        return;
    }
    bool save = false;
    if (op == "assign") {
        if (!focused_) {
            return;
        }
        auto updated = bars;
        if (updated.profile_for(*focused_) == updated.profile(id)) {
            updated.unassign(*focused_);
        } else if (!updated.assign(*focused_, focused_->id, id)) {
            return;
        }
        if (!shortcuts_fit(updated)) {
            return;
        }
        bars = std::move(updated);
        choice_.model_changed(bars);
        save = true;
    }
    if (op == "pick" || (focused_ && bars.profile_for(*focused_) == bars.profile(id))) {
        save = choice_.pick(bars, id).free_profile || save;
    }
    if (save) {
        app_->save_shortcuts();
    }
    publish(link, false);
}
void CompanionClient::change(Id target) {
    if (target_ == target) {
        return;
    }
    if (target_) {
        reset_ = true;
        if (pending_ && !result_) {
            result_ = false;
        }
    }
    target_ = target;
    letters_ = {};
    profiles_ = {};
    incoming_ = {};
    ++bar_revision_;
    ++revision_;
}
void CompanionClient::update(CompanionLink* link, Id request, double now) {
    const auto session = link ? link->session() : std::string{};
    if (link_ != link || session != session_ || request != request_) {
        change(0);
        session_ = session;
        link_ = link;
        request_ = request;
        refresh_ = 0;
        if (!session.empty()) {
            // Advertise before requesting focus. Older hosts ignore
            // packets addressed to target zero and return plain focus.
            link->send("layout 0");
        }
    }
    if (session.empty()) {
        return;
    }
    // The workers can outlive a stalled renderer. A held key needs a
    // fresh lease from the actual keyboard while it owns the stream.
    if (now >= refresh_) {
        link->send("use " + std::to_string(request_));
        refresh_ = request_ ? now + .35 : now + 60;
    }
    while (auto packet = link->take()) {
        std::string_view body = *packet;
        const auto op = word(body);
        if (op == "runs" || op == "profiles") {
            if (!profile_event(op, body)) {
                link->close();
                break;
            }
            continue;
        }
        Id scope{}, target{}, value{};
        if (!number(body, scope) || !number(body, target) || !number(body, value) ||
            (op != "focus" && !body.empty())) {
            link->close();
            break;
        }
        if (!request || request != scope) {
            continue;
        }
        if (op == "focus" && value <= static_cast<Id>(EditKeys::SelectionOnly)) {
            std::array<int, 26> mapping{};
            if (!body.empty()) {
                for (int& position : mapping) {
                    const auto name = word(body);
                    position = key_code(std::string(name));
                    if (!position || is_modifier(position)) {
                        link->close();
                        return;
                    }
                }
                if (!body.empty()) {
                    link->close();
                    return;
                }
            }
            change(target);
            letters_ = mapping;
            edit_ = static_cast<EditKeys>(value);
        } else if (op == "result" && target == pending_ && !result_) {
            result_ = value == 1;
        }
    }
}
int CompanionClient::shortcut_code(xkb_keysym_t symbol, int fallback) const {
    if (ready() && symbol >= XKB_KEY_a && symbol <= XKB_KEY_z) {
        const auto position = letters_[symbol - XKB_KEY_a];
        if (position) {
            return position;
        }
    }
    return fallback;
}
bool CompanionClient::key(int code, int value) {
    const auto& logical = key_name(code);
    if (!ready() || logical.empty()) {
        return false;
    }
    // The host compositor already repeats held keys.
    if (value == 2) {
        return true;
    }
    return link_->send(prefix(value == 1 ? "down " : "up ", target_) + logical);
}
bool CompanionClient::text(Id id, const std::string& text, bool private_text) {
    if (!ready() || !id || pending_ || text.empty() || text.size() > 8192) {
        return false;
    }
    if (!link_->send(prefix(private_text ? "private " : "text ", target_) + std::to_string(id) + " " +
                     text)) {
        return false;
    }
    pending_ = id;
    result_.reset();
    return true;
}
std::optional<bool> CompanionClient::result(Id id) {
    if (pending_ != id || !result_) {
        return {};
    }
    pending_ = 0;
    return std::exchange(result_, {});
}
void CompanionClient::cancel() {
    if (pending_ && !result_ && ready()) {
        link_->send(prefix("cancel ", target_) + std::to_string(pending_));
    }
    pending_ = 0;
    result_.reset();
}
void CompanionHost::cancel() {
    if (text_id_) {
        sink_.cancel_delivery();
        sink_.set_private_text(false);
    }
    text_.clear();
    text_id_ = offset_ = 0;
}
void CompanionHost::release() {
    cancel();
    for (bool modifiers : {false, true}) {
        for (auto code : held_) {
            if (is_modifier(code) == modifiers) {
                sink_.deliver_key(code, 0);
            }
        }
    }
    held_.clear();
    target_ = serial_ = 0;
}
void CompanionHost::stop() {
    release();
    session_.clear();
    wants_layout_ = false;
    focused_.reset();
    choice_ = {};
    request_ = 0;
    deadline_ = 0;
}
void CompanionHost::focus(CompanionLink& link, bool allowed) {
    const bool ok = allowed && request_ && sink_.focused_window() && sink_.focus_serial();
    const bool same_window = ok && target_ && serial_ == sink_.focus_serial();
    if ((!ok && !target_) ||
        (same_window && (!wants_layout_ || layout_revision_ == sink_.shortcut_layout_revision()))) {
        return;
    }
    if (!same_window) {
        release();
        if (ok) {
            serial_ = sink_.focus_serial();
            target_ = ++sequence_;
        }
    }
    auto message = prefix("focus ", request_) + std::to_string(target_) + " " +
                   std::to_string(static_cast<int>(sink_.edit_keys()));
    if (target_ && wants_layout_) {
        // Publish logical positions with focus, never raw evdev codes.
        // A group change updates only future chords, leaving holds intact.
        layout_revision_ = sink_.shortcut_layout_revision();
        for (unsigned i = 0; i < 26; ++i) {
            const auto& name = key_name(sink_.shortcut_code(XKB_KEY_a + i, 0));
            message += " ";
            message += name.empty() ? std::string("Key") + static_cast<char>('A' + i) : name;
        }
    }
    link.send(message);
    if (target_ && !same_window) {
        publish(link, true);
    }
}
bool CompanionHost::accept(CompanionLink& link, std::string_view body, bool allowed, double now) {
    const auto op = word(body);
    Id token{};
    if (!number(body, token)) {
        return false;
    }
    if (op == "layout" && !token && body.empty()) {
        wants_layout_ = true;
        return true;
    }
    if (op == "use") {
        if (!body.empty()) {
            return false;
        }
        if (token != request_) {
            release();
            focused_.reset();
            choice_ = {};
            request_ = token;
        }
        deadline_ = now + 1.5;
        focus(link, allowed);
        return true;
    }
    if (!target_ || token != target_) {
        return true; // A packet in flight at a focus switch.
    }
    if (op == "pick" || op == "assign" || op == "press") {
        bar_action(link, op, body);
        return true;
    }
    if (op == "up" || op == "down") {
        if (body.empty() || body.size() > 48) {
            return false;
        }
        const int code = key_code(std::string(body));
        if (!code) {
            return false;
        }
        if (op == "up") {
            if (held_.erase(code)) {
                sink_.deliver_key(code, 0);
            }
        } else if (!held_.contains(code)) {
            if (text_id_ || sink_.deliver_key(code, 1) != Delivery::Success) {
                return false;
            }
            held_.insert(code);
        }
        return true;
    }
    Id id{};
    if (!number(body, id) || !id) {
        return false;
    }
    if (op == "cancel") {
        if (text_id_ == id) {
            cancel();
        }
        return true;
    }
    if ((op != "text" && op != "private") || text_id_ || !held_.empty() || body.empty() ||
        body.size() > 8192 || !g_utf8_validate(body.data(), static_cast<gssize>(body.size()), nullptr)) {
        return false;
    }
    text_id_ = id;
    text_ = body;
    private_ = op == "private";
    return true;
}
void CompanionHost::advance(CompanionLink& link) {
    // A portal request holds at most 254 bytes. Split only at scalar
    // boundaries, retaining the exact same chunk during asynchronous input.
    if (!text_id_) {
        return;
    }
    auto end = std::min(offset_ + 254, text_.size());
    while (end < text_.size() && (static_cast<unsigned char>(text_[end]) & 0xc0) == 0x80) {
        --end;
    }
    sink_.set_private_text(private_);
    const bool ok = sink_.commit_text(text_.substr(offset_, end - offset_));
    if (!ok && sink_.text_pending()) {
        return;
    }
    if (ok) {
        offset_ = end;
        if (offset_ < text_.size()) {
            return;
        }
    }
    link.send(prefix("result ", request_) + std::to_string(text_id_) + (ok ? " 1" : " 0"));
    cancel();
}
void CompanionHost::tick(CompanionLink* link, bool allowed, double now) {
    if (!link || !link->connected()) {
        stop();
        return;
    }
    if (session_ != link->session()) {
        stop();
        session_ = link->session();
    }
    if (request_ && now >= deadline_) {
        stop();
        link->close();
        return;
    }
    const bool ready = sink_.pump();
    allowed = allowed && ready && !sink_.take_input_reset();
    focus(*link, allowed);
    if (target_ && app_ && model_revision_ != app_->shortcut_revision_) {
        publish(*link, false);
    }
    while (auto body = link->take()) {
        if (!accept(*link, *body, allowed, now)) {
            stop();
            link->close();
            return;
        }
    }
    if (link->connected()) {
        advance(*link);
    } else {
        stop();
    }
}
} // namespace framekeyboard

#include "framekeyboard/companion.hpp"
#include "framekeyboard/app.hpp"
#include <algorithm>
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
    receipt_.reset();
    queue_.clear();
}
void CompanionLink::close() {
    if (connected()) {
        auto previous = std::move(session_);
        lost();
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
        if (packet.empty() || packet.size() > 10 * 1024) {
            close();
        } else if (packet.starts_with("result ")) {
            // A play-end or PID change can follow this packet in the same
            // poll. Record only the matching outcome, never the input data.
            packet.remove_prefix(7);
            Id request{}, id{}, value{};
            if (!number(packet, request) || !number(packet, id) || !number(packet, value) ||
                !packet.empty() || value > 1) {
                close();
                return;
            }
            if (auto receipt = receipt_.lock();
                receipt && receipt->request == request && receipt->id == id && !receipt->result) {
                receipt->result = value == 1;
            }
        } else if (queue_.size() >= 64) {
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
std::shared_ptr<CompanionLink::Receipt> CompanionLink::submit(const std::string& body, Id request,
                                                              Id id) {
    auto receipt = std::make_shared<Receipt>(Receipt{request, id});
    receipt_ = receipt;
    return send(body) ? receipt : nullptr;
}
std::optional<std::string> CompanionLink::take() {
    if (queue_.empty()) {
        return {};
    }
    auto message = std::move(queue_.front());
    queue_.pop_front();
    return message;
}
std::optional<std::string> CompanionLink::take_held_control(Id request, Id target,
                                                            std::span<const int> controls) {
    if (controls.empty()) {
        return {};
    }
    // Only advance edges for a hold the PC identified as independent.
    // Let accept() ignore duplicate downs in order. After its first up,
    // the key leaves this list and a fresh press stays behind the shortcut.
    for (auto it = queue_.begin(); it != queue_.end(); ++it) {
        std::string_view body = *it;
        const auto op = word(body);
        Id token{};
        if (!number(body, token) || (op == "use" && token != request)) {
            break;
        }
        if ((op != "up" && op != "down") || token != target || body.size() > 48) {
            continue;
        }
        const auto name = word(body);
        if (std::any_of(controls.begin(), controls.end(),
                        [&](int code) { return key_name(code) == name; })) {
            auto message = std::move(*it);
            queue_.erase(it);
            return message;
        }
    }
    return {};
}

bool CompanionLink::supersedes_key(Id request, Id target, Id chord) const {
    // A cancellation or request change that arrived during the wait
    // must take effect before the deferred down can leave the PC.
    for (const auto& message : queue_) {
        std::string_view body = message;
        const auto op = word(body);
        Id token{}, id{};
        if (op == "use" && number(body, token) && token != request) {
            return true;
        }
        if (chord && op == "cancel" && number(body, token) && token == target && number(body, id) &&
            id == chord) {
            return true;
        }
    }
    return false;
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
    // A tap may have begun on Steam's fallback route while there was
    // no PC token. Acquiring a target also invalidates those gestures.
    reset_ = true;
    if (target_ && pending_ && !result_) {
        result_ = false;
    }
    target_ = target;
    letters_ = {};
    layout_revision_.reset();
    chords_ = false;
    profiles_ = {};
    incoming_ = {};
    ++bar_revision_;
    ++revision_;
}
void CompanionClient::update(CompanionLink* link, Id request, double now) {
    // Publish results only at the client poll, alongside focus changes.
    // The link may already be gone, but a completed receipt still belongs
    // to this operation. Never let a later reply revive a canceled target.
    if (pending_ && !result_) {
        result_ = pending_->result;
    }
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
            link->send("layout-version 0");
            link->send("chords 0");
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
    receive(*link);
}
void CompanionClient::receive(CompanionLink& link) {
    while (auto packet = link.take()) {
        std::string_view body = *packet;
        const auto op = word(body);
        if (op == "runs" || op == "profiles") {
            if (!profile_event(op, body)) {
                link.close();
                break;
            }
            continue;
        }
        Id scope{}, target{}, value{};
        if (!number(body, scope) || !number(body, target) || !number(body, value) ||
            (op != "focus" && !body.empty())) {
            link.close();
            break;
        }
        if (!request_ || request_ != scope) {
            continue;
        }
        if (op == "focus" && value <= static_cast<Id>(EditKeys::SelectionOnly)) {
            std::array<int, 26> mapping{};
            std::optional<Id> revision;
            if (!body.empty()) {
                for (int& position : mapping) {
                    const auto name = word(body);
                    position = key_code(std::string(name));
                    if (!position || is_modifier(position)) {
                        link.close();
                        return;
                    }
                }
                if (!body.empty() &&
                    (!number(body, revision.emplace()) || (!body.empty() && body != "chords"))) {
                    link.close();
                    return;
                }
            }
            change(target);
            letters_ = mapping;
            layout_revision_ = revision;
            chords_ = body == "chords";
            edit_ = static_cast<EditKeys>(value);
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
std::optional<Id> CompanionClient::key_layout(int code) const {
    if (layout_revision_ && std::find(letters_.begin(), letters_.end(), code) != letters_.end()) {
        return layout_revision_;
    }
    return {};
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
    auto packet = prefix(value == 1 ? "down " : "up ", target_) + logical;
    // Only new presses depend on the map. Releases always refer to
    // the physical position that actually went down.
    if (const auto revision = key_layout(code); value == 1 && revision) {
        packet += " " + std::to_string(*revision);
    }
    return link_->send(packet);
}
bool CompanionClient::chord(Id id, const std::vector<int>& codes, std::optional<Id> layout) {
    // Text and shortcut taps share the output queue's single receipt slot.
    if (!supports_chords() || !id || pending_ || codes.empty() || layout != key_layout(codes.back())) {
        return false;
    }
    auto packet =
        prefix("chord ", target_) + std::to_string(id) + " " + (layout ? std::to_string(*layout) : "-");
    for (const auto code : codes) {
        const auto& name = key_name(code);
        if (name.empty()) {
            return false;
        }
        packet += " " + name;
    }
    pending_ = link_->submit(packet, request_, id);
    return pending_ != nullptr;
}
bool CompanionClient::text(Id id, const std::string& text, bool private_text) {
    if (!ready() || !id || pending_ || text.empty() || text.size() > 8192) {
        return false;
    }
    pending_ = link_->submit(prefix(private_text ? "private " : "text ", target_) + std::to_string(id) +
                                 " " + text,
                             request_, id);
    return pending_ != nullptr;
}
std::optional<bool> CompanionClient::result(Id id) {
    if (!pending_ || pending_->id != id || !result_) {
        return {};
    }
    pending_.reset();
    return std::exchange(result_, {});
}
void CompanionClient::cancel() {
    if (pending_ && !result_ && !pending_->result && ready()) {
        link_->send(prefix("cancel ", target_) + std::to_string(pending_->id));
    }
    pending_.reset();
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
    deferred_.reset();
    cancelled_holds_.clear();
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
    wants_layout_ = versioned_layout_ = chords_ = false;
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
        if (versioned_layout_) {
            message += " " + std::to_string(layout_revision_);
            if (chords_) {
                message += " chords";
            }
        }
    }
    link.send(message);
    if (target_ && !same_window) {
        publish(link, true);
    }
}
bool CompanionHost::accept(CompanionLink& link, std::string_view body, bool allowed, double now) {
    const auto packet = body;
    const auto op = word(body);
    Id token{};
    if (!number(body, token)) {
        return false;
    }
    if (op == "layout" && !token && body.empty()) {
        wants_layout_ = true;
        return true;
    }
    if (op == "layout-version" && !token && body.empty()) {
        versioned_layout_ = wants_layout_;
        return true;
    }
    if (op == "chords" && !token && body.empty()) {
        chords_ = versioned_layout_;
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
    const auto defer = [&](std::span<const int> codes, Id chord) {
        if (codes.empty() || !is_modifier(codes.front()) || !sink_.wait_for_modifier_release(codes)) {
            return false;
        }
        deferred_ = DeferredKey{
            std::string(packet), codes.front(), chord, sink_.shortcut_layout_revision(), now + .1, {}};
        for (const int code : held_) {
            if (sink_.can_release_before_shortcut(code)) {
                deferred_->early_releases.push_back(code);
            }
        }
        return true;
    };
    if (op == "up" || op == "down") {
        if (body.empty() || body.size() > 48) {
            return false;
        }
        const int code = key_code(std::string(word(body)));
        Id revision{};
        const bool mapped = versioned_layout_ && op == "down" && !body.empty();
        if (!code || (mapped && !number(body, revision)) || !body.empty()) {
            return false;
        }
        if (op == "up") {
            if (deferred_) {
                std::erase(deferred_->early_releases, code);
            }
            std::erase(cancelled_holds_, code);
            if (std::erase(held_, code)) {
                sink_.deliver_key(code, 0);
            }
        } else if (std::find(held_.begin(), held_.end(), code) == held_.end()) {
            if (!cancelled_holds_.empty()) {
                // A skipped Menu key can still mean Super after Ctrl comes
                // up. Ordinary keys shouldn't prolong the cancellation.
                if (std::find(cancelled_holds_.begin(), cancelled_holds_.end(), code) ==
                        cancelled_holds_.end() &&
                    (is_modifier(code) || sink_.modifies_following_keys(cancelled_holds_, code))) {
                    cancelled_holds_.push_back(code);
                }
                return true;
            }
            if (text_id_) {
                return false;
            }
            if (defer({&code, 1}, 0)) {
                return true;
            }
            // Physical holds may intentionally switch layouts. Keep their
            // release path, but withhold a letter that would be misread.
            if (mapped && !sink_.preserves_shortcut_layout(held_, code)) {
                return true;
            }
            // Never reinterpret an obsolete position as another shortcut.
            // Drop just that down. Its matching up is harmless, and the
            // original releases for modifiers and other holds still arrive.
            const auto result =
                mapped ? sink_.deliver_mapped_key(code, revision) : sink_.deliver_key(code, 1);
            if (result != Delivery::Success) {
                return mapped && revision != sink_.shortcut_layout_revision();
            }
            held_.push_back(code);
        }
        return true;
    }
    Id id{};
    if (!number(body, id) || !id) {
        return false;
    }
    if (op == "chord" && chords_) {
        std::optional<Id> layout;
        if (body.starts_with("- ")) {
            body.remove_prefix(2);
        } else if (!number(body, layout.emplace())) {
            return false;
        }
        std::vector<int> codes;
        while (!body.empty()) {
            // Eight possible physical modifiers and at most one final key.
            const int code = key_code(std::string(word(body)));
            if (!code || codes.size() >= 9 || (!body.empty() && !is_modifier(code)) ||
                std::find(codes.begin(), codes.end(), code) != codes.end()) {
                return false;
            }
            codes.push_back(code);
        }
        if (!busy() && layout && *layout == sink_.shortcut_layout_revision() && defer(codes, id)) {
            return true;
        }
        const bool ok =
            !busy() && !codes.empty() && sink_.deliver_shortcut(codes, layout) == Delivery::Success;
        return link.send(prefix("result ", request_) + std::to_string(id) + (ok ? " 1" : " 0"));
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
    if (deferred_) {
        const auto chord = deferred_->chord;
        const bool cancelled = link->supersedes_key(request_, target_, chord);
        if (cancelled || now >= deferred_->expires ||
            deferred_->layout != sink_.shortcut_layout_revision()) {
            const auto code = deferred_->code;
            deferred_.reset();
            if (!chord && cancelled) {
                // A new request is queued. Invalidate all old packets
                // until its use message establishes the new focus token.
                release();
            } else if (!chord) {
                // Same target, but this gesture expired or changed layout.
                // Keep earlier real holds and later independent controls.
                cancelled_holds_.push_back(code);
            } else if (!cancelled) {
                link->send(prefix("result ", request_) + std::to_string(chord) + " 0");
            }
        } else if (!sink_.modifier_release_pending()) {
            auto prior = std::exchange(deferred_, {});
            if (!accept(*link, prior->packet, allowed, now)) {
                stop();
                link->close();
                return;
            }
        }
    }
    // Service releases both in the batch that started the wait and on
    // later ticks. Keep the pending modifier and its dependent keys together.
    while (auto body = deferred_ ? link->take_held_control(request_, target_, deferred_->early_releases)
                                 : link->take()) {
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

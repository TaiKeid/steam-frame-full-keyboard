#pragma once

#include "input.hpp"
#include "shortcuts.hpp"
#include <array>
#include <deque>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <utility>

namespace framekeyboard {
class App;
// Only the selected app, profile choices and references to buttons already
// shared by the paired PC are usable during this focus. No launch data.
struct CompanionProfiles {
    std::string app, assigned, selected;
    std::uint64_t version{};
    bool hide_empty{};
    struct Run {
        std::size_t index;
        std::string reference;
    };
    std::map<std::string, std::vector<Run>> runs;
    ShortcutModel project(const ShortcutModel& local) const;
};
// The sync worker owns authentication and remote host matching. The socket
// session tag is local. Never reuse queued data across a change of session.
class CompanionLink {
  public:
    using Send = std::function<void(const std::string&)>;
    explicit CompanionLink(Send send) : send_(std::move(send)) {}
    void begin(std::string session, double now);
    void event(std::string_view op, std::string_view packet, double now);
    void tick(double now);
    void close();
    void lost();
    bool connected() const { return !session_.empty(); }
    const std::string& session() const { return session_; }
    bool send(const std::string& body);
    std::optional<std::string> take();

  private:
    Send send_;
    double expires_{};
    std::string session_;
    std::deque<std::string> queue_;
};

// Runs on Steam Frame. The PC returns a fresh target number when the
// focused window changes, even between windows of the same application.
class CompanionClient {
  public:
    void update(CompanionLink* link, std::uint64_t request, double now);
    // Settings sync can replace the link session between two updates.
    // A focus token belongs only to the session that supplied it.
    bool ready() const {
        return link_ && target_ != 0 && link_->connected() && link_->session() == session_;
    }
    bool take_reset() { return std::exchange(reset_, false); }
    int shortcut_code(xkb_keysym_t symbol, int fallback) const;
    bool key(int code, int value);
    bool text(std::uint64_t id, const std::string& value, bool private_text);
    std::optional<bool> result(std::uint64_t id);
    void cancel();
    EditKeys edit_keys() const { return edit_; }
    std::uint64_t revision() const { return revision_; }
    std::uint64_t bar_revision() const { return bar_revision_; }
    const CompanionProfiles& profiles() const { return profiles_; }
    void choose(const std::string& profile, bool assign);
    void press(const std::string& profile, const std::string& button);

  private:
    CompanionLink* link_{};
    std::string session_;
    std::uint64_t request_{}, target_{}, pending_{}, revision_{};
    double refresh_{};
    bool reset_{};
    EditKeys edit_{};
    std::array<int, 26> letters_{};
    std::optional<bool> result_;
    void change(std::uint64_t target);
    bool profile_event(std::string_view op, std::string_view body);
    CompanionProfiles profiles_, incoming_;
    std::uint64_t bar_revision_{};
};

// Runs on the PC. Only keyboard operations with an active request and a
// current focus token are accepted. This object never accesses a clipboard.
class CompanionHost {
  public:
    explicit CompanionHost(KeySink& sink, App* app = nullptr) : sink_(sink), app_(app) {}
    ~CompanionHost() { stop(); }
    void tick(CompanionLink* link, bool allowed, double now);
    void stop();
    bool busy() const { return !held_.empty() || text_id_ != 0; }
    bool typing() const { return target_ != 0; }
    bool delivering_text() const { return text_id_ != 0; }

  private:
    KeySink& sink_;
    App* app_{};
    ShortcutProfileChoice choice_;
    std::optional<AppIdentity> focused_;
    std::uint64_t model_revision_{}, published_{};
    bool wants_layout_{};
    std::uint64_t layout_revision_{};
    void publish(CompanionLink& link, bool focus_changed);
    void bar_action(CompanionLink& link, std::string_view op, std::string_view body);
    std::string session_;
    std::uint64_t request_{}, target_{}, serial_{}, sequence_{}, text_id_{};
    std::set<int> held_;
    double deadline_{};
    std::string text_;
    std::size_t offset_{};
    bool private_{};
    void release();
    void cancel();
    void focus(CompanionLink& link, bool allowed);
    bool accept(CompanionLink& link, std::string_view body, bool allowed, double now);
    void advance(CompanionLink& link);
};
} // namespace framekeyboard

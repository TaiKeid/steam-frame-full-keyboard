#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
struct sd_bus;
struct sd_bus_slot;

namespace framekeyboard::pc {
enum class UnicodeMode { Automatic, Direct, Compatibility };
struct ModeTarget {
    std::string app;
    UnicodeMode mode{};
    bool compatibility{};
    bool operator==(const ModeTarget&) const = default;
};
using ModeOverrides = std::map<std::string, UnicodeMode>;
// Session-local UI wiring. These preferences never enter the shared VR
// settings draft or the device-sync schema.
struct ModeControls {
    ModeTarget target;
    const ModeOverrides* saved{};
    std::function<bool(const std::string&, UnicodeMode)> set;
};
class UnicodeModes {
  public:
    explicit UnicodeModes(std::filesystem::path directory = {});
    const ModeOverrides& overrides() const { return overrides_; }
    ModeTarget target(const std::string& id, std::optional<bool> supports) const;
    bool set(const std::string& app, UnicodeMode mode);

  private:
    std::filesystem::path file_;
    ModeOverrides overrides_;
    bool invalid_{};
};

// A missing property or a focus change invalidates the last answer. No
// synchronous D-Bus round trips in the VR input path.
class TextSupport {
  public:
    ~TextSupport();
    void connect();
    std::optional<bool> poll(std::uint64_t focus);

  private:
    void refresh();
    sd_bus* bus_{};
    sd_bus_slot* query_{};
    std::uint64_t focus_{};
    std::optional<bool> supported_;
};
} // namespace framekeyboard::pc

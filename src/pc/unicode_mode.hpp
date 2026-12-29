#pragma once
#include <cstdint>
#include <filesystem>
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
class UnicodeModes {
  public:
    explicit UnicodeModes(std::filesystem::path directory = {});
    ModeTarget target(const std::string& id, std::optional<bool> supports) const;
    bool set(const std::string& app, UnicodeMode mode);

  private:
    std::filesystem::path file_;
    std::map<std::string, UnicodeMode> overrides_;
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

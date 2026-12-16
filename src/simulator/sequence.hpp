#pragma once

#include <optional>
#include <string>
#include <vector>

namespace framekeyboard::simulator {
// ASCII names the physical US keys, independently of the active language's
// legends. A visible space marker is also one actual Space press.
struct SequenceKey {
    bool operator==(const SequenceKey&) const = default;
    std::string action;
    bool shift{};
};
std::optional<std::vector<SequenceKey>> parse_key_sequence(const std::string& text, std::string& error);
} // namespace framekeyboard::simulator

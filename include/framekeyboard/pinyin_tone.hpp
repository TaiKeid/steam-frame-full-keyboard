#pragma once
#include <cstddef>
#include <string>

namespace framekeyboard {
// Optional correction for one syllable in the current Traditional Pinyin reading.
// The index is zero-based. A set bit (1u << tone) denotes a selectable tone, 1–5.
struct PinyinTone {
    std::string syllable;
    std::size_t index{};
    unsigned mask{};
    int selected{};             // Zero keeps the original order.
    std::size_t begin{}, end{}; // UTF-8 byte offsets in the current preedit.
    bool operator==(const PinyinTone&) const = default;
};
} // namespace framekeyboard

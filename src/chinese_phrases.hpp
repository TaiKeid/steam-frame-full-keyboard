#pragma once

#include "chinese_model.hpp"
#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <vector>

namespace framekeyboard::chinese_phrases {
struct Phrase {
    std::string_view syllables, simplified, traditional;
    int cn_frequency, tw_frequency;
    bool gaming{};
    // Compute compact keys once at compile time. A lookup must never
    // allocate one string per dictionary entry for every controller tap.
    std::array<char, 32> letters{};
    size_t length{};
    constexpr Phrase(std::string_view py, std::string_view cn, std::string_view tw, int c, int t,
                     bool game = false)
        : syllables(py), simplified(cn), traditional(tw), cn_frequency(c), tw_frequency(t),
          gaming(game) {
        for (char key : py) {
            if (key != ' ') {
                letters.at(length++) = key;
            }
        }
    }
    std::string_view spelling() const { return {letters.data(), length}; }
    std::string_view text(bool tw) const { return tw ? traditional : simplified; }
    int frequency(bool tw) const { return tw ? tw_frequency : cn_frequency; }
};
inline constexpr Phrase phrases[] = {
#include "chinese_phrases.inc"
};

// The US QWERTY geometry used by both Pinyin profiles. A row is staggered
// by a quarter or half a key. Only immediate letter neighbours can substitute.
inline bool neighbours(char a, char b) {
    constexpr std::string_view rows[] = {"qwertyuiop", "asdfghjkl", "zxcvbnm"};
    for (size_t i = 0; i < std::size(rows); ++i) {
        auto x = rows[i].find(a), y = rows[i].find(b);
        if (x != rows[i].npos && y != rows[i].npos) {
            return x + 1 == y || y + 1 == x;
        }
        if (i + 1 < std::size(rows) && (x != rows[i].npos || y != rows[i].npos)) {
            const auto upper = x != rows[i].npos ? x : y;
            const auto lower = rows[i + 1].find(x != rows[i].npos ? b : a);
            return lower != rows[i].npos && (upper == lower || upper == lower + 1);
        }
    }
    return false;
}

// Consume one initial or one complete syllable at each boundary. There is
// no beam expansion, guessing an arbitrary missing letter, or recursive IME call.
inline bool mixed(std::string_view keys, std::string_view syllables) {
    if (syllables.empty() || keys.empty()) {
        return keys.empty() && syllables.empty();
    }
    if (keys.front() != syllables.front()) {
        return false;
    }
    const auto end = syllables.find(' ');
    const auto sound = syllables.substr(0, end);
    const auto rest = end == syllables.npos ? std::string_view{} : syllables.substr(end + 1);
    return (keys.starts_with(sound) && mixed(keys.substr(sound.size()), rest)) ||
           (sound.size() > 1 && mixed(keys.substr(1), rest));
}
inline bool neighbour_typo(std::string_view keys, std::string_view full) {
    if (keys.size() < 4 || keys.size() != full.size()) {
        return false;
    }
    const auto mismatch = std::mismatch(keys.begin(), keys.end(), full.begin());
    return mismatch.first != keys.end() && neighbours(*mismatch.first, *mismatch.second) &&
           std::equal(mismatch.first + 1, keys.end(), mismatch.second + 1);
}

enum class Topic { Neutral, Game, Shopping };
inline Topic topic(std::string_view context) {
    for (auto term : {"购物", "購物", "商品", "发售", "發售", "价格", "價格", "门票", "門票"}) {
        if (context.find(term) != context.npos) {
            return Topic::Shopping;
        }
    }
    for (auto term : {"游戏", "遊戲", "队友", "隊友", "语音", "語音", "组队", "組隊", "匹配", "排位",
                      "开黑", "開黑", "麦克风", "麥克風", "上一局", "打完", "副本"}) {
        if (context.find(term) != context.npos) {
            return Topic::Game;
        }
    }
    return Topic::Neutral;
}

// Do not infer that every field on a headset is game chat. Offer one
// compatible alternative; only a gaming cue in the preceding text can
// displace the default. Confirmed preferences still rank afterwards.
inline void game_choice(const ChineseModel& model, bool tw, std::string_view reading,
                        const std::vector<std::string>& sounds, std::string_view context,
                        ChineseModel::Menu& menu) {
    auto& row = menu.choices;
    if (row.empty() || reading.size() > 96) {
        return;
    }
    for (const auto& phrase : phrases) {
        if (!phrase.gaming) {
            continue;
        }
        const auto text = phrase.text(tw);
        if (sounds.empty()
                ? (reading != phrase.spelling() || model.pinyin_endpoints(reading, text).empty())
                : (sounds.size() * 3 != text.size() || !model.zhuyin_matches(sounds, text))) {
            continue;
        }
        const auto pos = topic(context) == Topic::Game ? 0u : 1u;
        const auto it = std::find(row.begin(), row.end(), text);
        if (it != row.end()) {
            if (static_cast<size_t>(it - row.begin()) > pos) {
                std::rotate(row.begin() + pos, it, it + 1);
            }
        } else {
            row.emplace(row.begin() + pos, text);
            if (row.size() > static_cast<size_t>(ChineseModel::MenuSize::Initial)) {
                row.pop_back();
                menu.more = true;
            }
        }
        return;
    }
}

struct Offers {
    std::vector<std::string> words;
    bool abbreviated{};
};

// Never run another model search for a mistap. Only suggest a correction
// when the exact parser left a suffix unconverted.
inline Offers suggestions(const ChineseModel& model, bool tw, std::string_view keys, bool complete,
                          std::string_view context, size_t limit) {
    if (keys.size() < 2 || keys.size() > 32 || keys.find('\'') != keys.npos) {
        return {};
    }
    std::vector<const Phrase*> shortcuts, typos;
    for (const auto& phrase : phrases) {
        if (keys.size() > phrase.length) {
            continue;
        }
        if (mixed(keys, phrase.syllables)) {
            if (keys != phrase.spelling()) {
                shortcuts.push_back(&phrase);
            }
        } else if (!complete && neighbour_typo(keys, phrase.spelling())) {
            typos.push_back(&phrase);
        }
    }
    if (shortcuts.empty() && typos.empty()) {
        return {};
    }
    auto& hits = shortcuts.empty() ? typos : shortcuts;
    const auto subject = topic(context);
    const auto priority = [=](const Phrase* p) {
        return p->frequency(tw) + (subject == Topic::Game && p->gaming ? 16 : 0);
    };
    std::stable_sort(hits.begin(), hits.end(), [&](auto* a, auto* b) {
        if (priority(a) != priority(b)) {
            return priority(a) > priority(b);
        }
        return subject == Topic::Shopping ? !a->gaming && b->gaming : a->gaming && !b->gaming;
    });
    Offers result;
    result.abbreviated = !shortcuts.empty();
    for (const auto* hit : hits) {
        if (!model.pinyin_endpoints(hit->spelling(), hit->text(tw)).empty()) {
            result.words.emplace_back(hit->text(tw));
            if (result.words.size() == limit || !result.abbreviated) {
                break;
            }
        }
    }
    return result;
}
} // namespace framekeyboard::chinese_phrases

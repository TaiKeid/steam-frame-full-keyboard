// Local Traditional Pinyin and Zhuyin phrase suggestions.
#pragma once
#include "chinese_model.hpp"
#include "cjk_module.hpp"
#include <algorithm>
#include <fcntl.h>
#include <glib.h>
#include <map>
#include <memory>
#include <sstream>
#include <tuple>
#include <unistd.h>

namespace framekeyboard {
namespace chinese_personal {
using Counts = std::map<std::pair<std::string, std::string>, unsigned>;

// Keep application names and IDs out of the on-disk learning records. The
// delimiter cannot occur in a valid reading. An unknown app uses the original
// unscoped file. Separate scope keys in the app file share one eviction bound.
inline std::string scope(const char* app) {
    if (!app || !*app) {
        return {};
    }
    std::unique_ptr<gchar, decltype(&g_free)> digest(
        g_compute_checksum_for_string(G_CHECKSUM_SHA256, app, -1), &g_free);
    return std::string(digest.get()) + ':';
}

inline bool phrase(const std::string& text, bool allow_single) {
    if (text.empty() || text.size() > 48 || !g_utf8_validate(text.data(), text.size(), nullptr)) {
        return false;
    }
    const auto n = utf8_length(text);
    if (n > 12 || (!allow_single && n == 1)) {
        return false;
    }
    for (auto* c = text.c_str(); *c; c = g_utf8_next_char(c)) {
        if (g_unichar_get_script(g_utf8_get_char(c)) != G_UNICODE_SCRIPT_HAN) {
            return false;
        }
    }
    return true;
}

// The user edits this file directly. Never write it or remove it with the
// learning directory. Ignore symlinks, pipes and oversized files.
inline std::string vocabulary_file(const std::filesystem::path& dir) {
    if (dir.filename() != "chinese") {
        return {};
    }
    const auto file = dir.parent_path() / "chinese-vocabulary.tsv";
    const int fd = open(file.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return {};
    }
    struct Close {
        int fd;
        ~Close() { close(fd); }
    } close_file{fd};
    struct stat info{};
    if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size <= 0 ||
        info.st_size > 128 * 1024) {
        return {};
    }
    std::string data(static_cast<size_t>(info.st_size), '\0');
    for (size_t offset = 0; offset < data.size();) {
        const auto n = read(fd, data.data() + offset, data.size() - offset);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return {};
        }
        offset += static_cast<size_t>(n);
    }
    return data;
}

using Vocabulary = std::vector<std::pair<std::string, std::string>>;
inline Vocabulary load(const std::filesystem::path& dir, const std::string& method,
                       const ChineseModel& model) {
    std::istringstream in(vocabulary_file(dir));
    Vocabulary words;
    std::string line;
    const auto prefix = method + '\t';
    for (unsigned i = 0; i < 512 && std::getline(in, line); ++i) {
        if (line.ends_with('\r')) {
            line.pop_back();
        }
        if (!line.starts_with(prefix)) {
            continue;
        }
        auto tab = line.find('\t', prefix.size());
        if (tab == line.npos || tab == prefix.size() || tab - prefix.size() > 144) {
            continue;
        }
        auto text = line.substr(tab + 1);
        if (!phrase(text, true)) {
            continue;
        }
        auto reading = line.substr(prefix.size(), tab - prefix.size());
        if (method == "chinese-zhuyin") {
            std::istringstream tokens(reading);
            std::vector<std::string> sounds;
            for (std::string sound; tokens >> sound;) {
                sounds.push_back(std::move(sound));
            }
            if (!model.zhuyin_matches(sounds, text)) {
                continue;
            }
        } else if (reading.size() > ChineseModel::pinyin_keys || reading.starts_with('\'') ||
                   reading.ends_with('\'') || reading.find("''") != reading.npos ||
                   model.pinyin_endpoints(reading, text).empty()) {
            continue;
        }
        words.emplace_back(std::move(reading), std::move(text));
    }
    return words;
}

// The first conversion provides a complete syllable alignment. Replace only
// a contiguous span with the same validated reading. No characters outside
// that span come from history, and nothing about the field is stored here.
inline std::string suggest(const ChineseModel& model, const std::string& reading,
                           const std::vector<std::string>& sounds, const std::string& first,
                           const Vocabulary& words, const Counts& learned, const std::string& scope) {
    if (first.empty() || (words.empty() && learned.empty())) {
        return {};
    }
    const bool zhuyin = !sounds.empty();
    std::vector<size_t> ends;
    std::string compact;
    if (zhuyin) {
        for (const auto& sound : sounds) {
            if (!compact.empty()) {
                compact += ' ';
            }
            compact += sound;
            ends.push_back(compact.size());
        }
    } else {
        ends = model.pinyin_endpoints(reading, first);
        size_t pos = 0;
        for (auto& end : ends) {
            while (pos < end) {
                const auto key = reading[pos++];
                if (key != '\'') {
                    compact += key;
                }
            }
            end = compact.size();
        }
    }
    if (ends.empty() || ends.size() != utf8_length(first)) {
        return {};
    }
    std::string answer;
    std::tuple<bool, size_t, unsigned> best{};
    auto consider = [&](std::string_view key, const std::string& text, unsigned count, bool manual) {
        if (key.empty() || key.size() > 144) {
            return;
        }
        std::string normalized;
        if (!zhuyin && key.find('\'') != key.npos) {
            normalized = key;
            std::erase(normalized, '\'');
            key = normalized;
        }
        if (key.empty() || compact.find(key) == compact.npos || (!manual && !phrase(text, false))) {
            return;
        }
        const auto length = utf8_length(text);
        const bool exact = key == compact;
        // A single custom glyph applies only to a standalone reading. A
        // sentence never acquires a global pronoun or spelling preference.
        const auto score = std::tuple{manual, length, count};
        if (score <= best || (!exact && (length < 2 || length > ends.size()))) {
            return;
        }
        const auto width = exact ? ends.size() : length;
        for (size_t i = 0; i + width <= ends.size(); ++i) {
            const auto start = i ? ends[i - 1] + (zhuyin ? 1 : 0) : 0;
            if (ends[i + width - 1] != start + key.size() || compact.compare(start, key.size(), key)) {
                continue;
            }
            const auto left = utf8_prefix(first, i), right = utf8_prefix(first, i + width);
            if (first.compare(left, right - left, text) == 0) {
                continue;
            }
            auto candidate = first.substr(0, left) + text + first.substr(right);
            // Validate the entire result including explicit apostrophe
            // boundaries and each tone. Reject stale or malformed records.
            if (zhuyin ? model.zhuyin_matches(sounds, candidate)
                       : !model.pinyin_endpoints(reading, candidate).empty()) {
                best = score;
                answer = std::move(candidate);
                break;
            }
        }
    };
    for (const auto& [key, text] : words) {
        consider(key, text, 0, true);
    }
    if (!answer.empty()) {
        return answer;
    }
    for (auto it = learned.lower_bound({scope, {}});
         it != learned.end() && it->first.first.starts_with(scope); ++it) {
        consider(std::string_view(it->first.first).substr(scope.size()), it->first.second, it->second,
                 false);
    }
    return answer;
}
} // namespace chinese_personal
} // namespace framekeyboard

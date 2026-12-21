#pragma once
#include "pinyin_tone.hpp"

#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace framekeyboard {
// One detached conversion choice. Owns the module and engine data needed for
// learning, but holds no lock while the receiver decides. Confirmation is
// single-use; destroying an unconfirmed snapshot learns nothing.
class CjkLearning {
  public:
    ~CjkLearning();
    bool confirm() noexcept;

  private:
    friend class CjkComposer;
    struct State;
    explicit CjkLearning(std::unique_ptr<State> state);
    std::unique_ptr<State> state_;
};
// Local Pinyin, Zhuyin, Cangjie, Quick and Hangul composition. The app owns delivery and only clears
// this state after a successful text commit.
//
// The pinned standalone CN and TW models convert phonetic input offline.
// Cangjie and Quick retain their table engine; Hangul retains libhangul.
class CjkComposer {
  public:
    // What an engine learns goes in `learning_dir`, its own subfolder for each
    // engine; empty learns nothing.
    // The app owns one loader across profile switches. Destruction order
    // matters: stop its worker before the module containing its code closes.
    struct ModelCache {
        std::shared_ptr<void> module;
        std::shared_ptr<void> loader;
        std::chrono::milliseconds lifetime{std::chrono::minutes(5)};
        void retain(const std::set<std::string>& methods);
    };
    explicit CjkComposer(const std::string& method, const std::filesystem::path& learning_dir = {},
                         ModelCache* cache = nullptr);
    ~CjkComposer();
    void enable_background_ranking();
    // A hidden composer keeps its reading but must not start a new lookup.
    void set_rank_cache_enabled(bool enabled, bool paused = false);
    // Internal idle work policy: 0 off, 1 acknowledged field context, 2 anonymous.
    void set_speculation_mode(unsigned mode);
    // Returns whether the current reading has choices beyond its initial page.
    bool set_candidate_list(bool open);
    // Request another numbered page with the keyboard still accessible.
    bool page_pinyin(int direction);
    PinyinTone pinyin_tone() const;
    bool select_pinyin_tone(int tone);
    bool traditional_phonetic() const { return traditional_phonetic_; }
    struct NumberedRow {
        std::vector<std::string> choices;
        std::size_t highlighted{};
        bool zhuyin_chooser{};
    };
    // The caller supplies a stable program identity only, never a window title or field text.
    // True when switching scopes, so callers can retire outstanding candidate presses.
    // Optionally recover the numbered row displaced by this change only.
    bool set_personalization(const std::string& app, bool enabled, NumberedRow* previous_row = nullptr);
    bool poll_ranking(bool* page_unavailable = nullptr);
    bool ranking_pending() const;
    // An open body may be sent literally, but punctuation must validate it.
    bool zhuyin_table_pending() const;
    bool reading_full() const;
    void settle_ranking();
    // Waiting output stays short. A local Hangul replacement can keep its
    // finished syllables in the reading until the whole edit is committed.
    void type(char key, std::size_t hangul_limit = 30);
    // False defers at an overflow boundary. Resume with an empty string
    // after polling the worker or roll the unfinished word back with nullptr.
    bool type_pinyin_swipe(const char* word);
    // Focus a convertible syllable, optionally extending the highlighted span.
    void move_pinyin_segment(int direction, bool extend);
    void backspace();
    void cancel();
    void cycle(int direction);
    void choose(int index);
    std::string preedit() const;
    std::string text() const;
    std::vector<std::string> candidates() const;
    int selected() const;
    bool empty() const;
    bool has_reading() const;
    bool chinese() const;
    // Digits and punctuation are part of the reading (Zhuyin), not candidates.
    bool phonetic_keys() const;
    // A quote separates syllables (Pinyin).
    bool syllables() const;
    // Two-set Hangul finishes a syllable once the next one starts, a full
    // Quick code once the next starts, and a long Pinyin or Zhuyin reading its
    // front. The app sends it at once and drops it; until then it stays part
    // of text().
    std::string finished() const;
    void drop_finished();
    // Keep an automatic prefix in the current reading for a local selection
    // replacement. The output queue's smaller bound still applies elsewhere.
    void retain_editor_prefix(std::size_t limit);
    // Drops only the open syllable; refused finished text still commits.
    void cancel_open();
    // text() reached the field, before cancel(); `learn` lets the engine learn
    // from it. What is learned is written by save_learning(), or when the
    // last engine using it goes.
    void committed(bool learn);
    // After admission, before cancel(): optional for older engine modules.
    std::unique_ptr<CjkLearning> snapshot_learning();
    // Only selections in finished(), before drop_finished(); optional in older modules.
    std::unique_ptr<CjkLearning> snapshot_finished_learning();
    // Writes what every loaded engine learned and has not saved yet.
    static void save_learning();
    // Every loaded engine forgets what it learned into this folder, in
    // memory, keeping its reading; the caller removes the files.
    static void clear_learning(const std::filesystem::path& learning_dir);
    bool table_context_enabled() const;
    void set_table_context(const std::string& previous);
    // Clears future context without reordering a presented lookup.
    void clear_table_context();
    // Space is the first tone of an open Zhuyin syllable, not a choice.
    bool takes_space() const;
    // Enter types Pinyin's letters as typed, not their conversion: text()
    // gives them until the reading changes. Other methods keep the conversion.
    void as_typed();
    // Zhuyin's cursor inside the reading: move() takes it that many
    // syllables, stopping at the ends, and the candidates follow the phrase
    // there. Other methods have none.
    bool has_cursor() const;
    void move(int syllables);
    void delete_forward();
    // Choosing a candidate for the phrase at the cursor (Zhuyin), which Space
    // and ↓ start; any change to the reading ends it.
    bool choosing() const;
    void set_choosing(bool choosing);
    // Punctuation into Zhuyin's reading at the cursor, by the key's character
    // and the text it types; false where it can't go there.
    bool insert_symbol(char symbol, const std::string& text);
    // The phrase the candidates are for and the cursor, as byte offsets into
    // preedit(); none without a cursor or while a syllable is open.
    struct Highlight {
        std::size_t begin{}, end{}, caret{};
    };
    std::optional<Highlight> highlight() const;
    // The engine composing: models, hangul or table.
    const std::string& engine() const;
    static bool supported(const std::string& method);

  private:
    struct State;
    std::unique_ptr<CjkLearning> snapshot_learning(bool finished);
    std::unique_ptr<State> state_;
    bool phonetic_keys_{}, syllables_{}, traditional_phonetic_{};
};
// Cangjie and Quick read the tables SteamOS installs for IBus, in
// /usr/share/ibus-table/tables. Another folder holding cangjie5.db and
// quick5.db, for the simulator and tests on a desktop without them; before
// the first composer.
void set_table_directory(const std::filesystem::path& directory);
// Cangjie and Quick offer a code's characters commonest first, by the rank
// list in chinese/char-ranks.txt (tools/build_chinese_ranks.py); before the
// first composer. Without a readable list they keep the tables' own order.
void set_character_ranks(const std::filesystem::path& file);
} // namespace framekeyboard

#pragma once
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace framekeyboard {
// A message for the user from an engine module, by its key in the interface
// language files: a module has no language tables, so CjkComposer passes it
// on as a UiError.
class CjkMessage : public std::runtime_error {
  public:
    using std::runtime_error::runtime_error;
};
// Private interface between modules built and packaged with this executable.
// Destroy engines before unloading the module that owns their virtual table.
class CjkEngine {
  public:
    virtual ~CjkEngine() = default;
    virtual void type(char key) = 0;
    virtual void backspace() = 0;
    virtual void cancel() = 0;
    virtual void cycle(int direction) = 0;
    virtual void choose(int index) = 0;
    virtual std::string preedit() const = 0;
    virtual std::string text() const = 0;
    virtual std::vector<std::string> candidates() const = 0;
    virtual int selected() const = 0;
    virtual bool empty() const = 0;
    virtual bool has_reading() const = 0;
    virtual bool chinese() const = 0;
    // Text finished ahead of the reading, for the app to send at once: two-set
    // Hangul's syllables, a full Quick code's character, a long Pinyin or
    // Zhuyin reading's front. It stays part of text() until dropped after delivery.
    virtual std::string finished() const { return {}; }
    virtual void drop_finished() {}
    // Drops what is still open, keeping finished text for its commit. Pinyin
    // and Zhuyin take Esc's steps: the reading, then, with nothing else
    // left, the finished text the field refused.
    virtual void cancel_open() { cancel(); }
    // text() reached the field; the app clears the reading next. An engine
    // that learns does so only when `learn` is set (never in a password, PIN
    // or terminal field) and it was given a folder to keep it in.
    virtual void committed(bool learn) { (void)learn; }
    // Zhuyin engines whose open syllable takes Space as its first tone.
    virtual bool takes_space() const { return false; }
    // Enter: what is left of the reading goes as typed, after any choices, as
    // Pinyin's letters do on a PC; text() says so until the reading changes.
    // Engines without it keep the conversion.
    virtual void as_typed() {}
    // Zhuyin's cursor inside the reading (McBopomofo): move() takes it that
    // many syllables, stopping at the ends, and the candidates follow the
    // phrase there. Engines without one return false from has_cursor(), and
    // the arrows commit as other keys do.
    virtual bool has_cursor() const { return false; }
    virtual void move(int syllables) { (void)syllables; }
    // Removes the syllable after the cursor, as Delete.
    virtual void delete_forward() {}
    // Choosing a candidate for the phrase at the cursor, which Space and ↓
    // start; any change to the reading ends it.
    virtual bool choosing() const { return false; }
    virtual void set_choosing(bool choosing) { (void)choosing; }
    // Punctuation into the reading at the cursor, to convert with it: the
    // key's character (`<` for ，) and the text it types. False where the
    // engine has no such reading, and the app types it instead.
    virtual bool insert_symbol(char symbol, const std::string& text) {
        (void)symbol, (void)text;
        return false;
    }
    // Zhuyin's sentences (FRAMEKEYBOARD_ZHUYIN_SENTENCES, being compared):
    // another engine proposes whole sentences for the reading, and Zhuyin
    // keeps the best that fits the tones typed. pinyin_runs() gives the
    // reading's runs of syllables between punctuation as toneless Pinyin, with
    // apostrophes between syllables; prefer() takes each run's sentences, in
    // that order, and leaves alone what the user picked. The proposer must
    // exclude prefix words by their consumed-input endpoint, not text length.
    virtual std::vector<std::string> pinyin_runs() const { return {}; }
    virtual void prefer(const std::vector<std::vector<std::string>>& sentences) { (void)sentences; }
    // A whole reading at once, replacing what was typed (for proposing sentences).
    virtual void type_reading(const std::string& keys) {
        cancel();
        for (const char key : keys) {
            type(key);
        }
    }
    // In preedit(), as byte offsets: the phrase the candidates are for, and
    // the cursor. False when there is nothing to show.
    virtual bool highlight(std::size_t& begin, std::size_t& end, std::size_t& caret) const {
        (void)begin, (void)end, (void)caret;
        return false;
    }
};
// The method's ID, and the folder for what the engine learns: empty learns
// nothing and writes nothing.
using CreateCjkEngine = CjkEngine* (*)(const char* method, const char* learning_dir);
// Optional, both or neither: loads what create() will need, called before the
// engines' lock. The handle (nullptr: nothing prepared) is released after
// create(), outside the lock. Neither throws.
using PrepareCjkEngine = void* (*)(const char* method, const char* learning_dir);
using ReleasePreparedCjkEngine = void (*)(void* prepared);
// Optional: writes what the module's engines learned and have not saved yet,
// called under the engines' lock. Never throws.
using SaveCjkLearning = void (*)();
// Optional, without changing CjkEngine v3: detaches a chosen conversion's
// learning intent. The host pins the module until the action is applied or
// discarded. Called and destroyed under the engines' lock, never held across
// delivery. An older module can still learn synchronous confirmations.
using SnapshotCjkLearning = void (*)(CjkEngine* engine, std::function<void()>* action);
// Optional: the engines learning into this folder forget it all in memory,
// keeping their readings; removing the files is the app's. Called under the
// engines' lock. Never throws.
using ClearCjkLearning = void (*)(const char* learning_dir);
} // namespace framekeyboard

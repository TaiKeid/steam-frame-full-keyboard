#include "chinese_model.hpp"
#include "chinese_model_cache.hpp"
#include "chinese_personal.hpp"
#include "chinese_phrases.hpp"
#include "chinese_rank_worker.hpp"
#include "cjk_engine.hpp"
#include "cjk_module.hpp"
#include "framekeyboard/private_file.hpp"
#include <algorithm>
#include <array>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <utility>

namespace framekeyboard {
namespace {
namespace fs = std::filesystem;
std::vector<std::string> characters(const std::string& s) {
    std::vector<std::string> out;
    for (size_t p = 0; p < s.size();) {
        auto end = utf8_prefix(std::string_view(s).substr(p), 1);
        out.push_back(s.substr(p, end));
        p += end;
    }
    return out;
}
std::string tail(const std::string& s, size_t count = ChineseModel::context_limit) {
    const auto n = utf8_length(s);
    return n > count ? s.substr(utf8_prefix(s, n - count)) : s;
}
ChineseModel::Search search_mode(const std::string& method) {
    if (method == "chinese-zhuyin") {
        const char* selected = std::getenv("FRAMEKEYBOARD_ZHUYIN_SEARCH");
        return selected && std::string_view(selected) == "reference"
                   ? ChineseModel::Search::Reference
                   : ChineseModel::Search::FrontierZhuyin;
    }
    if (method == "chinese-pinyin-traditional") {
        const char* selected = std::getenv("FRAMEKEYBOARD_TRADITIONAL_PINYIN_SEARCH");
        return selected && std::string_view(selected) == "reference"
                   ? ChineseModel::Search::Reference
                   : ChineseModel::Search::FastTraditionalPinyin;
    }
    const char* selected = std::getenv("FRAMEKEYBOARD_PINYIN_SEARCH");
    return method != "chinese-pinyin-simplified" ||
                   (selected && std::string_view(selected) == "reference")
               ? ChineseModel::Search::Reference
               : ChineseModel::Search::Fast;
}
std::shared_ptr<ChineseModel> model_for(const std::string& method) {
    const bool zhuyin = method == "chinese-zhuyin";
    const bool traditional = method != "chinese-pinyin-simplified";
    const auto search = search_mode(method);
    // Each method keeps its own search and graph state. The two Taiwan
    // methods share the verified pack through ChineseModel's asset cache.
    const size_t slot = (zhuyin        ? 4
                         : traditional ? 2
                                       : 0) +
                        (search == ChineseModel::Search::Reference ? 0 : 1);
    static std::weak_ptr<ChineseModel> models[6];
    static std::mutex locks[6];
    std::lock_guard lock(locks[slot]);
    auto model = models[slot].lock();
    if (!model) {
        const auto pack = engine_data_dir() / (traditional ? "zh-tw-15m.v1.q8_0" : "zh-cn-15m.v1.q8_0");
        model = std::make_shared<ChineseModel>(pack, traditional, search);
        models[slot] = model;
    }
    return model;
}
// Versioned application-owned learning. Existing libime and McBopomofo files
// are left untouched; incompatible histories are never guessed or overwritten.
struct Learning {
    static constexpr size_t capacity = 500;
    fs::path folder;
    std::string script;
    chinese_personal::Counts counts;
    bool writable = true, dirty = false;
    unsigned generation = 0;
    Learning(fs::path dir, std::string name) : folder(std::move(dir)), script(std::move(name)) {
        if (folder.empty()) {
            return;
        }
        std::ifstream in(file());
        if (!in) {
            return;
        }
        std::string header;
        if (!std::getline(in, header) || header != "full-keyboard-model-learning-v1") {
            writable = false;
            return;
        }
        for (std::string line; std::getline(in, line);) {
            const auto a = line.find('\t'), b = line.find('\t', a == line.npos ? 0 : a + 1);
            if (a == line.npos || b == line.npos) {
                writable = false;
                counts.clear();
                return;
            }
            unsigned count{};
            auto end = line.data() + line.size();
            auto parsed = std::from_chars(line.data() + b + 1, end, count);
            if (a == 0 || b == a + 1 || parsed.ec != std::errc{} || parsed.ptr != end || count == 0 ||
                count > 1000000 || counts.size() >= capacity) {
                writable = false;
                counts.clear();
                return;
            }
            counts[{line.substr(0, a), line.substr(a + 1, b - a - 1)}] = count;
        }
    }
    fs::path file() const { return folder / (script + ".tsv"); }
    ~Learning() { save(); }
    void remember(const std::string& reading, const std::string& text, unsigned epoch) {
        if (folder.empty() || !writable || epoch != generation || reading.empty() || text.empty()) {
            return;
        }
        auto key = std::pair{reading, text};
        if (counts.size() == capacity && !counts.contains(key)) {
            // Make room for the new pick even if its reading sorts first.
            auto least =
                std::min_element(counts.begin(), counts.end(),
                                 [](const auto& a, const auto& b) { return a.second < b.second; });
            counts.erase(least);
        }
        auto& n = counts[key];
        n = std::min(1000000u, n + 1);
        dirty = true;
    }
    void save() noexcept {
        if (!dirty || folder.empty() || !writable) {
            return;
        }
        try {
            if (!make_learning_dir(folder)) {
                return;
            }
            std::string text = "full-keyboard-model-learning-v1\n";
            for (const auto& [key, n] : counts) {
                text += key.first + '\t' + key.second + '\t' + std::to_string(n) + '\n';
            }
            if (write_private_file(file(), text)) {
                dirty = false;
            }
        } catch (...) {
        }
    }
    void clear() {
        counts.clear();
        dirty = false;
        writable = true;
        ++generation;
    }
    std::string preferred(const std::string& reading) const {
        unsigned best = 0;
        std::string choice;
        for (auto it = counts.lower_bound({reading, {}});
             it != counts.end() && it->first.first == reading; ++it) {
            if (it->second > best) {
                best = it->second;
                choice = it->first.second;
            }
        }
        return choice;
    }
    void rank(const std::string& reading, std::vector<std::string>& choices) const {
        // Reorder only the validated choices for this exact reading.
        std::stable_sort(choices.begin(), choices.end(), [&](const auto& a, const auto& b) {
            auto count = [&](const auto& t) {
                auto i = counts.find({reading, t});
                return i == counts.end() ? 0u : i->second;
            };
            return count(a) > count(b);
        });
    }
};
std::map<std::pair<fs::path, std::string>, std::weak_ptr<Learning>>& learning_cache() {
    static std::map<std::pair<fs::path, std::string>, std::weak_ptr<Learning>> cache;
    return cache;
}
std::shared_ptr<Learning> learning_for(const fs::path& dir, const std::string& script) {
    // Module factories and learning hooks run under the composer's engine mutex.
    auto& slot = learning_cache()[{dir, script}];
    auto learning = slot.lock();
    if (!learning) {
        learning = std::make_shared<Learning>(dir, script);
        slot = learning;
    }
    return learning;
}
const std::map<char, std::pair<std::string, int>> zhuyin_keys = {
    {'1', {"ㄅ", 0}}, {'q', {"ㄆ", 0}}, {'a', {"ㄇ", 0}}, {'z', {"ㄈ", 0}}, {'2', {"ㄉ", 0}},
    {'w', {"ㄊ", 0}}, {'s', {"ㄋ", 0}}, {'x', {"ㄌ", 0}}, {'e', {"ㄍ", 0}}, {'d', {"ㄎ", 0}},
    {'c', {"ㄏ", 0}}, {'r', {"ㄐ", 0}}, {'f', {"ㄑ", 0}}, {'v', {"ㄒ", 0}}, {'5', {"ㄓ", 0}},
    {'t', {"ㄔ", 0}}, {'g', {"ㄕ", 0}}, {'b', {"ㄖ", 0}}, {'y', {"ㄗ", 0}}, {'h', {"ㄘ", 0}},
    {'n', {"ㄙ", 0}}, {'u', {"ㄧ", 1}}, {'j', {"ㄨ", 1}}, {'m', {"ㄩ", 1}}, {'8', {"ㄚ", 2}},
    {'i', {"ㄛ", 2}}, {'k', {"ㄜ", 2}}, {',', {"ㄝ", 2}}, {'9', {"ㄞ", 2}}, {'o', {"ㄟ", 2}},
    {'l', {"ㄠ", 2}}, {'.', {"ㄡ", 2}}, {'0', {"ㄢ", 2}}, {'p', {"ㄣ", 2}}, {';', {"ㄤ", 2}},
    {'/', {"ㄥ", 2}}, {'-', {"ㄦ", 2}}, {'6', {"ˊ", 3}},  {'3', {"ˇ", 3}},  {'4', {"ˋ", 3}},
    {'7', {"˙", 3}}};
class ModelEngine;
std::set<ModelEngine*>& model_engines() {
    // Factories, destruction and module learning hooks share CjkComposer's lock.
    static std::set<ModelEngine*> engines;
    return engines;
}
// A correction is a view of one complete conversion. The raw spelling and
// any unconvertible tail stay intact until the user accepts the whole result.
struct PinyinEdit {
    std::string text;
    std::vector<size_t> ends; // Raw key offsets, one per converted character.
    size_t anchor{}, focus{};
    bool selecting{true}, corrected{};

    size_t first() const { return std::min(anchor, focus); }
    size_t last() const { return std::max(anchor, focus); }
    size_t begin() const { return utf8_prefix(text, first()); }
    size_t end() const { return utf8_prefix(text, last() + 1); }
};

// Editable Pinyin state and its menu form one rollback point. The worker,
// receiver context and learning store belong to the composer across edits.
struct ReadingState {
    bool typed_ = false, choosing_ = false;
    std::string spelling_, display_spelling_, front_;
    std::size_t editor_prefix_limit_{};
    std::optional<PinyinEdit> edit_;
    // Prefix selections remain editable until their complete delivery.
    struct PinyinPick {
        std::string reading, text;
        bool learnable;
    };
    std::vector<PinyinPick> pinyin_picks_;
    // Only these choices consume the whole spelling instead of its legal
    // prefix. They must travel with the row across swipe rollback.
    std::vector<std::string> whole_offers_;
    bool whole_offer(const std::string& word) const {
        return std::find(whole_offers_.begin(), whole_offers_.end(), word) != whole_offers_.end();
    }
    struct FrontPick {
        std::size_t end;
        std::string reading, text;
    };
    // Kept with refused finished text; moved to an immutable receipt only on admission.
    std::vector<FrontPick> front_picks_;
    size_t covered_{}, chosen_keys_{};
    std::vector<std::string> shown_;
    int selected_ = 0;
    bool pending_{};
    bool dense_full_{};
    using MenuSize = ChineseModel::MenuSize;
    using Calculate = std::function<ChineseModel::Menu(MenuSize, std::stop_token)>;
    static constexpr auto initial_count = static_cast<std::size_t>(MenuSize::Initial);
    bool expandable_{};
    bool expanding_{};
    bool keyboard_page_{}; // Retain the ordered list, expose only the selected five.
    int retry_index_{}; // Absolute keyboard selection to restore after reranking.
    bool page_unavailable_{};
    std::optional<ChineseModel::TonePlan> tone_;
    std::vector<std::string> tone_original_;
};
using ModelCache = ChineseModelCache<ChineseModel>;
class ModelEngine final : public CjkEngine, private ReadingState {
  public:
    ModelEngine(const std::string& method, const fs::path& dir, std::shared_ptr<ModelCache> cache = {})
        : zhuyin_(method == "chinese-zhuyin"), traditional_(method != "chinese-pinyin-simplified"),
          method_(method), models_(std::move(cache)), learning_root_(dir),
          learning_(learning_for(dir.empty() ? fs::path{} : dir / "models-v1", method)) {
        if (method != "chinese-zhuyin" && method != "chinese-pinyin-simplified" &&
            method != "chinese-pinyin-traditional") {
            throw CjkMessage("ime.engine-missing");
        }
        if (traditional_ && !dir.empty()) {
            app_learning_ = learning_for(dir / "models-v1", method + "-apps");
        }
        if (!models_) {
            attach(model_for(method));
        }
        // Reference decoders also retain a personalized menu, even though
        // they have no inference session. Clear must reach every live menu.
        model_engines().insert(this);
    }
    ~ModelEngine() override {
        model_engines().erase(this);
        forget_queries();
        release_model();
    }
    void set_rank_cache_enabled(bool enabled, bool paused = false) {
        if (rank_cache_enabled_ == enabled && ranking_paused_ == paused) {
            return;
        }
        invalidate_swipe_menu();
        const bool resumed = ranking_paused_ && !paused;
        ranking_paused_ = paused;
        rank_cache_enabled_ = enabled;
        const bool outstanding = pending_;
        if (session_) {
            session_->set_enabled(enabled);
        }
        // Retire the pointer menu, but keep the settled row and expansion
        // flag. A queued digit may already refer to a requested keyboard page.
        if (!keyboard_page_) {
            collapse();
        }
        clear_queries(false, false);
        if (models_ && paused) {
            pending_ = outstanding;
            release_model();
            return;
        }
        if (models_ && resumed) {
            warm_on_show_ = true;
            if (!empty_reading() && !acquire_model()) {
                // An unchanged hosted field owns its settled menu across
                // hiding. Keep the menu but don't expose it until reattached.
                restoring_ = restoring_ || !outstanding;
                pending_ = true;
                return;
            }
        }
        if (outstanding) {
            resolve();
        } else if (expanding_ && !paused) {
            expanding_ = false;
            request_more();
        }
    }
    void invalidate_rank_cache(const fs::path& root) {
        if (root != learning_root_) {
            return;
        }
        invalidate_swipe_menu();
        const bool rerank = pending_ || !shown_.empty();
        // The field may identify its app on replay itself, just after the
        // worker published a page. Preserve its position through reranking
        // even then, without carrying any of the old field's labels.
        if (keyboard_page_ && !retry_index_) {
            retry_index_ = expanding_ ? static_cast<int>(initial_count) : selected_;
        }
        forget_queries();
        if (rerank) {
            selected_ = 0;
            choosing_ = false;
            resolve();
        }
    }
    void set_personalization(const char* app, bool enabled) {
        const bool personalize = enabled && app_learning_;
        auto scope = personalize ? chinese_personal::scope(app) : std::string{};
        if (personalize == personalization_ && enabled == allow_learning_ && scope == scope_) {
            return;
        }
        // A choice made before a target or privacy transition must never
        // become a selection in the new target's profile. Moving the cursor
        // without choosing a replacement carries no learning intent.
        if (zhuyin_) {
            // Keep group boundaries for editing and overflow. Only the
            // learning intent expires, including for a refused front.
            for (auto& unit : units_) {
                unit.learnable = false;
            }
            front_picks_.clear();
        } else if (has_pinyin_picks()) {
            unscoped_picks_ = true;
        }
        allow_learning_ = enabled;
        personalization_ = personalize;
        scope_ = std::move(scope);
        invalidate_rank_cache(learning_root_);
    }
    void enable_background_ranking() override {
        if (!worker_) {
            worker_ = std::make_unique<ChineseRankWorker>();
        }
    }
    void set_speculation_mode(unsigned mode) {
        mode = zhuyin_ && mode <= 2 ? mode : 0;
        if (mode != speculation_mode_) {
            cancel_warm();
            speculation_mode_ = mode;
        }
    }
    // The pointer menu appends choices without changing the original row.
    // Paging with the keyboard uses the same list without opening the overlay.
    bool set_candidate_list(bool open) {
        if (keyboard_page_ && !open) {
            return expandable_;
        }
        keyboard_page_ = false;
        if (!open || ranking_paused_) {
            collapse();
        } else if (expandable_ && !expanding_ && shown_.size() <= initial_count) {
            if (tone_original_.size() > initial_count) {
                order_by_tone();
            } else {
                request_more();
            }
        }
        // Even a short list that fits on the toolbar can offer a tone choice.
        return expandable_ || pinyin_tone().mask != 0;
    }
    void page_pinyin(int direction) {
        if (zhuyin_ || !direction || ranking_paused_ || ranking_pending() || shown_.empty()) {
            return;
        }
        if (direction > 0 && shown_.size() <= initial_count && expandable_) {
            // Use the same expansion and cache as the pointer menu. Only
            // keyboard paging makes following acceptance keys wait for it.
            set_candidate_list(true);
            if (expanding_) {
                keyboard_page_ = true;
                return;
            }
        }
        const int width = static_cast<int>(initial_count);
        const int page = selected_ / width + (direction > 0 ? 1 : -1);
        if (page >= 0 && page * width < static_cast<int>(shown_.size())) {
            keyboard_page_ = true;
            selected_ = page * width;
        }
    }
    PinyinTone pinyin_tone() {
        if (!model_ || zhuyin_ || !traditional_ || pending_ || expanding_ || shown_.size() < 2) {
            return {};
        }
        if (!tone_) {
            tone_ = model_->pinyin_tones(pinyin_reading(), shown_);
            auto& hint = tone_->tone;
            if (hint.mask && edit_) {
                // The preedit is in Han characters during correction. The
                // tone controls still refer to the corresponding syllable.
                const auto offset = front_.size() + picked_text().size();
                hint.begin = offset + edit_->begin();
                hint.end = offset + edit_->end();
                return hint;
            }
            if (hint.mask) {
                std::size_t at = 0;
                for (size_t i = 0; i < hint.index; ++i) {
                    const auto separator = display_spelling_.find_first_of(" '", at);
                    // Consecutive apostrophes delimit one syllable. Count
                    // them all in the display offset, but only once as a split.
                    at = display_spelling_.find_first_not_of(" '", separator);
                    if (at == std::string::npos) {
                        hint = {};
                        return {};
                    }
                }
                hint.begin = front_.size() + picked_text().size() + at;
                hint.end = hint.begin + hint.syllable.size();
            }
        }
        return tone_->tone;
    }
    bool select_pinyin_tone(int value) {
        const auto option = pinyin_tone();
        if (!option.mask || value < 0 || value > 5 || (value && !(option.mask & (1u << value)))) {
            return false;
        }
        const auto size = shown_.size();
        if (value) {
            if (tone_original_.empty()) {
                tone_original_ = shown_;
            }
            tone_->tone.selected = value;
            order_by_tone();
            shown_.resize(size);
        } else if (!tone_original_.empty()) {
            tone_->tone.selected = 0;
            shown_ = std::exchange(tone_original_, {});
            shown_.resize(size);
            if (size != tone_->compatible.size()) {
                tone_.reset();
            }
        }
        selected_ = 0;
        return true;
    }
    bool ranking_pending() const override {
        // A single open Zhuyin body has no candidate to wait for. In
        // particular the dictation editor may send that literal symbol.
        const bool open_only = zhuyin_ && units_.empty() && !seal_requested_;
        return (pending_ && !open_only) || (keyboard_page_ && expanding_);
    }
    bool page_unavailable() const { return page_unavailable_; }
    bool zhuyin_table_pending() const { return zhuyin_ && pending_ && !model_ && !open_text().empty(); }
    bool reading_full() const override {
        // Until the tables arrive we can echo Pinyin, but cannot safely
        // cross the dense syllable limit or seal a Zhuyin syllable.
        if (!model_ && pending_) {
            if (zhuyin_ || restoring_ || spelling_.size() + chosen_keys_ >= ChineseModel::pinyin_keys) {
                return true;
            }
            // Bound the number of possible syllables before the dictionary
            // arrives. A one-letter reading uses a standalone vowel or
            // nasal (also the CN erhua suffix). All others use >=2 keys.
            // This leaves a full 72-key ordinary spelling editable for Enter.
            const std::string_view singles = traditional_ ? "aeoiuv" : "aemnor";
            size_t before = 0, count = 0;
            for (char key : spelling_) {
                const size_t one = singles.find(key) != singles.npos ? 1 : 0;
                const auto next = std::max(count + one, before + 1);
                before = count;
                count = next;
            }
            return count >= ChineseModel::pinyin_dense_syllables;
        }
        return zhuyin_ ? units_.size() >= 30
                       : dense_full_ || spelling_.size() + chosen_keys_ >= ChineseModel::pinyin_keys;
    }
    bool poll_ranking() override {
        if (ranking_paused_) {
            return false;
        }
        if (models_ && !model_ && (pending_ || warm_on_show_)) {
            if (!acquire_model()) {
                if (load_failed_) {
                    cancel();
                    throw CjkMessage("ime.engine-unavailable");
                }
                return false;
            }
            report_warmup_ = false;
            if (empty_reading()) {
                release_model();
                // Report a successful warm-up even before the first key. The
                // app can now finish startup recovery for this keyboard.
                return true;
            }
            if (std::exchange(restoring_, false)) {
                pending_ = false;
                if (expanding_) {
                    expanding_ = false;
                    request_more();
                }
            } else {
                resolve();
            }
            return true;
        }
        // A key can attach an already cached model between polls, even
        // completing a whole reading before the next tick.
        const bool warmed = std::exchange(report_warmup_, false);
        if (!pending_ && !expanding_) {
            maybe_warm();
            return warmed;
        }
        return take_ranking(false) || warmed;
    }
    void settle_ranking() override {
        if (!model_ && ranking_pending() && !typed_) {
            throw CjkMessage("ime.commit-first");
        }
        while (!ranking_paused_ && ranking_pending() && !typed_) {
            if (!take_ranking(true)) {
                break;
            }
        }
    }
    bool type_swipe(const char* word) {
        if (!word) {
            rollback_swipe();
            return true;
        }
        if (*word) {
            swipe_.emplace(Swipe{*this, word});
        } else if (!swipe_) {
            throw CjkMessage("ime.commit-first");
        }
        try {
            while (swipe_->offset < swipe_->word.size()) {
                // Keep the next key unconsumed until the UI has polled the
                // full reading. send_front must never wait inside a swipe.
                if (pending_ && reading_full()) {
                    return false;
                }
                const char key = swipe_->word[swipe_->offset++];
                if (key != '\'' || !empty()) {
                    type(key);
                }
            }
        } catch (...) {
            rollback_swipe();
            throw;
        }
        swipe_.reset();
        return true;
    }
    void type(char key) override {
        if (!zhuyin_) {
            if (!((key >= 'a' && key <= 'z') || key == '\'')) {
                return;
            }
            const bool overflow = reading_full();
            if (edit_) {
                if (edit_->corrected) {
                    // Continue typing after the corrected phrase, including a
                    // partially typed final syllable, without regenerating it.
                    accept_pinyin(edit_->text);
                } else if (overflow) {
                    // The focused row cannot authorize a whole-reading flush.
                    throw CjkMessage("ime.commit-first");
                } else {
                    edit_.reset();
                }
            }
            if (overflow) {
                // send_front settles its pending reading before changing it.
                // Do not invalidate that answer until the front is preserved.
                send_front();
            }
            if (session_ && (overflow || !rank_cache_enabled_)) {
                forget_queries();
            }
            spelling_ += key;
            refresh();
            return;
        }
        if (key == ' ') {
            finish_sound();
            if (session_ && !rank_cache_enabled_) {
                forget_queries();
            }
            refresh();
            return;
        }
        const auto it = zhuyin_keys.find(key);
        if (it == zhuyin_keys.end()) {
            return;
        }
        const auto& [symbol, part] = it->second;
        auto& component = open_[static_cast<size_t>(part)];
        auto previous = std::exchange(component, symbol);

        if (!open_[3].empty() && (!open_[0].empty() || !open_[1].empty() || !open_[2].empty())) {
            try {
                finish_sound();
            } catch (const CjkMessage&) {
                // A refused seal rejects this key too, including a tone or
                // body component added to an already open syllable.
                component = std::move(previous);
                throw;
            }
        }
        if (session_ && !rank_cache_enabled_) {
            forget_queries();
        }
        refresh();
    }
    void backspace() override {
        if (edit_) {
            cancel_open();
            return;
        }
        if (zhuyin_ && rank_cache_enabled_ && !open_text().empty()) {
            // Only the open symbol changes. Keep the sealed units' exact menu.
            cancel_warm();
        } else if (session_) {
            forget_queries();
        }
        if (!zhuyin_) {
            if (!spelling_.empty()) {
                spelling_.pop_back();
            } else if (!pinyin_picks_.empty()) {
                spelling_ = pinyin_picks_.back().reading;
                chosen_keys_ -= spelling_.size();
                pinyin_picks_.pop_back();
            } else {
                erase_front();
            }
            refresh();
            return;
        }
        auto last = std::find_if(open_.rbegin(), open_.rend(),
                                 [](const auto& symbol) { return !symbol.empty(); });
        if (last != open_.rend()) {
            seal_requested_ = false;
            last->clear();
        } else if (cursor_ > 0) {
            invalidate_pick(cursor_ - 1);
            units_.erase(units_.begin() + static_cast<ptrdiff_t>(--cursor_));
        } else if (units_.empty()) {
            erase_front();
        }
        refresh();
    }
    void delete_forward() override {
        if (!zhuyin_ || !open_text().empty() || cursor_ >= units_.size()) {
            return;
        }
        cancel_warm();
        if (session_ && !rank_cache_enabled_) {
            forget_queries();
        }
        invalidate_pick(cursor_);
        units_.erase(units_.begin() + static_cast<ptrdiff_t>(cursor_));
        refresh();
    }
    void cancel() override {
        swipe_.reset();
        edit_.reset();
        forget_queries();
        unscoped_picks_ = false;
        cursor_lookup_ = false;
        spelling_.clear();
        pinyin_picks_.clear();
        chosen_keys_ = 0;
        units_.clear();
        cursor_ = 0;
        open_ = {};
        seal_requested_ = false;
        front_.clear();
        front_picks_.clear();
        refresh();
    }
    void cancel_open() override {
        if (edit_) {
            if (edit_->selecting && edit_->corrected) {
                edit_->selecting = false;
            } else {
                edit_.reset();
            }
            refresh();
            return;
        }
        cancel_warm();
        if (zhuyin_ && !open_text().empty()) {
            open_ = {};
            seal_requested_ = false;
            refresh();
            return;
        }
        if (empty_reading()) {
            cancel();
            return;
        }
        auto front = std::move(front_);
        auto picks = std::move(front_picks_);
        const bool unscoped = unscoped_picks_;
        cancel();
        front_ = std::move(front);
        front_picks_ = std::move(picks);
        unscoped_picks_ = unscoped && !front_picks_.empty();
        refresh();
    }
    void cycle(int direction) override {
        if (!shown_.empty()) {
            const int count = static_cast<int>(shown_.size());
            selected_ = (selected_ + direction % count + count) % count;
        }
    }
    void choose(int index) override {
        if (index < 0 || (keyboard_page_ && static_cast<size_t>(index) >= initial_count) ||
            page_start() + static_cast<size_t>(index) >= shown_.size()) {
            return;
        }
        // Retiring the query collapses an expanded list. Resolve the local
        // slot while it still belongs to the page the user saw.
        const auto choice = shown_[page_start() + static_cast<size_t>(index)];
        if (session_) {
            forget_queries();
        }
        if (!zhuyin_) {
            if (edit_ && edit_->selecting) {
                auto& e = *edit_;
                auto replacement = e.text;
                replacement.replace(e.begin(), e.end() - e.begin(), choice);
                auto ends = model_->pinyin_endpoints(std::string_view(spelling_).substr(0, covered_),
                                                     replacement);
                if (!ends.empty()) {
                    const auto last = e.first() + utf8_length(choice) - 1;
                    e.focus = e.anchor = last;
                    e.text = std::move(replacement);
                    e.ends = std::move(ends);
                    e.selecting = false;
                    e.corrected = true;
                }
            } else {
                accept_pinyin(choice);
            }
            refresh();
            return;
        }
        std::vector<std::string_view> letters;
        std::string_view remaining = choice;
        for (size_t i = active_begin_; i < active_end_; ++i) {
            letters.push_back(take_zhuyin_unit(remaining, i));
        }
        if (!remaining.empty()) {
            throw CjkMessage("ime.commit-first");
        }
        // Accepting a segment edits the displayed conversion, not a new
        // sentence search. Preserve every neighbouring unit before the new
        // fixed span splits its former run and changes the decoder context.
        // Offsets belong to edit units, including whole literal readings and
        // multi-character punctuation; UTF-8 character counts cannot map them.
        bool unchanged = true;
        for (size_t i = 0; i < units_.size(); ++i) {
            const auto displayed =
                converted_.substr(unit_offsets_.at(i), unit_offsets_.at(i + 1) - unit_offsets_.at(i));
            if (i >= active_begin_ && i < active_end_) {
                unchanged = unchanged && displayed == letters[i - active_begin_];
            }
            units_[i].fixed = displayed;
        }
        // Reaccepting the identical displayed span must retain an earlier
        // explicit pick. Preserving neighbours alone never creates learning.
        const bool retain_pick =
            unchanged && std::any_of(units_.begin() + static_cast<ptrdiff_t>(active_begin_),
                                     units_.begin() + static_cast<ptrdiff_t>(active_end_),
                                     [](const auto& unit) { return unit.picked; });
        if (!retain_pick) {
            for (size_t i = active_begin_; i < active_end_; ++i) {
                invalidate_pick(i);
            }
        }
        const auto group = !retain_pick && index > 0 ? ++pick_id_ : 0;
        for (size_t i = 0; i < letters.size(); ++i) {
            auto& unit = units_[active_begin_ + i];
            unit.fixed = letters[i];
            if (!retain_pick) {
                unit.picked = group;
                unit.learnable = group && allow_learning_;
            }
        }
        refresh();
    }
    std::string preedit() const override {
        return zhuyin_ || edit_ ? text() : front_ + picked_text() + display_spelling_;
    }
    std::string text() const override {
        if (!zhuyin_) {
            if (edit_) {
                return front_ + picked_text() + edit_->text + spelling_.substr(covered_);
            }
            return front_ + picked_text() +
                   (typed_ || shown_.empty()
                        ? spelling_
                        : shown_.front() + (whole_offer(shown_.front()) ? std::string{}
                                                                        : spelling_.substr(covered_)));
        }
        if (pending_) {
            std::string raw = front_;
            for (size_t i = 0; i <= units_.size(); ++i) {
                if (i == cursor_) {
                    raw += open_text();
                }
                if (i < units_.size()) {
                    raw += units_[i].fixed.empty() ? units_[i].sound : units_[i].fixed;
                }
            }
            return raw;
        }
        const auto at = unit_offsets_.at(cursor_);
        return front_ + converted_.substr(0, at) + open_text() + converted_.substr(at);
    }
    std::size_t page_start() const {
        return keyboard_page_ ? static_cast<std::size_t>(selected_) / initial_count * initial_count : 0;
    }
    std::vector<std::string> candidates() const override {
        if (restoring_) {
            return {};
        }
        if (!keyboard_page_) {
            return shown_;
        }
        const auto start = page_start();
        const auto end = std::min(start + initial_count, shown_.size());
        return {shown_.begin() + static_cast<ptrdiff_t>(start),
                shown_.begin() + static_cast<ptrdiff_t>(end)};
    }
    int selected() const override { return selected_ - static_cast<int>(page_start()); }
    bool empty() const override { return empty_reading() && front_.empty(); }
    bool has_reading() const override { return zhuyin_ ? !empty() : !spelling_.empty(); }
    bool chinese() const override { return true; }
    void retain_editor_prefix(std::size_t limit) { editor_prefix_limit_ = limit; }
    std::string finished() const override { return front_; }
    void drop_finished() override {
        if (warm_ && warm_->bound) {
            if (front_ == warm_->delivery) {
                warm_->dropped = true;
            } else {
                cancel_warm();
            }
        }
        front_.clear();
        front_picks_.clear();
        retire_empty_scope();
    }
    bool takes_space() const override { return zhuyin_ && !open_text().empty(); }
    void as_typed() override {
        if (!zhuyin_) {
            typed_ = true;
        }
    }
    bool has_cursor() const override { return zhuyin_; }
    void move_pinyin_segment(int direction, bool extend) {
        if (zhuyin_ || !covered_ || !direction) {
            return;
        }
        if (!edit_) {
            if (pending_ || shown_.empty()) {
                return;
            }
            const auto& word = shown_.at(selected_);
            if (whole_offer(word)) {
                return;
            }
            auto ends = model_->pinyin_endpoints(std::string_view(spelling_).substr(0, covered_), word);
            if (ends.empty()) {
                return;
            }
            const size_t start = direction == -1 || direction > 1 ? ends.size() - 1 : 0;
            edit_.emplace(PinyinEdit{word, std::move(ends), start, start});
        } else {
            auto& e = *edit_;
            const auto last = static_cast<int>(e.ends.size()) - 1;
            const int step = std::clamp(direction, -last, last);
            e.focus = static_cast<size_t>(std::clamp(static_cast<int>(e.focus) + step, 0, last));
            if (!extend) {
                e.anchor = e.focus;
            }
            e.selecting = true;
        }
        // A standalone Simplified "r" emits 儿 only after another syllable.
        // Include its predecessor instead of offering an empty root lookup.
        const auto first = edit_->first();
        if (!traditional_ && first > 0) {
            const auto start = edit_->ends[first - 1];
            const auto suffix = std::string_view(spelling_).substr(start, edit_->ends[first] - start);
            if (suffix.starts_with('r') && suffix.find_first_not_of('\'', 1) == suffix.npos) {
                auto& left = edit_->focus < edit_->anchor ? edit_->focus : edit_->anchor;
                --left;
            }
        }
        if (session_ && !rank_cache_enabled_) {
            forget_queries();
        }
        refresh();
    }
    void move(int amount) override {
        if (!zhuyin_ || !open_text().empty()) {
            return;
        }
        cancel_warm();
        if (session_ && !rank_cache_enabled_) {
            forget_queries();
        }
        cursor_ = amount < 0 ? cursor_ - std::min(cursor_, static_cast<size_t>(-amount))
                             : std::min(units_.size(), cursor_ + static_cast<size_t>(amount));
        cursor_lookup_ = true;
        refresh();
    }
    bool choosing() const override { return choosing_; }
    void set_choosing(bool value) override {
        if (value) {
            cancel_warm();
        }
        choosing_ = value && !shown_.empty();
        selected_ = 0;
    }
    bool insert_symbol(char, const std::string& text) override {
        if (!zhuyin_) {
            return false;
        }
        const auto sound = open_text();
        if (!sound.empty() && (!model_ || !model_->valid_sound(sound))) {
            return false;
        }
        // A symbol also seals the open sound. Reserve both edit units before
        // changing the grid: converted_ and unit_offsets_ describe that grid,
        // and must still describe the units whose prefix bound() removes.
        bound(sound.empty() ? 1 : 2);
        if (!sound.empty()) {
            finish_sound();
        }
        if (session_ && !rank_cache_enabled_) {
            forget_queries();
        }
        invalidate_insertion();
        units_.insert(units_.begin() + static_cast<ptrdiff_t>(cursor_), Unit{"", text, 0});
        ++cursor_;
        refresh();
        return true;
    }
    bool highlight(size_t& begin, size_t& end, size_t& caret) const override {
        if (edit_ && edit_->selecting) {
            const auto offset = front_.size() + picked_text().size();
            begin = offset + edit_->begin();
            end = offset + edit_->end();
            caret = edit_->focus < edit_->anchor ? begin : end;
            return true;
        }
        if (!zhuyin_ || pending_ || units_.empty() || !open_text().empty()) {
            return false;
        }
        begin = front_.size() + unit_offsets_.at(active_begin_);
        end = front_.size() + unit_offsets_.at(active_end_);
        caret = front_.size() + unit_offsets_.at(cursor_);
        return true;
    }
    bool context_enabled() const override { return true; }
    void set_context(const std::string& previous) override {
        auto next = tail(previous);
        const bool outstanding = pending_;
        if (warm_ && warm_->mode == 1 && warm_->bound && warm_->dropped && next == warm_->context) {
            warm_->confirmed = true;
        }
        if (next == context_) {
            if (adopt_warm(tail(context_ + front_)) && outstanding) {
                resolve();
            }
            return;
        }
        context_ = std::move(next);
        if (!adopt_warm(tail(context_ + front_))) {
            retire_context();
        } else if (outstanding) {
            resolve();
        }
    }
    void clear_context() override {
        context_.clear();
        retire_context();
    }
    void retire_context() {
        // Discard field-specific answers and jobs. Chips already displayed,
        // including the user's reversible tone choice, belong to the reading.
        const bool outstanding = pending_;
        const bool expanding = std::exchange(expanding_, false);
        clear_queries(true, false);
        if (outstanding) {
            resolve();
        } else if (expanding) {
            request_more();
        }
    }
    void committed(bool learn) override {
        if (learn) {
            if (auto action = snapshot()) {
                action();
            }
        }
    }
    std::function<void()> snapshot(bool finished_only = false) {
        if (!allow_learning_ || unscoped_picks_) {
            return {};
        }
        const auto& store = current_learning();
        const auto epoch = store->generation;
        std::vector<std::pair<std::string, std::string>> picks;
        for (const auto& pick : front_picks_) {
            picks.emplace_back(pick.reading, pick.text);
        }
        if (!zhuyin_ && !finished_only) {
            for (const auto& pick : pinyin_picks_) {
                if (pick.learnable) {
                    picks.emplace_back(pick.reading, pick.text);
                }
            }
            if (edit_ && edit_->corrected) {
                picks.emplace_back(spelling_.substr(0, covered_), edit_->text);
            }
        }
        if (zhuyin_ && !finished_only) {
            for (size_t i = 0; i < units_.size();) {
                if (!units_[i].learnable) {
                    ++i;
                    continue;
                }
                const auto group = units_[i].picked;
                std::string reading, text;
                do {
                    reading += (reading.empty() ? "" : " ") + units_[i].sound;
                    text += units_[i].fixed;
                    ++i;
                } while (i < units_.size() && units_[i].picked == group);
                picks.push_back({reading, text});
            }
        }
        if (store->folder.empty() || picks.empty()) {
            return {};
        }
        // The receipt outlives this composition. It owns the destination
        // store and scope from admission even if a later field takes focus.
        return [learning = store, scope = scope_, picks = std::move(picks), epoch] {
            for (const auto& [reading, text] : picks) {
                learning->remember(scope + reading, text, epoch);
            }
        };
    }

  private:
    struct Unit {
        std::string sound, fixed;
        unsigned picked = 0;
        bool learnable = false;
    };
    unsigned pick_id_ = 0;
    bool zhuyin_, traditional_, cursor_lookup_ = false;
    const std::string method_;
    std::shared_ptr<ModelCache> models_;
    bool warm_on_show_ = true, report_warmup_ = false, restoring_ = false, load_failed_ = false;
    bool vocabulary_loaded_ = false;
    std::shared_ptr<ChineseModel> model_;
    std::shared_ptr<ChineseModel::Session> session_;
    fs::path learning_root_;
    bool rank_cache_enabled_ = true;
    bool ranking_paused_ = false;
    std::shared_ptr<Learning> learning_, app_learning_;
    // Older hosts that omit the optional hook keep their exact v1 behavior.
    bool allow_learning_ = true, personalization_ = false, unscoped_picks_ = false;
    bool has_pinyin_picks() const {
        return !front_picks_.empty() || !pinyin_picks_.empty() || (edit_ && edit_->corrected);
    }
    void retire_empty_scope() {
        if (front_.empty()) {
            editor_prefix_limit_ = 0;
        }
        // Backspace and Delete can end a reading without an explicit cancel.
        // A refused front still owns its picks until erased or handed off.
        if (unscoped_picks_ && !has_pinyin_picks()) {
            unscoped_picks_ = false;
        }
    }
    chinese_personal::Vocabulary vocabulary_;
    std::string scope_;

    void attach(std::shared_ptr<ChineseModel> model) {
        if (traditional_ && !learning_root_.empty() && !vocabulary_loaded_) {
            vocabulary_ = chinese_personal::load(learning_root_, method_, *model);
            vocabulary_loaded_ = true;
        }
        session_ = model->create_session();
        if (session_) {
            session_->set_enabled(rank_cache_enabled_);
        }
        model_ = std::move(model);
        if (models_ && warm_on_show_) {
            report_warmup_ = true;
        }
        warm_on_show_ = false;
    }
    bool acquire_model() {
        if (model_) {
            return true;
        }
        if (!ranking_paused_ && !load_failed_) {
            std::shared_ptr<ChineseModel> ready;
            try {
                ready = models_->request(method_);
                if (ready) {
                    attach(ready);
                    return true;
                }
            } catch (const std::exception&) {
                if (ready) {
                    models_->release(method_, ready);
                }
                load_failed_ = true;
            }
        }
        return false;
    }
    void release_model() {
        if (models_) {
            session_.reset();
            models_->release(method_, model_);
            warm_on_show_ = false;
            load_failed_ = false;
        }
    }
    const std::shared_ptr<Learning>& current_learning() const {
        return scope_.empty() ? learning_ : app_learning_;
    }
    std::string preferred(const std::string& reading) const {
        return allow_learning_ ? current_learning()->preferred(scope_ + reading) : std::string{};
    }
    std::vector<size_t> unit_offsets_{0};
    std::string context_, converted_;
    void accept_pinyin(const std::string& text) {
        const bool offer = whole_offer(text);
        const auto used = offer ? spelling_.size() : covered_;
        pinyin_picks_.push_back({spelling_.substr(0, used), text, !offer});
        chosen_keys_ += used;
        spelling_.erase(0, used);
        edit_.reset();
        covered_ = 0;
        shown_.clear();
    }
    std::string pinyin_reading() const {
        if (!edit_ || !edit_->selecting) {
            return spelling_.substr(0, covered_);
        }
        const auto first = edit_->first();
        auto start = first ? edit_->ends[first - 1] : 0;
        auto end = edit_->ends[edit_->last()];
        // Apostrophes surrounding the selection join it to its neighbours.
        // Internal separators still constrain the selected word's parse.
        while (start < end && spelling_[start] == '\'') {
            ++start;
        }
        while (end > start && spelling_[end - 1] == '\'') {
            --end;
        }
        return spelling_.substr(start, end - start);
    }
    std::string pinyin_context() const {
        auto context = context_ + front_ + picked_text();
        if (edit_ && edit_->selecting) {
            context.append(edit_->text, 0, edit_->begin());
        }
        return tail(context);
    }
    std::string picked_text() const {
        std::string result;
        for (const auto& pick : pinyin_picks_) {
            result += pick.text;
        }
        return result;
    }
    std::array<std::string, 4> open_;
    bool seal_requested_{};
    std::vector<Unit> units_;
    size_t cursor_ = 0, active_begin_ = 0, active_end_ = 0;
    std::unique_ptr<ChineseRankWorker> worker_;
    struct Swipe {
        ReadingState before;
        std::string word;
        size_t offset{};
    };
    std::optional<Swipe> swipe_;
    void invalidate_swipe_menu() {
        if (swipe_) {
            // A same-field policy change changes the lookup, not ownership of
            // the gesture. Rebuild the original menu too if we later roll back.
            auto& before = swipe_->before;
            before.pending_ = true;
            before.selected_ = 0;
            before.keyboard_page_ = false;
            before.retry_index_ = 0;
            before.page_unavailable_ = false;
            before.expanding_ = before.expandable_ = false;
            before.shown_.clear();
            before.tone_.reset();
            before.tone_original_.clear();
        }
    }
    void rollback_swipe() {
        if (!swipe_) {
            return;
        }
        forget_queries();
        static_cast<ReadingState&>(*this) = std::move(swipe_->before);
        swipe_.reset();
        const bool retry_expansion = std::exchange(expanding_, false);
        if (pending_) {
            resolve();
        } else if (retry_expansion) {
            request_more();
        }
    }
    void order_by_tone() {
        // Sort the already ranked and personalized menu, retaining alternatives
        // as a fallback. A new choice always starts from the same original order.
        const auto bit = 1u << tone_->tone.selected;
        shown_.clear();
        for (bool matching : {true, false}) {
            for (size_t i = 0; i < tone_original_.size(); ++i) {
                if (bool(tone_->compatible[i] & bit) == matching) {
                    shown_.push_back(tone_original_[i]);
                }
            }
        }
    }
    void collapse() {
        keyboard_page_ = false;
        if (expanding_) {
            worker_->cancel_lookup();
            expanding_ = false;
        }
        if (shown_.size() > initial_count) {
            shown_.resize(initial_count);
            if (tone_original_.empty()) {
                tone_.reset();
            }
            if (selected_ >= static_cast<int>(initial_count)) {
                selected_ = 0;
            }
        }
    }
    void reset_menu() {
        collapse();
        tone_.reset();
        tone_original_.clear();
        expandable_ = false;
    }
    bool take_ranking(bool wait) {
        if (!worker_->take(wait)) {
            return false;
        }
        page_unavailable_ = false;
        if (std::exchange(expanding_, false)) {
            request_more();
        } else {
            resolve();
        }
        return true;
    }
    void restore_page() {
        // A fresh expansion starts at rank six. On a retry even a deeper
        // selection must exist before a queued Space can accept it.
        const auto index =
            retry_index_ ? std::exchange(retry_index_, 0) : static_cast<int>(initial_count);
        if (index < static_cast<int>(shown_.size())) {
            selected_ = index;
        } else {
            collapse();
            selected_ = 0;
            page_unavailable_ = true;
        }
    }
    void request_more() {
        if (ranking_paused_) {
            expanding_ = true;
            return;
        }
        // Expansion may fill the main session again. Give up the speculative
        // suffix first and keep it retired for this open syllable.
        if (warm_ || (zhuyin_ && units_.size() == 30 && !open_text().empty())) {
            cancel_warm();
            warm_attempted_ = true;
        }
        // Context can change after the first page settles. Bind field data
        // only to this request, never to a retained page or a swipe snapshot.
        std::string reading, context;
        std::vector<std::string> sounds;
        if (zhuyin_) {
            for (size_t i = active_begin_; i < active_end_; ++i) {
                sounds.push_back(units_[i].sound);
                reading += (reading.empty() ? "" : " ") + units_[i].sound;
            }
            context = tail(context_ + front_ + converted_.substr(0, unit_offsets_.at(active_begin_)));
        } else {
            reading = pinyin_reading();
            context = pinyin_context();
        }
        const auto choice = preferred(reading);
        const auto key =
            "more:" + std::to_string(context.size()) + ":" + context + reading + ":" + choice;
        auto calculate = [model = model_, session = session_, sounds, reading, context,
                          choice](std::stop_token stop) {
            ChineseModel::MenuRequest request{MenuSize::Expanded, choice};
            return sounds.empty() ? model->pinyin_menu(reading, context, request, stop, session)
                                  : model->zhuyin_menu(sounds, context, request, stop, session);
        };
        try {
            auto menu = worker_ ? worker_->lookup(key, calculate) : calculate({});
            // Learning may have reordered the visible five. Append the rest
            // without moving a chip under the user's finger.
            for (auto& choice : menu.choices) {
                if (std::find(shown_.begin(), shown_.end(), choice) == shown_.end()) {
                    shown_.push_back(std::move(choice));
                    if (shown_.size() == static_cast<std::size_t>(MenuSize::Expanded)) {
                        break;
                    }
                }
            }
            if (shown_.size() <= initial_count) {
                expandable_ = false;
            } else if (!tone_original_.empty()) {
                const int selected = tone_->tone.selected;
                std::copy(tone_original_.begin(), tone_original_.end(), shown_.begin());
                tone_.reset();
                tone_original_.clear();
                select_pinyin_tone(selected);
            } else {
                tone_.reset();
            }
            if (keyboard_page_) {
                restore_page();
            }
        } catch (const ChineseRankWorker::Pending&) {
            expanding_ = true;
        }
    }
    std::vector<std::string> lookup(const std::string& key, Calculate calculate, bool active,
                                    const std::string& reading, const std::string& exact,
                                    const std::string& context,
                                    const std::vector<std::string>& sounds = {}) {
        ChineseModel::Menu menu;
        if (worker_) {
            menu = worker_->lookup(
                key, [calculate](std::stop_token stop) { return calculate(MenuSize::Initial, stop); });
        } else {
            if (key != cache_key_) {
                cache_choices_ = calculate(MenuSize::Initial, {});
                cache_key_ = key;
            }
            menu = cache_choices_;
        }
        if (active && !edit_ && (zhuyin_ || spelling_ == reading)) {
            chinese_phrases::game_choice(*model_, traditional_, reading, sounds, context, menu);
        }
        if (active && allow_learning_) {
            auto& row = menu.choices;
            const auto& store = current_learning();
            // A confirmed character-by-character correction may have fallen
            // outside the entire beam. Only recall an exact, bounded phrase
            // after validating the complete spelling against this pack.
            if (!zhuyin_ && !row.empty() && !exact.empty()) {
                if (chinese_personal::phrase(exact, false) &&
                    std::find(row.begin(), row.end(), exact) == row.end() &&
                    !model_->pinyin_endpoints(reading, exact).empty()) {
                    row.insert(row.begin(), exact);
                    if (row.size() > initial_count) {
                        row.resize(initial_count);
                        menu.more = true;
                    }
                }
            }
            store->rank(scope_ + reading, row);
            if (personalization_ && !row.empty()) {
                auto word = chinese_personal::suggest(*model_, reading, sounds, row.front(), vocabulary_,
                                                      store->counts, scope_);
                if (!word.empty()) {
                    std::erase(row, word);
                    row.insert(row.begin() + 1, std::move(word));
                    if (row.size() > initial_count) {
                        // The displaced fifth choice is still available on expansion.
                        row.resize(initial_count);
                        menu.more = true;
                    }
                }
            }
        }
        if (active && menu.more) {
            expandable_ = true;
        }
        return std::move(menu.choices);
    }
    struct Warm {
        std::vector<std::string> reading, suffix;
        std::string prefix, context, delivery;
        std::shared_ptr<ChineseModel::Session> session;
        unsigned mode{};
        bool bound{}, dropped{}, confirmed{}, first_lookup{};
    };
    std::optional<Warm> warm_;
    bool warm_attempted_ = false;
    unsigned speculation_mode_{};
    void cancel_warm() {
        if (worker_) {
            worker_->cancel_prefetch();
        }
        if (warm_) {
            warm_->session->invalidate();
            warm_.reset();
        }
        warm_attempted_ = false;
    }
    std::vector<std::string> plain_sounds() const {
        std::vector<std::string> sounds;
        for (const auto& unit : units_) {
            if (!unit.fixed.empty() || unit.sound.empty() || unit.picked) {
                return {};
            }
            sounds.push_back(unit.sound);
        }
        return sounds;
    }
    void maybe_warm() {
        // A body key signals intent to overflow; stopping at exactly 30 does
        // no speculative work. This poll follows delivery of the sealed menu.
        if (!worker_ || !session_ || !rank_cache_enabled_ || !speculation_mode_ || pending_ ||
            choosing_ || cursor_lookup_ || cursor_ != units_.size() || units_.size() != 30 ||
            open_text().empty() || shown_.empty() || utf8_length(converted_) != 30 || warm_ ||
            warm_attempted_) {
            return;
        }
        const auto sounds = plain_sounds();
        if (sounds.size() != 30) {
            return;
        }
        warm_attempted_ = true;
        Warm plan;
        plan.reading = sounds;
        plan.suffix.assign(sounds.begin() + 10, sounds.end());
        plan.prefix = converted_.substr(0, utf8_prefix(converted_, 10));
        plan.context = speculation_mode_ == 1 ? tail(context_ + front_ + plan.prefix) : "";
        plan.mode = speculation_mode_;
        plan.session = model_->create_session();
        // The displayed 30-unit answer remains in the worker's small answer
        // cache. Retire its KV before warming: never retain two 32 MiB caches.
        session_->invalidate();
        warm_ = std::move(plan);
        if (!worker_->prefetch([model = model_, session = warm_->session, sounds = warm_->suffix,
                                context = warm_->context](std::stop_token stop) {
                (void)model->prewarm_zhuyin(sounds, context, stop, session);
            })) {
            cancel_warm();
            warm_attempted_ = true; // Do not spin if foreground work won this idle slot.
        }
    }
    bool adopt_warm(const std::string& context) {
        if (!warm_ || !warm_->bound || !warm_->dropped || context != warm_->context ||
            (warm_->mode == 1 && (!warm_->confirmed || context_ != warm_->context)) || cursor_lookup_ ||
            cursor_ != units_.size()) {
            return false;
        }
        const auto sounds = plain_sounds();
        if (sounds.size() < warm_->suffix.size() ||
            !std::equal(warm_->suffix.begin(), warm_->suffix.end(), sounds.begin())) {
            return false;
        }
        worker_->clear();
        session_->invalidate();
        session_ = std::move(warm_->session);
        warm_.reset();
        return true;
    }
    void forget_queries(bool retire_session = true, bool preserve_warm = false) {
        reset_menu();
        clear_queries(retire_session, preserve_warm);
    }
    void clear_queries(bool retire_session, bool preserve_warm) {
        if (!preserve_warm) {
            cancel_warm();
        }
        pending_ = false;
        if (session_ && retire_session) {
            session_->invalidate();
        }
        if (worker_) {
            worker_->clear();
        }
        cache_key_.clear();
        cache_choices_ = {};
    }
    std::string cache_key_;
    ChineseModel::Menu cache_choices_;
    bool empty_reading() const {
        return zhuyin_ ? units_.empty() && open_text().empty()
                       : spelling_.empty() && pinyin_picks_.empty();
    }
    std::string open_text() const {
        std::string s;
        for (const auto& c : open_) {
            s += c;
        }
        return s;
    }
    void erase_front() {
        if (!front_.empty()) {
            front_.resize(utf8_prefix(front_, utf8_length(front_) - 1));
            std::erase_if(front_picks_, [&](const auto& pick) { return pick.end > front_.size(); });
        }
    }
    void finish_sound() {
        const auto sound = open_text();
        if (!model_) {
            seal_requested_ = !sound.empty();
            return;
        }
        seal_requested_ = false;
        if (sound.empty() || !model_->valid_sound(sound)) {
            return;
        }
        bound();
        invalidate_insertion();
        units_.insert(units_.begin() + static_cast<ptrdiff_t>(cursor_), Unit{sound, "", 0});
        warm_attempted_ = false;
        ++cursor_;
        open_ = {};
        cursor_lookup_ = false;
    }
    void invalidate_pick(size_t at) {
        if (at >= units_.size()) {
            return;
        }
        const auto id = units_[at].picked;
        if (id) {
            for (auto& u : units_) {
                if (u.picked == id) {
                    u.picked = 0;
                    u.learnable = false;
                }
            }
        }
    }
    void invalidate_insertion() {
        if (cursor_ > 0 && cursor_ < units_.size() &&
            units_[cursor_ - 1].picked == units_[cursor_].picked) {
            invalidate_pick(cursor_);
        }
    }
    void bound(std::size_t additions = 1) {
        if (units_.size() + additions > 30) {
            const auto required = units_.size() + additions - 30;
            // Only units strictly left of the insertion may leave the grid.
            // Refuse a compound edit before mutation if it would have to
            // wait on the event thread for the current grid to settle.
            if (cursor_ < required || (additions > 1 && pending_)) {
                throw CjkMessage("ime.commit-first");
            }
            const bool matches = warm_ && !warm_->bound && !cursor_lookup_ && cursor_ == units_.size() &&
                                 plain_sounds() == warm_->reading &&
                                 converted_.starts_with(warm_->prefix);
            send_front(required);
            if (zhuyin_ && session_) {
                const bool keep =
                    matches && plain_sounds() == warm_->suffix && front_.ends_with(warm_->prefix);
                if (keep) {
                    warm_->bound = true;
                    warm_->delivery = front_;
                }
                // Retain the old answer through overflow, then retire its
                // cache before starting the new editable tail.
                forget_queries(true, keep);
            }
        }
    }
    void send_pinyin_front() {
        // A shorter Simplified tail avoids repeatedly decoding a nearly full
        // window. Only flush as far as the displayed alternatives agree below.
        const std::size_t low_water = dense_full_ ? 32 : (traditional_ ? 48 : 24);
        // Leave room for the entire editable tail in OutputController's
        // 1024-code-point retained-text limit, even after delivery refusal.
        const std::size_t pending_limit =
            editor_prefix_limit_ ? editor_prefix_limit_ : 1024 - ChineseModel::pinyin_keys;
        const auto remove = chosen_keys_ + spelling_.size() > low_water
                                ? chosen_keys_ + spelling_.size() - low_water
                                : 0;
        std::size_t consumed = 0, count = 0;
        if (chosen_keys_ < remove) {
            const auto raw = spelling_.substr(0, covered_);
            const auto ends = shown_.empty() ? std::vector<std::size_t>{}
                                             : model_->pinyin_endpoints(raw, shown_.front());
            const auto required = remove - chosen_keys_;
            const auto at = std::lower_bound(ends.begin(), ends.end(), required);
            count = at == ends.end() ? ends.size() : static_cast<std::size_t>(at - ends.begin()) + 1;
            if (!count && pinyin_picks_.empty()) {
                throw CjkMessage("ime.commit-first");
            }
            // Prefer the smallest sufficient displayed common boundary, when
            // every alternative consumes the same complete raw syllables there.
            const auto first = shown_.empty() ? std::vector<std::string>{} : characters(shown_.front());
            auto common = first.size();
            std::vector<std::vector<std::size_t>> alternatives;
            for (const auto& candidate : shown_) {
                const auto units = characters(candidate);
                common = std::min(common, units.size());
                std::size_t same = 0;
                while (same < common && units[same] == first[same]) {
                    ++same;
                }
                common = same;
                alternatives.push_back(model_->pinyin_endpoints(raw, candidate));
            }
            const auto splits_erhua = [&](const auto& positions, std::size_t boundary) {
                return !traditional_ && boundary && boundary < positions.size() &&
                       raw[positions[boundary - 1]] == 'r' &&
                       (positions[boundary] == positions[boundary - 1] + 1 ||
                        raw[positions[boundary - 1] + 1] == '\'');
            };
            std::size_t shared = 0;
            for (std::size_t agreed = traditional_ ? count : 1;
                 agreed && agreed <= std::min(common, ends.size()); ++agreed) {
                if (std::all_of(alternatives.begin(), alternatives.end(), [&](const auto& other) {
                        return other.size() >= agreed && other[agreed - 1] == ends[agreed - 1] &&
                               !splits_erhua(other, agreed);
                    })) {
                    shared = agreed;
                    if (agreed >= count) {
                        break;
                    }
                }
            }
            if (shared) {
                count = shared;
            } else if (!traditional_) {
                // Do not freeze an unshared word just to reach low water.
                // Explicit picks alone are stable progress; without one,
                // preserve the former single-syllable overflow fallback.
                count = pinyin_picks_.empty() ? std::min<std::size_t>(1, ends.size()) : 0;
            }
            // Simplified's standalone r is an erhua suffix, not a legal
            // reading root. Keep it with the preceding displayed character.
            if (!traditional_) {
                while (splits_erhua(ends, count)) {
                    ++count;
                }
            }
            if (count) {
                consumed = ends[count - 1];
            }
        }
        const auto prefix =
            picked_text() + (count ? shown_.front().substr(0, utf8_prefix(shown_.front(), count)) : "");
        if (prefix.empty() || utf8_length(front_) + utf8_length(prefix) > pending_limit) {
            throw CjkMessage("ime.commit-first");
        }
        // Validate everything before mutation. Refusal keeps both selected
        // text and the raw reading exactly as they were for an explicit retry.
        auto end = front_.size();
        for (const auto& pick : pinyin_picks_) {
            end += pick.text.size();
            if (pick.learnable) {
                front_picks_.push_back({end, pick.reading, pick.text});
            }
        }
        front_ += prefix;
        pinyin_picks_.clear();
        chosen_keys_ = 0;
        spelling_.erase(0, consumed);
        while (spelling_.starts_with("'")) {
            spelling_.erase(0, 1);
        }
    }
    void send_front(std::size_t minimum = 1) {
        settle_ranking();
        collapse(); // Overflow uses the same five choices whether the user browsed or not.
        // Freeze the already displayed conversion before dropping its reading.
        // Delivery refusal leaves this text owned by finished(), exactly once.
        if (!zhuyin_) {
            send_pinyin_front();
        } else {
            send_zhuyin_front(minimum);
        }
    }
    void send_zhuyin_front(std::size_t minimum) {
        // Appending beyond 30 sends ten units, leaving twenty editable. A cursor
        // correction sends only the required old units to the cursor's left.
        // Explicitly picked groups remain indivisible on append.
        std::size_t count = cursor_ == units_.size() && !cursor_lookup_ ? 10 : minimum;
        count = std::min(count, units_.size());
        if (!count || converted_.empty()) {
            throw CjkMessage("ime.commit-first");
        }
        if (count < units_.size() && units_[count - 1].picked &&
            units_[count - 1].picked == units_[count].picked) {
            if (cursor_ == units_.size() && !cursor_lookup_) {
                const auto group = units_[count].picked;
                while (count < units_.size() && units_[count].picked == group) {
                    ++count;
                }
            }
        }
        const auto bytes = unit_offsets_.at(count);
        // Reserve the maximum raw Zhuyin tail (30 four-part syllables plus
        // one open syllable) inside the receiver's 1024-code-point bound.
        const std::size_t pending_limit = editor_prefix_limit_ ? editor_prefix_limit_ : 1024 - 124;
        const auto prefix = converted_.substr(0, bytes);
        if (utf8_length(front_) + utf8_length(prefix) > pending_limit) {
            throw CjkMessage("ime.commit-first");
        }
        for (std::size_t i = 0; i < count;) {
            if (!units_[i].picked) {
                ++i;
                continue;
            }
            const auto group = units_[i].picked;
            const bool learnable = units_[i].learnable;
            std::string reading, text;
            do {
                reading += (reading.empty() ? "" : " ") + units_[i].sound;
                text += units_[i].fixed;
                ++i;
            } while (i < count && units_[i].picked == group);
            if (i < units_.size() && units_[i].picked == group) {
                // A mid-cursor single-unit flush cannot learn a split group.
                invalidate_pick(i);
            } else if (learnable) {
                front_picks_.push_back(
                    {front_.size() + unit_offsets_.at(i), std::move(reading), std::move(text)});
            }
        }
        front_ += prefix;
        units_.erase(units_.begin(), units_.begin() + static_cast<ptrdiff_t>(count));
        cursor_ -= std::min(cursor_, count);
    }
    std::vector<std::string> decode(const std::vector<std::string>& sounds, const std::string& context,
                                    bool active) {
        if (warm_ && warm_->bound) {
            if (!warm_->dropped) {
                if (warm_->first_lookup) {
                    cancel_warm(); // No admission followed the initial foreground request.
                } else {
                    warm_->first_lookup = true;
                }
            } else if (!adopt_warm(context) &&
                       (context != warm_->context || (warm_->mode == 1 && !warm_->confirmed))) {
                cancel_warm(); // A context miss/late receipt cannot use the guess.
            }
        }
        std::string reading;
        for (const auto& sound : sounds) {
            if (!reading.empty()) {
                reading += ' ';
            }
            reading += sound;
        }
        const auto preferred = active ? this->preferred(reading) : std::string{};
        const auto key = std::to_string(context.size()) + ":" + context + reading + ":" + preferred;
        return lookup(
            key,
            [model = model_, session = warm_ ? nullptr : session_, sounds, context,
             preferred](MenuSize size, std::stop_token stop) {
                return model->zhuyin_menu(sounds, context, {size, preferred}, stop, session);
            },
            active, reading, preferred, context, sounds);
    }
    void refresh() {
        retire_empty_scope();
        retry_index_ = 0;
        page_unavailable_ = false;
        selected_ = 0;
        choosing_ = false;
        typed_ = false;
        resolve();
    }
    void resolve() {
        reset_menu();
        restoring_ = false;
        if (models_ && empty_reading()) {
            pending_ = false;
            display_spelling_.clear();
            shown_.clear();
            whole_offers_.clear();
            covered_ = 0;
            dense_full_ = false;
            converted_.clear();
            unit_offsets_.resize(1);
            if (model_ || load_failed_) {
                release_model();
            }
            return;
        }
        if ((ranking_paused_ || !acquire_model()) && !empty_reading()) {
            display_spelling_ = spelling_;
            // An edit owns its validated range even when a change in field
            // policy retires the menu. Only a genuinely unparsed tail follows it.
            if (!edit_) {
                covered_ = 0;
            }
            // Retain only the need to recompute. Context and privacy may
            // change again before we resume; never run a hidden request.
            pending_ = true;
            shown_.clear();
            return;
        }
        pending_ = false;
        try {
            if (seal_requested_) {
                finish_sound();
            }
            update_view();
            if (retry_index_) {
                if (retry_index_ >= static_cast<int>(initial_count)) {
                    page_pinyin(1);
                }
                if (!expanding_) {
                    restore_page();
                }
            }
        } catch (const ChineseRankWorker::Pending&) {
            // A later Zhuyin segment may still need the worker after the
            // active one resolved. Keep expansion off until the whole view settles.
            reset_menu();
            pending_ = true;
            shown_.clear(); // A tap must never select an older reading's result.
        }
    }
    std::string_view take_zhuyin_unit(std::string_view& text, size_t i) const {
        // A legal base without a usable glyph may emit the full phonetic
        // spelling, including its tone, as the result for a single unit.
        const auto& sound = units_[i].sound;
        const auto size = !sound.empty() && text.starts_with(sound) ? sound.size() : utf8_prefix(text, 1);
        if (!size) {
            throw CjkMessage("ime.commit-first");
        }
        const auto unit = text.substr(0, size);
        text.remove_prefix(size);
        return unit;
    }
    void offer_phrases(const std::string& context) {
        if (edit_ || spelling_.empty()) {
            return;
        }
        const bool complete = covered_ == spelling_.size();
        // With no native prefix the entire compact row is available.
        const auto offers = chinese_phrases::suggestions(*model_, traditional_, spelling_, complete,
                                                         context, shown_.empty() ? initial_count : 2);
        if (offers.words.empty()) {
            return;
        }
        // Keep the native first choice for a legal spelling and for
        // corrections. Enter still sends the literal input in all cases.
        const bool lead = offers.abbreviated && !complete;
        if (!lead && shown_.empty()) {
            shown_.push_back(spelling_);
            whole_offers_.push_back(spelling_);
        }
        size_t at = lead ? 0 : 1;
        for (const auto& word : offers.words) {
            if (std::find(shown_.begin(), shown_.end(), word) == shown_.end()) {
                shown_.insert(shown_.begin() + at++, word);
                whole_offers_.push_back(word);
            }
        }
        if (shown_.size() > initial_count) {
            shown_.resize(initial_count);
            expandable_ = true;
        }
    }
    void update_view() {
        whole_offers_.clear();
        if (!zhuyin_) {
            if (edit_ && !edit_->selecting) {
                shown_ = {edit_->text};
                return;
            }
            display_spelling_ = spelling_;
            if (session_) {
                const auto bounds = model_->pinyin_bounds(spelling_);
                covered_ = bounds.prefix_keys;
                dense_full_ = bounds.minimum_syllables >= ChineseModel::pinyin_dense_syllables ||
                              bounds.next_minimum_max > ChineseModel::pinyin_dense_syllables;
            } else {
                covered_ = model_->pinyin_prefix_length(spelling_);
            }
            const auto context = pinyin_context();
            if (!covered_) {
                shown_.clear();
                offer_phrases(context);
                return;
            }
            const auto reading = pinyin_reading();
            const auto preferred = this->preferred(reading);
            const auto key = std::to_string(context.size()) + ":" + context + reading + ":" + preferred;
            shown_ = lookup(
                key,
                [model = model_, session = session_, reading, context, preferred](MenuSize size,
                                                                                  std::stop_token stop) {
                    return model->pinyin_menu(reading, context, {size, preferred}, stop, session);
                },
                true, reading, preferred, context);
            offer_phrases(context);
            if (!edit_ && !shown_.empty() && !whole_offer(shown_.front())) {
                const auto ends = model_->pinyin_endpoints(reading, shown_.front());
                for (auto i = ends.rbegin(); i != ends.rend(); ++i) {
                    if (*i < spelling_.size() && spelling_[*i] != '\'' && *i &&
                        spelling_[*i - 1] != '\'') {
                        display_spelling_.insert(*i, 1, ' ');
                    }
                }
            }
            return;
        }
        shown_.clear();
        converted_.clear();
        // A fixed punctuation string or a literal reading occupies one edit unit.
        unit_offsets_.resize(1);
        const auto append_unit = [&](std::string_view value) {
            converted_ += value;
            unit_offsets_.push_back(converted_.size());
        };
        active_begin_ = active_end_ = cursor_;
        if (units_.empty()) {
            return;
        }
        // A moved cursor selects one syllable; otherwise the active unpinned
        // run offers the release model's complete sentence candidates.
        const size_t at = cursor_ ? cursor_ - 1 : 0;
        size_t begin = 0;
        while (begin < units_.size()) {
            if (!units_[begin].fixed.empty()) {
                append_unit(units_[begin].fixed);
                if (begin == at && !units_[begin].sound.empty()) {
                    active_begin_ = begin;
                    active_end_ = begin + 1;
                    auto choices = decode(
                        {units_[begin].sound},
                        tail(context_ + front_ +
                             converted_.substr(0, converted_.size() - units_[begin].fixed.size())),
                        true);
                    shown_ = std::move(choices);
                }
                ++begin;
                continue;
            }
            size_t end = begin;
            while (end < units_.size() && units_[end].fixed.empty()) {
                ++end;
            }
            const bool active = at >= begin && at < end;
            std::vector<std::string> sounds;
            for (size_t i = begin; i < end; ++i) {
                sounds.push_back(units_[i].sound);
            }
            auto choices =
                decode(sounds, tail(context_ + front_ + converted_), active && !cursor_lookup_);
            if (choices.empty()) {
                for (const auto& sound : sounds) {
                    append_unit(sound);
                }
            } else {
                std::string_view rest = choices.front();
                for (size_t i = begin; i < end; ++i) {
                    append_unit(take_zhuyin_unit(rest, i));
                }
                if (!rest.empty()) {
                    throw CjkMessage("ime.commit-first");
                }
            }
            if (active && cursor_lookup_) {
                // Keep the complete run visible while correcting one unit.
                active_begin_ = at;
                active_end_ = at + 1;
                const auto before = converted_.substr(0, unit_offsets_.at(at));
                shown_ = decode({units_[at].sound}, tail(context_ + front_ + before), true);
            } else if (active) {
                active_begin_ = begin;
                active_end_ = end;
                shown_ = std::move(choices);
            }
            begin = end;
        }
    }
};
} // namespace
extern "C" __attribute__((visibility("default"))) CjkEngine*
framekeyboard_create_cjk_v4(const char* method, const char* learning_dir) {
    return new ModelEngine(method, learning_dir);
}
extern "C" __attribute__((visibility("default"))) CjkEngine*
framekeyboard_create_lazy_cjk_v1(const char* method, const char* learning_dir,
                                 std::shared_ptr<void>& loader, std::chrono::milliseconds lifetime) {
    if (!loader) {
        loader = std::make_shared<ModelCache>(model_for, lifetime);
    }
    return new ModelEngine(method, learning_dir, std::static_pointer_cast<ModelCache>(loader));
}
extern "C" __attribute__((visibility("default"))) void
framekeyboard_retain_cjk_models_v1(void* loader, const std::set<std::string>& methods) {
    static_cast<ModelCache*>(loader)->retain(methods);
}
extern "C" __attribute__((visibility("default"))) void*
framekeyboard_prepare_cjk_v1(const char* method, const char*) noexcept {
    try {
        return new std::shared_ptr<ChineseModel>(model_for(method));
    } catch (...) {
        return nullptr;
    }
}
extern "C" __attribute__((visibility("default"))) void
framekeyboard_release_prepared_cjk_v1(void* prepared) noexcept {
    delete static_cast<std::shared_ptr<ChineseModel>*>(prepared);
}
extern "C" __attribute__((visibility("default"))) void framekeyboard_save_cjk_v1() noexcept {
    for (const auto& [key, weak] : learning_cache()) {
        if (auto learning = weak.lock()) {
            learning->save();
        }
    }
}
extern "C" __attribute__((visibility("default"))) void
framekeyboard_clear_cjk_v1(const char* dir) noexcept {
    try {
        for (const auto& [key, weak] : learning_cache()) {
            if (key.first == fs::path(dir) / "models-v1") {
                if (auto learning = weak.lock()) {
                    learning->clear();
                }
            }
        }
        for (auto* engine : model_engines()) {
            engine->invalidate_rank_cache(fs::path(dir));
        }
    } catch (...) {
    }
}
extern "C" __attribute__((visibility("default"))) void
framekeyboard_set_cjk_personalization_v1(CjkEngine* engine, const char* app, bool enabled) {
    static_cast<ModelEngine*>(engine)->set_personalization(app, enabled);
}
extern "C" __attribute__((visibility("default"))) void
framekeyboard_page_pinyin_v1(CjkEngine* engine, int direction) {
    static_cast<ModelEngine*>(engine)->page_pinyin(direction);
}
extern "C" __attribute__((visibility("default"))) bool
framekeyboard_zhuyin_table_pending_v1(const CjkEngine* engine) {
    return static_cast<const ModelEngine*>(engine)->zhuyin_table_pending();
}
extern "C" __attribute__((visibility("default"))) bool
framekeyboard_pinyin_page_unavailable_v1(CjkEngine* engine) {
    return static_cast<ModelEngine*>(engine)->page_unavailable();
}
extern "C" __attribute__((visibility("default"))) void
framekeyboard_move_pinyin_segment_v1(CjkEngine* engine, int direction, bool extend) {
    static_cast<ModelEngine*>(engine)->move_pinyin_segment(direction, extend);
}
extern "C" __attribute__((visibility("default"))) void
framekeyboard_retain_editor_prefix_v1(CjkEngine* engine, std::size_t limit) {
    static_cast<ModelEngine*>(engine)->retain_editor_prefix(limit);
}
extern "C" __attribute__((visibility("default"))) bool
framekeyboard_type_pinyin_swipe_v1(CjkEngine* engine, const char* word) {
    return static_cast<ModelEngine*>(engine)->type_swipe(word);
}
extern "C" __attribute__((visibility("default"))) bool
framekeyboard_set_candidate_list_v1(CjkEngine* engine, bool open) {
    return static_cast<ModelEngine*>(engine)->set_candidate_list(open);
}
extern "C" __attribute__((visibility("default"))) void framekeyboard_pinyin_tone_v1(CjkEngine* engine,
                                                                                    PinyinTone* result) {
    *result = static_cast<ModelEngine*>(engine)->pinyin_tone();
}
extern "C" __attribute__((visibility("default"))) bool
framekeyboard_select_pinyin_tone_v1(CjkEngine* engine, int value) {
    return static_cast<ModelEngine*>(engine)->select_pinyin_tone(value);
}
extern "C" __attribute__((visibility("default"))) void
framekeyboard_set_cjk_rank_policy_v1(CjkEngine* engine, bool enabled, bool paused) {
    static_cast<ModelEngine*>(engine)->set_rank_cache_enabled(enabled, paused);
}
extern "C" __attribute__((visibility("default"))) void
framekeyboard_set_cjk_rank_cache_v1(CjkEngine* engine, bool enabled) {
    if (auto* model = dynamic_cast<ModelEngine*>(engine)) {
        model->set_rank_cache_enabled(enabled);
    }
}
extern "C" __attribute__((visibility("default"))) void
framekeyboard_set_cjk_speculation_v1(CjkEngine* engine, unsigned mode) {
    if (auto* model = dynamic_cast<ModelEngine*>(engine)) {
        model->set_speculation_mode(mode);
    }
}
extern "C" __attribute__((visibility("default"))) void
framekeyboard_snapshot_cjk_learning_v1(CjkEngine* engine, std::function<void()>* action) {
    if (auto* model = dynamic_cast<ModelEngine*>(engine)) {
        *action = model->snapshot();
    }
}
extern "C" __attribute__((visibility("default"))) void
framekeyboard_snapshot_cjk_finished_learning_v1(CjkEngine* engine, std::function<void()>* action) {
    if (auto* model = dynamic_cast<ModelEngine*>(engine)) {
        *action = model->snapshot(true);
    }
}
} // namespace framekeyboard

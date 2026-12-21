#include "framekeyboard/cjk.hpp"
#include "cjk_engine.hpp"
#include "framekeyboard/localization.hpp"
#include "table_engine.hpp"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <dlfcn.h>
#include <filesystem>
#include <glib.h>
#include <map>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace framekeyboard {
namespace {
// A shell preview builds its own App, and engine, on a worker thread. Engines
// share process-wide state: the module map below, each module's loaded
// dictionaries and models. So
// every engine creation, call and destruction, on any thread, holds this one lock.
std::mutex& engine_mutex() {
    static std::mutex mutex;
    return mutex;
}
// An engine module's messages for the user come as keys; they go on as
// UiErrors, with their English for logs.
template <class Call> auto engine_call(Call&& call) {
    try {
        return call();
    } catch (const CjkMessage& message) {
        throw UiError(ui(message.what()));
    }
}
struct Module {
    std::string name;
    void* handle{};
    CreateCjkEngine create{};
    CreateLazyCjkEngine create_lazy{};
    RetainCjkModels retain_models{};
    PrepareCjkEngine prepare{};
    ReleasePreparedCjkEngine release{};
    SaveCjkLearning save{};
    SetCjkRankCache set_rank_cache{};
    SetCjkRankPolicy set_rank_policy{};
    SetCjkSpeculation set_speculation{};
    RetainEditorPrefix retain_editor_prefix{};
    TypePinyinSwipe type_pinyin_swipe{};
    MovePinyinSegment move_pinyin_segment{};
    SetCandidateList set_candidate_list{};
    PagePinyin page_pinyin{};
    PinyinPageUnavailable page_unavailable{};
    ZhuyinTablePending zhuyin_table_pending{};
    GetPinyinTone pinyin_tone{};
    SelectPinyinTone select_pinyin_tone{};
    SetCjkPersonalization set_personalization{};
    SnapshotCjkLearning snapshot{};
    SnapshotCjkLearning snapshot_finished{};
    ClearCjkLearning clear{};
    explicit Module(const std::string& module) : name(module) {
        const auto executable = std::filesystem::read_symlink("/proc/self/exe").parent_path();
        const auto filename = "framekeyboard-" + name + ".so";
        // Only load sibling modules, never working-directory or system-path
        // lookalikes. Development builds use engines/; packages use lib/.
        auto path = executable / "engines" / filename;
        if (!std::filesystem::exists(path)) {
            path = executable.parent_path() / "lib/framekeyboard" / filename;
        }
        handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!handle) {
            throw UiError(ui("ime.engine-unavailable", {{"engine", name}}));
        }
        create = reinterpret_cast<CreateCjkEngine>(dlsym(handle, "framekeyboard_create_cjk_v4"));
        if (!create) {
            dlclose(handle);
            throw UiError(ui("ime.engine-incompatible", {{"engine", name}}));
        }
        create_lazy =
            reinterpret_cast<CreateLazyCjkEngine>(dlsym(handle, "framekeyboard_create_lazy_cjk_v1"));
        retain_models =
            reinterpret_cast<RetainCjkModels>(dlsym(handle, "framekeyboard_retain_cjk_models_v1"));
        prepare = reinterpret_cast<PrepareCjkEngine>(dlsym(handle, "framekeyboard_prepare_cjk_v1"));
        release = reinterpret_cast<ReleasePreparedCjkEngine>(
            dlsym(handle, "framekeyboard_release_prepared_cjk_v1"));
        if (!release) {
            prepare = nullptr;
        }
        set_rank_cache =
            reinterpret_cast<SetCjkRankCache>(dlsym(handle, "framekeyboard_set_cjk_rank_cache_v1"));
        set_rank_policy =
            reinterpret_cast<SetCjkRankPolicy>(dlsym(handle, "framekeyboard_set_cjk_rank_policy_v1"));
        set_speculation =
            reinterpret_cast<SetCjkSpeculation>(dlsym(handle, "framekeyboard_set_cjk_speculation_v1"));
        retain_editor_prefix =
            reinterpret_cast<RetainEditorPrefix>(dlsym(handle, "framekeyboard_retain_editor_prefix_v1"));
        type_pinyin_swipe =
            reinterpret_cast<TypePinyinSwipe>(dlsym(handle, "framekeyboard_type_pinyin_swipe_v1"));
        move_pinyin_segment =
            reinterpret_cast<MovePinyinSegment>(dlsym(handle, "framekeyboard_move_pinyin_segment_v1"));
        set_candidate_list =
            reinterpret_cast<SetCandidateList>(dlsym(handle, "framekeyboard_set_candidate_list_v1"));
        page_pinyin =
            reinterpret_cast<PagePinyin>(dlsym(handle, "framekeyboard_page_pinyin_v1"));
        page_unavailable = reinterpret_cast<PinyinPageUnavailable>(
            dlsym(handle, "framekeyboard_pinyin_page_unavailable_v1"));
        zhuyin_table_pending =
            reinterpret_cast<ZhuyinTablePending>(dlsym(handle, "framekeyboard_zhuyin_table_pending_v1"));
        pinyin_tone = reinterpret_cast<GetPinyinTone>(dlsym(handle, "framekeyboard_pinyin_tone_v1"));
        select_pinyin_tone =
            reinterpret_cast<SelectPinyinTone>(dlsym(handle, "framekeyboard_select_pinyin_tone_v1"));
        set_personalization = reinterpret_cast<SetCjkPersonalization>(
            dlsym(handle, "framekeyboard_set_cjk_personalization_v1"));
        save = reinterpret_cast<SaveCjkLearning>(dlsym(handle, "framekeyboard_save_cjk_v1"));
        snapshot = reinterpret_cast<SnapshotCjkLearning>(
            dlsym(handle, "framekeyboard_snapshot_cjk_learning_v1"));
        snapshot_finished = reinterpret_cast<SnapshotCjkLearning>(
            dlsym(handle, "framekeyboard_snapshot_cjk_finished_learning_v1"));
        clear = reinterpret_cast<ClearCjkLearning>(dlsym(handle, "framekeyboard_clear_cjk_v1"));
    }
    ~Module() { dlclose(handle); }
};
// Each phonetic method has one retained engine; no legacy fallback is loaded.
std::string module_name(const std::string& method) {
    if (method == "korean-2set") {
        return "hangul";
    }
    const bool pinyin = method == "chinese-pinyin-simplified" || method == "chinese-pinyin-traditional";
    if (!pinyin && method != "chinese-zhuyin") {
        throw std::runtime_error("Unknown Chinese/Korean input method");
    }
    return "models";
}
// Applying a profile briefly keeps old and new contexts alive together.
// Share their module, then unload after its last context is destroyed.
std::map<std::string, std::weak_ptr<Module>>& modules() {
    static std::map<std::string, std::weak_ptr<Module>> loaded;
    return loaded;
}
std::shared_ptr<Module> load_module(const std::string& name) {
    auto& slot = modules()[name];
    auto module = slot.lock();
    if (!module) {
        module = std::make_shared<Module>(name);
        slot = module;
    }
    return module;
}
std::shared_ptr<Module> load(const std::string& method) {
    return load_module(module_name(method));
}
// An engine from the module. Any exception it throws becomes the app's own
// here, while the module is loaded: one of the module's types (a corrupt
// dictionary's) would outlive it once the State unwinding drops the
// module's last reference (R150).
CjkEngine* create_engine(const Module& module, const std::string& method,
                         const std::string& learning_dir, CjkComposer::ModelCache* cache) {
    if (cache && !module.create_lazy) {
        throw UiError(ui("ime.engine-incompatible", {{"engine", module.name}}));
    }
    try {
        if (cache) {
            return module.create_lazy(method.c_str(), learning_dir.c_str(), cache->loader,
                                      cache->lifetime);
        }
        return module.create(method.c_str(), learning_dir.c_str());
    } catch (const CjkMessage& message) {
        throw UiError(ui(message.what()));
    } catch (...) {
        throw UiError(ui("ime.engine-unavailable", {{"engine", module.name}}));
    }
}
// A module's data for the method, loaded before the engines' lock so a
// preview's engine holds up no typing (R140); create() then finds it loaded.
// The handle goes after the lock is released. Without one the module itself
// is kept: dropped here it would be unloaded and loaded again (R157).
std::shared_ptr<void> prepare_engine(const std::string& method,
                                     const std::filesystem::path& learning_dir) {
    std::shared_ptr<Module> module;
    {
        std::lock_guard lock(engine_mutex());
        try {
            module = load(method);
        } catch (const std::exception&) {
            return {}; // Creating the engine reports it.
        }
    }
    void* prepared = module->prepare ? module->prepare(method.c_str(), learning_dir.c_str()) : nullptr;
    if (!prepared) {
        return {module, nullptr};
    }
    return {prepared, [module](void* handle) { module->release(handle); }};
}
} // namespace
struct CjkComposer::State {
    TableEngine* table_engine{}; // Built-in table only; no module ABI change.
    std::shared_ptr<Module> module;
    std::unique_ptr<CjkEngine> engine; // Reverse destruction keeps module code alive.
    std::string name = "table";
    std::optional<bool> rank_cache_enabled;
    bool ranking_paused{};
    std::optional<bool> personalization_enabled;
    std::string personalization_app;
    std::atomic<unsigned> speculation_mode{0};
    // A table method's table comes loaded (TableEngine::load()).
    State(const std::string& method, const std::filesystem::path& learning_dir,
          std::shared_ptr<const TableEngine::Table> table, CjkComposer::ModelCache* cache) {
        if (table) {
            const auto input_table = table_for(method);
            engine = std::make_unique<TableEngine>(std::move(table), input_table->max_keys,
                                                   input_table->continues);
            table_engine = static_cast<TableEngine*>(engine.get());
            return;
        }
        module = load(method);
        name = module->name;
        if (cache) {
            cache->module = module;
        }
        engine.reset(create_engine(*module, method, learning_dir.string(), cache));
        if (!engine) {
            throw std::runtime_error("Could not create composition engine");
        }
    }
};
struct CjkLearning::State {
    // Destruction order keeps the module loaded until its closure and engine
    // data have gone, including when a canceled commit was their last owner.
    std::shared_ptr<Module> module;
    std::function<void()> action;
};
CjkLearning::CjkLearning(std::unique_ptr<State> state) : state_(std::move(state)) {
}
CjkLearning::~CjkLearning() {
    std::lock_guard lock(engine_mutex());
    state_.reset();
}
bool CjkLearning::confirm() noexcept {
    std::lock_guard lock(engine_mutex());
    if (!state_->action) {
        return false;
    }
    auto action = std::exchange(state_->action, {});
    try {
        action();
        return true;
    } catch (...) {
        // A module-owned exception must die while its module is pinned.
        // Final observation can run during App destruction and never throws.
        return false;
    }
}
std::unique_ptr<CjkLearning> CjkComposer::snapshot_learning() {
    return snapshot_learning(false);
}
std::unique_ptr<CjkLearning> CjkComposer::snapshot_finished_learning() {
    return snapshot_learning(true);
}
std::unique_ptr<CjkLearning> CjkComposer::snapshot_learning(bool finished) {
    std::lock_guard lock(engine_mutex());
    if (!state_->module) {
        return {};
    }
    const auto hook = finished ? state_->module->snapshot_finished : state_->module->snapshot;
    if (!hook) {
        return {};
    }
    std::function<void()> action;
    try {
        hook(state_->engine.get(), &action);
    } catch (...) {
        return {}; // Reject optional learning while its module still owns the exception.
    }
    if (!action) {
        return {};
    }
    auto snapshot = std::make_unique<CjkLearning::State>();
    snapshot->module = state_->module;
    snapshot->action = std::move(action);
    return std::unique_ptr<CjkLearning>(new CjkLearning(std::move(snapshot)));
}
void CjkComposer::save_learning() {
    std::lock_guard lock(engine_mutex());
    for (const auto& [name, weak] : modules()) {
        if (const auto module = weak.lock(); module && module->save) {
            module->save();
        }
    }
}
void CjkComposer::clear_learning(const std::filesystem::path& learning_dir) {
    std::lock_guard lock(engine_mutex());
    for (const auto& [name, weak] : modules()) {
        if (const auto module = weak.lock(); module && module->clear) {
            module->clear(learning_dir.c_str());
        }
    }
}
bool CjkComposer::supported(const std::string& method) {
    std::lock_guard lock(engine_mutex());
    if (const auto table = table_for(method)) {
        return TableEngine::available(table->path);
    }
    try {
        return static_cast<bool>(load(method));
    } catch (const std::exception&) {
        return false;
    }
}
CjkComposer::CjkComposer(const std::string& method, const std::filesystem::path& learning_dir,
                         ModelCache* cache)
    : state_([&] {
          // Reading a whole table or dictionary takes a moment: it happens
          // before the engines' lock, so a preview loading one holds up no
          // typing. Declared before the lock, prepared data outlives it.
          std::shared_ptr<const TableEngine::Table> table;
          std::shared_ptr<void> prepared;
          if (const auto input_table = table_for(method)) {
              table = TableEngine::load(input_table->path);
          } else if (!cache) {
              prepared = prepare_engine(method, learning_dir);
          }
          std::lock_guard lock(engine_mutex());
          try {
              return std::make_unique<State>(method, learning_dir, std::move(table), cache);
          } catch (...) {
              // Its last reference may unload the module: under the lock.
              prepared.reset();
              throw;
          }
      }()),
      phonetic_keys_(method == "chinese-zhuyin"), syllables_(method.starts_with("chinese-pinyin-")),
      traditional_phonetic_(phonetic_keys_ || method == "chinese-pinyin-traditional") {
}
void CjkComposer::ModelCache::retain(const std::set<std::string>& methods) {
    std::lock_guard lock(engine_mutex());
    if (module && loader) {
        if (auto retain_models = static_cast<Module*>(module.get())->retain_models) {
            retain_models(loader.get(), methods);
        }
    }
}
CjkComposer::~CjkComposer() {
    std::lock_guard lock(engine_mutex());
    state_.reset();
}
void CjkComposer::enable_background_ranking() {
    std::lock_guard lock(engine_mutex());
    if (state_->name == "models") {
        state_->engine->enable_background_ranking();
    }
}
void CjkComposer::set_rank_cache_enabled(bool enabled, bool paused) {
    if (!state_->module || (!state_->module->set_rank_policy && !state_->module->set_rank_cache)) {
        return;
    }
    std::lock_guard lock(engine_mutex());
    if (state_->rank_cache_enabled != enabled || state_->ranking_paused != paused) {
        if (state_->module->set_rank_policy) {
            state_->module->set_rank_policy(state_->engine.get(), enabled, paused);
        } else {
            state_->module->set_rank_cache(state_->engine.get(), enabled);
        }
        state_->rank_cache_enabled = enabled;
        state_->ranking_paused = paused;
    }
}
void CjkComposer::set_speculation_mode(unsigned mode) {
    mode = mode <= 2 ? mode : 0;
    // App polls field policy each tick. Unaffected methods and an unchanged
    // policy do not acquire the process-wide engine lock.
    if (!phonetic_keys_ || !state_->module || !state_->module->set_speculation ||
        state_->speculation_mode.load(std::memory_order_relaxed) == mode) {
        return;
    }
    std::lock_guard lock(engine_mutex());
    if (state_->speculation_mode.load(std::memory_order_relaxed) != mode) {
        state_->module->set_speculation(state_->engine.get(), mode);
        state_->speculation_mode.store(mode, std::memory_order_relaxed);
    }
}
bool CjkComposer::set_candidate_list(bool open) {
    if (!state_->module || !state_->module->set_candidate_list) {
        return false;
    }
    std::lock_guard lock(engine_mutex());
    return state_->module->set_candidate_list(state_->engine.get(), open);
}
bool CjkComposer::page_pinyin(int direction) {
    if (!syllables_ || !state_->module->page_pinyin) {
        return false;
    }
    std::lock_guard lock(engine_mutex());
    state_->module->page_pinyin(state_->engine.get(), direction);
    return true;
}
PinyinTone CjkComposer::pinyin_tone() const {
    PinyinTone result;
    if (traditional_phonetic_ && syllables_ && state_->module->pinyin_tone &&
        state_->module->select_pinyin_tone) {
        std::lock_guard lock(engine_mutex());
        state_->module->pinyin_tone(state_->engine.get(), &result);
    }
    return result;
}
bool CjkComposer::select_pinyin_tone(int tone) {
    if (!traditional_phonetic_ || !syllables_ || tone < 0 || tone > 5 || !state_->module->pinyin_tone ||
        !state_->module->select_pinyin_tone) {
        return false;
    }
    std::lock_guard lock(engine_mutex());
    return state_->module->select_pinyin_tone(state_->engine.get(), tone);
}
bool CjkComposer::set_personalization(const std::string& app, bool enabled,
                                      CjkComposer::NumberedRow* previous_row) {
    if ((!syllables_ && !phonetic_keys_) || !state_->module || !state_->module->set_personalization) {
        return false;
    }
    std::lock_guard lock(engine_mutex());
    if (state_->personalization_enabled == enabled && state_->personalization_app == app) {
        return false;
    }
    // A number pressed during a page request belongs to the requested page,
    // not the compact row that's still on screen. Only bind settled choices.
    if (previous_row && !state_->engine->ranking_pending() &&
        (syllables_ || state_->engine->choosing())) {
        const auto choices = state_->engine->candidates();
        const auto selected = static_cast<size_t>(std::max(0, state_->engine->selected()));
        const auto page = selected / 5 * 5;
        previous_row->highlighted = selected - page;
        previous_row->zhuyin_chooser = phonetic_keys_;
        for (size_t i = page; i < std::min(page + 5, choices.size()); ++i) {
            previous_row->choices.push_back(choices[i]);
        }
    }
    state_->module->set_personalization(state_->engine.get(), app.c_str(), enabled);
    state_->personalization_enabled = enabled;
    state_->personalization_app = app;
    return true;
}
bool CjkComposer::poll_ranking(bool* page_unavailable) {
    std::lock_guard lock(engine_mutex());
    bool changed = false;
    try {
        changed = state_->name == "models" && state_->engine->poll_ranking();
    } catch (const CjkMessage& message) {
        throw UiError(ui(message.what(), {{"engine", state_->name}}));
    }
    if (page_unavailable) {
        *page_unavailable = changed && state_->module->page_unavailable &&
                            state_->module->page_unavailable(state_->engine.get());
    }
    return changed;
}
bool CjkComposer::ranking_pending() const {
    std::lock_guard lock(engine_mutex());
    return state_->name == "models" && state_->engine->ranking_pending();
}
bool CjkComposer::zhuyin_table_pending() const {
    if (!phonetic_keys_ || !state_->module->zhuyin_table_pending) {
        return false;
    }
    std::lock_guard lock(engine_mutex());
    return state_->module->zhuyin_table_pending(state_->engine.get());
}
bool CjkComposer::reading_full() const {
    std::lock_guard lock(engine_mutex());
    return state_->name == "models" && state_->engine->reading_full();
}
void CjkComposer::settle_ranking() {
    std::lock_guard lock(engine_mutex());
    if (state_->name == "models") {
        engine_call([&] { state_->engine->settle_ranking(); });
    }
}
void CjkComposer::type(char key, std::size_t hangul_limit) {
    std::lock_guard lock(engine_mutex());
    if (state_->engine) {
        if (state_->name == "hangul") {
            const auto finished = state_->engine->finished();
            if (finished.size() >= hangul_limit &&
                static_cast<std::size_t>(g_utf8_strlen(finished.c_str(), -1)) >= hangul_limit) {
                throw UiError(ui("ime.commit-first"));
            }
        }
        engine_call([&] { state_->engine->type(key); });
    }
}
bool CjkComposer::type_pinyin_swipe(const char* word) {
    std::lock_guard lock(engine_mutex());
    if (!syllables_ || !state_->module || !state_->module->type_pinyin_swipe) {
        throw UiError(ui("ime.engine-incompatible", {{"engine", state_->name}}));
    }
    return engine_call([&] { return state_->module->type_pinyin_swipe(state_->engine.get(), word); });
}
void CjkComposer::move_pinyin_segment(int direction, bool extend) {
    std::lock_guard lock(engine_mutex());
    if (syllables_ && state_->module && state_->module->move_pinyin_segment) {
        engine_call(
            [&] { state_->module->move_pinyin_segment(state_->engine.get(), direction, extend); });
    }
}
void CjkComposer::backspace() {
    std::lock_guard lock(engine_mutex());
    state_->engine->backspace();
}
void CjkComposer::cancel() {
    std::lock_guard lock(engine_mutex());
    state_->engine->cancel();
}
void CjkComposer::cycle(int direction) {
    std::lock_guard lock(engine_mutex());
    if (state_->engine) {
        state_->engine->cycle(direction);
    }
}
void CjkComposer::choose(int index) {
    std::lock_guard lock(engine_mutex());
    if (state_->engine) {
        state_->engine->choose(index);
    }
}
std::string CjkComposer::preedit() const {
    std::lock_guard lock(engine_mutex());
    return state_->engine->preedit();
}
std::string CjkComposer::text() const {
    std::lock_guard lock(engine_mutex());
    return state_->engine->text();
}
std::vector<std::string> CjkComposer::candidates() const {
    std::lock_guard lock(engine_mutex());
    return state_->engine ? state_->engine->candidates() : std::vector<std::string>{};
}
int CjkComposer::selected() const {
    std::lock_guard lock(engine_mutex());
    return state_->engine ? state_->engine->selected() : 0;
}
bool CjkComposer::empty() const {
    std::lock_guard lock(engine_mutex());
    return state_->engine->empty();
}
bool CjkComposer::has_reading() const {
    std::lock_guard lock(engine_mutex());
    return state_->engine->has_reading();
}
bool CjkComposer::chinese() const {
    std::lock_guard lock(engine_mutex());
    return state_->engine && state_->engine->chinese();
}
std::string CjkComposer::finished() const {
    std::lock_guard lock(engine_mutex());
    return state_->engine ? state_->engine->finished() : std::string{};
}
void CjkComposer::retain_editor_prefix(std::size_t limit) {
    std::lock_guard lock(engine_mutex());
    if (state_->table_engine) {
        state_->table_engine->retain_editor_prefix(limit);
    } else if (state_->module && state_->module->retain_editor_prefix) {
        state_->module->retain_editor_prefix(state_->engine.get(), limit);
    }
}
void CjkComposer::drop_finished() {
    std::lock_guard lock(engine_mutex());
    if (state_->engine) {
        state_->engine->drop_finished();
    }
}
void CjkComposer::cancel_open() {
    std::lock_guard lock(engine_mutex());
    state_->engine->cancel_open();
}
void CjkComposer::committed(bool learn) {
    std::lock_guard lock(engine_mutex());
    if (state_->engine) {
        state_->engine->committed(learn);
    }
}
bool CjkComposer::table_context_enabled() const {
    std::lock_guard lock(engine_mutex());
    return state_->table_engine ? state_->table_engine->context_enabled()
                                : state_->engine->context_enabled();
}
void CjkComposer::set_table_context(const std::string& previous) {
    std::lock_guard lock(engine_mutex());
    if (state_->table_engine) {
        state_->table_engine->set_context(previous);
    } else {
        state_->engine->set_context(previous);
    }
}
void CjkComposer::clear_table_context() {
    std::lock_guard lock(engine_mutex());
    if (state_->table_engine) {
        state_->table_engine->clear_context();
    } else {
        state_->engine->clear_context();
    }
}
bool CjkComposer::takes_space() const {
    std::lock_guard lock(engine_mutex());
    return state_->engine && state_->engine->takes_space();
}
void CjkComposer::as_typed() {
    std::lock_guard lock(engine_mutex());
    if (state_->engine) {
        state_->engine->as_typed();
    }
}
bool CjkComposer::has_cursor() const {
    std::lock_guard lock(engine_mutex());
    return state_->engine && state_->engine->has_cursor();
}
void CjkComposer::move(int syllables) {
    std::lock_guard lock(engine_mutex());
    if (state_->engine) {
        state_->engine->move(syllables);
    }
}
void CjkComposer::delete_forward() {
    std::lock_guard lock(engine_mutex());
    if (state_->engine) {
        state_->engine->delete_forward();
    }
}
bool CjkComposer::choosing() const {
    std::lock_guard lock(engine_mutex());
    return state_->engine && state_->engine->choosing();
}
void CjkComposer::set_choosing(bool choosing) {
    std::lock_guard lock(engine_mutex());
    if (state_->engine) {
        state_->engine->set_choosing(choosing);
    }
}
bool CjkComposer::insert_symbol(char symbol, const std::string& text) {
    std::lock_guard lock(engine_mutex());
    const bool inserted =
        state_->engine && engine_call([&] { return state_->engine->insert_symbol(symbol, text); });
    return inserted;
}
std::optional<CjkComposer::Highlight> CjkComposer::highlight() const {
    std::lock_guard lock(engine_mutex());
    Highlight shown;
    if (state_->engine && state_->engine->highlight(shown.begin, shown.end, shown.caret)) {
        return shown;
    }
    return std::nullopt;
}
const std::string& CjkComposer::engine() const {
    return state_->name;
}
bool CjkComposer::phonetic_keys() const {
    return phonetic_keys_;
}
bool CjkComposer::syllables() const {
    return syllables_;
}
} // namespace framekeyboard

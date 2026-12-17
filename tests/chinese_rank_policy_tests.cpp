#include "../src/chinese_model_cache.hpp"
#include "../src/chinese_rank_worker.hpp"
#include "../src/cjk_engine.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <dlfcn.h>
#include <filesystem>
#include <iostream>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
using namespace framekeyboard;
namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}
void type(CjkEngine& engine, const std::string& keys) {
    for (char key : keys) {
        engine.type(key);
    }
}
void check_menu(CreateCjkEngine create, SetCandidateList list, SetCjkRankCache policy,
                const char* method, const char* keys) {
    std::unique_ptr<CjkEngine> engine(create(method, ""));
    engine->enable_background_ranking();
    type(*engine, keys);
    engine->settle_ranking();
    const auto first = engine->candidates();
    engine->clear_context();
    require(first.size() == 5 && list(engine.get(), false), "compact row offers expansion");
    policy(engine.get(), false);
    policy(engine.get(), true);
    require(list(engine.get(), false) && engine->candidates() == first && !engine->ranking_pending(),
            "retiring the cache keeps the settled menu and its expansion affordance together");
    require(list(engine.get(), true) && engine->candidates() == first && !engine->ranking_pending(),
            "the first five stay selectable while the extra choices are pending");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (!engine->poll_ranking() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto full = engine->candidates();
    require(full.size() == 50 && std::equal(first.begin(), first.end(), full.begin()) &&
                std::set<std::string>(full.begin(), full.end()).size() == full.size(),
            "expanded menu appends distinct choices in rank order");
    engine->cycle(49);
    require(engine->selected() == 49, "all pages are reachable");
    list(engine.get(), false);
    require(engine->selected() == 0 && engine->candidates() == first,
            "collapse restores the initial page");
    list(engine.get(), true);
    require(engine->candidates() == full, "reopening reuses the completed expansion");
    engine->set_context("前文");
    require(engine->candidates() == full, "a late acknowledgement preserves all displayed choices");
    engine->choose(49);
    engine->settle_ranking();
    require(engine->text() == full.back(), "the fiftieth choice selects the displayed text");
    engine->cancel();
    type(*engine, keys);
    engine->settle_ranking();
    list(engine.get(), true);
    list(engine.get(), false);
    engine->cancel();
    require(!engine->poll_ranking() && engine->empty() && engine->candidates().empty(),
            "a cancelled expansion cannot restore the menu");
    if (engine->has_cursor()) {
        type(*engine, "g4");
        engine->settle_ranking();
        require(engine->insert_symbol('<', "，"), "split Zhuyin reading into two runs");
        type(*engine, "g4");
        engine->move(-2);
        require(engine->ranking_pending() && !list(engine.get(), true),
                "expansion cannot take the worker away from the unfinished second run");
        engine->settle_ranking();
        require(!engine->ranking_pending() && list(engine.get(), true),
                "the edited syllable offers expansion after the whole reading settles");
    }
}
void check_chat(CreateCjkEngine create, SetCandidateList list, bool tw) {
    std::unique_ptr<CjkEngine> e(
        create(tw ? "chinese-pinyin-traditional" : "chinese-pinyin-simplified", ""));
    e->enable_background_ranking();
    auto query = [&](const char* keys, const char* context = "") {
        e->cancel();
        e->set_context(context);
        type(*e, keys);
        e->settle_ranking();
        return e->candidates();
    };
    for (auto [keys, expected] : {std::pair{"nh", "你好"},
                                  {"nih", "你好"},
                                  {"nhao", "你好"},
                                  {"nzne", tw ? "你在哪兒" : "你在哪儿"},
                                  {"dwyx", "等我一下"},
                                  {"dengwyx", "等我一下"},
                                  {"sd", "稍等"},
                                  {"zb", "走吧"},
                                  {"xx", tw ? "下線" : "下线"},
                                  {"zlyj", tw ? "再來一局" : "再来一局"}}) {
        const auto row = query(keys);
        const auto it = std::find(row.begin(), row.end(), expected);
        require(it != row.end() && row.size() <= 5, "initials or mixed input offers the whole phrase");
        e->choose(static_cast<int>(it - row.begin()));
        require(!e->has_reading() && e->text() == expected, "choice consumes the full shortcut");
        e->backspace();
        e->settle_ranking();
        require(e->candidates() == row, "backspace restores the original keys");
        e->as_typed();
        require(e->text() == keys, "literal Enter keeps the original spelling");
    }
    const auto typo = query("nihap");
    require(typo.size() == 5 && typo[1] == "你好" && e->text() != "你好",
            "neighbour suggestion never silently replaces input");
    require(list(e.get(), true), "mistap does not hide remaining alternatives");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!e->poll_ranking() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto expanded = e->candidates();
    require(expanded.size() > 5 && expanded.size() <= 50 &&
                std::equal(typo.begin(), typo.end(), expanded.begin()),
            "expansion preserves the offer");
    e->choose(1);
    require(e->text() == "你好" && !e->has_reading(), "correction consumes stray letter");
    for (auto keys : {"nihaq", "nihai", "n'h", "gg"}) {
        const auto row = query(keys);
        require(std::find(row.begin(), row.end(), "你好") == row.end(),
                "respect non-neighbours, legal syllables and separators");
    }
    const auto mic = tw ? "開麥了嗎" : "开麦了吗";
    require(query("kmlm").at(0) == mic && query("kmlm", "商品价格").at(0) != mic,
            "ambiguous initials use the current context without changing the literal keys");
    const auto neutral = query("kaimailema");
    require(neutral.size() == 5 && neutral[1] == mic, "neutral context offers mic behind sale");
    require(query("kaimailema", "队友语音").at(0) == mic, "game context prefers mic");
    require(query("kaimailema", "游戏发售").at(0) != mic, "sale context wins over game cue");
}
void check_loader() {
    using namespace std::chrono_literals;
    using Cache = ChineseModelCache<std::string>;
    static std::atomic<int> started{}, active{}, peak{};
    static std::atomic<bool> proceed{};
    const auto load = [](const std::string& method) -> std::shared_ptr<std::string> {
        ++started;
        peak.store(std::max(peak.load(), ++active));
        const auto until = Cache::Clock::now() + 3s;
        while (!proceed && Cache::Clock::now() < until) {
            std::this_thread::sleep_for(1ms);
        }
        --active;
        if (method == "bad") {
            throw std::runtime_error("unavailable");
        }
        return std::make_shared<std::string>(method);
    };
    Cache cache(load, 80ms);
    const auto wait = [](auto ready) {
        const auto until = Cache::Clock::now() + 5s;
        while (!ready()) {
            require(Cache::Clock::now() < until, "loader did not settle");
            std::this_thread::sleep_for(1ms);
        }
    };
    require(!cache.request("one"), "a cold request returns without waiting");
    wait([] { return started.load() > 0; });
    require(!cache.request("one") && !cache.request("two"), "cold requests coalesce");
    std::shared_ptr<std::string> empty;
    cache.release("two", empty);
    require(!cache.request("three"), "switch while loading");
    proceed = true;
    std::shared_ptr<std::string> lease;
    wait([&] {
        lease = cache.request("three");
        return bool(lease);
    });
    require(*lease == "three" && started == 2 && peak == 1,
            "load only the last queued layout, serially");
    std::weak_ptr<std::string> previous = lease;
    cache.release("three", lease);
    lease = cache.request("three");
    require(lease && previous.lock() == lease, "rapid switch reuses the model");
    std::this_thread::sleep_for(120ms);
    require(started == 2 && !previous.expired(), "a live reading retains its model");
    cache.release("three", lease);
    wait([&] { return previous.expired(); });
    require(!cache.request("three"), "eviction needs no UI tick and the next input reloads");
    wait([&] {
        lease = cache.request("three");
        return bool(lease);
    });
    cache.release("three", lease);
    wait([&] {
        try {
            (void)cache.request("bad");
            return false;
        } catch (const std::runtime_error&) {
            return true;
        }
    });
    require(!cache.request("one"), "a failed job does not poison the next load");
    wait([&] {
        lease = cache.request("one");
        return bool(lease);
    });
    cache.release("one", lease);

    // The ordinary five-minute lifetime must not delay an explicit removal.
    Cache configured(load);
    const auto loaded = [&](const std::string& method) {
        wait([&] {
            lease = configured.request(method);
            return bool(lease);
        });
        std::weak_ptr<std::string> model = lease;
        configured.release(method, lease);
        return model;
    };
    auto pinyin = loaded("chinese-pinyin-traditional");
    auto zhuyin = loaded("chinese-zhuyin");
    configured.retain({"chinese-zhuyin"});
    wait([&] { return pinyin.expired(); });
    require(!zhuyin.expired(), "removing Pinyin keeps configured Zhuyin warm");
    configured.retain({});
    wait([&] { return zhuyin.expired(); });

    proceed = false;
    const int before = started;
    require(!configured.request("cold"), "starting a cold load");
    wait([&] { return started > before; });
    require(!configured.request("queued"), "another method waits behind the cold load");
    configured.retain({});
    proceed = true;
    // A subsequent load is also a barrier for the removed in-flight result.
    auto kept = loaded("kept");
    require(started == before + 2 && !kept.expired(), "removed queued model never loaded");
    require(!configured.request("cold"), "a removed in-flight model did not reappear");
    configured.retain({});
}
} // namespace
int main(int argc, char** argv) {
    try {
        check_loader();
        {
            ChineseRankWorker worker;
            try {
                (void)worker.lookup("menu",
                                    [](std::stop_token) { return ChineseModel::Menu{{"shown"}}; });
            } catch (const ChineseRankWorker::Pending&) {
            }
            require(worker.take(true), "foreground result is delivered first");
            std::atomic<bool> entered = false, stopped = false;
            require(worker.prefetch([&](std::stop_token stop) {
                entered = true;
                while (!stop.stop_requested()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                stopped = true;
            }),
                    "idle work is accepted without a foreground request");
            for (int i = 0; i < 1000 && !entered; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            require(entered && !worker.take(false) &&
                        worker.lookup("menu", {}).choices == std::vector<std::string>{"shown"},
                    "idle work never publishes or replaces the cached visible menu");
            try {
                (void)worker.lookup("new",
                                    [](std::stop_token) { return ChineseModel::Menu{{"current"}}; });
            } catch (const ChineseRankWorker::Pending&) {
            }
            require(worker.take(true) && stopped &&
                        worker.lookup("new", {}).choices == std::vector<std::string>{"current"},
                    "new input cancels idle work and delivers only its own answer");
        }
        require(argc == 1 || argc == 2, "Expected an optional model module path");
        const auto path = argc == 2 ? std::filesystem::path(argv[1])
                                    : std::filesystem::read_symlink("/proc/self/exe").parent_path() /
                                          "engines/framekeyboard-models.so";
        void* module = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        require(module != nullptr, "model module can be loaded");
        auto factory = reinterpret_cast<CreateCjkEngine>(dlsym(module, "framekeyboard_create_cjk_v4"));
        auto policy =
            reinterpret_cast<SetCjkRankCache>(dlsym(module, "framekeyboard_set_cjk_rank_cache_v1"));
        require(factory && policy, "the model module exposes the optional transient-cache policy");
        require(dlsym(module, "framekeyboard_retain_cjk_models_v1") != nullptr,
                "the model module can retire removed languages");
        auto list =
            reinterpret_cast<SetCandidateList>(dlsym(module, "framekeyboard_set_candidate_list_v1"));
        require(list, "model module exposes candidate expansion");
        check_chat(factory, list, false);
        check_chat(factory, list, true);
        {
            std::unique_ptr<CjkEngine> zh(factory("chinese-zhuyin", ""));
            zh->set_context("隊友語音");
            type(*zh, "d9 a94xk7a87");
            require(zh->text() == "開麥了嗎", "tone-compatible gaming phrase in Zhuyin");
        }
        check_menu(factory, list, policy, "chinese-pinyin-simplified", "shijie");
        check_menu(factory, list, policy, "chinese-pinyin-traditional", "shijie");
        check_menu(factory, list, policy, "chinese-zhuyin", "g4ru,4");
        {
            setenv("FRAMEKEYBOARD_PINYIN_SEARCH", "reference", 1);
            std::unique_ptr<CjkEngine> reference(factory("chinese-pinyin-simplified", ""));
            policy(reference.get(), false);
            type(*reference, "nihao");
            require(reference->candidates() ==
                        std::vector<std::string>{"你好", "你号", "你耗", "你豪", "你毫"},
                    "cache policy does not change the selectable release path");
            unsetenv("FRAMEKEYBOARD_PINYIN_SEARCH");
            std::unique_ptr<CjkEngine> baseline(factory("chinese-pinyin-simplified", ""));
            baseline->enable_background_ranking();
            policy(baseline.get(), false);
            std::string full;
            for (int i = 0; i < 14; ++i) {
                full += "zhong";
            }
            full += "ni";
            require(full.size() == 72, "overflow fixture fills the keyboard reading bound");
            type(*baseline, full);
            baseline->settle_ranking();
            const auto shown = baseline->text();
            baseline->type('s');
            const auto front = baseline->finished();
            require(!front.empty() && shown.starts_with(front),
                    "overflow freezes only a prefix of its settled displayed answer");
            std::unique_ptr<CjkEngine> pending(factory("chinese-pinyin-simplified", ""));
            pending->enable_background_ranking();
            policy(pending.get(), false);
            type(*pending, full);
            require(pending->reading_full() && pending->ranking_pending(),
                    "the full reading is still awaiting its own answer");
            pending->type('s');
            require(pending->finished() == front,
                    "disabled-cache overflow preserves its pending converted front");
            const auto preserved = pending->finished();
            pending->cancel_open();
            require(pending->text() == preserved,
                    "cancelling the new tail keeps undelivered front text");
            pending->cancel();
            type(*pending, std::string(full.size(), 'z'));
            const auto rejected = pending->preedit();
            bool refused = false;
            try {
                pending->type('z');
            } catch (const CjkMessage&) {
                refused = true;
            }
            require(refused && pending->preedit() == rejected && pending->finished().empty(),
                    "an unconvertible overflow refuses the new edit without losing the reading");
            pending->cancel();
            type(*pending, "nihao");
            policy(pending.get(), true);
            pending->settle_ranking();
            require(!pending->candidates().empty(),
                    "policy changes discard old requests and recover current ranking");
            const auto* configured = std::getenv("FRAMEKEYBOARD_ZHUYIN_SEARCH");
            const bool had_override = configured != nullptr;
            const std::string saved_override = configured ? configured : "";
            setenv("FRAMEKEYBOARD_ZHUYIN_SEARCH", "reference", 1);
            std::unique_ptr<CjkEngine> tw_reference(factory("chinese-zhuyin", ""));
            policy(tw_reference.get(), false);
            type(*tw_reference, "su3cl3");
            require(tw_reference->candidates() ==
                        std::vector<std::string>{"你好", "妳好", "擬好", "你郝", "妳郝"},
                    "the explicit TW reference keeps its complete release candidate order");
            unsetenv("FRAMEKEYBOARD_ZHUYIN_SEARCH");
            std::unique_ptr<CjkEngine> tw(factory("chinese-zhuyin", ""));
            policy(tw.get(), false);
            type(*tw, "su3cl3");
            const auto cold = tw->candidates();
            require(!cold.empty() && cold.front() == "你好" && cold.size() <= 5,
                    "default Zhuyin produces a bounded cold native menu");
            policy(tw.get(), true);
            tw->cancel();
            type(*tw, "su3cl3");
            require(tw->candidates() == cold,
                    "Zhuyin cache policy preserves its own cold native candidate order");
            tw->enable_background_ranking();
            policy(tw.get(), false);
            for (const auto keys : {"su3", "su3c"}) {
                tw->cancel();
                type(*tw, keys);
                tw->settle_ranking();
                const auto expected = tw->text();
                tw->cancel();
                type(*tw, keys);
                tw->delete_forward();
                require(tw->ranking_pending(), "no-op Delete leaves the private conversion pending");
                tw->settle_ranking();
                require(!expected.empty() && tw->text() == expected,
                        "no-op Delete preserves completed syllables with or without an open body");
            }
            policy(tw.get(), true);
            tw->cancel();
            for (int i = 0; i < 20; ++i) {
                type(*tw, "8 ");
            }
            tw->settle_ranking();
            const auto sealed = tw->candidates();
            tw->type('c');
            tw->backspace();
            require(!sealed.empty() && !tw->ranking_pending() && tw->candidates() == sealed,
                    "removing just an open body keeps the sealed Zhuyin answer immediately");
            tw->backspace();
            require(tw->ranking_pending(), "removing a sealed syllable requires its own answer");
            if (had_override) {
                setenv("FRAMEKEYBOARD_ZHUYIN_SEARCH", saved_override.c_str(), 1);
            } else {
                unsetenv("FRAMEKEYBOARD_ZHUYIN_SEARCH");
            }
        }
        dlclose(module);
        std::cout << "Chinese cache policy, pending overflow and reference compatibility passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

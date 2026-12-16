#include "../src/chinese_model.hpp"
#include <chrono>
#include <filesystem>
#include <future>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
using framekeyboard::ChineseModel;
namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}
void budget(const std::shared_ptr<ChineseModel::Session>& session) {
    const auto stats = session->stats();
    require(stats.bytes <= 32u * 1024u * 1024u && stats.rows == 0,
            "the retained frontier and root fit 32 MiB without a second row memo");
}
std::string repeat(const std::string& text, int times) {
    std::string result;
    for (int i = 0; i < times; ++i) {
        result += text;
    }
    return result;
}
} // namespace
int main(int argc, char** argv) {
    try {
        require(argc == 1 || argc == 2, "Expected an optional TW pack path");
        const auto pack = argc == 2 ? std::filesystem::path(argv[1])
                                    : std::filesystem::read_symlink("/proc/self/exe").parent_path() /
                                          "engines/chinese/zh-tw-15m.v1.q8_0";
        ChineseModel cold(pack, true, ChineseModel::Search::FrontierZhuyin);
        ChineseModel frontier(pack, true, ChineseModel::Search::FrontierZhuyin);
        auto session = frontier.create_session();
        require(session != nullptr, "frontier search owns an explicit composition session");
        const std::vector<std::string> sounds{"ㄋㄧˇ", "ㄏㄠˇ", "ㄇㄚ˙", "ㄓㄨㄥ", "ㄍㄨㄛˊ", "ㄖㄣˊ"};
        const std::string context = "剛剛我說";
        for (std::size_t end = 1; end <= sounds.size(); ++end) {
            const std::vector<std::string> prefix(sounds.begin(), sounds.begin() + end);
            const auto expected = cold.zhuyin(prefix, context);
            require(!expected.empty() && frontier.zhuyin(prefix, context, {}, session) == expected,
                    "extending the saved pre-rerank beam exactly matches a cold 128/cut12 decode");
            budget(session);
            if (end == 1) {
                require(session->stats().frontier_depth == 1,
                        "the first completed sound captures its original guided frontier");
            }
        }
        require(session->stats().frontier_hits > 0,
                "successive complete syllables actually reuse a saved frontier");
        const auto expected = cold.zhuyin(sounds, context);
        require(frontier.zhuyin(sounds, context, {}, session) == expected,
                "repeating a reading reranks its original beam without reusing final phrase evidence");
        auto other = frontier.create_session();
        require(other->stats().bytes == 0 && frontier.zhuyin(sounds, context, {}, other) == expected &&
                    other->stats().frontier_hits == 0,
                "a different composer never inherits the first composer's frontier");
        require(frontier.zhuyin(sounds, "另一個欄位", {}, other) == cold.zhuyin(sounds, "另一個欄位") &&
                    frontier.zhuyin(sounds, context, {}, session) == expected,
                "interleaved composers restore the correct BOS/context scratch before using ancestry");
        const std::vector<std::string> changed{"ㄋㄧˊ", "ㄏㄠˇ"};
        const auto hits = session->stats().frontier_hits;
        require(frontier.zhuyin(changed, context, {}, session) == cold.zhuyin(changed, context) &&
                    session->stats().frontier_hits == hits,
                "a changed tone cannot extend an old sound path");
        require(frontier.zhuyin({"ㄋㄧˇ"}, context, {}, session) == cold.zhuyin({"ㄋㄧˇ"}, context),
                "a shorter edited reading recomputes its original prefix");
        // Unknown context characters can have the same UNK token IDs. Literal
        // truncated context still has to match before a frontier is reused.
        (void)frontier.zhuyin(sounds, "🛼", {}, session);
        const auto unknown_hits = session->stats().frontier_hits;
        require(frontier.zhuyin(sounds, "🪿", {}, session) == cold.zhuyin(sounds, "🪿") &&
                    session->stats().frontier_hits == unknown_hits,
                "literal context identity is checked in addition to the model's head token IDs");

        // Keep the initial branching histories alive with an unambiguous
        // tail. Repeating just the opening cycle fits the smaller 15M cache
        // entries and would no longer exercise the real 32 MiB limit.
        const std::vector<std::string> cycle{"ㄑㄧㄥ", "ㄓㄨˋ", "ㄧˋ", "ㄨㄛˇ", "ㄒㄧˇ", "ㄏㄨㄢ"};
        auto oversized = cycle;
        oversized.resize(30, "ㄅㄞˊ");
        session->invalidate();
        require(frontier.zhuyin(cycle, "", {}, session) == cold.zhuyin(cycle, ""),
                "save a fitting six-syllable checkpoint before an oversized request");
        const auto fitting = session->stats();
        require(fitting.frontier_depth == cycle.size() && fitting.bytes > 0,
                "the capacity regression begins with a real charged checkpoint");
        for (const auto count : {28u, 30u}) {
            const std::vector<std::string> input(oversized.begin(), oversized.begin() + count);
            const auto before = session->stats();
            require(frontier.zhuyin(input, "", {}, session) == cold.zhuyin(input, ""),
                    "an oversized replacement preserves the whole ordered cold menu");
            const auto after = session->stats();
            require(after.frontier_depth >= fitting.frontier_depth && after.frontier_depth < count &&
                        after.bytes > 0 && after.frontier_hits > before.frontier_hits,
                    "an oversized snapshot keeps a fitting prefix, including intermediate progress");
            budget(session);
        }
        const auto retained_hits = session->stats().frontier_hits;
        auto edited_oversized = oversized;
        edited_oversized.front() = "ㄑㄧㄥˊ";
        require(frontier.zhuyin(edited_oversized, "", {}, session) ==
                        cold.zhuyin(edited_oversized, "") &&
                    session->stats().frontier_hits == retained_hits,
                "an edit inside a retained older prefix cannot reuse that snapshot");
        budget(session);
        session->invalidate();
        (void)frontier.zhuyin(cycle, "", {}, session);
        const auto context_hits = session->stats().frontier_hits;
        require(frontier.zhuyin(oversized, "不同欄位", {}, session) ==
                        cold.zhuyin(oversized, "不同欄位") &&
                    session->stats().frontier_hits == context_hits,
                "a changed context rejects the retained snapshot before a large request");
        budget(session);
        auto no_fitting = frontier.create_session();
        require(frontier.zhuyin(oversized, "", {}, no_fitting) == cold.zhuyin(oversized, "") &&
                    no_fitting->stats().frontier_depth > 0 &&
                    no_fitting->stats().frontier_depth < oversized.size() &&
                    no_fitting->stats().bytes > 0,
                "an oversized first decode retains its bounded intermediate checkpoint and root");
        budget(no_fitting);
        auto interrupted = frontier.create_session();
        const std::vector<std::string> rebuilding(30, "ㄚ");
        std::stop_source replacement;
        auto rebuilding_work = std::async(std::launch::async, [&] {
            return frontier.zhuyin(rebuilding, "", replacement.get_token(), interrupted);
        });
        for (int i = 0;
             i < 10000 && interrupted->stats().frontier_depth < 4 &&
             rebuilding_work.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready;
             ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const bool saved_during_rebuild =
            interrupted->stats().frontier_depth >= 4 &&
            rebuilding_work.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready;
        replacement.request_stop(); // Same owner/context: a newer query may use completed work.
        const auto obsolete = rebuilding_work.get();
        require(saved_during_rebuild && obsolete.empty() && interrupted->stats().frontier_depth > 0 &&
                    interrupted->stats().frontier_depth < rebuilding.size(),
                "an interrupted rebuild publishes no menu but retains completed exact-prefix work");
        budget(interrupted);
        const auto interrupted_hits = interrupted->stats().frontier_hits;
        require(frontier.zhuyin(rebuilding, "", {}, interrupted) == cold.zhuyin(rebuilding, "") &&
                    interrupted->stats().frontier_hits > interrupted_hits,
                "the replacement query reuses intermediate work without changing the cold order");
        budget(interrupted);
        auto retiring = frontier.create_session();
        (void)frontier.zhuyin(cycle, "", {}, retiring);
        const auto retiring_hits = retiring->stats().frontier_hits;
        std::stop_source retire_stop;
        auto extending = std::async(std::launch::async, [&] {
            return frontier.zhuyin(oversized, "", retire_stop.get_token(), retiring);
        });
        for (int i = 0; i < 10000 && retiring->stats().frontier_hits == retiring_hits &&
                        extending.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready;
             ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const bool reused_while_running =
            retiring->stats().frontier_hits > retiring_hits &&
            extending.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready;
        retire_stop.request_stop();
        retiring->invalidate();
        (void)extending.get();
        require(reused_while_running && retiring->stats().bytes == 0 &&
                    retiring->stats().frontier_depth == 0,
                "cancellation during reuse cannot preserve or republish the old fitting snapshot");
        session->set_enabled(false);
        require(session->stats().bytes == 0 && session->stats().frontier_depth == 0 &&
                    frontier.zhuyin(sounds, context, {}, session) == expected &&
                    session->stats().bytes == 0,
                "private-scope frontier search retains no checkpoint and matches its cold backend");
        session->set_enabled(true);
        const std::vector<std::string> deep(24, "ㄚ");
        auto deeper = deep;
        deeper.push_back("ㄚ");
        const auto history = repeat("你", 40);
        require(frontier.zhuyin(deep, history, {}, session) == cold.zhuyin(deep, history),
                "a long reading obeys its original positional context reservation");
        budget(session);
        const auto old_hits = session->stats().frontier_hits;
        require(frontier.zhuyin(deeper, history, {}, session) == cold.zhuyin(deeper, history) &&
                    session->stats().frontier_hits == old_hits,
                "changing truncated context at the positional boundary forces exact recomputation");
        budget(session);
        session->invalidate();
        require(session->stats().bytes == 0 && session->stats().frontier_depth == 0,
                "cancel logically retires the potentially large frontier immediately");
        {
            ChineseModel separate(pack, true, ChineseModel::Search::FrontierZhuyin);
            bool refused = false;
            try {
                (void)separate.zhuyin(sounds, context, {}, session);
            } catch (const std::runtime_error&) {
                refused = true;
            }
            require(refused && frontier.zhuyin(sounds, context, {}, session) == expected,
                    "foreign model owners reject a checkpoint without damaging its original owner");
        }
        session->invalidate();
        std::stop_source stop;
        auto work = std::async(std::launch::async, [&] {
            return frontier.zhuyin(std::vector<std::string>(30, "ㄚ"), history, stop.get_token(),
                                   session);
        });
        for (int i = 0; i < 10000 && session->stats().bytes == 0 &&
                        work.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready;
             ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        stop.request_stop();
        session->invalidate();
        (void)work.get();
        require(session->stats().bytes == 0 && session->stats().frontier_depth == 0,
                "concurrent cancellation cannot republish old checkpoint bytes or ownership");
        require(frontier.zhuyin(sounds, context, {}, session) == expected,
                "a clean epoch still produces the exact native menu after cancelled work");
        budget(session);
        auto prepaid = frontier.create_session();
        const std::vector<std::string> tail(20, "ㄚ");
        const auto prepaid_graphs = frontier.prewarm_zhuyin(tail, "已送出的文字", {}, prepaid);
        require(prepaid_graphs > 0 && prepaid_graphs <= 24 && prepaid->stats().frontier_depth > 0,
                "cache-only work has a whole-forward budget and really saves a prefix");
        budget(prepaid);
        auto extended_tail = tail;
        extended_tail.push_back("ㄚ");
        const auto prepaid_hits = prepaid->stats().frontier_hits;
        require(frontier.zhuyin(extended_tail, "已送出的文字", {}, prepaid) ==
                        cold.zhuyin(extended_tail, "已送出的文字") &&
                    prepaid->stats().frontier_hits > prepaid_hits,
                "a future suffix reuses prepaid exact state and preserves the cold ordered menu");
        prepaid->set_enabled(false);
        require(frontier.prewarm_zhuyin(tail, "已送出的文字", {}, prepaid) == 0 &&
                    prepaid->stats().bytes == 0,
                "disabled/private sessions do no speculative forwards and retain no state");
        std::cout << "Bounded Zhuyin frontier exactness, context, ownership and cancellation passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

#include "framekeyboard/cjk.hpp"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

using namespace framekeyboard;
namespace {
namespace fs = std::filesystem;
const std::string tp = "chinese-pinyin-traditional", zh = "chinese-zhuyin";
void require(bool ok, const char* message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}
struct Profile {
    fs::path root;
    Profile() {
        char path[] = "/tmp/framekeyboard-personal-XXXXXX";
        require(mkdtemp(path) != nullptr, "isolated profile");
        root = path;
    }
    fs::path learning() const { return root / "chinese"; }
    fs::path vocabulary() const { return root / "chinese-vocabulary.tsv"; }
    ~Profile() {
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }
};
std::vector<std::string> type(CjkComposer& c, const std::string& keys) {
    c.cancel();
    for (char key : keys) {
        c.type(key);
    }
    c.settle_ranking();
    return c.candidates();
}
void vocabulary(const std::string& method) {
    Profile p;
    const bool phonetic = method == zh;
    const std::string name = phonetic ? "54au/6" : "zhiming";
    const std::string full = (phonetic ? "ji35l3" : "wozhao") + name;
    const std::string reading = phonetic ? "ㄓˋ ㄇㄧㄥˊ" : name;
    {
        std::ofstream file(p.vocabulary());
        file << "# Personal vocabulary\n"
             << method << '\t' << reading << "\t你好\n"
             << method << '\t' << reading << "\tinvalid\n"
             << tp << "\tz'himing\t志明\n" // Invalid syllable boundary, even before normalization.
             << tp << "\tzhiming\t\xff\n"
             << method << '\t' << reading << "\t智銘\r\n"
             << tp << "\tni\t擬\n"
             << zh << "\tㄋㄧˇ\t擬\n"
             << tp << "\txian\t先\n";
    }
    CjkComposer c(method, p.learning());
    c.enable_background_ranking();
    c.set_personalization("", false);
    const auto greeting = type(c, phonetic ? "su3cl3" : "nihao");
    const auto original = type(c, full);
    require(original.size() == 5 && original.front().starts_with("我找"),
            "full reading has a normal row");
    require(std::find(original.begin(), original.end(), "我找智銘") == original.end(),
            "custom name is outside the original row");
    c.set_personalization("app:1", true);
    c.settle_ranking();
    const auto row = c.candidates();
    require(row.size() == 5 && row[0] == original[0] && row[1] == "我找智銘",
            "custom name appears second inside a phrase");
    require(std::equal(row.begin() + 2, row.end(), original.begin() + 1),
            "remainder retains original order");
    require(c.set_candidate_list(true), "the expanded list is available");
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (c.candidates().size() <= 5 && std::chrono::steady_clock::now() < deadline) {
        c.poll_ranking();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto all = c.candidates();
    require(all.size() > 5 && all.size() <= 50 && std::equal(row.begin(), row.end(), all.begin()) &&
                std::set<std::string>(all.begin(), all.end()).size() == all.size() &&
                std::find(all.begin(), all.end(), original.back()) != all.end(),
            "expansion keeps the personalized row and restores the displaced fifth");
    c.set_candidate_list(false);
    c.choose(1);
    c.settle_ranking();
    require(c.text() == row[1], "a personal candidate commits exactly its label");
    c.cancel();
    require(type(c, name).at(1) == "智銘", "standalone custom name is second");
    require(type(c, phonetic ? "su3" : "ni").at(1) == "擬", "custom character can be picked by itself");
    require(type(c, phonetic ? "su3cl3" : "nihao") == greeting, "standalone custom character is scoped");
    if (!phonetic) {
        auto forced = type(c, "xi'an");
        require(std::find(forced.begin(), forced.end(), "先") == forced.end(),
                "custom word cannot cross an explicit separator");
    } else {
        auto changed = type(c, "53au/6");
        require(std::find(changed.begin(), changed.end(), "智銘") == changed.end(),
                "manual vocabulary cannot override a tone");
    }
    type(c, full);
    c.set_personalization("", false);
    c.settle_ranking();
    require(c.candidates() == original, "privacy transition drops personal suggestions");
    c.choose(1);
    c.settle_ranking();
    require(!c.snapshot_learning(), "disabled field cannot capture a learning receipt");
    c.cancel();
    CjkComposer::clear_learning(p.learning());
    c.set_personalization("", true);
    require(type(c, full) == row && fs::exists(p.vocabulary()),
            "clearing learning preserves explicit vocabulary");
}
void application(const std::string& method) {
    Profile p;
    const bool phonetic = method == zh;
    const std::string name = phonetic ? "54au/6" : "zhiming";
    const std::string full = (phonetic ? "ji35l3" : "wozhao") + name;
    const std::string app = "steam:fake-profile";
    std::string pick;
    std::vector<std::string> original, sentence;
    {
        CjkComposer c(method, p.learning());
        c.enable_background_ranking();
        c.set_personalization(app, true);
        sentence = type(c, full);
        original = type(c, name);
        require(sentence.size() == 5 && original.size() == 5 && sentence.front().starts_with("我找"),
                "valid personal name scenario");
        size_t slot = 1;
        while (slot < original.size() &&
               (original[slot].size() != 6 || "我找" + original[slot] == sentence[0] ||
                "我找" + original[slot] == sentence[1])) {
            ++slot;
        }
        require(slot < original.size(), "alternate name in menu");
        pick = original[slot];
        c.choose(int(slot));
        c.settle_ranking();
        auto receipt = c.snapshot_learning();
        require(receipt && type(c, full) == sentence, "no learning before acknowledgement");
        c.cancel();
        c.set_personalization("other", true);
        require(receipt->confirm() && !receipt->confirm(), "one acknowledgement per delivery");
        require(type(c, name) == original && type(c, full) == sentence,
                "delayed receipt cannot leak to the new app");
        c.set_personalization("", true);
        require(type(c, name) == original && type(c, full) == sentence,
                "scoped learning stays out of the default profile");
        c.set_personalization(app, true);
        require(type(c, name).front() == pick, "the original app retains exact learned choice behavior");
        const auto personal = type(c, full);
        require(personal[0] == sentence[0] && personal[1] == "我找" + pick,
                "the learned name enters longer phrases in slot two");
        c.set_personalization("", false);
        c.settle_ranking();
        require(c.candidates() == sentence, "a terminal receives only the original menu");
        c.cancel();
        c.set_personalization(app, true);
        type(c, name);
        c.choose(1);
        c.settle_ranking();
        c.set_personalization("other", true);
        require(!c.snapshot_learning(), "an in-flight selection cannot be rebound at admission");
        CjkComposer::save_learning();
    }
    const auto file = p.learning() / "models-v1" / (method + "-apps.tsv");
    struct stat info{};
    require(stat(file.c_str(), &info) == 0 && (info.st_mode & 0777) == 0600, "owner-only learning file");
    std::ifstream learned(file);
    std::string s;
    std::getline(learned, s);
    std::getline(learned, s);
    require(s.size() > 65 && s[64] == ':' && s.find(app) == s.npos && s.ends_with("\t" + pick + "\t1"),
            "only hashed application scope persisted");
    CjkComposer c(method, p.learning());
    c.enable_background_ranking();
    c.set_personalization(app, true);
    require(type(c, full).at(1) == "我找" + pick, "scoped word survives composer recreation");
    c.cancel();
    for (char k : full) {
        c.type(k);
    }
    require(c.ranking_pending(), "a fresh active lookup is pending");
    c.set_personalization("other", true);
    c.settle_ranking();
    require(!c.ranking_pending() && c.candidates() == sentence,
            "switching applications replaces pending results with the new scope");
    c.set_personalization(app, true);
    type(c, name);
    c.choose(1);
    c.settle_ranking();
    auto receipt = c.snapshot_learning();
    type(c, full);
    CjkComposer::clear_learning(p.learning());
    c.settle_ranking();
    require(c.candidates() == sentence, "Clear removes personal choices from the pending view");
    require(receipt && receipt->confirm() && type(c, name) == original,
            "Clear retires old scopes and pending receipts");
}
void segment_correction(const std::string& method) {
    Profile p;
    CjkComposer c(method, p.learning());
    const bool scoped = method == tp;
    if (scoped) {
        c.set_personalization("notes", true);
    }
    const auto select = [&](const std::string& text) {
        c.settle_ranking();
        c.set_candidate_list(true);
        const auto choices = c.candidates();
        const auto found = std::find(choices.begin(), choices.end(), text);
        require(found != choices.end(), "the segment offers the intended character");
        c.choose(static_cast<int>(found - choices.begin()));
        require(!c.highlight() && c.has_reading(), "a segment pick remains editable");
    };
    const auto original = type(c, "zhiming");
    c.move_pinyin_segment(-1000, false);
    require(c.highlight() && c.highlight()->begin == 0 && c.highlight()->end == 3,
            "Home highlights the first Han character");
    select("志");
    c.move_pinyin_segment(1, false);
    select("明");
    require(c.text() == "志明" && c.preedit() == c.text() && c.candidates().size() == 1,
            "two independent picks form one editable conversion");
    c.move_pinyin_segment(-1, false);
    c.cancel_open();
    require(c.text() == "志明", "Esc leaves the current segment without losing prior choices");
    c.choose(0);
    auto receipt = c.snapshot_learning();
    require(receipt && !c.has_reading() && type(c, "zhiming") == original,
            "an unacknowledged name does not alter future first choices");
    require(receipt->confirm() && !receipt->confirm(), "the name has one delivery receipt");
    require(type(c, "zhiming").front() == "志明", "one confirmed spelling learns the assembled name");
    if (scoped) {
        c.set_personalization("chat", true);
        require(type(c, "zhiming") == original, "another app does not inherit the correction");
        c.set_personalization("notes", true);
    }
    CjkComposer::clear_learning(p.learning());
    require(type(c, "zhiming") == original, "clear forgets the assembled name");
    if (scoped) {
        c.set_candidate_list(true);
        const auto expanded = c.candidates();
        require(std::find(expanded.begin(), expanded.end(), "智銘") == expanded.end(),
                "the second name is outside even the expanded menu");
        c.set_candidate_list(false);
        c.move_pinyin_segment(-1000, false);
        select("智");
        c.move_pinyin_segment(1, false);
        select("銘");
        c.as_typed();
        require(c.text() == "智銘", "Enter in correction mode sends the assembled phrase");
        c.committed(true);
        require(type(c, "zhiming").front() == "智銘",
                "a dictionary-valid assembled name can return from outside the original beam");
        c.set_personalization("", false);
        require(type(c, "zhiming") == original, "private input cannot recall the assembled name");
        c.set_personalization("notes", true);
    }

    type(c, "xian");
    c.move_pinyin_segment(-1, false);
    select("西安");
    c.move_pinyin_segment(1000, false);
    c.move_pinyin_segment(-1, true);
    require(c.highlight()->begin == 0 && c.highlight()->end == 6,
            "a different syllable split updates the selectable character boundaries");
    select("先");
    require(c.text() == "先", "a two-character range can contract again");
    if (!scoped) {
        type(c, "beijinghuar");
        c.move_pinyin_segment(-1, false);
        require(c.highlight() && c.highlight()->begin == 6 && c.highlight()->end == 12,
                "an erhua suffix stays attached to its syllable");
        select("花儿");
        require(c.text() == "北京花儿", "correcting erhua preserves the preceding word");
    }

    type(c, "ni'hao'ma");
    const auto full = c.text();
    c.move_pinyin_segment(-1000, false);
    c.move_pinyin_segment(1, true);
    require(c.highlight() && c.highlight()->begin == 0 && c.highlight()->end == 6 &&
                c.candidates().front() == "你好",
            "shift extends across an explicit syllable boundary");
    const auto alternate = c.candidates().at(1);
    c.choose(1);
    require(c.text() == alternate + full.substr(6), "word correction preserves the suffix");
    c.move_pinyin_segment(1000, false);
    c.move_pinyin_segment(-1, false);
    const auto before = c.text();
    const auto replace = c.candidates().at(1);
    c.choose(1);
    require(c.text() == before.substr(0, 3) + replace + before.substr(6),
            "middle correction keeps both sides of the sentence");
    c.cancel_open();
    c.as_typed();
    require(c.text() == "ni'hao'ma" && !c.snapshot_learning(),
            "leaving the correction restores the exact typed spelling");
    c.enable_background_ranking();
    type(c, "nihaoz");
    c.move_pinyin_segment(-1, false);
    c.settle_ranking();
    require(c.highlight() && c.highlight()->begin == 3 && c.preedit().ends_with("z"),
            "an unfinished suffix survives a background lookup");
    const auto choice = c.candidates().at(1);
    c.choose(1);
    c.type('h');
    c.settle_ranking();
    require(c.preedit().starts_with("你" + choice) && c.preedit().ends_with("zh"),
            "typing continues beside a corrected prefix");
    c.cancel();
    require(c.empty() && !c.highlight() && !c.snapshot_learning(), "cancel drops a corrected phrase");
}
void clear_open_reading(const std::string& method, const char* option) {
    for (bool reference : {false, true}) {
        if (reference) {
            setenv(option, "reference", 1);
        } else {
            unsetenv(option);
        }
        Profile p;
        CjkComposer c(method, p.learning());
        c.enable_background_ranking();
        c.set_personalization("", true);
        const auto keys = method == zh ? "g4" : "shi";
        const auto cold = type(c, keys);
        const auto reading = c.preedit();
        c.choose(1);
        c.settle_ranking();
        c.committed(true);
        require(type(c, keys).front() == cold.at(1), "the open row has a learned choice");
        CjkComposer::clear_learning(p.learning());
        c.settle_ranking();
        require(c.candidates() == cold && c.preedit() == reading,
                "clearing history refreshes the retained row without retyping");
    }
    unsetenv(option);
}
void paused_ranking() {
    Profile p;
    CjkComposer c(tp, p.learning());
    c.enable_background_ranking();
    c.set_personalization("notes", true);
    const auto expected = type(c, "nihao");
    c.cancel();
    for (const char key : std::string("nihao")) {
        c.type(key);
    }
    require(c.ranking_pending(), "a fresh reading needs its own lookup");
    c.set_rank_cache_enabled(false, true);
    c.clear_table_context();
    c.settle_ranking();
    require(c.ranking_pending() && !c.poll_ranking() && c.candidates().empty(),
            "a hidden reading defers work across context invalidation");
    c.set_rank_cache_enabled(true);
    c.settle_ranking();
    require(c.candidates() == expected && !c.ranking_pending(),
            "resuming a suspended reading produces the cold result");
}
void private_prefix() {
    Profile p;
    CjkComposer c("chinese-pinyin-simplified", p.learning());
    c.enable_background_ranking();
    c.set_personalization("", false);
    const auto pick = type(c, "ni" + std::string(70, 'z')).at(1);
    c.choose(1);
    c.type('z');
    c.settle_ranking();
    require(c.finished() == pick && !c.snapshot_finished_learning(),
            "no learning for a private overflow prefix");
    c.set_personalization("", true);
    require(c.finished() == pick && !c.snapshot_finished_learning() && !c.snapshot_learning(),
            "a retained private prefix cannot be learned after a purpose change");
    c.cancel_open();
    require(!c.snapshot_learning(), "erasing just the tail keeps the private front protected");
    c.backspace();
    require(c.empty(), "the final Backspace erases the retained prefix");
    c.type('s');
    c.type('h');
    c.type('i');
    c.settle_ranking();
    c.choose(1);
    require(c.snapshot_learning() != nullptr, "a fresh choice can learn after erasing the front");
}
void mixed_zhuyin_choices() {
    enum class Edit { Replace, DeleteFirst, Overflow, ChangeScope };
    for (auto edit : {Edit::Replace, Edit::DeleteFirst, Edit::Overflow, Edit::ChangeScope}) {
        Profile profile;
        CjkComposer c(zh, profile.learning());
        c.enable_background_ranking();
        c.set_personalization("", false);
        const auto original = type(c, "su3").at(1);
        c.choose(1);
        c.settle_ranking();
        c.set_personalization("", true);
        c.settle_ranking();
        const auto choices = c.candidates();
        const auto old = std::find(choices.begin(), choices.end(), original);
        require(old != choices.end(), "the original Zhuyin choice remains available");
        c.choose(static_cast<int>(old - choices.begin()));
        c.settle_ranking();
        require(!c.snapshot_learning(), "reaccepting a private choice does not promote it");
        if (edit != Edit::Replace) {
            c.type('g');
            c.type('4');
            c.settle_ranking();
        }
        const auto pick = c.candidates().at(2);
        c.choose(2);
        c.settle_ranking();
        if (edit == Edit::DeleteFirst) {
            c.move(-1000);
            c.delete_forward();
            c.settle_ranking();
        } else if (edit == Edit::Overflow || edit == Edit::ChangeScope) {
            for (int i = 0; i < 29; ++i) {
                require(c.insert_symbol('[', "「"), "a fixed unit advances the reading");
            }
            c.settle_ranking();
            require(c.finished().starts_with(original + pick), "overflow preserves both choices");
            if (edit == Edit::ChangeScope) {
                c.set_personalization("other", true);
                require(!c.snapshot_finished_learning(), "a retained front cannot change scope");
                continue;
            }
        }
        auto receipt = edit == Edit::Overflow ? c.snapshot_finished_learning() : c.snapshot_learning();
        c.cancel();
        require(receipt && receipt->confirm() && !receipt->confirm(),
                "the new choice has a single-use delivery receipt");
        CjkComposer::save_learning();
        std::ifstream file(profile.learning() / "models-v1" / (zh + ".tsv"));
        std::string header, entry, extra;
        const std::string sound = edit == Edit::Replace ? "ㄋㄧˇ" : "ㄕˋ";
        require(std::getline(file, header) && std::getline(file, entry) &&
                    entry == sound + "\t" + pick + "\t1" && !std::getline(file, extra),
                "only the ordinary Zhuyin pick is learned");
    }
}
void erased_private_choice(const std::string& method, bool forward) {
    Profile p;
    CjkComposer c(method, p.learning());
    const bool phonetic = method == zh;
    c.enable_background_ranking();
    c.set_personalization("", false);
    type(c, phonetic ? "su3cl3" : "nihaoz");
    c.choose(1);
    c.settle_ranking();
    c.set_personalization("", true);
    require(!c.snapshot_learning(), "a retained private choice stays ineligible");
    if (forward) {
        c.move(-1000);
    }
    for (int i = 0; i < (phonetic ? 2 : 7); ++i) {
        if (forward) {
            c.delete_forward();
        } else {
            c.backspace();
        }
    }
    require(c.empty(), "deletion alone cleared the old reading");
    // Deliberately skip cancel(), which would also reset the learning restriction.
    for (char key : std::string(phonetic ? "g4" : "shi")) {
        c.type(key);
    }
    c.settle_ranking();
    const auto pick = c.candidates().at(1);
    c.choose(1);
    c.committed(true);
    CjkComposer::save_learning();
    std::ifstream file(p.learning() / "models-v1" / (method + ".tsv"));
    std::string header, record, extra;
    require(std::getline(file, header) && std::getline(file, record) &&
                record == std::string(phonetic ? "ㄕˋ" : "shi") + "\t" + pick + "\t1" &&
                !std::getline(file, extra),
            "only the new ordinary-field selection is learned after deletion");
}
void selected_prefix() {
    Profile p;
    CjkComposer c(tp, p.learning());
    c.enable_background_ranking();
    c.set_personalization("notes", true);
    const auto normal = type(c, "ni");
    const auto pick = normal.at(1);
    auto overflow = [&] {
        require(type(c, "ni" + std::string(70, 'z')) == normal, "partial menu at the limit");
        c.choose(1);
        c.type('z');
        c.settle_ranking();
        require(c.finished() == pick, "explicit choice moves to the finished prefix");
    };
    overflow();
    c.cancel_open();
    require(c.snapshot_learning() != nullptr, "a refused prefix retains its choice for retry");
    c.backspace();
    require(!c.snapshot_finished_learning(), "deleting the refused choice removes its receipt");
    overflow();
    auto receipt = c.snapshot_finished_learning();
    c.drop_finished();
    require(receipt && !c.snapshot_learning(), "only the prefix receipt owns the choice");
    c.cancel();
    c.set_personalization("chat", true);
    require(receipt->confirm() && !receipt->confirm() && type(c, "ni") == normal,
            "acknowledgement is single-use and stays in the original application");
    c.set_personalization("notes", true);
    require(type(c, "ni").front() == pick, "the original application learns the prefix");
}
} // namespace
int main() {
    try {
        if (!CjkComposer::supported(tp)) {
            return 77;
        }
        clear_open_reading("chinese-pinyin-simplified", "FRAMEKEYBOARD_PINYIN_SEARCH");
        clear_open_reading(tp, "FRAMEKEYBOARD_TRADITIONAL_PINYIN_SEARCH");
        clear_open_reading(zh, "FRAMEKEYBOARD_ZHUYIN_SEARCH");
        paused_ranking();
        private_prefix();
        mixed_zhuyin_choices();
        erased_private_choice("chinese-pinyin-simplified", false);
        erased_private_choice(tp, false);
        erased_private_choice(zh, false);
        erased_private_choice(zh, true);
        selected_prefix();
        segment_correction("chinese-pinyin-simplified");
        segment_correction(tp);
        for (const auto& method : {tp, zh}) {
            vocabulary(method);
            application(method);
        }
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}

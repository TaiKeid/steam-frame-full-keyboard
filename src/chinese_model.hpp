#pragma once
#include "framekeyboard/pinyin_tone.hpp"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>
namespace framekeyboard {
class ChineseModel {
  public:
    // Every forward pass still sees at most 63 characters plus BOS. Native
    // Pinyin reserves composing positions for dense input; reference slides.
    static constexpr std::size_t context_limit = 40;
    static constexpr std::size_t pinyin_keys = 72;
    static constexpr std::size_t pinyin_dense_syllables = 48;
    struct PinyinBounds {
        std::size_t prefix_keys{}, minimum_syllables{}, next_minimum_max{};
    };
    enum class Search { Reference, Fast, FastTraditionalPinyin, FrontierZhuyin };
    class Session {
      public:
        struct Stats {
            std::size_t bytes{}, rows{}, hits{}, misses{}, frontier_depth{}, frontier_hits{};
        };
        ~Session();
        // Drop logical ownership immediately; old buffers are released off the UI thread.
        void invalidate() noexcept;
        void set_enabled(bool enabled) noexcept;
        Stats stats() const noexcept;

      private:
        friend class ChineseModel;
        struct State;
        explicit Session(std::uint64_t owner);
        std::unique_ptr<State> state_;
    };
    explicit ChineseModel(const std::filesystem::path& directory, bool traditional,
                          Search search = Search::Reference);
    // Native instances own per-composer caches. Reference returns null;
    // TP's native instance never serves Zhuyin.
    std::shared_ptr<Session> create_session() const;
    ~ChineseModel();
    enum class MenuSize : std::size_t { Initial = 5, Expanded = 50 };
    struct MenuRequest {
        MenuSize size;
        std::string_view preferred{};
    };
    struct Menu {
        std::vector<std::string> choices;
        bool more{};
    };
    Menu pinyin_menu(const std::string& spelling, const std::string& context, MenuRequest request,
                     std::stop_token stop = {}, const std::shared_ptr<Session>& session = {});
    Menu zhuyin_menu(const std::vector<std::string>& sounds, const std::string& context,
                     MenuRequest request, std::stop_token stop = {},
                     const std::shared_ptr<Session>& session = {});
    std::vector<std::string> pinyin(const std::string& spelling, const std::string& context,
                                    std::stop_token stop = {},
                                    const std::shared_ptr<Session>& session = {});
    std::vector<std::string> zhuyin(const std::vector<std::string>& sounds, const std::string& context,
                                    std::stop_token stop = {},
                                    const std::shared_ptr<Session>& session = {});
    // Cache-only exact prefix work: at most 24 whole forwards, no final
    // reranking or returned candidates. The caller owns cancellation/identity.
    std::size_t prewarm_zhuyin(const std::vector<std::string>& sounds, const std::string& context,
                               std::stop_token stop, const std::shared_ptr<Session>& session);
    std::vector<std::size_t> pinyin_endpoints(std::string_view spelling,
                                              std::string_view converted) const;
    std::size_t pinyin_prefix_length(std::string_view spelling) const;
    // Reading-table lookup only. Once another raw key could exceed the dense
    // limit, next_minimum_max checks completions of an unconvertible suffix.
    PinyinBounds pinyin_bounds(std::string_view spelling) const;
    bool valid_sound(const std::string& sound) const;
    bool zhuyin_matches(const std::vector<std::string>& sounds, std::string_view text) const;
    struct TonePlan {
        PinyinTone tone;
        std::vector<unsigned> compatible; // Tone masks, aligned to the original menu.
    };
    TonePlan pinyin_tones(std::string_view spelling, const std::vector<std::string>& choices) const;

  private:
    Menu zhuyin_query(MenuRequest request, const std::vector<std::string>& sounds,
                      const std::string& context, std::stop_token stop,
                      const std::shared_ptr<Session>& session, std::size_t budget, std::size_t* used);
    struct State;
    std::unique_ptr<State> state_;
};
} // namespace framekeyboard

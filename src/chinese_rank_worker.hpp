// One live composer may have one calculation running and one replacement waiting.
// The worker owns only immutable request inputs and a reference to the shared model.
#pragma once
#include "chinese_model.hpp"
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace framekeyboard {
class ChineseRankWorker {
  public:
    using Candidates = ChineseModel::Menu;
    struct Pending {};
    ~ChineseRankWorker() {
        if (thread_.joinable()) {
            {
                std::lock_guard lock(mutex_);
                thread_.request_stop();
                request_stop_.request_stop();
                idle_stop_.request_stop();
            }
            wake_.notify_one();
            thread_.join();
        }
    }
    // A cursor edit may need several dependent lookups. Reuse their results
    // when the UI retries the reading after each completion.
    Candidates lookup(std::string key, std::function<Candidates(std::stop_token)> calculate) {
        if (const auto it = cache_.find(key); it != cache_.end()) {
            return it->second;
        }
        {
            std::lock_guard lock(mutex_);
            if (wanted_ != key) {
                idle_stop_.request_stop();
                idle_next_ = {};
                request_stop_.request_stop();
                request_stop_ = std::stop_source{};
                ++generation_;
                wanted_ = std::move(key);
                answered_ = false;
                next_ = std::move(calculate);
                if (!thread_.joinable()) {
                    thread_ = std::jthread([this](std::stop_token stop) { run(stop); });
                }
                wake_.notify_one();
            }
        }
        throw Pending{};
    }
    // Low-priority cache work never becomes a pending/visible answer. A real
    // lookup can stop it without waiting for the current model tile to return.
    bool prefetch(std::function<void(std::stop_token)> calculate) {
        std::lock_guard lock(mutex_);
        if (!wanted_.empty() || next_ || idle_next_) {
            return false;
        }
        idle_stop_.request_stop();
        idle_stop_ = std::stop_source{};
        idle_next_ = std::move(calculate);
        if (!thread_.joinable()) {
            thread_ = std::jthread([this](std::stop_token stop) { run(stop); });
        }
        wake_.notify_one();
        return true;
    }
    void cancel_prefetch() {
        std::lock_guard lock(mutex_);
        idle_stop_.request_stop();
        idle_next_ = {};
    }
    bool take(bool wait) {
        std::unique_lock lock(mutex_);
        if (wanted_.empty()) {
            return false;
        }
        if (wait) {
            ready_.wait(lock, [this] { return answered_; });
        }
        if (!answered_) {
            return false;
        }
        auto key = std::exchange(wanted_, {});
        auto result = std::move(result_);
        answered_ = false;
        lock.unlock();
        // At most 30 Zhuyin syllables plus cursor-specific sub-readings.
        if (order_.size() == 64) {
            cache_.erase(order_.front());
            order_.pop_front();
        }
        order_.push_back(key);
        cache_.emplace(std::move(key), std::move(result));
        return true;
    }
    void cancel_lookup() {
        std::lock_guard lock(mutex_);
        request_stop_.request_stop();
        idle_stop_.request_stop();
        idle_next_ = {};
        ++generation_;
        next_ = {};
        wanted_.clear();
        result_ = {};
        answered_ = false;
    }
    void clear() {
        cancel_lookup();
        cache_.clear();
        order_.clear();
    }

  private:
    void run(std::stop_token stop) {
        std::unique_lock lock(mutex_);
        for (;;) {
            wake_.wait(lock, [&] { return stop.stop_requested() || next_ || idle_next_; });
            if (stop.stop_requested()) {
                return;
            }
            if (!next_) {
                auto job = std::exchange(idle_next_, {});
                const auto cancel = idle_stop_.get_token();
                lock.unlock();
                try {
                    job(cancel);
                } catch (const std::exception&) {
                    // A cache miss/failure cannot change the displayed answer.
                }
                lock.lock();
                continue;
            }
            auto job = std::exchange(next_, {});
            const auto generation = generation_;
            const auto cancel = request_stop_.get_token();
            lock.unlock();
            Candidates answer;
            try {
                answer = job(cancel);
            } catch (const std::exception&) {
                // Model failure leaves the reading editable with no candidate.
            }
            lock.lock();
            if (generation == generation_) {
                result_ = std::move(answer);
                answered_ = true;
                ready_.notify_one();
            }
        }
    }
    std::mutex mutex_;
    std::condition_variable wake_, ready_;
    std::uint64_t generation_{};
    std::string wanted_;
    std::stop_source request_stop_;
    std::stop_source idle_stop_;
    std::function<void(std::stop_token)> idle_next_;
    std::function<Candidates(std::stop_token)> next_;
    Candidates result_;
    bool answered_{};
    std::map<std::string, Candidates> cache_; // UI thread only
    std::deque<std::string> order_;
    std::jthread thread_;
};
} // namespace framekeyboard

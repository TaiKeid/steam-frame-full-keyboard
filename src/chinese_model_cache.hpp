#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

namespace framekeyboard {
// One loader per interactive keyboard. Only the loader performs cold builds
// and frees idle models. Locks cover the handoff, never GGUF or table I/O.
template <class Model> class ChineseModelCache {
  public:
    using Load = std::shared_ptr<Model> (*)(const std::string&);
    using Clock = std::chrono::steady_clock;
    explicit ChineseModelCache(Load load, Clock::duration lifetime = std::chrono::minutes(5))
        : load_(load), lifetime_(lifetime), worker_([this] { run(); }) {}
    ~ChineseModelCache() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        changed_.notify_one();
        worker_.join();
    }

    // Empty means pending. A failed request is reported once to its owner;
    // a later switch or new reading can retry it.
    std::shared_ptr<Model> request(const std::string& method) {
        std::lock_guard lock(mutex_);
        auto& slot = slots_[method];
        if (slot.failed) {
            slots_.erase(method);
            throw std::runtime_error("Chinese model unavailable");
        }
        if (slot.model) {
            // This composer pins its reading until release(). A different
            // keyboard (for example a preview) may share the underlying
            // weights, but must not prevent eviction of this cache's entry.
            slot.expires = Clock::time_point::max();
            return slot.model;
        }
        if (loading_ != method && next_ != method) {
            next_ = method;
            changed_.notify_one();
        }
        return {};
    }

    // An open reading keeps the model alive. Start the grace period when
    // the reading ends, the panel hides or the method is switched out.
    void release(const std::string& method, std::shared_ptr<Model>& model) {
        std::lock_guard lock(mutex_);
        const auto it = slots_.find(method);
        if (it != slots_.end()) {
            if (it->second.model) {
                if (model || it->second.expires != Clock::time_point::max()) {
                    it->second.expires = Clock::now() + lifetime_;
                }
            } else if (loading_ != method) {
                slots_.erase(it);
            }
        }
        if (next_ == method) {
            next_.clear();
        }
        model.reset();
        changed_.notify_one();
    }

    // A removed method has no grace period. Cancel queued loads and forget
    // any in-flight slot so its result cannot repopulate the cache.
    void retain(const std::set<std::string>& methods) {
        std::lock_guard lock(mutex_);
        if (!methods.contains(next_)) {
            next_.clear();
        }
        for (auto it = slots_.begin(); it != slots_.end();) {
            if (methods.contains(it->first)) {
                ++it;
            } else if (it->second.model) {
                it->second.expires = Clock::time_point::min();
                ++it;
            } else {
                it = slots_.erase(it);
            }
        }
        changed_.notify_one();
    }

  private:
    struct Slot {
        std::shared_ptr<Model> model;
        Clock::time_point expires{};
        bool failed{};
    };
    void run() {
        std::unique_lock lock(mutex_);
        while (!stopping_) {
            auto next = Clock::time_point::max();
            const auto now = Clock::now();
            std::shared_ptr<Model> retired;
            for (auto it = slots_.begin(); it != slots_.end(); ++it) {
                auto& slot = it->second;
                if (!slot.model) {
                    continue;
                }
                if (slot.expires <= now) {
                    retired = std::move(slot.model);
                    slots_.erase(it);
                    break;
                }
                next = std::min(next, slot.expires);
            }
            if (retired) {
                lock.unlock();
                retired.reset();
                lock.lock();
            } else if (!next_.empty()) {
                loading_ = std::exchange(next_, {});
                lock.unlock();
                std::shared_ptr<Model> model;
                try {
                    model = load_(loading_);
                } catch (...) {
                    // Never propagate an exception across the module thread.
                }
                lock.lock();
                auto it = slots_.find(loading_);
                loading_.clear();
                if (it != slots_.end()) {
                    auto& slot = it->second;
                    slot.model = std::move(model);
                    slot.failed = !slot.model;
                    slot.expires = Clock::now() + lifetime_;
                } else {
                    lock.unlock();
                    model.reset();
                    lock.lock();
                }
            } else if (next == Clock::time_point::max()) {
                changed_.wait(lock);
            } else {
                changed_.wait_until(lock, next);
            }
        }
        lock.unlock();
        slots_.clear();
    }

    Load load_;
    Clock::duration lifetime_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::map<std::string, Slot> slots_;
    std::string loading_, next_;
    bool stopping_{};
    std::thread worker_;
};
} // namespace framekeyboard

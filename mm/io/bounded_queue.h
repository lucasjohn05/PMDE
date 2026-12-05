#pragma once

// The queue between I/O threads and the strategy thread.
//
// Data (market events) goes in with try_push, which fails when `capacity`
// items are waiting: the I/O thread then drops the event, counts it, and
// marks its books stale (CLAUDE.md). Control items (a stale marker, a
// fill, a feed going down) go in with push_control, which never fails and
// never blocks. They are bounded by what produces them: one stale marker
// per book per lost connection, one per fill or order update of ours. Both
// kinds share one FIFO, so a stale marker lands after the data it
// invalidates and before the snapshot that repairs it.

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>

namespace mm::io {

template <typename T>
class BoundedQueue {
  public:
    explicit BoundedQueue(std::size_t capacity) : capacity_(capacity) {}

    // False, and nothing queued, if `capacity` items (of either kind) are
    // waiting.
    bool try_push(T item) {
        {
            std::lock_guard lock(mu_);
            if (items_.size() >= capacity_) {
                return false;
            }
            items_.push_back(std::move(item));
        }
        cv_.notify_one();
        return true;
    }

    void push_control(T item) {
        {
            std::lock_guard lock(mu_);
            items_.push_back(std::move(item));
        }
        cv_.notify_one();
    }

    // The next item, or nullopt after `timeout` with nothing queued.
    template <typename Rep, typename Period>
    std::optional<T> pop_for(std::chrono::duration<Rep, Period> timeout) {
        std::unique_lock lock(mu_);
        if (!cv_.wait_for(lock, timeout, [this] { return !items_.empty(); })) {
            return std::nullopt;
        }
        T item = std::move(items_.front());
        items_.pop_front();
        return item;
    }

    std::size_t size() const {
        std::lock_guard lock(mu_);
        return items_.size();
    }

  private:
    const std::size_t capacity_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::deque<T> items_;
};

}  // namespace mm::io

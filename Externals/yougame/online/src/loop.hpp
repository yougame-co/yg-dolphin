// One thread runs everything in the library except the link engine's data path. Work from other
// threads (HTTP answers, WebSocket frames, link engine lines, the game's requests) is posted here.
#pragma once
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <utility>

namespace ygonline {
class Loop {
public:
  using Task = std::function<void()>;
  virtual ~Loop() = default;

  // From any thread.
  void post(Task task) {
    std::lock_guard lock(m_);
    if (stopped_) return;
    tasks_.push_back(std::move(task));
    cv_.notify_one();
  }
  void stop() {
    std::lock_guard lock(m_);
    stopped_ = true;
    cv_.notify_one();
  }
  // After run() has joined: release captures without running abandoned work or holding m_.
  void clear() {
    std::deque<Task> tasks;
    { std::lock_guard lock(m_); tasks.swap(tasks_); }
    timers_.clear();
  }

  // From the loop's own thread. Timers run in the order they are due.
  uint64_t after(int64_t ms, Task task) {
    const uint64_t id = ++next_;
    timers_.emplace(std::make_pair(now() + (ms > 0 ? ms : 0), id), std::move(task));
    return id;
  }
  void cancel(uint64_t id) {
    for (auto it = timers_.begin(); it != timers_.end(); ++it)
      if (it->first.second == id) {
        timers_.erase(it);
        return;
      }
  }
  // Milliseconds; only differences mean anything.
  virtual int64_t now() const {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
  }
  // Milliseconds since 1970, for what is kept between starts.
  virtual int64_t wall() const {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
  }

  // Everything that is due now. The real thread and the tests both go through it.
  void turn() {
    std::deque<Task> batch;
    {
      std::lock_guard lock(m_);
      batch.swap(tasks_);
    }
    for (Task& task : batch) one(task);
    while (!timers_.empty() && timers_.begin()->first.first <= now()) {
      Task task = std::move(timers_.begin()->second);
      timers_.erase(timers_.begin());
      one(task);
    }
  }
  void run() {
    for (;;) {
      turn();
      std::unique_lock lock(m_);
      if (stopped_) return;
      if (!tasks_.empty()) continue;
      int64_t wait = 1000;
      if (!timers_.empty()) wait = std::min(wait, timers_.begin()->first.first - now());
      if (wait > 0) cv_.wait_for(lock, std::chrono::milliseconds(wait));
    }
  }

private:
  // Out of memory or the like in one task never ends the game.
  static void one(Task& task) {
    try {
      task();
    } catch (...) {
    }
  }
  std::mutex m_;
  std::condition_variable cv_;
  std::deque<Task> tasks_;
  std::map<std::pair<int64_t, uint64_t>, Task> timers_;
  uint64_t next_ = 0;
  bool stopped_ = false;
};
}  // namespace ygonline

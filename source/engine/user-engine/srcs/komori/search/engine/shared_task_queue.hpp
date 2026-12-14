#ifndef KOMORI_SEARCH_ENGINE_SHARED_TASK_QUEUE_HPP_
#define KOMORI_SEARCH_ENGINE_SHARED_TASK_QUEUE_HPP_

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>

#include "komori/search/core/search_core.hpp"
#include "komori/shogi/node.hpp"

namespace komori::search {

class SharedTaskQueue {
  using Task = std::function<void(Node&, SearchCore&)>;

 public:
  SharedTaskQueue() = default;

  void Reset() {
    const std::lock_guard lock{mutex_};
    stop_ = false;
    tasks_.clear();
  }

  /// Stop() 後は追加せず false を返す。
  [[nodiscard]]
  bool AddTask(const Task& task) {
    const std::lock_guard lock{mutex_};
    if (stop_) {
      return false;
    }
    tasks_.push_back(task);
    cv_.notify_one();
    return true;
  }

  void Work(Node& n, SearchCore& core) {
    while (true) {
      Task task{};
      {
        std::unique_lock lock{mutex_};
        cv_.wait(lock, [this] { return stop_ || !tasks_.empty(); });
        if (stop_) {
          return;
        }
        task = std::move(tasks_.front());
        tasks_.pop_front();
      }
      task(n, core);
    }
  }

  void Stop() {
    const std::lock_guard lock{mutex_};
    stop_ = true;
    cv_.notify_all();
  }

 private:
  std::mutex mutex_{};
  std::condition_variable cv_{};
  std::deque<Task> tasks_{};
  bool stop_{};
};

}  // namespace komori::search

#endif  // KOMORI_SEARCH_ENGINE_SHARED_TASK_QUEUE_HPP_

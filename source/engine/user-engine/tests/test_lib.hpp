#ifndef KOMORI_TEST_LIB_HPP_
#define KOMORI_TEST_LIB_HPP_

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>

#include <thread.h>

#include "komori/common/barrier.hpp"
#include "komori/shogi/move_picker.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/typedefs.hpp"

using komori::Barrier;

template <typename... Tasks>
inline bool ParallelExecute(std::chrono::milliseconds time_limit_ms, Tasks&&... tasks) {
  std::atomic<std::uint32_t> num_finished{};
  std::thread threads[] = {std::thread([&]() {
    std::forward<Tasks>(tasks)();
    num_finished++;
  })...};

  const auto end_tp = std::chrono::steady_clock::now() + time_limit_ms;
  do {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  } while (std::chrono::steady_clock::now() < end_tp && num_finished < sizeof...(Tasks));

  const bool all_finished = num_finished == sizeof...(Tasks);
  for (auto& t : threads) {
    if (t.joinable()) {
      if (all_finished) {
        t.join();
      } else {
        t.detach();
      }
    }
  }

  return all_finished;
}

/// Position は手数を Threads[0]->nodes に数える。探索のNodeCountersもそれを指させ、node上限や監視を本番と揃える。
inline std::atomic_uint64_t& ResetSearchNodes(std::uint64_t initial = 0) {
  auto& nodes = Threads[0]->nodes;
  nodes.store(initial);
  return nodes;
}

/// 探索が進めた node 数で進む時計。期限で切れる動作を確かめるテストが実時計の代わりに渡すと、機械の速さに依らず、
/// いつも同じところで期限を迎える。根の読みは終わりに node 数を戻すので、増えた分だけを足す。
class NodeClock {
 public:
  static constexpr std::uint64_t kNodesPerMs = 1000;

  explicit NodeClock(const std::atomic_uint64_t& nodes) : nodes_{nodes}, last_nodes_{nodes.load()} {}

  std::uint64_t NowMs() {
    const std::uint64_t nodes = nodes_.load();
    passed_nodes_ += nodes - std::min(nodes, std::exchange(last_nodes_, nodes));
    return passed_nodes_ / kNodesPerMs;
  }

 private:
  const std::atomic_uint64_t& nodes_;
  std::uint64_t last_nodes_;
  std::uint64_t passed_nodes_{0};
};

/// 定数を返すcallbackは必ずこれを使う。lambdaは書くたびに別の型になり、受け取るtemplateが
/// 個別に実体化されて test の compile が数倍遅くなる。
template <bool kValue>
struct ConstantPredicate {
  constexpr bool operator()() const { return kValue; }
  constexpr bool operator()(const komori::Node& /* n */) const { return kValue; }
  constexpr bool operator()(const komori::MovesFromRoot& /* moves */) const { return kValue; }
};

inline constexpr ConstantPredicate<true> kAlwaysTrue{};
inline constexpr ConstantPredicate<false> kAlwaysFalse{};

struct TestNode {
  TestNode(const std::string& sfen, komori::NodeType root_node_type) {
    p_.set(sfen, &si_, Threads[0]);
    n_ = std::make_unique<komori::Node>(p_, root_node_type, 33, 4);
    mp_ = std::make_unique<komori::MovePicker>(*n_);
  }

  komori::Node* operator->() { return &*n_; }
  komori::Node& operator*() { return *n_; }

  Position& Pos() { return n_->Pos(); }
  const Position& Pos() const { return n_->Pos(); }

  komori::MovePicker& MovePicker() { return *mp_; }

 private:
  Position p_;
  StateInfo si_;
  std::unique_ptr<komori::Node> n_;
  std::unique_ptr<komori::MovePicker> mp_;
};

template <PieceType... Pts>
inline constexpr Hand MakeHand() {
  PieceType pts[sizeof...(Pts)]{Pts...};
  Hand hand = HAND_ZERO;

  for (const auto& pt : pts) {
    add_hand(hand, pt);
  }
  return hand;
}

#endif  // KOMORI_TEST_LIB_HPP_

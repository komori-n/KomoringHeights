#ifndef KOMORI_TESTS_SEARCH_PV_COMPLETED_STATE_TEST_HELPER_HPP_
#define KOMORI_TESTS_SEARCH_PV_COMPLETED_STATE_TEST_HELPER_HPP_

#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "komori/search/core/search_core.hpp"

namespace komori::search {
// 製品側に変更用APIを持たせず、公開API(TryPackと公開constructor)だけで値を差し替える。

inline bool TrySetPvContextForTest(PvCompletedState& state, const PvWitnessContext& context) {
  const auto next = PvCompletedState::TryPack(context, static_cast<NodeValue>(state.Update()), state.GetMove());
  if (!next) {
    return false;
  }
  state = *next;
  return true;
}
inline bool TrySetPvUpdateForTest(PvCompletedState& state, const NodeValue& update) {
  const auto next = PvCompletedState::TryPack(state.Context(), update, state.GetMove());
  if (!next) {
    return false;
  }
  state = *next;
  return true;
}
inline bool TrySetPvContextForTest(PvWitnessNode& node, const PvWitnessContext& context) {
  return !node.IsPooled() && TrySetPvContextForTest(node.state, context);
}
inline bool TrySetPvUpdateForTest(PvWitnessNode& node, const NodeValue& update) {
  return !node.IsPooled() && TrySetPvUpdateForTest(node.state, update);
}

inline std::optional<PvCompletedState> PvStateForTest(const PvProofCertificateNode& node) {
  if (!node.PvMemoryReady()) {
    return std::nullopt;
  }
  return PvCompletedState::TryPack(node.Context(), static_cast<NodeValue>(node.Update()), node.Selected());
}
inline std::vector<PvProofCertificateNode::Edge> PvChildrenForTest(const PvProofCertificateNode& node) {
  const auto view = node.Children();
  std::vector<PvProofCertificateNode::Edge> children;
  if (!view.empty()) {
    children.assign(view.begin(), view.end());
  }
  return children;
}
/// 新しい独立snapshotを作って差し替える。pool内nodeと、メモリ予算に拒否された差替えは失敗にする。
inline bool AssignPvSnapshotForTest(PvProofCertificateNode& node,
                                    const PvCompletedState& state,
                                    std::vector<PvProofCertificateNode::Edge> children,
                                    PvNodePtr<const PvWitnessNode> witness,
                                    std::uint64_t count) {
  if (node.IsPooled()) {
    return false;
  }
  PvProofCertificateNode next{state, std::move(children), std::move(witness), count};
  if (!next.PvMemoryReady()) {
    return false;
  }
  node = std::move(next);
  return true;
}
inline bool TrySetPvContextForTest(PvProofCertificateNode& node, const PvWitnessContext& context) {
  auto state = PvStateForTest(node);
  return state && TrySetPvContextForTest(*state, context) &&
         AssignPvSnapshotForTest(node, *state, PvChildrenForTest(node), node.Witness(), node.NodeCount());
}
inline bool TrySetPvUpdateForTest(PvProofCertificateNode& node, const NodeValue& update) {
  auto state = PvStateForTest(node);
  return state && TrySetPvUpdateForTest(*state, update) &&
         AssignPvSnapshotForTest(node, *state, PvChildrenForTest(node), node.Witness(), node.NodeCount());
}
inline bool TrySetPvStateForTest(PvProofCertificateNode& node, const PvCompletedState& state) {
  return AssignPvSnapshotForTest(node, state, PvChildrenForTest(node), node.Witness(), node.NodeCount());
}
inline bool SetPvSelectedForTest(PvProofCertificateNode& node, Move move) {
  auto state = PvStateForTest(node);
  if (!state) {
    return false;
  }
  state->SetMove(move);
  return AssignPvSnapshotForTest(node, *state, PvChildrenForTest(node), node.Witness(), node.NodeCount());
}
inline bool TrySetPvChildrenForTest(PvProofCertificateNode& node, std::vector<PvProofCertificateNode::Edge> children) {
  const auto state = PvStateForTest(node);
  return state && AssignPvSnapshotForTest(node, *state, std::move(children), node.Witness(), node.NodeCount());
}
inline bool TrySetPvWitnessForTest(PvProofCertificateNode& node, PvNodePtr<const PvWitnessNode> witness) {
  const auto state = PvStateForTest(node);
  return state && AssignPvSnapshotForTest(node, *state, PvChildrenForTest(node), std::move(witness), node.NodeCount());
}
inline bool SetPvNodeCountForTest(PvProofCertificateNode& node, std::uint64_t count) {
  const auto state = PvStateForTest(node);
  return state && AssignPvSnapshotForTest(node, *state, PvChildrenForTest(node), node.Witness(), count);
}

/// 公開観測だけで見たcompact形。pool内nodeと、末端の形をした独立snapshotが対象。
inline bool IsPvCompactForTest(const PvProofCertificateNode& node) {
  return node.IsPooled() ||
         (node.Update().len == MateLen::Zero() && node.Context().type == NodeType::kAndNode &&
          node.Selected() == MOVE_NONE && node.NodeCount() == 1 && !node.Witness() && node.Children().empty());
}
/// 子が1件で、子の配列領域を別に持たない形。
inline bool HasPvInlineChildForTest(const PvProofCertificateNode& node) {
  return node.Children().size() == 1 && node.ChildCapacityBytes() == 0;
}

/// pool内handleの弱参照。公開API(owner/ticket)だけで期限切れを観測する。
template <typename T>
class PvTestWeakNodePtr {
 public:
  PvTestWeakNodePtr() = default;
  template <typename U, std::enable_if_t<std::is_convertible_v<U*, T*>, int> = 0>
  PvTestWeakNodePtr(const PvNodePtr<U>& value) : pointer_{value.get()}, ticket_{value.Ticket()} {  // NOLINT
    EXPECT_TRUE(value.IsPooled());
    if (auto* owner = value.OwnerIdentity()) {
      owner_ = owner->weak_from_this();
    }
  }
  PvNodePtr<T> lock() const {
    auto held = owner_.lock();
    if (!held || !held->TryRetain(ticket_)) {
      return {};
    }
    return PvNodePtr<T>::Adopt(std::move(held), pointer_, ticket_);
  }
  bool expired() const {
    const auto held = owner_.lock();
    return !held || !held->Alive(ticket_);
  }

 private:
  std::weak_ptr<PvNodeOwner> owner_;
  T* pointer_{};
  std::uint64_t ticket_{};
};

/// 試験での値変更も完成状態の検証を経由し、失敗を見逃さない。
template <typename Node, typename Fn>
void MutatePvCompletedContextForTest(Node& node, Fn&& fn) {
  auto value = node.Context();
  fn(value);
  EXPECT_TRUE(TrySetPvContextForTest(node, value));
}
template <typename Node, typename Fn>
void MutatePvCompletedUpdateForTest(Node& node, Fn&& fn) {
  auto value = static_cast<NodeValue>(node.Update());
  fn(value);
  EXPECT_TRUE(TrySetPvUpdateForTest(node, value));
}
/// 負例の子変更は新snapshotへ行い、公開済みH/共有Wを変更しない。
template <typename Fn>
void MutatePvProofChildrenForTest(PvProofCertificateNode& node, Fn&& fn) {
  auto children = PvChildrenForTest(node);
  fn(children);
  EXPECT_TRUE(TrySetPvChildrenForTest(node, std::move(children)));
}
}  // namespace komori::search
#endif  // KOMORI_TESTS_SEARCH_PV_COMPLETED_STATE_TEST_HELPER_HPP_

#ifndef KOMORI_SEARCH_PV_REPAIR_LOCAL_RESTORING_PROOF_HPP_
#define KOMORI_SEARCH_PV_REPAIR_LOCAL_RESTORING_PROOF_HPP_

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <mate/mate.h>

#include "komori/common/pv_candidate_order.hpp"
#include "komori/search/pv/certificate/interposition_certificate.hpp"
#include "komori/search/pv/rule/validation.hpp"

namespace komori::search {

struct PvLocalRestoringNode;
struct PvLocalReturnProof;
struct PvLocalRestoringEdge {
  Move move{MOVE_NONE};
  std::shared_ptr<const PvLocalRestoringNode> child;
  std::shared_ptr<const PvLocalReturnProof> excluded;
};

// H/通常Rへ変換しない専用領域。各辺は子Rまたは復元prefixの一方だけを所有する。
struct PvLocalRestoringNode {
  PvWitnessContext context{};
  bool returned{}, mated{};
  Depth anchor{kMaxDepthFromRoot};
  Move selected{MOVE_NONE};
  std::uint32_t height{};
  PieceCount unused{};
  PvOwnedCapacity<PvLocalRestoringEdge> children;
  bool PvMemoryReady() const { return children.AdoptCurrent(); }
};
struct PvLocalReturnProof {
  std::shared_ptr<const PvRestoringLoopHistory> history;
  Depth drop_parent_depth{};
  std::shared_ptr<const PvLocalRestoringNode> root;
};
struct PvLocalRestoringRule {
  std::shared_ptr<const PvRestoringLoopHistory> history;
  std::shared_ptr<const PvLocalRestoringNode> root;
};
struct PvLocalRestoringObservation {
  Move drop{MOVE_NONE};
  Depth parent{}, anchor{};
  Hand before{}, after{};
};
struct PvLocalRestoringStatus {
  const char* reason{"unknown"};
  std::uint64_t reads{}, prefix_attempts{}, prefix_completed{}, verified_exclusions{}, selected_exclusions{};
  std::uint64_t history_captures{}, direct_mate_children{}, direct_mate_reused{};
  std::uint64_t acquisition_reads{}, verification_reads{};
  std::uint32_t verified_height{UINT32_MAX};
  PvWitnessContext failed_context{};
  std::string first_rule_failure;
  PvOwnedCapacity<PvLocalRestoringObservation> selected;
  bool stopped{};
};

namespace local_restoring_detail {
inline bool LegalMove(const Node& n, Move move) {
  return move != MOVE_NONE && MoveList<LEGAL_ALL>{n.Pos()}.contains(move) &&
         (n.GetNodeType() != NodeType::kOrNode || n.Pos().gives_check(move));
}

// drop直後に凍結した登録済み祖先だけを使う。prefix内の新祖先を成功根拠へ足さない。
inline std::optional<Depth> Returned(const Node& n, const PvRestoringLoopHistory& frozen, Depth maximum) {
  if (n.RepetitionStartOrInferior()) {
    return std::nullopt;
  }
  std::optional<Depth> found;
  for (const auto& entry : frozen.repetitions) {
    const auto depth = static_cast<Depth>(entry[3]);
    const auto hand = static_cast<Hand>(entry[2]);
    if (depth <= maximum && entry[1] == n.BoardKey() && hand != n.OrHand() &&
        hand_is_equal_or_superior(n.OrHand(), hand)) {
      found = found ? std::min(*found, depth) : depth;
    }
  }
  return found;
}

template <typename Guide, typename Consume>
class Reader {
 public:
  Reader(Node& n, const Guide& guide, const Consume& consume, PvLocalRestoringStatus& status, std::uint64_t limit)
      : n_{n}, guide_{guide}, consume_{consume}, status_{status}, limit_{limit} {}

  bool Check() {
    if (status_.stopped) {
      return false;
    }
    if (status_.reads >= limit_) {
      status_.reason = "read_cap";
      status_.stopped = true;
      return false;
    }
    ++status_.reads;
    if (PvMemoryBudget::LimitHit() || !consume_() || !PvWorkBudget::ReadScope::Consume()) {
      status_.reason = PvMemoryBudget::LimitHit() ? "memory_cap" : "stop";
      status_.stopped = true;
      return false;
    }
    return true;
  }

  // p99 しきい値導入時点で超過している既存関数 (複雑度=116)。分割は行わない。
  // NOLINTNEXTLINE(readability-function-cognitive-complexity)
  std::shared_ptr<const PvLocalRestoringNode> Rule(std::uint32_t remaining) {
    if (!Check()) {
      return nullptr;
    }
    if (n_.RepetitionStartOrInferior()) {
      return Fail("repetition");
    }
    auto node = MakeNode();
    if (!node) {
      return nullptr;
    }
    const auto legal = std::make_unique<const MoveList<LEGAL_ALL>>(n_.Pos());
    if (n_.GetNodeType() == NodeType::kAndNode) {
      if (!n_.Pos().in_check()) {
        return Fail("not_checked");
      }
      if (legal->size() == 0) {
        node->mated = true;
        node->unused = Count(n_.OrHand());
        return Check() ? node : nullptr;
      }
      if (!remaining || n_.GetDepth() >= kMaxDepthFromRoot - 1) {
        return Fail("depth_cap");
      }
      if (!node->children.reserve(legal->size())) {
        return Fail("memory_cap");
      }
      std::uint32_t retained = 0;
      std::size_t selected_slot = legal->size();
      for (const auto move : *legal) {
        if (!node->children.emplace_back(PvLocalRestoringEdge{move, nullptr, nullptr})) {
          return Fail("memory_cap");
        }
      }
      const auto read_edge = [&](std::size_t slot, bool block) {
        if (!Check()) {
          return false;
        }
        const auto move = node->children[slot].move;
        const auto parent_depth = n_.GetDepth();
        const auto scope = n_.DoMoveScoped(move);
        std::shared_ptr<const PvLocalRestoringNode> child;
        std::shared_ptr<const PvLocalReturnProof> prefix;
        std::shared_ptr<const PvLocalRestoringNode> direct;
        // 確定済みの保持応手より表示を悪化させない物理mateなら、復元除外は必要ない。
        if (block && retained && remaining >= 2) {
          direct = DirectMate();
          if (direct && ComparePvCandidate(PvSide::kAttacker, direct->height + 1, direct->unused, node->height,
                                           node->unused) != PvOrder::kRhsBetter) {
            child = direct;
            ++status_.direct_mate_children;
          }
        }
        if (!child) {
          prefix = block ? Prefix(parent_depth) : nullptr;
          if (status_.stopped) {
            return false;
          }
          if (!prefix && direct) {
            // 同一read_edge・同一post-drop履歴で既に閉じた子Rを作り直さない。
            child = direct;
            ++status_.direct_mate_reused;
          } else {
            child = prefix ? nullptr : Rule(remaining - 1);
          }
        }
        if (!prefix && !child) {
          return false;
        }
        node->children[slot].child = child;
        node->children[slot].excluded = prefix;
        if (child) {
          if (!retained || child->height + 1 > node->height ||
              (child->height + 1 == node->height &&
               (child->unused > node->unused || (child->unused == node->unused && slot < selected_slot)))) {
            node->height = child->height + 1;
            node->unused = child->unused;
            node->selected = move;
            selected_slot = slot;
          }
          ++retained;
        }
        return true;
      };
      // 除外できない応手が未完成なら、合駒prefixを読む前にAND全体をunknownへ戻す。
      for (bool blocks : {false, true}) {
        for (std::size_t i = 0; i < node->children.size(); ++i) {
          const auto move = node->children[i].move;
          const bool block = is_drop(move) && IsInterposition(n_, move);
          if (block == blocks && !read_edge(i, block)) {
            return nullptr;
          }
        }
      }
      // 合法応手があるのに全除外して0手詰めとはしない。
      return retained && Check() ? node : Fail("all_excluded");
    }
    if (!remaining || n_.GetDepth() >= kMaxDepthFromRoot - 1) {
      return Fail("depth_cap");
    }
    const auto try_move = [&](Move move) -> std::shared_ptr<const PvLocalRestoringNode> {
      if (!Check()) {
        return nullptr;
      }
      const auto scope = n_.DoMoveScoped(move);
      const auto child = Rule(remaining - 1);
      if (status_.stopped || !child) {
        return nullptr;
      }
      node->selected = move;
      node->height = child->height + 1;
      node->unused = child->unused;
      if (!node->children.emplace_back(PvLocalRestoringEdge{move, child, nullptr})) {
        return Fail("memory_cap");
      }
      return Check() ? node : nullptr;
    };
    // 物理mateが閉じるなら、不要なguide/TT読取や他候補生成へ進まない。
    const auto mate = n_.Pos().in_check() ? MOVE_NONE : Mate::mate_1ply_for_pv(n_.Pos());
    if (mate != MOVE_NONE && legal->contains(mate) && n_.Pos().gives_check(mate)) {
      const auto completed = try_move(mate);
      if (completed || status_.stopped) {
        return completed;
      }
    }
    const auto preferred = guide_(n_);
    if (status_.stopped) {
      return nullptr;
    }
    std::vector<Move> candidates;
    if (preferred && *preferred != mate && legal->contains(*preferred) && n_.Pos().gives_check(*preferred)) {
      candidates.push_back(*preferred);
    }
    for (const auto move : *legal) {
      if (move != mate && (!preferred || move != *preferred) && !is_drop(move) &&
          n_.Pos().piece_on(to_sq(move)) != NO_PIECE && n_.Pos().gives_check(move)) {
        candidates.push_back(move);
      }
    }
    for (const auto move : candidates) {
      const auto completed = try_move(move);
      if (completed || status_.stopped) {
        return completed;
      }
    }
    if (status_.first_rule_failure.empty()) {
      status_.first_rule_failure = n_.Pos().sfen();
    }
    return Fail("no_rule");
  }

  std::shared_ptr<const PvLocalReturnProof> Prefix(Depth drop_parent_depth) {
    ++status_.prefix_attempts;
    // 失敗する候補では全32768slotのsnapshotを作らない。取得中は登録depthで凍結範囲を絞る。
    auto root = PrefixNode(drop_parent_depth, 0);
    if (!root || !Check()) {
      return nullptr;
    }
    auto proof = MakePvMemoryOwned<PvLocalReturnProof>(sizeof(PvLocalReturnProof) + 96);
    if (!proof) {
      return nullptr;
    }
    ++status_.history_captures;
    proof->history = CapturePvRestoringLoopHistory(n_);
    proof->drop_parent_depth = drop_parent_depth;
    proof->root = std::move(root);
    // 全scopeがpost-dropへ戻った完全履歴を保存し、従来Verifierで全葉を独立に検証する。
    if (!proof->history || !Check()) {
      return nullptr;
    }
    ++status_.prefix_completed;
    return proof;
  }

 private:
  std::shared_ptr<const PvLocalRestoringNode> DirectMate() {
    if (!Check() || n_.GetNodeType() != NodeType::kOrNode || n_.RepetitionStartOrInferior() ||
        n_.GetDepth() >= kMaxDepthFromRoot - 1 || n_.Pos().in_check()) {
      return nullptr;
    }
    const auto move = Mate::mate_1ply_for_pv(n_.Pos());
    if (!LegalMove(n_, move)) {
      return nullptr;
    }
    auto node = MakeNode();
    if (!node) {
      return nullptr;
    }
    const auto scope = n_.DoMoveScoped(move);
    if (n_.RepetitionStartOrInferior() || !n_.Pos().in_check() || MoveList<LEGAL_ALL>{n_.Pos()}.size() != 0) {
      return nullptr;
    }
    auto leaf = MakeNode();
    if (!leaf) {
      return nullptr;
    }
    leaf->mated = true;
    leaf->unused = Count(n_.OrHand());
    node->selected = move;
    node->height = 1;
    node->unused = leaf->unused;
    if (!node->children.emplace_back(PvLocalRestoringEdge{move, leaf, nullptr}) || !Check()) {
      return nullptr;
    }
    return node;
  }
  std::shared_ptr<PvLocalRestoringNode> MakeNode() {
    auto result = MakePvMemoryOwned<PvLocalRestoringNode>(sizeof(PvLocalRestoringNode) + 96);
    if (result) {
      result->context = detail::InterpositionProofContext(n_);
    }
    return result;
  }
  std::shared_ptr<const PvLocalRestoringNode> Fail(const char* reason) {
    if (!status_.stopped) {
      status_.reason = reason;
      status_.failed_context = detail::InterpositionProofContext(n_);
    }
    return nullptr;
  }
  std::shared_ptr<const PvLocalRestoringNode> PrefixNode(Depth maximum, Depth relative) {
    if (!Check()) {
      return nullptr;
    }
    auto node = MakeNode();
    if (!node) {
      return nullptr;
    }
    if (const auto target = n_.RegisteredStrictSuperiorBefore(maximum)) {
      node->returned = true;
      node->anchor = *target;
      return Check() ? node : nullptr;
    }
    if (relative >= kPvProofReadDepthLimit || n_.GetDepth() >= kMaxDepthFromRoot - 1 ||
        n_.RepetitionStartOrInferior()) {
      return Fail("prefix_incomplete");
    }
    if (n_.GetNodeType() == NodeType::kOrNode) {
      // 合駒の捕獲を含む合法な王手捕獲を先に試す。TTの詰み手を復元戦略と決め付けない。
      std::vector<Move> candidates;
      for (const auto move : MoveList<LEGAL_ALL>{n_.Pos()}) {
        if (!is_drop(move) && n_.Pos().piece_on(to_sq(move)) != NO_PIECE && n_.Pos().gives_check(move)) {
          candidates.push_back(move);
        }
      }
      if (!n_.MovesFromStart().empty() && is_drop(n_.MovesFromStart().back())) {
        const auto target = to_sq(n_.MovesFromStart().back());
        std::stable_sort(candidates.begin(), candidates.end(),
                         [&](Move a, Move b) { return (to_sq(a) == target) > (to_sq(b) == target); });
      }
      const auto hint = guide_(n_);
      if (hint && LegalMove(n_, *hint) && std::find(candidates.begin(), candidates.end(), *hint) == candidates.end()) {
        candidates.push_back(*hint);
      }
      for (const auto move : candidates) {
        if (!Check()) {
          return nullptr;
        }
        const auto scope = n_.DoMoveScoped(move);
        const auto child = PrefixNode(maximum, relative + 1);
        if (status_.stopped) {
          return nullptr;
        }
        if (!child) {
          continue;
        }
        if (!node->children.emplace_back(PvLocalRestoringEdge{move, child, nullptr})) {
          return nullptr;
        }
        node->selected = move;
        return Check() ? node : nullptr;
      }
      return Fail("prefix_guide");
    }
    const auto legal = std::make_unique<const MoveList<LEGAL_ALL>>(n_.Pos());
    if (!n_.Pos().in_check() || legal->size() == 0) {
      return Fail("prefix_not_returned");
    }
    if (!node->children.reserve(legal->size())) {
      return nullptr;
    }
    for (const auto move : *legal) {
      const auto scope = n_.DoMoveScoped(move);
      const auto child = PrefixNode(maximum, relative + 1);
      if (!child || !node->children.emplace_back(PvLocalRestoringEdge{move, child, nullptr})) {
        return nullptr;
      }
    }
    return Check() ? node : nullptr;
  }
  Node& n_;
  const Guide& guide_;
  const Consume& consume_;
  PvLocalRestoringStatus& status_;
  std::uint64_t limit_;
};

struct Evaluation {
  std::uint32_t height{};
  PieceCount unused{};
  std::uint64_t excluded{};
};

// 取得側guide/TTに触らず、全辺・物理終端・凍結祖先を実履歴で再計算する。
template <typename Consume>
class Verifier {
 public:
  Verifier(Node& n, const Consume& consume, PvLocalRestoringStatus& status, std::uint64_t limit)
      : n_{n}, consume_{consume}, status_{status}, limit_{limit} {}
  std::optional<Evaluation> Rule(const std::shared_ptr<const PvLocalRestoringNode>& node, Depth relative = 0) {
    if (!Enter(node, relative)) {
      return std::nullopt;
    }
    const auto scope = Defer([&] { active_.pop_back(); });
    if (node->returned || n_.RepetitionStartOrInferior()) {
      return std::nullopt;
    }
    const auto legal = std::make_unique<const MoveList<LEGAL_ALL>>(n_.Pos());
    Evaluation value;
    if (n_.GetNodeType() == NodeType::kAndNode) {
      if (!n_.Pos().in_check()) {
        return std::nullopt;
      }
      if (legal->size() == 0) {
        value.unused = Count(n_.OrHand());
        return node->mated && node->children.empty() && node->selected == MOVE_NONE && node->height == 0 &&
                       node->unused == value.unused && Check()
                   ? std::optional{value}
                   : std::nullopt;
      }
      if (node->mated || node->children.size() != legal->size()) {
        return std::nullopt;
      }
      if (n_.GetDepth() >= kMaxDepthFromRoot - 1) {
        return std::nullopt;
      }
      bool selected = false, retained = false;
      std::uint32_t maximum = 0;
      std::size_t i = 0;
      for (const auto move : *legal) {
        const auto& edge = node->children[i++];
        if (edge.move != move || static_cast<bool>(edge.child) == static_cast<bool>(edge.excluded)) {
          return std::nullopt;
        }
        const bool block = is_drop(move) && IsInterposition(n_, move);
        const auto depth = n_.GetDepth();
        const auto moved = n_.DoMoveScoped(move);
        if (edge.excluded) {
          if (!block || !edge.excluded->history || edge.excluded->drop_parent_depth != depth ||
              !edge.excluded->history->Matches(n_) || !Prefix(edge.excluded->root, *edge.excluded->history, depth, 0)) {
            return std::nullopt;
          }
          ++value.excluded;
        } else {
          const auto child = Rule(edge.child, relative + 1);
          if (!child) {
            return std::nullopt;
          }
          retained = true;
          maximum = std::max(maximum, child->height + 1);
          value.excluded += child->excluded;
          if (node->selected == move) {
            value.height = child->height + 1;
            value.unused = child->unused;
            selected = true;
          }
        }
      }
      if (!retained || !selected || value.height != maximum) {
        return std::nullopt;
      }
    } else {
      if (n_.GetDepth() >= kMaxDepthFromRoot - 1 || node->mated || node->children.size() != 1 ||
          node->children[0].excluded || node->selected != node->children[0].move || !LegalMove(n_, node->selected)) {
        return std::nullopt;
      }
      const auto moved = n_.DoMoveScoped(node->selected);
      const auto child = Rule(node->children[0].child, relative + 1);
      if (!child) {
        return std::nullopt;
      }
      value = *child;
      ++value.height;
    }
    return value.height == node->height && value.unused == node->unused && Check() ? std::optional{value}
                                                                                   : std::nullopt;
  }
  bool Check() {
    if (status_.stopped) {
      return false;
    }
    if (++status_.reads > limit_ || PvMemoryBudget::LimitHit() || !consume_() || !PvWorkBudget::ReadScope::Consume()) {
      status_.stopped = true;
      status_.reason = "verify_stop";
      return false;
    }
    return true;
  }

 private:
  bool Enter(const std::shared_ptr<const PvLocalRestoringNode>& node, Depth relative) {
    if (!Check() || !node || relative > kPvProofReadDepthLimit ||
        node->context != detail::InterpositionProofContext(n_) || !node->children.AdoptCurrent() ||
        std::find(active_.begin(), active_.end(), node.get()) != active_.end()) {
      return false;
    }
    active_.push_back(node.get());
    return true;
  }
  bool Prefix(const std::shared_ptr<const PvLocalRestoringNode>& node,
              const PvRestoringLoopHistory& frozen,
              Depth maximum,
              Depth relative) {
    if (!Enter(node, relative)) {
      return false;
    }
    const auto scope = Defer([&] { active_.pop_back(); });
    if (node->mated) {
      return false;
    }
    if (node->returned) {
      const auto target = Returned(n_, frozen, maximum);
      return target && node->anchor == *target && node->children.empty() && node->selected == MOVE_NONE && Check();
    }
    if (n_.RepetitionStartOrInferior()) {
      return false;
    }
    if (n_.GetDepth() >= kMaxDepthFromRoot - 1) {
      return false;
    }
    if (n_.GetNodeType() == NodeType::kOrNode) {
      if (node->children.size() != 1 || node->selected != node->children[0].move || node->children[0].excluded ||
          !LegalMove(n_, node->selected)) {
        return false;
      }
      const auto moved = n_.DoMoveScoped(node->selected);
      return Prefix(node->children[0].child, frozen, maximum, relative + 1) && Check();
    }
    const auto legal = std::make_unique<const MoveList<LEGAL_ALL>>(n_.Pos());
    if (!n_.Pos().in_check() || legal->size() == 0 || node->children.size() != legal->size()) {
      return false;
    }
    std::size_t i = 0;
    for (const auto move : *legal) {
      const auto& edge = node->children[i++];
      if (edge.move != move || edge.excluded) {
        return false;
      }
      const auto moved = n_.DoMoveScoped(move);
      if (!Prefix(edge.child, frozen, maximum, relative + 1)) {
        return false;
      }
    }
    return Check();
  }
  Node& n_;
  const Consume& consume_;
  PvLocalRestoringStatus& status_;
  std::uint64_t limit_;
  std::vector<const PvLocalRestoringNode*> active_;
};
}  // namespace local_restoring_detail

template <typename Guide, typename Consume>
inline std::shared_ptr<const PvLocalRestoringRule> AcquirePvLocalRestoringRule(Node& n,
                                                                               std::uint32_t maximum,
                                                                               const Guide& guide,
                                                                               const Consume& consume,
                                                                               PvLocalRestoringStatus& status,
                                                                               std::uint64_t limit) {
  if (!n.HasReceiptSupportedHistory()) {
    return nullptr;
  }
  auto proof = MakePvMemoryOwned<PvLocalRestoringRule>(sizeof(PvLocalRestoringRule) + 96);
  if (!proof) {
    return nullptr;
  }
  proof->history = CapturePvRestoringLoopHistory(n);
  if (!proof->history) {
    return nullptr;
  }
  local_restoring_detail::Reader reader{n, guide, consume, status, limit};
  proof->root = reader.Rule(std::min<std::uint32_t>(maximum, kPvProofReadDepthLimit - 1));
  return proof->root && reader.Check() ? proof : nullptr;
}

template <typename Consume>
inline std::optional<local_restoring_detail::Evaluation> VerifyPvLocalRestoringRule(
    Node& n,
    const std::shared_ptr<const PvLocalRestoringRule>& proof,
    const Consume& consume,
    PvLocalRestoringStatus& status,
    std::uint64_t limit) {
  if (!proof || !proof->history || !proof->history->Matches(n)) {
    return std::nullopt;
  }
  local_restoring_detail::Verifier verifier{n, consume, status, limit};
  const auto result = verifier.Rule(proof->root);
  if (result && verifier.Check()) {
    status.verified_exclusions = result->excluded;
    status.verified_height = result->height;
    return result;
  }
  return std::nullopt;
}

template <typename Guide, typename Consume>
// NOLINTNEXTLINE(readability-function-size)
inline std::optional<PvRestoringLoopDisplay> ReadPvLocalRestoringDisplay(Node& n,
                                                                         std::size_t previous_length,
                                                                         PieceCount previous_unused,
                                                                         const Guide& guide,
                                                                         const Consume& consume,
                                                                         PvLocalRestoringStatus& status,
                                                                         std::uint64_t limit) {
  if (previous_length == 0) {
    return std::nullopt;
  }
  const auto proof = AcquirePvLocalRestoringRule(n, previous_length - 1, guide, consume, status, limit);
  status.acquisition_reads = status.reads;
  if (!proof) {
    return std::nullopt;
  }
  const auto verified = VerifyPvLocalRestoringRule(n, proof, consume, status, limit);
  status.verification_reads = status.reads - status.acquisition_reads;
  if (!verified || !verified->excluded || verified->height >= previous_length || verified->unused > previous_unused) {
    return std::nullopt;
  }
  PvRestoringLoopDisplay result;
  for (auto node = proof->root; node && !node->mated;) {
    if (!consume()) {
      return std::nullopt;
    }
    for (const auto& edge : node->children) {
      if (edge.excluded) {
        ++status.selected_exclusions;
        auto leaf = edge.excluded->root;
        while (leaf && !leaf->returned) {
          if (!consume() || leaf->children.empty()) {
            return std::nullopt;
          }
          leaf = leaf->children[0].child;
        }
        if (!leaf) {
          return std::nullopt;
        }
        const auto& frozen = edge.excluded->history->repetitions;
        const auto target = std::find_if(frozen.begin(), frozen.end(), [&](const auto& entry) {
          return entry[1] == leaf->context[0] && entry[3] == static_cast<std::uint64_t>(leaf->anchor);
        });
        if (target == frozen.end() || !status.selected.emplace_back(PvLocalRestoringObservation{
                                          edge.move, edge.excluded->drop_parent_depth, leaf->anchor,
                                          static_cast<Hand>((*target)[2]), static_cast<Hand>(leaf->context[2])})) {
          return std::nullopt;
        }
      }
    }
    const auto found = std::find_if(node->children.begin(), node->children.end(),
                                    [&](const auto& edge) { return edge.move == node->selected && edge.child; });
    if (found == node->children.end()) {
      return std::nullopt;
    }
    result.moves.Push(found->move);
    node = found->child;
  }
  if (!status.selected_exclusions || result.moves.size() != verified->height ||
      !ValidatePvSuffix(n, result.moves, nullptr) || !IsStrictPvTerminal(n, result.moves)) {
    return std::nullopt;
  }
  {
    const auto undo = RollForwardScoped(n, Span<const Move>{&result.moves[0], result.moves.size()});
    result.unused = Count(n.OrHand());
  }
  if (result.unused != verified->unused || result.unused > previous_unused || !consume()) {
    return std::nullopt;
  }
  status.reason = "verified";
  return result;
}
}  // namespace komori::search

#endif  // KOMORI_SEARCH_PV_REPAIR_LOCAL_RESTORING_PROOF_HPP_

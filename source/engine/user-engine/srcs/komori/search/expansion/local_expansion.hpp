#ifndef KOMORI_SEARCH_EXPANSION_LOCAL_EXPANSION_HPP_
#define KOMORI_SEARCH_EXPANSION_LOCAL_EXPANSION_HPP_

#include <algorithm>
#include <array>
#include <bitset>
#include <cassert>
#include <cstdint>
#include <optional>
#include <vector>

#include "komori/common/ranges.hpp"
#include "komori/common/span.hpp"
#include "komori/search/expansion/child_results.hpp"
#include "komori/search/expansion/edge_cost.hpp"
#include "komori/search/expansion/expansion_view.hpp"
#include "komori/search/expansion/initial_estimation.hpp"
#include "komori/search/expansion/lazy_expansion_table.hpp"
#include "komori/search/expansion/move_result_comparer.hpp"
#include "komori/shogi/hands.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/obvious_final.hpp"
#include "komori/shogi/ordered_indices.hpp"
#include "komori/shogi/typedefs.hpp"
#include "komori/tt/transposition_table.hpp"

namespace komori::search {

/// 1 局面の子局面の生成、評価結果の更新、並び順、遅延展開を管理する。
// 添字は合法手 Span と固定容量コンテナで検証し、探索ホットパスに std::array::at() を追加しない。
// NOLINTBEGIN(cppcoreguidelines-pro-bounds-constant-array-index)
class LocalExpansion {
 private:
  class ResultComparer {
   public:
    ResultComparer() = default;
    ResultComparer(const LocalExpansion* self, Hand parent_or_hand, NodeType node_type)
        : self_{self}, comparer_{parent_or_hand, node_type} {}

    bool operator()(OrderedIndices::IndexType lhs, OrderedIndices::IndexType rhs) const;

   private:
    const LocalExpansion* self_{};
    MoveResultComparer comparer_{};
  };

  ResultComparer MakeComparer(const Node& n) const { return ResultComparer{this, n.OrHand(), n.GetNodeType()}; }

 public:
  struct MoveState {
    Move move{};  ///< 復元では書き換えない
    decltype(ExtMove::value) value{};
    PieceType captured_piece{};
    bool excluded{};
  };

  /// 局面と合法手は含めない。復元先は同じ局面・同じ合法手から構築した展開に限る。
  struct Snapshot {
    bool has_old_child{};
    std::uint32_t initialized_size{};
    std::vector<MoveState> moves;
    ChildResultsSnapshot children;
    LazyExpansionTable::Snapshot lazy;
  };

  using ResultOverlay = tt::SearchResult (*)(const void*, const Node&, Move, MateLen, const tt::RetrieveResult&);

  /// `overlay_proven_only` が true のとき、`Pn != 0` では `result_overlay` が結果を変えず副作用も持たないこと。
  template <LookupMode S = LookupMode::kRelaxed>
  LocalExpansion(LookupModeTag<S>,
                 Span<ExtMove> moves,
                 tt::TranspositionTable& tt,
                 const Node& n,
                 VisitState visit_state,
                 MateLen len,
                 const void* result_overlay_context = nullptr,
                 ResultOverlay result_overlay = nullptr,
                 bool overlay_proven_only = false)
      : mp_{moves}, child_results_{n.GetNodeType(), MakeComparer(n)} {
    const NodeType type = n.GetNodeType();
    const Color us = n.Us();
    const Square king_sq = n.AndKingSquare();
    detail::InitialAttackCache initial_attacks{n.Pos()};
    if (n.GetDepth() == 0) {
      detail::ResetSettledChecks();
    }
    // 王手の子には、読んだ後も経験則の pn の差を辺のコストとして足す(df-pn+)。初めて見る子は初期 pn に含まれる。
    edge_weight_ =
        type == NodeType::kOrNode && detail::tl_edge_cost_enabled ? detail::tl_settled_checks.edge_cost_weight : 0;

    // 同じ親局面の兄弟を先読みし、評価・snapshot取得は従来の順で行う。
    // ループ中の一時着手は必ず親を復元するため、先読みした盤面キーを後の履歴・TT読取りにも使う。
    // 遅延展開の表は relaxed 展開の break に関わらず全手で作るため、このループで作る。
    std::array<Key, kMaxMovesPerNode> board_keys;
    LazyExpansionTable::Builder lazy_builder{lazy_expansion_, n};
    for (const auto [i_raw, move] : WithIndex<std::uint32_t>(mp_)) {
      board_keys[i_raw] = tt.PrefetchAfter(n, move.move);
      lazy_builder.Add(i_raw, move.move,
                       [&](Square to) { return initial_attacks.Get(n.Pos(), to)[static_cast<std::size_t>(us)] != 0; });
    }

    if (detail::LazyPhiOpenThreshold() != 0) {
      lazy_open_phi_ = detail::LazyPhiOpenThreshold();
    } else if (type == NodeType::kOrNode && detail::tl_edge_cost_enabled) {
      lazy_open_phi_ = detail::kNonPromotionOpenPn;
      early_open_cost_ = detail::kNonPromotionOpenPn;
    }
    std::bitset<kMaxMovesPerNode> phi_opened_next;
    for (const auto [i_raw, move] : WithIndex<std::uint32_t>(mp_)) {
      assert(board_keys[i_raw] == n.BoardKeyAfter(move.move));
      // relaxed展開のbreakより後の手を評価しないよう、走査した時点で評価値を設定する。
      mp_[i_raw].value = EvaluateRoughly(us, king_sq, move.move);
      captured_pieces_[i_raw] = static_cast<std::uint8_t>(CapturedPieceType(n, move.move));
      ChildInitialEstimate initial{initial_attacks};
      auto result = RetrieveChildResult<S>(tt, n, move.move, len, board_keys[i_raw], result_overlay_context,
                                           result_overlay, overlay_proven_only, initial);
      if (edge_weight_ != 0 && !result.IsFinal()) {
        // TT が引けた子では、初期値のうち王手の経験則の pn だけを求める。
        const PnDn check_pn =
            initial.check_pn != kNoCheckPn ? initial.check_pn : CheckPnOf(n.Pos(), move.move, initial_attacks);
        edges_[i_raw] = detail::SaturateEdgeCost(detail::CheckEdgeCost(check_pn, edge_weight_));
      }
      const bool phi_opened = phi_opened_next[i_raw];
      auto action = HandleLazyExpansion<S>(i_raw, result, type, phi_opened);
      if (action == LazyAction::kContinue) {
        const auto maybe_final = ApplyObviousFinalCheck<S>(tt, n, move.move, visit_state, result, board_keys[i_raw]);
        if (maybe_final) {
          result = *maybe_final;
          action = HandleLazyExpansion<S>(i_raw, result, type, true);
        }
      }
      if (action != LazyAction::kSkip && !result.IsFinal() && result.Phi(type) >= lazy_open_phi_) {
        if (const auto maybe_next = lazy_expansion_.Next(i_raw)) {
          phi_opened_next.set(*maybe_next);
        }
      }

      child_results_.SetForInit(i_raw, result, action != LazyAction::kSkip);
      initialized_size_ = i_raw + 1;
      if (action == LazyAction::kSkip) {
        continue;
      }
      if (action == LazyAction::kBreak) {
        break;
      }
    }

    // 辺のコストは未決着の兄弟の最小との差にする(差にしない形より調整用の B+C が良かった)。
    if (edge_weight_ != 0) {
      PnDn lowest = kInfinitePnDn;
      for (std::uint32_t i_raw = 0; i_raw < initialized_size_; ++i_raw) {
        if (!child_results_[i_raw].IsFinal()) {
          lowest = std::min<PnDn>(lowest, edges_[i_raw]);
        }
      }
      for (std::uint32_t i_raw = 0; i_raw < initialized_size_; ++i_raw) {
        const auto& result = child_results_[i_raw];
        if (result.IsFinal()) {
          edges_[i_raw] = 0;
          continue;
        }
        edges_[i_raw] = static_cast<detail::EdgeCostValue>(edges_[i_raw] - lowest);
        if (result.GetUnknownData().visit_state != VisitState::kFirstVisit) {
          auto with_edge = result;
          with_edge.AddUnknownPn(edges_[i_raw]);
          child_results_.ReplaceForInit(i_raw, with_edge);
        }
      }
    }

    if (early_open_cost_ != 0 && phi_opened_next.any()) {
      for (std::uint32_t i_raw = 0; i_raw < initialized_size_; ++i_raw) {
        if (phi_opened_next[i_raw]) {
          AddEarlyOpenCost(i_raw);
        }
      }
    }

    child_results_.FinalizeInitialization();
  }

  LocalExpansion(const LocalExpansion&) = delete;
  LocalExpansion(LocalExpansion&&) = delete;
  LocalExpansion& operator=(const LocalExpansion&) = delete;
  LocalExpansion& operator=(LocalExpansion&&) = delete;
  ~LocalExpansion() = default;

  bool Empty() const { return child_results_.Empty(); }

  bool DoesHaveOldChild() const { return has_old_child_; }

  /// 並び順 `i` 番目の子へ渡す pn のしきい値から引く量。
  PnDn EdgeCostAt(std::uint32_t i) const { return RawEdgeCost(child_results_.RawIndex(i)); }

  Span<const ExtMove> Moves() const { return mp_; }

  Snapshot ToSnapshot() const {
    Snapshot snapshot;
    snapshot.has_old_child = has_old_child_;
    snapshot.initialized_size = initialized_size_;
    snapshot.moves.reserve(mp_.size());
    for (std::uint32_t i_raw = 0; i_raw < mp_.size(); ++i_raw) {
      snapshot.moves.push_back(
          {mp_[i_raw].move, mp_[i_raw].value, static_cast<PieceType>(captured_pieces_[i_raw]), excluded_[i_raw]});
    }
    snapshot.children = child_results_.ToSnapshot(mp_.size());
    snapshot.lazy = lazy_expansion_.ToSnapshot(mp_.size());
    return snapshot;
  }

  /// 同じ局面・同じ合法手から構築した展開にだけ使い、指し手と `initialized_size_` は書き換えない。
  /// 値の範囲は呼び出し側が検査する。
  void Restore(const Snapshot& snapshot) {
    assert(snapshot.moves.size() == mp_.size());
    has_old_child_ = snapshot.has_old_child;
    for (std::uint32_t i_raw = 0; i_raw < mp_.size() && i_raw < snapshot.moves.size(); ++i_raw) {
      mp_[i_raw].value = snapshot.moves[i_raw].value;
      captured_pieces_[i_raw] = static_cast<std::uint8_t>(snapshot.moves[i_raw].captured_piece);
      excluded_[i_raw] = snapshot.moves[i_raw].excluded;
    }
    child_results_.Restore(snapshot.children);
    lazy_expansion_.Restore(snapshot.lazy);
    early_opened_.reset();
  }

  ExpansionView<ResultComparer> GetView() const { return {mp_, child_results_}; }

  [[nodiscard]] std::optional<tt::SearchResult> GetResult(Move move) const {
    const auto i_raw = FindRawIndex(move);
    if (!i_raw) {
      return std::nullopt;
    }
    assert(child_results_.IsActive(*i_raw));
    if (!child_results_.IsActive(*i_raw)) {
      return std::nullopt;
    }
    return child_results_[*i_raw];
  }

  /// すでに除外されている手に対しては何もしない。
  void Exclude(Move move) {
    const auto i_raw = FindRawIndex(move);
    if (!i_raw || excluded_[*i_raw]) {
      return;
    }

    excluded_.set(*i_raw);
    if (!child_results_.IsActive(*i_raw)) {
      return;
    }

    child_results_.Deactivate(*i_raw);
    if (std::optional<std::uint32_t> maybe_next = NextUnexcluded(*i_raw)) {
      const std::uint32_t next_j_raw = *maybe_next;
      if (!child_results_.IsActive(next_j_raw)) {
        child_results_.Activate(next_j_raw);
      }
    } else {
      lazy_expansion_.Remove(*i_raw);
    }
  }

  /// 走査済みの遅延候補を公開し、全候補を走査済みなら true を返す。
  bool RevealAll() {
    child_results_.ActivateAll(initialized_size_, [this](std::uint32_t i_raw) { return !excluded_[i_raw]; });
    return initialized_size_ == mp_.size();
  }

  /// 並び順 `i` 番目（0-indexed）の子を `search_result` で更新し、`tt` が非 null なら TT にも書く。
  /// `!Empty()` かつ `i` が未除外であり、`child_board_key` 指定時は現在の `n` と更新手から得たキーであること。
  void Update(tt::TranspositionTable* tt,
              const Node& n,
              std::uint32_t i,
              const tt::SearchResult& search_result,
              std::optional<Key> child_board_key = std::nullopt) {
    const std::uint32_t i_raw = child_results_.RawIndex(i);
    const bool orig_was_final = child_results_[i_raw].IsFinal();

    if (tt) {
      if (child_board_key) {
        tt->StoreAfter(n, mp_[i_raw].move, search_result, *child_board_key);
      } else {
        tt->StoreAfter(n, mp_[i_raw].move, search_result);
      }
    }
    if (const PnDn edge_cost = RawEdgeCost(i_raw); edge_cost != 0 && !search_result.IsFinal()) {
      auto with_edge = search_result;
      with_edge.AddUnknownPn(edge_cost);
      child_results_.Update(i, with_edge);
    } else {
      child_results_.Update(i, search_result);
    }

    if (!search_result.IsFinal() && child_results_[i_raw].Phi(n.GetNodeType()) >= lazy_open_phi_) {
      if (std::optional<std::uint32_t> maybe_next = NextUnexcluded(i_raw)) {
        if (!child_results_.IsActive(*maybe_next)) {
          if (early_open_cost_ != 0) {
            AddEarlyOpenCost(*maybe_next);
          }
          child_results_.Activate(*maybe_next);
        }
      }
    }

    if (!orig_was_final && search_result.IsFinal()) {
      if (n.GetNodeType() == NodeType::kOrNode && detail::tl_edge_cost_enabled) {
        detail::RecordSettledCheck(search_result.Pn() == 0);
      }
      lazy_expansion_.Remove(i_raw);
      if (std::optional<std::uint32_t> maybe_next = NextUnexcluded(i_raw)) {
        const std::uint32_t next_j_raw = *maybe_next;

        if (!child_results_.IsActive(next_j_raw)) {
          child_results_.Activate(next_j_raw);
        }
      }
    }
  }

  /// active な手に対して `rhs` の final 結果を反映する。
  void MergeFinal(const LocalExpansion& rhs, const Node& n) {
    std::array<std::uint32_t, kMaxMovesPerNode> sorted_raw_indices;
    for (std::uint32_t i_raw = 0; i_raw < mp_.size(); ++i_raw) {
      sorted_raw_indices[i_raw] = i_raw;
    }
    const auto sorted_end = sorted_raw_indices.begin() + mp_.size();
    std::sort(sorted_raw_indices.begin(), sorted_end,
              [this](std::uint32_t lhs, std::uint32_t rhs) { return mp_[lhs].move < mp_[rhs].move; });

    std::array<tt::SearchResult, kMaxMovesPerNode> updates;
    std::array<bool, kMaxMovesPerNode> has_update{};
    const MoveResultComparer comparer{n.OrHand(), n.GetNodeType()};
    for (const std::uint32_t rhs_i_raw : rhs.child_results_) {
      const auto& result = rhs.child_results_[rhs_i_raw];
      if (!result.IsFinal()) {
        continue;
      }

      const Move move = rhs.mp_[rhs_i_raw].move;
      const auto itr =
          std::lower_bound(sorted_raw_indices.begin(), sorted_end, move,
                           [this](std::uint32_t i_raw, Move move_to_find) { return mp_[i_raw].move < move_to_find; });
      if (itr == sorted_end || mp_[*itr].move != move) {
        continue;
      }

      const std::uint32_t i_raw = *itr;
      if (!child_results_.IsActive(i_raw)) {
        continue;
      }
      const auto& current_result = child_results_[i_raw];
      const ExtMove ext_move = mp_[i_raw];
      if (current_result.IsFinal() &&
          !comparer(MakeMoveResult(n, result, ext_move), MakeMoveResult(n, current_result, ext_move))) {
        continue;
      }
      updates[i_raw] = result;
      has_update[i_raw] = true;
    }

    bool updated = false;
    for (std::uint32_t i_raw = 0; i_raw < mp_.size(); ++i_raw) {
      if (!has_update[i_raw]) {
        continue;
      }

      const bool was_final = child_results_[i_raw].IsFinal();
      const bool was_active = child_results_.IsActive(i_raw);
      child_results_.SetForBatchUpdate(i_raw, updates[i_raw], !was_active);
      updated = true;

      if (was_final) {
        continue;
      }

      lazy_expansion_.Remove(i_raw);
      if (was_active) {
        if (const auto next = NextUnexcluded(i_raw); next && !child_results_.IsActive(*next)) {
          child_results_.SetForBatchUpdate(*next, child_results_[*next], true);
        }
      }
    }

    if (updated) {
      child_results_.FinalizeBatchUpdate();
    }
  }

 private:
  enum class LazyAction : std::uint8_t { kSkip, kContinue, kBreak };

  /// 経験則の pn は有限なので、未計算の印に使える。
  static constexpr PnDn kNoCheckPn = kInfinitePnDn;

  /// 子の TT が引けず王手の初期値を求めたときだけ、経験則の pn を `check_pn` に残す。辺のコストで使い回す。
  // std::optional にすると、インライン展開された構築子の 1 node あたりの命令数が増える(#1484)。
  struct ChildInitialEstimate {
    detail::InitialAttackCache& attacks;
    PnDn check_pn{kNoCheckPn};
  };

  // 通る回数は少ない。構築子へインライン展開すると、ほかの経路の命令数が増える(#1484)。
  [[gnu::noinline]] static PnDn CheckPnOf(const Position& n, Move move, detail::InitialAttackCache& attacks) {
    return detail::OrCheckHeuristic(n, move, &attacks).pn;
  }

  template <LookupMode S>
  tt::SearchResult RetrieveChildResult(tt::TranspositionTable& tt,
                                       const Node& n,
                                       Move move,
                                       MateLen len,
                                       Key board_key,
                                       const void* result_overlay_context,
                                       ResultOverlay result_overlay,
                                       bool overlay_proven_only,
                                       ChildInitialEstimate& initial) {
    const Hand hand = n.OrHandAfter(move);
    if (const auto maybe_depth = n.RepetitionStartOrInferior(board_key, hand)) {
      return tt::SearchResult::MakeRepetition(hand, *maybe_depth);
    }

    const auto retrieved = tt.RetrieveAfter<S>(n, move, len, board_key, hand, [&]() {
      if (n.GetNodeType() == NodeType::kOrNode) {
        const auto heuristic = detail::OrCheckHeuristic(n.Pos(), move, &initial.attacks);
        initial.check_pn = heuristic.pn;
        return detail::OrInitialPnDn(heuristic);
      }
      return detail::InitialPnDnPlusAndNode(n.Pos(), move, &initial.attacks);
    });
    has_old_child_ = has_old_child_ || retrieved.has_old_child;
    return result_overlay != nullptr && (!overlay_proven_only || retrieved.result.Pn() == 0)
               ? result_overlay(result_overlay_context, n, move, len, retrieved)
               : retrieved.result;
  }

  PnDn RawEdgeCost(std::uint32_t i_raw) const {
    return (edge_weight_ == 0 ? 0 : edges_[i_raw]) + (early_opened_[i_raw] ? early_open_cost_ : 0);
  }

  /// 並べる前の `i_raw` に、決着を待たずに公開した分の辺のコストを足す。
  void AddEarlyOpenCost(std::uint32_t i_raw) {
    if (child_results_[i_raw].IsFinal()) {
      return;
    }
    early_opened_.set(i_raw);
    auto with_cost = child_results_[i_raw];
    with_cost.AddUnknownPn(early_open_cost_);
    child_results_.ReplaceForInit(i_raw, with_cost);
  }

  template <LookupMode S>
  LazyAction HandleLazyExpansion(std::uint32_t i_raw,
                                 const tt::SearchResult& result,
                                 NodeType type,
                                 bool already_active) {
    if (lazy_expansion_.HasPrev(i_raw) && !result.IsFinal() && !already_active) {
      return LazyAction::kSkip;
    }

    if (result.IsFinal()) {
      lazy_expansion_.Remove(i_raw);
      if (result.Phi(type) == 0 && S == LookupMode::kRelaxed) {
        return LazyAction::kBreak;
      }
    }

    return LazyAction::kContinue;
  }

  template <LookupMode S>
  std::optional<tt::SearchResult> ApplyObviousFinalCheck(tt::TranspositionTable& tt,
                                                         const Node& n,
                                                         Move move,
                                                         VisitState visit_state,
                                                         const tt::SearchResult& result,
                                                         Key board_key) const {
    const NodeType type = n.GetNodeType();
    if (result.IsFinal()) {
      return std::nullopt;
    }
    if (type != NodeType::kAndNode || visit_state != VisitState::kFirstVisit) {
      return std::nullopt;
    }
    if (result.GetUnknownData().visit_state != VisitState::kFirstVisit) {
      return std::nullopt;
    }

    if (const auto maybe_res = CheckObviousFinalAfter(n, move, S)) {
      // 両分岐で代入してから使用し、SearchResult の事前初期化コストを避ける。
      tt::SearchResult sr;  // NOLINT(cppcoreguidelines-pro-type-member-init)
      if (maybe_res->proof_hand != kInvalidHand) {
        sr = tt::SearchResult::MakeProven(maybe_res->proof_hand, MateLen{1}, maybe_res->unused);
      } else {
        sr = tt::SearchResult::MakeDisproven(maybe_res->disproof_hand);
      }
      tt.StoreAfter(n, move, sr, board_key);
      return sr;
    }
    return std::nullopt;
  }

  [[nodiscard]] std::optional<std::uint32_t> FindRawIndex(Move move) const {
    for (const auto [i, m] : WithIndex<std::uint32_t>(mp_)) {
      if (m.move == move) {
        return i;
      }
    }
    return std::nullopt;
  }

  [[nodiscard]] std::optional<std::uint32_t> NextUnexcluded(std::uint32_t i_raw) const {
    while (const auto maybe_next = lazy_expansion_.Next(i_raw)) {
      if (*maybe_next >= initialized_size_) {
        return std::nullopt;
      }
      if (!excluded_[*maybe_next]) {
        return maybe_next;
      }
      i_raw = *maybe_next;
    }
    return std::nullopt;
  }

  Span<ExtMove> mp_;
  // 比較対象は走査済みの手に限り、構築時に個別に設定する。
  /// `PieceType` を 1 byte で持つ。`SearchCore` は展開を数千個抱えるので、大きさの上限に収める。
  std::array<std::uint8_t, kMaxMovesPerNode> captured_pieces_;
  std::bitset<kMaxMovesPerNode> excluded_{};
  std::array<detail::EdgeCostValue, kMaxMovesPerNode>
      edges_;  ///< `edge_weight_ != 0` のとき、未決着で走査済みの子だけ有効
  PnDn edge_weight_{};
  PnDn lazy_open_phi_{kInfinitePnDn};  ///< 遅延候補の次の手を公開する φ 値の下限
  PnDn early_open_cost_{};
  /// `early_open_cost_` を足した子。前の手が後で決着しても、次に展開するまでは足したままにする。
  std::bitset<kMaxMovesPerNode> early_opened_{};
  std::uint32_t initialized_size_{};  ///< 探索結果を設定済みの先頭要素数
  LazyExpansionTable lazy_expansion_;
  ChildResults<ResultComparer> child_results_;

  /// TCA の探索延長の判断に使う。
  bool has_old_child_{};
};

inline bool LocalExpansion::ResultComparer::operator()(OrderedIndices::IndexType lhs,
                                                       OrderedIndices::IndexType rhs) const {
  assert(self_ != nullptr);
  // ほとんどの比較はここで決まるので、`MoveResult` を組み立てる前に判定する。
  if (const auto order = comparer_.CompareWithoutFinalData(self_->child_results_[lhs], self_->mp_[lhs].value,
                                                           self_->child_results_[rhs], self_->mp_[rhs].value);
      order != 0) {
    return order < 0;
  }
  return comparer_({self_->child_results_[lhs], self_->mp_[lhs], static_cast<PieceType>(self_->captured_pieces_[lhs])},
                   {self_->child_results_[rhs], self_->mp_[rhs], static_cast<PieceType>(self_->captured_pieces_[rhs])});
}
// NOLINTEND(cppcoreguidelines-pro-bounds-constant-array-index)

}  // namespace komori::search

#endif  // KOMORI_SEARCH_EXPANSION_LOCAL_EXPANSION_HPP_

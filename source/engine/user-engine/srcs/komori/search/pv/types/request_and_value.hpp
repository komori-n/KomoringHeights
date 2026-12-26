/**
 * @brief 手順構築の入出力、TT要約値、完成状態。
 */
#ifndef KOMORI_SEARCH_PV_TYPES_REQUEST_AND_VALUE_HPP_
#define KOMORI_SEARCH_PV_TYPES_REQUEST_AND_VALUE_HPP_

#include <array>
#include <atomic>
#include <bitset>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "komori/common/inline_stack.hpp"
#include "komori/common/pv_candidate_order.hpp"
#include "komori/common/span.hpp"
#include "komori/search/params/engine_option.hpp"
#include "komori/search/pv/budget/memory_budget.hpp"
#include "komori/search/pv/types/fwd.hpp"
#include "komori/search/pv/types/witness_context.hpp"
#include "komori/tt/transposition_table.hpp"

namespace komori::search {

using PvValidator = std::function<bool(const MovesFromRoot&)>;
using PvProgressCallback = std::function<void(const MovesFromRoot&)>;
using PvSeedSource = std::function<MovesFromRoot()>;

/// `SearchCore::ConstructPv` への入力。`max_len` 以外は既定値のまま使える。
struct PvConstructionRequest {
  MateLen max_len;
  PvValidator validator{};
  bool final_restoring_loop_display{false};
  const std::vector<Move>* root_baseline{nullptr};
  bool completed_pv_work_cap{false};
  std::atomic<std::uint64_t>* shared_completed_node_end{nullptr};
  /// 初回および 反復ごとの改善で、採用した有効な PV (根の手を除く) を呼び出し側の表示へ渡す。空なら通知しない。
  PvProgressCallback on_progress{};
  /// 初回の ResolveMate が完成手順を作れなかったときに、初期の完成 PV (根の手を除く) として改善段へ渡す手順。
  /// 呼出し側で検証済みの fallback 手順を想定する。nullptr なら初回失敗で構築を終える。
  const MovesFromRoot* fallback_pv{nullptr};
  /// 証明の修復で根が健全になったときに、健全な証明をたどって作った手順 (根の手を除く)。
  /// 初回の ResolveMate が完成手順を作れなかったときに、`fallback_pv` より先に初期の完成 PV として使う。
  const MovesFromRoot* repair_walk_pv{nullptr};
  /// `repair_walk_pv` をたどり直した手順を返す。時間がかかるので、`repair_walk_pv` から証明つきの手順を組めず、
  /// 手順のまま初期の完成 PV として使うときにだけ呼ぶ。
  PvSeedSource rewalk_repair_pv{};
  /// 構築の前に、通常TT の証明で合駒を取って戻る長い迂回を専有の空 TT で解き直す。根の初回の構築だけが true にする。
  bool resolve_interposition_detours{false};
  /// 根の改善で子の証明を短縮し直さない根の手。1回目の構築が `refinement_settled` で収束した手を渡す。
  Move settled_root_move{MOVE_NONE};
  /// 根の手の子の構築の後に、根の PV の改善(`ImproveRootPv`)が続くか。
  bool root_improvement_follows{false};
  /// 0 でなければ、完成 PV を得た後の改善反復の境目で node 数がこの値に届いたら構築を譲って終える。
  std::uint64_t yield_node_end{0};
  /// 0 でなければ、改善反復の境目で完成 PV (根の手を除く) の手数がこの値以下なら改善を終える。
  /// 玉方の根で、縮めても根の手数も選ぶ手も変わらない応手の構築に使う。
  std::size_t enough_len{0};
  /// `enough_len` で終える手順を、駒余りの無い厳密な詰みで終わる検証済みの手順に限る。
  bool enough_len_needs_goal{false};
};

/// `SearchCore::ConstructPv` の追加出力先。nullptr の項目は受け取らない。
struct PvConstructionOutputs {
  PieceCount* selected_unused{nullptr};
  std::shared_ptr<const PvOrdinaryRuleResult>* ordinary_result{nullptr};
  MovesFromRoot* audited_root_pv{nullptr};
  std::optional<MovesFromRoot>* completed_on_stop{nullptr};
  std::shared_ptr<const PvLengthFirstReceipt>* length_first{nullptr};
  /// `PvConstructionRequest::fallback_pv` を初期の完成 PV として使ったら true、使わなければ false を書く。
  bool* fallback_pv_seeded{nullptr};
  /// `PvConstructionRequest::repair_walk_pv` を初期の完成 PV として使ったら true、使わなければ false を書く。
  bool* repair_walk_pv_seeded{nullptr};
  /// 改善反復の最後の段で手数も駒余りも変わらず、修復の上限・停止・PV メモリ上限のどれにも当たらずに終えたら true
  /// を書く。
  bool* refinement_settled{nullptr};
  /// `PvConstructionRequest::yield_node_end` で構築を譲ったら true、譲らなければ false を書く。
  bool* yielded{nullptr};
};

/// 局面の証明の値 (手数、証明駒、駒余り、pn/dn)。
struct NodeValue {
  Hand hand{HAND_ZERO};
  MateLen len{MateLen::Zero()};
  PieceCount unused{};
  PieceCount effective_unused{};
  PnDn pn{0};
  PnDn dn{kInfinitePnDn};
  Depth repetition_start{kMaxDepthFromRoot};
};

/// ResolveMate の候補 1 件分の作業値。値 (`NodeValue`) に、走査の印として使う 2 つのフラグを足したもの。
struct LookupEntry : NodeValue {
  /// この候補の値は今回の手順構築で確定済みで、解き直さない。親へ返す値 (`NodeValue`) には含めない。
  /// 初期値は TT の保護の写しで、TT へは書き戻さない。
  bool resolved{false};
  /// false は TT に実体のない仮値 (初期 pn/dn=1 や複数エントリの集約値)。使う前に Probe が必要。
  bool in_tt{true};
};

/// 完成保持値だけのsnapshot。検索中updateは別型のまま。固定値を捨てる前に検査する。
struct PvCompletedUpdate {
  Hand hand{HAND_ZERO};
  MateLen len{MateLen::Zero()};
  PieceCount unused{}, effective_unused{};
  static constexpr PnDn pn = 0, dn = kInfinitePnDn;
  static constexpr Depth repetition_start = kMaxDepthFromRoot;

  static std::optional<PvCompletedUpdate> TryPack(const NodeValue& value) {
    // Len()はMin/Minus1を0へ丸めるので、元のMateLenで範囲を先に確認する。
    if (value.pn != pn || value.dn != dn || value.repetition_start != repetition_start || value.len < MateLen::Zero() ||
        value.len >= MateLen::MaxLen()) {
      return std::nullopt;
    }
    return PvCompletedUpdate{value.hand, value.len, value.unused, value.effective_unused};
  }
  operator NodeValue() const {  // NOLINT(google-explicit-constructor) 値復元だけ。generic updateへの参照は返さない。
    return {hand, len, unused, effective_unused, pn, dn, repetition_start};
  }
};

/// 同じ局面の証明 lhs が rhs より良いか。手数優先、同手数なら駒余りの少なさで ComparePvCandidate に従う。
inline bool IsBetterProofUpdate(const PvCompletedUpdate& lhs, const PvCompletedUpdate& rhs) {
  return ComparePvCandidate(PvSide::kAttacker, lhs.len, lhs.effective_unused, rhs.len, rhs.effective_unused) ==
         PvOrder::kLhsBetter;
}

/// context/完成update/手の値保持。Key/Hand/Moveの幅は狭めない。
class PvCompletedState {
 public:
  static std::optional<PvCompletedState> TryPack(const PvWitnessContext& context, const NodeValue& update, Move move) {
    const auto packed = PvCompletedUpdate::TryPack(update);
    if (!packed || context.depth < 0 || context.depth > kMaxDepthFromRoot) {
      return std::nullopt;
    }
    static_assert(kMaxDepthFromRoot <= std::numeric_limits<std::uint16_t>::max());
    PvCompletedState result;
    result.board_key_ = context.board_key;
    result.path_key_ = context.path_key;
    result.or_hand_ = context.or_hand;
    result.and_hand_ = context.and_hand;
    result.proof_hand_ = packed->hand;
    result.move_ = move;
    result.len_ = static_cast<std::uint16_t>(packed->len.Len());
    result.depth_ = static_cast<std::uint16_t>(context.depth);
    result.unused_ = packed->unused;
    result.effective_unused_ = packed->effective_unused;
    result.type_ = context.type;
    return result;
  }
  // const値で返し、復元した一時値への代入を許さない。paddingは比較/hashしない。
  const PvWitnessContext Context() const {
    return {board_key_, path_key_, or_hand_, and_hand_, static_cast<Depth>(depth_), type_};
  }
  const PvCompletedUpdate Update() const { return {proof_hand_, MateLen{len_}, unused_, effective_unused_}; }
  Move GetMove() const { return move_; }
  void SetMove(Move move) { move_ = move; }

 private:
  Key board_key_{}, path_key_{};
  Hand or_hand_{HAND_ZERO}, and_hand_{HAND_ZERO}, proof_hand_{HAND_ZERO};
  Move move_{MOVE_NONE};
  std::uint16_t len_{}, depth_{};
  PieceCount unused_{}, effective_unused_{};
  NodeType type_{NodeType::kAndNode};
};

struct PvRepairScope {
  PvWitnessContext root;
  MateLen max_len;
  std::uint64_t generation;
  const char* stage;
};

struct PvSelectionRepair {
  std::shared_ptr<const PvRepairScope> scope;
  PvWitnessContext context;
  NodeValue previous_update;
  NodeValue repaired_update;
  Move previous_move;
  Move selected_move;
};

}  // namespace komori::search

#endif  // KOMORI_SEARCH_PV_TYPES_REQUEST_AND_VALUE_HPP_

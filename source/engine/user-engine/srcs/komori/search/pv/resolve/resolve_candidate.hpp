/**
 * @brief 手順構築のResolveMate候補と、その作業領域・統計の型。探索コアに依存しない。
 */
#ifndef KOMORI_SEARCH_PV_RESOLVE_RESOLVE_CANDIDATE_HPP_
#define KOMORI_SEARCH_PV_RESOLVE_RESOLVE_CANDIDATE_HPP_

#include <cstdint>
#include <optional>
#include <vector>

#include "komori/search/pv/rule/redundant_interposition.hpp"
#include "komori/search/pv/types/certificate.hpp"
#include "komori/search/pv/types/request_and_value.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/move_picker.hpp"
#include "komori/shogi/node.hpp"

namespace komori::search {

inline bool IsUsablePvMove(const Node& n, Move move) {
  if (move == MOVE_NONE || !n.Pos().template pseudo_legal_s<true>(move) || !n.Pos().legal(move)) {
    return false;
  }

  return n.GetNodeType() != NodeType::kOrNode || n.Pos().gives_check(move);
}

struct ResolveMateMoveOrderKey {
  int captured_piece_value;
  int dropped_piece_value;
  bool is_drop;
  bool is_promote;
};

struct ResolveCandidate {
  Move move;
  LookupEntry lookup;
  ResolveMateMoveOrderKey move_order_key;
  bool invalid_interposition{false};
  bool witness_missing{false};
  PvNodePtr<const PvWitnessNode> witness;
  bool has_witness{false};
  bool shorten_selection_changed{false};
  MateShorteningKind bound_kind{MateShorteningKind::kOrdinaryBound};
  bool shorten_restored{false};
  std::optional<detail::FixedInterpositionCapture> fixed_capture{};
  /// メモ定義の厳密探索で有効合と確かめた打合の、捕獲を含む手数。TTの手数は後の無効合も数えるので長すぎる。
  std::optional<MateLen> memo_valid_len{};
  /// 仮想捕獲の比較で有効合とした打合。メモ定義の厳密探索で無効合と確かめたときだけ無効合の印を付ける。
  bool virtual_capture_valid{false};
  bool inferred_drop_mate{false};
  bool grouped_invalid_drop{false};
  bool grouped_proven_new{false};
  /// 返却則の規則4の区別。空中の合は玉の隣の残る打合の手数 A も基準に入れて除く。
  bool adjacent_drop{false};
  bool air_drop{false};
  /// 返却則で無駄合でないと読み切れた無効合(L > M かつ r(s) > M。空中の合は、同じ升で取って駒を持ったまま M 手以内に
  /// 詰まないことと A <= M も)。除かず、M にも数えない。
  bool retsq_kept_drop{false};
  /// T1合流判定で、取った局面が玉方の元の応手手順へ合流すると確かめられた合駒。
  bool merge_interposition{false};
  /// probe の未決着や予算切れで調べ残した候補。`resolved` は立てない。
  bool alternatives_incomplete{false};
  /// 祖先の AND の値に足りる手数で短縮か解決を止めた候補。最短とは限らないので `resolved` は立てない。
  bool stopped_by_ancestor_limit{false};
  /// OR局面の自局面の証明に保存された pv_move で、指した後のANDの証明がTTに無い。同じ手数の候補の中で先に試す。
  bool own_pv_move{false};
};

// ShortenMate の作業順だけで使う無駄合の長さ減点。除外条件には使わない。
constexpr int kInvalidInterpositionPriorityPenalty = 3;

struct ResolveMateScratch {
  ResolveMateScratch() : candidate_buffers(kMaxDepthFromRoot + 1) {}

  std::optional<MovePicker> move_picker;
  std::vector<std::vector<ResolveCandidate>> candidate_buffers;
};

struct ResolveStats {
  std::uint64_t or_calls{};
  std::uint64_t and_calls{};
  std::uint64_t and_descents{};
  std::uint64_t or_front_and_failures{};
  std::uint64_t or_next_candidate_attempts{};
  std::uint64_t and_witness_attempts{};
  std::uint64_t and_witness_hits{};
  std::uint64_t and_witness_skipped_descents{};
  std::uint64_t complete_chain_selection_rejections{};
  std::uint64_t complete_chain_local_repair_failures{};
  /// 完成鎖の局所修復で、子の結果から親を組み直す近道を試した回数と、親を組み直せた回数。
  std::uint64_t complete_chain_reconstruct_attempts{};
  std::uint64_t complete_chain_reconstruct_hits{};
  std::uint64_t tt_witness_read_calls{};
  std::uint64_t tt_witness_materializations{};
  std::uint64_t shorten_search_calls{};
  std::uint64_t or_failure_memo_hits{};      ///< ResolveMate 1 回の中で失敗済みの OR を再計算せずに返した回数。
  std::uint64_t leaf_probe_cutoffs{};        ///< ResolveMateOr の葉評価 probe が node 上限で打ち切られた回数。
  std::uint64_t leaf_probe_cutoff_reuses{};  ///< 打ち切られた葉評価 probe の値を、probe せずに使い回した回数。
  /// ResolveMate 1 回の中で、TT 読み直しと witness 要求の ResolveMate が失敗済みの子へ降りずに返した回数。
  std::uint64_t tt_witness_through_failure_hits{};
  std::uint64_t b_fixed_capture_removed{};
  std::uint64_t inferred_drop_hits{};
  std::uint64_t inferred_drop_removed{};
};

}  // namespace komori::search
#endif  // KOMORI_SEARCH_PV_RESOLVE_RESOLVE_CANDIDATE_HPP_

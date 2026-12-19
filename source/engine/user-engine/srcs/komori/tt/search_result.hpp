#ifndef KOMORI_TT_SEARCH_RESULT_HPP_
#define KOMORI_TT_SEARCH_RESULT_HPP_

#include <algorithm>
#include <ostream>

#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/typedefs.hpp"

namespace komori::tt {
struct UnknownData {
  // NOLINTBEGIN(misc-non-private-member-variables-in-classes)
  VisitState visit_state;
  MateLen searched_len;  ///< 未探索なら 0
  // NOLINTEND(misc-non-private-member-variables-in-classes)
};

struct ProvenData {
  // NOLINTBEGIN(misc-non-private-member-variables-in-classes)
  Hand proof_hand;
  MateLen len;
  PieceCount unused;  ///< 詰み上がり局面の駒余り枚数
  Move pv_move;       ///< 不明なら MOVE_NONE
  // NOLINTEND(misc-non-private-member-variables-in-classes)
};

struct DisprovenData {
  // NOLINTBEGIN(misc-non-private-member-variables-in-classes)
  Depth repetition_start;  ///< 千日手でないなら kMaxDepthFromRoot
  Hand disproof_hand;
  MateLen len;  ///< len 手以下では詰まない。MaxLen なら完全不詰
  // NOLINTEND(misc-non-private-member-variables-in-classes)

  constexpr bool RepetitionStart() const noexcept { return repetition_start < kMaxDepthFromRoot; }
};

/// 局面の探索結果を持ち運ぶクラス。
/// 置換表からの読み込みと書き込みに用いる。置換表サイズの節約および並列探索性能の向上のために、
/// 置換表本体とは異なるデータ構造を用いる。
/// 領域を節約するため Unknown と Final の領域を union で共有する。変更は初期化・代入時に限り、読み出しは getter
/// を使う。
// 状態ごとのデータを同一領域に保持し、Pn()/Dn()で有効メンバを判別する。
// NOLINTBEGIN(cppcoreguidelines-pro-type-union-access)
class SearchResult {
 public:
  static constexpr SearchResult MakeFirstVisit(PnDn pn, PnDn dn, MateLen searched_len = MateLen::Zero()) {
    return {pn, dn, UnknownData{VisitState::kFirstVisit, searched_len}};
  }

  static constexpr SearchResult MakeUnknown(PnDn pn, PnDn dn, MateLen searched_len = MateLen::Zero()) {
    return {pn, dn, UnknownData{VisitState::kRevisited, searched_len}};
  }

  static constexpr SearchResult MakeProven(Hand proof_hand, MateLen len, PieceCount unused, Move pv_move = MOVE_NONE) {
    return {0, kInfinitePnDn, ProvenData{proof_hand, len, unused, pv_move}};
  }

  static constexpr SearchResult MakeDisproven(Hand disproof_hand) {
    return {kInfinitePnDn, 0, DisprovenData{kMaxDepthFromRoot, disproof_hand, MateLen::MaxLen()}};
  }

  /// `len` 手以下では詰まないことを表す。`len + 1` 手以上の詰みは否定しない。
  static constexpr SearchResult MakeDisproven(Hand disproof_hand, MateLen len) {
    return {kInfinitePnDn, 0, DisprovenData{kMaxDepthFromRoot, disproof_hand, len}};
  }

  /// `repetition_start` は千日手の開始深さで、この深さを下回ると千日手は解消されたとみなす。
  static constexpr SearchResult MakeRepetition(Hand disproof_hand, Depth repetition_start) {
    return {kInfinitePnDn, 0, DisprovenData{repetition_start, disproof_hand, MateLen::MaxLen()}};
  }

  static constexpr SearchResult MakeRepetition(Hand disproof_hand, Depth repetition_start, MateLen len) {
    return {kInfinitePnDn, 0, DisprovenData{repetition_start, disproof_hand, len}};
  }

  /// 領域を事前確保できるようにするために、デフォルト構築可能にする。
  SearchResult() = default;
  constexpr SearchResult(const SearchResult&) noexcept = default;
  constexpr SearchResult(SearchResult&&) noexcept = default;
  constexpr SearchResult& operator=(const SearchResult&) noexcept = default;
  constexpr SearchResult& operator=(SearchResult&&) noexcept = default;
  ~SearchResult() noexcept = default;

  constexpr PnDn Pn() const { return pn_; }
  constexpr PnDn Dn() const { return dn_; }
  constexpr PnDn Phi(NodeType node_type) const { return node_type == NodeType::kOrNode ? Pn() : Dn(); }
  constexpr PnDn Delta(NodeType node_type) const { return node_type == NodeType::kOrNode ? Dn() : Pn(); }
  constexpr bool IsFinal() const { return Pn() == 0 || Dn() == 0; }
  /// 未決着の結果の pn に `amount` を足す。
  constexpr void AddUnknownPn(PnDn amount) { pn_ = std::min<PnDn>(pn_ + amount, kInfinitePnDn - 1); }
  constexpr MateLen SearchedLen() const {
    if (Pn() == 0) {
      return GetProvenData().len;
    }
    if (Dn() == 0) {
      return GetDisprovenData().len;
    }
    return GetUnknownData().searched_len;
  }
  /// Unknown部分の結果。`!IsFinal()` の場合のみ呼び出し可能。
  constexpr const UnknownData& GetUnknownData() const { return unknown_data_; }
  /// Proven部分の結果。`Pn() == 0` の場合のみ呼び出し可能。
  constexpr const ProvenData& GetProvenData() const { return proven_data_; }
  /// Disproven部分の結果。`Dn() == 0` の場合のみ呼び出し可能。
  constexpr const DisprovenData& GetDisprovenData() const { return disproven_data_; }

  constexpr NodeState GetNodeState() const {
    if (Pn() == 0) {
      return NodeState::kProven;
    }
    if (Dn() == 0) {
      if (!GetDisprovenData().RepetitionStart()) {
        return NodeState::kDisproven;
      }
      return NodeState::kRepetition;
    }
    return NodeState::kUnknown;
  }

  friend std::ostream& operator<<(std::ostream& os, const SearchResult& result) {
    os << "{";
    if (result.Pn() == 0) {
      os << "proven_hand=" << result.GetProvenData().proof_hand << " len=" << result.GetProvenData().len
         << " num_not_used=" << static_cast<std::uint32_t>(result.GetProvenData().unused);
      if (result.GetProvenData().pv_move != MOVE_NONE) {
        os << " pv_move=" << result.GetProvenData().pv_move;
      }
    } else if (result.Dn() == 0) {
      const DisprovenData& data = result.GetDisprovenData();
      if (!data.RepetitionStart()) {
        os << "disproven_hand=" << data.disproof_hand << " len=" << data.len;
      } else {
        os << "repetition start=" << data.repetition_start << " len=" << data.len;
      }
    } else {
      os << "(pn,dn)=(" << result.pn_ << "," << result.dn_ << ")";
      if (result.GetUnknownData().searched_len > MateLen::Zero()) {
        os << " searched_len=" << result.GetUnknownData().searched_len;
      }
    }

    os << "}";
    return os;
  }

 private:
  constexpr SearchResult(PnDn pn, PnDn dn, UnknownData unknown_data) : pn_{pn}, dn_{dn}, unknown_data_{unknown_data} {}
  constexpr SearchResult(PnDn pn, PnDn dn, ProvenData proven_data) : pn_{pn}, dn_{dn}, proven_data_{proven_data} {}
  constexpr SearchResult(PnDn pn, PnDn dn, DisprovenData disproven_data)
      : pn_{pn}, dn_{dn}, disproven_data_{disproven_data} {}

  PnDn pn_;
  PnDn dn_;
  union {
    UnknownData unknown_data_;
    ProvenData proven_data_;
    DisprovenData disproven_data_;
  };
};
// NOLINTEND(cppcoreguidelines-pro-type-union-access)

static_assert(std::is_trivial_v<SearchResult>);

}  // namespace komori::tt

#endif  // KOMORI_TT_SEARCH_RESULT_HPP_

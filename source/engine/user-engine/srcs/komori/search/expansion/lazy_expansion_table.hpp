#ifndef KOMORI_SEARCH_EXPANSION_LAZY_EXPANSION_TABLE_HPP_
#define KOMORI_SEARCH_EXPANSION_LAZY_EXPANSION_TABLE_HPP_

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

#include "komori/common/span.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/typedefs.hpp"

namespace komori::search {
namespace detail {
/// 実験用。φ 値がこの値以上の未決着の子を公開したとき、同じ class の次の手も公開する。0 は無効(既定)。
/// 探索の開始前に `KomoringHeights::Init()` が JSON `lazy_phi_open_units` から設定する。
inline PnDn g_lazy_phi_open_threshold = 0;
inline PnDn LazyPhiOpenThreshold() {
  return g_lazy_phi_open_threshold;
}

/// 詰みの本探索で、成の pn がこの値以上なら決着を待たずに不成を公開する。成の先に大きな不詰があると、
/// 探索は pn が競る他の王手へ移り続けて成が決着せず、不成(打歩詰の回避)でしか詰まない手順を読めない。
/// 公開した不成の pn には同じ値を足す。足さないと親の pn が不成の小さい初期値まで下がり、望みの薄い王手へ
/// 探索が引き戻される。玉方の遅延候補(合駒など)は、公開すると node 数が悪化するので決着を待つ。
inline constexpr PnDn kNonPromotionOpenPn = 8 * kPnDnUnit;
}  // namespace detail

/**
 * 指し手の遅延展開を判断するクラス。
 *
 * 同じ地点への合駒などのすぐに展開する必要のない局面を特定し、その依存関係を提供する。
 * 合駒手を均等に調べると pn が過大評価され探索性能が劣化するため、単方向リストで展開順を遅らせる。
 * 例えば `SQ_52` への合駒であれば、
 *
 * - △５二歩 -> △５二香 -> △５二桂 -> ... -> △５二金
 *
 * のような単方向リストを形成し、`Next()` で次の候補を、`Remove()` で候補除外を行う。
 */
// 添字は合法手数と固定長の局面配列で検証し、探索ホットパスの直接アクセスと iterator 演算を維持する。
// NOLINTBEGIN(cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-bounds-pointer-arithmetic)
class LazyExpansionTable {
 public:
  LazyExpansionTable(const Node& n, Span<const ExtMove> mp) {
    ClassTables tables;
    Build(n, mp, tables);
  }

  LazyExpansionTable() = default;

  using ClassKey = std::uint16_t;
  static constexpr std::size_t kClassTableSize = 256;
  static constexpr ClassKey kEmptyClassKey = std::numeric_limits<ClassKey>::max();
  static constexpr std::uint8_t kEmptyLast = std::numeric_limits<std::uint8_t>::max();

  enum class SupportState : std::uint8_t { kUnknown, kSupported, kUnsupported };

  /// 分類中だけ使う作業表。保持せず、必要なら `Classify()` で同じ入力から再計算する。
  struct ClassTables {
    // 有効なslotだけkeyを読み、未使用slotは生添字の範囲外の値で表す。
    static_assert(kMaxMovesPerNode <= kEmptyLast);
    std::array<ClassKey, kClassTableSize> class_keys;
    std::array<std::uint8_t, kClassTableSize> last_raw;
    std::array<SupportState, SQ_NB> support_states;
  };

  /// 診断と保存向けにテーブル本体を作らず分類表だけを求める。
  static void Classify(const Node& n, Span<const ExtMove> mp, ClassTables& tables) {
    LazyExpansionTable scratch;
    scratch.Build(n, mp, tables);
  }

  /// 生添字の昇順に1手ずつ分類して表を作る。`LocalExpansion` は子の走査と同じループで使い、
  /// 合駒の升の利きを初期値の利き数の cache と共有する。
  class Builder {
   public:
    Builder(LazyExpansionTable& table, const Node& n)
        : table_{table}, n_{n}, node_type_{n.GetNodeType()}, pro_pawns_{n.Pos().pieces<PRO_PAWN>()} {
      tables_.last_raw.fill(kEmptyLast);
    }

    /// `support_states` は `Build()` だけが使い、ここでは初期化しない。
    ClassTables& Tables() { return tables_; }

    /// `is_supported(to)` は手番側の駒が `to` に利いているかを返す。
    template <typename IsSupported>
    void Add(std::uint32_t i_raw, Move move, IsSupported&& is_supported) {
      table_.data_[i_raw] = {0, false, false};
      if (is_drop(move)) {
        if (node_type_ == NodeType::kOrNode) {
          return;
        }

        const Square to = to_sq(move);
        AddClass(is_supported(to) ? static_cast<ClassKey>(to) : kUnsupportedDropClass, i_raw);
        return;
      }

      const Square from = from_sq(move);
      const Square to = to_sq(move);
      const bool is_capture = n_.Pos().capture(move);
      if (node_type_ == NodeType::kAndNode) {
        if (from != n_.AndKingSquare() && !is_capture) {
          AddClass(kAndNonCaptureClass, i_raw);
          return;
        }
        if (pro_pawns_.test(from) && is_capture) {
          AddClass(kAndProPawnCaptureClass, i_raw);
          return;
        }
      }

      const PieceType pt = type_of(n_.Pos().piece_on(from));
      if (pt == PAWN || pt == BISHOP || pt == ROOK || (pt == LANCE && relative_rank(n_.Us(), rank_of(to)) == RANK_2)) {
        AddClass(kPromotionClassBegin + static_cast<ClassKey>(from_to(move)), i_raw);
      }
    }

   private:
    void AddClass(ClassKey key, std::uint32_t i_raw) {
      std::size_t slot = key % kClassTableSize;
      while (tables_.last_raw[slot] != kEmptyLast && tables_.class_keys[slot] != key) {
        slot = (slot + 1) % kClassTableSize;
      }
      if (tables_.last_raw[slot] == kEmptyLast) {
        tables_.class_keys[slot] = key;
      } else {
        table_.data_[tables_.last_raw[slot]].next_plus1 = i_raw + 1;
        table_.data_[i_raw].has_prev = true;
      }
      tables_.last_raw[slot] = static_cast<std::uint8_t>(i_raw);
    }

    LazyExpansionTable& table_;
    const Node& n_;
    NodeType node_type_;
    Bitboard pro_pawns_;
    // 外から参照で受ける形は構築の Ir が 0.3% 増えたので、値で持つ。
    ClassTables tables_;
  };

  struct Link {
    std::uint32_t next_plus1{};  ///< 直後に展開すべき手の生添字 + 1。なければ 0。
    bool has_prev{};
    bool is_removed{};
  };

  struct Snapshot {
    std::vector<Link> links;
  };

  /// 先頭 `size` 個の生添字の状態を値で写す。
  Snapshot ToSnapshot(std::size_t size) const {
    Snapshot snapshot;
    snapshot.links.reserve(size);
    for (std::size_t i = 0; i < size; ++i) {
      snapshot.links.push_back({data_[i].next_plus1, data_[i].has_prev, data_[i].is_removed});
    }
    return snapshot;
  }

  /// `ToSnapshot()` の状態へ戻す。値の範囲は呼び出し側が検査する。
  void Restore(const Snapshot& snapshot) {
    for (std::size_t i = 0; i < snapshot.links.size(); ++i) {
      data_[i] = {snapshot.links[i].next_plus1, snapshot.links[i].has_prev, snapshot.links[i].is_removed};
    }
  }

 private:
  static constexpr ClassKey kUnsupportedDropClass = SQ_NB;
  static constexpr ClassKey kAndNonCaptureClass = kUnsupportedDropClass + 1;
  static constexpr ClassKey kAndProPawnCaptureClass = kAndNonCaptureClass + 1;
  static constexpr ClassKey kPromotionClassBegin = kAndProPawnCaptureClass + 1;

  void Build(const Node& n, Span<const ExtMove> mp, ClassTables& tables) {
    Builder builder{*this, n};
    auto& support_states = builder.Tables().support_states;
    support_states.fill(SupportState::kUnknown);
    for (std::uint32_t i_raw = 0; i_raw < mp.size(); ++i_raw) {
      builder.Add(i_raw, mp[i_raw].move, [&](Square to) {
        auto& support_state = support_states[to];
        if (support_state == SupportState::kUnknown) {
          support_state =
              n.Pos().attackers_to(n.Us(), to).pop_count() == 0 ? SupportState::kUnsupported : SupportState::kSupported;
        }
        return support_state == SupportState::kSupported;
      });
    }
    tables = builder.Tables();
  }

 public:
  std::optional<std::uint32_t> Next(std::uint32_t i_raw) const {
    while (const std::uint32_t next_plus_1 = data_[i_raw].next_plus1) {
      const std::uint32_t i_raw_next = next_plus_1 - 1;
      if (!data_[i_raw_next].is_removed) {
        return {i_raw_next};
      }
      i_raw = i_raw_next;
    }
    return std::nullopt;
  }

  bool HasPrev(std::uint32_t i_raw) const { return data_[i_raw].has_prev; }

  void Remove(std::uint32_t i_raw) {
    data_[i_raw].is_removed = true;
    if (!data_[i_raw].has_prev && data_[i_raw].next_plus1 > 0) {
      const std::uint32_t i_next = data_[i_raw].next_plus1 - 1;
      data_[i_next].has_prev = false;
    }
  }

 private:
  struct Data {
    // NOLINTBEGIN(misc-non-private-member-variables-in-classes)
    std::uint32_t next_plus1;
    bool has_prev;
    bool is_removed;
    // NOLINTEND(misc-non-private-member-variables-in-classes)
  };

  std::array<Data, kMaxMovesPerNode> data_;
};
// NOLINTEND(cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-bounds-pointer-arithmetic)

}  // namespace komori::search

#endif  // KOMORI_SEARCH_EXPANSION_LAZY_EXPANSION_TABLE_HPP_

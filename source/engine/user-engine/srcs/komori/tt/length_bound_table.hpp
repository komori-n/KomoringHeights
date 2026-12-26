#ifndef KOMORI_TT_LENGTH_BOUND_TABLE_HPP_
#define KOMORI_TT_LENGTH_BOUND_TABLE_HPP_

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/typedefs.hpp"
#include "komori/tt/search_result.hpp"

namespace komori::tt {

/// 「この手数以内には詰まない」（手数の下界）だけを覚える表。通常TT は手数つきの不詰を残さないので、手数の上限つきの
/// 探索は、この表が無いと同じ局面を何度も読み直す。
///
/// - 千日手などで経路によって決まった下界は、経路ハッシュ値だけで引く別の区画へ置く。別の経路では詰むことがある
/// - 前の世代の下界は返さない。手順構築は探索と探索の間に、無駄合を除いた短い証明を通常TT へ書く。書く前の下界を
///   使うと、その証明で縮む局面を「詰まない」と答える
/// - 覚えるのは実際に指す手数の下界である。返却則の最短はこれより短いことがあるので、返却則の読みに使ってはいけない
/// - 同期しない。持ち主の探索の thread だけが読み書きする
class LengthBoundTable {
 public:
  void NewGeneration() { ++generation_; }

  /// `bound` は手数つきの不詰。残り 0 手の結果も残す。残さないと、手数の尽きた枝を引くたびに合法手から作り直す。
  void Store(Key board_key, Hand hand, Key path_key, const DisprovenData& bound) {
    if (bound.len < MateLen::Zero() || bound.repetition_start < 0) {
      return;
    }
    const MateLen16 len{bound.len};
    const auto repetition_start = static_cast<std::int16_t>(bound.repetition_start);
    if (bound.RepetitionStart()) {
      Write(paths_, Slot{path_key, generation_, len, repetition_start});
    } else {
      Write(positions_, Slot{PositionKey(board_key, hand), generation_, len, repetition_start});
    }
  }

  /// `len` 手以内には詰まないと分かっていれば、その不詰。
  std::optional<SearchResult> Find(Key board_key, Hand hand, Key path_key, MateLen len) const {
    const Slot* slot = FindSlot(positions_, PositionKey(board_key, hand));
    if (slot == nullptr || slot->len < len) {
      slot = FindSlot(paths_, path_key);
    }
    if (slot == nullptr || slot->len < len) {
      return std::nullopt;
    }
    return SearchResult::MakeRepetition(hand, slot->repetition_start, slot->len);
  }

 private:
  struct Slot {
    Key key;
    std::uint32_t generation;  ///< 0 は空き
    MateLen16 len;
    std::int16_t repetition_start;  ///< 経路によらない下界なら kMaxDepthFromRoot
  };
  static_assert(sizeof(Slot) == 16);
  static_assert(kMaxDepthFromRoot <= std::numeric_limits<std::int16_t>::max());

  struct alignas(64) Bucket {
    std::array<Slot, 4> slots;
  };
  using Partition = std::vector<Bucket>;

  static constexpr std::size_t kPositionBuckets = std::size_t{1} << 16;
  static constexpr std::size_t kPathBuckets = std::size_t{1} << 13;

  static Key PositionKey(Key board_key, Hand hand) {
    return board_key ^ (static_cast<Key>(hand) * Key{0x9e3779b97f4a7c15});
  }

  // 持駒の違いは `PositionKey` の上位の bit に広く出るので、上位で選ぶ。
  template <typename P>
  static auto& BucketFor(P& partition, Key key) {
    return partition[((key >> 32) * partition.size()) >> 32];
  }

  const Slot* FindSlot(const Partition& partition, Key key) const {
    for (const Slot& slot : BucketFor(partition, key).slots) {
      if (slot.key == key && slot.generation == generation_) {
        return &slot;
      }
    }
    return nullptr;
  }

  /// 前の世代のもの、次に手数の小さいものから追い出す。手数の小さい下界ほど少ない読みで作り直せる。
  void Write(Partition& partition, const Slot& bound) {
    const auto rank = [this](const Slot& slot) { return slot.generation == generation_ ? slot.len.Len() + 1 : 0; };
    auto& slots = BucketFor(partition, bound.key).slots;
    Slot* victim = slots.data();
    for (Slot& slot : slots) {
      if (slot.key == bound.key && slot.generation == generation_) {
        if (slot.len < bound.len) {
          slot = bound;
        }
        return;
      }
      if (rank(slot) < rank(*victim)) {
        victim = &slot;
      }
    }
    *victim = bound;
  }

  std::uint32_t generation_{1};
  Partition positions_{kPositionBuckets};
  Partition paths_{kPathBuckets};

 public:
  static constexpr std::size_t kBytes = (kPositionBuckets + kPathBuckets) * sizeof(Bucket);
};

}  // namespace komori::tt

#endif  // KOMORI_TT_LENGTH_BOUND_TABLE_HPP_

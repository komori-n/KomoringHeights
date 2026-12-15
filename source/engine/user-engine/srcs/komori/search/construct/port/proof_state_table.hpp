#ifndef KOMORI_SEARCH_CONSTRUCT_PORT_PROOF_STATE_TABLE_HPP_
#define KOMORI_SEARCH_CONSTRUCT_PORT_PROOF_STATE_TABLE_HPP_

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "komori/search/pv/rule/validation.hpp"
#include "komori/shogi/mate_len.hpp"

namespace komori::search::detail {

inline constexpr unsigned kPackedHandBits = 21;

/// 持駒を、駒種ごとの枚数の bit 幅で隙間なく詰める。
constexpr std::uint32_t PackHand(Hand hand) noexcept {
  constexpr std::pair<PieceType, unsigned> kWidths[] = {{PAWN, 5}, {LANCE, 3},  {KNIGHT, 3}, {SILVER, 3},
                                                        {GOLD, 3}, {BISHOP, 2}, {ROOK, 2}};
  std::uint32_t packed = 0;
  unsigned shift = 0;
  for (const auto& [pr, width] : kWidths) {
    packed |= static_cast<std::uint32_t>(hand_count(hand, pr)) << shift;
    shift += width;
  }
  return packed;
}
static_assert(PackHand(static_cast<Hand>(HAND_BIT_MASK)) == (std::uint32_t{1} << kPackedHandBits) - 1);

/**
 * 局面（盤面と持駒の組）→ 手数の表。証明の修復が、判定した局面とそのときの手数の上限を覚えるのに使う。
 *
 * 1 件 12 byte。盤面 key の上位 `kShardBits` bit で表を分け、分けた bit は要素に持たない。残りの key、21 bit に詰めた
 * 持駒、手数を 96 bit に収めるので、key は欠けず、一致の判定は `PvValidationState` の等値と同じになる。
 *
 * 分けた表はそれぞれ線形走査の open addressing で、充填率が 7/8 を超えるときに 9/8 倍へ伸ばす。伸ばす間に新旧の
 * 配列が同時にあるのは分けた表 1 つだけなので、全体の領域が `Bytes()` を超えるのはその 1 つ分（全体の約 1/1000）に
 * とどまる。1 つの大きな表を倍々に伸ばすと、伸ばす間に全体の 1.5 倍の領域が要る。
 */
class ProofStateTable {
 public:
  ProofStateTable() : shards_(kShards) {}

  std::optional<MateLen> Find(const PvValidationState& state) const noexcept {
    const Shard& shard = ShardOf(state);
    if (shard.size == 0) {
      return std::nullopt;
    }
    const Slot& slot = shard.slots[Probe(shard, Pack(state, MateLen::Zero()))];
    return slot.Empty() ? std::nullopt : std::optional{slot.Len()};
  }

  /// `state` の手数を `len` にする。
  void Put(const PvValidationState& state, MateLen len) { Store(state, len, /*keep_shorter=*/false); }

  /// `state` の手数を、今の手数と `len` の短いほうにする。無ければ `len` にする。
  void Lower(const PvValidationState& state, MateLen len) { Store(state, len, /*keep_shorter=*/true); }

  void Erase(const PvValidationState& state) noexcept {
    Shard& shard = ShardOf(state);
    if (shard.size == 0) {
      return;
    }
    std::uint32_t hole = Probe(shard, Pack(state, MateLen::Zero()));
    if (shard.slots[hole].Empty()) {
      return;
    }
    // 後ろに続く要素のうち、本来の位置が空きより手前のものを空きへ詰める。詰めないと走査がここで切れる。
    const auto distance = [&](std::uint32_t from, std::uint32_t to) {
      return to >= from ? to - from : to + shard.capacity - from;
    };
    for (std::uint32_t i = Next(shard, hole); !shard.slots[i].Empty(); i = Next(shard, i)) {
      if (distance(Home(shard.slots[i], shard.capacity), i) >= distance(hole, i)) {
        shard.slots[hole] = shard.slots[i];
        hole = i;
      }
    }
    shard.slots[hole] = Slot{};
    --shard.size;
    --size_;
  }

  /// 全ての要素を捨て、領域を返す。
  void Clear() noexcept {
    if (size_ == 0) {
      return;
    }
    for (Shard& shard : shards_) {
      shard = Shard{};
    }
    size_ = 0;
    slot_bytes_ = 0;
    max_capacity_ = 0;
  }

  std::uint64_t Size() const noexcept { return size_; }

  /// 確保している領域の概算（byte）。分けた表の見出しと、要素の配列（malloc の管理領域と切上げを含む）。
  std::uint64_t Bytes() const noexcept { return kShards * sizeof(Shard) + slot_bytes_; }

  /// 次に 1 件入れるまでに確保する領域の最大（byte）。伸ばす間は、分けた表 1 つの新旧の配列が同時にある。
  std::uint64_t PeakBytesAfterPut() const noexcept {
    return Bytes() + AllocBytes(max_capacity_ + max_capacity_ / kGrowthDen + kMinCapacity);
  }

 private:
  static constexpr unsigned kShardBits = 10;
  static constexpr std::size_t kShards = std::size_t{1} << kShardBits;
  /// `key_high` に入る盤面 key の bit 数と、持駒の下位の bit 数。
  static constexpr unsigned kKeyHighBits = 32 - kShardBits;
  static constexpr unsigned kHandLowBits = 32 - kKeyHighBits;
  static constexpr std::uint32_t kHandHighMask = (std::uint32_t{1} << (kPackedHandBits - kHandLowBits)) - 1;
  static constexpr unsigned kLenShift = 16;

  static constexpr std::uint32_t kMinCapacity = 8;
  /// 充填率の上限 7/8 と、伸ばす倍率 9/8。倍率が小さいほど伸ばした直後の空きが減り、詰め直しの回数が増える。
  static constexpr std::uint64_t kMaxLoadNum = 7;
  static constexpr std::uint64_t kMaxLoadDen = 8;
  static constexpr std::uint32_t kGrowthDen = 8;

  struct Slot {
    std::uint32_t key_low{0};   ///< 盤面 key の下位 32 bit
    std::uint32_t key_high{0};  ///< 盤面 key の bit 32 から上（表を分けた bit を除く）と、持駒の下位
    /// 持駒の上位と、`kLenShift` から上に手数の内部表現 + 1。空きは 0。
    std::uint32_t hand_len{0};

    bool Empty() const noexcept { return hand_len == 0; }
    bool SameState(const Slot& rhs) const noexcept {
      return key_low == rhs.key_low && key_high == rhs.key_high && ((hand_len ^ rhs.hand_len) & kHandHighMask) == 0;
    }
    MateLen Len() const noexcept { return MateLen::FromOffsetBits((hand_len >> kLenShift) - 1); }
  };
  static_assert(sizeof(Slot) == 12);

  struct Shard {
    std::unique_ptr<Slot[]> slots;
    std::uint32_t capacity{0};
    std::uint32_t size{0};
  };

  static Slot Pack(const PvValidationState& state, MateLen len) noexcept {
    assert((static_cast<std::uint32_t>(state.or_hand) & ~HAND_BIT_MASK) == 0);
    assert(len.OffsetBits() + 1 < (std::uint32_t{1} << (32 - kLenShift)));
    const std::uint32_t hand = PackHand(state.or_hand);
    const auto key_high = static_cast<std::uint32_t>(state.board_key >> 32) & ((std::uint32_t{1} << kKeyHighBits) - 1);
    return Slot{static_cast<std::uint32_t>(state.board_key), key_high | (hand << kKeyHighBits),
                (hand >> kHandLowBits) | ((len.OffsetBits() + 1) << kLenShift)};
  }

  /// 走査を始める位置。盤面 key は一様なので、盤面が同じで持駒が違う局面を散らすために持駒を混ぜる。
  static std::uint32_t Home(const Slot& slot, std::uint32_t capacity) noexcept {
    const std::uint64_t key = (std::uint64_t{slot.key_high} << 32) | slot.key_low;
    const std::uint64_t mixed = (key ^ ((slot.hand_len & kHandHighMask) * std::uint64_t{0xff51afd7ed558ccd})) *
                                std::uint64_t{0x9e3779b97f4a7c15};
    return static_cast<std::uint32_t>(((mixed >> 32) * capacity) >> 32);
  }

  static std::uint32_t Next(const Shard& shard, std::uint32_t i) noexcept {
    return i + 1 == shard.capacity ? 0 : i + 1;
  }

  /// `key` と同じ局面の位置か、無ければ入れるべき空きの位置。
  static std::uint32_t Probe(const Shard& shard, const Slot& key) noexcept {
    std::uint32_t i = Home(key, shard.capacity);
    while (!shard.slots[i].Empty() && !shard.slots[i].SameState(key)) {
      i = Next(shard, i);
    }
    return i;
  }

  /// 要素の配列 1 つが占める領域。glibc の malloc は管理領域 8 byte を足して 16 byte 単位に、128 KiB 以上は
  /// page 単位に切り上げる。
  static std::uint64_t AllocBytes(std::uint32_t capacity) noexcept {
    if (capacity == 0) {
      return 0;
    }
    const std::uint64_t bytes = std::uint64_t{capacity} * sizeof(Slot) + 8;
    const std::uint64_t unit = bytes >= (std::uint64_t{128} << 10) ? 4096 : 16;
    return std::max<std::uint64_t>((bytes + unit - 1) / unit * unit, 32);
  }

  const Shard& ShardOf(const PvValidationState& state) const noexcept {
    return shards_[state.board_key >> (64 - kShardBits)];
  }
  Shard& ShardOf(const PvValidationState& state) noexcept { return shards_[state.board_key >> (64 - kShardBits)]; }

  void Store(const PvValidationState& state, MateLen len, bool keep_shorter) {
    Shard& shard = ShardOf(state);
    const Slot key = Pack(state, len);
    if (shard.size != 0) {
      Slot& slot = shard.slots[Probe(shard, key)];
      if (!slot.Empty()) {
        if (!keep_shorter || len < slot.Len()) {
          slot = key;
        }
        return;
      }
    }
    if ((std::uint64_t{shard.size} + 1) * kMaxLoadDen > std::uint64_t{shard.capacity} * kMaxLoadNum) {
      Grow(shard);
    }
    shard.slots[Probe(shard, key)] = key;
    ++shard.size;
    ++size_;
  }

  void Grow(Shard& shard) {
    const auto old = std::move(shard.slots);
    const std::uint32_t old_capacity = shard.capacity;
    shard.capacity = std::max(kMinCapacity, old_capacity + old_capacity / kGrowthDen);
    // 小さい表は 1 回の 9/8 倍では充填率の上限を下回らない。
    while ((std::uint64_t{shard.size} + 1) * kMaxLoadDen > std::uint64_t{shard.capacity} * kMaxLoadNum) {
      shard.capacity += shard.capacity / kGrowthDen;
    }
    shard.slots = std::make_unique<Slot[]>(shard.capacity);
    slot_bytes_ += AllocBytes(shard.capacity) - AllocBytes(old_capacity);
    max_capacity_ = std::max(max_capacity_, shard.capacity);
    for (std::uint32_t i = 0; i < old_capacity; ++i) {
      if (!old[i].Empty()) {
        shard.slots[Probe(shard, old[i])] = old[i];
      }
    }
  }

  std::vector<Shard> shards_;
  std::uint64_t size_{0};
  std::uint64_t slot_bytes_{0};
  std::uint32_t max_capacity_{0};  ///< 分けた表の capacity の最大
};

}  // namespace komori::search::detail

#endif  // KOMORI_SEARCH_CONSTRUCT_PORT_PROOF_STATE_TABLE_HPP_

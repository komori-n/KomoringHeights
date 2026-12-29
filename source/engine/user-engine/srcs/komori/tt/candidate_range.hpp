#ifndef KOMORI_TT_CANDIDATE_RANGE_HPP_
#define KOMORI_TT_CANDIDATE_RANGE_HPP_

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>

#include <misc.h>

#include "komori/shogi/typedefs.hpp"
#include "komori/tt/entry.hpp"
#include "komori/tt/eviction_priority.hpp"

// バケットの先頭からの添字と、キーを散らす定数を式の近傍に保持する。
// NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-avoid-magic-numbers)
namespace komori::tt {
inline constexpr std::size_t kBucketWays = 4;
inline constexpr std::size_t kLevelBuckets = 2;
/// レベルが満杯で、同じ盤面がこの件数以上なら次のレベルへ続ける。
inline constexpr std::size_t kSpillMin = 4;
/// 満杯で同じ盤面が `kSpillMin` 件未満のレベルは、続けてこの個数までしかたどらない。
inline constexpr std::size_t kMaxForeignLevels = 16;
/// あふれフラグの組の数。片付けで 1 組を消し、前に消した 1 組を揃え直す間も、残る 1 組が揃っているようにする。
inline constexpr std::size_t kSpillFlagSets = 3;
/// 混んだ表で、不要なあふれフラグの片付けを 1 バケット進めるまでの追加の回数（平均）。
inline constexpr std::uint64_t kSpillFlagSweepInterval = 8;

/// 種別ごとの追い出しの重み（未解決、反証、証明）。未解決だけを先に追い出すと確定した entry がレベルを占め、
/// 未解決の置き場がなくなって探索が進まなくなるので、件数と重みに比例した確率で種別を選ぶ。
inline constexpr std::array<std::uint32_t, detail::kEntryKinds> kEvictionKindWeights{10, 5, 1};

/// 置換に使う表の状態。
struct ReplacementState {
  std::atomic<bool> keep_proven{false};
  std::atomic<bool> keep_proof_shorter_than_chain{false};

  /// 追加のとき 1 つ目のバケットが満杯だった割合の目安（`kMaxCrowding` に近いほど多い）。
  /// 混んでいない間は 1 つ目のバケットだけを先読みし、追い出さずに次のレベルへ続ける。
  /// 混んだら 2 つ目も先読みし、レベルの中での置換と、不要になったあふれフラグの片付けを始める。
  static constexpr std::uint32_t kMaxCrowding = 64;
  std::atomic<std::uint32_t> crowding{0};

  /// 同じ盤面への追加を直列にする。同時に追加すると同じ持駒の entry が 2 つでき、古い pn/dn が残り続ける。
  static constexpr std::size_t kStripes = 1024;
  alignas(64) std::array<std::atomic<std::uint8_t>, kStripes> stripes{};

  /// 不要なあふれフラグの片付けの進み具合。`sweeping` を true にした thread だけが読み書きする。
  alignas(64) std::atomic<bool> sweeping{false};
  std::size_t sweep_bucket{0};
  std::size_t sweep_set{0};

  /// 表を空にしたとき、探索が止まっている状態で呼ぶ。
  void Reset() noexcept {
    crowding.store(0, std::memory_order_relaxed);
    sweep_bucket = 0;
    sweep_set = 0;
  }
};

class StripeGuard {
 public:
  StripeGuard(ReplacementState& state, Key key) noexcept
      : flag_{state.stripes[(key >> 20) % ReplacementState::kStripes]} {
    while (flag_.exchange(1, std::memory_order_acquire) != 0) {
      while (flag_.load(std::memory_order_relaxed) != 0) {
      }
    }
  }
  StripeGuard(const StripeGuard&) = delete;
  StripeGuard(StripeGuard&&) = delete;
  StripeGuard& operator=(const StripeGuard&) = delete;
  StripeGuard& operator=(StripeGuard&&) = delete;
  ~StripeGuard() { flag_.store(0, std::memory_order_release); }

 private:
  // 表が所有する。
  std::atomic<std::uint8_t>& flag_;  // NOLINT(cppcoreguidelines-avoid-const-or-ref-data-members)
};

/// 盤面キーだけで決まる候補の列。
///
///   level 0: [ bucket 0 (4 slots, 128B) ]  [ bucket 1 (4 slots, 128B) ]
///              ^ 先頭 3 slot のどれかのあふれフラグ(16 分類)が立っていれば次も読む
///   level 1: [ bucket 0 (4 slots, 128B) ]  [ bucket 1 (4 slots, 128B) ]
///     ... (同じ盤面の entry が埋めている限り続く)
///
/// バケットはキャッシュ効率の単位であり、空きに着けばそこで読み終わる。レベルは衝突の分散と、その場で追い出す単位である。
/// あふれフラグは、同じ盤面の持駒違いを消し合わせずに広げ、あふれていない盤面では余計なレベルを読まずに済ませるためにある。
///
/// 盤面キーだけで置き場所を決めるのは、持駒の優等関係で entry を使い回すためである。候補レベルの中で追い出すため、
/// 全表を走査する GC が要らない。
///
/// 不変条件と仕様:
/// - バケット 0、バケット 1 の順に前から埋める
/// - 探索中は使用中の slot を空きへ戻さないため、空きより後ろは見なくてよい
/// - entry は動かさない
/// - 使用中の entry へ届くのに要るあふれフラグは立っている。16 分類を別の盤面と共有するので、追加する盤面から見て
///   不要でも消してはならない。消すのは、要るフラグを立て直しながら表を回る `SweepSpillFlags()` だけである。
///   フラグを立ててから entry を書くまでに片付けが 1 周より長く進んだときだけ、次の 1 周まで引けないことがある
/// - あふれフラグは slot に付くため、entry が入れ替わっても残る。あふれていない盤面でも立っていることがある
/// - 次のレベルへ進むのは、表が混んでいないとき、レベルに同じ盤面が `kSpillMin` 件以上あるとき、
///   または追い出せる entry が無いときである
/// - 同じ盤面の持駒違いは、なるべく互いに追い出さない。同じ盤面が埋めたレベルの数には上限を設けず、
///   レベルの中ではほかの盤面の entry を先に追い出す。互いに追い出すと、持駒の種類が多い盤面では書いた
///   entry がすぐ失われ、探索が進まなくなる
class CandidateRange {
 public:
  CandidateRange() = default;
  CandidateRange(Entry* entries, std::size_t num_buckets, ReplacementState* state) noexcept
      : entries_{entries}, num_buckets_{num_buckets}, state_{state} {}

  bool KeepsProofShorterThanChain() const noexcept {
    return state_->keep_proof_shorter_than_chain.load(std::memory_order_relaxed);
  }

  /// 最初に読む entry。
  Entry* First(Key key) const noexcept { return entries_ + BucketOf(key) * kBucketWays; }

  /// 表が混んでいるときだけ、離れた場所にある 2 つ目のバケットも先読みする。空いている表では 1 つ目で終わる。
  void Prefetch(Key key) const noexcept {
    ::prefetch(First(key));
    if (IsCrowded()) {
      ::prefetch(LevelAt(key, 0).buckets[1]);
    }
  }

  /// `key` の候補の slot を順に `step(Entry&)` へ渡す。`step` は、空きに着いたか打ち切るときに false を返す。
  template <typename Step>
  void WalkSlots(Key key, const Step& step) const {
    Entry* bucket = First(key);
    for (std::size_t index = 1; bucket != nullptr; ++index) {
      for (std::size_t way = 0; way < kBucketWays; ++way) {
        if (!step(bucket[way])) {
          return;
        }
      }
      bucket = NextBucket(key, index);
    }
  }

  /// `key` の entry を順に `visit(Entry&)` へ渡す。`visit` が false を返すと止まる。
  template <typename Visit>
  void Walk(Key key, const Visit& visit) const {
    // 一致しない slot は版を確かめない。entry は動かないので、書換え中の値を読んでも見落とすのはその entry だけである。
    WalkSlots(key, [&](Entry& entry) { return !entry.IsNull() && (!entry.IsFor(key) || visit(entry)); });
  }

  /// `key` の entry の一貫した写しを順に `visit(const EntrySnapshot&, Entry&)` へ渡す。
  template <typename Visit>
  void WalkSnapshots(Key key, const Visit& visit) const {
    Walk(key, [&](Entry& entry) {
      EntrySnapshot snapshot;
      return entry.ProbeSnapshot(key, snapshot) != Entry::ProbeResult::kHit || visit(snapshot, entry);
    });
  }

  /// `key` の entry を 1 つずつ lock して `visit(Entry&)` へ渡す。
  template <typename Visit>
  void WalkLocked(Key key, const Visit& visit) const {
    Walk(key, [&](Entry& entry) {
      const std::lock_guard lock{entry};
      if (!entry.IsNull() && entry.IsFor(key)) {
        visit(entry);
      }
      return true;
    });
  }

  /// `is_same(const Entry&)` が選ぶ既存の entry か、新しく作った entry を lock して返す。全てのレベルが保護されていれば
  /// nullptr。
  template <typename IsSame>
  Entry* FindOrInsert(Key key,
                      Hand hand,
                      Depth depth,
                      ProtectionGeneration generation,
                      Color or_color,
                      const IsSame& is_same) const {
    if (Entry* const found = FindLocked(key, is_same)) {
      return found;
    }
    const StripeGuard guard{*state_, key};
    for (;;) {
      // ほかの thread が先に追加していないかを、直列にした後で確かめ直す。
      if (Entry* const found = FindLocked(key, is_same)) {
        return found;
      }
      const auto [entry, retry] = Place(key, hand, depth, generation, or_color, kSpillMin);
      if (!retry) {
        return entry;
      }
    }
  }

  /// 探索が止まっている状態で、`Walk()` が `entry` に届くようあふれフラグを立てる。候補の外か、前に空きがあれば false。
  bool RestoreSpillFlags(const Entry& entry) const {
    const Key key = entry.BoardKey();
    for (std::size_t level_index = 0; level_index < LevelLimit(); ++level_index) {
      for (const Entry* const bucket : LevelAt(key, level_index).buckets) {
        for (std::size_t way = 0; way < kBucketWays; ++way) {
          if (&bucket[way] == &entry) {
            SetSpillFlagsBefore(key, level_index);
            return true;
          }
          if (bucket[way].IsNull()) {
            return false;
          }
        }
      }
    }
    return false;
  }

  /// 探索が止まっている状態で、`bucket` 番目のバケットのあふれフラグを `flags` に替える。
  void ReplaceSpillFlags(std::size_t bucket, std::uint32_t flags) const {
    for (std::size_t set = 0; set < kSpillFlagSets; ++set) {
      Entry& slot = entries_[bucket * kBucketWays + set];
      WriteSpillFlags(slot, kSpillFlagMask, false);
      WriteSpillFlags(slot, flags, true);
    }
  }

  /// 探索が止まっている状態で `snapshot` を入れる。レベルが満杯なら追い出さずに次のレベルへ続ける。
  void InsertRestored(const EntrySnapshot& snapshot, ProtectionGeneration generation) const {
    const auto placed =
        Place(snapshot.BoardKey(), snapshot.GetHand(), snapshot.MinDepth(), generation, BLACK, /*spill_min=*/0);
    if (placed.entry != nullptr) {
      placed.entry->ImportKeepingSpillFlags(snapshot);
    }
  }

 private:
  struct Level {
    std::array<Entry*, kLevelBuckets> buckets;
    std::size_t level_index;
  };
  struct Placed {
    Entry* entry;  ///< lock 済み
    bool retry;    ///< ほかの thread と競合したので、探すところからやり直す
  };

  static std::uint32_t SpillFlagBit(Key key) noexcept { return std::uint32_t{1} << (16 + ((key >> 32) & 15)); }

  static std::uint64_t Mix(std::uint64_t x) noexcept {
    x = (x ^ (x >> 32)) * 0xd6e8feb86659fd93ULL;
    x = (x ^ (x >> 32)) * 0xd6e8feb86659fd93ULL;
    return x ^ (x >> 32);
  }

  std::size_t BucketOf(std::uint64_t hash) const noexcept {
    return ((hash & std::numeric_limits<std::uint32_t>::max()) * num_buckets_) >> 32;
  }

  Level LevelAt(Key key, std::size_t level_index) const noexcept {
    const std::uint64_t hash = level_index == 0 ? key : Mix(key + level_index * 0x9e3779b97f4a7c15ULL);
    const std::size_t first = BucketOf(hash);
    std::size_t second = BucketOf(hash >> 32);
    if (second == first) {
      second = first + 1 == num_buckets_ ? 0 : first + 1;
    }
    return {{entries_ + first * kBucketWays, entries_ + second * kBucketWays}, level_index};
  }

  /// 表に入るレベルの数。表の全体を 1 つの盤面が埋めても走査が終わるようにする。
  std::size_t LevelLimit() const noexcept { return std::max(num_buckets_ / kLevelBuckets, kMaxForeignLevels); }

  bool HasSpillFlag(const Level& level, Key key) const noexcept {
    std::uint32_t flags = 0;
    for (std::size_t set = 0; set < kSpillFlagSets; ++set) {
      flags |= level.buckets[0][set].AuxBits();
    }
    return level.level_index + 1 < LevelLimit() && (flags & SpillFlagBit(key)) != 0;
  }

  /// `index - 1` 番目までのバケットが満杯のとき、次に見るバケット。なければ nullptr。
  // 容量が足りていれば、ほとんどの走査は 1 つ目のバケットの空きで終わる。`Walk()` を小さく保つため展開させない。
  [[gnu::noinline]] Entry* NextBucket(Key key, std::size_t index) const noexcept {
    const std::size_t level_index = index / kLevelBuckets;
    const std::size_t in_level = index % kLevelBuckets;
    if (in_level == 0 && !HasSpillFlag(LevelAt(key, level_index - 1), key)) {
      return nullptr;
    }
    return LevelAt(key, level_index).buckets[in_level];
  }

  template <typename IsSame>
  Entry* FindLocked(Key key, const IsSame& is_same) const {
    Entry* found = nullptr;
    Walk(key, [&](Entry& entry) {
      if (!is_same(entry)) {
        return true;
      }
      entry.lock();
      if (entry.IsFor(key) && is_same(entry)) {
        found = &entry;
        return false;
      }
      entry.unlock();
      return true;
    });
    return found;
  }

  /// `bucket` の最初の空き。使い回せる entry も空きに含む。なければ nullptr。
  static Entry* FindFree(Entry* bucket) {
    for (std::size_t way = 0; way < kBucketWays; ++way) {
      if (bucket[way].IsNull() || bucket[way].IsFor(kInvalidKey)) {
        return &bucket[way];
      }
    }
    return nullptr;
  }

  static Placed TakeFree(Entry& entry, Key key, Hand hand, Depth depth) {
    entry.lock();
    if (!entry.IsNull() && !entry.IsFor(kInvalidKey)) {
      entry.unlock();
      return {nullptr, true};
    }
    entry.Init(key, hand, depth);
    return {&entry, false};
  }

  static Placed Replace(Entry& victim, Key key, Hand hand, Depth depth, ProtectionGeneration generation) {
    const Key victim_key = victim.BoardKey();
    const Hand victim_hand = victim.GetHand();
    victim.lock();
    if (!victim.IsFor(victim_key, victim_hand) || victim.IsProtected(generation)) {
      victim.unlock();
      return {nullptr, true};
    }
    victim.Init(key, hand, depth);
    return {&victim, false};
  }

  bool IsCrowded() const noexcept {
    return state_->crowding.load(std::memory_order_relaxed) > ReplacementState::kMaxCrowding / 2;
  }

  void SampleCrowding(Key key, bool first_bucket_full) const noexcept {
    // 追加のたびに書くと thread 間で cache line を奪い合うので、一部の盤面だけで数える。
    constexpr Key kSampleInterval = 64;
    if (key % kSampleInterval != 0) {
      return;
    }
    const auto crowding = state_->crowding.load(std::memory_order_relaxed);
    if (crowding != (first_bucket_full ? ReplacementState::kMaxCrowding : 0)) {
      state_->crowding.store(first_bucket_full ? crowding + 1 : crowding - 1, std::memory_order_relaxed);
    }
  }

  /// レベルが満杯で、同じ盤面が `spill_min` 件以上か全て保護されていれば、次のレベルへ続ける。表が空いている間は、
  /// 何も失わないよう常に続ける。
  Placed Place(Key key, Hand hand, Depth depth, ProtectionGeneration generation, Color or_color, std::size_t spill_min)
      const {
    Entry* const first_free = FindFree(First(key));
    SampleCrowding(key, first_free == nullptr);
    if (first_free != nullptr) {
      return TakeFree(*first_free, key, hand, depth);
    }
    // 表の状態を持たない擬似乱数なので、Threads 1 の探索を再現できる。
    const std::uint64_t random = Mix(key + static_cast<std::uint64_t>(hand) * 0x9e3779b97f4a7c15ULL);
    if (!IsCrowded()) {
      spill_min = 0;
    } else if (random % kSpillFlagSweepInterval == 0) {
      SweepSpillFlags();
    }
    std::size_t level_index = 0;
    std::size_t foreign_levels = 0;
    for (;; ++level_index) {
      const Level level = LevelAt(key, level_index);
      for (Entry* const bucket : level.buckets) {
        if (Entry* const free = FindFree(bucket)) {
          return TakeFree(*free, key, hand, depth);
        }
      }
      const std::size_t same = CountSame(level, key);
      foreign_levels = same < kSpillMin ? foreign_levels + 1 : 0;
      if (foreign_levels == kMaxForeignLevels || level_index + 1 == LevelLimit()) {
        break;
      }
      if (same < spill_min) {
        if (Entry* const victim = SelectVictim(level, key, generation, or_color, random)) {
          return Replace(*victim, key, hand, depth, generation);
        }
      }
      SetSpillFlag(level, key);
    }
    // 続けられるレベルがなければ、どのレベルでも追い出せるものを使う。あふれフラグは最後のレベルまで立っている。
    for (std::size_t i = level_index + 1; i-- > 0;) {
      if (Entry* const victim = SelectVictim(LevelAt(key, i), key, generation, or_color, random)) {
        return Replace(*victim, key, hand, depth, generation);
      }
    }
    return {nullptr, false};
  }

  static void WriteSpillFlags(Entry& slot, std::uint32_t flags, bool on) {
    if ((slot.AuxBits() & flags) == (on ? flags : 0)) {
      return;
    }
    const std::lock_guard lock{slot};
    slot.SetSpillFlags(flags, on);
  }

  /// 片付けがどの組を消していても残るよう、全ての組に立てる。
  static void SetSpillFlag(const Level& level, Key key) {
    for (std::size_t set = 0; set < kSpillFlagSets; ++set) {
      WriteSpillFlags(level.buckets[0][set], SpillFlagBit(key), true);
    }
  }

  void SetSpillFlagsBefore(Key key, std::size_t level_index) const {
    for (std::size_t i = 0; i < level_index; ++i) {
      SetSpillFlag(LevelAt(key, i), key);
    }
  }

  /// `key` の候補のうち、`bucket` を含む最初のレベルの番号。
  std::size_t LevelIndexOf(Key key, const Entry* bucket) const noexcept {
    std::size_t level_index = 0;
    for (; level_index < LevelLimit(); ++level_index) {
      const auto buckets = LevelAt(key, level_index).buckets;
      if (std::find(buckets.begin(), buckets.end(), bucket) != buckets.end()) {
        return level_index;
      }
    }
    assert(false);
    return 0;
  }

  /// 使われなくなったあふれフラグの片付けを 1 バケット進める。残し続けると、長い探索で走査が際限なく延びる。
  /// 消した組は次の 1 周で揃い、別の組を消すのはその後なので、途中のどの時点でも使用中の entry を引ける。
  void SweepSpillFlags() const {
    // 取り消す区間で進めると、立て直したフラグだけが巻き戻り、揃っていない組を頼りに残りを消してしまう。
    if (tl_entry_undo_log != nullptr || state_->sweeping.exchange(true, std::memory_order_acquire)) {
      return;
    }
    Entry* const bucket = entries_ + state_->sweep_bucket * kBucketWays;
    for (std::size_t way = 0; way < kBucketWays; ++way) {
      const auto header = bucket[way].LoadHeader();
      if (!header.IsNull() && !header.IsFor(kInvalidKey)) {
        SetSpillFlagsBefore(header.board_key, LevelIndexOf(header.board_key, bucket));
      }
    }
    WriteSpillFlags(bucket[state_->sweep_set], kSpillFlagMask, false);
    if (++state_->sweep_bucket == num_buckets_) {
      state_->sweep_bucket = 0;
      state_->sweep_set = (state_->sweep_set + 1) % kSpillFlagSets;
    }
    state_->sweeping.store(false, std::memory_order_release);
  }

  static std::size_t CountSame(const Level& level, Key key) {
    std::size_t same = 0;
    for (const Entry* const bucket : level.buckets) {
      for (std::size_t way = 0; way < kBucketWays; ++way) {
        same += !bucket[way].IsNull() && bucket[way].IsFor(key) ? 1 : 0;
      }
    }
    return same;
  }

  /// 種別を選び、その中で最初に追い出す entry を返す。保護された entry は選ばず、選べなければ nullptr。
  /// `key` の entry は、ほかの盤面の entry がある限り選ばない。
  /// `keep_proven` なら、それより優先して、ほかの種別がある限り証明を選ばない。
  Entry* SelectVictim(const Level& level,
                      Key key,
                      ProtectionGeneration generation,
                      Color or_color,
                      std::uint64_t random) const {
    struct Evictable {
      Entry* entry;
      detail::EntryKind kind;
    };
    const bool keep_proven = state_->keep_proven.load(std::memory_order_relaxed);
    std::array<Evictable, kLevelBuckets * kBucketWays> evictables;
    std::array<std::uint32_t, detail::kEntryKinds> weights{};
    std::size_t count = 0;
    int lowest_retention = std::numeric_limits<int>::max();
    for (Entry* const bucket : level.buckets) {
      for (std::size_t way = 0; way < kBucketWays; ++way) {
        if (bucket[way].IsProtected(generation)) {
          continue;
        }
        const auto kind = detail::KindOf(bucket[way]);
        const int retention =
            (keep_proven && kind == detail::EntryKind::kProven ? 2 : 0) + (bucket[way].IsFor(key) ? 1 : 0);
        if (retention > lowest_retention) {
          continue;
        }
        if (retention < lowest_retention) {
          lowest_retention = retention;
          weights = {};
          count = 0;
        }
        evictables[count++] = {&bucket[way], kind};
        weights[static_cast<std::size_t>(kind)] += kEvictionKindWeights[static_cast<std::size_t>(kind)];
      }
    }
    if (count == 0) {
      return nullptr;
    }
    auto rest = static_cast<std::uint32_t>(((random >> 32) * (weights[0] + weights[1] + weights[2])) >> 32);
    std::size_t chosen = 0;
    while (rest >= weights[chosen]) {
      rest -= weights[chosen++];
    }

    Entry* victim = nullptr;
    detail::EvictionPriority first{};
    for (std::size_t i = 0; i < count; ++i) {
      if (static_cast<std::size_t>(evictables[i].kind) != chosen) {
        continue;
      }
      // 選んだ後に別の thread が書き換えても、種別は選んだときの値で比べる。
      const auto priority = detail::MakeEvictionPriority(*evictables[i].entry, evictables[i].kind, or_color);
      if (victim == nullptr || detail::EvictsBefore(priority, first)) {
        victim = evictables[i].entry;
        first = priority;
      }
    }
    return victim;
  }

  Entry* entries_{};
  std::size_t num_buckets_{};
  ReplacementState* state_{};
};
}  // namespace komori::tt
// NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-avoid-magic-numbers)

#endif  // KOMORI_TT_CANDIDATE_RANGE_HPP_

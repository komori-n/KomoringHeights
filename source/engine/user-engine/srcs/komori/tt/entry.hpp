#ifndef KOMORI_TT_ENTRY_HPP_
#define KOMORI_TT_ENTRY_HPP_

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <ostream>
#include <type_traits>
#include <utility>
#include <vector>

#include <komori/saturation_arithmetic.hpp>

#include "komori/common/pv_candidate_order.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/typedefs.hpp"

// エントリのビット幅、マスク、シフト量は 32-byte 配置の定義として表現箇所に保持する。
// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers)
namespace komori::tt {
/// 手順構築で使う PV保護世代。0 は未保護を表す。
using ProtectionGeneration = std::uint8_t;
constexpr ProtectionGeneration kInitialProtectionGeneration = 1;
constexpr ProtectionGeneration kMaxProtectionGeneration = 127;

/// `protection_generation_` の下位 8 bit が PV保護世代、上位 16 bit があふれフラグ（`CandidateRange`）。
/// あふれフラグは slot に付くもので、entry の中身が入れ替わっても残す。
constexpr std::uint32_t kGenerationMask = 0xff;
constexpr std::uint32_t kSpillFlagMask = 0xffff0000;

/// 手順構築の診断中だけ設定する、`Entry::lock` の競合回数の計数先。nullptr なら何も数えない（詰み探索は nullptr）。
inline thread_local std::uint64_t* tl_write_conflict_counter = nullptr;

class Entry;

/// 通常TT entry の書込み前の4 word。
struct EntryUndoRecord {
  std::uint32_t index;       ///< `EntryUndoLog::begin` からの slot 番号
  std::uint32_t prev_stamp;  ///< 記録前の `EntryUndoLog::stamps` の印。無ければ 0
  std::uint64_t word0;
  std::uint64_t word1;
  std::uint64_t word2;
  std::uint64_t word3;
};

/// 取消しの記録がある slot の番号 → 最後に記録した `scope`。記録の無い slot は持たないので、大きさは TT の容量ではなく
/// 記録の件数に比例する。線形走査の open addressing で、印 0 が空きを表す。
class EntryUndoStamps {
 public:
  /// `index` の印を `scope`（1 以上）にして、直前の印（無ければ 0）を返す。
  std::uint32_t Exchange(std::uint32_t index, std::uint32_t scope) {
    if (slots_) {
      Slot& slot = slots_[Probe(index)];
      if (slot.stamp != 0) {
        return std::exchange(slot.stamp, scope);
      }
    }
    if ((size_ + 1) * kMaxLoadDen > capacity_ * kMaxLoadNum) {
      Grow();
    }
    slots_[Probe(index)] = {index, scope};
    ++size_;
    return 0;
  }

  /// `index` の印を、記録を積む前の `stamp` へ戻す。0 なら取り除く。
  void Restore(std::uint32_t index, std::uint32_t stamp) noexcept {
    std::size_t hole = Probe(index);
    assert(slots_[hole].stamp != 0);
    if (stamp != 0) {
      slots_[hole].stamp = stamp;
      return;
    }
    // 後ろに続く要素のうち、本来の位置が空きより手前のものを空きへ詰める。詰めないと走査がここで切れる。
    const std::size_t mask = capacity_ - 1;
    for (std::size_t i = (hole + 1) & mask; slots_[i].stamp != 0; i = (i + 1) & mask) {
      if (((i - Home(slots_[i].index)) & mask) >= ((i - hole) & mask)) {
        slots_[hole] = slots_[i];
        hole = i;
      }
    }
    slots_[hole].stamp = 0;
    --size_;
  }

  std::size_t Size() const noexcept { return size_; }
  std::uint64_t Bytes() const noexcept { return capacity_ * sizeof(Slot); }

  /// 印がさらに `more` 件増えるまでに確保する領域の最大（byte）。伸ばす間は新旧の領域が同時にある。
  std::uint64_t PeakBytesAfter(std::uint64_t more) const noexcept {
    std::uint64_t capacity = capacity_;
    std::uint64_t peak = capacity;
    while ((size_ + more) * kMaxLoadDen > capacity * kMaxLoadNum) {
      const std::uint64_t grown = capacity == 0 ? kMinCapacity : capacity * 2;
      peak = capacity + grown;
      capacity = grown;
    }
    return peak * sizeof(Slot);
  }

  void Release() noexcept {
    slots_.reset();
    capacity_ = 0;
    size_ = 0;
  }

 private:
  struct Slot {
    std::uint32_t index;
    std::uint32_t stamp;
  };

  /// `Home` が上位 bit を取り出すための shift。capacity が 2^k なら 64 - k。
  static constexpr std::uint32_t kMinCapacityShift = 54;
  static constexpr std::size_t kMinCapacity = std::size_t{1} << (64 - kMinCapacityShift);
  /// 充填率の上限 3/4。線形走査が長くなりすぎない範囲で、1 件あたりの領域を抑える。
  static constexpr std::size_t kMaxLoadNum = 3;
  static constexpr std::size_t kMaxLoadDen = 4;

  /// TT の slot は近い番号がまとまって書かれるので、乗算で散らす。
  std::size_t Home(std::uint32_t index) const noexcept {
    return static_cast<std::size_t>((index * std::uint64_t{0x9E3779B97F4A7C15}) >> shift_);
  }

  /// `index` を持つ位置か、無ければ入れるべき空きの位置。
  std::size_t Probe(std::uint32_t index) const noexcept {
    const std::size_t mask = capacity_ - 1;
    std::size_t i = Home(index);
    while (slots_[i].stamp != 0 && slots_[i].index != index) {
      i = (i + 1) & mask;
    }
    return i;
  }

  void Grow() {
    const auto old = std::move(slots_);
    const std::size_t old_capacity = capacity_;
    capacity_ = old_capacity == 0 ? kMinCapacity : old_capacity * 2;
    shift_ = old_capacity == 0 ? kMinCapacityShift : shift_ - 1;
    slots_ = std::make_unique<Slot[]>(capacity_);
    for (std::size_t i = 0; i < old_capacity; ++i) {
      if (old[i].stamp != 0) {
        slots_[Probe(old[i].index)] = old[i];
      }
    }
  }

  std::unique_ptr<Slot[]> slots_;
  std::size_t capacity_{0};
  std::size_t size_{0};
  std::uint32_t shift_{0};
};

/// 取消しの記録の列。記録を 8 byte の語に並べ、塊に分けて確保する。塊の大きさは倍々に伸ばして `kMaxChunkShift`
/// で止める。1 つの配列を倍々に伸ばすと件数の最大 2 倍の領域を持ち、伸ばす間はさらに旧領域も持つ。この形なら余分は
/// 最後の塊 1 つに収まる。縮めても塊は返さない。
///
/// 記録は、4 word のうち `BlankRecord` の値と違うものだけを並べ、最後に見出しを置く。空の slot の記録は見出し
/// だけになる。列は後ろからだけ辿れる。
class EntryUndoRecords {
 public:
  /// 記録の件数。
  std::size_t size() const noexcept { return count_; }
  bool empty() const noexcept { return count_ == 0; }
  /// 列の終わりの位置。印に使い、`PopUntil` と `Filter` に渡す。
  std::size_t End() const noexcept { return size_; }

  void Push(const EntryUndoRecord& record) {
    assert(record.prev_stamp <= kMaxStamp);
    const EntryUndoRecord blank = BlankRecord(record.index, record.prev_stamp);
    const std::uint64_t words[] = {record.word0, record.word1, record.word2, record.word3};
    const std::uint64_t blank_words[] = {blank.word0, blank.word1, blank.word2, blank.word3};
    std::uint64_t mask = 0;
    for (unsigned k = 0; k < 4; ++k) {
      if (words[k] != blank_words[k]) {
        mask |= std::uint64_t{1} << k;
        PushWord(words[k]);
      }
    }
    PushWord(std::uint64_t{record.index} | (std::uint64_t{record.prev_stamp} << kStampShift) | (mask << kMaskShift));
    ++count_;
  }

  /// `first` より後ろの記録を新しい順に `fn` へ渡し、列を `first` まで縮める。
  template <typename F>
  void PopUntil(std::size_t first, F&& fn) {
    assert(first <= size_);
    while (size_ > first) {
      const std::uint64_t head = At(size_ - 1);
      size_ -= Words(head);
      fn(Decode(size_, head));
      --count_;
    }
  }

  /// `first` より後ろの記録を新しい順に `keep` へ渡し、`keep` が false を返した記録を除いて、残りを元の順に詰める。
  template <typename F>
  void Filter(std::size_t first, F&& keep) {
    assert(first <= size_);
    // 残す記録を後ろへ寄せてから、まとめて `first` へ移す。どちらも移す先が元の位置以後か以前に限られ、上書きしない。
    std::size_t src = size_;
    std::size_t dst = size_;
    while (src > first) {
      const std::uint64_t head = At(src - 1);
      const std::size_t words = Words(head);
      src -= words;
      if (keep(Decode(src, head))) {
        dst -= words;
        for (std::size_t j = words; j-- > 0;) {
          At(dst + j) = At(src + j);
        }
      } else {
        --count_;
      }
    }
    const std::size_t kept = size_ - dst;
    for (std::size_t j = 0; j < kept; ++j) {
      At(first + j) = At(dst + j);
    }
    size_ = first + kept;
  }

  void clear() noexcept {
    size_ = 0;
    count_ = 0;
  }

  void Release() noexcept {
    std::vector<std::unique_ptr<std::uint64_t[]>>{}.swap(chunks_);
    clear();
  }

  /// 記録がさらに `more` 件増えるまでに確保する領域の最大（byte）。全て 4 word を持つ記録と見込む。塊の指しの配列は、
  /// 伸ばす間の新旧を含めて塊 1 つあたり 3 語と見込む。
  std::uint64_t PeakBytesAfter(std::uint64_t more) const noexcept {
    const std::uint64_t needed = size_ + more * kMaxWords;
    const std::size_t chunks = std::max<std::size_t>(chunks_.size(), needed == 0 ? 0 : ChunkOf(needed - 1) + 1);
    return ChunkBegin(chunks) * sizeof(std::uint64_t) + chunks * 3 * sizeof(void*);
  }

  /// 未使用の slot の内容。記録が持たない word はこの値になる。
  static constexpr EntryUndoRecord BlankRecord(std::uint32_t index, std::uint32_t prev_stamp) noexcept {
    return {index, prev_stamp, static_cast<std::uint64_t>(kInvalidHand), 0, 0, 0};
  }

 private:
  static constexpr std::size_t kMaxWords = 5;
  static constexpr unsigned kStampShift = 32;
  static constexpr unsigned kMaskShift = 60;
  static constexpr std::uint32_t kMaxStamp = (std::uint32_t{1} << (kMaskShift - kStampShift)) - 1;

  static unsigned Mask(std::uint64_t head) noexcept { return static_cast<unsigned>(head >> kMaskShift); }
  /// 見出しが `head` の記録の語数。
  static std::size_t Words(std::uint64_t head) noexcept {
    return 1 + static_cast<std::size_t>(__builtin_popcount(Mask(head)));
  }

  /// `i` から始まり見出しが `head` の記録。
  EntryUndoRecord Decode(std::size_t i, std::uint64_t head) const noexcept {
    EntryUndoRecord record =
        BlankRecord(static_cast<std::uint32_t>(head), static_cast<std::uint32_t>(head >> kStampShift) & kMaxStamp);
    std::uint64_t* const words[] = {&record.word0, &record.word1, &record.word2, &record.word3};
    const unsigned mask = Mask(head);
    for (unsigned k = 0; k < 4; ++k) {
      if ((mask >> k) & 1) {
        *words[k] = At(i++);
      }
    }
    return record;
  }

  static constexpr unsigned kFirstChunkShift = 8;
  static constexpr unsigned kMaxChunkShift = 15;
  static constexpr std::size_t kGrowingChunks = kMaxChunkShift - kFirstChunkShift;
  /// 大きさが `1 << kMaxChunkShift` で揃う最初の塊の先頭。
  static constexpr std::size_t kUniformBegin = ((std::size_t{1} << kGrowingChunks) - 1) << kFirstChunkShift;

  void PushWord(std::uint64_t word) {
    if (size_ == ChunkBegin(chunks_.size())) {
      chunks_.push_back(std::make_unique<std::uint64_t[]>(ChunkBegin(chunks_.size() + 1) - size_));
    }
    At(size_++) = word;
  }

  std::uint64_t& At(std::size_t i) noexcept {
    const std::size_t chunk = ChunkOf(i);
    return chunks_[chunk][i - ChunkBegin(chunk)];
  }
  std::uint64_t At(std::size_t i) const noexcept {
    const std::size_t chunk = ChunkOf(i);
    return chunks_[chunk][i - ChunkBegin(chunk)];
  }

  /// `chunk` 番目の塊の先頭の位置。`chunk` が塊の数なら、確保済みの語数。
  static constexpr std::size_t ChunkBegin(std::size_t chunk) noexcept {
    if (chunk <= kGrowingChunks) {
      return ((std::size_t{1} << chunk) - 1) << kFirstChunkShift;
    }
    return kUniformBegin + ((chunk - kGrowingChunks) << kMaxChunkShift);
  }

  static std::size_t ChunkOf(std::size_t i) noexcept {
    if (i < kUniformBegin) {
      const std::uint64_t x = (i >> kFirstChunkShift) + 1;
      return static_cast<std::size_t>(63 - __builtin_clzll(x));
    }
    return kGrowingChunks + ((i - kUniformBegin) >> kMaxChunkShift);
  }

  std::vector<std::unique_ptr<std::uint64_t[]>> chunks_;
  std::size_t size_{0};   ///< 語数
  std::size_t count_{0};  ///< 記録の件数
};

/// `[begin, end)` の entry の書込み前の内容を、書込み順に積む。
/// slot ごとに同じ `scope` では最初の 1 回だけ記録する（`stamps` は slot ごとに最後に記録した `scope` を持つ）。
/// `scope` は途中の印を取るたびに進み巻戻しで戻る。
struct EntryUndoLog {
  const Entry* begin{};
  const Entry* end{};
  std::uint32_t scope{1};
  EntryUndoStamps stamps;
  EntryUndoRecords records;
};

/// 設定中のthreadだけ、`Entry` の書込みlockと最小深さの更新が書込み前の内容を積む。詰み探索は nullptr。
inline thread_local EntryUndoLog* tl_entry_undo_log = nullptr;

/**
 * 局面の探索結果をメモリ上に格納するためのクラス。
 *
 * 実行速度を高めるために可読性や保守性を犠牲にして1クラスに機能を詰め込んでいる。置換表の Look Up は詰将棋探索において
 * 最もよく使う機能であるため、泥臭く高速化することで全体の性能向上につながる。
 *
 * ## 実装詳細
 *
 * 他のクラスよりも可読性を犠牲にしているため、普段よりも仕様を詳細に記す。
 *
 * `Entry` は通常 TT の hot path に載るため 32 bytes に保つ。
 * `protection_generation_` に PV保護世代を格納する。
 *
 * ```
 *                       1      2      3      4      5      6      7      8
 *                    +------+------+------+------+------+------+------+------+
 *                  0 |           hand_           |          control_         |
 *                    +------+------+------+------+------+------+------+------+
 *                  8 |                      board_key_                       |
 *                    +------+------+------+------+------+------+------+------+
 *                 16 |    searched_len_      |pv_move_|            pn_            |
 *                    +------+------+------+------+------+------+------+------+
 *                 24 |    protection_generation_    |            dn_            |
 *                    +------+------+------+------+------+------+------+------+
 * control_: min_depth (12bit), data (8bit), version (12bit)
 * data: unused, repetition_state, pv_chain_complete
 * ```
 *
 * ### 排他処理
 *
 * reader は `Entry::LoadSnapshot()` で一貫した値を取得する。reader は RMW を行わず、writer が更新中または
 * 読み取り中に更新された場合だけ再試行する。writer は `Entry::lock()` / `Entry::unlock()` で排他する。
 * version は12bitで、読み取り中に2048回更新されると control が一致しうる。このとき別局面の盤面キーと
 * payload が混ざらないよう、reader は payload の後で盤面キーを読み直す。最小深さ更新（`TryUpdateMinDepth()`）は
 * snapshotの読み取り開始から更新の完了までに、同じEntryが2048回更新されないことを前提とする。
 *
 * 以下の関数は snapshot を取得しなくても呼ぶことができる。
 *
 * - IsNull()
 *
 * ### 無効エントリ・有効エントリの判定
 *
 * 配列により一気にメモリ確保したいので、デフォルトコンストラクト可能になっている。デフォルトコンストラクト時は
 * エントリに無効値を格納する。ここで、エントリが無効とは、`hand_` が `kInvalidHand` であることを指す。
 * `board_key_ == kInvalidKey` を用いると、1/2^64 の確率で誤検知してしまう欠点があるため、`hand_` に無効値を格納する方が
 * 優れている。
 *
 * エントリが無効のとき、保存データに対して以下の公開関数を呼ぶことができる。排他制御用の関数は、エントリの
 * 有効・無効にかかわらず呼ぶことができる。以下に含まれない保存データ用の公開関数は `!IsNull()` を事前条件とする。
 *
 * - Init()
 * - operator=()（コピー元は有効なエントリ）
 * - SetNull()
 * - IsNull()
 * - IsFor(board_key, hand)（`hand != kInvalidHand`）
 * - GetHand()
 *
 * ### 千日手の保存方法
 *
 * エントリには、以前に探索したときに千日手を見つけたかどうかを保存する。明示的に `SetPossibleRepetition()` を
 * コールすることで、このフラグを立てることができる。また、`IsPossibleRepetition()` により千日手フラグを取得できる。
 *
 * ### Look Up
 *
 * 探索結果の取得には関数 `LookUp()` を用いる。`LookUp()` は優等性や劣等性を生かして pn, dn を取得する関数である。
 * 残り手数に上限がある探索では `LookUpWithLen()` を用いる。`LookUpWithLen()` は、保存されている詰み手数が `len` 以下、
 * または保存されている不詰手数が `len` 以上の場合だけ確定結果を利用する。`len == MateLen::MaxLen()` のときは
 * `LookUp()` と同じように確定結果を利用する。
 * 優等局面や劣等局面に対し、以下の性質が成り立つ。
 *
 * 1. 劣等局面は優等局面と比べて詰みを示しづらい（王手回避の合法手が増えるので）
 * 2. 優等局面は劣等局面と比べて不詰を示しづらい（王手の合法手が増えるので）
 * 3. （現局面から見て）劣等局面がn手以下で詰みなら、現局面もn手以下で詰み
 * 4. （現局面から見て）優等局面がn手以上で不詰なら、現局面もn手以上で不詰
 *
 * このように、`hand_` が現局面と一致しない局面の情報から詰み／不詰を導いたり、pn や dn の更新をすることができる。
 *
 * なお、1, 2 に関しては活用方法しだいで無限ループに陥る可能性があるので注意。
 */
// コピーをスナップショット複製として明示し、ムーブは同じコピー動作に任せる。
class EntrySnapshot {  // NOLINT(cppcoreguidelines-special-member-functions)
 public:
  /// エントリの保存状態を欄ごとに写した値型。停止中の保存と復元に使い、探索経路では使わない。
  struct Fields {
    Hand hand{kInvalidHand};
    std::uint32_t protection_generation{};  ///< 0 は未保護
    Key board_key{};
    std::uint16_t searched_len_bits{};  ///< `MateLen16` の内部表現
    std::uint16_t proven_move_bits{};   ///< `Move16` の内部表現
    PnDn pn{};
    PnDn dn{};
    std::int16_t min_depth{};
    std::uint8_t unused{};  ///< 6 bit
    bool possible_repetition{};
    bool pv_chain_complete{};
  };

  Fields ToFields() const noexcept {
    Fields fields;
    fields.hand = hand_;
    fields.protection_generation = protection_generation_ & kGenerationMask;
    fields.board_key = board_key_;
    fields.searched_len_bits = searched_len_.OffsetBits();
    fields.proven_move_bits = pv_move_.to_u16();
    fields.pn = pn_;
    fields.dn = dn_;
    fields.min_depth = min_depth_;
    fields.unused = data_.unused;
    fields.possible_repetition = data_.repetition_state == RepetitionState::kPossibleRepetition;
    fields.pv_chain_complete = data_.pv_chain_complete;
    return fields;
  }

  /// 欄の範囲は呼び出し側が検査する。
  static EntrySnapshot FromFields(const Fields& fields) noexcept {
    EntrySnapshot snapshot;
    snapshot.hand_ = fields.hand;
    snapshot.protection_generation_ = fields.protection_generation;
    snapshot.board_key_ = fields.board_key;
    snapshot.searched_len_ = MateLen16::FromOffsetBits(fields.searched_len_bits);
    snapshot.pv_move_ = Move16{fields.proven_move_bits};
    snapshot.pn_ = fields.pn;
    snapshot.dn_ = fields.dn;
    snapshot.min_depth_ = fields.min_depth;
    snapshot.data_.unused = fields.unused & 0x3f;
    snapshot.data_.repetition_state =
        fields.possible_repetition ? RepetitionState::kPossibleRepetition : RepetitionState::kNone;
    snapshot.data_.pv_chain_complete = fields.pv_chain_complete;
    return snapshot;
  }

  EntrySnapshot() noexcept = default;
  EntrySnapshot(const EntrySnapshot&) noexcept = default;
  EntrySnapshot& operator=(const EntrySnapshot&) noexcept = default;
  ~EntrySnapshot() noexcept = default;

  void Init(Key board_key, Hand hand, Depth depth) noexcept {
    assert(depth >= 0 && depth <= kMaxDepthFromRoot);
    hand_ = hand;
    protection_generation_ = 0;
    board_key_ = board_key;
    searched_len_ = MateLen16::Zero();
    pv_move_ = Move16{MOVE_NONE};

    pn_ = 1;
    dn_ = 1;
    data_.unused = 0;
    data_.repetition_state = RepetitionState::kNone;
    data_.pv_chain_complete = false;
    min_depth_ = static_cast<std::int16_t>(depth);
  }

  void SetNull() noexcept { hand_ = kInvalidHand; }
  /// 共有ロックなしで呼べる。
  bool IsNull() const noexcept { return hand_ == kInvalidHand; }

  /// 候補の走査を壊さず、現在の board key から外す。
  void InvalidateBoardKey() noexcept {
    board_key_ = kInvalidKey;
    protection_generation_ &= kSpillFlagMask;
    searched_len_ = MateLen16::Zero();
    pv_move_ = Move16{MOVE_NONE};
    pn_ = 1;
    dn_ = 1;
    data_.unused = 0;
    data_.repetition_state = RepetitionState::kNone;
    data_.pv_chain_complete = false;
  }

  /// `!IsNull()` を前提とする。
  bool IsFor(Key board_key) const noexcept { return board_key_ == board_key; }
  /// `hand != kInvalidHand` を前提とする。
  /// エントリの無効判定も `hand` で行うため、無効状態でも正しく動作する。
  bool IsFor(Key board_key, Hand hand) const noexcept {
    // hand を先にチェックしたほうが微妙に高速
    return hand_ == hand && board_key_ == board_key;
  }

  bool IsProven() const noexcept { return pn_ == 0; }
  bool IsDisproven() const noexcept { return dn_ == 0; }
  bool IsFinal() const noexcept { return IsProven() || IsDisproven(); }
  Hand GetHand() const noexcept { return hand_; }
  Key BoardKey() const noexcept { return board_key_; }
  bool IsBlack() const noexcept { return (board_key_ & Key{1}) == 0; }

  void SetPossibleRepetition() noexcept {
    if (!IsFinal()) {
      data_.repetition_state = RepetitionState::kPossibleRepetition;
      // 千日手探索中の pn/dn は信用できないのでいったん初期化し直す
      searched_len_ = MateLen16::Zero();
      pn_ = dn_ = 1;
    }
  }

  bool IsPossibleRepetition() const noexcept { return data_.repetition_state == RepetitionState::kPossibleRepetition; }

  ProtectionGeneration StoredProtectionGeneration() const noexcept {
    return static_cast<ProtectionGeneration>(protection_generation_);
  }

  bool IsProtected(ProtectionGeneration generation) const noexcept {
    assert(generation >= kInitialProtectionGeneration && generation <= kMaxProtectionGeneration);
    return StoredProtectionGeneration() == generation;
  }

  bool IsPvChainComplete() const noexcept { return data_.pv_chain_complete; }

  void ClearPvChainComplete() noexcept { data_.pv_chain_complete = false; }

  void ResetProtectionGeneration() noexcept { protection_generation_ &= ~kGenerationMask; }

  /// 同一世代内では単調に保護する。
  void SetProtectionGeneration(bool is_protected, ProtectionGeneration generation) noexcept {
    if (is_protected) {
      assert(generation >= kInitialProtectionGeneration && generation <= kMaxProtectionGeneration);
      protection_generation_ = (protection_generation_ & ~kGenerationMask) | generation;
    }
  }

  /// `searched_len` が `MateLen::Zero()` 以下なら更新しない。
  void UpdateUnknown(Depth depth, PnDn pn, PnDn dn, MateLen searched_len = MateLen::Zero()) noexcept {
    if (!IsFinal()) {
      const auto depth16 = static_cast<std::int16_t>(depth);
      min_depth_ = std::min(min_depth_, depth16);
      pn_ = pn;
      dn_ = dn;
      if (searched_len > MateLen::Zero()) {
        searched_len_ = MateLen16{searched_len};
      }
    }
  }

  void UpdateProven(MateLen len,
                    PieceCount unused,
                    Move pv_move = MOVE_NONE,
                    bool is_protected = false,
                    ProtectionGeneration protection_generation = kInitialProtectionGeneration) noexcept {
    if (len == MateLen::Zero()) {
      return;
    }

    // 完成済みPVは詰み探索の短いproofでは崩さない。手順構築専用の更新だけがtupleを変更できる。
    if (data_.pv_chain_complete) {
      SetProtectionGeneration(is_protected, protection_generation);
      return;
    }

    if (!IsProven() || IsBetterProofCandidate(len, unused, pv_move)) {
      AdoptProofCandidate(len, unused, pv_move);
    } else if (len == SearchedLen() && pv_move != MOVE_NONE && pv_move_ != Move16{pv_move}) {
      data_.pv_chain_complete = false;
      pv_move_ = Move16{pv_move};
    }
    SetProtectionGeneration(is_protected, protection_generation);
  }

  /// `replace_unprotected` が true なら未保護の既存結果をより長い保護結果で置換する。
  /// `pv_chain_complete` は完成 PV 鎖、`replace_complete` は選択監査で再構築した完成結果による置換を表す。
  void UpdateProtectedProven(MateLen len,
                             PieceCount unused,
                             Move pv_move = MOVE_NONE,
                             bool is_protected = false,
                             bool replace_unprotected = false,
                             ProtectionGeneration protection_generation = kInitialProtectionGeneration,
                             bool pv_chain_complete = false,
                             bool replace_complete = false) noexcept {
    assert(!pv_chain_complete || is_protected);
    const bool incoming_complete = is_protected && pv_chain_complete;

    // 完成済みPVは未完成のproofでは崩さない。
    if (IsProven() && data_.pv_chain_complete && !incoming_complete) {
      SetProtectionGeneration(is_protected, protection_generation);
      return;
    }

    const bool promote_to_complete = incoming_complete && IsProven() && !data_.pv_chain_complete;
    const bool replace_completed_entry = incoming_complete && replace_complete && IsProven();
    const bool promote_to_protected =
        replace_unprotected && is_protected && IsProven() && !IsProtected(protection_generation) && len > SearchedLen();
    // 完成済みPV同士で len と unused が同じなら、新しく構築した完成鎖の採用手へ差し替える（従来の保護規則）。
    const bool refresh_complete_move = incoming_complete && IsProven() && data_.pv_chain_complete &&
                                       len == SearchedLen() && unused == data_.unused && pv_move != MOVE_NONE;
    // 上の4つ（完成PVへの昇格・完成PVの再構築置換・完成PVの採用手更新・未保護entryの保護昇格）は候補順位とは別の
    // 明示的な例外。それ以外は候補順位で一式を比較・置換する。
    if (!IsProven() || promote_to_complete || replace_completed_entry || refresh_complete_move ||
        promote_to_protected || IsBetterProofCandidate(len, unused, pv_move)) {
      AdoptProofCandidate(len, unused, pv_move);
      data_.pv_chain_complete = incoming_complete;
    } else if (len == SearchedLen() && pv_move != MOVE_NONE && pv_move_ != Move16{pv_move}) {
      data_.pv_chain_complete = false;
      pv_move_ = Move16{pv_move};
    }
    SetProtectionGeneration(is_protected, protection_generation);
  }

  /// 優先順は `len` 昇順、`unused` 昇順、有効な `pv_move` あり、`Move16` 昇順。
  /// 同長で別の `pv_move` があれば呼び出し側が `pv_move` のみ後勝ち更新するため、
  /// `len` と `unused` は保存順に依らず収束する。
  bool IsBetterProofCandidate(MateLen len, PieceCount unused, Move pv_move) const noexcept {
    assert(IsProven());
    if (const auto order = ComparePvCandidate(PvSide::kAttacker, len, unused, SearchedLen(), data_.unused);
        order != PvOrder::kEqual) {
      return order == PvOrder::kLhsBetter;
    }
    const Move16 new_move{pv_move};
    if (new_move == Move16{MOVE_NONE}) {
      return false;
    }
    return pv_move_ == Move16{MOVE_NONE} || new_move.to_u16() < pv_move_.to_u16();
  }

  /// 真の不詰（`MateLen::MaxLen()`）だけを保存し、有限長の不詰は保存しない。
  void UpdateDisproven() noexcept {
    if (!IsProven() && !IsDisproven()) {
      searched_len_ = MateLen16{MateLen::MaxLen()};
      pv_move_ = Move16{MOVE_NONE};
      pn_ = kInfinitePnDn;
      dn_ = 0;
    }
  }

  /// `pn` と `dn` が更新されたか、持駒が一致したときに `true` を返す（外側の探索ループ脱出を早めるため）。
  /// 一致局面は優等かつ劣等だが、最頻出のため `LookUpExact()` へ分けて高速化している。
  bool LookUp(Hand hand, Depth depth, PnDn& pn, PnDn& dn, bool& has_old_child) const noexcept {
    const auto depth16 = static_cast<std::int16_t>(depth);

    // 1. 現局面とエントリが一致
    const Hand entry_hand = hand_;
    if (entry_hand == hand) {
      return LookUpExact(depth16, pn, dn, has_old_child);
    }

    // 2. 現局面が劣等局面
    const bool is_inferior = hand_is_equal_or_superior(entry_hand, hand);
    if (is_inferior) {
      // 劣等かつ優等な局面は一致局面だけ。つまり 3. の if 文は省略できる。
      return LookUpInferior(depth16, pn, dn, has_old_child);
    }

    // 3. 現局面が優等局面
    const bool is_superior = hand_is_equal_or_superior(hand, entry_hand);
    if (is_superior) {
      return LookUpSuperior(depth16, pn, dn, has_old_child);
    }

    // 優等でも劣等でもない局面。何もせずに返る
    return false;
  }

  /// 分岐追加による性能低下を避けるため `LookUp()` とコードを複製している。
  /// `len == MateLen::MaxLen()` のときは `LookUp()` と同じ。
  bool LookUpWithLen(Hand hand, Depth depth, MateLen len, PnDn& pn, PnDn& dn, bool& has_old_child) const noexcept {
    const auto depth16 = static_cast<std::int16_t>(depth);

    // 1. 現局面とエントリが一致
    const Hand entry_hand = hand_;
    if (entry_hand == hand) {
      return LookUpExactWithLen(depth16, len, pn, dn, has_old_child);
    }

    // 2. 現局面が劣等局面
    const bool is_inferior = hand_is_equal_or_superior(entry_hand, hand);
    if (is_inferior) {
      // 劣等かつ優等な局面は一致局面だけ。つまり 3. の if 文は省略できる。
      return LookUpInferiorWithLen(depth16, len, pn, dn, has_old_child);
    }

    // 3. 現局面が優等局面
    const bool is_superior = hand_is_equal_or_superior(hand, entry_hand);
    if (is_superior) {
      return LookUpSuperiorWithLen(depth16, len, pn, dn, has_old_child);
    }

    // 優等でも劣等でもない局面。何もせずに返る
    return false;
  }

  /// 優等・同一持駒の詰みで `proven_len` を縮めるか、同長で未設定の `pv_move` を補完できたら `true`。
  bool UpdateProvenLen(Hand hand, MateLen& proven_len, PieceCount& unused, Move16& pv_move) const noexcept {
    const Hand entry_hand = hand_;
    if (!hand_is_equal_or_superior(hand, entry_hand) || !IsProven()) {
      return false;
    }

    const MateLen entry_len = SearchedLen();
    const Move16 entry_move = PvMove16();
    const bool improves_len = proven_len > entry_len;
    const bool fills_move = proven_len == entry_len && pv_move == Move16{MOVE_NONE} && entry_move != Move16{MOVE_NONE};
    if (improves_len || fills_move) {
      proven_len = entry_len;
      unused = data_.unused;
      pv_move = entry_move;
      return true;
    }

    return false;
  }

  // <テスト用>
  // UpdateXxx() や LookUp() など、外部から変数が観測できないとテストの際にかなり不便なので、Getter を用意しておく。

  Depth MinDepth() const noexcept { return static_cast<Depth>(min_depth_); }
  MateLen SearchedLen() const noexcept { return MateLen{searched_len_}; }
  MateLen ProvenLen() const noexcept { return IsProven() ? SearchedLen() : MateLen::Infinite(); }
  MateLen DisprovenLen() const noexcept { return IsDisproven() ? SearchedLen() : MateLen::Minus1(); }
  PieceCount Unused() const noexcept { return data_.unused; }
  Move16 PvMove16() const noexcept { return IsProven() ? pv_move_ : Move16{MOVE_NONE}; }
  PnDn Pn() const noexcept { return pn_; }
  PnDn Dn() const noexcept { return dn_; }

  friend std::ostream& operator<<(std::ostream& os, const EntrySnapshot& entry) {
    os << "Entry{pn=" << entry.pn_ << ", dn=" << entry.dn_ << ", min_depth=" << entry.min_depth_
       << ", searched_len=" << entry.SearchedLen() << ", proven_move=" << entry.pv_move_
       << ", num_not_used=" << static_cast<int>(entry.data_.unused)
       << ", repetition_state=" << static_cast<int>(entry.data_.repetition_state)
       << ", protection_generation=" << static_cast<unsigned>(entry.StoredProtectionGeneration())
       << ", pv_chain_complete=" << entry.data_.pv_chain_complete << "}";
    return os;
  }
  // </テスト用>

 private:
  friend class Entry;

  bool LookUpExact(std::int16_t depth16, PnDn& pn, PnDn& dn, bool& has_old_child) const noexcept {
    if (IsDisproven()) {
      pn = kInfinitePnDn;
      dn = 0;
    } else if (IsProven()) {
      pn = 0;
      dn = kInfinitePnDn;
    } else {
      const auto min_depth = min_depth_;
      if (depth16 < min_depth) {
        min_depth_ = depth16;
      }
      if (pn < pn_ || dn < dn_) {
        pn = std::max(pn, pn_);
        dn = std::max(dn, dn_);
        if (min_depth < depth16) {
          has_old_child = true;
        }
      }
    }

    // 現局面のエントリを見つけたときは必ず `true`
    return true;
  }

  bool LookUpExactWithLen(std::int16_t depth16, MateLen len, PnDn& pn, PnDn& dn, bool& has_old_child) const noexcept {
    if (IsDisproven() && len <= SearchedLen()) {
      pn = kInfinitePnDn;
      dn = 0;
    } else if (IsProven() && SearchedLen() <= len) {
      pn = 0;
      dn = kInfinitePnDn;
    } else if (!IsFinal()) {
      const auto min_depth = min_depth_;
      if (depth16 < min_depth) {
        min_depth_ = depth16;
      }
      if (pn < pn_ || dn < dn_) {
        pn = std::max(pn, pn_);
        dn = std::max(dn, dn_);
        if (min_depth < depth16) {
          has_old_child = true;
        }
      }
    }

    // 現局面のエントリを見つけたときは必ず `true`
    return true;
  }

  bool LookUpSuperior(std::int16_t depth16, PnDn& pn, PnDn& dn, bool& has_old_child) const noexcept {
    if (IsProven()) {
      pn = 0;
      dn = kInfinitePnDn;
      return true;
    }

    const auto min_depth = min_depth_;
    if (min_depth <= depth16 && dn < dn_) {
      dn = dn_;
      if (min_depth < depth16) {
        // unproven old child の情報を使ったときはフラグを立てておく
        has_old_child = true;
      }
      return true;
    }
    return false;
  }

  bool LookUpSuperiorWithLen(std::int16_t depth16,
                             MateLen len,
                             PnDn& pn,
                             PnDn& dn,
                             bool& has_old_child) const noexcept {
    if (IsProven() && SearchedLen() <= len) {
      pn = 0;
      dn = kInfinitePnDn;
      return true;
    }

    const auto min_depth = min_depth_;
    if (!IsFinal() && min_depth <= depth16 && dn < dn_) {
      dn = dn_;
      if (min_depth < depth16) {
        // unproven old child の情報を使ったときはフラグを立てておく
        has_old_child = true;
      }
      return true;
    }
    return false;
  }

  bool LookUpInferior(std::int16_t depth16, PnDn& pn, PnDn& dn, bool& has_old_child) const noexcept {
    // LookUpしたい局面は Entry に保存されている局面の劣等局面
    if (IsDisproven()) {
      pn = kInfinitePnDn;
      dn = 0;
      return true;
    }

    const auto min_depth = min_depth_;
    if (min_depth <= depth16 && pn < pn_) {
      pn = pn_;
      if (min_depth < depth16) {
        // unproven old child の情報を使ったときはフラグを立てておく
        has_old_child = true;
      }

      return true;
    }

    return false;
  }

  bool LookUpInferiorWithLen(std::int16_t depth16,
                             MateLen len,
                             PnDn& pn,
                             PnDn& dn,
                             bool& has_old_child) const noexcept {
    // LookUpしたい局面は Entry に保存されている局面の劣等局面
    if (IsDisproven() && len <= SearchedLen()) {
      pn = kInfinitePnDn;
      dn = 0;
      return true;
    }

    const auto min_depth = min_depth_;
    if (!IsFinal() && min_depth <= depth16 && pn < pn_) {
      pn = pn_;
      if (min_depth < depth16) {
        // unproven old child の情報を使ったときはフラグを立てておく
        has_old_child = true;
      }

      return true;
    }

    return false;
  }

  enum class RepetitionState : std::uint8_t {
    kNone,
    kPossibleRepetition,
  };

  /// 候補の `len`・`unused`・`pv_move` を一式で採用する。`pv_chain_complete` は呼び出し側が決める。
  void AdoptProofCandidate(MateLen len, PieceCount unused, Move pv_move) noexcept {
    data_.pv_chain_complete = false;
    searched_len_ = MateLen16{len};
    pv_move_ = Move16{pv_move};
    data_.unused = static_cast<PieceCount8>(unused);
    pn_ = 0;
    dn_ = kInfinitePnDn;
  }

  Hand hand_{kInvalidHand};
  std::uint32_t protection_generation_{};
  Key board_key_{};

  MateLen16 searched_len_{};
  Move16 pv_move_{};

  PnDn pn_{};
  PnDn dn_{};

  /// `LookUp()` 中に書き換える可能性がある。
  mutable std::int16_t min_depth_{};
  struct {
    PieceCount8 unused : 6;
    RepetitionState repetition_state : 1;
    bool pv_chain_complete : 1;
  } data_{};

  std::uint64_t read_control_{};
};

/// 局面の探索結果を保持する、32 bytes の置換表エントリ。
/// reader は `LoadSnapshot()` で一貫した値を取得する。通常の読み出しでは control word も含めて RMW を行わない。
/// writer は `lock()` から `unlock()` までの間だけ値を書き換える。
// コピー時は同期済みスナップショットを保存し、ムーブも同じコピー動作に任せる。
class alignas(32) Entry {  // NOLINT(cppcoreguidelines-special-member-functions)
 public:
  /// Writer の候補判定に使う安定した header snapshot。
  struct HeaderSnapshot {
    Hand hand;
    Key board_key;

    bool IsNull() const noexcept { return hand == kInvalidHand; }
    bool IsFor(Key key) const noexcept { return board_key == key; }
    bool IsFor(Key key, Hand entry_hand) const noexcept { return hand == entry_hand && board_key == key; }
  };

  enum class ProbeResult : std::uint8_t {
    kNull,
    kKeyMismatch,
    kHit,
  };

  Entry() noexcept = default;

  Entry(const Entry& entry) noexcept { StoreUnchecked(entry.LoadSnapshot()); }

  Entry& operator=(const Entry& entry) noexcept {
    StoreUnchecked(entry.LoadUnchecked());
    return *this;
  }

  ~Entry() noexcept = default;

  void lock() const noexcept {
    auto control = word0_.load(std::memory_order_relaxed);
    bool waited = false;
    for (;;) {
      if (IsWriteLocked(control)) {
        // 競合の診断は 1 回の lock につき待機開始 1 回だけ数える。詰み探索では tl_write_conflict_counter が nullptr。
        if (!waited && tl_write_conflict_counter) {
          ++*tl_write_conflict_counter;
        }
        waited = true;
        control = word0_.load(std::memory_order_relaxed);
        continue;
      }

      const auto desired = WithNextVersion(control);
      if (word0_.compare_exchange_weak(control, desired, std::memory_order_acquire, std::memory_order_relaxed)) {
        // CAS の acquire は直前 writer の release publish と同期するだけで、CAS の store は順序付けない。
        // この fence が無いと、後続の relaxed store が odd version より先に reader へ見え、別局面の値が混ざりうる。
        std::atomic_thread_fence(std::memory_order_release);
        RecordUndo(control);
        return;
      }
      if (tl_write_conflict_counter) {
        ++*tl_write_conflict_counter;
      }
    }
  }

  void unlock() const noexcept {
    const auto control = word0_.load(std::memory_order_relaxed);
    assert(IsWriteLocked(control));
    word0_.store(WithNextVersion(control), std::memory_order_release);
  }

  EntrySnapshot LoadSnapshot() const noexcept {
    return LoadSnapshotWithHook([] {});
  }

  /// `after_key` は盤面キーを読んだ直後に呼ばれる。テストが読み取り中の更新を再現するための継ぎ目。
  template <typename AfterKey>
  EntrySnapshot LoadSnapshotWithHook(AfterKey&& after_key) const noexcept {
    for (;;) {
      const auto control = word0_.load(std::memory_order_acquire);
      if (DecodeHand(control) == kInvalidHand) {
        // Null は TT miss として扱えるため、control word の安定性は検証しない。
        return {};
      }
      if (IsWriteLocked(control)) {
        continue;
      }

      // 最初の control acquire が直前 writer の release publish と同期するため、payload は relaxed でよい。
      const auto word1 = word1_.load(std::memory_order_relaxed);
      after_key();
      const auto word2 = word2_.load(std::memory_order_relaxed);
      const auto word3 = word3_.load(std::memory_order_relaxed);
      // 最終 control load が payload load より前へ移動しないようにする。
      std::atomic_thread_fence(std::memory_order_acquire);
      if (word0_.load(std::memory_order_relaxed) != control || !IsKeyStable(word1)) {
        continue;
      }

      EntrySnapshot snapshot;
      DecodeControl(control, snapshot);
      snapshot.board_key_ = word1;
      DecodeWord2(word2, snapshot);
      DecodeWord3(word3, snapshot);
      snapshot.read_control_ = control;
      return snapshot;
    }
  }

  /// `word0 -> word1 -> word0` の順で writer の候補判定に必要な header を取得する。
  HeaderSnapshot LoadHeader() const noexcept {
    return LoadHeaderWithHook([] {});
  }

  /// `after_control` は control を読んだ直後に呼ばれる。テストが読み取り中の更新を再現するための継ぎ目。
  template <typename AfterControl>
  HeaderSnapshot LoadHeaderWithHook(AfterControl&& after_control) const noexcept {
    for (;;) {
      const auto control = word0_.load(std::memory_order_acquire);
      if (IsWriteLocked(control)) {
        continue;
      }

      after_control();
      const auto board_key = word1_.load(std::memory_order_relaxed);
      std::atomic_thread_fence(std::memory_order_acquire);
      if (word0_.load(std::memory_order_relaxed) != control) {
        continue;
      }

      return {DecodeHand(control), board_key};
    }
  }

  /// `board_key` が一致する場合だけ完全な snapshot を取得する（`kNull`/`kKeyMismatch` では `snapshot` を変更しない）。
  ProbeResult ProbeSnapshot(Key board_key, EntrySnapshot& snapshot) const noexcept {
    return ProbeSnapshotWithHook(board_key, snapshot, [] {});
  }

  /// `after_key` は盤面キーを読んだ直後に呼ばれる。テストが読み取り中の更新を再現するための継ぎ目。
  template <typename AfterKey>
  ProbeResult ProbeSnapshotWithHook(Key board_key, EntrySnapshot& snapshot, AfterKey&& after_key) const noexcept {
    for (;;) {
      const auto control = word0_.load(std::memory_order_acquire);
      if (DecodeHand(control) == kInvalidHand) {
        // Null は TT miss として扱えるため、control word の安定性は検証しない。
        return ProbeResult::kNull;
      }
      if (IsWriteLocked(control)) {
        continue;
      }

      // 最初の control acquire が直前 writer の release publish と同期するため、payload は relaxed でよい。
      const auto stored_board_key = word1_.load(std::memory_order_relaxed);
      after_key();
      if (stored_board_key != board_key) {
        // 最終 control load が payload load より前へ移動しないようにする。
        std::atomic_thread_fence(std::memory_order_acquire);
        if (word0_.load(std::memory_order_relaxed) != control) {
          continue;
        }
        return ProbeResult::kKeyMismatch;
      }

      const auto word2 = word2_.load(std::memory_order_relaxed);
      const auto word3 = word3_.load(std::memory_order_relaxed);
      // 最終 control load が payload load より前へ移動しないようにする。
      std::atomic_thread_fence(std::memory_order_acquire);
      if (word0_.load(std::memory_order_relaxed) != control || !IsKeyStable(stored_board_key)) {
        continue;
      }

      EntrySnapshot loaded_snapshot;
      DecodeControl(control, loaded_snapshot);
      loaded_snapshot.board_key_ = stored_board_key;
      DecodeWord2(word2, loaded_snapshot);
      DecodeWord3(word3, loaded_snapshot);
      loaded_snapshot.read_control_ = control;
      snapshot = loaded_snapshot;
      return ProbeResult::kHit;
    }
  }

  /// `snapshot` の LookUp で小さくなった最小探索深さを、同じ世代の entry へ best effort で反映する。
  void TryUpdateMinDepth(const EntrySnapshot& snapshot) const noexcept {
    const auto original_min_depth =
        static_cast<std::int16_t>((snapshot.read_control_ & kMinDepthMask) >> kMinDepthShift);
    if (snapshot.min_depth_ >= original_min_depth) {
      return;
    }

    assert(snapshot.min_depth_ >= 0 && snapshot.min_depth_ <= kMaxDepthFromRoot);
    auto expected = snapshot.read_control_;
    const auto desired =
        (expected & ~kMinDepthMask) | (static_cast<std::uint64_t>(snapshot.min_depth_) << kMinDepthShift);
    // best effort の更新なので spurious failure を許容する。同期の役割を持たないため success/failure とも relaxed。
    if (word0_.compare_exchange_weak(expected, desired, std::memory_order_relaxed, std::memory_order_relaxed)) {
      RecordUndo(expected);
    }
  }

  /// `record` を積んだ時点の内容へ戻す。version は進め、戻す前に読んだ snapshot と区別する。
  void RestoreUndo(const EntryUndoRecord& record) noexcept {
    lock();
    const auto control = word0_.load(std::memory_order_relaxed);
    word1_.store(record.word1, std::memory_order_relaxed);
    word2_.store(record.word2, std::memory_order_relaxed);
    word3_.store(record.word3, std::memory_order_relaxed);
    word0_.store((control & kVersionMask) | (record.word0 & ~kVersionMask), std::memory_order_relaxed);
    unlock();
  }

  /// 確定した詰み・不詰は残し、それ以外を書込み前へ戻す。書込み前が空なら、後ろに残した確定 entry への
  /// 候補の走査を切らないよう、空へ戻さず tombstone にする。
  void RestoreUndoUnlessFinal(const EntryUndoRecord& record) noexcept {
    if (!IsNull() && IsFinal()) {
      return;
    }
    if (DecodeHand(record.word0) != kInvalidHand || IsNull()) {
      // あふれ先のレベルに残した確定 entry を引けるよう、区間の中で立てたあふれフラグは戻さない。
      EntryUndoRecord merged = record;
      merged.word3 |= AuxBits() & kSpillFlagMask;
      RestoreUndo(merged);
      return;
    }
    lock();
    InvalidateBoardKey();
    unlock();
  }

  void Init(Key board_key, Hand hand, Depth depth) noexcept {
    EntrySnapshot snapshot;
    snapshot.Init(board_key, hand, depth);
    snapshot.protection_generation_ = AuxBits() & kSpillFlagMask;
    StoreUnchecked(snapshot);
  }

  void SetNull() noexcept {
    const auto control = word0_.load(std::memory_order_relaxed);
    word0_.store((control & ~kLow32Mask) | static_cast<std::uint64_t>(kInvalidHand), std::memory_order_relaxed);
  }

  bool IsNull() const noexcept { return DecodeHand(word0_.load(std::memory_order_relaxed)) == kInvalidHand; }

  void InvalidateBoardKey() noexcept {
    const auto control = word0_.load(std::memory_order_relaxed);
    EntrySnapshot snapshot;
    DecodeControl(control, snapshot);
    snapshot.protection_generation_ = AuxBits() & kSpillFlagMask;
    snapshot.InvalidateBoardKey();
    StoreUnchecked(snapshot, control);
  }

  bool IsFor(Key board_key) const noexcept { return word1_.load(std::memory_order_relaxed) == board_key; }

  bool IsFor(Key board_key, Hand hand) const noexcept {
    return DecodeHand(word0_.load(std::memory_order_relaxed)) == hand &&
           word1_.load(std::memory_order_relaxed) == board_key;
  }

  bool IsProven() const noexcept { return (word2_.load(std::memory_order_relaxed) >> kPnShift) == 0; }
  bool IsDisproven() const noexcept { return (word3_.load(std::memory_order_relaxed) >> kDnShift) == 0; }
  bool IsFinal() const noexcept { return IsProven() || IsDisproven(); }
  Hand GetHand() const noexcept { return DecodeHand(word0_.load(std::memory_order_relaxed)); }
  Key BoardKey() const noexcept { return word1_.load(std::memory_order_relaxed); }
  bool IsBlack() const noexcept { return (word1_.load(std::memory_order_relaxed) & Key{1}) == 0; }

  void SetPossibleRepetition() noexcept {
    MutatePayload([](EntrySnapshot& snapshot) { snapshot.SetPossibleRepetition(); });
  }

  bool IsPossibleRepetition() const noexcept {
    return ((word0_.load(std::memory_order_relaxed) >> (kDataShift + 6)) & 1) != 0;
  }

  ProtectionGeneration StoredProtectionGeneration() const noexcept {
    return static_cast<ProtectionGeneration>(static_cast<std::uint32_t>(word3_.load(std::memory_order_relaxed)));
  }

  bool IsProtected(ProtectionGeneration generation) const noexcept {
    assert(generation >= kInitialProtectionGeneration && generation <= kMaxProtectionGeneration);
    return StoredProtectionGeneration() == generation;
  }

  std::uint32_t AuxBits() const noexcept { return static_cast<std::uint32_t>(word3_.load(std::memory_order_relaxed)); }
  /// 呼び出し側が lock 済みであること。
  void SetSpillFlags(std::uint32_t flags, bool on) noexcept {
    const auto word3 = word3_.load(std::memory_order_relaxed);
    word3_.store(on ? word3 | flags : word3 & ~std::uint64_t{flags}, std::memory_order_relaxed);
  }
  /// 探索が止まっている状態で、空きに戻してあふれフラグも消す。
  void ClearAll() noexcept {
    SetNull();
    word1_.store(0, std::memory_order_relaxed);
    word3_.store(0, std::memory_order_relaxed);
  }

  bool IsPvChainComplete() const noexcept {
    const auto data = (word0_.load(std::memory_order_relaxed) & kDataMask) >> kDataShift;
    return ((data >> 7) & 1) != 0;
  }

  void ResetProtectionGeneration() noexcept {
    MutatePayload([](EntrySnapshot& snapshot) { snapshot.ResetProtectionGeneration(); });
  }

  void ClearPvChainComplete() noexcept {
    MutatePayload([](EntrySnapshot& snapshot) { snapshot.ClearPvChainComplete(); });
  }

  void SetProtectionGeneration(bool is_protected, ProtectionGeneration generation) noexcept {
    MutatePayload([&](EntrySnapshot& snapshot) { snapshot.SetProtectionGeneration(is_protected, generation); });
  }

  void UpdateUnknown(Depth depth, PnDn pn, PnDn dn, MateLen searched_len = MateLen::Zero()) noexcept {
    const auto word2 = word2_.load(std::memory_order_relaxed);
    const auto word3 = word3_.load(std::memory_order_relaxed);
    if ((word2 >> kPnShift) == 0 || (word3 >> kDnShift) == 0) {
      return;
    }

    const auto searched_len_bits =
        searched_len > MateLen::Zero() ? MateLen16ToBits(MateLen16{searched_len}) : word2 & kLow16Mask;
    const auto new_word2 =
        searched_len_bits | (word2 & (kLow16Mask << kMoveShift)) | (static_cast<std::uint64_t>(pn) << kPnShift);

    const auto new_word3 = (word3 & kLow32Mask) | (static_cast<std::uint64_t>(dn) << kDnShift);

    word2_.store(new_word2, std::memory_order_relaxed);
    word3_.store(new_word3, std::memory_order_relaxed);

    const auto control = word0_.load(std::memory_order_relaxed);
    const auto min_depth = static_cast<std::int16_t>((control & kMinDepthMask) >> kMinDepthShift);
    const auto depth16 = static_cast<std::int16_t>(depth);
    if (depth16 < min_depth) {
      word0_.store((control & ~kMinDepthMask) | (static_cast<std::uint64_t>(depth16) << kMinDepthShift),
                   std::memory_order_relaxed);
    }
  }

  void UpdateProven(MateLen len,
                    PieceCount unused,
                    Move pv_move = MOVE_NONE,
                    bool is_protected = false,
                    ProtectionGeneration protection_generation = kInitialProtectionGeneration) noexcept {
    MutatePayload([&](EntrySnapshot& snapshot) {
      snapshot.UpdateProven(len, unused, pv_move, is_protected, protection_generation);
    });
  }

  void UpdateProtectedProven(MateLen len,
                             PieceCount unused,
                             Move pv_move = MOVE_NONE,
                             bool is_protected = false,
                             bool replace_unprotected = false,
                             ProtectionGeneration protection_generation = kInitialProtectionGeneration,
                             bool pv_chain_complete = false,
                             bool replace_complete = false) noexcept {
    MutatePayload([&](EntrySnapshot& snapshot) {
      snapshot.UpdateProtectedProven(len, unused, pv_move, is_protected, replace_unprotected, protection_generation,
                                     pv_chain_complete, replace_complete);
    });
  }

  void UpdateDisproven() noexcept {
    const auto word2 = word2_.load(std::memory_order_relaxed);
    if ((word2 >> kPnShift) == 0) {
      return;
    }

    const auto word3 = word3_.load(std::memory_order_relaxed);
    if ((word3 >> kDnShift) == 0) {
      return;
    }

    const auto new_word2 = static_cast<std::uint64_t>(MateLen16ToBits(MateLen16{MateLen::MaxLen()})) |
                           (static_cast<std::uint64_t>(Move16{MOVE_NONE}.to_u16()) << kMoveShift) |
                           (static_cast<std::uint64_t>(kInfinitePnDn) << kPnShift);

    word2_.store(new_word2, std::memory_order_relaxed);
    word3_.store(word3 & kLow32Mask, std::memory_order_relaxed);
  }

  bool LookUp(Hand hand, Depth depth, PnDn& pn, PnDn& dn, bool& has_old_child) const noexcept {
    auto snapshot = LoadSnapshot();
    const bool result = snapshot.LookUp(hand, depth, pn, dn, has_old_child);
    TryUpdateMinDepth(snapshot);
    return result;
  }

  bool LookUpWithLen(Hand hand, Depth depth, MateLen len, PnDn& pn, PnDn& dn, bool& has_old_child) const noexcept {
    auto snapshot = LoadSnapshot();
    const bool result = snapshot.LookUpWithLen(hand, depth, len, pn, dn, has_old_child);
    TryUpdateMinDepth(snapshot);
    return result;
  }

  bool UpdateProvenLen(Hand hand, MateLen& proven_len, PieceCount& unused, Move16& pv_move) const noexcept {
    return LoadSnapshot().UpdateProvenLen(hand, proven_len, unused, pv_move);
  }

  /// 呼び出し側が lock 済みであること。
  void LowerMinDepth(Depth depth) noexcept {
    const auto control = word0_.load(std::memory_order_relaxed);
    const auto min_depth = static_cast<std::int16_t>((control & kMinDepthMask) >> kMinDepthShift);
    const auto depth16 = static_cast<std::int16_t>(depth);
    if (depth16 < min_depth) {
      word0_.store((control & ~kMinDepthMask) | (static_cast<std::uint64_t>(depth16) << kMinDepthShift),
                   std::memory_order_relaxed);
    }
  }

  Depth MinDepth() const noexcept {
    return static_cast<Depth>((word0_.load(std::memory_order_relaxed) & kMinDepthMask) >> kMinDepthShift);
  }
  MateLen SearchedLen() const noexcept {
    return MateLen{MateLen16FromBits(static_cast<std::uint16_t>(word2_.load(std::memory_order_relaxed) & kLow16Mask))};
  }
  MateLen ProvenLen() const noexcept {
    const auto word2 = word2_.load(std::memory_order_relaxed);
    return (word2 >> kPnShift) == 0 ? MateLen{MateLen16FromBits(static_cast<std::uint16_t>(word2 & kLow16Mask))}
                                    : MateLen::Infinite();
  }
  MateLen DisprovenLen() const noexcept {
    if ((word3_.load(std::memory_order_relaxed) >> kDnShift) != 0) {
      return MateLen::Minus1();
    }
    return SearchedLen();
  }
  PieceCount Unused() const noexcept {
    return static_cast<PieceCount>((word0_.load(std::memory_order_relaxed) >> kDataShift) & 0x3f);
  }
  Move16 PvMove16() const noexcept {
    const auto word2 = word2_.load(std::memory_order_relaxed);
    return (word2 >> kPnShift) == 0 ? Move16{static_cast<std::uint16_t>((word2 >> kMoveShift) & kLow16Mask)}
                                    : Move16{MOVE_NONE};
  }
  PnDn Pn() const noexcept { return static_cast<PnDn>(word2_.load(std::memory_order_relaxed) >> kPnShift); }
  PnDn Dn() const noexcept { return static_cast<PnDn>(word3_.load(std::memory_order_relaxed) >> kDnShift); }

  /// 同期を取らずに内容を写す。writer と reader が止まった境界の保存用で、探索中は呼ばない。
  EntrySnapshot ExportUnchecked() const noexcept { return LoadUnchecked(); }
  /// 同期を取らずに内容を置き換え、版と lock bit を 0 に戻す。writer と reader が止まった境界の復元用。
  void ImportUnchecked(const EntrySnapshot& snapshot) noexcept { StoreUnchecked(snapshot, 0); }
  /// `ImportUnchecked()` と同じだが、この slot のあふれフラグは残す。
  void ImportKeepingSpillFlags(const EntrySnapshot& snapshot) noexcept {
    EntrySnapshot merged = snapshot;
    merged.protection_generation_ = (snapshot.protection_generation_ & kGenerationMask) | (AuxBits() & kSpillFlagMask);
    StoreUnchecked(merged, 0);
  }

  friend std::ostream& operator<<(std::ostream& os, const Entry& entry) { return os << entry.LoadUnchecked(); }

 private:
  static constexpr std::uint64_t kLow32Mask = std::numeric_limits<std::uint32_t>::max();
  static constexpr std::uint32_t kDnShift = 32;
  static constexpr std::uint64_t kLow16Mask = std::numeric_limits<std::uint16_t>::max();
  static constexpr std::uint32_t kMoveShift = 16;
  static constexpr std::uint32_t kPnShift = 32;
  static constexpr std::uint32_t kMinDepthShift = 32;
  static constexpr std::uint64_t kMinDepthValueMask = (std::uint64_t{1} << 12) - 1;
  static constexpr std::uint64_t kMinDepthMask = kMinDepthValueMask << kMinDepthShift;
  static constexpr std::uint32_t kDataShift = 44;
  static constexpr std::uint64_t kDataMask = std::uint64_t{0xff} << kDataShift;
  static constexpr std::uint32_t kVersionShift = 52;
  static constexpr std::uint64_t kVersionValueMask = (std::uint64_t{1} << 12) - 1;
  static constexpr std::uint64_t kVersionMask = kVersionValueMask << kVersionShift;
  static constexpr std::uint64_t kVersionStep = std::uint64_t{1} << kVersionShift;
  static constexpr std::uint64_t kWriteLockMask = kVersionStep;

  /// version が一周した更新でも、先に読んだ盤面キーと payload の組が別局面で混ざらないようにする。
  /// 同じキーなら control 一致により hand も同じで、残るのは同一局面の新旧の pn/dn だけ。
  bool IsKeyStable(std::uint64_t word1) const noexcept { return word1_.load(std::memory_order_relaxed) == word1; }

  static bool IsWriteLocked(std::uint64_t control) noexcept { return (control & kWriteLockMask) != 0; }

  /// `tl_entry_undo_log` の範囲内なら、書込み前の内容を積む。`control` は書込み前の control word。
  void RecordUndo(std::uint64_t control) const {
    EntryUndoLog* const log = tl_entry_undo_log;
    if (log == nullptr || std::less<>{}(this, log->begin) || !std::less<>{}(this, log->end)) [[likely]] {
      return;
    }
    const auto index = static_cast<std::uint32_t>(this - log->begin);
    const std::uint32_t prev_stamp = log->stamps.Exchange(index, log->scope);
    if (prev_stamp == log->scope) {
      return;
    }
    if (DecodeHand(control) == kInvalidHand) {
      // 空きの slot は hand 以外を読まないので、古い word は戻さない。記録は見出しだけになる。
      log->records.Push(EntryUndoRecords::BlankRecord(index, prev_stamp));
      return;
    }
    // version は戻すときに使わないので落とす。
    log->records.Push({index, prev_stamp, control & ~kVersionMask, word1_.load(std::memory_order_relaxed),
                       word2_.load(std::memory_order_relaxed), word3_.load(std::memory_order_relaxed)});
  }

  static std::uint64_t WithNextVersion(std::uint64_t control) noexcept {
    const auto next_version = (control + kVersionStep) & kVersionMask;
    return (control & ~kVersionMask) | next_version;
  }

  static std::uint16_t MateLen16ToBits(MateLen16 len) noexcept {
    // memcpy が全バイトを上書きするため、事前初期化しない。
    std::uint16_t bits;  // NOLINT(cppcoreguidelines-init-variables)
    std::memcpy(&bits, &len, sizeof(bits));
    return bits;
  }

  static MateLen16 MateLen16FromBits(std::uint16_t bits) noexcept {
    MateLen16 len;
    std::memcpy(static_cast<void*>(&len), &bits, sizeof(len));
    return len;
  }

  static std::uint64_t EncodeWord2(const EntrySnapshot& snapshot) noexcept {
    return static_cast<std::uint64_t>(MateLen16ToBits(snapshot.searched_len_)) |
           (static_cast<std::uint64_t>(snapshot.pv_move_.to_u16()) << kMoveShift) |
           (static_cast<std::uint64_t>(snapshot.pn_) << kPnShift);
  }

  static std::uint64_t EncodeControlPayload(const EntrySnapshot& snapshot) noexcept {
    assert(snapshot.min_depth_ >= 0 && snapshot.min_depth_ <= kMaxDepthFromRoot);
    const auto data = static_cast<std::uint64_t>(snapshot.data_.unused) |
                      (static_cast<std::uint64_t>(snapshot.data_.repetition_state) << 6) |
                      (static_cast<std::uint64_t>(snapshot.data_.pv_chain_complete) << 7);
    return static_cast<std::uint64_t>(snapshot.hand_) |
           (static_cast<std::uint64_t>(snapshot.min_depth_) << kMinDepthShift) | (data << kDataShift);
  }

  static std::uint64_t EncodeWord3(const EntrySnapshot& snapshot) noexcept {
    return static_cast<std::uint64_t>(snapshot.protection_generation_) |
           (static_cast<std::uint64_t>(snapshot.dn_) << kDnShift);
  }

  static Hand DecodeHand(std::uint64_t word0) noexcept { return static_cast<Hand>(word0 & kLow32Mask); }

  static void DecodeWord2(std::uint64_t word2, EntrySnapshot& snapshot) noexcept {
    snapshot.searched_len_ = MateLen16FromBits(static_cast<std::uint16_t>(word2 & kLow16Mask));
    snapshot.pv_move_ = Move16{static_cast<std::uint16_t>((word2 >> kMoveShift) & kLow16Mask)};
    snapshot.pn_ = static_cast<PnDn>(word2 >> kPnShift);
  }

  static void DecodeControl(std::uint64_t control, EntrySnapshot& snapshot) noexcept {
    snapshot.hand_ = DecodeHand(control);
    snapshot.min_depth_ = static_cast<std::int16_t>((control & kMinDepthMask) >> kMinDepthShift);
    const auto data = (control & kDataMask) >> kDataShift;
    snapshot.data_.unused = static_cast<PieceCount8>(data & 0x3f);
    snapshot.data_.repetition_state = static_cast<EntrySnapshot::RepetitionState>((data >> 6) & 1);
    snapshot.data_.pv_chain_complete = ((data >> 7) & 1) != 0;
  }

  static void DecodeWord3(std::uint64_t word3, EntrySnapshot& snapshot) noexcept {
    snapshot.protection_generation_ = static_cast<std::uint32_t>(word3 & kLow32Mask);
    snapshot.dn_ = static_cast<PnDn>(word3 >> kDnShift);
  }

  EntrySnapshot LoadUnchecked() const noexcept {
    const auto word0 = word0_.load(std::memory_order_relaxed);
    const auto word1 = word1_.load(std::memory_order_relaxed);
    const auto word2 = word2_.load(std::memory_order_relaxed);
    const auto word3 = word3_.load(std::memory_order_relaxed);
    EntrySnapshot snapshot;
    DecodeControl(word0, snapshot);
    snapshot.board_key_ = word1;
    DecodeWord2(word2, snapshot);
    DecodeWord3(word3, snapshot);
    return snapshot;
  }

  void StoreUnchecked(const EntrySnapshot& snapshot) noexcept {
    StoreUnchecked(snapshot, word0_.load(std::memory_order_relaxed));
  }

  void StoreUnchecked(const EntrySnapshot& snapshot, std::uint64_t control) noexcept {
    word1_.store(snapshot.board_key_, std::memory_order_relaxed);
    StorePayloadUnchecked(snapshot, control);
  }

  void StorePayloadUnchecked(const EntrySnapshot& snapshot, std::uint64_t control) noexcept {
    word2_.store(EncodeWord2(snapshot), std::memory_order_relaxed);
    word3_.store(EncodeWord3(snapshot), std::memory_order_relaxed);
    word0_.store((control & kVersionMask) | EncodeControlPayload(snapshot), std::memory_order_relaxed);
  }

  template <typename Fn>
  void MutatePayload(Fn fn) noexcept {
    // board_key を変更しない更新専用。word1 の load/store を避ける。
    const auto control = word0_.load(std::memory_order_relaxed);
    const auto word2 = word2_.load(std::memory_order_relaxed);
    const auto word3 = word3_.load(std::memory_order_relaxed);
    EntrySnapshot snapshot;
    DecodeControl(control, snapshot);
    DecodeWord2(word2, snapshot);
    DecodeWord3(word3, snapshot);
    fn(snapshot);
    StorePayloadUnchecked(snapshot, control);
  }

  // 4 word の連続配置は維持し、将来の architecture 固有ロードも LoadSnapshot() 内だけで差し替える。
  mutable std::atomic<std::uint64_t> word0_{
      static_cast<std::uint64_t>(kInvalidHand)};  ///< hand + min_depth + data + version
  std::atomic<std::uint64_t> word1_{};            ///< board_key
  std::atomic<std::uint64_t> word2_{};            ///< searched_len + pv_move + pn
  std::atomic<std::uint64_t> word3_{};            ///< protection_generation + dn
};

static_assert(sizeof(Hand) == 4);
static_assert(sizeof(Key) == 8);
static_assert(sizeof(MateLen16) == 2);
static_assert(sizeof(Move16) == 2);
static_assert(sizeof(PnDn) == 4);
static_assert(std::is_trivially_copyable_v<MateLen16>);
static_assert(std::is_trivially_copyable_v<EntrySnapshot>);
static_assert(sizeof(EntrySnapshot) == 40);
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
static_assert(sizeof(Entry) == 32, "The size of `Entry` must be 32 bytes.");
static_assert(alignof(Entry) == 32, "`Entry` must be aligned to 32 bytes.");
static_assert(std::is_default_constructible<Entry>(), "`Entry` must be default constructible");
}  // namespace komori::tt
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers)

#endif  // KOMORI_TT_ENTRY_HPP_

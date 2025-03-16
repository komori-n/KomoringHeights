/**
 * @file ttentry.hpp
 */
#ifndef KOMORI_TTENTRY_HPP_
#define KOMORI_TTENTRY_HPP_

#include <atomic>
#include <cstdint>

#include "mate_len.hpp"
#include "shared_exclusive_lock.hpp"
#include "typedefs.hpp"

namespace komori::tt {
namespace detail {
/// 詰み／不詰の探索量のボーナス。これを大きくすることで詰み／不詰エントリが消されづらくなる。
constexpr inline SearchAmount kFinalAmountBonus{100};
}  // namespace detail

/**
 * @brief 局面の探索結果を保続するための基本クラス。
 *
 * 実行速度を高めるために可読性や保守性を犠牲にして1クラスに機能を詰め込んでいる。置換表の Look Up は詰将棋探索において
 * 最もよく使う機能であるため、泥臭く高速化することで全体の性能向上につながる。
 *
 * ## 実装詳細
 *
 * 他のクラスよりも可読性を犠牲にしているため、普段よりも仕様を詳細に記す。
 *
 * `Entry` は以下のように 32 bytes で構成されている。
 *
 * ```
 *                       1      2      3      4      5      6      7      8
 *                    +------+------+------+------+------+------+------+------+
 *                  0 |           hand_           |          amount_          |
 *                    +------+------+------+------+------+------+------+------+
 *                  8 |                      board_key_                       |
 *                    +------+------+------+------+------+------+------+------+
 *                 16 |        proven_len_        |       disproven_len_      |
 *                    +------+------+------+------+------+------+------+------+
 *                 24 |     pn_     |     dn_     | lock | rep  | min_depth_  |
 *                    +------+------+------+------+------+------+------+------+
 * ```
 *
 * ### 排他処理
 *
 * TTEntry では、共有排他ミューテックス（Shared-Exclusive mutex）を使用して排他処理を実現している。そのため、
 * TTEntry を読む場合は lock_shared()/unlock_shared() を、TTEntry へ書く場合は lock()/unlock() をそれぞれ用いること。
 * なお、ロックには `std::lock_guard` や `std::shared_lock` を用いることを推奨する。
 *
 * 以下の関数は共有ロックを取得しなくても呼ぶことができる。
 *
 * - IsNull()
 *
 * ### 無効エントリ・有効エントリの判定
 *
 * 配列により一気にメモリ確保したいので、デフォルトコンストラクト可能になっている。デフォルトコンストラクト時は
 * エントリに無効値を格納する。ここで、エントリが無効とは、`hand_` が `kNullHand` であることを指す。
 * `board_key_ == kNullKey` を用いると、1/2^64 の確率で誤検知してしまう欠点があるため、`hand_` に無効値を格納する方が
 * 優れている。
 *
 * エントリが無効のとき、以下の関数のみコールすることができる。
 *
 * - Init()
 * - SetNull()
 * - IsNull()
 * - IsFor(key, hand)
 * - LookUp()
 *
 * ### 千日手の保存方法
 *
 * エントリには、以前に探索したときに千日手を見つけたかどうかを保存する。明示的に `SetPossibleRepetition()` を
 * コールすることで、このフラグを立てることができる。また、`IsPossibleRepetition()` により千日手フラグを取得できる。
 *
 * ### 詰み／不詰の保存方法
 *
 * 各エントリはその局面の詰み手数の上界 `proven_len_` および不詰手数の上界 `disproven_len_` を保持する。つまり、
 * 現局面は `disprove_len_ + 1` 手以上 `proven_len_` 手以下のいずれかの手数で詰むことを表している。
 * `proven_len_ < kDepthMax` のときはその局面は詰み、`disproven_len_ == kDepthMax` のときは不詰である。
 *
 * `proven_len_` は単調減少、`disproven_len_` は単調増加するように更新する。無限に探索を続けた場合、
 * `disproven_len_` と `proven_len_` の差が縮まっていき、真の詰み手数に収束する。
 *
 * ### Look Up
 *
 * 探索結果の取得には関数 `LookUp()` を用いる。`LookUp()` は優等性や劣等性を生かして pn, dn を取得する関数である。
 * 優等局面や劣等局面に対し、以下の性質が成り立つ。
 *
 * 1. 劣等局面は優等局面と比べて詰みを示しづらい（王手回避の合法手が増えるので）
 * 2. 優等局面は劣等局面と比べて不詰を示しづらい（王手の合法手が増えるので）
 * 3. （現局面から見て）劣等局面がn手以下で詰みなら、現局面もn手以下で詰み
 * 4. （現局面から見て）優等局面がn手以上で不詰なら、現局面もn手以上で不詰
 *
 * このように、`hand_` が現局面と一致しない局面の情報から詰み／不詰を導いたり、証明数や反証数の更新をすることができる。
 *
 * なお、1, 2 に関しては活用方法しだいで無限ループに陥る可能性があるので注意。
 */
class alignas(32) Entry {
 public:
  /// Default constructor(default)
  Entry() noexcept = default;
  /**
   * @brief Copy constructor
   *
   * Atomic 変数と mutex はコピー不可なので、明示的にコピーコンストラクタを定義する。
   */
  Entry(const Entry& entry) noexcept
      : hand_{entry.hand_.load(std::memory_order_relaxed)},
        amount_{entry.amount_},
        board_key_{entry.board_key_},
        proven_len_{entry.proven_len_},
        disproven_len_{entry.disproven_len_},
        pn_{entry.pn_},
        dn_{entry.dn_},
        repetition_state_{entry.repetition_state_},
        min_depth_{entry.min_depth_.load(std::memory_order_relaxed)} {}
  /**
   * @brief Copy assign operator
   *
   * コンパクションで使用する。Atomic 変数と mutex はコピー不可なので、明示的にコピーコンストラクタを定義する。
   */
  Entry& operator=(const Entry& entry) noexcept {
    hand_.store(entry.hand_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    amount_ = entry.amount_;
    board_key_ = entry.board_key_;
    proven_len_ = entry.proven_len_;
    disproven_len_ = entry.disproven_len_;
    pn_ = entry.pn_;
    dn_ = entry.dn_;
    repetition_state_ = entry.repetition_state_;
    min_depth_.store(entry.min_depth_.load(std::memory_order_relaxed), std::memory_order_relaxed);

    return *this;
  }
  /// Destructor(default)
  ~Entry() noexcept = default;

  /**
   * @brief エントリの初期化を行う
   * @param board_key 盤面ハッシュ値
   * @param hand      持ち駒
   */
  void Init(Key board_key, Hand hand) noexcept {
    hand_.store(hand, std::memory_order_relaxed);
    amount_ = 1;
    board_key_ = board_key;
    proven_len_ = kDepthMaxPlus1MateLen;
    disproven_len_ = kMinus1MateLen;

    pn_ = 1;
    dn_ = 1;
    repetition_state_ = RepetitionState::kNone;
    min_depth_.store(static_cast<std::int16_t>(kDepthMax), std::memory_order_relaxed);
  }

  /// エントリの排他ロックを取る
  void lock() const { lock_.lock(); }
  /// エントリの共有ロックを取る
  void lock_shared() const { lock_.lock_shared(); }
  /**
   * @brief エントリの排他ロックを解除する
   * @pre `lock()` によりロックされている
   */
  void unlock() const { lock_.unlock(); }
  /**
   * @brief エントリの共有ロックを解除する
   * @pre `lock_shared()` によりロックされている
   */
  void unlock_shared() const { lock_.unlock_shared(); }
  /// エントリに無効値を設定する
  void SetNull() noexcept { hand_.store(kNullHand, std::memory_order_relaxed); }
  /// エントリが未使用状態かを判定する。この関数に限っては共有ロックを取得せずに使用することができる。
  bool IsNull() const noexcept { return hand_.load(std::memory_order_relaxed) == kNullHand; }

  /**
   * @brief 保存されている情報が `board_key` のものかどうか判定する
   * @param board_key 盤面ハッシュ値
   * @return エントリが `board_key` のものなら `true`
   * @pre `!IsNull()`
   */
  bool IsFor(Key board_key) const noexcept { return board_key_ == board_key; }
  /**
   * @brief 保存されている情報が (`board_key`, `hand`) のものかどうか判定する
   * @param board_key 盤面ハッシュ値
   * @param hand      持ち駒
   * @return エントリが (`board_key`, `hand`) のものなら `true`
   *
   * `IsFor(board_key)` の条件に加え、`hand` が一致するかどうかの判定を行う。
   *
   * @note エントリが無効かどうかは `hand` に格納されているので、無効状態でも正しく動作する
   */
  bool IsFor(Key board_key, Hand hand) const noexcept {
    // hand を先にチェックしたほうが微妙に高速
    return hand_.load(std::memory_order_relaxed) == hand && board_key_ == board_key;
  }

  /// 探索量
  SearchAmount Amount() const noexcept { return amount_; }
  /// 現局面の持ち駒
  Hand GetHand() const noexcept { return hand_.load(std::memory_order_relaxed); }
  /// 盤面ハッシュ値（コンパクション用）
  Key BoardKey() const noexcept { return board_key_; }
  /// 保存されている局面が先手の局面かどうか判定する
  bool IsBlack() const noexcept { return (board_key_ & Key{1}) == 0; }

  /// 探索量を小さくする。ただし 0 以下にはならない。
  void CutAmount() noexcept { amount_ = std::max<SearchAmount>(amount_ / 2, 1); }

  /**
   * @brief 千日手の可能性ありフラグを設定する
   */
  void SetPossibleRepetition() noexcept {
    repetition_state_ = RepetitionState::kPossibleRepetition;
    // 千日手探索中の pn/dn は信用できないのでいったん初期化し直す
    pn_ = dn_ = 1;
  }

  /**
   * @brief 千日手可能性フラグが立っているかどうか判定する
   */
  bool IsPossibleRepetition() const noexcept { return repetition_state_ == RepetitionState::kPossibleRepetition; }

  /**
   * @brief 探索結果を書き込む（未解決局面）
   * @param depth  探索深さ
   * @param pn     pn
   * @param dn     dn
   * @param amount 探索量
   * @pre `IsFor(board_key, hand)` （`board_key`, `hand` は現局面の盤面ハッシュ、持ち駒）
   */
  void UpdateUnknown(Depth depth, PnDn pn, PnDn dn, SearchAmount amount) noexcept {
    const auto depth16 = static_cast<std::int16_t>(depth);
    min_depth_.store(std::min(min_depth_.load(std::memory_order_relaxed), depth16), std::memory_order_relaxed);
    pn_ = pn;
    dn_ = dn;
    amount_ = std::max(amount_, amount);
  }

  /**
   * @brief 探索結果を書き込む（詰み局面）
   * @param len       詰み手数
   * @param amount    探索量
   * @pre `IsFor(board_key, hand)` （`board_key`, `hand` は現局面の盤面ハッシュ、持ち駒）
   * @pre `len` > `disproven_len_`
   */
  void UpdateProven(MateLen len, SearchAmount amount) noexcept {
    KOMORI_PRECONDITION(disproven_len_ < len);
    proven_len_ = std::min(proven_len_, len);
    amount_ = std::max(amount_, SaturatedAdd(amount, len.Len() * detail::kFinalAmountBonus));
  }

  /**
   * @brief 探索結果を書き込む（不詰局面）
   * @param len       不詰手数
   * @param amount    探索量
   * @pre `IsFor(board_key, hand)` （`board_key`, `hand` は現局面の盤面ハッシュ、持ち駒）
   * @pre `len` < `proven_len_`
   */
  void UpdateDisproven(MateLen len, SearchAmount amount) noexcept {
    KOMORI_PRECONDITION(len < proven_len_);
    disproven_len_ = std::max(disproven_len_, len);
    amount_ = std::max(amount_, SaturatedAdd(amount, len.Len() * detail::kFinalAmountBonus));
  }

  /**
   * @brief pn, dn などの探索情報を取得する
   * @param hand   持ち駒
   * @param depth  探索深さ
   * @param len    見つけたい詰み手数
   * @param pn     pn
   * @param dn     dn
   * @param use_old_child unproven old childフラグ
   * @return 引数の値が更新されているか `IsFor(board_key_, hand_)` なエントリが存在すれば `true`
   * @pre `IsFor(board_key)` （`board_key` は現局面の盤面ハッシュ）
   *
   * 置換表の肝の部分。本将棋エンジンとは異なり、優等局面、劣等局面の結果をチラ見しながら pn 値と dn 値を取得する。
   * 外側のループ脱出の判断をできるだけ高速にしたいので、引数の値が更新されたときと現局面に一致するエントリを見つけた
   * ときは `true` を返す。
   *
   * ## 実装詳細
   *
   * 探索中にとても頻繁に呼ばれる関数なので限界まで高速化したい。そのため、シンプルな処理ながら関数の実装は
   * 長めになっている。実装の本体は次の3つの関数に分割されている。
   *
   * - LookUpExact():  現局面とエントリが一致
   * - LookUpInferior(): 現局面が劣等局面
   * - LookUpSuperior(): 現局面が優等局面
   *
   * 細かいことを言うと、
   *     現局面とエントリが一致 <=> 現局面が優等局面 ∧ 現局面が劣等局面
   * が成り立つので LookUpExact() は必要ではないが、実際には優等局面・劣等局面よりも一致局面のほうが
   * 頻繁に現れるため、別処理にしたほうが高速化できる。
   */
  bool LookUp(Hand hand, Depth depth, MateLen len, PnDn& pn, PnDn& dn, bool& use_old_child) const noexcept {
    const auto depth16 = static_cast<std::int16_t>(depth);

    // 1. 現局面とエントリが一致
    const Hand entry_hand = hand_.load(std::memory_order_relaxed);
    if (entry_hand == hand) {
      return LookUpExact(depth16, len, pn, dn, use_old_child);
    }

    // 2. 現局面が劣等局面
    const bool is_inferior = hand_is_equal_or_superior(entry_hand, hand);
    if (is_inferior) {
      // 劣等かつ優等な局面は一致局面だけ。つまり 3. の if 文は省略できる。
      return LookUpInferior(depth16, len, pn, dn, use_old_child);
    }

    // 3. 現局面が優等局面
    const bool is_superior = hand_is_equal_or_superior(hand, entry_hand);
    if (is_superior) {
      return LookUpSuperior(depth16, len, pn, dn, use_old_child);
    }

    // 優等でも劣等でもない局面。何もせずに返る
    return false;
  }

  /**
   * @brief 詰み／不詰手数専用の LookUp()
   * @param hand          現局面の持ち駒
   * @param disproven_len 現在の不詰手数
   * @param proven_len    現在の詰み手数
   * @pre disproven_len < proven_len
   * @pre IsFor(board_key_)
   *
   * 詰み／不詰手数に特化した LookUp。探索結果結果の読み出しに用いる。
   *
   * 以下の 2 つの変数 `disproven_len`、`proven_len` を受け取り、これらを更新して返す。
   *
   * - 高々 `proven_len` 手で詰み
   * - 少なくとも `disproven_len` 手で詰まない
   */
  void UpdateFinalRange(Hand hand, MateLen& disproven_len, MateLen& proven_len) const noexcept {
    const Hand entry_hand = hand_.load(std::memory_order_relaxed);
    const bool is_inferior = hand_is_equal_or_superior(entry_hand, hand);
    const bool is_superior = hand_is_equal_or_superior(hand, entry_hand);

    if (is_inferior) {
      disproven_len = std::max(disproven_len, disproven_len_);
    }

    if (is_superior) {
      proven_len = std::min(proven_len, proven_len_);
    }
  }

  // <テスト用>
  // UpdateXxx() や LookUp() など、外部から変数が観測できないとテストの際にかなり不便なので、Getter を用意しておく。

  /// 最小距離
  Depth MinDepth() const noexcept { return static_cast<Depth>(min_depth_.load(std::memory_order_relaxed)); }
  /// 詰み手数
  MateLen ProvenLen() const noexcept { return proven_len_; }
  /// 不詰手数
  MateLen DisprovenLen() const noexcept { return disproven_len_; }
  /// pn
  PnDn Pn() const noexcept { return pn_; }
  /// dn
  PnDn Dn() const noexcept { return dn_; }
  // </テスト用>

 private:
  /**
   * @brief 現局面とエントリが一致しているときの LookUp
   * @param depth16  探索深さ
   * @param len      見つけたい詰み手数
   * @param pn       pn
   * @param dn       dn
   * @param use_old_child unproven old childフラグ
   * @return 必ず `true`
   */
  bool LookUpExact(std::int16_t depth16, MateLen len, PnDn& pn, PnDn& dn, bool& use_old_child) const noexcept {
    if (len >= proven_len_) {
      pn = 0;
      dn = kInfinitePnDn;
    } else if (len <= disproven_len_) {
      pn = kInfinitePnDn;
      dn = 0;
    } else {
      const auto min_depth = min_depth_.load(std::memory_order_relaxed);
      if (depth16 < min_depth) {
        min_depth_.store(depth16, std::memory_order_relaxed);
      }
      if (pn < pn_ || dn < dn_) {
        pn = std::max(pn, pn_);
        dn = std::max(dn, dn_);
        if (min_depth < depth16) {
          use_old_child = true;
        }
      }
    }

    // 現局面のエントリを見つけたときは必ず `true`
    return true;
  }

  /**
   * @brief 現局面が優等局面のときの LookUp
   * @param depth16  探索深さ
   * @param len      見つけたい詰み手数
   * @param pn       pn
   * @param dn       dn
   * @param use_old_child unproven old childフラグ
   * @return pn/dn を更新したら `true`
   */
  bool LookUpSuperior(std::int16_t depth16, MateLen len, PnDn& pn, PnDn& dn, bool& use_old_child) const noexcept {
    if (len >= proven_len_) {
      // 優等局面は高々 `proven_len_` 手詰み。
      pn = 0;
      dn = kInfinitePnDn;
      return true;
    }

    const auto min_depth = min_depth_.load(std::memory_order_relaxed);
    if (min_depth <= depth16 && dn < dn_) {
      dn = dn_;
      if (min_depth < depth16) {
        // unproven old child の情報を使ったときはフラグを立てておく
        use_old_child = true;
      }
      return true;
    }
    return false;
  }

  /**
   * @brief 現局面が劣等局面のときの LookUp
   * @param depth16  探索深さ
   * @param len      見つけたい詰み手数
   * @param pn       pn
   * @param dn       dn
   * @param use_old_child unproven old childフラグ
   * @return pn/dn を更新したら `true`
   */
  bool LookUpInferior(std::int16_t depth16, MateLen len, PnDn& pn, PnDn& dn, bool& use_old_child) const noexcept {
    // LookUpしたい局面は Entry に保存されている局面の劣等局面
    if (len <= disproven_len_) {
      // 劣等局面は少なくとも `disproven_len_` 手不詰。
      pn = kInfinitePnDn;
      dn = 0;
      return true;
    }

    const auto min_depth = min_depth_.load(std::memory_order_relaxed);
    if (min_depth <= depth16 && pn < pn_) {
      pn = pn_;
      if (min_depth < depth16) {
        // unproven old child の情報を使ったときはフラグを立てておく
        use_old_child = true;
      }

      return true;
    }

    return false;
  }

  /// 「千日手の可能性」を表現するための列挙体
  enum class RepetitionState : std::uint8_t {
    kNone,                ///< 千日手は未検出
    kPossibleRepetition,  ///< 千日手検出済
  };

  std::atomic<Hand> hand_{kNullHand};  ///< 現局面の持ち駒（コンストラクト時は無効値をセット）
  SearchAmount amount_;                ///< 現局面の探索量
  Key board_key_;                      ///< 盤面ハッシュ値

  MateLen proven_len_;     ///< 詰み手数
  MateLen disproven_len_;  ///< 不詰手数

  PnDn pn_;  ///< pn値
  PnDn dn_;  ///< dn値

  mutable SharedExclusiveLock<std::int8_t> lock_;  ///< スピンロック
  RepetitionState repetition_state_;               ///< 現局面が千日手の可能性があるか
  /// 最小探索深さ。`LookUp()` 中に書き換える可能性があるので atomic かつ mutable。
  mutable std::atomic<std::int16_t> min_depth_;
};

static_assert(sizeof(SearchAmount) == 4, "The size of SearchAmount must be 4.");
static_assert(sizeof(Entry) <= 64, "The size of `Entry` must be less than or equal to 64 bytes.");
static_assert(std::is_default_constructible<Entry>(), "`Entry` must be default constructible");
}  // namespace komori::tt

#endif  // KOMORI_TTENTRY_HPP_

#ifndef KOMORI_SEARCH_PV_RETSQ_DFPN_HPP_
#define KOMORI_SEARCH_PV_RETSQ_DFPN_HPP_

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "komori/common/defer.hpp"
#include "komori/search/pv/budget/memory_budget.hpp"
#include "komori/search/pv/memo_exact_return_rule.hpp"
#include "komori/search/pv/memo_exact_solver.hpp"
#include "komori/search/pv/retsq_dfpn_table.hpp"
#include "komori/shogi/moves.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/typedefs.hpp"
#include "komori/tt/length_bound_table.hpp"
#include "komori/tt/transposition_table.hpp"
#include "mate/mate.h"

namespace komori::search::memo_exact {

/// 読みの根から数えた深さの集合。
class DepthSet {
 public:
  static constexpr int kDepths = 128;

  static DepthSet Of(int depth) {
    DepthSet s;
    s.bits_[Word(depth)] = Bit(depth);
    return s;
  }
  bool Empty() const { return (bits_[0] | bits_[1]) == 0; }
  bool Has(int depth) const { return (bits_[Word(depth)] & Bit(depth)) != 0; }
  void Remove(int depth) { bits_[Word(depth)] &= ~Bit(depth); }
  /// 1 つだけなら、その深さ。
  std::optional<int> Single() const {
    const auto [low, high] = bits_;
    if ((low == 0) == (high == 0) || ((low | high) & ((low | high) - 1)) != 0) {
      return std::nullopt;
    }
    return low != 0 ? LSB64(low) : 64 + LSB64(high);
  }
  DepthSet& operator|=(const DepthSet& rhs) {
    bits_[0] |= rhs.bits_[0];
    bits_[1] |= rhs.bits_[1];
    return *this;
  }

 private:
  static std::size_t Word(int depth) { return static_cast<std::size_t>(depth) >> 6; }
  static std::uint64_t Bit(int depth) { return std::uint64_t{1} << (depth & 63); }

  std::array<std::uint64_t, 2> bits_{};
};

/**
 * 返却則で「n 手以内に詰むか」を df-pn で決める探索器。`ExactSolver` と同じ問いに答える。
 *
 * 玉方の局面の値は応手どうしの比較で決まるので、and/or の木にそのままは乗らない。そこで、答えを決めるのに足りる問い
 * (「この応手は k 手以内に詰むか」「この升の合を取って駒を返した局面は k 手以内に詰むか」など)の式に開き、式の
 * pn/dn が小さい問いから読む(`Decide`)。式で決まらないときだけ、規則の定義どおりに値を求める(`Exact`)。
 *
 * 経路に依る答えは次のように扱う。先祖と同じ盤面で攻方の持駒が同じか少ない局面は、先祖より早くは詰まないとみなし、
 * 「先祖が詰まない」ことを前提(`premises`)として詰まないと答える。前提は、先祖自身の答えが決まったところで外れる。
 * 前提の残る答えは、ほかの経路では誤りになりうるので、無条件の答えとして表に書かない。前提が 1 つの答えだけは、
 * 前提の局面と組にして書く。
 */
class RetSqDfpn {
 public:
  using Clock = std::chrono::steady_clock;

  struct WithinResult {
    bool ok;
    int len;  ///< `ok` なら詰みの手数。そうでなければ、この手数以内には詰まない
    Move best{MOVE_NONE};
  };

  /// `memory` があれば、表の領域をそこへ数える。
  explicit RetSqDfpn(std::shared_ptr<PvMemoryBudget> memory = nullptr,
                     std::uint64_t max_table_bytes = RetSqDfpnTable::kMaxBytes)
      : table_{std::move(memory), max_table_bytes}, exhausted_{!table_.Ready()} {}

  /// `tt` の証明と不詰を答えに使い、`bounds` の実長の下界を読む順に使う。読む間は、ほかの thread が書いてはいけない。
  void UseKnowledge(const tt::TranspositionTable& tt, const tt::LengthBoundTable* bounds) {
    tt_ = &tt;
    bounds_ = bounds;
  }

  bool Exhausted() const { return exhausted_; }
  bool Settled() const { return !exhausted_; }
  std::uint64_t TotalReads() const { return reads_; }
  std::uint64_t TableBytes() const { return table_.Bytes(); }
  /// 期限を確かめる時計を替える。
  void SetClock(std::function<Clock::time_point()> now) { now_ = std::move(now); }
  /// 1024 読みごとに呼ぶ停止判定。true を返したら読みの上限と同じく `Exhausted()` で打ち切る。
  void SetStopCheck(std::function<bool(std::uint64_t)> stop_check) { stop_check_ = std::move(stop_check); }
  void ResetBudget(std::uint64_t reads, Clock::time_point deadline) {
    read_limit_ = reads_ + reads;
    deadline_ = deadline;
    exhausted_ = !table_.Ready();
  }

  WithinResult Within(Node& n, int cap) {
    root_depth_ = n.GetDepth();
    leaves_.clear();
    const Result r = cap < 0 ? No(-1) : Search(n, cap, kInfinitePnDn, kInfinitePnDn);
    const Move best = r.best == MOVE_NONE ? MOVE_NONE : n.Pos().to_move(Move16{r.best});
    return {r.IsYes() && !exhausted_, r.len, best};
  }

  /// 最短の手数の範囲。`no` 手以内には詰まず、`yes` 手以内に詰む。
  struct LengthRange {
    int no{-1};
    int yes{kMaxLen};

    /// 最短でありうる最小の手数。攻方の局面の手数は奇数、玉方の局面の手数は偶数である。
    int Floor(NodeType type) const { return no + 1 + ((no + (type == NodeType::kOrNode ? 0 : 1)) & 1); }
  };
  enum class Order { kShortestFirst, kLongestFirst };
  /// 答えの出た問いの読み。`last` は最後の問い、`earlier` はそれより前の問いの合計。
  struct AnsweredReads {
    std::uint64_t last{0};
    std::uint64_t earlier{0};
  };

  /// `range` が 1 つに決まるまで、端の手数から順に問う。読みが尽きたら、そこまで狭めて false を返す。
  bool Settle(Node& n, LengthRange& range, Order order) {
    answered_ = {};
    for (int floor = range.Floor(n.GetNodeType()); floor < range.yes; floor = range.Floor(n.GetNodeType())) {
      const auto before = reads_;
      const auto r = Within(n, order == Order::kShortestFirst ? floor : range.yes - 2);
      if (exhausted_) {
        return false;
      }
      answered_ = {reads_ - before, answered_.last + answered_.earlier};
      (r.ok ? range.yes : range.no) = r.len;
    }
    return true;
  }
  /// 最後の `Settle` のもの。
  const AnsweredReads& Answered() const { return answered_; }

 private:
  static constexpr int kMaxLen = 20000;
  static constexpr int kMaxDepth = 124;
  // これ以下の手数の問いは、しきい値で戻らずに決める。戻っても同じ手を生成し直すだけである。
  static constexpr int kSettleCap = 4;

  static_assert(kMaxDepth < DepthSet::kDepths);

  enum class Verdict : std::uint8_t { kUnknown, kYes, kNo };

  /// 問い 1 つの答えか、途中の pn/dn。
  struct Result {
    PnDn pn{0};
    PnDn dn{0};
    int len{0};
    /// 詰みの初手か、玉方の局面で詰まないことを示した応手。表から引いたものは、駒の情報を持つ上位の bit が欠けている。
    Move best{MOVE_NONE};
    Verdict verdict{Verdict::kUnknown};
    /// 詰まない理由が、これより短い手数の問いにもそのまま通るか。
    bool pure{true};
    DepthSet premises;

    bool IsYes() const { return verdict == Verdict::kYes; }
    bool IsNo() const { return verdict == Verdict::kNo; }
    bool IsUnknown() const { return verdict == Verdict::kUnknown; }
  };
  static Result Yes(int len, Move best = MOVE_NONE, const DepthSet& premises = {}) {
    return {0, kInfinitePnDn, len, best, Verdict::kYes, true, premises};
  }
  static Result No(int len, const DepthSet& premises = {}, bool pure = true, Move best = MOVE_NONE) {
    return {kInfinitePnDn, 0, std::min(len, kMaxLen), best, Verdict::kNo, pure, premises};
  }
  /// 応手 `reply` を指した局面が詰まないので、玉方の局面が詰まないという答え。
  static Result NoBy(Move reply, const Result& child) { return No(child.len + 1, child.premises, child.pure, reply); }
  static Result Unknown(PnDn pn, PnDn dn) { return {pn, dn, 0, MOVE_NONE, Verdict::kUnknown, true, {}}; }

  /// どの手でも詰まないことの、手ごとの理由をまとめた答え。
  struct Refutation {
    int len{kMaxLen};
    bool pure{true};
    DepthSet premises;

    void Add(const Result& no, int plies) {
      len = std::min(len, no.len + plies);
      pure = pure && no.pure;
      premises |= no.premises;
    }
    Result Finish() const { return No(len, premises, pure); }
  };

  enum class Kind : std::uint8_t {
    kReply,      ///< `move` を指した局面が詰むか
    kReturned,   ///< 合 `move` を同じ升で取り、駒を玉方へ返した局面が、どれかの取る手で詰むか
    kRecapture,  ///< 合 `move` を同じ升で取り、攻方が駒を持ったままの局面が、どれかの取る手で詰むか
  };
  /// 式を作る問い。`result` は今の答えか pn/dn。
  struct Leaf {
    Move move;
    Kind kind;
    bool likely_no;  ///< 実長の下界から、詰まない見込みが高い
    std::int16_t cap;
    Result result;
  };

  struct PositionId {
    Key board;
    Hand hand;
    Key key;
  };
  static Key Mix(Key h) {
    h ^= h >> 32;
    h *= 0xd6e8feb86659fd93ULL;
    h ^= h >> 32;
    h *= 0xd6e8feb86659fd93ULL;
    h ^= h >> 32;
    return h;
  }
  static PositionId Identify(Key board, Hand hand) {
    return {board, hand, Mix(board ^ (static_cast<Key>(hand) * Key{0x9e3779b97f4a7c15}))};
  }
  static PositionId Identify(const Node& n) { return Identify(n.BoardKey(), n.OrHand()); }
  static PositionId IdentifyAfter(const Node& n, Move m) { return Identify(n.BoardKeyAfter(m), n.OrHandAfter(m)); }
  /// 升 `sq` の合を取る手だけを読む問いの鍵。`key` は、返却局面なら合を打つ前、そうでなければ打った後の局面のもの。
  static Key CaptureKey(Key key, Kind kind, Square sq) {
    return Mix(key + (static_cast<Key>(kind) << 8 | static_cast<Key>(sq)) * Key{0xbf58476d1ce4e5b9});
  }
  static Key CaptureKey(const Node& n, Kind kind, Move drop) {
    return CaptureKey(kind == Kind::kReturned ? Identify(n).key : IdentifyAfter(n, drop).key, kind, to_sq(drop));
  }
  int DepthOf(const Node& n) const { return static_cast<int>(n.GetDepth() - root_depth_); }

  // ---- 経路 ----
  struct PathStep {
    PositionId id{};
    int cap{-1};
  };
  auto Enter(int depth, const PositionId& id, int cap) {
    path_[static_cast<std::size_t>(depth)] = {id, cap};
    std::uint8_t& count = boards_on_path_[id.board % boards_on_path_.size()];
    ++count;
    return Defer([&count] { --count; });
  }
  /// 深さ `depth` で `id` になるときの、同じ盤面で攻方の持駒が同じか多い先祖の深さ。
  std::optional<int> Repetition(const PositionId& id, int depth, int cap) const {
    if (boards_on_path_[id.board % boards_on_path_.size()] == 0) {
      return std::nullopt;
    }
    for (int i = depth - 2; i >= 0; i -= 2) {
      const PathStep& p = path_[static_cast<std::size_t>(i)];
      if (p.id.board == id.board && p.cap >= cap && hand_is_equal_or_superior(p.id.hand, id.hand)) {
        return i;
      }
    }
    return std::nullopt;
  }

  /// 深さ `depth` より前の経路に、盤面 `board` が現れた回数。
  int CountOnPath(Key board, int depth) const {
    if (boards_on_path_[board % boards_on_path_.size()] == 0) {
      return 0;
    }
    return static_cast<int>(std::count_if(path_.begin(), path_.begin() + depth,
                                          [board](const PathStep& p) { return p.id.board == board; }));
  }

  // ---- 表 ----
  /// 深さ `depth` で問う `key` の答えが、表だけで決まるか。
  std::optional<Result> Lookup(RetSqDfpnEntry* e, int depth, int cap) {
    if (e == nullptr) {
      return std::nullopt;
    }
    if (cap <= e->no_len) {
      return No(e->no_len);
    }
    if (cap >= e->yes_len) {
      return Yes(e->yes_len, static_cast<Move>(e->best));
    }
    if (cap <= e->given_no_len) {
      for (int i = depth - 1; i >= 0; --i) {
        const PathStep& p = path_[static_cast<std::size_t>(i)];
        if (p.id.key == e->premise && p.cap >= cap) {
          return No(e->given_no_len, DepthSet::Of(i));
        }
      }
      if (const auto* const premise = table_.Find(e->premise); premise != nullptr && premise->no_len >= cap) {
        e->no_len = std::min(e->given_no_len, premise->no_len);
        return No(e->no_len);
      }
    }
    return std::nullopt;
  }

  void Store(Key key, int cap, const Result& r, std::uint64_t reads) {
    const auto premise = r.IsNo() && r.pure ? r.premises.Single() : std::nullopt;
    if (!r.IsUnknown() && !r.premises.Empty() && !premise) {
      return;
    }
    constexpr auto saturate = [](std::uint64_t v) {
      return static_cast<std::uint16_t>(std::min<std::uint64_t>(v, std::numeric_limits<std::uint16_t>::max()));
    };
    RetSqDfpnEntry& e = table_.FindOrCreate(key);
    e.amount = std::max(e.amount, saturate(reads));
    if (premise) {
      e.premise = path_[static_cast<std::size_t>(*premise)].id.key;
      e.given_no_len = static_cast<std::int16_t>(r.len);
    } else if (r.IsNo()) {
      e.no_len = std::max(e.no_len, static_cast<std::int16_t>(r.len));
    } else if (r.IsYes()) {
      if (r.len >= e.yes_len) {
        return;
      }
      e.yes_len = static_cast<std::int16_t>(r.len);
    } else {
      e.cap = static_cast<std::int16_t>(cap);
      e.pn = saturate(r.pn);
      e.dn = saturate(r.dn);
    }
    if (r.best != MOVE_NONE) {
      e.best = static_cast<std::uint16_t>(r.best);
    }
  }

  /// 手 `move` で深さ `depth` の局面 `id` になる問い。答えも pn/dn も知らなければ `estimate()` を使う。
  template <typename Estimate>
  Leaf Ask(Move move, const PositionId& id, int depth, int cap, Estimate&& estimate) {
    const auto answer = [&]() -> Result {
      if (cap < 0) {
        return No(0);
      }
      if (const auto ancestor = Repetition(id, depth, cap)) {
        return No(kMaxLen, DepthSet::Of(*ancestor));
      }
      RetSqDfpnEntry* const e = table_.Find(id.key);
      if (const auto known = Lookup(e, depth, cap)) {
        return *known;
      }
      if (e != nullptr && e->cap == cap) {
        return Unknown(e->pn, e->dn);
      }
      if (tt_ != nullptr) {
        const auto facts = tt_->FindFacts(id.board, id.hand);
        if (facts.disproven) {
          return No(kMaxLen);
        }
        if (const int len = static_cast<int>(facts.proven_len.Len()); len <= cap) {
          return Yes(len);
        }
      }
      return estimate();
    };
    return {move, Kind::kReply, false, static_cast<std::int16_t>(cap), answer()};
  }
  Leaf AskDrop(Move drop, const PositionId& id, int depth, int cap) {
    return Ask(drop, id, depth, cap, [] { return Unknown(kPnDnUnit, kPnDnUnit); });
  }
  Leaf AskCaptures(const Node& n, Kind kind, Move drop, int cap) {
    const auto answer = [&]() -> Result {
      if (cap < 0) {
        return No(-1);
      }
      RetSqDfpnEntry* const e = table_.Find(CaptureKey(n, kind, drop));
      if (const auto known = Lookup(e, DepthOf(n) + 1, cap)) {
        return *known;
      }
      return e != nullptr && e->cap == cap ? Unknown(e->pn, e->dn) : Unknown(kPnDnUnit, 2 * kPnDnUnit);
    };
    return {drop, kind, false, static_cast<std::int16_t>(cap), answer()};
  }

  /// `moves` を指した局面を `children_` へ並べ、表を先に読み込ませる。
  void LoadChildren(const Node& n, const std::vector<Move>& moves) {
    children_.clear();
    for (const Move m : moves) {
      children_.push_back(IdentifyAfter(n, m));
      table_.Prefetch(children_.back().key);
      if (tt_ != nullptr) {
        tt_->PrefetchAfter(n, m);
      }
    }
  }

  // ---- pn/dn の集計 ----
  static PnDn Subtract(PnDn threshold, PnDn others) {
    return threshold >= kInfinitePnDn ? kInfinitePnDn : (threshold > others ? threshold - others : 1);
  }

  /// 式の値と、それを決めるために次に読む問い。値は {pn, dn} の順に並べる。
  struct Pick {
    std::array<PnDn, 2> value{};
    std::size_t leaf{kNoLeaf};
    bool negated{false};  ///< 問いが詰まないことを示したい
    /// 問いのしきい値は、式のしきい値から `others` を引き、`limit` で抑えた値である。
    std::array<PnDn, 2> others{};
    std::array<PnDn, 2> limit{kInfinitePnDn, kInfinitePnDn};
  };
  static constexpr std::size_t kNoLeaf = std::numeric_limits<std::size_t>::max();

  /// `kPhi` が 0 なら、どれかが成り立てばよい式。1 なら、全てが成り立たなければならない式。
  template <std::size_t kPhi>
  class Combine {
   public:
    void Add(const Pick& p) {
      max_delta_ = std::max(max_delta_, p.value[1 - kPhi]);
      if (count_++ == 0) {
        best_ = p;
      } else if (p.value[kPhi] < best_.value[kPhi]) {
        second_ = best_.value[kPhi];
        best_ = p;
      } else {
        second_ = std::min(second_, p.value[kPhi]);
      }
    }
    int Count() const { return count_; }
    Pick Finish() const {
      Pick p = best_;
      // 同じ局面が何度も現れるので、和ではなく最大に数を足した値を使う。
      const PnDn extra = kPnDnUnit * static_cast<PnDn>(count_ - 1);
      p.value[1 - kPhi] = std::min(max_delta_ + extra, kInfinitePnDn - 1);
      p.others[1 - kPhi] += extra;
      const PnDn next = second_ >= kInfinitePnDn ? kInfinitePnDn : second_ + second_ / 4 + kPnDnStep;
      p.limit[kPhi] = std::min(p.limit[kPhi], Subtract(next, p.others[kPhi]));
      return p;
    }

   private:
    Pick best_{};
    PnDn second_{kInfinitePnDn};
    PnDn max_delta_{0};
    int count_{0};
  };
  using AnyOf = Combine<0>;
  using AllOf = Combine<1>;

  Pick PickLeaf(std::size_t index, bool negated = false) const {
    const Leaf& leaf = leaves_[index];
    const PnDn dn = leaf.likely_no ? std::max<PnDn>(1, leaf.result.dn / 2) : leaf.result.dn;
    return negated ? Pick{{dn, leaf.result.pn}, index, true} : Pick{{leaf.result.pn, dn}, index, false};
  }

  /// 問いのしきい値。
  std::pair<PnDn, PnDn> Thresholds(const Pick& p, PnDn thpn, PnDn thdn) const {
    std::array<PnDn, 2> th{std::min(Subtract(thpn, p.others[0]), p.limit[0]),
                           std::min(Subtract(thdn, p.others[1]), p.limit[1])};
    if (p.negated) {
      std::swap(th[0], th[1]);
    }
    if (leaves_[p.leaf].likely_no && th[1] < kInfinitePnDn / 2) {
      th[1] *= 2;
    }
    return {th[0], th[1]};
  }

  // ---- 探索 ----
  bool CountRead() {
    ++reads_;
    if (reads_ > read_limit_ ||
        ((reads_ & 1023) == 0 && (now_() >= deadline_ || (stop_check_ && stop_check_(reads_))))) {
      exhausted_ = true;
    }
    return !exhausted_;
  }

  Result Search(Node& n, int cap, PnDn thpn, PnDn thdn) {
    if (!CountRead()) {
      return {};
    }
    const int depth = DepthOf(n);
    if (depth >= kMaxDepth) {
      exhausted_ = true;
      return {};
    }
    const PositionId id = Identify(n);
    if (const auto known = Lookup(table_.Find(id.key), depth, cap)) {
      return *known;
    }
    if (cap <= kSettleCap) {
      thpn = thdn = kInfinitePnDn;
    }
    const auto path = Enter(depth, id, cap);
    const std::uint64_t reads = reads_;
    const std::size_t base = leaves_.size();
    Result r = n.GetNodeType() == NodeType::kOrNode ? SearchOr(n, cap, thpn, thdn) : SearchAnd(n, cap, thpn, thdn);
    leaves_.resize(base);
    if (!exhausted_ && r.premises.Has(depth)) {
      r = DischargeSelf(n, cap, r);
    }
    if (!exhausted_) {
      Store(id.key, cap, r, reads_ - reads + 1);
    }
    return r;
  }

  /// `n` 自身が詰まないことを前提にした答えから、その前提を外す。
  Result DischargeSelf(Node& n, int cap, Result r) {
    r.premises.Remove(DepthOf(n));
    if (r.IsYes()) {
      // 前提が崩れても、`cap` 手以内に詰む。
      r.len = cap;
      return r;
    }
    if (r.pure) {
      // 短い手数の問いにも同じ理由が通るので、手数の短い方から順に前提が成り立つ。
      return r;
    }
    const Result shorter = Search(n, cap - 2, kInfinitePnDn, kInfinitePnDn);
    if (exhausted_ || shorter.IsYes()) {
      return shorter;
    }
    r.premises |= shorter.premises;
    return No(cap, r.premises, false);
  }

  static std::optional<Move> MateIn1(const Node& n) {
    if (n.Pos().in_check()) {
      return std::nullopt;
    }
    const Move m = Mate::mate_1ply(n.Pos());
    const bool valid =
        m != MOVE_NONE && n.Pos().template pseudo_legal_s<true>(m) && n.Pos().legal(m) && n.Pos().gives_check(m);
    return valid ? std::optional{m} : std::nullopt;
  }

  /// 王手 `m` に対する応手の数。同じ升の合は 1 つと数える。
  static int CountReplies(Node& n, Move m) {
    StateInfo st;
    n.Pos().do_move(m, st);
    int replies = 0;
    Bitboard drops{ZERO};
    for (const auto& ext : MoveList<LEGAL>(n.Pos())) {
      if (is_drop(ext.move)) {
        if (drops.test(to_sq(ext.move))) {
          continue;
        }
        drops |= to_sq(ext.move);
      }
      ++replies;
    }
    n.Pos().undo_move(m);
    return replies;
  }
  /// 応手 `m` に対する王手の数。
  static int CountChecks(Node& n, Move m) {
    StateInfo st;
    n.Pos().do_move(m, st);
    int checks = 0;
    for (const auto& ext : MoveList<CHECKS>(n.Pos())) {
      checks += n.Pos().legal(ext.move) ? 1 : 0;
    }
    n.Pos().undo_move(m);
    return checks;
  }

  Result SearchOr(Node& n, int cap, PnDn thpn, PnDn thdn) {
    if (cap <= 0) {
      return No(0);
    }
    if (const auto m = MateIn1(n)) {
      return Yes(1, *m);
    }
    const auto moves = LegalMovesOrdered(n);
    if (cap == 1) {
      return SearchMateIn1(n, moves);
    }
    const std::size_t base = leaves_.size();
    Refutation refuted;
    LoadChildren(n, moves);
    for (std::size_t i = 0; i < moves.size(); ++i) {
      const Leaf leaf = Ask(moves[i], children_[i], DepthOf(n) + 1, cap - 1, [&] {
        const int replies = CountReplies(n, moves[i]);
        return replies == 0 ? Yes(0) : Unknown(kPnDnUnit * static_cast<PnDn>(replies), kPnDnUnit);
      });
      if (leaf.result.IsYes()) {
        return Yes(leaf.result.len + 1, moves[i], leaf.result.premises);
      }
      if (leaf.result.IsNo()) {
        refuted.Add(leaf.result, 1);
      } else {
        leaves_.push_back(leaf);
      }
    }
    return SearchAnyOf(base, refuted, 1, thpn, thdn, [&](const Leaf& leaf, PnDn child_thpn, PnDn child_thdn) {
      const auto scope = n.DoMoveScoped<kSkipRepetitionJudge>(leaf.move);
      return Search(n, leaf.cap, child_thpn, child_thdn);
    });
  }

  /// `MateIn1` が見つけない 1 手詰(合が全て無駄合のもの)を探す。
  Result SearchMateIn1(Node& n, const std::vector<Move>& moves) {
    Refutation refuted;
    for (const Move m : moves) {
      const auto scope = n.DoMoveScoped<kSkipRepetitionJudge>(m);
      const MoveList<EVASIONS> evasions{n.Pos()};
      if (std::any_of(evasions.begin(), evasions.end(), [&](const ExtMove& e) {
            return n.Pos().legal(e.move) && !detail::MayBeRedundantDrop(n, e.move);
          })) {
        refuted.len = std::min(refuted.len, 2);
        continue;
      }
      const Result r = Search(n, 0, kInfinitePnDn, kInfinitePnDn);
      if (exhausted_) {
        return r;
      }
      if (r.IsYes()) {
        return Yes(1, m, r.premises);
      }
      refuted.Add(r, 1);
    }
    return refuted.Finish();
  }

  /// `leaves_[base, ...)` のどれかが詰めばよい問い。`refuted` は、詰まないと分かって除いた手の理由。
  template <typename Read>
  Result SearchAnyOf(std::size_t base, Refutation refuted, int plies, PnDn thpn, PnDn thdn, Read&& read) {
    while (true) {
      AnyOf any;
      for (std::size_t i = base; i < leaves_.size(); ++i) {
        any.Add(PickLeaf(i));
      }
      if (any.Count() == 0) {
        return refuted.Finish();
      }
      const Pick p = any.Finish();
      if (p.value[0] >= thpn || p.value[1] >= thdn) {
        return Unknown(p.value[0], p.value[1]);
      }
      const auto [child_thpn, child_thdn] = Thresholds(p, thpn, thdn);
      const Leaf leaf = leaves_[p.leaf];
      const Result r = read(leaf, child_thpn, child_thdn);
      if (exhausted_) {
        return r;
      }
      if (r.IsYes()) {
        return Yes(r.len + plies, leaf.move, r.premises);
      }
      if (r.IsNo()) {
        refuted.Add(r, plies);
        leaves_.erase(leaves_.begin() + static_cast<std::ptrdiff_t>(p.leaf));
      } else {
        leaves_[p.leaf].result = r;
      }
    }
  }

  /// 合 `drop` を同じ升で取って `cap` 手以内に詰むか。
  Result SearchCaptures(Node& n, Kind kind, Move drop, int cap, PnDn thpn, PnDn thdn) {
    if (!CountRead()) {
      return {};
    }
    const int depth = DepthOf(n) + 1;
    const Key key = CaptureKey(n, kind, drop);
    if (const auto known = Lookup(table_.Find(key), depth, cap)) {
      return *known;
    }
    // 合を打った局面では取る手しか読まない。その局面が詰まないとは言えないので、前提に使わせない。
    path_[static_cast<std::size_t>(depth)] = {};
    const std::uint64_t reads = reads_;
    const std::size_t base = leaves_.size();
    const auto drop_scope = n.DoMoveScoped<kSkipRepetitionJudge>(drop);
    const Result r = SearchCapturesAfter(n, kind, drop, cap, thpn, thdn);
    leaves_.resize(base);
    if (!exhausted_) {
      Store(key, cap, r, reads_ - reads + 1);
    }
    return r;
  }

  Result SearchCapturesAfter(Node& n, Kind kind, Move drop, int cap, PnDn thpn, PnDn thdn) {
    const bool returned = kind == Kind::kReturned;
    const PieceType pt = move_dropped_piece(drop);
    const std::size_t base = leaves_.size();
    Refutation refuted;
    for (const auto& ext : MoveList<CHECKS_ALL>(n.Pos())) {
      const Move x = ext.move;
      if (is_drop(x) || to_sq(x) != to_sq(drop) || !n.Pos().legal(x)) {
        continue;
      }
      Hand hand = n.OrHandAfter(x);
      if (returned) {
        sub_hand(hand, pt);
      }
      const PositionId id = Identify(n.BoardKeyAfter(x), hand);
      const Leaf leaf = Ask(x, id, DepthOf(n) + 1, cap, [&] {
        const int replies = CountReplies(n, x);
        if (replies == 0 && !returned) {
          return Yes(0);
        }
        // 2 つの升で合を取り合うと、手数が減らないまま攻方の持駒だけが増えていく。同じ盤面へ戻る手は後に回す。
        const int weight = std::max(replies, 1) * (1 + CountOnPath(id.board, DepthOf(n)));
        return Unknown(kPnDnUnit * static_cast<PnDn>(weight), kPnDnUnit);
      });
      if (leaf.result.IsYes()) {
        return Yes(leaf.result.len, x, leaf.result.premises);
      }
      if (leaf.result.IsNo()) {
        refuted.Add(leaf.result, 0);
      } else {
        leaves_.push_back(leaf);
      }
    }
    return SearchAnyOf(base, refuted, 0, thpn, thdn, [&](const Leaf& leaf, PnDn child_thpn, PnDn child_thdn) {
      const auto scope = n.DoMoveScoped<kSkipRepetitionJudge>(leaf.move);
      if (!returned) {
        return Search(n, cap, child_thpn, child_thdn);
      }
      const auto steal = StealHandScoped(n, pt);
      return Search(n, cap, child_thpn, child_thdn);
    });
  }

  // ---- 玉方の局面 ----
  /// 同じ升の合の問い。`leaves_` に、返却局面、合ごとの応手、(空中の合なら)合ごとの捕獲の順に並ぶ。
  struct DropGroup {
    bool air;
    std::size_t returned;
    std::size_t count;

    std::size_t Reply(std::size_t i) const { return returned + 1 + i; }
    std::size_t Recapture(std::size_t i) const { return returned + 1 + count + i; }
  };
  static constexpr std::size_t kMaxGroups = 8;
  struct AndFrame {
    int cap;
    std::size_t base;       ///< 合以外の応手の問いが並び始める `leaves_` の番号
    std::size_t non_drops;  ///< 合以外の応手の数
    std::array<DropGroup, kMaxGroups> groups;
    std::size_t group_count;
  };
  /// 答えか、次に読む問い。どちらも無ければ(`pick.leaf` が `kNoLeaf`)、式では決まらない。
  struct Step {
    std::optional<Result> answer;
    Pick pick{};

    bool Decided() const { return answer || pick.leaf != kNoLeaf; }
  };

  Result SearchAnd(Node& n, int cap, PnDn thpn, PnDn thdn) {
    const auto moves = LegalMovesOrdered(n);
    if (moves.empty()) {
      return n.Pos().in_check() ? Yes(0) : No(kMaxLen);
    }
    AndFrame f{cap, leaves_.size(), 0, {}, 0};
    LoadChildren(n, moves);
    for (std::size_t i = 0; i < moves.size(); ++i) {
      if (detail::MayBeRedundantDrop(n, moves[i])) {
        continue;
      }
      if (cap == 0) {
        return No(1);
      }
      Leaf leaf = Ask(moves[i], children_[i], DepthOf(n) + 1, cap - 1, [&] {
        const int checks = CountChecks(n, moves[i]);
        return checks == 0 ? No(kMaxLen) : Unknown(kPnDnUnit, kPnDnUnit * static_cast<PnDn>(checks));
      });
      if (leaf.result.IsNo()) {
        return NoBy(moves[i], leaf.result);
      }
      leaf.likely_no = bounds_ != nullptr && leaf.result.IsUnknown() &&
                       bounds_
                           ->Find(children_[i].board, children_[i].hand, n.PathKeyAfter(moves[i]),
                                  MateLen{static_cast<std::uint32_t>(cap - 1)})
                           .has_value();
      leaves_.push_back(leaf);
      ++f.non_drops;
    }
    if (f.non_drops < moves.size()) {
      AddGroups(n, moves, f);
    }
    while (true) {
      const Step step = Decide(n, moves, f);
      if (step.answer) {
        return *step.answer;
      }
      const Pick& p = step.pick;
      if (p.value[0] >= thpn || p.value[1] >= thdn) {
        return Unknown(p.value[0], p.value[1]);
      }
      const auto [child_thpn, child_thdn] = Thresholds(p, thpn, thdn);
      const Result r = Read(n, leaves_[p.leaf], child_thpn, child_thdn);
      if (exhausted_) {
        return r;
      }
      leaves_[p.leaf].result = r;
    }
  }

  /// 玉方の局面 `n` の問い 1 つを読む。`leaf` は読む間に無効になりうるので、写しを受け取る。
  Result Read(Node& n, Leaf leaf, PnDn thpn, PnDn thdn) {
    if (leaf.kind != Kind::kReply) {
      return SearchCaptures(n, leaf.kind, leaf.move, leaf.cap, thpn, thdn);
    }
    const auto scope = n.DoMoveScoped<kSkipRepetitionJudge>(leaf.move);
    return Search(n, leaf.cap, thpn, thdn);
  }

  void AddGroups(const Node& n, const std::vector<Move>& moves, AndFrame& f) {
    std::array<bool, SQ_NB> seen{};
    for (const Move first : moves) {
      if (!detail::MayBeRedundantDrop(n, first) || seen[to_sq(first)]) {
        continue;
      }
      seen[to_sq(first)] = true;
      int delta = 1;
      DropGroup g{ExactSolver::IsAirDrop(n, first, delta), leaves_.size(), 0};
      leaves_.push_back(AskCaptures(n, Kind::kReturned, first, f.cap));
      for (std::size_t i = 0; i < moves.size(); ++i) {
        if (is_drop(moves[i]) && to_sq(moves[i]) == to_sq(first)) {
          leaves_.push_back(AskDrop(moves[i], children_[i], DepthOf(n) + 1, f.cap - 1));
          ++g.count;
        }
      }
      for (std::size_t i = 0; g.air && i < g.count; ++i) {
        leaves_.push_back(AskCaptures(n, Kind::kRecapture, leaves_[g.Reply(i)].move, f.cap));
      }
      f.groups[f.group_count++] = g;
    }
  }

  /// 局面 `n` の問いの番号。まだ無ければ足す。
  std::size_t LeafFor(const Node& n, const AndFrame& f, Kind kind, Move move, int cap) {
    for (std::size_t i = f.base; i < leaves_.size(); ++i) {
      const Leaf& l = leaves_[i];
      const Result& r = l.result;
      if (l.kind == kind && (kind == Kind::kReturned ? to_sq(l.move) == to_sq(move) : l.move == move) &&
          (l.cap == cap || (r.IsYes() && r.len <= cap) || (r.IsNo() && r.len >= cap))) {
        return i;
      }
    }
    leaves_.push_back(kind == Kind::kReply ? AskDrop(move, IdentifyAfter(n, move), DepthOf(n) + 1, cap)
                                           : AskCaptures(n, kind, move, cap));
    return leaves_.size() - 1;
  }

  /// 全ての応手が `f.cap` 手以内か無駄合と言えるかを決める。
  Step Decide(const Node& n, const std::vector<Move>& moves, const AndFrame& f) {
    AllOf all;
    int len = 0;
    DepthSet premises;
    for (std::size_t i = f.base; i < f.base + f.non_drops; ++i) {
      const Result& r = leaves_[i].result;
      if (r.IsNo()) {
        return {NoBy(leaves_[i].move, r)};
      }
      if (r.IsYes()) {
        len = std::max(len, r.len + 1);
        premises |= r.premises;
      } else {
        all.Add(PickLeaf(i));
      }
    }
    // 残る合を無駄合と言うために、合以外の応手の最長が届かなければならない手数。升ごとの値は、使わなければ 0。
    std::array<int, kMaxGroups> need{};
    bool exact = false;
    for (std::size_t gi = 0; gi < f.group_count; ++gi) {
      const DropGroup& g = f.groups[gi];
      const Result& returned = leaves_[g.returned].result;
      const GroupState s = CheckDrops(g);
      if (s.refuter) {
        if (!returned.IsNo()) {
          if (returned.IsYes()) {
            need[gi] = std::max(returned.len, 1);
            premises |= returned.premises;
          } else {
            all.Add(PickLeaf(g.returned));
          }
          continue;
        }
        const Step step = RefuteByDrop(n, f, g, *s.refuter);
        if (step.answer) {
          return step;
        }
        if (step.Decided()) {
          all.Add(step.pick);
        } else {
          exact = true;
        }
        continue;
      }
      if (s.open.Count() == 0) {
        // 全ての合が、手数以内か、取って手数以内に詰む。
        if (s.by_recapture && returned.IsYes()) {
          need[gi] = std::max(returned.len, 1);
          premises |= returned.premises;
        } else {
          need[gi] = s.by_recapture ? kMaxLen : 0;
          len = std::max(len, s.len);
          premises |= s.premises;
        }
      } else if (returned.IsYes()) {
        need[gi] = std::max(returned.len, 1);
        premises |= returned.premises;
      } else if (returned.IsNo()) {
        all.Add(s.open.Finish());
      } else {
        AnyOf either;
        either.Add(PickLeaf(g.returned));
        either.Add(s.open.Finish());
        all.Add(either.Finish());
      }
    }
    if (all.Count() > 0) {
      return {std::nullopt, all.Finish()};
    }
    if (!exact) {
      const Step step = CheckBase(n, f, need, len, premises);
      if (step.Decided()) {
        return step;
      }
    }
    return Exact(n, moves, f);
  }

  struct GroupState {
    AllOf open;                          ///< まだ決まらない合
    std::optional<std::size_t> refuter;  ///< 手数以内に詰まず、取っても詰まない合
    bool by_recapture{false};            ///< 手数以内に詰まないが、取れば手数以内に詰む合があるか
    int len{0};
    DepthSet premises;
  };
  GroupState CheckDrops(const DropGroup& g) const {
    GroupState s;
    for (std::size_t i = 0; i < g.count; ++i) {
      const Result& reply = leaves_[g.Reply(i)].result;
      if (reply.IsYes()) {
        s.len = std::max(s.len, reply.len + 1);
        s.premises |= reply.premises;
        continue;
      }
      if (!g.air) {
        if (reply.IsNo()) {
          s.refuter = i;
          return s;
        }
        s.open.Add(PickLeaf(g.Reply(i)));
        continue;
      }
      const Result& recapture = leaves_[g.Recapture(i)].result;
      if (recapture.IsYes()) {
        s.by_recapture = true;
        s.premises |= recapture.premises;
        continue;
      }
      if (reply.IsNo() && recapture.IsNo()) {
        s.refuter = i;
        return s;
      }
      AnyOf either;
      if (!reply.IsNo()) {
        either.Add(PickLeaf(g.Reply(i)));
      }
      if (!recapture.IsNo()) {
        either.Add(PickLeaf(g.Recapture(i)));
      }
      s.open.Add(either.Finish());
    }
    return s;
  }

  /// 合 `i` と、駒を返した局面が、どちらも手数以内に詰まないとき。空中の合でなければ、これで値が手数を超える。
  /// 空中の合は、基準が手数に届かないか、手数より 2 手長くても詰まないときに限り、超えると言える。
  Step RefuteByDrop(const Node& n, const AndFrame& f, const DropGroup& g, std::size_t i) {
    const int cap = f.cap;
    const Result reply = leaves_[g.Reply(i)].result;
    const Result returned = leaves_[g.returned].result;
    DepthSet premises = reply.premises;
    premises |= returned.premises;
    const Move drop = leaves_[g.Reply(i)].move;
    if (!g.air) {
      return {No(std::min(reply.len + 1, returned.len), premises, reply.pure && returned.pure, drop)};
    }
    premises |= leaves_[g.Recapture(i)].result.premises;
    if (cap <= 0 || (cap == 2 && f.non_drops > 0)) {
      return {No(cap, premises, false, drop)};
    }
    AllOf all;
    for (std::size_t j = f.base; j < f.base + f.non_drops; ++j) {
      const std::size_t shorter = LeafFor(n, f, Kind::kReply, leaves_[j].move, cap - 3);
      const Result& r = leaves_[shorter].result;
      if (r.IsNo()) {
        premises |= r.premises;
        return {No(cap, premises, false, drop)};
      }
      if (!r.IsYes()) {
        all.Add(PickLeaf(shorter));
      }
    }
    if (all.Count() > 0) {
      return {std::nullopt, all.Finish()};
    }
    const std::size_t longer = LeafFor(n, f, Kind::kReply, drop, cap + 1);
    const Result& r = leaves_[longer].result;
    if (r.IsNo()) {
      premises |= r.premises;
      return {No(cap, premises, false, drop)};
    }
    return r.IsYes() ? Step{} : Step{std::nullopt, PickLeaf(longer)};
  }

  /// 残る合が全て無駄合と言えるように、合以外の応手の最長が、升ごとの `need` 手以上あることを確かめる。
  Step CheckBase(const Node& n, const AndFrame& f, std::array<int, kMaxGroups>& need, int len, DepthSet premises) {
    while (true) {
      const int base = std::min(*std::max_element(need.begin(), need.end()), f.cap);
      if (base <= 0 || (base <= 2 && f.non_drops > 0)) {
        return {Yes(len, MOVE_NONE, premises)};
      }
      AnyOf any;
      for (std::size_t i = f.base; i < f.base + f.non_drops; ++i) {
        const std::size_t shorter = LeafFor(n, f, Kind::kReply, leaves_[i].move, base - 3);
        const Result& r = leaves_[shorter].result;
        if (r.IsNo()) {
          premises |= r.premises;
          return {Yes(len, MOVE_NONE, premises)};
        }
        if (!r.IsYes()) {
          any.Add(PickLeaf(shorter, /*negated=*/true));
        }
      }
      // 返却局面がもっと短く詰めば、求める手数も短くなる。
      bool lowered = false;
      bool stuck = false;
      for (std::size_t gi = 0; gi < f.group_count && !stuck; ++gi) {
        if (need[gi] < base) {
          continue;
        }
        if (need[gi] == kMaxLen) {
          stuck = true;
          break;
        }
        const std::size_t j = LeafFor(n, f, Kind::kReturned, leaves_[f.groups[gi].returned].move, base - 2);
        const Result& r = leaves_[j].result;
        if (r.IsYes()) {
          need[gi] = std::max(r.len, 1);
          premises |= r.premises;
          lowered = true;
        } else if (r.IsNo()) {
          stuck = true;
        } else {
          any.Add(PickLeaf(j));
        }
      }
      if (lowered && !stuck && *std::max_element(need.begin(), need.end()) < base) {
        continue;
      }
      return any.Count() > 0 ? Step{std::nullopt, any.Finish()} : Step{};
    }
  }

  /// 規則の定義どおりに、応手の値を求めて決める。
  Step Exact(const Node& n, const std::vector<Move>& moves, const AndFrame& f) {
    DepthSet premises;
    std::optional<std::size_t> pending;
    const auto ask = [&](Kind kind, Move move, int cap) -> std::optional<bool> {
      const std::size_t i = LeafFor(n, f, kind, move, cap);
      const Result& r = leaves_[i].result;
      if (r.IsUnknown()) {
        pending = i;
        return std::nullopt;
      }
      premises |= r.premises;
      return r.IsYes();
    };
    std::vector<RetResp> rs;
    if (!CollectReplies(n, moves, f.cap, ask, rs)) {
      return {std::nullopt, PickLeaf(*pending)};
    }
    const int b = std::min(ReturnRuleBase(rs), f.cap + 2);
    while (true) {
      const auto answer = ReturnRuleWithin(rs, f.cap);
      if (answer.within) {
        return {*answer.within ? Yes(f.cap, MOVE_NONE, premises) : No(f.cap, premises, false)};
      }
      auto& x = rs[answer.ask];
      const auto mate = ask(Kind::kRecapture, x.move, CaptureQuestionLimit(x, b, f.cap));
      if (!mate) {
        return {std::nullopt, PickLeaf(*pending)};
      }
      x.cap_mate = *mate;
      x.cap_unknown = false;
    }
  }

  /// 応手ごとの L と r を、`cap` で打ち切って求める(`RetResp`)。`ask` は問いの答えを返し、空なら求めるのをやめる。
  template <typename AskFn>
  static bool CollectReplies(const Node& n,
                             const std::vector<Move>& moves,
                             int cap,
                             AskFn&& ask,
                             std::vector<RetResp>& rs) {
    // `first` から 2 手ずつ増やし、詰む手数を返す。`cap` 手以内に詰まなければ cap + 2。
    const auto shortest = [&](Kind kind, Move move, int first, int plies) -> std::optional<int> {
      for (int len = first; len <= cap; len += 2) {
        const auto mate = ask(kind, move, len - plies);
        if (!mate) {
          return std::nullopt;
        }
        if (*mate) {
          return len;
        }
      }
      return cap + 2;
    };
    std::array<int, SQ_NB> returned;
    returned.fill(-1);
    rs.reserve(moves.size());
    for (const Move m : moves) {
      RetResp x{m, detail::MayBeRedundantDrop(n, m), false, false, 0, cap + 2};
      const auto l = shortest(Kind::kReply, m, 2, 1);
      if (!l) {
        return false;
      }
      x.L = *l;
      if (x.drop) {
        int delta = 1;
        x.air = ExactSolver::IsAirDrop(n, m, delta);
        x.adjacent = delta == 1;
        x.cap_unknown = x.air;
        int& r = returned[to_sq(m)];
        if (r < 0) {
          const auto found = shortest(Kind::kReturned, m, 0, 0);
          if (!found) {
            return false;
          }
          r = *found;
        }
        x.r = r;
      }
      rs.push_back(x);
    }
    if (ReturnRuleBase(rs) > cap) {
      for (RetResp& x : rs) {
        if (x.air && x.L > cap && x.r > cap) {
          const auto mate = ask(Kind::kReply, x.move, cap + 1);
          if (!mate) {
            return false;
          }
          x.L = *mate ? cap + 2 : cap + 4;
        }
      }
    }
    return true;
  }

  /// 玉方の局面 `n` の問い 1 つを、ほかの問いと切り離して読み切る。読みが尽きれば空。
  std::optional<bool> Answer(Node& n, Kind kind, Move move, int cap) {
    if (cap < 0) {
      return false;
    }
    root_depth_ = n.GetDepth();
    leaves_.clear();
    path_[0] = PathStep{};
    const Result r = Read(n, {move, kind, false, static_cast<std::int16_t>(cap), {}}, kInfinitePnDn, kInfinitePnDn);
    return exhausted_ ? std::nullopt : std::optional{r.IsYes()};
  }

 public:
  /// 値が `v` の玉方の局面 `n` が v - 2 手以内に詰まない理由に使った応手が、無駄合でなく v 手かかると
  /// 確かめられれば返す。確かめられなければ MOVE_NONE。証明で読んだ問いだけで足りることが多いので、
  /// `CollectReturnValues` よりずっと軽い。
  Move ProvenLongestReply(Node& n, const std::vector<Move>& moves, int v) {
    const RetSqDfpnEntry* const e = table_.Find(Identify(n).key);
    const auto refuter =
        std::find_if(moves.begin(), moves.end(), [e](Move m) { return e != nullptr && Move16{e->best} == m; });
    if (refuter == moves.end()) {
      return MOVE_NONE;
    }
    const Move m = *refuter;
    const auto is = [&](bool expected, Kind kind, Move move, int cap) {
      return Answer(n, kind, move, cap) == std::optional{expected};
    };
    if (!is(false, Kind::kReply, m, v - 3)) {
      return MOVE_NONE;
    }
    if (!detail::MayBeRedundantDrop(n, m)) {
      return m;
    }
    // 同じ升の合がどれも v 手以内で、返却局面が v 手以上なら、無効合でない。空中の合は、取って駒を持ったままでも
    // v - 2 手以内に詰まず、空中の合以外の応手が全て v 手より短ければ、除く理由が無い。
    int delta = 1;
    const bool air = ExactSolver::IsAirDrop(n, m, delta);
    const bool holds =
        is(false, Kind::kReturned, m, v - 2) && (!air || is(false, Kind::kRecapture, m, v - 2)) &&
        std::all_of(moves.begin(), moves.end(), [&](Move x) {
          const bool drop = detail::MayBeRedundantDrop(n, x);
          if (drop && to_sq(x) == to_sq(m)) {
            return is(true, Kind::kReply, x, v - 1);
          }
          return !air || (drop && ExactSolver::IsAirDrop(n, x, delta)) || is(true, Kind::kReply, x, v - 3);
        });
    return holds ? m : MOVE_NONE;
  }

  /// 値が `v` の玉方の局面 `n` の応手ごとに、`v` で打ち切った L と r、無駄合の印を決める捕獲の問いの答えを求める。
  /// 読みが尽きれば false。
  bool CollectReturnValues(Node& n, const std::vector<Move>& moves, int v, std::vector<RetResp>& rs) {
    const auto ask = [&](Kind kind, Move move, int cap) { return Answer(n, kind, move, cap); };
    if (!CollectReplies(n, moves, v, ask, rs)) {
      return false;
    }
    const int b = std::min(ReturnRuleBase(rs), v + 2);
    while (const auto index = NextMarkQuestion(rs, b)) {
      RetResp& x = rs[*index];
      const auto mate = ask(Kind::kRecapture, x.move, CaptureQuestionLimit(x, b, v));
      if (!mate) {
        return false;
      }
      x.cap_mate = *mate;
      x.cap_unknown = false;
    }
    return true;
  }

 private:
  RetSqDfpnTable table_;
  const tt::TranspositionTable* tt_{nullptr};
  const tt::LengthBoundTable* bounds_{nullptr};

  Depth root_depth_{0};
  std::array<PathStep, kMaxDepth + 2> path_{};      ///< 今の経路。読みの根から数えた深さを添字とする
  std::array<std::uint8_t, 256> boards_on_path_{};  ///< 盤面の鍵を割った余りごとの、経路の局面の数
  std::vector<Leaf> leaves_;                        ///< 経路の各局面の問い。深い局面ほど後ろに積む
  std::vector<PositionId> children_;

  std::uint64_t reads_{0};
  std::uint64_t read_limit_{0};
  Clock::time_point deadline_{Clock::time_point::max()};
  std::function<Clock::time_point()> now_{Clock::now};
  std::function<bool(std::uint64_t)> stop_check_;
  bool exhausted_{false};
  AnsweredReads answered_{};
};

}  // namespace komori::search::memo_exact

#endif  // KOMORI_SEARCH_PV_RETSQ_DFPN_HPP_

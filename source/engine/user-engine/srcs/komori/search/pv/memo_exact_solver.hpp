#ifndef KOMORI_SEARCH_PV_MEMO_EXACT_SOLVER_HPP_
#define KOMORI_SEARCH_PV_MEMO_EXACT_SOLVER_HPP_

// メモ定義(script/exact_memo_probe.cpp の --rule airsqv と --rule memo)の厳密探索器。手順構築で打合の有効・無効と
// 根の手数を判定するのに使う。探索器は exact_memo_probe.cpp の複製で、規則を変えるときは両方を直す。

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "komori/common/defer.hpp"
#include "komori/search/pv/rule/redundant_interposition.hpp"
#include "komori/shogi/node.hpp"
#include "mate/mate.h"

namespace komori::search::memo_exact {

constexpr int kNoAncDep = 100000;

// 証明が依存した局面(盤面のキー)の bloom。詰みの再利用は、これが今の経路の bloom と重ならないときに限る。
// 64 ビットでは経路の十数局面と偽に重なることが多く、詰みの記録の大半を読み直す。
class Bloom {
 public:
  static constexpr int kWords = 8;
  static Bloom Of(Key k) {
    Bloom b;
    const auto i = static_cast<unsigned>((k ^ (k >> 17)) & (64U * kWords - 1));
    b.w_[i / 64] = 1ULL << (i % 64);
    return b;
  }
  Bloom& operator|=(const Bloom& o) {
    for (int i = 0; i < kWords; ++i) {
      w_[i] |= o.w_[i];
    }
    return *this;
  }
  friend Bloom operator|(Bloom a, const Bloom& b) { return a |= b; }
  bool Intersects(const Bloom& o) const {
    std::uint64_t x = 0;
    for (int i = 0; i < kWords; ++i) {
      x |= w_[i] & o.w_[i];
    }
    return x != 0;
  }

 private:
  std::array<std::uint64_t, kWords> w_{};
};

struct TtKey {
  Key board_key;
  std::uint32_t b_hand;
  std::uint32_t w_hand;
  std::uint8_t stm;
  std::uint8_t or_color;

  bool operator==(const TtKey& o) const {
    return board_key == o.board_key && b_hand == o.b_hand && w_hand == o.w_hand && stm == o.stm &&
           or_color == o.or_color;
  }
};

struct TtKeyHash {
  std::size_t operator()(const TtKey& k) const noexcept {
    std::uint64_t h = k.board_key;
    h ^= static_cast<std::uint64_t>(k.b_hand) * 0x9e3779b97f4a7c15ULL;
    h ^= (static_cast<std::uint64_t>(k.w_hand) << 21) * 0xbf58476d1ce4e5b9ULL;
    h ^= static_cast<std::uint64_t>((k.stm << 4) | (k.or_color << 2) | 1) * 0x94d049bb133111ebULL;
    return static_cast<std::size_t>(h);
  }
};

// 詰みの項目は2割ほどなので、bloom は項目に持たず ExactSolver::yes_blooms_ に置く。
struct TtEntry {
  int max_no{-1};
  int min_yes{1000};
  Move best_move{MOVE_NONE};
  std::uint32_t yes_bloom{0};
};

inline std::vector<Move> LegalMovesOrdered(Node& n) {
  const bool attack = n.GetNodeType() == NodeType::kOrNode;
  std::vector<std::pair<int, Move>> scored;
  scored.reserve(36);
  const Square ksq = n.AndKingSquare();
  if (attack) {
    for (const auto& ext : MoveList<CHECKS_ALL>(n.Pos())) {
      const Move m = ext.move;
      if (!n.Pos().legal(m)) {
        continue;
      }
      int score = 0;
      if (!is_drop(m) && n.Pos().capture(m)) {
        score -= 400;
      }
      if (is_promote(m)) {
        score -= 200;
      }
      score += search::detail::SquareDistance(ksq, to_sq(m)) * 20;
      if (is_drop(m)) {
        score += 30;
      }
      scored.emplace_back(score, m);
    }
  } else {
    for (const auto& ext : MoveList<LEGAL_ALL>(n.Pos())) {
      const Move m = ext.move;
      int score = 0;
      if (!is_drop(m) && from_sq(m) == ksq) {
        score -= 500;
        if (n.Pos().capture(m)) {
          score -= 200;
        }
      } else if (!is_drop(m) && n.Pos().capture(m)) {
        score -= 400;
      } else if (!is_drop(m)) {
        score -= 100;
      } else {
        score += 100 + search::detail::SquareDistance(ksq, to_sq(m)) * 30;
      }
      scored.emplace_back(score, m);
    }
  }
  std::stable_sort(scored.begin(), scored.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  std::vector<Move> out;
  out.reserve(scored.size());
  for (const auto& p : scored) {
    out.push_back(p.second);
  }
  return out;
}

/// 合駒を取り返した局面から合駒を除いた局面(P_return)を、独立の局面として持つ。
struct ReturnPosition {
  std::unique_ptr<Position> pos{std::make_unique<Position>()};
  std::unique_ptr<StateInfo> st{std::make_unique<StateInfo>()};
  std::atomic_uint64_t nodes{0};
  std::unique_ptr<Node> node;

  ReturnPosition(Node& n, PieceType pt) { Reset(n, pt); }

  /// 別の返却局面に置き換える。`node` は手を進めていない状態で呼ぶ。
  void Reset(Node& n, PieceType pt) {
    assert(!node || node->MovesFromStart().empty());
    n.Pos().steal_hand(pt);
    const std::string sfen = n.Pos().sfen();
    n.Pos().give_hand(pt);
    pos->set(sfen, st.get(), nullptr);
    pos->set_nodes(&nodes);
    // Node の作り直しは重いので、攻方が同じなら今の Node を使う(ExactSolver::ReturnAt)。
    if (!node || node->OrColor() != ~pos->side_to_move()) {
      node = std::make_unique<Node>(*pos, NodeType::kAndNode);
    }
  }
};

/// kAirSqValid は同じ升の無効合へ有効合の手数をそろえ、空中の合を無駄合にしうる規則。
/// kMemo はそれを使わない旧規則で、kAirSqValid の根の判定が予算内で終わらないとき、手数の目安と表示に使う。
enum class Rule { kMemo, kAirSqValid };

class ExactSolver {
 public:
  using Clock = std::chrono::steady_clock;

  ExactSolver(std::uint64_t budget, Clock::time_point deadline, Rule rule = Rule::kAirSqValid) : rule_{rule} {
    ResetBudget(budget, deadline);
  }
  ExactSolver(ExactSolver&&) = default;
  ExactSolver& operator=(ExactSolver&&) = default;
  // 表が数百万件になると解放だけで秒単位かかるので、1件ずつ消して進捗表示を止めない。
  ~ExactSolver() {
    if (progress_) {
      EraseWithProgress(tt_);
      EraseWithProgress(inv_tt_);
    }
  }

  /// 規則を変えて読み直す。TT と捕獲の詰みの地平は規則ごとに違うので捨て、読みの上限も最初から数える。
  void SwitchRule(Rule rule) {
    tt_ = {};
    yes_blooms_ = {};
    inv_tt_ = {};
    rule_ = rule;
    capture_mate_horizon_ = 0;
    cutoffs_ = 0;
    ResetBudget(budget_, deadline_);
  }

  bool Exhausted() const { return exhausted_; }
  std::uint64_t TotalReads() const { return total_reads_; }
  /// TT の領域の概算。node(次の node への指しと key と値を malloc の 16 byte 境界へ丸めた値)と bucket を数える。
  std::uint64_t TableBytes() const {
    constexpr std::size_t kNodeBytes = (sizeof(void*) + sizeof(std::pair<const TtKey, TtEntry>) + 8 + 15) / 16 * 16;
    constexpr std::size_t kInvNodeBytes =
        (sizeof(void*) + sizeof(std::pair<const InvKey, InvEntry>) + 8 + 15) / 16 * 16;
    return tt_.size() * kNodeBytes + tt_.bucket_count() * sizeof(void*) + yes_blooms_.capacity() * sizeof(Bloom) +
           inv_tt_.size() * kInvNodeBytes + inv_tt_.bucket_count() * sizeof(void*);
  }
  /// TT の領域の上限。読みの上限と同じく、超えると読みを打ち切る(`Exhausted()`)。
  void SetTableByteLimit(std::uint64_t limit) { table_byte_limit_ = limit; }
  /// 返却局面の入れ子を打ち切った回数。0 でなければ不詰の結果は読み切りでない。
  std::uint64_t Cutoffs() const { return cutoffs_; }
  /// 予算切れで -2 を返した Shortest で、手数が下回らないと分かった値(cap - 2 までは詰まなかった)。
  int ShortestFloor() const { return shortest_floor_; }
  void AddBaseBloom(Key bk) {
    base_bloom_ |= BitOf(bk);
    path_bloom_ = base_bloom_;
  }
  /// 1読みごとに呼ぶ。時計の確認の間引きは呼び出し側が行う。読みの途中でも進捗表示を止めないために使う。
  void SetProgress(std::function<void()> progress) { progress_ = std::move(progress); }
  /// 4096読みごとに呼ぶ停止判定。true を返したら読みの上限と同じく `Exhausted()` で打ち切る。
  void SetStopCheck(std::function<bool(std::uint64_t)> stop_check) { stop_check_ = std::move(stop_check); }
  void ResetBudget(std::uint64_t b, Clock::time_point deadline) {
    budget_ = b;
    reads_ = 0;
    exhausted_ = false;
    path_bloom_ = base_bloom_;
    deadline_ = deadline;
  }

  struct WithinResult {
    bool ok;
    int min_anc;
    Move best{MOVE_NONE};
    Bloom bloom;
  };

  static Bloom BitOf(Key bk) { return Bloom::Of(bk); }

  WithinResult Within(Node& n, int cap, int ret_depth = 0) {
    SetDefaultHorizon(n, cap);
    ++total_reads_;
    ++reads_;
    // 表の領域は 256 読みごとに見る。その間に足す局面は読み 1 回につき数件で、上限を超える量は数十 KiB にとどまる。
    if (reads_ > budget_ ||
        ((reads_ & 4095) == 0 && (Clock::now() > deadline_ || (stop_check_ && stop_check_(total_reads_)))) ||
        ((reads_ & 255) == 1 && TableBytes() >= table_byte_limit_)) {
      exhausted_ = true;
      return kExhausted;
    }
    if (progress_) {
      progress_();
    }
    if (ret_depth > 8) {
      // 返却局面の入れ子の打ち切りは「不明」。この結果に依る不詰を TT に保存しない。
      ++cutoffs_;
      return kExhausted;
    }
    const std::uint64_t cut0 = cutoffs_;
    if (const auto rep = n.RepetitionStartOrInferior()) {
      return {false, static_cast<int>(*rep), MOVE_NONE, {}};
    }
    if (cap < 0) {
      return {false, kNoAncDep, MOVE_NONE, {}};
    }

    const Bloom self_bit = BitOf(n.BoardKey());
    const bool attack = n.GetNodeType() == NodeType::kOrNode;
    if (attack) {
      if (cap == 0) {
        return {false, kNoAncDep, MOVE_NONE, {}};
      }
      if (const auto mate1 = TryMate1(n, self_bit)) {
        return *mate1;
      }
    }

    const TtKey key = MakeKey(n);
    auto it = tt_.find(key);
    if (it != tt_.end()) {
      if (cap <= it->second.max_no) {
        return {false, kNoAncDep, MOVE_NONE, {}};
      }
      if (cap >= it->second.min_yes && !yes_blooms_[it->second.yes_bloom].Intersects(path_bloom_)) {
        return {true, kNoAncDep, it->second.best_move, yes_blooms_[it->second.yes_bloom]};
      }
    }

    const auto moves = LegalMovesOrdered(n);
    if (moves.empty()) {
      const bool mated = !attack && n.Pos().in_check();
      return {mated, kNoAncDep, MOVE_NONE, self_bit};
    }

    const Bloom saved_bloom = path_bloom_;
    path_bloom_ |= self_bit;
    const auto restore_bloom = Defer([&] { path_bloom_ = saved_bloom; });

    const Frame f{key, self_bit, cut0, static_cast<int>(n.GetDepth()), cap, ret_depth};
    if (attack) {
      const Move hint = (it != tt_.end()) ? it->second.best_move : MOVE_NONE;
      return WithinOr(n, moves, hint, f);
    }
    return rule_ == Rule::kMemo ? WithinMemoAnd(n, moves, f) : WithinAnd(n, moves, f);
  }

  /// 最短手数。上限まで詰まなければ -1、予算切れなら -2。
  int Shortest(Node& n, int max_cap, int ret_depth = 0) {
    SetDefaultHorizon(n, max_cap);
    const int start = n.GetNodeType() == NodeType::kOrNode ? 1 : 0;
    for (int cap = start; cap <= max_cap; cap += 2) {
      const auto res = Within(n, cap, ret_depth);
      if (exhausted_) {
        shortest_floor_ = cap;
        return -2;
      }
      if (res.ok) {
        return cap;
      }
    }
    return -1;
  }

  /// `len` 手で詰む手順をたどり、玉方の局面だけ airsqv の規則(同じ升のそろえ方と空中の合)で数え直して、
  /// どの攻方の手を選んでも手数が延びるか。玉方は最も長い応手だけをたどり、その下は今の規則の値のまま数える。
  /// 最善手の手順を数え切れなければ nullopt。ほかの手を調べる途中で予算が切れれば、最善手の結果を返す。
  std::optional<bool> LineLengthensUnderAirSq(Node& n, int len) {
    if (len <= 0) {
      return false;
    }
    if (n.GetNodeType() == NodeType::kOrNode) {
      const auto r = Within(n, len);
      if (exhausted_) {
        return std::nullopt;
      }
      if (!r.ok || r.best == MOVE_NONE) {
        return false;
      }
      auto moves = LegalMovesOrdered(n);
      std::stable_partition(moves.begin(), moves.end(), [&](Move m) { return m == r.best; });
      for (const Move m : moves) {
        const bool first = m == r.best;
        const auto scope = n.DoMoveScoped(m);
        const auto child = Within(n, len - 1);
        if (exhausted_) {
          return first ? std::nullopt : std::optional<bool>{true};
        }
        if (!child.ok) {
          continue;
        }
        const auto longer = LineLengthensUnderAirSq(n, len - 1);
        if (!longer) {
          return first ? std::nullopt : std::optional<bool>{true};
        }
        if (!*longer) {
          return false;
        }
      }
      return true;
    }
    std::vector<RespInfo> infos;
    int min_anc = kNoAncDep;
    Bloom bl;
    if (!ClassifyAnd(n, len, 0, infos, min_anc, bl)) {
      return exhausted_ ? std::nullopt : std::optional<bool>{true};
    }
    int value = 0;
    Move next = MOVE_NONE;
    for (const auto& r : infos) {
      if (r.futile) {
        continue;
      }
      if (r.L < 0 || r.L > len) {
        return true;
      }
      if (r.L > value) {
        value = r.L;
        next = r.move;
      }
    }
    if (next == MOVE_NONE) {
      return false;
    }
    const auto scope = n.DoMoveScoped(next);
    return LineLengthensUnderAirSq(n, value - 1);
  }

  /// 攻方の局面で `cap` 手以内に詰む手を、指し手の順にすべて返す。予算が切れたら、それまでに見つけた手を返す。
  std::vector<Move> MovesWithin(Node& n, int cap) {
    std::vector<Move> found;
    if (n.GetNodeType() != NodeType::kOrNode) {
      return found;
    }
    SetDefaultHorizon(n, cap);
    const Bloom saved_bloom = path_bloom_;
    path_bloom_ |= BitOf(n.BoardKey());
    const auto restore_bloom = Defer([&] { path_bloom_ = saved_bloom; });
    for (const Move m : LegalMovesOrdered(n)) {
      if (n.RepetitionStartOrInferiorAfter(m)) {
        continue;
      }
      const auto scope = n.DoMoveScoped(m);
      const bool ok = Within(n, cap - 1).ok;
      if (exhausted_) {
        break;
      }
      if (ok) {
        found.push_back(m);
      }
    }
    return found;
  }

  /// `cap` 手以内に詰む玉方の局面の、airsqv で無駄合になる応手。読み切れないか詰まなければ nullopt。
  std::optional<std::vector<Move>> FutileReplies(Node& n, int cap) {
    SetDefaultHorizon(n, cap);
    std::vector<RespInfo> infos;
    int min_anc = kNoAncDep;
    Bloom bl;
    if (!ClassifyAnd(n, cap, 0, infos, min_anc, bl) || exhausted_ || cutoffs_ != 0) {
      return std::nullopt;
    }
    std::vector<Move> futile;
    for (const auto& r : infos) {
      if (r.futile) {
        futile.push_back(r.move);
      }
    }
    return futile;
  }

  // 空中の合: 玉から2升以上離れ、玉方の利きが無い升の打合。
  static bool IsAirDrop(const Node& n, Move d, int& delta) {
    delta = std::max(1, detail::InterpositionDistanceFromKing(n, d).value_or(1));
    return delta >= 2 && !detail::HasUnpinnedDefenderEffectTo(n, to_sq(d));
  }

  /// 無効合の判定で T(P) を探す地平(根からの手数)。kMemo の既定の 0 では T(P) を L(d)-2 手までしか探さない。
  /// kAirSqValid の既定は最初に読む局面の上限までで、exact_memo_probe.cpp の既定(--max-cap)に合わせる。
  void SetCaptureMateHorizon(int horizon) { capture_mate_horizon_ = horizon; }

  /// 取った局面 `p` から取り駒を返した局面 `returned` の最短手数。地平は `p` の深さから数える。
  int ShortestReturned(const Node& p, Node& returned, int max_cap, int ret_depth) {
    const ReturnDepthScope depth_scope{*this, p};
    return Shortest(returned, max_cap, ret_depth);
  }

  // 定義は T(P) に上限を置かない。最短の続きに捕獲が無い合(T(P) > L(d)-2)も無効合になりうるので、
  // L(d)-2 ではなく根からの地平まで探し、それを超える捕獲は詰まないとみなす。地平を局面ごとの固定の手数に
  // すると、T(P) の探索の中の合でまた同じ手数を読み、入れ子が際限なく深くなる。
  bool IsDropInvalidGeneral(Node& n, Move d, int max_l_cap, int& min_anc, int ret_depth = 0) {
    if (ret_depth > 8) {
      ++cutoffs_;
      return false;
    }
    const auto d_scope = n.DoMoveScoped(d);
    const int tp_cap = std::max(max_l_cap - 2, capture_mate_horizon_ - EffectiveDepth(n));
    // 同じ AND 局面は cap を変えて何度も分類し直すので、同じ合の判定を繰り返す。経路に依らない結果だけを残し、
    // TT の詰みと同じく、依存した局面(bloom)が今の経路と重なれば計算し直す。
    const InvKey ikey{MakeKey(n), tp_cap, EffectiveDepth(n), ret_depth};
    if (const auto it = inv_tt_.find(ikey); it != inv_tt_.end() && !it->second.path_bloom.Intersects(path_bloom_)) {
      inv_dep_path_ |= it->second.path_bloom;
      return it->second.inv;
    }
    const Bloom saved_path = std::exchange(inv_dep_path_, Bloom{});
    const std::uint64_t cut0 = cutoffs_;
    bool path_free = true;
    const bool inv = DropInvalidAfter(n, to_sq(d), move_dropped_piece(d), tp_cap, min_anc, ret_depth, path_free);
    if (!exhausted_ && path_free && cutoffs_ == cut0) {
      inv_tt_.emplace(ikey, InvEntry{inv, inv_dep_path_});
    }
    inv_dep_path_ |= saved_path;
    return inv;
  }

 private:
  static constexpr WithinResult kExhausted{false, 0, MOVE_NONE, {}};

  // IsDropInvalidGeneral の本体。n は合を打った局面。path_free は結果が今の経路の千日手に依らないか。
  bool DropInvalidAfter(Node& n, Square sq, PieceType pt, int tp_cap, int& min_anc, int ret_depth, bool& path_free) {
    std::vector<Move> captures;
    for (const auto& ext : MoveList<CHECKS_ALL>(n.Pos())) {
      const Move x = ext.move;
      if (is_drop(x) || to_sq(x) != sq || !n.Pos().legal(x)) {
        continue;
      }
      if (const auto rep = n.RepetitionStartOrInferiorAfter(x)) {
        min_anc = std::min(min_anc, static_cast<int>(*rep));
        path_free = false;
        continue;
      }
      inv_dep_path_ |= BitOf(n.BoardKeyAfter(x));
      captures.push_back(x);
    }
    // 捕獲ごとに T(P) を求めると詰まない捕獲を上限まで読むので、手数ごとに全捕獲を調べ、最短の捕獲で止める。
    for (int tp = 0; tp <= tp_cap && !captures.empty(); tp += 2) {
      bool found = false;
      for (const Move x : captures) {
        const auto x_scope = n.DoMoveScoped(x);
        const auto r = Within(n, tp, ret_depth);
        if (exhausted_) {
          return false;
        }
        if (!r.ok) {
          path_free = path_free && r.min_anc >= static_cast<int>(n.GetDepth());
          continue;
        }
        inv_dep_path_ |= r.bloom;
        found = true;
        ReturnPosition& ret = ReturnAt(n, pt, ret_depth);
        const Bloom sub_saved = std::exchange(path_bloom_, Bloom{});
        // 返却局面の探索は今の経路を持たないので、その中の判定が依存した局面は経路と比べない。
        const Bloom dep_saved = inv_dep_path_;
        const ReturnDepthScope depth_scope{*this, n};
        const int tret = Shortest(*ret.node, tp, ret_depth + 1);
        path_bloom_ = sub_saved;
        inv_dep_path_ = dep_saved;
        if (exhausted_) {
          return false;
        }
        if (tret == tp) {
          return true;
        }
      }
      if (found) {
        return false;
      }
    }
    return false;
  }

  struct InvKey {
    TtKey key;
    int tp_cap;
    int eff_depth;
    int ret_depth;
    bool operator==(const InvKey& o) const {
      return key == o.key && tp_cap == o.tp_cap && eff_depth == o.eff_depth && ret_depth == o.ret_depth;
    }
  };
  struct InvKeyHash {
    std::size_t operator()(const InvKey& k) const noexcept {
      return TtKeyHash{}(k.key) ^ (static_cast<std::size_t>(k.tp_cap) * 0x9e3779b97f4a7c15ULL) ^
             (static_cast<std::size_t>(k.eff_depth << 4 | k.ret_depth) * 0xbf58476d1ce4e5b9ULL);
    }
  };
  struct InvEntry {
    bool inv;
    Bloom path_bloom;
  };

  // 返却局面の Node は作るたびに千日手の履歴表(約 2 MB)を初期化して重いので、入れ子の深さごとに使い回す。
  // ret_depth の読みで作る返却局面は ret_depth + 1 で読むので、同じ深さの返却局面は同時に使われない。
  ReturnPosition& ReturnAt(Node& n, PieceType pt, int ret_depth) {
    const auto i = static_cast<std::size_t>(ret_depth);
    if (return_pool_.size() <= i) {
      return_pool_.resize(i + 1);
    }
    auto& ret = return_pool_[i];
    if (ret) {
      ret->Reset(n, pt);
    } else {
      ret = std::make_unique<ReturnPosition>(n, pt);
    }
    return *ret;
  }

  // 返却局面は深さ 0 の新しい Node なので、地平は取った局面 P の深さから数える。
  struct ReturnDepthScope {
    ReturnDepthScope(ExactSolver& s, const Node& p) : solver{s}, saved{s.depth_offset_} {
      solver.depth_offset_ = solver.EffectiveDepth(p);
    }
    ~ReturnDepthScope() { solver.depth_offset_ = saved; }
    ReturnDepthScope(const ReturnDepthScope&) = delete;
    ReturnDepthScope& operator=(const ReturnDepthScope&) = delete;
    ExactSolver& solver;
    int saved;
  };
  int EffectiveDepth(const Node& n) const { return static_cast<int>(n.GetDepth()) + depth_offset_; }

  // kAirSqValid の同じ升の判定は、L(d)-2 手より先に捕獲の詰みがある無効合を有効合と誤ると、手数が 2 手延びる
  // (short1000 rank 36)。表の結果が地平に依るので、地平は最初の読みで決めて変えない。
  void SetDefaultHorizon(const Node& n, int cap) {
    if (capture_mate_horizon_ == 0 && rule_ == Rule::kAirSqValid) {
      capture_mate_horizon_ = EffectiveDepth(n) + cap;
    }
  }

  struct Frame {
    TtKey key;
    Bloom self_bit;
    std::uint64_t cut0;
    int cur_depth;
    int cap;
    int ret_depth;
  };

  std::optional<WithinResult> TryMate1(Node& n, const Bloom& self_bit) {
    if (n.Pos().in_check()) {
      return std::nullopt;
    }
    const Move m1 = Mate::mate_1ply(n.Pos());
    if (m1 == MOVE_NONE || !n.Pos().template pseudo_legal_s<true>(m1) || !n.Pos().legal(m1) ||
        !n.Pos().gives_check(m1) || n.RepetitionStartOrInferiorAfter(m1)) {
      return std::nullopt;
    }
    const Bloom bl = self_bit | BitOf(n.BoardKeyAfter(m1));
    StoreYes(MakeKey(n), 1, m1, bl);
    return WithinResult{true, kNoAncDep, m1, bl};
  }

  WithinResult Yes(const Frame& f, Move m, const Bloom& bloom) {
    StoreYes(f.key, f.cap, m, bloom);
    return {true, kNoAncDep, m, bloom};
  }

  WithinResult No(const Frame& f, int min_anc, Move m) {
    if (min_anc >= f.cur_depth && cutoffs_ == f.cut0) {
      StoreNo(f.key, f.cap);
    }
    return {false, min_anc, m, {}};
  }

  WithinResult WithinOr(Node& n, const std::vector<Move>& moves, Move hint, const Frame& f) {
    int min_anc = kNoAncDep;
    auto ordered = moves;
    if (hint != MOVE_NONE) {
      auto hit = std::find(ordered.begin(), ordered.end(), hint);
      if (hit != ordered.end() && hit != ordered.begin()) {
        std::rotate(ordered.begin(), hit, hit + 1);
      }
    }
    for (const Move m : ordered) {
      if (const auto rep = n.RepetitionStartOrInferiorAfter(m)) {
        min_anc = std::min(min_anc, static_cast<int>(*rep));
        continue;
      }
      const auto scope = n.DoMoveScoped(m);
      const auto child = Within(n, f.cap - 1, f.ret_depth);
      if (exhausted_) {
        return kExhausted;
      }
      if (child.ok) {
        return Yes(f, m, f.self_bit | child.bloom);
      }
      min_anc = std::min(min_anc, child.min_anc);
    }
    return No(f, min_anc, MOVE_NONE);
  }

  // 旧メモ定義(script/exact_memo_probe.cpp の --rule memo)の AND 局面。
  WithinResult WithinMemoAnd(Node& n, const std::vector<Move>& moves, const Frame& f) {
    const int cap = f.cap;
    int min_anc = kNoAncDep;
    Bloom union_bl = f.self_bit;
    std::vector<Move> drop_blocks;
    std::vector<Move> non_drops;
    for (const Move e : moves) {
      (is_drop(e) && IsInterposition(n, e) ? drop_blocks : non_drops).push_back(e);
    }

    if (cap == 0 && !non_drops.empty()) {
      return No(f, kNoAncDep, non_drops.front());
    }

    for (const Move e : non_drops) {
      const auto scope = n.DoMoveScoped(e);
      const auto child = Within(n, cap - 1, f.ret_depth);
      if (exhausted_) {
        return kExhausted;
      }
      min_anc = std::min(min_anc, child.min_anc);
      if (!child.ok) {
        return No(f, child.min_anc, e);
      }
      union_bl |= child.bloom;
    }

    if (drop_blocks.empty()) {
      return Yes(f, moves.front(), union_bl);
    }

    std::optional<bool> non_drop_reaches_cap;
    if (cap == 0) {
      non_drop_reaches_cap = true;
    }
    auto non_drop_reaches = [&] {
      if (!non_drop_reaches_cap) {
        const bool reaches = NonDropReachesCap(n, non_drops, f, min_anc);
        if (exhausted_) {
          return false;
        }
        non_drop_reaches_cap = reaches;
      }
      return *non_drop_reaches_cap;
    };

    std::array<bool, SQ_NB> sq_covered{};
    std::array<bool, SQ_NB> sq_tried{};
    for (const Move d : drop_blocks) {
      const Square sq = to_sq(d);
      if (sq_tried[sq]) {
        continue;
      }
      sq_tried[sq] = true;
      if (non_drop_reaches() && RecaptureCovers(n, d, f, union_bl)) {
        sq_covered[sq] = true;
      }
      if (exhausted_) {
        return kExhausted;
      }
    }

    std::vector<Move> long_drops;
    std::vector<Move> short_drops;
    for (const Move d : drop_blocks) {
      if (sq_covered[to_sq(d)]) {
        continue;
      }
      if (cap == 0) {
        long_drops.push_back(d);
        continue;
      }
      const auto scope = n.DoMoveScoped(d);
      const auto child = Within(n, cap - 1, f.ret_depth);
      if (exhausted_) {
        return kExhausted;
      }
      min_anc = std::min(min_anc, child.min_anc);
      if (child.ok) {
        short_drops.push_back(d);
        union_bl |= child.bloom;
      } else {
        long_drops.push_back(d);
      }
    }

    if (long_drops.empty()) {
      return Yes(f, moves.front(), union_bl);
    }

    for (const Move d : long_drops) {
      if (!LongDropIsInvalid(n, d, f, min_anc, union_bl)) {
        return exhausted_ ? kExhausted : No(f, min_anc, d);
      }
    }

    if (cap == 0) {
      return Yes(f, MOVE_NONE, union_bl);
    }

    bool has_m_eq_cap = non_drop_reaches();
    if (!exhausted_ && !has_m_eq_cap) {
      has_m_eq_cap = ShortDropReachesCap(n, short_drops, f, min_anc);
    }
    if (exhausted_) {
      return kExhausted;
    }
    if (has_m_eq_cap) {
      return Yes(f, moves.front(), union_bl);
    }
    return No(f, min_anc, long_drops.front());
  }

  /// 合駒以外の受けのうち、ちょうど cap 手かかるものがあるか。
  bool NonDropReachesCap(Node& n, const std::vector<Move>& non_drops, const Frame& f, int& min_anc) {
    for (const Move e : non_drops) {
      if (f.cap == 2) {
        return true;
      }
      const auto scope = n.DoMoveScoped(e);
      const auto shorter = Within(n, f.cap - 3, f.ret_depth);
      if (exhausted_) {
        return false;
      }
      min_anc = std::min(min_anc, shorter.min_anc);
      if (!shorter.ok) {
        return true;
      }
    }
    return false;
  }

  /// 合駒 d を取り返したあとの返却局面が cap 手以内に詰むか。
  bool RecaptureCovers(Node& n, Move d, const Frame& f, Bloom& union_bl) {
    const Square sq = to_sq(d);
    const PieceType pt = move_dropped_piece(d);
    const auto d_scope = n.DoMoveScoped(d);
    for (const auto& cext : MoveList<CHECKS_ALL>(n.Pos())) {
      const Move x = cext.move;
      if (is_drop(x) || to_sq(x) != sq || !n.Pos().legal(x) || n.RepetitionStartOrInferiorAfter(x)) {
        continue;
      }
      const auto x_scope = n.DoMoveScoped(x);
      ReturnPosition& ret = ReturnAt(n, pt, f.ret_depth);
      const Bloom sub_saved = path_bloom_;
      path_bloom_ = Bloom{};
      const ReturnDepthScope depth_scope{*this, n};
      const auto ret_res = Within(*ret.node, f.cap, f.ret_depth + 1);
      path_bloom_ = sub_saved;
      if (exhausted_) {
        return false;
      }
      if (ret_res.ok) {
        union_bl |= ret_res.bloom;
        return true;
      }
    }
    return false;
  }

  /// cap 手で詰まない合駒 d が、cap+2 手以内に詰み、かつ無駄合か。
  bool LongDropIsInvalid(Node& n, Move d, const Frame& f, int& min_anc, Bloom& union_bl) {
    {
      const auto scope = n.DoMoveScoped(d);
      const auto child_plus2 = Within(n, f.cap + 1, f.ret_depth);
      if (exhausted_) {
        return false;
      }
      min_anc = std::min(min_anc, child_plus2.min_anc);
      if (!child_plus2.ok) {
        return false;
      }
      union_bl |= child_plus2.bloom;
    }
    int dep_inv = kNoAncDep;
    const bool inv = IsDropInvalidGeneral(n, d, f.cap + 2, dep_inv, f.ret_depth);
    if (exhausted_) {
      return false;
    }
    min_anc = std::min(min_anc, dep_inv);
    return inv;
  }

  /// cap 手以内に詰む合駒のうち、ちょうど cap 手かかる有効な合駒があるか。
  bool ShortDropReachesCap(Node& n, const std::vector<Move>& short_drops, const Frame& f, int& min_anc) {
    for (const Move d : short_drops) {
      bool reaches_cap = (f.cap == 2);
      if (!reaches_cap) {
        const auto scope = n.DoMoveScoped(d);
        const auto shorter = Within(n, f.cap - 3, f.ret_depth);
        if (exhausted_) {
          return false;
        }
        min_anc = std::min(min_anc, shorter.min_anc);
        reaches_cap = !shorter.ok;
      }
      if (!reaches_cap) {
        continue;
      }
      int dep_inv = kNoAncDep;
      const bool inv = IsDropInvalidGeneral(n, d, f.cap + 2, dep_inv, f.ret_depth);
      if (exhausted_) {
        return false;
      }
      min_anc = std::min(min_anc, dep_inv);
      if (!inv) {
        return true;
      }
    }
    return false;
  }

  struct RespInfo {
    Move move{MOVE_NONE};
    bool block{false};
    int delta{1};
    int L{-1};
    bool cand{false};
    bool futile{false};
    bool air{false};
  };

  // n で e を指した後の L = 1 + T を [2, hi] で求める。hi を超えれば -1、打ち切りなら -2。
  int ExactL(Node& n, Move e, int hi, int ret_depth, int& min_anc, Bloom& bl) {
    const auto scope = n.DoMoveScoped(e);
    for (int l = 2; l <= hi; l += 2) {
      const auto r = Within(n, l - 1, ret_depth);
      if (exhausted_) {
        return -2;
      }
      min_anc = std::min(min_anc, r.min_anc);
      if (r.ok) {
        bl |= r.bloom;
        return l;
      }
    }
    return -1;
  }

  // 全応手の L と無駄合を求める。L は cap + 2 まで求め、超えた合は L = -1(長い)とする。無駄合でない応手に
  // L < 0 か L > cap があれば値は cap を超える。M と A はどちらも cap 以下でなければ値が cap を超えるので、
  // 無駄合のしきい値は cap + 2 以下になり、L を cap + 2 より先まで求める必要は無い。
  bool ClassifyAnd(Node& n, int cap, int ret_depth, std::vector<RespInfo>& out, int& min_anc, Bloom& bl) {
    out.clear();
    for (const Move e : LegalMovesOrdered(n)) {
      RespInfo r;
      r.move = e;
      r.block = is_drop(e) && IsInterposition(n, e);
      if (r.block) {
        r.air = IsAirDrop(n, e, r.delta);
      }
      r.L = ExactL(n, e, r.block ? cap + 2 : cap, ret_depth, min_anc, bl);
      if (r.L == -2 || (r.L < 0 && !r.block)) {
        return false;
      }
      out.push_back(r);
    }
    // 升に無効合があれば長い合も有効合なら升の L に下げるので、長い合の判定も要る。
    for (auto& r : out) {
      if (!r.block) {
        continue;
      }
      int dep = kNoAncDep;
      r.cand = IsDropInvalidGeneral(n, r.move, r.L < 0 ? cap + 2 : r.L, dep, ret_depth);
      if (exhausted_) {
        return false;
      }
      min_anc = std::min(min_anc, dep);
    }
    std::array<int, SQ_NB> sq_l;
    sq_l.fill(-1);
    for (const auto& r : out) {
      const Square sq = to_sq(r.move);
      if (r.block && r.cand && r.L >= 0 && (sq_l[sq] < 0 || r.L < sq_l[sq])) {
        sq_l[sq] = r.L;
      }
    }
    for (auto& r : out) {
      if (r.block && sq_l[to_sq(r.move)] >= 0) {
        r.L = r.cand ? r.L : sq_l[to_sq(r.move)];
        r.cand = true;
      }
    }
    int m = 0;
    for (const auto& r : out) {
      if (!r.cand && !r.air) {
        m = std::max(m, r.L);
      }
    }
    for (auto& r : out) {
      r.futile = r.cand && !r.air && r.L >= 0 && r.L <= m + 2;
    }
    int a = 0;
    for (const auto& r : out) {
      if (r.block && r.delta == 1 && !r.futile) {
        a = std::max(a, r.L);
      }
    }
    for (auto& r : out) {
      if (r.air) {
        r.futile = r.L >= 0 && r.L <= std::max(m, a) + 2;
      }
    }
    // 空中の合の規則は無駄合を足すだけにする。除かれずに残った空中の有効合も M に入れて、無効合を比べ直す。
    int m2 = m;
    for (const auto& r : out) {
      if (r.air && !r.cand && !r.futile) {
        m2 = std::max(m2, r.L);
      }
    }
    for (auto& r : out) {
      if (r.cand && !r.futile && r.L >= 0 && r.L <= m2 + 2) {
        r.futile = true;
      }
    }
    return true;
  }

  /// airsqv 規則の AND 局面を読む間の、合の手数と無効合の判定の控え。
  struct AndScope {
    AndScope(Node& node, const std::vector<Move>& responses, const Frame& frame)
        : n{node}, moves{responses}, f{frame}, union_bl{frame.self_bit} {
      sq_inv_l.fill(-1);
    }
    bool IsLong(Move d) const { return std::find(long_drops.begin(), long_drops.end(), d) != long_drops.end(); }

    Node& n;
    const std::vector<Move>& moves;
    const Frame& f;
    int min_anc{kNoAncDep};
    Bloom union_bl;
    std::vector<Move> drops;
    std::vector<Move> long_drops;
    std::vector<std::pair<Move, int>> l_cache;
    std::vector<std::pair<Move, bool>> inv_cache;
    /// 升ごとの無効合の L の最小。-1 は未計算、-3 は無効合が無い、-2 は打切。
    std::array<int, SQ_NB> sq_inv_l{};
  };

  // airsqv 規則(--rule airsqv)の AND 局面。
  // 規則は応手を除くか、升の打合の L を同じ升の無効合の L にそろえるだけなので、値は全応手の L の最大を超えない。
  // 全応手が cap 以内で詰めば分類を省ける。非合は除かれないので、cap を超えれば値も cap を超える。
  WithinResult WithinAnd(Node& n, const std::vector<Move>& moves, const Frame& f) {
    AndScope s{n, moves, f};
    if (const auto r = ReadAndChildren(s)) {
      return *r;
    }
    bool need_m = false;
    bool need_ma = false;
    if (const auto r = ReadLongDrops(s, need_m, need_ma)) {
      return *r;
    }
    // 長い合が無駄合になる条件は M >= cap(または max(M, A) >= cap)。候補が無くても M = 0 なので、cap <= 0
    // なら成り立つ。
    bool witness = (!need_m && !need_ma) || f.cap <= 0;
    if (!witness) {
      const auto w = NonDropReachesCapAirSq(s);
      if (!w) {
        return kExhausted;
      }
      witness = *w;
    }
    bool adj_inv_at_cap = false;
    if (!witness) {
      const auto w = GroundDropReachesCapAirSq(s, adj_inv_at_cap);
      if (!w) {
        return kExhausted;
      }
      witness = *w;
    }
    if (!witness) {
      if (const auto r = ReadAirValidDropAtCap(s)) {
        return *r;
      }
    }
    if (!witness && !need_m && adj_inv_at_cap) {
      const auto m_high = MIsAboveCapMinus4(s);
      if (!m_high) {
        return kExhausted;
      }
      witness = !*m_high;
    }
    if (!witness) {
      return FailAnd(s, s.long_drops.front());
    }
    return Yes(f, moves.front(), s.union_bl);
  }

  WithinResult FailAnd(const AndScope& s, Move m) { return exhausted_ ? kExhausted : No(s.f, s.min_anc, m); }

  /// 非合と合を cap 手で読み、cap 手で詰まない合を long_drops に集める。続きを読むときは nullopt。
  std::optional<WithinResult> ReadAndChildren(AndScope& s) {
    for (const Move e : s.moves) {
      if (is_drop(e) && IsInterposition(s.n, e)) {
        s.drops.push_back(e);
        continue;
      }
      const auto scope = s.n.DoMoveScoped(e);
      const auto child = Within(s.n, s.f.cap - 1, s.f.ret_depth);
      if (exhausted_) {
        return kExhausted;
      }
      s.min_anc = std::min(s.min_anc, child.min_anc);
      if (!child.ok) {
        return FailAnd(s, e);
      }
      s.union_bl |= child.bloom;
    }
    for (const Move d : s.drops) {
      const auto scope = s.n.DoMoveScoped(d);
      const auto child = Within(s.n, s.f.cap - 1, s.f.ret_depth);
      if (exhausted_) {
        return kExhausted;
      }
      s.min_anc = std::min(s.min_anc, child.min_anc);
      if (child.ok) {
        s.union_bl |= child.bloom;
      } else {
        s.long_drops.push_back(d);
      }
    }
    if (s.long_drops.empty()) {
      return Yes(s.f, s.moves.front(), s.union_bl);
    }
    return std::nullopt;
  }

  /// 長い合(L > cap)ごとに、無駄合になるための M(または max(M, A))の条件を決める。続きを読むときは nullopt。
  std::optional<WithinResult> ReadLongDrops(AndScope& s, bool& need_m, bool& need_ma) {
    for (const Move d : s.long_drops) {
      int delta = 1;
      const bool air = IsAirDrop(s.n, d, delta);
      const int l_sq = AndSquareInvalidL(s, to_sq(d));
      if (l_sq == -2) {
        return kExhausted;
      }
      if (l_sq >= 0) {
        const int l_rule = AndAlignedL(s, d, l_sq);
        if (l_rule == -2) {
          return kExhausted;
        }
        if (l_rule >= 0 && l_rule <= s.f.cap) {
          continue;
        }
        if (l_rule < 0) {
          return FailAnd(s, d);
        }
        (air ? need_ma : need_m) = true;
        continue;
      }
      // 升に無効合が無いので、空中でない合は有効合で除かれない。空中の合は L <= max(M, A) + 2 なら無駄合。
      if (!air) {
        return FailAnd(s, d);
      }
      const auto scope = s.n.DoMoveScoped(d);
      const auto r = Within(s.n, s.f.cap + 1, s.f.ret_depth);
      if (exhausted_) {
        return kExhausted;
      }
      s.min_anc = std::min(s.min_anc, r.min_anc);
      if (!r.ok) {
        return FailAnd(s, d);
      }
      s.union_bl |= r.bloom;
      need_ma = true;
    }
    return std::nullopt;
  }

  /// 非合に L == cap があれば M >= cap。打切は nullopt。
  std::optional<bool> NonDropReachesCapAirSq(AndScope& s) {
    for (const Move e : s.moves) {
      if (is_drop(e) && IsInterposition(s.n, e)) {
        continue;
      }
      if (s.f.cap == 2) {
        return true;
      }
      const auto scope = s.n.DoMoveScoped(e);
      const auto r = Within(s.n, s.f.cap - 3, s.f.ret_depth);
      if (exhausted_) {
        return std::nullopt;
      }
      s.min_anc = std::min(s.min_anc, r.min_anc);
      if (!r.ok) {
        return true;
      }
    }
    return false;
  }

  /// L == cap の空中でない打合を見る。升に無効合が無い有効合なら M >= cap。打切は nullopt。
  /// max(M, A) だけが要るときは、玉の隣の無効合で L == cap のものも、M <= cap - 4 なら無駄合でないので A >= cap。
  std::optional<bool> GroundDropReachesCapAirSq(AndScope& s, bool& adj_inv_at_cap) {
    const int cap = s.f.cap;
    for (const Move d : s.drops) {
      int delta = 1;
      if (IsAirDrop(s.n, d, delta) || s.IsLong(d)) {
        continue;
      }
      const int reaches = AndDropReaches(s, d, cap);
      if (reaches < 0) {
        return std::nullopt;
      }
      if (reaches == 0) {
        continue;
      }
      int l_rule = cap;
      const int c = AndDropCand(s, d, cap, l_rule);
      if (c == -2) {
        return std::nullopt;
      }
      if (c == 0) {
        return true;
      }
      if (delta == 1 && l_rule == cap) {
        adj_inv_at_cap = true;
      }
    }
    return false;
  }

  /// L == cap の空中の有効合が残れば M を上げうる。まれなので、そのときは全応手を分類して決める。
  /// 該当する合が無ければ nullopt。
  std::optional<WithinResult> ReadAirValidDropAtCap(AndScope& s) {
    const int cap = s.f.cap;
    bool air_valid_at_cap = false;
    for (const Move d : s.drops) {
      int delta = 1;
      if (!IsAirDrop(s.n, d, delta) || s.IsLong(d)) {
        continue;
      }
      const int reaches = AndDropReaches(s, d, cap);
      if (reaches < 0) {
        return kExhausted;
      }
      if (reaches == 0) {
        continue;
      }
      int l_rule = cap;
      const int c = AndDropCand(s, d, cap, l_rule);
      if (c == -2) {
        return kExhausted;
      }
      if (c == 0) {
        air_valid_at_cap = true;
        break;
      }
    }
    if (!air_valid_at_cap) {
      return std::nullopt;
    }
    std::vector<RespInfo> infos;
    if (!ClassifyAnd(s.n, cap, s.f.ret_depth, infos, s.min_anc, s.union_bl)) {
      return FailAnd(s, s.long_drops.front());
    }
    for (const auto& r : infos) {
      if (!r.futile && (r.L < 0 || r.L > cap)) {
        return FailAnd(s, r.move);
      }
    }
    return Yes(s.f, s.moves.front(), s.union_bl);
  }

  /// M > cap - 4 か。M に入るのは非合と、空中でない有効合。候補が無ければ M = 0 なので、cap < 4 では成り立つ。
  /// 打切は nullopt。
  std::optional<bool> MIsAboveCapMinus4(AndScope& s) {
    const int cap = s.f.cap;
    bool m_high =
        cap < 4 ||
        (cap == 4 &&
         std::any_of(s.moves.begin(), s.moves.end(), [&](Move e) { return !(is_drop(e) && IsInterposition(s.n, e)); }));
    for (const Move e : s.moves) {
      if (m_high) {
        break;
      }
      if (is_drop(e) && IsInterposition(s.n, e)) {
        continue;
      }
      const auto scope = s.n.DoMoveScoped(e);
      const auto r = Within(s.n, cap - 5, s.f.ret_depth);
      if (exhausted_) {
        return std::nullopt;
      }
      s.min_anc = std::min(s.min_anc, r.min_anc);
      m_high = !r.ok;
    }
    for (const Move d : s.drops) {
      if (m_high || cap - 2 < 2) {
        break;
      }
      int delta = 1;
      if (IsAirDrop(s.n, d, delta) || s.IsLong(d)) {
        continue;
      }
      const int reaches = AndDropReaches(s, d, cap - 2);
      if (reaches < 0) {
        return std::nullopt;
      }
      if (reaches == 0) {
        continue;
      }
      int l_rule = cap - 2;
      const int c = AndDropCand(s, d, cap - 2, l_rule);
      if (c == -2) {
        return std::nullopt;
      }
      m_high = c == 0;
    }
    return m_high;
  }

  int AndDropL(AndScope& s, Move d) {
    for (const auto& [m, L] : s.l_cache) {
      if (m == d) {
        return L;
      }
    }
    const int L = ExactL(s.n, d, s.f.cap + 2, s.f.ret_depth, s.min_anc, s.union_bl);
    if (L != -2) {
      s.l_cache.emplace_back(d, L);
    }
    return L;
  }

  /// 打合 d が無効合か。-2 打切。
  int AndDropInvalid(AndScope& s, Move d, int L) {
    for (const auto& [m, inv] : s.inv_cache) {
      if (m == d) {
        return inv ? 1 : 0;
      }
    }
    int dep = kNoAncDep;
    const bool inv = IsDropInvalidGeneral(s.n, d, L < 0 ? s.f.cap + 2 : L, dep, s.f.ret_depth);
    if (exhausted_) {
      return -2;
    }
    s.min_anc = std::min(s.min_anc, dep);
    s.inv_cache.emplace_back(d, inv);
    return inv ? 1 : 0;
  }

  int AndSquareInvalidL(AndScope& s, Square sq) {
    if (s.sq_inv_l[sq] != -1) {
      return s.sq_inv_l[sq];
    }
    std::vector<std::pair<int, Move>> ls;
    for (const Move d : s.drops) {
      if (to_sq(d) != sq) {
        continue;
      }
      const int L = AndDropL(s, d);
      if (L == -2) {
        return -2;
      }
      if (L >= 0) {
        ls.emplace_back(L, d);
      }
    }
    std::stable_sort(ls.begin(), ls.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
    s.sq_inv_l[sq] = -3;
    for (const auto& [L, d] : ls) {
      const int inv = AndDropInvalid(s, d, L);
      if (inv < 0) {
        return -2;
      }
      if (inv == 1) {
        s.sq_inv_l[sq] = L;
        break;
      }
    }
    return s.sq_inv_l[sq];
  }

  /// 升に無効合(L の最小 l_sq)がある打合 d は無効合とみなす。規則の L を返す。有効合なら l_sq、無効合なら自分の
  /// L(駒の盤上の働きの差を数える)。-2 打切。l_sq 以下の L は無効合でも有効合でも l_sq にそろう。
  int AndAlignedL(AndScope& s, Move d, int l_sq) {
    const int own_l = AndDropL(s, d);
    if (own_l == -2 || (own_l >= 0 && own_l <= l_sq)) {
      return own_l == -2 ? -2 : l_sq;
    }
    const int own_inv = AndDropInvalid(s, d, own_l);
    if (own_inv < 0) {
      return -2;
    }
    return own_inv == 1 ? own_l : l_sq;
  }

  /// 打合 d が l 手より短く詰まないか。-2 打切、0 短く詰む、1 l 手かかる。
  int AndDropReaches(AndScope& s, Move d, int l) {
    if (l <= 2) {
      return 1;
    }
    const auto scope = s.n.DoMoveScoped(d);
    const auto r = Within(s.n, l - 3, s.f.ret_depth);
    if (exhausted_) {
      return -2;
    }
    s.min_anc = std::min(s.min_anc, r.min_anc);
    return r.ok ? 0 : 1;
  }

  /// 打合 d の規則の上の扱い。-2 打切、0 有効合(M に入る)、1 無効合。l_rule に規則の L を返す。
  int AndDropCand(AndScope& s, Move d, int raw_l, int& l_rule) {
    l_rule = raw_l;
    const int l_sq = AndSquareInvalidL(s, to_sq(d));
    if (l_sq == -2) {
      return -2;
    }
    if (l_sq < 0) {
      return 0;
    }
    l_rule = AndAlignedL(s, d, l_sq);
    return l_rule == -2 ? -2 : 1;
  }

  TtKey MakeKey(const Node& n) const {
    return TtKey{
        n.BoardKey(),
        static_cast<std::uint32_t>(n.Pos().hand_of(BLACK)),
        static_cast<std::uint32_t>(n.Pos().hand_of(WHITE)),
        static_cast<std::uint8_t>(n.Us()),
        static_cast<std::uint8_t>(n.OrColor()),
    };
  }

  void StoreNo(const TtKey& key, int cap) {
    auto& e = tt_[key];
    e.max_no = std::max(e.max_no, cap);
  }

  void StoreYes(const TtKey& key, int cap, Move m, const Bloom& bloom) {
    auto& e = tt_[key];
    if (cap < e.min_yes) {
      if (e.min_yes == TtEntry{}.min_yes) {
        e.yes_bloom = static_cast<std::uint32_t>(yes_blooms_.size());
        yes_blooms_.push_back(bloom);
      } else {
        yes_blooms_[e.yes_bloom] = bloom;
      }
      e.min_yes = cap;
      e.best_move = m;
    }
  }

  template <class Map>
  void EraseWithProgress(Map& map) {
    while (!map.empty()) {
      map.erase(map.begin());
      progress_();
    }
  }

  std::uint64_t budget_{0};
  Clock::time_point deadline_;
  std::uint64_t reads_{0};
  std::uint64_t total_reads_{0};
  std::uint64_t table_byte_limit_{std::numeric_limits<std::uint64_t>::max()};
  Bloom base_bloom_;
  Bloom path_bloom_;
  bool exhausted_{false};
  std::uint64_t cutoffs_{0};
  int shortest_floor_{0};
  Rule rule_;
  int capture_mate_horizon_{0};
  int depth_offset_{0};
  std::function<void()> progress_;
  std::function<bool(std::uint64_t)> stop_check_;
  std::unordered_map<TtKey, TtEntry, TtKeyHash> tt_;
  std::vector<Bloom> yes_blooms_;
  std::unordered_map<InvKey, InvEntry, InvKeyHash> inv_tt_;
  // 計算中の無効合の判定が依存した局面。
  Bloom inv_dep_path_;
  std::vector<std::unique_ptr<ReturnPosition>> return_pool_;
};

}  // namespace komori::search::memo_exact

#endif  // KOMORI_SEARCH_PV_MEMO_EXACT_SOLVER_HPP_

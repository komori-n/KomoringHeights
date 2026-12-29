#ifndef KOMORI_SEARCH_PV_MEMO_EXACT_SOLVER_HPP_
#define KOMORI_SEARCH_PV_MEMO_EXACT_SOLVER_HPP_

// 返却則(script/exact_memo_probe.cpp の --rule retsq)の厳密探索器。手順構築で打合の有効・無効と根の手数を判定する
// のに使う。探索器は exact_memo_probe.cpp と別の実装で、規則の値の計算(memo_exact_return_rule.hpp)だけを共有する
// (突き合わせは SolverCrossCheckTest)。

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
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "komori/common/defer.hpp"
#include "komori/search/pv/memo_exact_bloom.hpp"
#include "komori/search/pv/memo_exact_pool.hpp"
#include "komori/search/pv/memo_exact_return_rule.hpp"
#include "komori/search/pv/rule/redundant_interposition.hpp"
#include "komori/shogi/node.hpp"
#include "mate/mate.h"

namespace komori::search::memo_exact {

constexpr int kNoAncDep = 100000;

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

// 詰みの項目は2割ほどなので、bloom は項目に持たず ExactSolver::dep_blooms_ に置く。
struct TtEntry {
  int max_no{-1};
  int min_yes{1000};
  Move best_move{MOVE_NONE};
  BloomStore::Handle yes_bloom{0};
};

// 読み1回ごとに呼ぶので、並べ替えは stack の上で行い、heap の確保を返り値の1回に抑える。
inline std::vector<Move> LegalMovesOrdered(Node& n) {
  const bool attack = n.GetNodeType() == NodeType::kOrNode;
  std::array<ExtMove, MAX_MOVES> scored;
  std::size_t count = 0;
  // 点の昇順の安定な挿入。std::stable_sort と同じ順になる。
  const auto insert = [&](int score, Move m) {
    std::size_t i = count++;
    for (; i > 0 && scored[i - 1].value > score; --i) {
      scored[i] = scored[i - 1];
    }
    scored[i].move = m;
    scored[i].value = score;
  };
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
      insert(score, m);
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
      insert(score, m);
    }
  }
  std::vector<Move> out;
  out.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    out.push_back(scored[i].move);
  }
  return out;
}

/// `Position::sfen()` と同じ文字列。sfen() は ostringstream を使い、返却局面の作り直しの費用の大半を占める。
inline std::string FastSfen(const Position& pos) {
  std::string s;
  s.reserve(160);
  for (Rank r = RANK_1; r <= RANK_9; ++r) {
    int empty = 0;
    for (File f = FILE_9; f >= FILE_1; --f) {
      const Piece pc = pos.piece_on(f | r);
      if (pc == NO_PIECE) {
        ++empty;
        continue;
      }
      if (empty > 0) {
        s += static_cast<char>('0' + empty);
        empty = 0;
      }
      // 玉も PIECE_PROMOTE のビットを持つので、成駒は駒種で見分ける。
      const bool promoted = type_of(pc) > KING;
      if (promoted) {
        s += '+';
      }
      s += PieceToCharBW[promoted ? pc - PIECE_PROMOTE : pc];
    }
    if (empty > 0) {
      s += static_cast<char>('0' + empty);
    }
    if (r < RANK_9) {
      s += '/';
    }
  }
  s += pos.side_to_move() == WHITE ? " w " : " b ";
  bool found = false;
  for (const Color c : {BLACK, WHITE}) {
    for (const PieceType pt : {ROOK, BISHOP, GOLD, SILVER, KNIGHT, LANCE, PAWN}) {
      const int cnt = hand_count(pos.hand_of(c), pt);
      if (cnt == 0) {
        continue;
      }
      found = true;
      if (cnt != 1) {
        s += std::to_string(cnt);
      }
      s += PieceToCharBW[make_piece(c, pt)];
    }
  }
  s += found ? " " : "- ";
  s += std::to_string(pos.game_ply());
  return s;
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
    const std::string sfen = FastSfen(n.Pos());
    n.Pos().give_hand(pt);
    pos->set(sfen, st.get(), nullptr);
    pos->set_nodes(&nodes);
    // Node の作り直しは重いので、攻方が同じなら今の Node を使う(ExactSolver::ReturnAt)。
    if (!node || node->OrColor() != ~pos->side_to_move()) {
      node = std::make_unique<Node>(*pos, NodeType::kAndNode);
    }
  }
};

class ExactSolver {
 public:
  using Clock = std::chrono::steady_clock;

  ExactSolver(std::uint64_t budget, Clock::time_point deadline) { ResetBudget(budget, deadline); }
  ExactSolver(ExactSolver&&) = default;
  ExactSolver& operator=(ExactSolver&&) = default;
  // 表が数百万件になると解放だけで秒単位かかるので、塊を返すたびに進捗表示を呼ぶ。
  ~ExactSolver() {
    if (tables_ && progress_) {
      tables_->Release(progress_);
    }
  }

  bool Exhausted() const { return exhausted_; }
  std::uint64_t TotalReads() const { return total_reads_; }
  /// TT の領域の概算。node(次の node への指しと key と値を malloc の 16 byte 境界へ丸めた値)と bucket を数える。
  std::uint64_t TableBytes() const {
    constexpr std::size_t kNodeBytes = (sizeof(void*) + sizeof(std::pair<const TtKey, TtEntry>) + 8 + 15) / 16 * 16;
    const auto& tt = tables_->tt;
    return tt.size() * kNodeBytes + tt.bucket_count() * sizeof(void*) + dep_blooms_.Bytes();
  }
  /// TT の領域の上限。読みの上限と同じく、超えると読みを打ち切る(`Exhausted()`)。
  void SetTableByteLimit(std::uint64_t limit) { table_byte_limit_ = limit; }
  /// 返却則の製品だけの枝刈り 3 つ(cap 1 と cap 0 の子を読まずに決める、応手の L の cap での打ち切り)を切る。
  /// 切っても値は変わらないはずで、test が入れた読みと突き合わせる。
  void SetProductPrunes(bool enabled) { product_prunes_ = enabled; }
  /// 返却則の返却局面の入れ子の上限を下げる。test が打切りを起こすためだけに使う。
  void LowerRetSqDepthLimit(int limit) { retsq_depth_limit_ = std::min(limit, kRetSqDepthLimit); }
  /// 返却局面の入れ子を打ち切った回数。0 でなければ不詰の結果は読み切りでない。
  std::uint64_t Cutoffs() const { return cutoffs_; }
  /// これまでの読みが全て読み切りだったか(尽きも打切りもない)。
  bool Settled() const { return !exhausted_ && cutoffs_ == 0; }
  /// 最後の `Shortest` で、手数が下回らないと分かった値(cap - 2 までは詰まなかった)。停止判定の中では、読みの途中の値。
  int ShortestFloor() const { return shortest_floor_; }
  void AddBaseBloom(Key bk) {
    base_bloom_ |= BitOf(bk);
    path_bloom_ = base_bloom_;
  }
  /// 戻り値を破棄すると、その間に `AddBaseBloom` で足した経路の局面を外す。
  [[nodiscard]] auto BaseBloomScope() {
    return Defer([this, saved = base_bloom_] { path_bloom_ = base_bloom_ = saved; });
  }
  /// 1読みごとに呼ぶ。時計の確認の間引きは呼び出し側が行う。読みの途中でも進捗表示を止めないために使う。
  void SetProgress(std::function<void()> progress) { progress_ = std::move(progress); }
  /// 期限を確かめる時計を替える。
  void SetClock(std::function<Clock::time_point()> now) { now_ = std::move(now); }
  /// 4096読みごとに呼ぶ停止判定。true を返したら読みの上限と同じく `Exhausted()` で打ち切る。
  void SetStopCheck(std::function<bool(std::uint64_t)> stop_check) { stop_check_ = std::move(stop_check); }
  const std::function<bool(std::uint64_t)>& StopCheck() const { return stop_check_; }
  /// 読みの期限だけを変える。読み数の上限と読んだ数は変えない。
  void SetDeadline(Clock::time_point deadline) { deadline_ = deadline; }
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
    // cycle_low_ はこの局面の部分木が触れた循環だけを表すようにし、兄弟の循環で保存を止めない。
    const std::size_t cycle_saved = std::exchange(cycle_low_, kNoCycle);
    const auto r = WithinBody(n, cap, ret_depth);
    cycle_low_ = std::min(cycle_low_, cycle_saved);
    return r;
  }

  WithinResult WithinBody(Node& n, int cap, int ret_depth) {
    ++total_reads_;
    ++reads_;
    // 表の領域は 256 読みごとに見る。その間に足す局面は読み 1 回につき数件で、上限を超える量は数十 KiB にとどまる。
    if (reads_ > budget_ ||
        ((reads_ & 4095) == 0 && (now_() > deadline_ || (stop_check_ && stop_check_(total_reads_)))) ||
        ((reads_ & 255) == 1 && TableBytes() >= table_byte_limit_)) {
      exhausted_ = true;
      return kExhausted;
    }
    if (progress_) {
      progress_();
    }
    if (ret_depth > retsq_depth_limit_) {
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
    auto& tt = tables_->tt;
    auto it = tt.find(key);
    if (it != tt.end()) {
      if (cap <= it->second.max_no) {
        return {false, kNoAncDep, MOVE_NONE, {}};
      }
      if (cap >= it->second.min_yes && !dep_blooms_.Intersects(it->second.yes_bloom, path_bloom_)) {
        WithinResult r{true, kNoAncDep, it->second.best_move, {}};
        dep_blooms_.OrInto(it->second.yes_bloom, r.bloom);
        return r;
      }
    }

    auto moves = LegalMovesOrdered(n);
    if (moves.empty()) {
      const bool mated = !attack && n.Pos().in_check();
      return {mated, kNoAncDep, MOVE_NONE, self_bit};
    }

    // 経路の bloom は 512 byte あるので、読みごとに写さず自分の bit だけを戻す。
    const int self_index = Bloom::IndexOf(n.BoardKey());
    const bool self_on_path = path_bloom_.Test(self_index);
    path_bloom_.Set(self_index);
    const auto restore_bloom = Defer([&] {
      if (!self_on_path) {
        path_bloom_.Reset(self_index);
      }
    });

    const Frame f{key, self_bit, cut0, static_cast<int>(n.GetDepth()), cap, ret_depth};
    if (attack) {
      const Move hint = (it != tt.end()) ? it->second.best_move : MOVE_NONE;
      return WithinOr(n, std::move(moves), hint, f);
    }
    return WithinReturnAnd(n, moves, f);
  }

  /// 最短手数。上限まで詰まなければ -1、予算切れなら -2。
  int Shortest(Node& n, int max_cap, int ret_depth = 0) {
    const int start = n.GetNodeType() == NodeType::kOrNode ? 1 : 0;
    for (int cap = start; cap <= max_cap; cap += 2) {
      shortest_floor_ = cap;
      const auto res = Within(n, cap, ret_depth);
      if (exhausted_) {
        return -2;
      }
      if (res.ok) {
        return cap;
      }
    }
    return -1;
  }

  /// 攻方の局面で `cap` 手以内に詰む手を、指し手の順にすべて返す。予算が切れたら、それまでに見つけた手を返す。
  std::vector<Move> MovesWithin(Node& n, int cap) {
    std::vector<Move> found;
    if (n.GetNodeType() != NodeType::kOrNode) {
      return found;
    }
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

  /// 返却則で、玉方の局面 `n` の打合 `d` が無駄合と読み切れたら true。r(s) が `cap` を超える升は調べない。
  /// L(d) は r(s) までしか読まないので、`cap` で読んで L(d) > cap を示すより浅い。
  bool RetSqFutileDrop(Node& n, Move d, int cap) {
    if (n.GetNodeType() != NodeType::kAndNode) {
      return false;
    }
    const std::uint64_t c0 = cutoffs_;
    const Bloom saved_bloom = path_bloom_;
    path_bloom_ |= BitOf(n.BoardKey());
    const auto restore_bloom = Defer([&] { path_bloom_ = saved_bloom; });
    int min_anc = kNoAncDep;
    const int r = ReturnLen(n, d, cap, 0, min_anc);
    if (r < 0 || r > cap || cutoffs_ != c0) {
      return false;
    }
    // L(d) > r(s) なら升 s の打合はすべて無効合で、r(s) <= M なら無駄合である。M は合以外の応手の L で下から抑える。
    {
      const auto scope = n.DoMoveScoped(d);
      if (Within(n, r - 1).ok || exhausted_ || cutoffs_ != c0) {
        return false;
      }
    }
    if (r == 0) {
      return true;
    }
    for (const auto& e : MoveList<LEGAL_ALL>(n.Pos())) {
      if (detail::MayBeRedundantDrop(n, e.move)) {
        continue;
      }
      const auto scope = n.DoMoveScoped(e.move);
      const bool shorter = Within(n, r - 3).ok;
      if (exhausted_) {
        return false;
      }
      if (!shorter && cutoffs_ == c0) {
        return true;
      }
    }
    return false;
  }

  // 空中の合: 玉から2升以上離れ、玉方の利きが無い升の打合。
  static bool IsAirDrop(const Node& n, Move d, int& delta) {
    delta = std::max(1, detail::InterpositionDistanceFromKing(n, d).value_or(1));
    return delta >= 2 && !detail::HasUnpinnedDefenderEffectTo(n, to_sq(d));
  }

 private:
  static constexpr WithinResult kExhausted{false, 0, MOVE_NONE, {}};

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
    // 返却則の詰みは、不明の r(s) を長いとみなした値に依りうる。
    if (cutoffs_ == f.cut0) {
      StoreYes(f.key, f.cap, m, bloom);
    }
    return {true, kNoAncDep, m, bloom};
  }

  WithinResult No(const Frame& f, int min_anc, Move m) {
    if (min_anc >= f.cur_depth && cutoffs_ == f.cut0) {
      StoreNo(f.key, f.cap);
    }
    return {false, min_anc, m, {}};
  }

  WithinResult WithinOr(Node& n, std::vector<Move> ordered, Move hint, const Frame& f) {
    int min_anc = kNoAncDep;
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
      // 返却則の cap 0 の玉方の局面は、合以外の応手があれば詰まない(WithinReturnAnd)。根の返却則の読みの 7 割が
      // この子の読みだった(v6 unsound rank 3733)ので、子を読まずに決める。
      if (f.cap == 1 && product_prunes_ && HasNonDropReply(n)) {
        continue;
      }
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

  static bool HasNonDropReply(const Node& n) {
    for (const auto& ext : MoveList<EVASIONS>(n.Pos())) {
      if (n.Pos().legal(ext.move) && !detail::MayBeRedundantDrop(n, ext.move)) {
        return true;
      }
    }
    return false;
  }

  static constexpr std::size_t kNoCycle = std::numeric_limits<std::size_t>::max();
  bool CycleDependent() const { return cycle_low_ < ret_active_.size(); }

  // 返却則では返却局面の入れ子が cap を減らさない。循環は RetGuard が止めるので、上限はスタックと返却局面の
  // Node(1 つ約 2 MB)を守るためだけにある。
  static constexpr int kRetSqDepthLimit = 16;

  // 返却局面は毎回作り直すので経路の履歴では循環を検出できない。評価中の (キー, cap) へ再び入ったら、千日手と
  // 同じく「その道では詰まない」とし、その結果に依る局面は外側の返却局面を出るまで TT に保存しない。
  struct RetGuard {
    RetGuard(ExactSolver& s, const TtKey& k, int cap) : solver{s} {
      for (std::size_t i = 0; i < solver.ret_active_.size(); ++i) {
        const auto& a = solver.ret_active_[i];
        if (a.first == k && a.second == cap) {
          solver.cycle_low_ = std::min(solver.cycle_low_, i);
          return;
        }
      }
      solver.ret_active_.emplace_back(k, cap);
      entered = true;
    }
    ~RetGuard() {
      if (entered) {
        solver.ret_active_.pop_back();
        if (solver.cycle_low_ >= solver.ret_active_.size()) {
          solver.cycle_low_ = kNoCycle;
        }
      }
    }
    RetGuard(const RetGuard&) = delete;
    RetGuard& operator=(const RetGuard&) = delete;
    ExactSolver& solver;
    bool entered{false};
  };

  /// 打合を取った局面 `p`(玉方の手番)から取り駒を玉方へ返した局面のキー。局面を作らずに TT を引くのに使う。
  TtKey ReturnedKey(const Node& p, PieceType pt) const {
    Hand us_hand = p.Pos().hand_of(p.Us());
    Hand them_hand = p.Pos().hand_of(~p.Us());
    add_hand(us_hand, pt);
    sub_hand(them_hand, pt);
    return TtKey{
        p.BoardKey(),
        static_cast<std::uint32_t>(p.Us() == BLACK ? us_hand : them_hand),
        static_cast<std::uint32_t>(p.Us() == BLACK ? them_hand : us_hand),
        static_cast<std::uint8_t>(p.Us()),
        static_cast<std::uint8_t>(~p.Us()),
    };
  }

  // 打合 d の升 s の r(s) <= cap か。1 はい、0 いいえ、-1 不明、-2 打切。r(s) は打った駒の種類に依らない。
  int RetWithin(Node& n, Move d, int cap, int ret_depth, int& min_anc) {
    const Square sq = to_sq(d);
    const PieceType pt = move_dropped_piece(d);
    const auto d_scope = n.DoMoveScoped(d);
    bool unk = false;
    for (const auto& ext : MoveList<CHECKS_ALL>(n.Pos())) {
      const Move x = ext.move;
      if (is_drop(x) || to_sq(x) != sq || !n.Pos().legal(x)) {
        continue;
      }
      if (const auto rep = n.RepetitionStartOrInferiorAfter(x)) {
        min_anc = std::min(min_anc, static_cast<int>(*rep));
        continue;
      }
      const auto x_scope = n.DoMoveScoped(x);
      const TtKey rkey = ReturnedKey(n, pt);
      // 返却局面は経路を持たないので、詰みの記録も経路と照合せずに使える。
      if (const auto it = tables_->tt.find(rkey); it != tables_->tt.end()) {
        if (cap <= it->second.max_no) {
          continue;
        }
        if (cap >= it->second.min_yes) {
          return 1;
        }
      }
      const RetGuard guard{*this, rkey, cap};
      if (!guard.entered) {
        continue;
      }
      ReturnPosition& ret = ReturnAt(n, pt, ret_depth);
      assert(MakeKey(*ret.node) == rkey);
      const Bloom sub_saved = std::exchange(path_bloom_, Bloom{});
      const std::uint64_t c0 = cutoffs_;
      const WithinResult r = Within(*ret.node, cap, ret_depth + 1);
      path_bloom_ = sub_saved;
      if (exhausted_) {
        return -2;
      }
      if (r.ok && cutoffs_ == c0) {
        return 1;
      }
      unk = unk || cutoffs_ != c0;
    }
    return unk ? -1 : 0;
  }

 public:
  // 玉方の局面 n の応手ごとに、打ち切った L(l_max まで、超えれば l_max + 2)と r を求める。
  // false なら打ち切り(exhausted_)。
  bool CollectReturnValues(Node& n,
                           const std::vector<Move>& moves,
                           int cap,
                           int l_max,
                           int ret_depth,
                           int& min_anc,
                           Bloom& bl,
                           std::vector<RetResp>& rs) {
    return CollectReturnLengths(n, moves, cap, l_max, ret_depth, min_anc, bl, rs) &&
           AskCaptureQuestions(n, cap, ret_depth, min_anc, bl, rs, false);
  }
  /// 値が `v` の玉方の局面 `n` の応手ごとに、`v` で打ち切った L と r、無駄合の印を決める捕獲の問いの答えを求める。
  /// 読み切れなければ false。
  bool CollectReturnValues(Node& n, const std::vector<Move>& moves, int v, std::vector<RetResp>& rs) {
    int min_anc = kNoAncDep;
    Bloom bl;
    return CollectReturnValues(n, moves, v, v, 0, min_anc, bl, rs) && cutoffs_ == 0;
  }

 private:
  // CollectReturnValues の L と r を求め、捕獲の問いが未定の空中の合を cap_unknown にする。
  bool CollectReturnLengths(Node& n,
                            const std::vector<Move>& moves,
                            int cap,
                            int l_max,
                            int ret_depth,
                            int& min_anc,
                            Bloom& bl,
                            std::vector<RetResp>& rs) {
    std::array<int, SQ_NB> r_sq;
    r_sq.fill(-1);
    rs.reserve(moves.size());
    // L を求めた詰みの初手が同じ升の捕獲なら T(S d x) <= L - 2 なので、捕獲の問いを読まずに cap_mate とする。
    std::vector<bool> captured_first;
    captured_first.reserve(moves.size());
    for (const Move e : moves) {
      RetResp x{e, detail::MayBeRedundantDrop(n, e), false, false, 0, cap + 2};
      if (x.drop) {
        int delta = 1;
        x.air = IsAirDrop(n, e, delta);
        x.adjacent = delta == 1;
      }
      x.L = l_max + 2;
      Move first = MOVE_NONE;
      {
        const auto scope = n.DoMoveScoped(e);
        for (int l = 2; l < x.L; l += 2) {
          const auto c = Within(n, l - 1, ret_depth);
          if (exhausted_) {
            return false;
          }
          min_anc = std::min(min_anc, c.min_anc);
          if (c.ok) {
            bl |= c.bloom;
            x.L = l;
            first = c.best;
            break;
          }
        }
      }
      captured_first.push_back(first != MOVE_NONE && !is_drop(first) && to_sq(first) == to_sq(e));
      if (x.drop) {
        int& r = r_sq[to_sq(e)];
        if (r < 0) {
          r = ReturnLen(n, e, cap, ret_depth, min_anc);
        }
        if (r == -2) {
          return false;
        }
        x.r = r;
      }
      rs.push_back(x);
    }
    // L > cap の値の区別が答えに効くのは、B > cap のときの L > r(s) > cap の空中の合だけである。B <= cap なら、
    // L > cap + 2 の合は捕獲の問いで無駄合にならないと決まる。L == cap + 2 の証明は読みの大半を占めうる
    // (v6 unsound rank 4834)ので、要るときだけ読む。
    if (l_max <= cap && ReturnRuleBase(rs) > cap) {
      for (std::size_t i = 0; i < rs.size(); ++i) {
        auto& x = rs[i];
        if (!x.air || x.L <= cap || x.r <= cap) {
          continue;
        }
        const auto scope = n.DoMoveScoped(x.move);
        const auto c = Within(n, cap + 1, ret_depth);
        if (exhausted_) {
          return false;
        }
        min_anc = std::min(min_anc, c.min_anc);
        if (c.ok) {
          bl |= c.bloom;
          captured_first[i] = c.best != MOVE_NONE && !is_drop(c.best) && to_sq(c.best) == to_sq(x.move);
        } else {
          x.L = cap + 4;
        }
      }
    }
    for (std::size_t i = 0; i < rs.size(); ++i) {
      rs[i].cap_mate = rs[i].air && captured_first[i];
      rs[i].cap_unknown = rs[i].air && !captured_first[i];
    }
    return true;
  }

  // 捕獲の問いを読む。only_within_cap なら値が cap 以下かを決める問いだけ、そうでなければ値と印を決める問いを読む。
  bool AskCaptureQuestions(Node& n,
                           int cap,
                           int ret_depth,
                           int& min_anc,
                           Bloom& bl,
                           std::vector<RetResp>& rs,
                           bool only_within_cap) {
    // L と r は打ち切った値なので B も打ち切られる。B > cap でも実装ごとの打ち切り方に依らないよう cap + 2 で抑える。
    const int b = std::min(ReturnRuleBase(rs), cap + 2);
    while (true) {
      std::optional<std::size_t> ask;
      if (!only_within_cap) {
        ask = NextMarkQuestion(rs, b);
      } else if (const auto answer = ReturnRuleWithin(rs, cap); !answer.within) {
        ask = answer.ask;
      }
      if (!ask) {
        return true;
      }
      auto& x = rs[*ask];
      const int w = CaptureMateWithin(n, x.move, CaptureQuestionLimit(x, b, cap), ret_depth, min_anc, bl);
      if (w == -2) {
        return false;
      }
      x.cap_mate = w == 1;
      x.cap_unknown = false;
    }
  }

  // 打合 d の升の r(s)。cap を超えれば cap + 2、打ち切りなら -2。
  int ReturnLen(Node& n, Move d, int cap, int ret_depth, int& min_anc) {
    for (int c = 0; c <= cap; c += 2) {
      const int w = RetWithin(n, d, c, ret_depth, min_anc);
      if (w == -2 || w == 1) {
        return w == 1 ? c : -2;
      }
    }
    return cap + 2;
  }

  // 打合 d を同じ升で取り、攻方が駒を持ったまま cap 手以内に詰むか。1 はい、0 いいえ、-2 打切。
  // d の後の局面を Within で読まずに「はい」を L(d) <= cap + 2 の証明に使うので、その局面の千日手と依存もここで扱う。
  int CaptureMateWithin(Node& n, Move d, int cap, int ret_depth, int& min_anc, Bloom& bl) {
    const Square sq = to_sq(d);
    const auto d_scope = n.DoMoveScoped(d);
    if (const auto rep = n.RepetitionStartOrInferior()) {
      min_anc = std::min(min_anc, static_cast<int>(*rep));
      return 0;
    }
    const Bloom d_bit = BitOf(n.BoardKey());
    for (const auto& ext : MoveList<CHECKS_ALL>(n.Pos())) {
      const Move x = ext.move;
      if (is_drop(x) || to_sq(x) != sq || !n.Pos().legal(x)) {
        continue;
      }
      if (const auto rep = n.RepetitionStartOrInferiorAfter(x)) {
        min_anc = std::min(min_anc, static_cast<int>(*rep));
        continue;
      }
      const auto x_scope = n.DoMoveScoped(x);
      const auto r = Within(n, cap, ret_depth);
      if (exhausted_) {
        return -2;
      }
      min_anc = std::min(min_anc, r.min_anc);
      if (r.ok) {
        bl |= r.bloom;
        bl |= d_bit;
        return 1;
      }
    }
    return 0;
  }

  // 玉方の局面は cap を超えた応手で読みを止めるので、後ろの応手は小さい cap で読まれないまま大きい cap で読まれる。
  // 直接読むと短い詰みがあっても長い詰みの木を広く読む(v6 unsound rank 379)ので、表の不詰の次の cap から順に読む。
  WithinResult WithinDeepening(Node& n, int cap, int ret_depth) {
    int c = cap % 2;
    if (const auto it = tables_->tt.find(MakeKey(n)); it != tables_->tt.end()) {
      const int above = it->second.max_no + 1;
      c = std::max(c, above + ((above - cap) & 1));
    }
    for (; c < cap; c += 2) {
      const auto r = Within(n, c, ret_depth);
      if (exhausted_ || r.ok) {
        return r;
      }
    }
    return Within(n, cap, ret_depth);
  }

  // 返却則(--rule retsq)の AND 局面。r(s) は升 s の打合を取って駒を返した局面の最短手数である。
  // 先に安い問い(合以外の応手の L、升ごとの r(s) <= cap)で決まる場合を除き、残りは CollectReturnValues の値から
  // 定義どおりに求める。
  WithinResult WithinReturnAnd(Node& n, const std::vector<Move>& moves, const Frame& f) {
    const int cap = f.cap;
    int min_anc = kNoAncDep;
    Bloom bl = f.self_bit;
    const auto fail = [&](Move m) { return No(f, min_anc, m); };
    const auto yes = [&] { return Yes(f, moves.front(), bl); };
    // L(e) <= l か。1 はい、0 いいえ、-2 打切。
    const auto len_le = [&](Move e, int l) -> int {
      const auto scope = n.DoMoveScoped(e);
      const auto r = WithinDeepening(n, l - 1, f.ret_depth);
      if (exhausted_) {
        return -2;
      }
      min_anc = std::min(min_anc, r.min_anc);
      if (r.ok) {
        bl |= r.bloom;
      }
      return r.ok ? 1 : 0;
    };
    std::vector<Move> non_drops;
    std::vector<Move> drops;
    for (const Move e : moves) {
      (detail::MayBeRedundantDrop(n, e) ? drops : non_drops).push_back(e);
    }
    // 合以外の応手がある cap 0 の局面は、子を読まずに詰まないと決める。根の返却則の読みの約 4 割がこの子の読みだった
    // (v6 unsound rank 2201)。表に残しても引くのに 1 読みかかるので残さない。残すと表の容量で読みが尽きやすくなる。
    if (product_prunes_ && cap <= 0 && !non_drops.empty()) {
      return {false, kNoAncDep, non_drops.front(), {}};
    }
    // 合以外の応手は無駄合にならないので、どれかが cap を超えれば値も超える。
    for (const Move e : non_drops) {
      const int r = len_le(e, cap);
      if (r == -2) {
        return kExhausted;
      }
      if (r == 0) {
        return fail(e);
      }
    }
    if (drops.empty()) {
      return yes();
    }
    // 合以外に L == cap の応手があれば M == cap なので、r(s) <= cap の升の打合は L <= cap か無駄合である。
    bool m_cap = cap <= 0;
    for (const Move e : non_drops) {
      if (m_cap || cap <= 2) {
        m_cap = true;
        break;
      }
      const int r = len_le(e, cap - 2);
      if (r == -2) {
        return kExhausted;
      }
      m_cap = r == 0;
    }
    // 升ごとに、L > cap の打合が無駄合になりうるかを安い問いで調べる。M と A に依る升が残れば need_exact。
    std::array<bool, SQ_NB> seen{};
    bool need_exact = false;
    for (const Move d0 : drops) {
      const Square sq = to_sq(d0);
      if (seen[sq]) {
        continue;
      }
      seen[sq] = true;
      int rw = -3;
      if (m_cap) {
        rw = RetWithin(n, d0, cap, f.ret_depth, min_anc);
        if (rw == -2) {
          return kExhausted;
        }
        if (rw == 1) {
          continue;
        }
      }
      int delta = 1;
      const bool air = IsAirDrop(n, d0, delta);
      for (const Move d : drops) {
        if (to_sq(d) != sq) {
          continue;
        }
        const int s = cap <= 0 ? 0 : len_le(d, cap);
        if (s == -2) {
          return kExhausted;
        }
        if (s == 1) {
          continue;
        }
        if (rw == -3) {
          rw = RetWithin(n, d0, cap, f.ret_depth, min_anc);
          if (rw == -2) {
            return kExhausted;
          }
        }
        if (rw == 1) {
          // 無効合。r(s) <= M かは M を求めないと決まらない(m_cap なら上で通している)。
          need_exact = true;
          break;
        }
        // r(s) > cap なので、無駄合になりうるのは同じ升で取って基準(max(M, A) か、残した空中の合の L)の手数以内に
        // 詰む空中の合だけである。L <= 基準 + 2 なので L == cap + 2 に限る。
        // r(s) が不明なら cutoffs_ が増えているので、ここで返す不詰は保存されない。
        if (!air) {
          return fail(d);
        }
        // 取って cap 手以内に詰めば L == cap + 2 なので、L を読む前に、答えに直接効く捕獲の問いを読む。L == cap + 2 の
        // 証明は同じ升で取る手のほかの王手まで読み、捕獲の問いより重い(v6 unsound rank 4834)。
        const int w = CaptureMateWithin(n, d, cap, f.ret_depth, min_anc, bl);
        if (w == -2) {
          return kExhausted;
        }
        // M == cap のとき、L > cap の玉の隣の合は、r(s) > cap なら値が cap を超え、r(s) <= cap なら r(s) <= M の
        // 無効合で A に入らない。どちらでも max(M, A) == cap として決めてよく、取って cap 手以内に詰まなければ
        // この合が残る(無効合でも、r(s) > cap なので、これを無駄合にする M2 は値も cap を超えさせる)。
        if (w == 0 && m_cap) {
          return fail(d);
        }
        if (w == 0) {
          const int s2 = len_le(d, cap + 2);
          if (s2 == -2) {
            return kExhausted;
          }
          if (s2 == 0) {
            return fail(d);
          }
        }
        need_exact = need_exact || !m_cap;
      }
    }
    if (!need_exact) {
      return yes();
    }
    // 全応手の L を cap + 2 まで読むと、同じ cap の返却局面の入れ子が続く(v6 unsound rank 3236)。
    const int l_max = product_prunes_ ? cap : cap + 2;
    std::vector<RetResp> rs;
    if (!CollectReturnLengths(n, moves, cap, l_max, f.ret_depth, min_anc, bl, rs) ||
        !AskCaptureQuestions(n, cap, f.ret_depth, min_anc, bl, rs, true)) {
      return kExhausted;
    }
    if (ReturnRuleWithin(rs, cap).within == true) {
      return yes();
    }
    return fail(drops.front());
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
    if (CycleDependent()) {
      return;
    }
    auto& e = tables_->tt[key];
    e.max_no = std::max(e.max_no, cap);
  }

  void StoreYes(const TtKey& key, int cap, Move m, const Bloom& bloom) {
    if (CycleDependent()) {
      return;
    }
    auto& e = tables_->tt[key];
    if (cap < e.min_yes) {
      e.yes_bloom = dep_blooms_.Add(bloom);
      e.min_yes = cap;
      e.best_move = m;
    }
  }

  // 表の node は pool から取り、表を捨てるときは map の破棄で node を1件ずつ辿らず、pool の塊ごと返す。
  // key と値は破棄の要らない型なので、map の破棄を省いてよい。
  struct Tables {
    using TtMap = std::
        unordered_map<TtKey, TtEntry, TtKeyHash, std::equal_to<TtKey>, PoolAllocator<std::pair<const TtKey, TtEntry>>>;
    static_assert(std::is_trivially_destructible_v<TtKey> && std::is_trivially_destructible_v<TtEntry>);

    NodePool tt_pool;
    union {
      TtMap tt;
    };

    Tables() : tt{TtMap::allocator_type{&tt_pool}} {}
    Tables(const Tables&) = delete;
    Tables& operator=(const Tables&) = delete;
    ~Tables() {}  // NOLINT(modernize-use-equals-default): union の map を破棄しない。

    void Release(const std::function<void()>& progress) noexcept { tt_pool.Release(progress); }
  };

  bool product_prunes_{true};
  int retsq_depth_limit_{kRetSqDepthLimit};
  std::uint64_t budget_{0};
  Clock::time_point deadline_;
  std::function<Clock::time_point()> now_{Clock::now};
  std::uint64_t reads_{0};
  std::uint64_t total_reads_{0};
  std::uint64_t table_byte_limit_{std::numeric_limits<std::uint64_t>::max()};
  Bloom base_bloom_;
  Bloom path_bloom_;
  bool exhausted_{false};
  std::uint64_t cutoffs_{0};
  int shortest_floor_{0};
  std::function<void()> progress_;
  std::function<bool(std::uint64_t)> stop_check_;
  // ExactSolver を move しても pool の番地が変わらないように heap に置く。
  std::unique_ptr<Tables> tables_{std::make_unique<Tables>()};
  // 詰みの記録(TtEntry::yes_bloom)が依存した局面。
  BloomStore dep_blooms_;
  std::vector<std::unique_ptr<ReturnPosition>> return_pool_;
  // 返却則で評価中の返却局面の (キー, cap)。
  std::vector<std::pair<TtKey, int>> ret_active_;
  // 今読んでいる局面の部分木が循環で「詰まない」とした返却局面のうち、最も外側のものの ret_active_ の添字。
  // その返却局面の評価を終えるまで、部分木の結果は循環に依りうるので TT に残さない。
  std::size_t cycle_low_{kNoCycle};
};

}  // namespace komori::search::memo_exact

#endif  // KOMORI_SEARCH_PV_MEMO_EXACT_SOLVER_HPP_

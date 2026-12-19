#ifndef KOMORI_SEARCH_PV_MEMO_EXACT_SOLVER_HPP_
#define KOMORI_SEARCH_PV_MEMO_EXACT_SOLVER_HPP_

// メモ定義(script/exact_memo_probe.cpp の --rule airsqv、--rule retsq、--rule
// memo)の厳密探索器。手順構築で打合の有効・無効と 根の手数を判定するのに使う。探索器は exact_memo_probe.cpp
// の複製で、規則を変えるときは両方を直す。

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

/// kAirSqValid は同じ升の無効合へ有効合の手数をそろえ、空中の合を無駄合にしうる規則。
/// kMemo はそれを使わない旧規則で、製品では修復の手順の末尾の置き換えだけが使う。
/// kRetSq は返却則の規則の値で、製品の手順構築の判定はこれで読む。
/// kNoDrop は合をすべて無駄合とみなす規則。値が airsqv の値を超えないので、airsqv の不詰の証明の枝刈りに使う。
enum class Rule { kMemo, kAirSqValid, kRetSq, kNoDrop };

class ExactSolver {
 public:
  using Clock = std::chrono::steady_clock;

  ExactSolver(std::uint64_t budget, Clock::time_point deadline, Rule rule = Rule::kAirSqValid) : rule_{rule} {
    ResetBudget(budget, deadline);
  }
  ExactSolver(ExactSolver&&) = default;
  ExactSolver& operator=(ExactSolver&&) = default;
  // 表が数百万件になると解放だけで秒単位かかるので、塊を返すたびに進捗表示を呼ぶ。
  ~ExactSolver() {
    if (tables_ && progress_) {
      tables_->Release(progress_);
    }
  }

  /// 規則を変えて読み直す。TT と捕獲の詰みの地平は規則ごとに違うので捨て、読みの上限も最初から数える。
  void SwitchRule(Rule rule) {
    // bucket の領域は残す(TableBytes() に数える)。返した node は次の node に使う。
    tables_->tt.clear();
    dep_blooms_ = {};
    tables_->inv_tt.clear();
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
    const auto& tt = tables_->tt;
    const auto& inv_tt = tables_->inv_tt;
    return tt.size() * kNodeBytes + tt.bucket_count() * sizeof(void*) + dep_blooms_.Bytes() +
           inv_tt.size() * kInvNodeBytes + inv_tt.bucket_count() * sizeof(void*);
  }
  /// TT の領域の上限。読みの上限と同じく、超えると読みを打ち切る(`Exhausted()`)。
  void SetTableByteLimit(std::uint64_t limit) { table_byte_limit_ = limit; }
  /// airsqv の玉方の局面を読む前に `bound`(kNoDrop)で読み、詰まなければ不詰とする。`bound` は this より長く生かす。
  void SetNoDropBound(ExactSolver* bound) { no_drop_bound_ = bound; }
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
    if (rule_ != Rule::kRetSq) {
      return WithinBody(n, cap, ret_depth);
    }
    // cycle_low_ はこの局面の部分木が触れた循環だけを表すようにし、兄弟の循環で保存を止めない。
    const std::size_t cycle_saved = std::exchange(cycle_low_, kNoCycle);
    const auto r = WithinBody(n, cap, ret_depth);
    cycle_low_ = std::min(cycle_low_, cycle_saved);
    return r;
  }

  WithinResult WithinBody(Node& n, int cap, int ret_depth) {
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
    if (ret_depth > RetDepthLimit()) {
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
    switch (rule_) {
      case Rule::kMemo:
        return WithinMemoAnd(n, moves, f);
      case Rule::kRetSq:
        return WithinReturnAnd(n, moves, f);
      case Rule::kNoDrop:
        return WithinNoDropAnd(n, moves, f);
      case Rule::kAirSqValid:
        break;
    }
    // airsqv は非合を除かないので、非合に cap - 1 手で詰まない手があれば詰まない。kNoDrop の不詰はこれだけで
    // 示すので、airsqv でも不詰である。詰む非合の下の合の分類を読まずに済む。
    if (no_drop_bound_ != nullptr && !no_drop_bound_->exhausted_) {
      const auto bound = no_drop_bound_->Within(n, cap);
      if (!no_drop_bound_->exhausted_ && !bound.ok) {
        return No(f, bound.min_anc, MOVE_NONE);
      }
    }
    return WithinAnd(n, moves, f);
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

  /// 返却則で、玉方の局面 `n` の打合 `d` が無駄合と読み切れたら true。r(s) が `cap` を超える升は調べない。
  /// L(d) は r(s) までしか読まないので、`cap` で読んで L(d) > cap を示すより浅い。
  bool RetSqFutileDrop(Node& n, Move d, int cap) {
    if (rule_ != Rule::kRetSq || n.GetNodeType() != NodeType::kAndNode) {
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
      if (is_drop(e.move) && IsInterposition(n, e.move)) {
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
    if (const auto it = tables_->inv_tt.find(ikey);
        it != tables_->inv_tt.end() && !dep_blooms_.Intersects(it->second.path_bloom, path_bloom_)) {
      dep_blooms_.OrInto(it->second.path_bloom, inv_dep_path_);
      return it->second.inv;
    }
    const Bloom saved_path = std::exchange(inv_dep_path_, Bloom{});
    const std::uint64_t cut0 = cutoffs_;
    bool path_free = true;
    const bool inv = DropInvalidAfter(n, to_sq(d), move_dropped_piece(d), tp_cap, min_anc, ret_depth, path_free);
    if (!exhausted_ && path_free && cutoffs_ == cut0) {
      tables_->inv_tt.emplace(ikey, InvEntry{inv, dep_blooms_.Add(inv_dep_path_)});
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
    BloomStore::Handle path_bloom;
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
    // 返却則の詰みは、不明の r(s) を長いとみなした値に依りうる。
    if (rule_ != Rule::kRetSq || cutoffs_ == f.cut0) {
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
      if (f.cap == 1 && rule_ == Rule::kRetSq && HasNonDropReply(n)) {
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
      if (n.Pos().legal(ext.move) && !(is_drop(ext.move) && IsInterposition(n, ext.move))) {
        return true;
      }
    }
    return false;
  }

  // 旧メモ定義(script/exact_memo_probe.cpp の --rule memo)の AND 局面。
  WithinResult WithinMemoAnd(Node& n, const std::vector<Move>& moves, const Frame& f) {
    const int cap = f.cap;
    int min_anc = kNoAncDep;
    Bloom union_bl = f.self_bit;
    // 読み1回ごとに作るので、push_back の伸長で確保を繰り返さないよう、最初の追加で全応手分を取る。
    std::vector<Move> drop_blocks;
    std::vector<Move> non_drops;
    for (const Move e : moves) {
      auto& to = is_drop(e) && IsInterposition(n, e) ? drop_blocks : non_drops;
      if (to.empty()) {
        to.reserve(moves.size());
      }
      to.push_back(e);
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
    long_drops.reserve(drop_blocks.size());
    short_drops.reserve(drop_blocks.size());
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

  WithinResult WithinNoDropAnd(Node& n, const std::vector<Move>& moves, const Frame& f) {
    Bloom union_bl = f.self_bit;
    for (const Move e : moves) {
      if (is_drop(e) && IsInterposition(n, e)) {
        continue;
      }
      const auto scope = n.DoMoveScoped(e);
      const auto child = Within(n, f.cap - 1, f.ret_depth);
      if (exhausted_) {
        return kExhausted;
      }
      if (!child.ok) {
        return No(f, child.min_anc, e);
      }
      union_bl |= child.bloom;
    }
    return Yes(f, moves.front(), union_bl);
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
        if (s.drops.empty()) {
          s.drops.reserve(s.moves.size());
        }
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
        if (s.long_drops.empty()) {
          s.long_drops.reserve(s.drops.size());
        }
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

  static constexpr std::size_t kNoCycle = std::numeric_limits<std::size_t>::max();
  bool CycleDependent() const { return cycle_low_ < ret_active_.size(); }

  // 返却則では返却局面の入れ子が cap を減らさない。循環は RetGuard が止めるので、上限はスタックと返却局面の
  // Node(1 つ約 2 MB)を守るためだけにある。
  int RetDepthLimit() const { return rule_ == Rule::kRetSq ? kRetSqDepthLimit : 8; }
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
      WithinResult r{};
      {
        const ReturnDepthScope depth_scope{*this, n};
        r = Within(*ret.node, cap, ret_depth + 1);
      }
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
  // 返却則の判定に使う応手ごとの値。L は上限まで(超えれば上限 + 2)、r は cap まで(超えれば cap + 2)。
  // cap 以下かを問うだけなら、この打ち切った値で定義どおりに計算した答えは正しい(超えた値どうしの比較が
  // 答えを変えるのは、どちらにしても cap を超える応手が残るときだけである)。
  struct RetResp {
    Move move;
    bool drop;
    bool air;
    bool adjacent;
    int L;
    int r;
    bool inv{false};
    bool futile{false};
  };

  /// 返却則の定義どおりに無効合と無駄合の印を付け、残る応手の L の最大を返す。
  static int ReturnRuleValue(std::vector<RetResp>& rs) {
    for (auto& x : rs) {
      x.inv = false;
      for (const auto& o : rs) {
        x.inv = x.inv || (x.drop && o.drop && to_sq(o.move) == to_sq(x.move) && o.L > o.r);
      }
    }
    int m = 0;
    for (const auto& x : rs) {
      if (!x.inv && !x.air) {
        m = std::max(m, x.L);
      }
    }
    int a = 0;
    for (auto& x : rs) {
      x.futile = x.inv && x.r <= m;
      if (x.drop && x.adjacent && !x.futile) {
        a = std::max(a, x.L);
      }
    }
    int m2 = m;
    for (auto& x : rs) {
      if (x.air) {
        x.futile = x.futile || x.L <= std::max(m, a) + 2 || (x.inv && x.r <= std::max(m, a));
        if (!x.futile && !x.inv) {
          m2 = std::max(m2, x.L);
        }
      }
    }
    int v = 0;
    for (auto& x : rs) {
      x.futile = x.futile || (x.inv && x.r <= m2);
      if (!x.futile) {
        v = std::max(v, x.L);
      }
    }
    return v;
  }

  // 玉方の局面 n の応手ごとに、打ち切った L(l_max まで、超えれば l_max + 2)と r を求める。空中の合でない応手は
  // ground_l_max までで打ち切る。false なら打ち切り(exhausted_)。
  bool CollectReturnValues(Node& n,
                           const std::vector<Move>& moves,
                           int cap,
                           int l_max,
                           int ground_l_max,
                           int ret_depth,
                           int& min_anc,
                           Bloom& bl,
                           std::vector<RetResp>& rs) {
    std::array<int, SQ_NB> r_sq;
    r_sq.fill(-1);
    rs.reserve(moves.size());
    for (const Move e : moves) {
      RetResp x{e, is_drop(e) && IsInterposition(n, e), false, false, 0, cap + 2};
      if (x.drop) {
        int delta = 1;
        x.air = IsAirDrop(n, e, delta);
        x.adjacent = delta == 1;
      }
      x.L = (x.air ? l_max : ground_l_max) + 2;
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
            break;
          }
        }
      }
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
    return true;
  }

 private:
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
      (is_drop(e) && IsInterposition(n, e) ? drops : non_drops).push_back(e);
    }
    // 合以外の応手がある cap 0 の局面は、子を読まずに詰まないと決める。根の返却則の読みの約 4 割がこの子の読みだった
    // (v6 unsound rank 2201)。表に残しても引くのに 1 読みかかるので残さない。残すと表の容量で読みが尽きやすくなる。
    if (cap <= 0 && !non_drops.empty()) {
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
        // r(s) > cap なので、無駄合になりうるのは空中の合の L <= max(M, A) + 2 だけで、L == cap + 2 に限る。
        // r(s) が不明なら cutoffs_ が増えているので、ここで返す不詰は保存されない。
        if (!air) {
          return fail(d);
        }
        const int s2 = len_le(d, cap + 2);
        if (s2 == -2) {
          return kExhausted;
        }
        if (s2 == 0) {
          return fail(d);
        }
        need_exact = need_exact || !m_cap;
      }
    }
    if (!need_exact) {
      return yes();
    }
    // cap + 2 まで要るのは空中の合の L だけ。ほかも読むと同じ cap の返却局面の入れ子が続く(v6 unsound rank 3236)。
    std::vector<RetResp> rs;
    if (!CollectReturnValues(n, moves, cap, cap + 2, cap, f.ret_depth, min_anc, bl, rs)) {
      return kExhausted;
    }
    if (ReturnRuleValue(rs) <= cap) {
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
    using InvMap = std::unordered_map<InvKey,
                                      InvEntry,
                                      InvKeyHash,
                                      std::equal_to<InvKey>,
                                      PoolAllocator<std::pair<const InvKey, InvEntry>>>;
    static_assert(std::is_trivially_destructible_v<TtKey> && std::is_trivially_destructible_v<TtEntry>);
    static_assert(std::is_trivially_destructible_v<InvKey> && std::is_trivially_destructible_v<InvEntry>);

    NodePool tt_pool;
    NodePool inv_pool;
    union {
      TtMap tt;
    };
    union {
      InvMap inv_tt;
    };

    Tables() : tt{TtMap::allocator_type{&tt_pool}}, inv_tt{InvMap::allocator_type{&inv_pool}} {}
    Tables(const Tables&) = delete;
    Tables& operator=(const Tables&) = delete;
    ~Tables() {}  // NOLINT(modernize-use-equals-default): union の map を破棄しない。

    void Release(const std::function<void()>& progress) noexcept {
      tt_pool.Release(progress);
      inv_pool.Release(progress);
    }
  };

  ExactSolver* no_drop_bound_{nullptr};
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
  // ExactSolver を move しても pool の番地が変わらないように heap に置く。
  std::unique_ptr<Tables> tables_{std::make_unique<Tables>()};
  // 詰みの記録(TtEntry::yes_bloom)と無効合の判定の結果(InvEntry::path_bloom)が依存した局面。
  BloomStore dep_blooms_;
  // 計算中の無効合の判定が依存した局面。
  Bloom inv_dep_path_;
  std::vector<std::unique_ptr<ReturnPosition>> return_pool_;
  // 返却則で評価中の返却局面の (キー, cap)。
  std::vector<std::pair<TtKey, int>> ret_active_;
  // 今読んでいる局面の部分木が循環で「詰まない」とした返却局面のうち、最も外側のものの ret_active_ の添字。
  // その返却局面の評価を終えるまで、部分木の結果は循環に依りうるので TT に残さない。
  std::size_t cycle_low_{kNoCycle};
};

}  // namespace komori::search::memo_exact

#endif  // KOMORI_SEARCH_PV_MEMO_EXACT_SOLVER_HPP_

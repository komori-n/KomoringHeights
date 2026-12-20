#ifndef KOMORI_SEARCH_CONSTRUCT_PORT_RETSQ_ORACLE_HPP_
#define KOMORI_SEARCH_CONSTRUCT_PORT_RETSQ_ORACLE_HPP_

#include <atomic>
#include <cassert>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "komori/search/construct/port/pv_core_port.hpp"
#include "komori/search/monitor/search_monitor.hpp"
#include "komori/search/pv/memo_exact_solver.hpp"
#include "komori/search/pv/memo_line.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/typedefs.hpp"

namespace komori::search {

namespace detail {
/// 返却則の読みで進んだ node 数を monitor から戻した数へ足す、唯一の場所。
inline void AddRolledBackNodes(SearchMonitor& monitor, std::uint64_t nodes) {
  monitor.AddRolledBack(nodes);
}
}  // namespace detail

/// 破棄までにこのスレッドで進んだ node 数を monitor の数から戻す。返却則の読みは読み数の上限で抑えるので、node 数の
/// 枠に数えない。数えると読みが短縮の局所枠を使い切り、縮めた証明を捨てる(v6 unsound 778 の 9d7d 4d4c の後)。
class NodeRollback {
 public:
  explicit NodeRollback(PvCorePort& core)
      : monitor_{core.Monitor()},
        thread_nodes_{monitor_.ThreadCounter(core.ThreadId())},
        started_nodes_{thread_nodes_->load(std::memory_order_relaxed)} {}
  ~NodeRollback() {
    const std::uint64_t spent_nodes = thread_nodes_->load(std::memory_order_relaxed) - started_nodes_;
    thread_nodes_->fetch_sub(spent_nodes, std::memory_order_relaxed);
    detail::AddRolledBackNodes(monitor_, spent_nodes);
  }
  NodeRollback(const NodeRollback&) = delete;
  NodeRollback& operator=(const NodeRollback&) = delete;

 private:
  SearchMonitor& monitor_;
  std::atomic_uint64_t* thread_nodes_;
  std::uint64_t started_nodes_;
};

/// 返却則の読み 1 回の結果。`kMate` は詰みを見つけたこと、`kNoMate` は読み切って詰まないこと、`kUnknown` は
/// 読みの上限か返却局面の入れ子の打切りで決まらなかったこと。
struct RetSqAnswer {
  enum class Kind { kMate, kNoMate, kUnknown };

  Kind kind{Kind::kUnknown};
  /// `Shortest` の値(詰みの手数、詰まなければ -1、尽きたら -2)。`Within` では cap。
  int len{-2};
  Move best{MOVE_NONE};
  /// 読みの上限が尽きたか(尽きた段は次の `ResetBudget` まで残る)。
  bool budget_out{false};
  /// 返却局面の入れ子を打ち切った読みが基準の後にあったか。
  bool cut_off{false};

  bool IsMate() const { return kind == Kind::kMate; }
  bool IsNoMate() const { return kind == Kind::kNoMate; }
  bool IsUnknown() const { return kind == Kind::kUnknown; }
  /// 尽きも打切りもなく読み切った。`kMate` でも入れ子が決まっていないことがある。
  bool Settled() const { return !budget_out && !cut_off; }
};

/**
 * 構築が返却則の読みを問う入口。node の戻し、読み数の計上、読み切りの判定をここへ集める。
 * 箇所ごとの読みの上限と読む順は呼び出し側が決める。
 */
class RetSqOracle {
 public:
  using Rule = memo_exact::Rule;

  struct Options {
    /// 破棄のときに読み数を足す先。
    std::uint64_t* reads_sink{nullptr};
    /// 破棄までの node 数を monitor から戻す。
    bool roll_back_nodes{false};
  };

  RetSqOracle(PvCorePort& core, std::uint64_t read_limit, Rule rule = Rule::kRetSq)
      : RetSqOracle{core, read_limit, rule, Options{}} {}
  RetSqOracle(PvCorePort& core, std::uint64_t read_limit, Rule rule, Options options)
      : core_{&core}, reads_sink_{options.reads_sink}, solver_{core.MakeMemoExactSolver(read_limit, rule)} {
    if (options.roll_back_nodes) {
      rollback_.emplace(core);
    }
  }
  /// core を持たない独立の solver 用。node の戻しと返却局面の戻しは使えない。
  explicit RetSqOracle(memo_exact::ExactSolver&& solver)
      : core_{nullptr}, reads_sink_{nullptr}, solver_{std::move(solver)} {}
  RetSqOracle(RetSqOracle&& other) noexcept
      : core_{other.core_},
        reads_sink_{std::exchange(other.reads_sink_, nullptr)},
        solver_{std::move(other.solver_)},
        cut_base_{other.cut_base_},
        returned_{std::move(other.returned_)} {
    // 戻しの対象は元の oracle が作った時点からなので、移した後は元が持つ。
    assert(!other.rollback_);
  }
  RetSqOracle(const RetSqOracle&) = delete;
  RetSqOracle& operator=(const RetSqOracle&) = delete;
  RetSqOracle& operator=(RetSqOracle&&) = delete;
  ~RetSqOracle() {
    if (reads_sink_ != nullptr) {
      *reads_sink_ += solver_.TotalReads();
    }
    for (const auto& position : returned_) {
      RollBack(position->nodes.load(std::memory_order_relaxed));
    }
  }

  /// 探索器そのものが要る設定(停止判定、表の上限、経路の局面)と、最短手数の列挙。読みの結果の判定には使わない。
  memo_exact::ExactSolver& Solver() { return solver_; }
  const memo_exact::ExactSolver& Solver() const { return solver_; }

  std::uint64_t TotalReads() const { return solver_.TotalReads(); }

  void ResetBudget(std::uint64_t budget) {
    solver_.ResetBudget(budget, memo_exact::ExactSolver::Clock::time_point::max());
  }
  /// 打切りの基準を今の数へ置く。以後の `cut_off` はここからの打切りだけを表す。
  void Rebase() { cut_base_ = solver_.Cutoffs(); }

  RetSqAnswer Within(Node& n, int cap, int ret_depth = 0) {
    const auto r = solver_.Within(n, cap, ret_depth);
    RetSqAnswer a = Flags();
    a.len = cap;
    a.best = r.best;
    a.kind = r.ok ? RetSqAnswer::Kind::kMate : (a.Settled() ? RetSqAnswer::Kind::kNoMate : RetSqAnswer::Kind::kUnknown);
    return a;
  }

  RetSqAnswer Shortest(Node& n, int max_cap, int ret_depth = 0) {
    const int len = solver_.Shortest(n, max_cap, ret_depth);
    return FromShortest(len);
  }

  /// 合駒 `pt` を取り返した局面(返却局面)の最短手数。返却局面の node 数は monitor から戻す。
  RetSqAnswer ShortestReturned(Node& n, PieceType pt, int max_cap) {
    memo_exact::ReturnPosition returned{n, pt};
    const int len = solver_.Shortest(*returned.node, max_cap, /*ret_depth=*/1);
    RollBack(returned.nodes.load(std::memory_order_relaxed));
    return FromShortest(len);
  }

  /// 返却局面を作って持つ。返却局面の node 数は破棄のときに monitor から戻す。戻り値は `WithinReturned` の番号。
  std::size_t AddReturned(Node& n, PieceType pt) {
    returned_.push_back(std::make_unique<memo_exact::ReturnPosition>(n, pt));
    return returned_.size() - 1;
  }
  RetSqAnswer WithinReturned(std::size_t index, int cap) {
    return Within(*returned_[index]->node, cap, /*ret_depth=*/1);
  }

  /// 合 `d` が返却則で無駄合か(`RetSqFutileDrop`)。決まらなければ `kUnknown`。
  RetSqAnswer FutileDrop(Node& n, Move d, int cap) {
    const bool futile = solver_.RetSqFutileDrop(n, d, cap);
    RetSqAnswer a = Flags();
    a.len = cap;
    a.kind =
        futile ? RetSqAnswer::Kind::kMate : (a.Settled() ? RetSqAnswer::Kind::kNoMate : RetSqAnswer::Kind::kUnknown);
    return a;
  }

  /// 合 `d` が無効合か(旧メモ定義の `IsDropInvalidGeneral`)。`kMate` が無効合。
  RetSqAnswer DropInvalid(Node& n, Move d, int max_l_cap) {
    int min_anc = memo_exact::kNoAncDep;
    const bool invalid = solver_.IsDropInvalidGeneral(n, d, max_l_cap, min_anc);
    RetSqAnswer a = Flags();
    a.len = max_l_cap;
    a.kind =
        invalid ? RetSqAnswer::Kind::kMate : (a.Settled() ? RetSqAnswer::Kind::kNoMate : RetSqAnswer::Kind::kUnknown);
    return a;
  }

  /// これまでの読みが全て読み切りだったか(尽きも打切りもない)。
  bool AllSettled() const { return !solver_.Exhausted() && solver_.Cutoffs() == 0; }
  std::uint64_t CutoffCount() const { return solver_.Cutoffs(); }
  /// これまでに打切りがあったか。
  bool AnyCutOff() const { return solver_.Cutoffs() != 0; }
  /// 読みの上限が尽きているか。
  bool BudgetOut() const { return solver_.Exhausted(); }

  /// `len` 手の詰みを読み切った後に、根 `n` の最短手順を取り出す。
  std::optional<MovesFromRoot> ExtractShortestLine(Node& n, int len, std::uint64_t step_budget) {
    return memo_exact::ExtractRetSqShortestLine(solver_, n, len, step_budget);
  }

 private:
  RetSqAnswer Flags() const {
    RetSqAnswer a;
    a.budget_out = solver_.Exhausted();
    a.cut_off = solver_.Cutoffs() != cut_base_;
    return a;
  }

  RetSqAnswer FromShortest(int len) {
    RetSqAnswer a = Flags();
    a.len = len;
    a.kind = len >= 0 ? RetSqAnswer::Kind::kMate
                      : (len == -2 || !a.Settled() ? RetSqAnswer::Kind::kUnknown : RetSqAnswer::Kind::kNoMate);
    return a;
  }

  void RollBack(std::uint64_t nodes) {
    assert(core_ != nullptr);
    detail::AddRolledBackNodes(core_->Monitor(), nodes);
  }

  PvCorePort* core_;
  std::uint64_t* reads_sink_;
  // solver_ より後に破棄して、読みの node を全て数えてから戻す。
  std::optional<NodeRollback> rollback_;
  memo_exact::ExactSolver solver_;
  std::uint64_t cut_base_{0};
  std::vector<std::unique_ptr<memo_exact::ReturnPosition>> returned_;
};

}  // namespace komori::search

#endif  // KOMORI_SEARCH_CONSTRUCT_PORT_RETSQ_ORACLE_HPP_

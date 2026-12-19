#ifndef KOMORI_SEARCH_CONSTRUCT_PORT_PROOF_CYCLE_REPAIR_HPP_
#define KOMORI_SEARCH_CONSTRUCT_PORT_PROOF_CYCLE_REPAIR_HPP_

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "komori/common/defer.hpp"
#include "komori/search/construct/port/proof_state_table.hpp"
#include "komori/search/construct/port/pv_core_port.hpp"
#include "komori/search/pv/budget/stop_reason.hpp"
#include "komori/search/pv/fail_safe_pv.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/move_picker.hpp"
#include "komori/shogi/moves.hpp"
#include "komori/shogi/node.hpp"

namespace komori::search {

struct ProofRepairLimits {
  /// `LazyProofWalker` の先読みのメモの件数の合計の上限。1件12 byte で、表の空きを含め約256 MiBに収まる。
  std::uint64_t max_memo_states{16777216};
  /// 1局面を証明し直す回数の上限。
  std::uint32_t max_attempts{2};
  /// 根以外の局面1つを証明し直す有限探索の node 上限。
  /// 成功する探索は大半が数千 node 以内で終わる。ただし dificulu 10 では、262,144 node で失敗した局面から
  /// 祖先へ失敗が連鎖し、根まで不健全になった。2,097,152 node なら連鎖の起点の大半を証明し直せる。
  std::uint64_t non_root_nodes{2097152};
  /// 根を証明し直す有限探索のnode上限。
  std::uint64_t root_nodes{4000000};
  /// 有限探索のnodeの合計上限。根が健全にならない問題では、修復はこの上限まで探索してから書込みを取り消す。
  std::uint64_t total_nodes{160000000};
  /// 有限探索のnodeの合計がこれ以上になってから、`give_up_failed_percent` による打切りを判定する。
  /// 上限まで使う失敗が数回続いただけで打ち切らないよう、`non_root_nodes` の16倍とする。
  std::uint64_t give_up_min_nodes{33554432};
  /// 証明できなかった探索が使った node 割合（%）がこの値以上で打ち切り、修復書込みを全て取り消す（0 は無効）。
  /// 健全になる問題は失敗割合が低く抑えられるため、見込みのない修復を早期に打ち切る基準として 70 を置く。
  std::uint32_t give_up_failed_percent{70};
  /// 書込み取消しの記録数（通常TT）の上限。1件40 byte。超えたら打ち切り、修復の書込みを全て取り消す。
  std::size_t max_undo_records{16000000};
  /// 修復が通常TTの外で使うメモリの上限（byte）。`LazyProofWalker::MemoryBytes` の概算が超えたら、以後は証明し
  /// 直さず、先読みのメモも止める。値は手順構築が TT の外で使う合計を 1 GB 未満に保つよう定めた概算で、RSS
  /// の保証値ではない。
  std::uint64_t max_bytes{896ULL << 20};
  /// 手順のORを、より短い詰みで証明し直す（`LazyProofWalker::Shorten`）自局面の手数の上限。
  MateLen shorten_len{31};
  /// 根の手数がこれ未満なら `Shorten` しない。短い詰みは修復の後の手順構築で縮められ、ここで node を使うと
  /// node 上限つきの探索が stop 時の証明を完成できなくなる。
  MateLen shorten_min_root_len{101};
  /// `Shorten` の有限探索1回の node 上限。dificulu 12 では、31手の証明を19手へ縮めるのに約2.4万 node を使った。
  std::uint64_t shorten_nodes{1048576};
  /// `Shorten` の node の合計上限。最短の局面では探索が上限まで使って失敗するので、約8局面分とする。
  std::uint64_t shorten_total_nodes{8388608};
  /// `ShortenTailByMemo` で、手順の OR 1局面にメモ定義の短い詰みがあるかを調べる読みの上限。
  std::uint64_t memo_tail_reads{4194304};
  /// `ShortenTailByMemo` の読みの合計上限。
  std::uint64_t memo_tail_total_reads{16777216};
};

/// 証明の修復の結果。診断行に出す。
struct ProofRepairStats {
  std::uint64_t states_visited{0};  ///< 子を集めた回数
  std::uint32_t reproved{0};        ///< 不健全なOR局面を、自局面の手数以内の詰み探索で証明し直せた回数
  std::uint32_t reprove_failed{0};
  std::uint32_t relaxed{0};      ///< 自局面の手数では詰まず、親から渡された上限まで緩めて証明し直せた回数
  std::uint32_t invalidated{0};  ///< 取り除いたTTのentry数
  std::uint64_t search_nodes{0};
  std::uint64_t failed_nodes{0};           ///< 有限探索のうち、証明できなかった探索で使ったnode数
  std::uint32_t walk_len{0};               ///< 証明をたどって作った手順の手数。作れなければ0
  std::uint64_t walk_lookahead_states{0};  ///< たどりの先読みで手数を求めた局面の数
  std::string walk_stop;                   ///< 手順を作れなかった理由と、止まるまでの手順。作れれば空
  bool root_sound{false};                  ///< 手順を作れたか
  std::uint64_t attempt_states{0};         ///< 終了時の `attempts_` の件数
  std::uint64_t peak_bytes{0};             ///< 修復が通常TTの外で使ったメモリの概算の最大値
  /// 上限に達した理由。`kRepairMemory` は `max_bytes` に達したこと、`kRepairMemo` は先読みのメモが件数かメモリの
  /// 上限に達し、以後のメモを止めたこと。
  PvStopReasons stops;
  bool truncated{false};  ///< 取消し記録数・メモリ・node の上限、停止要求、見込み無しの判定で証明し直しを止めたか
  bool gave_up{false};
  bool rolled_back{false};
  std::size_t undo_records{0};
  std::uint64_t elapsed_ms{0};
  std::uint64_t unwalkable_or{0};   ///< 証明し直してもたどれなかったOR局面の延べ数
  std::uint64_t unwalkable_and{0};  ///< たどれない受けがあり、たどれないとしたAND局面の延べ数
  std::uint64_t memo_states{0};     ///< 終了時の先読みのメモの件数
  std::uint32_t shortened{0};       ///< `Shorten` が自局面をより短い手数で証明し直せた回数
  std::uint64_t shorten_nodes{0};
  std::uint32_t memo_tail_shortened{0};  ///< `ShortenTailByMemo` が手順から除いた手数
  std::uint64_t memo_tail_reads{0};
};

inline std::string FormatProofRepairStats(const ProofRepairStats& stats) {
  std::ostringstream os;
  os << "pv proof repair: mode=lazy walk_len=" << stats.walk_len << " collects=" << stats.states_visited
     << " unwalkable_or=" << stats.unwalkable_or << " unwalkable_and=" << stats.unwalkable_and
     << " reproved=" << stats.reproved << " reprove_failed=" << stats.reprove_failed << " relaxed=" << stats.relaxed
     << " invalidated=" << stats.invalidated << " search_nodes=" << stats.search_nodes
     << " failed_nodes=" << stats.failed_nodes << " gave_up=" << stats.gave_up << " truncated=" << stats.truncated
     << " walk_lookahead_states=" << stats.walk_lookahead_states << " memo_states=" << stats.memo_states
     << " memo_limit_hit=" << stats.stops.Has(PvStopReason::kRepairMemo) << " undo_records=" << stats.undo_records
     << " attempt_states=" << stats.attempt_states << " peak_mib=" << (stats.peak_bytes >> 20)
     << " memory_limit_hit=" << stats.stops.Has(PvStopReason::kRepairMemory) << " shortened=" << stats.shortened
     << " shorten_nodes=" << stats.shorten_nodes << " memo_tail_shortened=" << stats.memo_tail_shortened
     << " memo_tail_reads=" << stats.memo_tail_reads << " rolled_back=" << stats.rolled_back
     << " elapsed_ms=" << stats.elapsed_ms;
  if (!stats.walk_stop.empty()) {
    os << " walk_stop=" << stats.walk_stop;
  }
  return os.str();
}

namespace detail {

struct ProofChildren {
  /// ORは証明に使える子（自局面の pv_move、証明を持つ子を手数の短い順、証明の無い子）、ANDは全ての子
  std::vector<Move> moves;
  /// `moves` の各子が証明を持たなければならない手数の上限
  std::vector<MateLen> bounds;
  /// `moves` の先頭のうち、証明を持つ（TTにあるか組み立てた）子の数
  std::size_t proven{0};
  /// ANDに上限以内の証明が無い子があるか、ORに証明に使える子が無い
  bool broken{false};
};

/// 最上段の展開（AND）で、遅延展開が一覧に出していない合駒も含め全ての受けを一覧に出す。全ての手を走査済みでなければ
/// false。一覧は先の合駒がTTで確定したときだけ次の合駒を出すので、先の合駒をTTに無い1手詰めで健全とみなすと、
/// 後の合駒を調べずにANDを健全と判定してしまう。
inline bool RevealAllReplies(PvCorePort& core, const Node& n) {
  return n.GetNodeType() != NodeType::kAndNode || core.GetTopExpansion().RevealAll();
}

/// `bound` 手以内の詰みを示す `n` の証明の子を、`bound` より1手以上短い証明を持つものに限って集める。
/// ORは証明を持つ子（pv_move はANDの証明が無ければ受けの後から組み立てる）を先に、証明の無い子を後に置く。
/// 証明の無い子は、調べるときに受けの後の証明から判定する。1手詰めは先をTTに保存しないことがあるので数える。
/// 上限1のORは、1手詰めの手だけを子にする。王手を1つずつ調べると、詰まない王手の数だけ局面を訪れる。
inline ProofChildren CollectProofChildren(PvCorePort& core, Node& n, MateLen bound) {
  ProofChildren out;
  if (n.GetDepth() + 1 >= kMaxDepthFromRoot) {
    out.broken = true;
    return out;
  }
  const bool is_or = n.GetNodeType() == NodeType::kOrNode;
  if (bound <= MateLen::Zero()) {
    // 0手の詰みは、受けの無いANDだけ。
    out.broken = is_or || MoveList<LEGAL_ALL>{n.Pos()}.size() > 0;
    return out;
  }
  const MateLen child_bound = bound - 1;
  if (is_or && child_bound == MateLen::Zero()) {
    if (const Move mate = FindMateInOneNearFirst(n); mate != MOVE_NONE) {
      out.moves.push_back(mate);
      out.bounds.push_back(MateLen::Zero());
      out.proven = 1;
    } else {
      out.broken = true;
    }
    return out;
  }
  const auto mate_in_one = [&](Move move) {
    const auto child = n.DoMoveScoped<kSkipRepetitionJudge>(move);
    return FindMateInOneNearFirst(n) != MOVE_NONE;
  };
  std::vector<std::pair<MateLen, Move>> proven;
  std::vector<Move> unknown;
  {
    const ScopedPortExpansion scope{core, n, VisitState::kRevisited, MateLen::MaxLen()};
    if (!RevealAllReplies(core, n)) {
      out.broken = true;
      return out;
    }
    const auto view = core.GetTopExpansion().GetView();
    for (std::uint32_t i = 0; i < view.Size(); ++i) {
      const auto result = view.GetResult(i);
      const Move move = view.GetMove(i);
      MateLen len = MateLen{1};
      if (result.Pn() == 0) {
        len = result.GetProvenData().len;
      } else if (is_or) {
        if (result.Dn() != 0) {
          unknown.push_back(move);
        }
        continue;
      } else if (!mate_in_one(move)) {
        out.broken = true;
        return out;
      }
      // TTの子の手数は上界で、1手詰めの子に長い証明だけが残ることがある。ANDを不健全とすると、同じ盤面で
      // 持駒の劣る正しい証明までまとめて消し、それを使う別のORを壊す。
      if (len > child_bound && !is_or && child_bound >= MateLen{1} && mate_in_one(move)) {
        len = MateLen{1};
      }
      if (len > child_bound) {
        if (!is_or) {
          out.broken = true;
          return out;
        }
        continue;
      }
      proven.emplace_back(len, move);
    }
  }
  if (!is_or) {
    for (const auto& [len, move] : proven) {
      out.moves.push_back(move);
      out.bounds.push_back(len);
    }
    out.proven = out.moves.size();
    return out;
  }

  std::stable_sort(proven.begin(), proven.end(),
                   [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
  if (const Move pv_move = core.LookupOwnPvMove(n); pv_move != MOVE_NONE) {
    const auto it =
        std::find_if(proven.begin(), proven.end(), [pv_move](const auto& item) { return item.second == pv_move; });
    if (it != proven.end()) {
      std::rotate(proven.begin(), it, it + 1);
    } else if (const auto u = std::find(unknown.begin(), unknown.end(), pv_move); u != unknown.end()) {
      unknown.erase(u);
      if (const auto len = core.ProvenLenAfter(n, pv_move); len && *len <= child_bound) {
        proven.emplace(proven.begin(), *len, pv_move);
      }
    }
  }
  if (proven.empty() && unknown.empty()) {
    if (const Move mate_in_one = FindMateInOneNearFirst(n); mate_in_one != MOVE_NONE) {
      proven.emplace_back(MateLen::Zero(), mate_in_one);
    }
  }
  out.proven = proven.size();
  out.broken = proven.empty() && unknown.empty();
  for (const auto& [len, move] : proven) {
    out.moves.push_back(move);
  }
  out.moves.insert(out.moves.end(), unknown.begin(), unknown.end());
  out.bounds.assign(out.moves.size(), child_bound);
  return out;
}

/// 手数の上限なしで、証明を持つ子だけを集める。
inline ProofChildren CollectProofChildren(PvCorePort& core, Node& n) {
  ProofChildren out = CollectProofChildren(core, n, MateLen::MaxLen());
  out.moves.resize(out.proven);
  out.bounds.resize(out.proven);
  out.broken = out.moves.empty();
  return out;
}

/**
 * 証明 DAG の全体を検証せず、根からたどる局面だけを調べて手順を作る（lazy walk）。
 *
 * ORは、受けが全て上限以内の証明を持つ子（`OrCandidates`）のうち、受けの上限の最長が短いものから、先読みで
 * 終局までたどれる（`LookaheadLen`）最初の子を選ぶ。ANDは、受けを全て比べ、先読みでたどった手数の最も長い受けを
 * 選ぶ（`LookaheadReply`）。たどれない受けを1つでも持つANDはたどれないとする。受けを飛ばすと玉方の最長の受けを
 * 落とし、短い手順を返す。
 * どの子もたどれないORは、たどれない子の証明を取り除き、自局面の上限以内で証明し直して集め直す。詰まなければ
 * 親から渡された上限まで緩める。直せなかったORの証明は取り除く。残すと、親を証明し直す探索がまた使う。
 *
 * 子の上限は親の上限より1手以上短いので、たどる手順も先読みも同じ局面を2度通らない。手順は `ValidatePvSuffix`
 * で検証する。TTへの書込みは取消しの区間で行い、手順が作れたときだけ残す。
 * 手順構築全体の node 上限・取消し記録数・メモリの上限に達したら、以後は証明し直さず、TTの証明だけでたどる。
 * 先読みのメモが上限に達したら、以後はメモに書かず、深い先読みを `GreedyWalkLen` で数える。
 */
class LazyProofWalker {
 public:
  LazyProofWalker(PvCorePort& core, Node& n, MateLen len, const ProofRepairLimits& limits, ProofRepairStats* stats)
      : core_{core}, n_{n}, len_{len}, limits_{limits}, stats_{*stats} {}

  /// 根（OR、呼出し前後で同状態）から手順を作る。作れないか、外部の停止要求で止まれば nullopt。
  std::optional<MovesFromRoot> Walk() {
    core_.BeginTtWriteUndo();
    std::optional<MovesFromRoot> pv;
    {
      const auto undo = Defer([&] {
        for (std::size_t i = 0; i < pv_depth_; ++i) {
          n_.UndoMove();
        }
        pv_depth_ = 0;
      });
      pv = WalkFromRoot();
    }
    if (std::string error; pv && !ValidatePvSuffix(n_, *pv, &error)) {
      stats_.walk_stop = "invalid:" + error;
      pv.reset();
    }
    if (stopped_) {
      pv.reset();
      stats_.truncated = true;
    }
    stats_.undo_records = core_.TtWriteUndoRecords();
    stats_.peak_bytes = std::max(stats_.peak_bytes, MemoryBytes());
    stats_.attempt_states = attempts_.size();
    stats_.states_visited = collects_;
    stats_.walk_lookahead_states = walk_len_.Size() + greedy_len_.Size();
    stats_.memo_states = walk_len_.Size() + greedy_len_.Size() + unwalkable_.Size();
    stats_.root_sound = pv.has_value();
    if (pv) {
      ShortenTailByMemo(*pv);
      core_.CommitTtWriteUndo();
    } else {
      // 取り除いた証明が fallback の手順の材料を失わせるので、全て元へ戻す。
      core_.RollbackTtWriteUndo();
      stats_.rolled_back = true;
    }
    return pv;
  }

 private:
  /// ORの子の候補と、その後のANDの上限
  struct Candidate {
    Move move{MOVE_NONE};
    MateLen bound{MateLen::Zero()};
    /// 受けの上限の最長に1手を足した手数（受けが無ければ0）
    MateLen reply_len{MateLen::Zero()};
  };

  std::optional<MovesFromRoot> WalkFromRoot() {
    MovesFromRoot pv;
    MateLen bound = len_;
    while (true) {
      if (pv.size() + 1 >= kMaxDepthFromRoot) {
        stats_.walk_stop = "depth";
        return std::nullopt;
      }
      std::optional<std::pair<Move, MateLen>> step;
      if (n_.GetNodeType() == NodeType::kOrNode) {
        Shorten();
        step = OrStep(bound, nullptr, /*greedy=*/false);
      } else {
        step = LookaheadReply(bound);
        if (step && step->first == MOVE_NONE) {
          return pv;
        }
      }
      if (!step) {
        if (!stopped_) {
          stats_.walk_stop = (n_.GetNodeType() == NodeType::kOrNode ? "or_unwalkable,ply=" : "and_unwalkable,ply=") +
                             std::to_string(pv.size());
        }
        return std::nullopt;
      }
      bound = step->second;
      n_.DoMove(step->first);
      ++pv_depth_;
      pv.Push(step->first);
    }
  }

  /**
   * 現局面（OR、親から渡された上限 `limit`）の手と、その後のANDの上限。候補（`OrCandidates`）を受けの上限の最長が
   * 短い順に、その後をたどれるものが見つかるまで試す。`greedy` なら先読みせず最初の候補を返す。どれもたどれなければ
   * 証明し直して集め直す。`len` には、たどった手数に1を足した値を書く。
   */
  std::optional<std::pair<Move, MateLen>> OrStep(MateLen limit, std::optional<std::uint32_t>* len, bool greedy) {
    while (!stopped_) {
      MateLen bound = limit;
      if (const auto own = core_.LookupOwnProvenLen(n_); own && *own < bound) {
        bound = *own;
      }
      std::vector<Move> unwalkable;
      auto candidates = OrCandidates(bound, greedy, &unwalkable);
      std::stable_sort(candidates.begin(), candidates.end(),
                       [](const Candidate& lhs, const Candidate& rhs) { return lhs.reply_len < rhs.reply_len; });
      for (const auto& candidate : candidates) {
        if (greedy) {
          return std::pair<Move, MateLen>{candidate.move, candidate.bound};
        }
        n_.DoMove(candidate.move);
        const auto child_len = LookaheadLen(candidate.bound);
        n_.UndoMove();
        if (child_len) {
          if (len != nullptr) {
            *len = *child_len + 1;
          }
          return std::pair<Move, MateLen>{candidate.move, candidate.bound};
        }
        unwalkable.push_back(candidate.move);
      }
      if (stopped_ || !CanReprove()) {
        break;
      }
      // 不健全なANDの子の証明を残すと、証明し直す探索がそれをまた使う。
      for (const Move move : unwalkable) {
        n_.DoMove(move);
        stats_.invalidated += core_.InvalidateTtProven(n_);
        n_.UndoMove();
      }
      if (Reprove(bound) || (bound < limit && Relax(limit))) {
        continue;
      }
      if (CanReprove()) {
        stats_.invalidated += core_.InvalidateTtProven(n_);
      }
      break;
    }
    ++stats_.unwalkable_or;
    return std::nullopt;
  }

  /**
   * 現局面（OR、上限 `bound`）の子のうち、受けが全て上限以内の証明を持つものを `CollectProofChildren` の順に返す。
   * 証明を持つ子は全て返し、証明の無い子は、証明を持つ子がどれも使えないときに最初の1つだけ返す。`first_only` なら
   * 最初の1つで止める。使えない証明を持つ子は `broken` に積む。
   */
  std::vector<Candidate> OrCandidates(MateLen bound, bool first_only, std::vector<Move>* broken) {
    std::vector<Candidate> out;
    const auto children = Collect(bound);
    if (children.broken) {
      return out;
    }
    for (std::size_t i = 0; i < children.moves.size(); ++i) {
      if (i >= children.proven && !out.empty()) {
        break;
      }
      n_.DoMove(children.moves[i]);
      const auto replies = AndChildren(children.bounds[i]);
      n_.UndoMove();
      if (!replies) {
        if (i < children.proven) {
          broken->push_back(children.moves[i]);
        }
        continue;
      }
      Candidate candidate{children.moves[i], children.bounds[i], MateLen::Zero()};
      for (const auto& reply : *replies) {
        candidate.reply_len = std::max(candidate.reply_len, reply.second + 1);
      }
      out.push_back(candidate);
      if (first_only) {
        break;
      }
    }
    return out;
  }

  /// 現局面（AND）の全ての受けと、その上限（TTの証明手数か、1手詰めなら1）。`bound` より1手以上短い証明の無い
  /// 受けがあれば nullopt。
  std::optional<std::vector<std::pair<Move, MateLen>>> AndChildren(MateLen bound) {
    const auto children = Collect(bound);
    if (children.broken) {
      return std::nullopt;
    }
    std::vector<std::pair<Move, MateLen>> out;
    out.reserve(children.moves.size());
    for (std::size_t i = 0; i < children.moves.size(); ++i) {
      out.emplace_back(children.moves[i], children.bounds[i]);
    }
    return out;
  }

  /// `CollectProofChildren` を呼び、ときどき外部の停止要求を見る。
  ProofChildren Collect(MateLen bound) {
    if (++collects_ % kStopCheckInterval == 0 && core_.ShouldStopShared()) {
      stopped_ = true;
    }
    if (stopped_) {
      ProofChildren broken;
      broken.broken = true;
      return broken;
    }
    return CollectProofChildren(core_, n_, bound);
  }

  /**
   * 現局面（AND）の受けを、その後をたどった手数（`LookaheadLen`）の最も長いものに決める。子の上限はTTの証明手数で、
   * 取られるだけの合駒では実際の手数より数百手長いことがあるので、上限だけでは比べない。たどった手数は上限を超えない
   * ので、上限がそれまでの最長以下の子は調べない。受けが無ければ `MOVE_NONE` を返す。`len` には、選んだ受けから
   * たどった手数に1を足した値を書く（受けが無ければ0、たどれなければ nullopt）。
   */
  std::optional<std::pair<Move, MateLen>> LookaheadReply(MateLen bound, std::optional<std::uint32_t>* len = nullptr) {
    auto children = AndChildren(bound);
    if (!children) {
      ++stats_.unwalkable_and;
      return std::nullopt;
    }
    if (children->empty()) {
      if (len != nullptr) {
        *len = 0;
      }
      return std::pair<Move, MateLen>{MOVE_NONE, MateLen::Zero()};
    }
    std::stable_sort(children->begin(), children->end(),
                     [](const auto& lhs, const auto& rhs) { return rhs.second < lhs.second; });
    std::optional<std::pair<Move, MateLen>> best;
    std::uint32_t best_len = 0;
    for (const auto& child : *children) {
      if (best && child.second.Len() <= best_len) {
        break;
      }
      n_.DoMove(child.first);
      const auto child_len = LookaheadLen(child.second);
      n_.UndoMove();
      if (!child_len) {
        ++stats_.unwalkable_and;
        return std::nullopt;
      }
      if (!best || *child_len > best_len) {
        best = child;
        best_len = *child_len;
      }
    }
    if (len != nullptr) {
      *len = best_len + 1;
    }
    return best;
  }

  /// 現局面（上限 `bound`）から、ORは `OrStep`、ANDは `LookaheadReply` で終局までたどった手数。たどれなければ
  /// nullopt。メモが上限に達したか深さが上限に達したら、その先は `GreedyWalkLen` で数える。
  std::optional<std::uint32_t> LookaheadLen(MateLen bound) {
    const PvValidationState state{n_.BoardKey(), n_.OrHand()};
    if (const auto len = walk_len_.Find(state)) {
      return len->Len();
    }
    if (stopped_ || unwalkable_.Find(state)) {
      return std::nullopt;
    }
    if (memo_full_ || lookahead_depth_ >= kMaxLookaheadDepth) {
      return GreedyWalkLen(bound);
    }
    ++lookahead_depth_;
    std::optional<std::uint32_t> len;
    if (n_.GetNodeType() == NodeType::kOrNode) {
      if (n_.GetDepth() + 1 < kMaxDepthFromRoot) {
        OrStep(bound, &len, /*greedy=*/false);
      }
    } else {
      LookaheadReply(bound, &len);
    }
    --lookahead_depth_;
    // たどれないという判定は、証明し直しで変わるので `unwalkable_` に分けて、証明し直すたびに捨てる。
    Remember(len ? walk_len_ : unwalkable_, state, MateLen{len.value_or(0)});
    return len;
  }

  /// 現局面（上限 `bound`）から、ORは最初の候補、ANDは上限の最も長い受けを選んで終局までたどった手数。たどれなければ
  /// nullopt。局面の上限は局面ごとに決まるので、手数を局面ごとに `greedy_len_` へ残して使い回す。
  std::optional<std::uint32_t> GreedyWalkLen(MateLen bound) {
    std::vector<PvValidationState> path;
    std::optional<std::uint32_t> tail;
    std::size_t depth = 0;
    while (!stopped_) {
      const PvValidationState state{n_.BoardKey(), n_.OrHand()};
      if (const auto len = greedy_len_.Find(state)) {
        tail = len->Len();
        break;
      }
      if (n_.GetDepth() + 1 >= kMaxDepthFromRoot) {
        break;
      }
      path.push_back(state);
      const auto step = GreedyStep(bound);
      if (!step) {
        break;
      }
      if (step->first == MOVE_NONE) {
        tail = 0;
        break;
      }
      bound = step->second;
      n_.DoMove(step->first);
      ++depth;
    }
    for (std::size_t i = 0; i < depth; ++i) {
      n_.UndoMove();
    }
    if (!tail) {
      return std::nullopt;
    }
    // `path[i]` は、終局かメモにあった局面（`depth` 手先）から `depth - i` 手手前の局面。
    for (std::size_t i = path.size(); i-- > 0;) {
      Remember(greedy_len_, path[i], MateLen{*tail + static_cast<std::uint32_t>(depth - i)});
    }
    return *tail + static_cast<std::uint32_t>(depth);
  }

  std::optional<std::pair<Move, MateLen>> GreedyStep(MateLen bound) {
    if (n_.GetNodeType() == NodeType::kOrNode) {
      return OrStep(bound, nullptr, /*greedy=*/true);
    }
    const auto children = AndChildren(bound);
    if (!children) {
      return std::nullopt;
    }
    std::pair<Move, MateLen> longest{MOVE_NONE, MateLen::Zero()};
    for (const auto& child : *children) {
      if (longest.first == MOVE_NONE || longest.second < child.second) {
        longest = child;
      }
    }
    return longest;
  }

  /// `table` に書く。メモの件数かメモリが上限に達するなら、書かずに以後のメモを止める。
  void Remember(ProofStateTable& table, const PvValidationState& state, MateLen len) {
    if (memo_full_) {
      return;
    }
    const std::uint64_t states = walk_len_.Size() + greedy_len_.Size() + unwalkable_.Size();
    if (states >= limits_.max_memo_states ||
        MemoryBytes() - table.Bytes() + table.PeakBytesAfterPut() > limits_.max_bytes) {
      memo_full_ = true;
      stats_.stops.Set(PvStopReason::kRepairMemo);
      return;
    }
    table.Put(state, len);
    stats_.peak_bytes = std::max(stats_.peak_bytes, MemoryBytes());
  }

  /// 証明し直してよいか。上限に達したら、以後は証明し直さない。
  bool CanReprove() {
    if (closed_ || no_reprove_) {
      return false;
    }
    if (stats_.search_nodes >= limits_.total_nodes || core_.TtWriteUndoRecords() >= limits_.max_undo_records ||
        PvWorkBudget::TotalExhausted(core_.TotalPvNodes()) || core_.UndoGcStopped() || MemoryLimitHit()) {
      closed_ = true;
      stats_.truncated = true;
      return false;
    }
    return true;
  }

  /// 現局面（OR）を自局面の上限 `bound` 以内で証明し直す。
  bool Reprove(MateLen bound) {
    auto& attempts = attempts_[PvValidationState{n_.BoardKey(), n_.OrHand()}];
    if (attempts >= limits_.max_attempts) {
      return false;
    }
    ++attempts;
    return ProveWithin(bound);
  }

  /// 現局面（OR）を、親から渡された上限 `limit` まで緩めて証明し直す。自局面の証明が残っていると、探索がそれを
  /// 使ってまた短い手数を返すので取り除く。
  bool Relax(MateLen limit) {
    auto& attempts = attempts_[PvValidationState{n_.BoardKey(), n_.OrHand()}];
    if (!CanReprove() || attempts >= limits_.max_attempts + 2) {
      return false;
    }
    ++attempts;
    const auto mark = core_.MarkTtWriteUndo();
    const std::uint32_t removed = core_.InvalidateTtProven(n_);
    if (!ProveWithin(limit)) {
      core_.RollbackTtWriteUndoTo(mark);
      return false;
    }
    stats_.invalidated += removed;
    ++stats_.relaxed;
    return true;
  }

  /**
   * 手順のOR（現局面）の自局面の手数が `shorten_len` 以下なら、2手短い詰みを探し、見つかる限り自局面の証明を
   * 書き換える。主探索が残した証明は最短とは限らず、たどるだけでは長い証明がそのまま手順になる。
   * 先読みの中では行わない。先読みは手順の数十倍の局面を訪れ、node の合計上限を手順の末尾に届く前に使い切る。
   */
  void Shorten() {
    if (len_ < limits_.shorten_min_root_len) {
      return;
    }
    const auto own = core_.LookupOwnProvenLen(n_);
    if (!own || *own > limits_.shorten_len) {
      return;
    }
    MateLen bound = *own;
    while (bound >= MateLen{3} && !shorten_closed_ && !stopped_ && CanReprove() &&
           stats_.shorten_nodes < limits_.shorten_total_nodes) {
      const MateLen target = bound - 2;
      const std::uint64_t node_limit =
          std::min({limits_.shorten_nodes, limits_.shorten_total_nodes - stats_.shorten_nodes, SearchBudget(false)});
      const auto mark = core_.MarkTtWriteUndo();
      std::uint64_t spent = 0;
      const auto proof =
          core_.SearchWithinNodes(n_, node_limit, &spent, target, /*explore_to_len=*/true, UndoByteEnd());
      stats_.shorten_nodes += spent;
      if (!proof) {
        // 停止要求は、短縮だけを止める。手順は今の証明でたどれる。
        shorten_closed_ = true;
        core_.RollbackTtWriteUndoTo(mark);
        return;
      }
      if (proof->Pn() != 0 || proof->GetProvenData().len > target || core_.UndoGcStopped()) {
        // 詰まない探索も上限つきの不詰をTTに残し、後の探索や手数の比較を誤らせる。
        core_.RollbackTtWriteUndoTo(mark);
        return;
      }
      core_.StoreTt(n_, *proof);
      // 先読みのメモは書き換える前の証明をたどった手数で、子の手や受けの選択を誤らせる。
      walk_len_.Clear();
      greedy_len_.Clear();
      unwalkable_.Clear();
      // 探索はTTの不健全な証明も使うので、短い証明がたどれるかを、証明し直さずに確かめる。
      no_reprove_ = true;
      const bool walkable = LookaheadLen(proof->GetProvenData().len).has_value();
      no_reprove_ = false;
      if (!walkable) {
        core_.RollbackTtWriteUndoTo(mark);
        walk_len_.Clear();
        greedy_len_.Clear();
        unwalkable_.Clear();
        return;
      }
      core_.CommitTtWriteUndoTo(mark);
      ++stats_.shortened;
      bound = proof->GetProvenData().len;
    }
  }

  /**
   * 手順の末尾 `shorten_len` 手以内の OR を深い順に調べ、メモ定義で2手以上短い詰みがあれば、最も浅いそのような
   * 局面から先をメモ定義の手順に替える。`Shorten` の探索は無駄合も手数に数えるので、無駄合の枝を含む短い詰み
   * (dificulu 12 の 970 手目の局面)を証明できない。替えた末尾は TT の証明を持たないが、後段は手順の検証だけで
   * PV の候補にする。読みが上限に達したら、それより浅い局面は調べない。
   */
  void ShortenTailByMemo(MovesFromRoot& pv) {
    const std::size_t size = pv.size();
    if (len_ < limits_.shorten_min_root_len || size < 5) {
      return;
    }
    const std::size_t tail = std::min<std::size_t>(size, limits_.shorten_len.Len());
    // 手順は詰みで終わるので、OR から残りが奇数手の局面。
    const std::size_t shallowest = size - tail + (tail + 1) % 2;
    // 手順はできたので、先読みのメモは要らない。空けた領域を探索器の TT に使う。
    walk_len_.Clear();
    greedy_len_.Clear();
    unwalkable_.Clear();
    AttemptMap{}.swap(attempts_);
    std::size_t played = 0;
    const auto undo = Defer([&] {
      for (; played > 0; --played) {
        n_.UndoMove();
      }
    });
    const std::size_t deepest = size - 5;
    for (; played < deepest; ++played) {
      n_.DoMove(pv[played]);
    }
    // メモ定義の短い詰みがある局面の手数と、その最短手数と初手。
    struct Start {
      std::size_t ply;
      int len;
      Move move;
    };
    std::vector<Start> starts;
    while (played >= shallowest) {
      if (MemoTailBudget() == 0) {
        break;
      }
      auto solver = MakeMemoTailSolver({});
      // 上限の手数から直接読むより、短い手数から順に読むほうが読みが少ない(dificulu 12 の 970 手目で約半分)。
      const int len = solver.Shortest(n_, static_cast<int>(size - played) - 2);
      const bool ok = len > 0;
      stats_.memo_tail_reads += solver.TotalReads();
      if (solver.Exhausted()) {
        break;
      }
      if (ok && solver.Cutoffs() == 0) {
        // 直前の Shortest が TT に残した結果を引くだけなので、読みはほとんど増えない。
        if (const Move move = solver.Within(n_, len).best; move != MOVE_NONE) {
          starts.push_back({played, len, move});
        }
      }
      if (played < shallowest + 2) {
        break;
      }
      n_.UndoMove();
      n_.UndoMove();
      played -= 2;
    }
    for (auto it = starts.rbegin(); it != starts.rend(); ++it) {
      for (; played > it->ply; --played) {
        n_.UndoMove();
      }
      for (; played < it->ply; ++played) {
        n_.DoMove(pv[played]);
      }
      MovesFromRoot line;
      line.Push(it->move);
      bool built = false;
      {
        const auto scope = n_.DoMoveScoped(it->move);
        built = AppendMemoLine(it->len - 1, line, {n_.BoardKey()});
      }
      if (!built || played + line.size() >= size) {
        continue;
      }
      MovesFromRoot shortened = pv;
      shortened.clear_after(static_cast<std::uint32_t>(played));
      for (const Move move : line) {
        shortened.Push(move);
      }
      for (; played > 0; --played) {
        n_.UndoMove();
      }
      if (ValidatePvSuffix(n_, shortened, nullptr)) {
        stats_.memo_tail_shortened = static_cast<std::uint32_t>(size - shortened.size());
        pv = shortened;
        return;
      }
    }
  }

  /// `pending` は、まだ `stats_.memo_tail_reads` に足していない読み。
  std::uint64_t MemoTailBudget(std::uint64_t pending = 0) const {
    const std::uint64_t spent = std::min(stats_.memo_tail_reads + pending, limits_.memo_tail_total_reads);
    return std::min(limits_.memo_tail_reads, limits_.memo_tail_total_reads - spent);
  }

  /// メモ定義の探索器。TT には、先読みのメモを捨てた後の修復のメモリ上限の残りを使う。
  /// LongestMemoReply は合駒を自分の手数で比べるので、旧メモ定義で読む。airsqv では dificulu 12 の 970 手目を
  /// 予算内に読み切れない。
  memo_exact::ExactSolver MakeMemoTailSolver(const std::vector<Key>& path) {
    auto solver = core_.MakeMemoExactSolver(MemoTailBudget(), memo_exact::Rule::kMemo);
    const std::uint64_t used = MemoryBytes();
    solver.SetTableByteLimit(limits_.max_bytes > used ? limits_.max_bytes - used : 0);
    for (const Key key : path) {
      solver.AddBaseBloom(key);
    }
    return solver;
  }

  /**
   * メモ定義で `rem` 手以内に詰む現局面から、攻方は最短の手、玉方は無駄合を除いた最長の応手を選んで手順を `line`
   * へ足す。`path` は手順の始めから現局面までの局面。exact_memo_probe の shortest-line と同じ選び方で、局面ごとに
   * 新しい探索器を使う(探索器の不詰は経路に依る)。TT が大きいので探索器は1つずつ作り、手を戻して選び直さない。
   */
  bool AppendMemoLine(int rem, MovesFromRoot& line, std::vector<Key> path) {
    std::size_t played = 0;
    const auto undo = Defer([&] {
      for (; played > 0; --played) {
        n_.UndoMove();
      }
    });
    while (true) {
      if (MemoTailBudget() == 0 || n_.GetDepth() + 2 >= kMaxDepthFromRoot) {
        return false;
      }
      Move next = MOVE_NONE;
      int next_rem = 0;
      {
        auto solver = MakeMemoTailSolver(path);
        const auto spend = Defer([&] { stats_.memo_tail_reads += solver.TotalReads(); });
        if (n_.GetNodeType() == NodeType::kOrNode) {
          const int len = solver.Shortest(n_, rem);
          if (len < 0 || solver.Cutoffs() != 0) {
            return false;
          }
          next = solver.Within(n_, len).best;
          next_rem = len - 1;
        } else {
          const auto moves = memo_exact::LegalMovesOrdered(n_);
          if (rem == 0 || moves.empty()) {
            return n_.Pos().in_check();
          }
          const auto reply = LongestMemoReply(solver, moves, rem);
          if (!reply) {
            return false;
          }
          next = reply->second;
          next_rem = reply->first;
        }
      }
      if (next == MOVE_NONE) {
        // 応手が全て無駄合なら、ここで詰み。
        return n_.GetNodeType() == NodeType::kAndNode;
      }
      n_.DoMove(next);
      ++played;
      line.Push(next);
      path.push_back(n_.BoardKey());
      rem = next_rem;
    }
  }

  /// 現局面（AND）の無駄合でない応手のうち、メモ定義の手数が最長のものと、その手数。応手が全て無駄合なら MOVE_NONE。
  /// 読み切れないか、`rem` 手以内に詰まない応手があれば nullopt。
  std::optional<std::pair<int, Move>> LongestMemoReply(memo_exact::ExactSolver& solver,
                                                       const std::vector<Move>& moves,
                                                       int rem) {
    const auto reset = [&] {
      solver.ResetBudget(MemoTailBudget(solver.TotalReads()), memo_exact::ExactSolver::Clock::time_point::max());
    };
    std::vector<std::pair<int, Move>> replies;
    for (const Move move : moves) {
      int len = 0;
      {
        const auto scope = n_.DoMoveScoped(move);
        reset();
        len = solver.Shortest(n_, rem - 1);
      }
      if (len == -2 || solver.Cutoffs() != 0) {
        return std::nullopt;
      }
      replies.emplace_back(len, move);
    }
    const auto is_drop_block = [&](Move move) { return is_drop(move) && IsInterposition(n_, move); };
    // 長い応手から試す。同じ手数なら合駒でない応手を先にする。無駄合の判定は高いので、選ぶ候補にだけ行う。
    std::stable_sort(replies.begin(), replies.end(), [&](const auto& lhs, const auto& rhs) {
      return lhs.first != rhs.first ? lhs.first > rhs.first : is_drop_block(lhs.second) < is_drop_block(rhs.second);
    });
    for (const auto& reply : replies) {
      if (is_drop_block(reply.second)) {
        int min_anc = memo_exact::kNoAncDep;
        reset();
        const bool invalid = solver.IsDropInvalidGeneral(n_, reply.second, rem + 1, min_anc);
        if (solver.Exhausted() || solver.Cutoffs() != 0) {
          return std::nullopt;
        }
        if (invalid) {
          continue;
        }
      }
      if (reply.first < 0) {
        return std::nullopt;
      }
      return reply;
    }
    return std::pair{0, MOVE_NONE};
  }

  /// 現局面（OR）を `bound` 手以内の詰み探索で証明する。成功すれば結果をTTへ書き、失敗すればTTを呼出しの前へ戻す。
  bool ProveWithin(MateLen bound) {
    const bool is_root = pv_depth_ == 0 && lookahead_depth_ == 0;
    const auto mark = core_.MarkTtWriteUndo();
    std::uint64_t spent = 0;
    // explore_to_len が false だと、手数の上限つきの探索は最初の反復で止まる。
    const auto proof =
        core_.SearchWithinNodes(n_, SearchBudget(is_root), &spent, bound, /*explore_to_len=*/true, UndoByteEnd());
    stats_.search_nodes += spent;
    if (!proof) {
      stopped_ = true;
      core_.RollbackTtWriteUndoTo(mark);
      return false;
    }
    if (proof->Pn() == 0 && proof->GetProvenData().len <= bound && !core_.UndoGcStopped()) {
      // SearchWithinNodes は探索起点の結果を TT へ書かないため、証明した局面自身の結果をここで書く。
      core_.StoreTt(n_, *proof);
      core_.CommitTtWriteUndoTo(mark);
      ++stats_.reproved;
      // 証明し直しで、たどれなかった局面がたどれるようになりうる。
      unwalkable_.Clear();
      return true;
    }
    core_.RollbackTtWriteUndoTo(mark);
    ++stats_.reprove_failed;
    stats_.failed_nodes += spent;
    if (limits_.give_up_failed_percent > 0 && stats_.search_nodes >= limits_.give_up_min_nodes &&
        stats_.failed_nodes * 100 >= stats_.search_nodes * limits_.give_up_failed_percent) {
      stats_.gave_up = true;
      closed_ = true;
      stats_.truncated = true;
    }
    return false;
  }

  std::uint64_t SearchBudget(bool is_root) const {
    const std::uint64_t total_remaining = PvWorkBudget::TotalRemaining(core_.TotalPvNodes());
    const std::uint64_t remaining = limits_.total_nodes - std::min(stats_.search_nodes, limits_.total_nodes);
    // 探索は1 nodeあたり1件ほど書込みを記録する。記録の残りをnode上限にして、上限を大きく超えないようにする。
    const std::uint64_t undo_room =
        limits_.max_undo_records - std::min<std::uint64_t>(core_.TtWriteUndoRecords(), limits_.max_undo_records);
    return std::min({is_root ? limits_.root_nodes : limits_.non_root_nodes, remaining, undo_room, total_remaining});
  }

  /// 通常TTの外で使うメモリの概算（byte）。先読みの再帰が持つ子の配列は、深さの上限まで最大の指し手数で埋まると
  /// して固定で見積もる。
  std::uint64_t MemoryBytes() const {
    return walk_len_.Bytes() + greedy_len_.Bytes() + unwalkable_.Bytes() + AttemptBytes() + kStackBytes +
           core_.TtWriteUndoBytes();
  }

  std::uint64_t AttemptBytes() const {
    return attempts_.size() * kAttemptBytes + attempts_.bucket_count() * sizeof(void*);
  }

  /// 探索が取消しの区間に使ってよい領域（byte）。探索の後にメモと `attempts_` がそれぞれ1件伸びる分を見込む。
  /// `attempts_` の bucket 配列は取り直す間に新旧が同時にあり、新しい配列は2倍強になる。
  std::uint64_t UndoByteEnd() const {
    const std::uint64_t attempts =
        AttemptBytes() + kAttemptBytes + (3 * attempts_.bucket_count() + 128) * sizeof(void*);
    const std::uint64_t tables = walk_len_.PeakBytesAfterPut() + greedy_len_.PeakBytesAfterPut() +
                                 unwalkable_.PeakBytesAfterPut() + attempts + kStackBytes;
    return limits_.max_bytes > tables ? limits_.max_bytes - tables : 0;
  }

  bool MemoryLimitHit() {
    stats_.peak_bytes = std::max(stats_.peak_bytes, MemoryBytes());
    if (core_.TtWriteUndoPeakBytes() > UndoByteEnd()) {
      stats_.stops.Set(PvStopReason::kRepairMemory);
      return true;
    }
    return false;
  }

  /// `LookaheadLen` の再帰の深さの上限。thread の stack を使い切らないよう、深い先は `GreedyWalkLen` で数える
  static constexpr std::uint32_t kMaxLookaheadDepth = 1024;
  /// 停止要求を見る、子を集めた回数の間隔
  static constexpr std::uint64_t kStopCheckInterval = 4096;
  /// 指し手数は将棋の合法手の最大（593）を切り上げた値。
  static constexpr std::uint64_t kMaxMovesPerState = 600;
  static constexpr std::uint64_t kStackBytes =
      kMaxLookaheadDepth * kMaxMovesPerState * (sizeof(Candidate) + sizeof(std::pair<Move, MateLen>) + sizeof(Move));

  using AttemptMap = std::unordered_map<PvValidationState, std::uint32_t, PvValidationStateHash>;
  /// `AttemptMap` の node 1件の領域。値、次の node へのポインタ、malloc の管理領域 8 byte の和を
  /// 16 byte 単位に切り上げる。
  static constexpr std::uint64_t kAttemptBytes = (sizeof(void*) + sizeof(AttemptMap::value_type) + 8 + 15) / 16 * 16;

  PvCorePort& core_;
  Node& n_;
  const MateLen len_;
  const ProofRepairLimits& limits_;
  ProofRepairStats& stats_;

  /// `LookaheadLen` が求めた、局面から終局までの手数
  ProofStateTable walk_len_;
  /// `GreedyWalkLen` が求めた、局面から終局までの手数
  ProofStateTable greedy_len_;
  /// 最後の証明し直しより後に、`LookaheadLen` がたどれないと判定した局面
  ProofStateTable unwalkable_;
  AttemptMap attempts_;
  std::size_t pv_depth_{0};
  std::uint32_t lookahead_depth_{0};
  std::uint64_t collects_{0};
  bool memo_full_{false};
  /// 上限に達し、以後は証明し直さない
  bool closed_{false};
  /// 外部の停止要求で止まった
  bool stopped_{false};
  /// `Shorten` の探索が停止要求で止まり、以後は短縮しない
  bool shorten_closed_{false};
  /// `Shorten` が短い証明をたどれるか確かめている間は、証明し直さない
  bool no_reprove_{false};
};

}  // namespace detail

/// `ConstructPv` の前に根局面 `n`（OR、呼出し前後で同状態）から TT の証明を直し、`walked_pv` へ証明をたどった
/// 手順を書く（`LazyProofWalker`）。手順を作れないときは TT を呼出し前へ戻す（fallback が残存証明を使うため）。
/// 他 thread が TT へ書き込む区間では呼べない。
inline ProofRepairStats RepairUnsoundProofs(PvCorePort& core,
                                            Node& n,
                                            MateLen len,
                                            const ProofRepairLimits& limits = {},
                                            std::optional<MovesFromRoot>* walked_pv = nullptr) {
  const auto started = std::chrono::steady_clock::now();
  PvWorkBudget::TotalScope total_scope{core.TotalPvNodes(), core.PvTotalNodeLimit()};
  ProofRepairStats stats;
  std::optional<MovesFromRoot> pv = detail::LazyProofWalker{core, n, len, limits, &stats}.Walk();
  stats.walk_len = pv ? static_cast<std::uint32_t>(pv->size()) : 0;
  if (walked_pv != nullptr) {
    *walked_pv = std::move(pv);
  }
  stats.elapsed_ms = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count());
  return stats;
}

}  // namespace komori::search

#endif  // KOMORI_SEARCH_CONSTRUCT_PORT_PROOF_CYCLE_REPAIR_HPP_

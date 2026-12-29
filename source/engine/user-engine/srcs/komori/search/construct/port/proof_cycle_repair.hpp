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
#include "komori/search/construct/port/short_mate_reader.hpp"
#include "komori/search/pv/budget/memory_budget.hpp"
#include "komori/search/pv/budget/stop_reason.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/fail_safe_pv.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/move_picker.hpp"
#include "komori/shogi/moves.hpp"
#include "komori/shogi/node.hpp"

namespace komori::search {

class LazyProofWalkerTest;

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
  /// 証明の手の後のANDから証明し直す有限探索（`ReproveAfterPvMove`）のnodeの合計上限。dificulu 13
  /// では、消えた深い証明を1つ直すのに約570万 node を使った。
  std::uint64_t pv_move_nodes{16000000};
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
  /// 選んだ受けの後に探す短い詰みの手数の上限。
  std::uint32_t short_mate_len{15};
  /// 短い詰みを探す、1局面の読みの上限。玉方は見込みの長い受けを選ぶので、短い詰みを見つけられない受けがあると、選び
  /// 直した先で必ずそれを選ぶ。最短の手順を作るときの上限も兼ねる。
  std::uint64_t short_mate_reads{65536};
  /// 線を初めてたどるときの、1局面の読みの上限。最後までたどれた線だけを `short_mate_reads` で調べ直す。
  std::uint64_t short_mate_quick_reads{4096};
  /// 短い詰みの読みの合計の上限。長い手順では、最長と確かめる前にこの上限で終わる。dificulu 10 の最も長い手順は、約15M
  /// 読みで見つかることがある。
  std::uint64_t short_mate_total_reads{16777216};
  /// `Rewalk` は、根での見込みのこの割合（%）より短い線を手順にせず、ほかの受けを選び直す。見込みの長い受けに短い
  /// 詰みが次々に見つかる間は、できる線が本来の手順よりずっと短い。
  std::uint32_t rewalk_min_percent{75};
  /// `Rewalk` の前に、`pv_nodes` と `pv_total_nodes` の残りをこの量まで広げる。初回の `ResolveMate` は、枠を使い切って
  /// 失敗することが多い。短い詰みの読みは、1読みを約4 node として総枠にも数える。余りは続く改善段が使う。
  std::uint64_t rewalk_nodes{32000000};
  std::uint64_t rewalk_total_nodes{80000000};
  /// `Rewalk` のために、手順構築の間も残しておく先読みのメモの上限（byte）。超えたら捨て、`Rewalk` で数え直す。
  std::uint64_t kept_memo_bytes{128ULL << 20};
};

/// 証明の修復の結果。診断行に出す。
struct ProofRepairStats {
  std::uint64_t states_visited{0};  ///< 子を集めた回数
  std::uint32_t reproved{0};        ///< 不健全なOR局面を、自局面の手数以内の詰み探索で証明し直せた回数
  std::uint32_t reprove_failed{0};
  std::uint32_t relaxed{0};           ///< 自局面の手数では詰まず、親から渡された上限まで緩めて証明し直せた回数
  std::uint32_t pv_move_reproved{0};  ///< `reproved` のうち、証明の手の後のANDから証明し直せた回数
  std::uint64_t pv_move_nodes{0};     ///< `search_nodes` のうち、証明の手の後のANDからの探索で使ったnode数
  std::uint32_t invalidated{0};       ///< 取り除いたTTのentry数
  std::uint64_t search_nodes{0};
  std::uint64_t failed_nodes{0};           ///< 有限探索のうち、証明できなかった探索で使ったnode数
  std::uint32_t walk_len{0};               ///< 証明をたどって作った手順の手数。作れなければ0
  std::uint32_t reselects{0};              ///< 手順にならないと分かった線を捨てて、根から手を選び直した回数
  std::uint32_t short_mates{0};            ///< 読んで見つけた短い詰みの数
  std::uint64_t short_mate_reads{0};       ///< 短い詰みを探した読みの数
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
};

inline std::string FormatProofRepairStats(const char* name, const ProofRepairStats& stats) {
  std::ostringstream os;
  os << name << ": mode=lazy walk_len=" << stats.walk_len << " reselects=" << stats.reselects
     << " short_mates=" << stats.short_mates << " short_mate_reads=" << stats.short_mate_reads
     << " collects=" << stats.states_visited << " unwalkable_or=" << stats.unwalkable_or
     << " unwalkable_and=" << stats.unwalkable_and << " reproved=" << stats.reproved
     << " reprove_failed=" << stats.reprove_failed << " relaxed=" << stats.relaxed
     << " pv_move_reproved=" << stats.pv_move_reproved << " pv_move_nodes=" << stats.pv_move_nodes
     << " invalidated=" << stats.invalidated << " search_nodes=" << stats.search_nodes
     << " failed_nodes=" << stats.failed_nodes << " gave_up=" << stats.gave_up << " truncated=" << stats.truncated
     << " walk_lookahead_states=" << stats.walk_lookahead_states << " memo_states=" << stats.memo_states
     << " memo_limit_hit=" << stats.stops.Has(PvStopReason::kRepairMemo) << " undo_records=" << stats.undo_records
     << " attempt_states=" << stats.attempt_states << " peak_mib=" << (stats.peak_bytes >> 20)
     << " memory_limit_hit=" << stats.stops.Has(PvStopReason::kRepairMemory) << " shortened=" << stats.shortened
     << " shorten_nodes=" << stats.shorten_nodes << " rolled_back=" << stats.rolled_back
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

}  // namespace detail

/**
 * 証明 DAG の全体を検証せず、根からたどる局面だけを調べて手順を作る（lazy walk）。
 *
 * ORは、受けが全て上限以内の証明を持つ子（`OrCandidates`）のうち、受けの上限の最長が短いものから、先読みで
 * 終局までたどれる（`LookaheadLen`）最初の子を選ぶ。ANDは、受けを全て比べ、先読みでたどった手数の最も長い受けを
 * 選ぶ（`LookaheadReply`）。たどれない受けを1つでも持つANDはたどれないとする。受けを飛ばすと玉方の最長の受けを
 * 落とし、短い手順を返す。
 * どの子もたどれないORは、たどれない子の証明を取り除き、自局面の上限以内で証明し直して集め直す。node 上限で
 * 決まらなければ、証明の手の後のANDから証明し直す。それでも詰まなければ親から渡された上限まで緩める。直せなかった
 * ORの証明は取り除く。残すと、親を証明し直す探索がまた使う。
 *
 * 子の上限は親の上限より1手以上短いので、たどる手順も先読みも同じ局面を2度通らない。手順は `ValidatePvSuffix`
 * で検証する。TTへの書込みは取消しの区間で行い、手順が作れたときだけ残す。
 * 手順構築全体の node 上限・取消し記録数・メモリの上限に達したら、以後は証明し直さず、TTの証明だけでたどる。
 * 先読みのメモが上限に達したら、以後はメモに書かず、深い先読みを `GreedyWalkLen` で数える。
 *
 * 先読みの手数は見込みで、実際より長いことがある。TTの証明は最短とは限らず、短く詰む受けの後に長い証明しか無いことが
 * ある。先読みのメモは盤面と攻方の持駒だけで引くので、別の経路で数えた手数が、今の経路では千日手になってたどれない
 * こともある。見込みだけで選ぶと、玉方は短く詰む受けを選び、攻方はその詰みを見逃す。そこで `Rewalk` は、見込みを
 * 確かめながら根から繰り返したどり、見つけた最も長い手順を返す。
 *
 * - 見込みの最も長い受けをたどりながら、受けの後に短い詰みを探し（`ShortMateReader`）、あればその手数で比べ直す
 * - 今までの最長を超えないか、先をたどれないと分かったら、見込みを直しながら根へ戻ってたどり直す（`ReturnToRoot`）
 * - 受けが全て短く詰むと分かったら、残りを最短の手順にする（`ShortestTail`）
 * - 短い詰みは、線の全体を粗く探してから、最後までたどれた線だけを十分に探し直す（`quick_`）
 * - 根の見込みが今までの最長以下になるか、読みの上限に達したら終わる
 */
class LazyProofWalker {
 public:
  LazyProofWalker(PvCorePort& core, Node& n, MateLen len, const ProofRepairLimits& limits = {})
      : core_{core},
        n_{n},
        len_{len},
        limits_{limits},
        short_mates_{core, {limits.short_mate_quick_reads, limits.short_mate_reads, limits.short_mate_total_reads}} {}

  /// `ConstructPv` の前に、根局面（呼出し前後で同状態）から TT の証明を直しながら手順を作る。作れないか、
  /// 外部の停止要求で止まれば、TT を呼出し前へ戻して nullopt を返す（fallback が残存証明を使うため）。
  /// 他 thread が TT へ書き込む区間では呼べない。`Rewalk` も同じ。
  std::optional<MovesFromRoot> Walk() {
    const auto started = Clock::now();
    const PvWorkBudget::TotalScope total_scope{core_.TotalPvNodes(), core_.PvTotalNodeLimit()};
    std::optional<MovesFromRoot> pv = WalkInUndoRegion();
    if (memos_.Bytes() > limits_.kept_memo_bytes) {
      memos_ = Memos{};
    }
    stats_.elapsed_ms = MillisecondsSince(started);
    return pv;
  }

  /// `Walk` で作った手順 `pv` を、先読みの見込みを確かめながらたどり直した手順。たどり直せなければ `pv`。
  MovesFromRoot Rewalk(MovesFromRoot pv) {
    const auto started = Clock::now();
    PvWorkBudget::EnsureRemaining(core_.Monitor().NodeCount(), limits_.rewalk_nodes);
    PvWorkBudget::EnsureTotalRemaining(core_.TotalPvNodes(), limits_.rewalk_total_nodes);
    ShareBytesWithConstruction();
    stats_ = {};
    rewalking_ = true;
    closed_ = false;
    collects_ = 0;
    if (auto rewalked = WalkInUndoRegion()) {
      pv = std::move(*rewalked);
    }
    stats_.short_mates = short_mates_.Found();
    stats_.short_mate_reads = short_mates_.TotalReads();
    // 続く構築へ領域を空ける。
    memos_ = Memos{};
    stats_.walk_len = static_cast<std::uint32_t>(pv.size());
    stats_.elapsed_ms = MillisecondsSince(started);
    return pv;
  }

  /// 最後に呼んだ `Walk` か `Rewalk` の結果。
  const ProofRepairStats& Stats() const { return stats_; }

 private:
  friend class LazyProofWalkerTest;

  using Clock = std::chrono::steady_clock;
  using ProofChildren = detail::ProofChildren;
  using ProofStateTable = detail::ProofStateTable;

  /// ORの子の候補と、その後のANDの上限
  struct Candidate {
    Move move{MOVE_NONE};
    MateLen bound{MateLen::Zero()};
    /// 受けの上限の最長に1手を足した手数（受けが無ければ0）
    MateLen reply_len{MateLen::Zero()};
  };

  /// 先読みのメモ。
  struct Memos {
    ProofStateTable walk_len;    ///< `LookaheadLen` が求めた、局面から終局までの手数
    ProofStateTable greedy_len;  ///< `GreedyWalkLen` が求めた、局面から終局までの手数
    ProofStateTable unwalkable;  ///< 最後の証明し直しより後に、`LookaheadLen` がたどれないと判定した局面

    std::uint64_t Size() const { return walk_len.Size() + greedy_len.Size() + unwalkable.Size(); }
    std::uint64_t Bytes() const { return walk_len.Bytes() + greedy_len.Bytes() + unwalkable.Bytes(); }
    /// それぞれに次の1件を入れるまでに使う領域の最大（byte）。
    std::uint64_t PeakBytesAfterPut() const {
      return walk_len.PeakBytesAfterPut() + greedy_len.PeakBytesAfterPut() + unwalkable.PeakBytesAfterPut();
    }
  };

  /// 証明し直す有限探索の結果。`kUndecided` は、上限で止まって詰むか決まらなかったこと。
  enum class Reproof : std::uint8_t { kProven, kFailed, kUndecided };

  /// 手順の1手。
  struct Step {
    Move move{MOVE_NONE};
    MateLen bound{MateLen::Zero()};  ///< 指した後の局面の上限
  };

  static std::uint64_t MillisecondsSince(Clock::time_point started) {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count());
  }

  PvValidationState State() const { return {n_.BoardKey(), n_.OrHand()}; }
  /// 手順の先の現局面に、親から渡された上限。
  MateLen PathBound() const { return path_.empty() ? len_ : path_.back().bound; }

  void Advance(const Step& step) {
    n_.DoMove(step.move);
    path_.push_back(step);
  }
  void Retract() {
    n_.UndoMove();
    path_.pop_back();
  }

  /// 取消しの区間の中で根からたどって検証した手順。作れなければ、TTを戻して nullopt を返す。
  std::optional<MovesFromRoot> WalkInUndoRegion() {
    core_.BeginTtWriteUndo();
    std::optional<MovesFromRoot> pv = rewalking_ ? WalkLongest() : WalkOnce();
    if (kept_memos_.Size() > 0) {
      memos_ = std::exchange(kept_memos_, Memos{});
    }
    stats_.undo_records = core_.TtWriteUndoRecords();
    stats_.peak_bytes = std::max(stats_.peak_bytes, MemoryBytes());
    stats_.attempt_states = attempts_.size();
    stats_.states_visited = collects_;
    stats_.walk_lookahead_states = memos_.walk_len.Size() + memos_.greedy_len.Size();
    stats_.memo_states = memos_.Size();
    stats_.root_sound = pv.has_value();
    stats_.truncated |= stopped_;
    stats_.walk_len = pv ? static_cast<std::uint32_t>(pv->size()) : 0;
    if (pv) {
      core_.CommitTtWriteUndo();
    } else {
      core_.RollbackTtWriteUndo();
      stats_.rolled_back = true;
    }
    AttemptMap{}.swap(attempts_);
    return pv;
  }

  std::optional<MovesFromRoot> WalkOnce() {
    std::optional<MovesFromRoot> pv;
    {
      const auto undo = Defer([this] { UndoPath(); });
      pv = WalkFromRoot();
    }
    if (std::string error; pv && !ValidatePvSuffix(n_, *pv, &error)) {
      stats_.walk_stop = "invalid:" + error;
      pv.reset();
    }
    if (stopped_) {
      pv.reset();
    }
    return pv;
  }

  void UndoPath() {
    while (!path_.empty()) {
      Retract();
    }
  }

  /// 先読みのメモを空にする。最初に空にするメモは `Rewalk` のために取っておく。
  void ClearMemos() {
    if (Memos old = std::exchange(memos_, Memos{}); !rewalking_ && kept_memos_.Size() == 0) {
      kept_memos_ = std::move(old);
    }
  }

  std::optional<MovesFromRoot> WalkFromRoot() {
    while (path_.size() + 1 < kMaxDepthFromRoot) {
      if (n_.GetNodeType() == NodeType::kOrNode) {
        Shorten();
      }
      std::optional<std::uint32_t> len;
      const auto step = PathStep(&len);
      if (!step) {
        SetUnwalkableStop();
        return std::nullopt;
      }
      if (step->first == MOVE_NONE) {
        return PathMoves({});
      }
      Advance({step->first, step->second});
    }
    stats_.walk_stop = "depth";
    return std::nullopt;
  }

  /// 上限に達するまでに見つけた、最も長い手順を返す。
  std::optional<MovesFromRoot> WalkLongest() {
    std::optional<MovesFromRoot> longest;
    while (auto pv = WalkLonger(longest ? longest->size() : 0)) {
      longest = std::move(pv);
    }
    if (longest) {
      stats_.walk_stop.clear();
    }
    return longest;
  }

  /// 根から繰り返したどって、`longest` 手より長い手順を作る。無いと分かるか、上限に達したら nullopt を返す。
  std::optional<MovesFromRoot> WalkLonger(std::size_t longest) {
    const auto undo = Defer([this] { UndoPath(); });
    std::size_t expected = 0;  // 今の線の、根での見込みの手数
    quick_ = true;
    while (path_.size() + 1 < kMaxDepthFromRoot) {
      std::optional<std::uint32_t> len;
      const auto step = PathStep(&len);
      // 直した見込みを覚えられないと、同じ線を選び続ける。
      if (stopped_ || memo_full_ || (longest > 0 && RewalkLimitHit())) {
        return std::nullopt;
      }
      if (!step) {
        if (path_.empty()) {
          SetUnwalkableStop();
          return std::nullopt;
        }
        ++stats_.reselects;
        ReturnToRoot(std::nullopt);
        continue;
      }
      const auto tail = step->first == MOVE_NONE ? std::optional{MovesFromRoot{}} : ShortestTail(step->first, *len);
      if (tail) {
        // 無駄合を除くと、受けの手数の最長より短いことがある。
        len = static_cast<std::uint32_t>(tail->size());
      }
      const std::size_t total = path_.size() + *len;
      if (path_.empty()) {
        if (total <= longest) {
          return std::nullopt;
        }
        expected = total;
      }
      if (total <= longest || total * 100 < expected * limits_.rewalk_min_percent) {
        ++stats_.reselects;
        ReturnToRoot(len);
      } else if (!tail) {
        Advance({step->first, step->second});
      } else if (quick_) {
        UndoPath();
        quick_ = false;
      } else {
        MovesFromRoot pv = PathMoves(*tail);
        ReturnToRoot(len);
        if (std::string error; !ValidatePvSuffix(n_, pv, &error)) {
          stats_.walk_stop = "invalid:" + error;
          return std::nullopt;
        }
        return pv;
      }
    }
    stats_.walk_stop = "depth";
    return std::nullopt;
  }

  bool RewalkLimitHit() const { return short_mates_.Exhausted() || PvWorkBudget::TotalExhausted(core_.TotalPvNodes()); }

  /// 見込みを直しながら根へ戻る。`len` は現局面の手数で、たどれなければ nullopt。
  void ReturnToRoot(std::optional<std::uint32_t> len) {
    quick_ = true;
    CorrectWalkLen(len);
    while (!path_.empty()) {
      Retract();
      if (n_.GetNodeType() == NodeType::kAndNode) {
        len.reset();
        LookaheadReply(PathBound(), &len);
      } else if (len) {
        ++*len;
      } else {
        memos_.walk_len.Erase(State());
        len = LookaheadLen(PathBound());
      }
      CorrectWalkLen(len);
    }
  }

  void CorrectWalkLen(const std::optional<std::uint32_t>& len) {
    if (len) {
      Remember(memos_.walk_len, State(), MateLen{*len});
    } else {
      memos_.walk_len.Erase(State());
      Remember(memos_.unwalkable, State(), MateLen::Zero());
    }
  }

  void SetUnwalkableStop() {
    if (!stopped_) {
      stats_.walk_stop = (n_.GetNodeType() == NodeType::kOrNode ? "or_unwalkable,ply=" : "and_unwalkable,ply=") +
                         std::to_string(path_.size());
    }
  }

  /// 手順に `tail` をつないだ手順。
  MovesFromRoot PathMoves(const MovesFromRoot& tail) const {
    MovesFromRoot pv;
    for (const Step& step : path_) {
      pv.Push(step.move);
    }
    for (const Move move : tail) {
      pv.Push(move);
    }
    return pv;
  }

  /// 手順の先の現局面で選ぶ手と、その後の上限。`len` には、選んだ手をたどった手数に1を足した値を書く。
  std::optional<std::pair<Move, MateLen>> PathStep(std::optional<std::uint32_t>* len) {
    if (n_.GetNodeType() == NodeType::kOrNode) {
      return OrStep(PathBound(), len, /*greedy=*/false);
    }
    auto reply = LookaheadReply(PathBound(), len);
    while (reply && reply->first != MOVE_NONE && FindShortMateAfter(reply->first, **len - 1)) {
      reply = LookaheadReply(PathBound(), len);
    }
    return reply;
  }

  /// 現局面（AND）の受け `reply` の後に、見込みの手数 `expected` より2手以上短い詰みを新しく見つけたか。
  bool FindShortMateAfter(Move reply, std::uint32_t expected) {
    if (!rewalking_ || expected < 3) {
      return false;
    }
    const auto child = n_.DoMoveScoped(reply);
    const bool found = short_mates_.Discover(n_, std::min(limits_.short_mate_len, expected - 2), quick_);
    quick_ |= found;
    return found;
  }

  /// 現局面（AND）で最長の受け `reply` も短く詰むなら、`len` 手以内の最短の手順。TTの長い証明をたどる代わりに使う。
  std::optional<MovesFromRoot> ShortestTail(Move reply, std::uint32_t len) {
    if (n_.GetNodeType() != NodeType::kAndNode ||
        !short_mates_.Known({n_.BoardKeyAfter(reply), n_.OrHandAfter(reply)})) {
      return std::nullopt;
    }
    return short_mates_.ShortestLine(n_, len);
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
      Move untried_pv_move = core_.LookupOwnPvMove(n_);
      if (std::any_of(candidates.begin(), candidates.end(),
                      [&](const Candidate& candidate) { return candidate.move == untried_pv_move; })) {
        // 先読みが先の局面を証明し直せなかった手なので、同じ局面をまた調べない。
        untried_pv_move = MOVE_NONE;
      }
      // 不健全なANDの子の証明を残すと、証明し直す探索がそれをまた使う。
      for (const Move move : unwalkable) {
        n_.DoMove(move);
        stats_.invalidated += core_.InvalidateTtProven(n_);
        n_.UndoMove();
      }
      if (Reprove(bound, untried_pv_move) || (bound < limit && Relax(limit))) {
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
    return detail::CollectProofChildren(core_, n_, bound);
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
    const PvValidationState state = State();
    if (const auto len = short_mates_.Known(state)) {
      return len;
    }
    if (const auto len = memos_.walk_len.Find(state)) {
      return len->Len();
    }
    if (stopped_ || memos_.unwalkable.Find(state)) {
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
    // たどれないという判定は、証明し直しで変わるので `Memos::unwalkable` に分けて、証明し直すたびに捨てる。
    Remember(len ? memos_.walk_len : memos_.unwalkable, state, MateLen{len.value_or(0)});
    return len;
  }

  /// 現局面（上限 `bound`）から、ORは最初の候補、ANDは上限の最も長い受けを選んで終局までたどった手数。たどれなければ
  /// nullopt。局面の上限は局面ごとに決まるので、手数を局面ごとに `Memos::greedy_len` へ残して使い回す。
  std::optional<std::uint32_t> GreedyWalkLen(MateLen bound) {
    std::vector<PvValidationState> path;
    std::optional<std::uint32_t> tail;
    std::size_t depth = 0;
    while (!stopped_) {
      const PvValidationState state{n_.BoardKey(), n_.OrHand()};
      if (const auto len = memos_.greedy_len.Find(state)) {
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
      Remember(memos_.greedy_len, path[i], MateLen{*tail + static_cast<std::uint32_t>(depth - i)});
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
    if (memos_.Size() >= limits_.max_memo_states ||
        MemoryBytes() - table.Bytes() + table.PeakBytesAfterPut() > max_bytes_) {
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
        PvWorkBudget::TotalExhausted(core_.TotalPvNodes()) || MemoryLimitHit()) {
      closed_ = true;
      stats_.truncated = true;
      return false;
    }
    return true;
  }

  /// 現局面（OR）を自局面の上限 `bound` 以内で証明し直す。`untried_pv_move` は、候補に入らなかった証明の手（無ければ
  /// `MOVE_NONE`）。
  bool Reprove(MateLen bound, Move untried_pv_move) {
    auto& attempts = attempts_[PvValidationState{n_.BoardKey(), n_.OrHand()}];
    if (attempts >= limits_.max_attempts) {
      return false;
    }
    ++attempts;
    const Reproof result = ProveWithin(bound, OrNodeLimit());
    return result == Reproof::kProven ||
           (result == Reproof::kUndecided && ReproveAfterPvMove(untried_pv_move, bound - 1));
  }

  /// 現局面（OR）の証明の手 `pv_move` の後のANDを `bound` 手以内で証明し直す。ORからの探索はほかの王手も読むので、
  /// `pv_move` の後の深い証明が1つ消えただけでも node 上限に達する。不成の `pv_move` は、成が決まるまで読みもしない。
  bool ReproveAfterPvMove(Move pv_move, MateLen bound) {
    // `Rewalk` には返せる手順がもうある。深い証明を直すより、短い詰みの読みに node を残す。
    if (pv_move == MOVE_NONE || rewalking_ || !CanReprove() || stats_.pv_move_nodes >= limits_.pv_move_nodes) {
      return false;
    }
    const std::uint64_t nodes_before = stats_.search_nodes;
    n_.DoMove(pv_move);
    const bool proven = ProveWithin(bound, limits_.pv_move_nodes - stats_.pv_move_nodes) == Reproof::kProven;
    n_.UndoMove();
    stats_.pv_move_nodes += stats_.search_nodes - nodes_before;
    stats_.pv_move_reproved += proven ? 1 : 0;
    return proven;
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
    if (ProveWithin(limit, OrNodeLimit()) != Reproof::kProven) {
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
   * 書き換えたら true。
   */
  bool Shorten() {
    if (len_ < limits_.shorten_min_root_len) {
      return false;
    }
    const auto own = core_.LookupOwnProvenLen(n_);
    if (!own || *own > limits_.shorten_len) {
      return false;
    }
    bool shortened = false;
    MateLen bound = *own;
    while (bound >= MateLen{3} && !shorten_closed_ && !stopped_ && CanReprove() &&
           stats_.shorten_nodes < limits_.shorten_total_nodes) {
      const MateLen target = bound - 2;
      const std::uint64_t node_limit = SearchBudget(std::min(
          {limits_.shorten_nodes, limits_.shorten_total_nodes - stats_.shorten_nodes, limits_.non_root_nodes}));
      const auto mark = core_.MarkTtWriteUndo();
      std::uint64_t spent = 0;
      const auto proof =
          core_.SearchWithinNodes(n_, node_limit, &spent, target, /*explore_to_len=*/true, UndoByteEnd());
      stats_.shorten_nodes += spent;
      if (!proof) {
        // 停止要求は、短縮だけを止める。手順は今の証明でたどれる。
        shorten_closed_ = true;
        core_.RollbackTtWriteUndoTo(mark);
        break;
      }
      if (proof->Pn() != 0 || proof->GetProvenData().len > target) {
        // 詰まない探索も上限つきの不詰をTTに残し、後の探索や手数の比較を誤らせる。
        core_.RollbackTtWriteUndoTo(mark);
        break;
      }
      core_.StoreTt(n_, *proof);
      // 先読みのメモは書き換える前の証明をたどった手数で、子の手や受けの選択を誤らせる。
      ClearMemos();
      // 探索はTTの不健全な証明も使うので、短い証明がたどれるかを、証明し直さずに確かめる。
      no_reprove_ = true;
      const bool walkable = LookaheadLen(proof->GetProvenData().len).has_value();
      no_reprove_ = false;
      if (!walkable) {
        core_.RollbackTtWriteUndoTo(mark);
        ClearMemos();
        break;
      }
      core_.CommitTtWriteUndoTo(mark);
      ++stats_.shortened;
      shortened = true;
      bound = proof->GetProvenData().len;
    }
    return shortened;
  }

  /// 現局面を `bound` 手以内の詰み探索で証明する。成功すれば結果をTTへ書き、失敗すればTTを呼出しの前へ戻す。
  Reproof ProveWithin(MateLen bound, std::uint64_t node_limit) {
    const auto mark = core_.MarkTtWriteUndo();
    std::uint64_t spent = 0;
    // explore_to_len が false だと、手数の上限つきの探索は最初の反復で止まる。
    const auto proof =
        core_.SearchWithinNodes(n_, SearchBudget(node_limit), &spent, bound, /*explore_to_len=*/true, UndoByteEnd());
    stats_.search_nodes += spent;
    if (!proof) {
      stopped_ = true;
      core_.RollbackTtWriteUndoTo(mark);
      return Reproof::kFailed;
    }
    if (proof->Pn() == 0 && proof->GetProvenData().len <= bound) {
      // SearchWithinNodes は探索起点の結果を TT へ書かないため、証明した局面自身の結果をここで書く。
      core_.StoreTt(n_, *proof);
      core_.CommitTtWriteUndoTo(mark);
      ++stats_.reproved;
      // 証明し直しで、たどれなかった局面がたどれるようになりうる。
      memos_.unwalkable.Clear();
      return Reproof::kProven;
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
    return proof->IsFinal() ? Reproof::kFailed : Reproof::kUndecided;
  }

  /// 現局面（OR）を証明し直す有限探索の node 上限。
  std::uint64_t OrNodeLimit() const {
    return path_.empty() && lookahead_depth_ == 0 ? limits_.root_nodes : limits_.non_root_nodes;
  }

  /// `node_limit` を、残っている枠に収めた node 上限。
  std::uint64_t SearchBudget(std::uint64_t node_limit) const {
    const std::uint64_t total_remaining = PvWorkBudget::TotalRemaining(core_.TotalPvNodes());
    const std::uint64_t remaining = limits_.total_nodes - std::min(stats_.search_nodes, limits_.total_nodes);
    // 探索は1 nodeあたり1件ほど書込みを記録する。記録の残りをnode上限にして、上限を大きく超えないようにする。
    const std::uint64_t undo_room =
        limits_.max_undo_records - std::min<std::uint64_t>(core_.TtWriteUndoRecords(), limits_.max_undo_records);
    return std::min({node_limit, remaining, undo_room, total_remaining});
  }

  /// 通常TTの外で使うメモリの概算（byte）。先読みの再帰が持つ子の配列は、深さの上限まで最大の指し手数で埋まると
  /// して固定で見積もる。
  std::uint64_t MemoryBytes() const {
    return memos_.Bytes() + kept_memos_.Bytes() + AttemptBytes() + ShortMateBytes() + kStackBytes +
           core_.TtWriteUndoBytes();
  }

  std::uint64_t ShortMateBytes() const { return rewalking_ ? short_mates_.Bytes() : 0; }

  /// 手順構築が保持している分を、メモリの上限から除く。
  void ShareBytesWithConstruction() {
    if (const auto& memory = PvMemoryBudget::Current()) {
      max_bytes_ = limits_.max_bytes - std::min(limits_.max_bytes, memory->Used());
    }
  }

  std::uint64_t AttemptBytes() const {
    return attempts_.size() * kAttemptBytes + attempts_.bucket_count() * sizeof(void*);
  }

  /// 探索が取消しの区間に使ってよい領域（byte）。探索の後にメモと `attempts_` がそれぞれ1件伸びる分を見込む。
  /// `attempts_` の bucket 配列は取り直す間に新旧が同時にあり、新しい配列は2倍強になる。
  std::uint64_t UndoByteEnd() const {
    const std::uint64_t attempts =
        AttemptBytes() + kAttemptBytes + (3 * attempts_.bucket_count() + 128) * sizeof(void*);
    const std::uint64_t tables =
        memos_.PeakBytesAfterPut() + kept_memos_.Bytes() + attempts + ShortMateBytes() + kStackBytes;
    return max_bytes_ > tables ? max_bytes_ - tables : 0;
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
  const ProofRepairLimits limits_;
  /// `limits_.max_bytes` から、手順構築が保持している分を除いた上限（byte）
  std::uint64_t max_bytes_{limits_.max_bytes};
  ProofRepairStats stats_;

  Memos memos_;
  /// `ClearMemos` が最初に空にしたメモ。手順の末尾より手前の先読みが全て入っているので、たどり終えたら
  /// `memos_` へ戻す。
  Memos kept_memos_;
  AttemptMap attempts_;
  detail::ShortMateReader short_mates_;
  /// 根から現局面までの手順
  std::vector<Step> path_;
  /// `Rewalk` で、見込みを確かめながらたどっている
  bool rewalking_{false};
  /// 初めてたどる線なので、短い詰みを `short_mate_quick_reads` で粗く探す
  bool quick_{true};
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

}  // namespace komori::search

#endif  // KOMORI_SEARCH_CONSTRUCT_PORT_PROOF_CYCLE_REPAIR_HPP_

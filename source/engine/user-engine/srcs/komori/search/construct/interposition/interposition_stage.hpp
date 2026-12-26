#ifndef KOMORI_SEARCH_CONSTRUCT_INTERPOSITION_INTERPOSITION_STAGE_HPP_
#define KOMORI_SEARCH_CONSTRUCT_INTERPOSITION_INTERPOSITION_STAGE_HPP_

#include <atomic>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "komori/search/construct/port/pv_core_port.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/memo_exact_shortest_memo.hpp"
#include "komori/search/pv/resolve/resolve_candidate.hpp"
#include "komori/search/pv/rule/returned_mate.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/node.hpp"

namespace komori::search {

namespace detail {
inline std::uint64_t CaptureDependenceKey(const Node& n, Move drop, Move capture) {
  return static_cast<std::uint64_t>(n.Pos().key()) ^ (static_cast<std::uint64_t>(drop) * 0x9e3779b97f4a7c15ULL) ^
         (static_cast<std::uint64_t>(capture) * 0xc2b2ae3d27d4eb4fULL);
}
}  // namespace detail
/// `InterpositionStage::ResolveInterpositionDetours` の結果。診断行と test で使う。
struct DetourResolveStats {
  std::uint32_t walked{0};    ///< 通常TTの証明を辿った手数
  std::uint32_t branches{0};  ///< 取られる合駒の代わりに次点の応手から辿り直した回数
  std::uint32_t targets{0};   ///< 解き直した合駒の後の局面の数
  std::uint32_t proven{0};    ///< 専有TTで通常TTより短い詰みが出た数
  std::uint32_t exported{0};  ///< 証明木を写し終えた数
  std::uint64_t stored{0};    ///< 通常TTへ書いた局面の数
  std::uint64_t nodes{0};
  std::uint64_t peak_set_bytes{0};  ///< 写しの局面集合の領域の概算の最大
  std::uint32_t set_byte_stops{0};  ///< 局面集合の領域の上限で写しを打ち切った数
};

/// 合駒の分類の段(無駄合・無効合の印付けと、返却局面の詰みの読み)。詰み探索の本体は `PvCorePort` だけを通して使う。
class InterpositionStage {
 public:
  explicit InterpositionStage(PvCorePort& core) : core_{core} {}

  /// 返却則での打合の判定。`len` は玉方の局面の返却則の値 V で、打合の手数の上界にも使える。
  struct RetSqDropJudgment {
    enum class Verdict : std::uint8_t { kUnknown, kKept, kFutile };
    Verdict verdict{Verdict::kUnknown};
    int len{-1};
  };
  /// probe の別 core と共有する、返却則の打合の判定の読みの結果。結果は局面と cap と読みの上限で決まり TT を
  /// 読まない。`reads` と `nodes` は読んだときの数。打合の判定は、同じ solver で値を読んだ直後か(warm)で分ける。
  struct RetSqJudgmentCache {
    struct Drop {
      RetSqDropJudgment judgment;
      std::uint64_t reads{0};
      std::uint64_t nodes{0};
    };
    struct AndLen {
      int len{-1};
      std::uint64_t reads{0};
      std::uint64_t nodes{0};
    };
    std::unordered_map<std::uint64_t, AndLen> and_len;
    std::unordered_map<std::uint64_t, Drop> warm_drop;
    std::unordered_map<std::uint64_t, Drop> fresh_drop;
    /// 表を共有する core が実際に読んだ読み数の和。
    std::uint64_t solver_reads{0};
  };
  /// 合駒の分類の段が、手順構築の回やsessionをまたいで持つ読みの結果。
  struct InterpositionMemo {
    /// 取った駒で詰みが短くなると確かめた (ANDの局面key, 打合,
    /// 捕獲)。局面だけで決まるので、根の絞り込みなど別のsessionとも共有する。
    std::unordered_set<std::uint64_t> capture_dependent_drops;
    /// 返却則の打合の判定と、その基準の玉方の局面の値。手順構築の回をまたいで同じ局面を解き直さない。
    std::unordered_map<std::uint64_t, RetSqDropJudgment> retsq_drop_cache;
    std::unordered_map<std::uint64_t, int> retsq_and_len_cache;
    /// 打合の手数が玉方の局面の値に届くかの読み。読み切れなければ持たない。
    std::unordered_map<std::uint64_t, bool> retsq_drop_reaches_value_cache;
    std::unordered_map<std::uint64_t, bool> retsq_refutes_captured_mate_cache;
    std::unordered_map<std::uint64_t, bool> captured_piece_shortens_mate_cache;
    std::uint64_t captured_piece_shortens_mate_reads{0};
    std::uint64_t retsq_refutes_captured_mate_reads{0};
    std::unordered_map<std::uint64_t, bool> retsq_confirms_returned_proof_cache;
    std::uint64_t retsq_confirms_returned_proof_reads{0};
    /// 玉方の局面と打合の升ごとの、返却局面の返却則の最短の手数の読みとその捕獲。
    std::unordered_map<std::uint64_t, std::pair<memo_exact::ShortestMemo, Move>> retsq_virtual_blocker_cache;
  };
  InterpositionMemo& Memo() { return memo_; }
  /// 返却局面の読みの入れ子の上限を下げる。test が打切りを起こすためだけに使う。
  void LowerReturnedMateDepthLimit(int limit) { returned_mate_depth_limit_ = limit; }
  RetSqJudgmentCache& RetSqJudgments() { return shared_retsq_judgment_ ? *shared_retsq_judgment_ : retsq_judgment_; }
  /// 返却則の打合の判定の表を `parent` と共有する。`parent` は this より長く生き、同じ thread で動くこと。
  void ShareRetSqJudgments(InterpositionStage& parent) {
    shared_retsq_judgment_ = &parent.RetSqJudgments();
    node_thread_id_ = parent.NodeThreadId();
  }

  /// `defense` を `capture` で取り、取った駒を攻方持駒から除いた局面を `max_len` 手以内で有限探索する。
  /// 詰みがあれば TT へ残し true（既存の長い証明や打切り時は短縮で探索）。
  /// `proven_len` には、上限を超えた証明も含めて、返した局面で得た証明の最短の手数を入れる。
  bool ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kCaptureFree>,
                          Node& n,
                          Move defense,
                          Move capture,
                          MateLen max_len,
                          PvConstructionSession& session,
                          std::optional<MateLen>* proven_len = nullptr);
  /// `drop` を `capture` で取った局面が、取り駒を返した局面の返却則の手数(`max_len` 以下)で詰まず、
  /// 打合以外の応手がどれもその手数より短く詰むと読み切れれば true。
  bool ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kRetSqRefutesCaptured>,
                          Node& n,
                          Move drop,
                          Move capture,
                          MateLen max_len);
  /// 打合 `drop` を最短に詰む捕獲(`max_len` 手以内)のどれでも、取り駒を返すと同じ手数で詰まないと読み切れれば true。
  /// メモ定義では T(P) < T(P返却) なので有効合である。
  bool CapturedPieceShortensMate(Node& n, Move drop, MateLen max_len);
  /// `drop` を `capture` で取った局面が、返却則で `len` 手以内に詰むと読めれば true。
  bool ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kRetSqConfirmsProof>,
                          Node& n,
                          Move drop,
                          Move capture,
                          MateLen len);
  /// `drop` を `capture` で取り、取った駒を返した局面で使える詰みの TT entry を消す。
  void InvalidateReturnedProof(Node& n, Move drop, Move capture);
  /// 打合 `drop` を王手で取る手それぞれについて `ReturnedMateRead::kCaptureFree` で読む。`first_capture`
  /// があれば先に調べる。 どれかで詰みが見つかれば true。捕獲後の上界がTTに無い打合や、上界が除外に足りない打合に使う。
  bool ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kAnyCaptureFree>,
                          Node& n,
                          Move drop,
                          std::optional<Move> first_capture,
                          MateLen max_len,
                          PvConstructionSession& session);
  /// 王手駒の仮想捕獲で無効合を決める打合 `drop` について、王手駒で取り駒を返した局面を `max_len`
  /// 手以内で有限探索する。 詰みが見つかれば true。見つけた詰みはTTに残り、MarkInvalidInterpositions
  /// の仮想捕獲の判定に使われる。
  bool ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kVirtualCaptureFree>,
                          Node& n,
                          Move drop,
                          MateLen max_len,
                          PvConstructionSession& session);

  /// 無効合の印が付いた打合のうち、取った駒が詰みを短くするもの(返却局面が捕獲後の手数以内に詰まない)を記録し、
  /// 記録があれば true。空中の合は返却則の規則4で決まるので記録しない。
  /// `include_merged` なら合流の印の付いた打合も調べる。
  bool ProbeCaptureDependentDrops(Node& n,
                                  const std::vector<ResolveCandidate>& all_candidates,
                                  PvConstructionSession& session,
                                  bool include_merged = false);
  struct CaptureDependence {
    std::optional<int> captured_len;  ///< 全幅探索で読んだ捕獲後の手数
    bool dependent{false};            ///< 取った駒で詰みが短くなる(有効合)と確かめたか
  };
  /// 玉方の局面 `n` の印の付いた打合 `candidate` を固定捕獲で取り、取った駒で詰みが短くなるかを読む。
  CaptureDependence ReadCaptureDependence(Node& n,
                                          const ResolveCandidate& candidate,
                                          const std::vector<ResolveCandidate>& classified,
                                          MateLen max_len,
                                          PvConstructionSession& session);
  /// 玉方の局面 `n` の打合 `drop` を返却則で判定する。`n` の返却則の値 V を `cap` 手まで読み、
  /// `drop` の手数 L が V を超えれば無駄合(kFutile)、V 以下なら残しても手数を延ばさない(kKept)とする。
  RetSqDropJudgment JudgeDropByRetSq(Node& n, Move drop, int cap, PvConstructionSession& session);
  /// 打合の後の局面 `n` で `capture` を指し、取り駒を返した局面が返却則で詰む手数が、捕獲後の局面より長いと
  /// 読み切れれば、捕獲後の局面の手数を返す。返却局面が `len` 手以内に詰まなければ `len` を返す。
  std::optional<int> ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kRetSqExceeds>,
                                        Node& n,
                                        Move capture,
                                        PieceType captured,
                                        int len,
                                        PvConstructionSession& session);
  /// 打合 `drop` の升で攻方が王手で取る捕獲のうち、返却局面の返却則の手数 r(s) が `max_len` 以下のものの最短を返す。
  /// 詰む捕獲が無いか読み切れなければ nullopt。
  std::optional<MateLen> ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kRetSqVirtualBlockerLen>,
                                            Node& n,
                                            Move drop,
                                            MateLen max_len,
                                            PvConstructionSession& session,
                                            Move* selected_capture);
  /// 打合 `drop` の升の r(s) が `max_len` を超えると読み切れれば true、`max_len` 以下なら false、読み切れなければ
  /// nullopt。
  std::optional<bool> RetSqReturnedMateBeyond(Node& n, Move drop, int max_len, PvConstructionSession& session);
  /// 分類probeの局面(`on_pv`)で ProbeVirtualCaptureDrops と ProbeCaptureDependentDrops を両方行い、
  /// どちらかが true なら true。
  bool ProbeInterpositionDrops(Node& n,
                               const std::vector<ResolveCandidate>& candidates,
                               const std::vector<ResolveCandidate>& all_candidates,
                               bool on_pv,
                               PvConstructionSession& session);

  /// `n` から通常TTの証明を辿り、合駒を取って戻る長い迂回（`IsInterpositionDetour`）の合駒の後を専有の空TTで解き、
  /// 通常TTより短い詰みなら証明木を通常TTへ写す。局面数は `detour_nodes` と `detour_session_nodes` までで、
  /// `pv_nodes` には数えない。手順構築が手順の entry を保護する前に呼ぶ。
  DetourResolveStats ResolveInterpositionDetours(Node& n);
  /// `n`（合駒の後のOR）を専有の空TTで `budget` の枠内で解き、通常TTより短ければ証明木を通常TTへ写す。
  void ResolveDetourAfterInterposition(Node& n, PvWorkBudget::Share& budget, DetourResolveStats& stats);

  /// 合駒を取り返した仮想局面の証明手数を返す。
  std::optional<MateLen> ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kVirtualBlockerLen>,
                                            Node& n,
                                            Move drop,
                                            MateLen max_len,
                                            PvConstructionSession& session,
                                            Move* selected_capture = nullptr);

  std::optional<MateLen> ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kVirtualBlockerVariantLen>,
                                            Node& n,
                                            Square capturer_sq,
                                            Square dest,
                                            bool promote,
                                            PieceType dropped_piece,
                                            MateLen max_len,
                                            PvConstructionSession& session);
  /// 捕獲後の局面で打った駒を返した局面が max_len 手以内に詰むかを、TTを使わず全応手で調べる。
  std::optional<MateLen> ReturnedMateWithinByFullWidth(Node& n,
                                                       PieceType dropped_piece,
                                                       MateLen max_len,
                                                       PvConstructionSession& session);

  void MarkInvalidInterpositions(Node& n, std::vector<ResolveCandidate>& candidates, PvConstructionSession& session);
  /// 合流の印で除くと AND の手数が縮む打合のうち、返却則で残る打合を有効合へ戻す。合流先は Q の応手の TT の手数で
  /// 集めるので、TT の手数が無駄合を数えた上界だと Q の最短でない続きへの合流で打合を除く(v6 unsound 2715 の P*3b)。
  bool RevertMergedDropsKeptByRetSq(Node& n, std::vector<ResolveCandidate>& candidates, PvConstructionSession& session);
  /// 打合 `drop` の返却則の手数が玉方の局面の値 `and_len` と等しいと読み切れたら true。
  bool RetSqDropReachesValue(Node& n, Move drop, int and_len, PvConstructionSession& session);
  /// 無駄合の除去の基準 valid_len は有効応手の手数の上界で、最短より長いと取らせても延びる合駒まで除き、AND の手数が
  /// 縮む。AND の値を決める合駒を除くときは、合駒を残す手数以内に返却則で詰む有効応手だけ証明を読み、上界を縮める。
  /// `read_proofs` が false なら証明を読まず、返却則で縮めるだけにする(TT の手順を読み直す経路)。
  bool TightenValidRepliesForRedundancy(Node& n,
                                        std::vector<ResolveCandidate>& candidates,
                                        PvConstructionSession& session,
                                        bool read_proofs = true);
  /// 残る打合のうち手数の最長の組から、返却則の手数で無駄合になる打合の捕獲後の上界を縮める。TT の捕獲後の値は
  /// 短縮前の証明の手数のことがあり、返却則の無駄合が残って AND の値と応手の選択を誤る(v6 unsound 3485 の S*4e)。
  void TightenKeptDropsByRetSq(Node& n, std::vector<ResolveCandidate>& candidates, PvConstructionSession& session);
  /// 打合 `drop` の捕獲後の上界を返却則で縮めてよいか(除いても `valid_len` の AND の値が変わらないか)。
  /// 返却則で無駄合でないと読み切れれば `retsq_kept_drop` を付ける。
  bool RetSqDropTightenable(Node& n,
                            ResolveCandidate& drop,
                            const std::vector<ResolveCandidate>& candidates,
                            int valid_len,
                            PvConstructionSession& session);
  /// 手数の同じ応手が先頭に並ぶとき、後が返却則でその手数より短く詰む応手より、手数どおりの応手を先にする。TT の
  /// 手数は無駄合を数えた上界のことがあり、そのまま選ぶと最長でない応手を選ぶ(v6 unsound 3485 の 4h3h と 4h5i)。
  void PreferRetSqExactTiedReply(Node& n, std::vector<ResolveCandidate>& candidates, PvConstructionSession& session);
  /// `n` で `moves` を指した後の局面の返却則の最短手数。`max_len` 手以内に詰まなければ -1、読み切れなければ nullopt。
  std::optional<int> RetSqShortest(Node& n,
                                   std::initializer_list<Move> moves,
                                   MateLen max_len,
                                   PvConstructionSession& session,
                                   std::uint64_t read_limit = kPvProbeLimit);
  /// 空中の合 `drop` を同じ升で取り、攻方が駒を持ったまま `max_len` 手以内に詰む捕獲が無いか(規則4の捕獲の問い)。
  /// 読み切れなければ nullopt。
  std::optional<bool> RetSqCaptureMateBeyond(Node& n, Move drop, int max_len, PvConstructionSession& session);
  /// 応手 `reply` の後が `max_len` 手以内に詰めば、その証明の値を返す。
  std::optional<LookupEntry> ReadValidReplyWithin(Node& n,
                                                  const ResolveCandidate& reply,
                                                  MateLen max_len,
                                                  PvConstructionSession& session);
  /// `shorten` を専用の slice で実行し、使った局面数と呼出数を親 slice から外す。
  template <typename Shorten>
  std::optional<MateShortening> RunNestedShorten(Node& n,
                                                 PvConstructionSession& session,
                                                 std::uint64_t slice_nodes,
                                                 std::uint64_t slice_calls,
                                                 Shorten&& shorten);
  /// ANDの応手を無効合の印付け、整列、無駄合の除去の順に分類する。この順を崩すと無駄合の判定が変わる。
  RedundantInterpositionRemovalResult ClassifyAndResponses(Node& n,
                                                           std::vector<ResolveCandidate>& candidates,
                                                           PvConstructionSession& session);

  /// 飛び駒の王手に対する打合のうち、取られた後の局面が元の応手手順へ合流するものを印付ける(T1)。
  void MarkMergeInterpositions(Node& n,
                               std::vector<ResolveCandidate>& candidates,
                               const std::vector<std::tuple<std::size_t, Square, int>>& drop_blocks,
                               PvConstructionSession& session);
  std::vector<Move> FindInferredDropSkips(Node& n,
                                          const std::vector<ResolveCandidate>& candidates,
                                          PvConstructionSession& session);

  bool UpdateVirtualBlockerCaptureMateLen(Node& n,
                                          Square capturer_sq,
                                          Square dest,
                                          PieceType dropped_piece,
                                          MateLen max_len,
                                          PvConstructionSession& session,
                                          std::optional<MateLen>& shortest_len,
                                          Move* selected_capture);

 private:
  PvCorePort& core_;
  std::optional<int> returned_mate_depth_limit_;
  InterpositionMemo memo_;
  /// 読みの node を数える thread。probe の別 core は thread 番号 0 で作るので、表を持つ core の番号を使う。
  std::uint32_t NodeThreadId() const;

  RetSqJudgmentCache retsq_judgment_;
  RetSqJudgmentCache* shared_retsq_judgment_{nullptr};
  std::optional<std::uint32_t> node_thread_id_;
};
}  // namespace komori::search

#endif  // KOMORI_SEARCH_CONSTRUCT_INTERPOSITION_INTERPOSITION_STAGE_HPP_

/**
 * @brief 認証修復の状態・probe・証明書読取診断の型。
 */
#ifndef KOMORI_SEARCH_PV_TYPES_REPAIR_STATE_HPP_
#define KOMORI_SEARCH_PV_TYPES_REPAIR_STATE_HPP_

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "komori/common/inline_stack.hpp"
#include "komori/common/span.hpp"
#include "komori/common/type_traits.hpp"
#include "komori/search/pv/budget/memory_budget.hpp"
#include "komori/search/pv/budget/stop_reason.hpp"
#include "komori/search/pv/types/certificate.hpp"
#include "komori/search/pv/types/fwd.hpp"
#include "komori/search/pv/types/request_and_value.hpp"
#include "komori/search/pv/types/witness_context.hpp"
#include "komori/tt/transposition_table.hpp"

namespace komori::search {

struct PvProofCertificateReadStatus;
class PvMemoryBudget;

/// 証明の保持と探索済み候補を分離する。unknownな親再利用は証明を失効させない。
struct CertifiedRepairState {
  // 認証済み根に限定する。有限探索の境界と等長の上界は再利用しない。
  std::shared_ptr<const PvProofCertificate> FindSearchSeed(const Node& n, MateLen search_boundary) const;

  static constexpr std::size_t kCapacity = 128;
  PvCompletedOwnerSession receipt_session{std::make_shared<const std::uint8_t>(0)};
  std::vector<PvProofCertificate> proofs;
  std::vector<OwnedPvRuleProof> rule_proofs;
  // ベクトルの保持順は変えず、完成Hの実履歴だけを有限比較で引く。
  std::array<std::size_t, kCapacity> proof_index{};
  std::size_t proof_index_size{};
  void RebuildProofIndex() {
    proof_index_size = proofs.size();
    for (std::size_t i = 0; i < proof_index_size; ++i) {
      proof_index[i] = i;
    }
    std::sort(proof_index.begin(), proof_index.begin() + proof_index_size,
              [&](std::size_t a, std::size_t b) { return proofs[a].root->Context() < proofs[b].root->Context(); });
  }
  bool HasExactProofHistory(const Node& node, const PvProofCertificate& proof) const;
  const PvProofCertificate* FindIndexedProofForHistory(const Node& node,
                                                       const std::function<bool()>& consume,
                                                       bool& stopped) const;
  template <typename ConsumeFn>
  const PvProofCertificate* FindIndexedProof(const PvWitnessContext& context,
                                             const ConsumeFn& consume,
                                             bool& stopped) const {
    if (!IsCallableSet(consume) || proof_index_size != proofs.size()) {
      return nullptr;
    }
    std::size_t first = 0, last = proof_index_size;
    while (first < last) {
      if (!consume()) {
        stopped = true;
        return nullptr;
      }
      const auto mid = first + (last - first) / 2;
      const auto index = proof_index[mid];
      if (index >= proofs.size() || !proofs[index].root) {
        return nullptr;
      }
      if (proofs[index].root->Context() < context) {
        first = mid + 1;
      } else {
        last = mid;
      }
    }
    if (first == proof_index_size || !consume()) {
      stopped = first != proof_index_size;
      return nullptr;
    }
    const auto index = proof_index[first];
    return index < proofs.size() && proofs[index].root && proofs[index].root->Context() == context ? &proofs[index]
                                                                                                   : nullptr;
  }
  bool RetainRule(Node& n, const std::shared_ptr<const PvRuleProofNode>& rule, const std::function<bool()>& consume);
  std::shared_ptr<const OwnedPvRuleProof> FindRule(const Node& n,
                                                   MateLen max_len,
                                                   const MateResolution* projection = nullptr,
                                                   bool require_strict_zero = false) const;
  // receipt自体は内部producerだけから得る。通常索引の128件内へ結び、graph/R子を強所有する。
  std::shared_ptr<const PvCompletedOwnerReceipt> FindCompletedOwner(const Node& n, MateLen actual_cap) const;
  bool RetainCompletedOwner(Node& n,
                            const std::shared_ptr<const PvCompletedOwnerReceipt>& receipt,
                            const std::function<bool()>& consume);
  struct Attempt {
    PvWitnessContext context;
    MateLen max_len;
    Move forced_move;
  };
  std::vector<Attempt> attempts;

  // 局所node枠を使い切って未完成に終わった取得。同じ盤面・持駒・手番種別（経路は問わない）・forced手でより短い目標は同条件でより難しく、
  // 同じかより小さい枠では結果が変わらないため再取得しない（枠が大きいときだけ再試行する）。
  struct ExhaustedAttempt {
    PvWitnessContext context;
    MateLen max_len;
    Move forced_move;
    std::uint64_t node_limit;
  };
  std::vector<ExhaustedAttempt> exhausted_attempts;

  void RecordExhaustedAttempt(const PvWitnessContext& context,
                              MateLen max_len,
                              Move forced_move,
                              std::uint64_t node_limit) {
    if (exhausted_attempts.size() < kCapacity) {
      exhausted_attempts.push_back({context, max_len, forced_move, node_limit});
    }
  }
  bool IsDominatedByExhaustedAttempt(const PvWitnessContext& context,
                                     MateLen max_len,
                                     Move forced_move,
                                     std::uint64_t node_limit) const {
    for (const auto& failed : exhausted_attempts) {
      if (failed.context.board_key == context.board_key && failed.context.or_hand == context.or_hand &&
          failed.context.and_hand == context.and_hand && failed.context.type == context.type &&
          failed.forced_move == forced_move && max_len <= failed.max_len && node_limit <= failed.node_limit) {
        return true;
      }
    }
    return false;
  }

  bool RegisterAttempt(const PvWitnessContext& context, MateLen max_len, Move forced_move = MOVE_NONE) {
    if (attempts.size() >= kCapacity) {
      return false;
    }
    for (const auto& attempt : attempts) {
      if (attempt.context == context && attempt.max_len == max_len && attempt.forced_move == forced_move) {
        return false;
      }
    }
    attempts.push_back({context, max_len, forced_move});
    return true;
  }
  void ForgetAttempt(const PvWitnessContext& context, MateLen max_len, Move forced_move = MOVE_NONE) {
    attempts.erase(std::remove_if(attempts.begin(), attempts.end(),
                                  [&](const auto& attempt) {
                                    return attempt.context == context && attempt.max_len == max_len &&
                                           attempt.forced_move == forced_move;
                                  }),
                   attempts.end());
  }

  // 完成readerからの所有確定だけを行う。全AND認証ではない。
  // callerは同じreaderのproof/statusと現在contextを渡し、既済graph予約を維持する。
  // 後続Rのstopで完成Hを失わない。探索・全graph再検証・予算consumeは行わない。
  bool CommitCompletedH(const Node& n,
                        const std::optional<PvProofCertificate>& proof,
                        const PvProofCertificateReadStatus& status,
                        MateLen max_len,
                        std::uint64_t logical_node_limit);

  bool Retain(const PvProofCertificate& proof) {
    if (!proof.root) {
      return false;
    }
    for (auto& retained : proofs) {
      if (retained.root->Context() == proof.root->Context()) {
        if (proof.resolution.update.len < retained.resolution.update.len) {
          retained = proof;
        }
        return true;
      }
    }
    if (!MakeIndexRoom(proof.root)) {
      return false;
    }
    proofs.push_back(proof);
    RebuildProofIndex();
    return true;
  }

 private:
  // 完成親が直接shared所有する子だけを索引から外す。graphと取得済みsnapshotは所有を維持する。
  bool MakeIndexRoom(const PvNodePtr<const PvProofCertificateNode>& parent);

 public:
  // 完成Hの参照。規則上界や表示品質を認証するlookupではない。
  PvNodePtr<const PvProofCertificateNode> FindActualRoot(const PvWitnessContext& context, MateLen max_len) const {
    for (const auto& proof : proofs) {
      if (proof.root->Context() == context && proof.resolution.update.len <= max_len) {
        return proof.root;
      }
    }
    return nullptr;
  }
};

struct CertifiedRepairProbeContext;  // search_core_internal.hpp

/// 有限専有探索の結果。元履歴の全AND認証が成功した場合だけ再構築へ使う。
struct CertifiedRepairProbe {
  std::unique_ptr<tt::TranspositionTable> table;
  tt::SearchResult result{tt::SearchResult::MakeUnknown(kPnDnStep, kPnDnStep, MateLen::Zero())};
  std::optional<PvProofCertificate> certificate;
  std::shared_ptr<const PvRuleProofNode> rule_certificate;  // Rと元Hを別の所有参照で維持。
  std::uint64_t rule_pool_remaining{}, rule_display_reserve{}, proof_reserved_bytes{};
  std::uint64_t search_nodes{};
  std::uint64_t search_seed_hits{};
  std::uint64_t node_stop_limit{};
  MateLen actual_certificate_cap{MateLen::Zero()};
  MateLen search_len{MateLen::Zero()};
  std::uint64_t validation_nodes{};
  std::uint64_t validation_ms{};
  std::uint64_t certificate_reads{};
  std::uint64_t certificate_fresh_nodes{};
  std::uint64_t certificate_duplicate_contexts{};
  bool certificate_duplicate_contexts_collected{false};
  std::uint64_t certificate_reused_nodes{};
  std::uint64_t search_ms{};
  std::uint64_t certificate_slots{};
  std::uint64_t alternative_attempts{};
  std::uint64_t alternative_successes{};
  std::uint64_t short_alternative_attempts{};
  std::uint32_t stop_reason{};
  const char* certificate_reason{"not_proven"};
  const char* certificate_capacity_reason{"none"};
  /// 専有の探索本体の局面数(`kLocalNodes`)と、証明書の reader の上限(`kCertificateReads`、`kCertificateLogical`)。
  PvStopReasons stops;
  bool certificate_stop_hit{false};
  PvWitnessContext certificate_failed_context{};
  std::uint64_t certificate_failed_logical_nodes{};
  const char* search_reason{"completed"};
  std::uint64_t tt_init_ms{};
  bool context_restored{false};
  bool native_capture_tt_store_attempted{false};  // 診断sessionと独立した通常TT候補の受渡し。
  const char* one_level_reason{"not_attempted"};
  std::uint64_t one_level_calls{};
  std::shared_ptr<const PvCompletedOwnerReceipt> completed_owner;
  std::uint64_t certificate_owner_fresh_nodes{};  // owner経路の内訳。total freshへも一度だけ含める。
};

/// 読取失敗はproof不存在を意味しない。最初の停止contextだけ診断用に保持する。
struct PvProofCertificateReadStatus {
  const char* reason{"unknown"};
  // 最初のguide拒否と、その後の代替探索による容量停止を分ける。
  const char* capacity_reason{"none"};
  PvStopReasons stops;
  bool stop_hit{false};
  std::uint64_t failed_logical_nodes{};
  std::uint64_t reads{};
  PvWitnessContext context{};
};

/// AND根の応手別計測。認証済み部分との一致は完全contextと実上界条件で数える。
struct PvProofCertificateChildRead {
  Move move{MOVE_NONE};
  PvWitnessContext context{};
  std::optional<MateLen> certified_upper;
  std::uint64_t reads{};
  std::uint64_t reused_logical_nodes{};
  std::uint64_t reuse_scan_nodes{};
  const char* reason{"not_visited"};
};

/// 最初の拒否へ至るOR guideだけを、現在の元履歴に沿って記録する。
struct PvProofCertificateGuideStep {
  PvWitnessContext context{};
  MateLen remaining{MateLen::Zero()};
  std::optional<MateLen> claimed_upper;
  Move move{MOVE_NONE};
};

struct PvProofCertificateReadDiagnostics {
  bool nonrecoverable_rejection{false};  // 最初のunknownに隠れる後続の不正・停止も保持する。
  // 完成した実子の同じ履歴で観測する。取得/検証の代替ではない。
  std::function<bool(Node&, const PvNodePtr<const PvProofCertificateNode>&)> on_completed;
  std::function<void(const Node&, MateLen, const char*, const std::vector<PvProofCertificateGuideStep>&)>
      on_first_reject;
  bool compare_reuse_after_guide{false};  // 実長を比較し、等長では専有guideの証明を維持する。
  // 通常guideの終端付近だけ、元履歴・全AND・累積予算で3手以内の実証明を取得する。
  bool recover_missing_short_mate{false};
  // 未信頼の規則上界。代替攻めを試す契機であり、完成実長Hの上限ではない。
  std::function<std::optional<MateLen>(const Node&)> guided_upper;
  // 現在max_len由来の優先度。Hの上限/反証には使わず、有限の代替比較を旧guideより先に読む。
  std::function<std::optional<MateLen>(const Node&)> request_max_len;
  std::function<std::vector<Move>(Node&, MateLen)> alternative_guides;
  // max_len内の既知guideを先に比較する候補だけに、短い数値hintを要求する。
  std::function<std::vector<Move>(Node&, MateLen)> short_alternative_guides;
  // 全AND応手の認証順にだけ使う数値hint。応手の除外やH上限には使わない。
  std::function<std::optional<MateLen>(const Node&)> and_response_hint;
  // 全合法AND子Hが同じ最大実長・駒余りなら、通常TTの防御選択を完成証明へ伝える。
  // hintは応手除外や長さの証明ではない。部分slot snapshotは共通stopへラッチする。
  std::function<std::optional<Move>(const Node&)> and_selection_hint;
  bool and_response_hint_stopped{};  // 部分snapshotをhint不明と区別し、全認証へ戻さない。
  std::uint64_t alternative_limit{8};
  std::uint64_t alternative_attempts{};
  std::uint64_t alternative_successes{};
  std::uint64_t short_alternative_attempts{};
  std::uint64_t alternative_child_probes{};
  std::uint64_t tt_slot_reads{};
  // 認証済みHの再取得を省ける有限目標。alternative guideの候補順序には使わない。
  std::function<std::optional<MateLen>(const Node&)> reuse_max_len;
  // 1件のfresh割当だけを制限する。既所有graphのread/logical上限は変更しない。
  std::uint64_t fresh_node_limit{std::numeric_limits<std::uint64_t>::max()};

  std::function<PvNodePtr<const PvProofCertificateNode>(const Node&, MateLen)> certified_reuse;
  // 完成Rの所有根を優先するだけ。実Hのremaining/全祖先/容量/stop検査は省かない。
  std::function<bool(const Node&, const PvNodePtr<const PvProofCertificateNode>&)> prefer_certified_rule;
  std::vector<PvProofCertificateChildRead> children;
  std::uint64_t reused_logical_nodes{};
  std::uint64_t reuse_scan_nodes{};
  std::uint64_t fresh_certificate_nodes{};
  std::uint64_t duplicate_context_reads{};
  // 直接reader診断は旧既定を維持。通常probeは観測用索引の確保/更新を省く。
  bool collect_duplicate_context_reads{true};
};

/// 手順構築の1回分の反復結果。
struct PvConstructionIterationState {
  MateLen input_len{MateLen::Zero()};
  std::optional<NodeValue> root_update;
  std::optional<MateLen> shorten_len;
  std::optional<MateLen> resolve_mate_len;
  std::uint64_t root_generation{};
  std::vector<Move> frontier_pv{};
};

enum class PvTerminalTieQuality { kUnverified, kEqual, kUpgrade, kDowngrade };

struct RedundantInterpositionRemovalResult {
  bool invalid_drop_removed{false};
};

}  // namespace komori::search

#endif  // KOMORI_SEARCH_PV_TYPES_REPAIR_STATE_HPP_

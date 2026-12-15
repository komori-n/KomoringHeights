#ifndef KOMORI_SEARCH_PV_CERTIFICATE_COMPLETED_OWNER_HPP_
#define KOMORI_SEARCH_PV_CERTIFICATE_COMPLETED_OWNER_HPP_
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "komori/search/pv/certificate/interposition_certificate.hpp"

namespace komori::search {
struct PvCompletedOwnerStatus {
  const char* reason{"unknown"};
  std::uint64_t new_parent_reads{}, fresh_child_reads{}, reused_logical_nodes{};
  std::uint64_t missing_children{};
  std::uint64_t fresh_h_nodes{};                  // read数とは別。未完成/後続R停止でも累積H予約へ渡す。
  std::optional<PvProofCertificate> completed_h;  // 後続Rのstopから完成Hを分離する。
};
class PvCompletedOwnerReceipt;
using PvCompletedOwnerProvider = std::function<std::shared_ptr<const PvCompletedOwnerReceipt>(Node&, MateLen)>;

/// fresh内部readerの結果だけからbootstrapする。外部graph/proposalを受け取らない。
std::shared_ptr<const PvCompletedOwnerReceipt> ReadCompletedOwnerProof(
    Node& n,
    const PvCompletedOwnerSession& session,
    MateLen cap,
    const std::function<std::optional<Move>(const Node&)>& guide,
    const std::function<bool()>& consume,
    PvCompletedOwnerStatus& status,
    std::uint64_t node_limit = 2 * kPvProofCertificateNodeLimit,
    Depth depth_limit = kPvProofReadDepthLimit);

/// 新親の実辺/全ANDだけを合成する。未知の子や追加active依存は成功へ変えない。
std::shared_ptr<const PvCompletedOwnerReceipt> ComposeCompletedOwnerOneStep(
    Node& n,
    const PvCompletedOwnerSession& session,
    MateLen actual_cap,
    const std::function<std::optional<Move>(const Node&)>& guide,
    const PvCompletedOwnerProvider& child_provider,
    const std::function<bool()>& consume,
    PvCompletedOwnerStatus& status,
    std::uint64_t node_limit = 2 * kPvProofCertificateNodeLimit,
    Depth depth_limit = kPvProofReadDepthLimit,
    std::optional<Move> forced = std::nullopt);

/// provenance付き完成H/R。mutable proposalのVerify成功だけでは作れない。
/// 最小domainはkActual bootstrapとkOr/kAndAllのみ。virtual/hand_adjustedの追加activeはfull replayへ戻す。
class PvCompletedOwnerReceipt {
 public:
  PvCompletedOwnerReceipt(const PvCompletedOwnerReceipt&) = default;
  PvCompletedOwnerReceipt(PvCompletedOwnerReceipt&&) = default;
  const PvProofCertificate& Actual() const { return actual_; }
  const std::shared_ptr<const PvRuleProofNode>& Rule() const { return rule_; }
  Depth MaxDepth() const { return max_depth_; }
  bool Matches(const Node& n, const PvCompletedOwnerSession& session) const;

 private:
  friend class CertifiedStage;
  friend std::shared_ptr<const PvCompletedOwnerReceipt> ReadCompletedOwnerProof(
      Node&,
      const PvCompletedOwnerSession&,
      MateLen,
      const std::function<std::optional<Move>(const Node&)>&,
      const std::function<bool()>&,
      PvCompletedOwnerStatus&,
      std::uint64_t,
      Depth);
  friend std::shared_ptr<const PvCompletedOwnerReceipt> ComposeCompletedOwnerOneStep(
      Node&,
      const PvCompletedOwnerSession&,
      MateLen,
      const std::function<std::optional<Move>(const Node&)>&,
      const PvCompletedOwnerProvider&,
      const std::function<bool()>&,
      PvCompletedOwnerStatus&,
      std::uint64_t,
      Depth,
      std::optional<Move>);
  PvCompletedOwnerReceipt(const Node& n,
                          PvCompletedOwnerSession session,
                          PvProofCertificate actual,
                          std::shared_ptr<const PvRuleProofNode> rule,
                          std::vector<std::shared_ptr<const PvCompletedOwnerReceipt>> children = {});
  std::uint64_t EstimatedBytes() const;
  PvCompletedOwnerSession session_, node_owner_;
  PvWitnessContext context_;
  std::string sfen_;
  std::vector<Move> prefix_;
  std::vector<std::uint8_t> repetition_modes_;
  VisitHistory::Snapshot repetitions_;
  PvProofCertificate actual_;
  std::shared_ptr<const PvRuleProofNode> rule_;
  std::vector<std::shared_ptr<const PvCompletedOwnerReceipt>> children_;
  Depth max_depth_;
};
}  // namespace komori::search
#endif  // KOMORI_SEARCH_PV_CERTIFICATE_COMPLETED_OWNER_HPP_

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <usi.h>

#include "komori/common/defer.hpp"
#include "komori/search/construct/port/pv_construction_session.hpp"
#include "komori/search/engine/pv_fixture.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/certificate/completed_owner.hpp"
#include "komori/search/pv/certificate/interposition_certificate.hpp"
#include "komori/search/pv/certificate/proof_certificate_reader.hpp"
#include "komori/search/pv/certificate/selection_compare.hpp"
#include "komori/search/pv/repair/defense_audit.hpp"
#include "komori/search/pv/resolve/guided_or_schedule.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "komori/search/report/search_info_reporter.hpp"
#include "search/pv_completed_state_test_helper.hpp"
#include "test_lib.hpp"

namespace komori::search {

struct FinalizationTestOutput : EngineOutputInterface {
  std::vector<std::string> messages;
  std::function<void(std::string_view)> on_message;
  void operator()(const SearchState&, const MultiPVInfo&) override {}
  void operator()(const SearchState&, std::string_view message) override {
    messages.emplace_back(message);
    if (on_message) {
      on_message(message);
    }
  }
  void OutputResult(const SearchState&, MovesFromRootView) override {}
  void SetMateSearch(bool) override {}
};

class SearchCorePvFinalizationTest : public testing::Test {
 protected:
  // 局所PV枠だけを進める。共有stopと明示USI制限は変更しない。
  void AdvancePvWorkToRemaining(std::uint64_t remaining) {
    ASSERT_TRUE(PvWorkBudget::Active());
    const auto available = PvWorkBudget::Remaining(monitor_.NodeCount());
    if (available > remaining) {
      nodes_.fetch_add(available - remaining, std::memory_order_relaxed);
    }
  }
  void CheckZeroWorkLimitPreservesMonitorStop(bool user_stop) {
    std::atomic_uint64_t nodes{0};
    NodeCounters counters{&nodes};
    std::atomic_bool stop{user_stop};
    SearchMonitor monitor{Span<std::atomic_uint64_t*>{counters},
                          &stop,
                          1,
                          0,
                          5000,
                          user_stop ? std::numeric_limits<std::uint64_t>::max() : 0,
                          1};
    monitor.SetReplayWorkOnly(true);
    auto core = std::make_unique<SearchCore>(monitor, tt_, moves_, 0, true, false, 1, true);
    PvWorkBudget::Scope scope{0};
    scope.Settings().Default(PvLimit::kPvNodes, 0);
    EXPECT_TRUE(core->ShouldStop());
    EXPECT_NE(monitor.StopReason() & (user_stop ? kThreadsStop : kNodeLimit), 0U);
  }
  void CheckPostAdoptionExtraShortenIsLocalToTheShortenPhase() {
    PvWorkBudget::Scope work{monitor_.NodeCount()};
    auto private_core = std::make_unique<SearchCore>(monitor_, tt_, moves_, 0, false, false, 1, true);
    PvWorkBudget::ExtraShorten post_adoption_extra_shorten;
    ASSERT_TRUE(post_adoption_extra_shorten.Arm(1));
    {
      PvWorkBudget::ExtraShorten::Phase phase{post_adoption_extra_shorten, monitor_.NodeCount()};
      nodes_.fetch_add(1, std::memory_order_relaxed);
      EXPECT_TRUE(core_->ShouldStop());
      EXPECT_TRUE(private_core->ShouldStop());
      EXPECT_EQ(monitor_.StopReason(), 0U);
      EXPECT_FALSE(stop_.load());
      EXPECT_TRUE(phase.Finish(monitor_.NodeCount()));
    }
    // 完成処理とprivate coreへも局所停止を持ち越さない。
    EXPECT_FALSE(core_->ShouldStop());
    EXPECT_FALSE(private_core->ShouldStop());
    EXPECT_EQ(monitor_.StopReason(), 0U);
    EXPECT_FALSE(stop_.load());
  }
  void CheckPostAdoptionExtraShortenCompletionKeepsOtherStops(unsigned scenario) {
    PvWorkBudget::Scope work{monitor_.NodeCount()};
    PvWorkBudget::ExtraShorten post_adoption_extra_shorten;
    ASSERT_TRUE(post_adoption_extra_shorten.Arm(1));
    PvWorkBudget::ExtraShorten::Phase phase{post_adoption_extra_shorten, monitor_.NodeCount()};
    {
      PvWorkBudget::ExtraShorten::Completion completion{monitor_.NodeCount()};
      nodes_.fetch_add(2, std::memory_order_relaxed);
      EXPECT_TRUE(PvWorkBudget::ExtraShorten::LimitHit(monitor_.NodeCount()));
      EXPECT_FALSE(core_->ShouldStop());
      if (scenario == 0) {
        stop_.store(true);
        // 詰み探索の間引きを候補確定時と同じ明示検査で通す。post_adoption_extra_shortenは共有stopを消さない。
        ASSERT_TRUE(monitor_.ShouldStop(0, true));
        EXPECT_NE(monitor_.StopReason() & kThreadsStop, 0U);
      } else if (scenario == 1) {
        core_->pv_node_end_ = monitor_.NodeCount();
      } else if (scenario == 2) {
        work.Settings().Default(PvLimit::kPvNodes, 2);
      } else {
        core_->private_gc_pressure_stop_ = true;
      }
      EXPECT_TRUE(core_->ShouldStop());
      EXPECT_FALSE(PvWorkBudget::ExtraShorten::Stopped(monitor_.NodeCount()));
    }
    EXPECT_TRUE(PvWorkBudget::ExtraShorten::Stopped(monitor_.NodeCount()));
    EXPECT_TRUE(phase.Finish(monitor_.NodeCount()));
    EXPECT_EQ(post_adoption_extra_shorten.Spent(), 2U);
  }
  void CheckStartedProbeCompletesOrHonorsConsumeStop(bool allow, bool with_reporter = true, bool diag_output = true) {
    TestNode n{"3pkp3/3p1p3/5G3/9/4r3R/9/9/9/4K4 b g 1", NodeType::kOrNode};
    n.Pos().set_nodes(&nodes_);
    ASSERT_TRUE(core_->ConstructPv(*n, {MateLen{1}}));
    const auto before = n.Pos().sfen();
    // R構成を行う通常取得と同じreporterを用意する。H-only診断経路とは分ける。
    LocalExpansion expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kRevisited, MateLen::MaxLen()};
    EngineOption option{};
    option.diag.debug_output = diag_output;
    FinalizationTestOutput output;
    SearchInfoReporter reporter{
        output, monitor_, tt_, expansion, option, moves_, ScoreMaker{option.score_calculation, n->GetNodeType()}};
    if (with_reporter) {
      core_->SetReporter(&reporter);
    }
    const auto restore_reporter = Defer([&] { core_->SetReporter(nullptr); });
    PvWorkBudget::Scope work{monitor_.NodeCount()};
    PvWorkBudget::ExtraShorten post_adoption_extra_shorten;
    ASSERT_TRUE(post_adoption_extra_shorten.Arm(1));
    const auto start_nodes = monitor_.NodeCount();
    PvWorkBudget::ExtraShorten::Phase phase{post_adoption_extra_shorten, start_nodes};
    std::uint64_t calls = 0;
    {
      PvWorkBudget::ExtraShorten::Completion completion{start_nodes};
      const auto consume = [&] {
        if (++calls == 1) {
          nodes_.fetch_add(1, std::memory_order_relaxed);
        }
        return (allow || calls < 3) && !core_->ShouldStop();
      };
      CertifiedRepairProbeContext request;
      request.max_len = MateLen{3};
      request.hash_mb = 16;
      request.node_limit = 250000;
      request.unseeded_node_limit = 250000;
      request.certificate_node_limit = 256;
      request.guide_table = &tt_;
      request.guide_actual_cap = MateLen{8};
      const auto probe = core_->certified_.ProbeCertifiedRepair(*n, request, consume);
      EXPECT_TRUE(PvWorkBudget::ExtraShorten::LimitHit(monitor_.NodeCount()));
      EXPECT_TRUE(probe.context_restored);
      EXPECT_EQ(n.Pos().sfen(), before);
      EXPECT_EQ(static_cast<bool>(probe.certificate), allow) << probe.certificate_reason;
      if (allow) {
        ASSERT_TRUE(probe.rule_certificate);
        EXPECT_EQ(probe.certificate->resolution.update.len, MateLen{3});
        EXPECT_EQ(probe.rule_certificate->rule_upper, MateLen{3});
        EXPECT_FALSE(probe.certificate_stop_hit);
      } else {
        EXPECT_TRUE(probe.certificate_stop_hit);
      }
      EXPECT_GT(calls, 1U);
      EXPECT_EQ(monitor_.StopReason(), 0U);
      EXPECT_FALSE(stop_.load());
    }
    EXPECT_TRUE(core_->ShouldStop());
    EXPECT_TRUE(phase.Finish(monitor_.NodeCount()));
    EXPECT_EQ(post_adoption_extra_shorten.Spent(), monitor_.NodeCount() - start_nodes);
    EXPECT_FALSE(core_->ShouldStop());
  }
  void CheckReachedPostAdoptionExtraShortenRejectsNewProbeAndKeepsPrivateTable() {
    TestNode n{"3pkp3/3p1p3/5G3/9/4r3R/9/9/9/4K4 b g 1", NodeType::kOrNode};
    const auto before = n.Pos().sfen();
    auto table = std::make_unique<tt::TranspositionTable>();
    table->Resize(1);
    const auto* address = table.get();
    std::uint64_t calls = 0;
    PvWorkBudget::ExtraShorten post_adoption_extra_shorten;
    ASSERT_TRUE(post_adoption_extra_shorten.Arm(0));
    PvWorkBudget::ExtraShorten::Phase phase{post_adoption_extra_shorten, monitor_.NodeCount()};
    CertifiedRepairProbeContext request;
    request.max_len = MateLen{3};
    request.hash_mb = 16;
    request.node_limit = 250000;
    request.unseeded_node_limit = 250000;
    request.certificate_node_limit = 256;
    const auto probe = core_->certified_.ProbeCertifiedRepair(
        *n, request,
        [&] {
          ++calls;
          return true;
        },
        std::move(table));
    EXPECT_TRUE(probe.context_restored);
    EXPECT_TRUE(probe.certificate_stop_hit);
    EXPECT_FALSE(probe.certificate);
    EXPECT_EQ(probe.table.get(), address);
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(probe.search_nodes, 0U);
    EXPECT_STREQ(probe.search_reason, "post_adoption_extra_shorten");
    EXPECT_EQ(n.Pos().sfen(), before);
    EXPECT_TRUE(phase.Finish(monitor_.NodeCount()));
  }
  enum class SharedGcRole : std::uint8_t { kOrdinaryWorker, kReplayFront, kMainSearch, kMainPvConstruction };
  void CheckSharedReplayGcRole(bool replay_role) {
    CheckSharedGcRole(replay_role ? SharedGcRole::kReplayFront : SharedGcRole::kOrdinaryWorker);
  }
  void CheckSharedGcRole(SharedGcRole role) {
    TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b r 1", NodeType::kOrNode};
    n.Pos().set_nodes(&nodes_);
    auto& table = tt_.GetRegularTable();
    table.Resize(32 * 16);
    auto entry = table.PointerOf(0);
    std::vector<Key> seeds;
    for (unsigned i = 0; i < 12; ++i, ++entry) {
      const Key key = (static_cast<Key>(i) << 32) | (static_cast<Key>(i) << 28);
      seeds.push_back(key);
      entry->Init(key, HAND_ZERO, 0);
      entry->UpdateUnknown(0, 1, 1);
    }
    ASSERT_EQ(table.Capacity(), 16U);
    ASSERT_EQ(table.CalculateHashRate(), 0.75);
    const auto before_sfen = n.Pos().sfen();
    const bool main_role = role == SharedGcRole::kMainSearch || role == SharedGcRole::kMainPvConstruction;
    auto role_core = std::make_unique<SearchCore>(monitor_, tt_, moves_, 0, main_role, false, 1, true);
    role_core->PushExpansion(*n, VisitState::kFirstVisit, MateLen{31}, ExactLenTag{});
    // 保存された通常GCのskipだけを次回dueの直前へ進める。private GCは使わない。
    for (unsigned i = 1; i < detail::HashfullCheckSkipRatio(1); ++i) {
      ASSERT_FALSE(monitor_.ShouldCheckHashfull());
    }
    if (role == SharedGcRole::kReplayFront) {
      role_core->EnableSingleThreadReplayGc();
    }
    tt::SearchResult result = tt::SearchResult::MakeFirstVisit(1, 1);
    if (main_role) {
      // 全workerの合流後にmainだけが進める手順構築では、GC担当workerの代わりに通常TTを回収する。
      // 同じ呼び出しでsessionだけを外した詰み探索では回収しない。
      PvConstructionSession session{*role_core};
      const std::function<bool()> step = kAlwaysTrue;
      IsolatedProbeBudget budget{step};
      result = role_core->SearchImplCore(*n, SearchThresholds{1, 1}, MateLen{31}, budget, nullptr, std::nullopt,
                                         SearchCore::PvUpdateMode::kIncremental,
                                         role == SharedGcRole::kMainPvConstruction ? &session : nullptr);
    } else {
      result = role_core->SearchImpl(*n, SearchThresholds{1, 1}, MateLen{31});
    }
    role_core->PopExpansion();
    unsigned remaining = 0;
    entry = table.PointerOf(0);
    for (unsigned i = 0; i < 16; ++i, ++entry) {
      const auto snapshot = entry->LoadSnapshot();
      remaining += !snapshot.IsNull() && std::find(seeds.begin(), seeds.end(), snapshot.BoardKey()) != seeds.end();
    }
    if (role == SharedGcRole::kReplayFront || role == SharedGcRole::kMainPvConstruction) {
      EXPECT_LT(remaining, seeds.size());
    } else {
      EXPECT_EQ(remaining, seeds.size());
    }
    EXPECT_EQ(role_core->private_gc_count_, 0U);
    EXPECT_FALSE(role_core->private_gc_next_nodes_);
    EXPECT_EQ(n.Pos().sfen(), before_sfen);
    EXPECT_EQ(monitor_.StopReason(), 0U);
    EXPECT_FALSE(stop_.load());
    static_cast<void>(result);
  }
  void CheckReplayGcRoleKeepsMonitorSchedule() {
    SearchMonitor replay_monitor{Span<std::atomic_uint64_t*>{counters_},
                                 &stop_,
                                 128,
                                 1000,
                                 5000,
                                 std::numeric_limits<std::uint64_t>::max(),
                                 1,
                                 [this] { return now_; }};
    SearchMonitor mirror{Span<std::atomic_uint64_t*>{counters_},
                         &stop_,
                         128,
                         1000,
                         5000,
                         std::numeric_limits<std::uint64_t>::max(),
                         1,
                         [this] { return now_; }};
    auto role_core = std::make_unique<SearchCore>(replay_monitor, tt_, moves_, 0, true, false, 1, true);
    // 保存時点のskip位相と非ゼロのnodeしきい値を引き継ぐことを検証する。
    for (unsigned i = 0; i < 17; ++i) {
      ASSERT_FALSE(replay_monitor.ShouldCheckHashfull());
      ASSERT_FALSE(mirror.ShouldCheckHashfull());
    }
    nodes_.store(12345);
    const auto before_nodes = replay_monitor.NodeCount();
    const auto before_time = replay_monitor.RemainingMs(0);
    role_core->EnableSingleThreadReplayGc();
    EXPECT_EQ(replay_monitor.NodeCount(), before_nodes);
    EXPECT_EQ(replay_monitor.RemainingMs(0), before_time);
    // 切替のない同条件monitorと次回以降のcheck周期を比較する。
    for (unsigned i = 0; i < 2 * detail::HashfullCheckSkipRatio(1); ++i) {
      EXPECT_EQ(replay_monitor.ShouldCheckHashfull(), mirror.ShouldCheckHashfull());
    }
    EXPECT_EQ(replay_monitor.StopReason(), mirror.StopReason());
  }
  void CheckPrivateGc(bool pressure) {
    TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b r 1", NodeType::kOrNode};
    auto& table = tt_.GetRegularTable();
    table.Resize(32 * 16);
    ASSERT_EQ(table.Capacity(), 16U);
    auto entry = table.PointerOf(0);
    for (unsigned i = 0; i < 12; ++i, ++entry) {
      const Key key = (static_cast<Key>(i) << 32) | (static_cast<Key>(i) << 28);
      entry->Init(key, HAND_ZERO, 0);
      if (pressure) {
        entry->UpdateProven(MateLen{7}, 0, MOVE_NONE, true, table.CurrentProtectionGeneration());
      } else {
        entry->UpdateUnknown(0, 1, 1);
      }
    }
    const auto reason = monitor_.StopReason();
    core_->private_gc_next_nodes_ = monitor_.NodeCount();
    core_->MaybeCollectGarbage(*n);
    EXPECT_EQ(core_->private_gc_count_, 1U);
    EXPECT_EQ(core_->private_gc_pressure_stop_, pressure);
    EXPECT_EQ(monitor_.StopReason(), reason);
    if (pressure) {
      EXPECT_TRUE(core_->ShouldStop());
      EXPECT_FALSE(monitor_.ShouldStop(0, true));
    } else {
      EXPECT_LT(table.CalculateHashRate(), 0.75);
      const auto next = *core_->private_gc_next_nodes_;
      EXPECT_GT(next, monitor_.NodeCount());
      core_->MaybeCollectGarbage(*n);
      EXPECT_EQ(core_->private_gc_count_, 1U);
    }
  }
  void CheckMissingShortGuideRecovery(std::uint32_t cap,
                                      std::uint64_t read_limit,
                                      bool expected,
                                      const char* sfen = "3pkp3/3p1p3/5G3/9/4r3R/9/9/9/4K4 b Pg 1") {
    TestNode n{sfen, NodeType::kOrNode};
    PvProofCertificateReadStatus status;
    PvProofCertificateReadDiagnostics diagnostics;
    diagnostics.recover_missing_short_mate = true;
    const auto proof = ReadBoundedPvProofCertificate(
        *n, MateLen{cap}, [](const Node&) -> std::optional<Move> { return std::nullopt; }, kAlwaysTrue, std::nullopt,
        &status, &diagnostics, read_limit);
    ASSERT_EQ(static_cast<bool>(proof), expected) << status.reason;
    if (!expected && cap == 63 && read_limit > 1) {
      EXPECT_FALSE(status.stop_hit);
      EXPECT_FALSE(status.stops.Has(PvStopReason::kCertificateReads));
      EXPECT_FALSE(status.stops.Has(PvStopReason::kCertificateLogical));
    }
    if (proof) {
      EXPECT_EQ(proof->resolution.update.len, MateLen{3});
      MovesFromRoot line;
      for (auto item = proof->resolution.witness; item && item->GetMove() != MOVE_NONE; item = item->Next()) {
        line.Push(item->GetMove());
      }
      EXPECT_TRUE(ValidatePvSuffix(*n, line, nullptr));
      EXPECT_TRUE(IsStrictPvTerminal(*n, line));
    }
  }
  void ExpectNoCertifiedOwners() const {
    EXPECT_TRUE(core_->PvTt().CertifiedRepair().proofs.empty());
    EXPECT_TRUE(core_->PvTt().CertifiedRepair().rule_proofs.empty());
  }
  enum class Interruption { kNone, kExternalStop, kReconstructWorkLimit, kMemoryCap };

  void CheckPartialRuleProducerKeepsContext(bool interrupt, bool integrity_failure = false) {
    DiagnosticSettings diag;
    diag.pv_trace = true;
    core_->SetPvDiagnostics(diag);
    TestNode n{"3pkp3/3p1p3/5G3/8R/9/9/9/9/4K4 b Pg 1", NodeType::kOrNode};
    n.Pos().set_nodes(&nodes_);
    auto solver = std::make_unique<SearchCore>(monitor_, tt_, moves_, 0, false, false, 1, false);
    solver->SetPvDiagnostics(diag);
    solver->PushExpansion(*n, VisitState::kFirstVisit, MateLen{15}, ExactLenTag{});
    const auto searched = solver->IterativeDeepeningSearch(*n, {});
    solver->PopExpansion();
    ASSERT_EQ(searched.Pn(), 0U);
    const auto attack = n->DoMoveScoped(searched.GetProvenData().pv_move);
    const auto guide = [&](const Node& current) -> std::optional<Move> {
      const auto value = tt_.Retrieve<LookupMode::kExactLen>(current).result;
      if (value.Pn() == 0 && value.GetProvenData().pv_move != MOVE_NONE) {
        return value.GetProvenData().pv_move;
      }
      for (const auto item : MoveList<LEGAL_ALL>{current.Pos()}) {
        if (!current.Pos().gives_check(item.move)) {
          continue;
        }
        const auto scope = n->DoMoveScoped(item.move);
        if (MoveList<LEGAL_ALL>{n.Pos()}.size() == 0) {
          return item.move;
        }
      }
      return std::nullopt;
    };
    PvProofCertificateReadStatus proof_status;
    actual_ = ReadBoundedPvProofCertificate(*n, MateLen{15}, guide, kAlwaysTrue, std::nullopt, &proof_status);
    ASSERT_TRUE(actual_) << proof_status.reason << " attack=" << USI::move(searched.GetProvenData().pv_move)
                         << " sfen=" << n.Pos().sfen();
    const auto before = n.Pos().sfen();
    const auto path = n->GetPathKey();
    LocalExpansion expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kRevisited, MateLen::MaxLen()};
    EngineOption option{};
    option.diag.debug_output = true;  // 内部診断のメッセージを検査する。
    option.diag = diag;
    FinalizationTestOutput output;
    std::optional<MovesFromRoot> last_valid;
    std::optional<MovesFromRoot> at_stop;
    bool stopped_at_producer = false;
    std::uint64_t digest_at_stop = 0;
    const std::vector<Move> history(n->MovesFromStart().begin(), n->MovesFromStart().end());
    output.on_message = [&](std::string_view message) {
      if (message.find("pv partial rule producer begin") != std::string_view::npos) {
        stopped_at_producer = true;
        at_stop = last_valid;
        digest_at_stop = diagnostic::PvFixture::TableDigest(tt_);
        if (integrity_failure) {
          core_->StopForPvHistoryFailure();
        } else if (interrupt) {
          stop_.store(true);
        }
      }
    };
    SearchInfoReporter reporter{
        output, monitor_, tt_, expansion, option, moves_, ScoreMaker{option.score_calculation, n->GetNodeType()}};
    core_->SetReporter(&reporter);
    inject_actual_ = true;
    const auto pv = core_->ConstructPv(*n, {actual_->resolution.update.len, [&](const MovesFromRoot& line) {
                                              const bool valid = ValidatePvSuffix(*n, line, nullptr);
                                              if (valid && !stopped_at_producer) {
                                                last_valid = line;
                                              }
                                              return valid;
                                            }});
    ASSERT_TRUE(stopped_at_producer);
    ASSERT_TRUE(at_stop);
    ASSERT_TRUE(pv);
    if (interrupt || integrity_failure) {
      EXPECT_TRUE(std::equal(pv->begin(), pv->end(), at_stop->begin(), at_stop->end()));
    } else {
      const auto completed = std::find_if(output.messages.begin(), output.messages.end(), [](const auto& message) {
        return message.find("pv partial rule producer actual=1") != std::string::npos &&
               message.find("retained=1") != std::string::npos;
      });
      EXPECT_NE(completed, output.messages.end());
    }
    EXPECT_TRUE(ValidatePvSuffix(*n, *pv, nullptr));
    EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest_at_stop);
    EXPECT_FALSE(detail::g_pv_display_capture_rule);
    EXPECT_EQ(n.Pos().sfen(), before);
    EXPECT_EQ(n->GetPathKey(), path);
    EXPECT_EQ((std::vector<Move>{n->MovesFromStart().begin(), n->MovesFromStart().end()}), history);
    if (integrity_failure) {
      EXPECT_NE(monitor_.StopReason() & kPvIntegrityFailure, 0U);
      EXPECT_EQ(monitor_.StopReason() & kThreadsStop, 0U);
      EXPECT_TRUE(tt_.PvIntegrityFailed());
      EXPECT_FALSE(stop_.load());
      tt_.NewSearch();
      EXPECT_FALSE(tt_.PvIntegrityFailed());
      EXPECT_NE(diagnostic::PvFixture::TableDigest(tt_), digest_at_stop);
    }
  }

  enum class ProducerInterruption { kNone, kVirtualStop, kMemory };

  void CheckProducerLongDefenseAndVirtualAcquisition(ProducerInterruption mode) {
    DiagnosticSettings diag;
    diag.pv_trace = true;
    core_->SetPvDiagnostics(diag);
    TestNode n{"9/9/3p1pp2/3pk1p2/3p1pp2/6G2/5NN2/4r3R/4K4 b gsln 1", NodeType::kOrNode};
    n.Pos().set_nodes(&nodes_);
    auto solver = std::make_unique<SearchCore>(monitor_, tt_, moves_, 0, false, false, 1, false);
    solver->SetPvDiagnostics(diag);
    solver->PushExpansion(*n, VisitState::kFirstVisit, MateLen{15}, ExactLenTag{});
    const auto searched = solver->IterativeDeepeningSearch(*n, {});
    solver->PopExpansion();
    ASSERT_EQ(searched.Pn(), 0U);
    const Depth root_depth = n->GetDepth();
    const auto guide = [&](const Node& current) -> std::optional<Move> {
      const auto depth = current.GetDepth() - root_depth;
      if (depth == 0) {
        return USI::to_move(current.Pos(), "1h5h");
      }
      const auto value = tt_.Retrieve<LookupMode::kExactLen>(current).result;
      if (value.Pn() == 0 && value.GetProvenData().pv_move != MOVE_NONE) {
        return value.GetProvenData().pv_move;
      }
      for (const Move move : MoveList<LEGAL_ALL>{current.Pos()}) {
        if (!current.Pos().gives_check(move)) {
          continue;
        }
        const auto scope = n->DoMoveScoped(move);
        if (MoveList<LEGAL_ALL>{n.Pos()}.size() == 0) {
          return move;
        }
      }
      if (depth == 2) {
        for (const Move move : MoveList<LEGAL_ALL>{current.Pos()}) {
          if (!is_drop(move) && current.Pos().capture(move) && current.Pos().gives_check(move)) {
            return move;
          }
        }
      }
      return std::nullopt;
    };
    PvProofCertificateReadStatus status;
    actual_ = ReadBoundedPvProofCertificate(*n, MateLen{15}, guide, kAlwaysTrue, std::nullopt, &status);
    ASSERT_TRUE(actual_) << status.reason;
    const auto before = n.Pos().sfen();
    const auto path = n->GetPathKey();
    const std::vector<Move> history(n->MovesFromStart().begin(), n->MovesFromStart().end());
    LocalExpansion expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kRevisited, MateLen::MaxLen()};
    EngineOption option{};
    option.diag.debug_output = true;  // 内部診断のメッセージを検査する。
    option.diag = diag;
    FinalizationTestOutput output;
    std::optional<std::uint64_t> before_tt;
    std::optional<MovesFromRoot> prior_line;
    bool producer_started = false;
    bool stopped = false;
    output.on_message = [&](std::string_view message) {
      if (message.find("pv partial rule producer begin") != std::string_view::npos) {
        before_tt = diagnostic::PvFixture::TableDigest(tt_);
        producer_started = true;
        if (mode == ProducerInterruption::kMemory) {
          auto memory = PvMemoryBudget::Current();
          ASSERT_NE(memory, nullptr);
          EXPECT_FALSE(memory->Reserve(memory->Remaining() + 1));
          stopped = true;
        }
      }
    };
    SearchInfoReporter reporter{
        output, monitor_, tt_, expansion, option, moves_, ScoreMaker{option.score_calculation, n->GetNodeType()}};
    core_->SetReporter(&reporter);
    inject_actual_ = true;
    on_monitor_now_ = [&] {
      if (mode == ProducerInterruption::kVirtualStop && producer_started && !stopped &&
          n->MovesFromStart().size() >= history.size() + 3) {
        stopped = true;
        stop_.store(true);
      }
    };
    const auto reset_callback = Defer([&] { on_monitor_now_ = {}; });
    const auto pv = core_->ConstructPv(*n, {actual_->resolution.update.len, [&](const MovesFromRoot& line) {
                                              const bool valid = ValidatePvSuffix(*n, line, nullptr);
                                              if (valid && !producer_started) {
                                                prior_line = line;
                                              }
                                              return valid;
                                            }});
    std::string trace;
    for (const auto& message : output.messages) {
      trace += message + "\n";
    }
    ASSERT_TRUE(before_tt) << trace;
    ASSERT_TRUE(pv) << trace;
    EXPECT_TRUE(ValidatePvSuffix(*n, *pv, nullptr));
    EXPECT_NE(trace.find("pv partial rule producer actual=1"), std::string::npos) << trace;
    if (mode == ProducerInterruption::kNone) {
      EXPECT_NE(trace.find("virtual_calls=10"), std::string::npos) << trace;
    } else {
      EXPECT_TRUE(stopped) << trace;
      EXPECT_NE(trace.find("retained=0"), std::string::npos) << trace;
      if (mode == ProducerInterruption::kVirtualStop) {
        EXPECT_NE(trace.find("virtual_calls=1"), std::string::npos) << trace;
      }
      ASSERT_TRUE(prior_line);
      EXPECT_TRUE(std::equal(pv->begin(), pv->end(), prior_line->begin(), prior_line->end()));
    }
    EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), *before_tt);
    EXPECT_EQ(n.Pos().sfen(), before);
    EXPECT_EQ(n->GetPathKey(), path);
    EXPECT_EQ((std::vector<Move>{n->MovesFromStart().begin(), n->MovesFromStart().end()}), history);
  }

  SearchCorePvFinalizationTest()
      : monitor_{Span<std::atomic_uint64_t*>{counters_},
                 &stop_,
                 1,
                 1000,
                 5000,
                 std::numeric_limits<std::uint64_t>::max(),
                 1,
                 [this] {
                   if (inject_actual_) {
                     inject_actual_ = false;
                     EXPECT_TRUE(core_->PvTt().CertifiedRepair().Retain(*actual_));
                   }
                   if (on_monitor_now_) {
                     on_monitor_now_();
                   }
                   return now_;
                 }} {
    tt_.Resize(16);
    core_ = std::make_unique<SearchCore>(monitor_, tt_, moves_, 0, true, false, 4, true);
  }

  bool ReadPvWitnessThroughCandidate(Node& n, ResolveCandidate& candidate, PvConstructionSession& session) {
    return core_->resolve_.ReadPvWitnessThroughCandidate(n, candidate, session);
  }

  void CheckCompletedOwnerProbeUsesOnlyTheNewParent() {
    TestNode n{"3pkp3/3p1p3/5G3/9/4r3R/9/9/9/4K4 b g 1", NodeType::kOrNode};
    ASSERT_TRUE(core_->ConstructPv(*n, {MateLen{1}}));
    const auto guide = [&](const Node& node) -> std::optional<Move> {
      const auto result = tt_.Retrieve<LookupMode::kExactLen>(node).result;
      return result.Pn() == 0 ? std::optional{result.GetProvenData().pv_move} : std::nullopt;
    };
    const auto original = ReadBoundedPvProofCertificate(*n, MateLen{8}, guide, kAlwaysTrue);
    ASSERT_TRUE(original);
    const auto move = original->root->Selected();
    n->DoMove(move);
    PvCompletedOwnerStatus status;
    const auto child = ReadCompletedOwnerProof(*n, core_->PvTt().CertifiedRepair().receipt_session, MateLen{8}, guide,
                                               kAlwaysTrue, status, 256);
    ASSERT_TRUE(child) << status.reason;
    ASSERT_TRUE(core_->PvTt().CertifiedRepair().RetainCompletedOwner(*n, child, kAlwaysTrue));
    n->UndoMove();
    unsigned calls = 0;
    CertifiedRepairProbeContext request;
    request.max_len = original->resolution.update.len;
    request.hash_mb = 16;
    request.node_limit = 250000;
    request.unseeded_node_limit = 250000;
    request.certificate_node_limit = 256;
    request.guide_table = &tt_;
    request.guide_actual_cap = MateLen{8};
    request.forced_root_move = move;
    const auto probe = core_->certified_.ProbeCertifiedRepair(*n, request, [&] { return ++calls < 100000; });
    ASSERT_TRUE(probe.completed_owner) << probe.certificate_reason;
    ASSERT_TRUE(probe.certificate);
    EXPECT_TRUE(probe.context_restored);
    EXPECT_EQ(probe.certificate_fresh_nodes, 1U);
    EXPECT_EQ(probe.certificate_reads, 1U);
    EXPECT_EQ(probe.certificate_reused_nodes, child->Actual().root->NodeCount());
    EXPECT_EQ(probe.certificate->root->NodeCount(), original->root->NodeCount());
    EXPECT_EQ(probe.search_nodes, 0U);
    EXPECT_EQ(probe.rule_certificate->kind, PvRuleProofKind::kOr);
    EXPECT_EQ(probe.rule_certificate->or_child, child->Rule());
    EXPECT_EQ(core_->PvTt().CertifiedRepair().FindCompletedOwner(*n, MateLen{8}), probe.completed_owner);
    EXPECT_TRUE(VerifyPvRuleProof(*n, probe.rule_certificate, kAlwaysTrue));
  }

  void CheckFreshOrdinaryProbeBootstrap() {
    TestNode n{"3pkp3/3p1p3/5G3/9/4r3R/9/9/9/4K4 b g 1", NodeType::kOrNode};
    ASSERT_TRUE(core_->ConstructPv(*n, {MateLen{1}}));
    const auto guide = [&](const Node& node) -> std::optional<Move> {
      const auto result = tt_.Retrieve<LookupMode::kExactLen>(node).result;
      return result.Pn() == 0 ? std::optional{result.GetProvenData().pv_move} : std::nullopt;
    };
    const auto expected = ReadBoundedPvProofCertificate(*n, MateLen{8}, guide, kAlwaysTrue);
    ASSERT_TRUE(expected);
    ASSERT_TRUE(core_->PvTt().CertifiedRepair().rule_proofs.empty());
    LocalExpansion expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kRevisited, MateLen::MaxLen()};
    EngineOption option{};
    option.diag.debug_output = true;  // 内部診断のメッセージを検査する。
    FinalizationTestOutput output;
    SearchInfoReporter reporter{
        output, monitor_, tt_, expansion, option, moves_, ScoreMaker{option.score_calculation, n->GetNodeType()}};
    core_->SetReporter(&reporter);
    const auto restore_reporter = Defer([&] { core_->SetReporter(nullptr); });
    CertifiedRepairProbeContext request;
    request.max_len = expected->resolution.update.len;
    request.hash_mb = 16;
    request.node_limit = 250000;
    request.unseeded_node_limit = 250000;
    request.certificate_node_limit = 256;
    request.guide_table = &tt_;
    request.guide_actual_cap = MateLen{8};
    request.forced_root_move = expected->root->Selected();
    const auto probe = core_->certified_.ProbeCertifiedRepair(*n, request, kAlwaysTrue);
    ASSERT_TRUE(probe.rule_certificate) << probe.certificate_reason;
    ASSERT_TRUE(probe.completed_owner) << "kind=" << static_cast<int>(probe.rule_certificate->kind)
                                       << " restored=" << probe.context_restored
                                       << " reused=" << probe.certificate_reused_nodes
                                       << " default=" << n->HasOnlyDefaultHistory()
                                       << " active=" << PvRuleReplayActivity::Active()
                                       << " repetition=" << static_cast<bool>(n->RepetitionStartOrInferior())
                                       << " stop=" << PvWorkBudget::ReadScope::Stopped();
    EXPECT_TRUE(probe.completed_owner->Matches(*n, core_->PvTt().CertifiedRepair().receipt_session));
    EXPECT_EQ(probe.completed_owner->Rule()->kind, PvRuleProofKind::kActual);
    EXPECT_EQ(probe.certificate_owner_fresh_nodes, 0U);
    EXPECT_GT(probe.certificate_fresh_nodes, 0U);
    EXPECT_EQ(core_->PvTt().CertifiedRepair().FindCompletedOwner(*n, MateLen{8}), probe.completed_owner);
    EXPECT_TRUE(VerifyPvRuleProof(*n, probe.rule_certificate, kAlwaysTrue));
  }

  void CheckOwnerFailureReservations(unsigned scenario) {
    TestNode n{scenario == 1 ? "8k/6+P2/8p/9/9/9/9/9/R8 b rb 1" : "3pkp3/3p1p3/5G3/9/4r3R/9/9/9/4K4 b g 1",
               NodeType::kOrNode};
    if (scenario == 1) {
      // 子に2節点より長いHがある実局面を通常solverで作る。metadataは変更しない。
      auto solver = std::make_unique<SearchCore>(monitor_, tt_, moves_, 0, false, false, 1, false);
      solver->PushExpansion(*n, VisitState::kFirstVisit, MateLen{31}, ExactLenTag{});
      const auto solved = solver->IterativeDeepeningSearch(*n, {});
      solver->PopExpansion();
      ASSERT_EQ(solved.Pn(), 0U);
      tt_.Store(*n, solved);  // solverが返した根の実指し手もreaderのguideとして保存する。
    } else {
      ASSERT_TRUE(core_->ConstructPv(*n, {MateLen{1}}));
    }
    const auto guide = [&](const Node& node) -> std::optional<Move> {
      const auto result = tt_.Retrieve<LookupMode::kExactLen>(node).result;
      return result.Pn() == 0 ? std::optional{result.GetProvenData().pv_move} : std::nullopt;
    };
    const auto actual = ReadBoundedPvProofCertificate(*n, scenario == 1 ? MateLen{31} : MateLen{8}, guide, kAlwaysTrue);
    ASSERT_TRUE(actual);
    n->DoMove(actual->root->Selected());
    const MoveList<LEGAL_ALL> legal{n->Pos()};
    ASSERT_GT(legal.size(), 1U);
    n->DoMove(*legal.begin());
    PvCompletedOwnerStatus acquired;
    const auto first =
        ReadCompletedOwnerProof(*n, core_->PvTt().CertifiedRepair().receipt_session,
                                scenario == 1 ? MateLen{31} : MateLen{8}, guide, kAlwaysTrue, acquired, 256);
    ASSERT_TRUE(first);
    ASSERT_TRUE(core_->PvTt().CertifiedRepair().RetainCompletedOwner(*n, first, kAlwaysTrue));
    n->UndoMove();
    ASSERT_EQ(actual->root->Children().size(), 1U);
    const auto parent_actual_nodes = actual->root->Children().front().second->NodeCount();
    const auto logical_node_limit = scenario == 1 ? parent_actual_nodes - 1 : 256;
    if (scenario == 1) {
      // 全応手数の下限は満たすが、実際の完成AND親だけ1節点収まらない枠。
      // 不足兄弟の取得後に起きるlogical失敗でも、割当済みfresh予約を返さない。
      ASSERT_EQ(n->GetNodeType(), NodeType::kAndNode);
      ASSERT_GE(logical_node_limit, 1 + 2ULL * MovePicker{*n}.size());
      ASSERT_LT(logical_node_limit, parent_actual_nodes);
    }
    const auto before = n->Pos().sfen();
    const auto proofs_before = core_->PvTt().CertifiedRepair().proofs.size();
    std::uint64_t shared_fresh = 0;
    const auto shared_limit = scenario == 3 ? 3U : std::numeric_limits<std::uint64_t>::max();
    PvWorkBudget::FreshHScope shared_reservation{shared_limit, shared_fresh};
    if (scenario == 3) {
      ASSERT_GE(legal.size(), 3U);
    }
    CertifiedRepairProbeContext request;
    request.max_len = scenario == 0 ? MateLen{1} : MateLen{2};
    request.hash_mb = 16;
    request.node_limit = 250000;
    request.unseeded_node_limit = 250000;
    request.certificate_node_limit = logical_node_limit;
    request.guide_table = &tt_;
    request.guide_actual_cap = scenario == 1 ? MateLen{31} : MateLen{8};
    const auto probe = core_->certified_.ProbeCertifiedRepair(
        *n, request, [&] { return scenario != 2 || !PvRuleReplayActivity::Active(); });
    EXPECT_TRUE(probe.context_restored);
    EXPECT_EQ(n->Pos().sfen(), before);
    EXPECT_GT(probe.certificate_owner_fresh_nodes, 0U);
    EXPECT_GE(probe.certificate_fresh_nodes, probe.certificate_owner_fresh_nodes);
    EXPECT_EQ(probe.certificate_fresh_nodes, shared_fresh);
    EXPECT_LE(shared_fresh, shared_limit);
    if (scenario == 0) {
      EXPECT_EQ(probe.certificate_owner_fresh_nodes, 2 * (legal.size() - 1) + 1);
      EXPECT_GT(probe.certificate_fresh_nodes, probe.certificate_owner_fresh_nodes);  // fallback H割当も加算する。
    } else if (scenario == 3) {
      // 一つの不足子H完成後、次の不足子Hは1節点だけ作って失敗。fallbackへ返却しない。
      EXPECT_EQ(probe.certificate_owner_fresh_nodes, 3U);
      EXPECT_EQ(probe.certificate_fresh_nodes, 3U);
      EXPECT_STREQ(probe.certificate_capacity_reason, "fresh_nodes");
      EXPECT_FALSE(probe.certificate);
      EXPECT_FALSE(probe.certificate_stop_hit);
      EXPECT_GT(core_->PvTt().CertifiedRepair().proofs.size(), proofs_before);
      EXPECT_EQ(PvWorkBudget::FreshHScope::Remaining(), 0U);
    } else if (scenario == 1) {
      EXPECT_LE(probe.certificate_owner_fresh_nodes, logical_node_limit);
      EXPECT_FALSE(probe.certificate);
      EXPECT_TRUE(probe.stops.Has(PvStopReason::kCertificateLogical));
      EXPECT_NE(std::string{probe.certificate_capacity_reason}, "logical_minimum");
    } else {
      EXPECT_EQ(probe.certificate_owner_fresh_nodes, 2U);  // 最初の不足兄弟Hのみ。親Hは未完成。
    }
    if (scenario == 2) {
      EXPECT_TRUE(probe.certificate_stop_hit);
      EXPECT_GT(core_->PvTt().CertifiedRepair().proofs.size(), proofs_before);
    }
    const auto pool = PvWorkBudget::ReadCapacity();
    const auto bytes = probe.certificate_fresh_nodes * PvWorkBudget::kBytesPerActualNode;
    EXPECT_LT(PvWorkBudget::ProofCapacity(n->GetDepth(), bytes, pool),
              PvWorkBudget::ProofCapacity(n->GetDepth(), 0, pool));
  }

  void CheckReturnedBishopProofWithRealHistory() {
    // 保存長手順の末尾だけを局所比較する。初期盤面から全実着手を再生し履歴を切らない。
    Position position;
    StateInfo state;
    position.set("8k/9/9/9/9/9/9/9/9 b R2GSr2b2g3s4n4l18p 1", &state, Threads[0]);
    position.set_nodes(&nodes_);
    Node n{position, NodeType::kOrNode, 334334, 0};
    std::istringstream text{
        "R*1c R*1b G*2b 1a2b S*3c 2b3a G*3b 1b3b 3c3b 3a3b R*3d 3b4b "
        "3d4d 4b5b 4d5d 5b6b 5d6d 6b7b 6d7d 7b8b 7d8d 8b7b 8d8c+ "
        "7b6a 1c6c+ 6a5a 8c8a 5a4b 8a7b B*6b 7b6b B*5b 6b5b"};
    std::string token;
    while (text >> token) {
      const auto move = USI::to_move(n.Pos(), token);
      ASSERT_NE(move, MOVE_NONE);
      ASSERT_TRUE(n.Pos().legal(move));
      ASSERT_TRUE(n.GetNodeType() != NodeType::kOrNode || n.Pos().gives_check(move));
      n.DoMove(move);
    }
    EXPECT_EQ(n.GetDepth(), 33);
    const auto before = n.Pos().sfen();
    const auto path = n.GetPathKey();
    const auto history = n.MovesFromStart();
    const MovesFromRoot saved{history.begin(), history.end()};
    std::uint64_t calls = 0;
    const std::function<bool()> consume = [&] { return ++calls < 100000; };
    CertifiedRepairProbeContext native_request;
    native_request.max_len = MateLen{6};
    native_request.hash_mb = 16;
    native_request.node_limit = 250000;
    native_request.unseeded_node_limit = 250000;
    native_request.certificate_node_limit = 131072;
    native_request.actual_cap_override = MateLen{6};
    const auto native = core_->certified_.ProbeCertifiedRepair(n, native_request, consume);
    ASSERT_TRUE(native.certificate) << native.certificate_reason;
    PvActualHandAdjustedStatus hand_adjusted_status;
    const auto hand_adjusted = RecordPvHandAdjustedActualProof(n, native.certificate->root, BISHOP, MateLen{6}, consume,
                                                               hand_adjusted_status, 131072);
    EXPECT_FALSE(hand_adjusted);
    EXPECT_STREQ(hand_adjusted_status.reason, "hand_adjusted_extra_response");
    EXPECT_EQ(hand_adjusted_status.source_responses, 6U);
    EXPECT_EQ(hand_adjusted_status.target_responses, 7U);
    PvProofCertificateReadStatus returned_status;
    const auto returned =
        ReadReturnedPiecePvProof(n, native.certificate->root, BISHOP, MateLen{6}, consume, returned_status, 16384);
    ASSERT_TRUE(returned) << returned_status.reason;
    EXPECT_EQ(returned->resolution.update.len, MateLen{4});
    EXPECT_NE(returned->root->Context()[2], native.certificate->root->Context()[2]);
    EXPECT_NE(returned->root->Context()[3], native.certificate->root->Context()[3]);
    EXPECT_EQ(n.Pos().sfen(), before);
    EXPECT_EQ(n.GetPathKey(), path);
    EXPECT_FALSE(
        ReadReturnedPiecePvProof(n, native.certificate->root, BISHOP, MateLen{6}, consume, returned_status, 0));
    EXPECT_EQ(n.Pos().sfen(), before);
    {
      n.Pos().steal_hand(BISHOP);
      const auto restore_hand = Defer([&] { n.Pos().give_hand(BISHOP); });
      const auto adjusted_sfen = n.Pos().sfen();
      const auto adjusted = core_->certified_.ProbeCertifiedRepair(n, native_request, consume);
      ASSERT_TRUE(adjusted.certificate) << adjusted.certificate_reason;
      EXPECT_LE(adjusted.certificate->resolution.update.len, MateLen{6});
      EXPECT_TRUE(adjusted.context_restored);
      EXPECT_EQ(n.Pos().sfen(), adjusted_sfen);
      EXPECT_EQ(n.GetPathKey(), path);
      EXPECT_TRUE(std::equal(saved.begin(), saved.end(), n.MovesFromStart().begin(), n.MovesFromStart().end()));
    }
    auto held = *native.certificate;
    const detail::ScopedPvDisplayCaptureRule display_scope;
    for (const auto& [drop_text, capture_text] : {std::pair{"B*5b", "6b5b"}, std::pair{"B*6b", "7b6b"}}) {
      n.UndoMove();
      n.UndoMove();
      const auto expected_h = std::string_view{drop_text} == "B*5b" ? MateLen{6} : MateLen{8};
      const auto parent_before = n.Pos().sfen();
      const auto parent_context = detail::InterpositionProofContext(n);
      CertifiedRepairProbeContext base_request;
      base_request.max_len = expected_h;
      base_request.hash_mb = 16;
      base_request.node_limit = 250000;
      base_request.unseeded_node_limit = 250000;
      base_request.certificate_node_limit = 131072;
      base_request.actual_cap_override = expected_h;
      const auto base = core_->certified_.ProbeCertifiedRepair(n, base_request, consume);
      ASSERT_TRUE(base.certificate) << base.certificate_reason;
      const auto drop = USI::to_move(n.Pos(), drop_text);
      PvWitnessContext after_drop;
      Move capture = MOVE_NONE;
      {
        const auto scope = n.DoMoveScoped(drop);
        after_drop = detail::InterpositionProofContext(n);
        capture = USI::to_move(n.Pos(), capture_text);
      }
      const auto guide = [&](const Node& current) -> std::optional<Move> {
        if (detail::InterpositionProofContext(current) == after_drop) {
          return capture;
        }
        const auto known = base.table->Retrieve<LookupMode::kExactLen>(current).result;
        return known.Pn() == 0 ? std::optional{known.GetProvenData().pv_move} : std::nullopt;
      };
      PvProofCertificateReadDiagnostics diagnostics;
      diagnostics.certified_reuse = [&](const Node& current, MateLen upper) {
        return HasCompletedPvProofRootContract(current, held, upper, std::nullopt, 131072) ? held.root : nullptr;
      };
      PvProofCertificateReadStatus actual_status;
      const auto actual = ReadBoundedPvProofCertificate(n, expected_h, guide, consume, std::nullopt, &actual_status,
                                                        &diagnostics, 131072);
      ASSERT_TRUE(actual) << actual_status.reason;
      EXPECT_EQ(actual->resolution.update.len, expected_h);
      PvRuleCompositionCoverage coverage;
      PvInterpositionVerificationStatus rule_status;
      const PvVirtualProofProvider provider = [&](Node& at_native, Move reply, Move take, const auto& completed,
                                                  MateLen cap) -> std::optional<PvVirtualCaptureEvidence> {
        if (!completed) {
          return std::nullopt;
        }
        PvProofCertificateReadStatus returned_status;
        const auto adjusted = ReadReturnedPiecePvProof(at_native, completed, move_dropped_piece(reply), cap, consume,
                                                       returned_status, 512);
        if (!adjusted) {
          return std::nullopt;
        }
        return PvVirtualCaptureEvidence{take, completed, adjusted->root, adjusted->resolution.update.len};
      };
      const auto rule = ReadComposedPvRuleProof(n, actual->root, consume, coverage, rule_status, 131072, provider);
      ASSERT_TRUE(rule) << rule_status.reason;
      EXPECT_EQ(rule->rule_upper, MateLen{4});
      ASSERT_TRUE(rule->batch);
      const auto row = std::find_if(rule->batch->candidates.begin(), rule->batch->candidates.end(),
                                    [&](const auto& candidate) { return candidate.move == drop; });
      ASSERT_NE(row, rule->batch->candidates.end());
      EXPECT_TRUE(row->removed);
      ASSERT_TRUE(row->child_rule_proof);
      ASSERT_TRUE(row->child_rule_proof->or_child);
      EXPECT_EQ(detail::FixedCaptureInterpositionBranchUpper(*row), MateLen{6});
      EXPECT_EQ(row->child_rule_proof->or_child->rule_upper, MateLen{4});
      EXPECT_TRUE(VerifyPvRuleProof(n, rule, consume, &rule_status, 131072)) << rule_status.reason;
      EXPECT_FALSE(VerifyPvRuleProof(n, rule, kAlwaysFalse, &rule_status, 131072));
      Node wrong{n.Pos(), n.GetNodeType(), n.GetPathKey() ^ 1, n.GetDepth()};
      EXPECT_FALSE(VerifyPvRuleProof(wrong, rule, consume, &rule_status, 131072));
      EXPECT_EQ(row->actual_child->Update().len + 1, expected_h);
      EXPECT_EQ(row->child_rule_upper + 1, MateLen{6});
      EXPECT_EQ(n.Pos().sfen(), parent_before);
      EXPECT_EQ(detail::InterpositionProofContext(n), parent_context);
      held = *actual;
    }
  }

  void CheckForcedOrProofUsesTheRequestedMove() {
    // 複数の一手詰があるOR。solverもreaderも指定した同じ一辺を選ぶ。
    // 左右対称局面では片側の手を探索から除くので、攻方玉を 4九 に置いて対称を崩す。
    for (const auto* text : {"G*4b", "G*6b"}) {
      TestNode n{"4k4/9/3RPR3/9/9/9/9/9/3K5 b G 1", NodeType::kOrNode};
      n.Pos().set_nodes(&nodes_);
      const auto before = n.Pos().sfen();
      const Move forced = USI::to_move(n.Pos(), text);
      ASSERT_NE(forced, MOVE_NONE);
      CertifiedRepairProbeContext request;
      request.max_len = MateLen{1};
      request.hash_mb = 16;
      request.node_limit = 1000;
      request.unseeded_node_limit = 1000;
      request.certificate_node_limit = 128;
      request.forced_root_move = forced;
      const auto probe = core_->certified_.ProbeCertifiedRepair(*n, request, kAlwaysTrue);
      ASSERT_EQ(probe.result.Pn(), 0U);
      EXPECT_EQ(probe.result.GetProvenData().pv_move, forced);
      ASSERT_TRUE(probe.certificate);
      EXPECT_EQ(probe.certificate->root->Selected(), forced);
      ASSERT_EQ(probe.certificate->root->Children().size(), 1U);
      EXPECT_EQ(probe.certificate->root->Children().front().first, forced);
      EXPECT_EQ(probe.certificate->resolution.update.len, MateLen{1});
      EXPECT_TRUE(HasCompletedPvProofRootContract(*n, *probe.certificate, MateLen{1}, forced, 128));
      EXPECT_EQ(n.Pos().sfen(), before);
    }
  }

  void CheckForcedOrProofPreservesHistoryAndRejectsDifferentHands() {
    Position pos;
    StateInfo state;
    pos.set("9/4k4/3RPR3/9/9/9/9/9/4K4 w G 1", &state, nullptr);
    pos.set_nodes(&nodes_);
    Node n{pos, NodeType::kAndNode};
    const Move escape = USI::to_move(pos, "5b5a");
    ASSERT_TRUE(pos.legal(escape));
    n.DoMove(escape);
    const auto before = pos.sfen();
    const auto history = n.MovesFromStart();
    const MovesFromRoot saved{history.begin(), history.end()};
    const auto path = n.GetPathKey();
    const auto or_hand = n.OrHand();
    const auto and_hand = n.AndHand();
    const Move forced = USI::to_move(pos, "G*4b");
    CertifiedRepairProbeContext request;
    request.max_len = MateLen{1};
    request.hash_mb = 16;
    request.node_limit = 1000;
    request.unseeded_node_limit = 1000;
    request.certificate_node_limit = 128;
    request.forced_root_move = forced;
    const auto probe = core_->certified_.ProbeCertifiedRepair(n, request, kAlwaysTrue);
    ASSERT_TRUE(probe.certificate);
    EXPECT_TRUE(probe.context_restored);
    EXPECT_EQ(pos.sfen(), before);
    EXPECT_EQ(n.GetPathKey(), path);
    EXPECT_EQ(n.OrHand(), or_hand);
    EXPECT_EQ(n.AndHand(), and_hand);
    EXPECT_TRUE(std::equal(saved.begin(), saved.end(), n.MovesFromStart().begin(), n.MovesFromStart().end()));
    EXPECT_TRUE(HasCompletedPvProofRootContract(n, *probe.certificate, MateLen{1}, forced, 128));
    pos.give_hand(GOLD);  // 攻方手番なので攻方の金を玉方へ戻す。同じNode/実履歴を維持する。
    EXPECT_FALSE(HasCompletedPvProofRootContract(n, *probe.certificate, MateLen{1}, forced, 128));
    pos.steal_hand(GOLD);
    EXPECT_EQ(pos.sfen(), before);
  }

  void CheckForcedOrProofRejectsAnAndRoot() {
    TestNode n{"4k4/4G4/3RPR3/9/9/9/9/9/4K4 w - 1", NodeType::kAndNode};
    n.Pos().set_nodes(&nodes_);
    const auto before = n.Pos().sfen();
    CertifiedRepairProbeContext request;
    request.max_len = MateLen{1};
    request.hash_mb = 16;
    request.node_limit = 1000;
    request.unseeded_node_limit = 1000;
    request.certificate_node_limit = 128;
    request.forced_root_move = make_move(SQ_51, SQ_41, W_KING);
    const auto probe = core_->certified_.ProbeCertifiedRepair(*n, request, kAlwaysTrue);
    EXPECT_NE(probe.result.Pn(), 0U);
    EXPECT_FALSE(probe.certificate);
    EXPECT_STREQ(probe.search_reason, "invalid_forced_or_move");
    EXPECT_EQ(n.Pos().sfen(), before);
  }

  void CheckNamedBudgetLivesThroughRuleReplay() {
    TestNode n{"4k4/9/3RPR3/9/9/9/9/9/4K4 b G 1", NodeType::kOrNode};
    n.Pos().set_nodes(&nodes_);
    const Move forced = USI::to_move(n.Pos(), "G*4b");
    CertifiedRepairProbeContext request;
    request.max_len = MateLen{1};
    request.hash_mb = 16;
    request.node_limit = 1000;
    request.unseeded_node_limit = 1000;
    request.certificate_node_limit = 128;
    request.forced_root_move = forced;
    const auto probe = core_->certified_.ProbeCertifiedRepair(*n, request, kAlwaysTrue);
    ASSERT_TRUE(probe.certificate);
    unsigned calls = 0;
    // verifierはstd::functionを借用する。lambda変換の一時値ではなく実体を生存させる。
    const std::function<bool()> budget = [&] {
      ++calls;
      return true;
    };
    PvRuleCompositionCoverage coverage;
    PvInterpositionVerificationStatus composition;
    const auto rule = ReadComposedPvRuleProof(*n, probe.certificate->root, budget, coverage, composition, 128);
    ASSERT_TRUE(rule);
    ASSERT_TRUE(coverage.complete);
    const auto before = calls;
    PvInterpositionVerificationStatus status;
    detail::InterpositionProofReplay reader{*n, 128, budget, status};
    const auto verified = reader.ReadRule(rule);
    ASSERT_TRUE(verified);
    EXPECT_EQ(*verified, MateLen{1});
    EXPECT_GT(calls, before);
  }

  void CheckSharedCompletedPvNodeEndUsesEarliest() {
    std::atomic<std::uint64_t> deadline{0};
    std::vector<std::thread> workers;
    for (std::uint64_t i = 0; i < 16; ++i) {
      workers.emplace_back([&, i] { RefineStage::PublishCompletedPvNodeEnd(&deadline, 8000 + i); });
    }
    for (auto& worker : workers) {
      worker.join();
    }
    EXPECT_EQ(deadline.load(), 8000);
    EXPECT_EQ(RefineStage::PublishCompletedPvNodeEnd(&deadline, 9000), 8000);
    EXPECT_EQ(RefineStage::PublishCompletedPvNodeEnd(nullptr, 9000), 9000);
    deadline.store(0);
    EXPECT_EQ(RefineStage::PublishCompletedPvNodeEnd(&deadline, 12000), 12000);
  }

  // 詰み探索の高速経路は、PV専用のscopeと局所状態が1つでもあれば使わない。
  void CheckOrdinaryStopStateExcludesPvState() {
    EXPECT_TRUE(core_->IsOrdinaryStopState());
    {
      PvWorkBudget::Scope work{monitor_.NodeCount()};
      EXPECT_FALSE(core_->IsOrdinaryStopState());
    }
    EXPECT_TRUE(core_->IsOrdinaryStopState());
    {
      const PvMemoryBudgetScope memory{std::make_shared<PvMemoryBudget>(), 0};
      EXPECT_FALSE(core_->IsOrdinaryStopState());
    }
    core_->pv_node_end_ = 1;
    EXPECT_FALSE(core_->IsOrdinaryStopState());
    core_->pv_node_end_.reset();
    core_->completed_pv_shorten_active_ = true;
    EXPECT_FALSE(core_->IsOrdinaryStopState());
    core_->completed_pv_shorten_active_ = false;
    EXPECT_TRUE(core_->IsOrdinaryStopState());
  }

  // 詰み探索の高速経路でも共有monitorの停止は拾い、PV専用のnode上限だけは読まない。
  void CheckOrdinaryStopFollowsOnlySharedMonitor() {
    core_->ordinary_stop_ = true;
    core_->pv_node_end_ = monitor_.NodeCount();
    EXPECT_FALSE(core_->ShouldStop());
    core_->ordinary_stop_ = false;
    EXPECT_TRUE(core_->ShouldStop());
    core_->pv_node_end_.reset();
    EXPECT_FALSE(core_->ShouldStop());
    core_->ordinary_stop_ = true;
    EXPECT_FALSE(core_->ShouldStop());
    monitor_.SignalPvIntegrityFailure();
    EXPECT_TRUE(core_->ShouldStop());
    core_->ordinary_stop_ = false;
  }

  void CheckCompletedPvNodeLimitIsConfinedToShorten() {
    PvWorkBudget::Scope work{monitor_.NodeCount()};
    core_->completed_pv_node_end_ = 1500;
    nodes_.store(1499);
    const auto remaining_time = core_->RemainingPvTimeMs();
    core_->completed_pv_shorten_active_ = true;
    EXPECT_FALSE(core_->ShouldStop());
    nodes_.store(1500);
    EXPECT_TRUE(core_->ShouldStop());
    EXPECT_EQ(core_->RemainingPvTimeMs(), remaining_time);
    EXPECT_EQ(monitor_.StopReason(), 0);
    core_->completed_pv_shorten_active_ = false;
    EXPECT_FALSE(core_->ShouldStop());
  }

  void CheckScheduledChildRepairReconstructsAllDefenses(bool missing_other_proof) {
    DiagnosticSettings diag;
    diag.pv_trace = true;
    Position position;
    StateInfo state;
    // 6aの銀が6c6aの一手詰を遮り、二つの王逃げの実上界を3/5手で区別する。
    position.set("1+R1S5/5k3/3+R5/9/9/9/9/9/9 b - 1", &state, nullptr);
    position.set_nodes(&nodes_);
    Node n{position, NodeType::kOrNode};
    const auto attack_scope = n.DoMoveScoped(USI::to_move(n.Pos(), "8a7b"));
    const auto before_sfen = n.Pos().sfen();
    const auto before_path = n.GetPathKey();
    const auto saved = n.MovesFromStart();
    const MovesFromRoot before_history{saved.begin(), saved.end()};
    const Move king = USI::to_move(n.Pos(), "4b3a");
    const Move selected_defense = USI::to_move(n.Pos(), "4b4a");
    auto solver = std::make_unique<SearchCore>(monitor_, tt_, moves_, 0, false, false, 1, true);
    solver->SetPvDiagnostics(diag);
    const auto guide = [&](const Node& node) -> std::optional<Move> {
      auto& mutable_node = const_cast<Node&>(node);
      Move mate = MOVE_NONE;
      if (node.GetNodeType() == NodeType::kOrNode &&
          solver->PvTt().TryStoreOnePlyMate(mutable_node, MateLen{15}, &mate)) {
        return mate;
      }
      auto result = tt_.Retrieve<LookupMode::kExactLen>(node).result;
      if (result.Pn() != 0) {
        solver->PushExpansion(mutable_node, VisitState::kFirstVisit, MateLen{15}, ExactLenTag{});
        result = solver->IterativeDeepeningSearch(mutable_node, {});
        solver->PopExpansion();
      }
      return result.Pn() == 0 ? std::optional<Move>{result.GetProvenData().pv_move} : std::nullopt;
    };
    const auto guided_proof = [&](Move defense, const std::vector<std::string>& line, MateLen limit) {
      const auto defense_scope = n.DoMoveScoped(defense);
      std::map<Key, Move> preferred;
      {
        MovesFromRoot moves;
        for (const auto& text : line) {
          const Move move = USI::to_move(n.Pos(), text);
          const MovePicker picker{n};
          EXPECT_TRUE(std::any_of(picker.begin(), picker.end(), [&](const auto& child) { return child.move == move; }));
          if (n.GetNodeType() == NodeType::kOrNode) {
            preferred[n.BoardKey()] = move;
          }
          n.DoMove(move);
          moves.Push(move);
        }
        EXPECT_TRUE(IsStrictPvTerminal(n, MovesFromRoot{}));
        for (std::size_t i = 0; i < moves.size(); ++i) {
          n.UndoMove();
        }
      }
      PvProofCertificateReadStatus status;
      const auto proof = ReadBoundedPvProofCertificate(
          n, limit,
          [&](const Node& node) -> std::optional<Move> {
            if (const auto found = preferred.find(node.BoardKey()); found != preferred.end()) {
              return found->second;
            }
            return guide(node);
          },
          kAlwaysTrue, std::nullopt, &status);
      EXPECT_TRUE(proof) << "fixture defense=" << defense << " limit=" << limit << " reason=" << status.reason
                         << " failed_depth=" << status.context[4];
      return proof;
    };
    const auto other = guided_proof(king, {"6c3c", "3a2a", "7b3b", "2a1a", "3b2b"}, MateLen{5});
    const auto long_selected =
        guided_proof(selected_defense, {"7b5b", "4a3a", "6c3c", "3a2a", "5b3b", "2a1a", "3b2b"}, MateLen{7});
    const auto short_selected = guided_proof(selected_defense, {"6c5b", "4a3a", "5b3b"}, MateLen{3});
    ASSERT_TRUE(other);
    ASSERT_TRUE(long_selected);
    ASSERT_TRUE(short_selected);
    ASSERT_EQ(other->resolution.update.len, MateLen{5});
    ASSERT_EQ(long_selected->resolution.update.len, MateLen{7});
    ASSERT_EQ(short_selected->resolution.update.len, MateLen{3});
    const auto seed = [&](auto&& self, Node& node, const PvNodePtr<const PvProofCertificateNode>& proof) -> void {
      const auto& u = proof->Update();
      tt_.StoreProtected(node, tt::SearchResult::MakeProven(u.hand, u.len, u.unused, proof->Selected()), true);
      for (const auto& edge : proof->Children()) {
        const auto scope = node.DoMoveScoped(edge.first);
        self(self, node, edge.second);
      }
    };
    tt_.Clear();
    {
      const auto scope = n.DoMoveScoped(king);
      seed(seed, n, other->root);
    }
    {
      const auto scope = n.DoMoveScoped(selected_defense);
      seed(seed, n, long_selected->root);
    }
    // 初期TT監査が別の短い攻めを取得する前に、全合法AND応手を含む8手の実証明を所有させる。
    const auto initial_guide = [&](const Node& node) -> std::optional<Move> {
      const auto found = tt_.Retrieve<LookupMode::kExactLen>(node).result;
      return found.Pn() == 0 ? std::optional<Move>{found.GetProvenData().pv_move} : guide(node);
    };
    actual_ = ReadBoundedPvProofCertificate(n, MateLen{8}, initial_guide, kAlwaysTrue);
    ASSERT_TRUE(actual_);
    ASSERT_EQ(actual_->resolution.update.len, MateLen{8});
    ASSERT_EQ(actual_->resolution.witness->GetMove(), selected_defense);
    ASSERT_GE(actual_->root->Children().size(), 2U);
    LocalExpansion expansion{ExactLenTag{}, {}, tt_, n, VisitState::kRevisited, MateLen::MaxLen()};
    EngineOption option{};
    option.diag.debug_output = true;  // 内部診断のメッセージを検査する。
    option.diag = diag;
    FinalizationTestOutput output;
    SearchInfoReporter reporter{
        output, monitor_, tt_, expansion, option, moves_, ScoreMaker{option.score_calculation, n.GetNodeType()}};
    core_ = std::make_unique<SearchCore>(monitor_, tt_, moves_, 0, true, false, 2, true);
    core_->SetPvDiagnostics(diag);
    core_->SetReporter(&reporter);
    bool injected = false, proposed = false, scheduled = false, child_certified = false;
    bool missing_injected = false, reconstructing = false, failed_parent = false, propagated = false;
    PvNodePtr<const PvProofCertificateNode> repaired_child;
    MovesFromRoot initial;
    output.on_message = [&](std::string_view message) {
      if (!initial.empty() && !injected &&
          message.find("pv repair frontier iteration=0 phase=settle") != std::string_view::npos) {
        injected = true;
        const auto scope = n.DoMoveScoped(selected_defense);
        // OR根の旧7手ownerを残し、下流だけを3手証明へ更新して数値提案を作る。
        for (const auto& edge : short_selected->root->Children()) {
          const auto child_scope = n.DoMoveScoped(edge.first);
          seed(seed, n, edge.second);
        }
      }
      if (message.find("pv certified parent proposal depth=2 target=3 expected=1") != std::string_view::npos) {
        proposed = true;
        AdvancePvWorkToRemaining(1750000);  // 作業量によるowner引継ぎ窓へ進め、初回ownerを差し替えない。
      }
      if (missing_other_proof && !missing_injected &&
          message.find("pv repair frontier iteration=1 phase=selected") != std::string_view::npos) {
        missing_injected = true;
        // 初期の全Hも失わせる。残った線形ownerや数値から全応手証明を推定させない。
        core_->PvTt().CertifiedRepair().proofs.clear();
        tt_.Clear();  // 通常TTだけでなく保護済みの entry に残る旧 complete も消す。
        {
          const auto selected_scope = n.DoMoveScoped(selected_defense);
          seed(seed, n, short_selected->root);
        }
        const auto scope = n.DoMoveScoped(king);
        const auto& u = other->root->Update();
        // 数値5手は残すが、下流を矛盾するdisprovenヒントへ置換する強いfault injection。
        // 単なるH欠落とは区別し、数値と不整合なヒントを実証明として再利用させない。
        tt_.Store(n, tt::SearchResult::MakeProven(u.hand, u.len, u.unused, other->root->Selected()));
        for (const auto& move : MovePicker{n}) {
          const auto child_scope = n.DoMoveScoped(move.move);
          tt_.Store(n, tt::SearchResult::MakeDisproven(n.AndHand()));
        }
      }
      if (message.find("pv certified propagate depth=1 target=4 ") != std::string_view::npos) {
        propagated = true;
      }
      if (message.find("pv deferred or proposal depth=2 target=3") != std::string_view::npos) {
        scheduled = true;
      }
      if (message.find("pv certified and repair depth=2 ") != std::string_view::npos &&
          message.find(" target=3 ") != std::string_view::npos &&
          message.find(" h_completed=1 ") != std::string_view::npos &&
          message.find(" r_accepted=1 ") != std::string_view::npos) {
        child_certified = true;
        // ConstructPv終了時に一時stateは戻るため、実際に完成したHを認証中に不変graphとして保持する。
        const PvWitnessContext context{n.BoardKey(), n.GetPathKey(), n.OrHand(),
                                       n.AndHand(),  n.GetDepth(),   n.GetNodeType()};
        repaired_child = core_->PvTt().CertifiedRepair().FindActualRoot(context, MateLen{3});
      }
      if (child_certified &&
          message.find("pv finalization phase=begin reserved=1 root_depth=1") != std::string_view::npos) {
        reconstructing = true;
      }
      if (reconstructing &&
          message.find("name=resolve_mate iteration=2 success=0 witness=0") != std::string_view::npos) {
        failed_parent = true;
      }
    };
    inject_actual_ = true;
    const auto pv = core_->ConstructPv(n, {MateLen{8}, [&](const MovesFromRoot& line) {
                                             const bool valid =
                                                 ValidatePvSuffix(n, line, nullptr) && IsStrictPvTerminal(n, line);
                                             if (valid && initial.empty()) {
                                               initial = line;
                                             }
                                             return valid;
                                           }});
    std::string trace;
    for (const auto& message : output.messages) {
      trace += message + "\n";
    }
    ASSERT_TRUE(injected) << trace;
    ASSERT_TRUE(proposed) << trace;
    ASSERT_TRUE(scheduled) << trace;
    ASSERT_TRUE(child_certified) << trace;
    ASSERT_TRUE(repaired_child) << trace;
    ASSERT_TRUE(reconstructing) << trace;
    ASSERT_EQ(initial.size(), 8U) << trace;
    ASSERT_EQ(initial[0], selected_defense) << trace;
    ASSERT_TRUE(pv) << trace;
    // 子の3手を親へ伝えると、親を私的TTで取り直し、別応手の真の3手を含む4手を得る。
    // 通常TTの5手ヒントや矛盾ヒントは使わない。数値だけの別応手を隠す経路は下の読取りで検査する。
    ASSERT_TRUE(propagated) << trace;
    ASSERT_EQ(pv->size(), 4U) << trace;
    EXPECT_EQ((*pv)[0], king) << trace;
    if (missing_other_proof) {
      EXPECT_TRUE(missing_injected) << trace;
      const auto incomplete_guide = [&](const Node& node) -> std::optional<Move> {
        const auto found = tt_.Retrieve<LookupMode::kExactLen>(node).result;
        return found.Pn() == 0 ? std::optional<Move>{found.GetProvenData().pv_move} : std::nullopt;
      };
      PvProofCertificateReadDiagnostics diagnostics;
      diagnostics.certified_reuse = [&](const Node& node,
                                        MateLen remaining) -> PvNodePtr<const PvProofCertificateNode> {
        const PvWitnessContext context{node.BoardKey(), node.GetPathKey(), node.OrHand(),
                                       node.AndHand(),  node.GetDepth(),   node.GetNodeType()};
        if (repaired_child->Context() == context && repaired_child->Update().len <= remaining) {
          return repaired_child;
        }
        for (const auto& edge : actual_->root->Children()) {
          if (edge.first != king && edge.second->Context() == context && edge.second->Update().len <= remaining) {
            return edge.second;
          }
        }
        return PvNodePtr<const PvProofCertificateNode>{};
      };
      MovesFromRoot rejected_history;
      diagnostics.on_first_reject = [&](const Node& node, MateLen, const char*,
                                        const std::vector<PvProofCertificateGuideStep>&) {
        const auto moves = node.MovesFromStart();
        rejected_history = MovesFromRoot{moves.begin(), moves.end()};
      };
      PvProofCertificateReadStatus status;
      // 正例と同じcap6なら正常な別応手H5は収まる。完成した選択子H3も実際に渡す。
      EXPECT_FALSE(ReadBoundedPvProofCertificate(n, MateLen{6}, incomplete_guide, kAlwaysTrue, std::nullopt, &status,
                                                 &diagnostics));
      EXPECT_STREQ(status.reason, "unknown_guide");
      EXPECT_FALSE(status.stop_hit || status.stops.Has(PvStopReason::kCertificateReads) ||
                   status.stops.Has(PvStopReason::kCertificateLogical));
      ASSERT_GT(rejected_history.size(), before_history.size());
      EXPECT_EQ(rejected_history[before_history.size()], king);
      RecordProperty("missing_proof_parent_cap", 6);
      RecordProperty("missing_proof_reason", status.reason);
    } else {
      EXPECT_FALSE(failed_parent) << trace;
      const auto reconstructed_guide = [](const Node&) -> std::optional<Move> { return std::nullopt; };
      PvProofCertificateReadDiagnostics diagnostics;
      diagnostics.certified_reuse = [&](const Node& node,
                                        MateLen remaining) -> PvNodePtr<const PvProofCertificateNode> {
        const PvWitnessContext context{node.BoardKey(), node.GetPathKey(), node.OrHand(),
                                       node.AndHand(),  node.GetDepth(),   node.GetNodeType()};
        if (repaired_child->Context() == context && repaired_child->Update().len <= remaining) {
          return repaired_child;
        }
        // 初期全Hの別応手は変更していない。数値ではなく、同履歴の完成子graphを渡す。
        for (const auto& edge : actual_->root->Children()) {
          if (edge.second->Context() == context && edge.second->Update().len <= remaining) {
            return edge.second;
          }
        }
        return PvNodePtr<const PvProofCertificateNode>{};
      };
      PvProofCertificateReadStatus reconstructed_status;
      const auto reconstructed = ReadBoundedPvProofCertificate(n, MateLen{6}, reconstructed_guide, kAlwaysTrue,
                                                               std::nullopt, &reconstructed_status, &diagnostics);
      ASSERT_TRUE(reconstructed) << "reason=" << reconstructed_status.reason << trace;
      EXPECT_EQ(reconstructed->resolution.update.len, MateLen{6});
      EXPECT_EQ(reconstructed->resolution.witness->GetMove(), king);
      EXPECT_EQ(reconstructed->root->Children().size(), actual_->root->Children().size());
    }
    EXPECT_TRUE(ValidatePvSuffix(n, *pv, nullptr));
    EXPECT_TRUE(IsStrictPvTerminal(n, *pv));
    EXPECT_EQ(n.Pos().sfen(), before_sfen);
    EXPECT_EQ(n.GetPathKey(), before_path);
    EXPECT_TRUE(
        std::equal(before_history.begin(), before_history.end(), n.MovesFromStart().begin(), n.MovesFromStart().end()));
    EXPECT_FALSE(stop_.load());
    RecordProperty("scheduled_child_actual_upper", 3);
    RecordProperty("other_defense_actual_upper", 5);
    RecordProperty("returned_parent_plies", static_cast<int>(pv->size()));
  }

  void CheckCompletedDefenseBound(unsigned kind) {
    // 実solverと全AND readerが返したHをそのまま保持する。証明metadataは変更しない。
    TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b rb 1", NodeType::kOrNode};
    n.Pos().set_nodes(&nodes_);
    auto solver = std::make_unique<SearchCore>(monitor_, tt_, moves_, 0, false, false, 1, false);
    solver->PushExpansion(*n, VisitState::kFirstVisit, MateLen{31}, ExactLenTag{});
    const auto solved = solver->IterativeDeepeningSearch(*n, {});
    solver->PopExpansion();
    ASSERT_EQ(solved.Pn(), 0U);
    const auto attack = n->DoMoveScoped(solved.GetProvenData().pv_move);
    const auto guide = [&](const Node& node) -> std::optional<Move> {
      const auto found = tt_.Retrieve<LookupMode::kExactLen>(node).result;
      return found.Pn() == 0 ? std::optional<Move>{found.GetProvenData().pv_move} : std::nullopt;
    };
    const auto full = ReadBoundedPvProofCertificate(*n, MateLen{31}, guide, kAlwaysTrue);
    ASSERT_TRUE(full);
    const Move defense = full->root->Selected();
    const auto selected = std::find_if(full->root->Children().begin(), full->root->Children().end(),
                                       [&](const auto& item) { return item.first == defense; });
    ASSERT_NE(selected, full->root->Children().end());
    const auto child = selected->second;
    const PvProofCertificate completed{MateResolution{child->Update(), child->Witness(), true, nullptr}, 0, child};
    ASSERT_GT(child->Update().len, MateLen::Zero());
    LookupEntry lookup;
    const auto actual = static_cast<NodeValue>(child->Update());
    lookup.hand = actual.hand;
    lookup.pn = actual.pn;
    lookup.dn = actual.dn;
    lookup.len = kind == 1 ? actual.len - 1 : actual.len + 4;
    lookup.unused = actual.unused;
    lookup.effective_unused = actual.effective_unused + 1;  // TT表示側だけに古い駒余り値を置く。
    const auto before = lookup;
    const auto before_sfen = n.Pos().sfen();
    const auto before_path = n->GetPathKey();
    const auto before_history = n->MovesFromStart();
    TestNode same_board_other_history{before_sfen, NodeType::kAndNode};
    same_board_other_history.Pos().set_nodes(&nodes_);
    unsigned calls = 0;
    const bool applied = ApplyCompletedPvDefenseUpperBound(kind == 2 ? *same_board_other_history : *n, defense, lookup,
                                                           completed, kind == 4 ? actual.len : actual.len + 2, [&] {
                                                             ++calls;
                                                             return kind != 3 && (kind != 5 || calls < 2);
                                                           });
    EXPECT_EQ(applied, kind == 0);
    if (kind == 0) {
      EXPECT_EQ(lookup.len, actual.len);
      EXPECT_EQ(lookup.hand, actual.hand);
      EXPECT_EQ(lookup.pn, actual.pn);
      EXPECT_EQ(lookup.dn, actual.dn);
      EXPECT_EQ(lookup.unused, actual.unused);
      EXPECT_EQ(lookup.effective_unused, actual.effective_unused);
      EXPECT_TRUE(lookup.resolved);
    } else {
      EXPECT_EQ(lookup.len, before.len);
      EXPECT_EQ(lookup.effective_unused, before.effective_unused);
    }
    if (kind == 3) {
      EXPECT_EQ(calls, 1U);
    }
    if (kind == 5) {
      EXPECT_EQ(calls, 2U);
    }
    EXPECT_EQ(completed.root, child);
    EXPECT_EQ(completed.resolution.update.len, actual.len);
    EXPECT_EQ(n.Pos().sfen(), before_sfen);
    EXPECT_EQ(n->GetPathKey(), before_path);
    EXPECT_TRUE(std::equal(before_history.begin(), before_history.end(), n->MovesFromStart().begin(),
                           n->MovesFromStart().end()));
    EXPECT_FALSE(stop_.load());
  }

  void CheckCompletedDefenseRecompare() {
    TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b rb 1", NodeType::kOrNode};
    n.Pos().set_nodes(&nodes_);
    auto solver = std::make_unique<SearchCore>(monitor_, tt_, moves_, 0, false, false, 1, false);
    solver->PushExpansion(*n, VisitState::kFirstVisit, MateLen{31}, ExactLenTag{});
    const auto searched = solver->IterativeDeepeningSearch(*n, {});
    solver->PopExpansion();
    ASSERT_EQ(searched.Pn(), 0U);
    const auto attack = n->DoMoveScoped(searched.GetProvenData().pv_move);
    const auto guide = [&](const Node& node) -> std::optional<Move> {
      const auto found = tt_.Retrieve<LookupMode::kExactLen>(node).result;
      return found.Pn() == 0 ? std::optional<Move>{found.GetProvenData().pv_move} : std::nullopt;
    };
    const auto full = ReadBoundedPvProofCertificate(*n, MateLen{31}, guide, kAlwaysTrue);
    ASSERT_TRUE(full);
    ASSERT_TRUE(full->resolution.witness);
    ASSERT_TRUE(full->resolution.witness->Next());
    const auto before_sfen = n.Pos().sfen();
    const auto before_history = n->MovesFromStart();
    const MovesFromRoot history{before_history.begin(), before_history.end()};
    const auto edge = std::find_if(full->root->Children().begin(), full->root->Children().end(),
                                   [&](const auto& item) { return item.first == full->root->Selected(); });
    ASSERT_NE(edge, full->root->Children().end());
    const auto child = edge->second;
    const PvProofCertificate child_proof{MateResolution{child->Update(), child->Witness(), true, nullptr}, 0, child};
    auto stale_next = std::make_shared<PvWitnessNode>(*full->resolution.witness->Next());
    MutatePvCompletedUpdateForTest(*stale_next, [&](auto& value) { value.len = stale_next->Update().len + 2; });
    auto stale_root = std::make_shared<PvWitnessNode>(*full->resolution.witness);
    stale_root->SetNext(stale_next);
    auto stale = full->resolution;
    stale.witness = stale_root;
    const auto lookup = [&](const Node& current, MateLen upper) -> std::optional<PvProofCertificate> {
      if (current.BoardKey() == child->Context()[0] && current.GetPathKey() == child->Context()[1] &&
          child->Update().len <= upper) {
        return child_proof;
      }
      return std::nullopt;
    };
    EXPECT_TRUE(HasShortenedPvSelectedDefense(*n, stale, lookup, kAlwaysTrue));
    {
      const auto defense = n->DoMoveScoped(full->root->Selected());
      ASSERT_EQ(n->GetNodeType(), NodeType::kOrNode);
      auto stale_child = child_proof.resolution;
      stale_child.update.len = stale_child.update.len + 2;
      EXPECT_TRUE(HasShortenedPvSelectedDefense(*n, stale_child, lookup, kAlwaysTrue));
      EXPECT_FALSE(HasShortenedPvSelectedDefense(*n, child_proof.resolution, lookup, kAlwaysTrue));
    }
    EXPECT_FALSE(HasShortenedPvSelectedDefense(*n, full->resolution, lookup, kAlwaysTrue));
    unsigned work = 0;
    EXPECT_FALSE(HasShortenedPvSelectedDefense(*n, stale, lookup, [&] { return ++work <= 1; }));
    EXPECT_EQ(work, 2U);
    const auto missing = [](const Node&, MateLen) -> std::optional<PvProofCertificate> { return std::nullopt; };
    EXPECT_FALSE(HasShortenedPvSelectedDefense(*n, stale, missing, kAlwaysTrue));
    // 完成Rだけが利用可能な場合も、旧AND辺の同contextへ再比較hintを渡す。
    // このcallbackは採用ではない。根・別履歴・停止後の再比較を許可しない。
    unsigned rule_reads = 0;
    const auto completed_rule = [&](const Node& current, MateLen upper) {
      ++rule_reads;
      return current.BoardKey() == child->Context()[0] && current.GetPathKey() == child->Context()[1] &&
             static_cast<std::uint64_t>(current.GetDepth()) == child->Context()[4] && child->Update().len <= upper;
    };
    EXPECT_TRUE(HasShortenedPvSelectedDefense(*n, stale, missing, kAlwaysTrue, completed_rule));
    EXPECT_GT(rule_reads, 0U);
    EXPECT_FALSE(HasShortenedPvSelectedDefense(*n, full->resolution, missing, kAlwaysTrue, completed_rule));
    rule_reads = 0;
    EXPECT_FALSE(HasShortenedPvSelectedDefense(*n, stale, missing, kAlwaysFalse, completed_rule));
    EXPECT_EQ(rule_reads, 0U);
    // 同履歴TT短縮hintは再比較だけを開く。旧所有witnessや監査印は変更しない。
    unsigned hint_reads = 0;
    const auto fresh_hint = [&](const Node& current, MateLen upper) {
      ++hint_reads;
      return current.BoardKey() == child->Context()[0] && current.GetPathKey() == child->Context()[1] &&
             child->Update().len <= upper;
    };
    EXPECT_TRUE(HasShortenedPvSelectedDefense(*n, stale, missing, kAlwaysTrue, {}, fresh_hint));
    EXPECT_GT(hint_reads, 0U);
    EXPECT_FALSE(HasShortenedPvSelectedDefense(*n, full->resolution, missing, kAlwaysTrue, {}, fresh_hint));
    hint_reads = 0;
    EXPECT_FALSE(HasShortenedPvSelectedDefense(*n, stale, missing, kAlwaysFalse, {}, fresh_hint));
    EXPECT_EQ(hint_reads, 0U);
    EXPECT_FALSE(stale.witness->Repair());
    auto wrong = child_proof;
    auto wrong_root = std::make_shared<PvProofCertificateNode>(*child);
    MutatePvCompletedContextForTest(*wrong_root, [&](auto& value) { value.path_key ^= 1; });
    wrong.root = wrong_root;
    const auto mismatch = [&](const Node&, MateLen) -> std::optional<PvProofCertificate> { return wrong; };
    EXPECT_FALSE(HasShortenedPvSelectedDefense(*n, stale, mismatch, kAlwaysTrue));
    EXPECT_TRUE(TrySetPvContextForTest(*wrong_root, child->Context()));
    auto nonfinal = static_cast<NodeValue>(child->Update());
    nonfinal.pn = 1;
    EXPECT_FALSE(PvCompletedUpdate::TryPack(nonfinal));
    wrong.resolution.update = nonfinal;
    EXPECT_FALSE(HasShortenedPvSelectedDefense(*n, stale, mismatch, kAlwaysTrue));
    EXPECT_EQ(n.Pos().sfen(), before_sfen);
    EXPECT_TRUE(std::equal(history.begin(), history.end(), n->MovesFromStart().begin(), n->MovesFromStart().end()));
    EXPECT_EQ(stale.witness, stale_root);  // hint判定は旧ownerを変更しない。
    // 所有indexの走査内で止まっても、hint側の後続consumeを再呼出ししない。
    ASSERT_TRUE(core_->PvTt().CertifiedRepair().Retain(*full));
    ASSERT_TRUE(core_->PvTt().CertifiedRepair().Retain(child_proof));
    unsigned index_calls = 0;
    core_->PvTt().CertifiedSeedRecompareConsume() = [&] { return ++index_calls <= 1; };
    const auto restore_hook = Defer([&] { core_->PvTt().CertifiedSeedRecompareConsume() = {}; });
    const auto fallback = core_->PvTt().LookupCertifiedRepairSeed(*n, full->resolution.update.len);
    ASSERT_TRUE(fallback);
    EXPECT_EQ(fallback->witness, full->resolution.witness);
    EXPECT_EQ(index_calls, 2U);
    EXPECT_EQ(n.Pos().sfen(), before_sfen);
  }

  void RunFailedLongestDefenseRead() {
    DiagnosticSettings diag;
    diag.pv_trace = true;
    Position position;
    StateInfo state;
    position.set("8k/6+P2/8p/9/9/9/9/9/R8 b rb 1", &state, nullptr);
    position.set_nodes(&nodes_);
    Node root{position, NodeType::kOrNode};
    Node* n = &root;
    auto solver = std::make_unique<SearchCore>(monitor_, tt_, moves_, 0, false, false, 1, false);
    solver->SetPvDiagnostics(diag);
    solver->PushExpansion(*n, VisitState::kFirstVisit, MateLen{31}, ExactLenTag{});
    const auto searched = solver->IterativeDeepeningSearch(*n, {});
    solver->PopExpansion();
    ASSERT_EQ(searched.Pn(), 0U);
    const auto attack_scope = n->DoMoveScoped(searched.GetProvenData().pv_move);
    const auto guide = [&](const Node& node) -> std::optional<Move> {
      const auto result = tt_.Retrieve<LookupMode::kExactLen>(node).result;
      return result.Pn() == 0 ? std::optional<Move>{result.GetProvenData().pv_move} : std::nullopt;
    };
    EXPECT_EQ(n->GetDepth(), 1U);
    const auto completed = ReadBoundedPvProofCertificate(*n, MateLen{31}, guide, kAlwaysTrue);
    EXPECT_EQ(n->GetDepth(), 1U);
    ASSERT_TRUE(completed);
    ASSERT_GE(completed->root->Children().size(), 2U);
    const auto long_edge = std::max_element(
        completed->root->Children().begin(), completed->root->Children().end(),
        [](const auto& lhs, const auto& rhs) { return lhs.second->Update().len < rhs.second->Update().len; });
    const auto short_edge = std::min_element(
        completed->root->Children().begin(), completed->root->Children().end(),
        [](const auto& lhs, const auto& rhs) { return lhs.second->Update().len < rhs.second->Update().len; });
    ASSERT_LT(short_edge->second->Update().len, long_edge->second->Update().len);
    MovesFromRoot short_line{short_edge->first};
    for (auto item = short_edge->second->Witness(); item; item = item->Next()) {
      short_line.Push(item->GetMove());
    }
    ASSERT_TRUE(ValidatePvSuffix(*n, short_line, nullptr));
    ASSERT_TRUE(IsStrictPvTerminal(*n, short_line));
    EXPECT_EQ(n->GetDepth(), 1U);
    const auto before_sfen = n->Pos().sfen();
    const auto history = n->MovesFromStart();
    const MovesFromRoot before_history{history.begin(), history.end()};
    // 一本の実際の短い合法線を、全AND応手の証明として使わない。
    const auto root_depth = n->GetDepth();
    const auto only_short_guide = [&](const Node& node) -> std::optional<Move> {
      if (node.GetDepth() == root_depth + 1 && node.MovesFromStart().back() != short_edge->first) {
        return std::nullopt;
      }
      return guide(node);
    };
    EXPECT_FALSE(
        ReadBoundedPvProofCertificate(*n, short_edge->second->Update().len + 1, only_short_guide, kAlwaysTrue));
    EXPECT_EQ(n->GetDepth(), 1U);
    core_ = std::make_unique<SearchCore>(monitor_, tt_, moves_, 0, false, false, 4, false);
    core_->SetPvDiagnostics(diag);
    LocalExpansion expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kRevisited, MateLen::MaxLen()};
    EngineOption option{};
    option.diag.debug_output = true;  // 内部診断のメッセージを検査する。
    option.diag = diag;
    FinalizationTestOutput output;
    SearchInfoReporter reporter{
        output, monitor_, tt_, expansion, option, moves_, ScoreMaker{option.score_calculation, n->GetNodeType()}};
    core_->SetReporter(&reporter);
    const auto seed = [&](auto&& self, Node& node, const PvNodePtr<const PvProofCertificateNode>& proof) -> void {
      const auto& u = proof->Update();
      tt_.StoreProtected(node, tt::SearchResult::MakeProven(u.hand, u.len, u.unused, proof->Selected()), true);
      for (const auto& edge : proof->Children()) {
        const auto scope = node.DoMoveScoped(edge.first);
        self(self, node, edge.second);
      }
    };
    bool improvement_started = false, injected = false;
    output.on_message = [&](std::string_view message) {
      if (message.find("name=advance_protection iteration=0") != std::string_view::npos) {
        AdvancePvWorkToRemaining(999990);  // 作業量の表示再構築予約へ進める。グローバルstopは立てない。
      }
      if (message.find("name=shorten iteration=0") != std::string_view::npos) {
        improvement_started = true;
      }
      if (!improvement_started || injected ||
          message.find("pv return function=ResolveMateAnd ") == std::string_view::npos) {
        return;
      }
      injected = true;
      // propagation後、TT再読前に最長応手の下流を失わせる。元の完成witnessはメモリに残る。
      tt_.Clear();
      for (const auto& edge : completed->root->Children()) {
        const auto& u = edge.second->Update();
        tt_.StoreAfter(*n, edge.first, tt::SearchResult::MakeProven(u.hand, u.len, u.unused, edge.second->Selected()));
      }
      {
        const auto scope = n->DoMoveScoped(short_edge->first);
        seed(seed, *n, short_edge->second);
      }
      for (const auto& edge : completed->root->Children()) {
        if (edge.second->Update().len <= short_edge->second->Update().len) {
          continue;
        }
        const auto scope = n->DoMoveScoped(edge.first);
        for (const ExtMove move : MovePicker(*n)) {
          const auto child_scope = n->DoMoveScoped(move.move);
          tt_.Store(*n, tt::SearchResult::MakeDisproven(n->AndHand()));
        }
      }
    };
    MovesFromRoot previous;
    PieceCount previous_unused{}, unused{};
    const auto pv = core_->ConstructPv(
        *n,
        {completed->resolution.update.len + 2,
         [&](const MovesFromRoot& candidate) {
           const bool valid = ValidatePvSuffix(*n, candidate, nullptr) && IsStrictPvTerminal(*n, candidate);
           if (valid && previous.empty()) {
             previous = candidate;
             const auto terminal_scope = RollForwardScoped(*n, Span<const Move>{&candidate[0], candidate.size()});
             previous_unused = Count(n->OrHand());
           }
           return valid;
         }},
        {&unused});
    ASSERT_TRUE(improvement_started);
    std::string read_trace;
    for (const auto& message : output.messages) {
      read_trace += message + "\n";
    }
    ASSERT_TRUE(injected) << read_trace;
    const auto failed_read_stage =
        std::find_if(output.messages.begin(), output.messages.end(), [](const auto& message) {
          return message.find("name=resolve_mate iteration=1 success=0 witness=0") != std::string::npos;
        });
    ASSERT_NE(failed_read_stage, output.messages.end()) << read_trace;
    constexpr std::string_view kMaterializations = "resolve_mate_tt_witness_materializations=";
    const auto materialization_offset = failed_read_stage->find(kMaterializations);
    ASSERT_NE(materialization_offset, std::string::npos) << read_trace;
    std::uint64_t materializations{};
    const char* first = failed_read_stage->data() + materialization_offset + kMaterializations.size();
    const auto [end, error] =
        std::from_chars(first, failed_read_stage->data() + failed_read_stage->size(), materializations);
    ASSERT_EQ(error, std::errc{});
    ASSERT_NE(end, first);
    EXPECT_GT(materializations, 0U) << read_trace;
    EXPECT_NE(failed_read_stage->find("resolve_mate_budget_exhausted=0 "), std::string::npos) << read_trace;
    EXPECT_NE(failed_read_stage->find("resolve_mate_tt_witness_budget_exhausted=0 "), std::string::npos) << read_trace;
    ASSERT_FALSE(previous.empty());
    ASSERT_TRUE(pv);
    EXPECT_TRUE(std::equal(pv->begin(), pv->end(), previous.begin(), previous.end()));
    EXPECT_GT(pv->size(), short_line.size());
    EXPECT_EQ(unused, previous_unused);
    EXPECT_TRUE(ValidatePvSuffix(*n, *pv, nullptr));
    EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
    EXPECT_EQ(n->Pos().sfen(), before_sfen);
    EXPECT_TRUE(std::equal(before_history.begin(), before_history.end(), n->MovesFromStart().begin(),
                           n->MovesFromStart().end()));
    EXPECT_FALSE(stop_.load());
    EXPECT_FALSE(core_->ShouldStop());
  }

  void RunFinalization(Interruption interruption) {
    TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Prb 1", NodeType::kOrNode};
    n.Pos().set_nodes(&nodes_);
    auto solver = std::make_unique<SearchCore>(monitor_, tt_, moves_, 0, false, false, 1, false);
    solver->PushExpansion(*n, VisitState::kFirstVisit, MateLen{15}, ExactLenTag{});
    const auto searched = solver->IterativeDeepeningSearch(*n, {});
    solver->PopExpansion();
    ASSERT_EQ(searched.Pn(), 0U);
    const auto attack_scope = n->DoMoveScoped(searched.GetProvenData().pv_move);
    const auto guide = [&](const Node& node) -> std::optional<Move> {
      const auto result = tt_.Retrieve<LookupMode::kExactLen>(node).result;
      return result.Pn() == 0 ? std::optional<Move>{result.GetProvenData().pv_move} : std::nullopt;
    };
    actual_ = ReadBoundedPvProofCertificate(*n, MateLen{15}, guide, kAlwaysTrue);
    ASSERT_TRUE(actual_);
    ASSERT_EQ(actual_->resolution.update.len, MateLen{6});
    PvRuleCompositionCoverage coverage;
    PvInterpositionVerificationStatus status;
    const auto rule = ReadComposedPvRuleProof(*n, actual_->root, kAlwaysTrue, coverage, status);
    ASSERT_TRUE(rule) << status.reason;
    ASSERT_TRUE(VerifyPvRuleProof(*n, rule, kAlwaysTrue, &status)) << status.reason;
    ASSERT_TRUE(rule->projection);
    ASSERT_LT(rule->rule_upper, actual_->resolution.update.len);
    ASSERT_TRUE(HasStrictPvRuleDisplay(*n, *rule->projection, kAlwaysTrue));
    const auto before_sfen = n.Pos().sfen();
    const auto before_history = n->MovesFromStart();
    LocalExpansion expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kRevisited, MateLen::MaxLen()};
    EngineOption option{};
    option.diag.debug_output = true;  // 内部診断のメッセージを検査する。
    FinalizationTestOutput output;
    SearchInfoReporter reporter{
        output, monitor_, tt_, expansion, option, moves_, ScoreMaker{option.score_calculation, n->GetNodeType()}};
    core_->SetReporter(&reporter);
    bool retained = false, finalization_started = false, injected_failure = false;
    std::uint64_t memory_fill = 0;
    output.on_message = [&](std::string_view message) {
      if (message.find("name=advance_protection iteration=0") != std::string_view::npos) {
        // 実際の完成H/Rを保持してから、PV作業量の最終化予約へ進める。
        ASSERT_TRUE(core_->PvTt().CertifiedRepair().RetainRule(*n, rule, kAlwaysTrue));
        ASSERT_TRUE(core_->PvTt().CertifiedRepair().FindRule(*n, actual_->resolution.update.len));
        retained = true;
        AdvancePvWorkToRemaining(999990);
        if (interruption == Interruption::kExternalStop) {
          stop_.store(true);
        }
        if (interruption == Interruption::kMemoryCap && memory_fill == 0) {
          const auto budget = PvMemoryBudget::Current();
          ASSERT_TRUE(budget);
          memory_fill = budget->Remaining();
          ASSERT_TRUE(budget->Reserve(memory_fill));
          injected_failure = true;
        }
      }
      if (message.find("pv finalization phase=begin") != std::string_view::npos) {
        finalization_started = true;
        if (interruption == Interruption::kMemoryCap) {
          const auto budget = PvMemoryBudget::Current();
          ASSERT_TRUE(budget);
          const auto additional = budget->Remaining();
          ASSERT_TRUE(budget->Reserve(additional));
          memory_fill += additional;
          EXPECT_FALSE(MakePvMemoryOwned<PvWitnessNode>(sizeof(PvWitnessNode) + 96));
        }
        if (interruption == Interruption::kReconstructWorkLimit) {
          AdvancePvWorkToRemaining(0);
          injected_failure = true;
        }
      }
    };
    MovesFromRoot previous;
    inject_actual_ = true;  // ConstructPvがsessionを初期化した直後の時計読取で元Hを注入する。
    PieceCount unused{};
    const auto pv = core_->ConstructPv(*n,
                                       {actual_->resolution.update.len + 2,
                                        [&](const MovesFromRoot& line) {
                                          const bool valid =
                                              ValidatePvSuffix(*n, line, nullptr) && IsStrictPvTerminal(*n, line);
                                          if (previous.empty()) {
                                            previous = line;
                                          }
                                          return valid;
                                        }},
                                       {&unused});
    ASSERT_TRUE(retained);
    ASSERT_TRUE(pv);
    ASSERT_EQ(previous.size(), actual_->resolution.update.len.Len());
    EXPECT_EQ(n.Pos().sfen(), before_sfen);
    EXPECT_TRUE(std::equal(before_history.begin(), before_history.end(), n->MovesFromStart().begin(),
                           n->MovesFromStart().end()));
    EXPECT_TRUE(ValidatePvSuffix(*n, *pv, nullptr));
    EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
    if (interruption == Interruption::kNone) {
      EXPECT_TRUE(finalization_started);
      EXPECT_EQ(pv->size(), rule->rule_upper.Len());
      EXPECT_EQ(unused, rule->projection->update.effective_unused);
      EXPECT_LT(pv->size(), previous.size());
      EXPECT_EQ(now_, 0U);
      EXPECT_FALSE(stop_.load());
      EXPECT_FALSE(core_->ShouldStop());
    } else {
      EXPECT_TRUE(std::equal(pv->begin(), pv->end(), previous.begin(), previous.end()));
      EXPECT_EQ(unused, actual_->resolution.update.effective_unused);
      if (interruption == Interruption::kExternalStop) {
        EXPECT_TRUE(stop_.load());
      } else if (interruption == Interruption::kMemoryCap) {
        EXPECT_GT(memory_fill, 0U);
        EXPECT_TRUE(injected_failure);
        EXPECT_TRUE(core_->pv_memory_budget_->Hit());
        core_->pv_memory_budget_->Release(memory_fill);
        EXPECT_FALSE(stop_.load());
        EXPECT_FALSE(core_->ShouldStop());
      } else {
        EXPECT_TRUE(finalization_started);
        EXPECT_TRUE(injected_failure);
        EXPECT_FALSE(stop_.load());
        EXPECT_FALSE(core_->ShouldStop());  // sessionの局所deadlineだけ復元する。
      }
    }
  }

  void RunOrdinaryWitnessFinalization(Interruption interruption, bool spare_piece = false) {
    TestNode n{spare_piece ? "8k/6+P2/8p/9/9/9/9/9/R8 b Prb 1" : "8k/6+P2/8p/9/9/9/9/9/R8 b rb 1", NodeType::kOrNode};
    n.Pos().set_nodes(&nodes_);
    auto solver = std::make_unique<SearchCore>(monitor_, tt_, moves_, 0, false, false, 1, false);
    solver->PushExpansion(*n, VisitState::kFirstVisit, MateLen{15}, ExactLenTag{});
    const auto searched = solver->IterativeDeepeningSearch(*n, {});
    solver->PopExpansion();
    ASSERT_EQ(searched.Pn(), 0U);
    const auto attack_scope = n->DoMoveScoped(searched.GetProvenData().pv_move);
    const auto before_sfen = n.Pos().sfen();
    const auto history = n->MovesFromStart();
    const MovesFromRoot before_history{history.begin(), history.end()};
    LocalExpansion expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kRevisited, MateLen::MaxLen()};
    EngineOption option{};
    option.diag.debug_output = true;  // 内部診断のメッセージを検査する。
    FinalizationTestOutput output;
    SearchInfoReporter reporter{
        output, monitor_, tt_, expansion, option, moves_, ScoreMaker{option.score_calculation, n->GetNodeType()}};
    core_->SetReporter(&reporter);
    bool reached_shorten = false, reached_reconstruct = false;
    output.on_message = [&](std::string_view message) {
      if (message.find("name=advance_protection iteration=0") != std::string_view::npos) {
        EXPECT_TRUE(core_->PvTt().CertifiedRepair().rule_proofs.empty());
        reached_shorten = true;
        AdvancePvWorkToRemaining(999990);  // 完成Rを追加せず、PV最終化予約の直前へ作業量を進める。
        if (interruption == Interruption::kExternalStop) {
          stop_.store(true);
        }
      }
      if (message.find("pv finalization phase=begin reserved=1") != std::string_view::npos) {
        reached_reconstruct = true;
        EXPECT_TRUE(core_->PvTt().CertifiedRepair().rule_proofs.empty());
        if (interruption == Interruption::kReconstructWorkLimit) {
          AdvancePvWorkToRemaining(0);
        }
      }
    };
    MovesFromRoot previous;
    PieceCount unused{};
    const auto pv = core_->ConstructPv(*n,
                                       {searched.SearchedLen() + 2,
                                        [&](const MovesFromRoot& candidate) {
                                          const bool valid = ValidatePvSuffix(*n, candidate, nullptr) &&
                                                             IsStrictPvTerminal(*n, candidate);
                                          if (valid && previous.empty()) {
                                            previous = candidate;
                                          }
                                          return valid;
                                        }},
                                       {&unused});
    ASSERT_TRUE(reached_shorten);
    ASSERT_TRUE(pv);
    ASSERT_FALSE(previous.empty());
    EXPECT_EQ(reached_reconstruct, !spare_piece && interruption != Interruption::kExternalStop);
    EXPECT_EQ(unused, static_cast<PieceCount>(spare_piece ? 1 : 0));
    EXPECT_TRUE(std::equal(pv->begin(), pv->end(), previous.begin(), previous.end()));
    EXPECT_TRUE(ValidatePvSuffix(*n, *pv, nullptr));
    EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
    EXPECT_EQ(n.Pos().sfen(), before_sfen);
    EXPECT_TRUE(std::equal(before_history.begin(), before_history.end(), n->MovesFromStart().begin(),
                           n->MovesFromStart().end()));
    EXPECT_EQ(monitor_.StopReason() != 0, interruption == Interruption::kExternalStop);
    EXPECT_EQ(stop_.load(), interruption == Interruption::kExternalStop);
  }

  void CheckRejectedLogicalCapacity(unsigned kind) {
    const bool and_root = kind == 0 || kind == 1 || kind == 4;
    TestNode n{and_root ? "8k/9/6NG1/9/9/9/9/9/9 b Rrb 1" : "8k/9/6NG1/9/9/9/9/9/7R1 b R 1", NodeType::kOrNode};
    n.Pos().set_nodes(&nodes_);
    if (and_root) {
      const Move attack = USI::to_move(n.Pos(), "R*1i");
      ASSERT_NE(attack, MOVE_NONE);
      n->DoMove(attack);
      ASSERT_TRUE(n.Pos().in_check());
      ASSERT_GT(MovePicker{*n}.size(), 0U);
    }
    const std::uint64_t minimum = and_root ? 1 + 2ULL * MovePicker{*n}.size() : 2;
    const auto capacity = kind == 0 || kind == 4 ? 2ULL : kind == 3 ? 2ULL : minimum - 1;
    const auto before_sfen = n.Pos().sfen();
    const auto before_path = n->GetPathKey();
    const auto before_history = n->MovesFromStart();
    const auto before_nodes = nodes_.load();
    PvWorkBudget::Scope work{monitor_.NodeCount()};
    if (kind == 3) {
      work.Settings().Default(PvLimit::kProofNodes, 1);  // 共有reader枠でさらにclampされる場合。
    }
    unsigned calls = 0;
    CertifiedRepairProbeContext request;
    request.max_len = MateLen{1};
    request.hash_mb = 16;
    request.node_limit = 1000000;
    request.unseeded_node_limit = 1000000;
    request.certificate_node_limit = capacity;
    const auto probe = core_->certified_.ProbeCertifiedRepair(*n, request, [&] {
      ++calls;
      return kind != 4;
    });
    EXPECT_TRUE(probe.context_restored);
    EXPECT_FALSE(probe.certificate);
    EXPECT_FALSE(probe.rule_certificate);
    EXPECT_FALSE(probe.table);  // 不可能なHのために私有TTを確保・探索しない。
    EXPECT_GT(probe.result.Pn(), 0U);
    EXPECT_GT(probe.result.Dn(), 0U);
    EXPECT_EQ(probe.search_nodes, 0U);
    EXPECT_EQ(probe.certificate_reads, 0U);
    EXPECT_EQ(nodes_.load(), before_nodes);
    if (kind == 4) {
      EXPECT_EQ(calls, 1U);
      EXPECT_EQ(std::string{probe.search_reason}, "stage_budget");
      EXPECT_FALSE(probe.stops.Has(PvStopReason::kCertificateLogical));
    } else {
      EXPECT_EQ(std::string{probe.certificate_capacity_reason}, "logical_minimum");
      EXPECT_EQ(probe.certificate_failed_logical_nodes, minimum);
      EXPECT_TRUE(probe.stops.Has(PvStopReason::kCertificateLogical));
    }
    EXPECT_EQ(n.Pos().sfen(), before_sfen);
    EXPECT_EQ(n->GetPathKey(), before_path);
    EXPECT_TRUE(std::equal(before_history.begin(), before_history.end(), n->MovesFromStart().begin(),
                           n->MovesFromStart().end()));
    EXPECT_FALSE(PvMemoryBudget::LimitHit());
    EXPECT_FALSE(stop_.load());
    EXPECT_EQ(monitor_.StopReason(), 0U);
  }

  void CheckMinimalActualCapacity(bool terminal) {
    TestNode n{"8k/9/6NG1/9/9/9/9/9/7R1 b R 1", NodeType::kOrNode};
    n.Pos().set_nodes(&nodes_);
    const auto line = core_->ConstructPv(*n, {MateLen{1}});
    ASSERT_TRUE(line);
    ASSERT_EQ(line->size(), 1U);
    ASSERT_TRUE(ValidatePvSuffix(*n, *line, nullptr));
    ASSERT_TRUE(IsStrictPvTerminal(*n, *line));
    if (terminal) {
      n->DoMove((*line)[0]);
      ASSERT_TRUE(n.Pos().is_mated());
      ASSERT_EQ(MovePicker{*n}.size(), 0U);
    }
    const auto before_sfen = n.Pos().sfen();
    const auto before_path = n->GetPathKey();
    PvWorkBudget::Scope work{monitor_.NodeCount()};
    CertifiedRepairProbeContext request;
    request.max_len = terminal ? MateLen::Zero() : MateLen{1};
    request.hash_mb = 16;
    request.node_limit = 1000000;
    request.unseeded_node_limit = 1000000;
    request.certificate_node_limit = terminal ? 1 : 2;
    request.guide_table = &tt_;
    request.guide_actual_cap = MateLen{3};
    request.forced_root_move = terminal ? std::nullopt : std::optional{(*line)[0]};
    const auto probe = core_->certified_.ProbeCertifiedRepair(*n, request, kAlwaysTrue);
    ASSERT_TRUE(probe.certificate) << probe.certificate_reason;
    EXPECT_EQ(probe.certificate->root->NodeCount(), terminal ? 1U : 2U);
    EXPECT_EQ(probe.certificate->resolution.update.len, terminal ? MateLen::Zero() : MateLen{1});
    EXPECT_TRUE(probe.context_restored);
    EXPECT_EQ(n.Pos().sfen(), before_sfen);
    EXPECT_EQ(n->GetPathKey(), before_path);
    EXPECT_FALSE(stop_.load());
  }

  void CheckDeferredFrontierRequiresValidatedOwner(bool owner_validated,
                                                   bool post_adoption_extra_shorten_stop = false) {
    TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b rb 1", NodeType::kOrNode};
    n.Pos().set_nodes(&nodes_);
    auto solver = std::make_unique<SearchCore>(monitor_, tt_, moves_, 0, false, false, 1, false);
    solver->PushExpansion(*n, VisitState::kFirstVisit, MateLen{31}, ExactLenTag{});
    const auto searched = solver->IterativeDeepeningSearch(*n, {});
    solver->PopExpansion();
    ASSERT_EQ(searched.Pn(), 0U);
    const auto attack_scope = n->DoMoveScoped(searched.GetProvenData().pv_move);
    const auto guide = [&](const Node& node) -> std::optional<Move> {
      const auto found = tt_.Retrieve<LookupMode::kExactLen>(node).result;
      return found.Pn() == 0 ? std::optional<Move>{found.GetProvenData().pv_move} : std::nullopt;
    };
    const auto completed = ReadBoundedPvProofCertificate(*n, MateLen{31}, guide, kAlwaysTrue);
    ASSERT_TRUE(completed);
    ASSERT_GT(completed->resolution.update.len, MateLen{2});
    const auto seed = [&](auto&& self, Node& node, const PvNodePtr<const PvProofCertificateNode>& proof) -> void {
      const auto& u = proof->Update();
      tt_.StoreProtected(node, tt::SearchResult::MakeProven(u.hand, u.len, u.unused, proof->Selected()), true);
      for (const auto& edge : proof->Children()) {
        const auto scope = node.DoMoveScoped(edge.first);
        self(self, node, edge.second);
      }
    };
    tt_.Clear();
    seed(seed, *n, completed->root);
    const auto before_sfen = n.Pos().sfen();
    const auto before_path = n->GetPathKey();
    const auto history = n->MovesFromStart();
    const MovesFromRoot before_history{history.begin(), history.end()};
    LocalExpansion expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kRevisited, MateLen::MaxLen()};
    EngineOption option{};
    option.diag.debug_output = true;  // 内部診断のメッセージを検査する。
    FinalizationTestOutput output;
    SearchInfoReporter reporter{
        output, monitor_, tt_, expansion, option, moves_, ScoreMaker{option.score_calculation, n->GetNodeType()}};
    core_ = std::make_unique<SearchCore>(monitor_, tt_, moves_, 0, true, false, 4, false);
    core_->SetReporter(&reporter);
    bool deferred = false, yielded = false, reached_next_stage = false;
    unsigned validations = 0;
    PvWorkBudget::ExtraShorten post_adoption_extra_shorten;
    std::unique_ptr<PvWorkBudget::ExtraShorten::Phase> post_adoption_extra_shorten_phase;
    bool reconstruct_started = false;
    output.on_message = [&](std::string_view message) {
      if (message.find("pv repair frontier deferred ") != std::string_view::npos && !deferred) {
        deferred = true;
        // 実際の延期通知から予約1M nodesのyield窓内へ進める。
        AdvancePvWorkToRemaining(1750000);
        if (post_adoption_extra_shorten_stop) {
          ASSERT_TRUE(post_adoption_extra_shorten.Arm(0));
          post_adoption_extra_shorten_phase =
              std::make_unique<PvWorkBudget::ExtraShorten::Phase>(post_adoption_extra_shorten, monitor_.NodeCount());
        }
      }
      if (post_adoption_extra_shorten_phase && message.find("name=shorten iteration=0") != std::string_view::npos) {
        EXPECT_TRUE(post_adoption_extra_shorten_phase->Finish(monitor_.NodeCount()));
        post_adoption_extra_shorten_phase.reset();
      }
      if (message.find("name=resolve_mate iteration=1") != std::string_view::npos) {
        reconstruct_started = true;
      }
      if (message.find("pv deferred frontier yield iteration=0") != std::string_view::npos) {
        yielded = true;
      }
      if (message.find("name=advance_protection iteration=1") != std::string_view::npos) {
        reached_next_stage = true;
      }
    };
    const auto pv = core_->ConstructPv(*n, {completed->resolution.update.len + 2, [&](const MovesFromRoot& line) {
                                              ++validations;
                                              EXPECT_TRUE(ValidatePvSuffix(*n, line, nullptr));
                                              return owner_validated;
                                            }});
    std::string trace;
    for (const auto& message : output.messages) {
      trace += message + "\n";
    }
    ASSERT_GT(validations, 0U) << trace;
    ASSERT_TRUE(deferred) << trace;
    EXPECT_EQ(yielded, owner_validated && !post_adoption_extra_shorten_stop) << trace;
    if (post_adoption_extra_shorten_stop) {
      EXPECT_TRUE(reconstruct_started) << trace;
      EXPECT_FALSE(post_adoption_extra_shorten_phase) << trace;
      EXPECT_FALSE(PvWorkBudget::ExtraShorten::Active());
    } else if (owner_validated) {
      EXPECT_TRUE(reached_next_stage) << trace;
    }
    ASSERT_TRUE(pv) << trace;
    EXPECT_TRUE(ValidatePvSuffix(*n, *pv, nullptr));
    EXPECT_EQ(n.Pos().sfen(), before_sfen);
    EXPECT_EQ(n->GetPathKey(), before_path);
    EXPECT_TRUE(std::equal(before_history.begin(), before_history.end(), n->MovesFromStart().begin(),
                           n->MovesFromStart().end()));
    EXPECT_FALSE(stop_.load());
    EXPECT_EQ(monitor_.StopReason(), 0U);
  }

  void CheckRetainedTwelveContext() {
    // 実fixtureから抽出したORガイド。readerが全合法AND応手を生成してHを完成させる。
    Position position;
    StateInfo state;
    position.set("p3l3+P/1s1l2p2/5+P3/gp3NPpp/+R1S2+bLg1/1+pkN3G1/3p1P3/2N1S2R1/N4+p2B b S3Pgl3p 1", &state, nullptr);
    position.set_nodes(&nodes_);
    Node n{position, NodeType::kOrNode};
    std::istringstream prefix{
        "P*7g 8f7g S*6e 7f6e 7e7d 6e5f 9e4e 5f4e B*1h 4e5e 2h2g 5e4e 2g3g 4e5e 3g3f 5e4e 3f4f 4e5e 4f4e "
        "5e5f 7d6e 6b6e 4e4f 5f5e 4f3f 5e4e 3f3g 4e5e 3g2g 5e4e 2g2h 4e5e 2h4h 5e5f 1h4e 5f4e 4g4f 4e5e "
        "4f4e 5e5f 4h4f 5f5e 4f4i 5e5f 5h4g 5f4e 2f3f 2e3f 4g3f 4e3f 4i4f 3f3e G*2f 3e3d 4f3f L*3e 3f3e "
        "3d4c 3e3b+ 4c4d 2f3e 4d5c P*5d 5c6c P*6d 6c7c P*7d 7c8c 3b8b 8c8b 6d6c+ 8b9b 1i8b+"};
    std::string token;
    while (prefix >> token) {
      const Move move = USI::to_move(n.Pos(), token);
      ASSERT_NE(move, MOVE_NONE);
      if (n.GetDepth() == 0) {
        n.DoMove<kSkipRepetitionJudge>(move);  // fixture再生と同じ初手の履歴初期化。
      } else {
        n.DoMove(move);
      }
    }
    ASSERT_EQ(n.GetDepth(), 73);
    EXPECT_EQ(n.BoardKey(), 9609042128115689773ULL);
    EXPECT_EQ(n.GetPathKey(), 16470694215953946428ULL);
    const auto context = [](const Node& node) {
      return PvWitnessContext{node.BoardKey(), node.GetPathKey(), node.OrHand(),
                              node.AndHand(),  node.GetDepth(),   node.GetNodeType()};
    };
    const auto before = context(n);
    const auto before_sfen = n.Pos().sfen();
    const auto legal = MoveList<LEGAL_ALL>{n.Pos()};
    ASSERT_EQ(legal.size(), 1U);
    EXPECT_EQ(USI::move(legal.begin()->move), "9b8b");
    std::map<PvWitnessContext, Move> moves;
    for (const char* line :
         {"9b8b 7d7c+", "9b8b 7d7c+ 8b7a 6c7b", "9b8b 7d7c+ 8b8a S*7b", "9b8b 7d7c+ 8b8a S*7b 8a9b 7c8c",
          "9b8b 7d7c+ 8b9b S*8c", "9b8b 7d7c+ 8b9b S*8c 9b8a 6c7b", "9b8b 7d7c+ 8b9b S*8c 9b9c 8c9d+",
          "9b8b 7d7c+ 8b9b S*8c 9b9c 8c9d+ 9c9b G*8b", "9b8b 7d7c+ 8b9b S*8c 9b9c 8c9d+ 9c9d P*9e",
          "9b8b 7d7c+ 8b9b S*8c 9b9c 8c9d+ 9c9d P*9e 9d8e G*8f", "9b8b 7d7c+ 8b9b S*8c 9b9c 8c9d+ 9c9d P*9e 9d9c L*9d",
          "9b8b 7d7c+ 8b9b S*8c 9b9c 8c9d+ 9c9d P*9e 9d9e G*8f",
          "9b8b 7d7c+ 8b9b S*8c 9b9c 8c9d+ 9c9d P*9e 9d9e G*8f 9e9d L*9e", "9b8b 7d7c+ 8b9c S*8b",
          "9b8b 7d7c+ 8b9c S*8b 9c9b L*9c", "9b8b 7d7c+ 8b9c S*8b 9c9b L*9c 9d9c 8b8a",
          "9b8b 7d7c+ 8b9c S*8b 9c9b L*9c 9d9c 8b8a 9b8a 6c7b",
          "9b8b 7d7c+ 8b9c S*8b 9c9b L*9c 9d9c 8b8a 9b8a 6c7b 8a9b 7b8b"}) {
      std::istringstream input{line};
      std::vector<std::string> tokens;
      while (input >> token) {
        tokens.push_back(token);
      }
      for (std::size_t i = 0; i < tokens.size(); ++i) {
        const Move move = USI::to_move(n.Pos(), tokens[i]);
        ASSERT_NE(move, MOVE_NONE);
        if (i + 1 == tokens.size()) {
          moves.emplace(context(n), move);
        } else {
          n.DoMove(move);
        }
      }
      for (std::size_t i = 1; i < tokens.size(); ++i) {
        n.UndoMove();
      }
    }
    const auto guide = [&](const Node& node) -> std::optional<Move> {
      const auto it = moves.find(context(node));
      return it == moves.end() ? std::nullopt : std::optional<Move>{it->second};
    };
    const auto completed = ReadBoundedPvProofCertificate(n, MateLen{14}, guide, kAlwaysTrue);
    ASSERT_TRUE(completed);
    EXPECT_EQ(completed->root->NodeCount(), 37U);
    EXPECT_EQ(completed->resolution.update.len, MateLen{12});  // 数値上界だけではない完成H。
    PvRuleCompositionCoverage coverage;
    PvInterpositionVerificationStatus status;
    const auto rule = ReadComposedPvRuleProof(n, completed->root, kAlwaysTrue, coverage, status);
    ASSERT_TRUE(rule) << status.reason;
    ASSERT_TRUE(VerifyPvRuleProof(n, rule, kAlwaysTrue, &status)) << status.reason;
    ASSERT_TRUE(core_->PvTt().CertifiedRepair().RetainRule(n, rule, kAlwaysTrue));
    const auto owned = core_->PvTt().CertifiedRepair().FindRule(n, MateLen{14});
    ASSERT_NE(owned, nullptr);
    EXPECT_EQ(rule->rule_upper, MateLen{12});
    EXPECT_EQ(owned->display_len, 12U);
    EXPECT_TRUE(owned->strict);
    EXPECT_EQ(owned->actual_unused, 0U);
    // 同じ履歴なら、旧14手の入口より先に12手表示証拠を読む。
    const auto read = core_->PvTt().LookupCertifiedRepairSeed(n, MateLen{14});
    ASSERT_TRUE(read);
    EXPECT_EQ(read->update.len, MateLen{12});
    EXPECT_TRUE(HasStrictPvRuleDisplay(n, *read, kAlwaysTrue));
    // 同盤面・同持駒でも履歴のない根へは移せない。祖先のOR手選択が異なる場合も同じ境界。
    TestNode rebased{before_sfen, NodeType::kAndNode};
    EXPECT_EQ(rebased->BoardKey(), n.BoardKey());
    EXPECT_EQ(rebased->OrHand(), n.OrHand());
    EXPECT_EQ(rebased->AndHand(), n.AndHand());
    EXPECT_EQ(core_->PvTt().CertifiedRepair().FindRule(*rebased, MateLen{14}), nullptr);
    EXPECT_FALSE(core_->PvTt().LookupCertifiedRepairSeed(*rebased, MateLen{14}));
    EXPECT_EQ(context(n), before);
    EXPECT_EQ(n.Pos().sfen(), before_sfen);
  }

  void CheckContinuationKeepsCompletedFallback(std::uint64_t prior_search_ms) {
    TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
    n.Pos().set_nodes(&nodes_);
    auto solver = std::make_unique<SearchCore>(monitor_, tt_, moves_, 0, false, false, 1, false);
    solver->PushExpansion(*n, VisitState::kFirstVisit, MateLen{15}, ExactLenTag{});
    const auto searched = solver->IterativeDeepeningSearch(*n, {});
    solver->PopExpansion();
    ASSERT_EQ(searched.Pn(), 0U);
    tt_.Store(*n, searched);
    const auto before = n.Pos().sfen();
    LocalExpansion expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kRevisited, MateLen::MaxLen()};
    EngineOption option{};
    option.diag.debug_output = true;  // 内部診断のメッセージを検査する。
    FinalizationTestOutput output;
    SearchInfoReporter reporter{
        output, monitor_, tt_, expansion, option, moves_, ScoreMaker{option.score_calculation, n->GetNodeType()}};
    core_->SetReporter(&reporter);
    now_ = prior_search_ms;
    monitor_.ExtendTimeLimit(70000);
    MovesFromRoot completed;
    bool deadline_reached = false;
    output.on_message = [&](std::string_view message) {
      if (message.find("pv continuation budget ") == 0) {
        // PVの局所作業量上限へ進め、完成PVと共有stopの独立性を検証する。
        AdvancePvWorkToRemaining(0);
        deadline_reached = true;
      }
    };
    PieceCount unused{};
    const auto pv = core_->ConstructPv(*n,
                                       {searched.SearchedLen(),
                                        [&](const MovesFromRoot& line) {
                                          const bool valid = ValidatePvSuffix(*n, line, nullptr);
                                          if (valid && completed.empty()) {
                                            completed = line;
                                          }
                                          return valid;
                                        }},
                                       {&unused});
    ASSERT_TRUE(deadline_reached);
    ASSERT_TRUE(pv);
    ASSERT_FALSE(completed.empty());
    EXPECT_EQ(now_, prior_search_ms);
    EXPECT_TRUE(std::equal(pv->begin(), pv->end(), completed.begin(), completed.end()));
    EXPECT_TRUE(ValidatePvSuffix(*n, *pv, nullptr));
    EXPECT_EQ(n.Pos().sfen(), before);
    EXPECT_EQ(monitor_.StopReason(), 0U);
    EXPECT_FALSE(core_->ShouldStop());  // ConstructPvを出れば局所期限を復元する。
  }

  void CheckRefinementGoalKeepsTimeForTheActualReader(bool reject) {
    // 合法応手が複数ある小さい全AND例。根探索や問題名・参照手順は使わない。
    TestNode n{"7kp/8p/9/4N1P2/6R2/9/9/9/K8 b G 1", NodeType::kOrNode};
    n->DoMove(USI::to_move(n->Pos(), "3e2e"));
    const auto before = n->Pos().sfen();
    const auto path = n->GetPathKey();
    const auto history = n->MovesFromStart();
    const auto repetitions = n->RepetitionSnapshot();
    LocalExpansion expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kFirstVisit, MateLen::MaxLen()};
    EngineOption option;
    option.diag.debug_output = true;  // 内部診断のメッセージを検査する。
    FinalizationTestOutput output;
    SearchInfoReporter reporter{
        output, monitor_, tt_, expansion, option, moves_, ScoreMaker{option.score_calculation, n->GetNodeType()}};
    core_->SetReporter(&reporter);
    core_->optional_pv_refinement_max_len_ = MateLen{2};
    const auto pv =
        core_->ConstructPv(*n, {MateLen{8}, [&](const auto& line) {
                                  return !reject && ValidatePvSuffix(*n, line, nullptr) && IsStrictPvTerminal(*n, line);
                                }});
    ASSERT_TRUE(pv);
    EXPECT_EQ(pv->size(), 2U);
    EXPECT_TRUE(ValidatePvSuffix(*n, *pv, nullptr));
    EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
    const bool refined = std::any_of(output.messages.begin(), output.messages.end(), [](const auto& message) {
      return message.find("pv construction stage: name=shorten") != std::string::npos;
    });
    EXPECT_EQ(refined, reject);  // validator拒否を目標達成に変えない。
    const auto guide = [&](const Node& node) -> std::optional<Move> {
      const auto result = tt_.Retrieve<LookupMode::kExactLen>(node).result;
      return result.Pn() == 0 ? std::optional{result.GetProvenData().pv_move} : std::nullopt;
    };
    const auto proof = ReadBoundedPvProofCertificate(*n, MateLen{8}, guide, kAlwaysTrue);
    ASSERT_TRUE(proof);
    EXPECT_EQ(proof->resolution.update.len, MateLen{2});
    EXPECT_EQ(proof->resolution.update.effective_unused, 0U);
    EXPECT_EQ(proof->root->Children().size(), MoveList<LEGAL_ALL>{n->Pos()}.size());
    EXPECT_GT(proof->root->Children().size(), 1U);
    EXPECT_EQ(n->Pos().sfen(), before);
    EXPECT_EQ(n->GetPathKey(), path);
    EXPECT_TRUE(std::equal(n->MovesFromStart().begin(), n->MovesFromStart().end(), history.begin(), history.end()));
    EXPECT_EQ(n->RepetitionSnapshot(), repetitions);
    EXPECT_FALSE(stop_.load());
  }

  void CheckNativeOrdinaryRuleWithoutHCapacity(bool external_stop, bool native_dependency = true) {
    // 問題固有の手順ではなく、合駒を実捕獲した通常履歴の小さい2手詰。
    TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
    n.Pos().set_nodes(&nodes_);
    for (const auto* token : {"9i9a+", "R*4a", "9a4a"}) {
      const auto move = USI::to_move(n.Pos(), token);
      ASSERT_NE(move, MOVE_NONE);
      ASSERT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(move));
      n->DoMove(move);
    }
    const auto before_sfen = n.Pos().sfen();
    const auto before_history = n->MovesFromStart();
    const auto before_modes = n->RepetitionModesFromStart();
    const auto before_repetitions = n->RepetitionSnapshot();
    const auto before_path = n->GetPathKey();
    LocalExpansion expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kFirstVisit, MateLen::MaxLen()};
    EngineOption option{};
    option.diag.debug_output = true;  // 内部診断のメッセージを検査する。
    FinalizationTestOutput output;
    SearchInfoReporter reporter{
        output, monitor_, tt_, expansion, option, moves_, ScoreMaker{option.score_calculation, n->GetNodeType()}};
    core_->SetReporter(&reporter);
    const auto restore = Defer([&] { core_->SetReporter(nullptr); });
    if (external_stop) {
      stop_.store(true);
      ASSERT_TRUE(monitor_.ShouldStop(0, true));
    }
    CertifiedRepairProbeContext request;
    request.max_len = MateLen{2};
    request.hash_mb = 16;
    request.node_limit = 250000;
    request.unseeded_node_limit = 250000;
    request.certificate_node_limit = 0;
    request.guide_actual_cap = MateLen{8};
    request.comparison_child_dependency = true;
    request.refinement_max_len = MateLen{2};
    request.native_capture_dependency = native_dependency;
    const auto probe = core_->certified_.ProbeCertifiedRepair(*n, request, [&] { return !core_->ShouldStop(); });
    EXPECT_TRUE(probe.context_restored);
    EXPECT_FALSE(probe.certificate);
    EXPECT_FALSE(probe.rule_certificate);
    EXPECT_FALSE(probe.completed_owner);
    EXPECT_EQ(probe.certificate_fresh_nodes, 0U);
    EXPECT_EQ(probe.certificate_reads, 0U);
    ExpectNoCertifiedOwners();
    const bool transferred = std::any_of(output.messages.begin(), output.messages.end(), [](const auto& message) {
      return message.find("pv ordinary rule transfer R=2 store_calls=2 complete=1 restored=1") == 0;
    });
    const bool expected_transfer = native_dependency && !external_stop;
    EXPECT_EQ(transferred, expected_transfer);
    EXPECT_EQ(probe.native_capture_tt_store_attempted, expected_transfer);
    const auto lookup = tt_.Retrieve<LookupMode::kExactLen>(*n).result;
    if (!expected_transfer) {
      EXPECT_NE(lookup.Pn(), 0U);
      EXPECT_EQ(probe.search_nodes, 0U);
    } else {
      EXPECT_EQ(lookup.Pn(), 0U);
      EXPECT_EQ(lookup.SearchedLen(), MateLen{2});
      EXPECT_GT(probe.search_nodes, 0U);
      tt_.ForEachEntry(*n, [](const tt::Context&, const tt::EntrySnapshot& entry, std::size_t) {
        EXPECT_FALSE(entry.IsPvChainComplete());
        return true;
      });
    }
    EXPECT_EQ(n.Pos().sfen(), before_sfen);
    EXPECT_EQ(n->GetPathKey(), before_path);
    EXPECT_TRUE(std::equal(before_history.begin(), before_history.end(), n->MovesFromStart().begin(),
                           n->MovesFromStart().end()));
    EXPECT_EQ(n->RepetitionModesFromStart(), before_modes);
    EXPECT_TRUE(n->HasRepetitionSnapshot(before_repetitions));
    EXPECT_EQ(stop_.load(), external_stop);
  }

  void CheckRuleRejectsSamePathDifferentRepetitionHistory() {
    constexpr auto sfen = "9/R7k/6GB1/9/9/9/9/9/4K4 w G 1";
    TestNode original{sfen, NodeType::kAndNode};
    original.Pos().set_nodes(&nodes_);
    const auto defense = USI::to_move(original.Pos(), "1b1a");
    ASSERT_TRUE(original.Pos().legal(defense));
    original->DoMove(defense);
    TestNode skipped{sfen, NodeType::kAndNode};
    skipped.Pos().set_nodes(&nodes_);
    skipped->DoMove<kSkipRepetitionJudge>(defense);
    const auto skip_salt = skipped->GetPathKey() - original->GetPathKey();
    const auto initial_path = PathKeyBefore(original->GetPathKey() - skip_salt, defense, 4);
    Position alternate_position;
    StateInfo alternate_state;
    alternate_position.set(sfen, &alternate_state, nullptr);
    alternate_position.set_nodes(&nodes_);
    Node alternate{alternate_position, NodeType::kAndNode, initial_path, 4};
    alternate.DoMove<kSkipRepetitionJudge>(defense);
    ASSERT_EQ(alternate.Pos().sfen(), original.Pos().sfen());
    ASSERT_EQ(alternate.GetPathKey(), original->GetPathKey());
    ASSERT_EQ(alternate.MovesFromStart().size(), original->MovesFromStart().size());
    ASSERT_TRUE(std::equal(alternate.MovesFromStart().begin(), alternate.MovesFromStart().end(),
                           original->MovesFromStart().begin()));
    ASSERT_NE(alternate.RepetitionModesFromStart(), original->RepetitionModesFromStart());
    ASSERT_FALSE(alternate.HasRepetitionSnapshot(original->RepetitionSnapshot()));
    const auto attack = USI::to_move(original.Pos(), "9b1b");
    CertifiedRepairProbeContext request;
    request.max_len = MateLen{3};
    request.hash_mb = 16;
    request.node_limit = 1000;
    request.unseeded_node_limit = 1000;
    request.certificate_node_limit = 128;
    request.forced_root_move = attack;
    const auto probe = core_->certified_.ProbeCertifiedRepair(*original, request, kAlwaysTrue);
    ASSERT_TRUE(probe.certificate);
    ASSERT_EQ(original->GetDepth(), 5);
    PvRuleCompositionCoverage coverage;
    PvInterpositionVerificationStatus status;
    const auto rule = ReadComposedPvRuleProof(*original, probe.certificate->root, kAlwaysTrue, coverage, status, 128);
    ASSERT_TRUE(rule) << status.reason;
    ASSERT_EQ(original->GetDepth(), 5);
    CertifiedRepairState state;
    ASSERT_TRUE(state.Retain(*probe.certificate));
    bool index_stopped = false;
    EXPECT_EQ(state.FindIndexedProofForHistory(*original, kAlwaysTrue, index_stopped), nullptr);
    EXPECT_FALSE(index_stopped);
    ASSERT_TRUE(state.RetainRule(*original, rule, kAlwaysTrue));
    ASSERT_EQ(original->GetDepth(), 5);
    const auto held = state.FindRule(*original, MateLen{3});
    ASSERT_TRUE(held);
    ASSERT_EQ(detail::InterpositionProofContext(alternate), detail::InterpositionProofContext(*original));
    ASSERT_EQ(held->root->actual_root->Context(), detail::InterpositionProofContext(alternate));
    ASSERT_EQ(held->sfen, alternate.Pos().sfen());
    ASSERT_TRUE(state.FindRule(*original, MateLen{3}));
    EXPECT_NE(state.FindIndexedProofForHistory(*original, kAlwaysTrue, index_stopped), nullptr);
    EXPECT_EQ(state.FindIndexedProofForHistory(alternate, kAlwaysTrue, index_stopped), nullptr);
    EXPECT_FALSE(index_stopped);
    EXPECT_EQ(state.FindRule(alternate, MateLen{3}), nullptr);
    EXPECT_FALSE(SelectPvRuleRecomparison(alternate, *held, std::nullopt, kAlwaysTrue));
    ASSERT_TRUE(held->exact_history);
    auto wrong_modes = std::make_shared<PvRestoringLoopHistory>(*held->exact_history);
    ASSERT_FALSE(wrong_modes->modes.empty());
    wrong_modes->modes[0] ^= 1;
    auto mismatched = *held;
    mismatched.exact_history = wrong_modes;
    EXPECT_FALSE(SelectPvRuleRecomparison(*original, mismatched, std::nullopt, kAlwaysTrue));
    auto capture = mismatched;
    capture.strict = false;
    capture.capture_terminal = true;
    const auto previous = *held->root->projection;
    ASSERT_TRUE(CanAdoptOwnedPvRuleProof(capture, previous.update.len));
    EXPECT_FALSE(SelectPvCaptureRuleDisplay(*original, capture, previous, kAlwaysTrue));
    state.rule_proofs.front().exact_history = wrong_modes;
    EXPECT_EQ(state.FindRule(*original, MateLen{3}), nullptr);
    EXPECT_EQ(state.FindIndexedProofForHistory(*original, kAlwaysTrue, index_stopped), nullptr);
    EXPECT_FALSE(index_stopped);
    auto wrong_repetitions = std::make_shared<PvRestoringLoopHistory>(*held->exact_history);
    ASSERT_FALSE(wrong_repetitions->repetitions.empty());
    wrong_repetitions->repetitions[0][1] ^= 1;
    mismatched.exact_history = wrong_repetitions;
    EXPECT_FALSE(SelectPvRuleRecomparison(*original, mismatched, std::nullopt, kAlwaysTrue));
    state.rule_proofs.front().exact_history = wrong_repetitions;
    EXPECT_EQ(state.FindRule(*original, MateLen{3}), nullptr);
  }

  void CheckRuleRecomparisonFallback() {
    TestNode n{"8k/R8/6GB1/9/9/9/9/9/4K4 b G 1", NodeType::kOrNode};
    n.Pos().set_nodes(&nodes_);
    const auto move = USI::to_move(n.Pos(), "9b1b");
    CertifiedRepairProbeContext request;
    request.max_len = MateLen{3};
    request.hash_mb = 16;
    request.node_limit = 1000;
    request.unseeded_node_limit = 1000;
    request.certificate_node_limit = 128;
    request.forced_root_move = move;
    const auto probe = core_->certified_.ProbeCertifiedRepair(*n, request, kAlwaysTrue);
    ASSERT_TRUE(probe.certificate);
    PvRuleCompositionCoverage coverage;
    PvInterpositionVerificationStatus status;
    const auto rule = ReadComposedPvRuleProof(*n, probe.certificate->root, kAlwaysTrue, coverage, status, 128);
    ASSERT_TRUE(rule) << status.reason;
    ASSERT_EQ(rule->rule_upper, MateLen{3});
    CertifiedRepairState state;
    ASSERT_TRUE(state.RetainRule(*n, rule, kAlwaysTrue));
    const auto held = state.FindRule(*n, MateLen{3});
    ASSERT_TRUE(held);
    ASSERT_TRUE(held->strict);
    const auto previous = *held->root->projection;
    const auto before = n.Pos().sfen();
    const auto path = n->GetPathKey();
    const auto choose = [&](std::optional<MateResolution> candidate) {
      return SelectPvRuleRecomparison(*n, *held, std::move(candidate), kAlwaysTrue);
    };
    // hintの再読が未完でも、検証済みの同履歴Rを失わない。
    ASSERT_TRUE(choose(std::nullopt));
    EXPECT_EQ(choose(std::nullopt)->witness, previous.witness);
    auto missing = previous;
    missing.has_witness = false;
    missing.witness.reset();
    EXPECT_EQ(choose(missing)->witness, previous.witness);
    auto spare = previous;
    ++spare.update.effective_unused;
    EXPECT_EQ(choose(spare)->witness, previous.witness);
    auto invalid = previous;
    invalid.witness = std::make_shared<PvWitnessNode>();
    invalid.update.len = MateLen::Zero();
    EXPECT_EQ(choose(invalid)->witness, previous.witness);
    // 同長・同余のcopyはstrictなだけで監査印を昇格させない。
    auto equal = previous;
    equal.witness = std::make_shared<PvWitnessNode>(*previous.witness);
    EXPECT_EQ(choose(equal)->witness, previous.witness);
    CertifiedRepairProbeContext other_request;
    other_request.max_len = MateLen{1};
    other_request.hash_mb = 16;
    other_request.node_limit = 1000;
    other_request.unseeded_node_limit = 1000;
    other_request.certificate_node_limit = 128;
    other_request.forced_root_move = USI::to_move(n.Pos(), "G*1b");
    const auto other = core_->certified_.ProbeCertifiedRepair(*n, other_request, kAlwaysTrue);
    ASSERT_TRUE(other.certificate);
    const auto shorter = ReadComposedPvRuleProof(*n, other.certificate->root, kAlwaysTrue, coverage, status, 128);
    ASSERT_TRUE(shorter) << status.reason;
    ASSERT_EQ(shorter->rule_upper, MateLen{1});
    EXPECT_EQ(choose(*shorter->projection)->witness, shorter->projection->witness);
    // 正当な短縮でも消費停止後は新規採用しない。
    EXPECT_EQ(SelectPvRuleRecomparison(*n, *held, *shorter->projection, kAlwaysFalse)->witness, previous.witness);
    // 同じ盤面でもpathや実着手が違えばfallbackとしても使わない。
    Position position;
    StateInfo info;
    position.set(before, &info, Threads[0]);
    position.set_nodes(&nodes_);
    Node different{position, NodeType::kOrNode, path ^ 1, n->GetDepth()};
    EXPECT_FALSE(SelectPvRuleRecomparison(different, *held, std::nullopt, kAlwaysTrue));
    auto wrong_history = *held;
    wrong_history.history.push_back(MOVE_NONE);
    EXPECT_FALSE(SelectPvRuleRecomparison(*n, wrong_history, std::nullopt, kAlwaysTrue));
    EXPECT_EQ(n.Pos().sfen(), before);
    EXPECT_EQ(n->GetPathKey(), path);
  }

  std::uint64_t now_{0};
  bool inject_actual_{false};
  std::function<void()> on_monitor_now_;
  std::optional<PvProofCertificate> actual_;
  std::atomic_uint64_t& nodes_{ResetSearchNodes()};
  NodeCounters counters_{&nodes_};
  std::atomic_bool stop_{false};
  tt::TranspositionTable tt_;
  RootMoves moves_;
  SearchMonitor monitor_;
  std::unique_ptr<SearchCore> core_;
  enum class FinalShortenInterruption { kNone, kBefore, kAfter, kDisplay };
};

}  // namespace komori::search

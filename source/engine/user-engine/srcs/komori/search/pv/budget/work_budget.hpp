#ifndef KOMORI_SEARCH_PV_BUDGET_WORK_BUDGET_HPP_
#define KOMORI_SEARCH_PV_BUDGET_WORK_BUDGET_HPP_

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <functional>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

#include "komori/shogi/typedefs.hpp"

namespace komori::search {

/// thread ごとの入れ子の scope の連結。`install` が false の scope は最外の scope を差し替えない。
template <typename Derived>
class PvNestedScope {
 public:
  static Derived*& Current() {
    static thread_local Derived* value = nullptr;
    return value;
  }
  PvNestedScope(const PvNestedScope&) = delete;
  PvNestedScope& operator=(const PvNestedScope&) = delete;

 protected:
  explicit PvNestedScope(bool install = true) : previous_{Current()}, installed_{install} {
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdangling-pointer"
#endif
    if (installed_) {
      Current() = static_cast<Derived*>(this);
    }
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
  }
  ~PvNestedScope() { Release(); }
  void Release() {
    if (installed_) {
      Current() = previous_;
      installed_ = false;
    }
  }
  Derived* previous_;
  bool installed_;
};

/// 上限の名前。値の並びは `kPvLimitTable` と同じ。
enum class PvLimit : std::size_t {
  kPvNodes,
  kPvTotalNodes,
  kFinalizationNodes,
  kEqualDefenseNodes,
  kRepairNodes,
  kPrivateNodes,
  kDependencyNodes,
  kColdNodes,
  kGuidedNodes,
  kVirtualNodes,
  kVirtualLeafNodes,
  kVirtualTotalNodes,
  kOneLevelNodes,
  kProofNodes,
  kSeedReserveNodes,
  kRetryCandidateNodes,
  kNarrowDefenseNodes,
  kNarrowDefenseSessionNodes,
  kWideDefenseNodes,
  kWideDefenseSessionNodes,
  kUnknownProbeNodes,
  kDetourNodes,
  kDetourSessionNodes,
  kFallbackShortenNodes,
  kSeedWitnessNodes,
  kOptionalCompletedNodes,
  kRepairCalls,
  kNarrowDefenseCalls,
  kShortenCalls,
  kFinalShortenCalls,
  kInitialResolveCalls,
  kResolveCalls,
  kRecoveryResolveCalls,
  kInitialTtReads,
  kTtReads,
  kProofBytes,
  kLiveBytes,
  kCount,
};

struct PvLimitEntry {
  const char* name;
  std::uint64_t value;
  bool nodes;
};

/// PV の作業量の既定値。予算の唯一の定義で、scope 外でも同じ値を返す。
inline constexpr std::array<PvLimitEntry, static_cast<std::size_t>(PvLimit::kCount)> kPvLimitTable{{
    {"pv_nodes", 32000000, true},
    {"pv_total_nodes", 76000000, true},
    {"finalization_nodes", 1000000, true},
    {"equal_defense_nodes", 6000000, true},
    {"repair_nodes", 12000000, true},
    {"private_nodes", 1500000, true},
    {"dependency_nodes", 3000000, true},
    {"cold_nodes", 1500000, true},
    {"guided_nodes", 1500000, true},
    {"virtual_nodes", 250000, true},
    {"virtual_leaf_nodes", 50000, true},
    {"virtual_total_nodes", 1500000, true},
    {"one_level_nodes", 50000, true},
    {"proof_nodes", 2097152, true},
    {"seed_reserve_nodes", 200000, true},
    {"retry_candidate_nodes", 100000, true},
    {"narrow_defense_nodes", 500000, true},
    {"narrow_defense_session_nodes", 2000000, true},
    {"wide_defense_nodes", 2000000, true},
    {"wide_defense_session_nodes", 8000000, true},
    {"unknown_probe_nodes", 2000000, true},
    {"detour_nodes", 16000000, true},
    {"detour_session_nodes", 32000000, true},
    {"fallback_shorten_nodes", 4000000, true},
    {"seed_witness_nodes", 16000000, true},
    {"optional_completed_nodes", 6000000, true},
    {"repair_calls", 32000000, false},
    {"narrow_defense_calls", 200000, false},
    {"shorten_calls", 50000000, false},
    {"final_shorten_calls", 100000, false},
    {"initial_resolve_calls", 1000000, false},
    {"resolve_calls", 2000000, false},
    {"recovery_resolve_calls", 4000000, false},
    {"initial_tt_reads", 5000000, false},
    {"tt_reads", 10000000, false},
    {"proof_bytes", 805306368, false},
    {"live_bytes", 536870912, false},
}};

/// 名前の表に載せない個別の有限探索・表容量・再試行の上限を、大きさごとにそろえた段。
inline constexpr std::uint32_t kPvSmallRetryLimit = 8;
inline constexpr std::uint32_t kPvRetryLimit = 16;
inline constexpr std::size_t kPvSmallTableCapacity = 4096;
inline constexpr std::size_t kPvTableCapacity = 65536;
inline constexpr std::uint64_t kPvSmallProbeLimit = 20000;
inline constexpr std::uint64_t kPvProbeLimit = 100000;
inline constexpr std::uint64_t kPvStageLimit = 1000000;
inline constexpr std::uint64_t kPvLargeStageLimit = 8000000;

/// 全合法readerの相対深さ制限。証明上限は局面の参照解ではなく、この到達可能範囲から導出する。
inline constexpr Depth kPvProofReadDepthLimit = 64;

inline constexpr std::uint64_t kPvProofCertificateNodeLimit = 8192;

// PVだけの有限作業量。設定は最外scopeで一度固定し、入れ子は同じcounter差分を使う。
class PvWorkBudget {
 public:
  static constexpr std::size_t kSize = kPvLimitTable.size();
  /// 同順位防御の各専有探索は300万まで。session総枠は別に消費する。
  static constexpr std::uint64_t EqualDefenseAttemptLimit(std::uint64_t total, std::uint64_t spent) {
    return std::min<std::uint64_t>(3000000, total - std::min(total, spent));
  }
  struct Config {
    std::array<PvLimitEntry, kSize> values{kPvLimitTable};
    std::array<bool, kSize> supplied{};
    bool good{true};
    std::string error;
    explicit Config(std::string_view text = {}) {
      while (!text.empty()) {
        const auto comma = text.find(',');
        const auto token = text.substr(0, comma);
        const auto equal = token.find('=');
        std::size_t index = values.size();
        const auto name = token.substr(0, equal);
        for (std::size_t i = 0; i < values.size(); ++i) {
          if (name == values[i].name) {
            index = i;
          }
        }
        std::uint64_t parsed = 0;
        const auto number = equal == std::string_view::npos ? std::string_view{} : token.substr(equal + 1);
        const auto result = number.empty() ? std::from_chars_result{nullptr, std::errc::invalid_argument}
                                           : std::from_chars(number.data(), number.data() + number.size(), parsed);
        if (index == values.size() || equal == std::string_view::npos || number.empty() || result.ec != std::errc{} ||
            result.ptr != number.data() + number.size() || supplied[index]) {
          good = false;
          error = "invalid_unknown_or_duplicate_work_limit";
          return;
        }
        values[index].value = parsed;
        supplied[index] = true;
        if (comma == std::string_view::npos) {
          break;
        }
        text.remove_prefix(comma + 1);
        if (text.empty()) {
          good = false;
          error = "empty_work_limit";
        }
      }
    }
    std::uint64_t Get(PvLimit key) const { return values[static_cast<std::size_t>(key)].value; }
    void Default(PvLimit key, std::uint64_t value) {
      const auto i = static_cast<std::size_t>(key);
      if (!supplied[i]) {
        values[i].value = value;
      }
    }
    std::string Json() const {
      std::ostringstream out;
      out << "{\"schema\":\"kh_pv_work_limits.v1\",\"valid\":" << (good ? "true" : "false") << ",\"values\":{";
      for (std::size_t i = 0; i < values.size(); ++i) {
        out << (i ? "," : "") << '"' << values[i].name << "\":" << values[i].value;
      }
      out << "},\"node_limit_names\":[";
      bool first = true;
      for (const auto& item : values) {
        if (!item.nodes) {
          continue;
        }
        out << (first ? "" : ",") << '"' << item.name << '"';
        first = false;
      }
      out << "],\"zero_or_max_are_sentinels\":true}";
      return out.str();
    }
  };
  class Scope : public PvNestedScope<Scope> {
   public:
    /// text は診断設定 `diag_pv_work_limits` の値。入れ子の構築は外側の設定を引き継ぐ。
    explicit Scope(std::uint64_t nodes, std::string_view text = {})
        : PvNestedScope{!Current()}, start_{nodes}, config_{previous_ ? std::string_view{} : text} {}
    bool Owner() const { return !previous_; }
    Config& Settings() { return Current()->config_; }

   private:
    friend class PvWorkBudget;
    std::uint64_t start_;
    Config config_;
  };
  static bool Active() { return Current() != nullptr; }
  static bool Good() { return !Active() || Current()->config_.good; }
  static constexpr std::uint64_t Default(PvLimit key) { return kPvLimitTable[static_cast<std::size_t>(key)].value; }
  static std::uint64_t Get(PvLimit key) { return Active() ? Current()->config_.Get(key) : Default(key); }
  static std::uint64_t End(std::uint64_t start, std::uint64_t count) {
    const auto maximum = std::numeric_limits<std::uint64_t>::max();
    return count > maximum - start ? maximum : start + count;
  }
  static std::uint64_t Spent(std::uint64_t nodes) {
    return Active() && nodes >= Current()->start_ ? nodes - Current()->start_ : 0;
  }
  /// 初回構築の後に pv_nodes の残りが count 未満なら、nodes の時点から count が残るよう pv_nodes を広げる。
  /// 修復か fallback の手順を初期の完成 PV として使うときだけ呼ぶ。最外 scope がないとき、
  /// および診断設定で pv_nodes を明示したときは何もしない。
  static void EnsureRemaining(std::uint64_t nodes, std::uint64_t count) {
    auto* scope = Current();
    if (!scope || nodes < scope->start_ || scope->config_.supplied[0]) {
      return;
    }
    auto& limit = scope->config_.values[0].value;
    limit = std::max(limit, End(nodes - scope->start_, count));
  }
  /// `EnsureRemaining` と同じ目的で、総 node 枠(`pv_total_nodes`)の残りが count 未満なら広げる。
  /// 総枠を診断設定で明示したときは何もしない。
  static void EnsureTotalRemaining(std::uint64_t total_nodes, std::uint64_t count) {
    auto* total = TotalScope::Current();
    const auto* scope = Current();
    if (!total || !scope || total_nodes < total->start_ || scope->config_.supplied[1]) {
      return;
    }
    total->limit_ = std::max(total->limit_, End(total_nodes - total->start_, count));
  }
  /// 最外 scope の node 数から `count` を除き、`pv_nodes` へ数えない。手順構築前の解き直しだけが使う。
  static void Exclude(std::uint64_t count) {
    if (auto* scope = Current()) {
      scope->start_ = End(scope->start_, count);
    }
  }
  static std::uint64_t Remaining(std::uint64_t nodes) {
    const auto* scope = Current();
    if (!scope) {
      return std::numeric_limits<std::uint64_t>::max();
    }
    if (nodes < scope->start_) {
      return 0;
    }
    // 先頭のpv_nodesを直接読み、hot停止判定のTLS再取得と名前比較を省く。
    const auto limit = scope->config_.values[0].value;
    return limit - std::min(limit, nodes - scope->start_);
  }

  // 認証付き修復の設定と証明の上限。
  // SearchParameterFile の `pv_certified_repair` の値。手順構築の開始時に固定し、環境変数は読まない。
  struct Settings {
    bool requested{true};
  };
  // 構築内の補助sessionも親の設定を引き継ぐ。scope外では既定値（ON）を返す。
  static Settings SessionSettings() { return SessionScope::Current() ? SessionScope::Current()->Get() : Settings{}; }
  // 既存readerにも同じimmutable設定を渡す。thread限定、入れ子と終了時に元へ戻す。
  class SessionScope : public PvNestedScope<SessionScope> {
   public:
    explicit SessionScope(const Settings& settings) : settings_{settings} {}
    const Settings& Get() const { return settings_; }

   private:
    const Settings settings_;
  };
  static bool Requested() { return SessionSettings().requested; }
  static bool NormalEnabled() { return Requested(); }
  // 累計work予約。live payloadやRSS上限ではない。所有graphの概算とpeakを別に検証する。
  static std::uint64_t ProofBytes() { return PvWorkBudget::Get(PvLimit::kProofBytes); }
  // 通常の手順構築ではPvWorkBudgetの表の値を返す。
  static std::uint64_t ReadCapacity() {
    return PvWorkBudget::Active() || NormalEnabled() ? PvWorkBudget::Get(PvLimit::kProofNodes)
                                                     : 2 * kPvProofCertificateNodeLimit;
  }
  // 親再認証と修復の探索で同じ累計を使う。減算で残量を判定し、加算overflowを避ける。
  static bool HasNodeRoom(std::uint64_t spent, std::uint64_t added, std::uint64_t limit) {
    const auto remaining = limit - std::min(limit, spent);
    constexpr std::uint64_t reserve = kMaxMovesPerNode + 1;
    return remaining > reserve && added < remaining - reserve;
  }
  static std::uint32_t ActualHorizon(Depth depth) {
    if (depth < 0 || depth >= kMaxDepthFromRoot - 1) {
      return 0;
    }
    return std::min<std::uint32_t>(kPvProofReadDepthLimit, kMaxDepthFromRoot - depth) - 1;
  }
  // 主要型H128B+witness112B+R336B+比較176Bで計752B、辺・control block等を含め1KiBで概算する。
  // 実H節点はhistory配列を持たない。台帳history/snapshotは各有限枠で別に制限する。
  // 累積予約でありlive payload/RSSではない。失敗した部分も消費を戻さない。
  static constexpr std::uint64_t kBytesPerActualNode = 1024;
  // 比較依存の確認で、読める証明1節点あたりに許す探索局面数。回帰局面の成功例の比(最大約1.7万)を覆う。
  static constexpr std::uint64_t kDependencySearchNodesPerProofNode = 32768;
  // proof_capacity は proof_bytes / 1KiB 以下なので積は溢れない。
  static constexpr std::uint64_t DependencySearchNodes(std::uint64_t proof_capacity) {
    return proof_capacity * kDependencySearchNodesPerProofNode;
  }
  static std::uint64_t ProofCapacity(Depth,
                                     std::uint64_t spent,
                                     std::uint64_t requested,
                                     Depth = kPvProofReadDepthLimit,
                                     std::uint64_t parent_reserve = 0) {
    const auto limit = ProofBytes();
    const auto available = limit - std::min(limit, spent);
    const auto usable = available - std::min(available, parent_reserve);
    return std::min(requested, usable / kBytesPerActualNode);
  }

  /// 手順構築全体（修復・fallback・ConstructPv・根 PV 改善・巻き戻した探索を含む）の総 node 上限。
  /// 最外の TotalScope で開始時の総 node 数と上限を固定し、入れ子は最外を引き継ぐ。
  class TotalScope : public PvNestedScope<TotalScope> {
   public:
    TotalScope(std::uint64_t total_nodes, std::uint64_t limit)
        : PvNestedScope{!Current()}, start_{total_nodes}, limit_{limit} {}
    bool Owner() const { return !previous_; }
    std::uint64_t Start() const { return Current()->start_; }
    std::uint64_t Limit() const { return Current()->limit_; }

   private:
    friend class PvWorkBudget;
    std::uint64_t start_;
    std::uint64_t limit_;
  };

  static bool TotalActive() { return TotalScope::Current() != nullptr; }
  static std::uint64_t TotalLimit() {
    return TotalActive() ? TotalScope::Current()->limit_ : Default(PvLimit::kPvTotalNodes);
  }
  static std::uint64_t TotalSpent(std::uint64_t total_nodes) {
    const auto* scope = TotalScope::Current();
    return scope && total_nodes >= scope->start_ ? total_nodes - scope->start_ : 0;
  }
  static std::uint64_t TotalRemaining(std::uint64_t total_nodes) {
    const auto* scope = TotalScope::Current();
    if (!scope) {
      return std::numeric_limits<std::uint64_t>::max();
    }
    if (total_nodes < scope->start_) {
      return 0;
    }
    return scope->limit_ - std::min(scope->limit_, total_nodes - scope->start_);
  }
  static bool TotalExhausted(std::uint64_t total_nodes) { return TotalActive() && TotalRemaining(total_nodes) == 0; }

  /// 総枠の末尾 count を、この scope の間だけ使えなくする。総枠は広げず、後の工程の分を先に取り置く。
  class TotalReserveScope {
   public:
    explicit TotalReserveScope(std::uint64_t count) : scope_{TotalScope::Current()} {
      if (scope_) {
        reserved_ = std::min(count, scope_->limit_);
        scope_->limit_ -= reserved_;
      }
    }
    ~TotalReserveScope() {
      if (scope_) {
        scope_->limit_ += reserved_;
      }
    }
    TotalReserveScope(const TotalReserveScope&) = delete;
    TotalReserveScope& operator=(const TotalReserveScope&) = delete;

   private:
    TotalScope* scope_;
    std::uint64_t reserved_{0};
  };

  /// 任意のwork checkpointとは分離し、証明の実read箇所だけ共通枠へ課金する。
  class ReadScope : public PvNestedScope<ReadScope> {
   public:
    explicit ReadScope(std::function<bool()> token) : token_{std::move(token)} {}
    static bool Consume() { return !Current() || Current()->Read(); }
    /// 非課金checkpoint。外側tokenの拒否後に別solverへ復帰しない。
    static bool Stopped() {
      for (auto* scope = Current(); scope; scope = scope->previous_) {
        if (scope->stopped_) {
          return true;
        }
      }
      return false;
    }

   private:
    bool Read() const {
      stopped_ = stopped_ || (previous_ && !previous_->Read()) || !token_();
      return !stopped_;
    }
    const std::function<bool()> token_;
    mutable bool stopped_{};
  };

  /// 新規Hのfactory予約だけを共有する。論理graph/read枠と分離し、失敗時も返却しない。
  class FreshHScope : public PvNestedScope<FreshHScope> {
   public:
    FreshHScope(std::uint64_t limit, std::uint64_t& used) : limit_{limit}, used_{used} {}
    static std::uint64_t Remaining() {
      auto remaining = std::numeric_limits<std::uint64_t>::max();
      for (auto* scope = Current(); scope; scope = scope->previous_) {
        remaining = std::min(remaining, scope->limit_ - std::min(scope->limit_, scope->used_));
      }
      return remaining;
    }
    /// 全外側の残量を確認してから一度だけ予約する。memory/認証失敗でも消費済みとする。
    static bool ReserveOne() {
      if (!Remaining()) {
        return false;
      }
      for (auto* scope = Current(); scope; scope = scope->previous_) {
        ++scope->used_;
      }
      return true;
    }

   private:
    const std::uint64_t limit_;
    std::uint64_t& used_;
  };

  /// 取得・提案・局所 slice・迂回探索へ配る node、呼出し、証明バイトの枠。
  struct Share {
    std::uint64_t nodes{};
    std::uint64_t calls{};
    std::uint64_t proof_bytes{std::numeric_limits<std::uint64_t>::max()};
    std::uint64_t start_nodes{};
    std::uint64_t start_calls{};
    std::uint64_t per_run_nodes{std::numeric_limits<std::uint64_t>::max()};

    /// 先行取得の失敗で従来ShortenMate/大きなHと親認証を飢餓にしない小さいopportunity枠。
    static Share FromRemaining(std::uint64_t nodes, std::uint64_t calls, std::uint64_t proof_bytes) {
      return {std::min(nodes / 8, PvWorkBudget::Get(PvLimit::kGuidedNodes)), calls / 8, proof_bytes / 6};
    }
    /// 近い子提案から処理するため、軽い取得の未使用分を次候補へ渡す。最大4候補分を予約する。
    static Share Split(std::uint64_t nodes, std::uint64_t calls, std::size_t pending) {
      const auto shares = std::max<std::size_t>(1, std::min<std::size_t>(4, pending));
      return {nodes / shares, calls / shares};
    }
    /// 通常の処理を続け、候補のnode/call上限に達した時点だけ局所停止する。
    static Share Window(std::uint64_t start_nodes,
                        std::uint64_t start_calls,
                        std::uint64_t nodes,
                        std::uint64_t calls) {
      return {nodes, calls, std::numeric_limits<std::uint64_t>::max(), start_nodes, start_calls};
    }
    /// 1回は per_run、session 合計は session まで使う node 枠。使用量は start_nodes へ積む。
    static Share PerRun(std::uint64_t per_run, std::uint64_t session) {
      return {session, 0, std::numeric_limits<std::uint64_t>::max(), 0, 0, per_run};
    }
    bool HasRoom(std::uint64_t spent_nodes, std::uint64_t spent_calls, std::uint64_t spent_proof_bytes = 0) const {
      return spent_nodes < nodes && spent_calls < calls && spent_proof_bytes < proof_bytes;
    }
    bool Reached(std::uint64_t current_nodes, std::uint64_t current_calls) const {
      return current_nodes < start_nodes || current_calls < start_calls || current_nodes - start_nodes >= nodes ||
             current_calls - start_calls >= calls;
    }
    std::uint64_t ProofCapacity(std::uint64_t used, std::uint64_t bytes_per_node) const {
      return (proof_bytes - std::min(proof_bytes, used)) / bytes_per_node;
    }
    std::uint64_t NextNodeLimit() const { return std::min(per_run_nodes, nodes - std::min(nodes, start_nodes)); }
  };

  /// 検証済み短縮後の追加ShortenMateだけに一度与える派生node枠。監査や再構築へ停止を持ち越さない。
  class ExtraShorten {
   public:
    static constexpr std::uint64_t kFinalizationMultiplier = 4;
    static constexpr std::uint64_t NodeLimitFor(std::uint64_t finalization_nodes) {
      return finalization_nodes > std::numeric_limits<std::uint64_t>::max() / kFinalizationMultiplier
                 ? std::numeric_limits<std::uint64_t>::max()
                 : finalization_nodes * kFinalizationMultiplier;
    }
    bool Arm(std::uint64_t nodes) {
      if (armed_) {
        return false;
      }
      armed_ = true;
      limit_ = nodes;
      return true;
    }
    bool Armed() const { return armed_; }
    bool Exhausted() const { return armed_ && spent_ >= limit_; }
    std::uint64_t Spent() const { return spent_; }
    std::uint64_t Limit() const { return limit_; }

    class Completion;

    class Phase : public PvNestedScope<Phase> {
     public:
      Phase(ExtraShorten& budget, std::uint64_t nodes)
          : PvNestedScope{budget.Armed() && !Current()}, budget_{budget}, start_{nodes} {}
      bool Finish(std::uint64_t nodes) {
        if (finished_) {
          return hit_;
        }
        finished_ = true;
        if (installed_) {
          budget_.spent_ = PvWorkBudget::End(budget_.spent_, Delta(nodes));
          hit_ = budget_.Exhausted();
          Release();
        }
        return hit_;
      }

     private:
      friend class ExtraShorten;
      friend class Completion;
      std::uint64_t Delta(std::uint64_t nodes) const {
        return nodes >= start_ ? nodes - start_ : std::numeric_limits<std::uint64_t>::max();
      }
      ExtraShorten& budget_;
      std::uint64_t start_;
      bool finished_{false};
      bool hit_{false};
      unsigned completions_{};
    };

    class Completion {
     public:
      explicit Completion(std::uint64_t nodes) : phase_{Phase::Current()} {
        if (phase_ && !LimitHit(nodes)) {
          ++phase_->completions_;
        } else {
          phase_ = nullptr;
        }
      }
      ~Completion() {
        if (phase_) {
          --phase_->completions_;
        }
      }
      Completion(const Completion&) = delete;
      Completion& operator=(const Completion&) = delete;

     private:
      Phase* phase_;
    };

    static bool Active() { return Phase::Current() != nullptr; }
    static bool LimitHit(std::uint64_t nodes) {
      const auto* phase = Phase::Current();
      return phase && PvWorkBudget::End(phase->budget_.spent_, phase->Delta(nodes)) >= phase->budget_.limit_;
    }
    static bool Stopped(std::uint64_t nodes) {
      const auto* phase = Phase::Current();
      return phase && (nodes < phase->start_ || (phase->completions_ == 0 && LimitHit(nodes)));
    }

   private:
    bool armed_{false};
    std::uint64_t limit_{};
    std::uint64_t spent_{};
  };

 private:
  static Scope*& Current() { return Scope::Current(); }
};
}  // namespace komori::search
#endif  // KOMORI_SEARCH_PV_BUDGET_WORK_BUDGET_HPP_

#ifndef KOMORI_SEARCH_PARAMS_ENGINE_OPTION_HPP_
#define KOMORI_SEARCH_PARAMS_ENGINE_OPTION_HPP_

#include <cstdint>
#include <limits>
#include <optional>
#include <string>

#include "komori/shogi/typedefs.hpp"

namespace komori::search {

/// 根の通常工程で前段の改善が続いたときに延長する反復上限の既定値。
inline constexpr std::uint32_t kDefaultPvIterationExtendMax = 8;
/// 手順構築の前に短い証明を探す詰み探索の node 予算を、最初の証明までの node 数の何倍にするかの既定値（0 は無効）
inline constexpr std::uint32_t kDefaultPrePvProofFactor = 0;
/// 自身の TCA の延長が終わった局面でしきい値を戻す最小の深さの既定値（0 は全局面で戻す）
inline constexpr std::uint32_t kDefaultTcaResetMinDepth = 0;

/// 診断・実験用の設定。`SearchParameterFile` の JSON（キー名は `diag_*`）から読み、USI オプションでは指定しない。
/// 既定はすべて無効。`std::optional` は「キーが指定された」ことを表し、値の解釈は各利用箇所が行う。
struct DiagnosticSettings {
  bool debug_output{false};  ///< diag_debug_output: 手順構築などの詳細 `info string` を抑制せず出す
  bool pv_trace{false};      ///< diag_pv_trace: 工程境界の時刻などのログを出す。`debug_output` も有効にする
  /// diag_pv_disable_fail_safe: 手順構築失敗時の fallback を止め、失敗をそのまま報告する（検証・測定用）
  bool pv_disable_fail_safe{false};
  /// diag_pv_disable_proof_cycle_repair: 手順構築の前に行う、TT
  /// の証明の検証と修復（循環や子の証明の欠け）を止める（比較・測定用）
  bool pv_disable_proof_cycle_repair{false};
  /// `diag_pv_capture_user_result`: fixture 捕捉中も通常の実行と同様に fallback
  /// と証明修復を使い、利用者向け結果を返す。
  bool pv_capture_user_result{false};
  std::optional<std::string> pv_work_limits;      ///< `diag_pv_work_limits`: 32 種の PV 作業上限（`name=value,...`）
  std::optional<std::string> pv_capture;          ///< `diag_pv_capture`: fixture の出力先
  std::optional<std::string> pv_capture_version;  ///< `diag_pv_capture_version`: 1/3/4/5
  /// `diag_pv_fixture_pndn_step`: 再生する fixture を保存した版の `kPnDnStep`。今の刻みとの比で未確定の
  /// pn/dn と初期値の引数を換算する。`kPnDnStep` が 4 になる前に保存した fixture は 1。
  std::optional<std::string> pv_fixture_pndn_step;
  /// `diag_pv_fixture_spill_flags`: 再生する fixture を保存した時点の、通常TT のあふれフラグと混み具合のファイル。
  std::optional<std::string> pv_fixture_spill_flags;
  /// `diag_root_retsq_reads`: 証明の後に根を返却則で読む、1 回ごとの読み数の上限。読みが尽きた後の経路を時間に依らず
  /// 試す。
  std::optional<std::uint64_t> root_retsq_reads;

  /// fixture の捕捉・再生を妨げる診断設定が無いなら true。capture の出力先などの保存・再生そのものの指定と、保存する
  /// 構築では使わない `root_retsq_reads` は問わない。
  [[nodiscard]] bool IsCaptureCompatible() const { return !pv_trace && !pv_work_limits; }
};

[[nodiscard]] inline const char* DiagnosticText(const std::optional<std::string>& value) {
  return value ? value->c_str() : nullptr;
}

// USIオプション読込時に全項目を設定してから Verify() するため、既定値を持たせない。
struct EngineOption {  // NOLINT(cppcoreguidelines-pro-type-member-init)
  // NOLINTBEGIN(misc-non-private-member-variables-in-classes)
  std::uint64_t hash_mb;
  std::uint32_t threads;
  std::uint32_t multi_pv;

  std::uint64_t node_limit;      ///< 無制限時は 2^64-1
  std::uint64_t pv_interval_ms;  ///< [ms]

  ScoreCalculationMethod score_calculation;
  std::string search_parameter_file;
  std::uint32_t pv_construction_iteration;
  /// 0 は無効（JSON `pv_iteration_extend_max`）。
  std::uint32_t pv_iteration_extend_max{kDefaultPvIterationExtendMax};
  /// 0 は無効。
  std::uint32_t pre_pv_proof_factor{kDefaultPrePvProofFactor};
  std::uint32_t tca_reset_min_depth{kDefaultTcaResetMinDepth};
  /// 遅延展開で、φ 値がこの単位数以上の子の次の手も公開する。0 は攻方の不成だけを既定の規則で公開する
  /// （JSON `lazy_phi_open_units`）。
  std::uint32_t lazy_phi_open_units{0};
  bool enable_final_pv_construction;
  bool enable_pv_redundant_interposition;
  bool enable_pv_validation;
  bool enable_pv_length_first{true};  ///< 9手以下の根PVで手数優先の改善を試みる（JSON `pv_length_first`）
  bool enable_pv_certified_repair{true};
  /// 証明の直後に根を返却則の厳密探索で読み、読み切れた最短手順を構築の前に採る（JSON `root_retsq_line`）
  bool enable_root_retsq_line{true};
  /// 根の返却則の読みを切ったとき、根の PV の改善の前に短い証明を探す。構築と改善の経路を確かめる検査だけが切る
  bool enable_improvement_proof_without_read{true};
  bool root_is_and_node_if_checked;
  DiagnosticSettings diag;
  // NOLINTEND(misc-non-private-member-variables-in-classes)

  [[nodiscard]] bool Verify() const;
};

/// fixture は ConstructPv 前に保存するため、捕捉中に先行処理が TT を書き換えると再生と食い違う。
/// `diag_pv_capture_user_result` が無ければ、事前の fallback 探索と証明修復を止めるために true を返す。
[[nodiscard]] inline bool IsCaptureIsolatingPvConstruction(const EngineOption& option) {
  const char* capture_path = DiagnosticText(option.diag.pv_capture);
  return capture_path != nullptr && *capture_path != '\0' && !option.diag.pv_capture_user_result;
}

/// 手順構築の前に、TT の証明から fallback の手順を組み立てておくか。
/// 構築失敗の検出が目的の診断（`diag_pv_disable_fail_safe`）では使わない。
/// fixture の捕捉（`diag_pv_capture`）でも、`diag_pv_capture_user_result` が無ければ使わない。
[[nodiscard]] inline bool IsPvFailSafeEnabled(const EngineOption& option) {
  return !option.diag.pv_disable_fail_safe && !IsCaptureIsolatingPvConstruction(option);
}

/// 手順構築の前に、TT の証明の健全性（循環や子の証明の欠けが無いか）を検証し、不健全な局面を詰み探索で証明し直すか。
/// fixture の捕捉（`diag_pv_capture`）でも、`diag_pv_capture_user_result` が無ければ使わない。
[[nodiscard]] inline bool IsPvProofCycleRepairEnabled(const EngineOption& option) {
  return !option.diag.pv_disable_proof_cycle_repair && !IsCaptureIsolatingPvConstruction(option);
}

/// 手順構築に失敗した後で、fallback の手順を返すか。
/// fixture の捕捉でも使う。fixture は ConstructPv の前に保存済みで、構築の失敗は fixture の結果行に残る。
[[nodiscard]] inline bool IsPvFailSafeAfterConstructionEnabled(const EngineOption& option) {
  return !option.diag.pv_disable_fail_safe;
}

/// `PvMode=Fast`: 証明後の短縮をせず、TTの証明済み結果をたどって手順を返す。
/// 構築失敗の検出が目的の診断・fixtureの捕捉（`diag_pv_capture_user_result` が無いとき）では、
/// 通常の構築へ進めるため使わない。
[[nodiscard]] inline bool IsPvFastPathEnabled(const EngineOption& option) {
  return option.enable_final_pv_construction && !option.enable_pv_validation && IsPvFailSafeEnabled(option);
}

/// 連続replayは通常goでroot改善が実行される設定だけを扱う。
[[nodiscard]] inline bool SupportsFinalPvReplay(const EngineOption& option) {
  return option.multi_pv == 1 && option.enable_final_pv_construction && option.enable_pv_validation &&
         option.node_limit == std::numeric_limits<std::uint64_t>::max();
}

[[nodiscard]] inline bool EngineOption::Verify() const {
  return hash_mb > 0 && threads > 0 && multi_pv > 0 && node_limit > 0;
}
}  // namespace komori::search

#endif  // KOMORI_SEARCH_PARAMS_ENGINE_OPTION_HPP_

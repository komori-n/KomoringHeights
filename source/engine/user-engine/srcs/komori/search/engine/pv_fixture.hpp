#ifndef KOMORI_SEARCH_ENGINE_PV_FIXTURE_HPP_
#define KOMORI_SEARCH_ENGINE_PV_FIXTURE_HPP_
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <type_traits>
#include <vector>

#include "komori/diagnostic/fixture_history.hpp"
#include "komori/diagnostic/fixture_io.hpp"
#include "komori/diagnostic/pv_build_provenance.hpp"
#include "komori/search/engine/komoring_heights.hpp"
#include "komori/search/params/evaluation_parameters_default.hpp"

// 診断形式は固定幅整数と論理値だけを列挙する。詰み探索では呼び出さない。
// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,cppcoreguidelines-pro-bounds-constant-array-index)
namespace komori::diagnostic {
using search::KomoringHeights;
using search::SearchCore;
using search::SearchMonitor;
/// 手順構築の固定状態を記録・照合する診断用 friend 境界（詰み探索の改善根拠や正解入力には使わない）。
/// engine 初期化済みかつ worker が状態を書き換えない capture 境界で呼び、各低水準 I/O は失敗しても巻き戻さない。
/// ファイル検証だけでなく layout・Options・digest も再生側で照合する（`FixtureIo` を使用）。
class PvFixture {
 public:
  template <typename T>
  static void Field(FixtureIo& io, T& value, unsigned width = 8) {
    const auto decoded = io.Integer(static_cast<std::uint64_t>(value), width);
    if (io.Reading() && io.Good()) {
      value = static_cast<T>(decoded);
    }
  }
  static void BoolField(FixtureIo& io, bool& value) {
    const auto decoded = io.Boolean(value);
    if (io.Reading() && io.Good()) {
      value = decoded;
    }
  }
  /// 保存形式に残した32bit語（下位25bit=旧探索量、上位7bit=PV保護世代）のPV保護世代の位置。
  static constexpr unsigned kLegacyGenerationShift = 25;
  static constexpr std::uint32_t kLegacyGenerationMask = std::uint32_t{0x7f} << kLegacyGenerationShift;
  /// 通常TT の entry 1 件の保存形式。
  struct [[gnu::packed]] RegularRecord {
    std::uint32_t hand;
    std::uint32_t legacy_word;  ///< 探索量は読み捨て、書き出すときは 0 にする
    std::uint64_t board_key;
    std::uint16_t searched_len_bits;
    std::uint16_t proven_move_bits;
    std::uint32_t pn;
    std::uint32_t dn;
    std::int16_t min_depth;
    std::uint8_t flags;  ///< 下位から unused (6 bit)、possible_repetition、pv_chain_complete
  };
  static_assert(sizeof(RegularRecord) == 31);
  /// 千日手表の要素 1 件の保存形式。
  struct [[gnu::packed]] RepetitionRecord {
    std::uint64_t key;
    std::int32_t depth;
    std::uint16_t generation;
    std::uint16_t epoch;
  };
  static_assert(sizeof(RepetitionRecord) == 16);
  /// SearchResultの手数(len_plus_ofs)の上限。TTのMateLen16に根までの手数を足しても超えない値。
  static constexpr std::uint64_t kMaxResultLenBits = UINT16_MAX + static_cast<std::uint64_t>(kMaxDepthFromRoot);
  /// v1のpayload上限（header28byteは含めない）。
  static constexpr std::uint64_t kMaxBytes = 256ULL * 1024 * 1024;
  /// v1: 進捗出力なし・残予算時計のpre-PV形式。
  static constexpr std::uint32_t kVersion = 1;
  /// v2: final PV後の凍結options/monitorと進捗時計を含む形式。
  static constexpr std::uint32_t kPostVersion = 2;
  /// v3: 大きいTTと進捗時計に対応するpre-PV形式。
  static constexpr std::uint32_t kWidePreVersion = 3;
  /// Root PV改善入口のpre-PV形式。
  static constexpr std::uint32_t kRootPreVersion = 4;
  /// 実際の開始局面と履歴を保存するpre-PV形式。
  static constexpr std::uint32_t kHistoryVersion = 5;
  /// v6: timeout・stop・不詰で終えた探索の最終TTだけを保存する形式。pv_replayでは再生しない。
  static constexpr std::uint32_t kTerminalVersion = 6;
  /// v2–v6のpayload上限。
  static constexpr std::uint64_t kExtendedMaxBytes = 2ULL * 1024 * 1024 * 1024;
  static std::uint64_t MaxBytes(std::uint32_t version) {
    return version == kVersion ? kMaxBytes
           : (version == kPostVersion || version == kWidePreVersion || version == kRootPreVersion ||
              version == kHistoryVersion || version == kTerminalVersion)
               ? kExtendedMaxBytes
               : 0;
  }
  /// 未対応 version の許可判定には Layout() ではなく MaxBytes() を使う。
  static const char* Layout(std::uint32_t version) {
    return version == kVersion ? "kh-pv-logical.v1;entry32;repetition16;strict-root;path334334;residual-clock"
           : version == kPostVersion
               ? "kh-pv-logical.v2;entry32;repetition16;strict-root;path334334;post-final;progress-clock"
           : version == kWidePreVersion
               ? "kh-pv-logical.v3;entry32;repetition16;strict-root;path334334;pre-pv;progress-clock"
           : version == kRootPreVersion ? "kh-pv-logical.v4;entry32;repetition16;root-pv;pre-pv;progress-clock"
           : version == kHistoryVersion ? "kh-pv-logical.v5;entry32;repetition16;history;pre-pv;progress-clock"
                                        : "kh-pv-logical.v6;entry32;repetition16;terminal-tt";
  }
  /// 復元した相対時刻の起点に使う。
  static std::uint64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
  }
  /// MOVE_NONE または Move の bit 配置が妥当か検査する（局面に対する合法性は保証しない）。
  static bool ValidMove(std::uint32_t move) {
    if (move == 0) {
      return true;
    }
    const auto to = move & 127U;
    const auto from = (move >> 7) & 127U;
    const bool drop = (move & MOVE_DROP) != 0;
    return to < SQ_NB &&
           (drop ? (from >= PAWN && from < KING && !(move & MOVE_PROMOTE)) : (from < SQ_NB && from != to)) &&
           (move >> 16) < PIECE_NB;
  }
  static bool ValidHand(std::uint64_t value) {
    // 反証駒は実物の総駒数より多い抽象上限を持つ。encodingの未使用bitだけを検証する。
    return value <= UINT32_MAX && (value & ~static_cast<std::uint64_t>(HAND_BIT_MASK)) == 0;
  }
  static bool DiagnosticsOff(const search::DiagnosticSettings& diag) { return diag.IsCaptureCompatible(); }
  /// engine と monitor が初期化済みの状態で呼び出す。
  static bool Supported(const KomoringHeights& engine, const Node& node, std::uint32_t version = kVersion) {
    const auto& core = engine.FrontCore();
    return DiagnosticsOff(engine.Option().diag) && MaxBytes(version) != 0 &&
           engine.Option().hash_mb <= (version == kVersion ? 128 : 2000) && engine.Option().threads <= 64 &&
           (version == kHistoryVersion ? engine.GetFixtureRoot().history_valid
                                       : !engine.GetFixtureRoot().has_history) &&
           engine.Option().multi_pv == 1 &&
           (version == kVersion ? engine.Option().pv_interval_ms == 0 : engine.Option().pv_interval_ms <= 1000) &&
           // fixtureは既定のPV設定で保存する。再生は現在のUSIオプションを使うため、非既定値では捕捉しない。
           engine.Option().enable_pv_length_first && engine.Option().enable_pv_certified_repair &&
           engine.Option().pv_iteration_extend_max == search::kDefaultPvIterationExtendMax &&
           engine.Option().tca_reset_min_depth == search::kDefaultTcaResetMinDepth &&
           ((version != kRootPreVersion && node.GetDepth() == 1 && node.MovesFromStart().size() == 1) ||
            (version == kRootPreVersion && node.GetDepth() == 0 && node.MovesFromStart().empty() &&
             node.GetNodeType() == NodeType::kOrNode)) &&
           core.ExpansionDepth() == 1 && !engine.Monitor().IsStopFlagRaised();
  }
  static void Table(FixtureIo& io, KomoringHeights& engine) { Table(io, engine.Tt()); }
  /// 復元済みの TT、根の手、根の frame にある未確定の pn/dn を `factor` 倍する。証明・反証と無限大は変えない。
  /// 刻みの違う版で保存した fixture を今の刻みで再生するために、digest の照合後に呼ぶ。
  static void ScaleUnknownPnDn(tt::TranspositionTable& table, search::RootMoves& moves, SearchCore& core, PnDn factor) {
    auto& regular = table.GetRegularTable();
    constexpr std::size_t kChunk = 4096;
    std::vector<tt::EntrySnapshot> entries(kChunk);
    for (std::size_t first = 0; first < regular.Capacity(); first += kChunk) {
      const auto count = std::min<std::size_t>(kChunk, regular.Capacity() - first);
      regular.ReadEntries(first, count, entries.data());
      for (std::size_t i = 0; i < count; ++i) {
        auto fields = entries[i].ToFields();
        if (fields.hand != kInvalidHand && fields.pn != 0 && fields.dn != 0) {
          fields.pn = ScalePnDn(fields.pn, factor);
          fields.dn = ScalePnDn(fields.dn, factor);
          entries[i] = tt::EntrySnapshot::FromFields(fields);
        }
      }
      regular.WriteEntries(first, entries.data(), count);
    }
    auto root_moves = moves.ToSnapshot();
    for (auto& move : root_moves.moves) {
      if (move.result) {
        move.result = ScaleUnknownResult(*move.result, factor);
      }
    }
    moves.Restore(root_moves);
    auto& frame = core.GetTopExpansion();
    auto saved = frame.ToSnapshot();
    for (std::size_t i = 0; i < saved.moves.size(); ++i) {
      auto& child = saved.children.children[i];
      child.result = ScaleUnknownResult(child.result, factor);
    }
    saved.children.delta.delta_max = ScalePnDn(saved.children.delta.delta_max, factor);
    frame.Restore(saved);
  }
  /// worker 停止済みの境界で、USI_Hash が同じ TT の論理 payload を処理する。世代・lock bit は保存しない。
  /// 読取りでは各表を保存時の件数にし、書いた記録を読み戻して照合する。呼出し側は残りの欄も照合してから
  /// `AdoptRestoredEntries()` で今の配分へ合わせる。`with_records` が false なら、記録以外の欄だけを処理する。
  static void Table(FixtureIo& io, tt::TranspositionTable& table, bool with_records = true) {
    auto& regular = table.GetRegularTable();
    auto& repetition = table.GetRepetitionTable();
    const auto regular_capacity = regular.Capacity();
    const auto repetition_capacity = repetition.Capacity();
    const auto regular_size = io.Integer(regular_capacity);
    const auto rep_size = io.Integer(repetition_capacity);
    io.RequireWith(!io.Reading() || !io.Good() || table.ResizeToRestore(regular_size, rep_size),
                   "table size must match USI_Hash", [&] {
                     return "regular=" + std::to_string(regular_size) + "/" + std::to_string(regular_capacity) +
                            " repetition=" + std::to_string(rep_size) + "/" + std::to_string(repetition_capacity);
                   });
    const auto generation = io.Integer(regular.CurrentProtectionGeneration(), 1);
    io.RequireWith(generation > 0 && generation <= 127, "protection generation in [1, 127]",
                   [&] { return "generation=" + std::to_string(generation); });
    if (io.Reading()) {
      regular.RestoreProtectionGeneration(static_cast<tt::ProtectionGeneration>(generation));
    }
    // 巨大な配列は一括で写さず、固定長の区間ごとにTTへ読み書きする。
    constexpr std::size_t kChunk = 4096;
    std::vector<tt::EntrySnapshot> entries(kChunk);
    std::vector<RegularRecord> entry_records(kChunk);
    for (std::size_t first = 0; with_records && io.Good() && first < regular_size; first += kChunk) {
      const auto count = std::min<std::size_t>(kChunk, regular_size - first);
      const auto chunk_begin = io.Size();
      if (!io.Reading()) {
        regular.ReadEntries(first, count, entries.data());
        for (std::size_t i = 0; i < count; ++i) {
          entry_records[i] = ToRecord(entries[i].ToFields());
        }
      }
      io.Records(entry_records.data(), count);
      for (std::size_t i = 0; io.Good() && i < count; ++i) {
        const auto fields = ToFields(entry_records[i]);
        // searched_lenは16bitのまま保存する。証明済み手数は子の手数+1で飽和せず伸びるため、MateLen::Infinite()を超えうる。
        io.RequireAt(chunk_begin + (i + 1) * sizeof(RegularRecord),
                     fields.min_depth >= 0 && fields.min_depth <= kMaxDepthFromRoot &&
                         ValidMove(fields.proven_move_bits) && (fields.hand == kInvalidHand || ValidHand(fields.hand)),
                     "regular entry: min_depth in [0, kMaxDepthFromRoot], valid move and hand encoding",
                     [&] { return RegularEntryDetail(first + i, fields); });
        if (io.Reading()) {
          entries[i] = tt::EntrySnapshot::FromFields(fields);
        }
      }
      if (io.Reading() && io.Good()) {
        regular.WriteEntries(first, entries.data(), count);
        regular.ReadEntries(first, count, entries.data());
        for (std::size_t i = 0; i < count; ++i) {
          entry_records[i].legacy_word &= kLegacyGenerationMask;
          io.Require(SameRecord(ToRecord(entries[i].ToFields()), entry_records[i]), "restored regular entry differs");
        }
      }
    }
    auto state = repetition.ToSnapshot();
    Field(io, state.epoch, 2);
    Field(io, state.generation, 2);
    Field(io, state.entry_count);
    Field(io, state.next_generation_update);
    io.Integer(0, 2, 0);  // 保存形式の互換性のために残した、廃止した全表 GC の時期の欄。読み捨てる。
    const auto entries_per_generation = io.Integer(state.entries_per_generation);
    io.Require(entries_per_generation == state.entries_per_generation,
               "entries_per_generation == repetition.entries_per_generation_");
    std::vector<tt::RepetitionTable::TableEntry> slots(kChunk);
    std::vector<RepetitionRecord> slot_records(kChunk);
    for (std::size_t first = 0; with_records && io.Good() && first < rep_size; first += kChunk) {
      const auto count = std::min<std::size_t>(kChunk, rep_size - first);
      const auto chunk_begin = io.Size();
      if (!io.Reading()) {
        repetition.ReadEntries(first, count, slots.data());
        for (std::size_t i = 0; i < count; ++i) {
          slot_records[i] = ToRecord(slots[i]);
        }
      }
      io.Records(slot_records.data(), count);
      for (std::size_t i = 0; io.Good() && i < count; ++i) {
        const auto record = slot_records[i];
        io.RequireAt(
            chunk_begin + (i + 1) * sizeof(RepetitionRecord),
            record.key == 0 || (record.depth >= kRepetitionStartDepthLimit && record.depth <= kMaxDepthFromRoot),
            "repetition entry: empty or depth in [kRepetitionStartDepthLimit, kMaxDepthFromRoot]", [&] {
              return "index=" + std::to_string(first + i) + " key=" + std::to_string(record.key) +
                     " depth=" + std::to_string(record.depth) + " generation=" + std::to_string(record.generation) +
                     " epoch=" + std::to_string(record.epoch);
            });
        if (io.Reading()) {
          slots[i] = {record.key, record.depth, record.generation, record.epoch};
        }
      }
      if (io.Reading() && io.Good()) {
        repetition.WriteEntries(first, slots.data(), count);
        repetition.ReadEntries(first, count, slots.data());
        for (std::size_t i = 0; i < count; ++i) {
          io.Require(SameRecord(ToRecord(slots[i]), slot_records[i]), "restored repetition entry differs");
        }
      }
    }
    if (io.Reading() && io.Good()) {
      repetition.Restore(state);
    }
  }
  /// 通常TT のあふれフラグと混み具合を、fixture を保存した時点の値に戻す。fixture 自体はどちらも持たない。
  /// ファイルは、混み具合(4 byte)と、バケットごとのあふれフラグ(2 byte)を並べたもの。
  static bool RestoreSpillState(const std::string& path, tt::RegularTable& table, std::string* error) {
    std::ifstream input{path, std::ios::binary};
    FixtureIo io{nullptr, &input};
    const auto crowding = io.Integer(0, 4);
    std::vector<std::uint16_t> flags(table.Capacity() / tt::kBucketWays);
    for (std::size_t i = 0; io.Good() && i < flags.size(); ++i) {
      Field(io, flags[i], 2);
    }
    if (!io.Good() || input.peek() != std::ifstream::traits_type::eof()) {
      *error = "spill flags do not match the table: " + path;
      return false;
    }
    table.RestoreSpillState(static_cast<std::uint32_t>(crowding), flags);
    return true;
  }
  static RegularRecord ToRecord(const tt::EntrySnapshot::Fields& fields) {
    return {fields.hand,
            fields.protection_generation << kLegacyGenerationShift,
            fields.board_key,
            fields.searched_len_bits,
            fields.proven_move_bits,
            fields.pn,
            fields.dn,
            fields.min_depth,
            static_cast<std::uint8_t>(static_cast<unsigned>(fields.unused) |
                                      (static_cast<unsigned>(fields.possible_repetition) << 6) |
                                      (static_cast<unsigned>(fields.pv_chain_complete) << 7))};
  }
  static RepetitionRecord ToRecord(const tt::RepetitionTable::TableEntry& entry) {
    return {entry.key, entry.depth, entry.generation, entry.epoch};
  }
  template <typename Record>
  static bool SameRecord(const Record& lhs, const Record& rhs) {
    static_assert(std::has_unique_object_representations_v<Record>);
    return std::memcmp(&lhs, &rhs, sizeof(Record)) == 0;
  }
  static tt::EntrySnapshot::Fields ToFields(const RegularRecord& record) {
    tt::EntrySnapshot::Fields fields;
    fields.hand = static_cast<Hand>(record.hand);
    fields.protection_generation = record.legacy_word >> kLegacyGenerationShift;
    fields.board_key = record.board_key;
    fields.searched_len_bits = record.searched_len_bits;
    fields.proven_move_bits = record.proven_move_bits;
    fields.pn = record.pn;
    fields.dn = record.dn;
    fields.min_depth = record.min_depth;
    fields.unused = static_cast<std::uint8_t>(record.flags & 63);
    fields.possible_repetition = ((record.flags >> 6) & 1) != 0;
    fields.pv_chain_complete = (record.flags >> 7) != 0;
    return fields;
  }
  static std::string RegularEntryDetail(std::size_t index, const tt::EntrySnapshot::Fields& value) {
    return "index=" + std::to_string(index) + " board_key=" + std::to_string(value.board_key) +
           " hand=" + std::to_string(value.hand) + " searched_len_bits=" + std::to_string(value.searched_len_bits) +
           " move=" + std::to_string(value.proven_move_bits) + " pn=" + std::to_string(value.pn) +
           " dn=" + std::to_string(value.dn) + " min_depth=" + std::to_string(value.min_depth) +
           " num_not_used=" + std::to_string(value.unused) +
           " repetition_state=" + std::to_string(static_cast<unsigned>(value.possible_repetition)) +
           " pv_chain_complete=" + std::to_string(static_cast<unsigned>(value.pv_chain_complete));
  }
  static PnDn ScalePnDn(PnDn value, PnDn factor) {
    if (value == 0 || value >= kInfinitePnDn) {
      return value;
    }
    return static_cast<PnDn>(std::min<std::uint64_t>(std::uint64_t{value} * factor, kInfinitePnDn - 1));
  }
  static tt::SearchResult ScaleUnknownResult(const tt::SearchResult& result, PnDn factor) {
    if (result.IsFinal()) {
      return result;
    }
    const auto pn = ScalePnDn(result.Pn(), factor);
    const auto dn = ScalePnDn(result.Dn(), factor);
    return result.GetUnknownData().visit_state == VisitState::kFirstVisit
               ? tt::SearchResult::MakeFirstVisit(pn, dn, result.SearchedLen())
               : tt::SearchResult::MakeUnknown(pn, dn, result.SearchedLen());
  }
  static void Result(FixtureIo& io, tt::SearchResult& target) {
    auto result = target;
    const auto pn = io.Integer(result.Pn(), 4);
    const auto dn = io.Integer(result.Dn(), 4);
    io.Integer(0, 8, 0);  // 保存形式の互換性のために残した探索量欄。読み捨てる。
    const auto len = io.Integer(result.SearchedLen().OffsetBits(), 4);
    // TTの16bit手数から根までkMaxDepthFromRoot手以内で伸ばした値までを許す。
    io.RequireWith(
        len <= kMaxResultLenBits && (pn != 0 || dn != 0), "result: len bits bounded and not both pn/dn zero",
        [&] { return "pn=" + std::to_string(pn) + " dn=" + std::to_string(dn) + " len_bits=" + std::to_string(len); });
    const auto searched_len = MateLen::FromOffsetBits(static_cast<std::uint32_t>(len));
    if (pn == 0) {
      const auto data = result.Pn() == 0 ? result.GetProvenData() : tt::ProvenData{};
      const auto hand = io.Integer(data.proof_hand, 4);
      const auto unused = io.Integer(data.unused, 1);
      const auto move = io.Integer(data.pv_move, 4);
      io.Require(unused <= kMaxHandCount && ValidHand(hand) && ValidMove(move),
                 "unused <= kMaxHandCount && ValidHand(hand) && ValidMove(move)");
      result = tt::SearchResult::MakeProven(static_cast<Hand>(hand), searched_len, unused, static_cast<Move>(move));
    } else if (dn == 0) {
      const auto data = result.Dn() == 0 ? result.GetDisprovenData() : tt::DisprovenData{};
      const auto hand = io.Integer(data.disproof_hand, 4);
      // kRepetitionStartDepthLimit は負数なので、4byteの符号付き値として読む。
      const auto depth = static_cast<Depth>(static_cast<std::int32_t>(io.Integer(data.repetition_start, 4)));
      io.Require(depth >= kRepetitionStartDepthLimit && depth <= kMaxDepthFromRoot && ValidHand(hand),
                 "kRepetitionStartDepthLimit <= depth <= kMaxDepthFromRoot && ValidHand(hand)");
      result = tt::SearchResult::MakeRepetition(static_cast<Hand>(hand), depth, searched_len);
    } else {
      const auto visit =
          io.Boolean(!result.IsFinal() && result.GetUnknownData().visit_state == VisitState::kFirstVisit);
      result = visit ? tt::SearchResult::MakeFirstVisit(pn, dn, searched_len)
                     : tt::SearchResult::MakeUnknown(pn, dn, searched_len);
    }
    if (io.Reading() && io.Good()) {
      target = result;
    }
  }
  static void Moves(FixtureIo& io, search::RootMoves& moves) {
    auto snapshot = moves.ToSnapshot();
    const auto size = io.Integer(snapshot.moves.size(), 4);
    io.Require(size <= kMaxMovesPerNode, "size <= kMaxMovesPerNode");
    if (io.Reading() && io.Good()) {
      snapshot.moves.assign(size, search::RootMoveInfo::Snapshot{});
    }
    for (std::size_t i = 0; io.Good() && i < size; ++i) {
      auto& move = snapshot.moves[i];
      BoolField(io, move.frozen);
      Field(io, move.depth, 4);
      Field(io, move.sel_depth, 4);
      io.Require(move.depth >= 0 && move.sel_depth >= 0 && move.sel_depth <= kMaxDepthFromRoot,
                 "move.depth_ >= 0 && move.sel_depth_ >= 0 && move.sel_depth_ <= kMaxDepthFromRoot");
      const auto length = io.Integer(move.pv.size(), 4);
      io.Require(length > 0 && length <= kMaxDepthFromRoot, "length > 0 && length <= kMaxDepthFromRoot");
      if (io.Reading() && io.Good()) {
        move.pv.resize(length);
      }
      for (std::size_t j = 0; io.Good() && j < length; ++j) {
        move.pv[j] = static_cast<Move>(io.Integer(move.pv[j], 4));
      }
      const bool has_result = io.Boolean(move.result.has_value());
      auto result = move.result.value_or(tt::SearchResult::MakeFirstVisit(1, 1));
      if (has_result) {
        Result(io, result);
      }
      if (io.Reading()) {
        move.result = has_result ? std::optional{result} : std::nullopt;
      }
    }
    if (io.Reading() && io.Good()) {
      moves.Restore(snapshot);
    }
  }
  static void Frame(FixtureIo& io, SearchCore& core, const Node& root) {
    io.Require(core.ExpansionDepth() == 1, "core.expansion_stack_.size() == 1");
    if (!io.Good()) {
      return;
    }
    auto& frame = core.GetTopExpansion();
    const auto current = frame.ToSnapshot();
    auto saved = current;
    const auto size = io.Integer(current.moves.size(), 4);
    io.Require(size == current.moves.size() && current.initialized_size == size,
               "size == frame.mp_.size() && frame.initialized_size_ == size");
    BoolField(io, saved.has_old_child);
    for (std::size_t i = 0; io.Good() && i < size; ++i) {
      auto& state = saved.moves[i];
      const auto move = io.Integer(current.moves[i].move, 4);
      io.Require(move == static_cast<std::uint32_t>(current.moves[i].move),
                 "move == static_cast<std::uint32_t>(frame.mp_[i].move)");
      Field(io, state.value, 4);
      Field(io, state.captured_piece, 1);
      const auto excluded = io.Boolean(state.excluded);
      if (io.Reading() && io.Good()) {
        state.excluded = excluded;
      }
      auto& child = saved.children.children[i];
      const auto active = io.Boolean(child.active);
      if (io.Reading() && io.Good()) {
        child.active = active;
      }
      Result(io, child.result);
      auto& data = saved.lazy.links[i];
      Field(io, data.next_plus1, 4);
      BoolField(io, data.has_prev);
      BoolField(io, data.is_removed);
      io.Require(data.next_plus1 <= size && state.captured_piece < PIECE_TYPE_NB,
                 "data.next_plus1 <= size && frame.captured_pieces_[i] < PIECE_TYPE_NB");
    }
    const auto order_size = io.Integer(saved.children.order.size(), 4);
    io.Require(order_size <= size, "order_size <= size");
    std::bitset<kMaxMovesPerNode> seen;
    if (io.Reading()) {
      saved.children.order.clear();
    }
    for (std::size_t i = 0; io.Good() && i < order_size; ++i) {
      const auto raw = io.Integer(io.Reading() ? 0 : current.children.order[i], 4);
      io.Require(raw < size, "raw < size");
      if (!io.Good()) {
        return;
      }
      io.Require(!seen[raw] && saved.children.children[raw].active, "!seen[raw] && children.active_[raw]");
      seen[raw] = true;
      if (io.Reading()) {
        saved.children.order.push_back(static_cast<std::uint32_t>(raw));
      }
    }
    for (std::size_t i = 0; i < size; ++i) {
      io.Require(seen[i] == saved.children.children[i].active, "seen[i] == children.active_[i]");
    }
    Field(io, saved.children.delta.delta_max, 4);
    Field(io, saved.children.delta.valid_child_num, 4);
    BoolField(io, saved.children.delta.max_may_not_exist);
    io.Require(saved.children.delta.valid_child_num <= size, "delta.finite_child_count_ <= size");
    if (io.Reading() && io.Good()) {
      frame.Restore(saved);
    }
    // 分類表は探索中に保持しないため、root局面と合法手から再計算する。保存形式は従来のまま維持する。
    search::LazyExpansionTable::ClassTables tables;
    search::LazyExpansionTable::Classify(root, frame.Moves(), tables);
    for (std::size_t i = 0; i < tables.class_keys.size(); ++i) {
      const bool empty = tables.last_raw[i] == search::LazyExpansionTable::kEmptyLast;
      const auto key = io.Integer(empty ? search::LazyExpansionTable::kEmptyClassKey : tables.class_keys[i], 2);
      io.Require(key == (empty ? search::LazyExpansionTable::kEmptyClassKey : tables.class_keys[i]),
                 "key == (empty ? search::LazyExpansionTable::kEmptyClassKey : tables.class_keys[i])");
      if (!empty) {
        const auto last_raw = io.Integer(tables.last_raw[i], 1);
        io.Require(last_raw == tables.last_raw[i], "last_raw == tables.last_raw[i]");
      }
    }
    for (const auto support : tables.support_states) {
      const auto value = io.Integer(static_cast<unsigned>(support), 1);
      io.Require(value == static_cast<unsigned>(support), "value == static_cast<unsigned>(support)");
    }
  }
  static void Core(FixtureIo& io, SearchCore& core) {
    auto saved = core.ToSnapshot();
    Field(io, saved.legacy_observed_max_thpn, 4);
    Field(io, saved.inc_flag, 4);
    io.Require(saved.legacy_observed_max_thpn <= kInfinitePnDn && saved.inc_flag <= 1000000,
               "core.legacy_observed_max_thpn <= kInfinitePnDn && core.inc_flag_ <= 1000000");
    if (io.Reading() && io.Good()) {
      core.Restore(saved);
    }
  }
  static void Nodes(FixtureIo& io, KomoringHeights& engine) {
    const auto count = io.Integer(engine.Counters().size(), 4);
    io.Require(count == engine.Option().threads && count == engine.Counters().size(),
               "count == engine.Option().threads && count == engine.Counters().size()");
    for (std::size_t i = 0; io.Good() && i < count; ++i) {
      const auto value = io.Integer(engine.Counters()[i]->load());
      if (io.Reading()) {
        engine.Counters()[i]->store(value);
      }
    }
  }
  // 進捗出力OFFの境界ではNPS履歴が空。未対応の履歴を黙って捨てない。
  /// 経過時間・停止枠・進捗時計を処理する（絶対時計を相対化して復元し、v1 は進捗履歴なしを要求する）。
  static void Monitor(FixtureIo& io, SearchMonitor& monitor, std::uint32_t version = kVersion) {
    const auto current = monitor.ToSnapshot();
    auto saved = current;
    if (version == kVersion) {
      io.Require(current.counter.hist_idx == 0 && !current.printer.enabled,
                 "counter.hist_idx == 0 && !monitor.printer_.enabled_");
    } else {
      io.Require(version == kPostVersion || version == kWidePreVersion || version == kRootPreVersion ||
                     version == kHistoryVersion,
                 "version == kPostVersion || version == kWidePreVersion || version == kRootPreVersion || version == "
                 "kHistoryVersion");
    }
    const auto elapsed = io.Integer(saved.counter.elapsed_ms);
    const auto stop_elapsed = io.Integer(saved.stopper.elapsed_ms);
    io.Require(elapsed < 86400000 && stop_elapsed < 86400000, "elapsed < 86400000 && stop_elapsed < 86400000");
    const auto reason = io.Integer(saved.stopper.stop_reason, 4);
    io.Require((reason & ~31U) == 0, "(reason & ~31U) == 0");
    Field(io, saved.stopper.node_limit);
    const auto count = io.Integer(saved.stopper.threads.size(), 4);
    io.Require(count == saved.stopper.threads.size(), "count == stopper.thread_states_.size()");
    for (std::size_t i = 0; io.Good() && i < count; ++i) {
      auto& thread = saved.stopper.threads[i];
      Field(io, thread.time_limit_ms);
      auto& alarm = thread.alarm;
      Field(io, alarm.check_skip_remain, 4);
      Field(io, alarm.interval_ms);
      const auto relative = static_cast<std::int64_t>(io.Integer(static_cast<std::uint64_t>(alarm.until_notify_ms)));
      io.Require(
          alarm.check_skip_remain <= 2048 && alarm.interval_ms == 100 && relative >= -86400000 && relative <= 100,
          "alarm.check_skip_remain <= 2048 && alarm.interval_ms == 100 && relative >= -86400000 && relative <= 100");
      if (io.Reading() && io.Good()) {
        alarm.until_notify_ms = relative;
      }
    }
    // 保存形式の互換性のために残した、廃止した全表 GC の確認時期の欄。読み捨てる。
    io.Integer(0, 8, 0);
    io.Integer(0, 4, 0);
    io.Integer(0, 4, 0);
    io.Integer(0, 8, 0);
    if (version != kVersion) {
      // 物理slot順とringの添字を保持し、未使用slotは読まない。
      Field(io, saved.counter.hist_idx, 4);
      const auto current_count = monitor.NodeCount();
      for (std::uint32_t i = 0; io.Good() && i < std::min(saved.counter.hist_idx, search::NodeCounter::kHistLen); ++i) {
        const auto relative = static_cast<std::int64_t>(
            io.Integer(io.Reading() ? 0 : static_cast<std::uint64_t>(saved.counter.hist_relative[i])));
        auto count_value = io.Integer(io.Reading() ? 0 : saved.counter.hist_count[i]);
        io.Require(relative >= -86400000 && relative <= 0 && count_value <= current_count,
                   "relative >= -86400000 && relative <= 0 && count_value <= current_count");
        if (io.Reading() && io.Good()) {
          saved.counter.hist_relative[i] = relative;
          saved.counter.hist_count[i] = count_value;
        }
      }
      const auto enabled = io.Boolean(saved.printer.enabled);
      io.Require(enabled == current.printer.enabled, "enabled == monitor.printer_.enabled_");
      if (enabled) {
        auto& alarm = saved.printer.alarm;
        Field(io, alarm.check_skip_remain, 4);
        const auto interval_ms = io.Integer(alarm.interval_ms);
        const auto relative =
            static_cast<std::int64_t>(io.Integer(io.Reading() ? 0 : static_cast<std::uint64_t>(alarm.until_notify_ms)));
        io.Require(alarm.check_skip_remain <= 2048 && interval_ms == current.printer.alarm.interval_ms &&
                       interval_ms <= 1000 && interval_ms > 0 && relative >= -86400000 &&
                       relative <= static_cast<std::int64_t>(interval_ms),
                   "alarm.check_skip_remain <= 2048 && interval_ms == alarm.interval_ms && interval_ms <= 1000 && "
                   "interval_ms > 0 && relative >= -86400000 && relative <= static_cast<std::int64_t>(interval_ms)");
        if (io.Reading() && io.Good()) {
          alarm.until_notify_ms = relative;
        }
      }
    }
    if (io.Reading() && io.Good()) {
      saved.counter.elapsed_ms = static_cast<TimePoint>(elapsed);
      saved.stopper.elapsed_ms = static_cast<TimePoint>(stop_elapsed);
      saved.stopper.stop_reason = static_cast<std::uint32_t>(reason);
      monitor.Restore(saved);
    }
  }
  /// 対応する EngineOption と固定 budget 設定を照合する（未列挙の option まで保存しない）。
  static void Options(FixtureIo& io, search::EngineOption& option, std::uint32_t version = kVersion) {
    Field(io, option.hash_mb);
    Field(io, option.threads, 4);
    Field(io, option.multi_pv, 4);
    Field(io, option.node_limit);
    Field(io, option.pv_interval_ms);
    const auto score = io.Integer(static_cast<unsigned>(option.score_calculation), 1);
    // 旧 PvConstructionMode の欄。fixture 形式互換のため残し、0（QualityFirst）だけを受け付ける。
    const auto mode = io.Integer(0U, 1);
    if (io.Reading() && io.Good()) {
      option.score_calculation = static_cast<ScoreCalculationMethod>(score);
    }
    Field(io, option.pv_construction_iteration, 4);
    // 旧 PvProbeRetry / PvProtectedRevisit / pv_forced_line / 診断の統計 2 種の欄。
    // fixture 形式互換のため読み書きを続け、再生では使わない。統計の欄は false だけを受け付ける。
    bool unused_pv_probe_retry = false;
    bool unused_pv_protected_revisit = false;
    bool unused_pv_forced_line = false;
    bool unused_final_entry_stats = false;
    bool unused_tt_move_stats = false;
    BoolField(io, unused_pv_probe_retry);
    BoolField(io, unused_pv_protected_revisit);
    BoolField(io, option.enable_final_pv_construction);
    BoolField(io, option.enable_pv_redundant_interposition);
    BoolField(io, unused_pv_forced_line);
    BoolField(io, option.enable_pv_validation);
    BoolField(io, unused_final_entry_stats);
    BoolField(io, option.root_is_and_node_if_checked);
    BoolField(io, unused_tt_move_stats);
    io.Require(
        option.Verify() && MaxBytes(version) != 0 && option.hash_mb <= (version == kVersion ? 128 : 2000) &&
            option.threads <= 64 && option.multi_pv == 1 &&
            (version == kVersion ? option.pv_interval_ms == 0 : option.pv_interval_ms <= 1000) && score <= 3 &&
            mode == 0 && option.pv_construction_iteration <= 1000 && !unused_tt_move_stats && !unused_final_entry_stats,
        "option.Verify() && MaxBytes(version) != 0 && option.hash_mb <= (version == kVersion ? 128 : 2000) && "
        "option.threads <= 64 && option.multi_pv == 1 && (version == kVersion ? option.pv_interval_ms == 0 : "
        "option.pv_interval_ms <= 1000) && score <= 3 && mode == 0 && option.pv_construction_iteration <= 1000 && "
        "!unused_tt_move_stats && !unused_final_entry_stats");
    // 外部パラメータパスは保存せず、main threadの実効値を格納する。
    for (auto& value : search::detail::tl_pt_values) {
      Field(io, value, 4);
    }
    for (const auto& metadata : search::kDfpnParameterMetadata) {
      auto& value = search::detail::tl_dfpn_plus_parameters.*(metadata.member);
      Field(io, value, 4);
    }
    io.Require(search::IsSafePtValues(search::detail::tl_pt_values) &&
                   search::IsSafeDfpnPlusParameters(search::detail::tl_dfpn_plus_parameters),
               "search::IsSafePtValues(search::detail::tl_pt_values) && "
               "search::IsSafeDfpnPlusParameters(search::detail::tl_dfpn_plus_parameters)");
    // 保存した予算値が現在の意味と一致しない版では拒否する。
    // 先頭3値は Shorten の slice 上限と共有し、残りは旧 PvProbeRetryConfig の既定値と path_seed の互換照合値。
    constexpr std::array<std::uint64_t, 11> kBudgets = {search::kShortenSliceCandidateMs,
                                                        search::kPvProbeLimit,
                                                        search::kPvProbeLimit,
                                                        500,
                                                        1000000,
                                                        1000000,
                                                        14500,
                                                        3,
                                                        256,
                                                        256,
                                                        334334};
    for (const auto value : kBudgets) {
      io.Require(io.Integer(value) == value, "io.Integer(value) == value");
    }
  }
  /// regular/repetition の全論理 slot だけを hash 化する（nodes/core/frame は含めず、失敗時は 0）。
  static std::uint64_t TableDigest(tt::TranspositionTable& table, std::uint64_t max_bytes = kMaxBytes) {
    FixtureIo io{nullptr, nullptr, max_bytes};
    Table(io, table);
    return io.Good() ? io.Hash() : 0;
  }
  /// TT・RootMoves・根 frame・core・nodes を hash 化する（時計は含めない）。
  /// 失敗時は 0 を返し、failure が非 null なら最初の失敗区間を返す。
  static std::uint64_t Digest(KomoringHeights& engine,
                              const Node& root,
                              std::string* failure = nullptr,
                              std::uint64_t max_bytes = kMaxBytes) {
    FixtureIo io{nullptr, nullptr, max_bytes};
    Table(io, engine);
    if (!io.Good() && failure) {
      *failure = "table: " + io.Failure();
    }
    Moves(io, engine.GetRootMoves());
    if (!io.Good() && failure && failure->empty()) {
      *failure = "root moves: " + io.Failure();
    }
    Frame(io, engine.FrontCore(), root);
    if (!io.Good() && failure && failure->empty()) {
      *failure = "frame: " + io.Failure();
    }
    Core(io, engine.FrontCore());
    if (!io.Good() && failure && failure->empty()) {
      *failure = "core: " + io.Failure();
    }
    Nodes(io, engine);
    if (!io.Good() && failure && failure->empty()) {
      *failure = "nodes: " + io.Failure();
    }
    return io.Good() ? io.Hash() : 0;
  }
  /// 復元した状態のうち、`Table()` が読むときに照合する記録を除いた分の hash。読取り側の `CanonicalHash()` と比べる。
  static std::uint64_t RestoredDigest(KomoringHeights& engine, const Node& root) {
    FixtureIo io{nullptr};
    Table(io, engine.Tt(), /*with_records=*/false);
    Moves(io, engine.GetRootMoves());
    Frame(io, engine.FrontCore(), root);
    Core(io, engine.FrontCore());
    Nodes(io, engine);
    return io.Good() ? io.CanonicalHash() : 0;
  }
  /// post_digest・nodes・stop_reason の JSON 断片を返す（単独の JSON 文書ではない）。
  /// digest_out が非 null なら同じ post_digest 値を返す。
  static std::string ResultState(KomoringHeights& engine,
                                 const Node& node,
                                 std::uint64_t max_bytes = kMaxBytes,
                                 std::uint64_t* digest_out = nullptr) {
    const auto digest = Digest(engine, node, nullptr, max_bytes);
    if (digest_out) {
      *digest_out = digest;
    }
    return ",\"post_digest\":" + std::to_string(digest) + ",\"nodes\":" + std::to_string(engine.Monitor().NodeCount()) +
           ",\"stop_reason\":" + std::to_string(engine.Monitor().StopReason());
  }
  /// capture 境界を新規ファイルへ保存する（既存ファイルは置換せず、path.partial と hard link で排他公開する）。
  /// v2 (kPostVersion) では実探索スレッドで直列化した frozen_options と frozen_monitor が必須。
  /// error は非 null とし、失敗時は path.partial が残る場合がある。
  // p99 しきい値導入時点で超過している既存関数 (params=11)。分割は行わない。
  // NOLINTNEXTLINE(readability-function-size)
  static bool Save(const std::string& path,
                   KomoringHeights& engine,
                   const Node& node,
                   MateLen max_len,
                   std::string* error,
                   std::uint32_t version = kVersion,
                   std::uint64_t pre_construction_elapsed_ms = 0,
                   std::uint64_t final_elapsed_ms = 0,
                   std::uint32_t final_plies = 0,
                   const std::string* frozen_options = nullptr,
                   const std::string* frozen_monitor = nullptr) {
    if (std::string{KH_PV_SOURCE_SHA}.size() != 64) {
      *error = "build provenance missing: the binary lacks its PV source SHA";
      return false;
    }
    if (engine.Tt().PvIntegrityFailed() || !Supported(engine, node, version) ||
        (version == kPostVersion && engine.Monitor().StopReason() != 0)) {
      *error = "unsupported capture boundary/history/options";
      return false;
    }
    const auto table_bytes = sizeof(RegularRecord) * engine.Tt().GetRegularTable().Capacity() +
                             sizeof(RepetitionRecord) * engine.Tt().GetRepetitionTable().Capacity();
    if (table_bytes > MaxBytes(version) - 1024 * 1024) {
      *error = "logical table exceeds bounded fixture capacity";
      return false;
    }
    std::ostringstream monitor_state;
    if (version == kPostVersion) {
      if (!frozen_monitor || frozen_monitor->size() > 4096 || frozen_monitor->size() < 20) {
        *error = "missing frozen final monitor";
        return false;
      }
      monitor_state.str(*frozen_monitor);
      std::istringstream frozen_input{*frozen_monitor};
      FixtureIo frozen_header{nullptr, &frozen_input};
      const auto elapsed = frozen_header.Integer(0);
      frozen_header.Integer(0);
      const auto reason = frozen_header.Integer(0, 4);
      if (!frozen_header.Good() || elapsed != final_elapsed_ms || reason != 0) {
        *error = "inconsistent frozen final clock or stop";
        return false;
      }
    } else {
      FixtureIo monitor_save{&monitor_state};
      Monitor(monitor_save, engine.Monitor(), version);
      if (!monitor_save.Good()) {
        *error = "unsupported monitor state: " + monitor_save.Failure();
        return false;
      }
    }
    const auto restore_monitor = Defer{[&] {
      std::istringstream input{monitor_state.str()};
      FixtureIo restore{nullptr, &input};
      if (version != kPostVersion) {
        Monitor(restore, engine.Monitor(), version);
      }
    }};
    // 元のroot frameに一時Nodeへの参照を残さず、digest用の安定したrootを用意する。
    Position root_position;
    StateInfo root_state;
    FixtureHistory history;
    if (version == kHistoryVersion) {
      if (!history.Reconstruct(engine.GetFixtureRoot().history_sfen, engine.GetFixtureRoot().history_moves) ||
          history.PositionRef().sfen(history.PositionRef().game_ply()) != engine.GetFixtureRoot().sfen) {
        *error = "invalid capture history";
        return false;
      }
    } else {
      root_position.set(engine.GetFixtureRoot().sfen, &root_state, nullptr);
    }
    auto root_owner =
        std::make_unique<Node>(version == kHistoryVersion ? history.PositionRef() : root_position, node.RootNodeType());
    Node& root = *root_owner;
    const auto digest = Digest(engine, root, error, MaxBytes(version));
    if (!digest) {
      *error = "unsupported state: " + *error;
      return false;
    }
    // 排他的に作成したdirectory内で書き、hard linkで既存fileを置換せず公開する。
    std::error_code ec;
    if (std::filesystem::exists(path, ec) || ec || !std::filesystem::create_directory(path + ".partial", ec) || ec) {
      *error = "destination exists or cannot reserve temporary directory";
      return false;
    }
    const std::string temporary = path + ".partial/payload";
    std::ofstream output(temporary, std::ios::binary | std::ios::out);
    if (!output) {
      *error = "cannot create fixture";
      return false;
    }
    FixtureIo header{&output};
    header.Integer(0x3156525053484bULL);
    header.Integer(version, 4);
    header.Integer(0);
    header.Integer(0);
    FixtureIo io{&output, nullptr, MaxBytes(version)};
    io.String(Layout(version));
    io.String(KH_PV_SOURCE_SHA, 64);
    // 旧ABI tagの予約欄。保存形式を保つため長さ0で書き、読取り側は値を検査しない。
    io.String({}, 64);
    io.String(PvBuildInfo());
    if (version == kPostVersion) {
      // 呼出し元USI threadでなく、実探索main threadの実効値を保存する。
      io.Require(frozen_options != nullptr && frozen_options->size() <= 4096,
                 "frozen_options != nullptr && frozen_options->size() <= 4096");
      if (frozen_options) {
        for (const unsigned char byte : *frozen_options) {
          io.Integer(byte, 1);
        }
      }
    } else {
      auto option = engine.Option();
      Options(io, option, version);
    }
    if (version == kPostVersion) {
      io.Require(pre_construction_elapsed_ms <= final_elapsed_ms && final_elapsed_ms < 86400000 && final_plies > 0 &&
                     final_plies <= kMaxDepthFromRoot,
                 "pre_construction_elapsed_ms <= final_elapsed_ms && final_elapsed_ms < 86400000 && final_plies > 0 && "
                 "final_plies <= kMaxDepthFromRoot");
      io.Integer(pre_construction_elapsed_ms);
      io.Integer(final_elapsed_ms);
      io.Integer(final_plies, 4);
    }
    io.String(engine.GetFixtureRoot().sfen, 256);
    if (version == kHistoryVersion) {
      io.String(engine.GetFixtureRoot().history_sfen, 256);
      io.Integer(engine.GetFixtureRoot().history_moves.size(), 4);
      for (const auto move : engine.GetFixtureRoot().history_moves) {
        io.Integer(move, 4);
      }
    }
    io.Integer(static_cast<unsigned>(node.RootNodeType()), 1);
    io.Integer(node.MovesFromStart().empty() ? 0U : static_cast<unsigned>(node.MovesFromStart().front()), 4);
    io.Integer(max_len.Len(), 4);
    io.Integer(node.BoardKey());
    io.Integer(node.GetPathKey());
    io.Integer(node.OrHand(), 4);
    io.Integer(node.AndHand(), 4);
    io.Integer(node.GetDepth(), 4);
    io.Integer(node.OrColor(), 1);
    io.Integer(digest);
    Table(io, engine);
    Moves(io, engine.GetRootMoves());
    Frame(io, engine.FrontCore(), root);
    Core(io, engine.FrontCore());
    Nodes(io, engine);
    io.String(monitor_state.str(), 4096, false);
    output.flush();
    const auto size = io.Size();
    const auto hash = io.Hash();
    output.seekp(12);
    FixtureIo final_header{&output};
    final_header.Integer(size);
    final_header.Integer(hash);
    output.close();
    if (!io.Good() || !output || !final_header.Good()) {
      *error = "fixture write failed: " + WriteFailure(io, output, final_header);
      return false;
    }
    std::filesystem::create_hard_link(temporary, path, ec);
    if (ec) {
      *error = "fixture publish failed";
      return false;
    }
    std::filesystem::remove(temporary, ec);
    std::filesystem::remove(path + ".partial", ec);
    *error = "bytes=" + std::to_string(size + 28) + " hash=" + std::to_string(hash) +
             " state_digest=" + std::to_string(digest);
    return true;
  }
  static std::string WriteFailure(const FixtureIo& io, const std::ofstream& output, const FixtureIo& header) {
    return !io.Good()       ? io.Failure()
           : !output        ? std::string{"output stream error after payload"}
           : !header.Good() ? "header: " + header.Failure()
                            : std::string{"unknown"};
  }
  /// v6 fixtureの探索条件と終了時の記録。TTは別に復元する。
  struct TerminalInfo {
    std::string ending;  ///< proven・timeout・nomate・notimplemented
    std::string root_sfen;
    std::string source_sha;
    NodeType root_type{NodeType::kOrNode};
    std::uint64_t hash_mb{};  ///< 保存時の USI_Hash（復元先も同じ値が必要）
    std::uint64_t threads{};
    std::uint64_t pv_interval_ms{};
    std::uint64_t nodes{};
    std::uint64_t elapsed_ms{};
    std::uint64_t stop_reason{};
    std::uint64_t file_bytes{};  ///< header込みのfile長
    /// 終了時のroot候補・PV・結果。rootと探索中の子はTTに残らないことがあるため別に持つ。
    search::RootMoves root_moves;
  };
  /// v6 の header 以外の論理 payload を処理する（読取り時は info と table を書き換える）。
  static void Terminal(FixtureIo& io,
                       TerminalInfo& info,
                       tt::TranspositionTable& table,
                       const std::string& source_sha) {
    io.Require(io.String(Layout(kTerminalVersion)) == Layout(kTerminalVersion),
               "io.String(Layout(kTerminalVersion)) == Layout(kTerminalVersion)");
    info.source_sha = io.String(source_sha, 64);
    io.Require(info.source_sha.size() == 64, "info.source_sha.size() == 64");
    const auto build = io.String(PvBuildInfo());
    info.ending = io.String(info.ending, 32);
    io.Require(info.ending == "proven" || info.ending == "timeout" || info.ending == "nomate" ||
                   info.ending == "notimplemented",
               "info.ending == \"proven\" || info.ending == \"timeout\" || info.ending == \"nomate\" || info.ending == "
               "\"notimplemented\"");
    info.root_sfen = io.String(info.root_sfen, 256);
    const auto type = io.Integer(static_cast<unsigned>(info.root_type), 1);
    io.Require(type <= 1, "type <= 1");
    info.root_type = static_cast<NodeType>(type);
    info.hash_mb = io.Integer(info.hash_mb);
    info.threads = io.Integer(info.threads);
    info.pv_interval_ms = io.Integer(info.pv_interval_ms);
    info.nodes = io.Integer(info.nodes);
    info.elapsed_ms = io.Integer(info.elapsed_ms);
    info.stop_reason = io.Integer(info.stop_reason, 4);
    static_cast<void>(build);
    Table(io, table);
    Moves(io, info.root_moves);
  }
  /// 探索終了時の TT を v6 fixture として新規ファイルへ保存する（既存ファイルは置換しない）。
  /// worker 停止済みの engine で呼び、ending は proven・timeout・nomate・notimplemented を渡す。
  /// message は非 null とし、source_sha が 64 文字でない場合は保存を拒否する。
  static bool SaveTerminal(const std::string& path,
                           KomoringHeights& engine,
                           const std::string& ending,
                           std::string* message,
                           const std::string& source_sha = KH_PV_SOURCE_SHA) {
    if (source_sha.size() != 64) {
      *message = "build provenance missing: the binary lacks its PV source SHA";
      return false;
    }
    if (engine.Tt().PvIntegrityFailed() || !engine.HasMonitor()) {
      *message = "tt integrity failed or search state missing";
      return false;
    }
    const auto table_bytes = sizeof(RegularRecord) * engine.Tt().GetRegularTable().Capacity() +
                             sizeof(RepetitionRecord) * engine.Tt().GetRepetitionTable().Capacity();
    if (table_bytes > kExtendedMaxBytes - 1024 * 1024) {
      *message = "logical table exceeds bounded fixture capacity";
      return false;
    }
    TerminalInfo info;
    info.ending = ending;
    info.root_sfen = engine.GetFixtureRoot().sfen;
    info.root_type = engine.GetFixtureRoot().type;
    info.hash_mb = engine.Option().hash_mb;
    info.threads = engine.Option().threads;
    info.pv_interval_ms = engine.Option().pv_interval_ms;
    info.nodes = engine.Monitor().NodeCount();
    info.elapsed_ms = static_cast<std::uint64_t>(std::max<TimePoint>(0, engine.Monitor().ElapsedMs()));
    info.stop_reason = engine.Monitor().StopReason();
    info.root_moves = engine.GetRootMoves();
    std::error_code ec;
    if (std::filesystem::exists(path, ec) || ec || !std::filesystem::create_directory(path + ".partial", ec) || ec) {
      *message = "destination exists or cannot reserve temporary directory";
      return false;
    }
    const std::string temporary = path + ".partial/payload";
    std::ofstream output(temporary, std::ios::binary | std::ios::out);
    if (!output) {
      *message = "cannot create fixture";
      return false;
    }
    FixtureIo header{&output};
    header.Integer(0x3156525053484bULL);
    header.Integer(kTerminalVersion, 4);
    header.Integer(0);
    header.Integer(0);
    FixtureIo io{&output, nullptr, kExtendedMaxBytes};
    Terminal(io, info, engine.Tt(), source_sha);
    output.flush();
    const auto size = io.Size();
    const auto hash = io.Hash();
    output.seekp(12);
    FixtureIo final_header{&output};
    final_header.Integer(size);
    final_header.Integer(hash);
    output.close();
    if (!io.Good() || !output || !final_header.Good()) {
      *message = "fixture write failed: " + WriteFailure(io, output, final_header) + " (partial directory left at " +
                 path + ".partial)";
      return false;
    }
    std::filesystem::create_hard_link(temporary, path, ec);
    if (ec) {
      *message = "fixture publish failed (partial directory left at " + path + ".partial)";
      return false;
    }
    std::filesystem::remove(temporary, ec);
    std::filesystem::remove(path + ".partial", ec);
    *message = "path=" + path + " bytes=" + std::to_string(size + 28) + " hash=" + std::to_string(hash);
    return true;
  }
  /// v6 fixture を検査し、table へ TT を復元する（保存時と同じ USI_Hash で isready 済みとし、失敗時は Clear する）。
  /// info と error は非 null とする。
  static bool LoadTerminal(const std::string& path,
                           tt::TranspositionTable& table,
                           TerminalInfo* info,
                           std::string* error) {
    std::ifstream input(path, std::ios::binary);
    std::uint64_t payload_size = 0;
    std::uint32_t version = 0;
    if (!input) {
      *error = "cannot open fixture";
      return false;
    }
    if (!VerifyFile(input, &payload_size, error, &version)) {
      return false;
    }
    if (version != kTerminalVersion) {
      *error = "not a terminal (v6) fixture: version=" + std::to_string(version) + "; use pv_replay";
      return false;
    }
    // 容量不一致はTable内の検査でも検出するが、先に読む記録で原因を示す。
    TerminalInfo loaded;
    {
      std::ifstream peek(path, std::ios::binary);
      peek.seekg(28);
      FixtureIo meta{nullptr, &peek, payload_size};
      meta.String({});
      meta.String({}, 64);
      meta.String({});
      meta.String({}, 32);
      meta.String({}, 256);
      meta.Integer(0, 1);
      const auto hash_mb = meta.Integer(0);
      if (!meta.Good()) {
        *error = "corrupt terminal fixture header";
        return false;
      }
      loaded.hash_mb = hash_mb;
    }
    const auto saved_hash_mb = loaded.hash_mb;
    FixtureIo io{nullptr, &input, payload_size};
    Terminal(io, loaded, table, std::string(64, '0'));
    if (!io.Good() || io.Size() != payload_size) {
      table.Clear();
      table.AdoptRestoredEntries();
      *error = "terminal fixture restore failed: " +
               (io.Good() ? "trailing bytes after payload at byte " + std::to_string(io.Size()) : io.Failure()) +
               "; USI_Hash must equal saved hash_mb=" + std::to_string(saved_hash_mb) +
               " and isready must precede tt_load";
      return false;
    }
    table.AdoptRestoredEntries();
    loaded.file_bytes = payload_size + 28;
    *info = std::move(loaded);
    return true;
  }
  /// header・版・長さ・payload の FNV-1a を検査する（復元や source 照合はせず、破損検出であり認証ではない）。
  /// binary stream を先頭から読み、成功時は payload 先頭（28 byte）へ戻す。
  /// size と error は非 null とし、file_version は非 null のときだけ版を返す。
  static bool VerifyFile(std::ifstream& input,
                         std::uint64_t* size,
                         std::string* error,
                         std::uint32_t* file_version = nullptr) {
    FixtureIo header{nullptr, &input, 28};
    const auto magic = header.Integer(0);
    const auto version = header.Integer(0, 4);
    *size = header.Integer(0);
    const auto expected = header.Integer(0);
    if (!header.Good() || magic != 0x3156525053484bULL || MaxBytes(version) == 0 || *size > MaxBytes(version)) {
      *error = "invalid magic/version/size";
      return false;
    }
    input.seekg(0, std::ios::end);
    if (input.tellg() != static_cast<std::streamoff>(*size + 28)) {
      *error = "truncated or trailing fixture";
      return false;
    }
    input.seekg(28);
    std::uint64_t hash = 14695981039346656037ULL;
    std::array<char, 65536> buffer{};
    std::uint64_t remaining = *size;
    while (remaining > 0) {
      const auto length = std::min<std::uint64_t>(remaining, buffer.size());
      input.read(buffer.data(), length);
      if (!input) {
        *error = "fixture read failed";
        return false;
      }
      for (std::size_t i = 0; i < length; ++i) {
        hash = (hash ^ static_cast<unsigned char>(buffer[i])) * 1099511628211ULL;
      }
      remaining -= length;
    }
    if (hash != expected) {
      *error = "fixture checksum mismatch";
      return false;
    }
    input.seekg(28);
    if (file_version) {
      *file_version = static_cast<std::uint32_t>(version);
    }
    return true;
  }
};
}  // namespace komori::diagnostic
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,cppcoreguidelines-pro-bounds-constant-array-index)
#endif  // KOMORI_SEARCH_ENGINE_PV_FIXTURE_HPP_

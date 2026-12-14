#ifndef KOMORI_SEARCH_PV_CERTIFICATE_VIRTUAL_PROOF_LEDGER_HPP_
#define KOMORI_SEARCH_PV_CERTIFICATE_VIRTUAL_PROOF_LEDGER_HPP_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include "komori/search/pv/budget/memory_budget.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/certificate/interposition_certificate.hpp"
#include "komori/tt/transposition_table.hpp"

namespace komori::search {

/// 完成時に観測した非終端Vの依存。観測値C_Hは探索由来Hであり、比較時の子Rとは別。
class PvVirtualProofLedger {
  // map/string/vectorの保持capacityだけを確保時に同じlive ownerへ課金する。
  // 先に宣言してcontainer解放後に返却する。証明payloadは既存MakePvMemoryOwnedの所有会計へ委ねる。
  struct MetadataMemory {
    const std::shared_ptr<PvMemoryBudget> owner{PvMemoryBudget::Current()};
    std::uint64_t bytes{};
    MetadataMemory() = default;
    MetadataMemory(const MetadataMemory&) = delete;
    MetadataMemory& operator=(const MetadataMemory&) = delete;
    ~MetadataMemory() {
      if (owner) {
        owner->Release(bytes);
      }
    }
    bool CanReserve(std::uint64_t cost) const { return !owner || owner->CanReserve(cost); }
    bool Reserve(std::uint64_t cost) {
      if (owner && !owner->Reserve(cost)) {
        return false;
      }
      bytes += cost;
      return true;
    }
  } metadata_memory_;

 public:
  PvVirtualProofLedger() = default;
  PvVirtualProofLedger(const PvVirtualProofLedger&) = delete;
  PvVirtualProofLedger& operator=(const PvVirtualProofLedger&) = delete;
  static constexpr std::uint64_t kByteLimit = 96ULL * 1024 * 1024;
  // kCalls: 補正局面を読む呼出の台帳全体の上限。必要Vの打合1つにnativeと補正の2回までかかる。
  // 8では隣接マスへの打合が10行ほど並ぶ一段で後半の行のVが欠け、除外を証明できなかった。
  // 総量はPvWorkBudgetの virtual_total_nodes
  // とkByteLimitで別に抑えるので、上限を上げても1台帳の仕事量の上限は変わらない。
  static constexpr std::uint64_t kCalls = 24, kHandAdjustedCalls = 128;
  // kFarRules: 形だけの無効合の捕獲直後局面でnative Rを組む回数の台帳全体の上限。
  // 証明は経路に結び付くので、上限がないと同じ捕獲局面のRを経路ごとに組み直す(714で759回)。
  // 984の一段は4行で足りる。TT共有後も無制限は714で8回より遅いので上限を残す。
  // 1マスへの打合は駒種ごとに組むので一段で最大7回かかる。8では2段目の打合のRが欠けた。
  static constexpr std::uint64_t kFarRules = 16;
  std::uint64_t RemainingTotalNodes() const {
    const auto total = PvWorkBudget::Get(PvLimit::kVirtualTotalNodes);
    return total - std::min(total, nodes);
  }
  bool NodesExhausted() const { return RemainingTotalNodes() == 0; }
  std::uint64_t NextNodeLimit() const {
    return std::min(PvWorkBudget::Get(PvLimit::kVirtualNodes), RemainingTotalNodes());
  }
  std::uint64_t AvailableReads(std::uint64_t outer_reads) const {
    return std::min({std::uint64_t{131072}, outer_reads,
                     (kByteLimit - std::min(kByteLimit, bytes)) / PvWorkBudget::kBytesPerActualNode});
  }
  struct Request {
    PvWitnessContext parent{}, native{}, adjusted{};
    Move drop{MOVE_NONE}, capture{MOVE_NONE};
    MateLen observed_cap{MateLen::Zero()};
    PvNodePtr<const PvProofCertificateNode> native_proof, adjusted_proof;
    std::shared_ptr<const PvRuleProofNode> adjusted_rule_proof{};
    std::shared_ptr<const PvHandAdjustedActualProof> hand_adjusted_proof{};
    // native_proofを根に持つ完成R。除外判定の捕獲枝上界だけに使い、Vには使わない。
    std::shared_ptr<const PvRuleProofNode> native_rule_proof{};
    bool hand_adjusted_tried{}, native_rule_tried{};
    std::string parent_sfen, native_sfen, adjusted_sfen;
    std::vector<Move> history;
    std::uint64_t references{1}, proof_bytes{}, required_uses{};
    MateLen actual_cap_min{MateLen::MaxLen()}, actual_cap_max{MateLen::Zero()};
    bool printed{}, tried{};
    // Cは現在の比較上界。観測Hより大きいVも有効な証明だが、短い比較の除外根拠には使わない。
    MateLen attempted_adjusted_cap{MateLen::MaxLen()};
    MateLen AdjustedUpper() const {
      return hand_adjusted_proof   ? hand_adjusted_proof->projection.update.len
             : adjusted_rule_proof ? adjusted_rule_proof->rule_upper
             : adjusted_proof      ? adjusted_proof->Update().len
                                   : MateLen::MaxLen();
    }
    bool NeedsAdjustedProof(MateLen cap) const {
      return (!adjusted_proof && !hand_adjusted_proof) || AdjustedUpper() > cap;
    }
    bool CanAcquireAdjustedProof(MateLen cap) const {
      return NeedsAdjustedProof(cap) && (!tried || cap < attempted_adjusted_cap);
    }
    const char* reason{"not_attempted"};
  };
  struct CaptureFrame {
    Move drop{MOVE_NONE};
    std::string sfen;
    std::vector<Move> history, moves;
  };
  // 各allocationへ独立に管理領域と丸めを持たせる。metadata が実確保量を覆うのは検査する包絡の範囲だけで、
  // allocator、STL、build 種別を変えたら allocator 会計の検査で再検証する。
  static constexpr std::uint64_t kMetadataAlignment = alignof(std::max_align_t);
  static constexpr std::uint64_t kAllocatorEnvelope = 4 * kMetadataAlignment;
  static constexpr std::uint64_t kMapNodeEnvelope = 8 * sizeof(void*);
  static constexpr std::uint64_t MetadataAllocationBytes(std::uint64_t payload) {
    if (!payload) {
      return 0;
    }
    const auto extra = kAllocatorEnvelope + kMetadataAlignment - 1;
    if (payload > kByteLimit - extra) {
      return kByteLimit + 1;  // 大きすぎる保持量は丸めoverflowせず既存台帳上限で拒否する。
    }
    return (payload + extra) / kMetadataAlignment * kMetadataAlignment;
  }
  template <typename Value>
  static constexpr std::uint64_t MapNodeMetadataBytes() {
    using Entry = std::pair<const PvWitnessContext, Value>;
    static_assert(alignof(Entry) <= kMetadataAlignment, "over-aligned ledger node needs a new accounting policy");
    return MetadataAllocationBytes(sizeof(Entry) + kMapNodeEnvelope);
  }
  static constexpr std::uint64_t SourceMetadataBytes() {
    return MapNodeMetadataBytes<PvNodePtr<const PvProofCertificateNode>>();
  }
  static std::uint64_t CaptureMetadataBytes(const CaptureFrame& frame) {
    return MapNodeMetadataBytes<CaptureFrame>() + MetadataAllocationBytes(frame.sfen.capacity() + 1) +
           MetadataAllocationBytes(frame.history.capacity() * sizeof(Move)) +
           MetadataAllocationBytes(frame.moves.capacity() * sizeof(Move));
  }
  static std::uint64_t RequestMetadataBytes(const Request& request) {
    return MapNodeMetadataBytes<Request>() + MetadataAllocationBytes(request.parent_sfen.capacity() + 1) +
           MetadataAllocationBytes(request.native_sfen.capacity() + 1) +
           MetadataAllocationBytes(request.adjusted_sfen.capacity() + 1) +
           MetadataAllocationBytes(request.history.capacity() * sizeof(Move));
  }
  std::map<PvWitnessContext, CaptureFrame> capture_frames;
  std::uint64_t capture_hits{}, capture_misses{};
  // 同じ実履歴の合法王手捕獲だけを保存する。H/R証明や選択手の優先順は保存しない。
  template <typename ConsumeFn>
  std::optional<std::vector<Move>> CaptureMoves(Node& n, Move drop, const ConsumeFn& consume) {
    if (!consume()) {
      return std::nullopt;
    }
    const auto context = detail::InterpositionProofContext(n);
    const auto found = capture_frames.find(context);
    if (found != capture_frames.end()) {
      const auto& frame = found->second;
      if (frame.drop != drop || frame.sfen != n.Pos().sfen() || frame.history.size() != n.MovesFromStart().size() ||
          !std::equal(frame.history.begin(), frame.history.end(), n.MovesFromStart().begin())) {
        reason = "capture_context_conflict";
        return std::nullopt;
      }
      ++capture_hits;
      return frame.moves;
    }
    ++capture_misses;
    std::vector<Move> moves;
    for (const Move move : MoveList<LEGAL_ALL>{n.Pos()}) {
      if (!consume()) {
        return std::nullopt;
      }
      if (!is_drop(move) && to_sq(move) == to_sq(drop) && n.Pos().gives_check(move) &&
          !n.RepetitionStartOrInferiorAfter(move)) {
        moves.push_back(move);
      }
    }
    if (capture_frames.size() < kPvSmallTableCapacity && std::string_view{reason} == "ready") {
      CaptureFrame frame;
      frame.drop = drop;
      frame.sfen = n.Pos().sfen();
      frame.history.assign(n.MovesFromStart().begin(), n.MovesFromStart().end());
      frame.moves = moves;
      const auto cost = CaptureMetadataBytes(frame);
      // 任意cacheの不足は取得失敗へ変えない。保存できる分だけ既存台帳枠へ予約する。
      if (cost <= kByteLimit - bytes && metadata_memory_.CanReserve(cost) && ChargeMetadata(cost)) {
        capture_frames.emplace(context, std::move(frame));
      }
    }
    return moves;
  }
  std::map<PvWitnessContext, Request> requests;
  // 形だけの無効合の捕獲直後局面ごとのnative H/R。composition間で同じ局面を再取得しない。
  std::map<PvWitnessContext, Request> far_captures;
  // far captureのnative R組立てで経路をまたいで共有する、経路非依存の探索結果。証拠(H/R/batch)は共有せず、
  // 各経路で組み直して再検証する。leaf探索の私有TTは探索ヒントだけ、失敗記録は同じ局面・目標の再試行を省くだけ。
  std::unique_ptr<tt::TranspositionTable> far_leaf_table;
  std::map<std::tuple<Key, Hand, Hand, NodeType, int>, std::string> far_rule_failures;
  /// 組立て1回の費用を累計し、Rが付かなかった組立ては経路非依存の失敗として記録する。
  /// 記録済みの失敗は再試行しない(Rなしは主張なしで健全)。回数がkFarRulesを超えたら組まず、元の理由を返す。
  /// readは組立て理由を返す。
  template <typename Read>
  const char* BuildFarRule(const std::tuple<Key, Hand, Hand, NodeType, int>& key, const Request& request, Read&& read) {
    if (far_rule_failures.count(key) != 0) {
      return "far_rule_failed_shared";
    }
    if (far_rules++ >= kFarRules) {
      return request.reason;
    }
    const char* native_reason = read();
    if (!request.native_rule_proof && native_reason && std::string_view{native_reason} != "not_attempted" &&
        std::string_view{reason} == "ready") {
      far_rule_failures.emplace(key, native_reason);
    }
    return native_reason ? native_reason : reason;
  }
  static std::tuple<Key, Hand, Hand, NodeType, int> FarRuleKey(const PvWitnessContext& c, MateLen max_len) {
    return {c.board_key, c.or_hand, c.and_hand, c.type, static_cast<int>(max_len.Len())};
  }
  std::map<PvWitnessContext, PvNodePtr<const PvProofCertificateNode>> sources;
  std::uint64_t bytes{1024 * 1024}, peak_bytes{bytes};
  std::uint64_t calls{}, hand_adjusted_calls{}, nodes{}, ms{}, physical_reads{}, far_rules{};
  const char* reason{"ready"};

  bool Charge(std::uint64_t cost) {
    if (std::string_view{reason} != "ready") {
      return false;
    }
    if (cost > kByteLimit - bytes) {
      reason = "memory_cap";
      return false;
    }
    bytes += cost;
    peak_bytes = std::max(bytes, peak_bytes);
    return true;
  }

  std::uint64_t LiveMetadataBytes() const { return metadata_memory_.bytes; }

  /// 捕獲直後局面の要求を返す。新規なら保持量を予約して打合・捕獲・目標を記録し、insertedをtrueにする。
  /// 容量不足ならnullptr。
  Request* FarCapture(const PvWitnessContext& context, Move drop, Move capture, MateLen max_len, bool& inserted) {
    inserted = false;
    const auto found = far_captures.find(context);
    if (found != far_captures.end()) {
      return &found->second;
    }
    if (!ChargeMetadata(MapNodeMetadataBytes<Request>())) {
      return nullptr;
    }
    inserted = true;
    auto& request = far_captures.emplace(context, Request{}).first->second;
    request.native = context;
    request.drop = drop;
    request.capture = capture;
    request.observed_cap = max_len;
    return &request;
  }

 private:
  bool ChargeMetadata(std::uint64_t cost) {
    if (std::string_view{reason} != "ready") {
      return false;
    }
    if (cost > kByteLimit - bytes || !metadata_memory_.Reserve(cost)) {
      reason = "memory_cap";
      return false;
    }
    // local96MiBは従来の累積保持/work台帳のまま。proof用Chargeはliveへ二重加算しない。
    return Charge(cost);
  }

 public:
  /// ReadBoundedの完成戻り値だけを観測する。全実木をもう一度索引走査しない。
  ///
  /// `consume_many` はAND応手後の合法手列挙（k手）をまとめて課金する任意の経路。`consume` をk回呼ぶ場合と
  /// 成功/失敗・課金回数が同じであること（途中失敗では失敗までの回数だけ課金）。nullptrなら `consume` をk回呼ぶ。
  template <typename ConsumeFn>
  bool Observe(Node& n,
               const PvNodePtr<const PvProofCertificateNode>& actual,
               const ConsumeFn& consume,
               const std::function<bool(std::size_t)>* consume_many = nullptr) {
    if (!consume()) {
      return false;
    }
    if (std::string_view{reason} != "ready") {
      return true;  // 台帳容量はunknown。完成Hを無効化したり、容量を解除したりしない。
    }
    const auto context = detail::InterpositionProofContext(n);
    if (actual->Context() != context) {
      reason = "source_context";
      return false;
    }
    const auto source = sources.find(context);
    if (source == sources.end()) {
      if (!ChargeMetadata(SourceMetadataBytes())) {
        return true;
      }
      sources.emplace(context, actual);
    } else if (IsBetterProofUpdate(actual->Update(), source->second->Update())) {
      source->second = actual;
    }
    if (n.GetNodeType() != NodeType::kAndNode) {
      return true;
    }
    // 親局面のsfenは全辺で同じ。最初に必要になった辺で1回だけ作る。
    std::optional<std::string> parent_sfen;
    for (const auto& edge : actual->Children()) {
      if (!consume()) {
        return false;
      }
      PvInterpositionCandidateEvidence row;
      row.move = edge.first;
      detail::ObserveInterpositionGeometry(n, row);
      if (!detail::NeedsInterpositionVirtualProof(row)) {
        continue;
      }
      if (!parent_sfen) {
        parent_sfen = n.Pos().sfen();
      }
      const auto drop_scope = n.DoMoveScoped(row.move);
      Move capture = MOVE_NONE;
      PvNodePtr<const PvProofCertificateNode> native;
      // 同じ実木の完成捕獲を優先し、再探索より先に現在の手駒で戦略を再生する。
      // 合法手ごとの課金は絞り込みの純粋な判定より先に全て済ませる（途中失敗時の結果は逐次課金と同じ）。
      const MoveList<LEGAL_ALL> legal{n.Pos()};
      if (consume_many) {
        if (!(*consume_many)(legal.size())) {
          return false;
        }
      } else {
        for (std::size_t i = 0; i < legal.size(); ++i) {
          if (!consume()) {
            return false;
          }
        }
      }
      for (const Move move : legal) {
        if (is_drop(move) || to_sq(move) != to_sq(row.move) || !n.Pos().gives_check(move) ||
            n.RepetitionStartOrInferiorAfter(move)) {
          continue;
        }
        const auto candidate_native = move == edge.second->Selected() && edge.second->Children().size() == 1
                                          ? edge.second->Children().front().second
                                          : nullptr;
        if (capture == MOVE_NONE || candidate_native) {
          capture = move;
          native = candidate_native;
        }
      }
      if (capture == MOVE_NONE) {
        continue;
      }
      const auto capture_scope = n.DoMoveScoped(capture);
      Request request;
      request.parent = context;
      request.native = detail::InterpositionProofContext(n);
      request.drop = row.move;
      request.capture = capture;
      request.native_proof = native;
      request.observed_cap = edge.second->Update().len + 1;
      const PieceType piece = move_dropped_piece(row.move);
      {
        n.Pos().steal_hand(piece);
        const auto restore = Defer([&] { n.Pos().give_hand(piece); });
        request.adjusted = detail::InterpositionProofContext(n);
        // V0は既存の終端経路で足りる。ここには非終端か、実capture証明不足だけを残す。
        if (native && native->Update().len == MateLen::Zero() && MoveList<LEGAL_ALL>{n.Pos()}.size() == 0) {
          continue;
        }
      }
      const auto found = requests.find(request.adjusted);
      if (found != requests.end()) {
        const auto& history = n.MovesFromStart();
        if (found->second.native != request.native || found->second.drop != request.drop ||
            found->second.capture != request.capture || found->second.history.size() != history.size() ||
            !std::equal(found->second.history.begin(), found->second.history.end(), history.begin())) {
          reason = "request_context_conflict";
          return false;
        }
        ++found->second.references;
        found->second.observed_cap = std::max(found->second.observed_cap, request.observed_cap);
        continue;
      }
      // 同じ依存の再観測では保持payloadを確保しない。実履歴と捕獲の照合は上で維持する。
      request.parent_sfen = *parent_sfen;
      request.native_sfen = n.Pos().sfen();
      request.history.assign(n.MovesFromStart().begin(), n.MovesFromStart().end());
      {
        n.Pos().steal_hand(piece);
        const auto restore = Defer([&] { n.Pos().give_hand(piece); });
        request.adjusted_sfen = n.Pos().sfen();
      }
      const auto cost = RequestMetadataBytes(request);
      if (!ChargeMetadata(cost)) {
        return true;
      }
      requests.emplace(request.adjusted, std::move(request));
    }
    return true;
  }
};
}  // namespace komori::search

#endif  // KOMORI_SEARCH_PV_CERTIFICATE_VIRTUAL_PROOF_LEDGER_HPP_

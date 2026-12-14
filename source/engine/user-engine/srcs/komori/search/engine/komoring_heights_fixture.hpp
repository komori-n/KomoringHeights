#ifndef KOMORI_SEARCH_ENGINE_KOMORING_HEIGHTS_FIXTURE_HPP_
#define KOMORI_SEARCH_ENGINE_KOMORING_HEIGHTS_FIXTURE_HPP_

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

#include <search.h>

#include "komori/search/engine/pv_fixture.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/moves.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/typedefs.hpp"

namespace komori::search {
class KomoringHeights;

namespace detail {
/// fixture 用 SFEN として受理できるかを返す。盤面・持駒・手番・手数を検証する。
bool IsFixtureSfen(const std::string& sfen);

/// 構築できた PV の由来。`ConstructPv` の初期の完成 PV に何を使ったかで決まる。
inline const char* PvOriginName(bool fallback_seeded, bool repair_walk_seeded) {
  return repair_walk_seeded ? "repair_walk" : fallback_seeded ? "fallback" : "resolve_mate";
}

/// fixture 結果の JSON 文字列を作る。
std::string FormatFixtureResult(KomoringHeights& engine,
                                Node& node,
                                const std::optional<MovesFromRoot>& suffix,
                                PieceCount unused,
                                bool valid,
                                bool strict,
                                const std::string& origin,
                                std::uint64_t max_bytes = diagnostic::PvFixture::kMaxBytes,
                                const std::string& metadata = {},
                                TimePoint* result_state_ms = nullptr,
                                bool history_aware = false,
                                const std::function<bool()>& keep_running = {},
                                std::uint64_t* post_digest = nullptr);
}  // namespace detail
}  // namespace komori::search

#endif  // KOMORI_SEARCH_ENGINE_KOMORING_HEIGHTS_FIXTURE_HPP_

#ifndef KOMORI_SEARCH_ENGINE_SEARCH_REQUEST_HPP_
#define KOMORI_SEARCH_ENGINE_SEARCH_REQUEST_HPP_

#include <unordered_set>

#include "komori/shogi/typedefs.hpp"

namespace komori::search {

struct SearchRequest {
  // NOLINTBEGIN(misc-non-private-member-variables-in-classes)
  std::unordered_set<Move> excluded_moves{};
  // NOLINTEND(misc-non-private-member-variables-in-classes)
};

}  // namespace komori::search

#endif  // KOMORI_SEARCH_ENGINE_SEARCH_REQUEST_HPP_

#ifndef KOMORI_SEARCH_CONSTRUCT_PORT_NARROW_DEFENSE_FAILURE_LOG_HPP_
#define KOMORI_SEARCH_CONSTRUCT_PORT_NARROW_DEFENSE_FAILURE_LOG_HPP_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

#include "komori/shogi/typedefs.hpp"

namespace komori::search {

/// 僅差の最長応手の短詰み確認で、目標に届かなかった確認の記録。同じ局面・目標の重複確認を省く。
/// 上限打切りの記録は、同じかそれ以下の上限での再確認を省き、より大きい上限での再確認は許す。
/// 最後まで読み切って詰まなかった記録(`kExhaustive`)は、上限によらず省く。
class NarrowDefenseFailureLog {
 public:
  /// 上限によらず省く確認に残す上限。
  static constexpr std::uint64_t kExhaustive = std::numeric_limits<std::uint64_t>::max();

  /// 同じ局面・目標で、node_limit以下の上限の確認がすでに届かなかったか。
  bool Covers(Key board_key, Key path_key, int max_len, std::uint64_t node_limit) const {
    return std::any_of(records_.begin(), records_.end(), [&](const FailedCheck& r) {
      return r.board_key == board_key && r.path_key == path_key && r.max_len == max_len && node_limit <= r.node_limit;
    });
  }

  /// 届かなかった確認を記録する。同じ局面・目標の既存記録より上限が大きいときだけ更新する。
  void Record(Key board_key, Key path_key, int max_len, std::uint64_t node_limit) {
    for (auto& r : records_) {
      if (r.board_key == board_key && r.path_key == path_key && r.max_len == max_len) {
        r.node_limit = std::max(r.node_limit, node_limit);
        return;
      }
    }
    records_.push_back({board_key, path_key, max_len, node_limit});
  }

  std::size_t Size() const { return records_.size(); }

 private:
  struct FailedCheck {
    Key board_key;
    Key path_key;
    int max_len;
    std::uint64_t node_limit;
  };
  std::vector<FailedCheck> records_;
};

}  // namespace komori::search

#endif  // KOMORI_SEARCH_CONSTRUCT_PORT_NARROW_DEFENSE_FAILURE_LOG_HPP_

#ifndef KOMORI_SEARCH_CORE_BUSY_TABLE_HPP_
#define KOMORI_SEARCH_CORE_BUSY_TABLE_HPP_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

#include "komori/shogi/typedefs.hpp"

namespace komori::search {

/// 他スレッドが探索中の子局面を共有するヒューリスティック用テーブル。
/// 盤面キーをカウンタ配列へ丸めて保持し、衝突しても正しさに影響せず選択順序だけが変わる。
/// スレッド数が 1 のときは常に無効で、Threads=1 の動作は変わらない。
class BusyTable {
 public:
  static constexpr std::size_t kSize = std::size_t{1} << 16;

  /// `table` が nullptr または無効なら何もしない RAII ガード。
  class Guard {
   public:
    Guard(BusyTable* table, Key key) : table_{table != nullptr && table->Enabled() ? table : nullptr}, key_{key} {
      if (table_ != nullptr) {
        table_->Enter(key_);
      }
    }
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
    ~Guard() {
      if (table_ != nullptr) {
        table_->Leave(key_);
      }
    }

   private:
    BusyTable* table_;
    Key key_;
  };

  /// テーブルを空にし、`num_threads >= 2` のときだけ有効にする。
  void Reset(std::uint32_t num_threads) {
    for (std::size_t i = 0; i < kSize; ++i) {
      table_[i].store(0, std::memory_order_relaxed);
    }
    enabled_.store(num_threads > 1, std::memory_order_relaxed);
  }
  bool Enabled() const { return enabled_.load(std::memory_order_relaxed); }

  bool IsBusy(Key key) const { return Slot(key).load(std::memory_order_relaxed) > 0; }

 private:
  void Enter(Key key) { Slot(key).fetch_add(1, std::memory_order_relaxed); }
  void Leave(Key key) { Slot(key).fetch_sub(1, std::memory_order_relaxed); }

  const std::atomic<std::uint8_t>& Slot(Key key) const { return table_[Index(key)]; }
  std::atomic<std::uint8_t>& Slot(Key key) { return table_[Index(key)]; }
  static std::size_t Index(Key key) { return (static_cast<std::uint64_t>(key) * 0x9E3779B97F4A7C15ULL) >> 48; }

  std::unique_ptr<std::atomic<std::uint8_t>[]> table_{new std::atomic<std::uint8_t>[kSize]()};
  std::atomic<bool> enabled_{false};
};

}  // namespace komori::search

#endif  // KOMORI_SEARCH_CORE_BUSY_TABLE_HPP_

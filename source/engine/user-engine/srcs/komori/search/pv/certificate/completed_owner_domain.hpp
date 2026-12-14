#ifndef KOMORI_SEARCH_PV_CERTIFICATE_COMPLETED_OWNER_DOMAIN_HPP_
#define KOMORI_SEARCH_PV_CERTIFICATE_COMPLETED_OWNER_DOMAIN_HPP_
namespace komori::search {
/// R/virtualの追加active依存を持つreader内では、最小receipt経路を使用しない。
class PvRuleReplayActivity {
 public:
  PvRuleReplayActivity() { ++depth_; }
  ~PvRuleReplayActivity() { --depth_; }
  PvRuleReplayActivity(const PvRuleReplayActivity&) = delete;
  PvRuleReplayActivity& operator=(const PvRuleReplayActivity&) = delete;
  static bool Active() { return depth_ != 0; }

 private:
  static inline thread_local unsigned depth_{};
};
}  // namespace komori::search
#endif  // KOMORI_SEARCH_PV_CERTIFICATE_COMPLETED_OWNER_DOMAIN_HPP_

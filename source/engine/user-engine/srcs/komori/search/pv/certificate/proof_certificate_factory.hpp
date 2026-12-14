/**
 * @brief 通常producerが完成Hの証明nodeを発行する入口。実体はcanonical poolを持つsearch_core.cppにある。
 */
#ifndef KOMORI_SEARCH_PV_CERTIFICATE_PROOF_CERTIFICATE_FACTORY_HPP_
#define KOMORI_SEARCH_PV_CERTIFICATE_PROOF_CERTIFICATE_FACTORY_HPP_

#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "komori/search/pv/types/certificate.hpp"
#include "komori/search/pv/types/repair_state.hpp"
#include "komori/search/pv/types/request_and_value.hpp"

namespace komori::search {
// この翻訳単位の通常producerだけが、const Storageから発行したWを共有する。
// 汎用H入力とmutable aliasはheaderのsnapshot入口へ残す。
class PvProofCertificateFactory {
 public:
  using H = PvProofCertificateNode;
  using Edge = H::Edge;
  struct Children {
    explicit Children(NodeType type) : type{type} {}
    static Children Or(Edge edge) {
      Children value{NodeType::kOrNode};
      value.single = std::move(edge);
      return value;
    }
    static Children And(std::vector<Edge> edges) {
      Children value{NodeType::kAndNode};
      value.all = std::move(edges);
      return value;
    }
    bool Add(Edge edge) {
      if (type == NodeType::kOrNode) {
        if (single) {
          return false;
        }
        single = std::move(edge);
      } else {
        all.push_back(std::move(edge));
      }
      return true;
    }
    H::ChildView View() const {
      return type == NodeType::kOrNode ? (single ? H::ChildView{&*single, 1} : H::ChildView{})
                                       : H::ChildView{all.data(), all.size()};
    }
    NodeType type;
    std::optional<Edge> single;
    std::vector<Edge> all;
  };
  static PvNodePtr<const H> Build(const PvCompletedState& state,
                                  Children children,
                                  const PvNodePtr<const PvWitnessNode>& witness,
                                  std::uint64_t count);
};
}  // namespace komori::search

#endif  // KOMORI_SEARCH_PV_CERTIFICATE_PROOF_CERTIFICATE_FACTORY_HPP_

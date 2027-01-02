/*
    Stride is licensed under the terms of the GNU Affero General Public License
   version 3.

    Copyright (C) 2022-2026 Andres Cabrera
    All rights reserved.
*/

#ifndef SEQUENCERRESOLVER_HPP
#define SEQUENCERRESOLVER_HPP

#include "resolvercontext.hpp"
#include "stride/parser/declarationnode.h"
#include "stride/utils/astquery.h"

#include <map>
#include <set>
#include <string>
#include <vector>

namespace strd {

/**
 * Validates `sequencer` declarations and lowers them into standard Stride
 * entities, playback control reactions, and tick-domain burst loops.
 */
class SequencerResolver {
public:
  explicit SequencerResolver(ResolverContext &ctx) : m_ctx(ctx) {}

  void lowerSequencers();

private:
  struct TableInfo {
    std::string entityName;
    int size = 0;
    std::string elementType; // "Int", "Real", or ""
    bool valid = false;
  };

  struct SequencerUsage {
    bool done = false;
    bool time = false;
    bool nextDelay = false;
    bool timingError = false;
    bool maxTimingError = false;
    bool clockError = false;
    bool maxClockError = false;
    bool burstCount = false;
    bool burstOverflow = false;
  };

  int resolveIntOption(const ASTNode &node, int defaultVal,
                       const std::string &propName, const char *file, int line);
  bool resolveSwitchOption(const ASTNode &node, bool defaultVal);
  std::shared_ptr<DeclarationNode> resolveDomainDecl(const std::string &name);
  // The domain of a timer-backed sequencer without domain:, from its
  // timerDomain: or that property's default in the sequencer type
  std::shared_ptr<DeclarationNode>
  resolveTimerDomain(const std::shared_ptr<DeclarationNode> &decl);
  ASTNode resolveDomainRateExpr(const std::shared_ptr<DeclarationNode> &domDecl,
                                bool &isValidPositiveRate);
  TableInfo resolveTableInfo(const ASTNode &tableNode,
                             const std::string &seqName,
                             const std::string &synthName, const char *file,
                             int line,
                             std::vector<ASTNode> &extraDecls);

  void collectMemberUsage(const ASTNode &node, const std::string &seqName,
                          SequencerUsage &usage);
  ASTNode rewriteMemberAccesses(
      const ASTNode &node, const std::string &seqName,
      const std::vector<TableInfo> &paramTables, const char *file, int line);

  void lowerSingleSequencer(const std::shared_ptr<DeclarationNode> &decl,
                            std::vector<ASTNode> &newNodes);

  ResolverContext &m_ctx;
};

} // namespace strd

#endif // SEQUENCERRESOLVER_HPP

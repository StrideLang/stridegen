/*
    Stride is licensed under the terms of the GNU Affero General Public License
   version 3.

    Copyright (C) 2022-2026 Andres Cabrera
    All rights reserved.
*/

#ifndef STREAMEXPANDER_HPP
#define STREAMEXPANDER_HPP

#include "resolvercontext.hpp"
#include "stride/parser/declarationnode.h"
#include "stride/parser/entitynode.h"
#include "stride/parser/expressionnode.h"
#include "stride/parser/functionnode.h"
#include "stride/parser/streamnode.h"
#include "stride/utils/astquery.h"

#include <cstdint>
#include <utility>
#include <vector>

namespace strd {

class StreamExpander {
public:
  explicit StreamExpander(ResolverContext &ctx) : m_ctx(ctx) {}

  void expandValueRanges();
  void expandIndexedStreams();
  void expandParallel();
  void hoistNestedCalls();
  void resolveStreamSymbols();

private:
  std::vector<ASTNode> declareUnknownEntity(
      const std::shared_ptr<EntityNode> &entityNode, int size,
      const ScopeStack &localScope, const ASTNode &tree);
  std::vector<ASTNode> declareUnknownExpressionSymbols(
      const std::shared_ptr<ExpressionNode> &expr, int size,
      const ScopeStack &scopeStack, const ASTNode &tree);
  std::vector<ASTNode> declareUnknownFunctionSymbols(
      const std::shared_ptr<FunctionNode> &func, const ScopeStack &scopeStack,
      const ASTNode &tree);
  std::vector<ASTNode> declareUnknownStreamSymbols(
      const std::shared_ptr<StreamNode> &stream,
      const ASTNode &previousStreamMember, const ScopeStack &localScope,
      const ASTNode &tree);
  std::vector<ASTNode> expandSingleIndexedStream(
      const std::shared_ptr<StreamNode> &stream, const ScopeStack &scope,
      const ASTNode &tree,
      std::vector<std::pair<std::string, int64_t>> &newBundles);

  void expandParallelStream(const std::shared_ptr<StreamNode> &stream,
                            const ScopeStack &scopeStack, const ASTNode &tree);
  void expandStreamToSizes(const std::shared_ptr<StreamNode> &stream,
                           std::vector<int> &neededCopies, int previousOutSize,
                           const ScopeStack &scopeStack);
  ASTNode expandFunctionFromProperties(const std::shared_ptr<FunctionNode> &func,
                                       const ScopeStack &scopeStack,
                                       const ASTNode &tree);

  // Streams and signals that compute the calls nested in another stream
  struct Hoisted {
    std::vector<ASTNode> streams;
    std::vector<ASTNode> declarations;
  };
  void hoistInContainer(const ASTNode &container,
                        const std::shared_ptr<DeclarationNode> &owner,
                        const ScopeStack &scope);
  void hoistInStream(const std::shared_ptr<StreamNode> &stream,
                     const ScopeStack &scope, Hoisted &hoisted);
  // Hoists from the property values of the calls in a stream member
  void hoistInProperties(const ASTNode &member, const ScopeStack &scope,
                         Hoisted &hoisted);
  // Returns what replaces value: an entity if value is itself hoisted
  ASTNode hoistInValue(const ASTNode &value, const ScopeStack &scope,
                       Hoisted &hoisted);
  // Declares a signal for the result of value. Returns the entity naming it.
  ASTNode declareHoisted(const ASTNode &value, int size,
                         const ScopeStack &scope, Hoisted &hoisted);
  // Appends the stream to streams, split into one for each element of a list
  // or of a platform array (AudioIn, AudioOut) named without an index
  void splitArraysAndLists(const std::shared_ptr<StreamNode> &stream,
                           const ScopeStack &scope,
                           std::vector<ASTNode> &declarations,
                           std::vector<ASTNode> &streams);
  // Puts a signal between a call and the reaction it triggers
  void nameReactionTriggers(const std::shared_ptr<StreamNode> &stream,
                            const ScopeStack &scope, Hoisted &hoisted);

  ResolverContext &m_ctx;
  int64_t m_parallelGroupId = 0;
  int64_t m_hoistedCount = 0;
};

} // namespace strd

#endif // STREAMEXPANDER_HPP

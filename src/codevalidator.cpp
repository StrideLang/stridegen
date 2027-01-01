/*
    Stride is licensed under the terms of the GNU Affero General Public License
   version 3.

    Copyright (C) 2022-2026 Andres Cabrera
    All rights reserved.

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU Affero General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU Affero General Public License for more details.

    You should have received a copy of the GNU Affero General Public License
    along with this program.  If not, see <https://www.gnu.org/licenses/>.

    Based on BSD/MIT code by Andres Cabrera and Joseph Tilbian.

    Author: Andres Cabrera
*/

#include "stride/stridegen/codevalidator.hpp"

#include "stride/parser/arraynode.h"
#include "stride/parser/expressionnode.h"
#include "stride/parser/generatorrangenode.h"
#include "stride/parser/memberaccessnode.h"
#include "stride/parser/rangenode.h"
#include "stride/parser/valuenode.h"
#include "stride/stridegen/codeanalysis.hpp"
#include "stride/stridegen/resourceresolver.hpp"
#include "stride/utils/astfunctions.h"
#include "stride/utils/astquery.h"
#include "stride/utils/astruntime.h"
#include "stride/utils/astvalidation.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <functional>
#include <optional>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace strd;

namespace {

std::string stripDomainFramework(const std::string &domainId) {
  auto sep = domainId.find("::");
  return sep == std::string::npos ? domainId : domainId.substr(sep + 2);
}

bool literalFits(const ASTNode &node, const DataTypes::Info &to) {
  return DataTypes::literalFits(*std::static_pointer_cast<ValueNode>(node), to);
}

void addConversionWarning(const ASTNode &node, const std::string &from,
                          const std::string &to, const std::string &reason,
                          std::vector<LangError> &warnings) {
  LangError warning;
  warning.type = LangError::LossyConversion;
  warning.severity = LangError::Warning;
  if (node) {
    node->copyLocationTo(warning);
  }
  warning.errorTokens = {from, to, reason};
  warnings.push_back(warning);
}

std::string stringProperty(const ASTNode &node, const std::string &name) {
  auto property = node->getCompilerProperty(name);
  if (property && property->getNodeType() == AST::String) {
    return std::static_pointer_cast<ValueNode>(property)->getStringValue();
  }
  return {};
}

std::string trimmed(std::string text) {
  auto notSpace = [](unsigned char c) { return !std::isspace(c); };
  text.erase(text.begin(), std::find_if(text.begin(), text.end(), notSpace));
  text.erase(std::find_if(text.rbegin(), text.rend(), notSpace).base(),
             text.end());
  return text;
}

// operandOfRiskyPromotion: node is an operand of an expression already
// reported for its promotion, which covers the operand's conversion.
void findLossyConversionsInNode(const ASTNode &node, const ASTNode &tree,
                                std::vector<LangError> &warnings,
                                std::set<std::pair<const void *, bool>> &visited,
                                bool operandOfRiskyPromotion = false) {
  if (!node || !visited.insert({node.get(), operandOfRiskyPromotion}).second) {
    return;
  }
  std::string to = stringProperty(node, "typecast");
  std::string from = stringProperty(node, "typecastFrom");
  if (!to.empty() && !from.empty() && !operandOfRiskyPromotion) {
    std::string risk = DataTypes::conversionRisk(from, to, tree);
    bool isLiteral =
        node->getNodeType() == AST::Int || node->getNodeType() == AST::Real;
    if (!risk.empty() &&
        !(isLiteral && literalFits(node, DataTypes::resolve(to, tree)))) {
      addConversionWarning(node, from, to, risk, warnings);
    }
  }
  bool riskyPromotion = false;
  if (node->getNodeType() == AST::Expression) {
    std::string risk = stringProperty(node, "promotionRisk");
    if (!risk.empty()) {
      riskyPromotion = true;
      addConversionWarning(node, trimmed(node->toText()),
                           stringProperty(node, "promotedType"), risk,
                           warnings);
    }
  }
  if (node->getNodeType() == AST::Declaration ||
      node->getNodeType() == AST::ArrayDeclaration) {
    for (const auto &property :
         std::static_pointer_cast<DeclarationNode>(node)->getProperties()) {
      findLossyConversionsInNode(property->getValue(), tree, warnings, visited);
    }
  }
  for (const auto &child : node->getChildren()) {
    findLossyConversionsInNode(child, tree, warnings, visited, riskyPromotion);
  }
}

void collectBroadcastMismatches(const ASTNode &node,
                                std::vector<LangError> &errors) {
  if (!node) {
    return;
  }
  if (node->getNodeType() == AST::Function) {
    auto widths = node->getCompilerProperty("_broadcastMismatch");
    if (widths && widths->getChildren().size() == 2) {
      auto width = [&](size_t i) {
        return std::to_string(std::static_pointer_cast<ValueNode>(
                                  widths->getChildren()[i])
                                  ->getIntValue());
      };
      LangError error;
      error.type = LangError::StreamMemberSizeMismatch;
      node->copyLocationTo(error);
      // "Stream size mismatch. 'Equal() input' provides N outs , M expected."
      error.errorTokens.push_back(width(0) + " ");
      error.errorTokens.push_back(
          std::static_pointer_cast<FunctionNode>(node)->getName() + "() input");
      error.errorTokens.push_back(width(1));
      errors.push_back(error);
    }
    for (const auto &property :
         std::static_pointer_cast<FunctionNode>(node)->getProperties()) {
      collectBroadcastMismatches(property->getValue(), errors);
    }
    return;
  }
  if (node->getNodeType() == AST::Declaration ||
      node->getNodeType() == AST::ArrayDeclaration) {
    for (const auto &property :
         std::static_pointer_cast<DeclarationNode>(node)->getProperties()) {
      collectBroadcastMismatches(property->getValue(), errors);
    }
    return;
  }
  if (node->getNodeType() == AST::Stream) {
    auto stream = std::static_pointer_cast<StreamNode>(node);
    collectBroadcastMismatches(stream->getLeft(), errors);
    collectBroadcastMismatches(stream->getRight(), errors);
    return;
  }
  for (const auto &child : node->getChildren()) {
    collectBroadcastMismatches(child, errors);
  }
}

std::string mainPortName(const std::shared_ptr<DeclarationNode> &decl,
                         const std::string &kind) {
  auto ports = decl ? decl->getPropertyValue("ports") : nullptr;
  if (!ports) {
    return {};
  }
  for (const auto &port : ports->getChildren()) {
    if (port &&
        (port->getNodeType() == AST::Declaration ||
         port->getNodeType() == AST::ArrayDeclaration) &&
        std::static_pointer_cast<DeclarationNode>(port)->getEntityType() ==
            kind) {
      return std::static_pointer_cast<DeclarationNode>(port)->getName();
    }
  }
  return {};
}

void collectUnsizedPorts(const ASTNode &node, ScopeStack scope,
                         const ASTNode &tree, std::vector<LangError> &errors) {
  if (!node) {
    return;
  }
  if (node->getNodeType() == AST::Function) {
    auto func = std::static_pointer_cast<FunctionNode>(node);
    auto decl = ASTQuery::findDeclarationForNode(func, scope, tree);
    if (decl && (decl->getEntityType() == "module" ||
                 decl->getEntityType() == "loop" ||
                 decl->getEntityType() == "reaction")) {
      const std::string input = mainPortName(decl, "mainInputPort");
      const std::string output = mainPortName(decl, "mainOutputPort");
      bool inputSized = false;
      bool outputSized = false;
      for (const auto &access : ASTQuery::getUsedMemberAccesses(decl)) {
        if (access->getPropertyName() == "size") {
          inputSized |= !input.empty() && access->getEntity() == input;
          outputSized |= !output.empty() && access->getEntity() == output;
        }
      }
      auto report = [&](const std::string &port, const std::string &side,
                        const std::string &source,
                        const std::string &requirement) {
        LangError error;
        error.type = LangError::UnsizedPort;
        func->copyLocationTo(error);
        error.errorTokens = {func->getName(), side, source, port, requirement};
        errors.push_back(error);
      };
      auto outputEntity = func->getCompilerProperty("outputEntity");
      if (outputSized &&
          (!outputEntity || (outputEntity->getNodeType() != AST::Entity &&
                             outputEntity->getNodeType() != AST::Array &&
                             outputEntity->getNodeType() != AST::List))) {
        report(output, "output", "what it writes to",
               "it must write to a declared array, element or bundle");
      }
      if (inputSized && !func->getCompilerProperty("inputEntity")) {
        report(input, "input", "what feeds it", "it must be fed");
      }
    }
    for (const auto &property : func->getProperties()) {
      collectUnsizedPorts(property->getValue(), scope, tree, errors);
    }
    return;
  }
  if (node->getNodeType() == AST::Declaration ||
      node->getNodeType() == AST::ArrayDeclaration) {
    auto decl = std::static_pointer_cast<DeclarationNode>(node);
    ScopeStack childScope = scope;
    if (decl->getEntityType() == "module" || decl->getEntityType() == "loop" ||
        decl->getEntityType() == "reaction") {
      auto entities = decl->getPropertyValue("entities");
      childScope.push_back(
          {decl, entities ? entities->getChildren() : std::vector<ASTNode>{}});
    }
    for (const auto &property : decl->getProperties()) {
      collectUnsizedPorts(property->getValue(), childScope, tree, errors);
    }
    return;
  }
  if (node->getNodeType() == AST::Stream) {
    auto stream = std::static_pointer_cast<StreamNode>(node);
    collectUnsizedPorts(stream->getLeft(), scope, tree, errors);
    collectUnsizedPorts(stream->getRight(), scope, tree, errors);
    return;
  }
  for (const auto &child : node->getChildren()) {
    collectUnsizedPorts(child, scope, tree, errors);
  }
}

bool hasConnectionBetween(const std::string &srcDom, const std::string &dstDom,
                          const ASTNode &tree) {
  if (!tree) {
    return false;
  }
  const std::string srcFw = ASTQuery::getFrameworkForDomain(srcDom, tree);
  const std::string dstFw = ASTQuery::getFrameworkForDomain(dstDom, tree);
  const std::string srcBase = stripDomainFramework(srcDom);
  const std::string dstBase = stripDomainFramework(dstDom);

  auto domainMatches = [](const ASTNode &item, const std::string &domId,
                          const std::string &domBase) {
    const std::string itemName = ASTQuery::getNodeName(item);
    return itemName == domId || itemName == domBase;
  };

  auto checkConnectionDecl =
      [&](const std::shared_ptr<DeclarationNode> &decl) -> bool {
    if (!decl || decl->getEntityType() != "connection") {
      return false;
    }
    auto srcP = decl->getPropertyValue("sourceFramework");
    auto dstP = decl->getPropertyValue("destinationFramework");
    std::string s = srcP ? ASTQuery::getNodeName(srcP) : "";
    std::string d = dstP ? ASTQuery::getNodeName(dstP) : "";
    if (!s.empty() && !d.empty() &&
        (s == srcDom || s == srcBase || (!srcFw.empty() && s == srcFw)) &&
        (d == dstDom || d == dstBase || (!dstFw.empty() && d == dstFw))) {
      return true;
    }

    auto srcDoms = decl->getPropertyValue("sourceDomains");
    auto dstDoms = decl->getPropertyValue("destinationDomains");
    bool srcMatch = false;
    if (srcDoms && srcDoms->getNodeType() == AST::List) {
      if (srcDoms->getChildren().empty()) {
        srcMatch = !s.empty() &&
                   (s == srcDom || s == srcBase || (!srcFw.empty() && s == srcFw));
      } else {
        for (const auto &item : srcDoms->getChildren()) {
          if (domainMatches(item, srcDom, srcBase)) {
            srcMatch = true;
            break;
          }
        }
      }
    }
    bool dstMatch = false;
    if (dstDoms && dstDoms->getNodeType() == AST::List) {
      if (dstDoms->getChildren().empty()) {
        dstMatch = !d.empty() &&
                   (d == dstDom || d == dstBase || (!dstFw.empty() && d == dstFw));
      } else {
        for (const auto &item : dstDoms->getChildren()) {
          if (domainMatches(item, dstDom, dstBase)) {
            dstMatch = true;
            break;
          }
        }
      }
    }
    return srcMatch && dstMatch;
  };

  for (const auto &node : tree->getChildren()) {
    if (!node || node->getNodeType() != AST::Declaration) {
      continue;
    }
    auto decl = std::static_pointer_cast<DeclarationNode>(node);
    if (decl->getEntityType() == "connection") {
      if (checkConnectionDecl(decl)) {
        return true;
      }
    } else if (decl->getEntityType() == "system") {
      auto conns = decl->getPropertyValue("connections");
      if (conns && conns->getNodeType() == AST::List) {
        for (const auto &item : conns->getChildren()) {
          if (!item) {
            continue;
          }
          if (item->getNodeType() == AST::Declaration) {
            if (checkConnectionDecl(
                    std::static_pointer_cast<DeclarationNode>(item))) {
              return true;
            }
          } else if (item->getNodeType() == AST::Entity) {
            if (checkConnectionDecl(
                    ASTQuery::findDeclarationForNode(item, {}, tree))) {
              return true;
            }
          }
        }
      }
    }
  }
  return false;
}

void collectSignalReads(const ASTNode &node, std::vector<ASTNode> &reads) {
  if (!node) {
    return;
  }
  if (node->getNodeType() == AST::Entity || node->getNodeType() == AST::Array) {
    reads.push_back(node);
    if (node->getNodeType() == AST::Array) {
      collectSignalReads(std::static_pointer_cast<ArrayNode>(node)->index(),
                         reads);
    }
    return;
  }
  if (node->getNodeType() == AST::Expression) {
    auto expr = std::static_pointer_cast<ExpressionNode>(node);
    if (expr->isUnary()) {
      collectSignalReads(expr->getValue(), reads);
    } else {
      collectSignalReads(expr->getLeft(), reads);
      collectSignalReads(expr->getRight(), reads);
    }
    return;
  }
  if (node->getNodeType() == AST::List) {
    for (const auto &child : node->getChildren()) {
      collectSignalReads(child, reads);
    }
    return;
  }
  if (node->getNodeType() == AST::Function) {
    auto func = std::static_pointer_cast<FunctionNode>(node);
    for (const auto &prop : func->getProperties()) {
      collectSignalReads(prop->getValue(), reads);
    }
  }
}

std::string getStreamTargetDomain(const std::shared_ptr<StreamNode> &stream,
                                  const ScopeStack &scope,
                                  const ASTNode &tree) {
  ASTNode right = stream->getRight();
  ASTNode lastNode = right;
  while (right && right->getNodeType() == AST::Stream) {
    right = std::static_pointer_cast<StreamNode>(right)->getRight();
    if (right) {
      lastNode = right;
    }
  }
  if (!lastNode) {
    return {};
  }
  if (lastNode->getNodeType() == AST::List) {
    for (const auto &elem : lastNode->getChildren()) {
      std::string d = CodeAnalysis::getNodeDomainName(elem, scope, tree);
      if (!d.empty()) {
        return d;
      }
    }
  }
  return CodeAnalysis::getNodeDomainName(lastNode, scope, tree);
}

// The domain a declaration runs in. A domain given by a member that holds
// no value here, such as a port's (domain: OutputPort.domain), is set where
// the module or reaction is called: `boundAtCall` is set when the member's
// type allows a domain, and no domain is returned.
std::string declarationDomain(const std::shared_ptr<DeclarationNode> &decl,
                              const ScopeStack &scope, const ASTNode &tree,
                              bool &boundAtCall) {
  boundAtCall = false;
  auto domainNode = decl->getPropertyValue("domain");
  if (domainNode && domainNode->getNodeType() == AST::MemberAccess) {
    auto member = ASTValidation::resolveMemberAccess(domainNode, scope, tree);
    if (member.value) {
      return ASTQuery::getDomainIdentifier(member.value, scope, tree);
    }
    if (member.found) {
      boundAtCall = ASTValidation::memberTypesMatch(
                        member.types, {"_DomainDefinition"}, scope, tree) ||
                    std::find(member.types.begin(), member.types.end(),
                              "_Any") != member.types.end();
      return {};
    }
  }
  return CodeAnalysis::getNodeDomainName(decl, scope, tree);
}

// Whether what the stream writes has a domain set at the call
bool streamTargetBoundAtCall(const std::shared_ptr<StreamNode> &stream,
                             const ScopeStack &scope, const ASTNode &tree) {
  ASTNode last = stream->getRight();
  while (last && last->getNodeType() == AST::Stream) {
    last = std::static_pointer_cast<StreamNode>(last)->getRight();
  }
  if (!last) {
    return false;
  }
  std::vector<ASTNode> targets = last->getNodeType() == AST::List
                                     ? last->getChildren()
                                     : std::vector<ASTNode>{last};
  for (const auto &target : targets) {
    if (!target || (target->getNodeType() != AST::Entity &&
                    target->getNodeType() != AST::Array)) {
      continue;
    }
    if (auto decl = ASTQuery::findDeclarationForNode(target, scope, tree)) {
      bool bound = false;
      declarationDomain(decl, scope, tree, bound);
      if (bound) {
        return true;
      }
    }
  }
  return false;
}

// Whether a domain runs on a thread of its own (execution: ExecutionThread)
bool runsOnOwnThread(const std::string &domain, const ASTNode &tree) {
  auto decl = ASTQuery::findDomainDeclaration(domain, tree);
  auto exec = decl ? decl->getPropertyValue("execution") : nullptr;
  if (!exec || exec->getNodeType() == AST::None) {
    return false;
  }
  if (auto origin = exec->getCompilerProperty("resolvedFrom");
      origin && origin->getNodeType() == AST::Declaration) {
    return std::static_pointer_cast<DeclarationNode>(origin)->getName() ==
           "ExecutionThread";
  }
  if (exec->getNodeType() == AST::Int) {
    return std::static_pointer_cast<ValueNode>(exec)->getIntValue() == 2;
  }
  return ASTQuery::getNodeName(exec).find("ExecutionThread") !=
         std::string::npos;
}

// Whether descendant runs on ancestor's thread: it is under ancestor, and
// no domain on the way (descendant included) runs on a thread of its own,
// like a sample domain inside its audio block domain
bool runsInsideOf(const std::string &descendant, const std::string &ancestor,
                  const ASTNode &tree) {
  std::string current = descendant;
  for (int depth = 0; depth < 32 && !current.empty(); ++depth) {
    if (current == ancestor) {
      return true;
    }
    if (runsOnOwnThread(current, tree)) {
      return false;
    }
    auto decl = ASTQuery::findDomainDeclaration(current, tree);
    auto parent = decl ? decl->getPropertyValue("parentDomain") : nullptr;
    if (!parent || parent->getNodeType() == AST::None) {
      return false;
    }
    current = ASTQuery::getNodeName(parent);
  }
  return false;
}

// A one-shot domain (rate -1): it writes before other domains start
bool runsOnce(const std::string &domain, const ASTNode &tree) {
  auto decl = ASTQuery::findDomainDeclaration(domain, tree);
  auto rate = decl ? decl->getPropertyValue("rate") : nullptr;
  return rate &&
         (rate->getNodeType() == AST::Int || rate->getNodeType() == AST::Real) &&
         std::static_pointer_cast<ValueNode>(rate)->toReal() < 0;
}

// A read is checked when both domains are known. A domain set at the call
// (see declarationDomain) is valid by its type: any domain it allows can be
// the one the call gives.
void validateStreamCrossDomainAccess(const std::shared_ptr<StreamNode> &stream,
                                     const std::string &enclosingDomain,
                                     bool enclosingBoundAtCall,
                                     const ScopeStack &scope,
                                     const ASTNode &tree,
                                     std::vector<LangError> &errors) {
  if (enclosingBoundAtCall) {
    return;
  }
  std::string targetDom = enclosingDomain;
  if (targetDom.empty()) {
    if (streamTargetBoundAtCall(stream, scope, tree)) {
      return;
    }
    targetDom = getStreamTargetDomain(stream, scope, tree);
  }
  if (targetDom.empty()) {
    return;
  }

  std::vector<ASTNode> reads;
  collectSignalReads(stream->getLeft(), reads);

  ASTNode curr = stream->getRight();
  while (curr) {
    ASTNode member = curr;
    if (curr->getNodeType() == AST::Stream) {
      member = std::static_pointer_cast<StreamNode>(curr)->getLeft();
      curr = std::static_pointer_cast<StreamNode>(curr)->getRight();
    } else {
      curr = nullptr;
    }
    if (!member) {
      continue;
    }
    if (member->getNodeType() == AST::Function) {
      collectSignalReads(member, reads);
    } else if (curr != nullptr) {
      // Non-terminal stream stage (expressions, lists, arrays)
      collectSignalReads(member, reads);
    } else if (member->getNodeType() == AST::Array) {
      // Terminal array target may read another signal inside its index
      collectSignalReads(std::static_pointer_cast<ArrayNode>(member)->index(),
                         reads);
    }
  }

  for (const auto &sourceNode : reads) {
    auto decl = ASTQuery::findDeclarationForNode(sourceNode, scope, tree);
    if (!decl) {
      continue;
    }
    const std::string &entityType = decl->getEntityType();
    if (entityType != "signal" && entityType != "switch" &&
        entityType != "trigger") {
      continue;
    }
    bool sourceBoundAtCall = false;
    std::string sourceDom =
        declarationDomain(decl, scope, tree, sourceBoundAtCall);
    if (sourceBoundAtCall || sourceDom.empty() || sourceDom == targetDom ||
        stripDomainFramework(sourceDom) == stripDomainFramework(targetDom)) {
      continue;
    }
    // A domain that isn't declared is reported as an undeclared name
    if (!ASTQuery::findDomainDeclaration(sourceDom, tree) ||
        !ASTQuery::findDomainDeclaration(targetDom, tree)) {
      continue;
    }
    if (!ASTQuery::getCommonAncestorDomain(sourceDom, targetDom, tree).empty()) {
      // Allowed, but a domain on a thread of its own can be in the middle of
      // writing an array while the other reads it: only a single number or
      // switch is read whole
      if (decl->getNodeType() == AST::ArrayDeclaration &&
          !runsOnce(sourceDom, tree) &&
          !runsInsideOf(sourceDom, targetDom, tree) &&
          !runsInsideOf(targetDom, sourceDom, tree) &&
          (runsOnOwnThread(sourceDom, tree) ||
           runsOnOwnThread(targetDom, tree))) {
        LangError error;
        error.type = LangError::ConstraintFail;
        sourceNode->copyLocationTo(error);
        error.errorTokens = {
            ASTQuery::getNodeName(sourceNode), sourceNode->getFilename(),
            std::to_string(sourceNode->getLine()),
            "'" + ASTQuery::getNodeName(sourceNode) + "' is an array in '" +
                sourceDom + "', read from '" + targetDom +
                "', and the two run on different threads: the read can see "
                "it half written. Only a single number or switch can be read "
                "across threads"};
        errors.push_back(error);
      }
      continue;
    }
    if (hasConnectionBetween(sourceDom, targetDom, tree)) {
      continue;
    }
    LangError error;
    error.type = LangError::InvalidCrossDomainAccess;
    sourceNode->copyLocationTo(error);
    error.errorTokens = {ASTQuery::getNodeName(sourceNode), sourceDom,
                         targetDom};
    errors.push_back(error);
  }
}

void appendDiagnostics(std::vector<LangError> &dst,
                       const std::vector<LangError> &src) {
  dst.insert(dst.end(), src.begin(), src.end());
}

// The names a stream writes: its last member, or each member of a last list
void collectStreamDestinations(const ASTNode &node,
                               std::set<std::string> &names) {
  if (!node) {
    return;
  }
  if (node->getNodeType() == AST::Stream) {
    collectStreamDestinations(
        std::static_pointer_cast<StreamNode>(node)->getRight(), names);
    return;
  }
  if (node->getNodeType() == AST::List) {
    for (const auto &child : node->getChildren()) {
      collectStreamDestinations(child, names);
    }
    return;
  }
  if (node->getNodeType() == AST::Entity || node->getNodeType() == AST::Array) {
    names.insert(ASTQuery::getNodeName(node));
  }
}

// Whether the constant's value is in its declaration (not one the compiler
// filled in from the schema)
bool constantHasDeclaredValue(const std::shared_ptr<DeclarationNode> &decl) {
  for (const auto &property : decl->getProperties()) {
    if (property && property->getName() == "value" &&
        !property->getCompilerProperty("defaultFilled")) {
      auto value = property->getValue();
      return value && value->getNodeType() != AST::None;
    }
  }
  return false;
}

void checkDefaultsReady(const ASTNode &node, ScopeStack scope,
                        const ASTNode &tree,
                        const std::set<std::string> &filledAtLoad,
                        std::vector<LangError> &errors) {
  if (!node || (node->getNodeType() != AST::Declaration &&
                node->getNodeType() != AST::ArrayDeclaration)) {
    return;
  }
  auto decl = std::static_pointer_cast<DeclarationNode>(node);
  for (const char *name : {"default", "value"}) {
    auto value = decl->getPropertyValue(name);
    if (!value || value->getNodeType() != AST::Entity) {
      continue;
    }
    auto source = ASTQuery::findDeclarationForNode(value, scope, tree);
    if (!source || source->getEntityType() != "constant") {
      continue;
    }
    if (constantHasDeclaredValue(source) ||
        filledAtLoad.count(source->getName())) {
      continue;
    }
    LangError error;
    error.type = LangError::DefaultNotReady;
    value->copyLocationTo(error);
    if (value->getLine() <= 0) {
      decl->copyLocationTo(error);
    }
    error.errorTokens = {decl->getName(), source->getName()};
    errors.push_back(error);
  }
  // The declarations it holds (a module's entities, a domain's inputs)
  auto members = ASTQuery::getModuleEntities(decl);
  scope.push_back({decl, members});
  for (const auto &property : decl->getProperties()) {
    auto value = property ? property->getValue() : nullptr;
    if (!value || value->getNodeType() != AST::List) {
      continue;
    }
    for (const auto &child : value->getChildren()) {
      checkDefaultsReady(child, scope, tree, filledAtLoad, errors);
    }
  }
}

} // namespace

CodeValidator::CodeValidator(const ASTNode &tree, Options options)
    : m_tree(tree), m_options(options) {
  if (m_tree) {
    validate();
  }
}

std::vector<LangError> CodeValidator::findLossyConversions(const ASTNode &tree) {
  std::vector<LangError> warnings;
  std::set<std::pair<const void *, bool>> visited;
  findLossyConversionsInNode(tree, tree, warnings, visited);

  std::vector<LangError> unique;
  std::set<std::vector<std::string>> seen;
  for (const auto &warning : warnings) {
    std::vector<std::string> key = {warning.filename,
                                    std::to_string(warning.lineNumber),
                                    std::to_string(warning.columnNumber)};
    key.insert(key.end(), warning.errorTokens.begin(),
               warning.errorTokens.end());
    if (seen.insert(key).second) {
      unique.push_back(warning);
    }
  }
  return unique;
}

std::vector<LangError>
CodeValidator::findBroadcastMismatches(const ASTNode &tree) {
  std::vector<LangError> errors;
  collectBroadcastMismatches(tree, errors);
  return errors;
}

std::vector<LangError> CodeValidator::findUnsizedPorts(const ASTNode &tree) {
  std::vector<LangError> errors;
  collectUnsizedPorts(tree, {}, tree, errors);
  return errors;
}

namespace {
void collectUndeclaredPortEntities(const ASTNode &node,
                                   std::vector<LangError> &errors) {
  if (!node || (node->getNodeType() != AST::Declaration &&
                node->getNodeType() != AST::ArrayDeclaration)) {
    return;
  }
  auto decl = std::static_pointer_cast<DeclarationNode>(node);
  auto ports = decl->getPropertyValue("ports");
  auto entities = decl->getPropertyValue("entities");
  if (ports && ports->getNodeType() == AST::List) {
    // The normalizer declares a signal for a port entity the callable
    // doesn't; those count as undeclared
    std::set<std::string> declared;
    if (entities && entities->getNodeType() == AST::List) {
      for (const auto &member : entities->getChildren()) {
        if (member && (member->getNodeType() == AST::Declaration ||
                       member->getNodeType() == AST::ArrayDeclaration) &&
            !member->getCompilerProperty("_undeclaredPortEntity")) {
          declared.insert(
              std::static_pointer_cast<DeclarationNode>(member)->getName());
        }
      }
    }
    for (const auto &port : ports->getChildren()) {
      if (!port || port->getNodeType() != AST::Declaration) {
        continue;
      }
      auto portDecl = std::static_pointer_cast<DeclarationNode>(port);
      auto entity = portDecl->getPropertyValue("entity");
      if (!entity || (entity->getNodeType() != AST::Entity &&
                      entity->getNodeType() != AST::Array)) {
        continue;
      }
      std::string name = ASTQuery::getNodeName(entity);
      if (!name.empty() && !declared.count(name)) {
        LangError error;
        error.type = LangError::UndeclaredSymbol;
        (entity->getLine() > 0 ? entity : port)->copyLocationTo(error);
        error.errorTokens = {name};
        errors.push_back(error);
      }
    }
  }
  // Callables declared inside it
  if (entities && entities->getNodeType() == AST::List) {
    for (const auto &member : entities->getChildren()) {
      collectUndeclaredPortEntities(member, errors);
    }
  }
}
} // namespace

std::vector<LangError>
CodeValidator::findUndeclaredPortEntities(const ASTNode &tree) {
  std::vector<LangError> errors;
  if (!tree) {
    return errors;
  }
  for (const auto &child : tree->getChildren()) {
    collectUndeclaredPortEntities(child, errors);
  }
  return errors;
}

namespace {
// The names a stream may write: every entity right of a >>, including those
// in the property lists of the calls there (more than it writes, which only
// makes the check below quieter)
void collectWrittenNames(const ASTNode &node, bool rightOfStream,
                         std::set<std::string> &names) {
  if (!node) {
    return;
  }
  if (node->getNodeType() == AST::Stream) {
    auto stream = std::static_pointer_cast<StreamNode>(node);
    collectWrittenNames(stream->getLeft(), rightOfStream, names);
    collectWrittenNames(stream->getRight(), true, names);
    return;
  }
  if (node->getNodeType() == AST::Declaration ||
      node->getNodeType() == AST::ArrayDeclaration) {
    for (const auto &property :
         std::static_pointer_cast<DeclarationNode>(node)->getProperties()) {
      if (property && property->getName() != "ports") {
        collectWrittenNames(property->getValue(), false, names);
      }
    }
    return;
  }
  if (rightOfStream &&
      (node->getNodeType() == AST::Entity || node->getNodeType() == AST::Array)) {
    names.insert(ASTQuery::getNodeName(node));
  }
  if (node->getNodeType() == AST::Function) {
    for (const auto &property :
         std::static_pointer_cast<FunctionNode>(node)->getProperties()) {
      if (property) {
        collectWrittenNames(property->getValue(), rightOfStream, names);
      }
    }
  }
  for (const auto &child : node->getChildren()) {
    collectWrittenNames(child, rightOfStream, names);
  }
}

void collectUnwrittenTerminateWhen(const ASTNode &node,
                                   std::vector<LangError> &errors) {
  if (!node || (node->getNodeType() != AST::Declaration &&
                node->getNodeType() != AST::ArrayDeclaration)) {
    return;
  }
  auto decl = std::static_pointer_cast<DeclarationNode>(node);
  auto entities = decl->getPropertyValue("entities");
  auto terminateWhen = decl->getPropertyValue("terminateWhen");
  if (decl->getEntityType() == "loop" && terminateWhen &&
      terminateWhen->getNodeType() == AST::Entity && entities &&
      entities->getNodeType() == AST::List) {
    const std::string switchName = ASTQuery::getNodeName(terminateWhen);
    // A port entity comes from the caller, and an iterator or a sequence
    // ends the loop by itself, if a stream reads it: the compiler leaves out
    // entities no stream uses
    std::set<std::string> streamNames;
    collectWrittenNames(decl->getPropertyValue("streams"), true, streamNames);
    bool declaredHere = false;
    bool boundedOtherwise = false;
    for (const auto &member : entities->getChildren()) {
      if (!member || (member->getNodeType() != AST::Declaration &&
                      member->getNodeType() != AST::ArrayDeclaration)) {
        continue;
      }
      auto memberDecl = std::static_pointer_cast<DeclarationNode>(member);
      if (memberDecl->getName() == switchName) {
        declaredHere = true;
      }
      if ((memberDecl->getEntityType() == "iterator" ||
           memberDecl->getEntityType() == "sequence") &&
          streamNames.count(memberDecl->getName())) {
        boundedOtherwise = true;
      }
    }
    if (auto ports = decl->getPropertyValue("ports")) {
      for (const auto &port : ports->getChildren()) {
        if (port && port->getNodeType() == AST::Declaration) {
          auto entity = std::static_pointer_cast<DeclarationNode>(port)
                            ->getPropertyValue("entity");
          if (entity && ASTQuery::getNodeName(entity) == switchName) {
            declaredHere = false;
          }
        }
      }
    }
    bool neverWritten = false;
    if (declaredHere && !boundedOtherwise) {
      std::set<std::string> written;
      collectWrittenNames(decl, false, written);
      if (!written.count(switchName)) {
        neverWritten = true;
        LangError error;
        error.type = LangError::TerminateWhenNeverWritten;
        (terminateWhen->getLine() > 0 ? terminateWhen : node)
            ->copyLocationTo(error);
        error.errorTokens = {switchName, decl->getName()};
        errors.push_back(error);
      }
    }
    // Only the switch ends it, so the compiler caps it (FunctionAST::codegen).
    // Writing maxIterations says the cap is meant, and silences this.
    if (!boundedOtherwise && !neverWritten) {
      bool capWritten = false;
      std::string cap = "65536";
      for (const auto &property : decl->getProperties()) {
        if (property && property->getName() == "maxIterations") {
          capWritten = !property->getCompilerProperty("defaultFilled");
          auto value = property->getValue();
          if (value && value->getNodeType() == AST::Int) {
            cap = std::to_string(
                std::static_pointer_cast<ValueNode>(value)->getIntValue());
          }
          break;
        }
      }
      if (!capWritten) {
        LangError warning;
        warning.type = LangError::LoopReliesOnIterationCap;
        warning.severity = LangError::Warning;
        node->copyLocationTo(warning);
        warning.errorTokens = {decl->getName(), switchName, cap};
        errors.push_back(warning);
      }
    }
  }
  // Callables declared inside it
  if (entities && entities->getNodeType() == AST::List) {
    for (const auto &member : entities->getChildren()) {
      collectUnwrittenTerminateWhen(member, errors);
    }
  }
}
} // namespace

std::vector<LangError>
CodeValidator::findUnwrittenTerminateWhen(const ASTNode &tree) {
  std::vector<LangError> errors;
  if (!tree) {
    return errors;
  }
  for (const auto &child : tree->getChildren()) {
    collectUnwrittenTerminateWhen(child, errors);
  }
  return errors;
}

std::vector<LangError> CodeValidator::findDefaultsNotReady(const ASTNode &tree) {
  std::vector<LangError> errors;
  if (!tree) {
    return errors;
  }
  // Constants filled at load: by top-level streams and domains' onLoad
  std::set<std::string> filledAtLoad;
  for (const auto &child : tree->getChildren()) {
    if (!child) {
      continue;
    }
    if (child->getNodeType() == AST::Stream) {
      collectStreamDestinations(child, filledAtLoad);
    } else if (child->getNodeType() == AST::Declaration) {
      auto onLoad =
          std::static_pointer_cast<DeclarationNode>(child)->getPropertyValue(
              "onLoad");
      if (onLoad && onLoad->getNodeType() == AST::List) {
        for (const auto &stream : onLoad->getChildren()) {
          collectStreamDestinations(stream, filledAtLoad);
        }
      }
    }
  }
  for (const auto &child : tree->getChildren()) {
    checkDefaultsReady(child, {}, tree, filledAtLoad, errors);
  }
  return errors;
}

std::vector<LangError>
CodeValidator::findInvalidCrossDomainAccess(const ASTNode &tree) {
  std::vector<LangError> errors;
  if (!tree) {
    return errors;
  }

  std::function<void(const ASTNode &, const std::string &, bool, ScopeStack)>
      visit = [&](const ASTNode &node, const std::string &currentDomain,
                  bool currentBoundAtCall, ScopeStack scope) {
        if (!node) {
          return;
        }
        std::string dom = currentDomain;
        bool domBoundAtCall = currentBoundAtCall;
        if (node->getNodeType() == AST::Declaration ||
            node->getNodeType() == AST::ArrayDeclaration) {
          auto decl = std::static_pointer_cast<DeclarationNode>(node);
          if (auto domProp = decl->getPropertyValue("domain")) {
            if (domProp->getNodeType() == AST::MemberAccess) {
              dom = declarationDomain(decl, scope, tree, domBoundAtCall);
            } else {
              std::string resolvedDom =
                  ASTQuery::getDomainIdentifier(domProp, scope, tree);
              dom = resolvedDom.empty() ? ASTQuery::getNodeName(domProp)
                                        : resolvedDom;
              domBoundAtCall = false;
            }
          }
          if (auto entities = decl->getPropertyValue("entities")) {
            scope.push_back({decl, entities->getChildren()});
          }
          if (auto streams = decl->getPropertyValue("streams")) {
            for (const auto &sNode : streams->getChildren()) {
              if (sNode && sNode->getNodeType() == AST::Stream) {
                validateStreamCrossDomainAccess(
                    std::static_pointer_cast<StreamNode>(sNode), dom,
                    domBoundAtCall, scope, tree, errors);
              }
            }
          }
          if (auto entities = decl->getPropertyValue("entities")) {
            for (const auto &child : entities->getChildren()) {
              visit(child, dom, domBoundAtCall, scope);
            }
          }
          return;
        }
        if (node->getNodeType() == AST::Stream) {
          validateStreamCrossDomainAccess(
              std::static_pointer_cast<StreamNode>(node), dom, domBoundAtCall,
              scope, tree, errors);
          return;
        }
        for (const auto &child : node->getChildren()) {
          visit(child, dom, domBoundAtCall, scope);
        }
      };

  visit(tree, "", false, {});
  return errors;
}

std::vector<LangError> CodeValidator::findResourceErrors(ASTNode tree) {
  std::vector<LangError> errors;
  if (!tree) {
    return errors;
  }

  // Active domains, the resources each holds, and who claims what
  ResourcePlan plan = ResourceResolver::resolve(tree);
  if (plan.domains.empty()) {
    return errors;
  }
  auto stripQualifier = [](const std::string &name) {
    return ResourceResolver::stripQualifier(name);
  };
  auto getResourceList = [](const std::shared_ptr<DeclarationNode> &decl,
                            const std::string &propName) {
    return ResourceResolver::resourceList(decl, propName);
  };
  auto isIsolatedDomain = [](const std::shared_ptr<DeclarationNode> &decl) {
    return ResourceResolver::isIsolatedDomain(decl);
  };
  auto resolveStreamDomain = [&](const std::shared_ptr<StreamNode> &stream) {
    return plan.streamDomain(stream, tree);
  };
  auto &allDomains = plan.domains;
  auto &allResources = plan.resources;
  const auto &allDevices = plan.devices;
  const auto &allGpioPins = plan.gpioPins;
  const auto &pinFunctionPeripherals = plan.pinFunctionPeripherals;
  const auto &activeDomainSet = plan.activeDomainSet;
  const auto &activeDomains = plan.activeDomains;
  auto &effectiveResources = plan.effectiveResources;
  const auto &resourceClaims = plan.resourceClaims;

  std::set<std::vector<std::string>> seenErrors;
  auto emitError = [&](LangError::ErrorType type, const ASTNode &at,
                       std::vector<std::string> tokens) {
    std::vector<std::string> key = {
        std::to_string(static_cast<int>(type)),
        at ? at->getFilename() : "",
        std::to_string(at ? at->getLine() : 0)};
    key.insert(key.end(), tokens.begin(), tokens.end());
    if (!seenErrors.insert(key).second) {
      return;
    }
    LangError err;
    err.type = type;
    if (at) {
      at->copyLocationTo(err);
    }
    err.errorTokens = std::move(tokens);
    errors.push_back(std::move(err));
  };

  for (const auto &missing : plan.missingDomainResources) {
    emitError(LangError::MissingDomainResource, missing.at, missing.tokens);
  }

  // Enforce exclusivity, maxInstances, and peripheral conflicts
  std::set<std::string> runtimeReserves;
  for (const auto &dev : allDevices) {
    for (const auto &resv : getResourceList(dev, "runtimeReserves")) {
      runtimeReserves.insert(resv);
    }
  }

  for (const auto &[resName, claims] : resourceClaims) {
    auto resIt = allResources.find(resName);
    if (resIt == allResources.end() || !resIt->second) {
      continue;
    }
    auto resDecl = resIt->second;

    bool isExclusive = false;
    if (auto exProp = resDecl->getPropertyValue("exclusive")) {
      if (exProp->getNodeType() == AST::Switch) {
        isExclusive =
            std::static_pointer_cast<ValueNode>(exProp)->getSwitchValue();
      }
    }

    if (isExclusive && claims.size() > 1) {
      for (size_t i = 1; i < claims.size(); ++i) {
        emitError(LangError::ExclusiveResourceConflict, claims[i].second,
                  {resName, claims[0].first, claims[i].first});
      }
    }

    if (auto maxProp = resDecl->getPropertyValue("maxInstances")) {
      if (maxProp->getNodeType() == AST::Int) {
        int64_t maxInst =
            std::static_pointer_cast<ValueNode>(maxProp)->getIntValue();
        if (maxInst > 0 && static_cast<int64_t>(claims.size()) > maxInst) {
          emitError(LangError::ResourceInstanceLimitExceeded,
                    claims[static_cast<size_t>(maxInst)].second,
                    {resName, std::to_string(maxInst),
                     std::to_string(claims.size())});
        }
      }
    }

    if (auto periphProp = resDecl->getPropertyValue("peripheral")) {
      if (periphProp->getNodeType() == AST::String) {
        std::string periph =
            std::static_pointer_cast<ValueNode>(periphProp)->getStringValue();
        if (!periph.empty() && periph != "none") {
          for (const auto &claim : claims) {
            auto domDecl =
                allDomains.count(claim.first) ? allDomains[claim.first] : nullptr;
            bool userOrInterrupt =
                !domDecl || !domDecl->getCompilerProperty("framework") ||
                isIsolatedDomain(domDecl);
            if (isExclusive && userOrInterrupt &&
                runtimeReserves.count(periph)) {
              emitError(LangError::InvalidHardware, claim.second,
                        {"resource '" + resName + "' uses peripheral '" +
                         periph + "', which is reserved by the runtime"});
            }
            if (isExclusive) {
              for (const auto &pinDecl : allGpioPins) {
                auto modeProp = pinDecl->getPropertyValue("mode");
                std::string modeName =
                    modeProp ? stripQualifier(ASTQuery::getNodeName(modeProp))
                             : "";
                if (modeName != "PinFunction") {
                  continue;
                }
                auto fnProp = pinDecl->getPropertyValue("function");
                std::string fnName =
                    fnProp ? stripQualifier(ASTQuery::getNodeName(fnProp)) : "";
                if (fnName.empty()) {
                  continue;
                }
                std::string pinPeriph;
                auto pIt = pinFunctionPeripherals.find(fnName);
                if (pIt != pinFunctionPeripherals.end()) {
                  pinPeriph = pIt->second;
                } else if (fnProp) {
                  auto fnDecl = ASTQuery::findDeclarationForNode(fnProp, {}, tree);
                  if (fnDecl) {
                    auto pp = fnDecl->getPropertyValue("peripheral");
                    if (pp && pp->getNodeType() == AST::String) {
                      pinPeriph =
                          std::static_pointer_cast<ValueNode>(pp)->getStringValue();
                    }
                  }
                }
                if (pinPeriph == periph) {
                  emitError(LangError::ExclusiveResourceConflict, pinDecl,
                            {periph, claim.first, pinDecl->getName()});
                }
              }
            }
          }
        }
      }
    }
  }

  // The resources the program's operations use, each with the first
  // operation that uses it, for `excludes`
  struct ResourceUse {
    std::string op;
    ASTNode at;
  };
  std::map<std::string, ResourceUse> usedResources;

  // Operation resource checking per active domain
  auto checkDeclResources =
      [&](const std::shared_ptr<DeclarationNode> &opDecl,
          const std::string &displayOp, const ASTNode &reportNode,
          const std::string &domName) {
        if (!opDecl || !allDomains.count(domName)) {
          return;
        }
        const auto &eff = effectiveResources[domName];
        std::vector<std::string> reqQueue = getResourceList(opDecl, "resources");
        std::set<std::string> visitedReq(reqQueue.begin(), reqQueue.end());
        for (size_t idx = 0; idx < reqQueue.size(); ++idx) {
          std::string req = reqQueue[idx];
          usedResources.emplace(
              req, ResourceUse{displayOp, reportNode ? reportNode : opDecl});
          if (!eff.count(req)) {
            emitError(LangError::MissingDomainResource,
                      reportNode ? reportNode : opDecl,
                      {displayOp, req, domName});
          }
          auto rIt = allResources.find(req);
          if (rIt != allResources.end() && rIt->second) {
            for (const auto &dep : getResourceList(rIt->second, "dependsOn")) {
              if (visitedReq.insert(dep).second) {
                reqQueue.push_back(dep);
              }
            }
          }
        }
      };

  std::function<void(const ASTNode &, const std::string &, const ScopeStack &,
                     const ASTNode &, const std::string &,
                     std::set<const void *> &)>
      walkNode = [&](const ASTNode &node, const std::string &domName,
                     const ScopeStack &scope, const ASTNode &topReportNode,
                     const std::string &topOpName,
                     std::set<const void *> &visitedCallables) {
        if (!node || domName.empty()) {
          return;
        }
        switch (node->getNodeType()) {
        case AST::Stream: {
          auto s = std::static_pointer_cast<StreamNode>(node);
          walkNode(s->getLeft(), domName, scope, topReportNode, topOpName,
                   visitedCallables);
          walkNode(s->getRight(), domName, scope, topReportNode, topOpName,
                   visitedCallables);
          break;
        }
        case AST::List: {
          for (const auto &child : node->getChildren()) {
            walkNode(child, domName, scope, topReportNode, topOpName,
                     visitedCallables);
          }
          break;
        }
        case AST::Expression: {
          auto expr = std::static_pointer_cast<ExpressionNode>(node);
          if (expr->isUnary()) {
            walkNode(expr->getValue(), domName, scope, topReportNode, topOpName,
                     visitedCallables);
          } else {
            walkNode(expr->getLeft(), domName, scope, topReportNode, topOpName,
                     visitedCallables);
            walkNode(expr->getRight(), domName, scope, topReportNode, topOpName,
                     visitedCallables);
          }
          break;
        }
        case AST::Entity:
        case AST::Array: {
          ASTNode rep = topReportNode ? topReportNode : node;
          auto decl = ASTQuery::findDeclarationForNode(node, scope, tree);
          if (decl) {
            std::string rawName = decl->getName();
            std::string displayOp =
                (!topOpName.empty() && !rawName.empty() && rawName[0] == '_')
                    ? topOpName
                    : rawName;
            checkDeclResources(decl, displayOp, rep, domName);
            auto typeDecl = ASTQuery::findTypeDeclaration(decl, scope, tree);
            if (typeDecl) {
              checkDeclResources(typeDecl, displayOp, rep, domName);
            }
          }
          if (node->getNodeType() == AST::Array) {
            walkNode(std::static_pointer_cast<ArrayNode>(node)->index(), domName,
                     scope, topReportNode, topOpName, visitedCallables);
          }
          break;
        }
        case AST::Function: {
          auto func = std::static_pointer_cast<FunctionNode>(node);
          ASTNode rep = topReportNode ? topReportNode : node;
          std::string fnName = stripQualifier(func->getName());
          std::string displayOp =
              (!topOpName.empty() && !fnName.empty() && fnName[0] == '_')
                  ? topOpName
                  : fnName;
          std::string nextTopOp = topOpName;
          if (nextTopOp.empty() && !fnName.empty() && fnName[0] != '_') {
            nextTopOp = fnName;
          }

          for (const auto &prop : func->getProperties()) {
            if (prop) {
              walkNode(prop->getValue(), domName, scope, topReportNode,
                       topOpName, visitedCallables);
            }
          }

          auto decl = ASTQuery::findDeclarationForNode(func, scope, tree);
          // A module that suspends a domain (Sleep) runs that domain's
          // sleepModule, which needs its own resources
          if (CodeAnalysis::suspendsDomain(decl)) {
            std::string targetDom = domName;
            if (auto domProp = CodeAnalysis::suspendedDomain(func, decl)) {
              std::string cand = stripQualifier(ASTQuery::getNodeName(domProp));
              if (allDomains.count(cand)) {
                targetDom = cand;
              }
            }
            auto targetDomDecl =
                allDomains.count(targetDom) ? allDomains[targetDom] : nullptr;
            std::shared_ptr<DeclarationNode> sleepModDecl;
            if (targetDomDecl) {
              if (auto smProp = targetDomDecl->getPropertyValue("sleepModule")) {
                if (smProp->getNodeType() != AST::None) {
                  sleepModDecl =
                      ASTQuery::findDeclarationForNode(smProp, scope, tree);
                }
              }
            }
            if (sleepModDecl) {
              checkDeclResources(sleepModDecl, fnName, rep, targetDom);
              if (targetDom != domName) {
                checkDeclResources(sleepModDecl, fnName, rep, domName);
              }
            } else if (targetDomDecl && isIsolatedDomain(targetDomDecl)) {
              // Nothing can suspend it: it has no sleepModule, and it runs
              // on its own (an interrupt, hardware or a thread), so it is
              // not a subdomain whose ticks can be counted
              emitError(LangError::MissingDomainResource, rep,
                        {fnName, "sleepModule", targetDom});
            }
          }

          if (decl) {
            checkDeclResources(decl, displayOp, rep, domName);
            if (visitedCallables.insert(decl.get()).second) {
              ScopeStack subScope = scope;
              if (auto entities = decl->getPropertyValue("entities")) {
                if (entities->getNodeType() == AST::List) {
                  subScope.push_back({decl, entities->getChildren()});
                  for (const auto &ent : entities->getChildren()) {
                    if (ent->getNodeType() == AST::Declaration ||
                        ent->getNodeType() == AST::ArrayDeclaration) {
                      auto entDecl =
                          std::static_pointer_cast<DeclarationNode>(ent);
                      checkDeclResources(entDecl, displayOp, rep, domName);
                      auto tDecl =
                          ASTQuery::findTypeDeclaration(entDecl, subScope, tree);
                      if (tDecl) {
                        checkDeclResources(tDecl, displayOp, rep, domName);
                      }
                      for (const auto &p : entDecl->getProperties()) {
                        if (p) {
                          walkNode(p->getValue(), domName, subScope, rep,
                                   nextTopOp, visitedCallables);
                        }
                      }
                    }
                  }
                }
              }
              for (const auto &desc :
                   ASTQuery::getContainedStreamEntities(decl, subScope, tree)) {
                for (const auto &s : desc.streams) {
                  walkNode(s, domName, subScope, rep, nextTopOp,
                           visitedCallables);
                }
              }
              visitedCallables.erase(decl.get());
            }
          }
          break;
        }
        default:
          break;
        }
      };

  // Walk top-level streams
  for (const auto &node : tree->getChildren()) {
    if (node->getNodeType() == AST::Stream) {
      auto stream = std::static_pointer_cast<StreamNode>(node);
      std::string domName = resolveStreamDomain(stream);
      if (!domName.empty() && activeDomainSet.count(domName)) {
        std::set<const void *> visitedCallables;
        walkNode(stream, domName, {}, nullptr, "", visitedCallables);
      }
    } else if (node->getNodeType() == AST::Declaration ||
               node->getNodeType() == AST::ArrayDeclaration) {
      auto decl = std::static_pointer_cast<DeclarationNode>(node);
      if (decl->getEntityType() != "_domainDefinition" &&
          decl->getEntityType() != "gameDefinition" &&
          !decl->getCompilerProperty("framework")) {
        std::string domName =
            stripQualifier(CodeAnalysis::getNodeDomainName(decl, {}, tree));
        if (!domName.empty() && activeDomainSet.count(domName)) {
          checkDeclResources(decl, decl->getName(), decl, domName);
          auto typeDecl = ASTQuery::findTypeDeclaration(decl, {}, tree);
          if (typeDecl) {
            checkDeclResources(typeDecl, decl->getName(), decl, domName);
          }
        }
      }
    }
  }

  // Walk onLoad, onInit, onReset, and stateMachines of each active domain
  for (const auto &domName : activeDomains) {
    auto domDecl = allDomains[domName];
    for (const char *hook : {"onLoad", "onInit", "onReset"}) {
      if (auto prop = domDecl->getPropertyValue(hook)) {
        std::set<const void *> visitedCallables;
        walkNode(prop, domName, {}, nullptr, "", visitedCallables);
      }
    }
    if (auto smProp = domDecl->getPropertyValue("stateMachines")) {
      if (smProp->getNodeType() == AST::List) {
        for (const auto &smNode : smProp->getChildren()) {
          auto smDecl = ASTQuery::findDeclarationForNode(smNode, {}, tree);
          if (smDecl) {
            std::set<const void *> visitedCallables;
            visitedCallables.insert(smDecl.get());
            checkDeclResources(smDecl, smDecl->getName(), smNode, domName);
            for (const auto &desc :
                 ASTQuery::getContainedStreamEntities(smDecl, {}, tree)) {
              for (const auto &s : desc.streams) {
                walkNode(s, domName, {}, nullptr, smDecl->getName(),
                         visitedCallables);
              }
            }
          }
        }
      }
    }

    // A hardware-executed domain that holds a resource with instruction
    // memory (a PIO block) must fit in it
    auto execProp = domDecl->getPropertyValue("execution");
    bool isHardwareExec = false;
    if (execProp && execProp->getNodeType() != AST::None) {
      if (auto origin = execProp->getCompilerProperty("resolvedFrom")) {
        if (origin->getNodeType() == AST::Declaration &&
            std::static_pointer_cast<DeclarationNode>(origin)->getName() ==
                "ExecutionHardware") {
          isHardwareExec = true;
        }
      } else if (execProp->getNodeType() == AST::Int) {
        isHardwareExec =
            std::static_pointer_cast<ValueNode>(execProp)->getIntValue() == 4;
      } else {
        isHardwareExec =
            stripQualifier(ASTQuery::getNodeName(execProp)) == "ExecutionHardware";
      }
    }
    std::string memoryResource;
    int64_t instructionMemory = 0;
    if (isHardwareExec) {
      for (const auto &res : effectiveResources[domName]) {
        auto resIt = allResources.find(res);
        if (resIt == allResources.end() || !resIt->second) {
          continue;
        }
        auto mem = resIt->second->getPropertyValue("instructionMemory");
        if (mem && mem->getNodeType() == AST::Int) {
          memoryResource = res;
          instructionMemory =
              std::static_pointer_cast<ValueNode>(mem)->getIntValue();
          break;
        }
      }
    }
    if (!memoryResource.empty()) {
      size_t pioInstrCount = 0;
      auto countPioStream = [&](const std::shared_ptr<StreamNode> &st) {
        if (!st) {
          return;
        }
        std::vector<ASTNode> chain;
        ASTNode curr = st;
        while (curr && curr->getNodeType() == AST::Stream) {
          auto sn = std::static_pointer_cast<StreamNode>(curr);
          chain.push_back(sn->getLeft());
          curr = sn->getRight();
        }
        if (curr) {
          chain.push_back(curr);
        }
        size_t before = pioInstrCount;
        for (const auto &m : chain) {
          if (m && m->getNodeType() == AST::Function &&
              !CodeAnalysis::pioOperation(
                   std::static_pointer_cast<FunctionNode>(m), {}, tree)
                   .empty()) {
            ++pioInstrCount;
          }
        }
        if (pioInstrCount == before && chain.size() == 2 && chain[1] &&
            chain[1]->getNodeType() == AST::Entity) {
          std::string dst = stripQualifier(ASTQuery::getNodeName(chain[1]));
          auto dstDecl = ASTQuery::findDeclarationByName(dst, {}, tree);
          if (dstDecl && dstDecl->getEntityType() == "state") {
            ++pioInstrCount; // JMP instruction
          } else if (chain[0] && chain[0]->getNodeType() == AST::Int) {
            ++pioInstrCount; // SET scratch register
          }
        }
      };

      for (const auto &node : tree->getChildren()) {
        if (node->getNodeType() == AST::Stream) {
          auto st = std::static_pointer_cast<StreamNode>(node);
          if (resolveStreamDomain(st) == domName) {
            countPioStream(st);
          }
        }
      }
      if (auto smProp = domDecl->getPropertyValue("stateMachines")) {
        if (smProp->getNodeType() == AST::List) {
          std::set<std::string> visitedStates;
          std::function<void(const std::string &)> countState =
              [&](const std::string &sName) {
                if (sName.empty() || !visitedStates.insert(sName).second) {
                  return;
                }
                auto sDecl = ASTQuery::findDeclarationByName(sName, {}, tree);
                if (!sDecl || sDecl->getEntityType() != "state") {
                  return;
                }
                for (const auto &desc :
                     ASTQuery::getContainedStreamEntities(sDecl, {}, tree)) {
                  for (const auto &st : desc.streams) {
                    countPioStream(st);
                    std::function<void(const ASTNode &)> findNext =
                        [&](const ASTNode &n) {
                          if (!n) {
                            return;
                          }
                          if (n->getNodeType() == AST::Stream) {
                            auto sn = std::static_pointer_cast<StreamNode>(n);
                            findNext(sn->getLeft());
                            findNext(sn->getRight());
                          } else if (n->getNodeType() == AST::Entity) {
                            countState(stripQualifier(ASTQuery::getNodeName(n)));
                          }
                        };
                    findNext(st);
                  }
                }
              };
          for (const auto &smNode : smProp->getChildren()) {
            countState(stripQualifier(ASTQuery::getNodeName(smNode)));
          }
        }
      }
      if (static_cast<int64_t>(pioInstrCount) > instructionMemory) {
        emitError(LangError::PioInstructionOverflow, domDecl,
                  {domName, std::to_string(pioInstrCount), memoryResource,
                   std::to_string(instructionMemory)});
      }
    }
  }

  // Resources that may not be used together: either may list the other
  {
    std::set<std::pair<std::string, std::string>> reported;
    for (const auto &[resName, use] : usedResources) {
      auto resIt = allResources.find(resName);
      if (resIt == allResources.end() || !resIt->second) {
        continue;
      }
      for (const auto &other : getResourceList(resIt->second, "excludes")) {
        auto otherIt = usedResources.find(other);
        if (otherIt == usedResources.end() || other == resName) {
          continue;
        }
        auto pair = std::minmax(resName, other);
        if (!reported.insert({pair.first, pair.second}).second) {
          continue;
        }
        // Reported at the use that comes later in its file, naming the
        // earlier one
        const ResourceUse *first = &otherIt->second;
        const ResourceUse *second = &use;
        std::string firstRes = other, secondRes = resName;
        if (first->at && second->at &&
            first->at->getFilename() == second->at->getFilename() &&
            first->at->getLine() > second->at->getLine()) {
          std::swap(first, second);
          std::swap(firstRes, secondRes);
        }
        std::string where =
            first->at ? first->at->getFilename() + ":" +
                            std::to_string(first->at->getLine())
                      : std::string("?");
        emitError(LangError::ConflictingResourceUse, second->at,
                  {second->op, secondRes, firstRes, first->op, where});
      }
    }
  }

  // A domain whose rate is a runtime setting cannot have subdomains that
  // tick at a rate of their own: their ratio to it is fixed when compiled
  auto runtimeRateOf = [&](const std::shared_ptr<DeclarationNode> &dom)
      -> std::string {
    auto rate = dom ? dom->getPropertyValue("rate") : nullptr;
    auto origin = rate ? rate->getCompilerProperty("resolvedFrom") : nullptr;
    if (!origin || origin->getNodeType() != AST::Declaration) {
      return {};
    }
    auto constant = std::static_pointer_cast<DeclarationNode>(origin);
    auto config = constant->getCompilerProperty("resourceConfiguration");
    if (!config || config->getNodeType() != AST::Declaration) {
      return {};
    }
    auto runtime = std::static_pointer_cast<DeclarationNode>(config)
                       ->getPropertyValue("runtime");
    return runtime && runtime->getNodeType() == AST::Switch &&
                   std::static_pointer_cast<ValueNode>(runtime)
                       ->getSwitchValue()
               ? constant->getName()
               : std::string();
  };
  for (const auto &child : activeDomains) {
    auto childDecl = allDomains[child];
    auto parentProp = childDecl->getPropertyValue("parentDomain");
    if (!parentProp || parentProp->getNodeType() == AST::None) {
      continue;
    }
    const std::string parent = stripQualifier(ASTQuery::getNodeName(parentProp));
    auto parentDecl = allDomains.count(parent) ? allDomains[parent] : nullptr;
    const std::string setting = runtimeRateOf(parentDecl);
    if (setting.empty() || isIsolatedDomain(childDecl)) {
      continue;
    }
    auto childRate = childDecl->getPropertyValue("rate");
    if (childRate &&
        (childRate->getNodeType() == AST::Int ||
         childRate->getNodeType() == AST::Real) &&
        std::static_pointer_cast<ValueNode>(childRate)->toReal() > 0) {
      emitError(LangError::ConstraintFail, childDecl,
                {child, childDecl->getFilename(),
                 std::to_string(childDecl->getLine()),
                 "'" + child + "' ticks at a rate of its own inside '" +
                     parent + "', whose rate is the runtime setting " +
                     setting +
                     ": the ratio between them would be wrong after the "
                     "setting changes. Give it no rate, or run it on a "
                     "thread of its own"});
    }
  }

  // domainSettings: each of its options names a setting of the
  // domain's resources (or of a test's target and the resources the test
  // requires), and gives it a value the setting allows
  {
    auto namesList = [](const std::vector<std::string> &names) {
      std::string out;
      for (const auto &name : names) {
        out += (out.empty() ? "" : ", ") + name;
      }
      return out.empty() ? std::string("none") : out;
    };
    auto number = [](double v) {
      std::ostringstream ss;
      ss << v;
      return ss.str();
    };
    // The resources a test requires are resources of the program
    for (const auto &[test, settings] : plan.testSettings) {
      for (const auto &[name, at] : settings.resources) {
        if (!plan.resources.count(name) && at) {
          emitError(LangError::ConstraintFail, at,
                    {test, at->getFilename(), std::to_string(at->getLine()),
                     "'" + name + "' is not a resource of this program"});
        }
      }
    }
    // A platformFlag is a switch that can change at run time. The system turns
    // its declaration into a constant, so the schema's check does not see it
    for (const auto &[name, flag] : plan.settingDecls) {
      if (!flag || flag->getEntityType() != "platformFlag") {
        continue;
      }
      auto runtime = flag->getPropertyValue("runtime");
      if (!ResourceResolver::isSwitchSetting(flag) || !runtime ||
          runtime->getNodeType() != AST::Switch ||
          !std::static_pointer_cast<ValueNode>(runtime)->getSwitchValue()) {
        emitError(LangError::ConstraintFail, flag,
                  {name, flag->getFilename(), std::to_string(flag->getLine()),
                   "A platformFlag is always a Switch with runtime: on. "
                   "Declare another kind of setting as a "
                   "resourceConfiguration"});
      }
    }
    // Who and setting -> where it was given; a build-time setting -> the
    // value, as text, and the domain that gave it
    std::map<std::pair<std::string, std::string>, ASTNode> givenAt;
    std::map<std::string, std::pair<std::string, std::string>> buildValues;
    for (const auto &entry : plan.settingValues) {
      const ASTNode at = entry.where ? entry.where : ASTNode(entry.at);
      const bool forTest = !entry.test.empty();
      auto fail = [&](const std::string &message) {
        emitError(LangError::ConstraintFail, at,
                  {entry.at ? entry.at->getName() : entry.written,
                   at ? at->getFilename() : "",
                   std::to_string(at ? at->getLine() : 0), message});
      };
      auto config =
          entry.name.empty() ? nullptr : plan.settingDecls[entry.name];
      const bool isSwitch = ResourceResolver::isSwitchSetting(config);
      const bool isFlag = config && config->getEntityType() == "platformFlag";
      // The option that gives this setting a value
      const std::string howTo =
          isFlag     ? "configurationFlag { option: " + entry.name + " }"
          : isSwitch ? "configurationSwitch { option: " + entry.name +
                           " value: on }"
                     : "configurationValue { option: " + entry.name +
                           " value: ... }";
      if (entry.kind.empty()) {
        // Only options give values, so nothing else can be listed. Options
        // already declared for the setting are suggested first
        std::string declared;
        if (auto options =
                config ? config->getCompilerProperty("declaredOptions")
                       : nullptr) {
          for (const auto &option : options->getChildren()) {
            declared += ASTQuery::valueText(option) + ", ";
          }
        }
        fail(entry.name.empty()
                 ? "'" + entry.written +
                       "' is not an option. List a configurationFlag, "
                       "configurationSwitch or configurationValue"
                 : "'" + entry.name +
                       "' is a setting, not an option. Give it with " +
                       declared + (declared.empty() ? "" : "or ") + howTo);
        continue;
      }
      if (entry.name.empty()) {
        fail("'" + entry.written +
             "' is not a setting (a resourceConfiguration)");
        continue;
      }
      if (forTest && entry.domain.empty()) {
        fail("'" + entry.test + "' has no target domain to give '" +
             entry.name + "'");
        continue;
      }
      if (entry.domain.empty() || !allDomains.count(entry.domain)) {
        fail("'" + entry.domain + "' is not a domain or test of this program");
        continue;
      }
      if (!forTest && !plan.isActive(entry.domain)) {
        fail("Nothing runs in '" + entry.domain +
             "', so its settings are not used");
        continue;
      }
      const std::string who = forTest ? entry.test : entry.domain;
      const auto &names = forTest ? plan.testSettings[entry.test].settings
                                  : plan.domainSettings[entry.domain];
      if (std::find(names.begin(), names.end(), entry.name) == names.end()) {
        fail("'" + entry.name + "' is not a setting of '" + who +
             "'. Its settings: " + namesList(names) +
             (forTest ? ". The test can require a resource that has it"
                      : ""));
        continue;
      }
      if (!givenAt.emplace(std::make_pair(who, entry.name), at).second) {
        fail("'" + entry.name + "' of '" + who + "' is given more than once");
        continue;
      }
      const auto type = entry.value ? entry.value->getNodeType() : AST::None;
      double value = 0;
      if (entry.kind == "configurationOption") {
        fail("A configurationOption gives '" + entry.name +
             "' no value. Give it with " + howTo);
        continue;
      }
      if (entry.kind == "configurationFlag") {
        if (!isFlag) {
          fail("'" + entry.name + "' is not a platformFlag. Give it with " +
               howTo);
          continue;
        }
        value = 1.0;
      } else if (entry.kind == "configurationSwitch") {
        if (!isSwitch) {
          fail("'" + entry.name +
               "' takes a number. Give it with " + howTo);
          continue;
        }
        if (type != AST::Switch) {
          fail("'" + entry.name + "' needs on or off written in place");
          continue;
        }
        value = std::static_pointer_cast<ValueNode>(entry.value)
                        ->getSwitchValue()
                    ? 1.0
                    : 0.0;
      } else {
        if (isSwitch) {
          fail("'" + entry.name + "' is on or off. Give it with " + howTo);
          continue;
        }
        if (type != AST::Int && type != AST::Real) {
          fail("'" + entry.name + "' needs a number written in place");
          continue;
        }
        value = std::static_pointer_cast<ValueNode>(entry.value)->toReal();
      }
      std::vector<double> allowed;
      if (auto values = config ? config->getPropertyValue("possibleValues")
                               : nullptr;
          values && values->getNodeType() == AST::List) {
        for (const auto &v : values->getChildren()) {
          if (v->getNodeType() == AST::Int || v->getNodeType() == AST::Real) {
            allowed.push_back(std::static_pointer_cast<ValueNode>(v)->toReal());
          }
        }
      }
      if (!allowed.empty() &&
          std::find(allowed.begin(), allowed.end(), value) == allowed.end()) {
        std::string list;
        for (double v : allowed) {
          list += (list.empty() ? "" : ", ") + number(v);
        }
        fail("'" + entry.name + "' cannot be " + number(value) +
             ". It can be: " + list);
        continue;
      }
      const double minimum =
          config ? ResourceResolver::numberProperty(config, "minimum")
                 : std::nan("");
      const double maximum =
          config ? ResourceResolver::numberProperty(config, "maximum")
                 : std::nan("");
      if ((!std::isnan(minimum) && value < minimum) ||
          (!std::isnan(maximum) && value > maximum)) {
        fail("'" + entry.name + "' cannot be " + number(value) +
             ". It can be from " + number(minimum) + " to " + number(maximum));
        continue;
      }
      // A setting fixed when the program is built is one value for the
      // whole program, and for all its tests
      auto runtime = config ? config->getPropertyValue("runtime") : nullptr;
      const bool isRuntime =
          runtime && runtime->getNodeType() == AST::Switch &&
          std::static_pointer_cast<ValueNode>(runtime)->getSwitchValue();
      if (!isRuntime && forTest) {
        fail("'" + entry.name +
             "' is fixed when the program is built, so a test cannot change "
             "it: its tests share one build");
      } else if (!isRuntime) {
        auto [it, inserted] = buildValues.emplace(
            entry.name, std::make_pair(number(value), entry.domain));
        if (!inserted && it->second.first != number(value)) {
          fail("'" + entry.name +
               "' is fixed when the program is built, so it has one value "
               "for the whole program: '" +
               it->second.second + "' gives it " + it->second.first);
        }
      }
    }
  }

  // DomainStop, DomainStart, DomainConfigure and DomainStatus name a domain
  // a driver runs, and a runtime setting of the resources it holds
  auto joined = [](const std::vector<std::string> &names) {
    std::string out;
    for (const auto &name : names) {
      out += (out.empty() ? "" : ", ") + name;
    }
    return out.empty() ? std::string("none") : out;
  };
  auto literalProperty = [](const std::shared_ptr<FunctionNode> &func,
                            const char *name) -> std::optional<std::string> {
    auto value = func->getPropertyValue(name);
    if (value && value->getNodeType() == AST::String) {
      return std::static_pointer_cast<ValueNode>(value)->getStringValue();
    }
    return std::nullopt;
  };
  auto checkDomainControl = [&](const std::shared_ptr<FunctionNode> &func) {
    const std::string op = stripQualifier(func->getName());
    if (op != "DomainStop" && op != "DomainStart" &&
        op != "DomainConfigure" && op != "DomainStatus") {
      return;
    }
    auto fail = [&](const std::string &message) {
      emitError(LangError::ConstraintFail, func,
                {op, func->getFilename(), std::to_string(func->getLine()),
                 message});
    };
    std::vector<std::string> driven;
    for (const auto &[name, driver] : plan.drivers) {
      driven.push_back(name);
    }
    auto domainName = literalProperty(func, "domain");
    if (!domainName) {
      return; // given at run time: the runtime checks it
    }
    const std::string domain = stripQualifier(*domainName);
    auto domIt = allDomains.find(domain);
    if (domIt == allDomains.end()) {
      fail("'" + domain +
           "' is not a domain of this program (it does not exist, or nothing "
           "runs in it). Domains that can be controlled: " +
           joined(driven));
      return;
    }
    if (!plan.isActive(domain)) {
      fail("Nothing runs in '" + domain +
           "', so the program does not have it. Domains that can be "
           "controlled: " +
           joined(driven));
      return;
    }
    if (!plan.drivers.count(domain)) {
      fail("'" + domain +
           "' has no driver: the application runs it, so it cannot be "
           "stopped, started or configured from the program");
      return;
    }
    if (auto controllable = domIt->second->getPropertyValue("controllable");
        controllable && controllable->getNodeType() == AST::Switch &&
        !std::static_pointer_cast<ValueNode>(controllable)->getSwitchValue()) {
      fail("'" + domain + "' is not controllable (controllable: off)");
      return;
    }
    if (op != "DomainConfigure" && op != "DomainStatus") {
      return;
    }
    auto settingName = literalProperty(func, "setting");
    if (!settingName) {
      return;
    }
    std::vector<std::string> settings;
    auto settingsIt = plan.runtimeSettings.find(domain);
    if (settingsIt != plan.runtimeSettings.end()) {
      for (const auto &setting : settingsIt->second) {
        settings.push_back(setting.name);
      }
    }
    if (op == "DomainStatus" &&
        (*settingName == "running" || *settingName == "rate")) {
      return;
    }
    if (std::find(settings.begin(), settings.end(), *settingName) ==
        settings.end()) {
      fail("'" + *settingName + "' is not a runtime setting of '" + domain +
           "'. Its settings: " + joined(settings) +
           (op == "DomainStatus" ? " (or 'running', 'rate')" : ""));
    }
  };
  std::function<void(const ASTNode &)> findControls = [&](const ASTNode &node) {
    if (!node) {
      return;
    }
    if (node->getNodeType() == AST::Function) {
      checkDomainControl(std::static_pointer_cast<FunctionNode>(node));
    }
    if (node->getNodeType() == AST::Declaration ||
        node->getNodeType() == AST::ArrayDeclaration) {
      auto decl = std::static_pointer_cast<DeclarationNode>(node);
      if (decl->getCompilerProperty("framework")) {
        return; // the framework's own modules
      }
      for (const auto &property : decl->getProperties()) {
        if (property) {
          findControls(property->getValue());
        }
      }
      return;
    }
    if (node->getNodeType() == AST::Stream) {
      auto stream = std::static_pointer_cast<StreamNode>(node);
      findControls(stream->getLeft());
      findControls(stream->getRight());
      return;
    }
    for (const auto &child : node->getChildren()) {
      findControls(child);
    }
  };
  for (const auto &node : tree->getChildren()) {
    findControls(node);
  }

  return errors;
}

std::vector<LangError>
CodeValidator::findPersistenceAndPreviousErrors(const ASTNode &tree) {
  std::vector<LangError> errors;
  if (!tree) {
    return errors;
  }

  auto makeErr = [](LangError::ErrorType type, const ASTNode &node,
                    std::vector<std::string> tokens) {
    LangError err;
    err.type = type;
    err.severity = LangError::Error;
    err.errorTokens = std::move(tokens);
    if (node) {
      err.filename = node->getFilename();
      err.lineNumber = node->getLine();
      err.columnNumber = node->getColumn();
      err.endLineNumber = node->getEndLine();
      err.endColumnNumber = node->getEndColumn();
    } else {
      err.lineNumber = -1;
    }
    return err;
  };

  auto isExplicitPersistent = [](const std::shared_ptr<DeclarationNode> &decl) {
    if (!decl) {
      return false;
    }
    auto prop = decl->getPropertyValue("persistent");
    return prop && prop->getNodeType() == AST::Switch &&
           std::static_pointer_cast<ValueNode>(prop)->getSwitchValue();
  };

  // Collect all nodes tagged with compilerProperty("previous") within a node,
  // stopping at nested Declarations unless descendIntoDecls is true.
  std::function<void(const ASTNode &, std::vector<ASTNode> &, bool)>
      collectPrevious = [&](const ASTNode &node, std::vector<ASTNode> &out,
                            bool descendIntoDecls) {
        if (!node) {
          return;
        }
        const AST::Token nt = node->getNodeType();
        if ((nt == AST::Declaration || nt == AST::ArrayDeclaration) &&
            !descendIntoDecls) {
          return;
        }
        if (node->getCompilerProperty("previous")) {
          out.push_back(node);
        }
        if (nt == AST::Array) {
          auto arr = std::static_pointer_cast<ArrayNode>(node);
          collectPrevious(arr->index(), out, descendIntoDecls);
          return;
        }
        if (nt == AST::Function) {
          auto func = std::static_pointer_cast<FunctionNode>(node);
          for (const auto &prop : func->getProperties()) {
            if (prop) {
              collectPrevious(prop->getValue(), out, descendIntoDecls);
            }
          }
          return;
        }
        if (nt == AST::Declaration || nt == AST::ArrayDeclaration) {
          auto decl = std::static_pointer_cast<DeclarationNode>(node);
          for (const auto &prop : decl->getProperties()) {
            if (prop) {
              collectPrevious(prop->getValue(), out, descendIntoDecls);
            }
          }
          return;
        }
        for (const auto &child : node->getChildren()) {
          collectPrevious(child, out, descendIntoDecls);
        }
      };

  // The .previous reads in the inline reactions and loops a node calls. Their
  // bodies run in place and name the entities of the container around them,
  // so its rules hold for these reads too.
  std::function<void(const ASTNode &, std::vector<ASTNode> &,
                     const ScopeStack &)>
      collectInlinePrevious = [&](const ASTNode &node,
                                  std::vector<ASTNode> &out,
                                  const ScopeStack &scope) {
        if (!node) {
          return;
        }
        if (node->getNodeType() == AST::List) {
          for (const auto &c : node->getChildren()) {
            collectInlinePrevious(c, out, scope);
          }
          return;
        }
        if (node->getNodeType() != AST::Function) {
          return;
        }
        auto body = ASTQuery::findDeclarationForNode(node, scope, tree);
        if (!body || !body->getCompilerProperty("anonymous") ||
            (body->getEntityType() != "reaction" &&
             body->getEntityType() != "loop")) {
          return;
        }
        auto streams = body->getPropertyValue("streams");
        if (!streams) {
          return;
        }
        std::set<std::string> locals;
        ScopeStack innerScope = scope;
        if (auto ents = body->getPropertyValue("entities")) {
          innerScope.push_back({body, ents->getChildren()});
          for (const auto &ent : ents->getChildren()) {
            locals.insert(ASTQuery::getNodeName(ent));
          }
        }
        std::vector<ASTNode> found;
        collectPrevious(streams, found, /*descendIntoDecls=*/false);
        for (const auto &s : streams->getChildren()) {
          if (!s || s->getNodeType() != AST::Stream) {
            continue;
          }
          StreamNodeIterator it(std::static_pointer_cast<StreamNode>(s));
          while (auto n = it.next()) {
            collectInlinePrevious(n, found, innerScope);
          }
        }
        for (const auto &pn : found) {
          if (!locals.count(ASTQuery::getNodeName(pn))) {
            out.push_back(pn);
          }
        }
      };

  // Collect entity names written by a stream (and by any reaction/loop it calls)
  std::function<void(const ASTNode &, std::set<std::string> &,
                     const ScopeStack &)>
      collectWrittenNames = [&](const ASTNode &node,
                                std::set<std::string> &out,
                                const ScopeStack &scope) {
        if (!node) {
          return;
        }
        const AST::Token nt = node->getNodeType();
        if (nt == AST::List) {
          for (const auto &c : node->getChildren()) {
            collectWrittenNames(c, out, scope);
          }
        } else if (nt == AST::Array) {
          const std::string name = ASTQuery::getNodeName(node);
          if (!name.empty()) {
            out.insert(name);
          }
        } else if (nt == AST::Function) {
          auto funcDecl = ASTQuery::findDeclarationForNode(node, scope, tree);
          if (funcDecl && (funcDecl->getEntityType() == "reaction" ||
                           funcDecl->getEntityType() == "loop")) {
            if (auto nestedStreams = funcDecl->getPropertyValue("streams")) {
              ScopeStack innerScope = scope;
              if (auto ents = funcDecl->getPropertyValue("entities")) {
                innerScope.push_back({funcDecl, ents->getChildren()});
              }
              for (const auto &s : nestedStreams->getChildren()) {
                if (!s || s->getNodeType() != AST::Stream) {
                  continue;
                }
                StreamNodeIterator it(std::static_pointer_cast<StreamNode>(s));
                bool first = true;
                while (auto n = it.next()) {
                  if (!first) {
                    collectWrittenNames(n, out, innerScope);
                  } else if (n->getNodeType() == AST::Function) {
                    collectWrittenNames(n, out, innerScope);
                  }
                  first = false;
                }
              }
            }
          }
        } else if (nt != AST::Expression && nt != AST::Declaration &&
                   nt != AST::ArrayDeclaration) {
          const std::string name = ASTQuery::getNodeName(node);
          if (!name.empty()) {
            out.insert(name);
          }
        }
      };

  // Check PreviousAfterWrite across a list of streams in text order
  auto checkStreamsOrder = [&](const std::vector<ASTNode> &streams,
                               const ScopeStack &scope) {
    std::map<std::string, int> writtenAtLine;
    for (const auto &stream : streams) {
      if (!stream || stream->getNodeType() != AST::Stream) {
        continue;
      }
      StreamNodeIterator it(std::static_pointer_cast<StreamNode>(stream));
      bool isFirst = true;
      while (auto node = it.next()) {
        if (isFirst) {
          std::vector<ASTNode> prevNodes;
          collectPrevious(node, prevNodes, /*descendIntoDecls=*/false);
          collectInlinePrevious(node, prevNodes, scope);
          for (const auto &pn : prevNodes) {
            const std::string name = ASTQuery::getNodeName(pn);
            auto found = writtenAtLine.find(name);
            if (found != writtenAtLine.end()) {
              errors.push_back(makeErr(LangError::PreviousAfterWrite, pn,
                                       {name, std::to_string(found->second)}));
            }
          }
          if (node->getNodeType() == AST::Function) {
            std::set<std::string> w;
            collectWrittenNames(node, w, scope);
            for (const auto &name : w) {
              writtenAtLine.emplace(name, stream->getLine());
            }
          }
        } else {
          // Mid-stream / target node: function properties and array indices are
          // reads, so check .previous against writes so far (including earlier
          // nodes in this same stream), then record writes.
          if (node->getNodeType() == AST::Function ||
              node->getNodeType() == AST::List) {
            std::vector<ASTNode> prevNodes;
            if (node->getNodeType() == AST::Function) {
              collectPrevious(node, prevNodes, /*descendIntoDecls=*/false);
            }
            collectInlinePrevious(node, prevNodes, scope);
            for (const auto &pn : prevNodes) {
              const std::string name = ASTQuery::getNodeName(pn);
              auto found = writtenAtLine.find(name);
              if (found != writtenAtLine.end()) {
                errors.push_back(
                    makeErr(LangError::PreviousAfterWrite, pn,
                            {name, std::to_string(found->second)}));
              }
            }
          } else if (node->getNodeType() == AST::Array) {
            auto arr = std::static_pointer_cast<ArrayNode>(node);
            std::vector<ASTNode> prevNodes;
            collectPrevious(arr->index(), prevNodes,
                            /*descendIntoDecls=*/false);
            for (const auto &pn : prevNodes) {
              const std::string name = ASTQuery::getNodeName(pn);
              auto found = writtenAtLine.find(name);
              if (found != writtenAtLine.end()) {
                errors.push_back(
                    makeErr(LangError::PreviousAfterWrite, pn,
                            {name, std::to_string(found->second)}));
              }
            }
          }
          std::set<std::string> w;
          collectWrittenNames(node, w, scope);
          for (const auto &name : w) {
            writtenAtLine.emplace(name, stream->getLine());
          }
        }
        isFirst = false;
      }
    }
  };

  // Walk all declarations (modules, domains, reactions, loops, etc.)
  std::function<void(const ASTNode &, ScopeStack &)> walkDecl =
      [&](const ASTNode &node, ScopeStack &scope) {
        if (!node) {
          return;
        }
        const AST::Token nt = node->getNodeType();
        if (nt != AST::Declaration && nt != AST::ArrayDeclaration) {
          for (const auto &child : node->getChildren()) {
            walkDecl(child, scope);
          }
          return;
        }

        auto decl = std::static_pointer_cast<DeclarationNode>(node);
        const std::string kind = decl->getEntityType();
        const std::string containerName = decl->getName();
        auto entitiesList = decl->getPropertyValue("entities");

        // 1. Module port entities: disallow persistent: on and .previous
        if (kind == "module") {
          std::set<std::string> portEntities;
          if (auto portsList = decl->getPropertyValue("ports")) {
            for (const auto &portNode : portsList->getChildren()) {
              if (!portNode || portNode->getNodeType() != AST::Declaration) {
                continue;
              }
              auto portDecl =
                  std::static_pointer_cast<DeclarationNode>(portNode);
              if (auto portEnt = portDecl->getPropertyValue("entity")) {
                const std::string entName = ASTQuery::getNodeName(portEnt);
                if (!entName.empty()) {
                  portEntities.insert(entName);
                }
              }
            }
          }
          if (!portEntities.empty()) {
            if (entitiesList) {
              for (const auto &ent : entitiesList->getChildren()) {
                if (!ent || (ent->getNodeType() != AST::Declaration &&
                             ent->getNodeType() != AST::ArrayDeclaration)) {
                  continue;
                }
                auto entDecl = std::static_pointer_cast<DeclarationNode>(ent);
                if (portEntities.count(entDecl->getName()) &&
                    isExplicitPersistent(entDecl)) {
                  errors.push_back(makeErr(LangError::PersistentOnPortEntity,
                                           entDecl,
                                           {entDecl->getName(), containerName}));
                }
              }
            }
            if (auto streamsList = decl->getPropertyValue("streams")) {
              std::vector<ASTNode> prevNodes;
              collectPrevious(streamsList, prevNodes,
                              /*descendIntoDecls=*/true);
              ScopeStack innerScope = scope;
              if (entitiesList) {
                innerScope.push_back({decl, entitiesList->getChildren()});
              }
              for (const auto &s : streamsList->getChildren()) {
                if (!s || s->getNodeType() != AST::Stream) {
                  continue;
                }
                StreamNodeIterator it(std::static_pointer_cast<StreamNode>(s));
                while (auto n = it.next()) {
                  collectInlinePrevious(n, prevNodes, innerScope);
                }
              }
              for (const auto &pn : prevNodes) {
                const std::string name = ASTQuery::getNodeName(pn);
                if (portEntities.count(name)) {
                  errors.push_back(makeErr(LangError::PreviousOnPortEntity, pn,
                                           {name, containerName}));
                }
              }
            }
          }
        }

        // 2. Stateless containers (reaction, loop): disallow persistent: on
        //    and .previous on their local entities
        if (kind == "reaction" || kind == "loop") {
          std::set<std::string> localEntities;
          if (entitiesList) {
            for (const auto &ent : entitiesList->getChildren()) {
              if (!ent || (ent->getNodeType() != AST::Declaration &&
                           ent->getNodeType() != AST::ArrayDeclaration)) {
                continue;
              }
              auto entDecl = std::static_pointer_cast<DeclarationNode>(ent);
              localEntities.insert(entDecl->getName());
              if (isExplicitPersistent(entDecl)) {
                errors.push_back(
                    makeErr(LangError::PersistentInStatelessContainer, entDecl,
                            {entDecl->getName(), kind, containerName}));
              }
            }
          }
          if (!localEntities.empty()) {
            if (auto streamsList = decl->getPropertyValue("streams")) {
              std::vector<ASTNode> prevNodes;
              collectPrevious(streamsList, prevNodes,
                              /*descendIntoDecls=*/false);
              for (const auto &pn : prevNodes) {
                const std::string name = ASTQuery::getNodeName(pn);
                if (localEntities.count(name)) {
                  errors.push_back(
                      makeErr(LangError::PreviousInStatelessContainer, pn,
                              {name, kind, containerName}));
                }
              }
            }
          }
        }

        // Push scope and check stream ordering + recurse into nested decls
        bool pushed = false;
        if (entitiesList && entitiesList->getNodeType() == AST::List) {
          scope.push_back({decl, entitiesList->getChildren()});
          pushed = true;
        }
        if (auto streamsList = decl->getPropertyValue("streams")) {
          checkStreamsOrder(streamsList->getChildren(), scope);
        }
        for (const auto &prop : decl->getProperties()) {
          if (prop && prop->getValue()) {
            walkDecl(prop->getValue(), scope);
          }
        }
        if (pushed) {
          scope.pop_back();
        }
      };

  ScopeStack scope;
  std::vector<ASTNode> rootStreams;
  for (const auto &child : tree->getChildren()) {
    if (!child) {
      continue;
    }
    if (child->getNodeType() == AST::Stream) {
      rootStreams.push_back(child);
    }
    walkDecl(child, scope);
  }
  if (!rootStreams.empty()) {
    checkStreamsOrder(rootStreams, scope);
  }

  return errors;
}

void CodeValidator::validate() {
  m_errors.clear();
  m_warnings.clear();
  if (!m_tree) {
    return;
  }

  ASTValidation::validatePlatform(m_tree, m_errors);
  ASTValidation::validateTypes(m_tree, m_errors, {}, m_tree, {}, "");
  ASTValidation::validateShadowing(m_tree, m_errors);
  ASTValidation::validateDataTypes(m_tree, m_errors);
  m_warnings = findLossyConversions(m_tree);

  ASTValidation::validateArrayIndices(m_tree, m_errors);
  validateArraySizes(m_tree, m_errors, {});
  validateArrayBounds(m_tree, m_errors, {});
  ASTValidation::validateSymbolUniqueness({{nullptr, m_tree->getChildren()}},
                                          m_tree, m_errors);
  validateStreamSizes(m_tree, m_errors, {});
  appendDiagnostics(m_errors, findBroadcastMismatches(m_tree));
  appendDiagnostics(m_errors, ASTValidation::findConstantRewrites(m_tree));
  appendDiagnostics(m_errors, findUnsizedPorts(m_tree));
  appendDiagnostics(m_errors, ASTValidation::findReactionMainInputs(m_tree));
  appendDiagnostics(m_errors, findInvalidCrossDomainAccess(m_tree));
  appendDiagnostics(m_errors, findDefaultsNotReady(m_tree));
  appendDiagnostics(m_errors, findUndeclaredPortEntities(m_tree));
  appendDiagnostics(m_errors, findUnwrittenTerminateWhen(m_tree));
  validateLoopIteratorTripCounts(m_tree, m_errors);
  appendDiagnostics(m_errors,
                    ASTValidation::findInvalidConnectionProperties(m_tree));
  appendDiagnostics(m_errors, findResourceErrors(m_tree));
  appendDiagnostics(m_errors, findPersistenceAndPreviousErrors(m_tree));
  validateRates(m_tree);
  validateConstraints(m_tree);

  // Checks shared with ASTValidation put their warnings among the errors
  auto firstWarning = std::stable_partition(
      m_errors.begin(), m_errors.end(), [](const LangError &diagnostic) {
        return diagnostic.severity != LangError::Warning;
      });
  m_warnings.insert(m_warnings.end(), firstWarning, m_errors.end());
  m_errors.erase(firstWarning, m_errors.end());

  sortDiagnostics();
}

void CodeValidator::validateLoopIteratorTripCounts(
    const ASTNode &tree, std::vector<LangError> &errors) {
  auto validateLoopDeclIterators =
      [&](const std::shared_ptr<DeclarationNode> &decl,
          const std::shared_ptr<FunctionNode> &callFunc) {
        auto entities = decl->getPropertyValue("entities");
        if (!entities || entities->getNodeType() != AST::List) {
          return;
        }
        ScopeStack loopScope = {{decl, entities->getChildren()}};
        const std::string inPort = mainPortName(decl, "mainInputPort");
        const std::string outPort = mainPortName(decl, "mainOutputPort");
        std::string inPortEntity;
        std::string outPortEntity;
        if (auto ports = decl->getPropertyValue("ports")) {
          for (const auto &p : ports->getChildren()) {
            if (!p || p->getNodeType() != AST::Declaration) {
              continue;
            }
            auto pd = std::static_pointer_cast<DeclarationNode>(p);
            if (pd->getEntityType() == "mainInputPort") {
              if (auto pb = pd->getPropertyValue("entity")) {
                inPortEntity = ASTQuery::getNodeName(pb);
              }
            } else if (pd->getEntityType() == "mainOutputPort") {
              if (auto pb = pd->getPropertyValue("entity")) {
                outPortEntity = ASTQuery::getNodeName(pb);
              }
            }
          }
        }

        struct IteratorTripInfo {
          std::shared_ptr<DeclarationNode> decl;
          int64_t trips;
          bool usedCallSitePort;
        };
        std::vector<IteratorTripInfo> iterators;
        bool anyCallSitePort = false;

        for (const auto &child : entities->getChildren()) {
          if (!child || child->getNodeType() != AST::Declaration) {
            continue;
          }
          auto itDecl = std::static_pointer_cast<DeclarationNode>(child);
          if (itDecl->getEntityType() != "iterator") {
            continue;
          }
          auto entityProp = itDecl->getPropertyValue("entity");
          if (!entityProp || entityProp->getNodeType() == AST::None) {
            continue;
          }
          auto targetDecl =
              ASTQuery::findDeclarationForNode(entityProp, loopScope, tree);
          if (!targetDecl) {
            continue;
          }

          int64_t entitySize = -1;
          bool thisUsedCallSitePort = false;
          if (targetDecl->getNodeType() == AST::ArrayDeclaration) {
            std::vector<LangError> szErrors;
            int sz = ASTQuery::getEntityDeclaredSize(targetDecl, loopScope,
                                                     tree, &szErrors);
            if (szErrors.empty() && sz > 0) {
              entitySize = sz;
            } else if (callFunc) {
              auto arrIdx = targetDecl->getArrayIndex();
              if (arrIdx && arrIdx->index() &&
                  !arrIdx->index()->getChildren().empty()) {
                auto idxNode = arrIdx->index()->getChildren()[0];
                if (idxNode && idxNode->getNodeType() == AST::MemberAccess) {
                  auto ma = std::static_pointer_cast<MemberAccessNode>(idxNode);
                  if (ma->getPropertyName() == "size") {
                    if ((!inPort.empty() && ma->getEntity() == inPort) ||
                        (!inPortEntity.empty() &&
                         ma->getEntity() == inPortEntity)) {
                      if (auto inBlk =
                              callFunc->getCompilerProperty("inputEntity")) {
                        int inSz = CodeAnalysis::getNodeNumOutputs(inBlk, {},
                                                                   tree);
                        if (inSz > 0) {
                          entitySize = inSz;
                          thisUsedCallSitePort = true;
                        }
                      }
                    } else if ((!outPort.empty() &&
                                ma->getEntity() == outPort) ||
                               (!outPortEntity.empty() &&
                                ma->getEntity() == outPortEntity)) {
                      if (auto outBlk =
                              callFunc->getCompilerProperty("outputEntity")) {
                        int outSz = CodeAnalysis::getNodeNumInputs(outBlk, {},
                                                                   tree);
                        if (outSz > 0) {
                          entitySize = outSz;
                          thisUsedCallSitePort = true;
                        }
                      }
                    }
                  }
                }
              }
            }
          } else if (targetDecl->getEntityType() == "buffer") {
            int sz =
                CodeAnalysis::getTypeNumOutputs(targetDecl, loopScope, tree);
            if (sz > 0) {
              entitySize = sz;
            }
          }
          if (entitySize <= 0) {
            continue;
          }

          int64_t offsetVal = 0;
          if (auto offProp = itDecl->getPropertyValue("offset")) {
            if (offProp->getNodeType() != AST::None) {
              std::vector<LangError> evalErrs;
              int64_t v = ASTFunctions::evaluateConstInteger(
                  offProp, loopScope, tree, &evalErrs);
              if (!evalErrs.empty()) {
                continue;
              }
              offsetVal = v;
            }
          }
          int64_t strideVal = 1;
          if (auto strProp = itDecl->getPropertyValue("stride")) {
            if (strProp->getNodeType() != AST::None) {
              std::vector<LangError> evalErrs;
              int64_t v = ASTFunctions::evaluateConstInteger(
                  strProp, loopScope, tree, &evalErrs);
              if (!evalErrs.empty() || v <= 0) {
                continue;
              }
              strideVal = v;
            }
          }
          int64_t trips =
              (entitySize > offsetVal)
                  ? (entitySize - offsetVal + strideVal - 1) / strideVal
                  : 0;
          anyCallSitePort |= thisUsedCallSitePort;
          iterators.push_back({itDecl, trips, thisUsedCallSitePort});
        }

        if (iterators.size() <= 1) {
          return;
        }
        if (callFunc && !anyCallSitePort) {
          return;
        }
        const int64_t expectedTrips = iterators.front().trips;
        for (size_t i = 1; i < iterators.size(); ++i) {
          if (iterators[i].trips != expectedTrips) {
            LangError error;
            error.type = LangError::ArraySizeMismatch;
            if (callFunc) {
              callFunc->copyLocationTo(error);
            } else {
              iterators[i].decl->copyLocationTo(error);
            }
            error.errorTokens.push_back(iterators[i].decl->getName());
            error.errorTokens.push_back(std::to_string(expectedTrips));
            error.errorTokens.push_back(std::to_string(iterators[i].trips));
            errors.push_back(error);
          }
        }
      };

  std::function<void(const ASTNode &)> checkLoopIterators =
      [&](const ASTNode &node) {
        if (!node) {
          return;
        }
        if (node->getNodeType() == AST::Declaration) {
          auto decl = std::static_pointer_cast<DeclarationNode>(node);
          if (decl->getEntityType() == "loop") {
            validateLoopDeclIterators(decl, nullptr);
          }
          if (auto entities = decl->getPropertyValue("entities")) {
            for (const auto &b : entities->getChildren()) {
              checkLoopIterators(b);
            }
          }
          if (auto streams = decl->getPropertyValue("streams")) {
            for (const auto &s : streams->getChildren()) {
              checkLoopIterators(s);
            }
          }
          return;
        }
        if (node->getNodeType() == AST::Function) {
          auto func = std::static_pointer_cast<FunctionNode>(node);
          auto decl = ASTQuery::findDeclarationForNode(func, {}, tree);
          if (decl && decl->getEntityType() == "loop") {
            validateLoopDeclIterators(decl, func);
          }
          for (const auto &prop : func->getProperties()) {
            if (prop && prop->getValue()) {
              checkLoopIterators(prop->getValue());
            }
          }
          return;
        }
        if (node->getNodeType() == AST::Stream) {
          auto stream = std::static_pointer_cast<StreamNode>(node);
          checkLoopIterators(stream->getLeft());
          checkLoopIterators(stream->getRight());
          return;
        }
        for (const auto &child : node->getChildren()) {
          checkLoopIterators(child);
        }
      };
  checkLoopIterators(tree);
}

void CodeValidator::validateArraySizes(const ASTNode &node,
                                       std::vector<LangError> &errors,
                                       const ScopeStack &scope) {
  if (!node) {
    return;
  }
  if (node->getNodeType() == AST::ArrayDeclaration) {
    auto declaration = std::static_pointer_cast<DeclarationNode>(node);
    int size =
        ASTQuery::getEntityDeclaredSize(declaration, scope, m_tree, &errors);
    int datasize = getEntityDataSize(declaration, scope, &errors);
    if (size != datasize && datasize > 1) {
      LangError error;
      error.type = LangError::ArraySizeMismatch;
      node->copyLocationTo(error);
      error.errorTokens.push_back(
          declaration->getArrayIndex() ? declaration->getArrayIndex()->getName()
                                       : declaration->getName());
      error.errorTokens.push_back(std::to_string(size));
      error.errorTokens.push_back(std::to_string(datasize));
      errors.push_back(error);
    }
  }
  // Inside a declaration its own members are in scope: a module's array
  // sized by a constant the module declares
  ScopeStack childScope = scope;
  if (node->getNodeType() == AST::Declaration ||
      node->getNodeType() == AST::ArrayDeclaration) {
    auto decl = std::static_pointer_cast<DeclarationNode>(node);
    auto members = ASTQuery::getModuleEntities(decl);
    if (!members.empty()) {
      childScope.push_back({decl, members});
    }
  }
  for (const ASTNode &child : node->getChildren()) {
    validateArraySizes(child, errors, childScope);
  }
}

void CodeValidator::validateArrayBounds(const ASTNode &node,
                                        std::vector<LangError> &errors,
                                        const ScopeStack &scope,
                                        bool isWriteTarget) {
  if (!node) {
    return;
  }

  if (node->getNodeType() == AST::Declaration ||
      node->getNodeType() == AST::ArrayDeclaration) {
    auto decl = std::static_pointer_cast<DeclarationNode>(node);
    if (decl->getEntityType() == "connection") {
      return;
    }
    ScopeStack childScope = scope;
    auto members = ASTQuery::getModuleEntities(decl);
    if (members.empty()) {
      members = ASTQuery::getStateMachineEntities(decl);
    }
    if (!members.empty()) {
      childScope.push_back({decl, members});
    }
    if (node->getNodeType() == AST::ArrayDeclaration) {
      // decl->getArrayIndex() is the declared size specifier, not an element
      // access; only validate expressions inside its size list.
      if (auto arrIdx = decl->getArrayIndex(); arrIdx && arrIdx->index()) {
        for (const auto &idxChild : arrIdx->index()->getChildren()) {
          validateArrayBounds(idxChild, errors, childScope, false);
        }
      }
      for (const auto &prop : decl->getProperties()) {
        if (prop && prop->getValue()) {
          validateArrayBounds(prop->getValue(), errors, childScope, false);
        }
      }
      return;
    }
    for (const ASTNode &child : node->getChildren()) {
      validateArrayBounds(child, errors, childScope, false);
    }
    return;
  }

  if (node->getNodeType() == AST::Stream) {
    auto stream = std::static_pointer_cast<StreamNode>(node);
    validateArrayBounds(stream->getLeft(), errors, scope, isWriteTarget);
    validateArrayBounds(stream->getRight(), errors, scope, true);
    return;
  }

  if (node->getNodeType() == AST::Function) {
    auto func = std::static_pointer_cast<FunctionNode>(node);
    for (const auto &prop : func->getProperties()) {
      if (prop && prop->getValue()) {
        validateArrayBounds(prop->getValue(), errors, scope, false);
      }
    }
    return;
  }

  if (node->getNodeType() == AST::Expression) {
    for (const ASTNode &child : node->getChildren()) {
      validateArrayBounds(child, errors, scope, false);
    }
    return;
  }

  if (node->getNodeType() == AST::List) {
    for (const ASTNode &child : node->getChildren()) {
      validateArrayBounds(child, errors, scope, isWriteTarget);
    }
    return;
  }

  if (node->getNodeType() == AST::Array) {
    auto arrayNode = std::static_pointer_cast<ArrayNode>(node);
    auto indexList = arrayNode->index();
    if (!indexList) {
      return;
    }
    for (const auto &idx : indexList->getChildren()) {
      validateArrayBounds(idx, errors, scope, false);
    }

    auto targetDecl = ASTQuery::findDeclarationForNode(arrayNode, scope, m_tree);
    bool hasStaticSize = false;
    int64_t declSize = -1;
    if (targetDecl &&
        (targetDecl->getNodeType() == AST::ArrayDeclaration ||
         targetDecl->getEntityType() == "buffer" ||
         ASTQuery::isGenerator(targetDecl))) {
      std::vector<LangError> szErrors;
      int sz = ASTQuery::getEntityDeclaredSize(targetDecl, scope, m_tree,
                                               &szErrors);
      if (szErrors.empty() && sz >= 0) {
        hasStaticSize = true;
        declSize = sz;
      }
    }

    auto emitOutOfBounds = [&](const std::string &idxToken) {
      LangError error;
      error.type = LangError::ArrayIndexOutOfBounds;
      arrayNode->copyLocationTo(error);
      error.errorTokens.push_back(arrayNode->getName());
      error.errorTokens.push_back(idxToken);
      if (hasStaticSize) {
        error.errorTokens.push_back(std::to_string(declSize));
      }
      errors.push_back(error);
    };

    for (const auto &idx : indexList->getChildren()) {
      if (!idx) {
        continue;
      }
      if (idx->getNodeType() == AST::Range) {
        auto range = std::static_pointer_cast<RangeNode>(idx);
        std::vector<LangError> startErrs;
        std::vector<LangError> endErrs;
        int64_t start = ASTFunctions::evaluateConstInteger(
            range->startIndex(), scope, m_tree, &startErrs);
        int64_t end = ASTFunctions::evaluateConstInteger(
            range->endIndex(), scope, m_tree, &endErrs);
        const bool badStart =
            startErrs.empty() &&
            (start < 0 || (hasStaticSize && start >= declSize));
        const bool badEnd =
            endErrs.empty() &&
            (end < 0 || (hasStaticSize && end >= declSize));
        const bool inverted =
            startErrs.empty() && endErrs.empty() && start > end;
        if (badStart || badEnd || inverted) {
          const std::string tok =
              (startErrs.empty() ? std::to_string(start) : "?") + ":" +
              (endErrs.empty() ? std::to_string(end) : "?");
          emitOutOfBounds(tok);
        }
      } else if (idx->getNodeType() == AST::GeneratorRange) {
        auto genRange = std::static_pointer_cast<GeneratorRangeNode>(idx);
        std::vector<LangError> startErrs;
        std::vector<LangError> endErrs;
        std::vector<LangError> stepErrs;
        int64_t start = ASTFunctions::evaluateConstInteger(
            genRange->startIndex(), scope, m_tree, &startErrs);
        int64_t end = ASTFunctions::evaluateConstInteger(
            genRange->endIndex(), scope, m_tree, &endErrs);
        int64_t step = 1;
        if (genRange->stepIndex()) {
          step = ASTFunctions::evaluateConstInteger(
              genRange->stepIndex(), scope, m_tree, &stepErrs);
        }
        if (startErrs.empty() && endErrs.empty() && stepErrs.empty() &&
            step != 0) {
          auto isOob = [&](int64_t v) {
            return (v < 0 && isWriteTarget) ||
                   (v >= 0 && hasStaticSize && v >= declSize);
          };
          if (step > 0 && end >= start) {
            for (int64_t v = start; v <= end; v += step) {
              if (isOob(v)) {
                emitOutOfBounds(std::to_string(v));
                break;
              }
            }
          } else if (step < 0 && end <= start) {
            for (int64_t v = start; v >= end; v += step) {
              if (isOob(v)) {
                emitOutOfBounds(std::to_string(v));
                break;
              }
            }
          }
        }
      } else {
        std::vector<LangError> evalErrs;
        int64_t k =
            ASTFunctions::evaluateConstInteger(idx, scope, m_tree, &evalErrs);
        if (evalErrs.empty()) {
          // Negative constant reads fold to 0 / off; negative constant writes
          // and non-negative indices >= N are compile-time errors.
          if ((k < 0 && isWriteTarget) ||
              (k >= 0 && hasStaticSize && k >= declSize)) {
            emitOutOfBounds(std::to_string(k));
          }
        }
      }
    }
    return;
  }

  for (const ASTNode &child : node->getChildren()) {
    validateArrayBounds(child, errors, scope, false);
  }
}

void CodeValidator::validateStreamSizes(const ASTNode &tree,
                                        std::vector<LangError> &errors,
                                        const ScopeStack &scope) {
  if (!tree) {
    return;
  }
  for (const ASTNode &node : tree->getChildren()) {
    if (!node) {
      continue;
    }
    if (node->getNodeType() == AST::Stream) {
      validateStreamInputSize(static_cast<StreamNode *>(node.get()), errors,
                              scope);
    } else if (node->getNodeType() == AST::Declaration) {
      auto decl = std::static_pointer_cast<DeclarationNode>(node);
      if (decl->getEntityType() == "module" ||
          decl->getEntityType() == "reaction" ||
          decl->getEntityType() == "loop") {
        auto entitiesNode = decl->getPropertyValue("entities");
        auto streamsNode = decl->getPropertyValue("streams");
        ScopeStack subScope = scope;
        subScope.push_back(
            {decl, entitiesNode ? entitiesNode->getChildren()
                                : std::vector<ASTNode>{}});
        if (streamsNode) {
          for (const auto &streamChild : streamsNode->getChildren()) {
            if (streamChild && streamChild->getNodeType() == AST::Stream) {
              validateStreamInputSize(
                  static_cast<StreamNode *>(streamChild.get()), errors,
                  subScope);
            }
          }
        }
        if (entitiesNode) {
          validateStreamSizes(entitiesNode, errors, subScope);
        }
      }
    }
  }
}

void CodeValidator::validateRates(const ASTNode &tree) {
  if ((m_options & NO_RATE_VALIDATION) == 0 && tree) {
    for (const ASTNode &node : tree->getChildren()) {
      validateNodeRate(node, tree);
    }
  }
}

void CodeValidator::validateConstraints(const ASTNode &tree) {
  if (!tree) {
    return;
  }
  for (const ASTNode &node : tree->getChildren()) {
    if (node && node->getNodeType() == AST::Stream) {
      validateConstraintsForStream(std::static_pointer_cast<StreamNode>(node),
                                   ScopeStack(), tree);
    } else if (node && node->getNodeType() == AST::Declaration) {
      auto decl = std::static_pointer_cast<DeclarationNode>(node);
      if (decl->getEntityType() == "module" ||
          decl->getEntityType() == "reaction" ||
          decl->getEntityType() == "loop") {
        auto entitiesNode = decl->getPropertyValue("entities");
        auto streamsNode = decl->getPropertyValue("streams");
        if (streamsNode) {
          ScopeStack subScope = {
              {decl, entitiesNode ? entitiesNode->getChildren()
                                  : std::vector<ASTNode>{}}};
          m_inCallableBody = true;
          for (const auto &streamChild : streamsNode->getChildren()) {
            if (streamChild && streamChild->getNodeType() == AST::Stream) {
              validateConstraintsForStream(
                  std::static_pointer_cast<StreamNode>(streamChild), subScope,
                  tree);
            }
          }
          m_inCallableBody = false;
        }
      } else if (decl->getEntityType() == "state") {
        validateStateConstraints(decl, ScopeStack(), tree);
      }
    }
  }
}

// A state's streams run when the domain that ticks its machine does: a
// block they call that needs a rate has none in an event domain.
void CodeValidator::validateStateConstraints(
    const std::shared_ptr<DeclarationNode> &state, ScopeStack scope,
    const ASTNode &tree) {
  auto entitiesNode = state->getPropertyValue("entities");
  scope.push_back({state, entitiesNode && entitiesNode->getNodeType() ==
                                              AST::List
                              ? entitiesNode->getChildren()
                              : std::vector<ASTNode>{}});
  for (const char *streamsName : {"onEntry", "onProcess", "onExit"}) {
    auto streamsNode = state->getPropertyValue(streamsName);
    if (!streamsNode) {
      continue;
    }
    for (const auto &streamChild : streamsNode->getChildren()) {
      if (streamChild && streamChild->getNodeType() == AST::Stream) {
        validateConstraintsForStream(
            std::static_pointer_cast<StreamNode>(streamChild), scope, tree);
      }
    }
  }
  // States declared inside it. A state it names is declared, and checked,
  // where it is.
  if (auto states = state->getPropertyValue("states")) {
    for (const auto &child : states->getChildren()) {
      if (child && child->getNodeType() == AST::Declaration &&
          std::static_pointer_cast<DeclarationNode>(child)->getEntityType() ==
              "state") {
        validateStateConstraints(
            std::static_pointer_cast<DeclarationNode>(child), scope, tree);
      }
    }
  }
}

void CodeValidator::validateNodeRate(const ASTNode &node, const ASTNode &tree) {
  if (!node) {
    return;
  }
  if (node->getNodeType() == AST::Declaration ||
      node->getNodeType() == AST::ArrayDeclaration) {
    auto decl = std::static_pointer_cast<DeclarationNode>(node);
    if (decl->getEntityType() == "_domainDefinition" ||
        decl->getEntityType() == "gameDefinition") {
      for (const char *portListName : {"inputs", "outputs"}) {
        ASTNode portList = decl->getPropertyValue(portListName);
        if (portList && portList->getNodeType() == AST::List) {
          for (const ASTNode &portDecl : portList->getChildren()) {
            validateNodeRate(portDecl, tree);
          }
        }
      }
      return;
    }
    if (decl->getEntityType() == "signal" ||
        decl->getEntityType() == "switch") {
      ASTNode rateNode = decl->getPropertyValue("rate");
      bool isPropagated = decl->getCompilerProperty("ratePropagated") != nullptr;
      ASTNode domNode = CodeAnalysis::getNodeDomain(decl, {}, tree);
      std::shared_ptr<DeclarationNode> domDecl;
      if (domNode) {
        std::string domId = ASTQuery::getDomainIdentifier(domNode, {}, tree);
        if (!domId.empty()) {
          domDecl = ASTQuery::findDomainDeclaration(domId, tree);
        }
      }
      if (rateNode && rateNode->getNodeType() != AST::None) {
        double rate = CodeAnalysis::getNodeRate(decl, {}, tree);
        if (!isPropagated && rate <= 0) {
          LangError error;
          error.type = LangError::UnresolvedRate;
          (rateNode->getLine() > 0 ? rateNode : node)->copyLocationTo(error);
          error.errorTokens.push_back(decl->getName());
          m_errors.push_back(error);
        } else if (!isPropagated && rate > 0 && domDecl) {
          double domRate = ASTQuery::getDomainDefaultRate(domDecl);
          if (domRate <= 0) {
            LangError warning;
            warning.type = LangError::IgnoredRateInOneShotDomain;
            warning.severity = LangError::Warning;
            (rateNode->getLine() > 0 ? rateNode : node)
                ->copyLocationTo(warning);
            warning.errorTokens.push_back(decl->getName());
            warning.errorTokens.push_back(domDecl->getName());
            m_warnings.push_back(warning);
          }
        }
      }
    }
  } else if (node->getNodeType() == AST::Entity ||
             node->getNodeType() == AST::Array) {
    ASTNode domNode = CodeAnalysis::getNodeDomain(node, {}, tree);
    if (domNode) {
      std::string domId = ASTQuery::getDomainIdentifier(domNode, {}, tree);
      auto domDecl = !domId.empty()
                         ? ASTQuery::findDomainDeclaration(domId, tree)
                         : nullptr;
      if (domDecl && ASTQuery::getDomainDefaultRate(domDecl) > 0) {
        auto decl = ASTQuery::findDeclarationForNode(node, {}, tree);
        if (decl && (decl->getEntityType() == "signal" ||
                     decl->getEntityType() == "switch")) {
          double rate = CodeAnalysis::getNodeRate(node, {}, tree);
          if (rate <= 0) {
            LangError error;
            error.type = LangError::UnresolvedRate;
            node->copyLocationTo(error);
            error.errorTokens.push_back(ASTQuery::getNodeName(node));
            m_errors.push_back(error);
          }
        }
      }
    }
  } else if (node->getNodeType() == AST::Stream) {
    StreamNode *stream = static_cast<StreamNode *>(node.get());
    validateNodeRate(stream->getLeft(), tree);
    validateNodeRate(stream->getRight(), tree);
  } else if (node->getNodeType() == AST::Expression ||
             node->getNodeType() == AST::List) {
    for (const ASTNode &child : node->getChildren()) {
      validateNodeRate(child, tree);
    }
  } else if (node->getNodeType() == AST::Function) {
    for (const auto &prop :
         static_cast<FunctionNode *>(node.get())->getProperties()) {
      validateNodeRate(prop->getValue(), tree);
    }
  }
}

void CodeValidator::validateConstraintsForStream(
    std::shared_ptr<StreamNode> stream, const ScopeStack &scopeStack,
    const ASTNode &tree) {
  if (!stream) {
    return;
  }
  ASTNode node = stream->getLeft();
  while (node) {
    if (node->getNodeType() == AST::Function) {
      validateFunctionConstraints(std::static_pointer_cast<FunctionNode>(node),
                                  scopeStack, tree);
    }
    if (!stream || !stream->getRight()) {
      node = nullptr;
    } else if (stream->getRight()->getNodeType() == AST::Stream) {
      stream = std::static_pointer_cast<StreamNode>(stream->getRight());
      node = stream->getLeft();
    } else {
      node = stream->getRight();
      stream = nullptr;
    }
  }
}

void CodeValidator::validateFunctionConstraints(
    const std::shared_ptr<FunctionNode> &function, ScopeStack scopeStack,
    const ASTNode &tree) {
  auto declaration = ASTQuery::findDeclarationForNode(function, scopeStack, tree);
  if (!declaration) {
    return;
  }
  auto constraintsNode = declaration->getPropertyValue("constraints");
  auto entities = declaration->getPropertyValue("entities");
  scopeStack.push_back(
      {nullptr, entities ? entities->getChildren() : std::vector<ASTNode>{}});

  if (!constraintsNode) {
    return;
  }
  if (constraintsNode->getNodeType() == AST::Stream) {
    validateConstraintStream(
        std::static_pointer_cast<StreamNode>(constraintsNode), function,
        declaration, scopeStack, tree);
  } else if (constraintsNode->getNodeType() == AST::List) {
    for (const auto &constraint : constraintsNode->getChildren()) {
      if (constraint && constraint->getNodeType() == AST::Stream) {
        validateConstraintStream(
            std::static_pointer_cast<StreamNode>(constraint), function,
            declaration, scopeStack, tree);
      } else {
        std::cerr << "WARNING: Unexpected type in constraint, expecting stream"
                  << std::endl;
      }
    }
  } else {
    std::cerr << __FILE__ << ":" << __LINE__
              << " constraints must be streams or list of streams" << std::endl;
  }
}

void CodeValidator::validateConstraintStream(
    std::shared_ptr<StreamNode> stream,
    const std::shared_ptr<FunctionNode> &function,
    const std::shared_ptr<DeclarationNode> &declaration,
    const ScopeStack &scopeStack, const ASTNode &tree) {
  if (!stream) {
    return;
  }
  ASTNode node = stream->getLeft();
  std::vector<ASTNode> previous;
  while (node) {
    previous = resolveConstraintNode(node, previous, function, declaration,
                                     scopeStack, tree);
    if (!stream || !stream->getRight()) {
      node = nullptr;
    } else {
      node = stream->getRight();
      if (node->getNodeType() == AST::Stream) {
        stream = std::static_pointer_cast<StreamNode>(stream->getRight());
        node = stream->getLeft();
      } else {
        stream = nullptr;
      }
    }
  }
}

std::vector<ASTNode> CodeValidator::resolveConstraintNode(
    const ASTNode &node, const std::vector<ASTNode> &previous,
    const std::shared_ptr<FunctionNode> &function,
    const std::shared_ptr<DeclarationNode> &declaration,
    const ScopeStack &scopeStack, const ASTNode &tree) {
  if (!node) {
    return {};
  }
  if (node->getNodeType() == AST::MemberAccess) {
    auto pp = std::static_pointer_cast<MemberAccessNode>(node);
    if (pp->getPropertyName() == "size") {
      return {std::make_shared<ValueNode>(
          static_cast<int64_t>(CodeAnalysis::evaluateSizeMemberAccess(
              pp->getEntity(), scopeStack, declaration, function, tree)),
          __FILE__, __LINE__)};
    }
    if (pp->getPropertyName() == "rate") {
      double rate = CodeAnalysis::evaluateRateMemberAccess(
          pp->getEntity(), scopeStack, declaration, function, tree);
      if (rate == -1.0 && m_inCallableBody) {
        // Not known here: a call inside a module whose rate comes from the
        // module's own call. Elsewhere -1 is a domain without a rate.
        return {std::make_shared<AST>()};
      }
      return {std::make_shared<ValueNode>(rate, __FILE__, __LINE__)};
    }
    return {std::make_shared<AST>()};
  }
  if (node->getNodeType() == AST::Function) {
    StrideRuntimeStatus status;
    std::vector<ASTNode> output;
    output.emplace_back(std::make_shared<ValueNode>(true, __FILE__, __LINE__));
    auto functionInstance = std::static_pointer_cast<FunctionNode>(node);
    ASTRuntime::resolveFunction(functionInstance, previous, output, status);
    if (!status.ok) {
      LangError &err = status.err;
      if (err.type != LangError::ConstraintFail) {
        // Not a failed check: the values couldn't be evaluated while
        // compiling (a comparison of something that isn't a value), so
        // the constraint is not checked
        err = LangError();
        err.type = LangError::ConstraintFail;
        err.severity = LangError::Warning;
        err.errorTokens = {functionInstance->getName(), "", "",
                           "Constraint not checked: its values can't be "
                           "evaluated while compiling."};
        err.errorTokens[1] = functionInstance->getFilename();
        err.errorTokens[2] = std::to_string(functionInstance->getLine());
        err.filename = functionInstance->getFilename();
        err.lineNumber = functionInstance->getLine();
        m_warnings.push_back(err);
        // Its result is unknown too, so what it feeds (an Error) can't fire
        return {std::make_shared<AST>()};
      }
      err.filename = functionInstance->getFilename();
      err.lineNumber = functionInstance->getLine();
      if (err.errorTokens.empty()) {
        err.errorTokens.push_back(functionInstance->getName());
      } else {
        err.errorTokens[0] = functionInstance->getName();
      }
      m_errors.push_back(err);
    }
    return output;
  }
  if (node->getNodeType() == AST::Expression) {
    // Arithmetic on sizes and rates: VectorAPort.size * (VectorAPort.size - 1)
    auto expr = std::static_pointer_cast<ExpressionNode>(node);
    auto valueOf = [&](const ASTNode &operand, double &value,
                       bool &isInt) -> bool {
      auto resolved = resolveConstraintNode(operand, {}, function, declaration,
                                            scopeStack, tree);
      if (resolved.size() != 1 || !resolved[0]) {
        return false;
      }
      if (resolved[0]->getNodeType() == AST::Int) {
        value = static_cast<double>(
            std::static_pointer_cast<ValueNode>(resolved[0])->getIntValue());
        return true;
      }
      if (resolved[0]->getNodeType() == AST::Real) {
        value = std::static_pointer_cast<ValueNode>(resolved[0])->getRealValue();
        isInt = false;
        return true;
      }
      return false;
    };
    double left = 0.0;
    double right = 0.0;
    bool isInt = true;
    double result = 0.0;
    bool known = false;
    if (expr->isUnary()) {
      if (expr->getExpressionType() == ExpressionNode::UnaryMinus &&
          valueOf(expr->getValue(), left, isInt)) {
        result = -left;
        known = true;
      }
    } else if (valueOf(expr->getLeft(), left, isInt) &&
               valueOf(expr->getRight(), right, isInt)) {
      known = true;
      switch (expr->getExpressionType()) {
      case ExpressionNode::Multiply:
        result = left * right;
        break;
      case ExpressionNode::Add:
        result = left + right;
        break;
      case ExpressionNode::Subtract:
        result = left - right;
        break;
      case ExpressionNode::Divide:
        known = right != 0.0;
        result = known ? left / right : 0.0;
        isInt = isInt && known &&
                static_cast<int64_t>(left) % static_cast<int64_t>(right) == 0;
        break;
      default:
        known = false;
      }
    }
    if (known) {
      if (isInt) {
        return {std::make_shared<ValueNode>(static_cast<int64_t>(result),
                                            __FILE__, __LINE__)};
      }
      return {std::make_shared<ValueNode>(result, __FILE__, __LINE__)};
    }
    return {node};
  }
  if (node->getNodeType() == AST::Entity) {
    return {};
  }
  if (node->getNodeType() == AST::List) {
    std::vector<ASTNode> resolvedList;
    size_t i = 0;
    for (const auto &elem : node->getChildren()) {
      ASTNode previousNode = (i < previous.size()) ? previous[i] : nullptr;
      auto resolved = resolveConstraintNode(elem, {previousNode}, function,
                                            declaration, scopeStack, tree);
      resolvedList.insert(resolvedList.end(), resolved.begin(), resolved.end());
      ++i;
    }
    return resolvedList;
  }
  return {node};
}

void CodeValidator::sortDiagnostics() {
  auto compareDiag = [](const LangError &a, const LangError &b) {
    if (a.filename != b.filename) {
      return a.filename < b.filename;
    }
    if (a.lineNumber != b.lineNumber) {
      return a.lineNumber < b.lineNumber;
    }
    return a.columnNumber < b.columnNumber;
  };
  std::sort(m_errors.begin(), m_errors.end(), compareDiag);
  std::sort(m_warnings.begin(), m_warnings.end(), compareDiag);
}

void CodeValidator::validateStreamInputSize(StreamNode *stream,
                                            std::vector<LangError> &errors,
                                            const ScopeStack &scope) {
  if (!stream) {
    return;
  }
  ASTNode left = stream->getLeft();
  ASTNode right = stream->getRight();

  int leftOutSize =
      CodeAnalysis::getNodeNumOutputs(left, scope, m_tree, &errors);
  int rightInSize =
      CodeAnalysis::getNodeNumInputs(right, scope, m_tree, &errors);

  auto leftDecl = ASTQuery::findDeclarationForNode(left, scope, m_tree);
  ASTNode rightTarget =
      (right && right->getNodeType() == AST::Stream)
          ? static_cast<StreamNode *>(right.get())->getLeft()
          : right;
  auto rightDecl = ASTQuery::findDeclarationForNode(rightTarget, scope, m_tree);

  const bool involvesBuffer =
      (leftDecl && leftDecl->getEntityType() == "buffer") ||
      (rightDecl && rightDecl->getEntityType() == "buffer");

  if (!involvesBuffer &&
      leftOutSize != CodeAnalysis::SIZE_MEMBER_ACCESS &&
      rightInSize != CodeAnalysis::SIZE_MEMBER_ACCESS &&
      leftOutSize != CodeAnalysis::SIZE_UNKNOWN &&
      rightInSize != CodeAnalysis::SIZE_UNKNOWN) {
    const bool exactBroadcast =
        leftOutSize > 0 && rightInSize > 0 && (rightInSize % leftOutSize) == 0;
    if ((leftOutSize != rightInSize && !exactBroadcast) || rightInSize == 0) {
      LangError error;
      error.type = LangError::StreamMemberSizeMismatch;
      if (right) {
        right->copyLocationTo(error);
      }
      error.errorTokens.push_back(std::to_string(leftOutSize) + " ");
      error.errorTokens.push_back(ASTQuery::getNodeName(left));
      error.errorTokens.push_back(std::to_string(rightInSize));
      errors.push_back(error);
    } else if (left && left->getNodeType() == AST::Function &&
               leftOutSize == 1 && rightTarget &&
               rightTarget->getNodeType() == AST::Entity && rightDecl &&
               rightDecl->getNodeType() == AST::ArrayDeclaration &&
               rightInSize > 1) {
      LangError warning;
      warning.type = LangError::ScalarCallToArray;
      warning.severity = LangError::Warning;
      if (right) {
        right->copyLocationTo(warning);
      }
      warning.errorTokens.push_back(ASTQuery::getNodeName(left));
      warning.errorTokens.push_back(ASTQuery::getNodeName(rightTarget));
      warning.errorTokens.push_back(std::to_string(rightInSize));
      m_warnings.push_back(warning);
    }
  }

  if (right && right->getNodeType() == AST::Stream) {
    validateStreamInputSize(static_cast<StreamNode *>(right.get()), errors,
                            scope);
  }
}

int CodeValidator::getEntityDataSize(
    const std::shared_ptr<DeclarationNode> &declaration, const ScopeStack &scope,
    std::vector<LangError> *errors) {
  if (!declaration) {
    return 0;
  }
  const auto &ports = declaration->getProperties();
  if (ports.empty()) {
    return 0;
  }
  // A port the schema types as a list (a constrainedList, _List...) holds one
  // list for the whole array, not one value per element, so its length says
  // nothing about the array's size: boardSection Hexes[19] { dice: [A, B] }.
  auto typeDecl = ASTQuery::findTypeDeclaration(declaration, scope, m_tree);
  auto takesOneList = [&](const std::shared_ptr<PropertyNode> &port) {
    if (!typeDecl) {
      return false;
    }
    for (const auto &validType : ASTQuery::getValidTypesForPort(
             typeDecl, port->getName(), scope, m_tree)) {
      if (validType->getNodeType() == AST::Declaration &&
          std::static_pointer_cast<DeclarationNode>(validType)
                  ->getEntityType() == "constrainedList") {
        return true;
      }
      if (validType->getNodeType() == AST::Entity) {
        const auto &name =
            std::static_pointer_cast<EntityNode>(validType)->getName();
        if (name == "_List" || name == "_ExplicitList" ||
            name == "_GeneratorRange") {
          return true;
        }
      }
    }
    return false;
  };
  int size = 1;
  bool first = true;
  for (const auto &port : ports) {
    if (takesOneList(port)) {
      continue;
    }
    int newSize = CodeAnalysis::getNodeNumOutputs(port->getValue(), scope,
                                                  m_tree, errors);
    if (first) {
      size = newSize;
      first = false;
      continue;
    }
    if (size == 1 && newSize > 0) {
      size = newSize;
    }
  }
  return size;
}

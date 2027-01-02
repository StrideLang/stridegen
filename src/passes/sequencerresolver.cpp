/*
    Stride is licensed under the terms of the GNU Affero General Public License
   version 3.

    Copyright (C) 2022-2026 Andres Cabrera
    All rights reserved.
*/

#include "sequencerresolver.hpp"

#include "stride/parser/arraynode.h"
#include "stride/parser/declarationnode.h"
#include "stride/parser/entitynode.h"
#include "stride/parser/expressionnode.h"
#include "stride/parser/functionnode.h"
#include "stride/parser/listnode.h"
#include "stride/parser/memberaccessnode.h"
#include "stride/parser/propertynode.h"
#include "stride/parser/streamnode.h"
#include "stride/parser/valuenode.h"

#include <cctype>
#include <vector>

namespace strd {

namespace {

std::shared_ptr<PropertyNode> makeProp(const std::string &name, ASTNode val,
                                       const char *file, int line) {
  return std::make_shared<PropertyNode>(name, std::move(val), file, line);
}

std::shared_ptr<DeclarationNode>
makeDecl(const std::string &name, const std::string &entityType,
         const std::vector<std::shared_ptr<PropertyNode>> &props,
         const char *file, int line) {
  auto propsAst = std::make_shared<AST>();
  for (const auto &p : props) {
    propsAst->addChild(p);
  }
  return std::make_shared<DeclarationNode>(name, entityType, propsAst, file,
                                           line);
}

std::shared_ptr<DeclarationNode>
makeArrayDecl(const std::string &name, int size, const std::string &entityType,
              const std::vector<std::shared_ptr<PropertyNode>> &props,
              const char *file, int line) {
  auto idxList = std::make_shared<ListNode>(
      std::make_shared<ValueNode>(static_cast<int64_t>(size), file, line), file,
      line);
  auto arr = std::make_shared<ArrayNode>(name, idxList, file, line);
  auto propsAst = std::make_shared<AST>();
  for (const auto &p : props) {
    propsAst->addChild(p);
  }
  return std::make_shared<DeclarationNode>(arr, entityType, propsAst, file,
                                           line);
}

ASTNode makeEntity(const std::string &name, const char *file, int line) {
  return std::make_shared<EntityNode>(name, file, line);
}

ASTNode makeIndexed(const std::string &name, ASTNode indexExpr,
                    const char *file, int line) {
  auto idxList = std::make_shared<ListNode>(std::move(indexExpr), file, line);
  return std::make_shared<ArrayNode>(name, idxList, file, line);
}

ASTNode makeInt(int64_t v, const char *file, int line) {
  return std::make_shared<ValueNode>(v, file, line);
}

ASTNode makeReal(double v, const char *file, int line) {
  return std::make_shared<ValueNode>(v, file, line);
}

ASTNode makeSwitch(bool v, const char *file, int line) {
  return std::make_shared<ValueNode>(v, file, line);
}

ASTNode makeList(const std::vector<ASTNode> &items, const char *file,
                 int line) {
  auto list = std::make_shared<ListNode>(file, line);
  for (const auto &item : items) {
    list->addChild(item);
  }
  return list;
}

ASTNode makeCall(const std::string &name,
                 const std::vector<std::shared_ptr<PropertyNode>> &props,
                 const char *file, int line) {
  auto propsAst = std::make_shared<AST>();
  for (const auto &p : props) {
    propsAst->addChild(p);
  }
  return std::make_shared<FunctionNode>(name, propsAst, file, line);
}

ASTNode makeStream(const std::vector<ASTNode> &members, const char *file,
                   int line) {
  if (members.empty()) {
    return nullptr;
  }
  if (members.size() == 1) {
    return std::make_shared<StreamNode>(members[0], nullptr, file, line);
  }
  StreamNodeBuilder builder;
  for (const auto &m : members) {
    builder.addNode(m);
  }
  return builder.build();
}

ASTNode makeReactionDecl(const std::string &name, const std::string &domName,
                         const std::vector<ASTNode> &streams, const char *file,
                         int line) {
  std::vector<std::shared_ptr<PropertyNode>> props;
  if (!domName.empty()) {
    props.push_back(
        makeProp("domain", makeEntity(domName, file, line), file, line));
  }
  props.push_back(makeProp("streams", makeList(streams, file, line), file, line));
  return makeDecl(name, "reaction", props, file, line);
}

ASTNode makeAnonReaction(const std::string &name, const std::string &domName,
                         const std::vector<ASTNode> &streams, const char *file,
                         int line) {
  auto propsAst = std::make_shared<AST>();
  if (!domName.empty()) {
    propsAst->addChild(
        makeProp("domain", makeEntity(domName, file, line), file, line));
  }
  propsAst->addChild(
      makeProp("streams", makeList(streams, file, line), file, line));
  return std::make_shared<DeclarationNode>(name, "reaction", propsAst, file,
                                           line);
}

bool isMissingOrNone(const ASTNode &node) {
  return !node || node->getNodeType() == AST::None;
}

} // namespace

int SequencerResolver::resolveIntOption(const ASTNode &node, int defaultVal,
                                        const std::string &propName,
                                        const char *file, int line) {
  if (isMissingOrNone(node)) {
    return defaultVal;
  }
  if (node->getNodeType() == AST::Int) {
    return static_cast<int>(
        std::static_pointer_cast<ValueNode>(node)->getIntValue());
  }
  if (node->getNodeType() == AST::Entity) {
    auto ent = std::static_pointer_cast<EntityNode>(node);
    std::shared_ptr<DeclarationNode> decl;
    std::vector<std::string> scopeVec;
    for (size_t i = 0; i < ent->getScopeLevels(); ++i) {
      scopeVec.push_back(ent->getScopeAt(static_cast<unsigned int>(i)));
    }
    if (scopeVec.empty()) {
      decl = ASTQuery::findDeclarationByName(ent->getName(), {}, m_ctx.tree, {});
    }
    if (!decl && m_ctx.system) {
      for (const auto &imp : m_ctx.system->getImportTrees()) {
        if (auto found = ASTQuery::findDeclarationByName(
                ent->getName(), {{nullptr, imp.second}}, nullptr, scopeVec)) {
          decl = found;
          break;
        }
      }
    }
    if (decl && decl->getEntityType() == "constant") {
      auto val = decl->getPropertyValue("value");
      if (val && val->getNodeType() == AST::Int) {
        return static_cast<int>(
            std::static_pointer_cast<ValueNode>(val)->getIntValue());
      }
    }
  }
  m_ctx.addError(LangError::InvalidType, file, line,
                 {propName, "expected integer or Sequencer constant"});
  return defaultVal;
}

bool SequencerResolver::resolveSwitchOption(const ASTNode &node,
                                            bool defaultVal) {
  if (isMissingOrNone(node)) {
    return defaultVal;
  }
  if (node->getNodeType() == AST::Switch) {
    return std::static_pointer_cast<ValueNode>(node)->getSwitchValue();
  }
  return defaultVal;
}

std::shared_ptr<DeclarationNode>
SequencerResolver::resolveDomainDecl(const std::string &name) {
  auto findDecl =
      [&](const std::string &n) -> std::shared_ptr<DeclarationNode> {
    if (auto decl = ASTQuery::findDeclarationByName(n, {}, m_ctx.tree, {})) {
      return decl;
    }
    if (m_ctx.system) {
      for (const auto &imp : m_ctx.system->getImportTrees()) {
        if (auto decl = ASTQuery::findDeclarationByName(
                n, {{nullptr, imp.second}}, nullptr, {})) {
          return decl;
        }
      }
    }
    return nullptr;
  };

  auto decl = findDecl(name);
  std::set<std::string> seen;
  while (decl && decl->getEntityType() == "alias") {
    if (!seen.insert(decl->getName()).second) {
      return nullptr;
    }
    auto target = decl->getPropertyValue("entity");
    if (!target || target->getNodeType() != AST::Entity) {
      return nullptr;
    }
    decl = findDecl(ASTQuery::getNodeName(target));
  }
  if (decl && decl->getEntityType() == "_domainDefinition") {
    return decl;
  }
  return nullptr;
}

std::shared_ptr<DeclarationNode> SequencerResolver::resolveTimerDomain(
    const std::shared_ptr<DeclarationNode> &decl) {
  ASTNode value = decl->getPropertyValue("timerDomain");
  if (isMissingOrNone(value) && m_ctx.system) {
    // This pass runs before properties get their defaults
    for (const auto &import : m_ctx.system->getImportTrees()) {
      for (const auto &node : import.second) {
        if (!node || node->getNodeType() != AST::Declaration) {
          continue;
        }
        auto type = std::static_pointer_cast<DeclarationNode>(node);
        auto typeName = type->getPropertyValue("typeName");
        if (type->getEntityType() != "type" || !typeName ||
            typeName->getNodeType() != AST::String ||
            std::static_pointer_cast<ValueNode>(typeName)->getStringValue() !=
                decl->getEntityType()) {
          continue;
        }
        auto properties = type->getPropertyValue("properties");
        if (!properties) {
          continue;
        }
        for (const auto &item : properties->getChildren()) {
          if (!item || item->getNodeType() != AST::Declaration) {
            continue;
          }
          auto property = std::static_pointer_cast<DeclarationNode>(item);
          auto name = property->getPropertyValue("name");
          if (name && name->getNodeType() == AST::String &&
              std::static_pointer_cast<ValueNode>(name)->getStringValue() ==
                  "timerDomain") {
            value = property->getPropertyValue("default");
          }
        }
      }
    }
  }
  return isMissingOrNone(value)
             ? nullptr
             : resolveDomainDecl(ASTQuery::getNodeName(value));
}

ASTNode SequencerResolver::resolveDomainRateExpr(
    const std::shared_ptr<DeclarationNode> &domDecl,
    bool &isValidPositiveRate) {
  isValidPositiveRate = false;
  if (!domDecl) {
    return nullptr;
  }
  auto rateNode = domDecl->getPropertyValue("rate");
  if (isMissingOrNone(rateNode)) {
    return nullptr;
  }
  if (rateNode->getNodeType() == AST::Int) {
    int64_t r = std::static_pointer_cast<ValueNode>(rateNode)->getIntValue();
    if (r > 0) {
      isValidPositiveRate = true;
      return makeReal(static_cast<double>(r), domDecl->getFilename().c_str(),
                      domDecl->getLine());
    }
    return nullptr;
  }
  if (rateNode->getNodeType() == AST::Real) {
    double r = std::static_pointer_cast<ValueNode>(rateNode)->getRealValue();
    if (r > 0.0) {
      isValidPositiveRate = true;
      return makeReal(r, domDecl->getFilename().c_str(), domDecl->getLine());
    }
    return nullptr;
  }
  // Expressions / MemberAccess (e.g. ParentDomain.rate / 4) or constant
  if (rateNode->getNodeType() == AST::Entity) {
    if (auto constDecl = ASTQuery::findDeclarationByName(
            ASTQuery::getNodeName(rateNode), {}, m_ctx.tree, {})) {
      // A constant, or a resourceConfiguration (a framework's rate setting,
      // such as _TimerRate) before it becomes one: its default
      const std::string &kind = constDecl->getEntityType();
      if (kind == "constant" || kind == "resourceConfiguration") {
        auto val = constDecl->getPropertyValue(
            kind == "constant" ? "value" : "default");
        if (val && val->getNodeType() == AST::Int) {
          int64_t r = std::static_pointer_cast<ValueNode>(val)->getIntValue();
          if (r > 0) {
            isValidPositiveRate = true;
            return makeReal(static_cast<double>(r),
                            domDecl->getFilename().c_str(), domDecl->getLine());
          }
          return nullptr;
        }
        if (val && val->getNodeType() == AST::Real) {
          double r = std::static_pointer_cast<ValueNode>(val)->getRealValue();
          if (r > 0.0) {
            isValidPositiveRate = true;
            return makeReal(r, domDecl->getFilename().c_str(),
                            domDecl->getLine());
          }
          return nullptr;
        }
      }
    }
  }
  // A name not declared yet at this point (a framework's resourceConfiguration
  // is added later): later passes resolve it like an expression
  if (rateNode->getNodeType() == AST::Entity &&
      !ASTQuery::findDeclarationByName(ASTQuery::getNodeName(rateNode), {},
                                       m_ctx.tree, {})) {
    isValidPositiveRate = true;
    return rateNode->deepCopy();
  }
  if (rateNode->getNodeType() == AST::MemberAccess ||
      rateNode->getNodeType() == AST::Expression) {
    isValidPositiveRate = true;
    return rateNode->deepCopy();
  }
  return nullptr;
}

SequencerResolver::TableInfo SequencerResolver::resolveTableInfo(
    const ASTNode &tableNode, const std::string &seqName,
    const std::string &synthName, const char *file, int line,
    std::vector<ASTNode> &extraDecls) {
  TableInfo info;
  if (!tableNode) {
    return info;
  }

  // Inline list literal: materialize into a constant array
  if (tableNode->getNodeType() == AST::List) {
    auto list = std::static_pointer_cast<ListNode>(tableNode);
    int sz = static_cast<int>(list->getChildren().size());
    if (sz <= 0) {
      m_ctx.addError(LangError::ArraySizeMismatch, file, line,
                     {seqName, "sequencer table cannot be empty"});
      return info;
    }
    bool hasReal = false;
    for (const auto &ch : list->getChildren()) {
      if (ch && ch->getNodeType() == AST::Real) {
        hasReal = true;
        break;
      }
    }
    info.entityName = synthName;
    info.size = sz;
    info.elementType = hasReal ? "Real" : "Int";
    info.valid = true;

    std::vector<std::shared_ptr<PropertyNode>> props;
    props.push_back(makeProp("value", tableNode->deepCopy(), file, line));
    props.push_back(
        makeProp("type", makeEntity(info.elementType, file, line), file, line));
    extraDecls.push_back(
        makeArrayDecl(synthName, sz, "constant", props, file, line));
    return info;
  }

  if (tableNode->getNodeType() != AST::Entity) {
    m_ctx.addError(LangError::InvalidType, file, line,
                   {seqName, "expected table entity or list"});
    return info;
  }

  std::string name = ASTQuery::getNodeName(tableNode);
  auto decl = ASTQuery::findDeclarationByName(name, {}, m_ctx.tree, {});
  if (!decl) {
    m_ctx.addError(LangError::UndeclaredSymbol, file, line, {name});
    return info;
  }

  info.entityName = name;
  if (decl->getEntityType() == "buffer") {
    auto cap = decl->getPropertyValue("capacity");
    if (cap && cap->getNodeType() == AST::Int) {
      info.size = static_cast<int>(
          std::static_pointer_cast<ValueNode>(cap)->getIntValue());
    }
  } else if (decl->getNodeType() == AST::ArrayDeclaration) {
    auto arr = decl->getArrayIndex();
    if (arr && arr->index() && !arr->index()->getChildren().empty()) {
      auto szNode = arr->index()->getChildren().front();
      if (szNode && szNode->getNodeType() == AST::Int) {
        info.size = static_cast<int>(
            std::static_pointer_cast<ValueNode>(szNode)->getIntValue());
      }
    }
  } else if (auto val = decl->getPropertyValue("value");
             val && val->getNodeType() == AST::List) {
    info.size = static_cast<int>(val->getChildren().size());
  }

  if (auto tp = decl->getPropertyValue("type");
      tp && tp->getNodeType() == AST::Entity) {
    info.elementType = ASTQuery::getNodeName(tp);
  }

  if (info.size <= 0) {
    m_ctx.addError(LangError::ArraySizeMismatch, file, line,
                   {name, "sequencer table must have static size > 0"});
    return info;
  }
  info.valid = true;
  return info;
}

void SequencerResolver::collectMemberUsage(const ASTNode &node,
                                           const std::string &seqName,
                                           SequencerUsage &usage) {
  if (!node) {
    return;
  }
  if (node->getNodeType() == AST::MemberAccess) {
    auto ma = std::static_pointer_cast<MemberAccessNode>(node);
    if (ma->getEntity() == seqName) {
      const std::string &p = ma->getPropertyName();
      if (p == "done") {
        usage.done = true;
      } else if (p == "time") {
        usage.time = true;
      } else if (p == "nextDelay") {
        usage.nextDelay = true;
      } else if (p == "timingError") {
        usage.timingError = true;
      } else if (p == "maxTimingError") {
        usage.maxTimingError = true;
      } else if (p == "clockError") {
        usage.clockError = true;
      } else if (p == "maxClockError") {
        usage.maxClockError = true;
      } else if (p == "burstCount") {
        usage.burstCount = true;
      } else if (p == "burstOverflow") {
        usage.burstOverflow = true;
      }
    }
  }

  if (node->getNodeType() == AST::Declaration ||
      node->getNodeType() == AST::ArrayDeclaration) {
    auto decl = std::static_pointer_cast<DeclarationNode>(node);
    for (const auto &prop : decl->getProperties()) {
      if (prop) {
        collectMemberUsage(prop->getValue(), seqName, usage);
      }
    }
    return;
  }
  if (node->getNodeType() == AST::Stream) {
    auto st = std::static_pointer_cast<StreamNode>(node);
    collectMemberUsage(st->getLeft(), seqName, usage);
    collectMemberUsage(st->getRight(), seqName, usage);
    return;
  }
  if (node->getNodeType() == AST::Expression) {
    auto ex = std::static_pointer_cast<ExpressionNode>(node);
    if (ex->isUnary()) {
      collectMemberUsage(ex->getValue(), seqName, usage);
    } else {
      collectMemberUsage(ex->getLeft(), seqName, usage);
      collectMemberUsage(ex->getRight(), seqName, usage);
    }
    return;
  }
  if (node->getNodeType() == AST::Function) {
    auto fn = std::static_pointer_cast<FunctionNode>(node);
    for (const auto &prop : fn->getProperties()) {
      if (prop) {
        collectMemberUsage(prop->getValue(), seqName, usage);
      }
    }
    return;
  }
  for (const auto &ch : node->getChildren()) {
    collectMemberUsage(ch, seqName, usage);
  }
}

ASTNode SequencerResolver::rewriteMemberAccesses(
    const ASTNode &node, const std::string &seqName,
    const std::vector<TableInfo> &paramTables, const char *file, int line) {
  if (!node) {
    return nullptr;
  }

  if (node->getNodeType() == AST::MemberAccess) {
    auto ma = std::static_pointer_cast<MemberAccessNode>(node);
    if (ma->getEntity() == seqName) {
      const std::string &p = ma->getPropertyName();
      const std::string prefix = "__" + seqName + "_";
      const std::string idxName = prefix + "index";
      if (p == "index" || p == "running" || p == "done" || p == "time" ||
          p == "nextDelay" || p == "timingError" || p == "maxTimingError" ||
          p == "clockError" || p == "maxClockError" || p == "burstCount" ||
          p == "burstOverflow") {
        if (ma->getIndex()) {
          m_ctx.addError(LangError::InvalidIndexType, file, line,
                         {seqName + "." + p, "member is not an array"});
        }
        return makeEntity(prefix + p, file, line);
      }
      if (p == "params") {
        if (ma->getIndex()) {
          const auto &idxChildren = ma->getIndex()->getChildren();
          if (idxChildren.size() != 1 || !idxChildren[0]) {
            m_ctx.addError(LangError::InvalidIndexType, file, line,
                           {seqName + ".params",
                            "expected single integer index"});
            return node;
          }
          int paramIdx = -1;
          bool hasConstInt = false;
          if (idxChildren[0]->getNodeType() == AST::Int) {
            paramIdx = static_cast<int>(
                std::static_pointer_cast<ValueNode>(idxChildren[0])
                    ->getIntValue());
            hasConstInt = true;
          } else if (idxChildren[0]->getNodeType() == AST::Entity) {
            if (auto constDecl = ASTQuery::findDeclarationByName(
                    ASTQuery::getNodeName(idxChildren[0]), {}, m_ctx.tree,
                    {})) {
              if (constDecl->getEntityType() == "constant") {
                auto val = constDecl->getPropertyValue("value");
                if (val && val->getNodeType() == AST::Int) {
                  paramIdx = static_cast<int>(
                      std::static_pointer_cast<ValueNode>(val)->getIntValue());
                  hasConstInt = true;
                }
              }
            }
          }
          if (!hasConstInt) {
            m_ctx.addError(LangError::InvalidIndexType, file, line,
                           {seqName + ".params",
                            "index must be a compile-time integer constant"});
            return node;
          }
          if (paramIdx < 0 ||
              paramIdx >= static_cast<int>(paramTables.size())) {
            m_ctx.addError(
                LangError::ArrayIndexOutOfBounds, file, line,
                {seqName + ".params[" + std::to_string(paramIdx) + "]"});
            return node;
          }
          return makeIndexed(paramTables[paramIdx].entityName,
                             makeEntity(idxName, file, line), file, line);
        }
        std::vector<ASTNode> items;
        items.reserve(paramTables.size());
        for (const auto &pt : paramTables) {
          items.push_back(makeIndexed(pt.entityName,
                                      makeEntity(idxName, file, line), file,
                                      line));
        }
        return makeList(items, file, line);
      }
    }
    return node;
  }

  if (node->getNodeType() == AST::Declaration ||
      node->getNodeType() == AST::ArrayDeclaration) {
    auto decl = std::static_pointer_cast<DeclarationNode>(node);
    for (const auto &prop : decl->getProperties()) {
      if (prop) {
        ASTNode updated = rewriteMemberAccesses(prop->getValue(), seqName,
                                                paramTables, file, line);
        if (updated != prop->getValue()) {
          prop->replaceValue(updated);
        }
      }
    }
    return node;
  }
  if (node->getNodeType() == AST::Stream) {
    auto st = std::static_pointer_cast<StreamNode>(node);
    ASTNode l = rewriteMemberAccesses(st->getLeft(), seqName, paramTables, file,
                                      line);
    ASTNode r = rewriteMemberAccesses(st->getRight(), seqName, paramTables,
                                      file, line);
    if (l != st->getLeft()) {
      st->setLeft(l);
    }
    if (r != st->getRight()) {
      st->setRight(r);
    }
    return node;
  }
  if (node->getNodeType() == AST::Expression) {
    auto ex = std::static_pointer_cast<ExpressionNode>(node);
    if (ex->isUnary()) {
      ASTNode v = rewriteMemberAccesses(ex->getValue(), seqName, paramTables,
                                        file, line);
      if (v != ex->getValue()) {
        ex->replaceValue(v);
      }
    } else {
      ASTNode l = rewriteMemberAccesses(ex->getLeft(), seqName, paramTables,
                                        file, line);
      ASTNode r = rewriteMemberAccesses(ex->getRight(), seqName, paramTables,
                                        file, line);
      if (l != ex->getLeft()) {
        ex->replaceLeft(l);
      }
      if (r != ex->getRight()) {
        ex->replaceRight(r);
      }
    }
    return node;
  }
  if (node->getNodeType() == AST::Function) {
    auto fn = std::static_pointer_cast<FunctionNode>(node);
    for (const auto &prop : fn->getProperties()) {
      if (prop) {
        ASTNode updated = rewriteMemberAccesses(prop->getValue(), seqName,
                                                paramTables, file, line);
        if (updated != prop->getValue()) {
          prop->replaceValue(updated);
        }
      }
    }
    return node;
  }
  if (node->getNodeType() == AST::Array) {
    auto arr = std::static_pointer_cast<ArrayNode>(node);
    if (arr->index()) {
      rewriteMemberAccesses(arr->index(), seqName, paramTables, file, line);
    }
    return node;
  }
  auto children = node->getChildren();
  bool changed = false;
  for (size_t i = 0; i < children.size(); ++i) {
    ASTNode updated =
        rewriteMemberAccesses(children[i], seqName, paramTables, file, line);
    if (updated != children[i]) {
      children[i] = updated;
      changed = true;
    }
  }
  if (changed) {
    node->setChildren(children);
  }
  return node;
}

void SequencerResolver::lowerSingleSequencer(
    const std::shared_ptr<DeclarationNode> &decl,
    std::vector<ASTNode> &newNodes) {
  const std::string seqName = decl->getName();
  const std::string fileName = decl->getFilename();
  const char *file = fileName.c_str();
  int line = decl->getLine();
  const std::string prefix = "__" + seqName + "_";

  const int timeMode = resolveIntOption(decl->getPropertyValue("timeMode"), 0,
                                        "timeMode", file, line);
  const int timeUnit = resolveIntOption(decl->getPropertyValue("timeUnit"), 0,
                                        "timeUnit", file, line);
  const int backend = resolveIntOption(decl->getPropertyValue("backend"), 0,
                                       "backend", file, line);
  if (backend < 0 || backend > 2) {
    m_ctx.addError(LangError::SystemError, file, line,
                   {seqName, "Sequencer backend is not yet implemented"});
    return;
  }

  ASTNode clockNode = decl->getPropertyValue("clock");
  const bool hasClock = !isMissingOrNone(clockNode);

  ASTNode stepNode = decl->getPropertyValue("step");
  const bool hasStep = !isMissingOrNone(stepNode);
  if (backend == 2 && !hasStep) {
    m_ctx.addError(LangError::InvalidType, file, line,
                   {seqName, "Sequencer::Trigger backend requires a step: "
                             "trigger or switch"});
    return;
  }

  // Resolve domain
  // domain: or, for the timer backend without one, timerDomain:, whose default
  // the sequencer type declares; the root domain when neither gives one
  const std::string rootDomain = ASTQuery::getRootDomainName(m_ctx.tree);
  std::shared_ptr<DeclarationNode> timerDomain;
  if (backend == 1) {
    timerDomain = resolveTimerDomain(decl);
  }
  std::string domName = rootDomain;
  std::shared_ptr<DeclarationNode> domDecl;
  if (auto domProp = decl->getPropertyValue("domain");
      !isMissingOrNone(domProp)) {
    domName = ASTQuery::getNodeName(domProp);
    domDecl = resolveDomainDecl(domName);
  } else {
    domDecl = timerDomain ? timerDomain : resolveDomainDecl(rootDomain);
  }
  if (!domDecl) {
    m_ctx.addError(LangError::UndeclaredSymbol, file, line, {domName});
    return;
  }
  domName = domDecl->getName();

  ASTNode rateExpr = nullptr;
  const bool clockDriven = (backend == 1 && hasClock && timeUnit == 0);
  if (backend != 2 && timeUnit == 0 && !clockDriven) {
    bool validRate = false;
    rateExpr = resolveDomainRateExpr(domDecl, validRate);
    if (!validRate && backend == 1) {
      if (timerDomain) {
        domDecl = timerDomain;
        domName = domDecl->getName();
        rateExpr = resolveDomainRateExpr(domDecl, validRate);
      }
    }
    if (!validRate && !hasClock) {
      m_ctx.addError(
          LangError::UnresolvedRate, file, line,
          {seqName, domName,
           "Sequencer with timeUnit: Sequencer::Seconds requires a domain with "
           "rate > 0 (or use timeUnit: Sequencer::Ticks or provide clock:)"});
      return;
    }
  }

  // Resolve times and parameters tables
  TableInfo timesTable = resolveTableInfo(
      decl->getPropertyValue("times"), seqName, prefix + "times", file, line,
      newNodes);
  if (!timesTable.valid) {
    return;
  }

  std::vector<TableInfo> paramTables;
  if (auto paramsNode = decl->getPropertyValue("parameters");
      !isMissingOrNone(paramsNode)) {
    if (paramsNode->getNodeType() != AST::List) {
      m_ctx.addError(LangError::InvalidType, file, line,
                     {seqName, "parameters must be a list of tables"});
      return;
    }
    int idx = 0;
    for (const auto &p : paramsNode->getChildren()) {
      TableInfo pInfo = resolveTableInfo(
          p, seqName, prefix + "paramTable" + std::to_string(idx), file, line,
          newNodes);
      if (!pInfo.valid) {
        return;
      }
      if (pInfo.size != timesTable.size) {
        m_ctx.addError(LangError::ArraySizeMismatch, file, line,
                       {pInfo.entityName, timesTable.entityName});
        return;
      }
      paramTables.push_back(std::move(pInfo));
      ++idx;
    }
  }

  // Collect member usage across tree (and inside sequencer's own onEvent)
  SequencerUsage usage;
  collectMemberUsage(m_ctx.tree, seqName, usage);
  const bool autoStart =
      resolveSwitchOption(decl->getPropertyValue("autoStart"), true);
  ASTNode loopTimeNode = decl->getPropertyValue("loopTime");
  bool isLoop = false;
  bool hasFixedLoopTime = false;
  if (!isMissingOrNone(loopTimeNode)) {
    isLoop = true;
    if (loopTimeNode->getNodeType() == AST::Int) {
      hasFixedLoopTime =
          std::static_pointer_cast<ValueNode>(loopTimeNode)->getIntValue() > 0;
    } else if (loopTimeNode->getNodeType() == AST::Real) {
      hasFixedLoopTime =
          std::static_pointer_cast<ValueNode>(loopTimeNode)->getRealValue() >
          0.0;
    } else if (loopTimeNode->getNodeType() == AST::Entity) {
      int optVal = resolveIntOption(loopTimeNode, 1, "loopTime", file, line);
      hasFixedLoopTime = (optVal > 0);
    } else {
      hasFixedLoopTime = true;
    }
  }
  const bool needCycleElapsed = hasFixedLoopTime && (timeMode == 0);
  const bool debugMode =
      resolveSwitchOption(decl->getPropertyValue("debug"), false);
  const bool telemetryMode =
      resolveSwitchOption(decl->getPropertyValue("telemetry"), false);

  ASTNode maxEventsNode = decl->getPropertyValue("maxEventsPerTick");
  const bool hasMaxEvents = !isMissingOrNone(maxEventsNode);

  const bool keepTelemetry = debugMode || telemetryMode;
  const bool needDone = usage.done || keepTelemetry;
  const bool needTime = usage.time || keepTelemetry;
  const bool needNextDelay = usage.nextDelay || keepTelemetry;
  const bool needTimingErr =
      usage.timingError || usage.maxTimingError || keepTelemetry;
  const bool needMaxTimingErr = usage.maxTimingError || keepTelemetry;
  const bool needClockErr =
      hasClock && (usage.clockError || usage.maxClockError || keepTelemetry);
  const bool needMaxClockErr =
      hasClock && (usage.maxClockError || keepTelemetry);
  const bool needBurstCount = usage.burstCount || hasMaxEvents || keepTelemetry;
  const bool needBurstOverflow =
      usage.burstOverflow || (hasMaxEvents && keepTelemetry);

  // Hoist user-declared local helper entities if any
  if (auto entProp = decl->getPropertyValue("entities");
      !isMissingOrNone(entProp)) {
    for (const auto &ch : entProp->getChildren()) {
      if (ch) {
        newNodes.push_back(ch->deepCopy());
      }
    }
  }

  const bool isFloatTimes =
      (timesTable.elementType == "Real" || timesTable.elementType == "Float32" ||
       timesTable.elementType == "Float64");
  if (timeUnit == 1 && timeMode == 0 && isFloatTimes) {
    m_ctx.addError(
        LangError::LossyConversion, file, line,
        {timesTable.entityName, "Int",
         "sequencer '" + seqName +
             "' uses floating-point times in Delta Ticks mode; consider using "
             "an Int table"},
        LangError::Warning);
  }

  const bool useFloatElapsed = (timeUnit == 0) || isFloatTimes;
  const std::string timeType = useFloatElapsed ? "Real" : "Int";
  auto zeroTimeNode = [&]() {
    return useFloatElapsed ? makeReal(0.0, file, line) : makeInt(0, file, line);
  };

  // Core state entities
  newNodes.push_back(makeDecl(
      prefix + "index", "signal",
      {makeProp("type", makeEntity("Int", file, line), file, line),
       makeProp("default", makeInt(0, file, line), file, line),
       makeProp("domain", makeEntity(domName, file, line), file, line)},
      file, line));

  newNodes.push_back(makeDecl(
      prefix + "elapsed", "signal",
      {makeProp("type", makeEntity(timeType, file, line), file, line),
       makeProp("default", zeroTimeNode(), file, line),
       makeProp("domain", makeEntity(domName, file, line), file, line)},
      file, line));

  newNodes.push_back(makeDecl(
      prefix + "running", "switch",
      {makeProp("default", makeSwitch(autoStart, file, line), file, line),
       makeProp("domain", makeEntity(domName, file, line), file, line)},
      file, line));

  if (needDone) {
    newNodes.push_back(makeDecl(
        prefix + "done", "switch",
        {makeProp("default", makeSwitch(false, file, line), file, line),
         makeProp("domain", makeEntity(domName, file, line), file, line)},
        file, line));
  }
  if (needTime) {
    newNodes.push_back(makeDecl(
        prefix + "time", "signal",
        {makeProp("type", makeEntity(timeType, file, line), file, line),
         makeProp("default", zeroTimeNode(), file, line),
         makeProp("domain", makeEntity(domName, file, line), file, line)},
        file, line));
  }
  if (needNextDelay) {
    newNodes.push_back(makeDecl(
        prefix + "hasNext", "switch",
        {makeProp("default", makeSwitch(false, file, line), file, line),
         makeProp("domain", makeEntity(domName, file, line), file, line)},
        file, line));
    newNodes.push_back(makeDecl(
        prefix + "nextDelay", "signal",
        {makeProp("type", makeEntity(timeType, file, line), file, line),
         makeProp("default", zeroTimeNode(), file, line),
         makeProp("domain", makeEntity(domName, file, line), file, line)},
        file, line));
  }
  if (clockDriven && !needClockErr) {
    newNodes.push_back(makeDecl(
        prefix + "t0", "signal",
        {makeProp("type", makeEntity("Real", file, line), file, line),
         makeProp("default", makeReal(0.0, file, line), file, line),
         makeProp("domain", makeEntity(domName, file, line), file, line)},
        file, line));
    newNodes.push_back(makeDecl(
        prefix + "hasT0", "switch",
        {makeProp("default", makeSwitch(false, file, line), file, line),
         makeProp("domain", makeEntity(domName, file, line), file, line)},
        file, line));
  }
  if (clockDriven && timeMode == 0) {
    newNodes.push_back(makeDecl(
        prefix + "consumedTime", "signal",
        {makeProp("type", makeEntity("Real", file, line), file, line),
         makeProp("default", makeReal(0.0, file, line), file, line),
         makeProp("domain", makeEntity(domName, file, line), file, line)},
        file, line));
  }
  if (needCycleElapsed) {
    newNodes.push_back(makeDecl(
        prefix + "cycleElapsed", "signal",
        {makeProp("type", makeEntity(timeType, file, line), file, line),
         makeProp("default", zeroTimeNode(), file, line),
         makeProp("domain", makeEntity(domName, file, line), file, line)},
        file, line));
  }
  if (hasFixedLoopTime) {
    newNodes.push_back(makeDecl(
        prefix + "idxDone", "switch",
        {makeProp("default", makeSwitch(false, file, line), file, line),
         makeProp("domain", makeEntity(domName, file, line), file, line)},
        file, line));
    newNodes.push_back(makeDecl(
        prefix + "timeDone", "switch",
        {makeProp("default", makeSwitch(false, file, line), file, line),
         makeProp("domain", makeEntity(domName, file, line), file, line)},
        file, line));
    newNodes.push_back(makeDecl(
        prefix + "wrapDue", "switch",
        {makeProp("default", makeSwitch(false, file, line), file, line),
         makeProp("domain", makeEntity(domName, file, line), file, line)},
        file, line));
  }
  if (needTimingErr) {
    newNodes.push_back(makeDecl(
        prefix + "timingError", "signal",
        {makeProp("type", makeEntity(timeType, file, line), file, line),
         makeProp("default", zeroTimeNode(), file, line),
         makeProp("domain", makeEntity(domName, file, line), file, line)},
        file, line));
  }
  if (needMaxTimingErr) {
    newNodes.push_back(makeDecl(
        prefix + "maxTimingError", "signal",
        {makeProp("type", makeEntity(timeType, file, line), file, line),
         makeProp("default", zeroTimeNode(), file, line),
         makeProp("domain", makeEntity(domName, file, line), file, line)},
        file, line));
  }
  if (needClockErr) {
    newNodes.push_back(makeDecl(
        prefix + "t0", "signal",
        {makeProp("type", makeEntity("Real", file, line), file, line),
         makeProp("default", makeReal(0.0, file, line), file, line),
         makeProp("domain", makeEntity(domName, file, line), file, line)},
        file, line));
    newNodes.push_back(makeDecl(
        prefix + "hasT0", "switch",
        {makeProp("default", makeSwitch(false, file, line), file, line),
         makeProp("domain", makeEntity(domName, file, line), file, line)},
        file, line));
    newNodes.push_back(makeDecl(
        prefix + "expectedTime", "signal",
        {makeProp("type", makeEntity("Real", file, line), file, line),
         makeProp("default", makeReal(0.0, file, line), file, line),
         makeProp("domain", makeEntity(domName, file, line), file, line)},
        file, line));
    newNodes.push_back(makeDecl(
        prefix + "clockError", "signal",
        {makeProp("type", makeEntity("Real", file, line), file, line),
         makeProp("default", makeReal(0.0, file, line), file, line),
         makeProp("domain", makeEntity(domName, file, line), file, line)},
        file, line));
  }
  if (needMaxClockErr) {
    newNodes.push_back(makeDecl(
        prefix + "maxClockError", "signal",
        {makeProp("type", makeEntity("Real", file, line), file, line),
         makeProp("default", makeReal(0.0, file, line), file, line),
         makeProp("domain", makeEntity(domName, file, line), file, line)},
        file, line));
  }
  if (needBurstCount) {
    newNodes.push_back(makeDecl(
        prefix + "burstCount", "signal",
        {makeProp("type", makeEntity("Int", file, line), file, line),
         makeProp("default", makeInt(0, file, line), file, line),
         makeProp("domain", makeEntity(domName, file, line), file, line)},
        file, line));
  }
  if (needBurstOverflow) {
    newNodes.push_back(makeDecl(
        prefix + "burstOverflow", "switch",
        {makeProp("default", makeSwitch(false, file, line), file, line),
         makeProp("domain", makeEntity(domName, file, line), file, line)},
        file, line));
  }

  ASTNode repeatCountNode = decl->getPropertyValue("repeatCount");
  const bool hasRepeatCount = !isMissingOrNone(repeatCountNode);
  if (hasRepeatCount) {
    newNodes.push_back(makeDecl(
        prefix + "repeat", "signal",
        {makeProp("type", makeEntity("Int", file, line), file, line),
         makeProp("default", makeInt(0, file, line), file, line),
         makeProp("domain", makeEntity(domName, file, line), file, line)},
        file, line));
  }

  ASTNode lengthNode = decl->getPropertyValue("length");
  ASTNode activeLengthExpr = isMissingOrNone(lengthNode)
                                 ? makeInt(timesTable.size, file, line)
                                 : lengthNode->deepCopy();

  // Playback control reactions
  if (auto startNode = decl->getPropertyValue("start");
      !isMissingOrNone(startNode)) {
    std::vector<ASTNode> stStreams = {
        makeStream({makeSwitch(true, file, line),
                    makeEntity(prefix + "running", file, line)},
                   file, line)};
    newNodes.push_back(makeStream(
        {startNode->deepCopy(),
         makeAnonReaction(prefix + "rx_start", domName, stStreams, file, line)},
        file, line));
  }
  if (auto stopNode = decl->getPropertyValue("stop");
      !isMissingOrNone(stopNode)) {
    std::vector<ASTNode> spStreams = {
        makeStream({makeSwitch(false, file, line),
                    makeEntity(prefix + "running", file, line)},
                   file, line)};
    newNodes.push_back(makeStream(
        {stopNode->deepCopy(),
         makeAnonReaction(prefix + "rx_stop", domName, spStreams, file, line)},
        file, line));
  }
  if (auto resetNode = decl->getPropertyValue("reset");
      !isMissingOrNone(resetNode)) {
    std::vector<ASTNode> rstStreams = {
        makeStream({makeInt(0, file, line),
                    makeEntity(prefix + "index", file, line)},
                   file, line),
        makeStream({zeroTimeNode(), makeEntity(prefix + "elapsed", file, line)},
                   file, line)};
    if (hasRepeatCount) {
      rstStreams.push_back(makeStream(
          {makeInt(0, file, line), makeEntity(prefix + "repeat", file, line)},
          file, line));
    }
    if (clockDriven && !needClockErr) {
      rstStreams.push_back(makeStream({makeSwitch(false, file, line),
                                       makeEntity(prefix + "hasT0", file, line)},
                                      file, line));
    }
    if (clockDriven && timeMode == 0) {
      rstStreams.push_back(makeStream(
          {makeReal(0.0, file, line),
           makeEntity(prefix + "consumedTime", file, line)},
          file, line));
    }
    if (needCycleElapsed) {
      rstStreams.push_back(makeStream(
          {zeroTimeNode(), makeEntity(prefix + "cycleElapsed", file, line)},
          file, line));
    }
    if (needClockErr) {
      rstStreams.push_back(makeStream({makeReal(0.0, file, line),
                                       makeEntity(prefix + "expectedTime", file, line)},
                                      file, line));
      rstStreams.push_back(makeStream({makeSwitch(false, file, line),
                                       makeEntity(prefix + "hasT0", file, line)},
                                      file, line));
    }
    newNodes.push_back(makeStream(
        {resetNode->deepCopy(),
         makeAnonReaction(prefix + "rx_reset", domName, rstStreams, file, line)},
        file, line));
  }

  // Rewrite member accesses across user onEvent streams
  std::vector<ASTNode> userEventStreams;
  if (auto onEventNode = decl->getPropertyValue("onEvent");
      onEventNode && onEventNode->getNodeType() == AST::List) {
    for (const auto &st : onEventNode->getChildren()) {
      if (st) {
        ASTNode copied = st->deepCopy();
        copied = rewriteMemberAccesses(copied, seqName, paramTables, file, line);
        userEventStreams.push_back(copied);
      }
    }
  }

  // Build burst step loop: loop __<Seq>_stepLoop
  const std::string burstDoneName = prefix + "burstDone";
  std::vector<ASTNode> loopStreams;

  if (needDone) {
    loopStreams.push_back(makeStream(
        {makeSwitch(false, file, line), makeEntity(prefix + "done", file, line)},
        file, line));
  }
  if (backend == 2) {
    loopStreams.push_back(makeStream(
        {stepNode->deepCopy(), makeCall("Not", {}, file, line),
         makeEntity(burstDoneName, file, line)},
        file, line));
  }

  // Terminate if not running
  loopStreams.push_back(makeStream(
      {makeEntity(prefix + "running", file, line),
       makeCall("Not", {}, file, line), makeEntity(burstDoneName, file, line)},
      file, line));

  if (hasFixedLoopTime) {
    const std::string cycleSig =
        needCycleElapsed ? (prefix + "cycleElapsed") : (prefix + "elapsed");
    loopStreams.push_back(makeStream(
        {makeList({makeEntity(prefix + "index", file, line),
                   activeLengthExpr->deepCopy()},
                  file, line),
         makeCall("GreaterOrEqual", {}, file, line),
         makeEntity(prefix + "idxDone", file, line)},
        file, line));
    ASTNode cycleCheckVal =
        useFloatElapsed
            ? std::make_shared<ExpressionNode>(
                  ExpressionNode::Add, makeEntity(cycleSig, file, line),
                  makeReal(1e-12, file, line), file, line)
            : makeEntity(cycleSig, file, line);
    loopStreams.push_back(makeStream(
        {makeList({cycleCheckVal, loopTimeNode->deepCopy()}, file, line),
         makeCall("GreaterOrEqual", {}, file, line),
         makeEntity(prefix + "timeDone", file, line)},
        file, line));
    loopStreams.push_back(makeStream(
        {makeList({makeEntity(prefix + "idxDone", file, line),
                   makeEntity(prefix + "timeDone", file, line)},
                  file, line),
         makeCall("And", {}, file, line),
         makeEntity(prefix + "wrapDue", file, line)},
        file, line));

    std::vector<ASTNode> wrapStreams;
    wrapStreams.push_back(makeStream(
        {makeInt(0, file, line), makeEntity(prefix + "index", file, line)}, file,
        line));
    ASTNode remCycleExpr = std::make_shared<ExpressionNode>(
        ExpressionNode::Subtract, makeEntity(cycleSig, file, line),
        loopTimeNode->deepCopy(), file, line);
    wrapStreams.push_back(makeStream(
        {remCycleExpr, makeEntity(cycleSig, file, line)}, file, line));
    if (needCycleElapsed) {
      wrapStreams.push_back(makeStream(
          {makeEntity(cycleSig, file, line),
           makeEntity(prefix + "elapsed", file, line)},
          file, line));
    }
    if (clockDriven) {
      if (timeMode == 0) {
        wrapStreams.push_back(makeStream(
            {makeReal(0.0, file, line),
             makeEntity(prefix + "consumedTime", file, line)},
            file, line));
      }
      wrapStreams.push_back(makeStream(
          {std::make_shared<ExpressionNode>(
               ExpressionNode::Add, makeEntity(prefix + "t0", file, line),
               loopTimeNode->deepCopy(), file, line),
           makeEntity(prefix + "t0", file, line)},
          file, line));
    }
    if (needDone) {
      wrapStreams.push_back(makeStream(
          {makeSwitch(true, file, line), makeEntity(prefix + "done", file, line)},
          file, line));
    }
    if (hasRepeatCount) {
      wrapStreams.push_back(makeStream(
          {std::make_shared<ExpressionNode>(
               ExpressionNode::Add, makeEntity(prefix + "repeat", file, line),
               makeInt(1, file, line), file, line),
           makeEntity(prefix + "repeat", file, line)},
          file, line));
    }
    loopStreams.push_back(makeStream(
        {makeEntity(prefix + "wrapDue", file, line),
         makeAnonReaction(prefix + "rx_wrap", domName, wrapStreams, file,
                          line)},
        file, line));
    if (hasRepeatCount) {
      loopStreams.push_back(makeStream(
          {makeList({makeEntity(prefix + "repeat", file, line),
                     repeatCountNode->deepCopy()},
                    file, line),
           makeCall("Less", {}, file, line),
           makeEntity(prefix + "running", file, line)},
          file, line));
      loopStreams.push_back(makeStream(
          {makeList({makeEntity(prefix + "repeat", file, line),
                     repeatCountNode->deepCopy()},
                    file, line),
           makeCall("GreaterOrEqual", {}, file, line),
           makeEntity(burstDoneName, file, line)},
          file, line));
    }
  }

  loopStreams.push_back(makeStream(
      {makeList({makeEntity(prefix + "index", file, line),
                 activeLengthExpr->deepCopy()},
                file, line),
       makeCall("GreaterOrEqual", {}, file, line),
       makeEntity(burstDoneName, file, line)},
      file, line));

  // Target time for current event: times[index]
  auto curTargetTime = [&](void) {
    return makeIndexed(timesTable.entityName,
                       makeEntity(prefix + "index", file, line), file, line);
  };

  // Terminate if elapsed < times[index]
  ASTNode elapsedCheckVal =
      useFloatElapsed
          ? std::make_shared<ExpressionNode>(
                ExpressionNode::Add, makeEntity(prefix + "elapsed", file, line),
                makeReal(1e-12, file, line), file, line)
          : makeEntity(prefix + "elapsed", file, line);
  loopStreams.push_back(makeStream(
      {makeList({elapsedCheckVal, curTargetTime()}, file, line),
       makeCall("Less", {}, file, line), makeEntity(burstDoneName, file, line)},
      file, line));

  if (hasMaxEvents) {
    if (needBurstOverflow) {
      loopStreams.push_back(makeStream(
          {makeList({makeEntity(prefix + "burstCount", file, line),
                     maxEventsNode->deepCopy()},
                    file, line),
           makeCall("GreaterOrEqual", {}, file, line),
           makeEntity(prefix + "burstOverflow", file, line)},
          file, line));
    }
    loopStreams.push_back(makeStream(
        {makeList({makeEntity(prefix + "burstCount", file, line),
                   maxEventsNode->deepCopy()},
                  file, line),
         makeCall("GreaterOrEqual", {}, file, line),
         makeEntity(burstDoneName, file, line)},
        file, line));
  }

  // Event is due!
  if (needBurstCount) {
    loopStreams.push_back(makeStream(
        {std::make_shared<ExpressionNode>(
             ExpressionNode::Add, makeEntity(prefix + "burstCount", file, line),
             makeInt(1, file, line), file, line),
         makeEntity(prefix + "burstCount", file, line)},
        file, line));
  }
  if (needTime) {
    loopStreams.push_back(makeStream(
        {curTargetTime(), makeEntity(prefix + "time", file, line)}, file, line));
  }
  if (needTimingErr) {
    auto errExpr = std::make_shared<ExpressionNode>(
        ExpressionNode::Subtract, makeEntity(prefix + "elapsed", file, line),
        curTargetTime(), file, line);
    loopStreams.push_back(makeStream(
        {errExpr, makeEntity(prefix + "timingError", file, line)}, file, line));
    if (needMaxTimingErr) {
      loopStreams.push_back(makeStream(
          {makeList({makeEntity(prefix + "timingError", file, line),
                     makeEntity(prefix + "maxTimingError", file, line)},
                    file, line),
           makeCall("Greater", {}, file, line),
           makeAnonReaction(
               prefix + "rx_maxErr", domName,
               {makeStream({makeEntity(prefix + "timingError", file, line),
                            makeEntity(prefix + "maxTimingError", file, line)},
                           file, line)},
               file, line)},
          file, line));
    }
    if (debugMode) {
      loopStreams.push_back(makeStream(
          {makeEntity(prefix + "timingError", file, line),
           makeCall("DebugPrint", {}, file, line)},
          file, line));
    }
  }

  if (needClockErr) {
    // Latch t0 on first event
    loopStreams.push_back(makeStream(
        {makeEntity(prefix + "hasT0", file, line),
         makeCall("Not", {}, file, line),
         makeAnonReaction(
             prefix + "rx_latchT0", domName,
             {makeStream({clockNode->deepCopy(),
                          makeEntity(prefix + "t0", file, line)},
                         file, line),
              makeStream({makeSwitch(true, file, line),
                          makeEntity(prefix + "hasT0", file, line)},
                         file, line)},
             file, line)},
        file, line));

    ASTNode expTarget =
        (timeMode == 0)
            ? std::make_shared<ExpressionNode>(
                  ExpressionNode::Add,
                  makeEntity(prefix + "expectedTime", file, line),
                  curTargetTime(), file, line)
            : curTargetTime();
    loopStreams.push_back(makeStream(
        {expTarget, makeEntity(prefix + "expectedTime", file, line)}, file,
        line));

    auto actualTimeExpr = std::make_shared<ExpressionNode>(
        ExpressionNode::Subtract, clockNode->deepCopy(),
        makeEntity(prefix + "t0", file, line), file, line);
    auto clkErrExpr = std::make_shared<ExpressionNode>(
        ExpressionNode::Subtract, actualTimeExpr,
        makeEntity(prefix + "expectedTime", file, line), file, line);
    loopStreams.push_back(makeStream(
        {clkErrExpr, makeEntity(prefix + "clockError", file, line)}, file,
        line));
    if (needMaxClockErr) {
      loopStreams.push_back(makeStream(
          {makeList({makeEntity(prefix + "clockError", file, line),
                     makeEntity(prefix + "maxClockError", file, line)},
                    file, line),
           makeCall("Greater", {}, file, line),
           makeAnonReaction(
               prefix + "rx_maxClkErr", domName,
               {makeStream({makeEntity(prefix + "clockError", file, line),
                            makeEntity(prefix + "maxClockError", file, line)},
                           file, line)},
               file, line)},
          file, line));
    }
  }

  // User onEvent streams
  for (const auto &ust : userEventStreams) {
    loopStreams.push_back(ust);
  }

  // Delta mode: subtract scheduled delta so remainder carries over (zero drift)
  if (timeMode == 0) {
    if (clockDriven) {
      auto consExpr = std::make_shared<ExpressionNode>(
          ExpressionNode::Add, makeEntity(prefix + "consumedTime", file, line),
          curTargetTime(), file, line);
      loopStreams.push_back(makeStream(
          {consExpr, makeEntity(prefix + "consumedTime", file, line)}, file,
          line));
    }
    auto remExpr = std::make_shared<ExpressionNode>(
        ExpressionNode::Subtract, makeEntity(prefix + "elapsed", file, line),
        curTargetTime(), file, line);
    loopStreams.push_back(makeStream(
        {remExpr, makeEntity(prefix + "elapsed", file, line)}, file, line));
  }

  // Advance index
  loopStreams.push_back(makeStream(
      {std::make_shared<ExpressionNode>(
           ExpressionNode::Add, makeEntity(prefix + "index", file, line),
           makeInt(1, file, line), file, line),
       makeEntity(prefix + "index", file, line)},
      file, line));

  // End-of-sequence handling
  std::vector<ASTNode> endStreams;
  if (hasFixedLoopTime) {
    // Fixed loopTime: pause event firing at end of sequence; scheduleStreams
    // wraps when cycle time reaches loopTime
    endStreams.push_back(makeStream(
        {makeSwitch(true, file, line), makeEntity(burstDoneName, file, line)},
        file, line));
  } else {
    if (needDone) {
      endStreams.push_back(makeStream(
          {makeSwitch(true, file, line), makeEntity(prefix + "done", file, line)},
          file, line));
    }
    if (isLoop || hasRepeatCount) {
      endStreams.push_back(makeStream(
          {makeInt(0, file, line), makeEntity(prefix + "index", file, line)},
          file, line));
      if (timeMode == 1) {
        endStreams.push_back(makeStream(
            {zeroTimeNode(), makeEntity(prefix + "elapsed", file, line)}, file,
            line));
        if (clockDriven) {
          endStreams.push_back(makeStream(
              {makeSwitch(false, file, line),
               makeEntity(prefix + "hasT0", file, line)},
              file, line));
        }
      }
      if (hasRepeatCount) {
        endStreams.push_back(makeStream(
            {std::make_shared<ExpressionNode>(
                 ExpressionNode::Add, makeEntity(prefix + "repeat", file, line),
                 makeInt(1, file, line), file, line),
             makeEntity(prefix + "repeat", file, line)},
            file, line));
        endStreams.push_back(makeStream(
            {makeList({makeEntity(prefix + "repeat", file, line),
                       repeatCountNode->deepCopy()},
                      file, line),
             makeCall("GreaterOrEqual", {}, file, line),
             makeAnonReaction(
                 prefix + "rx_repeatEnd", domName,
                 {makeStream({makeSwitch(false, file, line),
                              makeEntity(prefix + "running", file, line)},
                             file, line)},
                 file, line)},
            file, line));
      }
      // Exit burst loop on wrap to avoid infinite loop when all deltas are 0
      endStreams.push_back(makeStream(
          {makeSwitch(true, file, line), makeEntity(burstDoneName, file, line)},
          file, line));
    } else {
      endStreams.push_back(makeStream(
          {makeSwitch(false, file, line),
           makeEntity(prefix + "running", file, line)},
          file, line));
      endStreams.push_back(makeStream(
          {makeSwitch(true, file, line), makeEntity(burstDoneName, file, line)},
          file, line));
    }
  }

  loopStreams.push_back(makeStream(
      {makeList({makeEntity(prefix + "index", file, line),
                 activeLengthExpr->deepCopy()},
                file, line),
       makeCall("GreaterOrEqual", {}, file, line),
       makeAnonReaction(prefix + "rx_end", domName, endStreams, file, line)},
      file, line));

  newNodes.push_back(makeDecl(
      prefix + "stepAck", "switch",
      {makeProp("default", makeSwitch(false, file, line), file, line),
       makeProp("domain", makeEntity(domName, file, line), file, line)},
      file, line));

  auto stepLoopDecl = makeDecl(
      prefix + "stepLoop", "loop",
      {makeProp("domain", makeEntity(domName, file, line), file, line),
       makeProp("ports",
                makeList({makeDecl("OutputPort", "mainOutputPort",
                                   {makeProp("entity",
                                             makeEntity(burstDoneName, file,
                                                        line),
                                             file, line)},
                                   file, line)},
                         file, line),
                file, line),
       makeProp(
           "entities",
           makeList({makeDecl(burstDoneName, "switch",
                              {makeProp("default", makeSwitch(false, file, line),
                                        file, line),
                               makeProp("domain", makeEntity(domName, file, line),
                                        file, line)},
                              file, line)},
                    file, line),
           file, line),
       makeProp("terminateWhen", makeEntity(burstDoneName, file, line), file,
                line),
       makeProp("streams", makeList(loopStreams, file, line), file, line)},
      file, line);
  newNodes.push_back(stepLoopDecl);

  // Run burst loop first (so t=0 fires on tick 0), then advance elapsed if
  // still running (or drive from clock / external step trigger)
  std::vector<ASTNode> scheduleStreams;
  if (clockDriven) {
    ASTNode scaledClock = std::make_shared<ExpressionNode>(
        ExpressionNode::Subtract, clockNode->deepCopy(),
        makeEntity(prefix + "t0", file, line), file, line);
    ASTNode rateScaleNode = decl->getPropertyValue("rateScale");
    if (!isMissingOrNone(rateScaleNode)) {
      scaledClock = std::make_shared<ExpressionNode>(
          ExpressionNode::Multiply, scaledClock, rateScaleNode->deepCopy(),
          file, line);
    }
    ASTNode clockElapsed =
        (timeMode == 0)
            ? std::make_shared<ExpressionNode>(
                  ExpressionNode::Subtract, scaledClock,
                  makeEntity(prefix + "consumedTime", file, line), file, line)
            : scaledClock;
    scheduleStreams.push_back(makeStream(
        {makeEntity(prefix + "running", file, line),
         makeAnonReaction(
             prefix + "rx_clockSync", domName,
             {makeStream(
                  {makeEntity(prefix + "hasT0", file, line),
                   makeCall("Select",
                            {makeProp("whenOn",
                                      makeEntity(prefix + "t0", file, line),
                                      file, line),
                             makeProp("whenOff", clockNode->deepCopy(), file,
                                      line)},
                            file, line),
                   makeEntity(prefix + "t0", file, line)},
                  file, line),
              makeStream({makeSwitch(true, file, line),
                          makeEntity(prefix + "hasT0", file, line)},
                         file, line),
              makeStream({clockElapsed,
                          makeEntity(prefix + "elapsed", file, line)},
                         file, line)},
             file, line)},
        file, line));
  }

  if (needBurstCount) {
    scheduleStreams.push_back(makeStream(
        {makeInt(0, file, line), makeEntity(prefix + "burstCount", file, line)},
        file, line));
  }
  if (needBurstOverflow) {
    scheduleStreams.push_back(makeStream(
        {makeSwitch(false, file, line),
         makeEntity(prefix + "burstOverflow", file, line)},
        file, line));
  }
  scheduleStreams.push_back(
      makeStream({makeCall(prefix + "stepLoop", {}, file, line),
                  makeEntity(prefix + "stepAck", file, line)},
                 file, line));

  if (!clockDriven) {
    ASTNode advanceExpr = nullptr;
    if (timeUnit == 1 || backend == 2) {
      advanceExpr = std::make_shared<ExpressionNode>(
          ExpressionNode::Add, makeEntity(prefix + "elapsed", file, line),
          useFloatElapsed ? makeReal(1.0, file, line) : makeInt(1, file, line),
          file, line);
    } else {
      ASTNode dtExpr = std::make_shared<ExpressionNode>(
          ExpressionNode::Divide, makeReal(1.0, file, line),
          rateExpr->deepCopy(), file, line);
      ASTNode rateScaleNode = decl->getPropertyValue("rateScale");
      if (!isMissingOrNone(rateScaleNode)) {
        dtExpr = std::make_shared<ExpressionNode>(
            ExpressionNode::Multiply, dtExpr, rateScaleNode->deepCopy(), file,
            line);
      }
      advanceExpr = std::make_shared<ExpressionNode>(
          ExpressionNode::Add, makeEntity(prefix + "elapsed", file, line),
          dtExpr, file, line);
    }

    ASTNode advanceCond =
        (backend == 2)
            ? makeCall("And", {}, file, line)
            : nullptr;
    std::vector<ASTNode> advStreams = {
        makeStream({advanceExpr, makeEntity(prefix + "elapsed", file, line)},
                   file, line)};
    if (needCycleElapsed) {
      ASTNode cycleStep = std::make_shared<ExpressionNode>(
          ExpressionNode::Subtract, advanceExpr->deepCopy(),
          makeEntity(prefix + "elapsed", file, line), file, line);
      ASTNode advCycle = std::make_shared<ExpressionNode>(
          ExpressionNode::Add, makeEntity(prefix + "cycleElapsed", file, line),
          cycleStep, file, line);
      advStreams.push_back(makeStream(
          {advCycle, makeEntity(prefix + "cycleElapsed", file, line)}, file,
          line));
    }
    if (backend == 2) {
      scheduleStreams.push_back(makeStream(
          {makeList({makeEntity(prefix + "running", file, line),
                     stepNode->deepCopy()},
                    file, line),
           advanceCond,
           makeAnonReaction(prefix + "rx_advance", domName, advStreams, file,
                            line)},
          file, line));
    } else {
      scheduleStreams.push_back(makeStream(
          {makeEntity(prefix + "running", file, line),
           makeAnonReaction(prefix + "rx_advance", domName, advStreams, file,
                            line)},
          file, line));
    }
  }

  if (needNextDelay) {
    ASTNode remDelayExpr = std::make_shared<ExpressionNode>(
        ExpressionNode::Subtract, curTargetTime(),
        makeEntity(prefix + "elapsed", file, line), file, line);
    scheduleStreams.push_back(makeStream(
        {makeSwitch(false, file, line),
         makeEntity(prefix + "hasNext", file, line)},
        file, line));
    scheduleStreams.push_back(makeStream(
        {zeroTimeNode(), makeEntity(prefix + "nextDelay", file, line)}, file,
        line));
    scheduleStreams.push_back(makeStream(
        {makeEntity(prefix + "running", file, line),
         makeAnonReaction(
             prefix + "rx_checkNext", domName,
             {makeStream({makeList({makeEntity(prefix + "index", file, line),
                                    activeLengthExpr->deepCopy()},
                                   file, line),
                          makeCall("Less", {}, file, line),
                          makeEntity(prefix + "hasNext", file, line)},
                         file, line)},
             file, line)},
        file, line));
    scheduleStreams.push_back(makeStream(
        {makeEntity(prefix + "hasNext", file, line),
         makeAnonReaction(
             prefix + "rx_setNextDelay", domName,
             {makeStream({remDelayExpr,
                          makeEntity(prefix + "nextDelay", file, line)},
                         file, line)},
             file, line)},
        file, line));
  }

  for (const auto &ss : scheduleStreams) {
    newNodes.push_back(ss);
  }
}

void SequencerResolver::lowerSequencers() {
  if (!m_ctx.tree) {
    return;
  }

  std::vector<std::shared_ptr<DeclarationNode>> sequencers;
  for (const auto &node : m_ctx.tree->getChildren()) {
    if (node && node->getNodeType() == AST::Declaration) {
      auto decl = std::static_pointer_cast<DeclarationNode>(node);
      if (decl->getEntityType() == "sequencer") {
        sequencers.push_back(decl);
      }
    }
  }
  if (sequencers.empty()) {
    return;
  }

  std::vector<ASTNode> replacementChildren;
  for (const auto &node : m_ctx.tree->getChildren()) {
    if (node && node->getNodeType() == AST::Declaration) {
      auto decl = std::static_pointer_cast<DeclarationNode>(node);
      if (decl->getEntityType() == "sequencer") {
        std::vector<ASTNode> loweredNodes;
        lowerSingleSequencer(decl, loweredNodes);
        for (const auto &ln : loweredNodes) {
          replacementChildren.push_back(ln);
        }
        continue;
      }
    }
    replacementChildren.push_back(node);
  }
  m_ctx.tree->setChildren(replacementChildren);

  // Rewrite any external references (e.g. Seq.running, Seq.done, Seq.index)
  for (const auto &decl : sequencers) {
    const std::string seqName = decl->getName();
    const std::string fileName = decl->getFilename();
    const char *file = fileName.c_str();
    int line = decl->getLine();
    std::vector<TableInfo> emptyParams;
    rewriteMemberAccesses(m_ctx.tree, seqName, emptyParams, file, line);
  }
}

} // namespace strd

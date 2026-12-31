/*
    Stride is licensed under the terms of the GNU Affero General Public License
   version 3.

    Copyright (C) 2022-2026 Andres Cabrera
    All rights reserved.
*/

#include "streamexpander.hpp"

#include "astnormalizer.hpp"
#include "rateandtyperesolver.hpp"
#include "stride/parser/arraynode.h"
#include "stride/parser/entitynode.h"
#include "stride/parser/expressionnode.h"
#include "stride/parser/functionnode.h"
#include "stride/parser/generatorrangenode.h"
#include "stride/parser/listnode.h"
#include "stride/parser/propertynode.h"
#include "stride/parser/rangenode.h"
#include "stride/parser/valuenode.h"
#include "stride/stridegen/codeanalysis.hpp"
#include "stride/utils/astfunctions.h"
#include "stride/utils/astquery.h"

#include <algorithm>
#include <cassert>
#include <functional>
#include <iostream>

using namespace strd;

namespace {

ASTNode makeZeroOrFalseForArrayDecl(const std::shared_ptr<DeclarationNode> &decl,
                                    const ASTNode &locNode,
                                    const ScopeStack &scope,
                                    const ASTNode &tree) {
  const std::string fileName = locNode->getFilename();
  const char *file = fileName.c_str();
  int line = locNode->getLine();
  if (decl) {
    const std::string dt =
        CodeAnalysis::getDataTypeForDeclaration(decl, scope, tree);
    if (decl->getEntityType() == "switch" || dt == DataTypes::Switch) {
      return std::make_shared<ValueNode>(false, file, line);
    }
    if (decl->getEntityType() == "string" || dt == DataTypes::String) {
      return std::make_shared<ValueNode>(std::string(""), file, line);
    }
    return std::make_shared<ValueNode>(static_cast<int64_t>(0), file, line);
  }
  return std::make_shared<ValueNode>(false, file, line);
}

ASTNode expandRangesInASTNode(const ASTNode &node, const ScopeStack &scope,
                              const ASTNode &tree, bool isWriteTarget = false) {
  if (!node) {
    return nullptr;
  }

  if (node->getNodeType() == AST::GeneratorRange) {
    auto genRange = std::static_pointer_cast<GeneratorRangeNode>(node);
    int64_t start = ASTFunctions::evaluateConstInteger(genRange->startIndex(),
                                                       scope, tree, nullptr);
    int64_t end = ASTFunctions::evaluateConstInteger(genRange->endIndex(),
                                                     scope, tree, nullptr);
    int64_t step = 1;
    if (genRange->stepIndex()) {
      step = ASTFunctions::evaluateConstInteger(genRange->stepIndex(), scope,
                                                tree, nullptr);
    }
    auto expandedList = std::make_shared<ListNode>(
        nullptr, node->getFilename().c_str(), node->getLine());
    if (step > 0 && end >= start) {
      for (int64_t i = start; i <= end; i += step) {
        expandedList->addChild(std::make_shared<ValueNode>(
            i, node->getFilename().c_str(), node->getLine()));
      }
    } else if (step < 0 && end <= start) {
      for (int64_t i = start; i >= end; i += step) {
        expandedList->addChild(std::make_shared<ValueNode>(
            i, node->getFilename().c_str(), node->getLine()));
      }
    }
    return expandedList;
  }

  if (node->getNodeType() == AST::Stream) {
    auto s = std::static_pointer_cast<StreamNode>(node);
    s->setLeft(expandRangesInASTNode(s->getLeft(), scope, tree, isWriteTarget));
    s->setRight(expandRangesInASTNode(s->getRight(), scope, tree, true));
    return s;
  }

  if (node->getNodeType() == AST::Expression) {
    auto expr = std::static_pointer_cast<ExpressionNode>(node);
    if (expr->isUnary()) {
      expr->replaceValue(
          expandRangesInASTNode(expr->getValue(), scope, tree, false));
    } else {
      expr->replaceLeft(
          expandRangesInASTNode(expr->getLeft(), scope, tree, false));
      expr->replaceRight(
          expandRangesInASTNode(expr->getRight(), scope, tree, false));
    }
    return expr;
  }

  if (node->getNodeType() == AST::Function) {
    // A generator range in a call's property is the callee's to read
    // (Func(range: [0:8]) passes one range, not nine values), so it is left
    // as it is; only the array accesses around it are expanded.
    std::function<ASTNode(const ASTNode &)> expandCallProperty =
        [&](const ASTNode &value) -> ASTNode {
      if (!value || value->getNodeType() == AST::GeneratorRange) {
        return value;
      }
      if (value->getNodeType() == AST::List) {
        auto newList = std::make_shared<ListNode>(
            nullptr, value->getFilename().c_str(), value->getLine());
        for (const auto &child : value->getChildren()) {
          newList->addChild(expandCallProperty(child));
        }
        return newList;
      }
      return expandRangesInASTNode(value, scope, tree, false);
    };
    auto func = std::static_pointer_cast<FunctionNode>(node);
    for (const auto &prop : func->getProperties()) {
      if (prop && prop->getValue()) {
        prop->replaceValue(expandCallProperty(prop->getValue()));
      }
    }
    return func;
  }

  if (node->getNodeType() == AST::Array) {
    auto arrayNode = std::static_pointer_cast<ArrayNode>(node);
    auto indexList = arrayNode->index();
    if (!indexList || indexList->getChildren().empty()) {
      return node;
    }

    auto arrayDecl = ASTQuery::findDeclarationForNode(arrayNode, scope, tree);
    bool hasStaticSize = false;
    int64_t declSize = -1;
    if (arrayDecl &&
        (arrayDecl->getNodeType() == AST::ArrayDeclaration ||
         arrayDecl->getEntityType() == "buffer" ||
         ASTQuery::isGenerator(arrayDecl))) {
      std::vector<LangError> szErrors;
      int sz =
          ASTQuery::getEntityDeclaredSize(arrayDecl, scope, tree, &szErrors);
      if (szErrors.empty() && sz >= 0) {
        hasStaticSize = true;
        declSize = sz;
      }
    }

    auto resolveArrayElement =
        [&](const std::string &arrayName, const ASTNode &idxNode,
            const std::vector<std::string> &ns) -> ASTNode {
      std::vector<LangError> evalErrors;
      int64_t evaluatedIdx = ASTFunctions::evaluateConstInteger(
          idxNode, scope, tree, &evalErrors);
      if (evalErrors.empty()) {
        // Negative constant reads fold to 0 / off (e.g. -1 off-the-board
        // neighbour-table sentinels). Out-of-bounds positive indices and
        // negative write targets are preserved for CodeValidator to reject.
        if (evaluatedIdx < 0 && !isWriteTarget) {
          auto decl = arrayDecl ? arrayDecl
                                : ASTQuery::findDeclarationByName(
                                      arrayName, scope, tree, ns);
          return makeZeroOrFalseForArrayDecl(decl, node, scope, tree);
        }
        auto singleIdxList = std::make_shared<ListNode>(
            std::make_shared<ValueNode>(
                evaluatedIdx, node->getFilename().c_str(), node->getLine()),
            node->getFilename().c_str(), node->getLine());
        return std::make_shared<ArrayNode>(arrayName, singleIdxList,
                                           node->getFilename().c_str(),
                                           node->getLine(), ns);
      }
      auto singleIdxList = std::make_shared<ListNode>(
          idxNode->deepCopy(), node->getFilename().c_str(), node->getLine());
      return std::make_shared<ArrayNode>(arrayName, singleIdxList,
                                         node->getFilename().c_str(),
                                         node->getLine(), ns);
    };

    bool hasCollection = false;
    std::vector<ASTNode> expandedIndexItems;
    for (const auto &idx : indexList->getChildren()) {
      if (idx && idx->getNodeType() == AST::Range) {
        auto range = std::static_pointer_cast<RangeNode>(idx);
        std::vector<LangError> startErrs;
        std::vector<LangError> endErrs;
        int64_t start = ASTFunctions::evaluateConstInteger(
            range->startIndex(), scope, tree, &startErrs);
        int64_t end = ASTFunctions::evaluateConstInteger(
            range->endIndex(), scope, tree, &endErrs);
        const bool validConstSlice =
            startErrs.empty() && endErrs.empty() && start >= 0 &&
            end >= start && (!hasStaticSize || end < declSize);
        if (validConstSlice) {
          hasCollection = true;
          for (int64_t i = start; i <= end; ++i) {
            expandedIndexItems.push_back(std::make_shared<ValueNode>(
                i, node->getFilename().c_str(), node->getLine()));
          }
        } else {
          // Preserve invalid or out-of-bounds slices for CodeValidator
          expandedIndexItems.push_back(idx);
        }
      } else {
        auto expIdx = expandRangesInASTNode(idx, scope, tree, false);
        if (expIdx && expIdx->getNodeType() == AST::List) {
          hasCollection = true;
          for (const auto &sub : expIdx->getChildren()) {
            expandedIndexItems.push_back(sub);
          }
        } else {
          expandedIndexItems.push_back(expIdx ? expIdx : idx);
        }
      }
    }

    if (hasCollection) {
      auto expandedList = std::make_shared<ListNode>(
          nullptr, node->getFilename().c_str(), node->getLine());
      for (const auto &idxItem : expandedIndexItems) {
        if (idxItem && idxItem->getNodeType() == AST::Range) {
          auto singleRangeList = std::make_shared<ListNode>(
              idxItem->deepCopy(), node->getFilename().c_str(),
              node->getLine());
          expandedList->addChild(std::make_shared<ArrayNode>(
              arrayNode->getName(), singleRangeList,
              node->getFilename().c_str(), node->getLine(),
              arrayNode->getNamespaceList()));
        } else {
          expandedList->addChild(resolveArrayElement(
              arrayNode->getName(), idxItem, arrayNode->getNamespaceList()));
        }
      }
      return expandedList;
    }
    if (expandedIndexItems.size() == 1 &&
        expandedIndexItems[0]->getNodeType() != AST::Range) {
      std::vector<LangError> evalErrors;
      int64_t evaluatedIdx = ASTFunctions::evaluateConstInteger(
          expandedIndexItems[0], scope, tree, &evalErrors);
      if (evalErrors.empty() && evaluatedIdx < 0 && !isWriteTarget) {
        return makeZeroOrFalseForArrayDecl(arrayDecl, node, scope, tree);
      }
    }
    return node;
  }

  if (node->getNodeType() == AST::List) {
    auto listNode = std::static_pointer_cast<ListNode>(node);
    auto newList = std::make_shared<ListNode>(
        nullptr, node->getFilename().c_str(), node->getLine());
    for (const auto &child : listNode->getChildren()) {
      auto expChild = expandRangesInASTNode(child, scope, tree, isWriteTarget);
      if (child && child->getNodeType() == AST::GeneratorRange && expChild &&
          expChild->getNodeType() == AST::List) {
        for (const auto &item : expChild->getChildren()) {
          newList->addChild(item);
        }
      } else {
        newList->addChild(expChild);
      }
    }
    return newList;
  }

  return node;
}

int64_t autoBroadcastCount(ASTNode &left,
                           const std::shared_ptr<FunctionNode> &funcNode,
                           const ScopeStack &scope, const ASTNode &tree) {
  if (!left || funcNode->getCompilerProperty("_bundleIndices")) {
    return 0;
  }
  auto funcDecl = ASTQuery::findDeclarationForNode(funcNode, scope, tree);
  if (!funcDecl) {
    return 0;
  }
  const int numInputs =
      CodeAnalysis::getTypeNumInputs(funcDecl, scope, tree, nullptr);
  if (numInputs < 1) {
    return 0;
  }

  const std::vector<ASTNode> items = left->getNodeType() == AST::List
                                         ? left->getChildren()
                                         : std::vector<ASTNode>{left};
  std::vector<ASTNode> expandedItems;
  std::vector<int64_t> widths;
  for (const auto &item : items) {
    if (item && item->getNodeType() == AST::List) {
      expandedItems.push_back(item);
      widths.push_back(static_cast<int64_t>(item->getChildren().size()));
    } else if (item && item->getNodeType() == AST::Entity) {
      const int size =
          CodeAnalysis::getNodeNumOutputs(item, scope, tree, nullptr);
      if (size < 0) {
        return 0;
      }
      if (size > 1) {
        auto entityNode = std::static_pointer_cast<EntityNode>(item);
        auto elements = std::make_shared<ListNode>(
            nullptr, item->getFilename().c_str(), item->getLine());
        for (int64_t i = 0; i < size; ++i) {
          auto indexList = std::make_shared<ListNode>(
              std::make_shared<ValueNode>(i, item->getFilename().c_str(),
                                          item->getLine()),
              item->getFilename().c_str(), item->getLine());
          elements->addChild(std::make_shared<ArrayNode>(
              entityNode->getName(), indexList, item->getFilename().c_str(),
              item->getLine(), entityNode->getNamespaceList()));
        }
        expandedItems.push_back(elements);
      } else {
        expandedItems.push_back(item);
      }
      widths.push_back(size > 1 ? size : 1);
    } else {
      expandedItems.push_back(item);
      widths.push_back(1);
    }
  }

  auto newLeft = std::make_shared<ListNode>(
      nullptr, left->getFilename().c_str(), left->getLine());
  int64_t count = 0;
  if (numInputs == 1) {
    for (const auto &item : expandedItems) {
      if (item && item->getNodeType() == AST::List) {
        for (const auto &element : item->getChildren()) {
          newLeft->addChild(element);
        }
      } else {
        newLeft->addChild(item);
      }
    }
    count = static_cast<int64_t>(newLeft->getChildren().size());
  } else {
    if (static_cast<int>(items.size()) != numInputs) {
      return 0;
    }
    for (int64_t width : widths) {
      if (width > 1) {
        if (count > 1 && width != count) {
          auto widthsNode = std::make_shared<ListNode>(
              std::make_shared<ValueNode>(
                  count, funcNode->getFilename().c_str(), funcNode->getLine()),
              funcNode->getFilename().c_str(), funcNode->getLine());
          widthsNode->addChild(std::make_shared<ValueNode>(
              width, funcNode->getFilename().c_str(), funcNode->getLine()));
          funcNode->setCompilerProperty("_broadcastMismatch", widthsNode);
          return 0;
        }
        count = width;
      }
    }
    for (const auto &item : expandedItems) {
      newLeft->addChild(item);
    }
  }
  if (count <= 1) {
    return 0;
  }
  left = newLeft;
  return count;
}

ASTNode flattenListIfNested(const ASTNode &left) {
  if (!left || left->getNodeType() != AST::List) {
    return left;
  }
  auto inList = std::static_pointer_cast<ListNode>(left);
  bool hasNestedList = false;
  for (const auto &c : inList->getChildren()) {
    if (c && c->getNodeType() == AST::List) {
      hasNestedList = true;
      break;
    }
  }
  if (!hasNestedList) {
    return left;
  }
  auto flatList = std::make_shared<ListNode>(
      nullptr, inList->getFilename().c_str(), inList->getLine());
  std::function<void(const ASTNode &)> flatten = [&](const ASTNode &item) {
    if (item && item->getNodeType() == AST::List) {
      for (const auto &child : item->getChildren()) {
        flatten(child);
      }
    } else if (item) {
      flatList->addChild(item);
    }
  };
  flatten(inList);
  return flatList;
}

// An element of a named array, or the entity itself if it is not an array
ASTNode elementOf(const ASTNode &entity, int index, const ScopeStack &scope,
                  const ASTNode &tree) {
  auto decl = ASTQuery::findDeclarationForNode(entity, scope, tree);
  if (!decl || decl->getNodeType() != AST::ArrayDeclaration) {
    return entity->deepCopy();
  }
  auto node = std::static_pointer_cast<EntityNode>(entity);
  const std::string file = entity->getFilename();
  auto indices = std::make_shared<ListNode>(
      std::make_shared<ValueNode>(static_cast<int64_t>(index), file.c_str(),
                                  entity->getLine(), entity->getColumn()),
      file.c_str(), entity->getLine(), entity->getColumn());
  return std::make_shared<ArrayNode>(node->getName(), indices, file.c_str(),
                                     entity->getLine(), entity->getColumn(),
                                     node->getNamespaceList());
}

// The elements a stream member stands for, one by one: those of a list, of an
// array named without an index, or the member itself. Empty if they can't be
// taken apart: a call, or an expression of whole arrays. A buffer is one
// element, because a stream pushes a value to it.
std::vector<ASTNode> memberElements(const ASTNode &member,
                                    const ScopeStack &scope,
                                    const ASTNode &tree) {
  if (!member || member->getNodeType() == AST::Function ||
      member->getNodeType() == AST::Stream) {
    return {};
  }
  std::vector<ASTNode> elements;
  if (member->getNodeType() == AST::List) {
    for (const auto &child : member->getChildren()) {
      auto childElements = memberElements(child, scope, tree);
      if (childElements.empty()) {
        return {};
      }
      elements.insert(elements.end(), childElements.begin(),
                      childElements.end());
    }
    return elements;
  }
  if (member->getNodeType() == AST::Entity) {
    auto decl = ASTQuery::findDeclarationForNode(member, scope, tree);
    if (decl && decl->getNodeType() == AST::ArrayDeclaration &&
        decl->getEntityType() != "buffer") {
      const int size = ASTQuery::getNodeSize(member, scope, tree);
      for (int i = 0; i < size; ++i) {
        elements.push_back(elementOf(member, i, scope, tree));
      }
      return elements;
    }
  } else if (CodeAnalysis::getNodeNumOutputs(member, scope, tree) > 1) {
    return {};
  }
  return {member->deepCopy()};
}

// The elements of a member that a stream writes to, empty if it has any that
// is not a name
std::vector<ASTNode> targetElements(const ASTNode &member,
                                    const ScopeStack &scope,
                                    const ASTNode &tree) {
  auto elements = memberElements(member, scope, tree);
  for (const auto &element : elements) {
    if (element->getNodeType() != AST::Entity &&
        element->getNodeType() != AST::Array) {
      return {};
    }
  }
  return elements;
}

} // namespace

void StreamExpander::expandValueRanges() {
  auto expandProperty = [&](const std::shared_ptr<DeclarationNode> &decl,
                            const std::string &propertyName) {
    auto value = decl->getPropertyValue(propertyName);
    if (!value || value->getNodeType() != AST::List) {
      return;
    }
    bool hasRange = false;
    for (const auto &item : value->getChildren()) {
      if (item && item->getNodeType() == AST::GeneratorRange) {
        hasRange = true;
        break;
      }
    }
    if (!hasRange) {
      return;
    }
    auto expanded = std::make_shared<ListNode>(
        nullptr, value->getFilename().c_str(), value->getLine());
    for (const auto &item : value->getChildren()) {
      if (item && item->getNodeType() == AST::GeneratorRange) {
        auto values = expandRangesInASTNode(item, {}, m_ctx.tree);
        for (const auto &element : values->getChildren()) {
          expanded->addChild(element);
        }
      } else {
        expanded->addChild(item);
      }
    }
    decl->replacePropertyValue(propertyName, expanded);
  };

  std::function<void(const ASTNode &)> processContainer =
      [&](const ASTNode &container) {
        if (!container) {
          return;
        }
        for (const auto &child : container->getChildren()) {
          if (!child || (child->getNodeType() != AST::Declaration &&
                         child->getNodeType() != AST::ArrayDeclaration)) {
            continue;
          }
          auto decl = std::static_pointer_cast<DeclarationNode>(child);
          expandProperty(decl, "default");
          if (decl->getEntityType() == "constant") {
            expandProperty(decl, "value");
          }
          for (const auto &p : decl->getProperties()) {
            if (p && p->getValue() && p->getValue()->getNodeType() == AST::List) {
              processContainer(p->getValue());
            }
          }
        }
      };
  processContainer(m_ctx.tree);
}

std::vector<ASTNode> StreamExpander::expandSingleIndexedStream(
    const std::shared_ptr<StreamNode> &stream, const ScopeStack &scope,
    const ASTNode &tree,
    std::vector<std::pair<std::string, int64_t>> &newBundles) {
  if (!stream) {
    return {};
  }

  ASTNode left = expandRangesInASTNode(stream->getLeft(), scope, tree);
  ASTNode right = stream->getRight();

  std::shared_ptr<FunctionNode> funcNode;
  ASTNode outNode;

  if (right) {
    if (right->getNodeType() == AST::Stream) {
      auto subStream = std::static_pointer_cast<StreamNode>(right);
      if (subStream->getLeft() &&
          subStream->getLeft()->getNodeType() == AST::Function) {
        funcNode = std::static_pointer_cast<FunctionNode>(subStream->getLeft());
        funcNode = std::static_pointer_cast<FunctionNode>(
            expandRangesInASTNode(funcNode, scope, tree, false));
        subStream->setLeft(funcNode);
        outNode =
            expandRangesInASTNode(subStream->getRight(), scope, tree, true);
      }
    } else if (right->getNodeType() == AST::Function) {
      funcNode = std::static_pointer_cast<FunctionNode>(
          expandRangesInASTNode(right, scope, tree, false));
      stream->setRight(funcNode);
    }
  }

  if (!funcNode) {
    stream->setLeft(left);
    if (right && right->getNodeType() == AST::Stream) {
      auto subStream = std::static_pointer_cast<StreamNode>(right);
      subStream->setLeft(
          expandRangesInASTNode(subStream->getLeft(), scope, tree, true));
      subStream->setRight(
          expandRangesInASTNode(subStream->getRight(), scope, tree, true));
    } else if (right) {
      stream->setRight(expandRangesInASTNode(right, scope, tree, true));
    }
    return {};
  }

  auto multiInstProp = funcNode->getCompilerProperty("_multiInstance");
  if (!multiInstProp) {
    multiInstProp = funcNode->getCompilerProperty("_arrayIndices");
  }
  if (!multiInstProp && autoBroadcastCount(left, funcNode, scope, tree) > 0) {
    multiInstProp = std::make_shared<ValueNode>(
        true, funcNode->getFilename().c_str(), funcNode->getLine());
  }
  if (!multiInstProp) {
    left = flattenListIfNested(left);
    stream->setLeft(left);
    if (outNode) {
      auto subStream = std::static_pointer_cast<StreamNode>(right);
      subStream->setRight(outNode);
    }
    return {};
  }

  ASTNode tailHead;
  ASTNode tailRest;
  if (outNode && outNode->getNodeType() == AST::Stream) {
    auto tail = std::static_pointer_cast<StreamNode>(outNode);
    tailHead = tail->getLeft();
    tailRest = tail->getRight();
  } else if (outNode && outNode->getNodeType() == AST::Function) {
    tailHead = outNode;
  }
  const bool outputsToArrays =
      tailHead && tailHead->getNodeType() == AST::Function;
  if (tailHead) {
    outNode = outputsToArrays
                  ? nullptr
                  : expandRangesInASTNode(tailHead, scope, tree, true);
  }

  int64_t N = 0;
  if (left && left->getNodeType() == AST::List) {
    auto inList = std::static_pointer_cast<ListNode>(left);
    for (const auto &item : inList->getChildren()) {
      if (item && item->getNodeType() == AST::List) {
        int s = static_cast<int>(item->getChildren().size());
        if (s > N) {
          N = s;
        }
      }
    }
    if (N <= 0) {
      auto funcDecl = ASTQuery::findDeclarationForNode(funcNode, scope, tree);
      int numDeclInputs =
          funcDecl
              ? CodeAnalysis::getTypeNumInputs(funcDecl, scope, tree, nullptr)
              : 1;
      if (numDeclInputs >= 0 && numDeclInputs <= 1) {
        N = static_cast<int64_t>(inList->getChildren().size());
      }
    }
  } else if (left && left->getNodeType() == AST::Array) {
    int s = CodeAnalysis::getNodeNumOutputs(left, scope, tree, nullptr);
    if (s > N) {
      N = s;
    }
  }

  if (N <= 0 && outNode && outNode->getNodeType() == AST::List) {
    auto outList = std::static_pointer_cast<ListNode>(outNode);
    if (outList->getChildren().size() == 1 &&
        outList->getChildren()[0]->getNodeType() == AST::List) {
      N = static_cast<int64_t>(outList->getChildren()[0]->getChildren().size());
    } else {
      N = static_cast<int64_t>(outList->getChildren().size());
    }
  }
  if (N <= 0) {
    N = 1;
  }

  std::vector<ASTNode> instanceInputs(N);
  if (left && left->getNodeType() == AST::List) {
    auto inList = std::static_pointer_cast<ListNode>(left);
    const auto &inChildren = inList->getChildren();
    bool isFlatList = false;
    if (static_cast<int64_t>(inChildren.size()) == N) {
      bool allScalars = true;
      for (const auto &c : inChildren) {
        if (c && c->getNodeType() == AST::List &&
            static_cast<int64_t>(c->getChildren().size()) == N) {
          allScalars = false;
          break;
        }
      }
      if (allScalars) {
        auto funcDecl = ASTQuery::findDeclarationForNode(funcNode, scope, tree);
        int numDeclInputs =
            funcDecl
                ? CodeAnalysis::getTypeNumInputs(funcDecl, scope, tree, nullptr)
                : 1;
        if (numDeclInputs >= 0 && numDeclInputs <= 1) {
          isFlatList = true;
        }
      }
    }
    if (isFlatList) {
      for (int64_t i = 0; i < N; ++i) {
        instanceInputs[i] = inChildren[i]->deepCopy();
      }
    } else {
      for (int64_t i = 0; i < N; ++i) {
        auto tupleList = std::make_shared<ListNode>(
            nullptr, stream->getFilename().c_str(), stream->getLine());
        for (const auto &c : inChildren) {
          if (c && c->getNodeType() == AST::List &&
              static_cast<int64_t>(c->getChildren().size()) == N) {
            tupleList->addChild(c->getChildren()[i]->deepCopy());
          } else {
            tupleList->addChild(c->deepCopy());
          }
        }
        instanceInputs[i] = tupleList;
      }
    }
  } else if (left) {
    for (int64_t i = 0; i < N; ++i) {
      instanceInputs[i] = left->deepCopy();
    }
  }

  std::vector<ASTNode> instanceOutputs(N);
  if (outNode) {
    if (outNode->getNodeType() == AST::List) {
      auto outList = std::static_pointer_cast<ListNode>(outNode);
      if (static_cast<int64_t>(outList->getChildren().size()) == N) {
        for (int64_t i = 0; i < N; ++i) {
          instanceOutputs[i] = outList->getChildren()[i]->deepCopy();
        }
      } else if (outList->getChildren().size() == 1 &&
                 outList->getChildren()[0]->getNodeType() == AST::List &&
                 static_cast<int64_t>(
                     outList->getChildren()[0]->getChildren().size()) == N) {
        for (int64_t i = 0; i < N; ++i) {
          instanceOutputs[i] =
              outList->getChildren()[0]->getChildren()[i]->deepCopy();
        }
      } else {
        // Calls with several outputs take as many elements each
        const auto targets = targetElements(outNode, scope, tree);
        auto funcDecl = ASTQuery::findDeclarationForNode(funcNode, scope, tree);
        const int outputs =
            funcDecl
                ? CodeAnalysis::getTypeNumOutputs(funcDecl, scope, tree, nullptr)
                : 0;
        const bool shared =
            outputs > 0 &&
            static_cast<int64_t>(targets.size()) == N * outputs;
        if (N > 1 && !shared && outputs > 0 && !targets.empty()) {
          LangError error;
          error.type = LangError::StreamMemberSizeMismatch;
          outNode->copyLocationTo(error);
          error.errorTokens = {std::to_string(N * outputs) + " ",
                               funcNode->getName(),
                               std::to_string(targets.size())};
          m_ctx.errors.push_back(error);
        }
        for (int64_t i = 0; i < N; ++i) {
          if (N == 1 || !shared) {
            instanceOutputs[i] = outNode->deepCopy();
          } else if (outputs == 1) {
            instanceOutputs[i] = targets[static_cast<size_t>(i)];
          } else {
            auto part = std::make_shared<ListNode>(
                nullptr, outNode->getFilename().c_str(), outNode->getLine());
            for (int64_t k = i * outputs; k < (i + 1) * outputs; ++k) {
              part->addChild(targets[static_cast<size_t>(k)]);
            }
            instanceOutputs[i] = part;
          }
        }
      }
    } else {
      // An array named without an index takes one call's value per element
      auto outDecl = outNode->getNodeType() == AST::Entity
                         ? ASTQuery::findDeclarationForNode(outNode, scope, tree)
                         : nullptr;
      auto funcDecl = ASTQuery::findDeclarationForNode(funcNode, scope, tree);
      const bool perElement =
          N > 1 && outDecl &&
          outDecl->getNodeType() == AST::ArrayDeclaration && funcDecl &&
          CodeAnalysis::getTypeNumOutputs(funcDecl, scope, tree, nullptr) == 1;
      const int outSize =
          perElement ? ASTQuery::getNodeSize(outNode, scope, tree) : 0;
      if (perElement && outSize > 0 && outSize != N) {
        LangError error;
        error.type = LangError::StreamMemberSizeMismatch;
        outNode->copyLocationTo(error);
        error.errorTokens = {std::to_string(N) + " ", funcNode->getName(),
                             std::to_string(outSize)};
        m_ctx.errors.push_back(error);
      }
      for (int64_t i = 0; i < N; ++i) {
        instanceOutputs[i] =
            perElement ? elementOf(outNode, static_cast<int>(i), scope, tree)
                       : outNode->deepCopy();
      }
    }
  }

  int64_t currentGroupId = ++m_parallelGroupId;
  std::string originFuncName = funcNode->getName();

  std::shared_ptr<ListNode> bundleElements;
  if (outputsToArrays) {
    std::string bundleName =
        "__" + originFuncName + "_Out" + std::to_string(currentGroupId);
    newBundles.push_back({bundleName, N});
    bundleElements = std::make_shared<ListNode>(
        nullptr, stream->getFilename().c_str(), stream->getLine());
    for (int64_t i = 0; i < N; ++i) {
      ASTNode element;
      if (N == 1) {
        element = std::make_shared<EntityNode>(
            bundleName, stream->getFilename().c_str(), stream->getLine());
      } else {
        auto indexList = std::make_shared<ListNode>(
            std::make_shared<ValueNode>(i, stream->getFilename().c_str(),
                                        stream->getLine()),
            stream->getFilename().c_str(), stream->getLine());
        element = std::make_shared<ArrayNode>(bundleName, indexList,
                                              stream->getFilename().c_str(),
                                              stream->getLine());
      }
      instanceOutputs[i] = element;
      bundleElements->addChild(element->deepCopy());
    }
  }

  auto tagParallelNode = [&](const ASTNode &target, int64_t index) {
    const std::string fileName = stream->getFilename();
    const char *file = fileName.c_str();
    int line = stream->getLine();
    target->setCompilerProperty(
        "_parallelGroup",
        std::make_shared<ValueNode>(currentGroupId, file, line));
    target->setCompilerProperty("_instanceIndex",
                                std::make_shared<ValueNode>(index, file, line));
    target->setCompilerProperty("_instanceCount",
                                std::make_shared<ValueNode>(N, file, line));
    target->setCompilerProperty(
        "_unrolledFrom",
        std::make_shared<ValueNode>(originFuncName, file, line));
  };

  std::vector<ASTNode> expandedStreams;
  expandedStreams.reserve(N);
  for (int64_t i = 0; i < N; ++i) {
    auto funcClone =
        std::static_pointer_cast<FunctionNode>(funcNode->deepCopy());
    funcClone->removeCompilerProperty("_arrayIndices");
    funcClone->removeCompilerProperty("_multiInstance");
    tagParallelNode(funcClone, i);

    ASTNode singleStream;
    if (instanceOutputs[i]) {
      auto sub = std::make_shared<StreamNode>(funcClone, instanceOutputs[i],
                                              stream->getFilename().c_str(),
                                              stream->getLine());
      singleStream = std::make_shared<StreamNode>(instanceInputs[i], sub,
                                                  stream->getFilename().c_str(),
                                                  stream->getLine());
    } else {
      singleStream = std::make_shared<StreamNode>(instanceInputs[i], funcClone,
                                                  stream->getFilename().c_str(),
                                                  stream->getLine());
    }
    tagParallelNode(singleStream, i);
    expandedStreams.push_back(singleStream);
  }

  if (outputsToArrays || tailRest) {
    std::shared_ptr<StreamNode> continuation;
    if (outputsToArrays) {
      ASTNode rest = tailHead;
      if (tailRest) {
        rest = std::make_shared<StreamNode>(tailHead, tailRest,
                                            stream->getFilename().c_str(),
                                            stream->getLine());
      }
      continuation = std::make_shared<StreamNode>(bundleElements, rest,
                                                  stream->getFilename().c_str(),
                                                  stream->getLine());
    } else {
      continuation = std::make_shared<StreamNode>(
          tailHead, tailRest, stream->getFilename().c_str(), stream->getLine());
    }
    auto expandedContinuation =
        expandSingleIndexedStream(continuation, scope, tree, newBundles);
    if (expandedContinuation.empty()) {
      expandedStreams.push_back(continuation);
    } else {
      expandedStreams.insert(expandedStreams.end(),
                             expandedContinuation.begin(),
                             expandedContinuation.end());
    }
  }

  return expandedStreams;
}

void StreamExpander::expandIndexedStreams() {
  std::vector<ASTNode> rootDeclarations;
  auto declareBundles =
      [&](const std::vector<std::pair<std::string, int64_t>> &bundles,
          const std::shared_ptr<DeclarationNode> &owner) {
        for (const auto &[name, size] : bundles) {
          auto bundle = AstNormalizer::createSignalDeclaration(
              name, static_cast<int>(size), {}, m_ctx.tree);
          auto entities = owner ? owner->getPropertyValue("entities") : nullptr;
          if (entities && entities->getNodeType() == AST::List) {
            entities->addChild(bundle);
          } else {
            rootDeclarations.push_back(bundle);
          }
        }
      };

  std::function<void(const ASTNode &, const std::shared_ptr<DeclarationNode> &)>
      processContainer = [&](const ASTNode &container,
                             const std::shared_ptr<DeclarationNode> &owner) {
        if (!container) {
          return;
        }
        auto children = container->getChildren();
        std::vector<ASTNode> newChildren;
        bool modified = false;

        for (const auto &child : children) {
          if (child && child->getNodeType() == AST::Stream) {
            auto stream = std::static_pointer_cast<StreamNode>(child);
            std::vector<std::pair<std::string, int64_t>> newBundles;
            auto expanded =
                expandSingleIndexedStream(stream, {}, m_ctx.tree, newBundles);
            declareBundles(newBundles, owner);
            if (!expanded.empty()) {
              newChildren.insert(newChildren.end(), expanded.begin(),
                                 expanded.end());
              modified = true;
            } else {
              newChildren.push_back(child);
            }
          } else {
            newChildren.push_back(child);
            if (child && (child->getNodeType() == AST::Declaration ||
                          child->getNodeType() == AST::ArrayDeclaration)) {
              auto decl = std::static_pointer_cast<DeclarationNode>(child);
              for (const char *propName :
                   {"streams", "updateGuard", "onEntry", "onProcess", "onExit",
                    "onTransition"}) {
                auto streams = decl->getPropertyValue(propName);
                if (!streams) {
                  continue;
                }
                if (streams->getNodeType() == AST::List) {
                  processContainer(streams, decl);
                } else if (streams->getNodeType() == AST::Stream) {
                  auto stream = std::static_pointer_cast<StreamNode>(streams);
                  std::vector<std::pair<std::string, int64_t>> newBundles;
                  auto expanded = expandSingleIndexedStream(stream, {},
                                                            m_ctx.tree,
                                                            newBundles);
                  declareBundles(newBundles, decl);
                  if (!expanded.empty()) {
                    auto newStreamsList = std::make_shared<ListNode>(
                        nullptr, streams->getFilename().c_str(),
                        streams->getLine());
                    for (const auto &s : expanded) {
                      newStreamsList->addChild(s);
                    }
                    decl->replacePropertyValue(propName, newStreamsList);
                  }
                }
              }
              for (const auto &p : decl->getProperties()) {
                if (p && p->getValue() &&
                    p->getValue()->getNodeType() == AST::List) {
                  for (const auto &item : p->getValue()->getChildren()) {
                    if (item &&
                        (item->getNodeType() == AST::Declaration ||
                         item->getNodeType() == AST::ArrayDeclaration)) {
                      processContainer(p->getValue(), decl);
                      break;
                    }
                  }
                }
              }
            }
          }
        }
        if (modified) {
          container->setChildren(newChildren);
        }
      };

  processContainer(m_ctx.tree, nullptr);
  for (const auto &decl : rootDeclarations) {
    m_ctx.tree->addChild(decl);
  }
}

void StreamExpander::expandParallel() {
  // Copy: the loop adds declarations to the tree.
  const std::vector<ASTNode> children = m_ctx.tree->getChildren();
  for (const ASTNode &node : children) {
    if (node && node->getNodeType() == AST::Stream) {
      auto stream = std::static_pointer_cast<StreamNode>(node);
      expandParallelStream(stream, ScopeStack(), m_ctx.tree);
      auto declarations =
          declareUnknownStreamSymbols(stream, nullptr, ScopeStack(), m_ctx.tree);
      for (const ASTNode &decl : declarations) {
        if (decl &&
            !ASTQuery::findDeclarationForNode(decl, ScopeStack(), m_ctx.tree)) {
          m_ctx.tree->addChild(decl);
        }
      }
    }
  }
}

void StreamExpander::expandParallelStream(
    const std::shared_ptr<StreamNode> &stream, const ScopeStack &scopeStack,
    const ASTNode &tree) {
  std::shared_ptr<StreamNode> subStream = stream;
  ASTNode left = stream->getLeft();
  ASTNode right = stream->getRight();
  std::vector<std::pair<int, int>> IOs;

  while (right) {
    if (left->getNodeType() == AST::Function) {
      int funcInputs =
          CodeAnalysis::getNodeNumInputs(left, scopeStack, tree);
      if (funcInputs != CodeAnalysis::SIZE_MEMBER_ACCESS) {
        ASTNode newFunctions = expandFunctionFromProperties(
            std::static_pointer_cast<FunctionNode>(left), scopeStack, tree);
        if (newFunctions) {
          subStream->setLeft(newFunctions);
          left = subStream->getLeft();
        }
      }
    }
    IOs.push_back({CodeAnalysis::getNodeNumInputs(left, scopeStack, tree),
                   CodeAnalysis::getNodeNumOutputs(left, scopeStack, tree)});

    if (right->getNodeType() == AST::Stream) {
      subStream = std::static_pointer_cast<StreamNode>(right);
      left = subStream->getLeft();
      right = subStream->getRight();
    } else {
      if (right->getNodeType() == AST::Function) {
        ASTNode newFunctions = expandFunctionFromProperties(
            std::static_pointer_cast<FunctionNode>(right), scopeStack, tree);
        if (newFunctions) {
          subStream->setRight(newFunctions);
          right = subStream->getRight();
        }
      }
      IOs.push_back({CodeAnalysis::getNodeNumInputs(right, scopeStack, tree),
                     CodeAnalysis::getNodeNumOutputs(right, scopeStack, tree)});
      right = nullptr;
    }
  }

  std::vector<int> numCopies;
  numCopies.push_back(1);
  for (size_t i = 1; i < IOs.size(); ++i) {
    int numPrevOut = IOs[i - 1].second * numCopies.back();
    int numCurIn = IOs[i].first;
    if (numPrevOut == -1) {
      numCopies.push_back(1);
      continue;
    }
    if (numPrevOut > numCurIn) {
      if (numCurIn > 0 && numPrevOut % numCurIn == 0) {
        numCopies.push_back(numPrevOut / numCurIn);
      } else {
        numCopies.push_back(1);
      }
    } else {
      numCopies.push_back(1);
    }
  }
  if (numCopies.size() == IOs.size()) {
    expandStreamToSizes(stream, numCopies, -1, scopeStack);
  }
}

void StreamExpander::expandStreamToSizes(
    const std::shared_ptr<StreamNode> &stream, std::vector<int> &neededCopies,
    int previousOutSize, const ScopeStack &scopeStack) {
  ASTNode left = stream->getLeft();
  if (previousOutSize == -1) {
    previousOutSize = 1;
  }

  if (left->getNodeType() == AST::Function) {
    int numCopies = neededCopies.front();
    if (numCopies > 1) {
      auto newLeft = std::make_shared<ListNode>(
          left, left->getFilename().data(), left->getLine());
      for (int i = 1; i < numCopies; ++i) {
        newLeft->addChild(left->deepCopy());
      }
      stream->setLeft(newLeft);
    }
  }
  previousOutSize = CodeAnalysis::getNodeNumOutputs(stream->getLeft(),
                                                    scopeStack, m_ctx.tree);
  if (previousOutSize < 0) {
    previousOutSize = 1;
  }
  neededCopies.erase(neededCopies.begin());
  ASTNode right = stream->getRight();
  if (right->getNodeType() == AST::Stream) {
    expandStreamToSizes(std::static_pointer_cast<StreamNode>(right),
                        neededCopies, previousOutSize, scopeStack);
  } else {
    int rightSize = ASTQuery::getNodeSize(right, scopeStack, m_ctx.tree);
    if (right->getNodeType() == AST::Entity ||
        right->getNodeType() == AST::Function) {
      int numCopies = neededCopies.front();
      if (rightSize < 0 && right->getNodeType() == AST::Entity) {
        auto newDecls = declareUnknownEntity(
            std::static_pointer_cast<EntityNode>(right), previousOutSize,
            scopeStack, m_ctx.tree);
        for (const ASTNode &decl : newDecls) {
          m_ctx.tree->addChild(decl);
        }
      } else if (numCopies > 1 && right->getNodeType() == AST::Function) {
        auto newRight = std::make_shared<ListNode>(
            right, right->getFilename().data(), right->getLine());
        for (int i = 1; i < numCopies; ++i) {
          newRight->addChild(right->deepCopy());
        }
        stream->setRight(newRight);
      }
    }
    neededCopies.erase(neededCopies.begin());
    assert(neededCopies.empty());
  }
}

ASTNode StreamExpander::expandFunctionFromProperties(
    const std::shared_ptr<FunctionNode> &func, const ScopeStack &scopeStack,
    const ASTNode &tree) {
  int dataSize = CodeAnalysis::getFunctionNumInstances(func, scopeStack, tree);
  if (dataSize <= 1) {
    return nullptr;
  }

  auto props = func->getProperties();
  auto newFunctions = std::make_shared<ListNode>(
      nullptr, func->getFilename().c_str(), func->getLine());
  for (int i = 0; i < dataSize; ++i) {
    newFunctions->addChild(func->deepCopy());
  }

  for (const auto &prop : props) {
    ASTNode value = prop->getValue();
    int numOuts = CodeAnalysis::getNodeNumOutputs(value, scopeStack, tree);
    if (numOuts != 1 && numOuts != dataSize) {
      return nullptr;
    }
    if (numOuts == 1) {
      for (const ASTNode &newFunction : newFunctions->getChildren()) {
        std::static_pointer_cast<FunctionNode>(newFunction)
            ->replacePropertyValue(prop->getName(), value->deepCopy());
      }
    } else if (value->getNodeType() == AST::Entity) {
      auto nameNode = std::static_pointer_cast<EntityNode>(value);
      auto decl = ASTQuery::findDeclarationForNode(nameNode, scopeStack, tree);
      int size = ASTQuery::getEntityDeclaredSize(decl, scopeStack, tree);
      if (size != dataSize) {
        return nullptr;
      }
      for (int i = 0; i < size; ++i) {
        auto indexList = std::make_shared<ListNode>(
            std::make_shared<ValueNode>(static_cast<int64_t>(i),
                                        prop->getFilename().c_str(),
                                        prop->getLine()),
            prop->getFilename().c_str(), prop->getLine());
        auto newArrayNode = std::make_shared<ArrayNode>(
            nameNode->getName(), indexList, prop->getFilename().c_str(),
            prop->getLine(), nameNode->getNamespaceList());
        std::static_pointer_cast<FunctionNode>(newFunctions->getChildren()[i])
            ->replacePropertyValue(prop->getName(), newArrayNode);
      }
    } else if (value->getNodeType() == AST::List) {
      const auto &values = value->getChildren();
      const auto &functions = newFunctions->getChildren();
      if (values.size() != functions.size()) {
        return nullptr;
      }
      for (size_t i = 0; i < static_cast<size_t>(dataSize); ++i) {
        std::static_pointer_cast<FunctionNode>(functions[i])
            ->setPropertyValue(prop->getName(), values[i]->deepCopy());
      }
    }
  }
  return newFunctions;
}

namespace {

enum class PlatformAccess { None, Read, Write };

// Whether using this entity calls the platform instead of a variable: to read
// it (a platformEntity with outputs, such as AudioIn), or to write it
PlatformAccess platformAccess(const ASTNode &node, const ScopeStack &scope,
                              const ASTNode &tree) {
  if (!node || (node->getNodeType() != AST::Entity &&
                node->getNodeType() != AST::Array)) {
    return PlatformAccess::None;
  }
  auto decl = ASTQuery::findDeclarationForNode(node, scope, tree);
  auto typeDecl = decl ? ASTQuery::findTypeDeclarationByName(
                             decl->getEntityType(), scope, tree)
                       : nullptr;
  if (!typeDecl || typeDecl->getEntityType() != "platformEntity") {
    return PlatformAccess::None;
  }
  auto outputs = typeDecl->getPropertyValue("outputs");
  return outputs && outputs->getNodeType() == AST::List &&
                 !outputs->getChildren().empty()
             ? PlatformAccess::Read
             : PlatformAccess::Write;
}

bool isPlatformRead(const ASTNode &node, const ScopeStack &scope,
                    const ASTNode &tree) {
  return platformAccess(node, scope, tree) == PlatformAccess::Read;
}

// The size of a platform array named without an index (AudioOut), 0 for
// anything else
int platformArraySize(const ASTNode &node, PlatformAccess access,
                      const ScopeStack &scope, const ASTNode &tree) {
  if (!node || node->getNodeType() != AST::Entity ||
      platformAccess(node, scope, tree) != access) {
    return 0;
  }
  auto decl = ASTQuery::findDeclarationForNode(node, scope, tree);
  return decl->getNodeType() == AST::ArrayDeclaration
             ? std::max(0, ASTQuery::getNodeSize(node, scope, tree))
             : 0;
}

// Whether the module reads this property, so that a call can compute it
bool isInputProperty(const std::shared_ptr<DeclarationNode> &funcDecl,
                     const std::string &propertyName) {
  auto ports = funcDecl ? funcDecl->getPropertyValue("ports") : nullptr;
  if (!ports) {
    return false;
  }
  for (const auto &port : ports->getChildren()) {
    if (!port || port->getNodeType() != AST::Declaration) {
      continue;
    }
    auto portDecl = std::static_pointer_cast<DeclarationNode>(port);
    auto name = portDecl->getPropertyValue("name");
    if (name && name->getNodeType() == AST::String &&
        std::static_pointer_cast<ValueNode>(name)->getStringValue() ==
            propertyName) {
      return portDecl->getEntityType() == "propertyInputPort";
    }
  }
  return false;
}

// Whether resolving the constants turns this value into a literal
bool resolvesToLiteral(const ASTNode &value, const ScopeStack &scope,
                       const ASTNode &tree) {
  if (!value) {
    return false;
  }
  switch (value->getNodeType()) {
  case AST::Int:
  case AST::Real:
  case AST::String:
  case AST::Switch:
    return true;
  case AST::Entity: {
    auto decl = ASTQuery::findDeclarationForNode(value, scope, tree);
    return decl && decl->getEntityType() == "constant";
  }
  case AST::Expression: {
    auto expr = std::static_pointer_cast<ExpressionNode>(value);
    return expr->isUnary() ? resolvesToLiteral(expr->getValue(), scope, tree)
                           : resolvesToLiteral(expr->getLeft(), scope, tree) &&
                                 resolvesToLiteral(expr->getRight(), scope, tree);
  }
  default:
    return false;
  }
}

// Whether a value uses the entity with this name
bool usesName(const ASTNode &value, const std::string &name) {
  if (!value) {
    return false;
  }
  if ((value->getNodeType() == AST::Entity ||
       value->getNodeType() == AST::Array) &&
      ASTQuery::getNodeName(value) == name) {
    return true;
  }
  if (value->getNodeType() == AST::Array &&
      usesName(std::static_pointer_cast<ArrayNode>(value)->index(), name)) {
    return true;
  }
  if (value->getNodeType() == AST::Expression) {
    auto expr = std::static_pointer_cast<ExpressionNode>(value);
    return expr->isUnary() ? usesName(expr->getValue(), name)
                           : usesName(expr->getLeft(), name) ||
                                 usesName(expr->getRight(), name);
  }
  for (const auto &child : value->getChildren()) {
    if (usesName(child, name)) {
      return true;
    }
  }
  return false;
}

std::shared_ptr<ListNode> makeEmptyList(const ASTNode &location) {
  return std::make_shared<ListNode>(nullptr, location->getFilename().c_str(),
                                    location->getLine(),
                                    location->getColumn());
}

} // namespace

// `Osc() * 0.5 >> Out` becomes `Osc() >> __Value_0; __Value_0 * 0.5 >> Out`.
// Only a stream member can call a module or read a platform entity, so calls
// and reads inside an expression, a list or a property get their own stream.
void StreamExpander::hoistNestedCalls() {
  hoistInContainer(m_ctx.tree, nullptr, ScopeStack());
}

void StreamExpander::hoistInContainer(
    const ASTNode &container, const std::shared_ptr<DeclarationNode> &owner,
    const ScopeStack &scope) {
  const std::vector<ASTNode> children = container->getChildren();
  std::vector<ASTNode> newChildren;
  Hoisted hoisted;
  for (const auto &child : children) {
    if (child && child->getNodeType() == AST::Stream) {
      hoisted.streams.clear();
      auto stream = std::static_pointer_cast<StreamNode>(child);
      hoistInStream(stream, scope, hoisted);
      if (owner && owner->getEntityType() == "module") {
        nameReactionTriggers(stream, scope, hoisted);
      }
      for (const auto &hoistedStream : hoisted.streams) {
        splitArraysAndLists(std::static_pointer_cast<StreamNode>(hoistedStream),
                            scope, hoisted.declarations, newChildren);
      }
      splitArraysAndLists(stream, scope, hoisted.declarations, newChildren);
      continue;
    }
    newChildren.push_back(child);
  }
  if (newChildren.size() != children.size()) {
    container->setChildren(newChildren);
  }
  if (!hoisted.declarations.empty()) {
    auto entities = owner ? owner->getPropertyValue("entities") : nullptr;
    const ASTNode &target =
        entities && entities->getNodeType() == AST::List ? entities
                                                         : m_ctx.tree;
    for (const auto &decl : hoisted.declarations) {
      target->addChild(decl);
    }
  }

  for (const auto &child : children) {
    if (!child || (child->getNodeType() != AST::Declaration &&
                   child->getNodeType() != AST::ArrayDeclaration)) {
      continue;
    }
    auto decl = std::static_pointer_cast<DeclarationNode>(child);
    ScopeStack innerScope = scope;
    auto entities = decl->getPropertyValue("entities");
    if (entities && entities->getNodeType() == AST::List) {
      innerScope.push_back({decl, entities->getChildren()});
    }
    for (const auto &property : decl->getProperties()) {
      ASTNode value = property ? property->getValue() : nullptr;
      if (!value || property->getName() == "constraints") {
        continue;
      }
      if (value->getNodeType() == AST::Stream) {
        auto streams = makeEmptyList(value);
        streams->addChild(value);
        hoistInContainer(streams, decl, innerScope);
        if (streams->getChildren().size() > 1) {
          decl->replacePropertyValue(property->getName(), streams);
        }
      } else if (value->getNodeType() == AST::List &&
                 !value->getChildren().empty()) {
        hoistInContainer(value, decl, innerScope);
      }
    }
  }
}

void StreamExpander::hoistInStream(const std::shared_ptr<StreamNode> &stream,
                                   const ScopeStack &scope, Hoisted &hoisted) {
  ASTNode head = stream->getLeft();
  if (head && (head->getNodeType() == AST::Expression ||
               head->getNodeType() == AST::List)) {
    hoistInValue(head, scope, hoisted);
  }
  for (std::shared_ptr<StreamNode> current = stream; current;) {
    hoistInProperties(current->getLeft(), scope, hoisted);
    ASTNode right = current->getRight();
    if (right && right->getNodeType() == AST::Stream) {
      current = std::static_pointer_cast<StreamNode>(right);
    } else {
      hoistInProperties(right, scope, hoisted);
      current = nullptr;
    }
  }
}

void StreamExpander::hoistInProperties(const ASTNode &member,
                                       const ScopeStack &scope,
                                       Hoisted &hoisted) {
  if (!member) {
    return;
  }
  if (member->getNodeType() == AST::List) {
    for (const auto &element : member->getChildren()) {
      hoistInProperties(element, scope, hoisted);
    }
    return;
  }
  if (member->getNodeType() != AST::Function) {
    return;
  }
  auto func = std::static_pointer_cast<FunctionNode>(member);
  auto funcDecl = ASTQuery::findDeclarationForNode(func, scope, m_ctx.tree);
  for (const auto &property : func->getProperties()) {
    if (property && isInputProperty(funcDecl, property->getName())) {
      ASTNode value = property->getValue();
      ASTNode replacement = hoistInValue(value, scope, hoisted);
      if (replacement != value) {
        property->replaceValue(replacement);
      }
    }
  }
}

ASTNode StreamExpander::hoistInValue(const ASTNode &value,
                                     const ScopeStack &scope,
                                     Hoisted &hoisted) {
  if (!value) {
    return value;
  }
  if (value->getNodeType() == AST::Expression) {
    auto expr = std::static_pointer_cast<ExpressionNode>(value);
    if (expr->isUnary()) {
      ASTNode operand = expr->getValue();
      ASTNode replacement = hoistInValue(operand, scope, hoisted);
      if (replacement != operand) {
        expr->replaceValue(replacement);
      }
      return value;
    }
    ASTNode left = expr->getLeft();
    ASTNode newLeft = hoistInValue(left, scope, hoisted);
    if (newLeft != left) {
      expr->replaceLeft(newLeft);
    }
    ASTNode right = expr->getRight();
    ASTNode newRight = hoistInValue(right, scope, hoisted);
    if (newRight != right) {
      expr->replaceRight(newRight);
    }
    return value;
  }
  if (value->getNodeType() == AST::List) {
    std::vector<ASTNode> elements = value->getChildren();
    bool modified = false;
    for (auto &element : elements) {
      ASTNode replacement = hoistInValue(element, scope, hoisted);
      modified |= replacement != element;
      element = replacement;
    }
    if (modified) {
      value->setChildren(elements);
    }
    return value;
  }

  ASTNode source = value;
  if (value->getNodeType() == AST::Function) {
    auto funcDecl = ASTQuery::findDeclarationForNode(value, scope, m_ctx.tree);
    if (!funcDecl) {
      return value; // Reported as undeclared later
    }
    if (auto instances = expandFunctionFromProperties(
            std::static_pointer_cast<FunctionNode>(value), scope, m_ctx.tree)) {
      source = instances;
    }
  } else if (!isPlatformRead(value, scope, m_ctx.tree)) {
    return value;
  }
  int size = CodeAnalysis::getNodeNumOutputs(source, scope, m_ctx.tree);
  if (size == 0) {
    return value; // Nothing to read
  }
  hoistInProperties(source, scope, hoisted);
  if (source->getNodeType() == AST::List) {
    hoistInValue(source, scope, hoisted);
  }

  ASTNode signal = declareHoisted(value, size, scope, hoisted);
  hoisted.streams.push_back(std::make_shared<StreamNode>(
      source, signal, value->getFilename().c_str(), value->getLine(),
      value->getColumn()));
  return signal->deepCopy();
}

ASTNode StreamExpander::declareHoisted(const ASTNode &value, int size,
                                       const ScopeStack &scope,
                                       Hoisted &hoisted) {
  const std::string name = "__Value_" + std::to_string(m_hoistedCount++);
  const std::string file = value->getFilename();
  auto decl = AstNormalizer::createSignalDeclaration(name, size, scope,
                                                     m_ctx.tree);
  decl->setFilename(file);
  decl->setLine(value->getLine());
  decl->setCompilerProperty(
      "hoisted", std::make_shared<ValueNode>(true, __FILE__, __LINE__));
  hoisted.declarations.push_back(decl);
  return std::make_shared<EntityNode>(name, file.c_str(), value->getLine(),
                                      value->getColumn());
}

// A stream carries one value to one name, or to and from calls. The rest is
// split into streams that do: `AudioIn >> AudioOut` becomes
// `AudioIn[0] >> AudioOut[0]; AudioIn[1] >> AudioOut[1]`, and `X >> [A, B]`
// becomes `X >> A; X >> B`. Next to a call, a signal stands in for the platform
// array or the list. A source with fewer values repeats them: a single value
// goes to every element.
void StreamExpander::splitArraysAndLists(
    const std::shared_ptr<StreamNode> &stream, const ScopeStack &scope,
    std::vector<ASTNode> &declarations, std::vector<ASTNode> &streams) {
  const ASTNode &tree = m_ctx.tree;
  // With the declarations made by hoisting, which are not in the tree yet
  ScopeStack fullScope = scope;
  fullScope.push_back({nullptr, declarations});

  auto makeStream = [&](const ASTNode &from, const ASTNode &to) {
    return std::make_shared<StreamNode>(from, to, stream->getFilename().c_str(),
                                        stream->getLine(), stream->getColumn());
  };
  auto isList = [](const ASTNode &node) {
    return node && node->getNodeType() == AST::List;
  };

  // `X >> [A, B] >> Call()` is `X >> [A, B]; [A, B] >> Call()`
  std::shared_ptr<StreamNode> last = stream;
  while (last->getRight() && last->getRight()->getNodeType() == AST::Stream) {
    auto next = std::static_pointer_cast<StreamNode>(last->getRight());
    const ASTNode member = next->getLeft();
    if ((isList(member) || isList(last->getLeft())) &&
        !targetElements(member, fullScope, tree).empty()) {
      auto rest = makeStream(member->deepCopy(), next->getRight());
      last->setRight(member);
      splitArraysAndLists(stream, scope, declarations, streams);
      splitArraysAndLists(rest, scope, declarations, streams);
      return;
    }
    last = next;
  }

  const ASTNode source = stream->getLeft();
  const ASTNode sink = last->getRight();
  const int reads =
      platformArraySize(source, PlatformAccess::Read, scope, tree);
  const int writes = platformArraySize(sink, PlatformAccess::Write, scope, tree);
  const bool direct = last == stream;
  if (reads == 0 && writes == 0 && !isList(sink) &&
      !(direct && isList(source))) {
    streams.push_back(stream);
    return;
  }

  auto declareStandIn = [&](const ASTNode &value, int size) {
    Hoisted standIn;
    ASTNode signal = declareHoisted(value, size, scope, standIn);
    declarations.push_back(standIn.declarations.front());
    fullScope.back().second = declarations;
    return signal;
  };

  const std::vector<ASTNode> targets = targetElements(sink, fullScope, tree);
  if (direct) {
    std::vector<ASTNode> values = memberElements(source, fullScope, tree);
    if (!values.empty() && !targets.empty() &&
        targets.size() % values.size() == 0) {
      auto usesTarget = [&](const ASTNode &value) {
        return std::any_of(targets.begin(), targets.end(),
                           [&](const ASTNode &target) {
                             return usesName(value,
                                             ASTQuery::getNodeName(target));
                           });
      };
      // One stream can fill a whole array of variables with constants
      if (isList(source) && writes == 0 && !isList(sink) &&
          values.size() == targets.size() &&
          std::all_of(values.begin(), values.end(),
                      [&](const ASTNode &value) {
                        return resolvesToLiteral(value, fullScope, tree);
                      })) {
        streams.push_back(stream);
        return;
      }
      std::vector<std::pair<ASTNode, ASTNode>> connections;
      for (auto &value : values) {
        // All the values are read before any target is written, so that
        // `[A, B] >> [B, A]` swaps them, and each is computed only once
        const bool computedOften = value->getNodeType() == AST::Expression &&
                                   targets.size() > values.size();
        if (computedOften || (targets.size() > 1 && usesTarget(value))) {
          ASTNode signal = declareStandIn(value, 1);
          connections.push_back({value, signal});
          value = signal;
        }
      }
      for (size_t i = 0; i < targets.size(); ++i) {
        connections.push_back(
            {values[i % values.size()]->deepCopy(), targets[i]});
      }
      // The first one keeps the stream: a container that holds only one stream
      // is not replaced
      stream->setLeft(connections.front().first);
      stream->setRight(connections.front().second);
      streams.push_back(stream);
      for (size_t i = 1; i < connections.size(); ++i) {
        streams.push_back(
            makeStream(connections[i].first, connections[i].second));
      }
      return;
    }
  }

  if (reads > 0) {
    ASTNode signal = declareStandIn(source, reads);
    for (int i = 0; i < reads; ++i) {
      streams.push_back(makeStream(elementOf(source, i, fullScope, tree),
                                   elementOf(signal, i, fullScope, tree)));
    }
    stream->setLeft(signal);
  }
  streams.push_back(stream);
  if (targets.empty() || (writes == 0 && !isList(sink))) {
    return;
  }
  const ASTNode call = last->getLeft();
  const int values = CodeAnalysis::getNodeNumOutputs(call, fullScope, tree);
  if (values <= 0 || targets.size() % size_t(values) != 0) {
    return; // Reported as a size mismatch later
  }
  // A call can write its outputs straight to as many variables
  bool writesPlatform = false;
  for (const auto &target : targets) {
    writesPlatform |= platformAccess(target, fullScope, tree) !=
                      PlatformAccess::None;
  }
  if (!writesPlatform && call->getNodeType() == AST::Function &&
      targets.size() == size_t(values)) {
    return;
  }
  ASTNode signal = declareStandIn(sink, values);
  last->setRight(signal);
  for (size_t i = 0; i < targets.size(); ++i) {
    streams.push_back(makeStream(
        elementOf(signal, int(i % size_t(values)), fullScope, tree),
        targets[i]));
  }
}

// The reaction may run in another domain of the module than the call that
// triggers it. Each domain is a function of its own, so the trigger has to be
// a signal, which both can reach, instead of a value passed along the stream.
void StreamExpander::nameReactionTriggers(
    const std::shared_ptr<StreamNode> &stream, const ScopeStack &scope,
    Hoisted &hoisted) {
  for (std::shared_ptr<StreamNode> current = stream; current;) {
    ASTNode right = current->getRight();
    auto rest = right && right->getNodeType() == AST::Stream
                    ? std::static_pointer_cast<StreamNode>(right)
                    : nullptr;
    ASTNode call = current->getLeft();
    ASTNode next = rest ? rest->getLeft() : right;
    if (call && call->getNodeType() == AST::Function && next &&
        next->getNodeType() == AST::Function) {
      auto nextDecl = ASTQuery::findDeclarationForNode(next, scope, m_ctx.tree);
      if (nextDecl && nextDecl->getEntityType() == "reaction" &&
          CodeAnalysis::getNodeNumOutputs(call, scope, m_ctx.tree) == 1) {
        current->setRight(std::make_shared<StreamNode>(
            declareHoisted(call, 1, scope, hoisted), right,
            call->getFilename().c_str(), call->getLine(), call->getColumn()));
      }
    }
    current = rest;
  }
}

void StreamExpander::resolveStreamSymbols() {
  for (const ASTNode &node : m_ctx.tree->getChildren()) {
    if (!node) {
      continue;
    }
    if (node->getNodeType() == AST::Stream) {
      auto stream = std::static_pointer_cast<StreamNode>(node);
      auto declarations = declareUnknownStreamSymbols(stream, nullptr,
                                                      ScopeStack(), m_ctx.tree);
      for (const ASTNode &decl : declarations) {
        if (decl &&
            !ASTQuery::findDeclarationForNode(decl, ScopeStack(), m_ctx.tree)) {
          m_ctx.tree->addChild(decl);
        }
      }
    } else if (node->getNodeType() == AST::Declaration) {
      auto decl = std::static_pointer_cast<DeclarationNode>(node);
      auto streamBlocks =
          ASTQuery::getContainedStreamEntities(decl, ScopeStack(), m_ctx.tree);
      if (streamBlocks.empty()) {
        continue;
      }
      ScopeStack scopeStack;
      ASTNode entities = decl->getPropertyValue("entities");
      if (entities && entities->getNodeType() == AST::List) {
        scopeStack.push_back({node, entities->getChildren()});
      }
      for (auto blockIt = streamBlocks.rbegin(); blockIt != streamBlocks.rend();
           ++blockIt) {
        for (auto sIt = blockIt->streams.rbegin();
             sIt != blockIt->streams.rend(); ++sIt) {
          auto declarations = declareUnknownStreamSymbols(
              *sIt, nullptr, scopeStack, m_ctx.tree);
          auto entityList =
              std::static_pointer_cast<ListNode>(decl->getPropertyValue("entities"));
          if (entityList && entityList->getNodeType() == AST::List) {
            for (const ASTNode &newDecl : declarations) {
              if (newDecl && !ASTQuery::findDeclarationForNode(
                                 newDecl, scopeStack, m_ctx.tree)) {
                entityList->addChild(newDecl);
              }
            }
            scopeStack.clear();
            scopeStack.push_back({node, entityList->getChildren()});
          }
        }
      }
    }
  }
}

std::vector<ASTNode> StreamExpander::declareUnknownEntity(
    const std::shared_ptr<EntityNode> &entityNode, int size,
    const ScopeStack &localScope, const ASTNode &tree) {
  std::vector<ASTNode> declarations;
  if (!entityNode || entityNode->getName().empty()) {
    return declarations;
  }
  auto decl = ASTQuery::findDeclarationByName(
      entityNode->getName(), localScope, tree, entityNode->getNamespaceList());
  if (!decl) {
    auto newSignal = AstNormalizer::createSignalDeclaration(
        entityNode->getName(), size, localScope, m_ctx.tree);
    double rate = CodeAnalysis::getNodeRate(newSignal, ScopeStack(), tree);
    RateAndTypeResolver(m_ctx).setNodeRate(entityNode, rate, localScope, tree);
    declarations.push_back(newSignal);
  }
  return declarations;
}

std::vector<ASTNode> StreamExpander::declareUnknownExpressionSymbols(
    const std::shared_ptr<ExpressionNode> &expr, int size,
    const ScopeStack &scopeStack, const ASTNode &tree) {
  std::vector<ASTNode> newDeclarations;
  if (!expr) {
    return newDeclarations;
  }
  auto visitOperand = [&](const ASTNode &operand) {
    if (!operand) {
      return;
    }
    if (operand->getNodeType() == AST::Entity) {
      auto decls = declareUnknownEntity(
          std::static_pointer_cast<EntityNode>(operand), size, scopeStack,
          tree);
      newDeclarations.insert(newDeclarations.end(), decls.begin(), decls.end());
    } else if (operand->getNodeType() == AST::Expression) {
      auto decls = declareUnknownExpressionSymbols(
          std::static_pointer_cast<ExpressionNode>(operand), size, scopeStack,
          tree);
      newDeclarations.insert(newDeclarations.end(), decls.begin(), decls.end());
    }
  };

  if (expr->isUnary()) {
    visitOperand(expr->getValue());
  } else {
    visitOperand(expr->getLeft());
    visitOperand(expr->getRight());
  }
  return newDeclarations;
}

std::vector<ASTNode> StreamExpander::declareUnknownFunctionSymbols(
    const std::shared_ptr<FunctionNode> &func, const ScopeStack &scopeStack,
    const ASTNode &tree) {
  std::vector<ASTNode> newDeclarations;
  if (!func) {
    return newDeclarations;
  }
  for (const auto &property : func->getProperties()) {
    ASTNode value = property->getValue();
    if (value && value->getNodeType() == AST::Entity) {
      auto declarations = declareUnknownEntity(
          std::static_pointer_cast<EntityNode>(value), 1, scopeStack, tree);
      for (const ASTNode &declaration : declarations) {
        tree->addChild(declaration);
      }
    }
  }
  return newDeclarations;
}

std::vector<ASTNode> StreamExpander::declareUnknownStreamSymbols(
    const std::shared_ptr<StreamNode> &stream,
    const ASTNode &previousStreamMember, const ScopeStack &localScope,
    const ASTNode &tree) {
  std::vector<ASTNode> newDeclarations;
  if (!stream) {
    return newDeclarations;
  }

  ASTNode left = stream->getLeft();
  ASTNode right = stream->getRight();
  if (!left || !right) {
    return newDeclarations;
  }

  ASTNode nextStreamMember =
      right->getNodeType() != AST::Stream
          ? right
          : std::static_pointer_cast<StreamNode>(right)->getLeft();

  if (left->getNodeType() == AST::Entity) {
    int size = -1;
    if (previousStreamMember) {
      size = CodeAnalysis::getNodeNumOutputs(previousStreamMember, localScope,
                                             m_ctx.tree);
    }
    if (size <= 0 && previousStreamMember) {
      size = CodeAnalysis::getNodeNumInputs(nextStreamMember, localScope,
                                            m_ctx.tree);
    }
    if (size <= 0) {
      size = 1;
    }
    auto declarations = declareUnknownEntity(
        std::static_pointer_cast<EntityNode>(left), size, localScope, tree);
    newDeclarations.insert(newDeclarations.end(), declarations.begin(),
                           declarations.end());
  } else if (left->getNodeType() == AST::Expression) {
    auto declarations = declareUnknownExpressionSymbols(
        std::static_pointer_cast<ExpressionNode>(left), 1, localScope, tree);
    newDeclarations.insert(newDeclarations.end(), declarations.begin(),
                           declarations.end());
  } else if (left->getNodeType() == AST::Function) {
    auto declarations = declareUnknownFunctionSymbols(
        std::static_pointer_cast<FunctionNode>(left), localScope, tree);
    newDeclarations.insert(newDeclarations.end(), declarations.begin(),
                           declarations.end());
  }

  if (right->getNodeType() == AST::Stream) {
    auto declarations = declareUnknownStreamSymbols(
        std::static_pointer_cast<StreamNode>(right), left, localScope, tree);
    newDeclarations.insert(newDeclarations.end(), declarations.begin(),
                           declarations.end());
  } else if (right->getNodeType() == AST::Entity) {
    int size = 0;
    if (left->getNodeType() == AST::Function) {
      if (auto funcDecl =
              ASTQuery::findDeclarationForNode(left, localScope, tree)) {
        size = CodeAnalysis::getTypeNumOutputs(funcDecl, localScope, m_ctx.tree);
      }
    } else {
      size = CodeAnalysis::getNodeNumOutputs(left, localScope, m_ctx.tree);
    }
    if (size <= 0) {
      size = 1;
    }
    auto declarations = declareUnknownEntity(
        std::static_pointer_cast<EntityNode>(right), size, localScope, tree);
    newDeclarations.insert(newDeclarations.end(), declarations.begin(),
                           declarations.end());
  } else if (right->getNodeType() == AST::Function) {
    auto declarations = declareUnknownFunctionSymbols(
        std::static_pointer_cast<FunctionNode>(right), localScope, tree);
    newDeclarations.insert(newDeclarations.end(), declarations.begin(),
                           declarations.end());
  }

  return newDeclarations;
}

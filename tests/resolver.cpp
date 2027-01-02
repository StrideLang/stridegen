/*
    Stride is licensed under the terms of the GNU Affero General Public License version 3.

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

#include "gtest/gtest.h"

#include <algorithm>

#include "stride/stridegen/codeanalysis.hpp"
#include "stride/stridegen/coderesolver.hpp"
#include "stride/stridegen/codevalidator.hpp"
#include "stride/stridegen/streamorder.hpp"
#include "stride/parser/functionnode.h"
#include "stride/parser/generatorrangenode.h"
#include "stride/parser/listnode.h"
#include "stride/parser/platformnode.h"
#include "stride/parser/streamnode.h"
#include "stride/parser/valuenode.h"
#include "stride/utils/astfunctions.h"
#include "stride/utils/astquery.h"
#include "stride/utils/astvalidation.h"
#include "stride/utils/featureresolver.h"
// #include "stride/stridegen/stridelibrary.hpp"

#include <filesystem>
#include <fstream>
#include <functional>

using namespace strd;

std::string writeCodeToFile(std::string code) {
  std::string fileName = (std::filesystem::temp_directory_path() / "stridegen_test_temp.stride").string();
  std::ofstream output_file(fileName);

  EXPECT_TRUE(output_file.is_open());

  output_file << code;
  output_file.close();
  return fileName;
}

TEST(Resolver, ResolveBlockPersistence) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree =
      AST::parseFile(TESTS_SOURCE_DIR "resolver/block_persistence.stride");
  ASSERT_TRUE(tree != nullptr);
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();
  {
    auto modDecl = ASTQuery::findDeclarationByName("Test", ScopeStack(), tree);
    EXPECT_TRUE(modDecl);
    auto blocks = modDecl->getPropertyValue("entities");

    auto decl =
        ASTQuery::findDeclarationByName("WrittenFirst", ScopeStack(), blocks);
    ASSERT_TRUE(decl);
    auto persistentProp = decl->getCompilerProperty("persistent");
    EXPECT_FALSE(persistentProp);
    decl = ASTQuery::findDeclarationByName("ReadFirst", ScopeStack(), blocks);
    ASSERT_TRUE(decl);
    persistentProp = decl->getCompilerProperty("persistent");
    ASSERT_TRUE(persistentProp);
    EXPECT_EQ(persistentProp->getNodeType(), AST::Switch);
    EXPECT_TRUE(
        std::static_pointer_cast<ValueNode>(persistentProp)->getSwitchValue());
  }
  // TODO resolve persistence recursively in function instances
  // https://github.com/StrideLang/stridegen/issues/4
}

TEST(Resolver, ResolveArrayAndReactionPersistence) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  std::string code = R"(
module RingDelay {
    ports: [
        mainInputPort InputPort { entity: Input },
        mainOutputPort OutputPort { entity: Output }
    ]
    entities: [
        signal Input { type: Real }
        signal Output { type: Real }
        signal Ring[4] { type: Real }
        signal WriteIdx { default: 0 }
        signal ReadIdx { default: 1 }
    ]
    streams: [
        Input >> Ring[WriteIdx];
        Ring[ReadIdx] >> Output;
        WriteIdx + 1 >> WriteIdx;
    ]
}

module LazyTable {
    ports: [
        mainOutputPort OutputPort { entity: Output }
    ]
    entities: [
        signal Output { type: Real }
        signal Table[4] { type: Real }
        switch NeedsInit { default: on }
        reaction Init {
            streams: [
                [ 1.0, 2.0, 3.0, 4.0 ] >> Table;
                off >> NeedsInit;
            ]
        }
    ]
    streams: [
        NeedsInit >> Init();
        Table[0] >> Output;
    ]
}

signal In { type: Real }
signal OutA { type: Real }
signal OutB { type: Real }
In >> RingDelay() >> OutA;
LazyTable() >> OutB;
)";
  std::string fname = writeCodeToFile(code);
  ASTNode tree = AST::parseFile(fname.c_str());
  ASSERT_NE(tree, nullptr);
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();

  auto checkPersistent = [&](const std::string &modName,
                             const std::string &entityName, bool expected) {
    auto modDecl = ASTQuery::findDeclarationByName(modName, ScopeStack(), tree);
    ASSERT_NE(modDecl, nullptr);
    auto entities = modDecl->getPropertyValue("entities");
    auto decl =
        ASTQuery::findDeclarationByName(entityName, ScopeStack(), entities);
    ASSERT_NE(decl, nullptr) << modName << "::" << entityName;
    auto p = decl->getCompilerProperty("persistent");
    EXPECT_EQ(p != nullptr, expected) << modName << "::" << entityName;
  };

  checkPersistent("RingDelay", "Ring", true);
  checkPersistent("RingDelay", "WriteIdx", true);
  checkPersistent("RingDelay", "ReadIdx", false);
  checkPersistent("LazyTable", "Table", true);
  checkPersistent("LazyTable", "NeedsInit", true);
}

TEST(Resolver, ResolveTypes) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree;
  tree = AST::parseFile(TESTS_SOURCE_DIR "resolver/resolve_types.stride");
  EXPECT_TRUE(tree != nullptr);
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();

  // ForwardModuleIn >> PassThroughForward() >> ForwardModuleOut; # nothing
  // should be resolved here
  //     ForwardModuleInInt >> PassTPassThroughForwardhrough() >>
  //     ForwardModuleOutResolved; # forward resolve
  // ForwardModuleInNotResolved >>
  //     PassThroughForward() >> ForwardModuleOutInt; # reverse resolve, not
  //     resolved
  {
    auto decl =
        ASTQuery::findDeclarationByName("ForwardModuleOut", ScopeStack(), tree);
    EXPECT_TRUE(decl);
    auto dataType = decl->getPropertyValue("type");
    EXPECT_TRUE(dataType);
    // Not resolved from connections: default from the type class
    ASSERT_EQ(dataType->getNodeType(), AST::Entity);
    EXPECT_EQ(std::static_pointer_cast<EntityNode>(dataType)->getName(),
              "Real");
  }
  {
    auto decl = ASTQuery::findDeclarationByName("ForwardModuleOutResolved",
                                                ScopeStack(), tree);
    EXPECT_TRUE(decl);
    auto dataType = decl->getPropertyValue("type");
    EXPECT_TRUE(dataType);
    EXPECT_EQ(dataType->getNodeType(), AST::Entity);
    // FIXME
    // EXPECT_EQ(std::static_pointer_cast<EntityNode>(dataType)->getName(),
    //           "Int");
  }
  {
    auto decl = ASTQuery::findDeclarationByName("ForwardModuleInNotResolved",
                                                ScopeStack(), tree);
    EXPECT_TRUE(decl);
    auto dataType = decl->getPropertyValue("type");
    EXPECT_TRUE(dataType);
    // Not resolved from connections: default from the type class
    ASSERT_EQ(dataType->getNodeType(), AST::Entity);
    EXPECT_EQ(std::static_pointer_cast<EntityNode>(dataType)->getName(),
              "Real");
  }
  // ModuleIn >> PassThrough() >> ModuleOut; # nothing should be resolved here
  // ModuleInInt >> PassThrough() >> ModuleOutNotResolved; # forward resolve,
  // not resolved ModuleInResolved >> PassThrough() >> ModuleOutInt; # reverse
  // resolve
  {
    auto decl =
        ASTQuery::findDeclarationByName("ModuleOut", ScopeStack(), tree);
    EXPECT_TRUE(decl);
    auto dataType = decl->getPropertyValue("type");
    EXPECT_TRUE(dataType);
    // Not resolved from connections: default from the type class
    ASSERT_EQ(dataType->getNodeType(), AST::Entity);
    EXPECT_EQ(std::static_pointer_cast<EntityNode>(dataType)->getName(),
              "Real");
  }
  {
    auto decl = ASTQuery::findDeclarationByName("ModuleOutNotResolved",
                                                ScopeStack(), tree);
    EXPECT_TRUE(decl);
    auto dataType = decl->getPropertyValue("type");
    EXPECT_TRUE(dataType);
    // Not resolved from connections: default from the type class
    ASSERT_EQ(dataType->getNodeType(), AST::Entity);
    EXPECT_EQ(std::static_pointer_cast<EntityNode>(dataType)->getName(),
              "Real");
  }
  {
    auto decl =
        ASTQuery::findDeclarationByName("ModuleInResolved", ScopeStack(), tree);
    EXPECT_TRUE(decl);
    auto dataType = decl->getPropertyValue("type");
    EXPECT_TRUE(dataType);
    EXPECT_EQ(dataType->getNodeType(), AST::Entity);
    EXPECT_EQ(std::static_pointer_cast<EntityNode>(dataType)->getName(),
              "Int");
  }
  // ModuleInInt >> PassThroughWithType() >> ModuleWithTypeOutResolved;
  // ModuleWithTypeInResolved >> PassThroughWithType() >> ModuleOutInt;
  {
    auto decl = ASTQuery::findDeclarationByName("ModuleWithTypeOutResolved",
                                                ScopeStack(), tree);
    EXPECT_TRUE(decl);
    auto dataType = decl->getPropertyValue("type");
    EXPECT_TRUE(dataType);
    EXPECT_EQ(dataType->getNodeType(), AST::Entity);
    EXPECT_EQ(std::static_pointer_cast<EntityNode>(dataType)->getName(),
              "Real");
  }
  {
    auto decl = ASTQuery::findDeclarationByName("ModuleWithTypeInResolved",
                                                ScopeStack(), tree);
    EXPECT_TRUE(decl);
    auto dataType = decl->getPropertyValue("type");
    EXPECT_TRUE(dataType);
    EXPECT_EQ(dataType->getNodeType(), AST::Entity);
    EXPECT_EQ(std::static_pointer_cast<EntityNode>(dataType)->getName(),
              "Real");
  }
  // Forward resolution
  {
    auto decl = ASTQuery::findDeclarationByName("Output", ScopeStack(), tree);
    EXPECT_TRUE(decl);
    auto dataType = decl->getPropertyValue("type");
    EXPECT_TRUE(dataType);
    EXPECT_EQ(dataType->getNodeType(), AST::Entity);
    EXPECT_EQ(std::static_pointer_cast<EntityNode>(dataType)->getName(),
              "Int");
  }
  {
    auto decl = ASTQuery::findDeclarationByName("Input", ScopeStack(), tree);
    EXPECT_TRUE(decl);
    auto dataType = decl->getPropertyValue("type");
    EXPECT_TRUE(dataType);
    EXPECT_EQ(dataType->getNodeType(), AST::Entity);
    EXPECT_EQ(std::static_pointer_cast<EntityNode>(dataType)->getName(),
              "Int");
  }
  {
    auto decl = ASTQuery::findDeclarationByName("OutputB2", ScopeStack(), tree);
    EXPECT_TRUE(decl);
    auto dataType = decl->getPropertyValue("type");
    EXPECT_TRUE(dataType);
    EXPECT_EQ(dataType->getNodeType(), AST::Entity);
    EXPECT_EQ(std::static_pointer_cast<EntityNode>(dataType)->getName(),
              "Int");
  }
  {
    auto decl = ASTQuery::findDeclarationByName("InputA2", ScopeStack(), tree);
    EXPECT_TRUE(decl);
    auto dataType = decl->getPropertyValue("type");
    EXPECT_TRUE(dataType);
    EXPECT_EQ(dataType->getNodeType(), AST::Entity);
    EXPECT_EQ(std::static_pointer_cast<EntityNode>(dataType)->getName(),
              "Int");
  }
  // Bundles
  {
    auto decl =
        ASTQuery::findDeclarationByName("OutputBundle", ScopeStack(), tree);
    EXPECT_TRUE(decl);
    auto dataType = decl->getPropertyValue("type");
    EXPECT_TRUE(dataType);
    EXPECT_EQ(dataType->getNodeType(), AST::Entity);
    EXPECT_EQ(std::static_pointer_cast<EntityNode>(dataType)->getName(),
              "Int");
  }
  {
    auto decl =
        ASTQuery::findDeclarationByName("InputBundle", ScopeStack(), tree);
    EXPECT_TRUE(decl);
    auto dataType = decl->getPropertyValue("type");
    EXPECT_TRUE(dataType);
    EXPECT_EQ(dataType->getNodeType(), AST::Entity);
    EXPECT_EQ(std::static_pointer_cast<EntityNode>(dataType)->getName(),
              "Int");
  }
  {
    auto decl = ASTQuery::findDeclarationByName("OutputBundleMember",
                                                ScopeStack(), tree);
    EXPECT_TRUE(decl);
    auto dataType = decl->getPropertyValue("type");
    EXPECT_TRUE(dataType);
    ASSERT_EQ(dataType->getNodeType(), AST::Entity);
    EXPECT_EQ(std::static_pointer_cast<EntityNode>(dataType)->getName(),
              "Int");
  }
  {
    auto decl = ASTQuery::findDeclarationByName("InputBundleMember",
                                                ScopeStack(), tree);
    EXPECT_TRUE(decl);
    auto dataType = decl->getPropertyValue("type");
    EXPECT_TRUE(dataType);
    EXPECT_EQ(dataType->getNodeType(), AST::Entity);
    EXPECT_EQ(std::static_pointer_cast<EntityNode>(dataType)->getName(),
              "Int");
  }

  // ModuleIn >> PassThrough() >> ModuleOut; # nothing should be resolved here
  // ModuleInInt >> PassThrough() >> ModuleOutResolved; # forward resolve
  // ModuleInResolved >> PassThrough() >> ModuleOutInt; # reverse resolve
  {
    auto decl =
        ASTQuery::findDeclarationByName("ModuleOut", ScopeStack(), tree);
    EXPECT_TRUE(decl);
    auto dataType = decl->getPropertyValue("type");
    EXPECT_TRUE(dataType);
    // Not resolved from connections: default from the type class
    ASSERT_EQ(dataType->getNodeType(), AST::Entity);
    EXPECT_EQ(std::static_pointer_cast<EntityNode>(dataType)->getName(),
              "Real");
  }
  {
    auto decl = ASTQuery::findDeclarationByName("ModuleIn", ScopeStack(), tree);
    EXPECT_TRUE(decl);
    auto dataType = decl->getPropertyValue("type");
    EXPECT_TRUE(dataType);
    // Not resolved from connections: default from the type class
    ASSERT_EQ(dataType->getNodeType(), AST::Entity);
    EXPECT_EQ(std::static_pointer_cast<EntityNode>(dataType)->getName(),
              "Real");
  }
}

TEST(Resolver, TypeClassDefaults) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree = AST::parseFile(TESTS_SOURCE_DIR "resolver/type_class.stride");
  ASSERT_TRUE(tree != nullptr);
  tree->addChild(
      std::make_shared<SystemNode>("Desktop", 1, 0, __FILE__, __LINE__));
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();

  // _Typed lists _NumericTypes in allowedTypes for its type property
  EXPECT_TRUE(ASTQuery::findTypeClass("_NumericTypes", tree));
  {
    // Default comes from the first member of the typeClass
    auto decl = ASTQuery::findDeclarationByName("Untyped", ScopeStack(), tree);
    ASSERT_TRUE(decl);
    auto dataType = decl->getPropertyValue("type");
    ASSERT_TRUE(dataType);
    ASSERT_EQ(dataType->getNodeType(), AST::Entity);
    EXPECT_EQ(ASTQuery::getNodeName(dataType), "Real");
  }
  {
    auto decl =
        ASTQuery::findDeclarationByName("IntSignal", ScopeStack(), tree);
    ASSERT_TRUE(decl);
    auto dataType = decl->getPropertyValue("type");
    ASSERT_TRUE(dataType);
    EXPECT_EQ(ASTQuery::getNodeName(dataType), "Int");
  }
  {
    // switch has a builtin data type and no type property
    auto decl = ASTQuery::findDeclarationByName("Flag", ScopeStack(), tree);
    ASSERT_TRUE(decl);
    EXPECT_FALSE(decl->getPropertyValue("type"));
  }
  // Undeclared blocks receiving Switch are declared as switches
  for (const auto &name :
       {"AutoSwitch", "AutoSwitchFromFlag", "AutoSwitchFromPlatform"}) {
    auto decl = ASTQuery::findDeclarationByName(name, ScopeStack(), tree);
    ASSERT_TRUE(decl) << name;
    EXPECT_EQ(decl->getEntityType(), "switch") << name;
    EXPECT_FALSE(decl->getPropertyValue("type")) << name;
    auto defaultNode = decl->getPropertyValue("default");
    ASSERT_TRUE(defaultNode) << name;
    EXPECT_EQ(defaultNode->getNodeType(), AST::Switch) << name;
  }
}

TEST(Resolver, TypeClassRejectsNonMember) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree = AST::parseFile(TESTS_SOURCE_DIR "resolver/type_class.stride");
  ASSERT_TRUE(tree != nullptr);
  tree->addChild(
      std::make_shared<SystemNode>("Desktop", 1, 0, __FILE__, __LINE__));
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();

  // Only "signal SwitchSignal { type: Switch }" is invalid, as
  // Switch is not a member of _NumericTypes
  auto errors = ASTValidation::validate(tree);
  int typeErrors = 0;
  int unresolvedErrors = 0;
  for (const auto &error : errors) {
    if (error.type == LangError::InvalidPortType &&
        error.errorTokens.size() == 4 && error.errorTokens[1] == "type") {
      EXPECT_EQ(error.errorTokens[0], "signal");
      EXPECT_NE(error.errorTokens[3].find("Real"), std::string::npos);
      typeErrors++;
    } else if (error.type == LangError::UnresolvedType) {
      // FromOutput takes its output type from its output port
      ASSERT_EQ(error.errorTokens.size(), 2);
      EXPECT_EQ(error.errorTokens[0], "Unresolvable");
      EXPECT_EQ(error.errorTokens[1], "FromOutput");
      unresolvedErrors++;
    }
  }
  EXPECT_EQ(typeErrors, 1);
  EXPECT_EQ(unresolvedErrors, 1);
}

TEST(Resolver, ReadOnlyPortAttributes) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree =
      AST::parseFile(TESTS_SOURCE_DIR "resolver/read_only_port.stride");
  ASSERT_TRUE(tree != nullptr);
  tree->addChild(
      std::make_shared<SystemNode>("Desktop", 1, 0, __FILE__, __LINE__));
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();

  // Only the type written on InputPort is an error. The port attributes
  // filled in by the compiler on both ports are not.
  auto errors = ASTValidation::validate(tree);
  int readOnlyErrors = 0;
  for (const auto &error : errors) {
    if (error.type == LangError::ReadOnlyPort) {
      ASSERT_EQ(error.errorTokens.size(), 2);
      EXPECT_EQ(error.errorTokens[0], "mainInputPort");
      EXPECT_EQ(error.errorTokens[1], "type");
      readOnlyErrors++;
    }
  }
  EXPECT_EQ(readOnlyErrors, 1);
}

TEST(Resolver, MultiInstanceStreamContinues) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree =
      AST::parseFile(TESTS_SOURCE_DIR "resolver/broadcast_tail.stride");
  ASSERT_TRUE(tree != nullptr);
  tree->addChild(
      std::make_shared<SystemNode>("Desktop", 1, 0, __FILE__, __LINE__));
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();

  std::function<bool(ASTNode, const std::string &)> containsName =
      [&](ASTNode node, const std::string &name) {
        if (!node) {
          return false;
        }
        if ((node->getNodeType() == AST::Function ||
             node->getNodeType() == AST::Entity ||
             node->getNodeType() == AST::Array) &&
            ASTQuery::getNodeName(node) == name) {
          return true;
        }
        if (node->getNodeType() == AST::Stream) {
          auto stream = std::static_pointer_cast<StreamNode>(node);
          return containsName(stream->getLeft(), name) ||
                 containsName(stream->getRight(), name);
        }
        for (const auto &child : node->getChildren()) {
          if (containsName(child, name)) {
            return true;
          }
        }
        return false;
      };

  int isZeroStreams = 0;
  int allZeroStreams = 0;
  int allZeroDirectStreams = 0;
  for (const auto &node : tree->getChildren()) {
    if (node->getNodeType() != AST::Stream) {
      continue;
    }
    if (containsName(node, "IsZero")) {
      isZeroStreams++;
      // Each instance only writes its output, the rest of the stream is
      // a separate stream
      EXPECT_FALSE(containsName(node, "AllOn"));
    }
    if (containsName(node, "AllZero")) {
      allZeroStreams++;
      EXPECT_TRUE(containsName(node, "Zero"));
    }
    if (containsName(node, "AllZeroDirect")) {
      allZeroDirectStreams++;
    }
  }
  EXPECT_EQ(isZeroStreams, 6); // 3 instances in each stream
  EXPECT_EQ(allZeroStreams, 1);
  EXPECT_EQ(allZeroDirectStreams, 1);

  // The instance outputs of the second stream go to a declared bundle, a
  // switch as IsZero outputs Switch
  std::shared_ptr<DeclarationNode> bundle;
  for (const auto &node : tree->getChildren()) {
    if (node->getNodeType() == AST::ArrayDeclaration &&
        std::static_pointer_cast<DeclarationNode>(node)->getName().rfind(
            "__IsZero_Out", 0) == 0) {
      bundle = std::static_pointer_cast<DeclarationNode>(node);
    }
  }
  ASSERT_TRUE(bundle);
  EXPECT_EQ(bundle->getEntityType(), "switch");
}

TEST(Resolver, SelfPort) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree;
  tree = AST::parseFile(TESTS_SOURCE_DIR "resolver/01_self_port.stride");
  EXPECT_TRUE(tree != nullptr);
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();

  auto decl = ASTQuery::findDeclarationByName("TypeTest", ScopeStack(), tree);
  EXPECT_TRUE(decl);
  auto filledValue = decl->getPropertyValue("values");
  EXPECT_TRUE(filledValue);
  EXPECT_EQ(filledValue->getNodeType(), AST::List);
  EXPECT_EQ(filledValue->getChildren().size(), 9);
}

TEST(Resolver, SynthesizeBundleDeclarationMember) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree;
  tree = AST::parseFile(TESTS_SOURCE_DIR "resolver/01_self_port.stride");
  EXPECT_TRUE(tree != nullptr);
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();

  auto decl = ASTQuery::findDeclarationByName("TypeTest", ScopeStack(), tree);
  EXPECT_TRUE(decl);
  auto elementDecl =
      ASTQuery::synthesizeArrayDeclarationElement(decl, 3, ScopeStack(), tree);
  EXPECT_TRUE(elementDecl);
  EXPECT_EQ(elementDecl->getNodeType(), AST::Declaration);
  auto elementValue = elementDecl->getPropertyValue("values");
  EXPECT_TRUE(elementValue);
  EXPECT_EQ(elementValue->getNodeType(), AST::Int);
  EXPECT_EQ(std::static_pointer_cast<ValueNode>(elementValue)->getIntValue(),
            3);
}

TEST(Resolver, SynthesizeBundleDeclarationMemberNested) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree;
  tree = AST::parseFile(TESTS_SOURCE_DIR "resolver/01_self_port.stride");
  EXPECT_TRUE(tree != nullptr);
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();

  auto decl =
      ASTQuery::findDeclarationByName("NestedTypeTest", ScopeStack(), tree);
  EXPECT_TRUE(decl);
  auto elementDecl =
      ASTQuery::synthesizeArrayDeclarationElement(decl, 3, ScopeStack(), tree);
  ASSERT_TRUE(elementDecl);
  EXPECT_EQ(elementDecl->getNodeType(), AST::Declaration);
  auto elementValue = elementDecl->getPropertyValue("values");
  // EXPECT_TRUE(elementValue);
  // EXPECT_EQ(elementValue->getNodeType(), AST::Int);
  // EXPECT_EQ(std::static_pointer_cast<ValueNode>(elementValue)->getIntValue(),
  //           3);
}

TEST(Resolver, GeneratorRangeExpansionInStreams) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();

  // Bare generator 0..8 >> Target should not be allowed
  {
    std::string invalidCode = "signal Target[9] {}\n0..8 >> Target;\n";
    std::string invalidFile = writeCodeToFile(invalidCode);
    ASTNode invalidTree = AST::parseFile(invalidFile.c_str());
    EXPECT_EQ(invalidTree, nullptr);
  }

  std::string code = R"(
signal Target1[9] {}
[0..8] >> Target1;

signal Target2[5] {}
[0..4] >> Target2;

signal Target3[4] {}
[1, 2..3, 10] >> Target3;
)";
  std::string file = writeCodeToFile(code);
  ASTNode tree = AST::parseFile(file.c_str());
  ASSERT_NE(tree, nullptr);
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();

  std::vector<std::shared_ptr<StreamNode>> streams;
  for (const auto &child : tree->getChildren()) {
    if (child->getNodeType() == AST::Stream) {
      streams.push_back(std::static_pointer_cast<StreamNode>(child));
    }
  }
  ASSERT_GE(streams.size(), 3);

  // Stream 0: [0..8] >> Target1;
  // CodeResolver expands [0..8] into a ListNode of 9 ValueNodes [0..8]
  auto left0 = streams[0]->getLeft();
  ASSERT_NE(left0, nullptr);
  ASSERT_EQ(left0->getNodeType(), AST::List);
  auto list0 = std::static_pointer_cast<ListNode>(left0);
  ASSERT_EQ(list0->getChildren().size(), 9);
  for (int64_t i = 0; i <= 8; ++i) {
    ASSERT_EQ(list0->getChildren().at(i)->getNodeType(), AST::Int);
    EXPECT_EQ(std::static_pointer_cast<ValueNode>(list0->getChildren().at(i))->getIntValue(), i);
  }

  // Stream 1: [0..4] >> Target2;
  auto left1 = streams[1]->getLeft();
  ASSERT_NE(left1, nullptr);
  ASSERT_EQ(left1->getNodeType(), AST::List);
  auto list1 = std::static_pointer_cast<ListNode>(left1);
  ASSERT_EQ(list1->getChildren().size(), 5);
  for (int64_t i = 0; i <= 4; ++i) {
    ASSERT_EQ(list1->getChildren().at(i)->getNodeType(), AST::Int);
    EXPECT_EQ(std::static_pointer_cast<ValueNode>(list1->getChildren().at(i))->getIntValue(), i);
  }

  // Stream 2: [1, 2..3, 10] >> Target3;
  // Flattens into [1, 2, 3, 10]
  auto left2 = streams[2]->getLeft();
  ASSERT_NE(left2, nullptr);
  ASSERT_EQ(left2->getNodeType(), AST::List);
  auto list2 = std::static_pointer_cast<ListNode>(left2);
  ASSERT_EQ(list2->getChildren().size(), 4);
  EXPECT_EQ(std::static_pointer_cast<ValueNode>(list2->getChildren().at(0))->getIntValue(), 1);
  EXPECT_EQ(std::static_pointer_cast<ValueNode>(list2->getChildren().at(1))->getIntValue(), 2);
  EXPECT_EQ(std::static_pointer_cast<ValueNode>(list2->getChildren().at(2))->getIntValue(), 3);
  EXPECT_EQ(std::static_pointer_cast<ValueNode>(list2->getChildren().at(3))->getIntValue(), 10);
}

TEST(Resolver, GeneratorRangeInProperties) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree =
      AST::parseFile(TESTS_SOURCE_DIR "resolver/generator_in_properties.stride");
  ASSERT_NE(tree, nullptr);
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();

  auto modDecl = ASTQuery::findDeclarationByName("ModRange", ScopeStack(), tree);
  ASSERT_NE(modDecl, nullptr);
  auto modRange = modDecl->getPropertyValue("range");
  ASSERT_NE(modRange, nullptr);
  ASSERT_EQ(modRange->getNodeType(), AST::List);
  auto modList = std::static_pointer_cast<ListNode>(modRange);
  ASSERT_EQ(modList->getChildren().size(), 1);
  ASSERT_EQ(modList->getChildren().at(0)->getNodeType(), AST::GeneratorRange);
  auto modGen = std::static_pointer_cast<GeneratorRangeNode>(modList->getChildren().at(0));
  EXPECT_EQ(std::static_pointer_cast<ValueNode>(modGen->startIndex())->getIntValue(), 0);
  EXPECT_EQ(std::static_pointer_cast<ValueNode>(modGen->endIndex())->getIntValue(), 8);

  auto modRangeList = modDecl->getPropertyValue("listRange");
  ASSERT_NE(modRangeList, nullptr);
  ASSERT_EQ(modRangeList->getNodeType(), AST::List);
  auto modListRange = std::static_pointer_cast<ListNode>(modRangeList);
  ASSERT_EQ(modListRange->getChildren().size(), 1);
  ASSERT_EQ(modListRange->getChildren().at(0)->getNodeType(), AST::GeneratorRange);

  // Ranges in a signal's default and a constant's value are expanded so there
  // is one value per element.
  auto expectValues = [](std::shared_ptr<DeclarationNode> decl,
                         const std::string &propertyName,
                         const std::vector<int64_t> &expected) {
    ASSERT_NE(decl, nullptr);
    auto values = decl->getPropertyValue(propertyName);
    ASSERT_NE(values, nullptr);
    ASSERT_EQ(values->getNodeType(), AST::List);
    auto children = values->getChildren();
    ASSERT_EQ(children.size(), expected.size());
    for (size_t i = 0; i < expected.size(); ++i) {
      ASSERT_EQ(children.at(i)->getNodeType(), AST::Int);
      EXPECT_EQ(std::static_pointer_cast<ValueNode>(children.at(i))->getIntValue(),
                expected[i]);
    }
  };
  auto expectDefault = [&](std::shared_ptr<DeclarationNode> decl,
                           const std::vector<int64_t> &expected) {
    expectValues(decl, "default", expected);
  };
  expectValues(ASTQuery::findDeclarationByName("RangeConst", ScopeStack(), tree),
               "value", {0, 1, 2, 3, 4, 5, 6, 7, 8});
  expectValues(ASTQuery::findDeclarationByName("ConstTable", ScopeStack(), tree),
               "value", {0, 1, 2, 7, 9});

  // An element of a constant array with a constant index is folded.
  bool foundConstElement = false;
  for (const auto &child : tree->getChildren()) {
    if (child->getNodeType() != AST::Stream) {
      continue;
    }
    auto stream = std::static_pointer_cast<StreamNode>(child);
    auto right = stream->getRight();
    if (right && right->getNodeType() == AST::Entity &&
        std::static_pointer_cast<EntityNode>(right)->getName() == "ConstOut") {
      foundConstElement = true;
      ASSERT_EQ(stream->getLeft()->getNodeType(), AST::Int);
      EXPECT_EQ(std::static_pointer_cast<ValueNode>(stream->getLeft())
                    ->getIntValue(),
                7);
    }
  }
  EXPECT_TRUE(foundConstElement);
  expectDefault(ASTQuery::findDeclarationByName("TestSig", ScopeStack(), tree),
                {0, 1, 2, 3, 4, 5, 6, 7, 8});
  expectDefault(ASTQuery::findDeclarationByName("MixedSig", ScopeStack(), tree),
                {0, 1, 2, 7, 10, 12, 14, 0, 1});
  expectDefault(
      ASTQuery::findDeclarationByName("DescendingSig", ScopeStack(), tree),
      {3, 2, 1, 9});
  auto blockMod = ASTQuery::findDeclarationByName("BlockRange", ScopeStack(), tree);
  ASSERT_NE(blockMod, nullptr);
  expectDefault(ASTQuery::findDeclarationByName(
                    "LocalSig", ScopeStack(), blockMod->getPropertyValue("entities")),
                {5, 6, 7, 8});

  bool foundFunc = false;
  for (const auto &child : tree->getChildren()) {
    if (child->getNodeType() == AST::Stream) {
      auto stream = std::static_pointer_cast<StreamNode>(child);
      auto checkFunc = [&](ASTNode node) {
        if (node && node->getNodeType() == AST::Function) {
          auto func = std::static_pointer_cast<FunctionNode>(node);
          if (func->getName() == "Func") {
            foundFunc = true;
            auto rangeProp = func->getPropertyValue("range");
            ASSERT_NE(rangeProp, nullptr);
            ASSERT_EQ(rangeProp->getNodeType(), AST::List);
            auto funcList = std::static_pointer_cast<ListNode>(rangeProp);
            ASSERT_EQ(funcList->getChildren().size(), 1);
            ASSERT_EQ(funcList->getChildren().at(0)->getNodeType(), AST::GeneratorRange);
            auto gen = std::static_pointer_cast<GeneratorRangeNode>(funcList->getChildren().at(0));
            EXPECT_EQ(std::static_pointer_cast<ValueNode>(gen->startIndex())->getIntValue(), 0);
            EXPECT_EQ(std::static_pointer_cast<ValueNode>(gen->endIndex())->getIntValue(), 8);
          }
        }
      };
      checkFunc(stream->getLeft());
      checkFunc(stream->getRight());
    }
  }
  EXPECT_TRUE(foundFunc);
}

TEST(Resolver, ResolveMultiRateStreams) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  std::string code = R"(
_domainDefinition RateDom {
    rate: 100
}
signal FastIn { type: Int default: 0 rate: 400 domain: RateDom }
signal FastMid { type: Int default: 0 domain: RateDom }
signal SlowOut { type: Int default: 0 rate: 25 domain: RateDom }
signal UnratedA { type: Int default: 0 domain: RateDom }
signal UnratedB { type: Int default: 0 domain: RateDom }
signal ReverseRatedOut { type: Int default: 0 rate: 50 domain: RateDom }
signal DefaultDomA { type: Int default: 0 domain: RateDom }
signal DefaultDomB { type: Int default: 0 domain: RateDom }

FastIn >> FastMid >> SlowOut;
UnratedA >> UnratedB >> ReverseRatedOut;
DefaultDomA >> DefaultDomB;
)";
  std::string fileName = "temp_multirate_streams.stride";
  {
    std::ofstream out(fileName);
    out << code;
  }
  ASTNode tree = AST::parseFile(fileName.c_str());
  ASSERT_NE(tree, nullptr);
  tree->addChild(
      std::make_shared<SystemNode>("Desktop", 1, 0, __FILE__, __LINE__));
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();

  ScopeStack scope;
  auto fastIn = ASTQuery::findDeclarationByName("FastIn", scope, tree);
  ASSERT_NE(fastIn, nullptr);
  EXPECT_DOUBLE_EQ(CodeAnalysis::getNodeRate(fastIn, scope, tree), 400.0);

  auto fastMid = ASTQuery::findDeclarationByName("FastMid", scope, tree);
  ASSERT_NE(fastMid, nullptr);
  EXPECT_DOUBLE_EQ(CodeAnalysis::getNodeRate(fastMid, scope, tree), 400.0);

  auto slowOut = ASTQuery::findDeclarationByName("SlowOut", scope, tree);
  ASSERT_NE(slowOut, nullptr);
  EXPECT_DOUBLE_EQ(CodeAnalysis::getNodeRate(slowOut, scope, tree), 25.0);

  auto unratedA = ASTQuery::findDeclarationByName("UnratedA", scope, tree);
  ASSERT_NE(unratedA, nullptr);
  EXPECT_DOUBLE_EQ(CodeAnalysis::getNodeRate(unratedA, scope, tree), 50.0);

  auto unratedB = ASTQuery::findDeclarationByName("UnratedB", scope, tree);
  ASSERT_NE(unratedB, nullptr);
  EXPECT_DOUBLE_EQ(CodeAnalysis::getNodeRate(unratedB, scope, tree), 50.0);

  auto defaultDomA = ASTQuery::findDeclarationByName("DefaultDomA", scope, tree);
  ASSERT_NE(defaultDomA, nullptr);
  EXPECT_DOUBLE_EQ(CodeAnalysis::getNodeRate(defaultDomA, scope, tree), 100.0);

  auto defaultDomB = ASTQuery::findDeclarationByName("DefaultDomB", scope, tree);
  ASSERT_NE(defaultDomB, nullptr);
  EXPECT_DOUBLE_EQ(CodeAnalysis::getNodeRate(defaultDomB, scope, tree), 100.0);
}

TEST(Resolver, StreamDependencyDAG) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  std::string code = R"(
_domainDefinition RateDom {
    rate: 100
}
signal In1 { type: Int default: 0 rate: 400 domain: RateDom }
signal Mid1 { type: Int default: 0 domain: RateDom }
signal In2 { type: Int default: 0 rate: 400 domain: RateDom }
signal Mid2 { type: Int default: 0 domain: RateDom }
signal Out1 { type: Int default: 0 rate: 25 domain: RateDom }
signal Out2 { type: Int default: 0 rate: 25 domain: RateDom }

In1 >> Mid1;
In2 >> Mid2;
Mid1 >> Out1;
Mid2 >> Out2;
)";
  std::string fileName = "temp_stream_dag.stride";
  {
    std::ofstream out(fileName);
    out << code;
  }
  ASTNode tree = AST::parseFile(fileName.c_str());
  ASSERT_NE(tree, nullptr);
  tree->addChild(
      std::make_shared<SystemNode>("Desktop", 1, 0, __FILE__, __LINE__));
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();

  ScopeStack scope;
  auto domDecl = ASTQuery::findDeclarationByName("RateDom", scope, tree);
  ASSERT_NE(domDecl, nullptr);
  auto stagesProp = domDecl->getCompilerProperty("streamStages");
  ASSERT_NE(stagesProp, nullptr);
  EXPECT_EQ(stagesProp->getChildren().size(), 2u);

  // Stage 0: 400 Hz (In1 >> Mid1, In2 >> Mid2)
  auto stage0 = stagesProp->getChildren()[0];
  ASSERT_NE(stage0, nullptr);
  EXPECT_EQ(stage0->getChildren().size(), 2u);
  auto rate0 = stage0->getCompilerProperty("rate");
  ASSERT_NE(rate0, nullptr);
  EXPECT_DOUBLE_EQ(std::static_pointer_cast<ValueNode>(rate0)->toReal(), 400.0);

  // Stage 1: 25 Hz (Mid1 >> Out1, Mid2 >> Out2)
  auto stage1 = stagesProp->getChildren()[1];
  ASSERT_NE(stage1, nullptr);
  EXPECT_EQ(stage1->getChildren().size(), 2u);
  auto rate1 = stage1->getCompilerProperty("rate");
  ASSERT_NE(rate1, nullptr);
  EXPECT_DOUBLE_EQ(std::static_pointer_cast<ValueNode>(rate1)->toReal(), 25.0);

  // Verify StreamNode DAG properties
  auto stream0 = stage0->getChildren()[0];
  auto reads0 = stream0->getCompilerProperty("reads");
  auto writes0 = stream0->getCompilerProperty("writes");
  auto deps0 = stream0->getCompilerProperty("dependencies");
  ASSERT_NE(reads0, nullptr);
  ASSERT_NE(writes0, nullptr);
  ASSERT_NE(deps0, nullptr);
  EXPECT_EQ(deps0->getChildren().size(), 0u);

  auto stream2 = stage1->getChildren()[0];
  auto deps2 = stream2->getCompilerProperty("dependencies");
  ASSERT_NE(deps2, nullptr);
  EXPECT_EQ(deps2->getChildren().size(), 1u);
  EXPECT_EQ(deps2->getChildren()[0], stream0);
}

namespace {
// Resolves the code and returns the streams of the container in the order
// they run, each named by its last node
std::vector<std::string> streamRunOrder(const std::string &code,
                                        const std::string &container,
                                        ASTNode *treeOut = nullptr) {
  std::string fileName = "temp_stream_order.stride";
  {
    std::ofstream out(fileName);
    out << code;
  }
  ASTNode tree = AST::parseFile(fileName.c_str());
  if (!tree) {
    return {"<parse error>"};
  }
  tree->addChild(
      std::make_shared<SystemNode>("Desktop", 1, 0, __FILE__, __LINE__));
  ASTFunctions::preprocess(tree);
  CodeResolver resolver(tree, ASTFunctions::getDefaultStrideRoot());
  resolver.process();
  if (treeOut) {
    *treeOut = tree;
  }

  ScopeStack scope;
  auto decl = ASTQuery::findDeclarationByName(container, scope, tree);
  auto stages = decl ? decl->getCompilerProperty("streamStages") : nullptr;
  if (!stages) {
    return {"<no stages>"};
  }
  std::vector<std::string> order;
  for (const auto &stage : stages->getChildren()) {
    for (const auto &stream : stage->getChildren()) {
      StreamNodeIterator it(std::static_pointer_cast<StreamNode>(stream));
      std::string last;
      while (auto node = it.next()) {
        last = ASTQuery::getNodeName(node);
      }
      order.push_back(last);
    }
  }
  return order;
}
} // namespace

// Text order means something: a stream that reads X above the stream that
// writes it gets the previous tick's X, so the writer may not move above it
// (doc/compiler/stream-order-plan.md)
TEST(Resolver, StreamOrderWriterStaysBelowEarlierReader) {
  std::string code = R"(
_domainDefinition OrderDom { rate: 100 }
signal A { type: Int default: 0 domain: OrderDom }
signal B { type: Int default: 0 domain: OrderDom }
signal C { type: Int default: 0 domain: OrderDom }
signal X { type: Int default: 0 domain: OrderDom }
signal Y { type: Int default: 0 domain: OrderDom }

A >> B;
B + X >> C;
Y >> X;
)";
  EXPECT_EQ(streamRunOrder(code, "OrderDom"),
            (std::vector<std::string>{"B", "C", "X"}));
}

// Streams that share nothing keep the order they are written in too: what runs
// is what the text says, and adding a stream can't move another
TEST(Resolver, StreamOrderIndependentStreamsKeepTextOrder) {
  std::string code = R"(
_domainDefinition OrderDom { rate: 100 }
signal A { type: Int default: 0 domain: OrderDom }
signal B { type: Int default: 0 domain: OrderDom }
signal C { type: Int default: 0 domain: OrderDom }
signal D { type: Int default: 0 domain: OrderDom }
signal E { type: Int default: 0 domain: OrderDom }

A >> B;
B >> C;
D >> E;
)";
  EXPECT_EQ(streamRunOrder(code, "OrderDom"),
            (std::vector<std::string>{"B", "C", "E"}));
}

// Effects made inside what a stream calls are effects too, however deep: a
// reaction's, a loop's, and a module's within modules within modules
TEST(Resolver, StreamOrderEffectsInsideCallsKeepTextOrder) {
  std::string modules;
  for (int i = 2; i <= 8; ++i) {
    const std::string n = std::to_string(i);
    modules += "module Deep" + n + R"( {
    ports: [ mainInputPort InputPort { entity: Input } ]
    entities: [ signal Input { type: Int domain: InputPort.domain } ]
    streams: [ Input >> Deep)" + std::to_string(i - 1) + "(); ]\n}\n";
  }
  const std::string code = R"(
_domainDefinition OrderDom { rate: 100 }
platformModule Poke { inputs: [Int] outputs: [] }
signal A { type: Int default: 0 domain: OrderDom }
signal B { type: Int default: 0 domain: OrderDom }
signal C { type: Int default: 0 domain: OrderDom }
signal X { type: Int default: 0 domain: OrderDom }
signal Y { type: Int default: 0 domain: OrderDom }
switch Big { default: off domain: OrderDom }
reaction SetX { streams: [ 5 >> X; ] }
loop Count {
    entities: [ switch Done { default: off } trigger Reset {} ]
    onExecution: Reset
    terminateWhen: Done
    streams: [ 7 >> Poke(); on >> Done; ]
}
module Deep1 {
    ports: [ mainInputPort InputPort { entity: Input } ]
    entities: [ signal Input { type: Int domain: InputPort.domain } ]
    streams: [ Input >> Poke(); ]
}
)" + modules + R"(
A + 1 >> B;
B >> C;
Big >> SetX();
X >> Y;
Big >> Count();
C >> Deep8();
A >> Poke();
)";
  ASTNode tree;
  EXPECT_EQ(streamRunOrder(code, "OrderDom", &tree),
            (std::vector<std::string>{"B", "C", "SetX", "Y", "Count", "Deep8",
                                      "Poke"}));
}

// A persistent entity (written in part, then read at any index) is still
// read below its writer in this tick
TEST(Resolver, StreamOrderPersistentEntityReadBelowWriter) {
  std::string code = R"(
_domainDefinition OrderDom { rate: 100 }
signal A { type: Int default: 0 domain: OrderDom }
signal B { type: Int default: 0 domain: OrderDom }
signal C { type: Int default: 0 domain: OrderDom }
signal X [2] { type: Int default: 0 domain: OrderDom }

A >> B;
B >> X[1];
X[A] >> C;
)";
  ASTNode tree;
  EXPECT_EQ(streamRunOrder(code, "OrderDom", &tree),
            (std::vector<std::string>{"B", "X", "C"}));
  ScopeStack scope;
  auto x = ASTQuery::findDeclarationByName("X", scope, tree);
  ASSERT_NE(x, nullptr);
  EXPECT_NE(x->getCompilerProperty("persistent"), nullptr)
      << "the case needs X to be persistent";
}

// Platform calls with effects they don't declare keep their text order
TEST(Resolver, StreamOrderUndeclaredEffectsKeepTextOrder) {
  std::string code = R"(
_domainDefinition OrderDom { rate: 100 }
platformModule Poke { inputs: [Int] outputs: [] }
platformModule Nudge { inputs: [Int] outputs: [] }
signal A { type: Int default: 0 domain: OrderDom }
signal B { type: Int default: 0 domain: OrderDom }
signal C { type: Int default: 0 domain: OrderDom }

A >> B;
B >> Poke();
C >> Nudge();
)";
  EXPECT_EQ(streamRunOrder(code, "OrderDom"),
            (std::vector<std::string>{"B", "Poke", "Nudge"}));
}

// Calls keep their text order, on one resource or on several
TEST(Resolver, StreamOrderCallsKeepTextOrder) {
  std::string code = R"(
_domainDefinition OrderDom { rate: 100 }
resource _BusA { dependsOn: [] exclusive: off }
resource _BusB { dependsOn: [] exclusive: off }
platformModule WriteA { inputs: [Int] outputs: [] resources: [_BusA] }
platformModule WriteA2 { inputs: [Int] outputs: [] resources: [_BusA] }
platformModule WriteB { inputs: [Int] outputs: [] resources: [_BusB] }
signal A { type: Int default: 0 domain: OrderDom }
signal B { type: Int default: 0 domain: OrderDom }
signal C { type: Int default: 0 domain: OrderDom }
signal D { type: Int default: 0 domain: OrderDom }

A >> B;
B >> WriteA();
C >> WriteA2();
D >> WriteB();
)";
  EXPECT_EQ(streamRunOrder(code, "OrderDom"),
            (std::vector<std::string>{"B", "WriteA", "WriteA2", "WriteB"}));
}

// --show-order's report: run order, source lines, reads and writes
TEST(Resolver, StreamOrderReport) {
  std::string code = R"(
_domainDefinition OrderDom { rate: 100 }
signal A { type: Int default: 0 domain: OrderDom }
signal B { type: Int default: 0 domain: OrderDom }
signal C { type: Int default: 0 domain: OrderDom }
signal D { type: Int default: 0 domain: OrderDom }
signal E { type: Int default: 0 domain: OrderDom }

A >> B;
B >> C;
D >> E;
)";
  ASTNode tree;
  ASSERT_EQ(streamRunOrder(code, "OrderDom", &tree),
            (std::vector<std::string>{"B", "C", "E"}));
  const std::string report = StreamOrder::report(tree);
  EXPECT_NE(report.find("domain OrderDom"), std::string::npos) << report;
  EXPECT_NE(report.find("1. line 9: A >> B;"), std::string::npos) << report;
  EXPECT_NE(report.find("2. line 10: B >> C;"), std::string::npos) << report;
  EXPECT_NE(report.find("3. line 11: D >> E;"), std::string::npos) << report;
  EXPECT_EQ(report.find("[written"), std::string::npos) << report;
  EXPECT_NE(report.find("reads: B   writes: C"), std::string::npos) << report;

  // The same as data, for editors
  const auto containers = StreamOrder::containers(tree);
  ASSERT_EQ(containers.size(), 1u);
  EXPECT_EQ(containers[0].kind, "domain");
  EXPECT_EQ(containers[0].name, "OrderDom");
  ASSERT_EQ(containers[0].streams.size(), 3u);
  const auto &last = containers[0].streams[2];
  EXPECT_EQ(last.line, 11);
  EXPECT_EQ(last.text, "D >> E;");
  EXPECT_EQ(last.textPosition, 2u);
  EXPECT_EQ(last.reads, (std::vector<std::string>{"D"}));
  EXPECT_EQ(last.writes, (std::vector<std::string>{"E"}));
  EXPECT_EQ(containers[0].streams[1].textPosition, 1u);
}

// --warn-order: a read above the write gets the previous tick's value, and
// of two writers the one below wins; a stream that reads what it writes
// itself (an accumulator) is not a previous-tick read
TEST(Resolver, StreamOrderWarnings) {
  std::string code = R"(
_domainDefinition OrderDom { rate: 100 }
signal B { type: Int default: 0 domain: OrderDom }
signal C { type: Int default: 0 domain: OrderDom }
signal X { type: Int default: 0 domain: OrderDom }
signal Count { type: Int default: 0 domain: OrderDom }

1 >> B;
B + X >> C;
5 >> X;
2 >> C;
Count.previous >> D;
Count.previous + 1 >> Count;
1 >> Arr[0];
2 >> Arr[1];
3 >> F;
F >> G;
4 >> F;
signal D { type: Int default: 0 domain: OrderDom }
signal F { type: Int default: 0 domain: OrderDom }
signal G { type: Int default: 0 domain: OrderDom }
signal Arr[2] { type: Int default: 0 domain: OrderDom }
)";
  ASTNode tree;
  streamRunOrder(code, "OrderDom", &tree);
  const auto warnings = StreamOrder::warnings(tree);
  ASSERT_EQ(warnings.size(), 2u);
  EXPECT_EQ(warnings[0].type, LangError::PreviousTickRead);
  EXPECT_EQ(warnings[0].severity, LangError::Warning);
  EXPECT_EQ(warnings[0].lineNumber, 9);
  EXPECT_EQ(warnings[0].errorTokens,
            (std::vector<std::string>{"X", "10", ""}));
  // Nothing between it and line 10 shares an entity with it
  EXPECT_EQ(warnings[0].moveBelowLine, 10);
  EXPECT_EQ(warnings[1].type, LangError::SeveralWriters);
  EXPECT_EQ(warnings[1].lineNumber, 11);
  EXPECT_EQ(warnings[1].errorTokens, (std::vector<std::string>{"C", "9"}));
  EXPECT_EQ(warnings[1].moveBelowLine, -1);
}

namespace {
// The warnings of one type, in the order found
std::vector<LangError> warningsOfType(const std::vector<LangError> &all,
                                      LangError::ErrorType type) {
  std::vector<LangError> some;
  for (const auto &warning : all) {
    if (warning.type == type) {
      some.push_back(warning);
    }
  }
  return some;
}
} // namespace

// The move a previous-tick read offers, only where it changes no other
// value: not past a stream that reads what it writes, nor past a call with
// an effect in common
TEST(Resolver, StreamOrderMoveFix) {
  std::string code = R"(
_domainDefinition OrderDom { rate: 100 }
platformModule Poke { inputs: [Int] outputs: [] }
signal Y { type: Int default: 0 domain: OrderDom }
signal Z { type: Int default: 0 domain: OrderDom }
signal W { type: Int default: 0 domain: OrderDom }
signal V { type: Int default: 0 domain: OrderDom }
signal U { type: Int default: 0 domain: OrderDom }

Y >> Z;
Z >> W;
7 >> Y;
V >> Poke();
U >> Poke();
5 >> V;
)";
  ASTNode tree;
  streamRunOrder(code, "OrderDom", &tree);
  const auto warnings =
      warningsOfType(StreamOrder::warnings(tree), LangError::PreviousTickRead);
  ASSERT_EQ(warnings.size(), 2u);
  // Below line 12, Z >> W would read this tick's Z instead of the last
  EXPECT_EQ(warnings[0].lineNumber, 10);
  EXPECT_EQ(warnings[0].errorTokens,
            (std::vector<std::string>{"Y", "12", "line 11"}));
  EXPECT_EQ(warnings[0].moveBelowLine, -1);
  EXPECT_NE(warnings[0].getMessage().find(
                "moving this stream below line 12 would also change what it "
                "shares with line 11"),
            std::string::npos);
  // Both calls act on Poke's undeclared effects, so they keep their order
  EXPECT_EQ(warnings[1].lineNumber, 13);
  EXPECT_EQ(warnings[1].errorTokens,
            (std::vector<std::string>{"V", "15", "line 14"}));
  EXPECT_EQ(warnings[1].moveBelowLine, -1);
}

// A stream written on several lines: the order and the warnings give where
// it ends, and the move fix goes below the writer's last line
TEST(Resolver, StreamOrderStreamsOnSeveralLines) {
  std::string code = R"(
_domainDefinition OrderDom { rate: 100 }
signal B { type: Int default: 0 domain: OrderDom }
signal C { type: Int default: 0 domain: OrderDom }
signal X { type: Int default: 0 domain: OrderDom }

B + X
  >> C;
5
  + 1
  >> X;
)";
  ASTNode tree;
  streamRunOrder(code, "OrderDom", &tree);
  const auto containers = StreamOrder::containers(tree);
  ASSERT_EQ(containers.size(), 1u);
  ASSERT_EQ(containers[0].streams.size(), 2u);
  EXPECT_EQ(containers[0].streams[0].line, 7);
  EXPECT_EQ(containers[0].streams[0].endLine, 8);
  EXPECT_EQ(containers[0].streams[1].line, 9);
  EXPECT_EQ(containers[0].streams[1].endLine, 11);

  const auto warnings =
      warningsOfType(StreamOrder::warnings(tree), LangError::PreviousTickRead);
  ASSERT_EQ(warnings.size(), 1u);
  EXPECT_EQ(warnings[0].lineNumber, 7);
  EXPECT_EQ(warnings[0].endLineNumber, 8);
  EXPECT_EQ(warnings[0].moveBelowLine, 11);
}

// A read of an entity written at another rate says which value it sees
TEST(Resolver, StreamOrderOtherRateRead) {
  std::string code = R"(
_domainDefinition RateDom { rate: 100 }
signal Tick { type: Int default: 0 rate: 100 domain: RateDom }
signal Slow { type: Int default: 0 rate: 25 domain: RateDom }
signal SlowSeenAbove { type: Int default: 0 rate: 100 domain: RateDom }
signal SlowSeenBelow { type: Int default: 0 rate: 100 domain: RateDom }
signal Fast { type: Int default: 0 rate: 400 domain: RateDom }
signal FastSeenBelow { type: Int default: 0 rate: 100 domain: RateDom }
signal SlowOut { type: Int default: 0 domain: RateDom }

Tick + 1 >> Tick;
Slow >> SlowSeenAbove;
Tick >> Slow;
Fast + 1 >> Fast;
Slow >> SlowSeenBelow;
Fast >> FastSeenBelow;
Slow >> SlowOut;
)";
  ASTNode tree;
  streamRunOrder(code, "RateDom", &tree);
  const auto warnings =
      warningsOfType(StreamOrder::warnings(tree), LangError::OtherRateRead);
  // Slow >> SlowOut runs at 25 Hz: SlowOut takes Slow's rate
  ASSERT_EQ(warnings.size(), 4u);
  EXPECT_EQ(warnings[0].lineNumber, 12);
  EXPECT_EQ(warnings[0].errorTokens,
            (std::vector<std::string>{
                "Slow", "13", "25", "100",
                "this stream sees the value line 13 wrote when it last ran, 1 "
                "to 4 ticks old at 100 Hz"}));
  // Tick >> Slow: a 25 Hz stream reading the domain-rate Tick above it
  EXPECT_EQ(warnings[1].lineNumber, 13);
  EXPECT_EQ(warnings[1].errorTokens,
            (std::vector<std::string>{
                "Tick", "11", "100", "25",
                "this stream sees only the last of every 4 values line 11 "
                "writes"}));
  EXPECT_EQ(warnings[2].lineNumber, 15);
  EXPECT_EQ(warnings[2].errorTokens[4],
            "this stream sees the value line 13 wrote when it last ran, 0 to "
            "3 ticks old at 100 Hz");
  EXPECT_EQ(warnings[3].lineNumber, 16);
  EXPECT_EQ(warnings[3].errorTokens,
            (std::vector<std::string>{
                "Fast", "14", "400", "100",
                "this stream sees only the last of every 4 values line 14 "
                "writes"}));
  EXPECT_EQ(warnings[3].getMessage(),
            "'Fast' is written at 400 Hz by line 14 and read here at 100 Hz; "
            "this stream sees only the last of every 4 values line 14 writes");
}

// A reaction runs where its stream is (state_machines.md section 4): a
// trigger set below it is cleared before it runs again, and what it reads
// that a later stream writes is the previous tick's value
TEST(Resolver, StreamOrderReactionWarnings) {
  std::string code = R"(
_domainDefinition OrderDom { rate: 100 }
trigger Fire { domain: OrderDom }
switch Go { domain: OrderDom default: off }
signal Step { type: Int default: 0 domain: OrderDom }
signal Runs { type: Int default: 0 domain: OrderDom }
signal Val { type: Int default: 0 domain: OrderDom }
signal Seen { type: Int default: 0 domain: OrderDom }
reaction Count { streams: [ Runs.previous + 1 >> Runs; ] domain: OrderDom }
reaction Look { streams: [ Val >> Seen; ] domain: OrderDom }
Fire >> Count();
Go >> Look();
[Step, 2] >> Equal() >> Fire;
5 >> Val;
Fire >> Count();
Idx.previous * 2 >> Doubled;
on >> Flags[Idx.previous];
Idx.previous + 1 >> Idx;
signal Idx { type: Int default: 0 domain: OrderDom }
signal Doubled { type: Int default: 0 domain: OrderDom }
switch Flags[4] { domain: OrderDom default: off }
)";
  ASTNode tree;
  streamRunOrder(code, "OrderDom", &tree);
  const auto warnings = StreamOrder::warnings(tree);
  const auto trigger = warningsOfType(warnings, LangError::TriggerSetBelow);
  ASSERT_EQ(trigger.size(), 1u);
  EXPECT_EQ(trigger[0].lineNumber, 11);
  EXPECT_EQ(trigger[0].errorTokens, (std::vector<std::string>{"Fire", "13"}));
  const auto previous = warningsOfType(warnings, LangError::PreviousTickRead);
  ASSERT_EQ(previous.size(), 1u);
  EXPECT_EQ(previous[0].lineNumber, 12);
  EXPECT_EQ(previous[0].errorTokens, (std::vector<std::string>{"Val", "14", ""}));
}

// The state machine warnings of step 5 (state_machines.md section 4)
TEST(Resolver, StreamOrderStateMachineWarnings) {
  std::string code = R"(
_domainDefinition SmDom { rate: 100 stateMachines: [Machine] }
signal Count { type: Int default: 0 domain: SmDom }
signal Level { type: Int default: 0 domain: SmDom }
switch Ready { domain: SmDom default: off }
switch Armed { domain: SmDom default: off }
switch Done { domain: SmDom default: off }
switch ChildFlag { domain: SmDom default: off }
switch ParentSeen { domain: SmDom default: off }
switch High { domain: SmDom default: off }
state Machine { initialState: Idle states: [Idle, Busy, Parent] }
state Idle {
    onProcess: [
        [Count, 3] >> GreaterOrEqual() >> Ready;
        Count + 1 >> Count;
    ]
    transitions: [
        transition ToBusy { guard: Ready triggerOnGuard: on targetState: Busy
                            onTransition: [ on >> Armed; ] },
        transition AlsoBusy { guard: Ready targetState: Busy }
    ]
}
state Busy {
    updateGuard: [ [Level, 2] >> Greater() >> High; ]
    onEntry: [ on >> Done; ]
    onProcess: [ [Level, 5] >> Greater() >> High; ]
    transitions: [
        transition Finish { guard: Done triggerOnGuard: on targetState: Idle },
        transition Launch { guard: Armed triggerOnGuard: on targetState: Parent },
        transition Up { guard: High targetState: Idle }
    ]
}
state Parent {
    initialState: Child
    states: [Child]
    updateGuard: [ ChildFlag >> ParentSeen; ]
}
state Child {
    updateGuard: [ on >> ChildFlag; ]
}
)";
  ASTNode tree;
  streamRunOrder(code, "SmDom", &tree);
  ASSERT_TRUE(tree);
  const auto warnings = StreamOrder::warnings(tree);

  // Guards run before onProcess; High is computed in updateGuard as well,
  // so only Ready is reported
  const auto process = warningsOfType(warnings, LangError::GuardBeforeProcess);
  ASSERT_EQ(process.size(), 1u);
  EXPECT_EQ(process[0].lineNumber, 14);
  EXPECT_EQ(process[0].errorTokens,
            (std::vector<std::string>{"Ready", "Idle", "ToBusy", "18"}));

  // Done from Busy's onEntry and Armed from ToBusy's onTransition reach
  // Finish's and Launch's guards a tick later
  const auto entry =
      warningsOfType(warnings, LangError::GuardSeesEntryNextTick);
  ASSERT_EQ(entry.size(), 2u);
  std::set<std::string> entered;
  for (const auto &warning : entry) {
    entered.insert(warning.errorTokens[0] + " " + warning.errorTokens[1] +
                   " " + warning.errorTokens[2]);
  }
  EXPECT_EQ(entered, (std::set<std::string>{
                         "Armed onTransition of ToBusy Launch",
                         "Done onEntry of Busy Finish"}));

  // Parent's updateGuard runs before Child's
  const auto parent =
      warningsOfType(warnings, LangError::ParentGuardReadsChild);
  ASSERT_EQ(parent.size(), 1u);
  EXPECT_EQ(parent[0].errorTokens,
            (std::vector<std::string>{"ChildFlag", "Parent", "Child", "39"}));

  // ToBusy and AlsoBusy have the same guard: a note, not a warning
  const auto same = warningsOfType(warnings, LangError::SameGuard);
  ASSERT_EQ(same.size(), 1u);
  EXPECT_EQ(same[0].severity, LangError::Info);
  EXPECT_EQ(same[0].errorTokens,
            (std::vector<std::string>{"ToBusy", "AlsoBusy", "20", "Idle"}));
}

// Pure platform calls keep their text order like the rest
TEST(Resolver, StreamOrderPureCallsKeepTextOrder) {
  std::string code = R"(
_domainDefinition OrderDom { rate: 100 }
platformModule Twice { inputs: [Int] outputs: [Int] pure: on }
signal A { type: Int default: 0 domain: OrderDom }
signal B { type: Int default: 0 domain: OrderDom }
signal C { type: Int default: 0 domain: OrderDom }
signal D { type: Int default: 0 domain: OrderDom }
signal E { type: Int default: 0 domain: OrderDom }

A >> B;
B >> Twice() >> C;
D >> Twice() >> E;
)";
  EXPECT_EQ(streamRunOrder(code, "OrderDom"),
            (std::vector<std::string>{"B", "C", "E"}));
}

TEST(Resolver, PlatformPolicyManagerDirect) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  PlatformPolicyManager pm;
  bool ok = pm.loadPlatform(strideroot, "Pico");
  ASSERT_TRUE(ok);
  EXPECT_EQ(pm.getPlatformName(), "Pico");
  EXPECT_EQ(pm.getTargetDevice(), "RP2040");
  ASSERT_EQ(pm.getSupportedDevices().size(), 2u);
  EXPECT_EQ(pm.getSupportedDevices()[0], "RP2040");
  EXPECT_EQ(pm.getSupportedDevices()[1], "RP2350");

  // Verify resources for RP2040
  const auto &res2040 = pm.getHardwareResources();
  EXPECT_NE(std::find(res2040.begin(), res2040.end(), "PicoBootromFloat"), res2040.end());
  EXPECT_NE(std::find(res2040.begin(), res2040.end(), "PicoHardwareInterpolator"), res2040.end());

  // Policy resolution on RP2040
  std::string tag;
  EXPECT_EQ(pm.resolveVariant("Optimal", "Sin", &tag), "Sin@PicoRom");
  EXPECT_EQ(tag, "PicoRom");
  EXPECT_EQ(pm.resolveVariant("QualityPolicy::Fast", "Sin", &tag), "Sin@Poly5");
  EXPECT_EQ(tag, "Poly5");
  EXPECT_EQ(pm.resolveVariant("Accurate", "Sin", &tag), "Sin@Direct");
  EXPECT_EQ(tag, "Direct");
  EXPECT_EQ(pm.resolveVariant("Compact", "Sin", &tag), "Sin@PicoRom");
  EXPECT_EQ(tag, "PicoRom");

  // Overlay device RP2350
  PlatformPolicyManager pm2350;
  ok = pm2350.loadPlatform(strideroot, "Pico", "RP2350");
  ASSERT_TRUE(ok);
  EXPECT_EQ(pm2350.getTargetDevice(), "RP2350");
  const auto &res2350 = pm2350.getHardwareResources();
  // Cumulative resources
  // RP2350 uses CortexM33HardwareFpu instead of RP2040's PicoBootromFloat
  EXPECT_NE(std::find(res2350.begin(), res2350.end(), "PicoHardwareInterpolator"), res2350.end());
  EXPECT_NE(std::find(res2350.begin(), res2350.end(), "CortexM33HardwareFpu"), res2350.end());

  // Policy resolution on RP2350: Optimal Sin and Cos are overridden to Direct!
  EXPECT_EQ(pm2350.resolveVariant("Optimal", "Sin", &tag), "Sin@Direct");
  EXPECT_EQ(tag, "Direct");
  EXPECT_EQ(pm2350.resolveVariant("Optimal", "Cos", &tag), "Cos@Direct");
  EXPECT_EQ(tag, "Direct");
  // Tan remains PicoRom from platform baseline
  EXPECT_EQ(pm2350.resolveVariant("Optimal", "Tan", &tag), "Tan@PicoRom");
  EXPECT_EQ(tag, "PicoRom");
  // Fast remains Poly5 from platform baseline
  EXPECT_EQ(pm2350.resolveVariant("Fast", "Sin", &tag), "Sin@Poly5");
  EXPECT_EQ(tag, "Poly5");
}

TEST(Resolver, PolicyVariantResolutionDefaultDevice) {
  std::string code = R"(
use Pico version 1.0

import QualityPolicy

_domainDefinition Audio {
    rate: 48000.0
    qualityPolicy: QualityPolicy::Optimal
}

signal SigX { domain: Audio }
signal SigY { domain: Audio }

SigX >> Sin() >> SigY;
)";
  auto fileName = writeCodeToFile(code);
  auto tree = AST::parseFile(fileName.c_str(), nullptr);
  ASSERT_NE(tree, nullptr);
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  CodeResolver resolver(tree, strideroot);
  resolver.process();

  EXPECT_EQ(resolver.getPolicyManager().getPlatformName(), "Pico");
  EXPECT_EQ(resolver.getPolicyManager().getTargetDevice(), "RP2040");

  bool foundSin = false;
  std::function<void(ASTNode)> checkNode = [&](ASTNode node) {
    if (!node) return;
    if (node->getNodeType() == AST::Function) {
      auto func = std::static_pointer_cast<FunctionNode>(node);
      if (func->getName() == "Sin") {
        foundSin = true;
        auto atProp = func->getCompilerProperty("_at");
        ASSERT_NE(atProp, nullptr);
        EXPECT_EQ(std::static_pointer_cast<ValueNode>(atProp)->getStringValue(), "PicoRom");
        EXPECT_EQ(ASTQuery::getNodeName(func), "Sin@PicoRom");
      }
    }
    for (const auto &child : node->getChildren()) {
      checkNode(child);
    }
  };
  checkNode(tree);
  EXPECT_TRUE(foundSin);
}

TEST(Resolver, PolicyVariantResolutionDeviceOverlay) {
  std::string code = R"(
use Pico version 1.0 on RP2350

import QualityPolicy

_domainDefinition Audio {
    rate: 48000.0
    qualityPolicy: QualityPolicy::Optimal
}

signal SigX { domain: Audio }
signal SigY { domain: Audio }

SigX >> Sin() >> SigY;
)";
  auto fileName = writeCodeToFile(code);
  auto tree = AST::parseFile(fileName.c_str(), nullptr);
  ASSERT_NE(tree, nullptr);
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  CodeResolver resolver(tree, strideroot);
  resolver.process();

  EXPECT_EQ(resolver.getPolicyManager().getPlatformName(), "Pico");
  EXPECT_EQ(resolver.getPolicyManager().getTargetDevice(), "RP2350");

  bool foundSin = false;
  std::function<void(ASTNode)> checkNode = [&](ASTNode node) {
    if (!node) return;
    if (node->getNodeType() == AST::Function) {
      auto func = std::static_pointer_cast<FunctionNode>(node);
      if (func->getName() == "Sin") {
        foundSin = true;
        auto atProp = func->getCompilerProperty("_at");
        ASSERT_NE(atProp, nullptr);
        EXPECT_EQ(std::static_pointer_cast<ValueNode>(atProp)->getStringValue(), "Direct");
        EXPECT_EQ(ASTQuery::getNodeName(func), "Sin@Direct");
      }
    }
    for (const auto &child : node->getChildren()) {
      checkNode(child);
    }
  };
  checkNode(tree);
  EXPECT_TRUE(foundSin);
}

TEST(Resolver, PolicyVariantSubdomainAndExplicitBypass) {
  std::string code = R"(
use Pico version 1.0 on RP2350

import QualityPolicy

_domainDefinition MainAudio {
    rate: 48000.0
    qualityPolicy: QualityPolicy::Optimal
}

_domainDefinition SubAudio {
    rate: 48000.0
    parentDomain: MainAudio
}

signal SigX { domain: SubAudio }
signal SigY { domain: SubAudio }
signal SigZ { domain: SubAudio }

SigX >> Sin() >> SigY;
SigX >> Sin@Poly5() >> SigZ;
)";
  auto fileName = writeCodeToFile(code);
  auto tree = AST::parseFile(fileName.c_str(), nullptr);
  ASSERT_NE(tree, nullptr);
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  CodeResolver resolver(tree, strideroot);
  resolver.process();

  int sinCount = 0;
  std::function<void(ASTNode)> checkNode = [&](ASTNode node) {
    if (!node) return;
    if (node->getNodeType() == AST::Function) {
      auto func = std::static_pointer_cast<FunctionNode>(node);
      if (func->getName() == "Sin") {
        sinCount++;
        auto atProp = func->getCompilerProperty("_at");
        ASSERT_NE(atProp, nullptr);
        std::string tag = std::static_pointer_cast<ValueNode>(atProp)->getStringValue();
        EXPECT_TRUE(tag == "Direct" || tag == "Poly5");
      }
    }
    for (const auto &child : node->getChildren()) {
      checkNode(child);
    }
  };
  checkNode(tree);
  EXPECT_EQ(sinCount, 2);
}


TEST(FeatureResolverIntegrationTest, InjectionTimeImportFiltering) {
  // Parse without running FeatureResolver first so ImportNodes keep _feature_condition
  ASTNode tree = AST::parseFile(TESTS_SOURCE_DIR "features/conditional_imports.stride");
  ASSERT_TRUE(tree != nullptr);

  FeatureConfig config;
  config.enabledFeatures.insert("Audio");

  std::string strideroot = ASTFunctions::getDefaultStrideRoot();
  CodeResolver resolver(tree, strideroot, SystemConfiguration(), config);

  auto system = resolver.getSystem();
  ASSERT_TRUE(system != nullptr);

  auto imports = ASTQuery::getImportNodes(tree);
  ASSERT_EQ(imports.size(), 3u);

  std::vector<std::shared_ptr<ImportNode>> activeImports;
  for (const auto &imp : imports) {
    auto cond = imp->getCompilerProperty("_feature_condition");
    if (!cond || FeatureResolver::isConditionMet(cond, config)) {
      activeImports.push_back(imp);
    }
  }
  ASSERT_EQ(activeImports.size(), 1u);
  EXPECT_EQ(activeImports[0]->importName(), "AudioEffects");
}

namespace {
std::vector<LangError> frameworkSupportWarnings(const CodeResolver &resolver) {
  std::vector<LangError> warnings;
  for (const auto &error : resolver.getErrors()) {
    if (error.type == LangError::FrameworkSupport) {
      warnings.push_back(error);
    }
  }
  return warnings;
}
} // namespace

// A framework's support level comes from its description in strideroot, and
// whether it warns from Support.stride. These follow the levels the
// frameworks declare today: JIT is Stable (no warning), AVR is Preview.
TEST(Resolver, FrameworkSupportLevelWarnsFromStrideData) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  {
    auto fileName = writeCodeToFile(R"(
use Desktop version 1.0

signal Out { default: 0.0 }
1.0 >> Out;
)");
    auto tree = AST::parseFile(fileName.c_str(), nullptr);
    ASSERT_NE(tree, nullptr);
    CodeResolver resolver(tree, strideroot);
    resolver.process();
    EXPECT_TRUE(frameworkSupportWarnings(resolver).empty());
  }
  {
    auto fileName = writeCodeToFile(R"(
use AVR version 1.0 on ArduinoUno

signal Out { default: 0.0 }
1.0 >> Out;
)");
    auto tree = AST::parseFile(fileName.c_str(), nullptr);
    ASSERT_NE(tree, nullptr);
    CodeResolver resolver(tree, strideroot);
    resolver.process();
    auto warnings = frameworkSupportWarnings(resolver);
    ASSERT_EQ(warnings.size(), 1u);
    const auto &warning = warnings.front();
    EXPECT_EQ(warning.severity, LangError::Warning);
    ASSERT_EQ(warning.errorTokens.size(), 3u);
    EXPECT_EQ(warning.errorTokens[0], "AVR");
    EXPECT_EQ(warning.errorTokens[1], "Preview");
    EXPECT_EQ(warning.errorTokens[2], ""); // AVR has no supportNote
    // At the `use` line of the program.
    EXPECT_EQ(warning.filename, fileName);
    EXPECT_EQ(warning.lineNumber, 2);
    EXPECT_NE(warning.getErrorText().find("Framework 'AVR' is in preview: "),
              std::string::npos)
        << warning.getErrorText();
    // A warning: the program still resolves.
    for (const auto &error : resolver.getErrors()) {
      EXPECT_NE(error.severity, LangError::Error) << error.getErrorText();
    }
  }
}


TEST(Resolver, PreviousTickSyntaxAndWarnings) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  // 1. Bare self-update warns; explicit .previous (scalar and indexed array)
  //    does not warn and implies persistence.
  auto fileName = writeCodeToFile(R"(
_domainDefinition OrderDom { rate: 100 }
signal BareCount { type: Int default: 0 domain: OrderDom }
signal ExplicitCount { type: Int default: 0 domain: OrderDom }
signal Idx { type: Int default: 0 domain: OrderDom }
signal Arr[4] { type: Int default: 0 domain: OrderDom }
signal Out { type: Int default: 0 domain: OrderDom }

BareCount + 1 >> BareCount;
ExplicitCount.previous + 1 >> ExplicitCount;
Arr.previous[Idx.previous] >> Out;
ExplicitCount >> Arr[Idx.previous];
Idx.previous + 1 >> Idx;
)");
  auto tree = AST::parseFile(fileName.c_str(), nullptr);
  ASSERT_NE(tree, nullptr);
  CodeResolver resolver(tree, strideroot);
  resolver.process();
  CodeValidator validator(tree);
  EXPECT_TRUE(validator.isValid())
      << (validator.getErrors().empty()
              ? ""
              : validator.getErrors().front().getErrorText());

  const auto warnings =
      warningsOfType(StreamOrder::warnings(tree), LangError::PreviousTickRead);
  ASSERT_EQ(warnings.size(), 1u);
  EXPECT_EQ(warnings[0].errorTokens[0], "BareCount");
  EXPECT_EQ(warnings[0].moveBelowLine, -1);

  auto findDecl = [&](const std::string &name) {
    return ASTQuery::findDeclarationByName(name, {}, tree);
  };
  ASSERT_NE(findDecl("ExplicitCount"), nullptr);
  EXPECT_NE(findDecl("ExplicitCount")->getCompilerProperty("persistent"),
            nullptr);
  ASSERT_NE(findDecl("Arr"), nullptr);
  EXPECT_NE(findDecl("Arr")->getCompilerProperty("persistent"), nullptr);
  ASSERT_NE(findDecl("Idx"), nullptr);
  EXPECT_NE(findDecl("Idx")->getCompilerProperty("persistent"), nullptr);
}

TEST(Resolver, PersistencePropertyAndValidation) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  auto checkErrors = [&](const std::string &code) {
    auto fileName = writeCodeToFile(code);
    auto tree = AST::parseFile(fileName.c_str(), nullptr);
    CodeResolver resolver(tree, strideroot);
    resolver.process();
    CodeValidator validator(tree);
    return std::make_pair(tree, validator.getErrors());
  };

  // 1. Valid module using persistent: on (occasional write above read) and
  //    internal .previous
  {
    auto [tree, errors] = checkErrors(R"(
use Desktop version 1.0
module HoldAndAccum {
  ports: [
    mainInputPort InPort { entity: In }
    propertyInputPort GatePort { name: "gate" entity: Gate }
    mainOutputPort OutPort { entity: Out }
  ]
  entities: [
    signal In { type: Int domain: OutPort.domain }
    switch Gate { default: off domain: OutPort.domain }
    signal Held { type: Int default: 0 domain: OutPort.domain persistent: on }
    signal Acc { type: Int default: 0 domain: OutPort.domain }
    signal Out { type: Int domain: OutPort.domain }
  ]
  streams: [
    Gate >> reaction { In >> Held; };
    Acc.previous + Held >> Acc >> Out;
  ]
}
signal Src { type: Int default: 3 }
switch G { default: on }
signal Dest { type: Int default: 0 }
Src >> HoldAndAccum(gate: G) >> Dest;
)");
    EXPECT_TRUE(errors.empty())
        << (errors.empty() ? "" : errors.front().getErrorText());
  }

  // 2. X.previous after a write to X in the same container is rejected
  {
    auto [tree, errors] = checkErrors(R"(
use Desktop version 1.0
signal X { type: Int default: 0 }
signal Y { type: Int default: 0 }
5 >> X;
X.previous >> Y;
)");
    bool found = false;
    for (const auto &e : errors) {
      if (e.type == LangError::PreviousAfterWrite) {
        found = true;
        EXPECT_EQ(e.errorTokens[0], "X");
      }
    }
    EXPECT_TRUE(found);
  }

  // 3. Port entities cannot use .previous or persistent: on
  {
    auto [tree, errors] = checkErrors(R"(
use Desktop version 1.0
module BadPort {
  ports: [
    mainInputPort InPort { entity: In }
    mainOutputPort OutPort { entity: Out }
  ]
  entities: [
    signal In { type: Int domain: OutPort.domain }
    signal Out { type: Int domain: OutPort.domain persistent: on }
  ]
  streams: [
    In.previous >> Out;
  ]
}
signal A { type: Int default: 1 }
signal B { type: Int default: 0 }
A >> BadPort() >> B;
)");
    bool sawPrevPort = false;
    bool sawPersistPort = false;
    for (const auto &e : errors) {
      sawPrevPort = sawPrevPort || (e.type == LangError::PreviousOnPortEntity);
      sawPersistPort =
          sawPersistPort || (e.type == LangError::PersistentOnPortEntity);
    }
    EXPECT_TRUE(sawPrevPort);
    EXPECT_TRUE(sawPersistPort);
  }

  // 4. Local entities in a reaction cannot use persistent: on or .previous
  {
    auto [tree, errors] = checkErrors(R"(
use Desktop version 1.0
switch Go { default: on }
signal Out { type: Int default: 0 }
reaction BadReact {
  entities: [
    signal LocalA { type: Int default: 0 persistent: on }
    signal LocalB { type: Int default: 0 }
  ]
  streams: [
    1 >> LocalA;
    LocalB.previous + LocalA >> LocalB >> Out;
  ]
}
Go >> BadReact();
)");
    bool sawPersist = false;
    bool sawPrev = false;
    for (const auto &e : errors) {
      sawPersist =
          sawPersist || (e.type == LangError::PersistentInStatelessContainer);
      sawPrev = sawPrev || (e.type == LangError::PreviousInStatelessContainer);
    }
    EXPECT_TRUE(sawPersist);
    EXPECT_TRUE(sawPrev);
  }

  // 5. Schema rejects .previous on constant/trigger and writes to X.previous
  {
    auto [tree, errors] = checkErrors(R"(
use Desktop version 1.0
constant K { value: 5 }
trigger T {}
signal X { type: Int default: 0 }
signal Out { type: Int default: 0 }
K.previous >> Out;
5 >> X.previous;
)");
    EXPECT_GE(errors.size(), 2u);
  }
}

// The body of an inline reaction can read .previous of the entities around it,
// under the same rules as the streams of its container
TEST(Resolver, PreviousInInlineReactions) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  auto errorsOf = [&](const std::string &code) {
    auto fileName = writeCodeToFile("use Desktop version 1.0\n" + code);
    auto tree = AST::parseFile(fileName.c_str(), nullptr);
    CodeResolver resolver(tree, strideroot);
    resolver.process();
    CodeValidator validator(tree);
    return validator.getErrors();
  };
  auto count = [](const std::vector<LangError> &errors,
                  LangError::ErrorType type) {
    return std::count_if(errors.begin(), errors.end(),
                         [&](const LangError &e) { return e.type == type; });
  };
  auto module = [](const std::string &streams) {
    return R"(
module Latch {
  ports: [
    mainInputPort InPort { entity: In }
    mainOutputPort OutPort { entity: Out }
  ]
  entities: [
    signal In { type: Int domain: OutPort.domain }
    switch Go { default: on domain: OutPort.domain }
    signal Count { type: Int default: 0 domain: OutPort.domain }
    signal Out { type: Int domain: OutPort.domain }
  ]
  streams: [ )" +
           streams + R"( ]
}
signal A { type: Int default: 1 }
signal B { type: Int default: 0 }
A >> Latch() >> B;
)";
  };

  auto errors = errorsOf(module(
      "Go >> reaction { Count.previous + 1 >> Count; }; Count >> Out;"));
  EXPECT_TRUE(errors.empty())
      << (errors.empty() ? "" : errors.front().getErrorText());

  errors = errorsOf(module("Go >> reaction { In.previous >> Out; };"));
  EXPECT_EQ(count(errors, LangError::PreviousOnPortEntity), 1);

  errors = errorsOf(
      module("In >> Count; Go >> reaction { Count.previous >> Out; };"));
  EXPECT_EQ(count(errors, LangError::PreviousAfterWrite), 1);

  errors = errorsOf(R"(
signal X { type: Int default: 0 }
signal Y { type: Int default: 0 }
switch Go { default: on }
5 >> X;
Go >> reaction { X.previous >> Y; };
)");
  EXPECT_EQ(count(errors, LangError::PreviousAfterWrite), 1);
}

// What a domain is comes from its type, not from a list of names: a type that
// inherits _DomainDefinition declares domains (GameSchema's gameDefinition is
// one), and the root domain is the one-shot domain without a parent that the
// framework declares.
TEST(Resolver, DomainsAreRecognizedByTheirType) {
  const std::string fileName = "temp_domain_types.stride";
  {
    std::ofstream out(fileName);
    out << R"(
type MyDomainType {
    typeName: "myDomain"
    inherits: _DomainDefinition
    properties: []
}
type MySubDomainType {
    typeName: "mySubDomain"
    inherits: MyDomainType
    properties: []
}
myDomain Mine { rate: 100 }
mySubDomain Derived { rate: 100 }
myDomain Once { rate: -1 }
signal X { type: Int default: 0 domain: RootDomain }
1 >> X;
)";
  }
  ASTNode tree = AST::parseFile(fileName.c_str());
  std::remove(fileName.c_str());
  ASSERT_NE(tree, nullptr);
  tree->addChild(
      std::make_shared<SystemNode>("Desktop", 1, 0, __FILE__, __LINE__));
  ASTFunctions::preprocess(tree);
  CodeResolver resolver(tree, ASTFunctions::getDefaultStrideRoot());
  resolver.process();

  ScopeStack scope;
  auto isDomain = [&](const std::string &name) {
    return ASTQuery::isDomain(
        ASTQuery::findDeclarationByName(name, scope, tree));
  };
  EXPECT_TRUE(isDomain("Mine"));
  EXPECT_TRUE(isDomain("Derived"));
  EXPECT_TRUE(isDomain("Once"));
  EXPECT_FALSE(isDomain("X"));
  EXPECT_FALSE(isDomain("MyDomainType"));
  auto domain = [&](const std::string &name) {
    return ASTQuery::findDeclarationByName(name, scope, tree);
  };
  EXPECT_TRUE(ASTQuery::isOneShotDomain(domain("Once")));
  EXPECT_FALSE(ASTQuery::isOneShotDomain(domain("Mine")));
  // The framework's, not the program's own one-shot domain
  EXPECT_EQ(ASTQuery::getRootDomainName(tree), "RootDomain");
}

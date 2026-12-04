/*
    Stride is licensed under the terms of the GNU Affero General Public License version 3.

    Copyright (C) 2022-2026 Andres Cabrera
    All rights reserved.

    Author: Andres Cabrera
*/

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <string>

#include "gtest/gtest.h"

#include <iostream>

#include "stride/parser/strideparser.h"
#include "stride/parser/valuenode.h"
#include "stride/stridegen/coderesolver.hpp"
#include "stride/stridegen/resourceresolver.hpp"
#include "stride/utils/astfunctions.h"

using namespace strd;

namespace {

// Two framework domains, each run by a driver and holding a resource that
// brings sources (and, for audio, a native library) into a build.
const char *kFramework = R"(
nativeDependency RtLib {
    packageVersion: "6.0.1"
}

resource _Dev {
    exclusive: on
    native: [RtLib]
    runtimeSources: ["runtime/driver_audio.cpp"]
}

resource _Thr {
    maxInstances: 8
    runtimeSources: ["runtime/driver_timer.cpp"]
}

_domainDefinition AudioDom {
    requiresResources: [_Dev]
    driver: "rtaudio"
    rate: 48000
}

_domainDefinition TimerDom {
    requiresResources: [_Thr]
    driver: "timerThread"
    rate: 1000
}
)";

ASTNode parseProgram(const std::string &program, const char *fileName) {
  {
    std::ofstream out(fileName);
    out << kFramework << program;
  }
  ASTNode tree = AST::parseFile(fileName);
  std::remove(fileName);
  if (!tree) {
    return nullptr;
  }
  // Mark the domains as the framework's, which are active only when
  // something runs in them (a program's own domains always are)
  for (const auto &node : tree->getChildren()) {
    if (node->getNodeType() != AST::Declaration) {
      continue;
    }
    auto decl = std::static_pointer_cast<DeclarationNode>(node);
    if (decl->getEntityType() == "_domainDefinition") {
      decl->setCompilerProperty(
          "framework",
          std::make_shared<ValueNode>(std::string("Test"), __FILE__, __LINE__));
    }
  }
  return tree;
}

} // namespace

// A program that only uses the timer domain gets the timer driver and its
// sources, and nothing of the audio domain.
TEST(ResourceResolver, OnlyActiveDomainsBringDrivers) {
  ASTNode tree = parseProgram(R"(
signal T { domain: TimerDom default: 0.0 }
T + 1.0 >> T;
)",
                              "temp_resolver_timer.stride");
  ASSERT_NE(tree, nullptr);

  ResourcePlan plan = ResourceResolver::resolve(tree);
  EXPECT_TRUE(plan.isActive("TimerDom"));
  EXPECT_FALSE(plan.isActive("AudioDom"));
  ASSERT_EQ(plan.drivers.size(), 1u);
  EXPECT_EQ(plan.drivers["TimerDom"], "timerThread");
  EXPECT_TRUE(plan.activeResources.count("_Thr"));
  EXPECT_FALSE(plan.activeResources.count("_Dev"));
  EXPECT_TRUE(plan.nativeDependencies.empty());
  ASSERT_EQ(plan.runtimeSources.size(), 1u);
  EXPECT_EQ(plan.runtimeSources[0], "runtime/driver_timer.cpp");
}

// With the real framework: a timer domain's runtime settings come from its
// resources' resourceConfigurations, which the system turns into constants
TEST(ResourceResolver, RuntimeSettingsFromFramework) {
  const char *fileName = "temp_resolver_settings.stride";
  {
    std::ofstream out(fileName);
    out << "use Desktop version 1.0\n\n"
           "signal T { type: Int default: 0 domain: PlatformTimerDomain }\n"
           "T + 1 >> T;\n";
  }
  ASTNode tree = AST::parseFile(fileName);
  std::remove(fileName);
  ASSERT_NE(tree, nullptr);
  ASTFunctions::preprocess(tree);
  CodeResolver resolver(tree, ASTFunctions::getDefaultStrideRoot());
  resolver.process();

  ResourcePlan plan = ResourceResolver::resolve(tree);
  std::string timer;
  for (const auto &[domain, driver] : plan.drivers) {
    if (driver == "timerThread") {
      timer = domain;
    }
  }
  ASSERT_FALSE(timer.empty());
  ASSERT_EQ(plan.runtimeSettings[timer].size(), 1u);
  const auto &setting = plan.runtimeSettings[timer][0];
  EXPECT_EQ(setting.name, "_TimerRate");
  EXPECT_EQ(setting.resource, "_TimerThread");
  EXPECT_DOUBLE_EQ(setting.defaultValue, 1000.0);
}

// Putting a stream in the audio domain brings its driver, its sources and
// the native library its resource names.
TEST(ResourceResolver, StreamInDomainBringsItsNativeLibrary) {
  ASTNode tree = parseProgram(R"(
signal T { domain: TimerDom default: 0.0 }
signal A { domain: AudioDom default: 0.0 }
T + 1.0 >> T;
A + 1.0 >> A;
)",
                              "temp_resolver_audio.stride");
  ASSERT_NE(tree, nullptr);

  ResourcePlan plan = ResourceResolver::resolve(tree);
  EXPECT_TRUE(plan.isActive("AudioDom"));
  EXPECT_EQ(plan.drivers["AudioDom"], "rtaudio");
  EXPECT_EQ(plan.drivers["TimerDom"], "timerThread");
  ASSERT_EQ(plan.nativeDependencies.size(), 1u);
  EXPECT_EQ(plan.nativeDependencies[0]->getName(), "RtLib");
  EXPECT_EQ(plan.runtimeSources.size(), 2u);
  ASSERT_EQ(plan.resourceClaims["_Dev"].size(), 1u);
  EXPECT_EQ(plan.resourceClaims["_Dev"][0].first, "AudioDom");
}

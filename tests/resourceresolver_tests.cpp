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
#include "stride/stridegen/codevalidator.hpp"
#include "stride/stridegen/resourceresolver.hpp"
#include "stride/utils/astfunctions.h"
#include "stride/utils/astquery.h"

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
  // _TimerRate, then _FlushDenormals
  ASSERT_EQ(plan.runtimeSettings[timer].size(), 2u);
  const auto &setting = plan.runtimeSettings[timer][0];
  EXPECT_EQ(setting.name, "_TimerRate");
  EXPECT_EQ(setting.resource, "_TimerThread");
  EXPECT_DOUBLE_EQ(setting.defaultValue, 1000.0);
  const auto &flush = plan.runtimeSettings[timer][1];
  EXPECT_EQ(flush.name, "_FlushDenormals");
  EXPECT_DOUBLE_EQ(flush.defaultValue, 0.0); // default: off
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

namespace {

// A Desktop program, resolved: its tree, resource plan and validator errors
struct Resolved {
  ASTNode tree;
  ResourcePlan plan;
  std::vector<LangError> errors;
};

Resolved resolveDesktop(const std::string &program, const char *fileName) {
  {
    std::ofstream out(fileName);
    out << "use Desktop version 1.0\n\n" << program;
  }
  Resolved result;
  result.tree = AST::parseFile(fileName);
  std::remove(fileName);
  if (!result.tree) {
    return result;
  }
  ASTFunctions::preprocess(result.tree);
  CodeResolver resolver(result.tree, ASTFunctions::getDefaultStrideRoot());
  resolver.process();
  result.plan = ResourceResolver::resolve(result.tree);
  CodeValidator validator(result.tree);
  result.errors = validator.getErrors();
  return result;
}

std::string driverDomain(const ResourcePlan &plan, const std::string &driver) {
  for (const auto &[domain, name] : plan.drivers) {
    if (name == driver) {
      return domain;
    }
  }
  return {};
}

// The messages of the errors about domainSettings (ConstraintFail, named
// after the domainSettings)
std::vector<std::string> settingsErrors(const std::vector<LangError> &errors,
                                        const std::string &declName) {
  std::vector<std::string> messages;
  for (const auto &error : errors) {
    if (error.type == LangError::ConstraintFail &&
        error.errorTokens.size() == 4 && error.errorTokens[0] == declName) {
      messages.push_back(error.errorTokens[3]);
    }
  }
  return messages;
}

const char *kTimerProgram =
    "signal T { type: Int default: 0 domain: PlatformTimerDomain }\n"
    "T + 1 >> T;\n";

} // namespace

// A runtime setting a domainSettings gives: the domain starts with that
// value, and the declaration passes the schema
TEST(DomainSettings, RuntimeSettingValue) {
  auto r = resolveDesktop(std::string(kTimerProgram) + R"(
domainSettings TimerSettings {
    domain: PlatformTimerDomain
    options: [
        configurationValue { option: _TimerRate value: 250 }
    ]
}
)",
                          "temp_domainsettings_runtime.stride");
  ASSERT_NE(r.tree, nullptr);
  for (const auto &error : r.errors) {
    ADD_FAILURE() << error.getErrorText();
  }
  const std::string timer = driverDomain(r.plan, "timerThread");
  ASSERT_FALSE(timer.empty());
  ASSERT_EQ(r.plan.runtimeSettings[timer].size(), 2u);
  const auto &setting = r.plan.runtimeSettings[timer][0];
  EXPECT_EQ(setting.name, "_TimerRate");
  EXPECT_TRUE(setting.given);
  EXPECT_DOUBLE_EQ(setting.value, 250.0);
  EXPECT_DOUBLE_EQ(setting.defaultValue, 1000.0);
}

// Without a domainSettings, a setting keeps its default
TEST(DomainSettings, DefaultWhenNotGiven) {
  auto r = resolveDesktop(kTimerProgram, "temp_domainsettings_default.stride");
  ASSERT_NE(r.tree, nullptr);
  const std::string timer = driverDomain(r.plan, "timerThread");
  ASSERT_EQ(r.plan.runtimeSettings[timer].size(), 2u);
  EXPECT_FALSE(r.plan.runtimeSettings[timer][0].given);
  EXPECT_DOUBLE_EQ(r.plan.runtimeSettings[timer][0].value, 1000.0);
}

// A setting fixed when the program is built: its constant takes the value
const char *kAudioProgram =
    "signal A { default: 0.0 domain: PlatformAudioBlockDomain }\n"
    "A + 1.0 >> A;\n";

TEST(DomainSettings, BuildTimeSettingValue) {
  auto r = resolveDesktop(std::string(kAudioProgram) + R"(
domainSettings AudioSettings {
    domain: PlatformAudioBlockDomain
    options: [
        configurationValue { option: _AudioBlockSize value: 128 },
        configurationValue { option: _AudioBufferSize value: 512 }
    ]
}
)",
                          "temp_domainsettings_build.stride");
  ASSERT_NE(r.tree, nullptr);
  for (const auto &error : r.errors) {
    ADD_FAILURE() << error.getErrorText();
  }
  auto constant = ASTQuery::findDeclarationByName("_AudioBlockSize", {}, r.tree);
  ASSERT_NE(constant, nullptr);
  auto value = constant->getPropertyValue("value");
  ASSERT_NE(value, nullptr);
  ASSERT_EQ(value->getNodeType(), AST::Int);
  EXPECT_EQ(std::static_pointer_cast<ValueNode>(value)->getIntValue(), 128);

  // _AudioBufferSize is a runtime setting: the domain starts with it
  const std::string audio = driverDomain(r.plan, "rtaudio");
  ASSERT_FALSE(audio.empty());
  bool found = false;
  for (const auto &setting : r.plan.runtimeSettings[audio]) {
    if (setting.name == "_AudioBufferSize") {
      found = true;
      EXPECT_TRUE(setting.given);
      EXPECT_DOUBLE_EQ(setting.value, 512.0);
    }
  }
  EXPECT_TRUE(found);
}

// Each kind of mistake is reported at the domainSettings, saying what is
// allowed
TEST(DomainSettings, Errors) {
  auto r = resolveDesktop(std::string(kTimerProgram) + R"(
domainSettings NotItsSetting {
    domain: PlatformTimerDomain
    options: [
        configurationValue { option: _AudioBufferSize value: 512 }
    ]
}
domainSettings OutOfRange {
    domain: PlatformTimerDomain
    options: [
        configurationValue { option: _TimerRate value: 0 }
    ]
}
domainSettings NotAllowed {
    domain: PlatformAudioBlockDomain
    options: [
        configurationValue { option: _AudioBlockSize value: 100 }
    ]
}
)",
                          "temp_domainsettings_errors.stride");
  ASSERT_NE(r.tree, nullptr);

  auto notItsSetting = settingsErrors(r.errors, "NotItsSetting");
  ASSERT_EQ(notItsSetting.size(), 1u);
  EXPECT_NE(notItsSetting[0].find("'_AudioBufferSize' is not a setting of"),
            std::string::npos)
      << notItsSetting[0];
  EXPECT_NE(notItsSetting[0].find("Its settings: _TimerRate"),
            std::string::npos)
      << notItsSetting[0];

  auto outOfRange = settingsErrors(r.errors, "OutOfRange");
  ASSERT_EQ(outOfRange.size(), 1u);
  EXPECT_NE(outOfRange[0].find("'_TimerRate' cannot be 0"), std::string::npos)
      << outOfRange[0];

  // Nothing runs in the audio domain, so its settings are not used
  auto notAllowed = settingsErrors(r.errors, "NotAllowed");
  ASSERT_EQ(notAllowed.size(), 1u);
  EXPECT_NE(notAllowed[0].find("Nothing runs in"), std::string::npos)
      << notAllowed[0];

}

// Only options are listed: not another entity, nor a setting itself, and the
// base type gives no value
TEST(DomainSettings, ItemMustBeAnOption) {
  auto r = resolveDesktop(std::string(kTimerProgram) + R"(
domainSettings NotAnOption {
    domain: PlatformTimerDomain
    options: [ T ]
}
domainSettings FlagListed {
    domain: PlatformTimerDomain
    options: [ _FlushDenormals ]
}
domainSettings RateListed {
    domain: PlatformTimerDomain
    options: [ _TimerRate ]
}
domainSettings NotASetting {
    domain: PlatformTimerDomain
    options: [ configurationValue { option: T value: 1 } ]
}
domainSettings NoValue {
    domain: PlatformTimerDomain
    options: [ configurationOption { option: _TimerRate } ]
}
)",
                          "temp_domainsettings_notasetting.stride");
  ASSERT_NE(r.tree, nullptr);
  const std::pair<const char *, const char *> expected[] = {
      {"NotAnOption", "'T' is not an option"},
      {"FlagListed", "'_FlushDenormals' is a setting, not an option. Give it "
                     "with FlushDenormals, or configurationFlag { option: "
                     "_FlushDenormals }"},
      {"RateListed", "'_TimerRate' is a setting, not an option. Give it with "
                     "configurationValue { option: _TimerRate"},
      {"NotASetting", "'T' is not a setting"},
      {"NoValue", "A configurationOption gives '_TimerRate' no value"}};
  for (const auto &[name, message] : expected) {
    auto messages = settingsErrors(r.errors, name);
    ASSERT_EQ(messages.size(), 1u) << name;
    EXPECT_NE(messages[0].find(message), std::string::npos) << messages[0];
  }
}

// A setting listed by itself: the options the program declares for it are
// suggested, whatever they are called
TEST(DomainSettings, SuggestsDeclaredOptions) {
  auto r = resolveDesktop(std::string(kTimerProgram) + R"(
configurationValue SlowTimer { option: _TimerRate value: 100 }
configurationValue FastTimer { option: _TimerRate value: 2000 }
domainSettings RateListed {
    domain: PlatformTimerDomain
    options: [ _TimerRate ]
}
)",
                          "temp_domainsettings_suggest.stride");
  ASSERT_NE(r.tree, nullptr);
  auto messages = settingsErrors(r.errors, "RateListed");
  ASSERT_EQ(messages.size(), 1u);
  EXPECT_NE(messages[0].find("Give it with SlowTimer, FastTimer, or "
                             "configurationValue { option: _TimerRate"),
            std::string::npos)
      << messages[0];
}

// An option can be declared once, named, and listed by name
TEST(DomainSettings, NamedOption) {
  auto r = resolveDesktop(std::string(kTimerProgram) + R"(
configurationValue FastTimer {
    option: _TimerRate
    value: 2000
}
domainSettings TimerSettings {
    domain: PlatformTimerDomain
    options: [ FastTimer ]
}
)",
                          "temp_domainsettings_named.stride");
  ASSERT_NE(r.tree, nullptr);
  for (const auto &error : r.errors) {
    ADD_FAILURE() << error.getErrorText();
  }
  bool found = false;
  for (const auto &setting :
       r.plan.runtimeSettings[driverDomain(r.plan, "timerThread")]) {
    if (setting.name == "_TimerRate") {
      found = true;
      EXPECT_TRUE(setting.given);
      EXPECT_DOUBLE_EQ(setting.value, 2000.0);
    }
  }
  EXPECT_TRUE(found);
}

// Settings for a domain do not make it run: no driver or native library
// for a domain only a domainSettings names
TEST(DomainSettings, DoNotActivateTheDomain) {
  auto r = resolveDesktop(std::string(kTimerProgram) + R"(
domainSettings AudioSettings {
    domain: PlatformAudioBlockDomain
    options: [
        configurationValue { option: _AudioBufferSize value: 512 }
    ]
}
)",
                          "temp_domainsettings_inactive.stride");
  ASSERT_NE(r.tree, nullptr);
  EXPECT_TRUE(driverDomain(r.plan, "rtaudio").empty());
  EXPECT_TRUE(r.plan.nativeDependencies.empty());
  auto messages = settingsErrors(r.errors, "AudioSettings");
  ASSERT_EQ(messages.size(), 1u);
  EXPECT_NE(messages[0].find("Nothing runs in"), std::string::npos)
      << messages[0];
}

TEST(DomainSettings, ValueNotInPossibleValues) {
  auto r = resolveDesktop(std::string(kAudioProgram) + R"(
domainSettings AudioSettings {
    domain: PlatformAudioBlockDomain
    options: [
        configurationValue { option: _AudioBlockSize value: 100 }
    ]
}
)",
                          "temp_domainsettings_possible.stride");
  ASSERT_NE(r.tree, nullptr);
  auto messages = settingsErrors(r.errors, "AudioSettings");
  ASSERT_EQ(messages.size(), 1u);
  EXPECT_NE(messages[0].find("'_AudioBlockSize' cannot be 100. It can be: 16, "
                             "32, 64, 128, 256, 512, 1024"),
            std::string::npos)
      << messages[0];
}

TEST(DomainSettings, GivenTwice) {
  auto r = resolveDesktop(std::string(kTimerProgram) + R"(
domainSettings First {
    domain: PlatformTimerDomain
    options: [
        configurationValue { option: _TimerRate value: 250 }
    ]
}
domainSettings Second {
    domain: PlatformTimerDomain
    options: [
        configurationValue { option: _TimerRate value: 500 }
    ]
}
)",
                          "temp_domainsettings_twice.stride");
  ASSERT_NE(r.tree, nullptr);
  auto messages = settingsErrors(r.errors, "Second");
  ASSERT_EQ(messages.size(), 1u);
  EXPECT_NE(messages[0].find("is given more than once"), std::string::npos)
      << messages[0];
}

// The audio domain shares its block domain's resources, so the device's
// settings can be given for either (the example in doc/desktop.md)
TEST(DomainSettings, AudioDomainHasTheDeviceSettings) {
  auto r = resolveDesktop(R"(
signal A { default: 0.0 domain: PlatformAudioDomain }
A + 1.0 >> A;

domainSettings AudioSettings {
    domain: PlatformAudioDomain
    options: [
        configurationValue { option: _AudioBufferSize value: 512 },
        configurationValue { option: _AudioBlockSize value: 128 }
    ]
}
)",
                          "temp_domainsettings_audio.stride");
  ASSERT_NE(r.tree, nullptr);
  for (const auto &error : r.errors) {
    ADD_FAILURE() << error.getErrorText();
  }
  auto constant = ASTQuery::findDeclarationByName("_AudioBlockSize", {}, r.tree);
  ASSERT_NE(constant, nullptr);
  auto value = constant->getPropertyValue("value");
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(std::static_pointer_cast<ValueNode>(value)->getIntValue(), 128);
}

// _FlushDenormals is a setting of every domain that has a thread of its own
// (the loop, timer and audio domains), and takes on or off
TEST(DomainSettings, FlushDenormals) {
  auto r = resolveDesktop(R"(
signal L { type: Int default: 0 domain: PlatformLoopDomain }
L + 1 >> L;
signal T { type: Int default: 0 domain: PlatformTimerDomain }
T + 1 >> T;
signal A { default: 0.0 domain: PlatformAudioDomain }
A + 1.0 >> A;

domainSettings LoopSettings {
    domain: PlatformLoopDomain
    options: [ FlushDenormals ]
}
domainSettings AudioSettings {
    domain: PlatformAudioDomain
    options: [
        configurationSwitch { option: _FlushDenormals value: on }
    ]
}
)",
                          "temp_domainsettings_flush.stride");
  ASSERT_NE(r.tree, nullptr);
  for (const auto &error : r.errors) {
    ADD_FAILURE() << error.getErrorText();
  }
  auto flushOf = [&](const std::string &driver) -> const ResourcePlan::RuntimeSetting * {
    for (const auto &setting : r.plan.runtimeSettings[driverDomain(r.plan, driver)]) {
      if (setting.name == "_FlushDenormals") {
        return &setting;
      }
    }
    return nullptr;
  };
  for (const char *driver : {"mainLoop", "timerThread", "rtaudio"}) {
    ASSERT_NE(flushOf(driver), nullptr) << driver;
  }
  EXPECT_TRUE(flushOf("mainLoop")->given);
  EXPECT_DOUBLE_EQ(flushOf("mainLoop")->value, 1.0);
  EXPECT_FALSE(flushOf("timerThread")->given);
  EXPECT_DOUBLE_EQ(flushOf("timerThread")->value, 0.0);
  // The audio domain's setting is its block domain's, whose driver runs it
  auto audio = r.plan.runtimeSettings.find("DesktopAudioDomain");
  ASSERT_NE(audio, r.plan.runtimeSettings.end());
  bool given = false;
  for (const auto &setting : audio->second) {
    given = given || (setting.name == "_FlushDenormals" && setting.given &&
                      setting.value == 1.0);
  }
  EXPECT_TRUE(given);
}

// The type fixes that a platformFlag is a switch that can change at run time
TEST(DomainSettings, FlagTypeIsFixed) {
  auto r = resolveDesktop(std::string(kTimerProgram) + R"(
platformFlag _BuildFlag { name: "Build flag" runtime: off }
)",
                          "temp_domainsettings_flagtype.stride");
  ASSERT_NE(r.tree, nullptr);
  auto messages = settingsErrors(r.errors, "_BuildFlag");
  ASSERT_EQ(messages.size(), 1u);
  EXPECT_NE(messages[0].find("always a Switch with runtime: on"),
            std::string::npos)
      << messages[0];
}

// Each kind of setting takes its kind of option
TEST(DomainSettings, OptionMustFitTheSetting) {
  auto r = resolveDesktop(std::string(kTimerProgram) + kAudioProgram + R"(
domainSettings FlushAsNumber {
    domain: PlatformTimerDomain
    options: [
        configurationValue { option: _FlushDenormals value: 1 }
    ]
}
domainSettings RateAsFlag {
    domain: PlatformTimerDomain
    options: [ configurationFlag { option: _TimerRate } ]
}
domainSettings SizeAsSwitch {
    domain: PlatformAudioBlockDomain
    options: [ configurationSwitch { option: _AudioBufferSize value: on } ]
}
)",
                          "temp_domainsettings_switch.stride");
  ASSERT_NE(r.tree, nullptr);
  auto flush = settingsErrors(r.errors, "FlushAsNumber");
  ASSERT_EQ(flush.size(), 1u);
  EXPECT_NE(flush[0].find("'_FlushDenormals' is on or off. Give it with "
                          "configurationFlag"),
            std::string::npos)
      << flush[0];
  auto flag = settingsErrors(r.errors, "RateAsFlag");
  ASSERT_EQ(flag.size(), 1u);
  EXPECT_NE(flag[0].find("'_TimerRate' is not a platformFlag. Give it with "
                         "configurationValue"),
            std::string::npos)
      << flag[0];
  auto rate = settingsErrors(r.errors, "SizeAsSwitch");
  ASSERT_EQ(rate.size(), 1u);
  EXPECT_NE(rate[0].find("'_AudioBufferSize' takes a number. Give it with "
                         "configurationValue"),
            std::string::npos)
      << rate[0];
}

namespace {

// A domain only a host steps, and a domain that runs inside the timer
const char *kTestDomains = R"(
_domainDefinition HostDom {
    framework: _DesktopFramework
    rate: 1000
    substitutions: []
    domainIncludes: []
    inputs: [ signal HostIn { domain: HostDom type: Real } ]
    outputs: [ signal HostOut { domain: HostDom type: Real } ]
    domainFunctionCode: ''
}
HostIn * 0.5 >> HostOut;

_domainDefinition InTimerDom {
    framework: _DesktopFramework
    parentDomain: PlatformTimerDomain
    substitutions: []
    domainIncludes: []
    inputs: [ signal InTimerIn { domain: InTimerDom type: Real } ]
    outputs: [ signal InTimerOut { domain: InTimerDom type: Real } ]
    domainFunctionCode: ''
}
InTimerIn * 0.5 >> InTimerOut;
)";

} // namespace

// A domainSettings whose domain is a test gives the settings of the
// resources its target holds, those of the domains it runs inside, and those
// of the resources the test requires; it changes nothing the domains start
// with
TEST(DomainSettings, ForATest) {
  auto r = resolveDesktop(std::string(kTimerProgram) + kTestDomains + R"(
functionTest HostTest {
    target: HostDom
    requiresResources: [_MainThread]
    prepare: []
    validate: []
}
functionTest InTimerTest {
    target: InTimerDom
    prepare: []
    validate: []
}
functionTest PlainTest {
    target: HostDom
    prepare: []
    validate: []
}
domainSettings HostTestSettings {
    domain: HostTest
    options: [ FlushDenormals ]
}
domainSettings InTimerTestSettings {
    domain: InTimerTest
    options: [
        configurationSwitch { option: _FlushDenormals value: off },
        configurationValue { option: _TimerRate value: 500 }
    ]
}
)",
                          "temp_domainsettings_test.stride");
  ASSERT_NE(r.tree, nullptr);
  for (const auto &error : r.errors) {
    ADD_FAILURE() << error.getErrorText();
  }
  auto plain = r.plan.testSettings.find("PlainTest");
  ASSERT_NE(plain, r.plan.testSettings.end());
  EXPECT_TRUE(plain->second.values.empty());

  auto host = r.plan.testSettings.find("HostTest");
  ASSERT_NE(host, r.plan.testSettings.end());
  EXPECT_EQ(host->second.domain, "HostDom");
  ASSERT_EQ(host->second.resources.size(), 1u);
  EXPECT_EQ(host->second.resources[0].first, "_MainThread");
  EXPECT_NE(std::find(host->second.settings.begin(),
                      host->second.settings.end(), "_FlushDenormals"),
            host->second.settings.end());
  ASSERT_EQ(host->second.values.size(), 1u);
  EXPECT_EQ(host->second.values[0].first, "_FlushDenormals");
  EXPECT_DOUBLE_EQ(host->second.values[0].second, 1.0);

  // The timer's settings reach the domain that runs inside it
  auto inTimer = r.plan.testSettings.find("InTimerTest");
  ASSERT_NE(inTimer, r.plan.testSettings.end());
  EXPECT_TRUE(inTimer->second.resources.empty());
  ASSERT_EQ(inTimer->second.values.size(), 2u);
  EXPECT_EQ(inTimer->second.values[0].first, "_FlushDenormals");
  EXPECT_DOUBLE_EQ(inTimer->second.values[0].second, 0.0);
  EXPECT_EQ(inTimer->second.values[1].first, "_TimerRate");
  EXPECT_DOUBLE_EQ(inTimer->second.values[1].second, 500.0);

  // Neither the domains nor their drivers start with the tests' values
  for (const auto &[domain, settings] : r.plan.runtimeSettings) {
    for (const auto &setting : settings) {
      EXPECT_FALSE(setting.given) << domain << " " << setting.name;
    }
  }
  // Nor does a resource a test requires come into the build
  EXPECT_FALSE(r.plan.activeResources.count("_MainThread"));
}

// Each kind of mistake in a test's settings is reported, saying what is
// allowed
TEST(DomainSettings, ForATestErrors) {
  auto r = resolveDesktop(std::string(kTimerProgram) + kAudioProgram +
                              kTestDomains + R"(
functionTest NoSetting {
    target: HostDom
    prepare: []
    validate: []
}
functionTest NotAResource {
    target: HostDom
    requiresResources: [T]
    prepare: []
    validate: []
}
functionTest BuildTime {
    target: PlatformAudioBlockDomain
    prepare: []
    validate: []
}
domainSettings NoSettingSettings {
    domain: NoSetting
    options: [ FlushDenormals ]
}
domainSettings BuildTimeSettings {
    domain: BuildTime
    options: [
        configurationValue { option: _AudioBlockSize value: 128 }
    ]
}
)",
                          "temp_domainsettings_test_errors.stride");
  ASSERT_NE(r.tree, nullptr);

  auto noSetting = settingsErrors(r.errors, "NoSettingSettings");
  ASSERT_EQ(noSetting.size(), 1u);
  EXPECT_NE(noSetting[0].find("'_FlushDenormals' is not a setting of "
                              "'NoSetting'. Its settings: none. The test can "
                              "require a resource that has it"),
            std::string::npos)
      << noSetting[0];

  auto notAResource = settingsErrors(r.errors, "NotAResource");
  ASSERT_EQ(notAResource.size(), 1u);
  EXPECT_NE(notAResource[0].find("'T' is not a resource"), std::string::npos)
      << notAResource[0];

  auto buildTime = settingsErrors(r.errors, "BuildTimeSettings");
  ASSERT_EQ(buildTime.size(), 1u);
  EXPECT_NE(buildTime[0].find("is fixed when the program is built, so a test "
                              "cannot change it"),
            std::string::npos)
      << buildTime[0];
}

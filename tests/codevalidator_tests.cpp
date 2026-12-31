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

#include <algorithm>
#include <chrono>
#include <fstream>
#include <map>
#include <memory>
#include "gtest/gtest.h"

#include "stride/stridegen/codeanalysis.hpp"
#include "stride/stridegen/coderesolver.hpp"
#include "stride/stridegen/codevalidator.hpp"
#include "stride/parser/platformnode.h"
#include "stride/utils/astfunctions.h"
#include "stride/utils/astquery.h"

using namespace strd;

TEST(CodeValidator, ValidTree) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree =
      AST::parseFile(TESTS_SOURCE_DIR "resolver/block_persistence.stride");
  ASSERT_TRUE(tree != nullptr);
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();

  CodeValidator validator(tree);
  EXPECT_TRUE(validator.isValid());
  EXPECT_EQ(validator.getErrors().size(), 0);
  for (auto &error : validator.getErrors()) {
    ADD_FAILURE() << error.getErrorText();
  }
}

TEST(CodeValidator, InvalidStreamSizes) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree =
      AST::parseFile(TESTS_SOURCE_DIR "validator/invalid_sizes.stride");
  ASSERT_TRUE(tree != nullptr);
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();

  CodeValidator validator(tree);
  EXPECT_FALSE(validator.isValid());

  auto errors = validator.getErrors();
  EXPECT_GT(errors.size(), 0);
  // Look for stream size mismatch error
  bool foundSizeError = false;
  for (const auto &err : errors) {
    if (err.type == LangError::StreamMemberSizeMismatch) {
      foundSizeError = true;
      break;
    }
  }
  EXPECT_TRUE(foundSizeError);
}

TEST(CodeValidator, ShadowedSymbolInReactionOrLoop) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree =
      AST::parseFile(TESTS_SOURCE_DIR "validator/shadowed_symbol.stride");
  ASSERT_TRUE(tree != nullptr);
  // The system brings in the library types that make reactions and loops
  // code generators and domain members.
  tree->addChild(
      std::make_shared<SystemNode>("Desktop", 1, 0, __FILE__, __LINE__));
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();

  CodeValidator validator(tree);
  EXPECT_FALSE(validator.isValid());

  // {shadowing block, owner}
  std::vector<std::pair<std::string, std::string>> shadowed;
  for (auto &err : validator.getErrors()) {
    if (err.type == LangError::ShadowedSymbol) {
      ASSERT_EQ(err.errorTokens.size(), 4u);
      shadowed.push_back({err.errorTokens[0], err.errorTokens[1]});
      EXPECT_FALSE(err.getErrorText().empty());
    }
  }
  std::sort(shadowed.begin(), shadowed.end());
  std::vector<std::pair<std::string, std::string>> expected = {
      {"Count", "ShadowingLoop"}, {"Flag", "ShadowingReaction"}};
  // NotShadowingModule's Level is a module block, which may reuse the name.
  EXPECT_EQ(shadowed, expected);
}

TEST(CodeValidator, DataTypesAndSchemaTypes) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree = AST::parseFile(TESTS_SOURCE_DIR "validator/data_types.stride");
  ASSERT_TRUE(tree != nullptr);
  tree->addChild(
      std::make_shared<SystemNode>("Desktop", 1, 0, __FILE__, __LINE__));
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();

  CodeValidator validator(tree);
  EXPECT_FALSE(validator.isValid());

  std::vector<std::string> invalid;
  for (auto &err : validator.getErrors()) {
    if (err.type == LangError::InvalidDataType) {
      ASSERT_EQ(err.errorTokens.size(), 2u);
      invalid.push_back(err.errorTokens[0]);
      EXPECT_FALSE(err.getErrorText().empty());
    }
  }
  std::sort(invalid.begin(), invalid.end());
  // The library and JIT declarations, and the valid blocks at the top of the
  // file, report nothing.
  std::vector<std::string> expected = {
      "Byte8", "Float16",      "Int12",       "Int32",
      "LoopA", "LoopB",        "NoKind",      "NumbersClass",
      "Real",  "_Hidden",      "_HiddenAlias", "_IntLiteral",
      "_IntLiteral", "_NumericTypes"};
  std::sort(expected.begin(), expected.end());
  EXPECT_EQ(invalid, expected);
  if (invalid != expected) {
    for (auto &err : validator.getErrors()) {
      if (err.type == LangError::InvalidDataType) {
        ADD_FAILURE() << err.getErrorText();
      }
    }
  }
}

TEST(DataTypes, AliasesPromotionAndConversion) {
  // Builtin descriptions apply without a tree
  auto intInfo = DataTypes::resolve("Int");
  EXPECT_EQ(intInfo.canonical, "Int32");
  EXPECT_TRUE(intInfo.isInteger());
  EXPECT_TRUE(intInfo.isSigned);
  auto byteInfo = DataTypes::resolve("UInt8");
  EXPECT_EQ(byteInfo.bits, 8);
  EXPECT_FALSE(byteInfo.isSigned);
  EXPECT_FALSE(DataTypes::resolve("_IntLiteral").valid());
  EXPECT_FALSE(DataTypes::isDataTypeName("_NumericTypes"));

  EXPECT_EQ(DataTypes::promote("Int", "Real"), "Real");
  EXPECT_EQ(DataTypes::promote("Float32", "Float64"), "Float64");
  EXPECT_EQ(DataTypes::promote("Int", "Int32"), "Int");
  EXPECT_EQ(DataTypes::promote("UInt8", "UInt16"), "UInt16");
  EXPECT_EQ(DataTypes::promote("Int", "String"), "");
  // Mixing signed and unsigned gives a signed type that holds both
  EXPECT_EQ(DataTypes::promote("UInt8", "Int16"), "Int16");
  EXPECT_EQ(DataTypes::promote("UInt8", "Int8"), "Int16");
  EXPECT_EQ(DataTypes::promote("Int32", "UInt32"), "Int64");
  EXPECT_EQ(DataTypes::promote("UInt16", "Int8"), "Int32");
  EXPECT_EQ(DataTypes::promote("UInt64", "Int8"), "Int64");
  EXPECT_TRUE(DataTypes::promotionRisk("Int32", "UInt32").empty());
  EXPECT_FALSE(DataTypes::promotionRisk("UInt64", "Int8").empty());
  EXPECT_FALSE(DataTypes::promotionRisk("Int64", "Real").empty());

  EXPECT_TRUE(DataTypes::conversionRisk("Int16", "Int32").empty());
  EXPECT_TRUE(DataTypes::conversionRisk("UInt8", "Int16").empty());
  EXPECT_TRUE(DataTypes::conversionRisk("Int32", "Float64").empty());
  EXPECT_FALSE(DataTypes::conversionRisk("Int32", "Int16").empty());
  EXPECT_FALSE(DataTypes::conversionRisk("Int8", "UInt32").empty());
  EXPECT_FALSE(DataTypes::conversionRisk("UInt32", "Int32").empty());
  EXPECT_FALSE(DataTypes::conversionRisk("Real", "Int").empty());
  EXPECT_FALSE(DataTypes::conversionRisk("Float64", "Float32").empty());
  EXPECT_FALSE(DataTypes::conversionRisk("Int32", "Float32").empty());

  EXPECT_TRUE(DataTypes::implicitlyConvertible("Int", "Real"));
  EXPECT_TRUE(DataTypes::implicitlyConvertible("UInt8", "Int16"));
  EXPECT_TRUE(DataTypes::implicitlyConvertible("Int", "Int32"));
  EXPECT_FALSE(DataTypes::implicitlyConvertible("Real", "Int"));
  EXPECT_FALSE(DataTypes::implicitlyConvertible("Int8", "UInt16"));
  EXPECT_FALSE(DataTypes::implicitlyConvertible("UInt32", "Int32"));
  EXPECT_FALSE(DataTypes::implicitlyConvertible("Switch", "Int"));
}

TEST(CodeValidator, LossyConversions) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree =
      AST::parseFile(TESTS_SOURCE_DIR "validator/lossy_conversions.stride");
  ASSERT_TRUE(tree != nullptr);
  tree->addChild(
      std::make_shared<SystemNode>("Desktop", 1, 0, __FILE__, __LINE__));
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();

  CodeValidator validator(tree);
  // {line, to type}
  std::vector<std::pair<int, std::string>> found;
  for (auto &warning : validator.getWarnings()) {
    EXPECT_EQ(warning.type, LangError::LossyConversion);
    EXPECT_EQ(warning.severity, LangError::Warning);
    ASSERT_EQ(warning.errorTokens.size(), 3u);
    EXPECT_FALSE(warning.errorTokens[2].empty());
    found.push_back({warning.lineNumber, warning.errorTokens[1]});
  }
  std::sort(found.begin(), found.end());
  std::vector<std::pair<int, std::string>> expected = {
      {11, "UInt8"}, {13, "Int"}, {15, "Int64"}, {21, "UInt8"}};
  EXPECT_EQ(found, expected);
  // Warnings don't make the tree invalid
  for (auto &err : validator.getErrors()) {
    EXPECT_NE(err.type, LangError::LossyConversion);
  }
}

TEST(CodeValidator, InvalidBundleAccess) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree =
      AST::parseFile(TESTS_SOURCE_DIR "validator/invalid_bundle.stride");
  ASSERT_TRUE(tree != nullptr);
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();

  CodeValidator validator(tree);
  EXPECT_FALSE(validator.isValid());

  auto errors = validator.getErrors();
  EXPECT_GT(errors.size(), 0u);

  bool foundIndexError = false;
  for (const auto &err : errors) {
    if (err.type == LangError::ArrayIndexOutOfBounds) {
      foundIndexError = true;
      break;
    }
  }
  EXPECT_TRUE(foundIndexError);
}

TEST(CodeValidator, BenchmarkValidation) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree =
      AST::parseFile(TESTS_SOURCE_DIR "resolver/block_persistence.stride");
  ASSERT_TRUE(tree != nullptr);
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();

  auto start = std::chrono::steady_clock::now();
  CodeValidator validator(tree);
  auto end = std::chrono::steady_clock::now();

  EXPECT_TRUE(validator.isValid());
  auto elapsedMs =
      std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();
  std::cout << "[BENCHMARK] CodeValidator runtime: " << elapsedMs << " ms"
            << std::endl;
  // Should validate basic tree in well under 1000ms. Debug builds (no
  // optimization, checked iterators) are much slower, so allow more.
#ifdef NDEBUG
  constexpr long long limitMs = 1000;
#else
  constexpr long long limitMs = 3000;
#endif
  EXPECT_LT(elapsedMs, limitMs);
}

TEST(CodeValidator, IgnoredRateInOneShotDomainWarning) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  std::string code = R"(
_domainDefinition OneShotDom {
    rate: -1
}
signal RatedSig { rate: 100 domain: OneShotDom }
signal OutSig { domain: OneShotDom }
RatedSig >> OutSig;
)";
  std::string tempFile = "temp_validator_oneshot.stride";
  {
    std::ofstream out(tempFile);
    out << code;
  }
  ASTNode tree = AST::parseFile(tempFile.c_str());
  ASSERT_NE(tree, nullptr);
  tree->addChild(
      std::make_shared<SystemNode>("Desktop", 1, 0, __FILE__, __LINE__));
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();

  CodeValidator validator(tree);
  EXPECT_TRUE(validator.isValid());
  EXPECT_EQ(validator.getErrors().size(), 0u);

  bool foundWarning = false;
  for (const auto &w : validator.getWarnings()) {
    if (w.type == LangError::IgnoredRateInOneShotDomain) {
      foundWarning = true;
      EXPECT_EQ(w.severity, LangError::Warning);
      ASSERT_GE(w.errorTokens.size(), 1u);
      EXPECT_EQ(w.errorTokens[0], "RatedSig");
    }
  }
  EXPECT_TRUE(foundWarning);
}

TEST(CodeValidator, InvalidZeroRateError) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  std::string code = R"(
_domainDefinition RateDom {
    rate: 100
}
signal ZeroRateSig { rate: 0 domain: RateDom }
)";
  std::string tempFile = "temp_validator_zerorate.stride";
  {
    std::ofstream out(tempFile);
    out << code;
  }
  ASTNode tree = AST::parseFile(tempFile.c_str());
  ASSERT_NE(tree, nullptr);
  tree->addChild(
      std::make_shared<SystemNode>("Desktop", 1, 0, __FILE__, __LINE__));
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();

  CodeValidator validator(tree);
  EXPECT_FALSE(validator.isValid());

  bool foundError = false;
  for (const auto &err : validator.getErrors()) {
    if (err.type == LangError::UnresolvedRate) {
      foundError = true;
      break;
    }
  }
  EXPECT_TRUE(foundError);
}

TEST(CodeValidator, RateAdapterPropagatesPortRatesAndWarnsOnScalarToArray) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  std::string code = R"(
_domainDefinition AudioDom {
    rate: 48000
}
signal Out { rate: 48000 domain: AudioDom }
signal Arr[8] { domain: AudioDom }
1.0 >> RateAdapter(rate: 12000) >> Out;
0.0 >> Cos() >> Arr;
)";
  std::string tempFile = "temp_validator_rateadapter.stride";
  {
    std::ofstream out(tempFile);
    out << code;
  }
  ASTNode tree = AST::parseFile(tempFile.c_str());
  ASSERT_NE(tree, nullptr);
  tree->addChild(
      std::make_shared<SystemNode>("Desktop", 1, 0, __FILE__, __LINE__));
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();

  CodeValidator validator(tree);
  EXPECT_TRUE(validator.isValid());

  for (const auto &err : validator.getErrors()) {
    ADD_FAILURE() << err.getErrorText();
  }
  bool foundScalarToArrayWarning = false;
  for (const auto &w : validator.getWarnings()) {
    if (w.type == LangError::ScalarCallToArray) {
      foundScalarToArrayWarning = true;
      EXPECT_EQ(w.severity, LangError::Warning);
    }
  }
  EXPECT_TRUE(foundScalarToArrayWarning);
  std::remove(tempFile.c_str());
}

// A typeClass of constants is an enumeration: a schema property typed with it
// accepts its members, qualified by their package when they come from one,
// and rejects any other constant.
TEST(CodeValidator, EnumConstantGroups) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree =
      AST::parseFile(TESTS_SOURCE_DIR "validator/enum_constants.stride");
  ASSERT_TRUE(tree != nullptr);
  tree->addChild(
      std::make_shared<SystemNode>("Desktop", 1, 0, __FILE__, __LINE__));
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();

  CodeValidator validator(tree);
  std::map<int, std::vector<std::string>> errorsByLine;
  for (auto &err : validator.getErrors()) {
    if (err.filename.find("enum_constants.stride") != std::string::npos) {
      errorsByLine[err.lineNumber].push_back(err.getErrorText());
    }
  }
  // _Mixed (line 13), BadGroup (29) and BadStray (32). _Colors, GoodLocal
  // and GoodQualified are valid.
  std::vector<int> lines;
  for (const auto &[line, texts] : errorsByLine) {
    lines.push_back(line);
  }
  EXPECT_EQ(lines, (std::vector<int>{13, 29, 32}));
  // The message names the constant that was given.
  ASSERT_EQ(errorsByLine[29].size(), 1u);
  EXPECT_NE(errorsByLine[29][0].find("PinOutput"), std::string::npos)
      << errorsByLine[29][0];
  for (const auto &[line, texts] : errorsByLine) {
    for (const auto &t : texts) {
      std::cout << "  validator: " << t << std::endl;
    }
  }
}

TEST(CodeValidator, IsrDomainRejectsMissingResources) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  std::string code = R"(
use AVR version 1.0 on ArduinoUno

signal TickCount { type: Int domain: AvrTimer1IsrDomain default: 0 }
TickCount + 1 >> TickCount;
0.01 >> Sleep(domain: AvrTimer1IsrDomain);
"isr" >> PrintLn();
)";
  std::string tempFile = "temp_validator_isr_missing_res.stride";
  {
    std::ofstream out(tempFile);
    out << code;
  }
  ASTNode tree = AST::parseFile(tempFile.c_str());
  ASSERT_NE(tree, nullptr);
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();

  CodeValidator validator(tree);
  EXPECT_FALSE(validator.isValid());

  // The interrupt domain has no sleepModule, and nothing else can suspend it
  bool foundSleepError = false;
  for (const auto &err : validator.getErrors()) {
    if (err.type == LangError::MissingDomainResource &&
        err.errorTokens.size() >= 3) {
      if (err.errorTokens[0] == "Sleep" &&
          err.errorTokens[1] == "sleepModule" &&
          err.errorTokens[2] == "AvrTimer1IsrDomain") {
        foundSleepError = true;
      }
    }
  }
  EXPECT_TRUE(foundSleepError);
  std::remove(tempFile.c_str());
}

namespace {
std::vector<LangError> resourceUseErrors(const std::string &code,
                                         const std::string &tempFile) {
  {
    std::ofstream out(tempFile);
    out << code;
  }
  ASTNode tree = AST::parseFile(tempFile.c_str());
  std::remove(tempFile.c_str());
  if (!tree) {
    ADD_FAILURE() << "parse failed";
    return {};
  }
  ASTFunctions::preprocess(tree);
  CodeResolver resolver(tree, ASTFunctions::getDefaultStrideRoot());
  resolver.process();
  CodeValidator validator(tree);
  return validator.getErrors();
}
} // namespace

// Text and raw bytes sent on one serial port corrupt each other: the
// framework's text resource lists the byte resource in `excludes`
TEST(CodeValidator, SerialTextAndBytesConflict) {
  auto errors = resourceUseErrors(R"(
use AVR version 1.0 on ArduinoUno

signal Byte { type: UInt8 domain: AvrLoopDomain default: 65 }
"hello" >> PrintLn();
Byte >> __AvrSerialWriteByte();
)",
                                  "temp_validator_serial_conflict.stride");
  int conflicts = 0;
  for (const auto &err : errors) {
    if (err.type == LangError::ConflictingResourceUse) {
      ++conflicts;
      ASSERT_EQ(err.errorTokens.size(), 5u);
      // Reported at the later use, naming the earlier one
      EXPECT_EQ(err.errorTokens[0], "__AvrSerialWriteByte");
      EXPECT_EQ(err.errorTokens[1], "_AvrSerialBytes");
      EXPECT_EQ(err.errorTokens[2], "_AvrSerialText");
      EXPECT_EQ(err.errorTokens[3], "PrintLn");
      EXPECT_EQ(err.lineNumber, 6);
    }
  }
  EXPECT_EQ(conflicts, 1);
}

// Receiving bytes goes with either way of sending, and each way of sending
// is fine alone
TEST(CodeValidator, SerialUsesThatDoNotConflict) {
  const char *programs[] = {
      R"(
use AVR version 1.0 on ArduinoUno

signal Received { type: Int domain: AvrLoopDomain default: 0 }
"hello" >> PrintLn();
__AvrSerialReadByte() >> Received;
)",
      R"(
use AVR version 1.0 on ArduinoUno

signal Byte { type: UInt8 domain: AvrLoopDomain default: 65 }
signal Received { type: Int domain: AvrLoopDomain default: 0 }
Byte >> __AvrSerialWriteByte();
__AvrSerialReadByte() >> Received;
)"};
  for (const char *program : programs) {
    for (const auto &err :
         resourceUseErrors(program, "temp_validator_serial_ok.stride")) {
      EXPECT_NE(err.type, LangError::ConflictingResourceUse)
          << err.getErrorText();
      EXPECT_NE(err.type, LangError::MissingDomainResource)
          << err.getErrorText();
    }
  }
}

TEST(CodeValidator, IsrDomainSelectsPoly5WithFastPolicyAndRejectsSinWithoutPolicy) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  // 1. AvrTimer1IsrDomain has qualityPolicy: QualityPolicy::Fast -> Sin()
  // resolves to Sin@Poly5 (pure polynomial, no _AvrMathLib required) -> valid!
  {
    std::string validCode = R"(
use AVR version 1.0 on ArduinoUno

signal Angle { type: Real domain: AvrTimer1IsrDomain default: 0.5 }
signal FastOut { type: Real domain: AvrTimer1IsrDomain default: 0.0 }
Angle >> Sin() >> FastOut;
)";
    std::string tempFile = "temp_validator_isr_fast_sin.stride";
    {
      std::ofstream out(tempFile);
      out << validCode;
    }
    ASTNode tree = AST::parseFile(tempFile.c_str());
    ASSERT_NE(tree, nullptr);

    CodeResolver resolver(tree, strideroot);
    resolver.process();

    CodeValidator validator(tree);
    EXPECT_TRUE(validator.isValid());
    for (const auto &err : validator.getErrors()) {
      ADD_FAILURE() << err.getErrorText();
    }
    std::remove(tempFile.c_str());
  }

  // 2. CustomIsrDomain without qualityPolicy: Sin() resolves to Sin -> __Sin
  // (requires _AvrMathLib) -> must NOT silently fall back, emits MissingDomainResource!
  {
    std::string invalidCode = R"(
use AVR version 1.0 on ArduinoUno

_domainDefinition CustomIsrDomain {
    framework: _AvrFramework
    parentDomain: RootDomain
    requiresResources: [_RootContext, _AvrProcessor, _AvrFlashMemory, _AvrSram, _AvrGpio]
    rate: 4000
    execution: ExecutionInterrupt
}

signal Angle { type: Real domain: CustomIsrDomain default: 0.5 }
signal Out { type: Real domain: CustomIsrDomain default: 0.0 }
Angle >> Sin() >> Out;
)";
    std::string tempFile = "temp_validator_isr_no_policy_sin.stride";
    {
      std::ofstream out(tempFile);
      out << invalidCode;
    }
    ASTNode tree = AST::parseFile(tempFile.c_str());
    ASSERT_NE(tree, nullptr);

    CodeResolver resolver(tree, strideroot);
    resolver.process();

    CodeValidator validator(tree);
    EXPECT_FALSE(validator.isValid());
    bool foundMathLibError = false;
    for (const auto &err : validator.getErrors()) {
      if (err.type == LangError::MissingDomainResource &&
          err.errorTokens.size() >= 3 &&
          err.errorTokens[0] == "Sin" &&
          err.errorTokens[1] == "_AvrMathLib" &&
          err.errorTokens[2] == "CustomIsrDomain") {
        foundMathLibError = true;
      }
    }
    EXPECT_TRUE(foundMathLibError);
    std::remove(tempFile.c_str());
  }
}

// The Desktop timer domain runs on a thread of its own: the loop can read a
// number it writes, not an array
TEST(CodeValidator, ArraysAreNotReadAcrossThreads) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  std::string code = R"(
use Desktop version 1.0

signal Level { type: Real default: 0.0 domain: PlatformTimerDomain }
signal Levels[4] { type: Real default: 0.0 domain: PlatformTimerDomain }
signal Seen { type: Real default: 0.0 domain: PlatformLoopDomain }
signal SeenAll[4] { type: Real default: 0.0 domain: PlatformLoopDomain }
Level + 1.0 >> Level;
Levels + 1.0 >> Levels;
Level >> Seen;
Levels >> SeenAll;
)";
  std::string tempFile = "temp_validator_threads.stride";
  {
    std::ofstream out(tempFile);
    out << code;
  }
  ASTNode tree = AST::parseFile(tempFile.c_str());
  ASSERT_NE(tree, nullptr);
  ASTFunctions::preprocess(tree);
  CodeResolver resolver(tree, strideroot);
  resolver.process();

  CodeValidator validator(tree);
  std::vector<std::string> arrays;
  for (const auto &err : validator.getErrors()) {
    if (err.type == LangError::ConstraintFail && err.errorTokens.size() > 3 &&
        err.errorTokens[3].find("different threads") != std::string::npos) {
      arrays.push_back(err.errorTokens[0]);
    }
  }
  ASSERT_EQ(arrays.size(), 1u);
  EXPECT_EQ(arrays[0], "Levels");
  std::remove(tempFile.c_str());
}

// The Desktop audio domain's rate is a runtime setting: a subdomain cannot
// tick at a fixed ratio to it
TEST(CodeValidator, NoRateDividedSubdomainsOfRuntimeRateDomains) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  std::string code = R"(
use Desktop version 1.0

_domainDefinition ControlDom {
    framework: _DesktopFramework
    parentDomain: DesktopAudioDomain
    rate: 1000
    domainFunctionCode: ''
}

signal Fast { type: Real default: 0.0 domain: PlatformAudioDomain }
signal Slow { type: Real default: 0.0 domain: ControlDom }
Fast + 1.0 >> Fast;
Slow + 1.0 >> Slow;
)";
  std::string tempFile = "temp_validator_runtime_rate.stride";
  {
    std::ofstream out(tempFile);
    out << code;
  }
  ASTNode tree = AST::parseFile(tempFile.c_str());
  ASSERT_NE(tree, nullptr);
  ASTFunctions::preprocess(tree);
  CodeResolver resolver(tree, strideroot);
  resolver.process();

  CodeValidator validator(tree);
  bool found = false;
  for (const auto &err : validator.getErrors()) {
    if (err.type == LangError::ConstraintFail && err.errorTokens.size() > 3 &&
        err.errorTokens[0] == "ControlDom" &&
        err.errorTokens[3].find("_AudioDeviceRate") != std::string::npos) {
      found = true;
    }
  }
  EXPECT_TRUE(found);
  std::remove(tempFile.c_str());
}

TEST(CodeValidator, ExclusiveResourceAndMaxInstancesEnforcement) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  std::string code = R"(
resource _ExclusiveHwTimer {
    exclusive: on
}

resource _LimitedDmaChannel {
    exclusive: off
    maxInstances: 1
}

_domainDefinition DomA {
    framework: _DesktopFramework
    requiresResources: [_ExclusiveHwTimer, _LimitedDmaChannel]
    rate: 1000
}

_domainDefinition DomB {
    framework: _DesktopFramework
    requiresResources: [_ExclusiveHwTimer, _LimitedDmaChannel]
    rate: 2000
}

signal A { domain: DomA default: 0.0 }
signal B { domain: DomB default: 0.0 }
A + 1.0 >> A;
B + 1.0 >> B;
)";
  std::string tempFile = "temp_validator_exclusive_res.stride";
  {
    std::ofstream out(tempFile);
    out << code;
  }
  ASTNode tree = AST::parseFile(tempFile.c_str());
  ASSERT_NE(tree, nullptr);
  tree->addChild(
      std::make_shared<SystemNode>("Desktop", 1, 0, __FILE__, __LINE__));
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();

  CodeValidator validator(tree);
  EXPECT_FALSE(validator.isValid());

  bool foundExclusiveConflict = false;
  bool foundLimitExceeded = false;
  for (const auto &err : validator.getErrors()) {
    if (err.type == LangError::ExclusiveResourceConflict &&
        !err.errorTokens.empty() &&
        err.errorTokens[0] == "_ExclusiveHwTimer") {
      foundExclusiveConflict = true;
    }
    if (err.type == LangError::ResourceInstanceLimitExceeded &&
        !err.errorTokens.empty() &&
        err.errorTokens[0] == "_LimitedDmaChannel") {
      foundLimitExceeded = true;
    }
  }
  EXPECT_TRUE(foundExclusiveConflict);
  EXPECT_TRUE(foundLimitExceeded);
  std::remove(tempFile.c_str());
}

TEST(CodeValidator, PioInstructionOverflowEnforcement) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  std::ostringstream ss;
  ss << "_domainDefinition PioOverflowDom {\n"
     << "    framework: _DesktopFramework\n"
     << "    execution: ExecutionHardware\n"
     << "    requiresResources: [_Pio0_Sm0]\n"
     << "    rate: 1000000\n"
     << "}\n"
     << "signal Word { type: UInt32 domain: PioOverflowDom default: 0 }\n";
  for (int i = 0; i < 33; ++i) {
    ss << "Word >> PioShiftOut(bits: 1);\n";
  }

  std::string tempFile = "temp_validator_pio_overflow.stride";
  {
    std::ofstream out(tempFile);
    out << ss.str();
  }
  ASTNode tree = AST::parseFile(tempFile.c_str());
  ASSERT_NE(tree, nullptr);
  tree->addChild(
      std::make_shared<SystemNode>("Desktop", 1, 0, __FILE__, __LINE__));
  ASTFunctions::preprocess(tree);

  CodeResolver resolver(tree, strideroot);
  resolver.process();

  CodeValidator validator(tree);
  EXPECT_FALSE(validator.isValid());

  bool foundOverflow = false;
  for (const auto &err : validator.getErrors()) {
    if (err.type == LangError::PioInstructionOverflow &&
        err.errorTokens.size() >= 3 &&
        err.errorTokens[0] == "PioOverflowDom" &&
        err.errorTokens[1] == "33" &&
        err.errorTokens[2] == "_Pio0") {
      foundOverflow = true;
    }
  }
  EXPECT_TRUE(foundOverflow);
  std::remove(tempFile.c_str());
}

// A program reads each clock of the hardware's clock tree as
// PlatformClocks::<Node>, in Hz: on STM32F4DISCOVERY APB1 runs at 42 MHz
// and its timers at twice that, since its prescaler is 4.
TEST(CodeValidator, PlatformClocksConstants) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  const std::string tempFile = "temp_validator_platform_clocks.stride";
  {
    std::ofstream out(tempFile);
    out << R"(use STM32F4 version 1.0 on STM32F4Discovery

signal TimerClock { type: UInt32 default: 0 }
PlatformClocks::Apb1Timers >> TimerClock;
)";
  }
  ASTNode tree = AST::parseFile(tempFile.c_str());
  ASSERT_NE(tree, nullptr);
  ASTFunctions::preprocess(tree);
  CodeResolver resolver(tree, strideroot);
  resolver.process();
  auto value = [&](const std::string &node) -> int64_t {
    auto decl =
        ASTQuery::findDeclarationByName(node, {}, tree, {"PlatformClocks"});
    if (!decl) {
      return -1;
    }
    auto v = decl->getPropertyValue("value");
    return v && v->getNodeType() == AST::Int
               ? std::static_pointer_cast<ValueNode>(v)->getIntValue()
               : -1;
  };
  EXPECT_EQ(value("Hclk"), 168000000);
  EXPECT_EQ(value("Pclk1"), 42000000);
  EXPECT_EQ(value("Apb1Timers"), 84000000);
  EXPECT_EQ(value("Apb2Timers"), 168000000);
  EXPECT_EQ(value("Hse"), 8000000);
  // Only through its namespace.
  EXPECT_EQ(ASTQuery::findDeclarationByName("Apb1Timers", {}, tree), nullptr);
  CodeValidator validator(tree);
  for (const auto &err : validator.getErrors()) {
    EXPECT_NE(err.severity, LangError::Error) << err.getErrorText();
  }
  std::remove(tempFile.c_str());
}

// Print and the math library work in each MCU framework's main domains: the
// resources their modules need are ones those domains provide.
TEST(CodeValidator, McuMainDomainsProvideSerialAndMath) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  for (const char *use : {"use AVR version 1.0 on ArduinoUno",
                          "use Pico version 1.0 on RaspberryPiPico",
                          "use STM32F4 version 1.0 on STM32F4Discovery",
                          "use STM32F7 version 1.0 on NucleoF767ZI"}) {
    std::string code = std::string(use) + R"(

signal Angle { type: Real default: 0.5 }
signal Loop { type: Real domain: PlatformLoopDomain default: 0.5 }
string Line { maxSize: 8 domain: PlatformLoopDomain }
"tick" >> PrintLn();
Angle >> Sin() >> Angle;
"loop" >> Line;
Line >> PrintLn();
Loop >> Sin() >> Loop;
)";
    std::string tempFile = "temp_validator_mcu_resources.stride";
    {
      std::ofstream out(tempFile);
      out << code;
    }
    ASTNode tree = AST::parseFile(tempFile.c_str());
    ASSERT_NE(tree, nullptr) << use;
    ASTFunctions::preprocess(tree);
    CodeResolver resolver(tree, strideroot);
    resolver.process();
    // The framework loaded: PrintLn and Sin resolved to its modules.
    EXPECT_NE(ASTQuery::findDeclarationByName("PrintLn", {}, tree), nullptr)
        << use;
    CodeValidator validator(tree);
    for (const auto &err : validator.getErrors()) {
      EXPECT_NE(err.type, LangError::MissingDomainResource)
          << use << ": " << err.getErrorText();
    }
    std::remove(tempFile.c_str());
  }
}

namespace {

// A JIT program resolved and validated. The tree outlives the validator.
struct ValidatedProgram {
  ASTNode tree;
  std::unique_ptr<CodeValidator> validator;

  ValidatedProgram(const std::string &code, const std::string &tempFile) {
    {
      std::ofstream out(tempFile);
      out << code;
    }
    tree = AST::parseFile(tempFile.c_str());
    std::remove(tempFile.c_str());
    if (!tree) {
      return;
    }
    tree->addChild(
        std::make_shared<SystemNode>("Desktop", 1, 0, __FILE__, __LINE__));
    ASTFunctions::preprocess(tree);
    CodeResolver resolver(tree, ASTFunctions::getDefaultStrideRoot());
    resolver.process();
    validator = std::make_unique<CodeValidator>(tree);
  }

  std::vector<LangError> errorsOfType(LangError::ErrorType type) const {
    std::vector<LangError> found;
    for (const auto &error : validator->getErrors()) {
      if (error.type == type) {
        found.push_back(error);
      }
    }
    return found;
  }
  std::string allErrors() const {
    std::string text;
    for (const auto &error : validator->getErrors()) {
      text += error.getErrorText() + "\n";
    }
    return text;
  }
};

const char *kScaleModule = R"(
_domainDefinition AudioDom {
    rate: 100
}

module Scale {
    ports: [
        mainInputPort InputPort { entity: Input }
        mainOutputPort OutputPort { entity: Output }
    ]
    entities: [
        signal Input { domain: InputDomain type: Real }
        signal Output { domain: OutputPort.domain type: Real }
        signal Gain { type: Real default: 2 }
    ]
    streams: [
        Input * Gain >> Output;
    ]
}

signal In { type: Real domain: AudioDom default: 0 }
signal Out { type: Real domain: AudioDom default: 0 }
In >> Scale() >> Out;
)";

std::string scaleModuleWith(const std::string &inputDomain) {
  std::string code = kScaleModule;
  code.replace(code.find("InputDomain"), std::string("InputDomain").size(),
               inputDomain);
  return code;
}

} // namespace

// A port's domain (OutputPort.domain) is set where the module is called. Its
// type comes from the port's type (_PortAttributes): any domain, so it's a
// valid domain, and the module's reads aren't cross-domain.
TEST(CodeValidator, PortDomainMemberTakesItsTypeFromThePortType) {
  ValidatedProgram program(scaleModuleWith("OutputPort.domain"),
                           "temp_validator_port_domain.stride");
  ASSERT_NE(program.tree, nullptr);
  EXPECT_TRUE(program.errorsOfType(LangError::InvalidPortType).empty())
      << program.allErrors();
  EXPECT_TRUE(program.errorsOfType(LangError::InvalidCrossDomainAccess).empty())
      << program.allErrors();
  EXPECT_TRUE(program.validator->isValid()) << program.allErrors();
}

// OutputPort.size is an integer, which is no domain
TEST(CodeValidator, MemberOfTheWrongTypeIsRejected) {
  ValidatedProgram program(scaleModuleWith("OutputPort.size"),
                           "temp_validator_port_size_domain.stride");
  ASSERT_NE(program.tree, nullptr);
  auto errors = program.errorsOfType(LangError::InvalidPortType);
  ASSERT_EQ(errors.size(), 1u) << program.allErrors();
  EXPECT_EQ(errors[0].errorTokens[1], "domain");
}

// A port has no `domian`
TEST(CodeValidator, UndeclaredMemberIsRejected) {
  ValidatedProgram program(scaleModuleWith("OutputPort.domian"),
                           "temp_validator_port_domian.stride");
  ASSERT_NE(program.tree, nullptr);
  auto errors = program.errorsOfType(LangError::InvalidPortType);
  ASSERT_EQ(errors.size(), 1u) << program.allErrors();
  EXPECT_EQ(errors[0].errorTokens[1], "domain");
}

// A member the declaration sets is checked by its value
TEST(CodeValidator, MemberWithAValueIsCheckedByTheValue) {
  ValidatedProgram valid(R"(
_domainDefinition AudioDom {
    rate: 100
}
signal Level { type: Real domain: AudioDom rate: AudioDom.rate default: 0 }
)",
                         "temp_validator_member_value.stride");
  ASSERT_NE(valid.tree, nullptr);
  EXPECT_TRUE(valid.errorsOfType(LangError::InvalidPortType).empty())
      << valid.allErrors();

  // 100 is no domain
  ValidatedProgram invalid(R"(
_domainDefinition AudioDom {
    rate: 100
}
signal Level { type: Real domain: AudioDom.rate default: 0 }
)",
                           "temp_validator_member_value_wrong.stride");
  ASSERT_NE(invalid.tree, nullptr);
  auto errors = invalid.errorsOfType(LangError::InvalidPortType);
  ASSERT_EQ(errors.size(), 1u) << invalid.allErrors();
  EXPECT_EQ(errors[0].errorTokens[1], "domain");
}

// A member whose property allows _Any is taken, with a warning
TEST(CodeValidator, MemberThatAllowsAnyTypeWarns) {
  ValidatedProgram program(R"(
type _Holder {
    typeName: "holder"
    properties: [
        typeProperty Anything {
            name: "anything"
            allowedTypes: _Any
            default: none
            required: off
        }
    ]
    inherits: [_Base]
}
holder Holder {}
signal Level { type: Real domain: Holder.anything default: 0 }
)",
                           "temp_validator_member_any.stride");
  ASSERT_NE(program.tree, nullptr);
  EXPECT_TRUE(program.errorsOfType(LangError::InvalidPortType).empty())
      << program.allErrors();
  bool warned = false;
  for (const auto &warning : program.validator->getWarnings()) {
    if (warning.type == LangError::UncheckedMemberType) {
      warned = true;
      EXPECT_EQ(warning.severity, LangError::Warning);
      EXPECT_EQ(warning.errorTokens[0], "Holder.anything");
      EXPECT_EQ(warning.errorTokens[2], "domain");
    }
  }
  EXPECT_TRUE(warned);
}

// A signal only read as a call's property (a parameter that holds its
// default) takes the rate of the call that reads it
TEST(CodeValidator, CallPropertySignalsTakeTheCallsRate) {
  ValidatedProgram program(R"(
import Dsp::Generators as Generators
_domainDefinition RootDomain { framework: _DesktopFramework rate: none }
_domainDefinition AudioDomain { framework: _DesktopFramework rate: 48000 parentDomain: RootDomain }

signal Freq { domain: AudioDomain default: 480.0 type: Real }
signal Out { domain: AudioDomain default: 0.0 type: Real }

Generators::Oscillator(frequency: Freq) >> Out;
)",
                           "temp_validator_property_rate.stride");
  ASSERT_NE(program.tree, nullptr);
  EXPECT_TRUE(program.errorsOfType(LangError::UnresolvedRate).empty())
      << program.allErrors();
  auto freq = ASTQuery::findDeclarationByName("Freq", {}, program.tree);
  ASSERT_NE(freq, nullptr);
  EXPECT_DOUBLE_EQ(CodeAnalysis::getNodeRate(freq, {}, program.tree), 48000.0);
}

// One held in another domain than the call's has its own domain's rate
TEST(CodeValidator, CallPropertySignalsInAnotherDomainKeepTheirDomainsRate) {
  ValidatedProgram program(R"(
import Dsp::Generators as Generators
_domainDefinition RootDomain { framework: _DesktopFramework rate: none }
_domainDefinition ControlDomain { framework: _DesktopFramework rate: 100 parentDomain: RootDomain }
_domainDefinition AudioDomain { framework: _DesktopFramework rate: 48000 parentDomain: RootDomain }

signal Freq { domain: ControlDomain default: 480.0 type: Real }
signal Out { domain: AudioDomain default: 0.0 type: Real }

Generators::Oscillator(frequency: Freq) >> Out;
)",
                           "temp_validator_property_rate_split.stride");
  ASSERT_NE(program.tree, nullptr);
  EXPECT_TRUE(program.errorsOfType(LangError::UnresolvedRate).empty())
      << program.allErrors();
  auto freq = ASTQuery::findDeclarationByName("Freq", {}, program.tree);
  ASSERT_NE(freq, nullptr);
  EXPECT_DOUBLE_EQ(CodeAnalysis::getNodeRate(freq, {}, program.tree), 100.0);
}

// A reaction's declaration takes no domain from one of its calls: each call
// takes its own. A reaction's declared domain is the domain of all its calls,
// so one taken from a call made inside a loop (the domain of the loop's port,
// once the engine compiles a game) put the calls made in other domains in no
// domain's code: boardgame's Reader.ReactionCalledByAMoveAndALoop.
TEST(CodeValidator, ReactionTakesNoDomainFromOneOfItsCalls) {
  ValidatedProgram program(R"(
signal Counter { type: Int domain: RootDomain default: 0 }
switch Trigger { domain: RootDomain default: on }

reaction Count {
    streams: [
        Counter + 1 >> Counter;
    ]
}


loop Produce {
    ports: [
        mainInputPort RollPort { entity: Roll }
    ]
    entities: [
        signal Roll { type: Int }
        switch Give {}
        switch Done { default: off }
    ]
    terminateWhen: Done
    streams: [
        [Roll, 0] >> Greater() >> Give;
        Give >> Count();
        on >> Done;
    ]
}
Trigger >> Count();
)",
                           "temp_validator_reaction_call_domains.stride");
  ASSERT_NE(program.tree, nullptr);
  auto count = ASTQuery::findDeclarationByName("Count", {}, program.tree);
  ASSERT_NE(count, nullptr);
  auto countDomain = count->getDomain();
  EXPECT_TRUE(!countDomain || countDomain->getNodeType() == AST::None)
      << "Count took the domain "
      << ASTQuery::getDomainIdentifier(countDomain, {}, program.tree);

  std::shared_ptr<FunctionNode> call;
  for (const auto &node : program.tree->getChildren()) {
    if (node && node->getNodeType() == AST::Stream) {
      auto right = std::static_pointer_cast<StreamNode>(node)->getRight();
      if (right && right->getNodeType() == AST::Function &&
          std::static_pointer_cast<FunctionNode>(right)->getName() ==
              "Count") {
        call = std::static_pointer_cast<FunctionNode>(right);
      }
    }
  }
  ASSERT_NE(call, nullptr);
  EXPECT_EQ(CodeAnalysis::getNodeDomainName(call, {}, program.tree),
            "RootDomain");
}

// A module's array may be sized by a constant the module declares
TEST(CodeValidator, ModuleArraySizedByItsOwnConstant) {
  ValidatedProgram program(R"(
module Table {
    ports: [
        mainOutputPort OutputPort { entity: Output }
    ]
    entities: [
        signal Output { type: Real domain: OutputPort.domain }
        constant Size8 { type: Int value: 8 }
        signal Values[Size8] { type: Real domain: OutputPort.domain }
    ]
    streams: [
        Values[2] >> Output;
    ]
}
signal Out { type: Real domain: RootDomain }
Table() >> Out;
)",
                           "temp_validator_module_constant_size.stride");
  ASSERT_NE(program.tree, nullptr);
  EXPECT_TRUE(program.errorsOfType(LangError::InvalidIndexType).empty())
      << program.allErrors();
}

// A constraint can compute with sizes: n * 2 is checked against the call
TEST(CodeValidator, ConstraintArithmeticOnSizes) {
  ValidatedProgram ok(R"(
module Doubled {
    ports: [
        mainInputPort InputPort { entity: Input }
        mainOutputPort OutputPort { entity: Output }
    ]
    entities: [
        signal Input[InputPort.size] { type: Real domain: OutputPort.domain }
        signal Output[OutputPort.size] { type: Real domain: OutputPort.domain }
    ]
    streams: [
        Input >> Output[0:InputPort.size - 1];
    ]
    constraints: [
        [InputPort.size * 2, OutputPort.size] >> NotEqual() >> Error(message: "Doubled needs twice as many outputs as inputs.");
    ]
}
signal A[2] { type: Real domain: RootDomain }
signal B[4] { type: Real domain: RootDomain }
A >> Doubled() >> B;
)",
                      "temp_validator_constraint_arith_ok.stride");
  ASSERT_NE(ok.tree, nullptr);
  EXPECT_TRUE(ok.errorsOfType(LangError::ConstraintFail).empty())
      << ok.allErrors();

  ValidatedProgram wrong(R"(
module Doubled {
    ports: [
        mainInputPort InputPort { entity: Input }
        mainOutputPort OutputPort { entity: Output }
    ]
    entities: [
        signal Input[InputPort.size] { type: Real domain: OutputPort.domain }
        signal Output[OutputPort.size] { type: Real domain: OutputPort.domain }
    ]
    streams: [
        Input >> Output[0:InputPort.size - 1];
    ]
    constraints: [
        [InputPort.size * 2, OutputPort.size] >> NotEqual() >> Error(message: "Doubled needs twice as many outputs as inputs.");
    ]
}
signal A[2] { type: Real domain: RootDomain }
signal C[3] { type: Real domain: RootDomain }
A >> Doubled() >> C;
)",
                         "temp_validator_constraint_arith_wrong.stride");
  ASSERT_NE(wrong.tree, nullptr);
  auto errors = wrong.errorsOfType(LangError::ConstraintFail);
  ASSERT_EQ(errors.size(), 1u) << wrong.allErrors();
  EXPECT_NE(errors[0].getErrorText().find("twice as many outputs"),
            std::string::npos);
}

// A default may be a literal, or a constant that has its value before
// defaults are set: declared, or filled by a top-level stream (at load)
TEST(CodeValidator, DefaultsFromReadyConstants) {
  ValidatedProgram program(R"(
constant Gain { type: Real value: 2.0 }
constant Half { type: Real }
0.5 >> Half;
constant On { type: Int value: 1 }
signal A { type: Real default: Gain domain: RootDomain }
signal B { type: Real default: Half domain: RootDomain }
signal C { type: Int default: On domain: RootDomain }
A + B >> A;
)",
                           "temp_validator_default_constant.stride");
  ASSERT_NE(program.tree, nullptr);
  EXPECT_TRUE(program.errorsOfType(LangError::DefaultNotReady).empty())
      << program.allErrors();
  EXPECT_TRUE(program.errorsOfType(LangError::InvalidPortType).empty())
      << program.allErrors();
}

// A constant filled only by a module's own streams has no value yet when
// the module's defaults are set
TEST(CodeValidator, DefaultFromConstantFilledLaterIsAnError) {
  ValidatedProgram program(R"(
module Late {
    ports: [
        mainOutputPort OutputPort { entity: Output }
    ]
    entities: [
        constant Start { type: Real }
        signal Output { type: Real domain: OutputPort.domain default: Start }
    ]
    streams: [
        2.0 >> Start;
    ]
}
signal Out { type: Real domain: RootDomain }
Late() >> Out;
)",
                           "temp_validator_default_constant_late.stride");
  ASSERT_NE(program.tree, nullptr);
  auto errors = program.errorsOfType(LangError::DefaultNotReady);
  ASSERT_EQ(errors.size(), 1u) << program.allErrors();
  EXPECT_EQ(errors[0].errorTokens[0], "Output");
  EXPECT_EQ(errors[0].errorTokens[1], "Start");
}

// A signal is not a default: only literals and constants are
TEST(CodeValidator, DefaultFromSignalIsAnError) {
  ValidatedProgram program(R"(
signal Source { type: Real default: 1.0 domain: RootDomain }
signal Copy { type: Real default: Source domain: RootDomain }
Copy + 1.0 >> Copy;
)",
                           "temp_validator_default_signal.stride");
  ASSERT_NE(program.tree, nullptr);
  EXPECT_FALSE(program.errorsOfType(LangError::InvalidPortType).empty())
      << program.allErrors();
}

// A port names an entity the callable declares: one that doesn't exist
// has no type, so a value passed to it gets the default type and can be
// stored into a slot of the wrong size
TEST(CodeValidator, PortEntityMustBeDeclared) {
  ValidatedProgram program(R"(
module Report {
    ports: [
        mainInputPort InputPort { entity: Input }
        propertyInputPort MessagePort { name: "message" entity: Message }
    ]
    entities: [
        signal Input { type: Real domain: RootDomain }
    ]
    streams: [
    ]
}
signal In { type: Real default: 1.0 domain: RootDomain }
In >> Report(message: "hello");
)",
                           "temp_validator_port_entity.stride");
  ASSERT_NE(program.tree, nullptr);
  auto errors = program.errorsOfType(LangError::UndeclaredSymbol);
  bool reported = false;
  for (const auto &error : errors) {
    reported = reported || (!error.errorTokens.empty() &&
                            error.errorTokens[0] == "Message");
  }
  EXPECT_TRUE(reported) << program.allErrors();
}

// A loop that no iterator or sequence bounds must write its terminateWhen
// switch, or only maxIterations stops it. A switch the loop takes from a
// port, or a loop a sequence ends, is left alone. A loop only its switch ends
// is warned about, unless it writes maxIterations.
TEST(CodeValidator, LoopMustWriteItsTerminateWhen) {
  ValidatedProgram program(R"(
loop Stuck {
    ports: [ mainOutputPort OutputPort { entity: Output } ]
    entities: [
        signal Output { default: 0 type: Int }
        switch Done { default: off }
    ]
    terminateWhen: Done
    streams: [
        Output + 1 >> Output;
    ]
}

loop Counts {
    ports: [ mainOutputPort OutputPort { entity: Output } ]
    entities: [
        signal Output { default: 0 type: Int }
        switch Done { default: off }
    ]
    terminateWhen: Done
    streams: [
        Output + 1 >> Output;
        [Output, 3] >> GreaterOrEqual() >> Done;
    ]
}

loop Sequenced {
    ports: [ mainOutputPort OutputPort { entity: Output } ]
    entities: [
        signal Output { default: 0 type: Int }
        switch Done { default: off }
        sequence Seq { from: 0 limit: 3 step: 1 }
    ]
    terminateWhen: Done
    streams: [
        Output + Seq >> Output;
    ]
}

loop Told {
    ports: [
        propertyInputPort StopPort { name: "stop" entity: Stop }
        mainOutputPort OutputPort { entity: Output }
    ]
    entities: [
        switch Stop { default: off }
        signal Output { default: 0 type: Int }
    ]
    terminateWhen: Stop
    streams: [
        Output + 1 >> Output;
    ]
}

loop CountsCapped {
    ports: [ mainOutputPort OutputPort { entity: Output } ]
    entities: [
        signal Output { default: 0 type: Int }
        switch Done { default: off }
    ]
    terminateWhen: Done
    maxIterations: 8
    streams: [
        Output + 1 >> Output;
        [Output, 3] >> GreaterOrEqual() >> Done;
    ]
}

signal E { type: Int default: 0 domain: RootDomain }
signal A { type: Int default: 0 domain: RootDomain }
signal B { type: Int default: 0 domain: RootDomain }
signal C { type: Int default: 0 domain: RootDomain }
signal D { type: Int default: 0 domain: RootDomain }
Stuck() >> A;
Counts() >> B;
Sequenced() >> C;
Told(stop: on) >> D;
CountsCapped() >> E;
)",
                           "temp_validator_terminate_when.stride");
  ASSERT_NE(program.tree, nullptr);
  auto errors = program.errorsOfType(LangError::TerminateWhenNeverWritten);
  ASSERT_EQ(errors.size(), 1u) << program.allErrors();
  ASSERT_EQ(errors[0].errorTokens.size(), 2u);
  EXPECT_EQ(errors[0].errorTokens[0], "Done");
  EXPECT_EQ(errors[0].errorTokens[1], "Stuck");

  // A loop only its switch ends gets a warning, once, unless it writes
  // maxIterations; Stuck already has the error
  std::vector<std::string> warned;
  for (const auto &warning : program.validator->getWarnings()) {
    if (warning.type == LangError::LoopReliesOnIterationCap) {
      ASSERT_EQ(warning.errorTokens.size(), 3u);
      EXPECT_EQ(warning.errorTokens[2], "65536");
      warned.push_back(warning.errorTokens[0]);
    }
  }
  std::sort(warned.begin(), warned.end());
  EXPECT_EQ(warned, (std::vector<std::string>{"Counts", "Told"}));
}

// What a state's streams leave without a rate gets the rate of the domain
// that ticks its state machine
TEST(CodeValidator, StateStreamsTakeTheRateOfTheTickingDomain) {
  ValidatedProgram program(R"(
_domainDefinition Ticked {
    rate: 50
    stateMachines: [Machine]
}
signal Count { type: Int default: 0 }
state Counting {
    onProcess: [
        Count + 1 >> Count;
    ]
}
state Machine {
    initialState: Counting
    states: [Counting]
}
)",
                           "temp_validator_state_rate.stride");
  ASSERT_NE(program.tree, nullptr);
  EXPECT_TRUE(program.errorsOfType(LangError::UnresolvedRate).empty())
      << program.allErrors();
  auto count = ASTQuery::findDeclarationByName("Count", {}, program.tree);
  ASSERT_NE(count, nullptr);
  EXPECT_DOUBLE_EQ(CodeAnalysis::getNodeRate(count, {}, program.tree), 50.0);
}

namespace {
// An oscillator, which needs the rate of its output, in a state of Machine
std::string oscillatorStateTickedBy(const std::string &tickingDomain) {
  return R"(
import Dsp::Generators as Generators
_domainDefinition Ticking {
)" + tickingDomain + R"(
    stateMachines: [Machine]
}
signal Level { type: Real default: 0 }
state Sounding {
    onProcess: [
        Generators::Oscillator(frequency: 440) >> Level;
    ]
}
state Machine {
    initialState: Sounding
    states: [Sounding]
}
)";
}
} // namespace

// A domain without a rate (an event domain) gives none: a block in a state
// it ticks that needs a rate has none, which its constraints report
TEST(CodeValidator, StateStreamsTickedByAnEventDomainNeedARate) {
  ValidatedProgram program(oscillatorStateTickedBy("    rate: none"),
                           "temp_validator_state_event_rate.stride");
  ASSERT_NE(program.tree, nullptr);
  EXPECT_FALSE(program.errorsOfType(LangError::ConstraintFail).empty())
      << program.allErrors();

  // A domain with a rate gives it
  ValidatedProgram rated(oscillatorStateTickedBy("    rate: 100"),
                         "temp_validator_state_rated.stride");
  ASSERT_NE(rated.tree, nullptr);
  EXPECT_TRUE(rated.errorsOfType(LangError::ConstraintFail).empty())
      << rated.allErrors();
}

// A rate the declaration asks for, from an event domain, is no rate
TEST(CodeValidator, StateStreamsTickedByAnEventDomainLeaveDeclaredRateUnresolved) {
  ValidatedProgram program(R"(
_domainDefinition EventDom {
    rate: none
    stateMachines: [Machine]
}
signal Level { type: Real default: 0 rate: EventDom.rate }
state Raising {
    onProcess: [
        Level + 1 >> Level;
    ]
}
state Machine {
    initialState: Raising
    states: [Raising]
}
)",
                           "temp_validator_state_declared_rate.stride");
  ASSERT_NE(program.tree, nullptr);
  auto errors = program.errorsOfType(LangError::UnresolvedRate);
  ASSERT_EQ(errors.size(), 1u) << program.allErrors();
  EXPECT_EQ(errors[0].errorTokens[0], "Level");
}

// An eventDomain on AVR lowers to an ExecutionInterrupt _domainDefinition,
// inherits PlatformInterruptDomain defaults, binds the pin's hardware ISR
// vector, and allows cross-domain signals with PlatformLoopDomain.
TEST(CodeValidator, EventDomainLowersToInterruptDomainAndBindsIsrVector) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  const std::string progFile = "temp_validator_event_prog.stride";
  {
    std::ofstream out(progFile);
    out << R"(
use AVR version 1.0 on ArduinoUno
import Gpio
import DigitalIO
import ArduinoUno

gpioPin Button { pin: ArduinoUno::D2 mode: Gpio::PinInput pull: Gpio::PullUp interrupt: Gpio::InterruptFalling }
gpioPin Led    { pin: ArduinoUno::D8 mode: Gpio::PinOutput initial: off }

eventDomain ButtonIsr {
    trigger: Button
}

switch Pressed { domain: ButtonIsr default: off }
on >> Pressed;
Pressed >> DigitalIO::DigitalOut(pin: Led);

switch SeenInLoop { domain: PlatformLoopDomain default: off }
Pressed >> SeenInLoop;
)";
  }

  ASTNode tree = AST::parseFile(progFile.c_str());
  ASSERT_NE(tree, nullptr);
  ASTFunctions::preprocess(tree);
  CodeResolver resolver(tree, strideroot);
  resolver.process();
  std::remove(progFile.c_str());

  for (const auto &e : resolver.getErrors()) {
    EXPECT_EQ(e.severity, LangError::Warning) << e.getErrorText();
  }

  auto domDecl = ASTQuery::findDeclarationByName("ButtonIsr", {}, tree);
  ASSERT_NE(domDecl, nullptr);
  EXPECT_EQ(domDecl->getEntityType(), "_domainDefinition");
  auto execProp = domDecl->getPropertyValue("execution");
  ASSERT_NE(execProp, nullptr);
  bool isInterrupt =
      ASTQuery::getNodeName(execProp).find("ExecutionInterrupt") !=
          std::string::npos ||
      (execProp->getCompilerProperty("resolvedFrom") &&
       ASTQuery::getNodeName(execProp->getCompilerProperty("resolvedFrom"))
               .find("ExecutionInterrupt") != std::string::npos) ||
      (execProp->getNodeType() == AST::Int &&
       std::static_pointer_cast<ValueNode>(execProp)->getIntValue() == 1);
  EXPECT_TRUE(isInterrupt);
  auto vecProp = domDecl->getCompilerProperty("isrVector");
  ASSERT_NE(vecProp, nullptr);
  EXPECT_EQ(ASTQuery::valueText(vecProp), "INT0_vect");

  CodeValidator validator(tree);
  for (const auto &e : validator.getErrors()) {
    EXPECT_NE(e.type, LangError::MissingDomainResource) << e.getErrorText();
    EXPECT_NE(e.type, LangError::InvalidCrossDomainAccess) << e.getErrorText();
    EXPECT_NE(e.type, LangError::UnresolvedRate) << e.getErrorText();
    EXPECT_NE(e.type, LangError::ConstraintFail) << e.getErrorText();
  }
}

// An eventDomain triggering on a gpioPin with interrupt: InterruptNone is
// rejected with a clear error.
TEST(CodeValidator, EventDomainRejectsNonInterruptPinTrigger) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  const std::string progFile = "temp_validator_bad_event_prog.stride";
  {
    std::ofstream out(progFile);
    out << R"(
use AVR version 1.0 on ArduinoUno
import Gpio
import ArduinoUno

gpioPin PlainIn { pin: ArduinoUno::D2 mode: Gpio::PinInput pull: Gpio::PullUp }

eventDomain PlainIsr {
    trigger: PlainIn
}

switch Flag { domain: PlainIsr default: off }
on >> Flag;
)";
  }

  ASTNode tree = AST::parseFile(progFile.c_str());
  ASSERT_NE(tree, nullptr);
  ASTFunctions::preprocess(tree);
  CodeResolver resolver(tree, strideroot);
  resolver.process();
  std::remove(progFile.c_str());

  EXPECT_FALSE(resolver.getErrors().empty());
  bool foundMsg = false;
  for (const auto &e : resolver.getErrors()) {
    if (!e.errorTokens.empty() &&
        e.errorTokens[0].find("InterruptNone") != std::string::npos) {
      foundMsg = true;
    }
  }
  EXPECT_TRUE(foundMsg);
}

TEST(CodeValidator, PicoEventDomainLowersToInterruptDomainAndBindsBank0Vector) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  const std::string progFile = "temp_validator_pico_event_prog.stride";
  {
    std::ofstream out(progFile);
    out << R"(
use Pico version 1.0 on RaspberryPiPico
import Gpio
import DigitalIO
import RaspberryPiPico

gpioPin Button { pin: RaspberryPiPico::GP14 mode: Gpio::PinInput pull: Gpio::PullUp interrupt: Gpio::InterruptFalling }
gpioPin Led    { pin: RaspberryPiPico::LED  mode: Gpio::PinOutput initial: off }

eventDomain ButtonIsr {
    trigger: Button
    priority: 1
}

switch Pressed { domain: ButtonIsr default: off }
Pressed >> Not() >> Pressed;
Pressed >> DigitalIO::DigitalOut(pin: Led);
)";
  }

  ASTNode tree = AST::parseFile(progFile.c_str());
  ASSERT_NE(tree, nullptr);
  ASTFunctions::preprocess(tree);
  CodeResolver resolver(tree, strideroot);
  resolver.process();
  std::remove(progFile.c_str());

  for (const auto &e : resolver.getErrors()) {
    EXPECT_EQ(e.severity, LangError::Warning) << e.getErrorText();
  }

  auto domDecl = ASTQuery::findDeclarationByName("ButtonIsr", {}, tree);
  ASSERT_NE(domDecl, nullptr);
  EXPECT_EQ(domDecl->getEntityType(), "_domainDefinition");
  auto vecProp = domDecl->getCompilerProperty("isrVector");
  ASSERT_NE(vecProp, nullptr);
  EXPECT_EQ(ASTQuery::valueText(vecProp), "IO_IRQ_BANK0");
}

namespace {
std::vector<LangError> validateStrideSnippet(const std::string &code,
                                             const std::string &tempName) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  {
    std::ofstream out(tempName);
    out << code;
  }
  ASTNode tree = AST::parseFile(tempName.c_str());
  std::remove(tempName.c_str());
  if (!tree) {
    return {};
  }
  ASTFunctions::preprocess(tree);
  CodeResolver resolver(tree, strideroot);
  resolver.process();
  CodeValidator validator(tree);
  return validator.getErrors();
}

bool hasBoundsError(const std::vector<LangError> &errors) {
  for (const auto &err : errors) {
    if (err.type == LangError::ArrayIndexOutOfBounds) {
      return true;
    }
  }
  return false;
}
} // namespace

TEST(CodeValidator, ArrayBoundsValidConstantAndNegativeReadSentinel) {
  const std::string code = R"(
use Desktop version 1.0

signal Arr[4] { default: [10, 20, 30, 40] type: Int }
switch Flags[4] { default: [on, on, off, on] }
signal OutA { type: Int }
signal OutB { type: Int }
signal OutNeg { type: Int }
switch OutFlag { default: off }
signal SliceOut[2] { type: Int }

Arr[0] >> OutA;
Arr[3] >> OutB;
Arr[-1] >> OutNeg;
Flags[-1] >> OutFlag;
Arr[1:2] >> SliceOut[0:1];
)";
  auto errors = validateStrideSnippet(code, "temp_validator_bounds_valid.stride");
  EXPECT_FALSE(hasBoundsError(errors));
}

TEST(CodeValidator, ArrayBoundsRejectsOutOfBoundsPositiveReadAndWrite) {
  const std::string readOob = R"(
use Desktop version 1.0

signal Arr[4] { default: [10, 20, 30, 40] type: Int }
signal Out { type: Int }

Arr[4] >> Out;
)";
  EXPECT_TRUE(hasBoundsError(
      validateStrideSnippet(readOob, "temp_validator_bounds_read_oob.stride")));

  const std::string writeOob = R"(
use Desktop version 1.0

signal Arr[4] { default: [10, 20, 30, 40] type: Int }

99 >> Arr[9];
)";
  EXPECT_TRUE(hasBoundsError(
      validateStrideSnippet(writeOob, "temp_validator_bounds_write_oob.stride")));
}

TEST(CodeValidator, ArrayBoundsRejectsNegativeConstantWrite) {
  const std::string negWrite = R"(
use Desktop version 1.0

signal Arr[4] { default: [10, 20, 30, 40] type: Int }

99 >> Arr[-1];
)";
  EXPECT_TRUE(hasBoundsError(
      validateStrideSnippet(negWrite, "temp_validator_bounds_neg_write.stride")));
}

TEST(CodeValidator, ArrayBoundsRejectsInvalidSlices) {
  const std::string endOob = R"(
use Desktop version 1.0

signal Arr[4] { default: [10, 20, 30, 40] type: Int }
signal Out[5] { type: Int }

Arr[0:4] >> Out[0:4];
)";
  EXPECT_TRUE(hasBoundsError(
      validateStrideSnippet(endOob, "temp_validator_bounds_slice_oob.stride")));

  const std::string negStart = R"(
use Desktop version 1.0

signal Arr[4] { default: [10, 20, 30, 40] type: Int }
signal Out[3] { type: Int }

Arr[-1:1] >> Out[0:2];
)";
  EXPECT_TRUE(hasBoundsError(validateStrideSnippet(
      negStart, "temp_validator_bounds_slice_neg.stride")));

  const std::string inverted = R"(
use Desktop version 1.0

signal Arr[4] { default: [10, 20, 30, 40] type: Int }
signal Out[2] { type: Int }

Arr[3:1] >> Out[0:1];
)";
  EXPECT_TRUE(hasBoundsError(validateStrideSnippet(
      inverted, "temp_validator_bounds_slice_inv.stride")));
}

TEST(CodeValidator, ArrayBoundsChecksModuleScopedConstantSize) {
  const std::string modOob = R"(
use Desktop version 1.0

module BadMod {
    entities: [
        constant N { value: 3 }
        signal Buf[N] { type: Int }
    ]
    streams: [
        Buf[3] >> Buf[0];
    ]
}
)";
  EXPECT_TRUE(hasBoundsError(
      validateStrideSnippet(modOob, "temp_validator_bounds_mod.stride")));
}

// An index in a call's property is checked like any other, and a generator
// range beside it stays one range for the callee.
TEST(CodeValidator, ArrayBoundsChecksCallProperties) {
  const std::string inBounds = R"(
use Desktop version 1.0

module Func {
}

signal Arr[4] { default: [10, 20, 30, 40] type: Int }

Func(range: [0..8] value: Arr[3]);
)";
  EXPECT_FALSE(hasBoundsError(
      validateStrideSnippet(inBounds, "temp_validator_bounds_call_ok.stride")));

  const std::string outOfBounds = R"(
use Desktop version 1.0

module Func {
}

signal Arr[4] { default: [10, 20, 30, 40] type: Int }

Func(range: [0..8] value: Arr[4]);
)";
  EXPECT_TRUE(hasBoundsError(validateStrideSnippet(
      outOfBounds, "temp_validator_bounds_call_oob.stride")));
}

// Two declarations of one name in a scope: the later one is reported, with
// where the first is. A name another type uses is a duplicate too.
TEST(CodeValidator, DuplicateSymbolIsRejected) {
  ValidatedProgram program(R"(
constant Limit { value: 16 }
constant Other { value: 3 }
switch Limit { }
)",
                           "temp_validator_duplicate.stride");
  ASSERT_NE(program.tree, nullptr);
  auto errors = program.errorsOfType(LangError::DuplicateSymbol);
  ASSERT_EQ(errors.size(), 1u) << program.allErrors();
  ASSERT_EQ(errors[0].errorTokens.size(), 3u);
  EXPECT_EQ(errors[0].errorTokens[0], "Limit");
  EXPECT_EQ(errors[0].errorTokens[2], "2"); // the first declaration's line
  EXPECT_EQ(errors[0].lineNumber, 4);
}

// A library imported under a name is reached only through that name: neither
// without it nor through another one.
TEST(CodeValidator, CallOutsideTheImportNameIsUndeclared) {
  ValidatedProgram program(R"(
import Dsp::Filters as Filt
signal In { type: Real default: 0.0 domain: RootDomain }
signal Out[3] { type: Real default: 0.0 domain: RootDomain }
In >> Filt::LowPass() >> Out[0];
In >> LowPass() >> Out[1];
In >> F::LowPass() >> Out[2];
)",
                           "temp_validator_import_name.stride");
  ASSERT_NE(program.tree, nullptr);
  std::vector<std::string> undeclared;
  for (const auto &error : program.errorsOfType(LangError::UndeclaredSymbol)) {
    ASSERT_FALSE(error.errorTokens.empty());
    undeclared.push_back(error.errorTokens[0]);
  }
  std::sort(undeclared.begin(), undeclared.end());
  EXPECT_EQ(undeclared, (std::vector<std::string>{"F::LowPass", "LowPass"}))
      << program.allErrors();
}

// A call may only set the properties its module's ports name.
TEST(CodeValidator, UnknownCallPropertyIsRejected) {
  ValidatedProgram program(R"(
module Source {
    ports: [
        mainOutputPort OutputPort { entity: Output }
        propertyInputPort LevelPort { name: "level" entity: Level }
    ]
    entities: [
        signal Output { type: Real domain: OutputPort.domain }
        signal Level { type: Real domain: OutputPort.domain }
    ]
    streams: [
        Level >> Output;
    ]
}
signal Out { type: Real default: 0.0 domain: RootDomain }
Source(level: 1.0 lavel: 1.0) >> Out;
)",
                           "temp_validator_call_property.stride");
  ASSERT_NE(program.tree, nullptr);
  auto errors = program.errorsOfType(LangError::InvalidPort);
  ASSERT_EQ(errors.size(), 1u) << program.allErrors();
  EXPECT_NE(errors[0].getErrorText().find("lavel"), std::string::npos)
      << errors[0].getErrorText();
}

// A program has one platform: each `use` after the first is reported.
TEST(CodeValidator, SecondPlatformIsRejected) {
  auto errors = validateStrideSnippet(R"(use Desktop version 1.0
use Desktop
use OtherPlatform version 1.0
)",
                                      "temp_validator_platforms.stride");
  std::vector<std::pair<int, std::string>> repeated;
  for (const auto &error : errors) {
    if (error.type == LangError::SystemRedefinition) {
      ASSERT_FALSE(error.errorTokens.empty());
      repeated.push_back({error.lineNumber, error.errorTokens[0]});
    }
  }
  EXPECT_EQ(repeated, (std::vector<std::pair<int, std::string>>{
                          {2, "Desktop"}, {3, "OtherPlatform"}}));
}

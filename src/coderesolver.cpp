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

#include "stride/stridegen/coderesolver.hpp"

#include "passes/astnormalizer.hpp"
#include "passes/connectionanddependencyanalyzer.hpp"
#include "passes/domainresolver.hpp"
#include "passes/gpioconfigurator.hpp"
#include "passes/i2cconfigurator.hpp"
#include "passes/platforminitializer.hpp"
#include "passes/policyvariantresolver.hpp"
#include "passes/rateandtyperesolver.hpp"
#include "passes/resolvercontext.hpp"
#include "passes/sequencerresolver.hpp"
#include "passes/streamexpander.hpp"
#include "passes/typecastresolver.hpp"
#include "stride/parser/declarationnode.h"
#include "stride/parser/platformnode.h"
#include "stride/parser/valuenode.h"
#include "stride/stridegen/strideframework.hpp"
#include "stride/stridegen/stridesystem.hpp"
#include "stride/utils/astfunctions.h"
#include "stride/utils/astquery.h"

#include <filesystem>
#include <map>
#include <mutex>
#include <set>

using namespace strd;

namespace {

// strideroot files parsed once per process: they don't change during a run.
ASTNode parseOnce(const std::string &path) {
  static std::mutex mutex;
  static std::map<std::string, ASTNode> trees;
  std::lock_guard<std::mutex> lock(mutex);
  auto it = trees.find(path);
  if (it == trees.end()) {
    ASTNode tree = std::filesystem::exists(path)
                       ? AST::parseFile(path.c_str(), nullptr)
                       : nullptr;
    it = trees.emplace(path, tree).first;
  }
  return it->second;
}

std::shared_ptr<DeclarationNode> findDeclaration(const ASTNode &tree,
                                                 const std::string &entityType,
                                                 const std::string &name = {}) {
  for (const auto &node : tree ? tree->getChildren() : std::vector<ASTNode>{}) {
    if (!node || node->getNodeType() != AST::Declaration) {
      continue;
    }
    auto decl = std::static_pointer_cast<DeclarationNode>(node);
    if (decl->getEntityType() == entityType &&
        (name.empty() || decl->getName() == name)) {
      return decl;
    }
  }
  return nullptr;
}

// The level a framework is at when its description doesn't say: the
// `default` of the `support` property of the _frameworkDescription type.
std::string defaultSupportLevel(const std::string &libraryDir) {
  ASTNode schema = parseOnce(libraryDir + "/Framework.stride");
  for (const auto &node : schema ? schema->getChildren()
                                 : std::vector<ASTNode>{}) {
    if (!node || node->getNodeType() != AST::Declaration) {
      continue;
    }
    auto type = std::static_pointer_cast<DeclarationNode>(node);
    if (type->getEntityType() != "type" ||
        ASTQuery::valueText(type->getPropertyValue("typeName")) !=
            "_frameworkDescription") {
      continue;
    }
    auto properties = type->getPropertyValue("properties");
    for (const auto &item : properties ? properties->getChildren()
                                       : std::vector<ASTNode>{}) {
      if (!item || item->getNodeType() != AST::Declaration) {
        continue;
      }
      auto property = std::static_pointer_cast<DeclarationNode>(item);
      if (ASTQuery::valueText(property->getPropertyValue("name")) ==
          "support") {
        return ASTQuery::valueText(property->getPropertyValue("default"));
      }
    }
  }
  return {};
}

// A FrameworkSupport warning for each framework the program uses whose
// support level has `warn: on`. The level comes from the framework's
// description (or the schema's default) and whether it warns from its
// declaration in Support.stride; the words are in LangError, so they can be
// translated.
std::vector<LangError> frameworkSupportWarnings(const StrideSystem &system,
                                                const std::string &strideroot,
                                                const ASTNode &tree) {
  std::vector<LangError> warnings;
  const std::string libraryDir = strideroot + "/library/1.0";
  ASTNode levels = parseOnce(libraryDir + "/Support.stride");
  const std::string defaultLevel = defaultSupportLevel(libraryDir);

  // At the program's `use` line; a system the compiler added (a program
  // without `use` runs on JIT) points at the program's file.
  LangError location;
  location.filename = tree ? tree->getFilename() : std::string();
  location.lineNumber = 0;
  auto systems = ASTQuery::getSystemNodes(tree);
  if (!systems.empty() &&
      systems.front()->getFilename() == location.filename) {
    systems.front()->copyLocationTo(location);
  }

  std::set<std::string> reported;
  for (const auto &framework : system.getFrameworks()) {
    if (!framework || !reported.insert(framework->getFramework()).second) {
      continue;
    }
    // Only the framework's own description: support is not inherited.
    ASTNode root =
        parseOnce(framework->buildPlatformLibPath() + "/Framework.stride");
    auto description = findDeclaration(root, "_frameworkDescription");
    if (!description) {
      continue;
    }
    std::string level =
        ASTQuery::valueText(description->getPropertyValue("support"));
    if (level.empty()) {
      level = defaultLevel;
    }
    auto levelDecl = findDeclaration(levels, "supportLevel", level);
    if (!levelDecl) {
      continue;
    }
    // Off unless the level says `warn: on`, as the type's default is.
    auto warn = levelDecl->getPropertyValue("warn");
    if (!warn || warn->getNodeType() != AST::Switch ||
        !std::static_pointer_cast<ValueNode>(warn)->getSwitchValue()) {
      continue;
    }
    LangError warning = location;
    warning.type = LangError::FrameworkSupport;
    warning.severity = LangError::Warning;
    std::string name =
        ASTQuery::valueText(description->getPropertyValue("frameworkName"));
    warning.errorTokens = {
        name.empty() ? framework->getFramework() : name, level,
        ASTQuery::valueText(description->getPropertyValue("supportNote"))};
    warnings.push_back(warning);
  }
  return warnings;
}

} // namespace

CodeResolver::CodeResolver(ASTNode tree, std::string striderootDir,
                           SystemConfiguration systemConfig,
                           FeatureConfig featureConfig,
                           ComponentDiscoveryOptions componentOpts,
                           std::vector<std::string> extraIncludePaths)
    : m_ctx(std::make_unique<ResolverContext>(ResolverContext{
          std::move(tree), nullptr, std::move(systemConfig),
          std::move(striderootDir), PlatformPolicyManager(),
          std::move(featureConfig), std::move(componentOpts),
          std::move(extraIncludePaths), {}, false, std::nullopt, {}})) {
  PlatformInitializer(*m_ctx).initializeSystemAndPolicies();
}

CodeResolver::~CodeResolver() = default;

const std::vector<LangError> &CodeResolver::getErrors() const {
  return m_ctx->errors;
}

std::shared_ptr<StrideSystem> CodeResolver::getSystem() const {
  return m_ctx->system;
}

const PlatformPolicyManager &CodeResolver::getPolicyManager() const {
  return m_ctx->policyManager;
}

PlatformPolicyManager &CodeResolver::getPolicyManager() {
  return m_ctx->policyManager;
}

const FeatureConfig &CodeResolver::getFeatureConfig() const {
  return m_ctx->featureConfig;
}

void CodeResolver::process() {
  PlatformInitializer platformInit(*m_ctx);
  DomainResolver domainResolver(*m_ctx);
  SequencerResolver sequencerResolver(*m_ctx);
  GpioConfigurator gpioConfigurator(*m_ctx, platformInit);
  I2cConfigurator i2cConfigurator(*m_ctx, platformInit);
  PolicyVariantResolver policyResolver(*m_ctx);
  AstNormalizer astNormalizer(*m_ctx);
  StreamExpander streamExpander(*m_ctx);
  RateAndTypeResolver rateAndTypeResolver(*m_ctx);
  TypeCastResolver typeCastResolver(*m_ctx);
  ConnectionAndDependencyAnalyzer connAnalyzer(*m_ctx);

  platformInit.processSystem();
  ASTFunctions::markDomains(m_ctx->tree, m_ctx->system->getImportTrees());
  domainResolver.resolveDomainAliases();
  domainResolver.lowerEventDomains();
  sequencerResolver.lowerSequencers();
  gpioConfigurator.processGpio();
  i2cConfigurator.processI2c();
  platformInit.declarePlatformConstants();
  if (m_ctx->hasErrors()) {
    return;
  }

  astNormalizer.desugar();
  for (const auto &decl : ASTQuery::getDomainIOEntityDeclarations(m_ctx->tree)) {
    m_ctx->tree->addChild(decl);
  }

  policyResolver.resolvePolicyVariants();

  ASTFunctions::insertRequiredObjects(m_ctx->tree,
                                      m_ctx->system->getImportTrees());
  i2cConfigurator.lowerDeviceEntities();
  platformInit.overlayFrameworkDataTypes();
  ASTFunctions::fillDefaultProperties(m_ctx->tree);
  // The body of an inline reaction is made of children of its declaration.
  // The passes below only look at properties, so it must be in `streams`.
  astNormalizer.hoistDeclarationChildren();
  ASTFunctions::processAnoymousDeclarations(m_ctx->tree);

  astNormalizer.declareModuleInternalEntities();
  m_ctx->system->injectResourceConfiguration(m_ctx->tree);

  streamExpander.expandValueRanges();
  astNormalizer.resolveSelfPropertyAccesses();
  astNormalizer.lowerPreviousAccesses();
  streamExpander.expandIndexedStreams();
  streamExpander.expandParallel();
  streamExpander.hoistNestedCalls();
  streamExpander.resolveStreamSymbols();

  // Resolve objects and properties introduced by stream/parallel expansion
  ASTFunctions::insertRequiredObjects(m_ctx->tree,
                                      m_ctx->system->getImportTrees());
  i2cConfigurator.lowerDeviceEntities();
  platformInit.overlayFrameworkDataTypes();
  ASTFunctions::fillDefaultProperties(m_ctx->tree);
  astNormalizer.hoistDeclarationChildren();
  ASTFunctions::processAnoymousDeclarations(m_ctx->tree);
  astNormalizer.lowerPreviousAccesses();
  streamExpander.expandValueRanges();

  if (m_ctx->systemConfig.testing) {
    platformInit.applyTestingOverrides();
    ASTFunctions::insertRequiredObjects(m_ctx->tree,
                                        m_ctx->system->getImportTrees());
    ASTFunctions::fillDefaultProperties(m_ctx->tree);
    ASTFunctions::processAnoymousDeclarations(m_ctx->tree);
  }

  m_ctx->system->injectResourceConfiguration(m_ctx->tree);

  astNormalizer.resolveConstants();
  astNormalizer.resolveSelfPropertyAccesses();
  astNormalizer.hoistDeclarationChildren();

  domainResolver.processDomains();
  connAnalyzer.storeDeclarations();

  connAnalyzer.analyzeConnections();
  connAnalyzer.analyzeParents();

  rateAndTypeResolver.setPortEntityAttributes({}, m_ctx->tree);
  rateAndTypeResolver.resolveRatesAndTypes({}, m_ctx->tree);
  i2cConfigurator.lowerDeviceEntities();
  typeCastResolver.resolveTypeCasting();
  rateAndTypeResolver.resolveDeclarationDataTypes();

  connAnalyzer.analyzePersistence();
  connAnalyzer.analyzeStreamDependencies();

  // Last, so these warnings never stop a pass that bails out on errors.
  if (m_ctx->system) {
    for (auto &warning : frameworkSupportWarnings(
             *m_ctx->system, m_ctx->striderootDir, m_ctx->tree)) {
      m_ctx->errors.push_back(std::move(warning));
    }
  }
}

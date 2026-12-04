/*
    Stride is licensed under the terms of the GNU Affero General Public License
   version 3.

    Copyright (C) 2022-2026 Andres Cabrera
    All rights reserved.
*/

#include "platforminitializer.hpp"
#include "stride/stridegen/clocktree.hpp"

#include "stride/parser/declarationnode.h"
#include "stride/parser/entitynode.h"
#include "stride/parser/importnode.h"
#include "stride/parser/listnode.h"
#include "stride/parser/propertynode.h"
#include "stride/parser/platformnode.h"
#include "stride/parser/valuenode.h"
#include "stride/utils/astfunctions.h"
#include "stride/utils/astquery.h"
#include "stride/utils/featureresolver.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <map>
#include <set>

using namespace strd;

void PlatformInitializer::initializeSystemAndPolicies() {
  std::vector<std::shared_ptr<ImportNode>> allImports =
      ASTQuery::getImportNodes(m_ctx.tree);
  std::vector<std::shared_ptr<ImportNode>> importList;
  for (const auto &imp : allImports) {
    auto cond = imp->getCompilerProperty("_feature_condition");
    if (!cond || FeatureResolver::isConditionMet(cond, m_ctx.featureConfig)) {
      importList.push_back(imp);
    }
  }
  std::vector<std::shared_ptr<SystemNode>> systems =
      ASTQuery::getSystemNodes(m_ctx.tree);

  std::vector<std::string> includePaths = m_ctx.extraIncludePaths;
  if (m_ctx.tree) {
    std::error_code ec;
    std::filesystem::path programPath = m_ctx.tree->getFilename();
    if (!programPath.empty()) {
      auto absolute = std::filesystem::absolute(programPath, ec);
      if (!ec && absolute.has_parent_path()) {
        includePaths.push_back(absolute.parent_path().generic_string());
      }
    }
  }

  ComponentDiscoveryOptions compOpts = m_ctx.componentOpts;
  if (compOpts.strideRoot.empty()) {
    compOpts.strideRoot = m_ctx.striderootDir;
  }

  if (!systems.empty()) {
    const auto &platformNode = systems.front();

    // Pre-discover hardware component folders so StrideSystem's includePaths
    // also covers boards/devices/cores from installed hardware components.
    ComponentRegistry preReg;
    preReg.discover(compOpts, nullptr);
    HardwareResolver resolver(m_ctx.striderootDir);
    resolver.addComponents(preReg);
    resolver.setAllowHardwareOverride(compOpts.allowHardwareOverride);
    for (const auto &group :
         resolver.libraryFolders(platformNode->platformName())) {
      for (const auto &folder : group) {
        for (const char *sub : {"boards", "devices", "cores"}) {
          const auto dir = std::filesystem::path(folder) / sub;
          if (std::filesystem::is_directory(dir)) {
            includePaths.push_back(dir.generic_string());
          }
        }
      }
    }

    m_ctx.system = std::make_shared<StrideSystem>(
        m_ctx.striderootDir, platformNode->platformName(),
        platformNode->majorVersion(), platformNode->minorVersion(), importList,
        m_ctx.featureConfig, includePaths, compOpts);
    m_ctx.system->setSystemConfiguration(m_ctx.systemConfig);

    std::string targetDev;
    if (!platformNode->hwPlatforms().empty()) {
      targetDev = platformNode->hwPlatforms().front();
    }
    m_ctx.policyManager.loadPlatform(m_ctx.striderootDir,
                                     platformNode->platformName(), targetDev);
  } else {
    m_ctx.system = std::make_shared<StrideSystem>(
        m_ctx.striderootDir, "", -1, -1, importList, m_ctx.featureConfig,
        includePaths, compOpts);
    m_ctx.policyManager.loadPlatform(m_ctx.striderootDir, "Desktop", "");
  }
}

void PlatformInitializer::processSystem() {
  std::vector<std::shared_ptr<ImportNode>> importList;
  for (const ASTNode &node : m_ctx.tree->getChildren()) {
    if (!node || node->getNodeType() != AST::Import) {
      continue;
    }
    auto import = std::static_pointer_cast<ImportNode>(node);
    auto cond = import->getCompilerProperty("_feature_condition");
    if (cond && !FeatureResolver::isConditionMet(cond, m_ctx.featureConfig)) {
      continue;
    }
    bool imported = false;
    for (const auto &existing : importList) {
      if (ASTQuery::getImportPath(existing) == ASTQuery::getImportPath(import) &&
          existing->importAlias() == import->importAlias()) {
        imported = true;
        break;
      }
    }
    if (!imported) {
      importList.push_back(import);
    }
  }

  if (m_ctx.system) {
    for (const auto &import : importList) {
      m_ctx.system->loadImportTree(ASTQuery::getImportPath(import),
                                   import->importAlias());
    }
    const std::string file = m_ctx.tree ? m_ctx.tree->getFilename() : "";
    for (const auto &err : m_ctx.system->getErrors()) {
      m_ctx.addError(LangError::SystemError, file, 0, {err}, LangError::Error);
    }
    for (const auto &warn : m_ctx.system->getWarnings()) {
      m_ctx.addError(LangError::SystemError, file, 0, {warn},
                     LangError::Warning);
    }

    if (!m_ctx.system->systemName().empty()) {
      auto platformDomain = m_ctx.system->getPlatformDomain();
      if (platformDomain) {
        std::string domainName = ASTQuery::getNodeName(platformDomain);
        auto existingDomain =
            ASTQuery::findDeclarationByName(domainName, {}, m_ctx.tree,
                                            platformDomain->getNamespaceList());
        if (!existingDomain) {
          for (const auto &objects : m_ctx.system->getImportTrees()) {
            auto domainDecl = ASTQuery::findDeclarationByName(
                domainName, {{nullptr, objects.second}}, nullptr,
                platformDomain->getNamespaceList());
            if (domainDecl) {
              m_ctx.tree->addChild(domainDecl);
              break;
            }
          }
        }
      }
    }
  }
}

const std::optional<ResolvedHardware> &
PlatformInitializer::ensureHardwareResolved() {
  if (m_ctx.hardwareResolved) {
    return m_ctx.resolvedHardware;
  }
  m_ctx.hardwareResolved = true;
  auto systems = ASTQuery::getSystemNodes(m_ctx.tree);
  if (systems.empty() || systems.front()->hwPlatforms().empty()) {
    return m_ctx.resolvedHardware;
  }
  auto systemNode = systems.front();
  HardwareResolver hardwareResolver(m_ctx.striderootDir);
  if (m_ctx.system) {
    hardwareResolver.addComponents(m_ctx.system->componentRegistry());
  }
  hardwareResolver.setAllowHardwareOverride(
      m_ctx.componentOpts.allowHardwareOverride);
  if (m_ctx.tree) {
    std::error_code ec;
    std::filesystem::path programPath = m_ctx.tree->getFilename();
    auto absolute = std::filesystem::absolute(programPath, ec);
    if (!ec && absolute.has_parent_path()) {
      hardwareResolver.addSearchDirectory(
          absolute.parent_path().generic_string());
    }
  }
  m_ctx.resolvedHardware = hardwareResolver.resolve(
      systemNode->platformName(), systemNode->hwPlatforms().front(),
      &m_ctx.hardwareResolveError);
  // The hardware files are read by name, not through the validator, so a
  // misspelled or unknown key would otherwise be dropped without a word.
  if (m_ctx.resolvedHardware) {
    for (const auto &error :
         hardwareResolver.checkHardware(*m_ctx.resolvedHardware)) {
      m_ctx.addError(LangError::InvalidHardware, error.file, error.line,
                     {error.message});
    }
    checkPlatformSupportsHardware(hardwareResolver, *systemNode,
                                  *m_ctx.resolvedHardware);
  }
  return m_ctx.resolvedHardware;
}

// `use AVR ... on BlinkRigSTM32F4Discovery` builds a board on a platform that
// can't run its chip. The board doesn't say which platform it is for, so the
// check asks the platforms: it fails when others list the board's device in
// supportedDevices and the used one doesn't. A platform with no Platform.stride
// or no device list (JIT, a test root), and a device no platform lists (a
// project's own chip), are left alone.
void PlatformInitializer::checkPlatformSupportsHardware(
    const HardwareResolver &resolver, const SystemNode &systemNode,
    const ResolvedHardware &hardware) {
  const std::string usedPlatform = systemNode.platformName();
  const auto supporting = resolver.platformsSupporting(hardware);
  if (supporting.empty() ||
      std::find(supporting.begin(), supporting.end(), usedPlatform) !=
          supporting.end()) {
    return;
  }
  const std::string platformFile = m_ctx.striderootDir + "/platforms/" +
                                   usedPlatform + "/Platform.stride";
  if (!std::filesystem::exists(platformFile)) {
    return;
  }
  bool listsDevices = false;
  if (auto tree = AST::parseFile(platformFile.c_str(), nullptr)) {
    for (const auto &child : tree->getChildren()) {
      if (child && child->getNodeType() == AST::Declaration &&
          std::static_pointer_cast<DeclarationNode>(child)->getEntityType() ==
              "platform") {
        listsDevices = std::static_pointer_cast<DeclarationNode>(child)
                           ->getPropertyValue("supportedDevices") != nullptr;
        break;
      }
    }
  }
  if (!listsDevices) {
    return;
  }
  std::string device = hardware.layerName(HardwareKind::Device);
  std::string list;
  for (const auto &platform : supporting) {
    list += (list.empty() ? "" : ", ") + platform;
  }
  m_ctx.addError(LangError::InvalidHardware, systemNode.getFilename(),
                 systemNode.getLine(),
                 {"platform '" + usedPlatform + "' does not support '" +
                  hardware.name() + "'" +
                  (device.empty() ? "" : " (device '" + device + "')") +
                  "; platforms that do: " + list});
}

void PlatformInitializer::declarePlatformConstants() {
  auto systems = ASTQuery::getSystemNodes(m_ctx.tree);
  if (systems.empty() || systems.front()->hwPlatforms().empty()) {
    return;
  }
  const std::string name = "PlatformClockFrequency";
  for (const auto &child : m_ctx.tree->getChildren()) {
    if (child && child->getNodeType() == AST::Declaration &&
        std::static_pointer_cast<DeclarationNode>(child)->getName() == name) {
      return;
    }
  }
  const auto &hardware = ensureHardwareResolved();
  if (!hardware) {
    return;
  }
  auto systemNode = systems.front();
  const std::string fileName = systemNode->getFilename();
  const char *file = fileName.c_str();
  const int line = systemNode->getLine();
  // From the clock tree when the hardware has one, so the constant is the
  // clock the hardware really runs at. A device built without its board
  // lacks the board's crystal, and gets no constant, as hardware without a
  // clock did before.
  const CoreClock core = coreClock(*hardware);
  if (!core.hz) {
    if (hasClockTree(*hardware) && !core.needsBoard) {
      m_ctx.addError(LangError::InvalidHardware, fileName, line,
                     {core.error});
    }
    return;
  }
  const std::optional<int64_t> clock = core.hz;
  auto properties = std::make_shared<ListNode>(file, line);
  properties->addChild(std::make_shared<PropertyNode>(
      "value", std::make_shared<ValueNode>(*clock, file, line), file, line));
  properties->addChild(std::make_shared<PropertyNode>(
      "type", std::make_shared<EntityNode>("UInt32", file, line), file, line));
  properties->addChild(std::make_shared<PropertyNode>(
      "meta",
      std::make_shared<ValueNode>(
          std::string("The core clock in Hz, from the hardware's clock tree "
                      "(or its clock)"),
          file, line),
      file, line));
  m_ctx.tree->addChild(std::make_shared<DeclarationNode>(name, "constant",
                                                         properties, file, line));

  // Every clock of the tree as PlatformClocks::<Node> in Hz, so a program
  // takes the clock its peripheral runs from (PlatformClocks::Apb1Timers
  // for a timer) instead of the core clock.
  if (!hasClockTree(*hardware)) {
    return;
  }
  const ClockTreeResult tree = evaluateClockTree(*hardware);
  if (!tree.ok) {
    return;
  }
  for (const auto &node : tree.nodes) {
    if (!node.hz || *node.hz > int64_t(UINT32_MAX)) {
      continue;
    }
    auto nodeProperties = std::make_shared<ListNode>(file, line);
    nodeProperties->addChild(std::make_shared<PropertyNode>(
        "value", std::make_shared<ValueNode>(*node.hz, file, line), file,
        line));
    nodeProperties->addChild(std::make_shared<PropertyNode>(
        "type", std::make_shared<EntityNode>("UInt32", file, line), file,
        line));
    nodeProperties->addChild(std::make_shared<PropertyNode>(
        "meta",
        std::make_shared<ValueNode>(
            "The " + node.kind + " " + node.name +
                " of the hardware's clock tree, in Hz",
            file, line),
        file, line));
    auto decl = std::make_shared<DeclarationNode>(node.name, "constant",
                                                  nodeProperties, file, line);
    auto scope = std::make_shared<ListNode>(file, line);
    scope->addChild(
        std::make_shared<ValueNode>(std::string("PlatformClocks"), file, line));
    decl->setCompilerProperty("namespaceTree", scope);
    m_ctx.tree->addChild(decl);
  }
}

void PlatformInitializer::overlayFrameworkDataTypes() {
  auto isDataType = [](const std::shared_ptr<DeclarationNode> &decl) {
    return decl->getEntityType() == "frameworkDataType" ||
           decl->getEntityType() == "alias";
  };
  auto hasFramework = [](const std::shared_ptr<DeclarationNode> &decl) {
    return decl->getCompilerProperty("framework") != nullptr;
  };

  std::map<std::string, std::shared_ptr<DeclarationNode>> frameworkTypes;
  for (const auto &objectsPair : m_ctx.system->getImportTrees()) {
    for (const auto &node : objectsPair.second) {
      if (!node || node->getNodeType() != AST::Declaration) {
        continue;
      }
      auto decl = std::static_pointer_cast<DeclarationNode>(node);
      if (isDataType(decl) && hasFramework(decl)) {
        frameworkTypes.emplace(decl->getName(), decl);
      }
    }
  }
  if (frameworkTypes.empty()) {
    return;
  }

  auto children = m_ctx.tree->getChildren();
  bool changed = false;
  std::set<std::string> present;
  for (auto &child : children) {
    if (!child || child->getNodeType() != AST::Declaration) {
      continue;
    }
    auto decl = std::static_pointer_cast<DeclarationNode>(child);
    if (!isDataType(decl)) {
      continue;
    }
    if (!hasFramework(decl)) {
      auto it = frameworkTypes.find(decl->getName());
      if (it != frameworkTypes.end() && !present.count(decl->getName())) {
        child = it->second;
        changed = true;
      }
    }
    present.insert(decl->getName());
  }
  if (!changed) {
    return;
  }
  m_ctx.tree->setChildren(children);
  ASTFunctions::insertRequiredObjects(m_ctx.tree,
                                      m_ctx.system->getImportTrees());
}

void PlatformInitializer::applyTestingOverrides() {
  auto treeChildren = m_ctx.tree->getChildren();
  for (const auto &platform : m_ctx.system->getFrameworks()) {
    const std::vector<ASTNode> &testingObjs =
        platform->getPlatformTestingObjects();
    for (auto &treeChild : treeChildren) {
      if (!treeChild || (treeChild->getNodeType() != AST::Declaration &&
                         treeChild->getNodeType() != AST::ArrayDeclaration)) {
        continue;
      }
      auto decl = std::static_pointer_cast<DeclarationNode>(treeChild);
      for (const ASTNode &testingObj : testingObjs) {
        if (!testingObj ||
            (testingObj->getNodeType() != AST::Declaration &&
             testingObj->getNodeType() != AST::ArrayDeclaration)) {
          std::cerr << "Unexpected node in testing file." << std::endl;
          continue;
        }
        auto testDecl = std::static_pointer_cast<DeclarationNode>(testingObj);
        if (decl->getName() == testDecl->getName()) {
          treeChild = testDecl;
          break;
        }
      }
    }
  }
  m_ctx.tree->setChildren(treeChildren);
}

/*
    Stride is licensed under the terms of the GNU Affero General Public License
    version 3.

    Copyright (C) 2026 Andres Cabrera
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
*/

#include "stride/stridegen/componentmanifest.hpp"

#include "stride/parser/ast.h"
#include "stride/parser/declarationnode.h"
#include "stride/parser/entitynode.h"
#include "stride/parser/listnode.h"
#include "stride/parser/valuenode.h"
#include "stride/utils/astquery.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <sstream>

namespace strd {

namespace {

std::vector<int> parseVersionParts(const std::string &v) {
  std::vector<int> parts;
  std::stringstream ss(v);
  std::string item;
  while (std::getline(ss, item, '.')) {
    if (item.empty()) {
      parts.push_back(0);
      continue;
    }
    int val = 0;
    for (char c : item) {
      if (!std::isdigit(static_cast<unsigned char>(c))) {
        break;
      }
      val = val * 10 + (c - '0');
    }
    parts.push_back(val);
  }
  while (parts.size() < 3) {
    parts.push_back(0);
  }
  return parts;
}

std::string stringValueOf(const ASTNode &node) {
  if (!node) {
    return {};
  }
  if (node->getNodeType() == AST::String) {
    return std::static_pointer_cast<ValueNode>(node)->getStringValue();
  }
  return ASTQuery::valueText(node);
}

bool switchValueOf(const ASTNode &node, bool defaultVal) {
  if (!node) {
    return defaultVal;
  }
  if (node->getNodeType() == AST::Switch) {
    return std::static_pointer_cast<ValueNode>(node)->getSwitchValue();
  }
  return defaultVal;
}

std::vector<std::string> stringListOf(const ASTNode &node) {
  std::vector<std::string> result;
  if (!node) {
    return result;
  }
  if (node->getNodeType() == AST::List) {
    for (const auto &child : node->getChildren()) {
      auto s = stringValueOf(child);
      if (!s.empty()) {
        result.push_back(s);
      }
    }
  } else {
    auto s = stringValueOf(node);
    if (!s.empty()) {
      result.push_back(s);
    }
  }
  return result;
}

bool parseComponentKindNode(const ASTNode &node, ComponentKind &out,
                            std::string &error) {
  if (!node) {
    out = ComponentKind::Code;
    return true;
  }
  if (node->getNodeType() != AST::Entity) {
    error = "Component.stride 'kind' must be a ComponentKind enum constant "
            "(ComponentKind::Code, ComponentKind::Hardware, or "
            "ComponentKind::Hybrid)";
    return false;
  }
  auto entity = std::static_pointer_cast<EntityNode>(node);
  const auto &ns = entity->getNamespaceList();
  const std::string &name = entity->getName();
  if (ns.size() != 1 || ns[0] != "ComponentKind") {
    error = "Component.stride 'kind' must use ComponentKind::* (got '" +
            ASTQuery::valueText(node) + "')";
    return false;
  }
  if (name == "Code") {
    out = ComponentKind::Code;
    return true;
  }
  if (name == "Hardware") {
    out = ComponentKind::Hardware;
    return true;
  }
  if (name == "Hybrid") {
    out = ComponentKind::Hybrid;
    return true;
  }
  error = "Unknown ComponentKind '" + name +
          "'; expected Code, Hardware, or Hybrid";
  return false;
}

VersionRequirement readVersionRequirement(const std::shared_ptr<DeclarationNode> &decl) {
  VersionRequirement req;
  req.minVersion = stringValueOf(decl->getPropertyValue("minVersion"));
  req.maxVersion = stringValueOf(decl->getPropertyValue("maxVersion"));
  req.maxInclusive = switchValueOf(decl->getPropertyValue("maxInclusive"), false);
  return req;
}

} // namespace

const char *componentKindName(ComponentKind kind) {
  switch (kind) {
  case ComponentKind::Code:
    return "ComponentKind::Code";
  case ComponentKind::Hardware:
    return "ComponentKind::Hardware";
  case ComponentKind::Hybrid:
    return "ComponentKind::Hybrid";
  }
  return "ComponentKind::Code";
}

std::string ComponentManifest::srcDir() const {
  return (std::filesystem::path(rootDir) / "src").generic_string();
}

std::string ComponentManifest::hardwareDir() const {
  return (std::filesystem::path(rootDir) / "hardware").generic_string();
}

std::string ComponentManifest::platformsDir() const {
  return (std::filesystem::path(rootDir) / "platforms").generic_string();
}

std::string ComponentManifest::frameworksDir() const {
  return (std::filesystem::path(rootDir) / "frameworks").generic_string();
}

std::string ComponentManifest::nativeDir() const {
  return (std::filesystem::path(rootDir) / "native").generic_string();
}

int compareVersions(const std::string &a, const std::string &b) {
  auto pa = parseVersionParts(a);
  auto pb = parseVersionParts(b);
  const size_t n = std::max(pa.size(), pb.size());
  pa.resize(n, 0);
  pb.resize(n, 0);
  for (size_t i = 0; i < n; ++i) {
    if (pa[i] < pb[i]) {
      return -1;
    }
    if (pa[i] > pb[i]) {
      return 1;
    }
  }
  return 0;
}

bool satisfiesVersion(const std::string &version, const VersionRequirement &req) {
  if (!req.minVersion.empty() && compareVersions(version, req.minVersion) < 0) {
    return false;
  }
  if (!req.maxVersion.empty()) {
    int cmp = compareVersions(version, req.maxVersion);
    if (req.maxInclusive ? (cmp > 0) : (cmp >= 0)) {
      return false;
    }
  }
  return true;
}

bool parseComponentManifest(const std::string &manifestPath,
                            ComponentManifest &out, std::string &error) {
  if (!std::filesystem::exists(manifestPath) ||
      !std::filesystem::is_regular_file(manifestPath)) {
    error = "Component manifest not found: " + manifestPath;
    return false;
  }

  ASTNode tree = AST::parseFile(manifestPath.c_str(), nullptr);
  if (!tree) {
    error = "Failed to parse Component.stride: " + manifestPath;
    return false;
  }

  std::shared_ptr<DeclarationNode> manifestDecl;
  for (const auto &child : tree->getChildren()) {
    if (child && child->getNodeType() == AST::Declaration) {
      auto decl = std::static_pointer_cast<DeclarationNode>(child);
      if (decl->getEntityType() == "componentManifest") {
        manifestDecl = decl;
        break;
      }
    }
  }

  if (!manifestDecl) {
    error = "No 'componentManifest' declaration found in " + manifestPath;
    return false;
  }

  out = ComponentManifest{};
  out.manifestPath = std::filesystem::path(manifestPath).generic_string();
  out.rootDir =
      std::filesystem::path(manifestPath).parent_path().generic_string();

  out.name = stringValueOf(manifestDecl->getPropertyValue("name"));
  if (out.name.empty()) {
    out.name = manifestDecl->getName();
  }
  if (out.name.empty()) {
    error = "Component.stride must specify 'name'";
    return false;
  }

  out.version = stringValueOf(manifestDecl->getPropertyValue("componentVersion"));
  if (out.version.empty()) {
    out.version = stringValueOf(manifestDecl->getPropertyValue("version"));
  }
  if (out.version.empty()) {
    error = "Component.stride for '" + out.name +
            "' must specify 'componentVersion'";
    return false;
  }

  if (!parseComponentKindNode(manifestDecl->getPropertyValue("kind"), out.kind,
                              error)) {
    return false;
  }

  out.namespaceName = stringValueOf(manifestDecl->getPropertyValue("namespace"));
  out.minStrideVersion =
      stringValueOf(manifestDecl->getPropertyValue("minStrideVersion"));
  out.maxStrideVersion =
      stringValueOf(manifestDecl->getPropertyValue("maxStrideVersion"));
  out.license = stringValueOf(manifestDecl->getPropertyValue("license"));
  out.entry = stringValueOf(manifestDecl->getPropertyValue("entry"));
  out.exports = stringListOf(manifestDecl->getPropertyValue("exports"));
  out.strictExports =
      switchValueOf(manifestDecl->getPropertyValue("strictExports"), true);
  out.systemDependencies =
      stringListOf(manifestDecl->getPropertyValue("systemDependencies"));
  out.requiredTools =
      stringListOf(manifestDecl->getPropertyValue("requiredTools"));
  out.features = stringListOf(manifestDecl->getPropertyValue("features"));
  out.defaultFeatures =
      stringListOf(manifestDecl->getPropertyValue("defaultFeatures"));
  out.native = switchValueOf(manifestDecl->getPropertyValue("native"), false);
  auto abi = stringValueOf(manifestDecl->getPropertyValue("nativeAbi"));
  if (!abi.empty()) {
    out.nativeAbi = abi;
  }

  // Validate frameworks: must be a list of `frameworkRequirement` entities.
  if (auto fwNode = manifestDecl->getPropertyValue("frameworks")) {
    if (fwNode->getNodeType() != AST::List) {
      error = "Component.stride 'frameworks' must be a list of "
              "frameworkRequirement entities";
      return false;
    }
    for (const auto &item : fwNode->getChildren()) {
      if (!item || item->getNodeType() != AST::Declaration ||
          std::static_pointer_cast<DeclarationNode>(item)->getEntityType() !=
              "frameworkRequirement") {
        error = "Component.stride 'frameworks' only accepts "
                "'frameworkRequirement' entities";
        return false;
      }
      auto fwDecl = std::static_pointer_cast<DeclarationNode>(item);
      FrameworkRequirement req;
      req.framework = stringValueOf(fwDecl->getPropertyValue("framework"));
      if (req.framework.empty()) {
        req.framework = fwDecl->getName();
      }
      if (req.framework.empty()) {
        error = "frameworkRequirement must specify 'framework'";
        return false;
      }
      req.version = readVersionRequirement(fwDecl);
      out.frameworks.push_back(std::move(req));
    }
  }

  // Validate dependencies: must be a list of `componentRequirement` entities.
  if (auto depsNode = manifestDecl->getPropertyValue("dependencies")) {
    if (depsNode->getNodeType() != AST::List) {
      error = "Component.stride 'dependencies' must be a list of "
              "componentRequirement entities";
      return false;
    }
    for (const auto &item : depsNode->getChildren()) {
      if (!item || item->getNodeType() != AST::Declaration ||
          std::static_pointer_cast<DeclarationNode>(item)->getEntityType() !=
              "componentRequirement") {
        error = "Component.stride 'dependencies' only accepts "
                "'componentRequirement' entities";
        return false;
      }
      auto depDecl = std::static_pointer_cast<DeclarationNode>(item);
      ComponentRequirement req;
      req.name = stringValueOf(depDecl->getPropertyValue("name"));
      if (req.name.empty()) {
        req.name = depDecl->getName();
      }
      if (req.name.empty()) {
        error = "componentRequirement must specify 'name'";
        return false;
      }
      req.version = readVersionRequirement(depDecl);
      out.dependencies.push_back(std::move(req));
    }
  }

  // Parse nativeTargets if present.
  if (auto targetsNode = manifestDecl->getPropertyValue("nativeTargets")) {
    if (targetsNode->getNodeType() == AST::List) {
      for (const auto &item : targetsNode->getChildren()) {
        if (!item || item->getNodeType() != AST::Declaration) {
          continue;
        }
        auto tDecl = std::static_pointer_cast<DeclarationNode>(item);
        NativeTargetSpec spec;
        spec.triple = stringValueOf(tDecl->getPropertyValue("triple"));
        if (spec.triple.empty()) {
          spec.triple = tDecl->getName();
        }
        spec.mcu = stringValueOf(tDecl->getPropertyValue("mcu"));
        spec.jitPath = stringValueOf(tDecl->getPropertyValue("jit"));
        spec.aotPath = stringValueOf(tDecl->getPropertyValue("aot"));
        spec.systemLibs = stringListOf(tDecl->getPropertyValue("systemLibs"));
        if (!spec.triple.empty()) {
          out.nativeTargets.push_back(std::move(spec));
        }
      }
    }
  }

  if (out.providesCode() && out.namespaceName.empty() &&
      std::filesystem::exists(out.srcDir())) {
    error = "Code/Hybrid component '" + out.name +
            "' with src/ must specify 'namespace'";
    return false;
  }

  return true;
}

} // namespace strd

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

#include "stride/stridegen/componentregistry.hpp"

#include "stride/parser/ast.h"
#include "stride/parser/declarationnode.h"
#include "stride/parser/valuenode.h"
#include "stride/utils/astfunctions.h"
#include "stride/utils/astquery.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <set>
#include <sstream>

namespace strd {

namespace {

std::vector<std::string> splitSearchPath(const std::string &raw) {
  std::vector<std::string> out;
#if defined(_WIN32)
  const char sep = ';';
#else
  const char sep = ':';
#endif
  std::stringstream ss(raw);
  std::string item;
  while (std::getline(ss, item, sep)) {
    if (!item.empty()) {
      out.push_back(item);
    }
  }
  return out;
}

} // namespace

std::string ComponentRegistry::defaultUserStrideDir() {
  if (const char *strideHome = std::getenv("STRIDE_HOME")) {
    if (*strideHome != '\0') {
      return std::filesystem::path(strideHome).generic_string();
    }
  }
#if defined(_WIN32)
  if (const char *localApp = std::getenv("LOCALAPPDATA")) {
    return (std::filesystem::path(localApp) / "Stride").generic_string();
  }
  if (const char *userProfile = std::getenv("USERPROFILE")) {
    return (std::filesystem::path(userProfile) / ".stride").generic_string();
  }
#else
  if (const char *home = std::getenv("HOME")) {
    return (std::filesystem::path(home) / ".stride").generic_string();
  }
#endif
  return {};
}

std::string ComponentRegistry::defaultUserComponentsDir() {
  std::string base = defaultUserStrideDir();
  if (base.empty()) {
    return {};
  }
  return (std::filesystem::path(base) / "components").generic_string();
}

std::string
ComponentRegistry::findLocalEnvironmentDir(const std::string &startDir) {
  std::error_code ec;
  std::filesystem::path cur =
      startDir.empty() ? std::filesystem::current_path(ec)
                       : std::filesystem::path(startDir);
  if (ec || cur.empty()) {
    return {};
  }
  while (true) {
    auto candidate = cur / ".stride_env";
    if (std::filesystem::exists(candidate, ec) &&
        std::filesystem::is_directory(candidate, ec)) {
      return candidate.generic_string();
    }
    auto parent = cur.parent_path();
    if (parent.empty() || parent == cur) {
      break;
    }
    cur = parent;
  }
  return {};
}

void ComponentRegistry::loadEnvConfig(const std::string &envDir) {
  EnvironmentConfig cfg;
  cfg.envRoot = std::filesystem::path(envDir).generic_string();
  auto envManifest = std::filesystem::path(envDir) / "Env.stride";
  if (std::filesystem::exists(envManifest) &&
      std::filesystem::is_regular_file(envManifest)) {
    if (auto tree = AST::parseFile(envManifest.generic_string().c_str(), nullptr)) {
      for (const auto &child : tree->getChildren()) {
        if (child && child->getNodeType() == AST::Declaration) {
          auto decl = std::static_pointer_cast<DeclarationNode>(child);
          if (auto iso = decl->getPropertyValue("isolated")) {
            if (iso->getNodeType() == AST::Switch) {
              cfg.isolated =
                  std::static_pointer_cast<ValueNode>(iso)->getSwitchValue();
            }
          }
          if (auto ver = decl->getPropertyValue("strideVersion")) {
            cfg.strideVersion = ASTQuery::valueText(ver);
          }
          break;
        }
      }
    }
  }
  m_activeEnv = cfg;
}

bool ComponentRegistry::addComponentDir(const std::string &dir,
                                        std::string &error) {
  std::filesystem::path manifestPath =
      std::filesystem::path(dir) / "Component.stride";
  ComponentManifest manifest;
  if (!parseComponentManifest(manifestPath.generic_string(), manifest, error)) {
    return false;
  }
  for (const auto &existing : m_components) {
    if (existing.name == manifest.name &&
        existing.version == manifest.version) {
      return true;
    }
  }
  m_components.push_back(std::move(manifest));
  return true;
}

void ComponentRegistry::scanSearchRoot(const std::string &rootDir,
                                       std::vector<std::string> *errors) {
  if (rootDir.empty()) {
    return;
  }
  std::error_code ec;
  std::filesystem::path root(rootDir);
  if (!std::filesystem::exists(root, ec) ||
      !std::filesystem::is_directory(root, ec)) {
    return;
  }

  // Case 1: rootDir itself is a component directory (<rootDir>/Component.stride)
  if (std::filesystem::exists(root / "Component.stride", ec)) {
    std::string err;
    if (!addComponentDir(root.generic_string(), err) && errors) {
      errors->push_back(err);
    }
    return;
  }

  // Case 2: <rootDir>/<name>/Component.stride or
  // <rootDir>/<name>/<version>/Component.stride
  for (const auto &entry : ASTFunctions::sortedDirectoryEntries(root)) {
    if (!entry.is_directory(ec)) {
      continue;
    }
    if (std::filesystem::exists(entry.path() / "Component.stride", ec)) {
      std::string err;
      if (!addComponentDir(entry.path().generic_string(), err) && errors) {
        errors->push_back(err);
      }
      continue;
    }
    for (const auto &verEntry :
         ASTFunctions::sortedDirectoryEntries(entry.path())) {
      if (!verEntry.is_directory(ec)) {
        continue;
      }
      if (std::filesystem::exists(verEntry.path() / "Component.stride", ec)) {
        std::string err;
        if (!addComponentDir(verEntry.path().generic_string(), err) && errors) {
          errors->push_back(err);
        }
      }
    }
  }
}

bool ComponentRegistry::discover(const ComponentDiscoveryOptions &opts,
                                 std::vector<std::string> *errors) {
  m_components.clear();
  m_activeEnv.reset();

  if (opts.noExternalLibs) {
    return true;
  }

  std::string envDir = opts.envDir;
  if (envDir.empty()) {
    if (const char *envVar = std::getenv("STRIDE_ENV")) {
      envDir = envVar;
    }
  }
  if (envDir.empty()) {
    envDir = findLocalEnvironmentDir({});
  }
  if (!envDir.empty() && std::filesystem::exists(envDir)) {
    loadEnvConfig(envDir);
    scanSearchRoot(
        (std::filesystem::path(envDir) / "components").generic_string(),
        errors);
  }

  const bool isolated = m_activeEnv && m_activeEnv->isolated;

  if (!isolated && opts.includeGlobalUser) {
    scanSearchRoot(defaultUserComponentsDir(), errors);
  }

  if (!isolated && opts.includeStrideRootComponents &&
      !opts.strideRoot.empty()) {
    scanSearchRoot(
        (std::filesystem::path(opts.strideRoot) / "components")
            .generic_string(),
        errors);
  }

  if (const char *compPath = std::getenv("STRIDE_COMPONENT_PATH")) {
    for (const auto &p : splitSearchPath(compPath)) {
      scanSearchRoot(p, errors);
    }
  }

  for (const auto &p : opts.libPaths) {
    scanSearchRoot(p, errors);
  }

  for (const auto &explicitSpec : opts.explicitComponents) {
    if (explicitSpec.empty()) {
      continue;
    }
    std::error_code ec;
    if (std::filesystem::exists(explicitSpec, ec) &&
        std::filesystem::is_directory(explicitSpec, ec)) {
      std::string err;
      if (!addComponentDir(explicitSpec, err) && errors) {
        errors->push_back(err);
      }
    }
  }

  return errors ? errors->empty() : true;
}

std::optional<ComponentManifest>
ComponentRegistry::findComponent(const std::string &name,
                                 const VersionRequirement &req) const {
  std::optional<ComponentManifest> best;
  for (const auto &comp : m_components) {
    if (comp.name != name) {
      continue;
    }
    if (!satisfiesVersion(comp.version, req)) {
      continue;
    }
    if (!best || compareVersions(comp.version, best->version) > 0) {
      best = comp;
    }
  }
  return best;
}

std::vector<ComponentManifest>
ComponentRegistry::findByNamespace(const std::string &namespaceName) const {
  std::map<std::string, ComponentManifest> latestByName;
  for (const auto &comp : m_components) {
    if (!comp.providesCode() || comp.namespaceName != namespaceName) {
      continue;
    }
    auto it = latestByName.find(comp.name);
    if (it == latestByName.end() ||
        compareVersions(comp.version, it->second.version) > 0) {
      latestByName[comp.name] = comp;
    }
  }
  std::vector<ComponentManifest> out;
  for (auto &kv : latestByName) {
    out.push_back(std::move(kv.second));
  }
  return out;
}

std::vector<ComponentManifest> ComponentRegistry::hardwareComponents() const {
  std::map<std::string, ComponentManifest> latestByName;
  for (const auto &comp : m_components) {
    if (!comp.providesHardware()) {
      continue;
    }
    auto it = latestByName.find(comp.name);
    if (it == latestByName.end() ||
        compareVersions(comp.version, it->second.version) > 0) {
      latestByName[comp.name] = comp;
    }
  }
  std::vector<ComponentManifest> out;
  for (auto &kv : latestByName) {
    out.push_back(std::move(kv.second));
  }
  return out;
}

std::vector<ComponentManifest> ComponentRegistry::frameworkComponents() const {
  std::map<std::string, ComponentManifest> latestByName;
  for (const auto &comp : m_components) {
    if (!comp.providesFramework()) {
      continue;
    }
    auto it = latestByName.find(comp.name);
    if (it == latestByName.end() ||
        compareVersions(comp.version, it->second.version) > 0) {
      latestByName[comp.name] = comp;
    }
  }
  std::vector<ComponentManifest> out;
  for (auto &kv : latestByName) {
    out.push_back(std::move(kv.second));
  }
  return out;
}

bool ComponentRegistry::checkFrameworkCompatibility(
    const ComponentManifest &manifest,
    const std::vector<std::pair<std::string, std::string>>
        &activeFrameworkChain,
    std::string &error) {
  if (manifest.frameworks.empty()) {
    return true;
  }
  for (const auto &req : manifest.frameworks) {
    for (const auto &[fwName, fwVer] : activeFrameworkChain) {
      if (req.framework == fwName && satisfiesVersion(fwVer, req.version)) {
        return true;
      }
    }
  }
  error = "Component '" + manifest.name + "' (" + manifest.version +
          ") is not compatible with active framework(s)";
  return false;
}

} // namespace strd

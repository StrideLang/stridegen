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

#include "stride/stridegen/toolmanager.hpp"
#include "stride/stridegen/componentregistry.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

#include "stride/parser/declarationnode.h"
#include "stride/parser/entitynode.h"
#include "stride/parser/valuenode.h"
#include "stride/utils/astquery.h"
#include "stride/utils/logger.h"

using namespace strd;

namespace {

const char *currentPlatformName() {
#if defined(_WIN32) || defined(Q_OS_WINDOWS)
  return "Windows";
#elif defined(__APPLE__) || defined(Q_OS_MACOS)
  return "macOS";
#elif defined(__linux__) || defined(Q_OS_LINUX)
  return "Linux";
#else
  return "";
#endif
}

bool matchesCurrentPlatform(const std::shared_ptr<DeclarationNode> &decl) {
  auto platformsNode = decl ? decl->getPropertyValue("platforms") : nullptr;
  if (!platformsNode || platformsNode->getNodeType() != AST::List) {
    return true;
  }
  const std::string host = currentPlatformName();
  if (host.empty()) {
    return false;
  }
  for (const auto &osNode : platformsNode->getChildren()) {
    if (osNode && osNode->getNodeType() == AST::String &&
        std::static_pointer_cast<ValueNode>(osNode)->getStringValue() == host) {
      return true;
    }
  }
  return false;
}

std::string expandUserHome(std::string path) {
  auto pos = path.find('~');
  if (pos == std::string::npos) {
    return path;
  }
#if defined(_WIN32)
  const char *home = std::getenv("USERPROFILE");
#else
  const char *home = std::getenv("HOME");
#endif
  if (!home) {
    return path;
  }
  path.replace(pos, 1, home);
  return path;
}

std::string toGenericPath(const std::string &raw) {
  if (raw.empty()) {
    return {};
  }
  return std::filesystem::path(raw).generic_string();
}

std::string sanitizeDeclName(const std::string &raw, const std::string &suffix,
                             std::set<std::string> &used) {
  std::string out;
  for (char c : raw) {
    if (std::isalnum(static_cast<unsigned char>(c)) || c == '_') {
      out.push_back(c);
    } else {
      out.push_back('_');
    }
  }
  if (!suffix.empty()) {
    out.push_back('_');
    for (char c : suffix) {
      if (std::isalnum(static_cast<unsigned char>(c)) || c == '_') {
        out.push_back(c);
      } else {
        out.push_back('_');
      }
    }
  }
  if (out.empty()) {
    out = "Entry";
  }
  if (!std::isupper(static_cast<unsigned char>(out[0]))) {
    if (std::islower(static_cast<unsigned char>(out[0]))) {
      out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    } else {
      out = "T_" + out;
    }
  }
  std::string candidate = out;
  int n = 2;
  while (used.count(candidate)) {
    candidate = out + "_" + std::to_string(n++);
  }
  used.insert(candidate);
  return candidate;
}

std::vector<std::string> readStringList(const ASTNode &node) {
  std::vector<std::string> out;
  if (!node) {
    return out;
  }
  if (node->getNodeType() == AST::List) {
    for (const auto &child : node->getChildren()) {
      if (child && child->getNodeType() == AST::String) {
        out.push_back(
            std::static_pointer_cast<ValueNode>(child)->getStringValue());
      }
    }
  } else if (node->getNodeType() == AST::String) {
    out.push_back(std::static_pointer_cast<ValueNode>(node)->getStringValue());
  }
  return out;
}

std::map<std::string, std::string> readEnvVarsNode(const ASTNode &node) {
  std::map<std::string, std::string> out;
  if (!node) {
    return out;
  }
  auto parseItem = [&](const ASTNode &item) {
    if (!item) {
      return;
    }
    if (item->getNodeType() == AST::String) {
      std::string s =
          std::static_pointer_cast<ValueNode>(item)->getStringValue();
      auto eq = s.find('=');
      if (eq != std::string::npos && eq > 0) {
        out[s.substr(0, eq)] = s.substr(eq + 1);
      }
    } else if (item->getNodeType() == AST::Declaration) {
      auto d = std::static_pointer_cast<DeclarationNode>(item);
      std::string k = ASTQuery::stringProperty(d, "key");
      std::string v = ASTQuery::stringProperty(d, "value");
      if (!k.empty()) {
        out[k] = v;
      }
    }
  };
  if (node->getNodeType() == AST::List) {
    for (const auto &child : node->getChildren()) {
      parseItem(child);
    }
  } else {
    parseItem(node);
  }
  return out;
}

bool readSwitch(const std::shared_ptr<DeclarationNode> &decl,
                const std::string &prop, bool defaultVal) {
  auto n = decl ? decl->getPropertyValue(prop) : nullptr;
  if (n && n->getNodeType() == AST::Switch) {
    return std::static_pointer_cast<ValueNode>(n)->getSwitchValue();
  }
  return defaultVal;
}

std::string readTextProp(const std::shared_ptr<DeclarationNode> &decl,
                         const std::string &prop) {
  auto n = decl ? decl->getPropertyValue(prop) : nullptr;
  if (!n) {
    return {};
  }
  if (n->getNodeType() == AST::String) {
    return std::static_pointer_cast<ValueNode>(n)->getStringValue();
  }
  return ASTQuery::valueText(n);
}

template <typename TemplateT>
std::shared_ptr<TemplateT>
parseTemplateDecl(const std::shared_ptr<DeclarationNode> &decl) {
  auto tpl = std::make_shared<TemplateT>();
  tpl->strideName = decl->getName();
  tpl->displayName = ASTQuery::stringProperty(decl, "displayName");
  tpl->output = readTextProp(decl, "output");
  if (tpl->output.empty()) {
    tpl->output = tpl->strideName;
  }
  tpl->meta = ASTQuery::stringProperty(decl, "meta");
  return tpl;
}

std::string findExecutable(const ToolSearch &search) {
  std::error_code ec;
  if (!search.envVar.empty()) {
    if (const char *envVal = std::getenv(search.envVar.c_str());
        envVal && *envVal) {
      std::filesystem::path p(envVal);
      if (std::filesystem::is_regular_file(p, ec)) {
        return p.generic_string();
      }
      if (!search.nameRegex.empty() && std::filesystem::is_directory(p, ec)) {
        auto candidate = p / search.nameRegex;
        if (std::filesystem::exists(candidate, ec)) {
          return candidate.generic_string();
        }
        auto binCand = p / "bin" / search.nameRegex;
        if (std::filesystem::exists(binCand, ec)) {
          return binCand.generic_string();
        }
      }
    }
  }
  if (search.nameRegex.empty()) {
    return {};
  }
  std::filesystem::path fi(search.nameRegex);
  if (fi.is_absolute() && std::filesystem::exists(fi, ec)) {
    return fi.generic_string();
  }
  if (!search.rootPathRegex.empty()) {
    std::filesystem::path root = expandUserHome(search.rootPathRegex);
    std::filesystem::path candidate = root / search.nameRegex;
    if (std::filesystem::exists(candidate, ec)) {
      return candidate.generic_string();
    }
  }
  const char *pathEnv = std::getenv("PATH");
  if (!pathEnv) {
    return {};
  }
#if defined(_WIN32)
  const char delim = ';';
#else
  const char delim = ':';
#endif
  std::stringstream ss(pathEnv);
  std::string token;
  while (std::getline(ss, token, delim)) {
    if (token.empty()) {
      continue;
    }
    std::filesystem::path candidate =
        std::filesystem::path(token) / search.nameRegex;
    if (std::filesystem::exists(candidate, ec)) {
      return candidate.generic_string();
    }
  }
  return {};
}

std::string escapeQuote(const std::string &s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    switch (c) {
    case '\\': out += "\\\\"; break;
    case '"':  out += "\\\""; break;
    case '\n': out += "\\n"; break;
    case '\r': out += "\\r"; break;
    case '\t': out += "\\t"; break;
    default:   out.push_back(c); break;
    }
  }
  return out;
}

void writeStringListProp(std::ofstream &f, const std::string &prop,
                         const std::vector<std::string> &items) {
  if (items.empty()) {
    return;
  }
  f << "  " << prop << ": [";
  for (size_t i = 0; i < items.size(); ++i) {
    if (i > 0) {
      f << ", ";
    }
    f << "\"" << escapeQuote(items[i]) << "\"";
  }
  f << "]\n";
}

void writeEnvVarsProp(std::ofstream &f,
                      const std::map<std::string, std::string> &envVars) {
  if (envVars.empty()) {
    return;
  }
  std::vector<std::string> pairs;
  pairs.reserve(envVars.size());
  for (const auto &[k, v] : envVars) {
    pairs.push_back(k + "=" + v);
  }
  writeStringListProp(f, "envVars", pairs);
}

std::string detectPythonBin(const std::string &pathOrRoot) {
  std::error_code ec;
  std::filesystem::path p(pathOrRoot);
  if (std::filesystem::is_regular_file(p, ec)) {
    return p.generic_string();
  }
#if defined(_WIN32)
  auto scriptsPy = p / "Scripts" / "python.exe";
  if (std::filesystem::exists(scriptsPy, ec)) {
    return scriptsPy.generic_string();
  }
  auto rootPy = p / "python.exe";
  if (std::filesystem::exists(rootPy, ec)) {
    return rootPy.generic_string();
  }
#else
  auto binPy = p / "bin" / "python";
  if (std::filesystem::exists(binPy, ec)) {
    return binPy.generic_string();
  }
  auto binPy3 = p / "bin" / "python3";
  if (std::filesystem::exists(binPy3, ec)) {
    return binPy3.generic_string();
  }
#endif
  return p.generic_string();
}

} // namespace

ToolManager::ToolManager(std::string strideRoot, std::string userDirOverride,
                         std::string envDirOverride)
    : m_strideRoot(std::move(strideRoot)),
      m_userStrideDir(std::move(userDirOverride)),
      m_envDir(std::move(envDirOverride)) {
  readTemplates();
  readLocalConfigs();
}

std::string ToolManager::effectiveUserStrideDir() const {
  if (!m_userStrideDir.empty()) {
    return m_userStrideDir;
  }
  return ComponentRegistry::defaultUserStrideDir();
}

std::string ToolManager::effectiveEnvDir() const {
  if (!m_envDir.empty()) {
    return m_envDir;
  }
  if (const char *active = std::getenv("STRIDE_ENV"); active && *active) {
    return std::string(active);
  }
  return ComponentRegistry::findLocalEnvironmentDir({});
}

std::string ToolManager::userInstallationsFile() const {
  std::string userDir = effectiveUserStrideDir();
  if (userDir.empty()) {
    return {};
  }
  return (std::filesystem::path(userDir) / "local" / "installations.stride")
      .generic_string();
}

std::string ToolManager::projectInstallationsFile() const {
  std::string envDir = effectiveEnvDir();
  if (envDir.empty()) {
    return {};
  }
  return (std::filesystem::path(envDir) / "local.stride").generic_string();
}

std::string ToolManager::findTool(const std::string &key) const {
  auto it = localTools.find(key);
  return it != localTools.end() ? it->second : std::string();
}

std::string ToolManager::findPath(const std::string &key) const {
  auto it = localPaths.find(key);
  return it != localPaths.end() ? it->second : std::string();
}

const ToolInstallation *
ToolManager::findToolInstallation(const std::string &key) const {
  const ToolInstallation *fallback = nullptr;
  for (const auto &t : toolInstallations) {
    if (t.name == key || t.toolTemplate == key) {
      if (t.active) {
        return &t;
      }
      if (!fallback) {
        fallback = &t;
      }
    }
  }
  return fallback;
}

const PathInstallation *
ToolManager::findPathInstallation(const std::string &key) const {
  const PathInstallation *fallback = nullptr;
  for (const auto &p : pathInstallations) {
    if (p.name == key || p.pathTemplate == key) {
      if (p.active) {
        return &p;
      }
      if (!fallback) {
        fallback = &p;
      }
    }
  }
  return fallback;
}

const PythonInstallation *
ToolManager::findPythonInstallation(const std::string &profileName) const {
  if (!profileName.empty()) {
    for (const auto &py : pythonInstallations) {
      if (py.name == profileName) {
        return &py;
      }
    }
    return nullptr;
  }
  for (const auto &py : pythonInstallations) {
    if (py.isDefault) {
      return &py;
    }
  }
  if (!pythonInstallations.empty()) {
    return &pythonInstallations.front();
  }
  return nullptr;
}

std::string ToolManager::defaultPythonExecutable() const {
  if (const auto *py = findPythonInstallation()) {
    if (!py->executable.empty()) {
      return py->executable;
    }
    if (!py->envRoot.empty()) {
      return detectPythonBin(py->envRoot);
    }
  }
  return {};
}

void ToolManager::readTemplates() {
  toolTemplates.clear();
  toolSearches.clear();
  pathTemplates.clear();
  pathSearches.clear();
  manualProvisions.clear();
  downloadSpecs.clear();

  m_providerRegistry.loadFromStrideRoot(m_strideRoot);

  if (m_strideRoot.empty()) {
    return;
  }
  readTemplatesFromDir(
      (std::filesystem::path(m_strideRoot) / "tools").generic_string());
}

void ToolManager::readTemplatesFromDir(const std::string &toolsDir) {
  std::error_code ec;
  std::filesystem::path rootDir(toolsDir);
  if (toolsDir.empty() || !std::filesystem::exists(rootDir, ec) ||
      !std::filesystem::is_directory(rootDir, ec)) {
    return;
  }

  for (const auto &file : std::filesystem::directory_iterator(rootDir, ec)) {
    if (ec || !file.is_regular_file(ec) ||
        file.path().extension() != ".stride") {
      continue;
    }
    auto tree = AST::parseFile(file.path().generic_string().c_str());
    if (!tree) {
      LOG_ERROR() << "Error parsing tool file: " << file.path() << std::endl;
      continue;
    }
    for (const auto &child : tree->getChildren()) {
      if (!child || child->getNodeType() != AST::Declaration) {
        continue;
      }
      auto decl = std::static_pointer_cast<DeclarationNode>(child);
      const auto &et = decl->getEntityType();
      if (et == "toolTemplate") {
        if (matchesCurrentPlatform(decl)) {
          toolTemplates.push_back(parseTemplateDecl<ToolTemplate>(decl));
        }
      } else if (et == "pathTemplate") {
        if (matchesCurrentPlatform(decl)) {
          pathTemplates.push_back(parseTemplateDecl<PathTemplate>(decl));
        }
      } else if (et == "toolSearch") {
        if (matchesCurrentPlatform(decl)) {
          std::string tplName = readTextProp(decl, "toolTemplate");
          if (tplName.empty()) {
            LOG_ERROR() << "Missing toolTemplate in toolSearch" << std::endl;
            continue;
          }
          auto search = std::make_shared<ToolSearch>();
          search->rootPathRegex =
              ASTQuery::stringProperty(decl, "rootPathRegex");
          search->nameRegex = ASTQuery::stringProperty(decl, "nameRegex");
          search->envVar = ASTQuery::stringProperty(decl, "envVar");
          search->expectedFiles =
              readStringList(decl->getPropertyValue("expectedFiles"));
          toolSearches[tplName] = std::move(search);
        }
      } else if (et == "pathSearch") {
        if (matchesCurrentPlatform(decl)) {
          std::string tplName = readTextProp(decl, "pathTemplate");
          if (tplName.empty()) {
            LOG_ERROR() << "Missing pathTemplate in pathSearch" << std::endl;
            continue;
          }
          auto search = std::make_shared<PathSearch>();
          search->rootPathRegex =
              ASTQuery::stringProperty(decl, "rootPathRegex");
          search->envVar = ASTQuery::stringProperty(decl, "envVar");
          search->expectedFiles =
              readStringList(decl->getPropertyValue("expectedFiles"));
          pathSearches[tplName] = std::move(search);
        }
      } else if (et == "toolManualProvision") {
        if (matchesCurrentPlatform(decl)) {
          ToolManualProvision mp;
          mp.targetTemplate = readTextProp(decl, "toolTemplate");
          if (mp.targetTemplate.empty()) {
            mp.targetTemplate = readTextProp(decl, "pathTemplate");
          }
          if (mp.targetTemplate.empty()) {
            mp.targetTemplate = decl->getName();
          }
          mp.instructions = ASTQuery::stringProperty(decl, "instructions");
          mp.downloadUrl = ASTQuery::stringProperty(decl, "downloadUrl");
          mp.licenseUrl = ASTQuery::stringProperty(decl, "licenseUrl");
          mp.expectedFiles =
              readStringList(decl->getPropertyValue("expectedFiles"));
          manualProvisions[mp.targetTemplate] = std::move(mp);
        }
      } else if (et == "toolDownload") {
        if (matchesCurrentPlatform(decl)) {
          ToolDownloadSpec ds;
          ds.targetTemplate = readTextProp(decl, "toolTemplate");
          if (ds.targetTemplate.empty()) {
            ds.targetTemplate = readTextProp(decl, "pathTemplate");
          }
          if (ds.targetTemplate.empty()) {
            ds.targetTemplate = decl->getName();
          }
          ds.toolVersion = ASTQuery::stringProperty(decl, "toolVersion");
          ds.url = ASTQuery::stringProperty(decl, "url");
          ds.sha256 = ASTQuery::stringProperty(decl, "sha256");
          ds.archiveSubpath = ASTQuery::stringProperty(decl, "archiveSubpath");
          downloadSpecs[ds.targetTemplate] = std::move(ds);
        }
      }
    }
  }
}

void ToolManager::loadInstallationsFile(
    const std::string &filePath, std::vector<ToolInstallation> &toolsOut,
    std::vector<PathInstallation> &pathsOut,
    std::vector<PythonInstallation> &pythonsOut) const {
  std::error_code ec;
  if (filePath.empty() || !std::filesystem::exists(filePath, ec) ||
      !std::filesystem::is_regular_file(filePath, ec)) {
    return;
  }
  auto tree = AST::parseFile(filePath.c_str());
  if (!tree) {
    LOG_ERROR() << "Error parsing tool installations file: " << filePath
                << std::endl;
    return;
  }
  for (const auto &child : tree->getChildren()) {
    if (!child || child->getNodeType() != AST::Declaration) {
      continue;
    }
    auto decl = std::static_pointer_cast<DeclarationNode>(child);
    const std::string &et = decl->getEntityType();
    if (et == "toolInstance") {
      auto executableNode = decl->getPropertyValue("executable");
      if (!executableNode || executableNode->getNodeType() != AST::String) {
        LOG_ERROR() << "Invalid executable in tool instance " << filePath
                    << std::endl;
        continue;
      }
      ToolInstallation inst;
      inst.name = readTextProp(decl, "name");
      if (inst.name.empty()) {
        inst.name = decl->getName();
      }
      inst.toolTemplate = readTextProp(decl, "toolTemplate");
      inst.executable = expandUserHome(
          std::static_pointer_cast<ValueNode>(executableNode)->getStringValue());
      inst.toolVersion = ASTQuery::stringProperty(decl, "toolVersion");
      inst.source = ASTQuery::stringProperty(decl, "source");
      if (inst.source.empty()) {
        inst.source = "discovered";
      }
      inst.prependPath = readStringList(decl->getPropertyValue("prependPath"));
      inst.envVars = readEnvVarsNode(decl->getPropertyValue("envVars"));
      inst.envScript = expandUserHome(ASTQuery::stringProperty(decl, "envScript"));
      inst.active = readSwitch(decl, "active", true);
      inst.originFile = filePath;
      toolsOut.push_back(std::move(inst));
    } else if (et == "pathInstance") {
      auto pathNode = decl->getPropertyValue("path");
      if (!pathNode || pathNode->getNodeType() != AST::String) {
        LOG_ERROR() << "Invalid path in path instance " << filePath
                    << std::endl;
        continue;
      }
      PathInstallation inst;
      inst.name = readTextProp(decl, "name");
      if (inst.name.empty()) {
        inst.name = decl->getName();
      }
      inst.pathTemplate = readTextProp(decl, "pathTemplate");
      inst.path = expandUserHome(
          std::static_pointer_cast<ValueNode>(pathNode)->getStringValue());
      inst.sdkVersion = ASTQuery::stringProperty(decl, "sdkVersion");
      inst.source = ASTQuery::stringProperty(decl, "source");
      if (inst.source.empty()) {
        inst.source = "discovered";
      }
      inst.envVars = readEnvVarsNode(decl->getPropertyValue("envVars"));
      inst.envScript = expandUserHome(ASTQuery::stringProperty(decl, "envScript"));
      inst.active = readSwitch(decl, "active", true);
      inst.originFile = filePath;
      pathsOut.push_back(std::move(inst));
    } else if (et == "pythonInstance") {
      PythonInstallation inst;
      inst.name = readTextProp(decl, "name");
      if (inst.name.empty()) {
        inst.name = decl->getName();
      }
      inst.provider = ASTQuery::stringProperty(decl, "provider");
      if (inst.provider.empty()) {
        inst.provider = "manual";
      }
      inst.executable =
          expandUserHome(ASTQuery::stringProperty(decl, "executable"));
      inst.envRoot = expandUserHome(ASTQuery::stringProperty(decl, "envRoot"));
      if (inst.executable.empty() && !inst.envRoot.empty()) {
        inst.executable = detectPythonBin(inst.envRoot);
      }
      inst.pythonVersion = ASTQuery::stringProperty(decl, "pythonVersion");
      inst.source = ASTQuery::stringProperty(decl, "source");
      if (inst.source.empty()) {
        inst.source = "manual";
      }
      inst.isDefault = readSwitch(decl, "default",
                                  readSwitch(decl, "isDefault", false));
      inst.originFile = filePath;
      pythonsOut.push_back(std::move(inst));
    }
  }
}

bool ToolManager::writeInstallationsFile(
    const std::string &filePath, const std::vector<ToolInstallation> &tools,
    const std::vector<PathInstallation> &paths,
    const std::vector<PythonInstallation> &pythons,
    std::string &errorOut) const {
  if (filePath.empty()) {
    errorOut = "No destination installations file path available";
    return false;
  }
  std::error_code ec;
  std::filesystem::path outPath(filePath);
  std::filesystem::create_directories(outPath.parent_path(), ec);
  if (ec) {
    errorOut = "Failed to create directory " + outPath.parent_path().string() +
               ": " + ec.message();
    return false;
  }
  std::ofstream f(outPath, std::ios::trunc);
  if (!f.good()) {
    errorOut = "Failed to open " + filePath + " for writing";
    return false;
  }
  f << "# Stride local tool, SDK path, and Python environment installations\n"
    << "# Entries marked source: \"manual\" are preserved across 'stride tool generate'.\n\n";

  std::set<std::string> usedNames;
  for (const auto &t : tools) {
    std::string declId = sanitizeDeclName(t.name, t.toolVersion, usedNames);
    f << "toolInstance " << declId << " {\n";
    f << "  name: \"" << escapeQuote(t.name) << "\"\n";
    if (!t.toolTemplate.empty()) {
      f << "  toolTemplate: \"" << escapeQuote(t.toolTemplate) << "\"\n";
    }
    f << "  executable: \"" << escapeQuote(toGenericPath(t.executable)) << "\"\n";
    if (!t.toolVersion.empty()) {
      f << "  toolVersion: \"" << escapeQuote(t.toolVersion) << "\"\n";
    }
    f << "  source: \"" << escapeQuote(t.source.empty() ? "discovered" : t.source)
      << "\"\n";
    std::vector<std::string> genericPrepend;
    for (const auto &p : t.prependPath) {
      genericPrepend.push_back(toGenericPath(p));
    }
    writeStringListProp(f, "prependPath", genericPrepend);
    writeEnvVarsProp(f, t.envVars);
    if (!t.envScript.empty()) {
      f << "  envScript: \"" << escapeQuote(toGenericPath(t.envScript)) << "\"\n";
    }
    f << "  active: " << (t.active ? "on" : "off") << "\n";
    f << "}\n\n";
  }

  for (const auto &p : paths) {
    std::string declId = sanitizeDeclName(p.name, p.sdkVersion, usedNames);
    f << "pathInstance " << declId << " {\n";
    f << "  name: \"" << escapeQuote(p.name) << "\"\n";
    if (!p.pathTemplate.empty()) {
      f << "  pathTemplate: \"" << escapeQuote(p.pathTemplate) << "\"\n";
    }
    f << "  path: \"" << escapeQuote(toGenericPath(p.path)) << "\"\n";
    if (!p.sdkVersion.empty()) {
      f << "  sdkVersion: \"" << escapeQuote(p.sdkVersion) << "\"\n";
    }
    f << "  source: \"" << escapeQuote(p.source.empty() ? "discovered" : p.source)
      << "\"\n";
    writeEnvVarsProp(f, p.envVars);
    if (!p.envScript.empty()) {
      f << "  envScript: \"" << escapeQuote(toGenericPath(p.envScript)) << "\"\n";
    }
    f << "  active: " << (p.active ? "on" : "off") << "\n";
    f << "}\n\n";
  }

  for (const auto &py : pythons) {
    std::string declId =
        sanitizeDeclName("Python_" + py.name, py.pythonVersion, usedNames);
    f << "pythonInstance " << declId << " {\n";
    f << "  name: \"" << escapeQuote(py.name) << "\"\n";
    f << "  provider: \"" << escapeQuote(py.provider) << "\"\n";
    if (!py.executable.empty()) {
      f << "  executable: \"" << escapeQuote(toGenericPath(py.executable))
        << "\"\n";
    }
    if (!py.envRoot.empty()) {
      f << "  envRoot: \"" << escapeQuote(toGenericPath(py.envRoot)) << "\"\n";
    }
    if (!py.pythonVersion.empty()) {
      f << "  pythonVersion: \"" << escapeQuote(py.pythonVersion) << "\"\n";
    }
    f << "  source: \"" << escapeQuote(py.source.empty() ? "manual" : py.source)
      << "\"\n";
    f << "  isDefault: " << (py.isDefault ? "on" : "off") << "\n";
    f << "}\n\n";
  }

  return f.good();
}

void ToolManager::rebuildActiveMaps() {
  localTools.clear();
  localPaths.clear();

  for (const auto &t : toolInstallations) {
    if (t.active || localTools.find(t.name) == localTools.end()) {
      localTools[t.name] = t.executable;
    }
  }
  for (const auto &p : pathInstallations) {
    if (p.active || localPaths.find(p.name) == localPaths.end()) {
      localPaths[p.name] = p.path;
    }
  }
}

void ToolManager::readLocalConfigs() {
  localTools.clear();
  localPaths.clear();
  toolInstallations.clear();
  pathInstallations.clear();
  pythonInstallations.clear();

  auto mergeLayer = [&](const std::vector<ToolInstallation> &tools,
                        const std::vector<PathInstallation> &paths,
                        const std::vector<PythonInstallation> &pythons) {
    for (const auto &t : tools) {
      if (t.active) {
        for (auto &existing : toolInstallations) {
          if (existing.name == t.name) {
            existing.active = false;
          }
        }
      }
      bool replaced = false;
      for (auto &existing : toolInstallations) {
        if (existing.name == t.name && existing.toolVersion == t.toolVersion) {
          existing = t;
          replaced = true;
          break;
        }
      }
      if (!replaced) {
        toolInstallations.push_back(t);
      }
    }

    for (const auto &p : paths) {
      if (p.active) {
        for (auto &existing : pathInstallations) {
          if (existing.name == p.name) {
            existing.active = false;
          }
        }
      }
      bool replaced = false;
      for (auto &existing : pathInstallations) {
        if (existing.name == p.name && existing.sdkVersion == p.sdkVersion) {
          existing = p;
          replaced = true;
          break;
        }
      }
      if (!replaced) {
        pathInstallations.push_back(p);
      }
    }

    for (const auto &py : pythons) {
      if (py.isDefault) {
        for (auto &existing : pythonInstallations) {
          existing.isDefault = false;
        }
      }
      bool replaced = false;
      for (auto &existing : pythonInstallations) {
        if (existing.name == py.name) {
          existing = py;
          replaced = true;
          break;
        }
      }
      if (!replaced) {
        pythonInstallations.push_back(py);
      }
    }
  };

  // Layer 1: Legacy $STRIDEROOT/local/tools/*.stride
  if (!m_strideRoot.empty()) {
    std::error_code ec;
    std::filesystem::path legacyDir =
        std::filesystem::path(m_strideRoot) / "local" / "tools";
    if (std::filesystem::exists(legacyDir, ec) &&
        std::filesystem::is_directory(legacyDir, ec)) {
      std::vector<ToolInstallation> lt;
      std::vector<PathInstallation> lp;
      std::vector<PythonInstallation> lpy;
      for (const auto &file : std::filesystem::directory_iterator(legacyDir, ec)) {
        if (ec || !file.is_regular_file(ec) ||
            file.path().extension() != ".stride") {
          continue;
        }
        loadInstallationsFile(file.path().generic_string(), lt, lp, lpy);
      }
      mergeLayer(lt, lp, lpy);
    }
  }

  // Layer 2: User installations (~/.stride/local/installations.stride)
  {
    std::string userFile = userInstallationsFile();
    if (!userFile.empty()) {
      std::vector<ToolInstallation> ut;
      std::vector<PathInstallation> up;
      std::vector<PythonInstallation> upy;
      loadInstallationsFile(userFile, ut, up, upy);
      mergeLayer(ut, up, upy);
    }
  }

  // Layer 3: Active project environment (.stride_env/local.stride)
  {
    std::string projFile = projectInstallationsFile();
    if (!projFile.empty()) {
      std::vector<ToolInstallation> pt;
      std::vector<PathInstallation> pp;
      std::vector<PythonInstallation> ppy;
      loadInstallationsFile(projFile, pt, pp, ppy);
      mergeLayer(pt, pp, ppy);
    }
  }

  // Layer 4: Explicit environment variable overrides declared in toolSearch / pathSearch
  {
    std::vector<ToolInstallation> et;
    std::vector<PathInstallation> ep;
    std::vector<PythonInstallation> epy;
    for (const auto &tpl : toolTemplates) {
      auto it = toolSearches.find(tpl->strideName);
      if (it == toolSearches.end() || !it->second || it->second->envVar.empty()) {
        continue;
      }
      if (const char *v = std::getenv(it->second->envVar.c_str()); v && *v) {
        ToolInstallation inst;
        inst.name = tpl->output;
        inst.toolTemplate = tpl->strideName;
        inst.executable = expandUserHome(v);
        inst.source = "env";
        inst.active = true;
        et.push_back(std::move(inst));
      }
    }
    for (const auto &tpl : pathTemplates) {
      auto it = pathSearches.find(tpl->strideName);
      if (it == pathSearches.end() || !it->second || it->second->envVar.empty()) {
        continue;
      }
      if (const char *v = std::getenv(it->second->envVar.c_str()); v && *v) {
        PathInstallation inst;
        inst.name = tpl->output;
        inst.pathTemplate = tpl->strideName;
        inst.path = expandUserHome(v);
        inst.source = "env";
        inst.active = true;
        ep.push_back(std::move(inst));
      }
    }
    mergeLayer(et, ep, epy);
  }

  rebuildActiveMaps();
}

void ToolManager::updateAllLocalConfigs(bool force) {
  std::string outFile = userInstallationsFile();
  if (outFile.empty() && !m_strideRoot.empty()) {
    outFile = (std::filesystem::path(m_strideRoot) / "local" / "tools" /
               "installations.stride")
                  .generic_string();
  }
  if (outFile.empty()) {
    return;
  }

  std::vector<ToolInstallation> existingTools;
  std::vector<PathInstallation> existingPaths;
  std::vector<PythonInstallation> existingPythons;
  if (!force) {
    loadInstallationsFile(outFile, existingTools, existingPaths,
                          existingPythons);
  }

  // Keep all manual and managed entries untouched unless --force was requested.
  std::vector<ToolInstallation> nextTools;
  std::set<std::string> preservedToolNames;
  for (const auto &t : existingTools) {
    if (!force && (t.source == "manual" || t.source == "managed")) {
      nextTools.push_back(t);
      if (t.active) {
        preservedToolNames.insert(t.name);
      }
    }
  }

  std::vector<PathInstallation> nextPaths;
  std::set<std::string> preservedPathNames;
  for (const auto &p : existingPaths) {
    if (!force && (p.source == "manual" || p.source == "managed")) {
      nextPaths.push_back(p);
      if (p.active) {
        preservedPathNames.insert(p.name);
      }
    }
  }

  std::vector<PythonInstallation> nextPythons;
  if (!force) {
    nextPythons = existingPythons;
  }

  // Discover tools from templates
  for (const auto &toolTemplate : toolTemplates) {
    if (preservedToolNames.count(toolTemplate->output)) {
      continue;
    }
    auto it = toolSearches.find(toolTemplate->strideName);
    if (it == toolSearches.end() || !it->second) {
      continue;
    }
    std::string foundExecutable = findExecutable(*it->second);
    if (foundExecutable.empty()) {
      continue;
    }
    ToolInstallation inst;
    inst.name = toolTemplate->output;
    inst.toolTemplate = toolTemplate->strideName;
    inst.executable = foundExecutable;
    inst.source = "discovered";
    inst.active = true;
    nextTools.push_back(std::move(inst));
  }

  // Discover paths from templates (only register when path actually exists)
  std::error_code ec;
  for (const auto &pathTemplate : pathTemplates) {
    if (preservedPathNames.count(pathTemplate->output)) {
      continue;
    }
    auto it = pathSearches.find(pathTemplate->strideName);
    if (it == pathSearches.end() || !it->second) {
      continue;
    }
    std::string foundPath;
    if (!it->second->envVar.empty()) {
      if (const char *v = std::getenv(it->second->envVar.c_str()); v && *v) {
        foundPath = expandUserHome(v);
      }
    }
    if (foundPath.empty() && !it->second->rootPathRegex.empty()) {
      std::string cand = expandUserHome(it->second->rootPathRegex);
      if (std::filesystem::exists(cand, ec)) {
        foundPath = cand;
      }
    }
    if (foundPath.empty()) {
      continue;
    }
    PathInstallation inst;
    inst.name = pathTemplate->output;
    inst.pathTemplate = pathTemplate->strideName;
    inst.path = foundPath;
    inst.source = "discovered";
    inst.active = true;
    nextPaths.push_back(std::move(inst));
  }

  std::string err;
  if (!writeInstallationsFile(outFile, nextTools, nextPaths, nextPythons, err)) {
    LOG_ERROR() << "ToolManager::updateAllLocalConfigs failed: " << err
                << std::endl;
    return;
  }

  readLocalConfigs();
}

bool ToolManager::setManualTool(const ToolInstallation &inst, bool projectScope,
                                std::string &errorOut) {
  std::string targetFile =
      projectScope ? projectInstallationsFile() : userInstallationsFile();
  if (targetFile.empty()) {
    errorOut = projectScope
                   ? "No active Stride environment (.stride_env) found. Run 'stride env create' first or omit --project."
                   : "Could not resolve user Stride directory.";
    return false;
  }
  std::vector<ToolInstallation> tools;
  std::vector<PathInstallation> paths;
  std::vector<PythonInstallation> pythons;
  loadInstallationsFile(targetFile, tools, paths, pythons);

  ToolInstallation copy = inst;
  if (copy.source.empty()) {
    copy.source = "manual";
  }
  if (copy.active) {
    for (auto &t : tools) {
      if (t.name == copy.name) {
        t.active = false;
      }
    }
  }
  bool replaced = false;
  for (auto &t : tools) {
    if (t.name == copy.name && t.toolVersion == copy.toolVersion) {
      t = copy;
      replaced = true;
      break;
    }
  }
  if (!replaced) {
    tools.push_back(copy);
  }
  if (!writeInstallationsFile(targetFile, tools, paths, pythons, errorOut)) {
    return false;
  }
  readLocalConfigs();
  return true;
}

bool ToolManager::setManualPath(const PathInstallation &inst, bool projectScope,
                                std::string &errorOut) {
  std::string targetFile =
      projectScope ? projectInstallationsFile() : userInstallationsFile();
  if (targetFile.empty()) {
    errorOut = projectScope
                   ? "No active Stride environment (.stride_env) found. Run 'stride env create' first or omit --project."
                   : "Could not resolve user Stride directory.";
    return false;
  }
  std::vector<ToolInstallation> tools;
  std::vector<PathInstallation> paths;
  std::vector<PythonInstallation> pythons;
  loadInstallationsFile(targetFile, tools, paths, pythons);

  PathInstallation copy = inst;
  if (copy.source.empty()) {
    copy.source = "manual";
  }
  if (copy.active) {
    for (auto &p : paths) {
      if (p.name == copy.name) {
        p.active = false;
      }
    }
  }
  bool replaced = false;
  for (auto &p : paths) {
    if (p.name == copy.name && p.sdkVersion == copy.sdkVersion) {
      p = copy;
      replaced = true;
      break;
    }
  }
  if (!replaced) {
    paths.push_back(copy);
  }
  if (!writeInstallationsFile(targetFile, tools, paths, pythons, errorOut)) {
    return false;
  }
  readLocalConfigs();
  return true;
}

bool ToolManager::setManualPython(const PythonInstallation &inst,
                                  bool projectScope, std::string &errorOut) {
  std::string targetFile =
      projectScope ? projectInstallationsFile() : userInstallationsFile();
  if (targetFile.empty()) {
    errorOut = projectScope
                   ? "No active Stride environment (.stride_env) found. Run 'stride env create' first or omit --project."
                   : "Could not resolve user Stride directory.";
    return false;
  }
  std::vector<ToolInstallation> tools;
  std::vector<PathInstallation> paths;
  std::vector<PythonInstallation> pythons;
  loadInstallationsFile(targetFile, tools, paths, pythons);

  PythonInstallation copy = inst;
  if (copy.name.empty()) {
    copy.name = "Default";
  }
  if (copy.executable.empty() && !copy.envRoot.empty()) {
    copy.executable = detectPythonBin(copy.envRoot);
  }
  if (copy.isDefault) {
    for (auto &py : pythons) {
      py.isDefault = false;
    }
  }
  bool replaced = false;
  for (auto &py : pythons) {
    if (py.name == copy.name) {
      py = copy;
      replaced = true;
      break;
    }
  }
  if (!replaced) {
    pythons.push_back(copy);
  }
  if (!writeInstallationsFile(targetFile, tools, paths, pythons, errorOut)) {
    return false;
  }
  readLocalConfigs();
  return true;
}

bool ToolManager::unsetEntry(const std::string &name, bool projectScope,
                             std::string &errorOut) {
  std::string targetFile =
      projectScope ? projectInstallationsFile() : userInstallationsFile();
  if (targetFile.empty()) {
    errorOut = "No installations file path available.";
    return false;
  }
  std::vector<ToolInstallation> tools;
  std::vector<PathInstallation> paths;
  std::vector<PythonInstallation> pythons;
  loadInstallationsFile(targetFile, tools, paths, pythons);

  size_t before = tools.size() + paths.size() + pythons.size();
  tools.erase(std::remove_if(tools.begin(), tools.end(),
                             [&](const ToolInstallation &t) {
                               return t.name == name;
                             }),
              tools.end());
  paths.erase(std::remove_if(paths.begin(), paths.end(),
                             [&](const PathInstallation &p) {
                               return p.name == name;
                             }),
              paths.end());
  pythons.erase(std::remove_if(pythons.begin(), pythons.end(),
                               [&](const PythonInstallation &py) {
                                 return py.name == name;
                               }),
                pythons.end());
  size_t after = tools.size() + paths.size() + pythons.size();
  if (before == after) {
    errorOut = "No entry named '" + name + "' found in " + targetFile;
    return false;
  }
  if (!writeInstallationsFile(targetFile, tools, paths, pythons, errorOut)) {
    return false;
  }
  readLocalConfigs();
  return true;
}

bool ToolManager::setActiveVersion(const std::string &name,
                                   const std::string &versionOrProfile,
                                   bool projectScope, std::string &errorOut) {
  std::string targetFile =
      projectScope ? projectInstallationsFile() : userInstallationsFile();
  if (targetFile.empty()) {
    errorOut = "No installations file path available.";
    return false;
  }
  std::vector<ToolInstallation> tools;
  std::vector<PathInstallation> paths;
  std::vector<PythonInstallation> pythons;
  loadInstallationsFile(targetFile, tools, paths, pythons);

  bool matched = false;
  for (auto &t : tools) {
    if (t.name == name && t.toolVersion == versionOrProfile) {
      matched = true;
    }
  }
  if (matched) {
    for (auto &t : tools) {
      if (t.name == name) {
        t.active = (t.toolVersion == versionOrProfile);
      }
    }
  } else {
    for (auto &p : paths) {
      if (p.name == name && p.sdkVersion == versionOrProfile) {
        matched = true;
      }
    }
    if (matched) {
      for (auto &p : paths) {
        if (p.name == name) {
          p.active = (p.sdkVersion == versionOrProfile);
        }
      }
    }
  }

  if (!matched) {
    errorOut = "No installed version '" + versionOrProfile + "' found for '" +
               name + "' in " + targetFile;
    return false;
  }
  if (!writeInstallationsFile(targetFile, tools, paths, pythons, errorOut)) {
    return false;
  }
  readLocalConfigs();
  return true;
}

bool ToolManager::importLocalArchive(const std::string &name,
                                     const std::string &archivePath,
                                     bool asPath, bool projectScope,
                                     std::string &errorOut) {
  std::error_code ec;
  std::filesystem::path archive(archivePath);
  if (!std::filesystem::exists(archive, ec) ||
      !std::filesystem::is_regular_file(archive, ec)) {
    errorOut = "Archive not found: " + archivePath;
    return false;
  }
  std::string userDir = effectiveUserStrideDir();
  if (userDir.empty()) {
    errorOut = "Cannot determine user Stride directory";
    return false;
  }
  std::filesystem::path dest =
      std::filesystem::path(userDir) / (asPath ? "sdks" : "tools") / name;
  std::filesystem::create_directories(dest, ec);
  auto prevCwd = std::filesystem::current_path(ec);
  std::filesystem::current_path(dest, ec);
  std::string cmd =
      "cmake -E tar xf \"" + std::filesystem::absolute(archive, ec).generic_string() + "\"";
  int rc = std::system(cmd.c_str());
  std::filesystem::current_path(prevCwd, ec);
  if (rc != 0) {
    errorOut = "Failed to extract archive " + archivePath;
    return false;
  }

  // If the archive contained a single top-level directory, unwrap it for convenience.
  std::filesystem::path effectiveRoot = dest;
  std::vector<std::filesystem::path> children;
  for (const auto &entry : std::filesystem::directory_iterator(dest, ec)) {
    children.push_back(entry.path());
  }
  if (children.size() == 1 && std::filesystem::is_directory(children[0], ec)) {
    effectiveRoot = children[0];
  }

  if (asPath) {
    PathInstallation inst;
    inst.name = name;
    inst.path = effectiveRoot.generic_string();
    inst.source = "managed";
    inst.active = true;
    return setManualPath(inst, projectScope, errorOut);
  }
  ToolInstallation inst;
  inst.name = name;
  inst.executable = effectiveRoot.generic_string();
  inst.source = "managed";
  inst.active = true;
  return setManualTool(inst, projectScope, errorOut);
}

bool ToolManager::installFromTemplate(const std::string &name,
                                      bool projectScope,
                                      std::string &errorOut) {
  std::string tplName = name;
  bool isPath = false;
  for (const auto &t : toolTemplates) {
    if (t->output == name || t->strideName == name) {
      tplName = t->strideName;
      break;
    }
  }
  for (const auto &p : pathTemplates) {
    if (p->output == name || p->strideName == name) {
      tplName = p->strideName;
      isPath = true;
      break;
    }
  }

  auto dlIt = downloadSpecs.find(tplName);
  if (dlIt == downloadSpecs.end()) {
    auto mpIt = manualProvisions.find(tplName);
    if (mpIt != manualProvisions.end()) {
      errorOut = "Tool/SDK '" + name +
                 "' requires manual installation.\n" + mpIt->second.instructions;
      if (!mpIt->second.downloadUrl.empty()) {
        errorOut += "\nDownload URL: " + mpIt->second.downloadUrl;
      }
      return false;
    }
    errorOut = "No download specification found for '" + name + "'";
    return false;
  }

  auto provider = m_providerRegistry.selectProvider("archive");
  if (!provider) {
    errorOut = "No archive download provider is available on this host";
    return false;
  }

  std::string userDir = effectiveUserStrideDir();
  std::filesystem::path dest =
      std::filesystem::path(userDir) / (isPath ? "sdks" : "tools") / name /
      (dlIt->second.toolVersion.empty() ? "latest" : dlIt->second.toolVersion);

  RequirementSpec spec;
  spec.kind = isPath ? RequirementKind::ExternalSdk : RequirementKind::Tool;
  spec.name = name;
  spec.version = dlIt->second.toolVersion;
  spec.archiveUrl = dlIt->second.url;
  spec.sha256 = dlIt->second.sha256;

  if (!provider->provision(spec, dest.generic_string(), errorOut)) {
    return false;
  }

  std::filesystem::path finalPath = dest;
  if (!dlIt->second.archiveSubpath.empty()) {
    finalPath = dest / dlIt->second.archiveSubpath;
  }

  if (isPath) {
    PathInstallation inst;
    inst.name = name;
    inst.pathTemplate = tplName;
    inst.path = finalPath.generic_string();
    inst.sdkVersion = dlIt->second.toolVersion;
    inst.source = "managed";
    inst.active = true;
    return setManualPath(inst, projectScope, errorOut);
  }
  ToolInstallation inst;
  inst.name = name;
  inst.toolTemplate = tplName;
  inst.executable = finalPath.generic_string();
  inst.toolVersion = dlIt->second.toolVersion;
  inst.source = "managed";
  inst.active = true;
  return setManualTool(inst, projectScope, errorOut);
}

ToolVerificationResult ToolManager::verifyEntry(const std::string &name) const {
  ToolVerificationResult res;
  res.name = name;
  std::error_code ec;

  std::string tplName;
  std::vector<std::string> expectedFiles;

  // Match against templates to discover template name, path vs tool, expectedFiles, and manual hints
  for (const auto &t : toolTemplates) {
    if (t->output == name || t->strideName == name) {
      tplName = t->strideName;
      res.name = t->output;
      res.isPath = false;
      break;
    }
  }
  if (tplName.empty()) {
    for (const auto &p : pathTemplates) {
      if (p->output == name || p->strideName == name) {
        tplName = p->strideName;
        res.name = p->output;
        res.isPath = true;
        break;
      }
    }
  }

  if (const auto *ti = findToolInstallation(res.name)) {
    res.isPath = false;
    res.resolvedPath = ti->executable;
    res.source = ti->source;
    if (tplName.empty()) {
      tplName = ti->toolTemplate;
    }
  } else if (const auto *pi = findPathInstallation(res.name)) {
    res.isPath = true;
    res.resolvedPath = pi->path;
    res.source = pi->source;
    if (tplName.empty()) {
      tplName = pi->pathTemplate;
    }
  }

  if (!tplName.empty()) {
    if (auto it = toolSearches.find(tplName); it != toolSearches.end() && it->second) {
      expectedFiles.insert(expectedFiles.end(), it->second->expectedFiles.begin(),
                           it->second->expectedFiles.end());
    }
    if (auto it = pathSearches.find(tplName); it != pathSearches.end() && it->second) {
      expectedFiles.insert(expectedFiles.end(), it->second->expectedFiles.begin(),
                           it->second->expectedFiles.end());
    }
    if (auto it = manualProvisions.find(tplName); it != manualProvisions.end()) {
      res.hint = it->second.instructions;
      for (const auto &ef : it->second.expectedFiles) {
        if (std::find(expectedFiles.begin(), expectedFiles.end(), ef) ==
            expectedFiles.end()) {
          expectedFiles.push_back(ef);
        }
      }
    }
  }

  if (res.resolvedPath.empty()) {
    res.ok = false;
    return res;
  }

  std::filesystem::path resolved(res.resolvedPath);
  if (!std::filesystem::exists(resolved, ec)) {
    res.ok = false;
    res.missingFiles.push_back(res.resolvedPath);
    return res;
  }

  std::filesystem::path baseDir =
      std::filesystem::is_directory(resolved, ec) ? resolved : resolved.parent_path();
  for (const auto &rel : expectedFiles) {
    std::filesystem::path cand1 = baseDir / rel;
    std::filesystem::path cand2 = baseDir.parent_path() / rel;
    if (!std::filesystem::exists(cand1, ec) &&
        !std::filesystem::exists(cand2, ec)) {
      res.missingFiles.push_back(rel);
    }
  }
  res.ok = res.missingFiles.empty();
  return res;
}

std::vector<ToolVerificationResult> ToolManager::verifyAll() const {
  std::vector<ToolVerificationResult> out;
  std::set<std::string> seen;
  for (const auto &t : toolTemplates) {
    if (seen.insert(t->output).second) {
      out.push_back(verifyEntry(t->output));
    }
  }
  for (const auto &p : pathTemplates) {
    if (seen.insert(p->output).second) {
      out.push_back(verifyEntry(p->output));
    }
  }
  for (const auto &t : toolInstallations) {
    if (seen.insert(t.name).second) {
      out.push_back(verifyEntry(t.name));
    }
  }
  for (const auto &p : pathInstallations) {
    if (seen.insert(p.name).second) {
      out.push_back(verifyEntry(p.name));
    }
  }
  return out;
}

ExecutionContext
ToolManager::prepareToolExecution(const std::string &toolName,
                                  const std::vector<std::string> &args,
                                  const std::string &workingDir) const {
  ResolvedResource res;
  res.name = toolName;
  if (const auto *ti = findToolInstallation(toolName)) {
    res.found = true;
    res.executablePath = ti->executable;
    res.prependPathDirs = ti->prependPath;
    res.envVars = ti->envVars;
    res.envScript = ti->envScript;
    res.providerName = ti->source;
    return ProviderRegistry::buildDirectExecution(res, ti->executable, args,
                                                  workingDir);
  }
  return ProviderRegistry::buildDirectExecution(res, toolName, args, workingDir);
}

ExecutionContext ToolManager::preparePythonExecution(
    const std::string &profileName, const std::string &command,
    const std::vector<std::string> &args,
    const std::vector<std::string> &extraPackages,
    const std::string &workingDir) const {
  const PythonInstallation *py = findPythonInstallation(profileName);
  RequirementSpec spec;
  spec.kind = RequirementKind::PythonEnv;
  spec.name = py ? py->name : profileName;
  spec.requiredPackages = extraPackages;
  if (py) {
    spec.envRoot = py->envRoot;
    spec.preferredProvider = py->provider;
  }

  if (py && !py->envRoot.empty() && py->provider != "manual") {
    auto provider = m_providerRegistry.selectProvider("python", py->provider,
                                                      /*requireHostAvailable=*/true);
    if (provider) {
      return provider->prepareExecution(spec, command, args, workingDir);
    }
  }

  ResolvedResource res;
  res.name = spec.name;
  if (py) {
    res.found = true;
    res.rootPath = py->envRoot;
    res.executablePath = py->executable.empty() && !py->envRoot.empty()
                             ? detectPythonBin(py->envRoot)
                             : py->executable;
    if (!py->envRoot.empty()) {
      res.envVars["VIRTUAL_ENV"] = py->envRoot;
    }
    if (!res.executablePath.empty()) {
      res.prependPathDirs.push_back(
          std::filesystem::path(res.executablePath).parent_path().generic_string());
    }
    res.providerName = py->provider;
  }
  return ProviderRegistry::buildDirectExecution(res, command, args, workingDir);
}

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

#include "stride/stridegen/resourceprovider.hpp"
#include "stride/stridegen/componentintegrity.hpp"
#include "stride/stridegen/componentregistry.hpp"

#include "stride/parser/ast.h"
#include "stride/parser/declarationnode.h"
#include "stride/parser/valuenode.h"
#include "stride/utils/astquery.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <sstream>

namespace strd {

namespace {

const char *hostPlatformName() {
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

bool platformAllowed(const std::shared_ptr<DeclarationNode> &decl) {
  auto platNode = decl ? decl->getPropertyValue("platforms") : nullptr;
  if (!platNode || platNode->getNodeType() != AST::List) {
    return true;
  }
  const std::string host = hostPlatformName();
  for (const auto &child : platNode->getChildren()) {
    if (child && child->getNodeType() == AST::String &&
        std::static_pointer_cast<ValueNode>(child)->getStringValue() == host) {
      return true;
    }
  }
  return false;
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

std::string pythonBinForEnv(const std::string &envRoot) {
  std::filesystem::path root(envRoot);
#if defined(_WIN32)
  auto scriptsPy = root / "Scripts" / "python.exe";
  if (std::filesystem::exists(scriptsPy)) {
    return scriptsPy.generic_string();
  }
  auto rootPy = root / "python.exe";
  if (std::filesystem::exists(rootPy)) {
    return rootPy.generic_string();
  }
  return scriptsPy.generic_string();
#else
  auto binPy = root / "bin" / "python";
  if (std::filesystem::exists(binPy)) {
    return binPy.generic_string();
  }
  auto binPy3 = root / "bin" / "python3";
  if (std::filesystem::exists(binPy3)) {
    return binPy3.generic_string();
  }
  return binPy.generic_string();
#endif
}

int runShellQuiet(const std::string &cmd) {
#if defined(_WIN32)
  std::string full = cmd + " >nul 2>&1";
#else
  std::string full = cmd + " >/dev/null 2>&1";
#endif
  return std::system(full.c_str());
}

} // namespace

CommandDrivenProvider::CommandDrivenProvider(ProviderTemplate tpl)
    : m_tpl(std::move(tpl)) {}

std::string CommandDrivenProvider::expandTemplate(
    const std::string &tpl, const std::map<std::string, std::string> &vars) {
  std::string result = tpl;
  for (const auto &[k, v] : vars) {
    std::string token = "%" + k + "%";
    size_t pos = 0;
    while ((pos = result.find(token, pos)) != std::string::npos) {
      result.replace(pos, token.size(), v);
      pos += v.size();
    }
  }
  return result;
}

bool CommandDrivenProvider::isAvailableOnHost() const {
  if (m_tpl.probeCommand.empty()) {
    return true;
  }
  return runShellQuiet(m_tpl.probeCommand) == 0;
}

ResolvedResource
CommandDrivenProvider::query(const RequirementSpec &spec) const {
  ResolvedResource res;
  res.name = spec.name;
  res.version = spec.version;
  res.providerName = m_tpl.name;

  std::error_code ec;
  if (spec.kind == RequirementKind::PythonEnv && !spec.envRoot.empty()) {
    std::string pyExe = pythonBinForEnv(spec.envRoot);
    if (std::filesystem::exists(pyExe, ec)) {
      res.found = true;
      res.rootPath = std::filesystem::path(spec.envRoot).generic_string();
      res.executablePath = pyExe;
      res.envVars["VIRTUAL_ENV"] = res.rootPath;
      res.prependPathDirs.push_back(
          std::filesystem::path(pyExe).parent_path().generic_string());
    }
    return res;
  }

  if (spec.kind == RequirementKind::ExternalSdk) {
    std::string base = ComponentRegistry::defaultUserStrideDir();
    if (!base.empty() && !spec.name.empty()) {
      std::filesystem::path sdkDir =
          std::filesystem::path(base) / "sdks" / spec.name /
          (spec.version.empty() ? "latest" : spec.version);
      if (std::filesystem::exists(sdkDir, ec) &&
          std::filesystem::is_directory(sdkDir, ec)) {
        res.found = true;
        res.rootPath = sdkDir.generic_string();
      }
    }
  }
  return res;
}

bool CommandDrivenProvider::provision(const RequirementSpec &spec,
                                      const std::string &destinationRoot,
                                      std::string &errorOut) {
  std::error_code ec;
  std::filesystem::path dest(destinationRoot);
  if (dest.empty()) {
    errorOut = "Destination path is empty";
    return false;
  }

  if (m_tpl.kind == "python") {
    std::filesystem::create_directories(dest.parent_path(), ec);
    std::string envRootStr = dest.generic_string();
    std::map<std::string, std::string> vars = {
        {"envRoot", envRootStr},
        {"envExecutable", pythonBinForEnv(envRootStr)},
    };
    if (!m_tpl.createEnvCommand.empty() && !std::filesystem::exists(dest, ec)) {
      std::string cmd = expandTemplate(m_tpl.createEnvCommand, vars);
      if (std::system(cmd.c_str()) != 0) {
        errorOut = "Provider '" + m_tpl.name + "' failed to create environment: " + cmd;
        return false;
      }
    }
    if (!spec.requiredPackages.empty() && !m_tpl.installPackagesCommand.empty()) {
      std::string pkgList;
      for (const auto &pkg : spec.requiredPackages) {
        if (!pkgList.empty()) {
          pkgList += " ";
        }
        pkgList += "\"" + pkg + "\"";
      }
      vars["packages"] = pkgList;
      vars["envExecutable"] = pythonBinForEnv(envRootStr);
      std::string cmd = expandTemplate(m_tpl.installPackagesCommand, vars);
      if (std::system(cmd.c_str()) != 0) {
        errorOut = "Provider '" + m_tpl.name +
                   "' failed to install packages: " + cmd;
        return false;
      }
    }
    return true;
  }

  if (m_tpl.kind == "git") {
    if (spec.gitUrl.empty()) {
      errorOut = "git provider requires gitUrl";
      return false;
    }
    std::filesystem::create_directories(dest.parent_path(), ec);
    std::map<std::string, std::string> vars = {
        {"url", spec.gitUrl},
        {"ref", spec.gitRef},
        {"dest", dest.generic_string()},
    };
    const std::string &cloneTpl =
        spec.gitRef.empty() && !m_tpl.cloneDefaultCommand.empty()
            ? m_tpl.cloneDefaultCommand
            : m_tpl.cloneCommand;
    if (cloneTpl.empty()) {
      errorOut = "Provider '" + m_tpl.name + "' has no cloneCommand";
      return false;
    }
    std::string cmd = expandTemplate(cloneTpl, vars);
    if (std::system(cmd.c_str()) != 0) {
      errorOut = "Provider '" + m_tpl.name + "' git clone failed: " + cmd;
      return false;
    }
    if (!spec.sparsePaths.empty() && !m_tpl.sparseCommand.empty()) {
      std::string sparseList;
      for (const auto &sp : spec.sparsePaths) {
        if (!sparseList.empty()) {
          sparseList += " ";
        }
        sparseList += "\"" + sp + "\"";
      }
      vars["sparsePaths"] = sparseList;
      std::string sparseCmd = expandTemplate(m_tpl.sparseCommand, vars);
      if (std::system(sparseCmd.c_str()) != 0) {
        errorOut = "Provider '" + m_tpl.name +
                   "' sparse-checkout failed: " + sparseCmd;
        return false;
      }
    }
    return true;
  }

  if (m_tpl.kind == "west") {
    if (spec.gitUrl.empty()) {
      errorOut = "west provider requires gitUrl";
      return false;
    }
    std::filesystem::create_directories(dest.parent_path(), ec);
    std::map<std::string, std::string> vars = {
        {"url", spec.gitUrl},
        {"ref", spec.gitRef.empty() ? "main" : spec.gitRef},
        {"dest", dest.generic_string()},
    };
    std::string initCmd = expandTemplate(m_tpl.initCommand, vars);
    if (std::system(initCmd.c_str()) != 0) {
      errorOut = "west init failed: " + initCmd;
      return false;
    }
    if (!m_tpl.updateCommand.empty()) {
      auto prevCwd = std::filesystem::current_path(ec);
      std::filesystem::current_path(dest, ec);
      int rc = std::system(m_tpl.updateCommand.c_str());
      std::filesystem::current_path(prevCwd, ec);
      if (rc != 0) {
        errorOut = "west update failed";
        return false;
      }
    }
    return true;
  }

  if (m_tpl.kind == "archive") {
    if (spec.archiveUrl.empty()) {
      errorOut = "archive provider requires archiveUrl";
      return false;
    }
    std::filesystem::create_directories(dest, ec);
    std::filesystem::path archivePath =
        std::filesystem::temp_directory_path(ec) /
        ("stride_dl_" + (spec.name.empty() ? "archive" : spec.name) + ".pkg");
    std::map<std::string, std::string> vars = {
        {"url", spec.archiveUrl},
        {"archive", archivePath.generic_string()},
        {"dest", dest.generic_string()},
    };
    std::string dlCmd = expandTemplate(m_tpl.downloadCommand, vars);
    if (std::system(dlCmd.c_str()) != 0) {
      errorOut = "Download failed: " + dlCmd;
      return false;
    }
    if (!spec.sha256.empty()) {
      std::string actualHash;
      if (!sha256File(archivePath.generic_string(), actualHash, errorOut)) {
        std::filesystem::remove(archivePath, ec);
        return false;
      }
      if (actualHash != spec.sha256) {
        std::filesystem::remove(archivePath, ec);
        errorOut = "SHA-256 mismatch for downloaded archive (expected " +
                   spec.sha256 + ", got " + actualHash + ")";
        return false;
      }
    }
    auto prevCwd = std::filesystem::current_path(ec);
    std::filesystem::current_path(dest, ec);
    std::string extCmd = expandTemplate(m_tpl.extractCommand, vars);
    int rc = std::system(extCmd.c_str());
    std::filesystem::current_path(prevCwd, ec);
    std::filesystem::remove(archivePath, ec);
    if (rc != 0) {
      errorOut = "Archive extraction failed: " + extCmd;
      return false;
    }
    return true;
  }

  errorOut = "Unsupported provider kind: " + m_tpl.kind;
  return false;
}

ExecutionContext CommandDrivenProvider::prepareExecution(
    const RequirementSpec &spec, const std::string &command,
    const std::vector<std::string> &args,
    const std::string &workingDir) const {
  ExecutionContext ctx;
  ctx.workingDirectory = workingDir;
  ctx.providerName = m_tpl.name;

  std::string envRoot = spec.envRoot;
  if (!m_tpl.runPrefix.empty() && !envRoot.empty()) {
    std::map<std::string, std::string> vars = {
        {"envRoot", std::filesystem::path(envRoot).generic_string()},
        {"envExecutable", pythonBinForEnv(envRoot)},
    };
    ctx.executable = expandTemplate(m_tpl.runPrefix[0], vars);
    for (size_t i = 1; i < m_tpl.runPrefix.size(); ++i) {
      ctx.arguments.push_back(expandTemplate(m_tpl.runPrefix[i], vars));
    }
    for (const auto &pkg : spec.requiredPackages) {
      if (m_tpl.runPrefix[0] == "uv") {
        ctx.arguments.push_back("--with");
        ctx.arguments.push_back(pkg);
      }
    }
    ctx.arguments.push_back(command);
    for (const auto &a : args) {
      ctx.arguments.push_back(a);
    }
    return ctx;
  }

  ResolvedResource res = query(spec);
  return ProviderRegistry::buildDirectExecution(res, command, args, workingDir);
}

void ProviderRegistry::loadFromStrideRoot(const std::string &strideRoot) {
  m_providers.clear();
  if (!strideRoot.empty()) {
    loadFromFile((std::filesystem::path(strideRoot) / "tools" / "Providers.stride")
                     .generic_string());
  }
  std::string userDir = ComponentRegistry::defaultUserStrideDir();
  if (!userDir.empty()) {
    loadFromFile(
        (std::filesystem::path(userDir) / "config.stride").generic_string());
  }
}

void ProviderRegistry::loadFromFile(const std::string &strideFile) {
  std::error_code ec;
  if (strideFile.empty() || !std::filesystem::exists(strideFile, ec)) {
    return;
  }
  ASTNode tree = AST::parseFile(strideFile.c_str(), nullptr);
  if (!tree) {
    return;
  }
  for (const auto &child : tree->getChildren()) {
    if (!child || child->getNodeType() != AST::Declaration) {
      continue;
    }
    auto decl = std::static_pointer_cast<DeclarationNode>(child);
    const std::string &et = decl->getEntityType();
    if (et != "environmentProvider" && et != "workspaceProvider") {
      continue;
    }
    if (!platformAllowed(decl)) {
      continue;
    }
    ProviderTemplate tpl;
    tpl.name = decl->getName();
    tpl.category = et;
    tpl.kind = ASTQuery::stringProperty(decl, "kind");
    if (auto pNode = decl->getPropertyValue("priority");
        pNode && pNode->getNodeType() == AST::Int) {
      tpl.priority =
          static_cast<int>(std::static_pointer_cast<ValueNode>(pNode)->getIntValue());
    }
    tpl.probeCommand = ASTQuery::stringProperty(decl, "probeCommand");
    tpl.createEnvCommand = ASTQuery::stringProperty(decl, "createEnvCommand");
    tpl.installPackagesCommand =
        ASTQuery::stringProperty(decl, "installPackagesCommand");
    tpl.runPrefix = readStringList(decl->getPropertyValue("runPrefix"));
    tpl.cloneCommand = ASTQuery::stringProperty(decl, "cloneCommand");
    tpl.cloneDefaultCommand =
        ASTQuery::stringProperty(decl, "cloneDefaultCommand");
    tpl.sparseCommand = ASTQuery::stringProperty(decl, "sparseCommand");
    tpl.initCommand = ASTQuery::stringProperty(decl, "initCommand");
    tpl.updateCommand = ASTQuery::stringProperty(decl, "updateCommand");
    tpl.downloadCommand = ASTQuery::stringProperty(decl, "downloadCommand");
    tpl.extractCommand = ASTQuery::stringProperty(decl, "extractCommand");

    registerProvider(std::make_shared<CommandDrivenProvider>(std::move(tpl)));
  }
}

void ProviderRegistry::registerProvider(
    std::shared_ptr<IResourceProvider> provider) {
  if (!provider) {
    return;
  }
  // Replace existing provider with same ID so user config can override built-in
  for (auto &existing : m_providers) {
    if (existing->providerId() == provider->providerId()) {
      existing = std::move(provider);
      std::stable_sort(
          m_providers.begin(), m_providers.end(),
          [](const auto &a, const auto &b) { return a->priority() < b->priority(); });
      return;
    }
  }
  m_providers.push_back(std::move(provider));
  std::stable_sort(
      m_providers.begin(), m_providers.end(),
      [](const auto &a, const auto &b) { return a->priority() < b->priority(); });
}

std::shared_ptr<IResourceProvider>
ProviderRegistry::selectProvider(const std::string &kind,
                                 const std::string &preferredName,
                                 bool requireHostAvailable) const {
  if (!preferredName.empty()) {
    for (const auto &p : m_providers) {
      if ((p->providerId() == preferredName || p->kind() == preferredName) &&
          (!requireHostAvailable || p->isAvailableOnHost())) {
        return p;
      }
    }
  }
  for (const auto &p : m_providers) {
    if (p->kind() == kind && (!requireHostAvailable || p->isAvailableOnHost())) {
      return p;
    }
  }
  return nullptr;
}

ExecutionContext ProviderRegistry::buildDirectExecution(
    const ResolvedResource &res, const std::string &command,
    const std::vector<std::string> &args, const std::string &workingDir) {
  ExecutionContext ctx;
  ctx.workingDirectory = workingDir;
  ctx.envVars = res.envVars;
  ctx.prependPathDirs = res.prependPathDirs;
  ctx.envScript = res.envScript;
  ctx.providerName = res.providerName;

  std::string resolvedCmd = command;
  if ((command == "python" || command == "python3") &&
      !res.executablePath.empty()) {
    resolvedCmd = res.executablePath;
  }

  if (!res.envScript.empty()) {
    std::ostringstream oss;
#if defined(_WIN32)
    oss << "call \"" << res.envScript << "\" && \"" << resolvedCmd << "\"";
    for (const auto &a : args) {
      oss << " \"" << a << "\"";
    }
    ctx.executable = "cmd.exe";
    ctx.arguments = {"/c", oss.str()};
#else
    oss << ". \"" << res.envScript << "\" && exec \"" << resolvedCmd << "\"";
    for (const auto &a : args) {
      oss << " \"" << a << "\"";
    }
    ctx.executable = "/bin/sh";
    ctx.arguments = {"-c", oss.str()};
#endif
    return ctx;
  }

  ctx.executable = resolvedCmd;
  ctx.arguments = args;
  return ctx;
}

} // namespace strd

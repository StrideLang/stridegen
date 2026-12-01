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

#ifndef TOOLMANAGER_HPP
#define TOOLMANAGER_HPP

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "stride/parser/ast.h"
#include "stride/stridegen/resourceprovider.hpp"

namespace strd {

struct ToolTemplate {
  std::string strideName;
  std::string displayName;
  std::string output;
  std::string meta;
};

struct ToolSearch {
  std::string rootPathRegex;
  std::string nameRegex;
  std::string envVar;
  std::vector<std::string> expectedFiles;
};

struct PathTemplate {
  std::string strideName;
  std::string displayName;
  std::string output;
  std::string meta;
};

struct PathSearch {
  std::string rootPathRegex;
  std::string envVar;
  std::vector<std::string> expectedFiles;
};

struct ToolManualProvision {
  std::string targetTemplate; // toolTemplate or pathTemplate name
  std::string instructions;
  std::string downloadUrl;
  std::string licenseUrl;
  std::vector<std::string> expectedFiles;
};

struct ToolDownloadSpec {
  std::string targetTemplate;
  std::string toolVersion;
  std::string url;
  std::string sha256;
  std::string archiveSubpath;
};

struct ToolInstallation {
  std::string name;         // Logical tool key (matches template 'output')
  std::string toolTemplate; // Optional template strideName
  std::string executable;
  std::string toolVersion;
  std::string source = "discovered"; // "manual" | "discovered" | "managed" | "env"
  std::vector<std::string> prependPath;
  std::map<std::string, std::string> envVars;
  std::string envScript;
  bool active = true;
  std::string originFile;
};

struct PathInstallation {
  std::string name;         // Logical path key (matches template 'output')
  std::string pathTemplate; // Optional template strideName
  std::string path;
  std::string sdkVersion;
  std::string source = "discovered"; // "manual" | "discovered" | "managed" | "env"
  std::map<std::string, std::string> envVars;
  std::string envScript;
  bool active = true;
  std::string originFile;
};

struct PythonInstallation {
  std::string name = "Default";
  std::string provider = "manual"; // "manual" | "uv" | "venv" | "conda" | providerId
  std::string executable;
  std::string envRoot;
  std::string pythonVersion;
  std::string source = "manual"; // "manual" | "managed" | "discovered"
  bool isDefault = false;
  std::string originFile;
};

struct ToolVerificationResult {
  std::string name;
  bool isPath = false;
  bool ok = false;
  std::string resolvedPath;
  std::string source;
  std::vector<std::string> missingFiles;
  std::string hint;
};

class ToolManager {
public:
  ToolManager() = default;
  explicit ToolManager(std::string strideRoot,
                       std::string userDirOverride = "",
                       std::string envDirOverride = "");

  void setStrideRoot(const std::string &strideRoot) {
    m_strideRoot = strideRoot;
  }
  void setUserStrideDir(const std::string &userDir) {
    m_userStrideDir = userDir;
  }
  void setEnvDir(const std::string &envDir) { m_envDir = envDir; }

  std::string effectiveUserStrideDir() const;
  std::string effectiveEnvDir() const;
  std::string userInstallationsFile() const;
  std::string projectInstallationsFile() const;

  void readTemplates();
  void readTemplatesFromDir(const std::string &toolsDir);
  void readLocalConfigs();

  /// Re-scan PATH and default search locations and update user installations
  /// file. Preserves `source: "manual"` and `source: "managed"` entries unless
  /// `force` is true.
  void updateAllLocalConfigs(bool force = false);

  std::string findTool(const std::string &key) const;
  std::string findPath(const std::string &key) const;

  const ToolInstallation *findToolInstallation(const std::string &key) const;
  const PathInstallation *findPathInstallation(const std::string &key) const;
  const PythonInstallation *
  findPythonInstallation(const std::string &profileName = "") const;
  std::string defaultPythonExecutable() const;

  /// Persist a manual (or managed) tool, path, or Python installation to user
  /// (`~/.stride/local/installations.stride`) or project
  /// (`.stride_env/local.stride`) scope.
  bool setManualTool(const ToolInstallation &inst, bool projectScope,
                     std::string &errorOut);
  bool setManualPath(const PathInstallation &inst, bool projectScope,
                     std::string &errorOut);
  bool setManualPython(const PythonInstallation &inst, bool projectScope,
                       std::string &errorOut);
  bool unsetEntry(const std::string &name, bool projectScope,
                  std::string &errorOut);
  bool setActiveVersion(const std::string &name,
                        const std::string &versionOrProfile, bool projectScope,
                        std::string &errorOut);

  /// Import a pre-downloaded local archive (e.g., vendor SDK .zip/.tar.gz)
  /// into `~/.stride/tools/<name>/` and register it as a managed installation.
  bool importLocalArchive(const std::string &name,
                          const std::string &archivePath, bool asPath,
                          bool projectScope, std::string &errorOut);

  /// Download and install a tool/SDK that has a `toolDownload` template entry.
  bool installFromTemplate(const std::string &name, bool projectScope,
                           std::string &errorOut);

  /// Validate that a registered tool/path exists and contains all
  /// `expectedFiles`.
  ToolVerificationResult verifyEntry(const std::string &name) const;
  std::vector<ToolVerificationResult> verifyAll() const;

  ProviderRegistry &providerRegistry() { return m_providerRegistry; }
  const ProviderRegistry &providerRegistry() const {
    return m_providerRegistry;
  }

  ExecutionContext
  prepareToolExecution(const std::string &toolName,
                       const std::vector<std::string> &args,
                       const std::string &workingDir = "") const;

  ExecutionContext
  preparePythonExecution(const std::string &profileName,
                         const std::string &command,
                         const std::vector<std::string> &args,
                         const std::vector<std::string> &extraPackages = {},
                         const std::string &workingDir = "") const;

  std::map<std::string, std::string> localTools;
  std::vector<std::shared_ptr<ToolTemplate>> toolTemplates;
  std::map<std::string, std::shared_ptr<ToolSearch>> toolSearches;

  std::map<std::string, std::string> localPaths;
  std::vector<std::shared_ptr<PathTemplate>> pathTemplates;
  std::map<std::string, std::shared_ptr<PathSearch>> pathSearches;

  std::map<std::string, ToolManualProvision> manualProvisions;
  std::map<std::string, ToolDownloadSpec> downloadSpecs;

  std::vector<ToolInstallation> toolInstallations;
  std::vector<PathInstallation> pathInstallations;
  std::vector<PythonInstallation> pythonInstallations;

private:
  void loadInstallationsFile(const std::string &filePath,
                             std::vector<ToolInstallation> &toolsOut,
                             std::vector<PathInstallation> &pathsOut,
                             std::vector<PythonInstallation> &pythonsOut) const;
  bool writeInstallationsFile(const std::string &filePath,
                              const std::vector<ToolInstallation> &tools,
                              const std::vector<PathInstallation> &paths,
                              const std::vector<PythonInstallation> &pythons,
                              std::string &errorOut) const;
  void rebuildActiveMaps();

  std::string m_strideRoot;
  std::string m_userStrideDir;
  std::string m_envDir;
  ProviderRegistry m_providerRegistry;
};

} // namespace strd

#endif // TOOLMANAGER_HPP

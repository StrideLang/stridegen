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

#ifndef STRIDE_RESOURCEPROVIDER_HPP
#define STRIDE_RESOURCEPROVIDER_HPP

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace strd {

enum class RequirementKind {
  Tool,
  Path,
  ExternalSdk,
  PythonEnv,
  Component,
};

struct RequirementSpec {
  RequirementKind kind = RequirementKind::Tool;
  std::string name;
  std::string version;
  std::string preferredProvider;
  std::string gitUrl;
  std::string gitRef;
  std::string archiveUrl;
  std::string sha256;
  std::vector<std::string> sparsePaths;
  std::vector<std::string> requiredPackages;
  std::vector<std::string> expectedFiles;
  std::string envRoot;
};

struct ResolvedResource {
  bool found = false;
  std::string name;
  std::string version;
  std::string rootPath;
  std::string executablePath;
  std::vector<std::string> includePaths;
  std::vector<std::string> prependPathDirs;
  std::map<std::string, std::string> envVars;
  std::string envScript;
  std::string providerName;
};

struct ExecutionContext {
  std::string executable;
  std::vector<std::string> arguments;
  std::string workingDirectory;
  std::map<std::string, std::string> envVars;
  std::vector<std::string> prependPathDirs;
  std::string envScript;
  std::string providerName;
};

struct ProviderTemplate {
  std::string name;
  std::string category; // "environmentProvider" or "workspaceProvider"
  std::string kind;     // "python", "git", "west", "archive"
  int priority = 100;
  std::string probeCommand;
  std::string createEnvCommand;
  std::string installPackagesCommand;
  std::vector<std::string> runPrefix;
  std::string cloneCommand;
  std::string cloneDefaultCommand;
  std::string sparseCommand;
  std::string initCommand;
  std::string updateCommand;
  std::string downloadCommand;
  std::string extractCommand;
};

class IResourceProvider {
public:
  virtual ~IResourceProvider() = default;
  virtual std::string providerId() const = 0;
  virtual std::string kind() const = 0;
  virtual int priority() const = 0;
  virtual bool isAvailableOnHost() const = 0;

  // 1. Inspect where the resource/environment is on disk
  virtual ResolvedResource query(const RequirementSpec &spec) const = 0;

  // 2. Create/install the environment or download the SDK/component on disk
  virtual bool provision(const RequirementSpec &spec,
                         const std::string &destinationRoot,
                         std::string &errorOut) = 0;

  // 3. Start/enter the environment and return wrapped command + envVars map
  virtual ExecutionContext prepareExecution(
      const RequirementSpec &spec, const std::string &command,
      const std::vector<std::string> &args,
      const std::string &workingDir = "") const = 0;
};

class CommandDrivenProvider : public IResourceProvider {
public:
  explicit CommandDrivenProvider(ProviderTemplate tpl);

  std::string providerId() const override { return m_tpl.name; }
  std::string kind() const override { return m_tpl.kind; }
  int priority() const override { return m_tpl.priority; }
  bool isAvailableOnHost() const override;

  ResolvedResource query(const RequirementSpec &spec) const override;
  bool provision(const RequirementSpec &spec,
                 const std::string &destinationRoot,
                 std::string &errorOut) override;
  ExecutionContext prepareExecution(
      const RequirementSpec &spec, const std::string &command,
      const std::vector<std::string> &args,
      const std::string &workingDir = "") const override;

  const ProviderTemplate &templateSpec() const { return m_tpl; }

  /// Substitute `%key%` tokens in a command template string.
  static std::string expandTemplate(const std::string &tpl,
                                    const std::map<std::string, std::string> &vars);

private:
  ProviderTemplate m_tpl;
};

class ProviderRegistry {
public:
  ProviderRegistry() = default;

  /// Load provider definitions from `<strideRoot>/tools/Providers.stride` and
  /// optional user overrides in `<userStrideDir>/config.stride`.
  void loadFromStrideRoot(const std::string &strideRoot);
  void loadFromFile(const std::string &strideFile);

  void registerProvider(std::shared_ptr<IResourceProvider> provider);

  const std::vector<std::shared_ptr<IResourceProvider>> &providers() const {
    return m_providers;
  }

  /// Find the highest-priority available provider matching `kind` (and
  /// optionally `preferredName`).
  std::shared_ptr<IResourceProvider>
  selectProvider(const std::string &kind,
                 const std::string &preferredName = "",
                 bool requireHostAvailable = true) const;

  /// Build an ExecutionContext from a ResolvedResource (applying prependPath,
  /// envVars, and envScript wrapping when no external runner prefix is used).
  static ExecutionContext buildDirectExecution(
      const ResolvedResource &res, const std::string &command,
      const std::vector<std::string> &args,
      const std::string &workingDir = "");

private:
  std::vector<std::shared_ptr<IResourceProvider>> m_providers;
};

} // namespace strd

#endif // STRIDE_RESOURCEPROVIDER_HPP

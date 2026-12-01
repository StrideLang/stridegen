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

#ifndef STRIDE_COMPONENTREGISTRY_HPP
#define STRIDE_COMPONENTREGISTRY_HPP

#include "stride/stridegen/componentmanifest.hpp"

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace strd {

struct EnvironmentConfig {
  std::string envRoot;
  bool isolated = false;
  std::string strideVersion;
};

struct ComponentDiscoveryOptions {
  std::string strideRoot;
  std::string envDir;
  std::vector<std::string> libPaths;
  std::vector<std::string> explicitComponents;
  bool includeGlobalUser = true;
  bool includeStrideRootComponents = true;
  bool noExternalLibs = false;
  bool allowHardwareOverride = false;
  bool verifySig = false;
  std::string keyringPath;
};

class ComponentRegistry {
public:
  ComponentRegistry() = default;

  /// Discover and load Component.stride manifests from the configured search
  /// roots (active virtual env, user-global, $STRIDEROOT/components,
  /// STRIDE_COMPONENT_PATH, and CLI -L paths).
  bool discover(const ComponentDiscoveryOptions &opts,
                std::vector<std::string> *errors = nullptr);

  /// Add a single component directory directly (e.g. from `--component <path>`).
  bool addComponentDir(const std::string &dir, std::string &error);

  const std::vector<ComponentManifest> &allComponents() const {
    return m_components;
  }

  /// Find the highest-version component matching `name` and optional bounds.
  std::optional<ComponentManifest>
  findComponent(const std::string &name,
                const VersionRequirement &req = VersionRequirement{}) const;

  /// Find all latest-version Code/Hybrid components claiming `namespaceName`.
  std::vector<ComponentManifest>
  findByNamespace(const std::string &namespaceName) const;

  /// Return the latest version of each Hardware/Hybrid component.
  std::vector<ComponentManifest> hardwareComponents() const;

  /// Return the latest version of each Framework/Hybrid/Hardware component.
  std::vector<ComponentManifest> frameworkComponents() const;

  /// Return the active virtual environment config if one was detected.
  const std::optional<EnvironmentConfig> &activeEnvironment() const {
    return m_activeEnv;
  }

  /// Resolve the default user-global Stride root (~/.stride or
  /// %LOCALAPPDATA%/Stride on Windows, overridable via STRIDE_HOME).
  static std::string defaultUserStrideDir();

  /// Resolve the default user-global components directory (~/.stride/components
  /// or %LOCALAPPDATA%/Stride/components on Windows).
  static std::string defaultUserComponentsDir();

  /// Walk up from `startDir` looking for `.stride_env/`.
  static std::string findLocalEnvironmentDir(const std::string &startDir);

  /// Check whether `manifest.frameworks` is satisfied by any (name, version) in
  /// `activeFrameworkChain`. Pure-code manifests with empty `frameworks` pass.
  static bool checkFrameworkCompatibility(
      const ComponentManifest &manifest,
      const std::vector<std::pair<std::string, std::string>>
          &activeFrameworkChain,
      std::string &error);

private:
  void scanSearchRoot(const std::string &rootDir,
                      std::vector<std::string> *errors);
  void loadEnvConfig(const std::string &envDir);

  std::optional<EnvironmentConfig> m_activeEnv;
  std::vector<ComponentManifest> m_components;
};

} // namespace strd

#endif // STRIDE_COMPONENTREGISTRY_HPP

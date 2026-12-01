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

#ifndef STRIDE_COMPONENTMANIFEST_HPP
#define STRIDE_COMPONENTMANIFEST_HPP

#include <string>
#include <vector>

namespace strd {

enum class ComponentKind {
  Code,
  Hardware,
  Hybrid,
  Framework,
  Toolchain,
};

const char *componentKindName(ComponentKind kind);

struct VersionRequirement {
  std::string minVersion;
  std::string maxVersion;
  bool maxInclusive = false;
};

struct FrameworkRequirement {
  std::string framework;
  VersionRequirement version;
};

struct ComponentRequirement {
  std::string name;
  VersionRequirement version;
};

struct ProvidesSpec {
  std::vector<std::string> platforms;
  std::vector<std::string> systems;
  std::vector<std::string> frameworks;
  std::vector<std::string> devices;
  std::vector<std::string> boards;
};

struct ExternalSdkSpec {
  std::string name;
  std::string version;
  std::string provider;
  std::string gitUrl;
  std::string tag;
  std::string commit;
  std::string archiveUrl;
  std::string sha256;
  std::vector<std::string> sparsePaths;
  std::string outputPathToken;
};

struct LifecycleInfo {
  std::string production;
  std::string support;
  std::string since;
  std::string replacedBy;
  std::string note;
};

struct NativeTargetSpec {
  std::string triple;
  std::string mcu;
  std::string jitPath;
  std::string aotPath;
  std::vector<std::string> systemLibs;
};

struct ComponentManifest {
  std::string name;
  std::string version;
  ComponentKind kind = ComponentKind::Code;
  std::string namespaceName;
  std::string minStrideVersion;
  std::string maxStrideVersion;
  std::string license;
  std::string entry;

  std::vector<std::string> exports;
  bool strictExports = true;

  ProvidesSpec provides;
  std::vector<ComponentRequirement> dependencies;
  std::vector<FrameworkRequirement> frameworks;
  std::vector<ComponentRequirement> toolchains;
  std::vector<ExternalSdkSpec> externalSdks;
  LifecycleInfo lifecycle;
  std::vector<std::string> systemDependencies;
  std::vector<std::string> requiredTools;
  std::vector<std::string> features;
  std::vector<std::string> defaultFeatures;

  bool native = false;
  std::string nativeAbi = "c";
  std::vector<NativeTargetSpec> nativeTargets;

  std::string rootDir;
  std::string manifestPath;

  bool providesCode() const {
    return kind == ComponentKind::Code || kind == ComponentKind::Hybrid;
  }

  bool providesHardware() const {
    return kind == ComponentKind::Hardware || kind == ComponentKind::Hybrid;
  }

  bool providesFramework() const {
    return kind == ComponentKind::Framework || kind == ComponentKind::Hybrid ||
           kind == ComponentKind::Hardware;
  }

  std::string srcDir() const;
  std::string hardwareDir() const;
  std::string platformsDir() const;
  std::string systemsDir() const;
  std::string frameworksDir() const;
  std::string nativeDir() const;
};

/// Compare two dotted version strings (e.g. "1.2.0" vs "1.10").
/// Returns <0 if a < b, 0 if equal, >0 if a > b.
int compareVersions(const std::string &a, const std::string &b);

/// Check whether `version` satisfies [minVersion, maxVersion) (or inclusive if maxInclusive).
bool satisfiesVersion(const std::string &version, const VersionRequirement &req);

/// Parse and validate a Component.stride manifest file.
bool parseComponentManifest(const std::string &manifestPath,
                            ComponentManifest &out, std::string &error);

} // namespace strd

#endif // STRIDE_COMPONENTMANIFEST_HPP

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

#include "gtest/gtest.h"

#include "stride/stridegen/componentintegrity.hpp"
#include "stride/stridegen/componentmanifest.hpp"
#include "stride/stridegen/componentregistry.hpp"
#include "stride/stridegen/hardwareresolver.hpp"
#include "stride/stridegen/stridesystem.hpp"
#include "stride/parser/valuenode.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

using namespace strd;

namespace {

class TempDir {
public:
  explicit TempDir(const std::string &prefix) {
    m_path = std::filesystem::temp_directory_path() /
             (prefix + "_" + std::to_string(std::rand()));
    std::filesystem::create_directories(m_path);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(m_path, ec);
  }
  void write(const std::string &rel, const std::string &content) const {
    auto full = m_path / rel;
    std::filesystem::create_directories(full.parent_path());
    std::ofstream(full) << content;
  }
  std::string str() const { return m_path.generic_string(); }
  std::filesystem::path path() const { return m_path; }

private:
  std::filesystem::path m_path;
};

} // namespace

TEST(ComponentManifestTest, ParsesCodeComponentAndTypedRequirements) {
  TempDir dir("stride_comp_manifest");
  dir.write("src/AcmeDsp.stride", "package AcmeDsp\n");
  dir.write("Component.stride", R"(
componentManifest AcmeDsp {
    name: "acme_dsp"
    componentVersion: "1.2.3"
    kind: ComponentKind::Code
    namespace: "AcmeDsp"
    entry: "src/AcmeDsp.stride"
    exports: ["AcmeDsp", "AcmeDsp::Filter"]
    strictExports: on
    frameworks: [
        frameworkRequirement {
            framework: "JIT"
            minVersion: "1.0"
            maxVersion: "2.0"
        },
        frameworkRequirement {
            framework: "Cpp"
            minVersion: "1.0"
            maxVersion: "1.5"
            maxInclusive: on
        }
    ]
    dependencies: [
        componentRequirement {
            name: "core_math"
            minVersion: "0.5.0"
        }
    ]
    systemDependencies: ["fftw3"]
    native: on
}
)");

  ComponentManifest m;
  std::string err;
  ASSERT_TRUE(parseComponentManifest(dir.str() + "/Component.stride", m, err))
      << err;
  EXPECT_EQ(m.name, "acme_dsp");
  EXPECT_EQ(m.version, "1.2.3");
  EXPECT_EQ(m.kind, ComponentKind::Code);
  EXPECT_EQ(m.namespaceName, "AcmeDsp");
  EXPECT_TRUE(m.strictExports);
  EXPECT_TRUE(m.native);
  ASSERT_EQ(m.frameworks.size(), 2u);
  EXPECT_EQ(m.frameworks[0].framework, "JIT");
  EXPECT_EQ(m.frameworks[0].version.minVersion, "1.0");
  EXPECT_EQ(m.frameworks[0].version.maxVersion, "2.0");
  EXPECT_FALSE(m.frameworks[0].version.maxInclusive);
  EXPECT_TRUE(m.frameworks[1].version.maxInclusive);
  ASSERT_EQ(m.dependencies.size(), 1u);
  EXPECT_EQ(m.dependencies[0].name, "core_math");
  ASSERT_EQ(m.systemDependencies.size(), 1u);
  EXPECT_EQ(m.systemDependencies[0], "fftw3");
}

TEST(ComponentManifestTest, RejectsStringKindAndUntypedFramework) {
  TempDir dir("stride_comp_invalid");
  dir.write("bad_kind/Component.stride", R"(
componentManifest BadKind {
    name: "bad_kind"
    componentVersion: "1.0.0"
    kind: "hardware"
}
)");
  ComponentManifest m;
  std::string err;
  EXPECT_FALSE(
      parseComponentManifest(dir.str() + "/bad_kind/Component.stride", m, err));
  EXPECT_NE(err.find("ComponentKind"), std::string::npos);

  dir.write("bad_fw/Component.stride", R"(
componentManifest BadFw {
    name: "bad_fw"
    componentVersion: "1.0.0"
    kind: ComponentKind::Hardware
    frameworks: ["JIT@^1.0"]
}
)");
  err.clear();
  EXPECT_FALSE(
      parseComponentManifest(dir.str() + "/bad_fw/Component.stride", m, err));
  EXPECT_NE(err.find("frameworkRequirement"), std::string::npos);
}

TEST(ComponentManifestTest, VersionComparisonAndBounds) {
  VersionRequirement halfOpen{"1.0", "2.0", false};
  EXPECT_TRUE(satisfiesVersion("1.0", halfOpen));
  EXPECT_TRUE(satisfiesVersion("1.10.2", halfOpen));
  EXPECT_FALSE(satisfiesVersion("0.9.9", halfOpen));
  EXPECT_FALSE(satisfiesVersion("2.0", halfOpen));

  VersionRequirement inclusive{"1.0", "2.0", true};
  EXPECT_TRUE(satisfiesVersion("2.0.0", inclusive));
  EXPECT_FALSE(satisfiesVersion("2.0.1", inclusive));
}

TEST(ComponentRegistryTest, DiscoversSideBySideVersionsAndVirtualEnv) {
  TempDir root("stride_comp_reg");
  root.write("global/components/acme_dsp/1.0.0/src/AcmeDsp.stride",
             "package AcmeDsp\n");
  root.write("global/components/acme_dsp/1.0.0/Component.stride", R"(
componentManifest AcmeDsp {
    name: "acme_dsp"
    componentVersion: "1.0.0"
    namespace: "AcmeDsp"
}
)");
  root.write("global/components/acme_dsp/1.2.0/src/AcmeDsp.stride",
             "package AcmeDsp\n");
  root.write("global/components/acme_dsp/1.2.0/Component.stride", R"(
componentManifest AcmeDsp {
    name: "acme_dsp"
    componentVersion: "1.2.0"
    namespace: "AcmeDsp"
}
)");
  root.write("env/Env.stride", R"(
strideEnvironment Dev {
    isolated: on
}
)");
  root.write("env/components/local_only/0.1.0/src/LocalOnly.stride",
             "package LocalOnly\n");
  root.write("env/components/local_only/0.1.0/Component.stride", R"(
componentManifest LocalOnly {
    name: "local_only"
    componentVersion: "0.1.0"
    namespace: "LocalOnly"
}
)");

  // Non-isolated discovery picks highest version (1.2.0) from libPaths.
  ComponentRegistry reg;
  ComponentDiscoveryOptions opts;
  opts.includeGlobalUser = false;
  opts.includeStrideRootComponents = false;
  opts.libPaths = {root.str() + "/global/components"};
  std::vector<std::string> errors;
  ASSERT_TRUE(reg.discover(opts, &errors)) << (errors.empty() ? "" : errors[0]);
  auto found = reg.findComponent("acme_dsp");
  ASSERT_TRUE(found.has_value());
  EXPECT_EQ(found->version, "1.2.0");

  // Isolated virtual environment skips global/strideRoot components.
  ComponentDiscoveryOptions envOpts;
  envOpts.strideRoot = root.str() + "/global";
  envOpts.envDir = root.str() + "/env";
  envOpts.includeGlobalUser = false;
  envOpts.includeStrideRootComponents = true;
  errors.clear();
  ASSERT_TRUE(reg.discover(envOpts, &errors));
  EXPECT_TRUE(reg.activeEnvironment().has_value());
  EXPECT_TRUE(reg.activeEnvironment()->isolated);
  EXPECT_TRUE(reg.findComponent("local_only").has_value());
  EXPECT_FALSE(reg.findComponent("acme_dsp").has_value());
}

TEST(HardwareComponentTest, ResolvesGlobalBspAndBlocksBuiltInShadowing) {
  TempDir root("stride_hw_comp");
  // Minimal built-in strideroot with one core
  root.write("strideroot/hardware/builtin/cores/BuiltinCore.stride", R"(
core BuiltinCore {
    arch: "cortex-m4"
}
)");
  // Installed hardware component in strideroot/components/
  std::string comp = "strideroot/components/custom_bsp/1.0.0";
  root.write(comp + "/Component.stride", R"(
componentManifest CustomBsp {
    name: "custom_bsp"
    componentVersion: "1.0.0"
    kind: ComponentKind::Hardware
    frameworks: [
        frameworkRequirement {
            framework: "Cpp"
            minVersion: "1.0"
        }
    ]
}
)");
  root.write(comp + "/hardware/custom/cores/CustomCore.stride", R"(
core CustomCore {
    arch: "cortex-m4"
}
)");
  root.write(comp + "/hardware/custom/devices/CustomMcu.stride", R"(
device CustomMcu {
    overlays: CustomCore
}
)");
  root.write(comp + "/hardware/custom/boards/CustomBoard.stride", R"(
hardwareBoard CustomBoard {
    overlays: CustomMcu
}
)");
  root.write(comp + "/platforms/CustomPlatform/Platform.stride", R"(
platform CustomPlatform {
    supportedDevices: [CustomMcu]
}
)");

  ComponentRegistry reg;
  ComponentDiscoveryOptions opts;
  opts.strideRoot = root.str() + "/strideroot";
  opts.includeGlobalUser = false;
  std::vector<std::string> errors;
  ASSERT_TRUE(reg.discover(opts, &errors));
  ASSERT_EQ(reg.hardwareComponents().size(), 1u);

  HardwareResolver resolver(root.str() + "/strideroot");
  resolver.addComponents(reg);

  std::string err;
  auto hw = resolver.resolve("CustomPlatform", "CustomBoard", &err);
  ASSERT_TRUE(hw.has_value()) << err;
  EXPECT_TRUE(hw->hasLayer("CustomBoard"));
  EXPECT_TRUE(hw->hasLayer("CustomMcu"));
  EXPECT_TRUE(hw->hasLayer("CustomCore"));

  auto platforms = resolver.platformsSupporting(*hw);
  ASSERT_EQ(platforms.size(), 1u);
  EXPECT_EQ(platforms[0], "CustomPlatform");

  // External component trying to shadow BuiltinCore must fail by default.
  root.write(comp + "/hardware/custom/cores/BuiltinCore.stride", R"(
core BuiltinCore {
    arch: "evil"
}
)");
  err.clear();
  auto shadowed = resolver.resolve("", "BuiltinCore", &err);
  EXPECT_FALSE(shadowed.has_value());
  EXPECT_NE(err.find("shadow"), std::string::npos);

  resolver.setAllowHardwareOverride(true);
  err.clear();
  auto overridden = resolver.resolve("", "BuiltinCore", &err);
  ASSERT_TRUE(overridden.has_value()) << err;
}

TEST(StrideSystemComponentTest, EnforcesNamespaceScopingExportsAndNoStdlibShadowing) {
  TempDir root("stride_sys_comp");
  // Minimal strideroot with a stdlib Math.stride and JIT framework
  root.write("strideroot/library/1.0/Math.stride", "constant Pi { value: 3.14 }\n");
  root.write("strideroot/frameworks/JIT/1.0/platformlib/Framework.stride", R"(
_frameworkDescription _JitFramework {
    frameworkName: "JIT"
    defaultDataType: Real
}
)");

  // Valid code component
  std::string comp = "comps/acme_dsp/1.0.0";
  root.write(comp + "/Component.stride", R"(
componentManifest AcmeDsp {
    name: "acme_dsp"
    componentVersion: "1.0.0"
    kind: ComponentKind::Code
    namespace: "AcmeDsp"
    exports: ["AcmeDsp", "AcmeDsp::Filter"]
    strictExports: on
    frameworks: [
        frameworkRequirement {
            framework: "JIT"
            minVersion: "1.0"
        }
    ]
}
)");
  root.write(comp + "/src/Filter.stride", R"(
package AcmeDsp::Filter
constant BiquadDefault { value: 1.0 }
)");
  root.write(comp + "/src/InternalHelper.stride", R"(
package AcmeDsp::InternalHelper
constant SecretCoeff { value: 42.0 }
)");

  // Malicious/clashing component trying to shadow stdlib Math
  std::string clash = "comps/fake_math/1.0.0";
  root.write(clash + "/Component.stride", R"(
componentManifest FakeMath {
    name: "fake_math"
    componentVersion: "1.0.0"
    kind: ComponentKind::Code
    namespace: "Math"
}
)");
  root.write(clash + "/src/Math.stride", R"(
package Math
constant Pi { value: 99.0 }
)");

  ComponentDiscoveryOptions compOpts;
  compOpts.strideRoot = root.str() + "/strideroot";
  compOpts.includeGlobalUser = false;
  compOpts.includeStrideRootComponents = false;
  compOpts.libPaths = {root.str() + "/comps"};

  StrideSystem sys(root.str() + "/strideroot", "JIT", 1, 0, {},
                   FeatureConfig(), {}, compOpts);

  // 1. Exported submodule loads and is forced into AcmeDsp namespace.
  auto nodes = sys.loadImportTree("AcmeDsp::Filter", "");
  ASSERT_TRUE(sys.getErrors().empty()) << sys.getErrors().front();
  ASSERT_EQ(nodes.size(), 1u);
  auto nsProp = nodes[0]->getCompilerProperty("namespaceTree");
  ASSERT_NE(nsProp, nullptr);
  ASSERT_GE(nsProp->getChildren().size(), 1u);
  EXPECT_EQ(
      std::static_pointer_cast<ValueNode>(nsProp->getChildren()[0])
          ->getStringValue(),
      "AcmeDsp");
  auto compTag = nodes[0]->getCompilerProperty("_component_name");
  ASSERT_NE(compTag, nullptr);
  EXPECT_EQ(std::static_pointer_cast<ValueNode>(compTag)->getStringValue(),
            "acme_dsp");

  // 2. Non-exported submodule is rejected under strictExports: on.
  auto blocked = sys.loadImportTree("AcmeDsp::InternalHelper", "");
  EXPECT_TRUE(blocked.empty());
  EXPECT_FALSE(sys.getErrors().empty());

  // 3. Shadowing stdlib Math produces a hard error.
  StrideSystem sys2(root.str() + "/strideroot", "JIT", 1, 0, {},
                    FeatureConfig(), {}, compOpts);
  sys2.loadImportTree("Math", "");
  EXPECT_FALSE(sys2.getErrors().empty());
}

TEST(ComponentIntegrityTest, GeneratesVerifiesAndDetectsTampering) {
  TempDir dir("stride_comp_integrity");
  dir.write("Component.stride", R"(
componentManifest IntegrityDemo {
    name: "integrity_demo"
    componentVersion: "1.0.0"
    namespace: "IntegrityDemo"
}
)");
  dir.write("src/IntegrityDemo.stride", "package IntegrityDemo\n");

  std::string err;
  ASSERT_TRUE(generateComponentChecksums(dir.str(), err)) << err;
  ASSERT_TRUE(verifyComponentChecksums(dir.str(), err)) << err;

  // Tamper with source file and verify checksum mismatch is caught.
  dir.write("src/IntegrityDemo.stride", "package IntegrityDemo\nconstant Tampered { value: 1 }\n");
  err.clear();
  EXPECT_FALSE(verifyComponentChecksums(dir.str(), err));
  EXPECT_NE(err.find("Checksum mismatch"), std::string::npos);

  // Audit binary flags high-risk APIs.
  std::string fakeBin = dir.str() + "/native/test.bin";
  std::filesystem::create_directories(dir.path() / "native");
  {
    std::ofstream out(fakeBin, std::ios::binary);
    const char payload[] = "safe_func\0VirtualAlloc\0other";
    out.write(payload, sizeof(payload));
  }
  std::vector<std::string> flagged;
  ASSERT_TRUE(auditNativeBinary(fakeBin, flagged, err)) << err;
  ASSERT_EQ(flagged.size(), 1u);
  EXPECT_EQ(flagged[0], "VirtualAlloc");
}


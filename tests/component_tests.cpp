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

#include "stride/stridegen/componentindex.hpp"
#include "stride/stridegen/componentintegrity.hpp"
#include "stride/stridegen/componentmanifest.hpp"
#include "stride/stridegen/componentregistry.hpp"
#include "stride/stridegen/hardwareresolver.hpp"
#include "stride/stridegen/resourceprovider.hpp"
#include "stride/stridegen/stridesystem.hpp"
#include "stride/stridegen/toolmanager.hpp"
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

TEST(ComponentManifestTest, ParsesFrameworkProvidesExternalSdkAndLifecycle) {
  TempDir dir("stride_fw_manifest");
  dir.write("Component.stride", R"(
componentManifest FreeRtosComp {
    name: "freertos"
    componentVersion: "1.2.0"
    kind: ComponentKind::Framework
    provides: providesSpec {
        systems: ["FreeRTOS"]
        frameworks: ["FreeRTOS"]
        platforms: ["STM32F7_FreeRTOS"]
        hardware: ["boards/CustomNucleo.stride"]
    }
    toolchains: [
        componentRequirement {
            name: "ArmGcc"
            minVersion: "13.0"
        },
        componentRequirement {
            name: "CMake"
            minVersion: "3.20"
        }
    ]
    externalSdks: [
        externalSdk {
            name: "FreeRTOS-Kernel"
            sdkVersion: "V11.1.0"
            provider: "git"
            gitUrl: "https://github.com/FreeRTOS/FreeRTOS-Kernel.git"
            gitTag: "V11.1.0"
            sparsePaths: ["include", "portable/GCC/ARM_CM7"]
            outputPathToken: "FreeRTOSKernelRoot"
            required: on
        }
    ]
    dependencies: [
        componentRequirement {
            component: "stm32f7_hal"
            minVersion: "1.0.0"
        }
    ]
    lifecycle: lifecycleInfo {
        production: "Active"
        support: "Official"
        since: "2026-01-01"
    }
}
)");

  ComponentManifest m;
  std::string err;
  ASSERT_TRUE(parseComponentManifest(dir.str() + "/Component.stride", m, err)) << err;
  EXPECT_EQ(m.kind, ComponentKind::Framework);
  EXPECT_TRUE(m.providesFramework());
  ASSERT_EQ(m.provides.systems.size(), 1u);
  EXPECT_EQ(m.provides.systems[0], "FreeRTOS");
  ASSERT_EQ(m.provides.frameworks.size(), 1u);
  EXPECT_EQ(m.provides.frameworks[0], "FreeRTOS");
  ASSERT_EQ(m.toolchains.size(), 2u);
  EXPECT_EQ(m.toolchains[0].name, "ArmGcc");
  ASSERT_EQ(m.externalSdks.size(), 1u);
  EXPECT_EQ(m.externalSdks[0].name, "FreeRTOS-Kernel");
  EXPECT_EQ(m.externalSdks[0].provider, "git");
  EXPECT_EQ(m.externalSdks[0].outputPathToken, "FreeRTOSKernelRoot");
  ASSERT_EQ(m.externalSdks[0].sparsePaths.size(), 2u);
  ASSERT_EQ(m.dependencies.size(), 1u);
  EXPECT_EQ(m.dependencies[0].name, "stm32f7_hal");
  EXPECT_EQ(m.lifecycle.production, "Active");
  EXPECT_EQ(m.lifecycle.support, "Official");
  EXPECT_EQ(m.lifecycle.since, "2026-01-01");
}

TEST(StrideSystemComponentTest, MountsExternalFrameworkAndSystemComponent) {
  TempDir root("stride_ext_fw_sys");
  root.write("strideroot/library/1.0/Math.stride", "constant Pi { value: 3.14 }\n");

  std::string comp = "comps/my_rtos/1.0.0";
  root.write(comp + "/Component.stride", R"(
componentManifest MyRtos {
    name: "my_rtos"
    componentVersion: "1.0.0"
    kind: ComponentKind::Framework
    provides: providesSpec {
        systems: ["MyRtos"]
        frameworks: ["MyRtosFw"]
    }
}
)");
  root.write(comp + "/systems/MyRtos/1.0/System.stride", R"(
platform _MyRtosPlatform {
    framework: "MyRtosFw"
    frameworkVersion: "1.0"
    hardware: none
    hardwareVersion: none
    required: on
    rootNamespace: ""
}

system MyRtos {
    platforms: [_MyRtosPlatform]
}
)");
  root.write(comp + "/frameworks/MyRtosFw/1.0/platformlib/Framework.stride", R"(
_frameworkDescription _MyRtosFw {
    frameworkName: "MyRtosFw"
    defaultDataType: Real
}
)");

  ComponentDiscoveryOptions compOpts;
  compOpts.strideRoot = root.str() + "/strideroot";
  compOpts.includeGlobalUser = false;
  compOpts.includeStrideRootComponents = false;
  compOpts.libPaths = {root.str() + "/comps"};

  StrideSystem sys(root.str() + "/strideroot", "MyRtos", 1, 0, {},
                   FeatureConfig(), {}, compOpts);
  EXPECT_TRUE(sys.getErrors().empty())
      << (sys.getErrors().empty() ? "" : sys.getErrors().front());
  auto fws = sys.getFrameworkNames();
  ASSERT_EQ(fws.size(), 1u);
  EXPECT_EQ(fws[0], "MyRtosFw");
}

TEST(ResourceProviderTest, LoadsProvidersAndPreparesExecution) {
  TempDir root("stride_providers");
  root.write("strideroot/tools/Providers.stride", R"(
environmentProvider UvPythonProvider {
    kind: "python"
    priority: 10
    probeCommand: "uv --version"
    runPrefix: ["uv", "run", "--python", "%envExecutable%"]
    platforms: ['Windows', 'Linux', 'macOS']
}

environmentProvider CondaPythonProvider {
    kind: "python"
    priority: 30
    probeCommand: "conda --version"
    runPrefix: ["conda", "run", "--no-capture-output", "-p", "%envRoot%"]
    platforms: ['Windows', 'Linux', 'macOS']
}
)");

  ProviderRegistry reg;
  reg.loadFromStrideRoot(root.str() + "/strideroot");
  ASSERT_EQ(reg.providers().size(), 2u);
  EXPECT_EQ(reg.providers()[0]->providerId(), "UvPythonProvider");
  EXPECT_EQ(reg.providers()[1]->providerId(), "CondaPythonProvider");

  auto uv = reg.selectProvider("python", "UvPythonProvider", false);
  ASSERT_NE(uv, nullptr);
  RequirementSpec spec;
  spec.kind = RequirementKind::PythonEnv;
  spec.envRoot = root.str() + "/my_venv";
  spec.requiredPackages = {"pyserial", "west"};
  auto ctx = uv->prepareExecution(spec, "python", {"script.py"});
  EXPECT_EQ(ctx.executable, "uv");
  ASSERT_GE(ctx.arguments.size(), 7u);
  EXPECT_EQ(ctx.arguments[0], "run");
  EXPECT_EQ(ctx.arguments[1], "--python");
  EXPECT_EQ(ctx.arguments[3], "--with");
  EXPECT_EQ(ctx.arguments[4], "pyserial");

  // Direct execution with envScript wraps via shell
  ResolvedResource res;
  res.found = true;
  res.envScript = root.str() + "/setup_env.bat";
  res.envVars["LM_LICENSE_FILE"] = "27000@server";
  auto directCtx = ProviderRegistry::buildDirectExecution(res, "mycc", {"-v"});
  EXPECT_EQ(directCtx.envVars["LM_LICENSE_FILE"], "27000@server");
#if defined(_WIN32)
  EXPECT_EQ(directCtx.executable, "cmd.exe");
#else
  EXPECT_EQ(directCtx.executable, "/bin/sh");
#endif
}

TEST(ToolManagerTest, PreservesManualAcrossGenerateAndSupportsVersionsAndPython) {
  TempDir root("stride_toolmgr");
  root.write("strideroot/tools/VendorSdk.stride", R"(
pathTemplate VendorSdkTemplate {
    displayName: "Vendor Proprietary SDK"
    output: VendorSdkRoot
    meta: ""
    platforms: ['Windows', 'Linux', 'macOS']
}

pathSearch VendorSdkSearch {
    pathTemplate: VendorSdkTemplate
    rootPathRegex: "~/nonexistent_vendor_sdk_dir"
    expectedFiles: ["include/vendor_hal.h"]
    platforms: ['Windows', 'Linux', 'macOS']
}

toolManualProvision VendorSdkManual {
    pathTemplate: VendorSdkTemplate
    downloadUrl: "https://vendor.example/sdk"
    instructions: "Download Vendor SDK and run: stride tool set VendorSdkRoot <dir>"
    expectedFiles: ["include/vendor_hal.h"]
    platforms: ['Windows', 'Linux', 'macOS']
}
)");

  std::string strideRoot = root.str() + "/strideroot";
  std::string userDir = root.str() + "/user_stride";
  std::string envDir = root.str() + "/project/.stride_env";
  std::filesystem::create_directories(userDir);
  std::filesystem::create_directories(envDir);

  ToolManager tm(strideRoot, userDir, envDir);
  ASSERT_EQ(tm.pathTemplates.size(), 1u);
  ASSERT_EQ(tm.manualProvisions.count("VendorSdkTemplate"), 1u);

  // Initially missing -> verifyEntry fails with hint
  auto vr0 = tm.verifyEntry("VendorSdkRoot");
  EXPECT_FALSE(vr0.ok);
  EXPECT_FALSE(vr0.hint.empty());

  // Register manual SDK path before expected file exists
  std::string sdkDir = root.str() + "/local_vendor_sdk";
  std::filesystem::create_directories(sdkDir);
  PathInstallation sdkInst;
  sdkInst.name = "VendorSdkRoot";
  sdkInst.pathTemplate = "VendorSdkTemplate";
  sdkInst.path = sdkDir;
  sdkInst.sdkVersion = "1.0";
  sdkInst.source = "manual";
  sdkInst.envVars["VENDOR_LICENSE"] = "1234";
  std::string err;
  ASSERT_TRUE(tm.setManualPath(sdkInst, false, err)) << err;

  auto vr1 = tm.verifyEntry("VendorSdkRoot");
  EXPECT_FALSE(vr1.ok);
  ASSERT_EQ(vr1.missingFiles.size(), 1u);
  EXPECT_EQ(vr1.missingFiles[0], "include/vendor_hal.h");

  // Create expected file -> verify passes!
  root.write("local_vendor_sdk/include/vendor_hal.h", "// hal\n");
  auto vr2 = tm.verifyEntry("VendorSdkRoot");
  EXPECT_TRUE(vr2.ok);
  EXPECT_EQ(tm.findPath("VendorSdkRoot"), sdkDir);

  // Non-destructive updateAllLocalConfigs(false) preserves manual entry!
  tm.updateAllLocalConfigs(false);
  EXPECT_EQ(tm.findPath("VendorSdkRoot"), sdkDir);
  const auto *pi = tm.findPathInstallation("VendorSdkRoot");
  ASSERT_NE(pi, nullptr);
  EXPECT_EQ(pi->source, "manual");
  EXPECT_EQ(pi->envVars.at("VENDOR_LICENSE"), "1234");

  // Multi-version tool registration & switching
  root.write("bins/arm13/arm-gcc", "fake13");
  root.write("bins/arm14/arm-gcc", "fake14");
  ToolInstallation t13;
  t13.name = "ArmGcc";
  t13.executable = root.str() + "/bins/arm13/arm-gcc";
  t13.toolVersion = "13.2";
  t13.source = "manual";
  t13.active = true;
  ASSERT_TRUE(tm.setManualTool(t13, false, err)) << err;

  ToolInstallation t14;
  t14.name = "ArmGcc";
  t14.executable = root.str() + "/bins/arm14/arm-gcc";
  t14.toolVersion = "14.2";
  t14.source = "manual";
  t14.active = true;
  ASSERT_TRUE(tm.setManualTool(t14, false, err)) << err;
  EXPECT_EQ(tm.findTool("ArmGcc"), t14.executable);

  ASSERT_TRUE(tm.setActiveVersion("ArmGcc", "13.2", false, err)) << err;
  EXPECT_EQ(tm.findTool("ArmGcc"), t13.executable);

  // Project-scope override wins over user scope
  root.write("bins/proj_arm/arm-gcc", "fakeproj");
  ToolInstallation tProj;
  tProj.name = "ArmGcc";
  tProj.executable = root.str() + "/bins/proj_arm/arm-gcc";
  tProj.toolVersion = "12.3";
  tProj.source = "manual";
  tProj.active = true;
  ASSERT_TRUE(tm.setManualTool(tProj, true, err)) << err;
  EXPECT_EQ(tm.findTool("ArmGcc"), tProj.executable);

  // Python environment profile persistence & execution preparation
  root.write("fake_venv/Scripts/python.exe", "fake");
  root.write("fake_venv/bin/python", "fake");
  PythonInstallation pyInst;
  pyInst.name = "ZephyrPy";
  pyInst.provider = "manual";
  pyInst.envRoot = root.str() + "/fake_venv";
  pyInst.isDefault = true;
  ASSERT_TRUE(tm.setManualPython(pyInst, false, err)) << err;
  EXPECT_FALSE(tm.defaultPythonExecutable().empty());
  auto pyCtx = tm.preparePythonExecution("ZephyrPy", "python", {"-m", "west"});
  EXPECT_EQ(pyCtx.envVars["VIRTUAL_ENV"], pyInst.envRoot);

  // Force updateAllLocalConfigs(true) clears user manual entries
  tm.updateAllLocalConfigs(true);
  EXPECT_TRUE(tm.findPath("VendorSdkRoot").empty());
}

TEST(ComponentIndexTest, LoadsSearchesAndVerifiesLockfile) {
  TempDir root("stride_comp_index");
  root.write("strideroot/Index.stride", R"STRIDE(
componentEntry FreeRTOS {
    name: "freertos"
    componentVersion: "1.0.0"
    kind: ComponentKind::Framework
    description: "FreeRTOS RTOS integration"
    gitUrl: "https://example.invalid/stride-freertos.git"
    gitTag: "v1.0.0"
    provides: providesSpec {
        systems: ["FreeRTOS"]
        frameworks: ["FreeRTOS"]
    }
    lifecycle: lifecycleInfo {
        production: "Active"
        support: "Official"
    }
}

componentEntry FreeRTOSNew {
    name: "freertos"
    componentVersion: "1.2.0"
    kind: ComponentKind::Framework
    description: "FreeRTOS RTOS integration newer"
    gitUrl: "https://example.invalid/stride-freertos.git"
    gitTag: "v1.2.0"
    provides: providesSpec {
        systems: ["FreeRTOS"]
        frameworks: ["FreeRTOS"]
    }
}
)STRIDE");

  ComponentIndex idx;
  idx.loadDefault(root.str() + "/strideroot", root.str() + "/user");
  ASSERT_EQ(idx.entries().size(), 2u);

  auto matches = idx.search("rtos");
  ASSERT_EQ(matches.size(), 2u);

  auto latest = idx.find("freertos");
  ASSERT_TRUE(latest.has_value());
  EXPECT_EQ(latest->version, "1.2.0");

  auto pinnedVer = idx.find("freertos", "1.0.0");
  ASSERT_TRUE(pinnedVer.has_value());
  EXPECT_EQ(pinnedVer->gitTag, "v1.0.0");

  // Lockfile roundtrip + SHA-256 verification
  root.write("comp/Component.stride", "componentManifest Demo { name: \"freertos\" componentVersion: \"1.2.0\" }\n");
  std::string hash, err;
  ASSERT_TRUE(sha256File(root.str() + "/comp/Component.stride", hash, err)) << err;

  ComponentLockfile lock;
  ComponentLockEntry le;
  le.name = "freertos";
  le.version = "1.2.0";
  le.gitUrl = "https://example.invalid/stride-freertos.git";
  le.commit = "v1.2.0";
  le.manifestSha256 = hash;
  le.pinned = true;
  lock.upsert(le);

  std::string lockPath = root.str() + "/Component.lock.stride";
  ASSERT_TRUE(lock.save(lockPath, err)) << err;

  ComponentLockfile reloaded;
  ASSERT_TRUE(reloaded.load(lockPath, err)) << err;
  auto loadedEntry = reloaded.find("freertos");
  ASSERT_TRUE(loadedEntry.has_value());
  EXPECT_EQ(loadedEntry->version, "1.2.0");
  EXPECT_EQ(loadedEntry->manifestSha256, hash);
  EXPECT_TRUE(loadedEntry->pinned);
  ASSERT_TRUE(ComponentLockfile::verifyManifestHash(root.str() + "/comp", *loadedEntry, err)) << err;

  // Tampering with Component.stride triggers hash mismatch
  root.write("comp/Component.stride", "componentManifest Demo { name: \"freertos\" componentVersion: \"9.9.9\" }\n");
  EXPECT_FALSE(ComponentLockfile::verifyManifestHash(root.str() + "/comp", *loadedEntry, err));
}


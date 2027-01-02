// I2cConfigurator pass tests: packed handle lowering, module-local i2cDevice
// port lowering, lazy bus activation, multi-domain bus conflict detection, and
// active-only pin conflict checks against gpioPin.

#include "gtest/gtest.h"

#include "stride/parser/ast.h"
#include "stride/parser/declarationnode.h"
#include "stride/parser/functionnode.h"
#include "stride/parser/listnode.h"
#include "stride/parser/streamnode.h"
#include "stride/parser/valuenode.h"
#include "stride/stridegen/coderesolver.hpp"
#include "stride/utils/astfunctions.h"
#include "stride/utils/astquery.h"

#include <filesystem>
#include <fstream>
#include <functional>
#include <set>
#include <string>

using namespace strd;

namespace {

class I2cTestProject {
public:
  explicit I2cTestProject(const std::string &suffix) {
    m_dir = std::filesystem::temp_directory_path() /
            ("stride_i2c_cfg_" + suffix);
    std::filesystem::remove_all(m_dir);
    std::filesystem::create_directories(m_dir);
    write("TestI2cRig.stride", R"(
package TestI2cRig

import I2c
import STM32F4Discovery

hardwareBoard TestI2cRig {
    overlays: STM32F4Discovery
    buses: [
        i2cPort AudioI2c {
            controller: I2C1
            scl: PB6
            sda: PB9
            sclSelect: 4
            sdaSelect: 4
            speed: 100000
            pullUps: I2c::ExternalPullUp
        },
        i2cPort SensorBus {
            controller: I2C2
            scl: PB10
            sda: PB11
            sclSelect: 4
            sdaSelect: 4
            speed: 400000
            pullUps: I2c::ExternalPullUp
        }
    ]
    busDevices: [
        i2cDevice AudioDac {
            port: AudioI2c
            address: 0x4A
            maxSpeed: 100000
            resetPin: PD4
        }
    ]
}

i2cDevice Imu {
    port: SensorBus
    address: 0x68
    maxSpeed: 400000
}
)");
  }

  ~I2cTestProject() {
    std::error_code ec;
    std::filesystem::remove_all(m_dir, ec);
  }

  void write(const std::string &name, const std::string &text) {
    std::ofstream out(m_dir / name, std::ios::binary);
    out << text;
  }

  std::string file(const std::string &name) const {
    return (m_dir / name).string();
  }

private:
  std::filesystem::path m_dir;
};

std::set<std::string> getActiveI2cPorts(const ASTNode &tree) {
  std::set<std::string> ports;
  auto prop = tree->getCompilerProperty("activeI2cPorts");
  if (!prop || prop->getNodeType() != AST::List) {
    return ports;
  }
  for (const auto &item : prop->getChildren()) {
    if (item && item->getNodeType() == AST::String) {
      ports.insert(
          std::static_pointer_cast<ValueNode>(item)->getStringValue());
    }
  }
  return ports;
}

bool hasErrorContaining(const std::vector<LangError> &errors,
                        const std::string &substr) {
  for (const auto &e : errors) {
    if (e.severity == LangError::Error &&
        e.getErrorText().find(substr) != std::string::npos) {
      return true;
    }
  }
  return false;
}

bool hasAnyError(const std::vector<LangError> &errors) {
  for (const auto &e : errors) {
    if (e.severity == LangError::Error) {
      return true;
    }
  }
  return false;
}

} // namespace

TEST(I2cConfigurator, PacksDeviceHandleAndActivatesOnlyUsedBus) {
  I2cTestProject project("pack_and_lazy");
  project.write("TestSensor.stride", R"(
package TestSensor

import I2c

module ReadId {
    ports: [
        mainOutputPort OutputPort { name: "output" entity: Output },
        propertyInputPort DevicePort { name: "device" entity: Device }
    ]
    entities: [
        i2cDevice Device {},
        signal Output { type: Int domain: OutputPort.domain default: 0 }
    ]
    streams: [
        [Device, 0x75] >> __I2cReadReg8() >> Output;
    ]
}
)");
  project.write("program.stride", R"(
use STM32F4 version 1.0 on TestI2cRig

import TestI2cRig
import TestSensor

signal ChipId { type: Int default: 0 domain: PlatformLoopDomain }
TestSensor::ReadId(device: TestI2cRig::Imu) >> ChipId;
)");

  auto tree = AST::parseFile(project.file("program.stride").c_str(), nullptr);
  ASSERT_NE(tree, nullptr);
  CodeResolver resolver(tree, ASTFunctions::getDefaultStrideRoot());
  resolver.process();

  for (const auto &e : resolver.getErrors()) {
    EXPECT_NE(e.severity, LangError::Error) << e.getErrorText();
  }

  // Only SensorBus (busId 1) is active; AudioI2c (busId 0) stays lazily unused.
  auto active = getActiveI2cPorts(tree);
  EXPECT_EQ(active, (std::set<std::string>{"SensorBus"}));

  // Verify the call's `device:` argument was packed to (1 << 16) | 0x68 = 65640
  bool foundPackedCall = false;
  std::function<void(const ASTNode &)> findCall = [&](const ASTNode &n) {
    if (!n) {
      return;
    }
    if (n->getNodeType() == AST::Function) {
      auto fn = std::static_pointer_cast<FunctionNode>(n);
      if (fn->getName() == "ReadId") {
        auto dev = fn->getPropertyValue("device");
        ASSERT_NE(dev, nullptr);
        ASSERT_EQ(dev->getNodeType(), AST::Int);
        EXPECT_EQ(std::static_pointer_cast<ValueNode>(dev)->getIntValue(),
                  (1 << 10) | 0x68);
        foundPackedCall = true;
      }
    }
    if (n->getNodeType() == AST::Stream) {
      auto st = std::static_pointer_cast<StreamNode>(n);
      findCall(st->getLeft());
      findCall(st->getRight());
      return;
    }
    for (const auto &child : n->getChildren()) {
      findCall(child);
    }
  };
  findCall(tree);
  EXPECT_TRUE(foundPackedCall);

  // Verify module-local `i2cDevice Device {}` was lowered to `signal Device { type: Int }`
  bool foundLoweredDevice = false;
  for (const auto &child : tree->getChildren()) {
    if (!child || child->getNodeType() != AST::Declaration) {
      continue;
    }
    auto decl = std::static_pointer_cast<DeclarationNode>(child);
    if (decl->getEntityType() == "module" && decl->getName() == "ReadId") {
      auto entities = decl->getPropertyValue("entities");
      ASSERT_NE(entities, nullptr);
      for (const auto &item : entities->getChildren()) {
        if (item && item->getNodeType() == AST::Declaration) {
          auto d = std::static_pointer_cast<DeclarationNode>(item);
          if (d->getName() == "Device") {
            EXPECT_EQ(d->getEntityType(), "signal");
            auto typeNode = d->getPropertyValue("type");
            ASSERT_NE(typeNode, nullptr);
            EXPECT_EQ(ASTQuery::getNodeName(typeNode), "Int");
            foundLoweredDevice = true;
          }
        }
      }
    }
  }
  EXPECT_TRUE(foundLoweredDevice);
}

TEST(I2cConfigurator, RejectsMultiDomainAccessButAllowsRootDomainInit) {
  // Two runtime domains touching the same bus -> compile error.
  {
    I2cTestProject project("multi_domain_err");
    project.write("program.stride", R"(
use STM32F4 version 1.0 on TestI2cRig

import I2c
import TestI2cRig

signal A { type: Int default: 0 domain: PlatformLoopDomain }
signal B { type: Int default: 0 domain: PlatformTimerDomain }
I2c::ReadReg(device: TestI2cRig::Imu reg: 0x75) >> A;
I2c::ReadReg(device: TestI2cRig::Imu reg: 0x75) >> B;
)");
    auto tree = AST::parseFile(project.file("program.stride").c_str(), nullptr);
    ASSERT_NE(tree, nullptr);
    CodeResolver resolver(tree, ASTFunctions::getDefaultStrideRoot());
    resolver.process();
    EXPECT_TRUE(hasErrorContaining(
        resolver.getErrors(),
        "concurrent multi-domain I2C access is not supported"));
  }

  // RootDomain init + one runtime domain -> allowed.
  {
    I2cTestProject project("root_domain_ok");
    project.write("program.stride", R"(
use STM32F4 version 1.0 on TestI2cRig

import I2c
import TestI2cRig

signal A { type: Int default: 0 domain: PlatformLoopDomain }
0 >> I2c::WriteReg(device: TestI2cRig::Imu reg: 0x6B);
I2c::ReadReg(device: TestI2cRig::Imu reg: 0x75) >> A;
)");
    auto tree = AST::parseFile(project.file("program.stride").c_str(), nullptr);
    ASSERT_NE(tree, nullptr);
    CodeResolver resolver(tree, ASTFunctions::getDefaultStrideRoot());
    resolver.process();
    EXPECT_FALSE(hasAnyError(resolver.getErrors()));
  }
}

TEST(I2cConfigurator, ActivePortPinConflictsWithGpioPinButUnusedPortDoesNot) {
  // PB6 belongs to unused AudioI2c -> gpioPin on PB6 is allowed.
  {
    I2cTestProject project("unused_port_gpio_ok");
    project.write("program.stride", R"(
use STM32F4 version 1.0 on TestI2cRig

import Gpio
import I2c
import TestI2cRig

gpioPin FreePin { pin: STM32F4Discovery::PB6 mode: Gpio::PinOutput }
signal Id { type: Int default: 0 domain: PlatformLoopDomain }
I2c::ReadReg(device: TestI2cRig::Imu reg: 0x75) >> Id;
)");
    auto tree = AST::parseFile(project.file("program.stride").c_str(), nullptr);
    ASSERT_NE(tree, nullptr);
    CodeResolver resolver(tree, ASTFunctions::getDefaultStrideRoot());
    resolver.process();
    EXPECT_FALSE(hasAnyError(resolver.getErrors()));
  }

  // PB10 belongs to active SensorBus -> gpioPin on PB10 is a compile error.
  {
    I2cTestProject project("active_port_gpio_err");
    project.write("program.stride", R"(
use STM32F4 version 1.0 on TestI2cRig

import Gpio
import I2c
import TestI2cRig

gpioPin ClashPin { pin: STM32F4Discovery::PB10 mode: Gpio::PinOutput }
signal Id { type: Int default: 0 domain: PlatformLoopDomain }
I2c::ReadReg(device: TestI2cRig::Imu reg: 0x75) >> Id;
)");
    auto tree = AST::parseFile(project.file("program.stride").c_str(), nullptr);
    ASSERT_NE(tree, nullptr);
    CodeResolver resolver(tree, ASTFunctions::getDefaultStrideRoot());
    resolver.process();
    EXPECT_TRUE(
        hasErrorContaining(resolver.getErrors(), "conflicts with active i2cPort"));
  }
}

// `device` is a name like any other: only the I2c modules, and modules that
// pass it on to an i2cDevice, take an I2C device in it. A module of the
// user's that calls a property "device" needs no board.
TEST(I2cConfigurator, DevicePropertyOfOtherModulesIsNotI2c) {
  const std::string module = R"(
module ReadSensor {
    ports: [
        mainOutputPort OutputPort { name: "output" entity: Output }
        propertyInputPort DevicePort { name: "device" entity: Device }
    ]
    entities: [
        signal Device { type: Int domain: OutputPort.domain default: 0 }
        signal Output { type: Int domain: OutputPort.domain default: 0 }
    ]
    streams: [ Device + 1 >> Output; ]
}
)";
  const std::string streams = R"(
signal X { type: Int default: 0 domain: PlatformLoopDomain }
ReadSensor(device: 3) >> X;
)";
  I2cTestProject project("other_device");
  project.write("desktop.stride",
                "use Desktop version 1.0\n" + module + streams);
  project.write("board.stride", "use STM32F4 version 1.0 on TestI2cRig\n"
                                "import TestI2cRig\n" +
                                    module + streams);
  for (const char *file : {"desktop.stride", "board.stride"}) {
    SCOPED_TRACE(file);
    ASTNode tree = AST::parseFile(project.file(file).c_str());
    ASSERT_NE(tree, nullptr);
    ASTFunctions::preprocess(tree);
    CodeResolver resolver(tree, ASTFunctions::getDefaultStrideRoot());
    resolver.process();
    for (const auto &error : resolver.getErrors()) {
      EXPECT_NE(error.severity, LangError::Error) << error.getErrorText();
    }
    EXPECT_TRUE(getActiveI2cPorts(tree).empty());
  }
}

// An I2c module without a board is still an error, on the line of the call
TEST(I2cConfigurator, I2cWithoutABoardNamesTheCall) {
  I2cTestProject project("no_board");
  project.write("program.stride", R"(
use Desktop version 1.0

import I2c

i2cDevice Imu {
    address: 0x68
}
signal X { type: Int default: 0 domain: PlatformLoopDomain }
I2c::ReadReg8(device: Imu register: 0x75) >> X;
)");
  ASTNode tree = AST::parseFile(project.file("program.stride").c_str());
  ASSERT_NE(tree, nullptr);
  ASTFunctions::preprocess(tree);
  CodeResolver resolver(tree, ASTFunctions::getDefaultStrideRoot());
  resolver.process();
  bool found = false;
  for (const auto &error : resolver.getErrors()) {
    if (error.getErrorText().find("board") != std::string::npos) {
      found = true;
      EXPECT_GT(error.lineNumber, 0) << error.getErrorText();
    }
  }
  EXPECT_TRUE(found);
}

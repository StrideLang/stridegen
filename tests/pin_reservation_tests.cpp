// Pins a program can't use (reservedBy), pins that need care (caution) and
// pins that do less than their device (limits), stated at the layer that
// knows: a module (a device over the chip) or the board.

#include "gtest/gtest.h"

#include "stride/parser/ast.h"
#include "stride/stridegen/coderesolver.hpp"
#include "stride/stridegen/hardwareresolver.hpp"
#include "stride/utils/astfunctions.h"

#include <filesystem>
#include <fstream>

using namespace strd;

namespace {

class PinProject {
public:
  PinProject() {
    m_dir = std::filesystem::temp_directory_path() / "stride_pin_reservations";
    std::filesystem::remove_all(m_dir);
    std::filesystem::create_directories(m_dir);
    // A module over the ATmega328P: it adds to the chip's PB4 and PC1 entries
    // (merged by name) and gives PB1 a caution.
    write("TestPinModule.stride", R"(
package TestPinModule

import ATmega328P
import Gpio

device TestPinModule {
    platform: AVR
    overlays: ATmega328P
    pinFeatures: [
        pinFeatures PB4 { port: PortB bit: 4 reservedBy: "Flash" },
        pinFeatures PB1 { port: PortB bit: 1 caution: Gpio::CautionStrapping cautionNote: "boot mode" },
        pinFeatures PC1 { port: PortC bit: 1 limits: { mode: [Gpio::PinInput, Gpio::PinAnalog] pull: [Gpio::PullNone] } }
    ]
}
)");
    // The board wires a button to PB0 (D8, also labelled BUTTON) and a USB
    // bridge to PB5 (D13, also labelled LED).
    write("TestPinBoard.stride", R"(
package TestPinBoard

import TestPinModule
import Gpio

hardwareBoard TestPinBoard {
    platform: AVR
    overlays: TestPinModule
    pins: [
        pin D2 { port: PortD bit: 2 },
        pin D8 { port: PortB bit: 0 caution: Gpio::CautionBoardWired cautionNote: "button to ground" },
        pin BUTTON { port: PortB bit: 0 },
        pin D9 { port: PortB bit: 1 },
        pin D12 { port: PortB bit: 4 },
        pin D13 { port: PortB bit: 5 reservedBy: "UsbBridge" },
        pin LED { port: PortB bit: 5 },
        pin A1 { port: PortC bit: 1 }
    ]
}
)");
  }
  ~PinProject() {
    std::error_code ec;
    std::filesystem::remove_all(m_dir, ec);
  }
  void write(const std::string &name, const std::string &text) {
    std::ofstream out(m_dir / name, std::ios::binary);
    out << text;
  }
  std::string path() const { return m_dir.generic_string(); }
  std::string file(const std::string &name) const {
    return (m_dir / name).string();
  }

private:
  std::filesystem::path m_dir;
};

GpioPinConfig gpioPin(const std::string &label, const std::string &mode,
                      const std::string &pull = "PullNone") {
  GpioPinConfig pin;
  pin.name = "Use" + label;
  pin.label = label;
  pin.mode = mode;
  pin.pull = pull;
  pin.file = "Rig.stride";
  pin.line = 1;
  return pin;
}

// The one diagnostic for `pin`, or a failure.
GpioError onlyDiagnostic(const ResolvedHardware &hw, const GpioPinConfig &pin) {
  auto errors = HardwareResolver::checkGpioPins(hw, {pin});
  EXPECT_EQ(errors.size(), 1u) << pin.label;
  return errors.empty() ? GpioError{} : errors.front();
}

} // namespace

TEST(PinReservations, LayersReserveCautionAndLimitPins) {
  PinProject project;
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(project.path());
  std::string error;
  auto hw = resolver.resolve("AVR", "TestPinBoard", &error);
  ASSERT_TRUE(hw.has_value()) << error;

  // An ordinary pin.
  EXPECT_TRUE(
      HardwareResolver::checkGpioPins(*hw, {gpioPin("D2", "PinOutput")}).empty());

  // The module reserves PB4: an error.
  auto flash = onlyDiagnostic(*hw, gpioPin("D12", "PinOutput"));
  EXPECT_FALSE(flash.warning);
  EXPECT_NE(flash.message.find("reserved by Flash"), std::string::npos)
      << flash.message;

  // The board reserves D13, and so LED, the same chip pin.
  auto bridge = onlyDiagnostic(*hw, gpioPin("LED", "PinOutput"));
  EXPECT_FALSE(bridge.warning);
  EXPECT_NE(bridge.message.find("reserved by UsbBridge"), std::string::npos)
      << bridge.message;

  // The module's strapping pin: a warning, with the module's note.
  auto strapping = onlyDiagnostic(*hw, gpioPin("D9", "PinOutput"));
  EXPECT_TRUE(strapping.warning);
  EXPECT_NE(strapping.message.find("strapping pin"), std::string::npos)
      << strapping.message;
  EXPECT_NE(strapping.message.find("(boot mode)"), std::string::npos)
      << strapping.message;

  // The board's button, through its other label.
  auto button = onlyDiagnostic(*hw, gpioPin("BUTTON", "PinInput"));
  EXPECT_TRUE(button.warning);
  EXPECT_NE(button.message.find("wired to something on the board"),
            std::string::npos)
      << button.message;
  EXPECT_NE(button.message.find("button to ground"), std::string::npos)
      << button.message;

  // PC1 is input-only without pulls: its limits remove what the chip offers.
  EXPECT_TRUE(
      HardwareResolver::checkGpioPins(*hw, {gpioPin("A1", "PinInput")}).empty());
  auto output = onlyDiagnostic(*hw, gpioPin("A1", "PinOutput"));
  EXPECT_FALSE(output.warning);
  EXPECT_NE(output.message.find("mode PinOutput is not supported"),
            std::string::npos)
      << output.message;
  auto pullUp = onlyDiagnostic(*hw, gpioPin("A1", "PinInput", "PullUp"));
  EXPECT_NE(pullUp.message.find("pull PullUp is not supported"),
            std::string::npos)
      << pullUp.message;
}

// A caution is a warning: the resolver carries on and the program resolves.
TEST(PinReservations, CautionWarnsWithoutStoppingTheResolver) {
  PinProject project;
  project.write("program.stride", R"(
use AVR version 1.0 on TestPinBoard

import Gpio
import TestPinBoard

gpioPin Boot { pin: TestPinBoard::D9 mode: Gpio::PinOutput }

signal Out { default: 0.0 }
1.0 >> Out;
)");
  auto tree = AST::parseFile(project.file("program.stride").c_str(), nullptr);
  ASSERT_NE(tree, nullptr);
  CodeResolver resolver(tree, ASTFunctions::getDefaultStrideRoot());
  resolver.process();

  bool warned = false;
  for (const auto &e : resolver.getErrors()) {
    EXPECT_NE(e.severity, LangError::Error) << e.getErrorText();
    if (e.type == LangError::InvalidHardware &&
        e.severity == LangError::Warning && !e.errorTokens.empty() &&
        e.errorTokens[0].find("strapping pin") != std::string::npos) {
      warned = true;
      EXPECT_EQ(e.lineNumber, 7);
    }
  }
  EXPECT_TRUE(warned);
}

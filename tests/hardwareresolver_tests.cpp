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

#include "stride/stridegen/hardwareresolver.hpp"
#include "stride/stridegen/clocktree.hpp"
#include "stride/utils/astfunctions.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>

using namespace strd;

namespace {

bool contains(const std::vector<std::string> &list, const std::string &item) {
  return std::find(list.begin(), list.end(), item) != list.end();
}

// A throwaway strideroot holding only hardware files, for the error cases.
class ScratchRoot {
public:
  ScratchRoot() {
    m_root = std::filesystem::temp_directory_path() /
             ("stride_hw_" + std::to_string(std::rand()));
    std::filesystem::create_directories(m_root / "cores");
    std::filesystem::create_directories(m_root / "platforms/P/devices");
    std::filesystem::create_directories(m_root / "platforms/P/boards");
    std::filesystem::create_directories(m_root / "platforms/P/cores");
  }
  ~ScratchRoot() {
    std::error_code ec;
    std::filesystem::remove_all(m_root, ec);
  }
  void write(const std::string &relative, const std::string &text) {
    std::ofstream(m_root / relative) << text;
  }
  std::string path() const { return m_root.generic_string(); }

private:
  std::filesystem::path m_root;
};

} // namespace

TEST(HardwareResolver, UnoResolvesBoardDeviceCore) {
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  std::string error;
  auto uno = resolver.resolve("AVR", "ArduinoUno", &error);
  ASSERT_TRUE(uno.has_value()) << error;

  ASSERT_EQ(uno->chain().size(), 3u);
  EXPECT_EQ(uno->chain()[0].kind, HardwareKind::Core);
  EXPECT_EQ(uno->chain()[1].kind, HardwareKind::Device);
  EXPECT_EQ(uno->chain()[2].kind, HardwareKind::Board);
  EXPECT_EQ(uno->name(), "ArduinoUno");
  EXPECT_EQ(uno->layerName(HardwareKind::Core), "AVR5");
  EXPECT_EQ(uno->layerName(HardwareKind::Device), "ATmega328P");

  // From the core.
  EXPECT_EQ(uno->stringProperty("triple"), "avr");
  EXPECT_EQ(uno->intProperty("pointerBits"), 16);
  EXPECT_EQ(uno->recordString("types", "real"), "Float32");
  // From the device.
  EXPECT_EQ(uno->stringProperty("cpu"), "atmega328p");
  // The core clock comes from the clock tree: the board's 16 MHz crystal.
  EXPECT_FALSE(uno->intProperty("clock").has_value());
  EXPECT_EQ(coreClock(*uno).hz, 16000000);
  EXPECT_EQ(uno->nameListProperty("ports"),
            (std::vector<std::string>{"PortB", "PortC", "PortD"}));
  EXPECT_EQ(uno->entryInt("ports", "PortB", "output"), 37);
  // From the board.
  EXPECT_EQ(uno->entryString("pins", "LED", "port"), "PortB");
  EXPECT_EQ(uno->entryInt("pins", "LED", "bit"), 5);
  // The ADC channel comes from the device's pinFeatures.
  EXPECT_EQ(uno->boardPin("A3")->adc.value_or(-1), 3);
  EXPECT_EQ(uno->entry("pins", "D20"), nullptr);
  auto avrdude = uno->defaultFlasher();
  ASSERT_TRUE(avrdude.has_value());
  EXPECT_EQ(avrdude->kind, "avrdude");
  EXPECT_EQ(avrdude->name, "Avrdude");
  EXPECT_EQ(avrdude->string("programmer"), "arduino");
  EXPECT_EQ(avrdude->integer("baud"), 115200);
  EXPECT_EQ(uno->recordString("toolchain", "cc"), "AvrGcc");
  EXPECT_TRUE(contains(uno->nameListProperty("usb"), "2341:0043"));
  EXPECT_EQ(uno->nameListProperty("image"), std::vector<std::string>{"Hex"});

  // `memory` merges key by key: flash and ram from the device, bootloader
  // from the board.
  EXPECT_EQ(uno->recordInt("memory", "flash"), 32768);
  EXPECT_EQ(uno->recordInt("memory", "ram"), 2048);
  EXPECT_EQ(uno->recordInt("memory", "bootloader"), 512);

  // `meta` is a plain value: the board's wins.
  EXPECT_NE(uno->stringProperty("meta").find("Arduino Uno"), std::string::npos);
  // `overlays` is not merged.
  EXPECT_FALSE(uno->hasProperty("overlays"));
}

TEST(HardwareResolver, DeviceAloneStopsAtCore) {
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  auto device = resolver.resolve("AVR", "ATmega328P");
  ASSERT_TRUE(device.has_value());
  EXPECT_EQ(device->chain().size(), 2u);
  EXPECT_EQ(device->layerName(HardwareKind::Board), "");
  EXPECT_FALSE(device->recordInt("memory", "bootloader").has_value());
}

TEST(HardwareResolver, PicoOverlayChainUnchanged) {
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  auto rp2350 = resolver.resolve("Pico", "RP2350");
  ASSERT_TRUE(rp2350.has_value());
  ASSERT_EQ(rp2350->chain().size(), 2u);
  EXPECT_EQ(rp2350->chain()[0].name, "CortexM33");
  EXPECT_EQ(rp2350->chain()[1].name, "RP2350");

  auto resources = rp2350->nameListProperty("resources");
  EXPECT_TRUE(contains(resources, "PicoHardwareInterpolator"));
  EXPECT_TRUE(contains(resources, "CortexM33HardwareFpu"));
  EXPECT_NE(rp2350->stringProperty("compilerFlags").find("cortex-m33"),
            std::string::npos);
}

TEST(HardwareResolver, ListsDoNotDuplicateItems) {
  ScratchRoot root;
  root.write("cores/C.stride", "core C { triple: \"x\" pointerBits: 32 "
                               "frameworks: [\"A\", \"B\"] }\n");
  root.write("platforms/P/devices/D.stride",
             "device D { platform: P overlays: C frameworks: [\"B\", \"Z\"] }\n");
  HardwareResolver resolver(root.path());
  auto d = resolver.resolve("P", "D");
  ASSERT_TRUE(d.has_value());
  EXPECT_EQ(d->nameListProperty("frameworks"),
            (std::vector<std::string>{"A", "B", "Z"}));
}

TEST(HardwareResolver, PlatformCoreComesBeforeSharedCore) {
  ScratchRoot root;
  root.write("cores/C.stride", "core C { triple: \"shared\" pointerBits: 32 }\n");
  root.write("platforms/P/cores/C.stride",
             "core C { triple: \"platform\" pointerBits: 16 }\n");
  root.write("platforms/P/devices/D.stride",
             "device D { platform: P overlays: C }\n");
  HardwareResolver resolver(root.path());
  auto d = resolver.resolve("P", "D");
  ASSERT_TRUE(d.has_value());
  EXPECT_EQ(d->stringProperty("triple"), "platform");
}

TEST(HardwareResolver, SharedCoreIsTheFallback) {
  ScratchRoot root;
  root.write("cores/C.stride", "core C { triple: \"shared\" pointerBits: 32 }\n");
  root.write("platforms/P/devices/D.stride",
             "device D { platform: P overlays: C }\n");
  HardwareResolver resolver(root.path());
  auto d = resolver.resolve("P", "D");
  ASSERT_TRUE(d.has_value());
  EXPECT_EQ(d->stringProperty("triple"), "shared");
}

TEST(HardwareResolver, NamedEntryMergesWithEntryBelow) {
  ScratchRoot root;
  root.write("platforms/P/boards/Base.stride",
             "hardwareBoard Base { platform: P overlays: none pins: [\n"
             "  pin D1 { port: \"B\" bit: 1 },\n"
             "  pin LED { port: \"B\" bit: 5 label: \"L\" },\n"
             "  adcPin A0 { port: \"C\" bit: 0 number: 14 }\n"
             "] }\n");
  root.write("platforms/P/boards/Clone.stride",
             "hardwareBoard Clone { platform: P overlays: Base pins: [\n"
             "  pin LED { port: \"D\" bit: 2 },\n"
             "  pin D9 { port: \"C\" bit: 0 },\n"
             "  pin A0 { port: \"C\" bit: 1 }\n"
             "] }\n");
  HardwareResolver resolver(root.path());
  std::string error;
  auto clone = resolver.resolve("P", "Clone", &error);
  ASSERT_TRUE(clone.has_value()) << error;
  // Same order as the base, the merged entry in its place, new ones last.
  EXPECT_EQ(clone->nameListProperty("pins"),
            (std::vector<std::string>{"D1", "LED", "A0", "D9"}));
  // Same name and type: key by key, so the base's label stays.
  EXPECT_EQ(clone->entryString("pins", "LED", "port"), "D");
  EXPECT_EQ(clone->entryInt("pins", "LED", "bit"), 2);
  EXPECT_EQ(clone->entryString("pins", "LED", "label"), "L");
  // Same name, another type: replaced, so the base's number is gone.
  EXPECT_EQ(clone->entry("pins", "A0")->getEntityType(), "pin");
  EXPECT_EQ(clone->entryInt("pins", "A0", "bit"), 1);
  EXPECT_FALSE(clone->entryInt("pins", "A0", "number").has_value());
}

TEST(HardwareResolver, FlashersMergeAcrossDeviceAndBoard) {
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  std::string error;
  auto disco = resolver.resolve("STM32F4", "STM32F4Discovery", &error);
  ASSERT_TRUE(disco.has_value()) << error;
  // The family's target and the board's probe meet in one entry.
  auto openocd = disco->defaultFlasher();
  ASSERT_TRUE(openocd.has_value());
  EXPECT_EQ(openocd->kind, "openocd");
  EXPECT_EQ(openocd->string("target"), "target/stm32f4x.cfg");
  EXPECT_EQ(openocd->string("interface"), "interface/stlink.cfg");
  EXPECT_EQ(openocd->integer("speed"), 2000);
  EXPECT_TRUE(openocd->flag("verify", true));
  // The chip adds probe-rs.
  auto probeRs = disco->flasher("probeRs");
  ASSERT_TRUE(probeRs.has_value());
  EXPECT_EQ(probeRs->string("chip"), "STM32F407VGTx");
  EXPECT_EQ(disco->flashers().size(), 2u);

  // A board names its default when the device lists other tools first.
  auto pico = resolver.resolve("Pico", "RaspberryPiPico2", &error);
  ASSERT_TRUE(pico.has_value()) << error;
  ASSERT_TRUE(pico->defaultFlasher().has_value());
  EXPECT_EQ(pico->defaultFlasher()->kind, "picotool");
  EXPECT_EQ(pico->flasher("OpenOCD")->string("target"), "target/rp2350.cfg");
  EXPECT_EQ(pico->flasher("OpenOCD")->string("transport"), "swd");
}

TEST(HardwareResolver, UnknownLayerIsAnError) {
  ScratchRoot root;
  root.write("platforms/P/boards/B.stride",
             "hardwareBoard B { platform: P overlays: Missing }\n");
  HardwareResolver resolver(root.path());
  std::string error;
  EXPECT_FALSE(resolver.resolve("P", "B", &error).has_value());
  EXPECT_NE(error.find("Missing"), std::string::npos);
  EXPECT_NE(error.find("hardwareBoard 'B'"), std::string::npos);
}

TEST(HardwareResolver, CycleIsAnError) {
  ScratchRoot root;
  root.write("platforms/P/devices/D1.stride",
             "device D1 { platform: P overlays: D2 }\n");
  root.write("platforms/P/devices/D2.stride",
             "device D2 { platform: P overlays: D1 }\n");
  HardwareResolver resolver(root.path());
  std::string error;
  EXPECT_FALSE(resolver.resolve("P", "D1", &error).has_value());
  EXPECT_NE(error.find("cycle"), std::string::npos);
}

TEST(HardwareResolver, LowerLayerCannotOverlayHigherLayer) {
  ScratchRoot root;
  root.write("platforms/P/boards/B.stride",
             "hardwareBoard B { platform: P overlays: none }\n");
  root.write("platforms/P/devices/D.stride",
             "device D { platform: P overlays: B }\n");
  HardwareResolver resolver(root.path());
  std::string error;
  EXPECT_FALSE(resolver.resolve("P", "D", &error).has_value());
  EXPECT_NE(error.find("cannot overlay"), std::string::npos);
}

// Platforms ------------------------------------------------------------------

// A board and its device don't name a platform, and are found whichever
// platform the program uses, or with none.
TEST(HardwareResolver, BoardIsFoundOutsideTheUsedPlatform) {
  ScratchRoot root;
  std::filesystem::create_directories(root.path() + "/platforms/Q/boards");
  root.write("platforms/P/devices/D.stride", "device D { overlays: none }\n");
  root.write("platforms/Q/boards/B.stride", "hardwareBoard B { overlays: D }\n");
  HardwareResolver resolver(root.path());
  for (const std::string platform : {"", "P", "Q", "Other"}) {
    std::string error;
    auto hw = resolver.resolve(platform, "B", &error);
    ASSERT_TRUE(hw.has_value()) << platform << ": " << error;
    EXPECT_TRUE(hw->hasLayer("D"));
  }
}

// The used platform's file wins; between two others the name is ambiguous.
TEST(HardwareResolver, NameInTwoOtherPlatformsIsAmbiguous) {
  ScratchRoot root;
  std::filesystem::create_directories(root.path() + "/platforms/Q/devices");
  root.write("platforms/P/devices/D.stride", "device D { clock: 1 }\n");
  root.write("platforms/Q/devices/D.stride", "device D { clock: 2 }\n");
  HardwareResolver resolver(root.path());

  auto fromQ = resolver.resolve("Q", "D");
  ASSERT_TRUE(fromQ.has_value());
  EXPECT_EQ(fromQ->intProperty("clock"), 2);

  std::string error;
  EXPECT_FALSE(resolver.resolve("", "D", &error).has_value());
  EXPECT_NE(error.find("more than one place"), std::string::npos) << error;
  EXPECT_NE(error.find("platforms/P/devices/D.stride"), std::string::npos);
  EXPECT_NE(error.find("platforms/Q/devices/D.stride"), std::string::npos);
}

// hardware/<family>/ is searched before the older platforms/<P>/ layout, and
// a name two families declare is ambiguous.
TEST(HardwareResolver, HardwareFamiliesComeFirst) {
  ScratchRoot root;
  for (const char *dir : {"/hardware/chips/devices", "/hardware/kit/boards",
                          "/hardware/arch/cores", "/hardware/other/cores"}) {
    std::filesystem::create_directories(root.path() + dir);
  }
  root.write("hardware/arch/cores/Core.stride", "core Core { overlays: none }\n");
  root.write("hardware/chips/devices/D.stride",
             "device D { overlays: Core clock: 1 }\n");
  root.write("platforms/P/devices/D.stride", "device D { clock: 2 }\n");
  root.write("hardware/kit/boards/B.stride", "hardwareBoard B { overlays: D }\n");
  HardwareResolver resolver(root.path());
  std::string error;
  auto hw = resolver.resolve("P", "B", &error);
  ASSERT_TRUE(hw.has_value()) << error;
  EXPECT_EQ(hw->intProperty("clock"), 1);
  EXPECT_TRUE(hw->hasLayer("Core"));

  root.write("hardware/other/cores/Core.stride",
             "core Core { overlays: none }\n");
  EXPECT_FALSE(resolver.resolve("P", "B", &error).has_value());
  EXPECT_NE(error.find("hardware/arch/cores/Core.stride"), std::string::npos)
      << error;
  EXPECT_NE(error.find("hardware/other/cores/Core.stride"), std::string::npos)
      << error;
}

// The platforms that run a board are the ones listing a layer of its chain.
TEST(HardwareResolver, PlatformsSupportingReadsSupportedDevices) {
  ScratchRoot root;
  std::filesystem::create_directories(root.path() + "/platforms/Q");
  std::filesystem::create_directories(root.path() + "/platforms/R");
  root.write("platforms/P/devices/Family.stride",
             "device Family { overlays: none }\n");
  root.write("platforms/P/devices/Chip.stride",
             "device Chip { overlays: Family }\n");
  root.write("platforms/P/boards/B.stride",
             "hardwareBoard B { overlays: Chip }\n");
  root.write("platforms/P/Platform.stride",
             "platform P { framework: \"P\" supportedDevices: [Chip] }\n");
  root.write("platforms/Q/Platform.stride",
             "platform Q { framework: \"Q\" defaultDevice: Chip }\n");
  root.write("platforms/R/Platform.stride",
             "platform R { framework: \"R\" supportedDevices: [Other] }\n");
  HardwareResolver resolver(root.path());
  auto hw = resolver.resolve("", "B");
  ASSERT_TRUE(hw.has_value());
  EXPECT_EQ(resolver.platformsSupporting(*hw),
            (std::vector<std::string>{"P", "Q"}));
}

// Every stock board runs on exactly one platform.
TEST(HardwareResolver, StockBoardsHaveOnePlatform) {
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  const std::map<std::string, std::string> expected = {
      {"ArduinoUno", "AVR"},          {"ArduinoMega2560", "AVR"},
      {"RaspberryPiPico", "Pico"},    {"RaspberryPiPico2", "Pico"},
      {"STM32F4Discovery", "STM32F4"}, {"STM32F746GDiscovery", "STM32F7"},
      {"NucleoF767ZI", "STM32F7"},    {"SaturnM7", "STM32F7"}};
  for (const auto &[board, platform] : expected) {
    std::string error;
    auto hw = resolver.resolve("", board, &error);
    ASSERT_TRUE(hw.has_value()) << board << ": " << error;
    EXPECT_EQ(resolver.platformsSupporting(*hw),
              (std::vector<std::string>{platform}))
        << board;
  }
}

// GPIO -----------------------------------------------------------------------

namespace {

GpioPinConfig gpioPin(const std::string &name, const std::string &label,
                      const std::string &mode) {
  GpioPinConfig pin;
  pin.name = name;
  pin.label = label;
  pin.mode = mode;
  pin.file = "Rig.stride";
  pin.line = 1;
  return pin;
}

std::vector<std::string> messages(const std::vector<GpioError> &errors) {
  std::vector<std::string> texts;
  for (const auto &e : errors) {
    texts.push_back(e.message);
  }
  return texts;
}

bool anyContains(const std::vector<GpioError> &errors, const std::string &a,
                 const std::string &b = "") {
  for (const auto &e : errors) {
    if (e.message.find(a) != std::string::npos &&
        (b.empty() || e.message.find(b) != std::string::npos)) {
      return true;
    }
  }
  return false;
}

// An STM32-style device: 32-bit ports with BSRR set/clear, a clock gate, 2-bit
// packed mode and pull fields, and a 4-bit alternate-function field that
// spills into AFRH.
const char *kStm32Style = R"(
device Stm32Like {
    platform: P
    ports: [
        gpioPort PortA {
            width: 32
            output: 1207959572 input: 1207959568
            outputSet: 1207959576 outputClear: 1207959576 setShift: 0 clearShift: 16
            clockGate: { register: 1073876020 bit: 17 }
            fields: [
                gpioField Mode { option: _PinModes register: 1207959552 bitsPerPin: 2
                                 options: [PinInput, PinOutput, PinFunction, PinAnalog] codes: [0, 1, 2, 3] },
                gpioField Pull { option: _PinPulls register: 1207959564 bitsPerPin: 2
                                 options: [PullNone, PullUp, PullDown] codes: [0, 1, 2] },
                gpioField OutType { option: _PinOutputTypes register: 1207959556 bitsPerPin: 1
                                    options: [OutputPushPull, OutputOpenDrain] codes: [0, 1] },
                gpioField AltFn { option: _PinFunctionType register: 1207959584 registerHigh: 1207959588 bitsPerPin: 4 }
            ]
        }
    ]
    pinFeatures: [
        pinFeatures PA2 { port: PortA bit: 2 routes: [pinRoute { function: Usart2Tx select: 7 }] },
        pinFeatures PA9 { port: PortA bit: 9 routes: [pinRoute { function: Usart1Tx select: 7 }] }
    ]
}
)";

const char *kStm32Board = R"(
hardwareBoard Stm32Board {
    platform: P
    overlays: Stm32Like
    pins: [
        pin LED { port: PortA bit: 5 },
        pin TX2 { port: PortA bit: 2 },
        pin TX1 { port: PortA bit: 9 },
        pin D6 { port: PortA bit: 6 },
        pin Ball { packagePin: "H17" }
    ]
}
)";

} // namespace

TEST(HardwareResolver, GpioUnoPinsAndCapabilities) {
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  std::string error;
  auto uno = resolver.resolve("AVR", "ArduinoUno", &error);
  ASSERT_TRUE(uno.has_value()) << error;

  auto ports = uno->gpioPorts();
  ASSERT_EQ(ports.size(), 3u);
  EXPECT_EQ(ports[0].name, "PortB");
  EXPECT_EQ(ports[0].width, 8);
  EXPECT_EQ(ports[0].direction, 36);
  ASSERT_EQ(ports[0].fields.size(), 2u);
  EXPECT_EQ(ports[0].fields[1].option, "_PinPulls");
  EXPECT_EQ(ports[0].fields[1].codeFor("PullUp"), 1);

  auto d2 = uno->boardPin("D2");
  ASSERT_TRUE(d2.has_value());
  EXPECT_EQ(d2->port, "PortD");
  EXPECT_EQ(d2->bit, 2);
  EXPECT_EQ(uno->supportedValues(*d2, "_PinPulls"),
            (std::vector<std::string>{"PullNone", "PullUp"}));
  EXPECT_TRUE(contains(uno->supportedValues(*d2, "_PinOutputTypes"),
                       "OutputOpenDrain"));
  EXPECT_TRUE(contains(uno->supportedValues(*d2, "_PinInterrupts"),
                       "InterruptRising"));
  auto d4 = uno->boardPin("D4");
  ASSERT_TRUE(d4.has_value());
  EXPECT_FALSE(contains(uno->supportedValues(*d4, "_PinInterrupts"),
                        "InterruptRising"));
  EXPECT_TRUE(contains(uno->supportedValues(*d4, "_PinInterrupts"),
                       "InterruptBothEdges"));
  auto a0 = uno->boardPin("A0");
  ASSERT_TRUE(a0.has_value());
  EXPECT_TRUE(contains(uno->supportedValues(*a0, "_PinModes"), "PinAnalog"));
  EXPECT_FALSE(contains(uno->supportedValues(*d4, "_PinModes"), "PinAnalog"));
  EXPECT_EQ(uno->boardPin("D1")->reservedBy, "Usart0");
  auto led = uno->boardPin("LED");
  ASSERT_TRUE(led.has_value());
  ASSERT_FALSE(led->routes.empty());
  EXPECT_EQ(led->routes[0].function, "Spi0Sck");
}

TEST(HardwareResolver, GpioChecksOneErrorPerFailingKey) {
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  auto uno = resolver.resolve("AVR", "ArduinoUno");
  ASSERT_TRUE(uno.has_value());

  auto check = [&](GpioPinConfig pin) {
    return HardwareResolver::checkGpioPins(*uno, {pin});
  };

  // Valid uses
  auto button = gpioPin("Button", "D2", "PinInput");
  button.pull = "PullUp";
  button.activeLow = true;
  button.boardQualifier = "ArduinoUno";
  EXPECT_TRUE(check(button).empty());
  auto relay = gpioPin("Relay", "D7", "PinOutput");
  relay.outputType = "OutputOpenDrain";
  EXPECT_TRUE(check(relay).empty());
  auto knob = gpioPin("Knob", "A0", "PinAnalog");
  EXPECT_TRUE(check(knob).empty());
  auto sck = gpioPin("Sck", "D13", "PinFunction");
  sck.function = "Spi0Sck";
  EXPECT_TRUE(check(sck).empty());

  // A value the device lacks, with the supported set
  auto pullDown = gpioPin("Button", "D2", "PinInput");
  pullDown.pull = "PullDown";
  auto errors = check(pullDown);
  ASSERT_EQ(errors.size(), 1u) << messages(errors).front();
  EXPECT_EQ(errors[0].message,
            "gpioPin Button: pull PullDown is not supported by ATmega328P pin "
            "PortD.2 (supported: PullNone, PullUp)");
  EXPECT_EQ(errors[0].file, "Rig.stride");

  auto drive = gpioPin("Led", "D13", "PinOutput");
  drive.drive = "DriveHigh";
  EXPECT_TRUE(anyContains(check(drive), "drive DriveHigh is not supported"));

  EXPECT_TRUE(anyContains(check(gpioPin("Analog", "D2", "PinAnalog")),
                          "mode PinAnalog is not supported"));
  auto rising = gpioPin("Edge", "D4", "PinInput");
  rising.interrupt = "InterruptRising";
  EXPECT_TRUE(anyContains(check(rising), "interrupt InterruptRising"));

  // A function the pin doesn't offer
  auto pio = gpioPin("Strip", "D9", "PinFunction");
  pio.function = "Pio0";
  EXPECT_TRUE(anyContains(check(pio), "function Pio0 can't be routed",
                          "Pwm1A"));

  // Keys that don't fit the mode
  auto outType = gpioPin("In", "D4", "PinInput");
  outType.outputType = "OutputOpenDrain";
  EXPECT_TRUE(anyContains(check(outType), "outputType is set, but mode is PinInput"));
  auto initial = gpioPin("In", "D4", "PinInput");
  initial.initial = true;
  EXPECT_TRUE(anyContains(check(initial), "initial is set"));
  auto analogPull = gpioPin("Knob", "A0", "PinAnalog");
  analogPull.pull = "PullUp";
  EXPECT_TRUE(anyContains(check(analogPull), "pull is set, but mode is PinAnalog"));
  auto stray = gpioPin("Out", "D4", "PinOutput");
  stray.function = "Spi0Sck";
  EXPECT_TRUE(anyContains(check(stray), "function is set, but mode is PinOutput"));
  EXPECT_TRUE(anyContains(check(gpioPin("Fn", "D13", "PinFunction")),
                          "mode PinFunction needs a function"));

  // Reserved, unknown and out-of-chain pins
  EXPECT_TRUE(anyContains(check(gpioPin("Rx", "D0", "PinInput")),
                          "reserved by Usart0"));
  EXPECT_TRUE(anyContains(check(gpioPin("X", "D20", "PinInput")),
                          "has no pin 'D20'"));
  auto other = gpioPin("X", "D2", "PinInput");
  other.boardQualifier = "OtherBoard";
  EXPECT_TRUE(anyContains(check(other), "not in the overlay chain"));

  // LED and D13 are one chip pin: they conflict only with different settings
  auto status = gpioPin("Status", "LED", "PinOutput");
  auto same = gpioPin("Same", "D13", "PinOutput");
  EXPECT_TRUE(HardwareResolver::checkGpioPins(*uno, {status, same}).empty());
  auto input = gpioPin("Input", "D13", "PinInput");
  EXPECT_TRUE(anyContains(HardwareResolver::checkGpioPins(*uno, {status, input}),
                          "also uses with different settings"));
}

TEST(HardwareResolver, GpioUnoAccessAndSetup) {
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  auto uno = resolver.resolve("AVR", "ArduinoUno");
  ASSERT_TRUE(uno.has_value());

  auto status = gpioPin("Status", "LED", "PinOutput");
  auto access = HardwareResolver::resolvePinAccess(*uno, status);
  ASSERT_TRUE(access.has_value());
  EXPECT_EQ(access->writeStyle, "WriteReadModify");
  EXPECT_EQ(access->width, 8);
  EXPECT_EQ(access->outAddress, 37);
  EXPECT_EQ(access->setAddress, 37);
  EXPECT_EQ(access->outMask, 0x20);
  EXPECT_EQ(access->inAddress, 35);
  EXPECT_FALSE(access->invert);
  EXPECT_FALSE(access->openDrainEmulated);

  auto button = gpioPin("Button", "D2", "PinInput");
  button.pull = "PullUp";
  button.activeLow = true;
  EXPECT_TRUE(HardwareResolver::resolvePinAccess(*uno, button)->invert);

  auto relay = gpioPin("Relay", "D7", "PinOutput");
  relay.outputType = "OutputOpenDrain";
  auto relayAccess = HardwareResolver::resolvePinAccess(*uno, relay);
  ASSERT_TRUE(relayAccess.has_value());
  EXPECT_TRUE(relayAccess->openDrainEmulated);
  EXPECT_EQ(relayAccess->dirAddress, 42);
  EXPECT_EQ(relayAccess->dirMask, 0x80);

  auto other = gpioPin("Other", "D12", "PinOutput");
  other.initial = true;
  auto writes = HardwareResolver::pinSetupWrites(*uno, {status, button, relay, other});
  // Levels: PORTB bits 5 (low) and 4 (high) merged, PORTD bit 7 low;
  // pull-up: PORTD bit 2; direction: DDRB bits 5 and 4 out, DDRD bit 2 in,
  // DDRD bit 7 an output: open drain with initial off drives the pin low.
  ASSERT_EQ(writes.size(), 5u);
  EXPECT_EQ(writes[0].address, 37);
  EXPECT_EQ(writes[0].clearMask, 0x30u);
  EXPECT_EQ(writes[0].setBits, 0x10u);
  EXPECT_EQ(writes[1].address, 43);
  EXPECT_EQ(writes[1].clearMask, 0x84u & 0x80u);
  EXPECT_EQ(writes[2].address, 43);
  EXPECT_EQ(writes[2].setBits, 0x04u);
  EXPECT_EQ(writes[3].address, 36);
  EXPECT_EQ(writes[3].setBits, 0x30u);
  EXPECT_EQ(writes[4].address, 42);
  EXPECT_EQ(writes[4].clearMask, 0x84u);
  EXPECT_EQ(writes[4].setBits, 0x80u);
  for (const auto &w : writes) {
    EXPECT_TRUE(w.readModify);
    EXPECT_EQ(w.width, 8);
  }
}

TEST(HardwareResolver, GpioStm32StyleDevice) {
  ScratchRoot root;
  root.write("platforms/P/devices/Stm32Like.stride", kStm32Style);
  root.write("platforms/P/boards/Stm32Board.stride", kStm32Board);
  HardwareResolver resolver(root.path());
  std::string error;
  auto board = resolver.resolve("P", "Stm32Board", &error);
  ASSERT_TRUE(board.has_value()) << error;

  auto led = gpioPin("Status", "LED", "PinOutput");
  auto tx = gpioPin("Tx", "TX1", "PinFunction");
  tx.function = "Usart1Tx";
  auto button = gpioPin("Button", "D6", "PinInput");
  button.pull = "PullDown";
  EXPECT_TRUE(HardwareResolver::checkGpioPins(*board, {led, tx, button}).empty());

  auto busKeeper = gpioPin("Keep", "D6", "PinInput");
  busKeeper.pull = "PullBusKeeper";
  EXPECT_TRUE(anyContains(HardwareResolver::checkGpioPins(*board, {busKeeper}),
                          "pull PullBusKeeper is not supported"));
  EXPECT_TRUE(anyContains(
      HardwareResolver::checkGpioPins(*board, {gpioPin("B", "Ball", "PinInput")}),
      "package ball H17"));

  auto access = HardwareResolver::resolvePinAccess(*board, led);
  ASSERT_TRUE(access.has_value());
  EXPECT_EQ(access->writeStyle, "WriteSetClear");
  EXPECT_EQ(access->width, 32);
  EXPECT_EQ(access->setAddress, 1207959576);
  EXPECT_EQ(access->clearAddress, 1207959576);
  EXPECT_EQ(access->setMask, 1 << 5);
  EXPECT_EQ(access->clearMask, 1 << 21);

  auto writes = HardwareResolver::pinSetupWrites(*board, {led, tx, button});
  ASSERT_GE(writes.size(), 5u);
  // Clock first
  EXPECT_EQ(writes[0].address, 1073876020);
  EXPECT_EQ(writes[0].setBits, 1u << 17);
  // Initial level: one store to BSRR's clear half, no read
  EXPECT_FALSE(writes[1].readModify);
  EXPECT_EQ(writes[1].address, 1207959576);
  EXPECT_EQ(writes[1].setBits, 1u << 21);
  auto at = [&](int64_t address) {
    return std::find_if(writes.begin(), writes.end(),
                        [&](const RegisterWrite &w) { return w.address == address; });
  };
  // Pull down on PA6
  auto pull = at(1207959564);
  ASSERT_NE(pull, writes.end());
  EXPECT_EQ(pull->clearMask, 3u << 12);
  EXPECT_EQ(pull->setBits, 2u << 12);
  // Output type of the push-pull output is written too
  auto outType = at(1207959556);
  ASSERT_NE(outType, writes.end());
  EXPECT_EQ(outType->clearMask, 1u << 5);
  EXPECT_EQ(outType->setBits, 0u);
  // AF7 for PA9 lands in AFRH bits 4..7
  auto af = std::find_if(writes.begin(), writes.end(),
                         [](const RegisterWrite &w) { return w.address == 1207959588; });
  ASSERT_NE(af, writes.end());
  EXPECT_EQ(af->clearMask, 0xFu << 4);
  EXPECT_EQ(af->setBits, 7u << 4);
  // Mode last, three pins merged into one MODER write
  const auto &mode = writes.back();
  EXPECT_EQ(mode.address, 1207959552);
  EXPECT_EQ(mode.clearMask, (3u << 10) | (3u << 18) | (3u << 12));
  EXPECT_EQ(mode.setBits, (1u << 10) | (2u << 18));
}

TEST(HardwareResolver, Stm32FamilyLayoutPeripheralsAndConsole) {
  // STM32F4Discovery -> STM32F407VG -> STM32F4xx -> CortexM4. The family
  // gives each port a base (@) and one gpioLayout of offsets; the chip adds
  // only its memory.
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  std::string error;
  auto disco = resolver.resolve("STM32F4", "STM32F4Discovery", &error);
  ASSERT_TRUE(disco.has_value()) << error;
  EXPECT_TRUE(disco->hasLayer("STM32F4xx"));
  EXPECT_EQ(disco->stringProperty("fpu"), "fpv4-sp-d16");
  EXPECT_EQ(disco->recordInt("memory", "ram").value_or(0), 131072);
  // The board's crystal merges into the family's Hse node.
  EXPECT_EQ(disco->entryInt("clockTree", "Hse", "frequency").value_or(0),
            8000000);
  EXPECT_EQ(disco->entryInt("clockTree", "Hse", "max").value_or(0), 26000000);
  EXPECT_EQ(disco->entryInt("clockSettings", "MainPll", "multiplier")
                .value_or(0),
            336);

  auto gpiod = disco->gpioPort("GPIOD");
  ASSERT_TRUE(gpiod.has_value());
  EXPECT_EQ(gpiod->base.value_or(0), 0x40020C00);
  EXPECT_EQ(gpiod->width, 32);
  EXPECT_EQ(gpiod->input, 0x40020C10);
  EXPECT_EQ(gpiod->output, 0x40020C14);
  EXPECT_EQ(gpiod->outputSet.value_or(0), 0x40020C18);
  EXPECT_EQ(gpiod->clearShift, 16);
  EXPECT_EQ(gpiod->enableRegister.value_or(0), 0x40023830);
  EXPECT_EQ(gpiod->enableBit, 3);
  ASSERT_EQ(gpiod->fields.size(), 3u);
  EXPECT_EQ(gpiod->fields[0].reg, 0x40020C00); // MODER
  EXPECT_EQ(gpiod->fields[2].reg, 0x40020C0C); // PUPDR

  auto usart2 = disco->peripheral("USART2");
  ASSERT_TRUE(usart2.has_value());
  EXPECT_EQ(usart2->kind, "uart");
  EXPECT_EQ(usart2->base.value_or(0), 0x40004400);
  EXPECT_EQ(usart2->ip, "stm32.usart.v1");
  EXPECT_EQ(usart2->clock, "Pclk1");
  EXPECT_EQ(usart2->enableRegister.value_or(0), 0x40023840);
  EXPECT_EQ(usart2->enableBit, 17);
  EXPECT_FALSE(disco->peripheral("USART9").has_value());

  // The console's pins are the runtime's, by any of their names.
  auto led = gpioPin("Status", "LED", "PinOutput");
  EXPECT_TRUE(HardwareResolver::checkGpioPins(*disco, {led}).empty());
  EXPECT_TRUE(anyContains(
      HardwareResolver::checkGpioPins(*disco,
                                      {gpioPin("Out", "PA2", "PinOutput")}),
      "reserves as the console's tx (USART2)"));
  EXPECT_TRUE(anyContains(
      HardwareResolver::checkGpioPins(*disco,
                                      {gpioPin("In", "VCP_RX", "PinInput")}),
      "console's rx"));
}

TEST(HardwareResolver, GpioProjectLayersInSearchDirectory) {
  ScratchRoot project;
  // An FPGA soft core whose AXI GPIO marks inputs with 1 in TRI, as a
  // project-local device, and the project's board over it.
  project.write("SoftCore.stride", R"(
device SoftCore {
    platform: AVR
    ports: [
        gpioPort Gpio0 {
            width: 32 output: 1073741824 input: 1073741824
            fields: [
                gpioField Tri { option: _PinModes register: 1073741828 bitsPerPin: 1
                                options: [PinInput, PinOutput] codes: [1, 0] }
            ]
        }
    ]
}
)");
  project.write("Rig.stride", R"(
hardwareBoard Rig {
    overlays: SoftCore
    pins: [ pin Led0 { port: Gpio0 bit: 0 }, pin Sw0 { port: Gpio0 bit: 8 } ]
}
)");
  project.write("BlinkRig.stride", R"(
hardwareBoard BlinkRig {
    overlays: ArduinoUno
}
)");
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(project.path());

  std::string error;
  auto blinkRig = resolver.resolve("AVR", "BlinkRig", &error);
  ASSERT_TRUE(blinkRig.has_value()) << error;
  EXPECT_EQ(blinkRig->chain().size(), 4u);
  EXPECT_TRUE(blinkRig->hasLayer("ArduinoUno"));
  // The rig names no platform; AVR runs it because it lists ATmega328P.
  EXPECT_EQ(resolver.platformsSupporting(*blinkRig),
            (std::vector<std::string>{"AVR"}));
  EXPECT_TRUE(blinkRig->boardPin("D2").has_value());

  auto rig = resolver.resolve("AVR", "Rig", &error);
  ASSERT_TRUE(rig.has_value()) << error;
  auto sw = gpioPin("Switch", "Sw0", "PinInput");
  EXPECT_TRUE(HardwareResolver::checkGpioPins(*rig, {sw}).empty());
  auto writes = HardwareResolver::pinSetupWrites(*rig, {sw});
  ASSERT_EQ(writes.size(), 1u);
  EXPECT_EQ(writes[0].address, 1073741828);
  EXPECT_EQ(writes[0].setBits, 1u << 8);
  EXPECT_EQ(writes[0].width, 32);
}

TEST(HardwareResolver, GpioFieldListsMustMatch) {
  ScratchRoot root;
  root.write("platforms/P/devices/Bad.stride", R"(
device Bad {
    platform: P
    ports: [
        gpioPort PortA { output: 1 input: 2 direction: 3
            fields: [ gpioField Pull { option: _PinPulls register: 1
                                       options: [PullNone, PullUp] codes: [0] } ] }
    ]
}
)");
  HardwareResolver resolver(root.path());
  auto bad = resolver.resolve("P", "Bad");
  ASSERT_TRUE(bad.has_value());
  auto errors = HardwareResolver::checkGpioPins(*bad, {});
  ASSERT_EQ(errors.size(), 1u);
  EXPECT_EQ(errors[0].message, "gpioField Pull of PortA has 2 options but 1 codes");
}

TEST(HardwareResolver, GpioMega2560) {
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  std::string error;
  auto mega = resolver.resolve("AVR", "ArduinoMega2560", &error);
  ASSERT_TRUE(mega.has_value()) << error;
  EXPECT_EQ(mega->layerName(HardwareKind::Device), "ATmega2560");
  EXPECT_EQ(mega->layerName(HardwareKind::Core), "AVR6");
  EXPECT_EQ(mega->stringProperty("cpu"), "atmega2560");
  EXPECT_EQ(mega->gpioPorts().size(), 11u);

  // D7 is PH4, an extended I/O port; D2 is PE4 with INT4
  auto d7 = mega->boardPin("D7");
  ASSERT_TRUE(d7.has_value());
  EXPECT_EQ(d7->port, "PortH");
  EXPECT_EQ(d7->bit, 4);
  auto relay = gpioPin("Relay", "D7", "PinOutput");
  auto access = HardwareResolver::resolvePinAccess(*mega, relay);
  ASSERT_TRUE(access.has_value());
  EXPECT_EQ(access->outAddress, 0x102);
  EXPECT_EQ(access->outMask, 0x10);

  auto edge = gpioPin("Edge", "D2", "PinInput");
  edge.interrupt = "InterruptRising";
  EXPECT_TRUE(HardwareResolver::checkGpioPins(*mega, {edge}).empty());
  // D4 is PG5: no external or pin-change interrupt
  auto noEdge = gpioPin("NoEdge", "D4", "PinInput");
  noEdge.interrupt = "InterruptBothEdges";
  EXPECT_TRUE(anyContains(HardwareResolver::checkGpioPins(*mega, {noEdge}),
                          "interrupt InterruptBothEdges is not supported"));
  // D0 and D1 are the runtime's serial port; D13 is the LED
  EXPECT_TRUE(anyContains(
      HardwareResolver::checkGpioPins(*mega, {gpioPin("Rx", "D0", "PinInput")}),
      "reserved by Usart0"));
  EXPECT_EQ(mega->boardPin("LED")->port, "PortB");
  EXPECT_EQ(mega->boardPin("LED")->bit, 7);
  EXPECT_EQ(mega->boardPin("A15")->port, "PortK");
  EXPECT_EQ(mega->boardPin("A15")->adc.value_or(-1), 15);
}

// ADC and DAC channels are the chip's: boards only name the pins.
TEST(HardwareResolver, AnalogChannelsComeFromTheDevice) {
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  std::string error;

  // The family gives PA4 its ADC input, the chip adds its DAC output.
  auto disco = resolver.resolve("STM32F4", "STM32F4Discovery", &error);
  ASSERT_TRUE(disco.has_value()) << error;
  auto pa4 = disco->boardPin("PA4");
  ASSERT_TRUE(pa4.has_value());
  EXPECT_EQ(pa4->adc.value_or(-1), 4);
  EXPECT_EQ(pa4->dac.value_or(-1), 1);
  EXPECT_EQ(disco->boardPin("PC5")->adc.value_or(-1), 15);
  EXPECT_FALSE(disco->boardPin("PA0")->dac.has_value());
  // Any label of the chip pin has them: BUTTON is PA0.
  EXPECT_EQ(disco->boardPin("BUTTON")->adc.value_or(-1), 0);
  auto led = disco->boardPin("LED");
  ASSERT_TRUE(led.has_value());
  EXPECT_FALSE(led->adc.has_value());
  EXPECT_FALSE(led->dac.has_value());

  auto f746 = resolver.resolve("STM32F7", "STM32F746GDiscovery", &error);
  ASSERT_TRUE(f746.has_value()) << error;
  auto a0 = f746->boardPin("A0");
  ASSERT_TRUE(a0.has_value());
  EXPECT_EQ(a0->adc.value_or(-1), 0);
  // A plain channel number belongs to the device's first ADC.
  EXPECT_EQ(a0->adcUnit, "ADC1");
  // A1 is PF10, which only ADC3 reaches, as its IN8.
  auto a1 = f746->boardPin("A1");
  ASSERT_TRUE(a1.has_value());
  EXPECT_EQ(a1->adc.value_or(-1), 8);
  EXPECT_EQ(a1->adcUnit, "ADC3");
  EXPECT_TRUE(contains(f746->supportedValues(*a1, "_PinModes"), "PinAnalog"));
  EXPECT_EQ(disco->boardPin("PA4")->dacUnit, "DAC");

  auto nucleo = resolver.resolve("STM32F7", "NucleoF767ZI", &error);
  ASSERT_TRUE(nucleo.has_value()) << error;
  EXPECT_EQ(nucleo->boardPin("PA5")->dac.value_or(-1), 2);

  for (const char *board : {"RaspberryPiPico", "RaspberryPiPico2"}) {
    auto pico = resolver.resolve("Pico", board, &error);
    ASSERT_TRUE(pico.has_value()) << error;
    auto gp26 = pico->boardPin("GP26");
    ASSERT_TRUE(gp26.has_value()) << board;
    EXPECT_EQ(gp26->adc.value_or(-1), 0) << board;
    EXPECT_EQ(pico->boardPin("GP28")->adc.value_or(-1), 2) << board;
    EXPECT_TRUE(contains(pico->supportedValues(*gp26, "_PinModes"), "PinAnalog"))
        << board;
    auto gp2 = pico->boardPin("GP2");
    ASSERT_TRUE(gp2.has_value()) << board;
    EXPECT_FALSE(contains(pico->supportedValues(*gp2, "_PinModes"), "PinAnalog"))
        << board;
  }
}

// Every board, device and core in strideroot uses only keys its types declare.
TEST(HardwareResolver, StriderootHardwareMatchesTheSchema) {
  const std::string strideroot = ASTFunctions::getDefaultStrideRoot();
  HardwareResolver resolver(strideroot);
  namespace fs = std::filesystem;
  // Layers name no platform, so each is resolved with none.
  std::vector<std::string> layers;
  for (const auto &group : resolver.libraryFolders("")) {
    for (const auto &folder : group) {
      for (const char *kind : {"boards", "devices", "cores"}) {
        const auto dir = fs::path(folder) / kind;
        if (!fs::is_directory(dir)) {
          continue;
        }
        for (const auto &file : fs::directory_iterator(dir)) {
          if (file.path().extension() == ".stride") {
            layers.push_back(file.path().stem().string());
          }
        }
      }
    }
  }
  ASSERT_GT(layers.size(), 10u);
  // A file below several layers is checked with each; report it once.
  std::set<std::string> problems;
  for (const auto &name : layers) {
    std::string error;
    auto hardware = resolver.resolve("", name, &error);
    if (!hardware) {
      problems.insert(name + ": " + error);
      continue;
    }
    for (const auto &e : resolver.checkHardware(*hardware)) {
      problems.insert(e.file + ":" + std::to_string(e.line) + ": " + e.message);
    }
  }
  for (const auto &problem : problems) {
    ADD_FAILURE() << problem;
  }
}

TEST(HardwareResolver, UnknownHardwareKeysAreErrors) {
  ScratchRoot project;
  project.write("Rig.stride", R"(
hardwareBoard Rig {
    overlays: STM32F407VG
    pins: [
        pin A0 { port: GPIOA bit: 0 analog: 0 },
        adcPin A1 { port: GPIOA bit: 1 }
    ]
    consol: { peripheral: USART2 }
}
)");
  project.write("Chip.stride", R"(
device Chip {
    overlays: STM32F4xx
    pinFeatures: [
        pinFeatures PA1 { port: GPIOA bit: 1 adc: { unit: ADC3 channel: 1 } },
        pinFeatures PA2 { port: GPIOA bit: 2 adc: { unit: ADC1 chanel: 2 } },
        pinFeatures PA3 { port: GPIOA bit: 3 dac: { unit: ADC1 channel: 1 } }
    ]
}
)");
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(project.path());
  std::string error;

  auto rig = resolver.resolve("STM32F4", "Rig", &error);
  ASSERT_TRUE(rig.has_value()) << error;
  auto errors = resolver.checkHardware(*rig);
  for (const auto &e : errors) {
    std::cout << "  " << e.file << ":" << e.line << ": " << e.message << "\n";
  }
  EXPECT_TRUE(anyContains(errors, "pin 'A0' has no property 'analog'",
                          "pin takes bit, caution, cautionNote, number, "
                          "packagePin, port, reservedBy"));
  EXPECT_TRUE(anyContains(errors, "unknown hardware entry type 'adcPin'"));
  EXPECT_TRUE(anyContains(errors, "has no property 'consol'"));
  for (const auto &e : errors) {
    if (e.message.find("analog") != std::string::npos) {
      EXPECT_NE(e.file.find("Rig.stride"), std::string::npos);
      EXPECT_EQ(e.line, 5);
    }
  }
  EXPECT_EQ(errors.size(), 3u) << ::testing::PrintToString(messages(errors));

  // The F4 family has ADC1 only; its DAC comes with the F407.
  auto chip = resolver.resolve("STM32F4", "Chip", &error);
  ASSERT_TRUE(chip.has_value()) << error;
  errors = resolver.checkHardware(*chip);
  EXPECT_TRUE(anyContains(errors, "'PA1' adc unit 'ADC3'", "(ADC1)"));
  EXPECT_TRUE(anyContains(errors, "'PA2' adc has no key 'chanel'"));
  EXPECT_TRUE(anyContains(errors, "'PA2' adc needs a channel number"));
  EXPECT_TRUE(anyContains(errors, "'PA3' dac unit 'ADC1'", "declares none"));
  EXPECT_EQ(errors.size(), 4u) << ::testing::PrintToString(messages(errors));
}

TEST(HardwareResolver, I2cBoardIntegratedAndRigExternalOverlays) {
  ScratchRoot project;
  project.write("AudioBoard.stride", R"(
package AudioBoard

hardwareBoard AudioBoard {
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
        i2cPort HeaderI2c {
            controller: I2C2
            scl: PB10
            sda: PB11
            sclSelect: 4
            sdaSelect: 4
            speed: 100000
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
)");
  project.write("SensorRig.stride", R"(
package SensorRig

hardwareBoard SensorRig {
    overlays: AudioBoard
    buses: [
        i2cPort HeaderI2c {
            speed: I2c::FastMode
        },
        i2cPort SwBus {
            controller: I2c::Software
            scl: PC0
            sda: PC1
            speed: 100000
            pullUps: I2c::InternalPullUp
        }
    ]
    busDevices: [
        i2cDevice EnvSensor {
            port: HeaderI2c
            address: 0x76
            maxSpeed: 400000
            irqPin: PC2
        },
        i2cDevice MainDac {
            aliases: AudioBoard::AudioDac
        }
    ]
}
)");

  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(project.path());
  std::string error;

  auto rig = resolver.resolve("STM32F4", "SensorRig", &error);
  ASSERT_TRUE(rig.has_value()) << error;

  auto errors = resolver.checkHardware(*rig);
  EXPECT_TRUE(errors.empty()) << ::testing::PrintToString(messages(errors));

  // Verify ports merged cleanly across board -> rig.
  auto audioPort = rig->i2cPort("AudioI2c");
  ASSERT_TRUE(audioPort.has_value());
  EXPECT_EQ(audioPort->controller, "I2C1");
  EXPECT_EQ(audioPort->scl, "PB6");
  EXPECT_EQ(audioPort->sda, "PB9");
  EXPECT_EQ(audioPort->speedHz, 100000);
  EXPECT_EQ(audioPort->pullUps, "ExternalPullUp");
  EXPECT_FALSE(audioPort->software);

  auto headerPort = rig->i2cPort("HeaderI2c");
  ASSERT_TRUE(headerPort.has_value());
  EXPECT_EQ(headerPort->controller, "I2C2");
  EXPECT_EQ(headerPort->scl, "PB10");
  EXPECT_EQ(headerPort->sda, "PB11");
  EXPECT_EQ(headerPort->speedHz, 400000); // overridden by rig

  auto swPort = rig->i2cPort("SwBus");
  ASSERT_TRUE(swPort.has_value());
  EXPECT_TRUE(swPort->software);
  EXPECT_EQ(swPort->pullUps, "InternalPullUp");

  // Verify integrated device, external device, and alias resolution.
  auto dac = rig->i2cDevice("AudioDac");
  ASSERT_TRUE(dac.has_value());
  EXPECT_EQ(dac->port, "AudioI2c");
  EXPECT_EQ(dac->address, 0x4A);
  EXPECT_EQ(dac->resetPin, "PD4");

  auto mainDac = rig->i2cDevice("MainDac");
  ASSERT_TRUE(mainDac.has_value());
  EXPECT_EQ(mainDac->aliases, "AudioDac");
  EXPECT_EQ(mainDac->port, "AudioI2c");
  EXPECT_EQ(mainDac->address, 0x4A);
  EXPECT_EQ(mainDac->resetPin, "PD4");

  auto sensor = rig->i2cDevice("EnvSensor");
  ASSERT_TRUE(sensor.has_value());
  EXPECT_EQ(sensor->port, "HeaderI2c");
  EXPECT_EQ(sensor->address, 0x76);
  EXPECT_EQ(sensor->irqPin, "PC2");

  // Top-level rig i2cDevice passed via extraDevices + non-conflicting gpioPin.
  I2cDeviceConfig extraOled;
  extraOled.name = "ExtOled";
  extraOled.port = "HeaderI2c";
  extraOled.address = 0x3C;
  extraOled.maxSpeedHz = 400000;

  GpioPinConfig ledPin;
  ledPin.name = "Status";
  ledPin.label = "LED";
  ledPin.mode = "PinOutput";

  auto crossErrors = HardwareResolver::checkI2c(*rig, {extraOled}, {ledPin});
  EXPECT_TRUE(crossErrors.empty())
      << ::testing::PrintToString(messages(crossErrors));
}

TEST(HardwareResolver, I2cValidationAndConflictErrors) {
  ScratchRoot project;
  project.write("BadI2cRig.stride", R"(
hardwareBoard BadI2cRig {
    overlays: STM32F4Discovery
    buses: [
        i2cPort PortA {
            controller: I2C1
            scl: PB6
            sda: PB9
            speed: 400000
            bogusKey: 1
        },
        i2cPort PortB {
            controller: I2C1
            scl: PA2
            sda: PB9
            speed: 100000
        },
        i2cPort PortC {
            controller: USART1
            scl: PB10
            sda: PB11
            speed: 100000
        },
        i2cPort PortD {
            controller: I2C9
            scl: PC0
            sda: PC1
            speed: 100000
        }
    ]
    busDevices: [
        i2cDevice SlowChip {
            port: PortA
            address: 0x4A
            maxSpeed: 100000
            resetPin: PD4
        },
        i2cDevice DupChip {
            port: PortA
            address: 0x4A
        },
        i2cDevice BadAddr {
            port: PortA
            address: 0x80
        },
        i2cDevice ReservedAddr {
            port: PortA
            address: 0x03
        },
        i2cDevice MissingPort {
            port: NoSuchPort
            address: 0x20
        },
        i2cDevice MissingAlias {
            aliases: NoSuchDevice
        }
    ]
}
)");

  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(project.path());
  std::string error;

  auto rig = resolver.resolve("STM32F4", "BadI2cRig", &error);
  ASSERT_TRUE(rig.has_value()) << error;

  auto errors = resolver.checkHardware(*rig);
  EXPECT_TRUE(anyContains(errors, "i2cPort 'PortA' has no property 'bogusKey'"));
  EXPECT_TRUE(anyContains(errors, "i2cPort 'PortB' uses controller 'I2C1'",
                          "PortA"));
  EXPECT_TRUE(anyContains(errors, "i2cPort 'PortB' scl pin 'PA2'", "console"));
  EXPECT_TRUE(anyContains(errors, "i2cPort 'PortB' sda", "PortA"));
  EXPECT_TRUE(anyContains(errors, "controller 'USART1' is a 'uart'"));
  EXPECT_TRUE(anyContains(errors, "controller 'I2C9' is not a peripheral"));
  EXPECT_TRUE(anyContains(errors, "SlowChip", "maxSpeed (100000 Hz)"));
  EXPECT_TRUE(anyContains(errors, "DupChip", "SlowChip"));
  EXPECT_TRUE(anyContains(errors, "BadAddr", "out of range"));
  EXPECT_TRUE(anyContains(errors, "ReservedAddr", "reserved I2C address"));
  EXPECT_TRUE(anyContains(errors, "MissingPort", "unknown i2cPort"));
  EXPECT_TRUE(anyContains(errors, "MissingAlias", "unknown i2cDevice"));

  // Check that ReservedAddr is a warning, not a hard error.
  bool foundReservedWarning = false;
  for (const auto &e : errors) {
    if (e.message.find("ReservedAddr") != std::string::npos) {
      foundReservedWarning = e.warning;
    }
  }
  EXPECT_TRUE(foundReservedWarning);

  // Check gpioPin conflict against i2cPort SDA/SCL and i2cDevice resetPin.
  GpioPinConfig conflictScl;
  conflictScl.name = "StealScl";
  conflictScl.label = "PB6";
  conflictScl.mode = "PinOutput";

  GpioPinConfig conflictReset;
  conflictReset.name = "StealReset";
  conflictReset.label = "PD4";
  conflictReset.mode = "PinOutput";

  auto gpioConflicts =
      HardwareResolver::checkI2c(*rig, {}, {conflictScl, conflictReset});
  EXPECT_TRUE(anyContains(gpioConflicts, "gpioPin StealScl", "PortA"));
  EXPECT_TRUE(anyContains(gpioConflicts, "gpioPin StealReset", "SlowChip"));
}

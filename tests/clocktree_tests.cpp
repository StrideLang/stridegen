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

#include "stride/stridegen/clocktree.hpp"
#include "stride/stridegen/hardwareresolver.hpp"
#include "stride/utils/astfunctions.h"

#include <filesystem>
#include <fstream>

using namespace strd;

namespace {

// A folder of project hardware files, each a board built on a stock one.
class Rigs {
public:
  Rigs() {
    m_dir = std::filesystem::temp_directory_path() /
            ("stride_clocktree_" + std::to_string(std::rand()));
    std::filesystem::create_directories(m_dir);
  }
  ~Rigs() {
    std::error_code ec;
    std::filesystem::remove_all(m_dir, ec);
  }
  void add(const std::string &name, const std::string &base,
           const std::string &body) {
    std::ofstream(m_dir / (name + ".stride"))
        << "import " << base << "\nhardwareBoard " << name
        << " { overlays: " << base << "\n" << body << "\n}\n";
  }
  std::string path() const { return m_dir.generic_string(); }

private:
  std::filesystem::path m_dir;
};

ClockTreeResult evaluate(const HardwareResolver &resolver,
                         const std::string &name) {
  std::string error;
  auto hw = resolver.resolve("", name, &error);
  EXPECT_TRUE(hw.has_value()) << error;
  if (!hw) {
    ClockTreeResult none;
    none.error = error;
    return none;
  }
  return evaluateClockTree(*hw);
}

} // namespace

// Every stock layer with a clock tree makes the clock it declares. A device
// may lack a core clock only because its crystal comes from the board.
TEST(ClockTree, StockHardwareMakesItsClock) {
  namespace fs = std::filesystem;
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  int boards = 0;
  for (const auto &group : resolver.libraryFolders("")) {
    for (const auto &folder : group) {
      for (const char *kind : {"boards", "devices", "cores"}) {
        const auto dir = fs::path(folder) / kind;
        if (!fs::is_directory(dir)) {
          continue;
        }
        for (const auto &file : fs::directory_iterator(dir)) {
          if (file.path().extension() != ".stride") {
            continue;
          }
          const std::string name = file.path().stem().string();
          std::string error;
          auto hw = resolver.resolve("", name, &error);
          if (!hw || !hasClockTree(*hw)) {
            continue;
          }
          auto result = evaluateClockTree(*hw);
          const bool board =
              hw->chain().back().kind == HardwareKind::Board;
          if (!result.ok) {
            EXPECT_FALSE(board) << result.error;
            EXPECT_NE(result.error.find("has no frequency"), std::string::npos)
                << result.error;
            continue;
          }
          EXPECT_FALSE(result.coreClock.empty()) << name << " has no coreClock";
          EXPECT_EQ(result.coreHz, hw->intProperty("clock")) << name;
          boards += board ? 1 : 0;
        }
      }
    }
  }
  EXPECT_GE(boards, 10);
}

TEST(ClockTree, StockFrequencies) {
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());

  // STM32F4: HSI 16 MHz / 16 * 336, P 2 for SYSCLK, Q 7 for 48 MHz.
  auto f4 = evaluate(resolver, "STM32F4Discovery");
  ASSERT_TRUE(f4.ok) << f4.error;
  EXPECT_EQ(f4.coreClock, "Hclk");
  EXPECT_EQ(f4.hz("Hse"), 8000000);
  EXPECT_EQ(f4.node("MainPll")->referenceHz, 1000000);
  EXPECT_EQ(f4.hz("MainPll"), 336000000);
  EXPECT_EQ(f4.hz("PllQ"), 48000000);
  EXPECT_EQ(f4.hz("Sysclk"), 168000000);
  EXPECT_EQ(f4.hz("Pclk1"), 42000000);
  EXPECT_EQ(f4.hz("Pclk2"), 84000000);

  // STM32G0: the P and Q outputs are off, so they have no clock.
  auto g0 = evaluate(resolver, "NucleoG0B1RE");
  ASSERT_TRUE(g0.ok) << g0.error;
  EXPECT_EQ(g0.hz("PllR"), 64000000);
  EXPECT_FALSE(g0.hz("PllP"));
  EXPECT_NE(g0.node("PllP")->why.find("PllP is off"), std::string::npos);
  EXPECT_EQ(g0.hz("Pclk"), 64000000);
  // Lse is not fitted: a node off the core's path may have no clock.
  EXPECT_FALSE(g0.hz("Lse"));

  // RP2040 and RP2350: two post dividers in a row, a second PLL for USB.
  auto pico = evaluate(resolver, "RaspberryPiPico");
  ASSERT_TRUE(pico.ok) << pico.error;
  EXPECT_EQ(pico.hz("PllSys"), 1500000000);
  EXPECT_EQ(pico.hz("PllSysOut"), 125000000);
  EXPECT_EQ(pico.hz("PllUsbOut"), 48000000);
  EXPECT_EQ(pico.hz("ClkPeri"), 125000000);
  EXPECT_EQ(pico.coreHz, 125000000);
  auto pico2 = evaluate(resolver, "RaspberryPiPico2");
  ASSERT_TRUE(pico2.ok) << pico2.error;
  EXPECT_EQ(pico2.coreHz, 150000000);

  // AVR: the fuses pick the board's crystal.
  auto uno = evaluate(resolver, "ArduinoUno");
  ASSERT_TRUE(uno.ok) << uno.error;
  EXPECT_EQ(uno.coreClock, "Clkpr");
  EXPECT_EQ(uno.coreHz, 16000000);
  auto chip = evaluate(resolver, "ATmega328P");
  EXPECT_FALSE(chip.ok);
  EXPECT_NE(chip.error.find("ATmega328P: the core clock Clkpr has no clock: "
                            "Xtal has no frequency"),
            std::string::npos)
      << chip.error;
}

// A layer changes a setting by node name and key; the keys it leaves out
// stay as the device set them.
TEST(ClockTree, LayersChangeSettingsByName) {
  Rigs rigs;
  rigs.add("CrystalF4", "STM32F4Discovery", R"(
    clockSettings: [
        clockSetting PllSource { select: Hse },
        clockSetting MainPll { refDivider: 8 }
    ])");
  rigs.add("NoPllF7", "STM32F746GDiscovery", R"(
    clockSettings: [
        clockSetting Sysclk { select: Hsi }
    ])");
  rigs.add("OtherCrystal", "STM32F4Discovery", R"(
    clockTree: [
        crystalInput Hse { frequency: 16000000 }
    ]
    clockSettings: [
        clockSetting PllSource { select: Hse }
    ])");
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(rigs.path());

  auto crystal = evaluate(resolver, "CrystalF4");
  ASSERT_TRUE(crystal.ok) << crystal.error;
  EXPECT_EQ(crystal.node("MainPll")->referenceHz, 1000000);
  EXPECT_EQ(crystal.hz("MainPll"), 336000000); // multiplier kept from the device
  EXPECT_EQ(crystal.coreHz, 168000000);

  auto noPll = evaluate(resolver, "NoPllF7");
  ASSERT_TRUE(noPll.ok) << noPll.error;
  EXPECT_EQ(noPll.coreHz, 16000000);

  auto other = evaluate(resolver, "OtherCrystal");
  ASSERT_TRUE(other.ok) << other.error;
  EXPECT_EQ(other.hz("Hse"), 16000000); // the crystal's min and max kept
  EXPECT_EQ(other.coreHz, 168000000);
}

TEST(ClockTree, WhatTheChipCannotDoIsAnError) {
  Rigs rigs;
  auto rig = [&](const std::string &name, const std::string &settings) {
    rigs.add(name, "STM32F4Discovery",
             "clockSettings: [" + settings + "]");
  };
  rig("FastF4", "clockSetting MainPll { multiplier: 400 }");
  rig("OddP", "clockSetting PllP { divide: 3 }");
  rig("BigN", "clockSetting MainPll { multiplier: 500 }");
  rig("SlowApb", "clockSetting Pclk1 { divide: 2 }");
  rig("NoSuchInput", "clockSetting Sysclk { select: Lse }");
  rig("NoSuchNode", "clockSetting Pclk3 { divide: 2 }");
  rig("WrongKey", "clockSetting Sysclk { divide: 2 }");
  rig("LowVco", "clockSetting MainPll { refDivider: 20 }");
  // 1500 MHz / 7 / 2 = 107.142857 MHz: a real clock, but not one `clock`
  // can state.
  rigs.add("UnevenPico", "RaspberryPiPico",
           "clockSettings: [clockSetting PllSysPostDiv1 { divide: 7 }]");
  rigs.add("NoCrystal", "SaturnM7",
           "clockSettings: [clockSetting PllSource { select: Hse }]");
  rigs.add("Loop", "STM32F4Discovery", R"(
    clockTree: [ mux PllSource { inputs: [Hsi, Hse, Sysclk] } ]
    clockSettings: [ clockSetting PllSource { select: Sysclk } ])");
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(rigs.path());

  auto expectError = [&](const std::string &name, const std::string &text) {
    auto result = evaluate(resolver, name);
    EXPECT_FALSE(result.ok) << name;
    EXPECT_NE(result.error.find(text), std::string::npos)
        << name << ": " << result.error;
  };
  expectError("FastF4", "FastF4: Sysclk is 200 MHz, above its max of 168 MHz");
  expectError("OddP", "PllP's divide is 3, not one of 2, 4, 6, 8");
  expectError("BigN", "MainPll's multiplier is 500, outside 50 to 432");
  expectError("SlowApb", "Pclk1 is 84 MHz, above its max of 42 MHz");
  expectError("NoSuchInput",
              "Sysclk selects Lse, which is not one of its inputs (Hsi, Hse, "
              "PllP)");
  expectError("NoSuchNode", "clockSetting Pclk3 names no node of clockTree");
  expectError("WrongKey", "clockSetting Sysclk gives divide, which a mux "
                          "doesn't take (it takes enable, select)");
  expectError("UnevenPico", "UnevenPico: the core clock ClkSys is "
                            "107.142857 MHz, not a whole number of Hz");
  expectError("LowVco",
              "MainPll's input after refDivider is 800 kHz, below its min of "
              "950 kHz");
  expectError("NoCrystal", "NoCrystal: the core clock Hclk has no clock: Hse "
                           "has no frequency");
  expectError("Loop", "clockTree has a loop through");
}

TEST(ClockTree, SettingKeysAreChecked) {
  Rigs rigs;
  rigs.add("Typo", "STM32F4Discovery",
           "clockSettings: [clockSetting MainPll { multipler: 300 }]");
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(rigs.path());
  std::string error;
  auto hw = resolver.resolve("", "Typo", &error);
  ASSERT_TRUE(hw.has_value()) << error;
  bool found = false;
  for (const auto &e : resolver.checkHardware(*hw)) {
    found = found ||
            e.message.find("clockSetting 'MainPll' has no property "
                           "'multipler'") != std::string::npos;
  }
  EXPECT_TRUE(found);
}

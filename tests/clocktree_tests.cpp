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

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>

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
  void file(const std::string &name, const std::string &text) {
    std::ofstream(m_dir / (name + ".stride")) << text;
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
            EXPECT_TRUE(result.needsBoard) << result.error;
            continue;
          }
          EXPECT_FALSE(result.coreClock.empty()) << name << " has no coreClock";
          // A layer that states clock agrees with the tree.
          const CoreClock core = coreClock(*hw);
          EXPECT_EQ(core.hz, result.coreHz) << name << ": " << core.error;
          // Every planned sequence passes the order checks.
          auto plan = planClockStart(*hw, result);
          EXPECT_TRUE(plan.ok) << name << ": " << plan.error;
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
  rigs.add("NoCrystal", "STM32F769BI",
           "clockSettings: [clockSetting PllSource { select: Hse }]");
  rigs.add("Loop", "STM32F4Discovery", R"(
    clockTree: [ mux PllSource {
        inputs: [Hsi, Hse, Sysclk]
        selectField: clockField { width: 2 encode: [0, 1, 2] }
    } ]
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

  // A clockField is typed, so a key it doesn't have is reported too.
  rigs.add("FieldTypo", "STM32F4Discovery",
           "clockTree: [divider PllQ { divide: clockField { widht: 4 } }]");
  auto fieldTypo = resolver.resolve("", "FieldTypo", &error);
  ASSERT_TRUE(fieldTypo.has_value()) << error;
  found = false;
  for (const auto &e : resolver.checkHardware(*fieldTypo)) {
    found = found || e.message.find("clockField has no property 'widht'") !=
                         std::string::npos;
  }
  EXPECT_TRUE(found);
}

namespace {

// An operation as M(address, clear, set) or W(address, mask, value).
struct Op {
  char kind;
  int64_t address;
  uint64_t mask;
  uint64_t value;
  bool operator==(const Op &o) const {
    return kind == o.kind && address == o.address && mask == o.mask &&
           value == o.value;
  }
};

std::ostream &operator<<(std::ostream &os, const Op &op) {
  return os << op.kind << std::hex << "(0x" << op.address << ", 0x" << op.mask
            << ", 0x" << op.value << ")" << std::dec;
}

std::vector<Op> operations(const HardwareResolver &resolver,
                           const std::string &name, std::string &error) {
  auto tree = evaluate(resolver, name);
  if (!tree.ok) {
    error = tree.error;
    return {};
  }
  std::string resolveError;
  auto hw = resolver.resolve("", name, &resolveError);
  auto plan = planClockStart(*hw, tree);
  if (!plan.ok) {
    error = plan.error;
    return {};
  }
  std::vector<Op> ops;
  for (const auto &op : plan.operations) {
    switch (op.kind) {
    case ClockOperation::Kind::Modify:
      ops.push_back({'M', op.address, op.mask, op.value});
      break;
    case ClockOperation::Kind::Wait:
      ops.push_back({'W', op.address, op.mask, op.value});
      break;
    case ClockOperation::Kind::TimedWrite:
      ops.push_back({'T', op.address, op.unlock, op.value});
      break;
    case ClockOperation::Kind::Delay:
      ops.push_back({'D', 0, 0, uint64_t(op.cycles)});
      break;
    case ClockOperation::Kind::Call:
      ops.push_back({'C', 0, 0, 0});
      break;
    }
  }
  return ops;
}

Op M(int64_t address, uint64_t clear, uint64_t set) {
  return {'M', address, clear, set};
}
Op W(int64_t address, uint64_t mask, uint64_t value) {
  return {'W', address, mask, value};
}
// A timed write: unlock, then value.
Op T(int64_t address, uint64_t unlock, uint64_t value) {
  return {'T', address, unlock, value};
}
Op D(uint64_t cycles) { return {'D', 0, 0, cycles}; }
Op C() { return {'C', 0, 0, 0}; }

bool contains(const std::vector<Op> &ops, const Op &op) {
  return std::find(ops.begin(), ops.end(), op) != ops.end();
}

} // namespace

// The register writes the STM32 runtime's clock_init() made before the
// clockSequence replaced it, write for write (RM0090 6.3, RM0444 5.4).
TEST(ClockTree, Stm32SequencesMatchTheOldRuntime) {
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  std::string error;

  // STM32F4: PWR's clock, VOS scale 1 (PWR_CR bit 14), the PLL (HSI / 16 *
  // 336, P 2, Q 7),
  // 5 wait states with PRFTEN | ICEN | DCEN, AHB 1, APB1 4, APB2 2, SYSCLK
  // from the PLL. HSE is fitted but unused, so it is never started.
  const std::vector<Op> f4 = {
      M(0x40023840, 0, 0x10000000),          W(0x40023840, 0x10000000, 0x10000000),
      M(0x40007000, 0x4000, 0x4000),
      M(0x40023800, 0x01000000, 0),          W(0x40023800, 0x02000000, 0),
      M(0x40023804, 0x0F437FFF, 0x07005410),
      M(0x40023800, 0, 0x01000000),          W(0x40023800, 0x02000000, 0x02000000),
      M(0x40023C00, 0x707, 0x705),           W(0x40023C00, 0x7, 0x5),
      M(0x40023808, 0xFCF0, 0x9400),
      M(0x40023808, 0x3, 0x2),               W(0x40023808, 0xC, 0x8)};
  EXPECT_EQ(operations(resolver, "STM32F4Discovery", error), f4) << error;

  // STM32G0: PWR's clock, wait states (2, PRFTEN | ICEN), range 1 (VOS 01)
  // and its VOSF wait, then the PLL with P and Q off and R on at 2, HSISYS,
  // AHB and APB at 1, SYSCLK from PLLRCLK. The board's HSE signal may not be
  // wired, and nothing waits for it. Then the peripherals' kernel clocks,
  // all PCLK as at reset, in one RCC_CCIPR write.
  const std::vector<Op> g0 = {
      M(0x4002103C, 0, 0x10000000),          W(0x4002103C, 0x10000000, 0x10000000),
      M(0x40022000, 0x307, 0x302),           W(0x40022000, 0x7, 0x2),
      M(0x40007000, 0x600, 0x200),           W(0x40007014, 0x400, 0),
      M(0x40021000, 0x01000000, 0),          W(0x40021000, 0x02000000, 0),
      M(0x4002100C, 0xF1017F73, 0x30000802),
      M(0x40021000, 0, 0x01000000),          W(0x40021000, 0x02000000, 0x02000000),
      M(0x40021000, 0x3800, 0),
      M(0x40021008, 0x7F00, 0),
      M(0x40021008, 0x7, 0x2),               W(0x40021008, 0x38, 0x10),
      M(0x40021054, 0x3F3F, 0)};
  EXPECT_EQ(operations(resolver, "NucleoG0B1RE", error), g0) << error;

  // STM32F7 at 216 MHz: VOS scale 1 (0xC000), N 432 and Q 9, over-drive
  // (the level above 180 MHz), 7 wait states with PRFTEN | ARTEN.
  auto f7 = operations(resolver, "STM32F746GDiscovery", error);
  ASSERT_FALSE(f7.empty()) << error;
  EXPECT_TRUE(contains(f7, M(0x40007000, 0xC000, 0xC000)));
  EXPECT_TRUE(contains(f7, M(0x40023804, 0x0F437FFF, 0x09006C10)));
  const std::vector<Op> overDrive = {
      M(0x40007000, 0x10000, 0x10000), W(0x40007004, 0x10000, 0x10000),
      M(0x40007000, 0x20000, 0x20000), W(0x40007004, 0x20000, 0x20000)};
  auto at = std::search(f7.begin(), f7.end(), overDrive.begin(),
                        overDrive.end());
  ASSERT_NE(at, f7.end()) << "no over-drive steps";
  // ... after the PLL locks and before the wait states.
  auto locked = std::find(f7.begin(), f7.end(),
                          W(0x40023800, 0x02000000, 0x02000000));
  auto flash = std::find(f7.begin(), f7.end(), M(0x40023C00, 0x30F, 0x307));
  EXPECT_TRUE(locked < at && at < flash);
}

TEST(ClockTree, CrystalsStartOnlyWhenUsed) {
  Rigs rigs;
  rigs.add("CrystalG0", "NucleoG0B1RE", R"(
    clockSettings: [
        clockSetting PllSource { select: Hse },
        clockSetting MainPll { multiplier: 16 }
    ])");
  rigs.add("CrystalF4", "STM32F4Discovery", R"(
    clockSettings: [
        clockSetting PllSource { select: Hse },
        clockSetting MainPll { refDivider: 8 }
    ])");
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(rigs.path());
  std::string error;

  // The ST-LINK's MCO is a clock signal: bypass, then on, then ready.
  auto g0 = operations(resolver, "CrystalG0", error);
  ASSERT_FALSE(g0.empty()) << error;
  const std::vector<Op> start = {M(0x40021000, 0, 0x40000),
                                 M(0x40021000, 0, 0x10000),
                                 W(0x40021000, 0x20000, 0x20000)};
  EXPECT_NE(std::search(g0.begin(), g0.end(), start.begin(), start.end()),
            g0.end());
  EXPECT_TRUE(contains(g0, M(0x4002100C, 0xF1017F73, 0x30001003)));

  // A crystal: no bypass; PLLSRC is HSE and M is 8.
  auto f4 = operations(resolver, "CrystalF4", error);
  ASSERT_FALSE(f4.empty()) << error;
  EXPECT_FALSE(contains(f4, M(0x40023800, 0, 0x40000)));
  EXPECT_TRUE(contains(f4, M(0x40023800, 0, 0x10000)));
  EXPECT_TRUE(contains(f4, M(0x40023804, 0x0F437FFF, 0x07405408)));
}

TEST(ClockTree, TreeDataIsChecked) {
  Rigs rigs;
  rigs.add("Overlap", "STM32F4Discovery",
           "clockTree: [divider PllQ { divide: clockField { shift: 16 } }]");
  rigs.add("NarrowField", "NucleoG0B1RE",
           "clockTree: [divider PllR { divide: clockField { width: 2 } }]");
  rigs.add("ShortEncode", "STM32F4Discovery", R"(
    clockTree: [
        oscillator Extra { frequency: 1000000 },
        mux Sysclk { inputs: [Extra] }
    ])");
  rigs.add("UnknownClock", "STM32F4Discovery",
           "peripherals: [uart USART2 { clock: Pclk9 }]");
  rigs.add("TooFast", "STM32F4Discovery", R"(
    clockTree: [
        mux Sysclk { max: 200000000 },
        divider Hclk { max: 200000000 },
        regulator Vos { levels: [powerLevel Faster { value: 1 }] },
        divider Pclk1 { max: 50000000 },
        divider Pclk2 { max: 100000000 }
    ]
    clock: 200000000
    clockSettings: [clockSetting MainPll { multiplier: 400 }])");
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(rigs.path());

  auto expectError = [&](const std::string &name, const std::string &text) {
    std::string error;
    auto ops = operations(resolver, name, error);
    EXPECT_TRUE(ops.empty()) << name;
    EXPECT_NE(error.find(text), std::string::npos) << name << ": " << error;
  };
  expectError("Overlap",
              "PllP's divide and PllQ's divide share bits 0x30000 of "
              "0x40023804");
  expectError("NarrowField", "PllR's divide (2 bits at 0x4002100C bit 29) "
                             "can't hold the code 7 for 8");
  expectError("ShortEncode", "Sysclk's selectField has 3 codes in encode for "
                             "4 inputs");
  expectError("UnknownClock",
              "USART2's clock Pclk9 is not a node of clockTree");
  expectError("TooFast", "TooFast: Hclk runs at 200 MHz, faster than "
                         "setWaitStates allows (up to 168 MHz at vdd 3 V)");
}

namespace {

// A made-up chip, so the order checks are tested apart from any vendor's
// data: an RC oscillator, a crystal input, a PLL fed by it, a switch.
const char *kClockChip = R"(
import ClockTree
device ClockChip {
    overlays: CortexM4
    coreClock: Sysclk
    clockTree: [
        oscillator Rc { frequency: 8000000 },
        crystalInput Xt {
            enableBit: { register: 0x1000 bit: 0 }
            readyBit: { register: 0x1000 bit: 1 }
        },
        pll Pll {
            input: Xt
            multiplier: clockField { min: 2 max: 15 register: 0x1004 shift: 0 width: 4 }
            enableBit: { register: 0x1000 bit: 8 }
            readyBit: { register: 0x1000 bit: 9 }
        },
        mux Sysclk {
            inputs: [Rc, Xt, Pll]
            selectField: clockField { register: 0x1008 shift: 0 width: 2 encode: [0, 1, 2] }
            statusField: clockField { register: 0x1008 shift: 2 width: 2 }
        }
    ]
    clockSettings: [
        clockSetting Pll { multiplier: 4 },
        clockSetting Sysclk { select: Rc }
    ]
}
)";

const char *kWaitStates =
    "setWaitStates { clock: Sysclk upTo: [16000000, 32000000] field: "
    "clockField { register: 0x2000 shift: 0 width: 1 } }";

} // namespace

// What makes a sequence safe to run on any chip: every used node that needs
// starting or setting is started and set, nothing runs from a clock before
// it is set up, and wait states come before the clock goes up.
TEST(ClockTree, SequenceOrderIsChecked) {
  Rigs rigs;
  rigs.file("ClockChip", kClockChip);
  auto board = [&](const std::string &name, const std::string &select,
                   const std::string &steps) {
    rigs.add(name, "ClockChip",
             "clockTree: [crystalInput Xt { frequency: 8000000 }]\n"
             "clockSettings: [clockSetting Sysclk { select: " +
                 select + " }]\nclockSequence: [" + steps + "]");
  };
  const std::string start = "startClock { node: Xt }";
  const std::string pll = "configurePll { node: Pll }";
  const std::string select = "selectInput { node: Sysclk }";
  board("Good", "Pll", start + ", " + pll + ", " + kWaitStates + ", " + select);
  board("UnusedCrystal", "Rc", start + ", " + select);
  board("NoStart", "Xt", select);
  board("NoSelect", "Xt", start);
  board("NoPll", "Pll", start + ", " + select);
  board("LatePll", "Pll", start + ", " + select + ", " + pll);
  board("LateCrystal", "Pll", pll + ", " + start + ", " + select);
  board("LateWaitStates", "Pll",
        start + ", " + pll + ", " + select + ", " + kWaitStates);
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(rigs.path());

  std::string error;
  // 8 MHz crystal * 4 = 32 MHz: one wait state, then the switch to Pll.
  const std::vector<Op> good = {
      M(0x1000, 0, 0x1),       W(0x1000, 0x2, 0x2),
      M(0x1000, 0x100, 0),     W(0x1000, 0x200, 0),
      M(0x1004, 0xF, 0x4),
      M(0x1000, 0, 0x100),     W(0x1000, 0x200, 0x200),
      M(0x2000, 0x1, 0x1),     W(0x2000, 0x1, 0x1),
      M(0x1008, 0x3, 0x2),     W(0x1008, 0xC, 0x8)};
  EXPECT_EQ(operations(resolver, "Good", error), good) << error;
  // Running from Rc: the fitted crystal is never started.
  const std::vector<Op> rc = {M(0x1008, 0x3, 0x0), W(0x1008, 0xC, 0x0)};
  EXPECT_EQ(operations(resolver, "UnusedCrystal", error), rc) << error;

  auto expectError = [&](const std::string &name, const std::string &text) {
    std::string message;
    auto ops = operations(resolver, name, message);
    EXPECT_TRUE(ops.empty()) << name;
    EXPECT_NE(message.find(text), std::string::npos) << name << ": " << message;
  };
  expectError("NoStart", "Xt is used but no step starts it: add startClock "
                         "{ node: Xt } to clockSequence");
  expectError("NoSelect", "Sysclk is used but no step writes its setting: add "
                          "selectInput { node: Sysclk } to clockSequence");
  expectError("NoPll", "Pll is used but no step starts it: add configurePll "
                       "{ node: Pll } to clockSequence");
  expectError("LatePll", "selectInput Sysclk runs from Pll before "
                         "configurePll Pll sets it up; move it after");
  expectError("LateCrystal", "configurePll Pll runs from Xt before startClock "
                             "Xt sets it up; move it after");
  expectError("LateWaitStates",
              "setWaitStates Sysclk comes after selectInput Sysclk, which "
              "changes Sysclk; prepare for a clock before it goes up");
}

// pico-sdk starts the RP2 clocks; the sequence gives it the tree's settings.
TEST(ClockTree, PicoClocksGoToTheSdk) {
  Rigs rigs;
  // 12 MHz * 133 = 1596 MHz, / 6 / 2 = 133 MHz.
  rigs.add("FastPico", "RaspberryPiPico",
           "clockSettings: [clockSetting PllSys { multiplier: 133 }]");
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(rigs.path());
  auto definitions = [&](const std::string &name) {
    std::map<std::string, int64_t> out;
    auto tree = evaluate(resolver, name);
    EXPECT_TRUE(tree.ok) << tree.error;
    std::string error;
    auto hw = resolver.resolve("", name, &error);
    auto plan = planClockStart(*hw, tree);
    EXPECT_TRUE(plan.ok) << plan.error;
    EXPECT_TRUE(plan.operations.empty()) << name;
    for (const auto &d : plan.definitions) {
      out[d.name] = d.value;
    }
    return out;
  };
  const std::map<std::string, int64_t> pico = {
      {"XOSC_HZ", 12000000},          {"PLL_SYS_REFDIV", 1},
      {"PLL_SYS_VCO_FREQ_HZ", 1500000000}, {"PLL_SYS_POSTDIV1", 6},
      {"PLL_SYS_POSTDIV2", 2},        {"SYS_CLK_HZ", 125000000},
      {"PLL_USB_REFDIV", 1},          {"PLL_USB_VCO_FREQ_HZ", 1200000000},
      {"PLL_USB_POSTDIV1", 5},        {"PLL_USB_POSTDIV2", 5},
      {"USB_CLK_HZ", 48000000},
      {"SYS_CLK_VREG_VOLTAGE_AUTO_ADJUST", 1},
      {"SYS_CLK_VREG_VOLTAGE_MIN", 11}};
  EXPECT_EQ(definitions("RaspberryPiPico"), pico);
  auto pico2 = definitions("RaspberryPiPico2");
  EXPECT_EQ(pico2["SYS_CLK_HZ"], 150000000);
  EXPECT_EQ(pico2["PLL_SYS_POSTDIV1"], 5);
  auto fast = definitions("FastPico");
  EXPECT_EQ(fast["PLL_SYS_VCO_FREQ_HZ"], 1596000000);
  EXPECT_EQ(fast["SYS_CLK_HZ"], 133000000);
}

// The core clock all backends use comes from the tree; `clock` may only
// agree with it.
TEST(ClockTree, CoreClockComesFromTheTree) {
  Rigs rigs;
  rigs.add("WrongClock", "STM32F4Discovery", "clock: 100000000");
  rigs.add("RightClock", "STM32F4Discovery", "clock: 168000000");
  rigs.add("ProMini8", "ATmega328P",
           "clockTree: [crystalInput Xtal { frequency: 8000000 }]");
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(rigs.path());
  auto core = [&](const std::string &name) {
    std::string error;
    auto hw = resolver.resolve("", name, &error);
    EXPECT_TRUE(hw.has_value()) << error;
    return hw ? coreClock(*hw) : CoreClock{};
  };
  EXPECT_EQ(core("STM32F4Discovery").hz, 168000000);
  EXPECT_EQ(core("STM32F4Discovery").node, "Hclk");
  EXPECT_EQ(core("RightClock").hz, 168000000);
  auto wrong = core("WrongClock");
  EXPECT_FALSE(wrong.hz);
  EXPECT_NE(wrong.error.find("WrongClock: clock is 100 MHz but its clockTree "
                             "makes Hclk 168 MHz; set clock: 168000000, or "
                             "leave clock out"),
            std::string::npos)
      << wrong.error;
  // A board with another crystal needs nothing else: F_CPU follows it.
  EXPECT_EQ(core("ProMini8").hz, 8000000);
  EXPECT_EQ(core("ArduinoUno").hz, 16000000);
  // The bare chip has no crystal: no clock, and it says a board gives it.
  auto chip = core("ATmega328P");
  EXPECT_FALSE(chip.hz);
  EXPECT_TRUE(chip.needsBoard);
}

// What a chip may run at depends on what the board feeds it. Rails are
// named, so a device can depend on any of them.
TEST(ClockTree, SupplyVoltageLimitsTheClocks) {
  Rigs rigs;
  rigs.add("ProMini16", "ATmega328P", R"(
    supplies: { vdd: 3300 }
    clockTree: [crystalInput Xtal { frequency: 16000000 }])");
  rigs.add("ProMini8", "ATmega328P", R"(
    supplies: { vdd: 3300 }
    clockTree: [crystalInput Xtal { frequency: 8000000 }])");
  rigs.add("LowUno", "ArduinoUno", "supplies: { vdd: 1500 }");
  rigs.add("Disco2v5", "STM32F4Discovery", "supplies: { vdd: 2500 }");
  rigs.add("Disco1v9", "STM32F4Discovery", "supplies: { vdd: 1900 }");
  rigs.add("F7at2v5", "STM32F746GDiscovery", "supplies: { vdd: 2500 }");
  rigs.file("ClockChip", kClockChip);
  const std::string rated = R"(
    clockTree: [
        crystalInput Xt { frequency: 8000000 },
        mux Sysclk { ratings: [clockRating { supply: "vddcore" from: 1000 to: 1200 max: 16000000 }] }
    ]
    clockSettings: [clockSetting Sysclk { select: Pll }]
    clockSequence: [startClock { node: Xt }, configurePll { node: Pll }, selectInput { node: Sysclk }])";
  rigs.add("NoCoreRail", "ClockChip", rated);
  rigs.add("SlowCore", "ClockChip", rated + "\nsupplies: { vddcore: 1100 }");
  rigs.add("NoRatingFor", "ClockChip", rated + "\nsupplies: { vddcore: 900 }");
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(rigs.path());

  auto expectError = [&](const std::string &name, const std::string &text) {
    std::string error;
    auto ops = operations(resolver, name, error);
    EXPECT_TRUE(ops.empty()) << name;
    EXPECT_NE(error.find(text), std::string::npos) << name << ": " << error;
  };
  // The ATmega328P's speed grades: 10 MHz up to 4.5 V, 20 MHz above.
  expectError("ProMini16",
              "ProMini16: Clkpr is 16 MHz, above its max of 10 MHz at vdd 3.3 V");
  auto slow = evaluate(resolver, "ProMini8");
  EXPECT_TRUE(slow.ok) << slow.error;
  EXPECT_EQ(slow.coreHz, 8000000);
  EXPECT_EQ(evaluate(resolver, "ArduinoUno").coreHz, 16000000); // 5 V
  expectError("LowUno", "LowUno: vdd is 1.5 V, outside the 1.8 V to 5.5 V the "
                        "chip runs from (supplyLimits)");

  // STM32F4 wait states follow VDD (RM0090 table 10): 6 at 2.5 V, and at
  // 1.9 V the flash runs at most 160 MHz.
  std::string error;
  auto disco = operations(resolver, "Disco2v5", error);
  EXPECT_TRUE(contains(disco, M(0x40023C00, 0x707, 0x706))) << error;
  EXPECT_TRUE(contains(operations(resolver, "STM32F4Discovery", error),
                       M(0x40023C00, 0x707, 0x705)))
      << error; // the board's 3.0 V
  expectError("Disco1v9", "Hclk runs at 168 MHz, faster than setWaitStates "
                          "allows (up to 160 MHz at vdd 1.9 V)");
  // Only the F7's 2.7 to 3.6 V table is described so far.
  expectError("F7at2v5", "setWaitStates for Hclk has nothing for vdd 2.5 V "
                         "(it covers 2.7 V to 3.6 V)");

  // Any rail, by name.
  expectError("NoCoreRail", "Sysclk depends on the vddcore supply, but the "
                            "hardware gives none: supplies: { vddcore: <mV> }");
  expectError("SlowCore", "Sysclk is 32 MHz, above its max of 16 MHz at "
                          "vddcore 1.1 V");
  expectError("NoRatingFor", "Sysclk has nothing for vddcore 0.9 V (it covers "
                             "1 V to 1.2 V)");
}

namespace {

// A made-up chip whose peripherals need things from their clocks: USB 48
// MHz within 2500 ppm from the PLL, an I2C block that takes 2 to 4 MHz.
const char *kNeedChip = R"(
import ClockTree
import Peripheral
device NeedChip {
    overlays: CortexM4
    coreClock: Sysclk
    clockTree: [
        oscillator Rc { frequency: 8000000 accuracy: 10000 },
        crystalInput Xt { },
        externalClock Ext { min: 1000000 max: 50000000 },
        mux PllSource { inputs: [Rc, Xt] },
        pll Pll { input: PllSource multiplier: clockField { min: 2 max: 15 } },
        mux Sysclk { inputs: [Rc, Xt, Pll, Ext] },
        divider Bus { input: Sysclk divide: clockField { values: [1, 2, 4] } }
    ]
    clockSettings: [
        clockSetting PllSource { select: Xt },
        clockSetting Pll { multiplier: 6 },
        clockSetting Sysclk { select: Rc },
        clockSetting Bus { divide: 1 }
    ]
    peripherals: [
        usb Usb @ 0x3000 { ip: "made.usb.v1" clock: Pll clockNeeds: [clockNeed { frequency: 48000000 tolerance: 2500 why: "USB full speed" }] },
        i2c I2c @ 0x3100 { ip: "made.i2c.v1" clock: Bus clockNeeds: [clockNeed { min: 2000000 max: 4000000 }] },
        uart Uart @ 0x3200 { ip: "made.uart.v1" }
    ]
}
)";

PeripheralClock clockOf(const HardwareResolver &resolver,
                        const std::string &board,
                        const std::string &peripheral) {
  std::string error;
  auto hw = resolver.resolve("", board, &error);
  if (!hw) {
    PeripheralClock none;
    none.error = error;
    return none;
  }
  return peripheralClock(*hw, evaluateClockTree(*hw), peripheral);
}

bool mentions(const std::vector<std::string> &lines, const std::string &text) {
  return std::any_of(lines.begin(), lines.end(), [&](const std::string &l) {
    return l.find(text) != std::string::npos;
  });
}

} // namespace

// What a board says about its crystal: off means nothing is there; a string
// is the condition for it to be connected, and every clock that comes
// through it warns with that condition.
TEST(ClockTree, BoardsSayWhetherACrystalIsFitted) {
  Rigs rigs;
  rigs.file("NeedChip", kNeedChip);
  rigs.add("Jumpered", "NeedChip", R"(
    clockTree: [crystalInput Xt { frequency: 8000000 fitted: "J3 is closed" }])");
  rigs.add("JumperedCore", "Jumpered", R"(
    clockSettings: [clockSetting Sysclk { select: Pll }])");
  rigs.add("NoCrystal", "NeedChip", R"(
    clockTree: [crystalInput Xt { frequency: 8000000 fitted: off }]
    clockSettings: [clockSetting Sysclk { select: Pll }])");
  rigs.add("CrystalOnG0", "NucleoG0B1RE", R"(
    clockSettings: [
        clockSetting PllSource { select: Hse },
        clockSetting MainPll { multiplier: 16 }
    ])");
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(rigs.path());

  // The core runs from Rc: nothing to warn about, until a peripheral uses
  // the crystal.
  auto jumpered = evaluate(resolver, "Jumpered");
  ASSERT_TRUE(jumpered.ok) << jumpered.error;
  EXPECT_TRUE(jumpered.warnings.empty());
  EXPECT_EQ(jumpered.node("Xt")->condition, "J3 is closed");
  auto usb = clockOf(resolver, "Jumpered", "Usb");
  ASSERT_TRUE(usb.ok) << usb.error;
  EXPECT_TRUE(mentions(usb.warnings, "Xt is used, and this board has it only "
                                     "when J3 is closed"));

  auto core = evaluate(resolver, "JumperedCore");
  ASSERT_TRUE(core.ok) << core.error;
  EXPECT_EQ(core.coreHz, 48000000);
  EXPECT_TRUE(mentions(core.warnings, "JumperedCore: Xt is used"));

  auto none = evaluate(resolver, "NoCrystal");
  EXPECT_FALSE(none.ok);
  EXPECT_NE(none.error.find("Sysclk has no clock: Xt is not fitted on this "
                            "board (Xt { fitted: off })"),
            std::string::npos)
      << none.error;

  // NUCLEO-G0B1RE: the ST-LINK's MCO reaches HSE only through solder
  // bridges (UM2324 6.7.2). As shipped the clocks don't use it.
  EXPECT_TRUE(evaluate(resolver, "NucleoG0B1RE").warnings.empty());
  auto g0 = evaluate(resolver, "CrystalOnG0");
  ASSERT_TRUE(g0.ok) << g0.error;
  EXPECT_TRUE(mentions(g0.warnings, "SB17 is closed"));
  std::string error;
  auto hw = resolver.resolve("", "CrystalOnG0", &error);
  ASSERT_TRUE(hw.has_value()) << error;
  EXPECT_TRUE(mentions(coreClock(*hw).warnings, "SB17 is closed"));
}

// A peripheral's clockNeeds hold for the node its clock names, so a
// peripheral that can't work at the clocks a project chose is an error that
// names it.
TEST(ClockTree, PeripheralsGetTheClocksTheyNeed) {
  Rigs rigs;
  rigs.file("NeedChip", kNeedChip);
  auto board = [&](const std::string &name, int64_t crystal,
                   const std::string &more = "") {
    rigs.add(name, "NeedChip",
             "clockTree: [crystalInput Xt { frequency: " +
                 std::to_string(crystal) + " accuracy: 30 }]\n" + more);
  };
  board("Exact", 8000000, "clockSettings: [clockSetting Bus { divide: 4 }]");
  board("Close", 8001000);  // 48.006 MHz: 125 ppm off
  board("Far", 8100000);    // 48.6 MHz: 12500 ppm off
  board("SlowBus", 8000000, "clockSettings: [clockSetting Bus { divide: 4 }]");
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(rigs.path());

  auto usb = clockOf(resolver, "Exact", "Usb");
  ASSERT_TRUE(usb.ok) << usb.error;
  EXPECT_EQ(usb.node, "Pll");
  EXPECT_EQ(usb.hz, 48000000);
  EXPECT_TRUE(usb.warnings.empty());
  EXPECT_TRUE(clockOf(resolver, "Close", "Usb").ok);

  auto expectError = [&](const std::string &name, const std::string &p,
                         const std::string &text) {
    auto result = clockOf(resolver, name, p);
    EXPECT_FALSE(result.ok) << name << " " << p;
    EXPECT_NE(result.error.find(text), std::string::npos)
        << name << ": " << result.error;
  };
  expectError("Far", "Usb", "Far: Usb's clock Pll is 48600 kHz +/- 30 ppm, "
                            "but it needs 48 MHz within 2500 ppm (USB full "
                            "speed)");
  // Bus is Rc / 1 = 8 MHz; the block takes 2 to 4 MHz.
  expectError("Close", "I2c", "I2c's clock Bus is 8 MHz, above the 4 MHz it "
                              "can take (clockNeeds)");
  EXPECT_TRUE(clockOf(resolver, "SlowBus", "I2c").ok);
  expectError("Exact", "Uart", "Uart names no clock");
  expectError("Exact", "Spi9", "Spi9 is not a peripheral of the device");

  // STM32F4 I2C (stm32.i2c.v1) runs from 2 to 50 MHz (RM0090 I2C_CR2.FREQ).
  rigs.add("SlowApb", "STM32F4Discovery", R"(
    clockSettings: [
        clockSetting Sysclk { select: Hsi },
        clockSetting Hclk { divide: 2 },
        clockSetting Pclk1 { divide: 8 }
    ])");
  auto i2c = clockOf(resolver, "STM32F4Discovery", "I2C1");
  ASSERT_TRUE(i2c.ok) << i2c.error;
  EXPECT_EQ(i2c.hz, 42000000);
  expectError("SlowApb", "I2C1", "I2C1's clock Pclk1 is 1 MHz, below the 2 MHz "
                                 "it needs (RM0090 I2C_CR2.FREQ: 2 to 50 MHz)");
}

// How accurate a clock is comes from its source: a board's crystal or the
// chip's RC oscillator, carried through the PLL and the muxes. A frequency
// need counts it, so USB from an RC oscillator is caught, and a need that
// can't be checked because nobody gave the source's accuracy warns.
TEST(ClockTree, AccuracyComesFromTheSource) {
  Rigs rigs;
  rigs.file("NeedChip", kNeedChip);
  rigs.add("Crystal", "NeedChip",
           "clockTree: [crystalInput Xt { frequency: 8000000 accuracy: 30 }]");
  rigs.add("FromRc", "Crystal",
           "clockSettings: [clockSetting PllSource { select: Rc }]");
  rigs.add("Unknown", "NeedChip",
           "clockTree: [crystalInput Xt { frequency: 8000000 }]");
  rigs.add("FromPin", "NeedChip", R"(
    clockTree: [externalClock Ext { frequency: 24576000 accuracy: 50 }]
    clockSettings: [clockSetting Sysclk { select: Ext }])");
  rigs.add("NoPin", "NeedChip",
           "clockSettings: [clockSetting Sysclk { select: Ext }]");
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(rigs.path());

  auto crystal = evaluate(resolver, "Crystal");
  ASSERT_TRUE(crystal.ok) << crystal.error;
  EXPECT_EQ(crystal.node("Xt")->accuracyPpm, 30);
  EXPECT_EQ(crystal.node("Pll")->accuracyPpm, 30); // through the mux and PLL
  EXPECT_EQ(crystal.node("Bus")->accuracyPpm, 10000); // Sysclk selects Rc
  auto usb = clockOf(resolver, "Crystal", "Usb");
  EXPECT_TRUE(usb.ok) << usb.error;
  EXPECT_TRUE(usb.warnings.empty());

  auto rc = clockOf(resolver, "FromRc", "Usb");
  EXPECT_FALSE(rc.ok);
  EXPECT_NE(rc.error.find("Usb's clock Pll is 48 MHz +/- 10000 ppm, but it "
                          "needs 48 MHz within 2500 ppm"),
            std::string::npos)
      << rc.error;

  auto unknown = clockOf(resolver, "Unknown", "Usb");
  ASSERT_TRUE(unknown.ok) << unknown.error;
  EXPECT_TRUE(mentions(unknown.warnings,
                       "how accurate Pll is isn't known: give its source an "
                       "accuracy: in ppm"));

  // A clock a board drives on a pin, given like a crystal.
  auto pin = evaluate(resolver, "FromPin");
  ASSERT_TRUE(pin.ok) << pin.error;
  EXPECT_EQ(pin.coreHz, 24576000);
  EXPECT_EQ(pin.node("Sysclk")->accuracyPpm, 50);
  auto noPin = evaluate(resolver, "NoPin");
  EXPECT_FALSE(noPin.ok);
  EXPECT_TRUE(noPin.needsBoard);
  EXPECT_NE(noPin.error.find("clockTree: [externalClock Ext { frequency: "
                             "<Hz> }]"),
            std::string::npos)
      << noPin.error;
}

// A multiplier node multiplies its input, or passes it through while its
// when doesn't hold: STM32 APB timers run at twice the bus clock unless its
// prescaler is 1 (RM0090, RM0385, RM0444).
TEST(ClockTree, TimerClocksFollowTheBusPrescaler) {
  Rigs rigs;
  rigs.file("TwiceChip", R"(
import ClockTree
device TwiceChip {
    overlays: CortexM4
    coreClock: Bus
    clockTree: [
        oscillator Rc { frequency: 8000000 },
        divider Bus { input: Rc divide: clockField { values: [1, 2, 4] } },
        multiplier Timers { input: Bus factor: 2 when: { node: Bus notEqual: 1 } },
        multiplier Always { input: Bus factor: 3 }
    ]
    clockSettings: [clockSetting Bus { divide: 1 }]
}
)");
  rigs.add("BadWhen", "TwiceChip", R"(
    clockTree: [multiplier Bad { input: Bus factor: 2 when: { node: Rc notEqual: 1 } }])");
  rigs.add("Divided", "TwiceChip",
           "clockSettings: [clockSetting Bus { divide: 4 }]");
  rigs.add("SlowApb1", "STM32F4Discovery",
           "clockSettings: [clockSetting Pclk1 { divide: 1 } clockSetting "
           "Hclk { divide: 4 }]");
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(rigs.path());

  auto undivided = evaluate(resolver, "TwiceChip");
  ASSERT_TRUE(undivided.ok) << undivided.error;
  EXPECT_EQ(undivided.hz("Timers"), 8000000);
  EXPECT_EQ(undivided.hz("Always"), 24000000);
  auto divided = evaluate(resolver, "Divided");
  ASSERT_TRUE(divided.ok) << divided.error;
  EXPECT_EQ(divided.hz("Bus"), 2000000);
  EXPECT_EQ(divided.hz("Timers"), 4000000);
  EXPECT_EQ(divided.hz("Always"), 6000000);
  // A when names a divider.
  auto bad = evaluate(resolver, "BadWhen");
  EXPECT_FALSE(bad.ok);
  EXPECT_NE(bad.error.find("Bad's when names Rc; it takes a divider"),
            std::string::npos)
      << bad.error;

  // STM32F4DISCOVERY: APB1 / 4 = 42 MHz, its timers 84; APB2 / 2 = 84 MHz,
  // its timers 168.
  auto disco = evaluate(resolver, "STM32F4Discovery");
  ASSERT_TRUE(disco.ok) << disco.error;
  EXPECT_EQ(disco.hz("Apb1Timers"), 84000000);
  EXPECT_EQ(disco.hz("Apb2Timers"), 168000000);
  EXPECT_EQ(disco.node("Apb1Timers")->factors.at("factor"), 2);
  // APB1 undivided: its timers run at the bus clock.
  auto slow = evaluate(resolver, "SlowApb1");
  ASSERT_TRUE(slow.ok) << slow.error;
  EXPECT_EQ(slow.hz("Pclk1"), 42000000);
  EXPECT_EQ(slow.hz("Apb1Timers"), 42000000);
  EXPECT_EQ(slow.node("Apb1Timers")->factors.at("factor"), 1);
  auto tim2 = clockOf(resolver, "STM32F4Discovery", "TIM2");
  ASSERT_TRUE(tim2.ok) << tim2.error;
  EXPECT_EQ(tim2.node, "Apb1Timers");
  EXPECT_EQ(tim2.hz, 84000000);

  // G0: TIMPCLK is PCLK at /1 (64 MHz).
  auto g0 = evaluate(resolver, "NucleoG0B1RE");
  ASSERT_TRUE(g0.ok) << g0.error;
  EXPECT_EQ(g0.hz("Timpclk"), 64000000);
}

// A peripheral with its own clock mux (STM32G0 USARTxSEL) names it as its
// kernelClock: baud rates and needs use that clock, and the sequence writes
// the mux so the register matches the settings.
TEST(ClockTree, KernelClocksComeFromTheirMux) {
  Rigs rigs;
  rigs.add("ConsoleOnHsi", "NucleoG0B1RE",
           "clockSettings: [clockSetting Usart2Clock { select: Hsi16 }]");
  rigs.add("ConsoleOnLse", "NucleoG0B1RE",
           "clockSettings: [clockSetting Usart2Clock { select: Lse }]");
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(rigs.path());

  auto stock = clockOf(resolver, "NucleoG0B1RE", "USART2");
  ASSERT_TRUE(stock.ok) << stock.error;
  EXPECT_EQ(stock.node, "Usart2Clock");
  EXPECT_EQ(stock.hz, 64000000); // PCLK, the reset choice

  auto hsi = clockOf(resolver, "ConsoleOnHsi", "USART2");
  ASSERT_TRUE(hsi.ok) << hsi.error;
  EXPECT_EQ(hsi.hz, 16000000);
  std::string error;
  auto ops = operations(resolver, "ConsoleOnHsi", error);
  ASSERT_FALSE(ops.empty()) << error;
  // RCC_CCIPR USART2SEL (bits 3:2) = 10, HSI16.
  EXPECT_TRUE(contains(ops, M(0x40021054, 0x3F3F, 0x8)));
  auto stockOps = operations(resolver, "NucleoG0B1RE", error);
  EXPECT_TRUE(contains(stockOps, M(0x40021054, 0x3F3F, 0x0))) << error;

  // The board gives no LSE crystal.
  auto lse = clockOf(resolver, "ConsoleOnLse", "USART2");
  EXPECT_FALSE(lse.ok);
  EXPECT_NE(lse.error.find("USART2's clock Usart2Clock has no clock: Lse has "
                           "no frequency"),
            std::string::npos)
      << lse.error;
}

// A need that scales with how a peripheral is used: a uart's clock is at
// least 16 times its baud rate (8 on AVR's double speed, 3 on the G0's
// LPUART). It is checked where the build knows the baud rate.
TEST(ClockTree, UartsNeedAClockForTheirBaudRate) {
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  auto clock = [&](const std::string &board, const std::string &uart,
                   int64_t baud) {
    std::string error;
    auto hw = resolver.resolve("", board, &error);
    EXPECT_TRUE(hw.has_value()) << error;
    return peripheralClock(*hw, evaluateClockTree(*hw), uart,
                           {{"baud", baud}});
  };
  // STM32F4DISCOVERY's USART2 runs from APB1, 42 MHz.
  EXPECT_TRUE(clock("STM32F4Discovery", "USART2", 115200).ok);
  auto fast = clock("STM32F4Discovery", "USART2", 3000000);
  EXPECT_FALSE(fast.ok);
  EXPECT_NE(fast.error.find("USART2's clock Pclk1 is 42 MHz, below the 48 MHz "
                            "it needs for baud 3000000 (16 x baud) (RM0090 "
                            "USART: 16x oversampling)"),
            std::string::npos)
      << fast.error;
  // Without a baud rate the need is not checked.
  std::string error;
  auto hw = resolver.resolve("", "STM32F4Discovery", &error);
  ASSERT_TRUE(hw.has_value()) << error;
  EXPECT_TRUE(peripheralClock(*hw, evaluateClockTree(*hw), "USART2").ok);

  // The Uno's USART0 runs from the 16 MHz CPU clock: 2 Mbaud in double
  // speed, not 4.
  EXPECT_TRUE(clock("ArduinoUno", "Usart0", 2000000).ok);
  EXPECT_FALSE(clock("ArduinoUno", "Usart0", 4000000).ok);
  // Pico 2's UART0 runs from clk_peri, its kernel clock.
  auto pico = clock("RaspberryPiPico2", "UART0", 115200);
  ASSERT_TRUE(pico.ok) << pico.error;
  EXPECT_EQ(pico.node, "ClkPeri");
  EXPECT_EQ(pico.hz, 150000000);
}

namespace {

// A made-up chip with a regulator of two levels: Low runs SYSCLK up to 16
// MHz, High up to 64 MHz. High waits for the regulator after its value, and
// finishes once the PLL runs.
const char *kLevelChip = R"(
import ClockTree
device LevelChip {
    overlays: CortexM4
    coreClock: Sysclk
    clockTree: [
        oscillator Rc { frequency: 8000000 },
        pll Pll {
            input: Rc
            multiplier: clockField { min: 2 max: 15 register: 0x1004 shift: 0 width: 4 }
            enableBit: { register: 0x1000 bit: 8 }
            readyBit: { register: 0x1000 bit: 9 }
        },
        mux Sysclk {
            inputs: [Rc, Pll]
            selectField: clockField { register: 0x1008 shift: 0 width: 1 encode: [0, 1] }
            ratings: [clockRating { level: Low max: 16000000 }, clockRating { level: High max: 64000000 }]
        },
        regulator Core {
            selectField: clockField { register: 0x3000 shift: 4 width: 2 }
            levels: [
                powerLevel Low { value: 1 },
                powerLevel High {
                    value: 2
                    steps: [waitRegister { register: 0x3004 mask: 0x1 value: 0x1 }]
                    finish: [writeRegister { register: 0x3000 mask: 0x100 value: 0x100 }]
                }
            ]
        }
    ]
    clockSettings: [clockSetting Pll { multiplier: 4 }, clockSetting Sysclk { select: Pll }]
}
)";

// Its sequence. A board's clockSequence merges with its device's, so the
// device has none and each rig gives its own.
const char *kLevelSequence =
    "clockSequence: [setPowerLevel { node: Core }, configurePll { node: Pll "
    "}, finishPowerLevel { node: Core }, selectInput { node: Sysclk }]\n";

std::string levelOf(const HardwareResolver &resolver, const std::string &name,
                    const std::string &regulator) {
  auto tree = evaluate(resolver, name);
  EXPECT_TRUE(tree.ok) << name << ": " << tree.error;
  const ClockNode *n = tree.node(regulator);
  return n ? n->selected : std::string();
}

} // namespace

// The build picks the lowest power level whose ratings hold for every clock,
// enters it before the clocks it limits change, and finishes it where the
// sequence says.
TEST(ClockTree, PowerLevelsComeFromTheClocks) {
  Rigs rigs;
  rigs.file("LevelChip", kLevelChip);
  const std::string seq = kLevelSequence;
  rigs.add("LevelGood", "LevelChip", seq);
  rigs.add("SlowLevel", "LevelChip",
           seq + "clockSettings: [clockSetting Sysclk { select: Rc }]");
  rigs.add("ForcedLevel", "LevelChip",
           seq + "clockSettings: [clockSetting Sysclk { select: Rc }, "
                 "clockSetting Core { level: High }]");
  rigs.add("TooFastLevel", "LevelChip",
           seq + "clockSettings: [clockSetting Pll { multiplier: 10 }]");
  rigs.add("ForcedLow", "LevelChip",
           seq + "clockSettings: [clockSetting Core { level: Low }]");
  rigs.add("NoSuchLevel", "LevelChip",
           seq + "clockSettings: [clockSetting Core { level: Turbo }]");
  rigs.add("BadRatingLevel", "LevelChip",
           seq + "clockTree: [mux Sysclk { ratings: [clockRating { level: "
                 "Turbo max: 1 }] }]");
  rigs.add("LateLevel", "LevelChip",
           "clockSequence: [configurePll { node: Pll }, selectInput { node: "
           "Sysclk }, setPowerLevel { node: Core }, finishPowerLevel { node: "
           "Core }]");
  rigs.add("NoLevel", "LevelChip",
           "clockSequence: [configurePll { node: Pll }, selectInput { node: "
           "Sysclk }]");
  rigs.add("NoFinish", "LevelChip",
           "clockSequence: [setPowerLevel { node: Core }, configurePll { "
           "node: Pll }, selectInput { node: Sysclk }]");
  rigs.add("FinishFirst", "LevelChip",
           "clockSequence: [finishPowerLevel { node: Core }, setPowerLevel { "
           "node: Core }, configurePll { node: Pll }, selectInput { node: "
           "Sysclk }]");
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(rigs.path());
  std::string error;

  // 8 MHz * 4 = 32 MHz: High. Its value, its wait, the PLL, its finish, the
  // switch.
  EXPECT_EQ(levelOf(resolver, "LevelGood", "Core"), "High");
  const std::vector<Op> high = {
      M(0x3000, 0x30, 0x20),   W(0x3004, 0x1, 0x1),
      M(0x1000, 0x100, 0),     W(0x1000, 0x200, 0),
      M(0x1004, 0xF, 0x4),
      M(0x1000, 0, 0x100),     W(0x1000, 0x200, 0x200),
      M(0x3000, 0x100, 0x100),
      M(0x1008, 0x1, 0x1)};
  EXPECT_EQ(operations(resolver, "LevelGood", error), high) << error;
  // 8 MHz from Rc: Low, which has no steps; the unused PLL is not started.
  EXPECT_EQ(levelOf(resolver, "SlowLevel", "Core"), "Low");
  const std::vector<Op> low = {M(0x3000, 0x30, 0x10), M(0x1008, 0x1, 0)};
  EXPECT_EQ(operations(resolver, "SlowLevel", error), low) << error;
  // A clockSetting picks a level that isn't the lowest.
  EXPECT_EQ(levelOf(resolver, "ForcedLevel", "Core"), "High");

  auto expectError = [&](const std::string &name, const std::string &text) {
    std::string message;
    auto ops = operations(resolver, name, message);
    EXPECT_TRUE(ops.empty()) << name;
    EXPECT_NE(message.find(text), std::string::npos) << name << ": " << message;
  };
  expectError("TooFastLevel",
              "TooFastLevel: no power level of Core runs these clocks (Low: "
              "Sysclk is 80 MHz, above its max of 16 MHz at Low; High: "
              "Sysclk is 80 MHz, above its max of 64 MHz at High)");
  expectError("ForcedLow", "clockSetting Core { level: Low } can't run these "
                           "clocks (Low: Sysclk is 32 MHz, above its max of "
                           "16 MHz at Low)");
  expectError("NoSuchLevel", "clockSetting Core names the level Turbo, which "
                             "Core doesn't have (Low, High)");
  expectError("BadRatingLevel", "Sysclk's clockRating names the power level "
                                "Turbo, which no regulator of clockTree has");
  expectError("LateLevel", "setPowerLevel Core comes after selectInput "
                           "Sysclk, which changes Sysclk; enter the power "
                           "level before the clocks it limits change");
  expectError("NoLevel", "Core has power levels but no step enters one: add "
                         "setPowerLevel { node: Core } to clockSequence");
  expectError("NoFinish", "Core's level High has finish steps but no step "
                          "takes them: add finishPowerLevel { node: Core } "
                          "to clockSequence");
  expectError("FinishFirst", "finishPowerLevel Core comes before "
                             "setPowerLevel Core; move it after");
}

// STM32 voltage scaling, write for write against the reference manuals.
TEST(ClockTree, Stm32PowerLevels) {
  Rigs rigs;
  // F7: 16 MHz / 16 * 336 / 2 = 168 MHz; * 288 = 144 MHz.
  rigs.add("F7at168", "STM32F746GDiscovery",
           "clockSettings: [clockSetting MainPll { multiplier: 336 }]");
  rigs.add("F7at144", "STM32F746GDiscovery",
           "clockSettings: [clockSetting MainPll { multiplier: 288 }]");
  rigs.add("F7at1v9", "STM32F746GDiscovery", "supplies: { vdd: 1900 }");
  rigs.add("F7Scale1", "STM32F746GDiscovery",
           "clockSettings: [clockSetting Vos { level: Scale1 }]");
  rigs.add("F4at144", "STM32F4Discovery",
           "clockSettings: [clockSetting MainPll { multiplier: 288 }]");
  // G0 from HSI16 with the PLL off: range 2.
  rigs.add("G0at16", "NucleoG0B1RE",
           "clockSettings: [clockSetting Sysclk { select: Hsisys }, "
           "clockSetting MainPll { enable: off }]");
  // With the PLL on but unused, its 64 MHz R output rules range 2 out.
  rigs.add("G0PllOn", "NucleoG0B1RE",
           "clockSettings: [clockSetting Sysclk { select: Hsisys }]");
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(rigs.path());
  std::string error;

  EXPECT_EQ(levelOf(resolver, "STM32F746GDiscovery", "Vos"), "OverDrive");
  EXPECT_EQ(levelOf(resolver, "F7at168", "Vos"), "Scale2");
  EXPECT_EQ(levelOf(resolver, "F7at144", "Vos"), "Scale3");
  EXPECT_EQ(levelOf(resolver, "STM32F4Discovery", "Vos"), "Scale1");
  EXPECT_EQ(levelOf(resolver, "F4at144", "Vos"), "Scale2");
  EXPECT_EQ(levelOf(resolver, "NucleoG0B1RE", "Vos"), "Range1");
  EXPECT_EQ(levelOf(resolver, "G0at16", "Vos"), "Range2");
  EXPECT_EQ(levelOf(resolver, "G0PllOn", "Vos"), "Range1");

  // F7 at 168 MHz (RM0385 5.3): PWR's clock, VOS scale 2 (0x8000) while the
  // PLL is off, the PLL (N 336, Q 9), no over-drive, 5 wait states, the
  // prescalers, the switch.
  const std::vector<Op> f7at168 = {
      M(0x40023840, 0, 0x10000000),  W(0x40023840, 0x10000000, 0x10000000),
      M(0x40007000, 0xC000, 0x8000),
      M(0x40023800, 0x01000000, 0),  W(0x40023800, 0x02000000, 0),
      M(0x40023804, 0x0F437FFF, 0x09005410),
      M(0x40023800, 0, 0x01000000),  W(0x40023800, 0x02000000, 0x02000000),
      M(0x40023C00, 0x30F, 0x305),   W(0x40023C00, 0xF, 0x5),
      M(0x40023808, 0xFCF0, 0x9400),
      M(0x40023808, 0x3, 0x2),       W(0x40023808, 0xC, 0x8)};
  EXPECT_EQ(operations(resolver, "F7at168", error), f7at168) << error;
  // At 144 MHz, scale 3 (0x4000), 4 wait states.
  auto f7at144 = operations(resolver, "F7at144", error);
  EXPECT_TRUE(contains(f7at144, M(0x40007000, 0xC000, 0x4000))) << error;
  EXPECT_TRUE(contains(f7at144, M(0x40023C00, 0x30F, 0x304)));
  EXPECT_FALSE(contains(f7at144, M(0x40007000, 0x10000, 0x10000)));
  // F4 at 144 MHz: scale 2 (VOS 0).
  auto f4at144 = operations(resolver, "F4at144", error);
  EXPECT_TRUE(contains(f4at144, M(0x40007000, 0x4000, 0))) << error;

  // G0 at 16 MHz in range 2 (RM0444 4.1.4: wait states, then VOS 10): one
  // wait state (range 2: 0 up to 8 MHz), no PLL, SYSCLK from HSISYS.
  const std::vector<Op> g0at16 = {
      M(0x4002103C, 0, 0x10000000),  W(0x4002103C, 0x10000000, 0x10000000),
      M(0x40022000, 0x307, 0x301),   W(0x40022000, 0x7, 0x1),
      M(0x40007000, 0x600, 0x400),
      M(0x40021000, 0x3800, 0),
      M(0x40021008, 0x7F00, 0),
      M(0x40021008, 0x7, 0x0),       W(0x40021008, 0x38, 0x0),
      M(0x40021054, 0x3F3F, 0)};
  EXPECT_EQ(operations(resolver, "G0at16", error), g0at16) << error;

  auto expectError = [&](const std::string &name, const std::string &text) {
    std::string message;
    auto ops = operations(resolver, name, message);
    EXPECT_TRUE(ops.empty()) << name;
    EXPECT_NE(message.find(text), std::string::npos) << name << ": " << message;
  };
  // Over-drive needs VDD of 2.1 V or more (RM0385 3.3.2).
  expectError("F7at1v9", "OverDrive: Hclk at OverDrive has nothing for vdd "
                         "1.9 V (it covers 2.1 V and up)");
  expectError("F7Scale1", "clockSetting Vos { level: Scale1 } can't run these "
                          "clocks (Scale1: Hclk is 216 MHz, above its max of "
                          "180 MHz at Scale1)");
}

// pico-sdk sets the RP2040's core voltage from the level the clocks need.
TEST(ClockTree, Rp2CoreVoltageGoesToTheSdk) {
  Rigs rigs;
  // 12 MHz * 100 = 1200 MHz, / 6 / 1 = 200 MHz, as pico-sdk's 200 MHz
  // settings.
  rigs.add("Pico200", "RaspberryPiPico",
           "clockSettings: [clockSetting PllSys { multiplier: 100 }, "
           "clockSetting PllSysPostDiv1 { divide: 6 }, clockSetting PllSysOut "
           "{ divide: 1 }]");
  // 12 MHz * 125 = 1500 MHz / 5 / 1 = 300 MHz: faster than any level.
  rigs.add("Pico300", "RaspberryPiPico",
           "clockSettings: [clockSetting PllSysPostDiv1 { divide: 5 }, "
           "clockSetting PllSysOut { divide: 1 }]");
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(rigs.path());
  auto definitions = [&](const std::string &name) {
    std::map<std::string, int64_t> out;
    auto tree = evaluate(resolver, name);
    EXPECT_TRUE(tree.ok) << tree.error;
    std::string error;
    auto hw = resolver.resolve("", name, &error);
    auto plan = planClockStart(*hw, tree);
    EXPECT_TRUE(plan.ok) << plan.error;
    for (const auto &d : plan.definitions) {
      out[d.name] = d.value;
    }
    return out;
  };
  EXPECT_EQ(levelOf(resolver, "RaspberryPiPico", "Vreg"), "V110");
  EXPECT_EQ(levelOf(resolver, "Pico200", "Vreg"), "V115");
  auto fast = definitions("Pico200");
  EXPECT_EQ(fast["SYS_CLK_HZ"], 200000000);
  EXPECT_EQ(fast["SYS_CLK_VREG_VOLTAGE_MIN"], 12); // VREG_VOLTAGE_1_15
  EXPECT_EQ(fast["SYS_CLK_VREG_VOLTAGE_AUTO_ADJUST"], 1);
  EXPECT_EQ(definitions("RaspberryPiPico2")["SYS_CLK_VREG_VOLTAGE_MIN"], 11);
  auto tooFast = evaluate(resolver, "Pico300");
  EXPECT_FALSE(tooFast.ok);
  EXPECT_NE(tooFast.error.find("ClkSys is 300 MHz, above its max of 200 MHz"),
            std::string::npos)
      << tooFast.error;
}

namespace {

// A made-up chip for the steps beyond writes and waits: a crystal with an
// enable bit but no ready bit (it needs a delay), and a core divider in a
// protected register (it needs a timed write).
const char *kStepChip = R"(
import ClockTree
device StepChip {
    overlays: CortexM4
    coreClock: Core
    clockTree: [
        oscillator Rc { frequency: 8000000 },
        crystalInput Xt { enableBit: { register: 0x1000 bit: 0 } },
        mux Sysclk {
            inputs: [Rc, Xt]
            selectField: clockField { register: 0x1008 shift: 0 width: 1 encode: [0, 1] }
        },
        divider Core {
            input: Sysclk
            max: 16000000
            divide: clockField { values: [1, 2, 4] encode: [0, 1, 2] register: 0x1010 shift: 0 width: 2 }
        }
    ]
    clockSettings: [
        clockSetting Sysclk { select: Rc },
        clockSetting Core { divide: 2 }
    ]
}
)";

} // namespace

// timedWrite (a protected register), delay (an oscillator without a ready
// bit) and callDriver (the framework's code), and how the order checks see
// them.
TEST(ClockTree, StepsBeyondWritesAndWaits) {
  Rigs rigs;
  rigs.file("StepChip", kStepChip);
  auto board = [&](const std::string &name, const std::string &select,
                   const std::string &steps) {
    rigs.add(name, "StepChip",
             "clockTree: [crystalInput Xt { frequency: 8000000 }]\n"
             "clockSettings: [clockSetting Sysclk { select: " +
                 select + " }]\nclockSequence: [" + steps + "]");
  };
  const std::string timed = "timedWrite { nodes: [Core] unlock: 0x80 within: 4 }";
  const std::string select = "selectInput { node: Sysclk }";
  const std::string driver =
      "callDriver { function: \"start_xt\" nodes: [Xt] }";
  board("Timed", "Rc", timed + ", " + select);
  board("Delayed", "Xt",
        "startClock { node: Xt }, delay { us: 1000 }, " + timed + ", " + select);
  board("Cycles", "Rc", "delay { cycles: 250 }, " + timed + ", " + select);
  board("Driver", "Xt", driver + ", " + timed + ", " + select);
  board("LateDriver", "Xt", timed + ", " + select + ", " + driver);
  board("WrongRegister", "Rc",
        "timedWrite { register: 0x2000 nodes: [Core] unlock: 0x80 within: 4 }, " +
            select);
  board("BothDelays", "Rc", "delay { cycles: 5 us: 5 }, " + timed + ", " + select);
  board("BadFunction", "Rc",
        "callDriver { function: \"start xt\" }, " + timed + ", " + select);
  board("NoWindow", "Rc",
        "timedWrite { nodes: [Core] unlock: 0x80 within: 0 }, " + select);
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(rigs.path());

  std::string error;
  // Core / 2: CLKPS-like code 1 after the unlock, as whole-register writes.
  EXPECT_EQ(operations(resolver, "Timed", error),
            (std::vector<Op>{T(0x1010, 0x80, 0x1), M(0x1008, 0x1, 0x0)}))
      << error;
  // 1000 us counted at Core's max of 16 MHz, never less than asked.
  EXPECT_EQ(operations(resolver, "Delayed", error),
            (std::vector<Op>{M(0x1000, 0, 0x1), D(16000), T(0x1010, 0x80, 0x1),
                             M(0x1008, 0x1, 0x1)}))
      << error;
  EXPECT_EQ(operations(resolver, "Cycles", error),
            (std::vector<Op>{D(250), T(0x1010, 0x80, 0x1), M(0x1008, 0x1, 0x0)}))
      << error;
  // The driver starts Xt, so no startClock is needed for it.
  EXPECT_EQ(operations(resolver, "Driver", error),
            (std::vector<Op>{C(), T(0x1010, 0x80, 0x1), M(0x1008, 0x1, 0x1)}))
      << error;

  auto expectError = [&](const std::string &name, const std::string &text) {
    std::string message;
    auto ops = operations(resolver, name, message);
    EXPECT_TRUE(ops.empty()) << name;
    EXPECT_NE(message.find(text), std::string::npos) << name << ": " << message;
  };
  expectError("LateDriver", "selectInput Sysclk runs from Xt before "
                            "callDriver start_xt sets it up; move it after");
  expectError("WrongRegister",
              "timedWrite writes 0x2000, but Core's field is at 0x1010");
  expectError("BothDelays", "delay needs cycles: or us:, not both");
  expectError("BadFunction", "callDriver needs function: the name of a C "
                             "function, not 'start xt'");
  expectError("NoWindow", "timedWrite needs within:");
}

// The AVR prescaler is written at start-up, so a project's Clkpr setting
// takes effect, whatever CKDIV8 left in CLKPR.
TEST(ClockTree, AvrPrescalerIsWrittenAtStartUp) {
  Rigs rigs;
  rigs.add("SlowUno", "ArduinoUno",
           "clockSettings: [clockSetting Clkpr { divide: 8 }]");
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(rigs.path());
  std::string error;
  EXPECT_EQ(operations(resolver, "ArduinoUno", error),
            (std::vector<Op>{T(0x61, 0x80, 0x0)}))
      << error;
  EXPECT_EQ(operations(resolver, "ArduinoMega2560", error),
            (std::vector<Op>{T(0x61, 0x80, 0x0)}))
      << error;
  EXPECT_EQ(operations(resolver, "SlowUno", error),
            (std::vector<Op>{T(0x61, 0x80, 0x3)}))
      << error;
  EXPECT_EQ(evaluate(resolver, "SlowUno").coreHz, 2000000);
}

// The CKSEL fuses are read and checked against the settings, never
// written: each code picks an input, and a crystal mode a frequency range.
TEST(ClockTree, AvrFusesAreChecked) {
  Rigs rigs;
  rigs.add("RcUno", "ArduinoUno",
           "clockSettings: [clockSetting SystemClock { select: Rc8 }]");
  rigs.add("ClockedUno", "ArduinoUno",
           "clockTree: [crystalInput Xtal { bypass: on }]");
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(rigs.path());
  std::string error;
  auto check = [&](const std::string &name, uint8_t lfuse) {
    auto hw = resolver.resolve("", name, &error);
    EXPECT_TRUE(hw.has_value()) << error;
    if (!hw) {
      return std::string("no hardware");
    }
    const auto fuses = clockFuses(*hw);
    EXPECT_EQ(fuses.size(), 1u) << name;
    if (fuses.size() != 1) {
      return std::string("no fuse");
    }
    EXPECT_EQ(fuses[0].fuse, "lfuse");
    EXPECT_EQ(fuses[0].mux, "SystemClock");
    return checkClockFuse(*hw, evaluateClockTree(*hw), fuses[0], lfuse);
  };

  // An Uno as shipped: 0xFF, the low-power crystal oscillator for 8 to 16
  // MHz. The full-swing oscillator (0xF7) suits its 16 MHz crystal too.
  EXPECT_EQ(check("ArduinoUno", 0xFF), "");
  EXPECT_EQ(check("ArduinoUno", 0xF7), "");
  EXPECT_EQ(check("ArduinoMega2560", 0xFF), "");
  // CKDIV8 (bit 7) doesn't matter: the start-up writes CLKPR.
  EXPECT_EQ(check("ArduinoUno", 0x7F), "");
  EXPECT_EQ(check("RcUno", 0xE2), "");

  auto expectError = [&](const std::string &name, uint8_t lfuse,
                         const std::string &text) {
    const std::string message = check(name, lfuse);
    EXPECT_NE(message.find(text), std::string::npos)
        << name << " " << int(lfuse) << ": " << message;
    EXPECT_NE(message.find("never writes fuses"), std::string::npos) << message;
  };
  expectError("ArduinoUno", 0xE2,
              "ArduinoUno: the chip's lfuse is 0xE2, so CKSEL is 0x2, which "
              "runs SystemClock from Rc8 (calibrated internal RC oscillator), "
              "but the clock settings run it from Xtal");
  expectError("ArduinoUno", 0xE2,
              "or set clockSetting SystemClock { select: Rc8 }");
  expectError("RcUno", 0xFF, "runs SystemClock from Xtal (low-power crystal "
                             "oscillator, 8 to 16 MHz), but the clock settings "
                             "run it from Rc8");
  expectError("ArduinoUno", 0xFD,
              "which is for Xtal (low-power crystal oscillator, 3 to 8 MHz) "
              "from 3 MHz to 8 MHz, but Xtal runs at 16 MHz");
  expectError("ArduinoUno", 0xF0,
              "which is for Xtal (external clock), but Xtal has a crystal "
              "(bypass: off)");
  expectError("ClockedUno", 0xFF, "but Xtal takes a clock signal (bypass: on)");
  expectError("ArduinoUno", 0xF1,
              "CKSEL is 0x1, which runs SystemClock from nothing its clock "
              "tree describes");
  EXPECT_EQ(check("ClockedUno", 0xF0), "");
}

namespace {

// A made-up chip for the solver: an RC oscillator and an optional crystal
// into a PLL, a PLL output divider, a system mux and a core divider, and a
// regulator whose Low level limits the VCO and the core. Its defaults make
// 24 MHz: Rc / 2 * 12 = a 48 MHz VCO, / 2.
const char *kSolverChip = R"(
import ClockTree
device SolverChip {
    overlays: CortexM4
    coreClock: Core
    clockTree: [
        oscillator Rc { frequency: 8000000 accuracy: 20000 },
        crystalInput Xt { enableBit: { register: 0x1000 bit: 0 } },
        mux PllIn {
            inputs: [Rc, Xt]
            selectField: clockField { register: 0x1004 shift: 0 width: 1 encode: [0, 1] }
        },
        pll Pll {
            input: PllIn
            refDivider: clockField { min: 1 max: 4 register: 0x1004 shift: 4 width: 3 }
            multiplier: clockField { min: 4 max: 16 register: 0x1004 shift: 8 width: 5 }
            vcoIn: { min: 2000000 max: 8000000 }
            vcoOut: { min: 32000000 max: 128000000 }
            ratings: [clockRating { level: Low max: 64000000 }]
            enableBit: { register: 0x1000 bit: 4 }
        },
        divider PllOut {
            input: Pll
            divide: clockField { values: [1, 2, 4, 8] encode: [0, 1, 2, 3] register: 0x1004 shift: 16 width: 2 }
        },
        mux Sysclk {
            inputs: [Rc, PllOut]
            selectField: clockField { register: 0x1008 shift: 0 width: 1 encode: [0, 1] }
        },
        divider Core {
            input: Sysclk
            max: 48000000
            ratings: [clockRating { level: Low max: 24000000 }]
            divide: clockField { values: [1, 2] encode: [0, 1] register: 0x1008 shift: 4 width: 1 }
        },
        regulator Vreg {
            selectField: clockField { register: 0x100C shift: 0 width: 1 }
            levels: [powerLevel Low { value: 0 }, powerLevel High { value: 1 }]
        }
    ]
    clockSettings: [
        clockSetting PllIn { select: Rc },
        clockSetting Pll { refDivider: 2 multiplier: 12 },
        clockSetting PllOut { divide: 2 },
        clockSetting Sysclk { select: PllOut },
        clockSetting Core { divide: 1 }
    ]
}
)";

int64_t factorOf(const ClockTreeResult &tree, const std::string &node,
                 const std::string &key) {
  const ClockNode *n = tree.node(node);
  if (!n) {
    return -1;
  }
  auto it = n->factors.find(key);
  return it == n->factors.end() ? -1 : it->second;
}

} // namespace

// The solver on a made-up chip: what it ranks first, what the project fixes,
// and what it can't meet.
TEST(ClockTree, SolverMeetsRequests) {
  Rigs rigs;
  rigs.file("SolverChip", kSolverChip);
  auto rig = [&](const std::string &name, const std::string &requests,
                 const std::string &more = "") {
    rigs.add(name, "SolverChip",
             "clockRequests: [" + requests + "]\n" + more);
  };
  rig("Fastest", "clockRequest { node: Core frequency: ClockTree::FastestFrequency }");
  rig("Quarter", "clockRequest { node: Core frequency: 24000000 }");
  rig("Fixed", "clockRequest { node: Core frequency: ClockTree::FastestFrequency }",
      "clockSettings: [clockSetting Pll { refDivider: 2 }]");
  rig("Unmeetable", "clockRequest { node: Core frequency: 23000000 }");
  rig("Accurate",
      "clockRequest { node: Core frequency: 24000000 tolerance: 10000 }",
      "clockTree: [crystalInput Xt { frequency: 12000000 }]");
  rig("Inaccurate",
      "clockRequest { node: Core frequency: 24000000 tolerance: 10000 }",
      "clockTree: [crystalInput Xt { frequency: 12000000 }]\n"
      "clockSettings: [clockSetting PllIn { select: Rc }]");
  rig("Nowhere", "clockRequest { node: Vreg frequency: ClockTree::FastestFrequency }");
  rig("NoFrequency", "clockRequest { node: Core }");
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(rigs.path());

  // As fast as Core's 48 MHz max allows. The 8 MHz phase-detector input
  // (refDivider 1) has the least jitter; of the ways to make 48 MHz from it,
  // the one that changes the fewest settings. Core above 24 MHz needs High.
  // Xt is needed by nothing, so it is turned off.
  auto fastest = evaluate(resolver, "Fastest");
  ASSERT_TRUE(fastest.ok) << fastest.error;
  EXPECT_TRUE(fastest.solved);
  EXPECT_EQ(fastest.coreHz, 48000000);
  EXPECT_EQ(fastest.node("Pll")->referenceHz, 8000000);
  EXPECT_EQ(factorOf(fastest, "Pll", "multiplier"), 12);
  EXPECT_EQ(factorOf(fastest, "PllOut", "divide"), 2);
  EXPECT_EQ(fastest.node("Vreg")->selected, "High");
  EXPECT_FALSE(fastest.hz("Xt").has_value());
  EXPECT_EQ(clockSettingsText(fastest),
            "clockSettings: [\n"
            "    clockSetting Xt { enable: off },\n"
            "    clockSetting PllIn { select: Rc },\n"
            "    clockSetting Pll { refDivider: 1 multiplier: 12 },\n"
            "    clockSetting PllOut { divide: 2 },\n"
            "    clockSetting Sysclk { select: PllOut },\n"
            "    clockSetting Core { divide: 1 }\n"
            "]");

  // 24 MHz: again from an 8 MHz input, and of those, a 48 MHz VCO, which
  // the Low level runs; a 96 MHz one would need High.
  auto quarter = evaluate(resolver, "Quarter");
  ASSERT_TRUE(quarter.ok) << quarter.error;
  EXPECT_EQ(quarter.coreHz, 24000000);
  EXPECT_EQ(quarter.node("Pll")->referenceHz, 8000000);
  EXPECT_EQ(quarter.hz("Pll"), 48000000);
  EXPECT_EQ(quarter.node("Vreg")->selected, "Low");

  // The rig's refDivider stays: 4 MHz in, so a 48 MHz VCO, undivided.
  auto fixed = evaluate(resolver, "Fixed");
  ASSERT_TRUE(fixed.ok) << fixed.error;
  EXPECT_EQ(fixed.coreHz, 48000000);
  EXPECT_EQ(factorOf(fixed, "Pll", "refDivider"), 2);
  EXPECT_EQ(factorOf(fixed, "Pll", "multiplier"), 12);
  EXPECT_EQ(factorOf(fixed, "PllOut", "divide"), 1);

  // 23 MHz is prime, and no factors within the limits make it.
  auto unmeetable = evaluate(resolver, "Unmeetable");
  EXPECT_FALSE(unmeetable.ok);
  EXPECT_NE(unmeetable.error.find("Unmeetable: no clock settings meet the clock "
                                  "requests. The closest: Core is "),
            std::string::npos)
      << unmeetable.error;
  EXPECT_NE(unmeetable.error.find("but clockRequest Core asks for 23 MHz "
                                  "exactly, with clockSetting"),
            std::string::npos)
      << unmeetable.error;

  // Rc's 20000 ppm is too loose for 10000 ppm, so the crystal feeds the
  // PLL: 12 MHz / 2 * 8 = 48 MHz, / 2.
  auto accurate = evaluate(resolver, "Accurate");
  ASSERT_TRUE(accurate.ok) << accurate.error;
  EXPECT_EQ(accurate.node("PllIn")->selected, "Xt");
  EXPECT_EQ(accurate.coreHz, 24000000);
  EXPECT_EQ(accurate.node("Pll")->referenceHz, 6000000);

  // ... unless the rig keeps Rc.
  auto inaccurate = evaluate(resolver, "Inaccurate");
  EXPECT_FALSE(inaccurate.ok);
  EXPECT_NE(inaccurate.error.find("Core is 24 MHz +/- 20000 ppm, but "
                                  "clockRequest Core asks for 24 MHz within "
                                  "10000 ppm"),
            std::string::npos)
      << inaccurate.error;
  EXPECT_NE(inaccurate.error.find("Inaccurate gives PllIn select, which stay "
                                  "as they are"),
            std::string::npos)
      << inaccurate.error;

  auto nowhere = evaluate(resolver, "Nowhere");
  EXPECT_NE(nowhere.error.find("clockRequest Vreg names a regulator, which "
                               "has no clock"),
            std::string::npos)
      << nowhere.error;
  auto noFrequency = evaluate(resolver, "NoFrequency");
  EXPECT_NE(noFrequency.error.find("clockRequest Core needs frequency: <Hz>, "
                                   "or frequency: "
                                   "ClockTree::FastestFrequency"),
            std::string::npos)
      << noFrequency.error;

  // The chosen settings, written into a rig in place of the requests, make
  // the same clocks.
  rigs.add("Pasted", "SolverChip", clockSettingsText(fastest));
  auto pasted = evaluate(resolver, "Pasted");
  ASSERT_TRUE(pasted.ok) << pasted.error;
  EXPECT_FALSE(pasted.solved);
  EXPECT_EQ(pasted.coreHz, 48000000);
  EXPECT_EQ(pasted.node("Pll")->referenceHz, 8000000);
  EXPECT_EQ(pasted.node("Vreg")->selected, "High");
}

// STM32F4: the core as fast as it goes, with USB's 48 MHz. HSI's 8% is too
// loose for USB's 0.25%, so the PLL runs from the board's 8 MHz crystal: / 4
// for a 2 MHz input, * 168 for 336 MHz, / 2 for 168 MHz and / 7 for 48 MHz.
TEST(ClockTree, SolverF4UsbAndFullSpeed) {
  Rigs rigs;
  const std::string requests =
      "clockRequests: [\n"
      "    clockRequest { node: Hclk frequency: ClockTree::FastestFrequency },\n"
      "    clockRequest { node: PllQ frequency: 48000000 tolerance: 2500 }\n"
      "]\n";
  rigs.add("F4Usb", "STM32F4Discovery", requests);
  rigs.add("F4UsbHsi", "STM32F4Discovery",
           requests + "clockSettings: [clockSetting PllSource { select: Hsi }]");
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(rigs.path());

  auto f4 = evaluate(resolver, "F4Usb");
  ASSERT_TRUE(f4.ok) << f4.error;
  EXPECT_TRUE(f4.solved);
  EXPECT_EQ(f4.coreHz, 168000000);
  EXPECT_EQ(f4.hz("PllQ"), 48000000);
  EXPECT_EQ(f4.node("PllSource")->selected, "Hse");
  EXPECT_EQ(f4.node("MainPll")->referenceHz, 2000000);
  EXPECT_EQ(factorOf(f4, "MainPll", "refDivider"), 4);
  EXPECT_EQ(factorOf(f4, "MainPll", "multiplier"), 168);
  EXPECT_EQ(factorOf(f4, "PllQ", "divide"), 7);
  EXPECT_EQ(f4.node("Vos")->selected, "Scale1");
  EXPECT_LE(f4.hz("Pclk1").value_or(0), 42000000);
  // It starts: the sequence's checks pass with the chosen settings.
  HardwareResolver plain(ASTFunctions::getDefaultStrideRoot());
  plain.addSearchDirectory(rigs.path());
  std::string error;
  auto hw = plain.resolve("", "F4Usb", &error);
  ASSERT_TRUE(hw.has_value()) << error;
  auto plan = planClockStart(*hw, f4);
  EXPECT_TRUE(plan.ok) << plan.error;
  EXPECT_EQ(coreClock(*hw).hz, 168000000);

  auto hsi = evaluate(resolver, "F4UsbHsi");
  EXPECT_FALSE(hsi.ok);
  EXPECT_NE(hsi.error.find("PllQ is 48 MHz +/- 80000 ppm, but clockRequest "
                           "PllQ asks for 48 MHz within 2500 ppm"),
            std::string::npos)
      << hsi.error;
}

// STM32G0: 48 MHz needs range 1 whatever the path; 16 MHz runs from HSISYS
// in range 2, the lowest, with the PLL that would hold range 2 back off.
TEST(ClockTree, SolverG0PowerLevels) {
  Rigs rigs;
  rigs.add("G0Fast", "NucleoG0B1RE",
           "clockRequests: [clockRequest { node: Hclk frequency: 48000000 }]");
  rigs.add("G0Slow", "NucleoG0B1RE",
           "clockRequests: [clockRequest { node: Hclk frequency: 16000000 }]");
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(rigs.path());

  auto fast = evaluate(resolver, "G0Fast");
  ASSERT_TRUE(fast.ok) << fast.error;
  EXPECT_EQ(fast.coreHz, 48000000);
  EXPECT_EQ(fast.node("Vos")->selected, "Range1");
  EXPECT_EQ(fast.node("PllSource")->selected, "Hsi16");
  EXPECT_EQ(fast.node("MainPll")->referenceHz, 16000000);

  auto slow = evaluate(resolver, "G0Slow");
  ASSERT_TRUE(slow.ok) << slow.error;
  EXPECT_EQ(slow.coreHz, 16000000);
  EXPECT_EQ(slow.node("Vos")->selected, "Range2");
  EXPECT_EQ(slow.node("Sysclk")->selected, "Hsisys");
  EXPECT_FALSE(slow.hz("MainPll").has_value());
  const std::string text = clockSettingsText(slow);
  EXPECT_NE(text.find("clockSetting MainPll { enable: off"), std::string::npos)
      << text;
  EXPECT_NE(text.find("clockSetting Sysclk { select: Hsisys }"),
            std::string::npos)
      << text;
}

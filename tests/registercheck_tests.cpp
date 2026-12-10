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
#include "stride/stridegen/registercheck.hpp"
#include "stride/utils/astfunctions.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>

using namespace strd;

namespace {

// A made-up chip's SVD: a clock controller whose PLL divider is split into
// one field per bit (as older ST files do), a second controller derived from
// the first, and a cluster of two registers given with dim.
const char *kSvd = R"(<?xml version="1.0" encoding="utf-8"?>
<!-- a made-up chip -->
<device schemaVersion="1.1">
  <name>MadeUp1</name>
  <size>32</size>
  <peripherals>
    <peripheral>
      <name>CLK</name>
      <baseAddress>0x40000000</baseAddress>
      <registers>
        <register>
          <name>CR</name>
          <description>control &amp; status</description>
          <addressOffset>0x0</addressOffset>
          <fields>
            <field><name>XTON</name><bitOffset>16</bitOffset><bitWidth>1</bitWidth></field>
            <field><name>XTRDY</name><bitOffset>17</bitOffset><bitWidth>1</bitWidth></field>
          </fields>
        </register>
        <register>
          <name>CFGR</name>
          <addressOffset>0x8</addressOffset>
          <fields>
            <field><name>SW</name><bitRange>[1:0]</bitRange></field>
            <field><name>DIV0</name><lsb>4</lsb><msb>4</msb></field>
            <field><name>DIV1</name><bitOffset>5</bitOffset><bitWidth>1</bitWidth></field>
            <field><name>DIV2</name><bitOffset>6</bitOffset><bitWidth>1</bitWidth></field>
            <field><name>PRE</name><bitOffset>8</bitOffset><bitWidth>3</bitWidth></field>
          </fields>
        </register>
        <cluster>
          <name>GATE[%s]</name>
          <dim>2</dim>
          <dimIncrement>0x10</dimIncrement>
          <addressOffset>0x20</addressOffset>
          <register>
            <name>EN</name>
            <addressOffset>0x4</addressOffset>
            <fields>
              <field><name>UARTEN</name><bitOffset>3</bitOffset><bitWidth>1</bitWidth></field>
            </fields>
          </register>
        </cluster>
      </registers>
    </peripheral>
    <peripheral derivedFrom="CLK">
      <name>CLK2</name>
      <baseAddress>0x40001000</baseAddress>
    </peripheral>
  </peripherals>
</device>
)";

// The same chip's hardware data, every field placed as the SVD has it.
const char *kChip = R"(
import ClockTree
device RegChip {
    overlays: CortexM4
    coreClock: Core
    clockTree: [
        oscillator Rc { frequency: 8000000 },
        crystalInput Xt {
            enableBit: { register: 0x40000000 bit: 16 }
            readyBit: { register: 0x40000000 bit: 17 }
        },
        mux Sysclk {
            inputs: [Rc, Xt]
            selectField: clockField { register: 0x40000008 shift: 0 width: 2 encode: [0, 1] }
        },
        divider Core {
            input: Sysclk
            max: 16000000
            divide: clockField { values: [1, 2, 4] encode: [0, 1, 2] register: 0x40000008 shift: 4 width: 3 }
        }
    ]
    clockSettings: [
        clockSetting Sysclk { select: Rc },
        clockSetting Core { divide: 2 }
    ]
    clockSequence: [
        writeRegister { register: 0x40001008 mask: 0x700 value: 0x100 }
    ]
}
)";

class Rigs {
public:
  Rigs() {
    m_dir = std::filesystem::temp_directory_path() /
            ("stride_registercheck_" + std::to_string(std::rand()));
    std::filesystem::create_directories(m_dir);
  }
  ~Rigs() {
    std::error_code ec;
    std::filesystem::remove_all(m_dir, ec);
  }
  void file(const std::string &name, const std::string &text) {
    std::ofstream(m_dir / (name + ".stride")) << text;
  }
  // A board on RegChip with some of its tree replaced.
  void board(const std::string &name, const std::string &body) {
    file(name, "import RegChip\nhardwareBoard " + name +
                   " { overlays: RegChip\n" + body + "\n}\n");
  }
  std::string path() const { return m_dir.generic_string(); }

private:
  std::filesystem::path m_dir;
};

std::vector<RegisterFieldCheck> check(const std::string &name,
                                      Rigs &rigs) {
  HardwareResolver resolver(ASTFunctions::getDefaultStrideRoot());
  resolver.addSearchDirectory(rigs.path());
  std::string error;
  auto hw = resolver.resolve("", name, &error);
  EXPECT_TRUE(hw.has_value()) << error;
  if (!hw) {
    return {};
  }
  auto svd = parseRegisterDescription(kSvd, &error);
  EXPECT_TRUE(svd.has_value()) << error;
  if (!svd) {
    return {};
  }
  return checkRegisterFields(clockRegisterFields(*hw), *svd);
}

std::map<std::string, RegisterFieldCheck>
byWhat(const std::vector<RegisterFieldCheck> &checks) {
  std::map<std::string, RegisterFieldCheck> found;
  for (const auto &c : checks) {
    found[c.use.what] = c;
  }
  return found;
}

} // namespace

TEST(RegisterCheck, ReadsSvd) {
  std::string error;
  auto svd = parseRegisterDescription(kSvd, &error);
  ASSERT_TRUE(svd.has_value()) << error;
  EXPECT_EQ(svd->format, "CMSIS-SVD");
  EXPECT_EQ(svd->device, "MadeUp1");
  std::map<std::string, const VendorRegister *> registers;
  for (const auto &r : svd->registers) {
    registers[r.peripheral + "." + r.name] = &r;
  }
  ASSERT_TRUE(registers.count("CLK.CFGR"));
  EXPECT_EQ(registers["CLK.CFGR"]->address, 0x40000008u);
  ASSERT_EQ(registers["CLK.CFGR"]->fields.size(), 5u);
  EXPECT_EQ(registers["CLK.CFGR"]->fields[0].mask, 0x3u);  // bitRange
  EXPECT_EQ(registers["CLK.CFGR"]->fields[1].mask, 0x10u); // lsb/msb
  EXPECT_EQ(registers["CLK.CFGR"]->fields[4].mask, 0x700u);
  // Derived from CLK, at its own base.
  ASSERT_TRUE(registers.count("CLK2.CFGR"));
  EXPECT_EQ(registers["CLK2.CFGR"]->address, 0x40001008u);
  // A cluster with dim: GATE0 at 0x20, GATE1 at 0x30.
  ASSERT_TRUE(registers.count("CLK.GATE0.EN"));
  ASSERT_TRUE(registers.count("CLK.GATE1.EN"));
  EXPECT_EQ(registers["CLK.GATE1.EN"]->address, 0x40000034u);

  EXPECT_FALSE(parseRegisterDescription("<device><name>x</name>", &error));
  EXPECT_NE(error.find("not closed"), std::string::npos) << error;
  EXPECT_FALSE(parseRegisterDescription("<other/>", &error));
  EXPECT_NE(error.find("root element is <other>"), std::string::npos) << error;
}

// Every field the chip names, where the SVD has it.
TEST(RegisterCheck, FieldsThatAgree) {
  Rigs rigs;
  rigs.file("RegChip", kChip);
  const auto checks = check("RegChip", rigs);
  ASSERT_EQ(checks.size(), 5u);
  for (const auto &c : checks) {
    EXPECT_TRUE(c.problem.empty()) << c.problem;
  }
  auto found = byWhat(checks);
  EXPECT_EQ(found["Xt's enableBit"].vendor, "CLK.CR.XTON");
  EXPECT_EQ(found["Xt's readyBit"].vendor, "CLK.CR.XTRDY");
  EXPECT_EQ(found["Sysclk's selectField"].vendor, "CLK.CFGR.SW");
  // Three one-bit fields of one name make the divider.
  EXPECT_EQ(found["Core's divide"].vendor, "CLK.CFGR.DIV (DIV0..DIV2)");
  EXPECT_EQ(found["clockSequence step 1 (writeRegister)"].vendor,
            "CLK2.CFGR.PRE");
}

// A wrong address, shift or width is named with what the SVD has there.
TEST(RegisterCheck, FieldsThatDisagree) {
  Rigs rigs;
  rigs.file("RegChip", kChip);
  rigs.board("Shifted", R"(clockTree: [mux Sysclk {
      selectField: clockField { register: 0x40000008 shift: 1 width: 2 encode: [0, 1] } }])");
  rigs.board("Wide", R"(clockTree: [divider Core {
      divide: clockField { values: [1, 2, 4] encode: [0, 1, 2] register: 0x40000008 shift: 4 width: 4 } }])");
  rigs.board("Moved", R"(clockTree: [crystalInput Xt {
      enableBit: { register: 0x40000004 bit: 16 } }])");
  rigs.board("Spanning", R"(clockTree: [divider Core {
      divide: clockField { values: [1, 2, 4] encode: [0, 1, 2] register: 0x40000008 shift: 0 width: 6 } }])");
  rigs.file("Gated", R"(
import RegChip
import Peripheral
device Gated {
    overlays: RegChip
    peripherals: [
        uart Uart1 @ 0x40010000 { clock: Core clockGate: { register: 0x40000034 bit: 3 } },
        uart Uart2 @ 0x40011000 { clock: Core clockGate: { register: 0x40000034 bit: 4 } }
    ]
}
)");

  auto shifted = byWhat(check("Shifted", rigs))["Sysclk's selectField"];
  EXPECT_EQ(shifted.problem, "Sysclk's selectField is bits 1..2 of CLK.CFGR, "
                             "but bit 2 of it is in no field of the vendor's "
                             "description (it overlaps SW, bits 0..1)");

  auto wide = byWhat(check("Wide", rigs))["Core's divide"];
  EXPECT_EQ(wide.problem, "Core's divide is bits 4..7 of CLK.CFGR, but bit 7 "
                          "of it is in no field of the vendor's description "
                          "(it overlaps DIV0, bit 4)");

  auto moved = byWhat(check("Moved", rigs))["Xt's enableBit"];
  EXPECT_EQ(moved.problem, "Xt's enableBit is bit 16 of 0x40000004, but the "
                           "vendor's description has no register at "
                           "0x40000004 (the nearest below is CLK.CR at "
                           "0x40000000)");

  auto spanning = byWhat(check("Spanning", rigs))["Core's divide"];
  EXPECT_NE(spanning.problem.find("bits 0..5 of CLK.CFGR"), std::string::npos)
      << spanning.problem;

  auto gated = byWhat(check("Gated", rigs));
  EXPECT_TRUE(gated["Uart1's clockGate"].problem.empty())
      << gated["Uart1's clockGate"].problem;
  EXPECT_EQ(gated["Uart1's clockGate"].vendor, "CLK.GATE1.EN.UARTEN");
  EXPECT_EQ(gated["Uart2's clockGate"].problem,
            "Uart2's clockGate is bit 4 of CLK.GATE1.EN, but bit 4 of it is "
            "in no field of the vendor's description");
}

// A field the vendor's file has wrong is accepted when an erratum covers
// it; an erratum that nothing needs is reported.
TEST(RegisterCheck, Errata) {
  std::string error;
  auto svd = parseRegisterDescription(kSvd, &error);
  ASSERT_TRUE(svd.has_value()) << error;
  RegisterFieldUse vos;
  vos.what = "Vos's selectField";
  vos.address = 0x40000000;
  vos.mask = 0x4000; // bit 14: no field in the SVD
  const VendorErratum missing{0x40000000, 0x4000, "the manual has VOS there"};
  const VendorErratum stale{0x40000008, 0x3, "SW was wrong once"};

  auto checks = checkRegisterFields({vos}, *svd);
  ASSERT_EQ(checks.size(), 1u);
  EXPECT_FALSE(checks[0].problem.empty());

  checks = checkRegisterFields({vos}, *svd, {missing, stale});
  ASSERT_EQ(checks.size(), 2u);
  EXPECT_TRUE(checks[0].problem.empty()) << checks[0].problem;
  EXPECT_EQ(checks[0].vendor,
            "the vendor's file is wrong here: the manual has VOS there");
  EXPECT_EQ(checks[1].problem,
            "registerDescription's erratum for bits 0..1 of 0x40000008 is not "
            "needed: no field there disagrees with the vendor's file (remove "
            "it)");
}

// ATDF: registers placed by module instances in address spaces, and fuse
// fields found by name, CKSEL being the low bits of SUT_CKSEL.
TEST(RegisterCheck, ReadsAtdfAndFuses) {
  const char *atdf = R"(<?xml version="1.0"?>
<avr-tools-device-file>
  <devices>
    <device name="ATmadeup">
      <peripherals>
        <module name="CPU">
          <instance name="CPU">
            <register-group name="CPU" name-in-module="CPU" offset="0x00" address-space="data"/>
          </instance>
        </module>
        <module name="FUSE">
          <instance name="FUSE">
            <register-group name="FUSE" name-in-module="FUSE" offset="0" address-space="fuses"/>
          </instance>
        </module>
      </peripherals>
    </device>
  </devices>
  <modules>
    <module name="CPU">
      <register-group name="CPU">
        <register name="CLKPR" offset="0x61" size="1">
          <bitfield mask="0x80" name="CLKPCE"/>
          <bitfield mask="0x0F" name="CLKPS"/>
        </register>
      </register-group>
    </module>
    <module name="FUSE">
      <register-group name="FUSE">
        <register name="LOW" offset="0x00" size="1">
          <bitfield mask="0x80" name="CKDIV8"/>
          <bitfield mask="0x3F" name="SUT_CKSEL"/>
        </register>
      </register-group>
    </module>
  </modules>
</avr-tools-device-file>
)";
  std::string error;
  auto d = parseRegisterDescription(atdf, &error);
  ASSERT_TRUE(d.has_value()) << error;
  EXPECT_EQ(d->format, "ATDF");
  EXPECT_EQ(d->device, "ATmadeup");

  auto field = [](const std::string &what, uint64_t address, uint64_t mask) {
    RegisterFieldUse use;
    use.what = what;
    use.address = address;
    use.mask = mask;
    return use;
  };
  auto fuse = [](const std::string &name, uint64_t mask) {
    RegisterFieldUse use;
    use.what = "SystemClock's fuseField";
    use.space = "fuses";
    use.fuse = "lfuse";
    use.name = name;
    use.mask = mask;
    return use;
  };
  const auto checks = checkRegisterFields(
      {field("Clkpr's divide", 0x61, 0x0F), field("Wrong", 0x61, 0x1F),
       fuse("CKSEL", 0x0F), fuse("CKSEL", 0xF0), fuse("CKDIV8", 0x80),
       fuse("BODLEVEL", 0x07)},
      *d);
  ASSERT_EQ(checks.size(), 6u);
  EXPECT_TRUE(checks[0].problem.empty()) << checks[0].problem;
  EXPECT_EQ(checks[0].vendor, "CPU.CLKPR.CLKPS");
  EXPECT_EQ(checks[1].problem, "Wrong is bits 0..4 of CPU.CLKPR, but bit 4 of "
                               "it is in no field of the vendor's description "
                               "(it overlaps CLKPS, bits 0..3)");
  EXPECT_TRUE(checks[2].problem.empty()) << checks[2].problem;
  EXPECT_EQ(checks[2].vendor,
            "FUSE.LOW.SUT_CKSEL (CKSEL is part of it, bits 0..5)");
  EXPECT_EQ(checks[3].problem, "SystemClock's fuseField is lfuse bits 4..7, "
                               "outside FUSE.LOW.SUT_CKSEL, which is bits "
                               "0..5");
  EXPECT_TRUE(checks[4].problem.empty()) << checks[4].problem;
  EXPECT_EQ(checks[5].problem, "SystemClock's fuseField: the vendor's "
                               "description has no fuse field named BODLEVEL");
}

// Every stock device that names a registerDescription agrees with it, for
// the vendor files already in <STRIDEROOT>/local/vendor (stride
// check-registers downloads them).
TEST(RegisterCheck, StockDevicesAgreeWithTheirVendorFiles) {
  namespace fs = std::filesystem;
  const std::string root = ASTFunctions::getDefaultStrideRoot();
  HardwareResolver resolver(root);
  int checked = 0;
  for (const auto &group : resolver.libraryFolders("")) {
    for (const auto &folder : group) {
      const auto dir = fs::path(folder) / "devices";
      if (!fs::is_directory(dir)) {
        continue;
      }
      for (const auto &entry : fs::directory_iterator(dir)) {
        if (entry.path().extension() != ".stride") {
          continue;
        }
        auto hw = resolver.resolve("", entry.path().stem().string());
        auto vendor = hw ? registerDescriptionFile(*hw) : std::nullopt;
        if (!vendor) {
          continue;
        }
        const auto path = fs::path(root) / "local" / "vendor" / vendor->file;
        if (!fs::exists(path)) {
          continue;
        }
        std::string error;
        auto description = readRegisterDescription(path.string(), &error);
        ASSERT_TRUE(description.has_value()) << error;
        for (const auto &c : checkRegisterFields(clockRegisterFields(*hw),
                                                 *description,
                                                 vendor->errata)) {
          EXPECT_TRUE(c.problem.empty())
              << hw->name() << ": " << c.problem;
        }
        ++checked;
      }
    }
  }
  if (checked == 0) {
    GTEST_SKIP() << "no vendor files in " << root
                 << "/local/vendor: run stride check-registers";
  }
}

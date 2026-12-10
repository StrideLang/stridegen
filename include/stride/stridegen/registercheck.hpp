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

#ifndef STRIDE_STRIDEGEN_REGISTERCHECK_HPP
#define STRIDE_STRIDEGEN_REGISTERCHECK_HPP

#include "stride/stridegen/hardwareresolver.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace strd {

// Compares the register fields that hand-written hardware data names with
// the vendor's description of the chip's registers (CMSIS-SVD, or Microchip
// ATDF for AVR), so a wrong address, shift or width shows up without
// hardware (doc/clocking.md, "Checking registers against the vendor's").

// One field of a vendor register.
struct VendorField {
  std::string name; // HSEON
  uint64_t mask = 0; // within its register
};

struct VendorRegister {
  // "" for an SVD's one memory map; an ATDF's address space ("data",
  // "fuses", ...).
  std::string space;
  std::string peripheral; // RCC
  std::string name;       // CR
  uint64_t address = 0;
  int bytes = 4;
  std::vector<VendorField> fields;
};

struct RegisterDescription {
  std::string device; // as the file names it: STM32F407, ATmega328P
  std::string format; // "CMSIS-SVD" or "ATDF"
  std::vector<VendorRegister> registers;
};

// Reads an SVD or ATDF file's text, telling the format by its root element.
std::optional<RegisterDescription>
parseRegisterDescription(const std::string &text, std::string *error);
std::optional<RegisterDescription>
readRegisterDescription(const std::string &path, std::string *error);

// A register field the hardware data names.
struct RegisterFieldUse {
  std::string what; // "Hse's enableBit", "USART2's clockGate"
  // "" for the memory map; "fuses" for a fuse field, which is found by name
  // since the data names its fuse byte the programmer's way ("lfuse").
  std::string space;
  std::string fuse; // lfuse
  std::string name; // the field's own name, when the data gives one: CKSEL
  uint64_t address = 0;
  // The bits it covers; 0 when the data names only the register (a
  // writeRegister without a mask).
  uint64_t mask = 0;
};

// Every register field of the clocks: the clockTree's nodes (their factor,
// select, status, enable, ready and bypass fields, regulator selects and
// fuse fields), the clockSequence's steps (wait-state fields, register
// writes and waits) and each peripheral's clockGate.
std::vector<RegisterFieldUse> clockRegisterFields(const ResolvedHardware &hw);

struct RegisterFieldCheck {
  RegisterFieldUse use;
  // How the vendor names it: "RCC.CR.HSEON", "RCC.PLLCFGR.PLLM0..PLLM5".
  // Empty when nothing matched.
  std::string vendor;
  std::string problem; // empty when the field agrees
};

// A place where the vendor's file is known to be wrong and the data right,
// with the reason (a reference manual section): vendorErratum { register:
// mask: why: }. A field inside it that disagrees with the file is accepted.
struct VendorErratum {
  uint64_t address = 0;
  uint64_t mask = 0;
  std::string why;
};

// Each use, checked. An erratum that no field needed is reported as a
// problem too, so one the vendor has since fixed gets removed.
std::vector<RegisterFieldCheck>
checkRegisterFields(const std::vector<RegisterFieldUse> &uses,
                    const RegisterDescription &description,
                    const std::vector<VendorErratum> &errata = {});

// "bit 16 of 0x40023800", "bits 6..14 of 0x40023804", "lfuse bits 0..3".
std::string describeRegisterField(const RegisterFieldUse &use);

// The vendor file a device names in registerDescription: vendorFile {
// file: url: sha256: errata: }.
struct VendorFile {
  std::string file;
  std::string url;
  std::string sha256;
  std::vector<VendorErratum> errata;
};
std::optional<VendorFile> registerDescriptionFile(const ResolvedHardware &hw);

} // namespace strd

#endif // STRIDE_STRIDEGEN_REGISTERCHECK_HPP

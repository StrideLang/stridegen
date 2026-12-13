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

#ifndef STRIDE_STRIDEGEN_REGISTERGEN_HPP
#define STRIDE_STRIDEGEN_REGISTERGEN_HPP

#include "stride/stridegen/registercheck.hpp"

#include <optional>
#include <string>
#include <vector>

namespace strd {

// Device files generated from a hand-written source and the vendor's
// register description (doc/clocking.md, "Generated device files").
//
// A source, <family>/sources/<Name>.stride, is the device file as it should
// read, except that its register fields name the vendor's field instead of
// giving its bits:
//
//   enableBit: { vendorBit: "RCC.CR.HSEON" }
//       -> enableBit: { register: 0x40023800 bit: 16 }
//   refDivider: clockField { min: 2 max: 63 vendorField: "RCC.PLLCFGR.PLLM" }
//       -> ... register: 0x40023804 shift: 0 width: 6 }
//   writeRegister { vendorMask: "PWR.CR1.ODEN" value: 0x10000 }
//       -> writeRegister { register: 0x40007000 mask: 0x10000 value: ... }
//
// Everything else (limits, ratings, wait-state tables, sequences, comments)
// is copied as it is: the source is the overrides file. A key the record
// gives itself wins over the vendor's (vendorField: "RCC.PLLCFGR.PLLN"
// width: 7 keeps width 7), which is how a vendorErratum is followed. The
// source names its vendor file in registerDescription: vendorFile { file:
// url: sha256: }, which the generated file keeps.

// The vendor file the source's registerDescription names.
std::optional<VendorFile> deviceSourceVendorFile(const std::string &sourceText);

// Where a source's generated file goes: <family>/sources/<Name>.stride
// becomes <family>/devices/<Name>.stride for a device (boards/ for a board,
// cores/ for a core). Empty when the source declares none of them.
std::string deviceSourceOutputPath(const std::string &sourcePath,
                                   const std::string &sourceText);

struct GeneratedDeviceFile {
  std::string text;
  // "STM32F7xx (sources/STM32F7xx.stride line 41): Hse's enableBit names
  // RCC.CR.HSEONX, but STM32F7x6.svd's RCC.CR has no field HSEONX ..."
  std::vector<std::string> errors;
  int fields = 0; // vendor names filled in
};

// The generated file's text. sourceName and vendorFileName are what its
// first line says it was generated from.
GeneratedDeviceFile
generateDeviceFile(const std::string &sourceText, const std::string &sourceName,
                   const RegisterDescription &description,
                   const std::string &vendorFileName);

} // namespace strd

#endif // STRIDE_STRIDEGEN_REGISTERGEN_HPP

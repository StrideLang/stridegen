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

#ifndef STRIDE_CLOCKTREE_HPP
#define STRIDE_CLOCKTREE_HPP

#include "stride/stridegen/hardwareresolver.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace strd {

// One node of a device's `clockTree` (library/1.0/ClockTree.stride), with
// what evaluating it gave.
struct ClockNode {
  std::string name; // Sysclk
  std::string kind; // oscillator, crystalInput, externalClock, pll, divider,
                    // multiplier, mux, regulator
  std::vector<std::string> inputs;
  // Frequencies are exact fractions inside the evaluator (400 MHz / 7 is a
  // real clock); hz is rounded to the nearest Hz, and exact says whether it
  // needed no rounding. Nothing when it has no clock: it is off, a mux
  // selects nothing, or a crystal the board doesn't fit feeds it. `why` then
  // says which.
  std::optional<int64_t> hz;
  bool exact = true;
  std::string why;
  // It has no clock only because a crystalInput feeding it has no frequency:
  // the hardware is a device, and its board gives the crystal.
  bool needsBoard = false;
  // A crystalInput the board fits only on a condition, from fitted: "SB17
  // closed": the condition. Every clock that comes through it carries a
  // warning naming it.
  std::string condition;
  // How far from its frequency it may be, in ppm: a source's `accuracy`,
  // carried unchanged through PLLs, dividers and the input a mux selects.
  // Nothing when its source doesn't say.
  std::optional<int64_t> accuracyPpm;
  // A PLL's phase-detector input, after refDivider (rounded).
  std::optional<int64_t> referenceHz;
  // What its settings chose: a mux's input, a regulator's power level, and
  // the factors it used (divide, refDivider, multiplier; a multiplier node's
  // factor, 1 when its `when` doesn't hold; a regulator level's value).
  std::string selected;
  std::map<std::string, int64_t> factors;
  std::shared_ptr<DeclarationNode> declaration;
};

// The frequencies a device's clock tree and settings make. Every node is
// evaluated, so the settings and limits of a node off the core's path are
// checked too; a node without a clock is not an error unless the core needs
// it.
struct ClockTreeResult {
  bool ok = false;
  std::string error; // "<hardware>: <what> ..." when !ok
  std::vector<ClockNode> nodes; // in clockTree order
  std::string coreClock;        // the coreClock node, "" when not given
  std::optional<int64_t> coreHz;
  // The core has no clock only because no board gives the crystal.
  bool needsBoard = false;
  // What the build should say but not stop for: the core clock comes
  // through a crystal fitted only on a condition.
  std::vector<std::string> warnings;
  // When the hardware gives clockRequests: the solver chose the settings,
  // and these are they, one "clockSetting <Node> { ... }" per node in
  // clockTree order, as a layer writes them (clockSettingsText).
  bool solved = false;
  std::vector<std::string> settings;

  const ClockNode *node(const std::string &name) const;
  std::optional<int64_t> hz(const std::string &name) const;
  // The nodes a node's clock comes through, itself first and its source
  // last, following the input each mux selects. Empty for an unknown name.
  std::vector<const ClockNode *> path(const std::string &name) const;
  // A warning for each conditionally fitted crystal on that path.
  std::vector<std::string> conditions(const std::string &name) const;
};

// True when the hardware has a clockTree.
bool hasClockTree(const ResolvedHardware &hw);

// Evaluates the hardware's clockTree with its clockSettings. First checks the
// tree itself: every code its fields can hold fits them, encode lists match
// their values (or a mux's inputs), no two written fields share a bit, and
// every peripheral's clock names a node. Then fails on a setting outside its
// node's limits, a frequency outside a node's min/max, a setting for no node
// or with a key its node's kind doesn't take, a loop, and a core clock that
// has no clock or is not a whole number of Hz. Last, it picks each
// regulator's power level: the one its clockSetting names, else the lowest
// whose ratings (clockRating { level: }) hold for every node, and fails,
// naming the node that rules out each level, when none does.
//
// When the hardware gives clockRequests (clockRequest { node: Hclk frequency:
// ClockTree::FastestFrequency }, clockRequest { node: PllQ frequency: 48000000
// tolerance: 2500 }), the settings are first chosen to meet them. The
// clockSettings of the layer that gives the requests, and of the layers above
// it, stay as they are; those of the layers below (the device's and board's
// defaults) are free. The console's clockNeeds count as requests too. Of the
// settings the evaluator accepts, the best misses the requests least, then runs
// each FastestFrequency request fastest, then has the highest PLL
// phase-detector input (the least jitter), then the lowest power level, then
// changes the fewest settings. Nodes nothing needs are turned off when they
// have an enableBit. It fails when no settings meet the requests, naming the
// closest. The result is cached: a build asks for the same tree often.
ClockTreeResult evaluateClockTree(const ResolvedHardware &hw);

// A solved tree's settings as a clockSettings list to paste into a layer.
std::string clockSettingsText(const ClockTreeResult &tree);

// The core clock every backend and pass uses (F_CPU, PlatformClockFrequency,
// SysTick): the clock tree's coreClock when the hardware has a tree, else its
// `clock`. A layer that also states `clock` must agree with the tree.
struct CoreClock {
  std::optional<int64_t> hz;
  std::string node;  // the coreClock node, "" when `clock` gave it
  std::string error; // why there is none, or why `clock` is wrong
  bool needsBoard = false; // a device whose board gives its crystal
  std::vector<std::string> warnings; // ClockTreeResult::warnings
};
CoreClock coreClock(const ResolvedHardware &hw);

// A peripheral's clock: the node its `kernelClock` names, else its `clock`,
// checked against the peripheral's clockNeeds (clockNeed { min: max:
// frequency: tolerance: }). A need that depends on how the peripheral is used
// (clockNeed { per: "baud" atLeast: 16 }) is checked when `uses` gives that
// value ({"baud", 115200}), and skipped otherwise.
// Check it for each peripheral the program or a board role (the console, an
// I2C port) uses; the needs of unused peripherals don't apply.
struct PeripheralClock {
  bool ok = false;
  std::string error; // "<hardware>: <peripheral> ..." when !ok
  std::string node;  // Pclk1
  int64_t hz = 0;
  // Conditionally fitted crystals on its path, and a frequency need whose
  // tolerance can't be checked because the source's accuracy is unknown.
  std::vector<std::string> warnings;
};
PeripheralClock
peripheralClock(const ResolvedHardware &hw, const ClockTreeResult &tree,
                const std::string &peripheral,
                const std::map<std::string, int64_t> &uses = {});

// One operation of starting the clocks.
//   Modify:     a read-modify-write of address: clear mask, then set value.
//   Wait:       poll address until (it & mask) == value.
//   TimedWrite: write unlock to address, then value, the second within
//               cycles of the first (AVR CLKPR: CLKPCE, then the prescaler
//               within 4 cycles). Whole-register writes, back to back.
//   Delay:      spin for at least cycles core clock cycles.
//   Call:       call the framework's C function `function` (no arguments).
struct ClockOperation {
  enum class Kind { Modify, Wait, TimedWrite, Delay, Call };
  Kind kind = Kind::Modify;
  int64_t address = 0;
  uint64_t mask = 0;  // Modify: the bits cleared; Wait: the bits read
  uint64_t value = 0; // Modify: the bits then set; Wait: what they must read;
                      // TimedWrite: the second write
  std::string reason; // "MainPll: on"
  uint64_t unlock = 0;  // TimedWrite: the first write
  int64_t cycles = 0;   // TimedWrite: the window; Delay: how long
  std::string function; // Call
};

// A fuse that picks a clock (AVR CKSEL): the fuse byte a programmer reads,
// the field in it, and which input of which mux each code selects.
struct ClockFuse {
  std::string fuse; // the programmer's name for the byte: "lfuse"
  std::string mux;  // SystemClock
  int shift = 0;
  int width = 0;
};

// The fuses the hardware's clock tree reads (mux { fuseField: }).
std::vector<ClockFuse> clockFuses(const ResolvedHardware &hw);

// Checks a fuse byte read from the chip against the evaluated tree: the code
// in its field must be one the mux's fuseField lists for the input the
// settings select, for that input's frequency and bypass. "" when it
// matches, else why not, naming the fuse, the code and what it selects.
std::string checkClockFuse(const ResolvedHardware &hw,
                           const ClockTreeResult &tree, const ClockFuse &fuse,
                           uint8_t value);

// A compile definition for the library that starts the clocks (pico-sdk's
// SYS_CLK_HZ), from an sdkDefine step.
struct ClockDefinition {
  std::string name;
  int64_t value = 0;
  std::string reason; // "PllSys's frequency"
};

struct ClockStartPlan {
  bool ok = false;
  std::string error;
  std::vector<ClockOperation> operations;
  std::vector<ClockDefinition> definitions;
};

// The register operations that start the clocks, and the definitions for a
// library that starts them, from the hardware's clockSequence and the
// evaluated tree (which must be ok). A step for a node that is not used,
// meaning no path leads to it from coreClock or from a node that setDividers
// or selectInput names, does nothing.
//
// It first checks the sequence as a whole. Every used node that needs
// starting is started (startClock, configurePll) and every used setting
// with a register is written. Nothing switches to a clock before the steps
// that start it. Wait states and other preparation for a clock
// (setWaitStates, whenFaster) come before any step that changes that clock.
// Every regulator's level is entered (setPowerLevel, or an sdkDefine for an
// SDK that sets it), before any step that changes a clock whose ratings
// depend on the level, and a level's finish steps are taken
// (finishPowerLevel), after setPowerLevel. A timedWrite writes the nodes it
// lists and a callDriver starts and writes the nodes it lists, for these
// checks.
ClockStartPlan planClockStart(const ResolvedHardware &hw,
                              const ClockTreeResult &tree);

} // namespace strd

#endif // STRIDE_CLOCKTREE_HPP

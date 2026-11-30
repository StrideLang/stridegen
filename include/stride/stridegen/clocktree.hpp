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
  std::string kind; // oscillator, crystalInput, pll, divider, mux
  std::vector<std::string> inputs;
  // Frequencies are exact fractions inside the evaluator (400 MHz / 7 is a
  // real clock); hz is rounded to the nearest Hz, and exact says whether it
  // needed no rounding. Nothing when it has no clock: it is off, a mux
  // selects nothing, or a crystal the board doesn't fit feeds it. `why` then
  // says which.
  std::optional<int64_t> hz;
  bool exact = true;
  std::string why;
  // A PLL's phase-detector input, after refDivider (rounded).
  std::optional<int64_t> referenceHz;
  // What its settings chose: a mux's input, and the factors it used
  // (divide, refDivider, multiplier).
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

  const ClockNode *node(const std::string &name) const;
  std::optional<int64_t> hz(const std::string &name) const;
};

// True when the hardware has a clockTree.
bool hasClockTree(const ResolvedHardware &hw);

// Evaluates the hardware's clockTree with its clockSettings. First checks the
// tree itself: every code its fields can hold fits them, encode lists match
// their values (or a mux's inputs), no two written fields share a bit, and
// every peripheral's clock names a node. Then fails on a setting outside its
// node's limits, a frequency outside a node's min/max, a setting for no node
// or with a key its node's kind doesn't take, a loop, and a core clock that
// has no clock or is not a whole number of Hz.
ClockTreeResult evaluateClockTree(const ResolvedHardware &hw);

// One operation of starting the clocks.
struct ClockOperation {
  enum class Kind { Modify, Wait };
  Kind kind = Kind::Modify;
  int64_t address = 0;
  uint64_t mask = 0;  // Modify: the bits cleared; Wait: the bits read
  uint64_t value = 0; // Modify: the bits then set; Wait: what they must read
  std::string reason; // "MainPll: on"
};

struct ClockStartPlan {
  bool ok = false;
  std::string error;
  std::vector<ClockOperation> operations;
};

// The register operations that start the clocks, from the hardware's
// clockSequence and the evaluated tree (which must be ok). A step for a node
// that is not used, meaning no path leads to it from coreClock or from a
// node that setDividers or selectInput names, does nothing.
ClockStartPlan planClockStart(const ResolvedHardware &hw,
                              const ClockTreeResult &tree);

} // namespace strd

#endif // STRIDE_CLOCKTREE_HPP

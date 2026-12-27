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

#include "stride/stridegen/clocktree.hpp"
#include "stride/parser/propertynode.h"
#include "stride/parser/valuenode.h"
#include "stride/utils/astquery.h"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <mutex>
#include <numeric>
#include <set>

namespace strd {

namespace {

std::optional<int64_t> intOf(const ASTNode &node) {
  if (node && node->getNodeType() == AST::Int) {
    return std::static_pointer_cast<ValueNode>(node)->getIntValue();
  }
  return std::nullopt;
}

std::optional<bool> switchOf(const ASTNode &node) {
  if (node && node->getNodeType() == AST::Switch) {
    return std::static_pointer_cast<ValueNode>(node)->getSwitchValue();
  }
  return std::nullopt;
}

std::shared_ptr<DeclarationNode> asDeclaration(const ASTNode &node) {
  if (node && node->getNodeType() == AST::Declaration) {
    return std::static_pointer_cast<DeclarationNode>(node);
  }
  return nullptr;
}

// A key of a record, anonymous ({ min: max: }, clockField { ... }) or named
// (a node's own min).
ASTNode valueOf(const ASTNode &record, const std::string &key) {
  auto decl = asDeclaration(record);
  return decl ? decl->getPropertyValue(key) : nullptr;
}

std::vector<ASTNode> listItems(const ASTNode &node) {
  if (node && node->getNodeType() == AST::List) {
    return node->getChildren();
  }
  return {};
}

std::vector<int64_t> intList(const ASTNode &node) {
  std::vector<int64_t> values;
  for (const auto &item : listItems(node)) {
    if (auto v = intOf(item)) {
      values.push_back(*v);
    }
  }
  return values;
}

std::vector<std::string> nameList(const ASTNode &node) {
  std::vector<std::string> names;
  for (const auto &item : listItems(node)) {
    names.push_back(ASTQuery::valueText(item));
  }
  return names;
}

// An exact frequency, num / den Hz. Dividers make fractions (400 MHz / 7),
// which are real clocks, so nothing rounds until a whole number is needed.
struct Rate {
  int64_t num = 0;
  int64_t den = 1;

  static Rate of(int64_t num, int64_t den = 1) {
    const int64_t g = std::gcd(num, den);
    return g > 1 ? Rate{num / g, den / g} : Rate{num, den};
  }
  Rate dividedBy(int64_t by) const { return of(num, den * by); }
  Rate times(int64_t by) const { return of(num * by, den); }
  bool whole() const { return den == 1; }
  int64_t rounded() const { return (num + den / 2) / den; }
  // Compares with a whole number of Hz; the products stay far below 2^63
  // (a GHz times a denominator of a few dividers).
  bool above(int64_t hz) const { return num > hz * den; }
  bool below(int64_t hz) const { return num < hz * den; }
};

std::string hz(int64_t value) {
  char text[32];
  if (value != 0 && value % 1000000 == 0) {
    std::snprintf(text, sizeof(text), "%lld MHz", (long long)(value / 1000000));
  } else if (value != 0 && value % 1000 == 0) {
    std::snprintf(text, sizeof(text), "%lld kHz", (long long)(value / 1000));
  } else {
    std::snprintf(text, sizeof(text), "%lld Hz", (long long)value);
  }
  return text;
}

// "57.142857 MHz" for a fraction.
std::string hz(const Rate &rate) {
  if (rate.whole()) {
    return hz(rate.num);
  }
  const double value = double(rate.num) / double(rate.den);
  const char *unit = value >= 1e6 ? "MHz" : value >= 1e3 ? "kHz" : "Hz";
  const double scaled =
      value >= 1e6 ? value / 1e6 : value >= 1e3 ? value / 1e3 : value;
  char text[48];
  std::snprintf(text, sizeof(text), "%.6f", scaled);
  std::string number = text;
  number.erase(number.find_last_not_of('0') + 1);
  if (!number.empty() && number.back() == '.') {
    number.pop_back();
  }
  return number + " " + unit;
}

std::string hex(uint64_t value) {
  char text[24];
  std::snprintf(text, sizeof(text), "0x%llX", (unsigned long long)value);
  return text;
}

std::string joined(const std::vector<std::string> &items) {
  std::string text;
  for (const auto &item : items) {
    text += (text.empty() ? "" : ", ") + item;
  }
  return text;
}

// A register field, from a clockField with register: shift: width:.
struct Field {
  int64_t address = 0;
  int shift = 0;
  int width = 0;
  uint64_t mask() const {
    return (width >= 64 ? ~0ull : ((1ull << width) - 1)) << shift;
  }
  bool fits(int64_t code) const {
    return code >= 0 && (width >= 63 || code < (int64_t(1) << width));
  }
  std::string describe() const {
    return std::to_string(width) + (width == 1 ? " bit" : " bits") + " at " +
           hex(address) + " bit " + std::to_string(shift);
  }
};

std::optional<Field> fieldOf(const ASTNode &record) {
  auto address = intOf(valueOf(record, "register"));
  if (!address) {
    return std::nullopt;
  }
  Field f;
  f.address = *address;
  f.shift = int(intOf(valueOf(record, "shift")).value_or(0));
  f.width = int(intOf(valueOf(record, "width")).value_or(0));
  return f;
}

// A { register: bit: } record as a one-bit field.
std::optional<Field> bitOf(const ASTNode &record) {
  auto address = intOf(valueOf(record, "register"));
  auto bit = intOf(valueOf(record, "bit"));
  if (!address || !bit) {
    return std::nullopt;
  }
  return Field{*address, int(*bit), 1};
}

// A value's code in a clockField: encode[i] for values[i], else value -
// offset.
std::optional<int64_t> codeFor(const ASTNode &record, int64_t value) {
  const auto values = intList(valueOf(record, "values"));
  const auto encode = intList(valueOf(record, "encode"));
  if (!encode.empty()) {
    auto it = std::find(values.begin(), values.end(), value);
    if (it == values.end()) {
      return std::nullopt;
    }
    return encode[size_t(it - values.begin())];
  }
  return value - intOf(valueOf(record, "offset")).value_or(0);
}

// The keys a setting may give for each kind of node.
const std::map<std::string, std::set<std::string>> &settingKeys() {
  static const std::map<std::string, std::set<std::string>> keys = {
      {"oscillator", {"enable"}},
      {"crystalInput", {"enable"}},
      {"externalClock", {"enable"}},
      {"mux", {"enable", "select"}},
      {"divider", {"enable", "divide"}},
      {"multiplier", {"enable"}},
      {"pll", {"enable", "refDivider", "multiplier"}},
      {"regulator", {"level"}},
  };
  return keys;
}

// The power level a clockRating or waitStateTable is for, "" when it holds
// at every level.
std::string levelOf(const std::shared_ptr<DeclarationNode> &entry) {
  return entry ? ASTQuery::valueText(entry->getPropertyValue("level"))
               : std::string();
}

// A regulator's levels, lowest first.
std::vector<std::shared_ptr<DeclarationNode>> levelsOf(const ClockNode &node) {
  std::vector<std::shared_ptr<DeclarationNode>> levels;
  for (const auto &item :
       listItems(node.declaration->getPropertyValue("levels"))) {
    if (auto level = asDeclaration(item)) {
      levels.push_back(level);
    }
  }
  return levels;
}

std::shared_ptr<DeclarationNode> levelNamed(const ClockNode &node,
                                            const std::string &name) {
  for (const auto &level : levelsOf(node)) {
    if (level->getName() == name) {
      return level;
    }
  }
  return nullptr;
}

// The clockField properties of each kind of node.
std::vector<std::string> factorKeys(const std::string &kind) {
  if (kind == "pll") {
    return {"refDivider", "multiplier"};
  }
  if (kind == "divider") {
    return {"divide"};
  }
  return {};
}

// "3.3 V" for 3300 mV.
std::string volts(int64_t millivolts) {
  char text[32];
  std::snprintf(text, sizeof(text), "%g V", double(millivolts) / 1000.0);
  return text;
}

// The supply rails in mV, from `supplies: { vdd: 3300 }`: the device gives
// its nominal supply, the board what it really feeds the chip.
std::map<std::string, int64_t> suppliesOf(const ResolvedHardware &hw) {
  std::map<std::string, int64_t> supplies;
  for (const auto &rail : hw.recordKeys("supplies")) {
    if (auto mv = hw.recordInt("supplies", rail)) {
      supplies[rail] = *mv;
    }
  }
  return supplies;
}

// The entry of a list of supply-qualified records (clockRating,
// waitStateTable) that applies at the board's supply: the one whose rail
// (supply:, default "vdd") lies in [from, to]. `error` is set when entries
// exist but the rail is missing or no entry covers it.
std::shared_ptr<DeclarationNode>
forSupply(const std::vector<ASTNode> &entries,
          const std::map<std::string, int64_t> &supplies,
          const std::string &what, std::string &note, std::string &error) {
  std::string rail;
  std::optional<int64_t> low, high;
  for (const auto &item : entries) {
    auto entry = asDeclaration(item);
    if (!entry) {
      continue;
    }
    auto from = intOf(entry->getPropertyValue("from"));
    auto to = intOf(entry->getPropertyValue("to"));
    if (!from && !to) {
      return entry; // at every voltage
    }
    rail = ASTQuery::valueText(entry->getPropertyValue("supply"));
    if (rail.empty()) {
      rail = "vdd";
    }
    auto it = supplies.find(rail);
    if (it == supplies.end()) {
      error = what + " depends on the " + rail +
              " supply, but the hardware gives none: supplies: { " + rail +
              ": <mV> }";
      return nullptr;
    }
    low = std::min(low.value_or(from.value_or(0)), from.value_or(0));
    high = std::max(high.value_or(to.value_or(0)), to.value_or(INT64_MAX));
    if ((!from || it->second >= *from) && (!to || it->second <= *to)) {
      note = " at " + rail + " " + volts(it->second);
      return entry;
    }
  }
  if (!rail.empty()) {
    error = what + " has nothing for " + rail + " " + volts(supplies.at(rail)) +
            " (it covers " + volts(*low) +
            (*high == INT64_MAX ? std::string(" and up") : " to " + volts(*high)) +
            ")";
  }
  return nullptr;
}

// The node a peripheral's own clock comes from (kernelClock:), "" when it
// runs from its bus clock.
std::string kernelClockOf(const Peripheral &p) {
  return p.declaration ? ASTQuery::valueText(
                             p.declaration->getPropertyValue("kernelClock"))
                       : std::string();
}

// One node's clockSetting: read from the hardware, or made by the solver.
struct Setting {
  std::optional<bool> enable;
  std::string select;                     // a mux's input
  std::map<std::string, int64_t> factors; // refDivider, multiplier, divide
  std::string level;                      // a regulator's level
};
using Settings = std::map<std::string, Setting>;

Setting settingFrom(const std::shared_ptr<DeclarationNode> &decl) {
  Setting s;
  s.enable = switchOf(decl->getPropertyValue("enable"));
  s.select = ASTQuery::valueText(decl->getPropertyValue("select"));
  for (const char *key : {"refDivider", "multiplier", "divide"}) {
    if (auto value = intOf(decl->getPropertyValue(key))) {
      s.factors[key] = *value;
    }
  }
  s.level = ASTQuery::valueText(decl->getPropertyValue("level"));
  return s;
}

// The node's ratings for one power level (clockRating { level: }), or for
// none ("") when level is empty.
std::vector<ASTNode> ratingsAt(const std::shared_ptr<DeclarationNode> &node,
                               const std::string &level) {
  std::vector<ASTNode> out;
  for (const auto &item : listItems(node->getPropertyValue("ratings"))) {
    if (levelOf(asDeclaration(item)) == level) {
      out.push_back(item);
    }
  }
  return out;
}

class Evaluator {
public:
  // `given` replaces the hardware's clockSettings (the solver's choice); the
  // hardware's are still checked.
  Evaluator(const ResolvedHardware &hw, ClockTreeResult &result,
            const Settings *given = nullptr)
      : m_hw(hw), m_result(result), m_supplies(suppliesOf(hw)),
        m_given(given) {}

  bool run() {
    if (!checkSupplies() || !collect() || !checkFields() ||
        !checkConsumers()) {
      return false;
    }
    for (size_t i = 0; i < m_result.nodes.size(); ++i) {
      if (!evaluate(i)) {
        return false;
      }
    }
    return chooseLevels() && core();
  }

private:
  enum class State { New, Visiting, Done };

  bool fail(const std::string &message) {
    m_result.error = m_hw.name() + ": " + message;
    return false;
  }

  bool collect() {
    for (const auto &item : listItems(m_hw.property("clockTree"))) {
      auto decl = asDeclaration(item);
      if (!decl) {
        return fail("clockTree holds something that is not a named node (" +
                    ASTQuery::valueText(item) + ")");
      }
      ClockNode node;
      node.name = decl->getName();
      node.kind = decl->getEntityType();
      node.declaration = decl;
      if (!settingKeys().count(node.kind)) {
        return fail("clockTree node " + node.name + " is a '" + node.kind +
                    "'; a node is an oscillator, crystalInput, externalClock, "
                    "pll, divider, multiplier, mux or regulator");
      }
      if (node.kind == "regulator") {
        const auto levels = levelsOf(node);
        if (levels.empty()) {
          return fail("regulator " + node.name +
                      " has no levels: levels: [powerLevel <Name> { value: }, "
                      "...], lowest first");
        }
        for (const auto &level : levels) {
          auto [it, added] =
              m_levelOwner.emplace(level->getName(), node.name);
          if (!added) {
            return fail("the power level " + level->getName() +
                        " is in both " + it->second + " and " + node.name +
                        "; give each level its own name");
          }
        }
      }
      if (node.kind == "mux") {
        node.inputs = nameList(decl->getPropertyValue("inputs"));
      } else if (node.kind == "pll" || node.kind == "divider" ||
                 node.kind == "multiplier") {
        node.inputs.push_back(
            ASTQuery::valueText(decl->getPropertyValue("input")));
      }
      m_index[node.name] = m_result.nodes.size();
      m_result.nodes.push_back(std::move(node));
    }
    m_rates.assign(m_result.nodes.size(), std::nullopt);
    m_state.assign(m_result.nodes.size(), State::New);
    for (const auto &node : m_result.nodes) {
      for (const auto &input : node.inputs) {
        if (!m_index.count(input)) {
          return fail(node.name + "'s input " +
                      (input.empty() ? std::string("is missing")
                                     : input + " is not a node of clockTree"));
        }
      }
    }
    for (const auto &item : listItems(m_hw.property("clockSettings"))) {
      auto decl = asDeclaration(item);
      if (!decl) {
        continue;
      }
      auto it = m_index.find(decl->getName());
      if (it == m_index.end()) {
        return fail("clockSetting " + decl->getName() +
                    " names no node of clockTree");
      }
      const auto &node = m_result.nodes[it->second];
      const auto &allowed = settingKeys().at(node.kind);
      for (const auto &prop : decl->getProperties()) {
        if (prop->getName() != "meta" && !allowed.count(prop->getName())) {
          std::vector<std::string> keys(allowed.begin(), allowed.end());
          return fail("clockSetting " + node.name + " gives " +
                      prop->getName() + ", which a " + node.kind +
                      " doesn't take (it takes " + joined(keys) + ")");
        }
      }
      m_settings[node.name] = settingFrom(decl);
    }
    if (m_given) {
      m_settings = *m_given;
    }
    return true;
  }

  // The tree's own data, whatever the settings: every code a field can be
  // given fits it, encode lists match, and no two written fields share a bit.
  bool checkFields() {
    struct Written {
      Field field;
      std::string what;
    };
    std::vector<Written> written;
    auto add = [&](const std::optional<Field> &f, const std::string &what) {
      if (f) {
        written.push_back({*f, what});
      }
    };
    for (const auto &node : m_result.nodes) {
      const auto &decl = node.declaration;
      for (const auto &key : factorKeys(node.kind)) {
        auto record = decl->getPropertyValue(key);
        const std::string what = node.name + "'s " + key;
        if (!checkFactorField(record, what)) {
          return false;
        }
        add(fieldOf(record), what);
      }
      if (node.kind == "mux") {
        auto select = decl->getPropertyValue("selectField");
        auto status = decl->getPropertyValue("statusField");
        for (const auto &[record, what] :
             {std::pair{select, node.name + "'s selectField"},
              std::pair{status, node.name + "'s statusField"}}) {
          if (!record) {
            continue;
          }
          const auto encode = intList(valueOf(record, "encode"));
          if (record == select && encode.size() != node.inputs.size()) {
            return fail(what + " has " + std::to_string(encode.size()) +
                        " codes in encode for " +
                        std::to_string(node.inputs.size()) +
                        " inputs; give one code per input");
          }
          auto f = fieldOf(record);
          if (!f || f->width <= 0) {
            return fail(what + " needs register:, shift: and width:");
          }
          const auto &codes =
              encode.empty() ? intList(valueOf(select, "encode")) : encode;
          for (size_t i = 0; i < codes.size(); ++i) {
            if (!f->fits(codes[i])) {
              return fail(what + " (" + f->describe() +
                          ") can't hold the code " +
                          std::to_string(codes[i]) + " for " +
                          (i < node.inputs.size() ? node.inputs[i] : "?"));
            }
          }
        }
        add(fieldOf(select), node.name + "'s selectField");
      }
      if (node.kind == "regulator") {
        const auto select = fieldOf(decl->getPropertyValue("selectField"));
        if (select && select->width <= 0) {
          return fail(node.name + "'s selectField needs register:, shift: "
                                  "and width:");
        }
        for (const auto &level : levelsOf(node)) {
          const auto code = intOf(level->getPropertyValue("value"));
          if (select && !code) {
            return fail(node.name + "'s level " + level->getName() +
                        " has no value to write to its selectField");
          }
          if (select && !select->fits(*code)) {
            return fail(node.name + "'s selectField (" + select->describe() +
                        ") can't hold the value " + std::to_string(*code) +
                        " for " + level->getName());
          }
        }
        add(select, node.name + "'s selectField");
      }
      add(bitOf(decl->getPropertyValue("enableBit")),
          node.name + "'s enableBit");
      add(bitOf(decl->getPropertyValue("bypassBit")),
          node.name + "'s bypassBit");
    }
    for (size_t i = 0; i < written.size(); ++i) {
      for (size_t j = i + 1; j < written.size(); ++j) {
        const auto &a = written[i], &b = written[j];
        const uint64_t shared = a.field.mask() & b.field.mask();
        if (a.field.address == b.field.address && shared) {
          return fail(a.what + " and " + b.what + " share bits " +
                      hex(shared) + " of " + hex(a.field.address));
        }
      }
    }
    return true;
  }

  bool checkFactorField(const ASTNode &record, const std::string &what) {
    if (!record) {
      return true;
    }
    const auto values = intList(valueOf(record, "values"));
    const auto encode = intList(valueOf(record, "encode"));
    if (!encode.empty() && encode.size() != values.size()) {
      return fail(what + " has " + std::to_string(encode.size()) +
                  " codes in encode for " + std::to_string(values.size()) +
                  " values; give one code per value");
    }
    auto f = fieldOf(record);
    if (!f) {
      return true; // described only: nothing writes it
    }
    if (f->width <= 0) {
      return fail(what + " has a register but no width");
    }
    std::vector<int64_t> allowed = values;
    if (allowed.empty()) {
      for (const char *key : {"min", "max"}) {
        if (auto v = intOf(valueOf(record, key))) {
          allowed.push_back(*v);
        }
      }
    }
    for (int64_t value : allowed) {
      auto code = codeFor(record, value);
      if (!code || !f->fits(*code)) {
        return fail(what + " (" + f->describe() + ") can't hold the code " +
                    (code ? std::to_string(*code) : std::string("?")) +
                    " for " + std::to_string(value));
      }
    }
    return true;
  }

  // The board's supplies are within what the chip runs from:
  // supplyLimits: { vdd: { min: 1800 max: 5500 } }.
  bool checkSupplies() {
    for (const auto &rail : m_hw.recordKeys("supplyLimits")) {
      auto limit = m_hw.recordValue("supplyLimits", rail);
      auto min = intOf(valueOf(limit, "min"));
      auto max = intOf(valueOf(limit, "max"));
      auto it = m_supplies.find(rail);
      if (it == m_supplies.end()) {
        return fail("supplyLimits names " + rail +
                    ", but the hardware gives no supplies: { " + rail +
                    ": <mV> }");
      }
      if ((min && it->second < *min) || (max && it->second > *max)) {
        return fail(rail + " is " + volts(it->second) + ", outside the " +
                    (min ? volts(*min) : std::string("0 V")) + " to " +
                    (max ? volts(*max) : std::string("any")) +
                    " the chip runs from (supplyLimits)");
      }
    }
    return true;
  }

  // Every peripheral that names its clock names a node of the tree.
  bool checkConsumers() {
    if (m_result.nodes.empty()) {
      return true;
    }
    for (const auto &p : m_hw.peripherals()) {
      if (!p.clock.empty() && !m_index.count(p.clock)) {
        return fail(p.name + "'s clock " + p.clock +
                    " is not a node of clockTree");
      }
      const std::string kernel = kernelClockOf(p);
      if (!kernel.empty() && !m_index.count(kernel)) {
        return fail(p.name + "'s kernelClock " + kernel +
                    " is not a node of clockTree");
      }
    }
    return true;
  }

  const Setting *settingOf(const ClockNode &node) const {
    auto it = m_settings.find(node.name);
    return it == m_settings.end() ? nullptr : &it->second;
  }

  // A factor's setting, checked against its limits { min: max: values: }.
  // Fails when it is missing or outside them.
  bool factor(ClockNode &node, const std::string &key, int64_t &out) {
    auto limits = node.declaration->getPropertyValue(key);
    std::optional<int64_t> value;
    if (const Setting *s = settingOf(node)) {
      auto it = s->factors.find(key);
      if (it != s->factors.end()) {
        value = it->second;
      }
    }
    if (!value) {
      return fail(node.name + " needs its " + key + ": clockSetting " +
                  node.name + " { " + key + ": }");
    }
    out = *value;
    auto min = intOf(valueOf(limits, "min"));
    auto max = intOf(valueOf(limits, "max"));
    if ((min && out < *min) || (max && out > *max)) {
      return fail(node.name + "'s " + key + " is " + std::to_string(out) +
                  ", outside " + (min ? std::to_string(*min) : "0") + " to " +
                  (max ? std::to_string(*max) : "any"));
    }
    const auto values = intList(valueOf(limits, "values"));
    if (!values.empty() &&
        std::find(values.begin(), values.end(), out) == values.end()) {
      std::vector<std::string> allowed;
      for (int64_t v : values) {
        allowed.push_back(std::to_string(v));
      }
      return fail(node.name + "'s " + key + " is " + std::to_string(out) +
                  ", not one of " + joined(allowed));
    }
    if (out <= 0) {
      return fail(node.name + "'s " + key + " must be positive");
    }
    node.factors[key] = out;
    return true;
  }

  // A multiplier's when: { node: Pclk1 notEqual: 1 }: whether that divider's
  // divide is not that value (the STM32 rule that APB timers run at twice
  // the bus clock unless the bus is undivided).
  bool holds(const ClockNode &node, bool &applies) {
    const ASTNode when = node.declaration->getPropertyValue("when");
    if (!asDeclaration(when)) {
      return true;
    }
    const std::string name = ASTQuery::valueText(valueOf(when, "node"));
    auto it = m_index.find(name);
    if (it == m_index.end() || m_result.nodes[it->second].kind != "divider") {
      return fail(node.name + "'s when names " +
                  (name.empty() ? std::string("no node") : name) +
                  "; it takes a divider: when: { node: <divider> notEqual: 1 }");
    }
    if (!evaluate(it->second)) {
      return false;
    }
    const auto &divider = m_result.nodes[it->second];
    auto by = divider.factors.find("divide");
    const auto notEqual = intOf(valueOf(when, "notEqual"));
    if (!notEqual) {
      return fail(node.name + "'s when needs notEqual: <divide>");
    }
    applies = by != divider.factors.end() && by->second != *notEqual;
    return true;
  }

  // A frequency against the min and max of a record: { min: max: } or the
  // node itself.
  bool range(const ASTNode &record, const Rate &rate, const std::string &what,
             const std::string &note = "") {
    const std::string message = exceeds(record, rate, what, note);
    return message.empty() || fail(message);
  }

  // What is wrong with a frequency against { min: max: }, "" when nothing.
  static std::string exceeds(const ASTNode &record, const Rate &rate,
                             const std::string &what, const std::string &note) {
    auto min = intOf(valueOf(record, "min"));
    auto max = intOf(valueOf(record, "max"));
    if (max && rate.above(*max)) {
      return what + " is " + hz(rate) + ", above its max of " + hz(*max) + note;
    }
    if (min && rate.below(*min)) {
      return what + " is " + hz(rate) + ", below its min of " + hz(*min) + note;
    }
    return "";
  }

  static std::vector<ASTNode> ratingsAt(const ClockNode &node,
                                        const std::string &level) {
    return strd::ratingsAt(node.declaration, level);
  }

  // The node's ratings that depend on the supply (clockRating { supply: from:
  // to: min: max: }): the one for the board's voltage applies as well.
  // Ratings for a power level are checked when the level is chosen.
  bool rated(const ClockNode &node, const Rate &rate) {
    for (const auto &item :
         listItems(node.declaration->getPropertyValue("ratings"))) {
      const std::string level = levelOf(asDeclaration(item));
      if (!level.empty() && !m_levelOwner.count(level)) {
        return fail(node.name + "'s clockRating names the power level " +
                    level + ", which no regulator of clockTree has");
      }
    }
    const auto ratings = ratingsAt(node, "");
    if (ratings.empty()) {
      return true;
    }
    std::string note, error;
    auto rating = forSupply(ratings, m_supplies, node.name, note, error);
    if (!rating) {
      return fail(error);
    }
    return range(rating, rate, node.name, note);
  }

  // The node's frequency from its input's, or the reason it has none.
  bool evaluate(size_t index) {
    if (m_state[index] == State::Done) {
      return true;
    }
    ClockNode &node = m_result.nodes[index];
    if (m_state[index] == State::Visiting) {
      return fail("clockTree has a loop through " + node.name);
    }
    m_state[index] = State::Visiting;
    if (!compute(index)) {
      return false;
    }
    if (node.kind == "oscillator" || node.kind == "crystalInput" ||
        node.kind == "externalClock") {
      node.accuracyPpm = intOf(node.declaration->getPropertyValue("accuracy"));
    } else {
      const std::string from = node.kind == "mux"       ? node.selected
                               : node.inputs.empty() ? std::string()
                                                     : node.inputs[0];
      if (!from.empty()) {
        node.accuracyPpm = m_result.nodes[m_index.at(from)].accuracyPpm;
      }
    }
    if (const auto &rate = m_rates[index]) {
      if (!range(node.declaration, *rate, node.name) || !rated(node, *rate)) {
        return false;
      }
      node.hz = rate->rounded();
      node.exact = rate->whole();
    }
    m_state[index] = State::Done;
    return true;
  }

  // The input's frequency; nothing, with the node's `why` set, when it has
  // none. `failed` is set when evaluating it failed.
  std::optional<Rate> input(ClockNode &node, const std::string &name,
                            bool &failed) {
    const size_t i = m_index.at(name);
    if (!evaluate(i)) {
      failed = true;
      return std::nullopt;
    }
    if (!m_rates[i]) {
      node.why = m_result.nodes[i].why;
      node.needsBoard = m_result.nodes[i].needsBoard;
    }
    return m_rates[i];
  }

  bool compute(size_t index) {
    ClockNode &node = m_result.nodes[index];
    std::optional<Rate> &out = m_rates[index];
    const Setting *given = settingOf(node);
    if (given && given->enable == false) {
      node.why = node.name + " is off (clockSetting " + node.name +
                 " { enable: off })";
      return true;
    }
    const auto &decl = node.declaration;
    bool failed = false;
    if (node.kind == "regulator") {
      node.why = node.name + " is a regulator, not a clock";
      return true;
    }
    if (node.kind == "oscillator") {
      auto f = intOf(decl->getPropertyValue("frequency"));
      if (!f || *f <= 0) {
        return fail(node.name + " needs its frequency in Hz");
      }
      out = Rate::of(*f);
    } else if (node.kind == "crystalInput" || node.kind == "externalClock") {
      // fitted: off says the board has nothing there; a string says what it
      // takes to connect it (a solder bridge).
      const ASTNode fitted = decl->getPropertyValue("fitted");
      if (switchOf(fitted) == false) {
        node.why = node.name + " is not fitted on this board (" + node.name +
                   " { fitted: off })";
        return true;
      }
      if (fitted && fitted->getNodeType() == AST::String) {
        node.condition =
            std::static_pointer_cast<ValueNode>(fitted)->getStringValue();
      }
      auto f = intOf(decl->getPropertyValue("frequency"));
      if (f && *f > 0) {
        out = Rate::of(*f);
      } else {
        node.why = node.name + " has no frequency: the board gives it with "
                               "clockTree: [" + node.kind + " " +
                   node.name + " { frequency: <Hz> }]";
        node.needsBoard = true;
      }
    } else if (node.kind == "mux") {
      const std::string picked = given ? given->select : std::string();
      if (picked.empty()) {
        node.why = node.name + " selects no input (clockSetting " + node.name +
                   " { select: })";
        return true;
      }
      if (std::find(node.inputs.begin(), node.inputs.end(), picked) ==
          node.inputs.end()) {
        return fail(node.name + " selects " + picked +
                    ", which is not one of its inputs (" +
                    joined(node.inputs) + ")");
      }
      node.selected = picked;
      out = input(node, picked, failed);
    } else if (node.kind == "divider") {
      auto in = input(node, node.inputs[0], failed);
      if (!in) {
        return !failed;
      }
      int64_t by = 0;
      if (!factor(node, "divide", by)) {
        return false;
      }
      out = in->dividedBy(by);
    } else if (node.kind == "multiplier") {
      auto in = input(node, node.inputs[0], failed);
      if (!in) {
        return !failed;
      }
      auto by = intOf(decl->getPropertyValue("factor"));
      if (!by || *by <= 0) {
        return fail(node.name + " needs a positive factor:");
      }
      bool applies = true;
      if (!holds(node, applies)) {
        return false;
      }
      node.factors["factor"] = applies ? *by : 1;
      out = in->times(applies ? *by : 1);
    } else if (node.kind == "pll") {
      auto in = input(node, node.inputs[0], failed);
      if (!in) {
        return !failed;
      }
      Rate ref = *in;
      if (decl->getPropertyValue("refDivider")) {
        int64_t m = 0;
        if (!factor(node, "refDivider", m)) {
          return false;
        }
        ref = in->dividedBy(m);
      }
      int64_t n = 0;
      if (!factor(node, "multiplier", n)) {
        return false;
      }
      node.referenceHz = ref.rounded();
      if (!range(decl->getPropertyValue("vcoIn"), ref,
                 node.name + "'s input after refDivider") ||
          !range(decl->getPropertyValue("vcoOut"), ref.times(n),
                 node.name + "'s VCO")) {
        return false;
      }
      out = ref.times(n);
    }
    return !failed;
  }

  // Each regulator's level: the one a clockSetting names, else the lowest
  // whose ratings hold for every node with a clock.
  bool chooseLevels() {
    for (auto &reg : m_result.nodes) {
      if (reg.kind != "regulator") {
        continue;
      }
      const auto levels = levelsOf(reg);
      const Setting *given = settingOf(reg);
      const std::string forced = given ? given->level : std::string();
      if (!forced.empty() && !levelNamed(reg, forced)) {
        std::vector<std::string> names;
        for (const auto &level : levels) {
          names.push_back(level->getName());
        }
        return fail("clockSetting " + reg.name + " names the level " + forced +
                    ", which " + reg.name + " doesn't have (" + joined(names) +
                    ")");
      }
      std::vector<std::string> reasons;
      for (const auto &level : levels) {
        if (!forced.empty() && level->getName() != forced) {
          continue;
        }
        const std::string why = ruledOut(level->getName());
        if (why.empty()) {
          reg.selected = level->getName();
          if (auto code = intOf(level->getPropertyValue("value"))) {
            reg.factors["value"] = *code;
          }
          break;
        }
        reasons.push_back(level->getName() + ": " + why);
      }
      if (reg.selected.empty()) {
        std::string list;
        for (const auto &reason : reasons) {
          list += (list.empty() ? "" : "; ") + reason;
        }
        return fail(forced.empty()
                        ? "no power level of " + reg.name +
                              " runs these clocks (" + list + ")"
                        : "clockSetting " + reg.name + " { level: " + forced +
                              " } can't run these clocks (" + list + ")");
      }
    }
    return true;
  }

  // Why a power level can't run the clocks: the first node whose ratings
  // for that level don't hold. "" when they all do.
  std::string ruledOut(const std::string &level) {
    for (size_t i = 0; i < m_result.nodes.size(); ++i) {
      const ClockNode &node = m_result.nodes[i];
      const auto entries = ratingsAt(node, level);
      if (!m_rates[i] || entries.empty()) {
        continue;
      }
      std::string note, error;
      auto rating = forSupply(entries, m_supplies,
                              node.name + " at " + level, note, error);
      if (!rating) {
        return error;
      }
      const std::string message =
          exceeds(rating, *m_rates[i], node.name, " at " + level + note);
      if (!message.empty()) {
        return message;
      }
    }
    return "";
  }

  bool core() {
    m_result.coreClock = ASTQuery::valueText(m_hw.property("coreClock"));
    if (m_result.coreClock.empty()) {
      return true;
    }
    auto it = m_index.find(m_result.coreClock);
    if (it == m_index.end()) {
      return fail("coreClock " + m_result.coreClock +
                  " is not a node of clockTree");
    }
    const ClockNode &node = m_result.nodes[it->second];
    const auto &rate = m_rates[it->second];
    if (!rate) {
      m_result.needsBoard = node.needsBoard;
      return fail("the core clock " + node.name + " has no clock: " +
                  node.why);
    }
    if (!rate->whole()) {
      return fail("the core clock " + node.name + " is " + hz(*rate) +
                  ", not a whole number of Hz; programs are told the core "
                  "clock in Hz, so choose factors that divide evenly");
    }
    m_result.coreHz = rate->num;
    for (const auto &condition : m_result.conditions(node.name)) {
      m_result.warnings.push_back(m_hw.name() + ": " + condition);
    }
    return true;
  }

  const ResolvedHardware &m_hw;
  ClockTreeResult &m_result;
  std::map<std::string, size_t> m_index;
  std::vector<State> m_state;
  std::vector<std::optional<Rate>> m_rates;
  Settings m_settings;
  std::map<std::string, int64_t> m_supplies;
  const Settings *m_given = nullptr;
  std::map<std::string, std::string> m_levelOwner; // level -> regulator
};

// Turns a clockSequence into register operations.
// The muxes a selectInput names: node:, or nodes: for several written
// together.
std::vector<std::string>
selectedMuxes(const std::shared_ptr<DeclarationNode> &step) {
  auto names = nameList(step->getPropertyValue("nodes"));
  const std::string one = ASTQuery::valueText(step->getPropertyValue("node"));
  if (!one.empty()) {
    names.insert(names.begin(), one);
  }
  return names;
}

// The nodes a clockSequence uses besides the core clock: those setDividers,
// timedWrite and callDriver write and the muxes selectInput sets, inside a
// whenFaster too.
void sequenceRoots(const std::vector<ASTNode> &steps,
                   std::vector<std::string> &out) {
  for (const auto &step : steps) {
    auto decl = asDeclaration(step);
    if (!decl) {
      continue;
    }
    const std::string &type = decl->getEntityType();
    if (type == "setDividers" || type == "timedWrite" ||
        type == "callDriver") {
      for (const auto &name : nameList(decl->getPropertyValue("nodes"))) {
        out.push_back(name);
      }
    } else if (type == "selectInput") {
      for (const auto &name : selectedMuxes(decl)) {
        out.push_back(name);
      }
    } else if (type == "whenFaster") {
      sequenceRoots(listItems(decl->getPropertyValue("steps")), out);
    }
  }
}

class Planner {
public:
  Planner(const ResolvedHardware &hw, const ClockTreeResult &tree,
          ClockStartPlan &plan)
      : m_hw(hw), m_tree(tree), m_plan(plan) {}

  bool run() {
    if (!m_tree.ok) {
      return fail("the clock tree has errors: " + m_tree.error);
    }
    const auto steps = listItems(m_hw.property("clockSequence"));
    markUsed(m_tree.coreClock);
    findRoots(steps);
    if (!checkOrder(steps)) {
      return false;
    }
    for (const auto &step : steps) {
      if (!run(step)) {
        return false;
      }
    }
    return true;
  }

private:
  // Writes to one register within a step, merged into one read-modify-write.
  struct Pending {
    std::vector<int64_t> order;
    std::map<int64_t, std::pair<uint64_t, uint64_t>> bits; // clear, set
    std::map<int64_t, std::vector<std::string>> labels;     // what wrote it
    void write(const Field &f, int64_t code, const std::string &label) {
      auto &entry = slot(f.address);
      entry.first |= f.mask();
      entry.second = (entry.second & ~f.mask()) | (uint64_t(code) << f.shift);
      auto &names = labels[f.address];
      if (std::find(names.begin(), names.end(), label) == names.end()) {
        names.push_back(label);
      }
    }
    void writeBit(const Field &f, bool on, const std::string &label) {
      write(f, on ? 1 : 0, label);
    }
    std::pair<uint64_t, uint64_t> &slot(int64_t address) {
      if (!bits.count(address)) {
        order.push_back(address);
      }
      return bits[address];
    }
  };

  bool fail(const std::string &message) {
    m_plan.error = m_hw.name() + ": " + message;
    return false;
  }

  void modify(int64_t address, uint64_t clear, uint64_t set,
              const std::string &reason) {
    m_plan.operations.push_back(
        {ClockOperation::Kind::Modify, address, clear, set, reason});
  }
  void wait(int64_t address, uint64_t mask, uint64_t value,
            const std::string &reason) {
    m_plan.operations.push_back(
        {ClockOperation::Kind::Wait, address, mask, value, reason});
  }
  // One read-modify-write per register, named after what it writes.
  void flush(const Pending &pending) {
    for (int64_t address : pending.order) {
      const auto &[clear, set] = pending.bits.at(address);
      modify(address, clear, set, joined(pending.labels.at(address)));
    }
  }

  // The nodes a clock reaches the core or a named divider or mux through:
  // each mux's selected input, each pll's and divider's input.
  void markUsed(const std::string &name) {
    const ClockNode *node = m_tree.node(name);
    if (!node || !node->hz || !m_used.insert(name).second) {
      return;
    }
    if (node->kind == "mux") {
      markUsed(node->selected);
    } else {
      for (const auto &input : node->inputs) {
        markUsed(input);
      }
    }
  }

  static std::vector<std::string>
  selected(const std::shared_ptr<DeclarationNode> &step) {
    return selectedMuxes(step);
  }

  void findRoots(const std::vector<ASTNode> &steps) {
    std::vector<std::string> roots;
    sequenceRoots(steps, roots);
    for (const auto &name : roots) {
      markUsed(name);
    }
  }

  // The nodes a clock comes through, itself included, following each mux's
  // choice.
  void path(const std::string &name, std::set<std::string> &out) const {
    const ClockNode *n = m_tree.node(name);
    if (!n || !out.insert(name).second) {
      return;
    }
    if (n->kind == "mux") {
      if (!n->selected.empty()) {
        path(n->selected, out);
      }
    } else {
      for (const auto &input : n->inputs) {
        path(input, out);
      }
    }
  }

  // The steps in order, those inside a whenFaster in its place.
  static void flatten(const std::vector<ASTNode> &steps,
                      std::vector<std::shared_ptr<DeclarationNode>> &out) {
    for (const auto &item : steps) {
      if (auto decl = asDeclaration(item)) {
        out.push_back(decl);
        if (decl->getEntityType() == "whenFaster") {
          flatten(listItems(decl->getPropertyValue("steps")), out);
        }
      }
    }
  }

  static std::string describe(const std::shared_ptr<DeclarationNode> &step) {
    for (const char *key : {"node", "clock", "name", "function"}) {
      const std::string name =
          ASTQuery::valueText(step->getPropertyValue(key));
      if (!name.empty()) {
        return step->getEntityType() + " " + name;
      }
    }
    return step->getEntityType();
  }

  // The sequence as a whole, before any operation is planned. Every used
  // node that must be started or written is; nothing switches to a clock
  // before the steps that start it; and what prepares for a clock (wait
  // states, over-drive) comes before any step that changes it. This is what
  // makes a clockSequence safe to run, whatever the chip.
  bool checkOrder(const std::vector<ASTNode> &steps) {
    std::vector<std::shared_ptr<DeclarationNode>> flat;
    flatten(steps, flat);
    std::map<std::string, size_t> started, written, entered, finished;
    std::vector<std::pair<size_t, std::string>> changes, starts;
    std::vector<size_t> levelSteps;
    for (size_t i = 0; i < flat.size(); ++i) {
      const auto &step = flat[i];
      const std::string &type = step->getEntityType();
      const std::string target =
          ASTQuery::valueText(step->getPropertyValue("node"));
      if (type == "startClock") {
        started.emplace(target, i);
      } else if (type == "configurePll") {
        started.emplace(target, i);
        written.emplace(target, i);
        for (const auto &name : nameList(step->getPropertyValue("with"))) {
          written.emplace(name, i);
          started.emplace(name, i); // an output's enableBit
        }
      } else if (type == "setDividers" || type == "timedWrite") {
        for (const auto &name : nameList(step->getPropertyValue("nodes"))) {
          written.emplace(name, i);
          changes.push_back({i, name});
        }
      } else if (type == "callDriver") {
        // The framework's function starts and sets these nodes.
        for (const auto &name : nameList(step->getPropertyValue("nodes"))) {
          started.emplace(name, i);
          written.emplace(name, i);
          changes.push_back({i, name});
          starts.push_back({i, name});
        }
      } else if (type == "selectInput") {
        for (const auto &name : selected(step)) {
          written.emplace(name, i);
          changes.push_back({i, name});
        }
      } else if (type == "sdkDefine") {
        // A library starts this node and sets it.
        started.emplace(target, i);
        written.emplace(target, i);
      } else if (type == "setPowerLevel" || type == "finishPowerLevel") {
        levelSteps.push_back(i);
        (type == "setPowerLevel" ? entered : finished).emplace(target, i);
      }
      if (type == "startClock" || type == "configurePll") {
        starts.push_back({i, target});
        for (const auto &name : nameList(step->getPropertyValue("with"))) {
          starts.push_back({i, name});
        }
      }
    }

    // Every regulator's level is entered, its finish steps taken after.
    for (const auto &n : m_tree.nodes) {
      if (n.kind != "regulator") {
        continue;
      }
      auto level = levelNamed(n, n.selected);
      const bool sdk = written.count(n.name) > 0;
      auto set = entered.find(n.name);
      if (set == entered.end() && !sdk) {
        return fail(n.name + " has power levels but no step enters one: add "
                             "setPowerLevel { node: " + n.name +
                    " } to clockSequence");
      }
      auto finish = finished.find(n.name);
      if (level && !listItems(level->getPropertyValue("finish")).empty() &&
          finish == finished.end()) {
        return fail(n.name + "'s level " + n.selected +
                    " has finish steps but no step takes them: add "
                    "finishPowerLevel { node: " + n.name +
                    " } to clockSequence");
      }
      if (finish != finished.end() && set != entered.end() &&
          finish->second < set->second) {
        return fail("finishPowerLevel " + n.name + " comes before "
                    "setPowerLevel " + n.name + "; move it after");
      }
    }
    // The nodes whose ratings depend on a level.
    std::set<std::string> levelRated;
    for (const auto &n : m_tree.nodes) {
      for (const auto &item :
           listItems(n.declaration->getPropertyValue("ratings"))) {
        if (!levelOf(asDeclaration(item)).empty()) {
          levelRated.insert(n.name);
        }
      }
    }

    for (const auto &n : m_tree.nodes) {
      if (!m_used.count(n.name)) {
        continue;
      }
      const auto &decl = n.declaration;
      if (bitOf(decl->getPropertyValue("enableBit")) &&
          !started.count(n.name)) {
        return fail(n.name + " is used but no step starts it: add " +
                    (n.kind == "pll" ? "configurePll { node: " + n.name + " }"
                     : n.kind == "divider"
                         ? "it to the with of the configurePll of its PLL"
                         : "startClock { node: " + n.name + " }") +
                    " to clockSequence");
      }
      bool hasField = false;
      for (const auto &key : factorKeys(n.kind)) {
        hasField = hasField || fieldOf(decl->getPropertyValue(key));
      }
      if (n.kind == "mux") {
        hasField = bool(fieldOf(decl->getPropertyValue("selectField")));
      }
      if (hasField && !written.count(n.name)) {
        return fail(n.name + " is used but no step writes its setting: add " +
                    (n.kind == "mux"
                         ? "selectInput { node: " + n.name + " }"
                     : n.kind == "pll"
                         ? "configurePll { node: " + n.name + " }"
                         : "it to setDividers") +
                    " to clockSequence");
      }
    }

    for (size_t i = 0; i < flat.size(); ++i) {
      const auto &step = flat[i];
      const std::string &type = step->getEntityType();
      std::vector<const ClockNode *> targets;
      if (type == "selectInput") {
        for (const auto &name : selected(step)) {
          targets.push_back(m_tree.node(name));
        }
      } else if (type == "configurePll") {
        targets.push_back(
            m_tree.node(ASTQuery::valueText(step->getPropertyValue("node"))));
      }
      for (const ClockNode *n : targets) {
        if (!n || !used(*n)) {
          continue;
        }
        std::set<std::string> feeds;
        if (type == "selectInput") {
          path(n->selected, feeds);
        } else {
          for (const auto &input : n->inputs) {
            path(input, feeds);
          }
        }
        for (const auto &x : feeds) {
          auto s = started.find(x);
          auto w = written.find(x);
          const bool late = (s != started.end() && s->second > i) ||
                            (w != written.end() && w->second > i) ||
                            (type == "selectInput" && s != started.end() &&
                             s->second == i);
          if (late) {
            const size_t at = std::max(s != started.end() ? s->second : 0,
                                       w != written.end() ? w->second : 0);
            return fail(describe(step) + " runs from " + x +
                        " before " + describe(flat[at]) +
                        " sets it up; move it after");
          }
        }
      }
      if (type == "setWaitStates" || type == "whenFaster") {
        std::set<std::string> feeds;
        path(ASTQuery::valueText(step->getPropertyValue("clock")), feeds);
        for (const auto &[at, name] : changes) {
          if (at < i && feeds.count(name)) {
            return fail(describe(step) + " comes after " + describe(flat[at]) +
                        ", which changes " + name +
                        "; prepare for a clock before it goes up");
          }
        }
      }
    }

    // A power level is entered before any step changes a clock its ratings
    // limit: a divider or mux on the path to a rated node, or a rated node
    // itself started.
    std::set<std::string> feedRated;
    for (const auto &name : levelRated) {
      path(name, feedRated);
    }
    for (size_t i : levelSteps) {
      for (const auto &[at, name] : changes) {
        if (at < i && feedRated.count(name)) {
          return fail(describe(flat[i]) + " comes after " + describe(flat[at]) +
                      ", which changes " + name +
                      "; enter the power level before the clocks it limits "
                      "change");
        }
      }
      for (const auto &[at, name] : starts) {
        if (at < i && levelRated.count(name)) {
          return fail(describe(flat[i]) + " comes after " + describe(flat[at]) +
                      ", which starts " + name +
                      "; enter the power level before the clocks it limits "
                      "change");
        }
      }
    }
    return true;
  }

  const ClockNode *node(const std::shared_ptr<DeclarationNode> &step,
                        const std::string &key,
                        const std::vector<std::string> &kinds) {
    const std::string name = ASTQuery::valueText(step->getPropertyValue(key));
    const ClockNode *n = m_tree.node(name);
    if (!n) {
      fail(step->getEntityType() + "'s " + key + " " +
           (name.empty() ? std::string("is missing")
                         : name + " is not a node of clockTree"));
      return nullptr;
    }
    if (std::find(kinds.begin(), kinds.end(), n->kind) == kinds.end()) {
      fail(step->getEntityType() + " " + name + ": " + name + " is a " +
           n->kind + ", not " + joined(kinds));
      return nullptr;
    }
    return n;
  }

  bool used(const ClockNode &n) const { return m_used.count(n.name) > 0; }

  // Whether a regulator of the tree has this level, and whether it is the
  // one chosen.
  bool isLevel(const std::string &level) const {
    for (const auto &n : m_tree.nodes) {
      if (n.kind == "regulator" && levelNamed(n, level)) {
        return true;
      }
    }
    return false;
  }
  bool chosen(const std::string &level) const {
    for (const auto &n : m_tree.nodes) {
      if (n.kind == "regulator" && n.selected == level) {
        return true;
      }
    }
    return false;
  }

  // A factor's code in its field.
  bool factorCode(const ClockNode &n, const std::string &key,
                  Pending &pending, const std::string &label = "") {
    auto record = n.declaration->getPropertyValue(key);
    auto value = n.factors.find(key);
    if (!record || value == n.factors.end()) {
      return true;
    }
    auto f = fieldOf(record);
    if (!f) {
      return fail(n.name + "'s " + key +
                  " has no register: give clockField { register: shift: "
                  "width: }");
    }
    auto code = codeFor(record, value->second);
    if (!code || !f->fits(*code)) {
      return fail(n.name + "'s " + key + " " + std::to_string(value->second) +
                  " has no code that fits " + f->describe());
    }
    pending.write(*f, *code, label.empty() ? n.name : label);
    return true;
  }

  bool selectCode(const ClockNode &n, Pending &pending, int64_t &code,
                  std::optional<Field> &status, const std::string &label) {
    auto record = n.declaration->getPropertyValue("selectField");
    auto f = fieldOf(record);
    if (!f) {
      return fail(n.name + " has no selectField to write its choice to");
    }
    const auto encode = intList(valueOf(record, "encode"));
    auto it = std::find(n.inputs.begin(), n.inputs.end(), n.selected);
    code = encode[size_t(it - n.inputs.begin())];
    pending.write(*f, code, label);
    status = fieldOf(n.declaration->getPropertyValue("statusField"));
    return true;
  }

  std::optional<Field> bit(const ClockNode &n, const std::string &key) {
    return bitOf(n.declaration->getPropertyValue(key));
  }

  bool run(const ASTNode &item) {
    auto step = asDeclaration(item);
    if (!step) {
      return fail("clockSequence holds something that is not a step");
    }
    const std::string &type = step->getEntityType();
    if (type == "startClock") {
      const ClockNode *n = node(step, "node", {"oscillator", "crystalInput", "externalClock"});
      if (!n) {
        return false;
      }
      if (!used(*n)) {
        return true;
      }
      if (switchOf(n->declaration->getPropertyValue("bypass")) == true) {
        auto b = bit(*n, "bypassBit");
        if (!b) {
          return fail(n->name + " is bypassed but has no bypassBit");
        }
        modify(b->address, 0, b->mask(), n->name + ": take a clock signal");
      }
      if (auto e = bit(*n, "enableBit")) {
        modify(e->address, 0, e->mask(), n->name + ": on");
      }
      if (auto r = bit(*n, "readyBit")) {
        wait(r->address, r->mask(), r->mask(), n->name + ": wait until ready");
      }
      return true;
    }
    if (type == "configurePll") {
      const ClockNode *n = node(step, "node", {"pll"});
      if (!n) {
        return false;
      }
      if (!used(*n)) {
        return true;
      }
      auto e = bit(*n, "enableBit");
      auto r = bit(*n, "readyBit");
      if (!e || !r) {
        return fail(n->name + " needs an enableBit and a readyBit to be "
                              "configured");
      }
      modify(e->address, e->mask(), 0, n->name + ": off");
      wait(r->address, r->mask(), 0, n->name + ": wait until stopped");
      Pending pending;
      if (!factorCode(*n, "refDivider", pending) ||
          !factorCode(*n, "multiplier", pending)) {
        return false;
      }
      for (const auto &name : nameList(step->getPropertyValue("with"))) {
        const ClockNode *w = m_tree.node(name);
        if (!w || (w->kind != "mux" && w->kind != "divider")) {
          return fail("configurePll " + n->name + " with " + name +
                      ": not a mux or divider of clockTree");
        }
        if (w->kind == "mux") {
          int64_t code = 0;
          std::optional<Field> status;
          if (w->hz &&
              !selectCode(*w, pending, code, status,
                          w->name + " " + w->selected)) {
            return false;
          }
          continue;
        }
        auto enable = bit(*w, "enableBit");
        if (w->hz) {
          if (!factorCode(*w, "divide", pending)) {
            return false;
          }
          if (enable) {
            pending.writeBit(*enable, true, w->name);
          }
        } else if (enable) {
          pending.writeBit(*enable, false, w->name + " off");
        }
      }
      flush(pending);
      modify(e->address, 0, e->mask(), n->name + ": on");
      wait(r->address, r->mask(), r->mask(), n->name + ": wait until locked");
      return true;
    }
    if (type == "setDividers") {
      Pending pending;
      for (const auto &name : nameList(step->getPropertyValue("nodes"))) {
        const ClockNode *n = m_tree.node(name);
        if (!n || n->kind != "divider") {
          return fail("setDividers " + name + ": not a divider of clockTree");
        }
        if (n->hz) {
          const std::string label =
              name + " / " + std::to_string(n->factors.at("divide"));
          if (!factorCode(*n, "divide", pending, label)) {
            return false;
          }
        }
      }
      flush(pending);
      return true;
    }
    if (type == "selectInput") {
      const auto names = selected(step);
      if (names.empty()) {
        return fail("selectInput needs node: <mux> or nodes: [<mux>, ...]");
      }
      // The choices are written together, one write per register, then
      // each waits for its statusField.
      Pending pending;
      std::vector<std::pair<const ClockNode *, std::pair<int64_t, Field>>>
          waits;
      for (const auto &name : names) {
        const ClockNode *n = m_tree.node(name);
        if (!n || n->kind != "mux") {
          return fail("selectInput " + name + ": not a mux of clockTree");
        }
        if (!n->hz) {
          continue;
        }
        int64_t code = 0;
        std::optional<Field> status;
        if (!selectCode(*n, pending, code, status,
                        n->name + ": " + n->selected)) {
          return false;
        }
        if (status) {
          waits.push_back({n, {code, *status}});
        }
      }
      flush(pending);
      for (const auto &[n, codeAndField] : waits) {
        const auto &[code, status] = codeAndField;
        wait(status.address, status.mask(), uint64_t(code) << status.shift,
             n->name + ": wait until it runs from " + n->selected);
      }
      return true;
    }
    if (type == "setWaitStates") {
      const ClockNode *n = node(step, "clock",
                                {"oscillator", "crystalInput", "externalClock", "pll",
                                 "divider", "multiplier", "mux"});
      if (!n) {
        return false;
      }
      if (!n->hz) {
        return fail("setWaitStates: " + n->name + " has no clock: " + n->why);
      }
      // The table for the board's supply when the step has tables, else
      // its own upTo.
      std::vector<int64_t> upTo = intList(step->getPropertyValue("upTo"));
      std::string note;
      // Tables for a power level apply only at that level.
      std::vector<ASTNode> tables;
      std::string atLevel;
      for (const auto &item : listItems(step->getPropertyValue("tables"))) {
        const std::string level = levelOf(asDeclaration(item));
        if (!level.empty() && !isLevel(level)) {
          return fail("setWaitStates' waitStateTable names the power level " +
                      level + ", which no regulator of clockTree has");
        }
        if (level.empty() || chosen(level)) {
          tables.push_back(item);
          atLevel = level.empty() ? atLevel : " at " + level;
        }
      }
      if (tables.empty() && !listItems(step->getPropertyValue("tables")).empty()) {
        return fail("setWaitStates for " + n->name +
                    " has no waitStateTable for the chosen power level");
      }
      if (!tables.empty()) {
        std::string error;
        auto table = forSupply(tables, suppliesOf(m_hw),
                               "setWaitStates for " + n->name + atLevel, note,
                               error);
        if (!table) {
          return fail(error);
        }
        note = (levelOf(table).empty() ? "" : " at " + levelOf(table)) + note;
        upTo = intList(table->getPropertyValue("upTo"));
      }
      auto it = std::find_if(upTo.begin(), upTo.end(),
                             [&](int64_t limit) { return *n->hz <= limit; });
      if (it == upTo.end()) {
        return fail(n->name + " runs at " + hz(*n->hz) +
                    ", faster than setWaitStates allows (up to " +
                    (upTo.empty() ? std::string("nothing")
                                  : hz(upTo.back())) +
                    note + ")");
      }
      const int64_t states = int64_t(it - upTo.begin());
      auto f = fieldOf(step->getPropertyValue("field"));
      if (!f || f->width <= 0 || !f->fits(states)) {
        return fail("setWaitStates' field can't hold " +
                    std::to_string(states) + " wait states");
      }
      const uint64_t also = uint64_t(
          intOf(step->getPropertyValue("alsoSet")).value_or(0));
      const uint64_t code = uint64_t(states) << f->shift;
      modify(f->address, f->mask() | also, code | also,
             "flash: " + std::to_string(states) + " wait states for " +
                 hz(*n->hz) + note);
      wait(f->address, f->mask(), code, "flash: wait until they apply");
      return true;
    }
    if (type == "enableClockGate") {
      const std::string name =
          ASTQuery::valueText(step->getPropertyValue("peripheral"));
      auto p = m_hw.peripheral(name);
      if (!p || !p->enableRegister) {
        return fail("enableClockGate " + name +
                    ": not a peripheral of the device with a clockGate");
      }
      const uint64_t mask = 1ull << p->enableBit;
      modify(*p->enableRegister, 0, mask, name + ": clock on");
      wait(*p->enableRegister, mask, mask, name + ": wait until on");
      return true;
    }
    if (type == "writeRegister" || type == "waitRegister") {
      auto address = intOf(step->getPropertyValue("register"));
      auto mask = intOf(step->getPropertyValue("mask"));
      auto value = intOf(step->getPropertyValue("value"));
      if (!address || !mask || !value) {
        return fail(type + " needs register:, mask: and value:");
      }
      const std::string meta =
          ASTQuery::valueText(step->getPropertyValue("meta"));
      if (type == "writeRegister") {
        modify(*address, uint64_t(*mask), uint64_t(*value), meta);
      } else {
        wait(*address, uint64_t(*mask), uint64_t(*value), meta);
      }
      return true;
    }
    if (type == "sdkDefine") {
      const std::string name =
          ASTQuery::valueText(step->getPropertyValue("name"));
      if (auto value = intOf(step->getPropertyValue("value"))) {
        if (name.empty()) {
          return fail("sdkDefine needs a name");
        }
        m_plan.definitions.push_back({name, *value, "fixed"});
        return true;
      }
      const ClockNode *n = node(step, "node",
                                {"oscillator", "crystalInput", "externalClock", "pll",
                                 "divider", "multiplier", "mux", "regulator"});
      if (!n) {
        return false;
      }
      if (name.empty()) {
        return fail("sdkDefine for " + n->name + " needs a name");
      }
      const std::string factor =
          ASTQuery::valueText(step->getPropertyValue("factor"));
      if (!n->hz && factor.empty()) {
        return fail("sdkDefine " + name + ": " + n->name +
                    " has no clock: " + n->why);
      }
      if (factor.empty()) {
        if (!n->exact) {
          return fail("sdkDefine " + name + ": " + n->name + " is not a "
                      "whole number of Hz");
        }
        m_plan.definitions.push_back(
            {name, *n->hz, n->name + "'s frequency"});
      } else {
        auto it = n->factors.find(factor);
        if (it == n->factors.end()) {
          return fail("sdkDefine " + name + ": " + n->name + " has no " +
                      factor + " setting");
        }
        m_plan.definitions.push_back(
            {name, it->second, n->name + "'s " + factor});
      }
      return true;
    }
    if (type == "setPowerLevel" || type == "finishPowerLevel") {
      const ClockNode *n = node(step, "node", {"regulator"});
      if (!n) {
        return false;
      }
      auto level = levelNamed(*n, n->selected);
      if (!level) {
        return fail(type + " " + n->name + ": no level was chosen");
      }
      if (type == "setPowerLevel") {
        auto f = fieldOf(n->declaration->getPropertyValue("selectField"));
        auto code = n->factors.find("value");
        if (f && code != n->factors.end()) {
          modify(f->address, f->mask(), uint64_t(code->second) << f->shift,
                 n->name + ": " + n->selected);
        }
      }
      const char *key = type == "setPowerLevel" ? "steps" : "finish";
      for (const auto &inner : listItems(level->getPropertyValue(key))) {
        if (!run(inner)) {
          return false;
        }
      }
      return true;
    }
    if (type == "whenFaster") {
      const ClockNode *n = node(step, "clock",
                                {"oscillator", "crystalInput", "externalClock", "pll",
                                 "divider", "multiplier", "mux"});
      auto above = intOf(step->getPropertyValue("above"));
      if (!n || !above) {
        return n ? fail("whenFaster needs above: <Hz>") : false;
      }
      if (n->hz && *n->hz > *above) {
        for (const auto &inner : listItems(step->getPropertyValue("steps"))) {
          if (!run(inner)) {
            return false;
          }
        }
      }
      return true;
    }
    if (type == "timedWrite") {
      return timedWrite(step);
    }
    if (type == "delay") {
      return delay(step);
    }
    if (type == "callDriver") {
      const std::string function =
          ASTQuery::valueText(step->getPropertyValue("function"));
      if (!isIdentifier(function)) {
        return fail("callDriver needs function: the name of a C function, "
                    "not '" + function + "'");
      }
      for (const auto &name : nameList(step->getPropertyValue("nodes"))) {
        if (!m_tree.node(name)) {
          return fail("callDriver " + function + " names " + name +
                      ", which is not a node of clockTree");
        }
      }
      ClockOperation op;
      op.kind = ClockOperation::Kind::Call;
      op.function = function;
      const std::string meta =
          ASTQuery::valueText(step->getPropertyValue("meta"));
      op.reason = meta.empty() ? function + "()" : meta;
      m_plan.operations.push_back(op);
      return true;
    }
    return fail("clockSequence has a step '" + type +
                "' it doesn't know (startClock, configurePll, setDividers, "
                "selectInput, setWaitStates, setPowerLevel, finishPowerLevel, "
                "enableClockGate, writeRegister, waitRegister, timedWrite, "
                "delay, callDriver, whenFaster, sdkDefine)");
  }

  static bool isIdentifier(const std::string &name) {
    if (name.empty() || std::isdigit(static_cast<unsigned char>(name[0]))) {
      return false;
    }
    return std::all_of(name.begin(), name.end(), [](char c) {
      return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
    });
  }

  // A protected write: unlock, then the value within `within` cycles. The
  // value is value: plus the codes of the nodes listed, whose fields must all
  // be in the register. Both are whole-register writes.
  bool timedWrite(const std::shared_ptr<DeclarationNode> &step) {
    auto address = intOf(step->getPropertyValue("register"));
    auto unlock = intOf(step->getPropertyValue("unlock"));
    auto within = intOf(step->getPropertyValue("within"));
    uint64_t value =
        uint64_t(intOf(step->getPropertyValue("value")).value_or(0));
    if (!unlock) {
      return fail("timedWrite needs unlock: the value written first");
    }
    if (!within || *within < 1) {
      return fail("timedWrite needs within: the cycles the second write must "
                  "follow the first in, at least 1");
    }
    const auto names = nameList(step->getPropertyValue("nodes"));
    std::vector<std::string> labels;
    bool any = names.empty();
    for (const auto &name : names) {
      const ClockNode *n = m_tree.node(name);
      if (!n || (n->kind != "divider" && n->kind != "mux")) {
        return fail("timedWrite " + name + ": not a divider or mux of "
                                           "clockTree");
      }
      if (!n->hz) {
        continue; // not running: its field keeps its code 0
      }
      any = true;
      Pending pending;
      if (n->kind == "mux") {
        int64_t code = 0;
        std::optional<Field> status;
        if (!selectCode(*n, pending, code, status, n->name)) {
          return false;
        }
      } else if (!factorCode(*n, "divide", pending, n->name)) {
        return false;
      }
      for (int64_t at : pending.order) {
        if (address && at != *address) {
          return fail("timedWrite writes " + hex(uint64_t(*address)) + ", but " +
                      n->name + "'s field is at " + hex(uint64_t(at)));
        }
        address = at;
        value |= pending.bits.at(at).second;
      }
      labels.push_back(n->kind == "mux" ? n->name + ": " + n->selected
                                        : n->name + " / " +
                                              std::to_string(
                                                  n->factors.at("divide")));
    }
    if (!any) {
      return true; // nothing it writes is used
    }
    if (!address) {
      return fail("timedWrite needs register:, or nodes: whose fields give it");
    }
    const std::string meta =
        ASTQuery::valueText(step->getPropertyValue("meta"));
    ClockOperation op;
    op.kind = ClockOperation::Kind::TimedWrite;
    op.address = *address;
    op.unlock = uint64_t(*unlock);
    op.value = value;
    op.cycles = *within;
    op.reason = !labels.empty() ? joined(labels) : meta;
    m_plan.operations.push_back(op);
    return true;
  }

  // A wait of a number of core clock cycles, or of microseconds counted at
  // the fastest the core may run (its max, else its frequency), so the wait
  // is never shorter than asked, whatever the core runs from at that point.
  bool delay(const std::shared_ptr<DeclarationNode> &step) {
    auto cycles = intOf(step->getPropertyValue("cycles"));
    auto us = intOf(step->getPropertyValue("us"));
    if (bool(cycles) == bool(us)) {
      return fail("delay needs cycles: or us:, not both");
    }
    std::string reason;
    if (us) {
      const ClockNode *core = m_tree.node(m_tree.coreClock);
      int64_t fastest = core && core->hz ? *core->hz : 0;
      if (core) {
        if (auto max = intOf(core->declaration->getPropertyValue("max"))) {
          fastest = std::max(fastest, *max);
        }
      }
      if (fastest <= 0) {
        return fail("delay { us: } needs the core clock's frequency");
      }
      if (*us < 0 || *us > INT64_MAX / fastest) {
        return fail("delay { us: " + std::to_string(*us) + " } is out of range");
      }
      cycles = (*us * fastest + 999999) / 1000000;
      reason = std::to_string(*us) + " us, " + std::to_string(*cycles) +
               " cycles at up to " + hz(fastest);
    } else {
      reason = std::to_string(*cycles) + " cycles";
    }
    if (*cycles < 0) {
      return fail("delay can't be negative");
    }
    const std::string meta =
        ASTQuery::valueText(step->getPropertyValue("meta"));
    ClockOperation op;
    op.kind = ClockOperation::Kind::Delay;
    op.cycles = *cycles;
    op.reason = meta.empty() ? "wait " + reason : meta + " (" + reason + ")";
    m_plan.operations.push_back(op);
    return true;
  }

  const ResolvedHardware &m_hw;
  const ClockTreeResult &m_tree;
  ClockStartPlan &m_plan;
  std::set<std::string> m_used;
};

// ---------------------------------------------------------------------------
// The solver: from clockRequests to clockSettings (doc/clocking.md, "Clock
// requests").

constexpr double kNoClockPpm = 1e6;          // how far a node without a clock misses
constexpr int64_t kSolverSteps = 20000000;   // steps before the solver gives up
constexpr size_t kSolverCombinations = 100000; // mux choices it will try

struct Limits {
  std::optional<int64_t> min, max;
  bool holds(const Rate &rate) const {
    return !(max && rate.above(*max)) && !(min && rate.below(*min));
  }
};

Limits limitsOf(const ASTNode &record) {
  return {intOf(valueOf(record, "min")), intOf(valueOf(record, "max"))};
}

// What the project asks of a node (clockRequest), or a need of the
// peripheral a board role claims (the console's clockNeeds).
struct Request {
  enum class Kind { Exact, Max, Range };
  Kind kind = Kind::Exact;
  std::string what; // "clockRequest PllQ"
  size_t node = 0;
  int64_t frequency = 0;
  int64_t tolerance = 0;      // ppm
  bool countAccuracy = false; // the source's accuracy counts against it
  Limits range;               // Range
};

// How good a candidate is. Fields compare in order; the first that differs
// decides, and lower is better.
struct Score {
  int unmet = 0;             // requests it misses
  double beyond = 0;         // ppm past their tolerances, summed
  std::vector<double> highs; // each max request's frequency, negated
  double off = 0;            // ppm from the frequencies asked, summed
  // The lowest phase-detector input of the PLLs the requested clocks come
  // through, negated: a higher input has less jitter, and no PLL none.
  double jitter = 0;
  int level = 0;   // the regulators' levels, by index, summed
  int changes = 0; // choices that differ from the settings given
};

bool better(const Score &a, const Score &b) {
  if (a.unmet != b.unmet) {
    return a.unmet < b.unmet;
  }
  if (a.beyond != b.beyond) {
    return a.beyond < b.beyond;
  }
  for (size_t i = 0; i < a.highs.size() && i < b.highs.size(); ++i) {
    if (a.highs[i] != b.highs[i]) {
      return a.highs[i] < b.highs[i];
    }
  }
  if (a.off != b.off) {
    return a.off < b.off;
  }
  if (a.jitter != b.jitter) {
    return a.jitter < b.jitter;
  }
  if (a.level != b.level) {
    return a.level < b.level;
  }
  return a.changes < b.changes;
}

// "clockSetting MainPll { refDivider: 4 multiplier: 168 }"
std::string settingText(const std::string &name, const Setting &s) {
  std::string body;
  auto add = [&](const std::string &key, const std::string &value) {
    body += " " + key + ": " + value;
  };
  if (s.enable) {
    add("enable", *s.enable ? "on" : "off");
  }
  if (!s.select.empty()) {
    add("select", s.select);
  }
  for (const char *key : {"refDivider", "multiplier", "divide"}) {
    auto it = s.factors.find(key);
    if (it != s.factors.end()) {
      add(key, std::to_string(it->second));
    }
  }
  if (!s.level.empty()) {
    add("level", s.level);
  }
  return "clockSetting " + name + " {" + body + " }";
}

// Searches the settings a project leaves free for those that meet its
// clockRequests best, keeping only what the evaluator accepts.
//
// Free: every key of a clockSetting that comes from a layer below the
// lowest one that gives clockRequests (the device's and board's defaults).
// Keys the requesting layer or a layer above it gives stay as they are.
//
// The muxes the requested clocks can come through are tried in every
// combination. For each, the nodes nothing needs (no path from the core
// clock, the sequence's dividers and muxes, a peripheral or a request) are
// turned off when they can be (enableBit) and the settings allow it, so
// their ratings don't hold the power level up, and the needed ones that the
// defaults turn off are turned on. Then a depth-first search over the
// factors, in the tree's order, with bounds: each unset node's frequency
// lies in an interval its inputs, factors and limits give, and a branch
// stops as soon as nothing below it can beat the best candidate so far.
class Solver {
public:
  explicit Solver(const ResolvedHardware &hw)
      : m_hw(hw), m_supplies(suppliesOf(hw)) {}

  ClockTreeResult run() {
    ClockTreeResult out;
    if (!build()) {
      out.error = m_hw.name() + ": " + m_error;
      return out;
    }
    search();
    if (!m_error.empty()) {
      out.error = m_hw.name() + ": " + m_error;
      return out;
    }
    if (!m_found) {
      out.error = m_hw.name() + ": " + nothingFound();
      return out;
    }
    if (m_best.unmet > 0) {
      out.error = m_hw.name() + ": " + closest();
      return out;
    }
    out = m_bestResult;
    out.solved = true;
    for (const auto &node : m_nodes) {
      auto it = m_bestSettings.find(node.name);
      if (it != m_bestSettings.end()) {
        out.settings.push_back(settingText(node.name, it->second));
      }
    }
    if (m_gaveUp) {
      out.warnings.push_back(
          m_hw.name() + ": the clock solver stopped after " +
          std::to_string(kSolverSteps) +
          " steps, so the settings it chose may not be the best; give more "
          "of them in " + m_requestLayer + " (clockSettings)");
    }
    return out;
  }

private:
  struct Node {
    std::string name, kind;
    std::shared_ptr<DeclarationNode> decl;
    std::vector<size_t> inputs;
    std::optional<int64_t> frequency; // a source's, when it has one
    std::optional<int64_t> accuracy;  // a source's, in ppm
    Limits range, rating, vcoIn, vcoOut;
    std::string ratingError; // why it can't have a clock at this supply
    bool refDivider = false; // a pll with a refDivider field
    bool canTurnOff = false; // it has an enableBit
    int64_t factor = 1;      // a multiplier's
    std::optional<size_t> when;
    int64_t notEqual = 1;
    Setting initial;               // the settings given
    std::set<std::string> fixed;   // keys the project gives
    std::map<std::string, std::vector<int64_t>> domains; // free factors
  };
  struct Rule {
    size_t node = 0;
    Limits limits;
    std::string error; // the level can't run the node at all
  };
  struct Regulator {
    size_t node = 0;
    std::vector<std::string> levels; // lowest first
    std::vector<std::vector<Rule>> rules;
    int forced = -1;
  };
  struct Span {
    bool none = true; // certainly no clock
    double lo = 0, hi = 0;
  };

  bool fail(const std::string &message) {
    m_error = message;
    return false;
  }

  std::optional<size_t> indexOf(const std::string &name) const {
    auto it = m_index.find(name);
    return it == m_index.end() ? std::nullopt
                               : std::optional<size_t>(it->second);
  }

  // The values a clockField allows: values:, else min: to max:.
  static std::vector<int64_t> domainOf(const ASTNode &record) {
    std::vector<int64_t> out;
    for (int64_t v : intList(valueOf(record, "values"))) {
      if (v > 0) {
        out.push_back(v);
      }
    }
    if (!out.empty()) {
      return out;
    }
    auto min = intOf(valueOf(record, "min"));
    auto max = intOf(valueOf(record, "max"));
    if (!min || !max || *max - *min > (int64_t(1) << 20)) {
      return out;
    }
    for (int64_t v = std::max<int64_t>(*min, 1); v <= *max; ++v) {
      out.push_back(v);
    }
    return out;
  }

  bool build() {
    for (const auto &item : listItems(m_hw.property("clockTree"))) {
      auto decl = asDeclaration(item);
      if (!decl) {
        return fail("clockTree holds something that is not a named node (" +
                    ASTQuery::valueText(item) + ")");
      }
      Node n;
      n.name = decl->getName();
      n.kind = decl->getEntityType();
      n.decl = decl;
      m_index[n.name] = m_nodes.size();
      m_nodes.push_back(std::move(n));
    }
    if (m_nodes.empty()) {
      return fail("clockRequests needs a clockTree to choose settings in");
    }
    readFixed();
    Settings initial;
    for (const auto &item : listItems(m_hw.property("clockSettings"))) {
      if (auto decl = asDeclaration(item)) {
        initial[decl->getName()] = settingFrom(decl);
      }
    }
    for (auto &n : m_nodes) {
      if (!readNode(n, initial)) {
        return false;
      }
    }
    for (size_t i = 0; i < m_nodes.size(); ++i) {
      if (m_nodes[i].kind == "regulator") {
        readRegulator(i);
      }
    }
    m_core = indexOf(ASTQuery::valueText(m_hw.property("coreClock")));
    if (!readRequests() || !order() || !findScope()) {
      return false;
    }
    // What needs a clock whatever the muxes choose: the core, the nodes the
    // sequence writes, every peripheral's clock and the requested nodes.
    std::vector<std::string> roots;
    sequenceRoots(listItems(m_hw.property("clockSequence")), roots);
    for (const auto &p : m_hw.peripherals()) {
      roots.push_back(p.clock);
      roots.push_back(kernelClockOf(p));
    }
    if (m_core) {
      m_roots.push_back(*m_core);
    }
    for (const auto &name : roots) {
      if (auto i = indexOf(name)) {
        m_roots.push_back(*i);
      }
    }
    for (const auto &r : m_requests) {
      m_roots.push_back(r.node);
    }
    return true;
  }

  // The keys the layer that gives clockRequests, and every layer above it,
  // give: the project's own settings, which the solver keeps.
  void readFixed() {
    const auto &chain = m_hw.chain();
    size_t from = chain.size();
    for (size_t j = 0; j < chain.size(); ++j) {
      if (!listItems(chain[j].declaration->getPropertyValue("clockRequests"))
               .empty()) {
        from = j;
        break;
      }
    }
    m_requestLayer = from < chain.size() ? chain[from].name : m_hw.name();
    for (size_t j = from; j < chain.size(); ++j) {
      for (const auto &item : listItems(
               chain[j].declaration->getPropertyValue("clockSettings"))) {
        if (auto decl = asDeclaration(item)) {
          for (const auto &prop : decl->getProperties()) {
            if (prop->getName() != "meta") {
              m_fixed[decl->getName()].insert(prop->getName());
            }
          }
        }
      }
    }
  }

  bool readNode(Node &n, const Settings &initial) {
    const auto &decl = n.decl;
    if (n.kind == "mux") {
      for (const auto &input : nameList(decl->getPropertyValue("inputs"))) {
        auto i = indexOf(input);
        if (!i) {
          return fail(n.name + "'s input " + input +
                      " is not a node of clockTree");
        }
        n.inputs.push_back(*i);
      }
    } else if (n.kind == "pll" || n.kind == "divider" ||
               n.kind == "multiplier") {
      const std::string input =
          ASTQuery::valueText(decl->getPropertyValue("input"));
      auto i = indexOf(input);
      if (!i) {
        return fail(n.name + "'s input " +
                    (input.empty() ? std::string("is missing")
                                   : input + " is not a node of clockTree"));
      }
      n.inputs.push_back(*i);
    }
    if (n.kind == "oscillator") {
      n.frequency = intOf(decl->getPropertyValue("frequency"));
    } else if (n.kind == "crystalInput" || n.kind == "externalClock") {
      if (switchOf(decl->getPropertyValue("fitted")) != false) {
        n.frequency = intOf(decl->getPropertyValue("frequency"));
      }
    }
    if (n.frequency && *n.frequency <= 0) {
      n.frequency.reset();
    }
    n.accuracy = intOf(decl->getPropertyValue("accuracy"));
    n.range = limitsOf(decl);
    const auto general = ratingsAt(decl, "");
    if (!general.empty()) {
      std::string note, error;
      if (auto rating = forSupply(general, m_supplies, n.name, note, error)) {
        n.rating = limitsOf(rating);
      } else {
        n.ratingError = error;
      }
    }
    if (n.kind == "pll") {
      n.vcoIn = limitsOf(decl->getPropertyValue("vcoIn"));
      n.vcoOut = limitsOf(decl->getPropertyValue("vcoOut"));
      n.refDivider = decl->getPropertyValue("refDivider") != nullptr;
    }
    if (n.kind == "multiplier") {
      n.factor = std::max<int64_t>(
          intOf(decl->getPropertyValue("factor")).value_or(1), 1);
      const ASTNode when = decl->getPropertyValue("when");
      if (asDeclaration(when)) {
        n.when = indexOf(ASTQuery::valueText(valueOf(when, "node")));
        n.notEqual = intOf(valueOf(when, "notEqual")).value_or(1);
      }
    }
    n.canTurnOff = bitOf(decl->getPropertyValue("enableBit")).has_value();
    if (auto it = initial.find(n.name); it != initial.end()) {
      n.initial = it->second;
    }
    if (auto it = m_fixed.find(n.name); it != m_fixed.end()) {
      n.fixed = it->second;
    }
    for (const auto &key : factorKeys(n.kind)) {
      const ASTNode field = decl->getPropertyValue(key);
      if (!field || n.fixed.count(key)) {
        continue;
      }
      auto values = domainOf(field);
      if (values.empty()) {
        continue;
      }
      auto given = n.initial.factors.find(key);
      if (given != n.initial.factors.end()) {
        auto at = std::find(values.begin(), values.end(), given->second);
        if (at != values.end()) {
          std::rotate(values.begin(), at, at + 1);
        }
      }
      n.domains[key] = std::move(values);
    }
    return true;
  }

  void readRegulator(size_t index) {
    Regulator reg;
    reg.node = index;
    const Node &n = m_nodes[index];
    for (const auto &item : listItems(n.decl->getPropertyValue("levels"))) {
      auto level = asDeclaration(item);
      if (!level) {
        continue;
      }
      std::vector<Rule> rules;
      for (size_t j = 0; j < m_nodes.size(); ++j) {
        const auto entries = ratingsAt(m_nodes[j].decl, level->getName());
        if (entries.empty()) {
          continue;
        }
        Rule rule;
        rule.node = j;
        std::string note;
        if (auto rating = forSupply(entries, m_supplies,
                                    m_nodes[j].name + " at " +
                                        level->getName(),
                                    note, rule.error)) {
          rule.limits = limitsOf(rating);
        }
        rules.push_back(rule);
      }
      if (n.fixed.count("level") && level->getName() == n.initial.level) {
        reg.forced = int(reg.levels.size());
      }
      reg.levels.push_back(level->getName());
      reg.rules.push_back(std::move(rules));
    }
    m_regulators.push_back(std::move(reg));
  }

  bool readRequests() {
    for (const auto &item : listItems(m_hw.property("clockRequests"))) {
      auto decl = asDeclaration(item);
      if (!decl || decl->getEntityType() != "clockRequest") {
        return fail("clockRequests holds something that is not a "
                    "clockRequest: clockRequest { node: Hclk frequency: "
                    "ClockTree::FastestFrequency }");
      }
      const std::string name =
          ASTQuery::valueText(decl->getPropertyValue("node"));
      auto index = indexOf(name);
      if (!index) {
        return fail("clockRequest names " +
                    (name.empty() ? std::string("no node: give node:")
                                  : name + ", which is not a node of "
                                           "clockTree"));
      }
      if (m_nodes[*index].kind == "regulator") {
        return fail("clockRequest " + name +
                    " names a regulator, which has no clock");
      }
      Request r;
      r.node = *index;
      r.what = "clockRequest " + name;
      const ASTNode frequency = decl->getPropertyValue("frequency");
      const auto tolerance = intOf(decl->getPropertyValue("tolerance"));
      if (tolerance && *tolerance < 0) {
        return fail(r.what + "'s tolerance can't be negative");
      }
      if (auto hz = intOf(frequency); hz && *hz > 0) {
        r.frequency = *hz;
        r.tolerance = tolerance.value_or(0);
        r.countAccuracy = r.tolerance > 0;
      } else if (frequency && frequency->getNodeType() == AST::Entity &&
                 ASTQuery::getQualifiedName(frequency) ==
                     "ClockTree::FastestFrequency") {
        r.kind = Request::Kind::Max;
      } else {
        return fail(r.what +
                    " needs frequency: <Hz>, or frequency: "
                    "ClockTree::FastestFrequency for as fast as its limits "
                    "allow");
      }
      m_requests.push_back(r);
    }
    m_console = m_hw.recordString("console", "peripheral", "");
    m_baud = m_hw.recordInt("console", "baud").value_or(115200);
    if (m_console.empty()) {
      return true;
    }
    const auto p = m_hw.peripheral(m_console);
    if (!p) {
      return true; // the build reports it
    }
    const std::string kernel = kernelClockOf(*p);
    auto index = indexOf(kernel.empty() ? p->clock : kernel);
    if (!index || !p->declaration) {
      return true;
    }
    for (const auto &item :
         listItems(p->declaration->getPropertyValue("clockNeeds"))) {
      auto need = asDeclaration(item);
      if (!need) {
        continue;
      }
      Request r;
      r.node = *index;
      r.what = m_console + "'s clockNeed (the console)";
      const auto frequency = intOf(need->getPropertyValue("frequency"));
      const auto atLeast = intOf(need->getPropertyValue("atLeast"));
      const std::string per =
          ASTQuery::valueText(need->getPropertyValue("per"));
      if (frequency && *frequency > 0) {
        r.frequency = *frequency;
        r.tolerance =
            intOf(need->getPropertyValue("tolerance")).value_or(0);
        r.countAccuracy = true;
      } else if (per == "baud" && atLeast) {
        r.kind = Request::Kind::Range;
        r.range.min = *atLeast * m_baud;
      } else if (per.empty()) {
        r.kind = Request::Kind::Range;
        r.range = limitsOf(need);
      } else {
        continue;
      }
      m_requests.push_back(r);
    }
    return true;
  }

  // The nodes in an order where each comes after its inputs (and after the
  // divider a multiplier's when: names).
  bool order() {
    std::vector<int> state(m_nodes.size(), 0);
    std::function<bool(size_t)> visit = [&](size_t i) {
      if (state[i] == 2) {
        return true;
      }
      if (state[i] == 1) {
        return fail("clockTree has a loop through " + m_nodes[i].name);
      }
      state[i] = 1;
      for (size_t input : m_nodes[i].inputs) {
        if (!visit(input)) {
          return false;
        }
      }
      if (m_nodes[i].when && !visit(*m_nodes[i].when)) {
        return false;
      }
      state[i] = 2;
      m_order.push_back(i);
      return true;
    };
    for (size_t i = 0; i < m_nodes.size(); ++i) {
      if (!visit(i)) {
        return false;
      }
    }
    m_pos.assign(m_nodes.size(), 0);
    for (size_t k = 0; k < m_order.size(); ++k) {
      m_pos[m_order[k]] = k;
    }
    return true;
  }

  // The muxes a requested clock can come through, whose select is free:
  // the solver tries each of their inputs.
  bool findScope() {
    std::vector<char> seen(m_nodes.size(), 0);
    std::function<void(size_t)> up = [&](size_t i) {
      if (seen[i]) {
        return;
      }
      seen[i] = 1;
      for (size_t input : m_nodes[i].inputs) {
        up(input);
      }
    };
    for (const auto &r : m_requests) {
      up(r.node);
    }
    size_t combinations = 1;
    for (size_t i = 0; i < m_nodes.size(); ++i) {
      const Node &n = m_nodes[i];
      if (!seen[i] || n.kind != "mux" || n.fixed.count("select") ||
          n.inputs.size() < 2) {
        continue;
      }
      std::vector<std::string> options;
      options.push_back(n.initial.select); // first, as given ("" for none)
      for (size_t input : n.inputs) {
        if (m_nodes[input].name != n.initial.select) {
          options.push_back(m_nodes[input].name);
        }
      }
      combinations *= options.size();
      if (combinations > kSolverCombinations) {
        return fail("the clock requests come through too many muxes to try "
                    "every choice; give the select: of some of them in " +
                    m_requestLayer + " (clockSettings)");
      }
      m_scope.push_back(i);
      m_options.push_back(std::move(options));
    }
    return true;
  }

  // ------------------------------------------------------------------
  // The search

  void search() {
    m_select.assign(m_nodes.size(), "");
    m_enable.assign(m_nodes.size(), std::nullopt);
    m_needed.assign(m_nodes.size(), 0);
    m_accuracy.assign(m_nodes.size(), std::nullopt);
    m_rate.assign(m_nodes.size(), std::nullopt);
    m_reference.assign(m_nodes.size(), std::nullopt);
    m_chosen.assign(m_nodes.size(), {});
    m_span.assign(m_nodes.size(), Span{});
    std::vector<size_t> choice(m_scope.size(), 0);
    while (true) {
      if (setUp(choice)) {
        dfs(0);
      }
      if (m_gaveUp) {
        return;
      }
      size_t k = 0;
      while (k < choice.size() && ++choice[k] == m_options[k].size()) {
        choice[k] = 0;
        ++k;
      }
      if (k == choice.size()) {
        return;
      }
    }
  }

  void need(size_t i) {
    if (m_needed[i]) {
      return;
    }
    m_needed[i] = 1;
    const Node &n = m_nodes[i];
    if (n.kind == "mux") {
      if (auto selected = indexOf(m_select[i])) {
        need(*selected);
      }
    } else {
      for (size_t input : n.inputs) {
        need(input);
      }
    }
    if (n.when) {
      need(*n.when);
    }
  }

  // The PLLs a node's clock comes through, following each mux's choice.
  void pllsOf(size_t i, std::set<size_t> &out) const {
    const Node &n = m_nodes[i];
    if (n.kind == "pll") {
      out.insert(i);
    }
    if (n.kind == "mux") {
      if (auto selected = indexOf(m_select[i])) {
        pllsOf(*selected, out);
      }
    } else {
      for (size_t input : n.inputs) {
        pllsOf(input, out);
      }
    }
  }

  // One combination of the muxes' choices: what it needs, what it turns on
  // and off, and the accuracy each node has. False when it only repeats
  // another (a mux nothing needs, set other than as given).
  bool setUp(const std::vector<size_t> &choice) {
    for (size_t i = 0; i < m_nodes.size(); ++i) {
      m_select[i] = m_nodes[i].initial.select;
    }
    m_baseChanges = 0;
    for (size_t k = 0; k < m_scope.size(); ++k) {
      m_select[m_scope[k]] = m_options[k][choice[k]];
      m_baseChanges += choice[k] != 0 ? 1 : 0;
    }
    std::fill(m_needed.begin(), m_needed.end(), 0);
    for (size_t i : m_roots) {
      need(i);
    }
    for (size_t k = 0; k < m_scope.size(); ++k) {
      if (!m_needed[m_scope[k]] && choice[k] != 0) {
        return false;
      }
    }
    for (size_t i = 0; i < m_nodes.size(); ++i) {
      const Node &n = m_nodes[i];
      m_enable[i] = n.initial.enable;
      if (n.fixed.count("enable") || n.kind == "regulator") {
        continue;
      }
      if (m_needed[i] && n.initial.enable == false) {
        m_enable[i] = true;
      } else if (!m_needed[i] && n.canTurnOff) {
        m_enable[i] = false;
      }
    }
    for (size_t i : m_order) {
      const Node &n = m_nodes[i];
      if (n.kind == "oscillator" || n.kind == "crystalInput" ||
          n.kind == "externalClock") {
        m_accuracy[i] = n.accuracy;
      } else if (n.kind == "mux") {
        auto selected = indexOf(m_select[i]);
        m_accuracy[i] =
            selected ? m_accuracy[*selected] : std::optional<int64_t>();
      } else if (!n.inputs.empty()) {
        m_accuracy[i] = m_accuracy[n.inputs[0]];
      }
    }
    m_requestPlls.clear();
    for (const auto &r : m_requests) {
      pllsOf(r.node, m_requestPlls);
    }
    return true;
  }

  std::vector<int64_t> valuesOf(size_t i, const std::string &key) const {
    const Node &n = m_nodes[i];
    auto it = n.domains.find(key);
    if (it != n.domains.end()) {
      return it->second;
    }
    auto given = n.initial.factors.find(key);
    if (given != n.initial.factors.end()) {
      return {given->second};
    }
    return {}; // the evaluator would ask for it
  }

  // A multiplier's factor, once the divider its when: names is set.
  int64_t factorOf(size_t i) const {
    const Node &n = m_nodes[i];
    if (!n.when) {
      return n.factor;
    }
    const auto &chosen = m_chosen[*n.when];
    auto by = chosen.find("divide");
    return m_rate[*n.when] && by != chosen.end() && by->second != n.notEqual
               ? n.factor
               : 1;
  }

  void dfs(size_t k) {
    if (m_gaveUp) {
      return;
    }
    if (++m_steps > kSolverSteps) {
      m_gaveUp = true;
      return;
    }
    if (k == m_order.size()) {
      leaf();
      return;
    }
    const size_t i = m_order[k];
    const Node &n = m_nodes[i];
    auto visit = [&](const std::optional<Rate> &rate) {
      m_rate[i] = rate;
      if (fits(i) && promising(k)) {
        dfs(k + 1);
      }
    };
    m_reference[i].reset();
    m_chosen[i].clear();
    if (m_enable[i] == false || n.kind == "regulator") {
      visit(std::nullopt);
      return;
    }
    if (n.inputs.empty()) {
      visit(n.frequency ? std::optional<Rate>(Rate::of(*n.frequency))
                        : std::nullopt);
      return;
    }
    if (n.kind == "mux") {
      auto selected = indexOf(m_select[i]);
      visit(selected ? m_rate[*selected] : std::nullopt);
      return;
    }
    const std::optional<Rate> in = m_rate[n.inputs[0]];
    if (!in) {
      visit(std::nullopt);
      return;
    }
    if (n.kind == "multiplier") {
      visit(in->times(factorOf(i)));
    } else if (n.kind == "divider") {
      for (int64_t by : valuesOf(i, "divide")) {
        m_chosen[i]["divide"] = by;
        visit(in->dividedBy(by));
        if (m_gaveUp) {
          return;
        }
      }
    } else if (n.kind == "pll") {
      const auto refs = n.refDivider ? valuesOf(i, "refDivider")
                                     : std::vector<int64_t>{1};
      const auto mults = valuesOf(i, "multiplier");
      for (int64_t m : refs) {
        const Rate ref = in->dividedBy(m);
        if (!n.vcoIn.holds(ref)) {
          continue;
        }
        if (n.refDivider) {
          m_chosen[i]["refDivider"] = m;
        }
        m_reference[i] = ref;
        for (int64_t mult : mults) {
          const Rate vco = ref.times(mult);
          if (!n.vcoOut.holds(vco)) {
            continue;
          }
          m_chosen[i]["multiplier"] = mult;
          visit(vco);
          if (m_gaveUp) {
            return;
          }
        }
      }
    }
    m_chosen[i].clear();
  }

  // The node's own limits hold for the frequency just set.
  bool fits(size_t i) const {
    const auto &rate = m_rate[i];
    if (!rate) {
      return i != m_core;
    }
    const Node &n = m_nodes[i];
    return n.ratingError.empty() && n.range.holds(*rate) &&
           n.rating.holds(*rate) && (i != m_core || rate->whole());
  }

  static double value(const Rate &r) { return double(r.num) / double(r.den); }

  // The interval an unset node's frequency lies in, from its inputs', its
  // factors' values and its limits. False when it holds nothing that fits.
  bool spanOf(size_t i, size_t k) {
    const Node &n = m_nodes[i];
    Span &s = m_span[i];
    s = Span{};
    if (m_enable[i] == false || n.kind == "regulator") {
      return i != m_core;
    }
    if (n.inputs.empty()) {
      if (n.frequency) {
        s = {false, double(*n.frequency), double(*n.frequency)};
      }
    } else if (n.kind == "mux") {
      if (auto selected = indexOf(m_select[i])) {
        s = m_span[*selected];
      }
    } else {
      const Span &in = m_span[n.inputs[0]];
      if (!in.none) {
        s = in;
        if (n.kind == "multiplier") {
          if (n.when && m_pos[*n.when] <= k) {
            const double f = double(factorOf(i));
            s.lo *= f;
            s.hi *= f;
          } else {
            s.hi *= double(n.factor);
          }
        } else if (n.kind == "divider") {
          const auto values = valuesOf(i, "divide");
          if (values.empty()) {
            return false;
          }
          const auto [lo, hi] = std::minmax_element(values.begin(), values.end());
          s.lo /= double(*hi);
          s.hi /= double(*lo);
        } else if (n.kind == "pll") {
          const auto refs = n.refDivider ? valuesOf(i, "refDivider")
                                         : std::vector<int64_t>{1};
          const auto mults = valuesOf(i, "multiplier");
          if (refs.empty() || mults.empty()) {
            return false;
          }
          const auto [mLo, mHi] = std::minmax_element(refs.begin(), refs.end());
          const auto [nLo, nHi] =
              std::minmax_element(mults.begin(), mults.end());
          double refLo = s.lo / double(*mHi), refHi = s.hi / double(*mLo);
          if (!clamp(refLo, refHi, n.vcoIn)) {
            return false;
          }
          s.lo = refLo * double(*nLo);
          s.hi = refHi * double(*nHi);
          if (!clamp(s.lo, s.hi, n.vcoOut)) {
            return false;
          }
        }
      }
    }
    if (s.none) {
      return i != m_core;
    }
    return n.ratingError.empty() && clamp(s.lo, s.hi, n.range) &&
           clamp(s.lo, s.hi, n.rating);
  }

  static bool clamp(double &lo, double &hi, const Limits &limits) {
    if (limits.min) {
      lo = std::max(lo, double(*limits.min));
    }
    if (limits.max) {
      hi = std::min(hi, double(*limits.max));
    }
    return lo <= hi * (1 + 1e-12);
  }

  // Whether anything below this branch can beat the best candidate.
  bool promising(size_t k) {
    for (size_t pos = 0; pos < m_order.size(); ++pos) {
      const size_t i = m_order[pos];
      if (pos <= k) {
        const auto &rate = m_rate[i];
        m_span[i] = rate ? Span{false, value(*rate), value(*rate)} : Span{};
      } else if (!spanOf(i, k)) {
        return false;
      }
    }
    Score bound;
    return scoreOf(k, bound) && (!m_found || better(bound, m_best));
  }

  // The score of the nodes set so far, and the best the rest can add: exact
  // once every node is set. False when no power level can run them.
  bool scoreOf(size_t k, Score &s) const {
    for (const auto &r : m_requests) {
      const Span &span = m_span[r.node];
      const bool set = m_pos[r.node] <= k;
      if (r.kind == Request::Kind::Max) {
        s.unmet += span.none ? 1 : 0;
        s.highs.push_back(span.none ? 0.0 : -span.hi);
        continue;
      }
      if (span.none) {
        s.unmet += 1;
        s.beyond += kNoClockPpm;
        s.off += kNoClockPpm;
        continue;
      }
      if (r.kind == Request::Kind::Range) {
        double miss = 0;
        if (r.range.min && span.hi < double(*r.range.min)) {
          miss = (double(*r.range.min) - span.hi) / double(*r.range.min) * 1e6;
        } else if (r.range.max && span.lo > double(*r.range.max)) {
          miss = (span.lo - double(*r.range.max)) / double(*r.range.max) * 1e6;
        }
        s.unmet += miss > 0 ? 1 : 0;
        s.beyond += miss;
        s.off += miss;
        continue;
      }
      const double f = double(r.frequency);
      double off = 0;
      bool hit = true;
      if (set) {
        const Rate &rate = *m_rate[r.node];
        const int64_t diff = std::llabs(rate.num - r.frequency * rate.den);
        off = double(diff) / (f * double(rate.den)) * 1e6;
        hit = diff == 0;
      } else {
        const double distance = std::max({0.0, span.lo - f, f - span.hi});
        off = distance / f < 1e-12 ? 0 : distance / f * 1e6;
      }
      if (r.countAccuracy) {
        off += double(m_accuracy[r.node].value_or(0));
      }
      const bool met = off <= double(r.tolerance) && (r.tolerance > 0 || hit);
      s.unmet += met ? 0 : 1;
      s.beyond += std::max(0.0, off - double(r.tolerance));
      s.off += off;
    }
    double lowest = std::numeric_limits<double>::infinity();
    for (size_t p : m_requestPlls) {
      if (m_pos[p] <= k && m_reference[p]) {
        lowest = std::min(lowest, value(*m_reference[p]));
      }
    }
    s.jitter = -lowest;
    for (const auto &reg : m_regulators) {
      int chosen = -1;
      for (size_t j = 0; j < reg.levels.size() && chosen < 0; ++j) {
        if (reg.forced >= 0 && int(j) != reg.forced) {
          continue;
        }
        bool holds = true;
        for (const auto &rule : reg.rules[j]) {
          const auto &rate = m_rate[rule.node];
          if (m_pos[rule.node] <= k && rate &&
              (!rule.error.empty() || !rule.limits.holds(*rate))) {
            holds = false;
            break;
          }
        }
        if (holds) {
          chosen = int(j);
        }
      }
      if (chosen < 0) {
        return false;
      }
      s.level += chosen;
    }
    s.changes = m_baseChanges;
    for (size_t pos = 0; pos <= k && pos < m_order.size(); ++pos) {
      const size_t i = m_order[pos];
      const Node &n = m_nodes[i];
      for (const auto &[key, chosen] : m_chosen[i]) {
        auto given = n.initial.factors.find(key);
        if (n.domains.count(key) &&
            (given == n.initial.factors.end() || given->second != chosen)) {
          ++s.changes;
        }
      }
    }
    return true;
  }

  // The settings of the candidate the search has reached.
  Settings current() const {
    Settings out;
    for (size_t i = 0; i < m_nodes.size(); ++i) {
      const Node &n = m_nodes[i];
      Setting s = n.initial;
      s.enable = m_enable[i];
      if (n.kind == "mux") {
        s.select = m_select[i];
      }
      for (const auto &[key, chosen] : m_chosen[i]) {
        if (n.domains.count(key)) {
          s.factors[key] = chosen;
        }
      }
      if (n.kind == "regulator" && !n.fixed.count("level")) {
        s.level.clear(); // the lowest that runs the clocks
      }
      if (s.enable || !s.select.empty() || !s.factors.empty() ||
          !s.level.empty()) {
        out[n.name] = s;
      }
    }
    return out;
  }

  void leaf() {
    Score score;
    if (!scoreOf(m_order.size() - 1, score) ||
        (m_found && !better(score, m_best))) {
      return;
    }
    Settings settings = current();
    ClockTreeResult result;
    Evaluator evaluator(m_hw, result, &settings);
    result.ok = evaluator.run();
    std::string why = result.error;
    if (result.ok && score.unmet == 0 && !m_console.empty()) {
      const PeripheralClock pclk =
          peripheralClock(m_hw, result, m_console, {{"baud", m_baud}});
      why = pclk.ok ? std::string() : pclk.error;
    }
    if (result.ok && why.empty() &&
        !listItems(m_hw.property("clockSequence")).empty()) {
      const ClockStartPlan plan = planClockStart(m_hw, result);
      why = plan.ok ? std::string() : plan.error;
    }
    if (!result.ok || !why.empty()) {
      m_rejected = why;
      return;
    }
    m_found = true;
    m_best = score;
    m_bestSettings = std::move(settings);
    m_bestResult = std::move(result);
  }

  // ------------------------------------------------------------------
  // What the errors say

  std::string withoutName(const std::string &message) const {
    const std::string prefix = m_hw.name() + ": ";
    return message.compare(0, prefix.size(), prefix) == 0
               ? message.substr(prefix.size())
               : message;
  }

  std::string fixedNote() const {
    std::vector<std::string> keys;
    for (const auto &[node, fixed] : m_fixed) {
      for (const auto &key : fixed) {
        keys.push_back(node + " " + key);
      }
    }
    return keys.empty() ? std::string()
                        : "; " + m_requestLayer + " gives " + joined(keys) +
                              ", which stay as they are";
  }

  std::string nothingFound() const {
    if (m_gaveUp) {
      return "the clock solver gave up after " + std::to_string(kSolverSteps) +
             " steps without finding settings for the clock requests; give "
             "more of them in " + m_requestLayer + " (clockSettings)";
    }
    if (!m_rejected.empty()) {
      return "no clock settings for the clock requests pass the checks; the "
             "last the solver tried failed: " +
             withoutName(m_rejected);
    }
    ClockTreeResult given;
    Evaluator evaluator(m_hw, given);
    const bool ok = evaluator.run();
    return "no clock settings run within the clock tree's limits" +
           fixedNote() +
           (ok ? std::string() : " (as given: " + withoutName(given.error) + ")");
  }

  // Why the best candidate misses, and what it would set.
  std::string closest() const {
    std::vector<std::string> misses;
    std::set<std::string> path;
    for (const auto &r : m_requests) {
      const ClockNode *node = m_bestResult.node(m_nodes[r.node].name);
      if (!node) {
        continue;
      }
      for (const ClockNode *n : m_bestResult.path(node->name)) {
        path.insert(n->name);
      }
      if (!node->hz) {
        misses.push_back(node->name + " has no clock (" + r.what + ")");
        continue;
      }
      const std::string is = node->name + " is " + hz(*node->hz);
      if (r.kind == Request::Kind::Range) {
        if (r.range.min && *node->hz < *r.range.min) {
          misses.push_back(is + ", below the " + hz(*r.range.min) + " " +
                           r.what + " needs");
        } else if (r.range.max && *node->hz > *r.range.max) {
          misses.push_back(is + ", above the " + hz(*r.range.max) + " " +
                           r.what + " takes");
        }
      } else if (r.kind == Request::Kind::Exact) {
        const double f = double(r.frequency);
        double off = std::abs(double(*node->hz) - f) / f * 1e6;
        std::string accuracy;
        if (r.countAccuracy && node->accuracyPpm) {
          off += double(*node->accuracyPpm);
          accuracy = " +/- " + std::to_string(*node->accuracyPpm) + " ppm";
        }
        const bool met = off <= double(r.tolerance) &&
                         (r.tolerance > 0 || (node->exact &&
                                              *node->hz == r.frequency));
        if (!met) {
          misses.push_back(
              is + accuracy + ", but " + r.what + " asks for " +
              hz(r.frequency) +
              (r.tolerance ? " within " + std::to_string(r.tolerance) + " ppm"
                           : std::string(" exactly")));
        }
      }
    }
    std::vector<std::string> settings;
    for (const auto &n : m_nodes) {
      auto it = m_bestSettings.find(n.name);
      if (path.count(n.name) && it != m_bestSettings.end()) {
        settings.push_back(settingText(n.name, it->second));
      }
    }
    std::string text = "no clock settings meet the clock requests. The "
                       "closest: ";
    for (size_t i = 0; i < misses.size(); ++i) {
      text += (i ? "; " : "") + misses[i];
    }
    if (!settings.empty()) {
      text += ", with " + joined(settings);
    }
    return text + fixedNote() +
           ". Change the request, or the settings that rule it out";
  }

  const ResolvedHardware &m_hw;
  std::map<std::string, int64_t> m_supplies;
  std::string m_error;
  std::vector<Node> m_nodes;
  std::map<std::string, size_t> m_index;
  std::map<std::string, std::set<std::string>> m_fixed;
  std::string m_requestLayer;
  std::vector<Regulator> m_regulators;
  std::vector<Request> m_requests;
  std::string m_console;
  int64_t m_baud = 115200;
  std::optional<size_t> m_core;
  std::vector<size_t> m_roots; // nodes that need a clock
  std::vector<size_t> m_order, m_pos;
  std::vector<size_t> m_scope;                   // the muxes tried
  std::vector<std::vector<std::string>> m_options; // their inputs to try

  // One combination of the muxes
  std::vector<std::string> m_select;
  std::vector<std::optional<bool>> m_enable;
  std::vector<char> m_needed;
  std::vector<std::optional<int64_t>> m_accuracy;
  std::set<size_t> m_requestPlls;
  int m_baseChanges = 0;

  // The search
  std::vector<std::optional<Rate>> m_rate;
  std::vector<std::optional<Rate>> m_reference;
  std::vector<std::map<std::string, int64_t>> m_chosen;
  std::vector<Span> m_span;
  int64_t m_steps = 0;
  bool m_gaveUp = false;

  bool m_found = false;
  Score m_best;
  Settings m_bestSettings;
  ClockTreeResult m_bestResult;
  std::string m_rejected;
};

// What a solved tree depends on, for the cache: the build evaluates the
// same hardware several times.
std::string solverKey(const ResolvedHardware &hw) {
  std::string key = hw.name();
  for (const char *name :
       {"clockTree", "clockSettings", "clockRequests", "clockSequence",
        "coreClock", "supplies", "supplyLimits", "console", "peripherals"}) {
    const ASTNode value = hw.property(name);
    key += std::string("\n") + name + "=" + (value ? value->toText() : "");
  }
  for (const auto &layer : hw.chain()) {
    key += "\n" + layer.name;
    for (const char *name : {"clockSettings", "clockRequests"}) {
      const ASTNode value = layer.declaration->getPropertyValue(name);
      key += value ? value->toText() : "";
    }
  }
  return key;
}

} // namespace

const ClockNode *ClockTreeResult::node(const std::string &name) const {
  for (const auto &n : nodes) {
    if (n.name == name) {
      return &n;
    }
  }
  return nullptr;
}

std::optional<int64_t> ClockTreeResult::hz(const std::string &name) const {
  auto n = node(name);
  return n ? n->hz : std::nullopt;
}

std::vector<const ClockNode *>
ClockTreeResult::path(const std::string &name) const {
  std::vector<const ClockNode *> out;
  std::set<std::string> seen;
  for (const ClockNode *n = node(name); n && seen.insert(n->name).second;) {
    out.push_back(n);
    const std::string next = n->kind == "mux" ? n->selected
                             : n->inputs.empty() ? std::string()
                                                 : n->inputs[0];
    n = next.empty() ? nullptr : node(next);
  }
  return out;
}

std::vector<std::string>
ClockTreeResult::conditions(const std::string &name) const {
  std::vector<std::string> out;
  for (const ClockNode *n : path(name)) {
    if (!n->condition.empty()) {
      out.push_back(n->name + " is used, and this board has it only when " +
                    n->condition + " (" + n->name + " { fitted: })");
    }
  }
  return out;
}

PeripheralClock
peripheralClock(const ResolvedHardware &hw, const ClockTreeResult &tree,
                const std::string &peripheral,
                const std::map<std::string, int64_t> &uses) {
  PeripheralClock out;
  auto fail = [&](const std::string &message) {
    out.error = hw.name() + ": " + message;
    return out;
  };
  if (!tree.ok) {
    out.error = tree.error;
    return out;
  }
  const auto p = hw.peripheral(peripheral);
  if (!p) {
    return fail(peripheral + " is not a peripheral of the device");
  }
  const std::string kernel = kernelClockOf(*p);
  const std::string clock = kernel.empty() ? p->clock : kernel;
  if (clock.empty()) {
    return fail(peripheral + " names no clock: its device must give the "
                             "clockTree node that clocks it (clock: Pclk1)");
  }
  const ClockNode *n = tree.node(clock);
  if (!n) {
    return fail(peripheral + "'s clock " + clock +
                " is not a node of clockTree");
  }
  if (!n->hz) {
    return fail(peripheral + "'s clock " + n->name + " has no clock: " +
                n->why);
  }
  out.node = n->name;
  out.hz = *n->hz;
  const ASTNode needs =
      p->declaration ? p->declaration->getPropertyValue("clockNeeds") : nullptr;
  for (const auto &item : listItems(needs)) {
    auto need = asDeclaration(item);
    if (!need || need->getEntityType() != "clockNeed") {
      return fail(peripheral +
                  "'s clockNeeds holds something that is not a clockNeed");
    }
    const auto min = intOf(need->getPropertyValue("min"));
    const auto max = intOf(need->getPropertyValue("max"));
    const auto frequency = intOf(need->getPropertyValue("frequency"));
    const int64_t ppm = intOf(need->getPropertyValue("tolerance")).value_or(0);
    const std::string per = ASTQuery::valueText(need->getPropertyValue("per"));
    const auto atLeast = intOf(need->getPropertyValue("atLeast"));
    if (!min && !max && !frequency && per.empty()) {
      return fail(peripheral + "'s clockNeed gives none of min:, max:, "
                               "frequency: or per:");
    }
    const std::string why = ASTQuery::valueText(need->getPropertyValue("why"));
    const std::string source = " (" + (why.empty() ? "clockNeeds" : why) + ")";
    const std::string what =
        peripheral + "'s clock " + n->name + " is " + hz(out.hz);
    if (!per.empty()) {
      if (!atLeast || *atLeast <= 0) {
        return fail(peripheral + "'s clockNeed per: " + per +
                    " needs atLeast: <times>");
      }
      auto use = uses.find(per);
      if (use != uses.end() && out.hz < *atLeast * use->second) {
        return fail(what + ", below the " + hz(*atLeast * use->second) +
                    " it needs for " + per + " " +
                    std::to_string(use->second) + " (" +
                    std::to_string(*atLeast) + " x " + per + ")" + source);
      }
      continue;
    }
    if (max && out.hz > *max) {
      return fail(what + ", above the " + hz(*max) + " it can take" + source);
    }
    if (min && out.hz < *min) {
      return fail(what + ", below the " + hz(*min) + " it needs" + source);
    }
    if (frequency && *frequency > 0) {
      // The worst case: the error of the frequency the settings make, plus
      // how far the source itself may drift.
      const double off = std::abs(double(out.hz) - double(*frequency)) /
                             double(*frequency) * 1e6 +
                         double(n->accuracyPpm.value_or(0));
      const std::string accuracy =
          n->accuracyPpm
              ? " +/- " + std::to_string(*n->accuracyPpm) + " ppm"
              : std::string();
      if (off > double(ppm) || (ppm == 0 && !n->exact)) {
        return fail(what + accuracy + ", but it needs " + hz(*frequency) +
                    (ppm ? " within " + std::to_string(ppm) + " ppm"
                         : std::string(" exactly")) +
                    source);
      }
      if (ppm > 0 && !n->accuracyPpm) {
        out.warnings.push_back(
            hw.name() + ": " + peripheral + " needs " + hz(*frequency) +
            " within " + std::to_string(ppm) + " ppm, but how accurate " +
            n->name + " is isn't known: give its source an accuracy: in ppm");
      }
    }
  }
  for (const auto &condition : tree.conditions(n->name)) {
    out.warnings.push_back(hw.name() + ": " + condition);
  }
  out.ok = true;
  return out;
}

bool hasClockTree(const ResolvedHardware &hw) {
  return !listItems(hw.property("clockTree")).empty();
}

ClockTreeResult evaluateClockTree(const ResolvedHardware &hw) {
  if (listItems(hw.property("clockRequests")).empty()) {
    ClockTreeResult result;
    Evaluator evaluator(hw, result);
    result.ok = evaluator.run();
    return result;
  }
  // A build asks for the same tree several times (the core clock, the
  // console, the start-up), and the search is the slow part.
  static std::mutex mutex;
  static std::map<std::string, ClockTreeResult> solved;
  const std::string key = solverKey(hw);
  {
    std::lock_guard<std::mutex> lock(mutex);
    auto it = solved.find(key);
    if (it != solved.end()) {
      return it->second;
    }
  }
  ClockTreeResult result = Solver(hw).run();
  std::lock_guard<std::mutex> lock(mutex);
  if (solved.size() >= 64) {
    solved.clear();
  }
  solved[key] = result;
  return result;
}

std::string clockSettingsText(const ClockTreeResult &tree) {
  std::string text = "clockSettings: [\n";
  for (size_t i = 0; i < tree.settings.size(); ++i) {
    text += "    " + tree.settings[i] +
            (i + 1 < tree.settings.size() ? ",\n" : "\n");
  }
  return text + "]";
}

CoreClock coreClock(const ResolvedHardware &hw) {
  CoreClock core;
  auto declared = hw.intProperty("clock");
  if (declared && *declared <= 0) {
    declared.reset();
  }
  if (!hasClockTree(hw)) {
    if (declared) {
      core.hz = declared;
    } else {
      core.error = hw.name() + " has no core clock: give it in Hz (clock:) "
                               "or describe a clockTree with a coreClock";
    }
    return core;
  }
  const auto tree = evaluateClockTree(hw);
  if (!tree.ok) {
    core.error = tree.error;
    core.needsBoard = tree.needsBoard;
    return core;
  }
  if (!tree.coreHz) {
    core.error = hw.name() + " has a clockTree but no coreClock: name the "
                             "node the core runs from (coreClock: Hclk)";
    return core;
  }
  core.node = tree.coreClock;
  core.warnings = tree.warnings;
  if (declared && *declared != *tree.coreHz) {
    core.error = hw.name() + ": clock is " + hz(*declared) +
                 " but its clockTree makes " + tree.coreClock + " " +
                 hz(*tree.coreHz) + "; set clock: " +
                 std::to_string(*tree.coreHz) + ", or leave clock out";
    return core;
  }
  core.hz = tree.coreHz;
  return core;
}

ClockStartPlan planClockStart(const ResolvedHardware &hw,
                              const ClockTreeResult &tree) {
  ClockStartPlan plan;
  Planner planner(hw, tree, plan);
  plan.ok = planner.run();
  return plan;
}

std::vector<ClockFuse> clockFuses(const ResolvedHardware &hw) {
  std::vector<ClockFuse> fuses;
  for (const auto &item : listItems(hw.property("clockTree"))) {
    auto node = asDeclaration(item);
    if (!node || node->getEntityType() != "mux") {
      continue;
    }
    auto field = node->getPropertyValue("fuseField");
    const std::string fuse = ASTQuery::valueText(valueOf(field, "fuse"));
    if (fuse.empty()) {
      continue;
    }
    ClockFuse f;
    f.fuse = fuse;
    f.mux = node->getName();
    f.shift = int(intOf(valueOf(field, "shift")).value_or(0));
    f.width = int(intOf(valueOf(field, "width")).value_or(8));
    fuses.push_back(f);
  }
  return fuses;
}

std::string checkClockFuse(const ResolvedHardware &hw,
                           const ClockTreeResult &tree, const ClockFuse &fuse,
                           uint8_t value) {
  const ClockNode *mux = tree.node(fuse.mux);
  if (!mux) {
    return hw.name() + ": " + fuse.mux + " is not a node of the clock tree";
  }
  auto field = mux->declaration->getPropertyValue("fuseField");
  std::string fieldName = ASTQuery::valueText(valueOf(field, "name"));
  if (fieldName.empty()) {
    fieldName = fuse.mux + "'s field";
  }
  const unsigned width = unsigned(std::clamp(fuse.width, 1, 8));
  const int64_t code = (value >> fuse.shift) & ((1 << width) - 1);
  const std::string read = "the chip's " + fuse.fuse + " is " +
                           hex(value) + ", so " + fieldName + " is " +
                           hex(uint64_t(code));
  const std::string never =
      " stride flash never writes fuses: program them with an ISP "
      "programmer";

  std::shared_ptr<DeclarationNode> choice;
  for (const auto &item : listItems(valueOf(field, "choices"))) {
    auto entry = asDeclaration(item);
    const auto codes = intList(valueOf(entry, "codes"));
    if (std::find(codes.begin(), codes.end(), code) != codes.end()) {
      choice = entry;
      break;
    }
  }
  if (!choice) {
    return hw.name() + ": " + read + ", which runs " + fuse.mux +
           " from nothing its clock tree describes." + never + ".";
  }
  const std::string input =
      ASTQuery::valueText(choice->getPropertyValue("input"));
  const std::string meta = ASTQuery::valueText(choice->getPropertyValue("meta"));
  const std::string what = input + (meta.empty() ? "" : " (" + meta + ")");
  if (input != mux->selected) {
    return hw.name() + ": " + read + ", which runs " + fuse.mux + " from " +
           what + ", but the clock settings run it from " + mux->selected +
           ", and the program was built for that." + never +
           ", or set clockSetting " + fuse.mux + " { select: " + input + " }.";
  }
  const ClockNode *source = tree.node(input);
  auto min = intOf(choice->getPropertyValue("min"));
  auto max = intOf(choice->getPropertyValue("max"));
  if (source && source->hz && ((min && *source->hz < *min) ||
                               (max && *source->hz > *max))) {
    return hw.name() + ": " + read + ", which is for " + what + " from " +
           (min ? hz(*min) : std::string("0 Hz")) + " to " +
           (max ? hz(*max) : std::string("any frequency")) + ", but " + input +
           " runs at " + hz(*source->hz) + "." + never + ".";
  }
  if (auto bypass = switchOf(choice->getPropertyValue("bypass"))) {
    const bool bypassed =
        source &&
        switchOf(source->declaration->getPropertyValue("bypass")).value_or(
            false);
    if (*bypass != bypassed) {
      return hw.name() + ": " + read + ", which is for " + what + ", but " +
             input + (bypassed ? " takes a clock signal (bypass: on)"
                               : " has a crystal (bypass: off)") +
             "." + never + ".";
    }
  }
  return {};
}

} // namespace strd

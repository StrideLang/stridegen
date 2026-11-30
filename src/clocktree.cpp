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
#include <cstdio>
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
      {"mux", {"enable", "select"}},
      {"divider", {"enable", "divide"}},
      {"pll", {"enable", "refDivider", "multiplier"}},
  };
  return keys;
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

class Evaluator {
public:
  Evaluator(const ResolvedHardware &hw, ClockTreeResult &result)
      : m_hw(hw), m_result(result) {}

  bool run() {
    if (!collect() || !checkFields() || !checkConsumers()) {
      return false;
    }
    for (size_t i = 0; i < m_result.nodes.size(); ++i) {
      if (!evaluate(i)) {
        return false;
      }
    }
    return core();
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
                    "'; a node is an oscillator, crystalInput, pll, divider "
                    "or mux");
      }
      if (node.kind == "mux") {
        node.inputs = nameList(decl->getPropertyValue("inputs"));
      } else if (node.kind == "pll" || node.kind == "divider") {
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
      m_settings[node.name] = decl;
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
    }
    return true;
  }

  ASTNode setting(const ClockNode &node, const std::string &key) const {
    auto it = m_settings.find(node.name);
    return it == m_settings.end() ? nullptr
                                  : it->second->getPropertyValue(key);
  }

  // A factor's setting, checked against its limits { min: max: values: }.
  // Fails when it is missing or outside them.
  bool factor(ClockNode &node, const std::string &key, int64_t &out) {
    auto limits = node.declaration->getPropertyValue(key);
    auto value = intOf(setting(node, key));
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

  // A frequency against the min and max of a record: { min: max: } or the
  // node itself.
  bool range(const ASTNode &record, const Rate &rate, const std::string &what) {
    auto min = intOf(valueOf(record, "min"));
    auto max = intOf(valueOf(record, "max"));
    if (max && rate.above(*max)) {
      return fail(what + " is " + hz(rate) + ", above its max of " + hz(*max));
    }
    if (min && rate.below(*min)) {
      return fail(what + " is " + hz(rate) + ", below its min of " + hz(*min));
    }
    return true;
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
    if (const auto &rate = m_rates[index]) {
      if (!range(node.declaration, *rate, node.name)) {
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
    }
    return m_rates[i];
  }

  bool compute(size_t index) {
    ClockNode &node = m_result.nodes[index];
    std::optional<Rate> &out = m_rates[index];
    if (switchOf(setting(node, "enable")) == false) {
      node.why = node.name + " is off (clockSetting " + node.name +
                 " { enable: off })";
      return true;
    }
    const auto &decl = node.declaration;
    bool failed = false;
    if (node.kind == "oscillator") {
      auto f = intOf(decl->getPropertyValue("frequency"));
      if (!f || *f <= 0) {
        return fail(node.name + " needs its frequency in Hz");
      }
      out = Rate::of(*f);
    } else if (node.kind == "crystalInput") {
      auto f = intOf(decl->getPropertyValue("frequency"));
      if (f && *f > 0) {
        out = Rate::of(*f);
      } else {
        node.why = node.name + " has no frequency: the board gives it with "
                               "clockTree: [crystalInput " +
                   node.name + " { frequency: <Hz> }]";
      }
    } else if (node.kind == "mux") {
      const std::string picked = ASTQuery::valueText(setting(node, "select"));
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
      return fail("the core clock " + node.name + " has no clock: " +
                  node.why);
    }
    if (!rate->whole()) {
      return fail("the core clock " + node.name + " is " + hz(*rate) +
                  ", not a whole number of Hz; programs are told the core "
                  "clock in Hz, so choose factors that divide evenly");
    }
    m_result.coreHz = rate->num;
    return true;
  }

  const ResolvedHardware &m_hw;
  ClockTreeResult &m_result;
  std::map<std::string, size_t> m_index;
  std::vector<State> m_state;
  std::vector<std::optional<Rate>> m_rates;
  std::map<std::string, std::shared_ptr<DeclarationNode>> m_settings;
};

// Turns a clockSequence into register operations.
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

  void findRoots(const std::vector<ASTNode> &steps) {
    for (const auto &step : steps) {
      auto decl = asDeclaration(step);
      if (!decl) {
        continue;
      }
      const std::string &type = decl->getEntityType();
      if (type == "setDividers") {
        for (const auto &name : nameList(decl->getPropertyValue("nodes"))) {
          markUsed(name);
        }
      } else if (type == "selectInput") {
        markUsed(ASTQuery::valueText(decl->getPropertyValue("node")));
      } else if (type == "whenFaster") {
        findRoots(listItems(decl->getPropertyValue("steps")));
      }
    }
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
      const ClockNode *n = node(step, "node", {"oscillator", "crystalInput"});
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
      const ClockNode *n = node(step, "node", {"mux"});
      if (!n) {
        return false;
      }
      if (!n->hz) {
        return true;
      }
      Pending pending;
      int64_t code = 0;
      std::optional<Field> status;
      if (!selectCode(*n, pending, code, status,
                      n->name + ": " + n->selected)) {
        return false;
      }
      flush(pending);
      if (status) {
        wait(status->address, status->mask(), uint64_t(code) << status->shift,
             n->name + ": wait until it runs from " + n->selected);
      }
      return true;
    }
    if (type == "setWaitStates") {
      const ClockNode *n = node(step, "clock",
                                {"oscillator", "crystalInput", "pll",
                                 "divider", "mux"});
      if (!n) {
        return false;
      }
      if (!n->hz) {
        return fail("setWaitStates: " + n->name + " has no clock: " + n->why);
      }
      const auto upTo = intList(step->getPropertyValue("upTo"));
      auto it = std::find_if(upTo.begin(), upTo.end(),
                             [&](int64_t limit) { return *n->hz <= limit; });
      if (it == upTo.end()) {
        return fail(n->name + " runs at " + hz(*n->hz) +
                    ", faster than setWaitStates allows (up to " +
                    (upTo.empty() ? std::string("nothing")
                                  : hz(upTo.back())) +
                    ")");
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
                 hz(*n->hz));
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
    if (type == "whenFaster") {
      const ClockNode *n = node(step, "clock",
                                {"oscillator", "crystalInput", "pll",
                                 "divider", "mux"});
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
    return fail("clockSequence has a step '" + type +
                "' it doesn't know (startClock, configurePll, setDividers, "
                "selectInput, setWaitStates, enableClockGate, writeRegister, "
                "waitRegister, whenFaster)");
  }

  const ResolvedHardware &m_hw;
  const ClockTreeResult &m_tree;
  ClockStartPlan &m_plan;
  std::set<std::string> m_used;
};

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

bool hasClockTree(const ResolvedHardware &hw) {
  return !listItems(hw.property("clockTree")).empty();
}

ClockTreeResult evaluateClockTree(const ResolvedHardware &hw) {
  ClockTreeResult result;
  Evaluator evaluator(hw, result);
  result.ok = evaluator.run();
  return result;
}

ClockStartPlan planClockStart(const ResolvedHardware &hw,
                              const ClockTreeResult &tree) {
  ClockStartPlan plan;
  Planner planner(hw, tree, plan);
  plan.ok = planner.run();
  return plan;
}

} // namespace strd

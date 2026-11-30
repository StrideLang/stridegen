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

std::shared_ptr<DeclarationNode> asDeclaration(const ASTNode &node) {
  if (node && node->getNodeType() == AST::Declaration) {
    return std::static_pointer_cast<DeclarationNode>(node);
  }
  return nullptr;
}

// A key of a record, anonymous ({ min: max: }) or named (a node's own min).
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
  const double scaled = value >= 1e6 ? value / 1e6 : value >= 1e3 ? value / 1e3 : value;
  char text[48];
  std::snprintf(text, sizeof(text), "%.6f", scaled);
  std::string number = text;
  number.erase(number.find_last_not_of('0') + 1);
  if (!number.empty() && number.back() == '.') {
    number.pop_back();
  }
  return number + " " + unit;
}

std::string joined(const std::vector<std::string> &items) {
  std::string text;
  for (const auto &item : items) {
    text += (text.empty() ? "" : ", ") + item;
  }
  return text;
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

class Evaluator {
public:
  Evaluator(const ResolvedHardware &hw, ClockTreeResult &result)
      : m_hw(hw), m_result(result) {}

  bool run() {
    if (!collect()) {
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
        for (const auto &input : listItems(decl->getPropertyValue("inputs"))) {
          node.inputs.push_back(ASTQuery::valueText(input));
        }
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

  ASTNode setting(const ClockNode &node, const std::string &key) const {
    auto it = m_settings.find(node.name);
    return it == m_settings.end() ? nullptr
                                  : it->second->getPropertyValue(key);
  }

  // A factor's setting, checked against its limits { min: max: values: }.
  // Fails when it is missing or outside them.
  bool factor(const ClockNode &node, const std::string &key, int64_t &out) {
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
    if (auto values = valueOf(limits, "values")) {
      std::vector<std::string> allowed;
      bool found = false;
      for (const auto &item : listItems(values)) {
        allowed.push_back(ASTQuery::valueText(item));
        found = found || intOf(item) == out;
      }
      if (!found) {
        return fail(node.name + "'s " + key + " is " + std::to_string(out) +
                    ", not one of " + joined(allowed));
      }
    }
    if (out <= 0) {
      return fail(node.name + "'s " + key + " must be positive");
    }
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
    auto enable = setting(node, "enable");
    if (enable && enable->getNodeType() == AST::Switch &&
        !std::static_pointer_cast<ValueNode>(enable)->getSwitchValue()) {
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

} // namespace strd

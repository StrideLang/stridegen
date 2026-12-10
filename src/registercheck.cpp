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

#include "stride/stridegen/registercheck.hpp"
#include "stride/parser/declarationnode.h"
#include "stride/parser/propertynode.h"
#include "stride/parser/valuenode.h"
#include "stride/utils/astquery.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>

namespace strd {

namespace {

// ---------------------------------------------------------------------------
// A small XML reader: elements, attributes and text, which is all SVD and
// ATDF use. Comments, processing instructions, DOCTYPE and CDATA are
// skipped or kept as text.

struct XmlElement {
  std::string name;
  std::vector<std::pair<std::string, std::string>> attributes;
  std::string text;
  std::vector<std::unique_ptr<XmlElement>> children;

  std::string attribute(const std::string &key) const {
    for (const auto &[k, v] : attributes) {
      if (k == key) {
        return v;
      }
    }
    return {};
  }
  const XmlElement *child(const std::string &childName) const {
    for (const auto &c : children) {
      if (c->name == childName) {
        return c.get();
      }
    }
    return nullptr;
  }
  std::vector<const XmlElement *> all(const std::string &childName) const {
    std::vector<const XmlElement *> found;
    for (const auto &c : children) {
      if (c->name == childName) {
        found.push_back(c.get());
      }
    }
    return found;
  }
  std::string childText(const std::string &childName) const {
    const XmlElement *c = child(childName);
    return c ? c->text : std::string();
  }
};

std::string trimmed(const std::string &text) {
  size_t begin = 0;
  size_t end = text.size();
  while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) {
    ++begin;
  }
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(text[end - 1]))) {
    --end;
  }
  return text.substr(begin, end - begin);
}

std::string decoded(const std::string &text) {
  if (text.find('&') == std::string::npos) {
    return text;
  }
  static const std::pair<const char *, char> entities[] = {
      {"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'},
      {"&apos;", '\''}};
  std::string out;
  for (size_t i = 0; i < text.size();) {
    bool replaced = false;
    if (text[i] == '&') {
      for (const auto &[entity, ch] : entities) {
        const size_t n = std::char_traits<char>::length(entity);
        if (text.compare(i, n, entity) == 0) {
          out.push_back(ch);
          i += n;
          replaced = true;
          break;
        }
      }
    }
    if (!replaced) {
      out.push_back(text[i++]);
    }
  }
  return out;
}

class XmlReader {
public:
  explicit XmlReader(const std::string &text) : m_text(text) {}

  std::unique_ptr<XmlElement> document(std::string *error) {
    if (m_text.compare(0, 3, "\xEF\xBB\xBF") == 0) {
      m_pos = 3;
    }
    while (skipMisc()) {
    }
    if (m_pos >= m_text.size() || m_text[m_pos] != '<') {
      fail("no root element");
    }
    auto root = m_failed ? nullptr : element();
    if (m_failed) {
      if (error) {
        *error = m_error;
      }
      return nullptr;
    }
    return root;
  }

private:
  bool startsWith(const char *s) const {
    return m_text.compare(m_pos, std::char_traits<char>::length(s), s) == 0;
  }
  void skipSpace() {
    while (m_pos < m_text.size() &&
           std::isspace(static_cast<unsigned char>(m_text[m_pos]))) {
      ++m_pos;
    }
  }
  bool skipPast(const char *end) {
    const size_t at = m_text.find(end, m_pos);
    if (at == std::string::npos) {
      fail(std::string("no closing ") + end);
      m_pos = m_text.size();
      return false;
    }
    m_pos = at + std::char_traits<char>::length(end);
    return true;
  }
  // Skips whitespace, comments, <?...?> and <!DOCTYPE>; true if it skipped
  // something other than whitespace.
  bool skipMisc() {
    skipSpace();
    if (startsWith("<?")) {
      return skipPast("?>");
    }
    if (startsWith("<!--")) {
      return skipPast("-->");
    }
    if (startsWith("<!DOCTYPE") || startsWith("<!doctype")) {
      return skipPast(">");
    }
    return false;
  }
  void fail(const std::string &message) {
    if (!m_failed) {
      size_t line = 1 + std::count(m_text.begin(),
                                   m_text.begin() +
                                       std::min(m_pos, m_text.size()),
                                   '\n');
      m_error = "line " + std::to_string(line) + ": " + message;
    }
    m_failed = true;
  }
  std::string name() {
    const size_t begin = m_pos;
    while (m_pos < m_text.size()) {
      const char c = m_text[m_pos];
      if (std::isspace(static_cast<unsigned char>(c)) || c == '/' ||
          c == '>' || c == '=') {
        break;
      }
      ++m_pos;
    }
    return m_text.substr(begin, m_pos - begin);
  }

  std::unique_ptr<XmlElement> element() {
    auto e = std::make_unique<XmlElement>();
    ++m_pos; // '<'
    e->name = name();
    if (e->name.empty()) {
      fail("an element without a name");
      return nullptr;
    }
    for (;;) {
      skipSpace();
      if (m_pos >= m_text.size()) {
        fail("<" + e->name + "> is not closed");
        return nullptr;
      }
      if (startsWith("/>")) {
        m_pos += 2;
        return e;
      }
      if (m_text[m_pos] == '>') {
        ++m_pos;
        break;
      }
      std::string key = name();
      skipSpace();
      if (key.empty() || m_pos >= m_text.size() || m_text[m_pos] != '=') {
        fail("a bad attribute in <" + e->name + ">");
        return nullptr;
      }
      ++m_pos;
      skipSpace();
      const char quote = m_pos < m_text.size() ? m_text[m_pos] : 0;
      if (quote != '"' && quote != '\'') {
        fail("an unquoted attribute in <" + e->name + ">");
        return nullptr;
      }
      const size_t end = m_text.find(quote, m_pos + 1);
      if (end == std::string::npos) {
        fail("an unclosed attribute in <" + e->name + ">");
        return nullptr;
      }
      e->attributes.emplace_back(
          key, decoded(m_text.substr(m_pos + 1, end - m_pos - 1)));
      m_pos = end + 1;
    }
    std::string text;
    while (!m_failed) {
      if (m_pos >= m_text.size()) {
        fail("<" + e->name + "> is not closed");
        return nullptr;
      }
      if (startsWith("</")) {
        m_pos += 2;
        const std::string closing = name();
        if (closing != e->name) {
          fail("</" + closing + "> closes <" + e->name + ">");
          return nullptr;
        }
        skipSpace();
        if (m_pos < m_text.size() && m_text[m_pos] == '>') {
          ++m_pos;
        }
        e->text = trimmed(decoded(text));
        return e;
      }
      if (startsWith("<!--")) {
        skipPast("-->");
      } else if (startsWith("<![CDATA[")) {
        const size_t begin = m_pos + 9;
        if (skipPast("]]>")) {
          text += m_text.substr(begin, m_pos - 3 - begin);
        }
      } else if (startsWith("<?")) {
        skipPast("?>");
      } else if (m_text[m_pos] == '<') {
        auto c = element();
        if (!c) {
          return nullptr;
        }
        e->children.push_back(std::move(c));
      } else {
        const size_t next = m_text.find('<', m_pos);
        const size_t end = next == std::string::npos ? m_text.size() : next;
        text.append(m_text, m_pos, end - m_pos);
        m_pos = end;
      }
    }
    return nullptr;
  }

  const std::string &m_text;
  size_t m_pos = 0;
  bool m_failed = false;
  std::string m_error;
};

// SVD numbers: 0x hex, # binary, or decimal.
std::optional<uint64_t> number(const std::string &raw) {
  const std::string text = trimmed(raw);
  if (text.empty()) {
    return std::nullopt;
  }
  int base = 10;
  size_t start = 0;
  if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
    base = 16;
    start = 2;
  } else if (text[0] == '#') {
    base = 2;
    start = 1;
  }
  const std::string digits = text.substr(start);
  char *end = nullptr;
  const unsigned long long value = std::strtoull(digits.c_str(), &end, base);
  if (end == digits.c_str() || *end != '\0') {
    return std::nullopt;
  }
  return static_cast<uint64_t>(value);
}

uint64_t maskOf(int shift, int width) {
  if (width <= 0) {
    return 0;
  }
  const uint64_t bits = width >= 64 ? ~0ull : ((1ull << width) - 1);
  return shift >= 64 ? 0 : bits << shift;
}

std::string hex(uint64_t value) {
  char text[24];
  std::snprintf(text, sizeof(text), "0x%llX", (unsigned long long)value);
  return text;
}

// "bit 16", "bits 6..14", or "bits 0x50" for bits that are not in a row.
std::string bitsText(uint64_t mask) {
  if (mask == 0) {
    return "no bits";
  }
  int low = 0;
  while (!((mask >> low) & 1)) {
    ++low;
  }
  int high = 63;
  while (!((mask >> high) & 1)) {
    --high;
  }
  if (mask != maskOf(low, high - low + 1)) {
    return "bits " + hex(mask);
  }
  if (low == high) {
    return "bit " + std::to_string(low);
  }
  return "bits " + std::to_string(low) + ".." + std::to_string(high);
}

// ---------------------------------------------------------------------------
// CMSIS-SVD

// The names and offsets a dim element stands for: PLL%s with dim 3 gives
// PLL0, PLL1, PLL2 (or the dimIndex list), each dimIncrement apart.
std::vector<std::pair<std::string, uint64_t>>
expandDim(const XmlElement &e, const std::string &name) {
  const auto dim = number(e.childText("dim"));
  if (!dim || *dim == 0) {
    return {{name, 0}};
  }
  const uint64_t step = number(e.childText("dimIncrement")).value_or(0);
  std::vector<std::string> indices;
  const std::string index = trimmed(e.childText("dimIndex"));
  if (index.find('-') != std::string::npos &&
      index.find(',') == std::string::npos) {
    const auto from = number(index.substr(0, index.find('-')));
    const auto to = number(index.substr(index.find('-') + 1));
    if (from && to) {
      for (uint64_t i = *from; i <= *to; ++i) {
        indices.push_back(std::to_string(i));
      }
    }
  } else if (!index.empty()) {
    std::stringstream list(index);
    std::string item;
    while (std::getline(list, item, ',')) {
      indices.push_back(trimmed(item));
    }
  }
  std::vector<std::pair<std::string, uint64_t>> names;
  for (uint64_t i = 0; i < *dim; ++i) {
    const std::string at = i < indices.size() ? indices[i] : std::to_string(i);
    std::string n = name;
    for (const char *pattern : {"[%s]", "%s"}) {
      const size_t p = n.find(pattern);
      if (p != std::string::npos) {
        n.replace(p, std::char_traits<char>::length(pattern), at);
        break;
      }
    }
    names.emplace_back(n, i * step);
  }
  return names;
}

std::vector<VendorField> svdFields(const XmlElement *fields) {
  std::vector<VendorField> out;
  if (!fields) {
    return out;
  }
  for (const XmlElement *f : fields->all("field")) {
    int low = -1;
    int width = 0;
    if (auto offset = number(f->childText("bitOffset"))) {
      low = int(*offset);
      width = int(number(f->childText("bitWidth")).value_or(1));
    } else if (auto lsb = number(f->childText("lsb"))) {
      low = int(*lsb);
      width = int(number(f->childText("msb")).value_or(*lsb)) - low + 1;
    } else {
      const std::string range = trimmed(f->childText("bitRange"));
      const size_t colon = range.find(':');
      if (range.size() > 2 && colon != std::string::npos) {
        const auto msb = number(range.substr(1, colon - 1));
        const auto lsbValue =
            number(range.substr(colon + 1, range.size() - colon - 2));
        if (msb && lsbValue) {
          low = int(*lsbValue);
          width = int(*msb) - low + 1;
        }
      }
    }
    if (low < 0 || width <= 0) {
      continue;
    }
    for (const auto &[name, step] : expandDim(*f, trimmed(f->childText("name")))) {
      out.push_back({name, maskOf(low + int(step), width)});
    }
  }
  return out;
}

void svdRegisters(const XmlElement &parent, const std::string &peripheral,
                  uint64_t base, int defaultBits,
                  std::vector<VendorRegister> &out) {
  std::map<std::string, const XmlElement *> byName;
  for (const auto &c : parent.children) {
    if (c->name == "register") {
      byName[trimmed(c->childText("name"))] = c.get();
    }
  }
  for (const auto &c : parent.children) {
    if (c->name == "register") {
      const XmlElement *fieldsOf = c->child("fields");
      const std::string from = c->attribute("derivedFrom");
      if (!fieldsOf && !from.empty() && byName.count(from)) {
        fieldsOf = byName[from]->child("fields");
      }
      const auto fields = svdFields(fieldsOf);
      const int bits = int(number(c->childText("size")).value_or(defaultBits));
      const uint64_t offset = number(c->childText("addressOffset")).value_or(0);
      for (const auto &[name, step] :
           expandDim(*c, trimmed(c->childText("name")))) {
        VendorRegister r;
        r.peripheral = peripheral;
        r.name = name;
        r.address = base + offset + step;
        r.bytes = std::max(1, bits / 8);
        r.fields = fields;
        out.push_back(std::move(r));
      }
    } else if (c->name == "cluster") {
      const uint64_t offset = number(c->childText("addressOffset")).value_or(0);
      const int bits = int(number(c->childText("size")).value_or(defaultBits));
      for (const auto &[name, step] :
           expandDim(*c, trimmed(c->childText("name")))) {
        svdRegisters(*c, peripheral + "." + name, base + offset + step, bits,
                     out);
      }
    }
  }
}

RegisterDescription readSvd(const XmlElement &device) {
  RegisterDescription d;
  d.format = "CMSIS-SVD";
  d.device = trimmed(device.childText("name"));
  const int deviceBits = int(number(device.childText("size")).value_or(32));
  const XmlElement *peripherals = device.child("peripherals");
  if (!peripherals) {
    return d;
  }
  std::map<std::string, const XmlElement *> byName;
  for (const XmlElement *p : peripherals->all("peripheral")) {
    byName[trimmed(p->childText("name"))] = p;
  }
  for (const XmlElement *p : peripherals->all("peripheral")) {
    // A derived peripheral without registers of its own has its base's.
    const XmlElement *source = p;
    for (int depth = 0; depth < 8 && !source->child("registers"); ++depth) {
      auto it = byName.find(source->attribute("derivedFrom"));
      if (it == byName.end()) {
        break;
      }
      source = it->second;
    }
    const XmlElement *registers = source->child("registers");
    if (!registers) {
      continue;
    }
    const uint64_t base = number(p->childText("baseAddress")).value_or(0);
    const int bits = int(number(p->childText("size"))
                             .value_or(number(source->childText("size"))
                                           .value_or(deviceBits)));
    for (const auto &[name, step] :
         expandDim(*p, trimmed(p->childText("name")))) {
      svdRegisters(*registers, name, base + step, bits, d.registers);
    }
  }
  return d;
}

// ---------------------------------------------------------------------------
// Microchip ATDF (AVR): modules hold register groups; each instance places
// a group at an offset in an address space.

RegisterDescription readAtdf(const XmlElement &root) {
  RegisterDescription d;
  d.format = "ATDF";
  const XmlElement *devices = root.child("devices");
  const XmlElement *device = devices ? devices->child("device") : nullptr;
  const XmlElement *modules = root.child("modules");
  if (!device || !modules) {
    return d;
  }
  d.device = device->attribute("name");
  std::map<std::pair<std::string, std::string>, const XmlElement *> groups;
  for (const XmlElement *m : modules->all("module")) {
    for (const XmlElement *g : m->all("register-group")) {
      groups[{m->attribute("name"), g->attribute("name")}] = g;
    }
  }
  const XmlElement *peripherals = device->child("peripherals");
  if (!peripherals) {
    return d;
  }
  for (const XmlElement *m : peripherals->all("module")) {
    for (const XmlElement *instance : m->all("instance")) {
      for (const XmlElement *placed : instance->all("register-group")) {
        std::string inModule = placed->attribute("name-in-module");
        if (inModule.empty()) {
          inModule = placed->attribute("name");
        }
        auto it = groups.find({m->attribute("name"), inModule});
        if (it == groups.end()) {
          continue;
        }
        const uint64_t base = number(placed->attribute("offset")).value_or(0);
        std::string space = placed->attribute("address-space");
        if (space.empty()) {
          space = "data";
        }
        for (const XmlElement *r : it->second->all("register")) {
          VendorRegister vr;
          vr.space = space;
          vr.peripheral = instance->attribute("name");
          vr.name = r->attribute("name");
          vr.address = base + number(r->attribute("offset")).value_or(0);
          vr.bytes = int(number(r->attribute("size")).value_or(1));
          for (const XmlElement *b : r->all("bitfield")) {
            if (auto mask = number(b->attribute("mask"))) {
              vr.fields.push_back({b->attribute("name"), *mask});
            }
          }
          d.registers.push_back(std::move(vr));
        }
      }
    }
  }
  return d;
}

// ---------------------------------------------------------------------------
// The hardware data's register fields.

std::shared_ptr<DeclarationNode> asDeclaration(const ASTNode &node) {
  if (node && node->getNodeType() == AST::Declaration) {
    return std::static_pointer_cast<DeclarationNode>(node);
  }
  return nullptr;
}

std::optional<int64_t> intOf(const ASTNode &node) {
  if (node && node->getNodeType() == AST::Int) {
    return std::static_pointer_cast<ValueNode>(node)->getIntValue();
  }
  return std::nullopt;
}

std::string textOf(const std::shared_ptr<DeclarationNode> &record,
                   const char *key) {
  auto value = record->getPropertyValue(key);
  if (value && value->getNodeType() == AST::String) {
    return std::static_pointer_cast<ValueNode>(value)->getStringValue();
  }
  return value ? ASTQuery::valueText(value) : std::string();
}

class FieldCollector {
public:
  std::vector<RegisterFieldUse> uses;

  // A record that names a register (register: with bit:, shift: and
  // width:, or mask:), or a fuse field (fuse: name: shift: width:).
  void record(const std::shared_ptr<DeclarationNode> &rec,
              const std::string &what) {
    if (auto address = intOf(rec->getPropertyValue("register"))) {
      RegisterFieldUse use;
      use.what = what;
      use.address = uint64_t(*address);
      if (auto bit = intOf(rec->getPropertyValue("bit"))) {
        use.mask = maskOf(int(*bit), 1);
      } else if (auto width = intOf(rec->getPropertyValue("width"))) {
        use.mask = maskOf(
            int(intOf(rec->getPropertyValue("shift")).value_or(0)), int(*width));
      } else if (auto mask = intOf(rec->getPropertyValue("mask"))) {
        use.mask = uint64_t(*mask);
      }
      uses.push_back(use);
    } else if (rec->getPropertyValue("fuse") &&
               rec->getPropertyValue("name")) {
      RegisterFieldUse use;
      use.what = what;
      use.space = "fuses";
      use.fuse = textOf(rec, "fuse");
      use.name = textOf(rec, "name");
      use.mask = maskOf(
          int(intOf(rec->getPropertyValue("shift")).value_or(0)),
          int(intOf(rec->getPropertyValue("width")).value_or(8)));
      uses.push_back(use);
    }
  }

  // The record itself and every record in its properties, at any depth.
  void walk(const std::shared_ptr<DeclarationNode> &rec,
            const std::string &owner, const std::string &key) {
    record(rec, key.empty() ? owner : owner + "'s " + key);
    for (const auto &property : rec->getProperties()) {
      const ASTNode value = property->getValue();
      const std::string name = property->getName();
      if (auto inner = asDeclaration(value)) {
        walk(inner, owner, name);
      } else if (value && value->getNodeType() == AST::List) {
        for (const auto &item : value->getChildren()) {
          if (auto inner = asDeclaration(item)) {
            walk(inner, owner, name);
          }
        }
      }
    }
  }
};

// "CKSEL" is one part of "SUT_CKSEL".
bool namePartOf(const std::string &part, const std::string &name) {
  if (part.empty()) {
    return false;
  }
  std::stringstream parts(name);
  std::string item;
  while (std::getline(parts, item, '_')) {
    if (item == part) {
      return true;
    }
  }
  return false;
}

// PLLM0 and PLLM5 are bits of one field, PLLM.
std::string stem(const std::string &name) {
  size_t end = name.size();
  while (end > 0 && std::isdigit(static_cast<unsigned char>(name[end - 1]))) {
    --end;
  }
  return end == 0 ? name : name.substr(0, end);
}

std::string registerName(const VendorRegister &r) {
  return r.peripheral + "." + r.name;
}

// The use, checked against one register that holds its address.
RegisterFieldCheck checkAgainst(const RegisterFieldUse &use,
                                const VendorRegister &r) {
  RegisterFieldCheck check;
  check.use = use;
  check.vendor = registerName(r);
  if (use.mask == 0) {
    return check;
  }
  const int offsetBits = int(use.address - r.address) * 8;
  const uint64_t mask = offsetBits >= 64 ? 0 : use.mask << offsetBits;
  const int registerBits = r.bytes * 8;
  if (registerBits < 64 && (mask >> registerBits) != 0) {
    check.problem = use.what + " is " + describeRegisterField(use) +
                    ", past the end of " + registerName(r) + " (" +
                    std::to_string(registerBits) + " bits at " +
                    hex(r.address) + ")";
    return check;
  }
  if (r.fields.empty()) {
    check.vendor += " (no fields listed)";
    return check;
  }
  uint64_t known = 0;
  std::vector<const VendorField *> touched;
  for (const auto &f : r.fields) {
    known |= f.mask;
    if (f.mask & mask) {
      touched.push_back(&f);
    }
  }
  // Bits are numbered within the register from here on.
  const std::string inRegister =
      bitsText(mask) + " of " + registerName(r);
  if (const uint64_t reserved = mask & ~known) {
    check.problem = use.what + " is " + inRegister + ", but " +
                    bitsText(reserved) + " of it " +
                    (reserved & (reserved - 1) ? "are" : "is") +
                    " in no field of the vendor's description";
    if (!touched.empty()) {
      check.problem += " (it overlaps " + touched.front()->name + ", " +
                       bitsText(touched.front()->mask) + ")";
    }
    return check;
  }
  for (const VendorField *f : touched) {
    if ((f->mask & ~mask) == 0) {
      continue;
    }
    if (namePartOf(use.name, f->name) && (mask & ~f->mask) == 0) {
      check.vendor = registerName(r) + "." + f->name + " (" + use.name +
                     " is part of it, " + bitsText(f->mask) + ")";
      return check;
    }
    check.problem = use.what + " is " + inRegister + ", but " +
                    registerName(r) + "." + f->name + " is " +
                    bitsText(f->mask);
    return check;
  }
  // Lowest bits first: PLLM0..PLLM5, whatever order the file lists them in.
  std::sort(touched.begin(), touched.end(),
            [](const VendorField *a, const VendorField *b) {
              return a->mask < b->mask;
            });
  const std::string first = stem(touched.front()->name);
  for (const VendorField *f : touched) {
    if (stem(f->name) != first) {
      check.problem = use.what + " is " + inRegister + ", which spans " +
                      registerName(r) + "." + touched.front()->name +
                      " and " + f->name;
      return check;
    }
  }
  if (touched.size() == 1) {
    check.vendor = registerName(r) + "." + touched.front()->name;
  } else {
    check.vendor = registerName(r) + "." + first + " (" +
                   touched.front()->name + ".." + touched.back()->name + ")";
  }
  return check;
}

RegisterFieldCheck checkFuse(const RegisterFieldUse &use,
                             const RegisterDescription &description) {
  RegisterFieldCheck check;
  check.use = use;
  const VendorRegister *partOf = nullptr;
  const VendorField *partField = nullptr;
  for (const auto &r : description.registers) {
    if (r.space != "fuses") {
      continue;
    }
    for (const auto &f : r.fields) {
      if (f.name == use.name) {
        check.vendor = registerName(r) + "." + f.name;
        if (f.mask != use.mask) {
          check.problem = use.what + " is " + describeRegisterField(use) +
                          ", but " + check.vendor + " is " + bitsText(f.mask);
        }
        return check;
      }
      if (!partOf && namePartOf(use.name, f.name)) {
        partOf = &r;
        partField = &f;
      }
    }
  }
  if (partOf) {
    check.vendor = registerName(*partOf) + "." + partField->name + " (" +
                   use.name + " is part of it, " +
                   bitsText(partField->mask) + ")";
    if (use.mask & ~partField->mask) {
      check.problem = use.what + " is " + describeRegisterField(use) +
                      ", outside " + registerName(*partOf) + "." +
                      partField->name + ", which is " +
                      bitsText(partField->mask);
    }
    return check;
  }
  check.problem = use.what + ": the vendor's description has no fuse field "
                             "named " +
                  use.name;
  return check;
}

std::vector<RegisterFieldCheck>
checkAll(const std::vector<RegisterFieldUse> &uses,
         const RegisterDescription &description);

} // namespace

std::optional<RegisterDescription>
parseRegisterDescription(const std::string &text, std::string *error) {
  XmlReader reader(text);
  std::string why;
  auto root = reader.document(&why);
  if (!root) {
    if (error) {
      *error = "not readable XML: " + why;
    }
    return std::nullopt;
  }
  if (root->name == "device") {
    return readSvd(*root);
  }
  if (root->name == "avr-tools-device-file") {
    return readAtdf(*root);
  }
  if (error) {
    *error = "neither CMSIS-SVD (<device>) nor ATDF "
             "(<avr-tools-device-file>): the root element is <" +
             root->name + ">";
  }
  return std::nullopt;
}

std::optional<RegisterDescription>
readRegisterDescription(const std::string &path, std::string *error) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    if (error) {
      *error = "cannot read " + path;
    }
    return std::nullopt;
  }
  std::stringstream text;
  text << in.rdbuf();
  std::string why;
  auto description = parseRegisterDescription(text.str(), &why);
  if (!description && error) {
    *error = path + ": " + why;
  }
  return description;
}

std::vector<RegisterFieldUse> clockRegisterFields(const ResolvedHardware &hw) {
  FieldCollector collector;
  if (auto tree = hw.property("clockTree");
      tree && tree->getNodeType() == AST::List) {
    for (const auto &item : tree->getChildren()) {
      if (auto node = asDeclaration(item)) {
        collector.walk(node, node->getName(), "");
      }
    }
  }
  if (auto steps = hw.property("clockSequence");
      steps && steps->getNodeType() == AST::List) {
    int index = 0;
    for (const auto &item : steps->getChildren()) {
      ++index;
      if (auto step = asDeclaration(item)) {
        std::string owner = "clockSequence step " + std::to_string(index) +
                            " (" + step->getEntityType();
        const std::string node = ASTQuery::valueText(
            step->getPropertyValue("node"));
        if (!node.empty()) {
          owner += " " + node;
        }
        collector.walk(step, owner + ")", "");
      }
    }
  }
  for (const auto &port : hw.gpioPorts()) {
    if (port.enableRegister) {
      RegisterFieldUse use;
      use.what = port.name + "'s clockGate";
      use.address = uint64_t(*port.enableRegister);
      use.mask = maskOf(port.enableBit, 1);
      collector.uses.push_back(use);
    }
  }
  for (const auto &p : hw.peripherals()) {
    if (p.enableRegister) {
      RegisterFieldUse use;
      use.what = p.name + "'s clockGate";
      use.address = uint64_t(*p.enableRegister);
      use.mask = maskOf(p.enableBit, 1);
      collector.uses.push_back(use);
    }
  }
  return collector.uses;
}

std::vector<RegisterFieldCheck>
checkRegisterFields(const std::vector<RegisterFieldUse> &uses,
                    const RegisterDescription &description,
                    const std::vector<VendorErratum> &errata) {
  std::vector<RegisterFieldCheck> checks = checkAll(uses, description);
  std::vector<bool> used(errata.size(), false);
  for (auto &check : checks) {
    if (check.problem.empty() || check.use.space == "fuses") {
      continue;
    }
    for (size_t i = 0; i < errata.size(); ++i) {
      const auto &e = errata[i];
      if (e.address == check.use.address && check.use.mask != 0 &&
          (check.use.mask & ~e.mask) == 0) {
        check.vendor = "the vendor's file is wrong here: " + e.why;
        check.problem.clear();
        used[i] = true;
        break;
      }
    }
  }
  for (size_t i = 0; i < errata.size(); ++i) {
    if (!used[i]) {
      RegisterFieldCheck stale;
      stale.use.what = "registerDescription's erratum";
      stale.use.address = errata[i].address;
      stale.use.mask = errata[i].mask;
      stale.problem = "registerDescription's erratum for " +
                      describeRegisterField(stale.use) +
                      " is not needed: no field there disagrees with the "
                      "vendor's file (remove it)";
      checks.push_back(stale);
    }
  }
  return checks;
}

namespace {

std::vector<RegisterFieldCheck>
checkAll(const std::vector<RegisterFieldUse> &uses,
         const RegisterDescription &description) {
  std::vector<RegisterFieldCheck> checks;
  for (const auto &use : uses) {
    if (use.space == "fuses") {
      checks.push_back(checkFuse(use, description));
      continue;
    }
    std::vector<const VendorRegister *> holding;
    const VendorRegister *below = nullptr;
    for (const auto &r : description.registers) {
      if (!r.space.empty() && r.space != "data") {
        continue;
      }
      if (r.address <= use.address && use.address < r.address + r.bytes) {
        holding.push_back(&r);
      }
      if (r.address <= use.address && (!below || r.address > below->address)) {
        below = &r;
      }
    }
    if (holding.empty()) {
      RegisterFieldCheck check;
      check.use = use;
      check.problem = use.what + " is " + describeRegisterField(use) +
                      ", but the vendor's description has no register at " +
                      hex(use.address);
      if (below) {
        check.problem += " (the nearest below is " + registerName(*below) +
                         " at " + hex(below->address) + ")";
      }
      checks.push_back(check);
      continue;
    }
    // Registers that share an address (alternate views): one that agrees
    // is enough.
    RegisterFieldCheck best = checkAgainst(use, *holding.front());
    for (size_t i = 1; i < holding.size() && !best.problem.empty(); ++i) {
      auto other = checkAgainst(use, *holding[i]);
      if (other.problem.empty()) {
        best = other;
      }
    }
    checks.push_back(best);
  }
  return checks;
}

} // namespace

std::string describeRegisterField(const RegisterFieldUse &use) {
  if (use.space == "fuses") {
    return use.fuse + " " + bitsText(use.mask);
  }
  if (use.mask == 0) {
    return hex(use.address);
  }
  return bitsText(use.mask) + " of " + hex(use.address);
}

std::optional<VendorFile> registerDescriptionFile(const ResolvedHardware &hw) {
  auto record = asDeclaration(hw.property("registerDescription"));
  if (!record) {
    return std::nullopt;
  }
  VendorFile file;
  file.file = textOf(record, "file");
  file.url = textOf(record, "url");
  file.sha256 = textOf(record, "sha256");
  if (file.file.empty()) {
    return std::nullopt;
  }
  if (auto list = record->getPropertyValue("errata");
      list && list->getNodeType() == AST::List) {
    for (const auto &item : list->getChildren()) {
      if (auto e = asDeclaration(item)) {
        VendorErratum erratum;
        erratum.address = uint64_t(intOf(e->getPropertyValue("register")).value_or(0));
        erratum.mask = uint64_t(intOf(e->getPropertyValue("mask")).value_or(0));
        erratum.why = textOf(e, "why");
        file.errata.push_back(erratum);
      }
    }
  }
  return file;
}

} // namespace strd

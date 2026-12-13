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

#include "stride/stridegen/registergen.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <map>
#include <set>

namespace strd {

namespace {

// ---------------------------------------------------------------------------
// The source's text as tokens, with where each record starts and ends. The
// generator edits the text in place, so comments and layout stay as the
// source has them; it needs only the records' shape, not their meaning.

enum class Tok { Ident, String, Number, Punct };

struct Token {
  Tok kind;
  std::string text; // a string's contents, without its quotes
  size_t begin = 0; // in the source
  size_t end = 0;
  int line = 1;
};

std::vector<Token> tokenize(const std::string &src) {
  std::vector<Token> tokens;
  int line = 1;
  size_t i = 0;
  while (i < src.size()) {
    const char c = src[i];
    if (c == '\n') {
      ++line;
      ++i;
    } else if (std::isspace(static_cast<unsigned char>(c))) {
      ++i;
    } else if (c == '#') {
      while (i < src.size() && src[i] != '\n') {
        ++i;
      }
    } else if (c == '"') {
      Token t{Tok::String, {}, i, i, line};
      ++i;
      while (i < src.size() && src[i] != '"') {
        if (src[i] == '\\' && i + 1 < src.size()) {
          ++i;
        }
        if (src[i] == '\n') {
          ++line;
        }
        t.text += src[i++];
      }
      ++i; // the closing quote
      t.end = i;
      tokens.push_back(t);
    } else if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
      Token t{Tok::Ident, {}, i, i, line};
      while (i < src.size() &&
             (std::isalnum(static_cast<unsigned char>(src[i])) ||
              src[i] == '_' ||
              (src[i] == ':' && i + 1 < src.size() && src[i + 1] == ':'))) {
        // Module::Name is one name.
        if (src[i] == ':') {
          t.text += "::";
          i += 2;
          continue;
        }
        t.text += src[i++];
      }
      t.end = i;
      tokens.push_back(t);
    } else if (std::isdigit(static_cast<unsigned char>(c))) {
      Token t{Tok::Number, {}, i, i, line};
      while (i < src.size() &&
             (std::isalnum(static_cast<unsigned char>(src[i])) ||
              src[i] == '.')) {
        t.text += src[i++];
      }
      t.end = i;
      tokens.push_back(t);
    } else {
      tokens.push_back(Token{Tok::Punct, std::string(1, c), i, i + 1, line});
      ++i;
    }
  }
  return tokens;
}

bool isPunct(const std::vector<Token> &t, size_t i, char c) {
  return i < t.size() && t[i].kind == Tok::Punct && t[i].text[0] == c;
}

bool isIdent(const std::vector<Token> &t, size_t i) {
  return i < t.size() && t[i].kind == Tok::Ident;
}

// A record ({ }) or a list ([ ]).
struct Frame {
  bool list = false;
  int parent = -1;
  std::string key;  // the property it is the value of: enableBit
  std::string type; // clockField, writeRegister
  std::string name; // Hse, for a named record (crystalInput Hse { })
  // The keys the record gives itself, and those whose value is a string.
  std::set<std::string> keys;
  std::map<std::string, std::string> strings;
};

struct Shape {
  std::vector<Token> tokens;
  std::vector<Frame> frames;
  std::vector<int> frameOf; // each token's innermost frame, -1 at the top
};

// How a record opening at token i names itself, from the tokens before it:
// `key: {`, `key: type {`, `type {`, `type Name {`, `type Name @ 0x... {`.
void describeOpening(const std::vector<Token> &t, size_t i, Frame &f) {
  if (i == 0) {
    return;
  }
  size_t p = i - 1;
  if (isPunct(t, p, ':')) {
    if (p > 0 && isIdent(t, p - 1)) {
      f.key = t[p - 1].text;
    }
    return;
  }
  if (t[p].kind == Tok::Number && p >= 3 && isPunct(t, p - 1, '@') &&
      isIdent(t, p - 2) && isIdent(t, p - 3)) {
    f.type = t[p - 3].text;
    f.name = t[p - 2].text;
    return;
  }
  if (!isIdent(t, p)) {
    return;
  }
  if (p > 0 && isPunct(t, p - 1, ':')) {
    f.type = t[p].text;
    if (p > 1 && isIdent(t, p - 2)) {
      f.key = t[p - 2].text;
    }
    return;
  }
  if (p > 0 && isIdent(t, p - 1)) {
    f.type = t[p - 1].text;
    f.name = t[p].text;
    return;
  }
  f.type = t[p].text;
}

Shape shapeOf(const std::string &src) {
  Shape s;
  s.tokens = tokenize(src);
  const auto &t = s.tokens;
  s.frameOf.assign(t.size(), -1);
  std::vector<int> open;
  for (size_t i = 0; i < t.size(); ++i) {
    const int current = open.empty() ? -1 : open.back();
    s.frameOf[i] = current;
    if (isPunct(t, i, '{') || isPunct(t, i, '[')) {
      Frame f;
      f.list = t[i].text[0] == '[';
      f.parent = current;
      if (f.list) {
        if (i >= 2 && isPunct(t, i - 1, ':') && isIdent(t, i - 2)) {
          f.key = t[i - 2].text;
        }
      } else {
        describeOpening(t, i, f);
      }
      s.frames.push_back(f);
      open.push_back(int(s.frames.size()) - 1);
    } else if (isPunct(t, i, '}') || isPunct(t, i, ']')) {
      if (!open.empty()) {
        open.pop_back();
      }
    } else if (current >= 0 && !s.frames[size_t(current)].list &&
               isIdent(t, i) && isPunct(t, i + 1, ':')) {
      Frame &f = s.frames[size_t(current)];
      f.keys.insert(t[i].text);
      if (i + 2 < t.size() && t[i + 2].kind == Tok::String) {
        f.strings[t[i].text] = t[i + 2].text;
      }
    }
  }
  return s;
}

// "Hse's enableBit", "OverDrive's finish writeRegister": the nearest named
// record, then the keys (or types) of the records and lists inside it.
std::string whatOf(const Shape &s, int frame) {
  std::vector<std::string> parts;
  std::string owner;
  for (int f = frame; f >= 0; f = s.frames[size_t(f)].parent) {
    const Frame &fr = s.frames[size_t(f)];
    if (!fr.name.empty()) {
      owner = fr.name;
      break;
    }
    const std::string part = !fr.key.empty() ? fr.key : fr.type;
    if (!part.empty()) {
      parts.push_back(part);
    }
  }
  std::reverse(parts.begin(), parts.end());
  std::string joined;
  for (const auto &p : parts) {
    joined += (joined.empty() ? "" : " ") + p;
  }
  if (owner.empty()) {
    return joined;
  }
  return joined.empty() ? owner : owner + "'s " + joined;
}

// The outermost named record: the device, board or core.
std::string declarationOf(const Shape &s) {
  for (const auto &f : s.frames) {
    if (f.parent < 0 && !f.name.empty()) {
      return f.name;
    }
  }
  return {};
}

// ---------------------------------------------------------------------------
// The vendor's fields, by name.

std::string hex(uint64_t value) {
  char text[24];
  std::snprintf(text, sizeof(text), "0x%llX", (unsigned long long)value);
  return text;
}

// PLLM0 and PLLM5 are bits of one field, PLLM, in older ST files.
std::string stem(const std::string &name) {
  size_t end = name.size();
  while (end > 0 && std::isdigit(static_cast<unsigned char>(name[end - 1]))) {
    --end;
  }
  return end == 0 ? name : name.substr(0, end);
}

struct Found {
  uint64_t address = 0;
  uint64_t mask = 0;
};

// "RCC.PLLCFGR.PLLM": peripheral, register, field. Empty `problem` when found.
Found findVendorField(const RegisterDescription &d, const std::string &vendor,
                      const std::string &fileName, std::string &problem) {
  Found found;
  const size_t a = vendor.find('.');
  const size_t b = a == std::string::npos ? a : vendor.find('.', a + 1);
  if (b == std::string::npos) {
    problem = "which is not a field's name: write PERIPHERAL.REGISTER.FIELD";
    return found;
  }
  const std::string peripheral = vendor.substr(0, a);
  const std::string reg = vendor.substr(a + 1, b - a - 1);
  const std::string field = vendor.substr(b + 1);
  const VendorRegister *match = nullptr;
  std::vector<std::string> registers;
  for (const auto &r : d.registers) {
    if (r.peripheral != peripheral) {
      continue;
    }
    registers.push_back(r.name);
    if (r.name == reg && !match) {
      match = &r;
    }
  }
  if (!match) {
    if (registers.empty()) {
      problem = "but " + fileName + " has no peripheral " + peripheral;
    } else {
      problem = "but " + fileName + "'s " + peripheral + " has no register " +
                reg + " (it has";
      for (size_t i = 0; i < registers.size() && i < 12; ++i) {
        problem += (i ? ", " : " ") + registers[i];
      }
      problem += registers.size() > 12 ? ", ...)" : ")";
    }
    return found;
  }
  found.address = match->address;
  for (const auto &f : match->fields) {
    if (f.name == field) {
      found.mask = f.mask;
      return found;
    }
  }
  for (const auto &f : match->fields) {
    if (f.name.size() > field.size() && stem(f.name) == field) {
      found.mask |= f.mask;
    }
  }
  if (found.mask == 0) {
    problem = "but " + fileName + "'s " + peripheral + "." + reg +
              " has no field " + field + " (it has";
    for (size_t i = 0; i < match->fields.size(); ++i) {
      problem += (i ? ", " : " ") + match->fields[i].name;
    }
    problem += ")";
  }
  return found;
}

int lowBit(uint64_t mask) {
  int low = 0;
  while (low < 64 && !((mask >> low) & 1)) {
    ++low;
  }
  return low;
}

int bitCount(uint64_t mask) {
  int n = 0;
  for (; mask; mask &= mask - 1) {
    ++n;
  }
  return n;
}

bool contiguous(uint64_t mask) {
  const uint64_t shifted = mask >> lowBit(mask);
  return (shifted & (shifted + 1)) == 0;
}

} // namespace

std::optional<VendorFile> deviceSourceVendorFile(const std::string &sourceText) {
  const Shape s = shapeOf(sourceText);
  for (const auto &f : s.frames) {
    if (f.key != "registerDescription" || f.list) {
      continue;
    }
    VendorFile file;
    auto get = [&](const char *k) {
      auto it = f.strings.find(k);
      return it == f.strings.end() ? std::string() : it->second;
    };
    file.file = get("file");
    file.url = get("url");
    file.sha256 = get("sha256");
    if (!file.file.empty()) {
      return file;
    }
  }
  return std::nullopt;
}

std::string deviceSourceOutputPath(const std::string &sourcePath,
                                   const std::string &sourceText) {
  namespace fs = std::filesystem;
  const Shape s = shapeOf(sourceText);
  std::string folder;
  for (const auto &f : s.frames) {
    if (f.parent >= 0 || f.name.empty()) {
      continue;
    }
    if (f.type == "device") {
      folder = "devices";
    } else if (f.type == "board") {
      folder = "boards";
    } else if (f.type == "core") {
      folder = "cores";
    }
    if (!folder.empty()) {
      break;
    }
  }
  if (folder.empty()) {
    return {};
  }
  const fs::path source(sourcePath);
  return (source.parent_path().parent_path() / folder / source.filename())
      .generic_string();
}

GeneratedDeviceFile
generateDeviceFile(const std::string &sourceText, const std::string &sourceName,
                   const RegisterDescription &description,
                   const std::string &vendorFileName) {
  GeneratedDeviceFile out;
  const Shape s = shapeOf(sourceText);
  const auto &t = s.tokens;
  const std::string declaration = declarationOf(s);
  const std::string newline =
      sourceText.find("\r\n") != std::string::npos ? "\r\n" : "\n";

  struct Edit {
    size_t begin, end;
    std::string text;
  };
  std::vector<Edit> edits;
  for (size_t i = 0; i + 2 < t.size(); ++i) {
    if (!isIdent(t, i) || !isPunct(t, i + 1, ':')) {
      continue;
    }
    const std::string &key = t[i].text;
    if (key != "vendorField" && key != "vendorBit" && key != "vendorMask") {
      continue;
    }
    const int frame = s.frameOf[i];
    const std::string what =
        frame >= 0 ? whatOf(s, frame) : std::string("the top level");
    const std::string where = (declaration.empty() ? sourceName : declaration) +
                              " (" + sourceName + " line " +
                              std::to_string(t[i].line) + "): " + what;
    if (t[i + 2].kind != Tok::String) {
      out.errors.push_back(where + ": " + key +
                           " takes the vendor's field name in quotes");
      continue;
    }
    const std::string &vendor = t[i + 2].text;
    std::string problem;
    const Found found =
        findVendorField(description, vendor, vendorFileName, problem);
    if (problem.empty() && !contiguous(found.mask) && key != "vendorMask") {
      problem = "whose bits " + hex(found.mask) +
                " are not in a row: give its bits by hand";
    }
    if (problem.empty() && key == "vendorBit" && bitCount(found.mask) != 1) {
      problem = "which is " + std::to_string(bitCount(found.mask)) +
                " bits wide: use vendorField";
    }
    if (!problem.empty()) {
      out.errors.push_back(where + " names " + vendor + ", " + problem);
      continue;
    }
    // What the record gives itself wins.
    const std::set<std::string> given =
        frame >= 0 ? s.frames[size_t(frame)].keys : std::set<std::string>{};
    std::vector<std::string> parts;
    auto add = [&](const char *k, const std::string &value) {
      if (!given.count(k)) {
        parts.push_back(std::string(k) + ": " + value);
      }
    };
    add("register", hex(found.address));
    if (key == "vendorBit") {
      add("bit", std::to_string(lowBit(found.mask)));
    } else if (key == "vendorField") {
      add("shift", std::to_string(lowBit(found.mask)));
      add("width", std::to_string(bitCount(found.mask)));
    } else {
      add("mask", hex(found.mask));
    }
    Edit e{t[i].begin, t[i + 2].end, {}};
    for (const auto &p : parts) {
      e.text += (e.text.empty() ? "" : " ") + p;
    }
    if (e.text.empty()) {
      // Nothing left to fill in: drop the name and the space after it.
      while (e.end < sourceText.size() && sourceText[e.end] == ' ') {
        ++e.end;
      }
    }
    edits.push_back(e);
    ++out.fields;
  }

  std::string body;
  size_t at = 0;
  for (const auto &e : edits) {
    body += sourceText.substr(at, e.begin - at);
    body += e.text;
    at = e.end;
  }
  body += sourceText.substr(at);
  out.text = "# Generated by stride devicegen from " + sourceName + " and " +
             vendorFileName + "." + newline +
             "# Do not edit: change the source and run stride devicegen "
             "(doc/clocking.md)." +
             newline + body;
  return out;
}

} // namespace strd

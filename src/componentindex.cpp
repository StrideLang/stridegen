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

#include "stride/stridegen/componentindex.hpp"
#include "stride/stridegen/componentintegrity.hpp"
#include "stride/stridegen/componentregistry.hpp"

#include "stride/parser/ast.h"
#include "stride/parser/declarationnode.h"
#include "stride/parser/entitynode.h"
#include "stride/parser/valuenode.h"
#include "stride/utils/astquery.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <set>

namespace strd {

namespace {

std::string toLower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return s;
}

std::vector<std::string> readStringList(const ASTNode &node) {
  std::vector<std::string> out;
  if (!node) {
    return out;
  }
  if (node->getNodeType() == AST::List) {
    for (const auto &c : node->getChildren()) {
      if (c && c->getNodeType() == AST::String) {
        out.push_back(std::static_pointer_cast<ValueNode>(c)->getStringValue());
      }
    }
  } else if (node->getNodeType() == AST::String) {
    out.push_back(std::static_pointer_cast<ValueNode>(node)->getStringValue());
  }
  return out;
}

ComponentKind parseKind(const ASTNode &node) {
  if (!node || node->getNodeType() != AST::Entity) {
    return ComponentKind::Code;
  }
  auto ent = std::static_pointer_cast<EntityNode>(node);
  const std::string &n = ent->getName();
  if (n == "Hardware") return ComponentKind::Hardware;
  if (n == "Hybrid") return ComponentKind::Hybrid;
  if (n == "Framework") return ComponentKind::Framework;
  if (n == "Toolchain") return ComponentKind::Toolchain;
  return ComponentKind::Code;
}

bool readSwitch(const std::shared_ptr<DeclarationNode> &decl,
                const std::string &prop, bool defVal) {
  auto n = decl ? decl->getPropertyValue(prop) : nullptr;
  if (n && n->getNodeType() == AST::Switch) {
    return std::static_pointer_cast<ValueNode>(n)->getSwitchValue();
  }
  return defVal;
}

std::string sanitizeLockId(const std::string &name, std::set<std::string> &used) {
  std::string out = "Lock_";
  for (char c : name) {
    if (std::isalnum(static_cast<unsigned char>(c)) || c == '_') {
      out.push_back(c);
    } else {
      out.push_back('_');
    }
  }
  std::string cand = out;
  int idx = 2;
  while (used.count(cand)) {
    cand = out + "_" + std::to_string(idx++);
  }
  used.insert(cand);
  return cand;
}

} // namespace

bool ComponentIndex::loadFromFile(const std::string &indexPath,
                                  std::string &errorOut) {
  std::error_code ec;
  if (!std::filesystem::exists(indexPath, ec) ||
      !std::filesystem::is_regular_file(indexPath, ec)) {
    errorOut = "Index file not found: " + indexPath;
    return false;
  }
  ASTNode tree = AST::parseFile(indexPath.c_str(), nullptr);
  if (!tree) {
    errorOut = "Failed to parse Index.stride: " + indexPath;
    return false;
  }

  for (const auto &child : tree->getChildren()) {
    if (!child || child->getNodeType() != AST::Declaration) {
      continue;
    }
    auto decl = std::static_pointer_cast<DeclarationNode>(child);
    if (decl->getEntityType() != "componentEntry") {
      continue;
    }
    ComponentIndexEntry e;
    e.name = ASTQuery::stringProperty(decl, "name");
    if (e.name.empty()) {
      e.name = decl->getName();
    }
    e.version = ASTQuery::stringProperty(decl, "componentVersion");
    e.kind = parseKind(decl->getPropertyValue("kind"));
    e.description = ASTQuery::stringProperty(decl, "description");
    e.gitUrl = ASTQuery::stringProperty(decl, "gitUrl");
    e.gitTag = ASTQuery::stringProperty(decl, "gitTag");
    e.archiveUrl = ASTQuery::stringProperty(decl, "archiveUrl");
    e.sha256 = ASTQuery::stringProperty(decl, "sha256");

    if (auto pNode = decl->getPropertyValue("provides");
        pNode && pNode->getNodeType() == AST::Declaration) {
      auto pd = std::static_pointer_cast<DeclarationNode>(pNode);
      e.provides.systems = readStringList(pd->getPropertyValue("systems"));
      e.provides.frameworks = readStringList(pd->getPropertyValue("frameworks"));
      e.provides.platforms = readStringList(pd->getPropertyValue("platforms"));
      e.provides.devices = readStringList(pd->getPropertyValue("devices"));
      e.provides.boards = readStringList(pd->getPropertyValue("boards"));
    }

    if (auto lNode = decl->getPropertyValue("lifecycle");
        lNode && lNode->getNodeType() == AST::Declaration) {
      auto ld = std::static_pointer_cast<DeclarationNode>(lNode);
      e.lifecycle.production = ASTQuery::stringProperty(ld, "production");
      e.lifecycle.support = ASTQuery::stringProperty(ld, "support");
      e.lifecycle.since = ASTQuery::stringProperty(ld, "since");
      e.lifecycle.replacedBy = ASTQuery::stringProperty(ld, "replacedBy");
      e.lifecycle.note = ASTQuery::stringProperty(ld, "note");
    }

    if (auto depsNode = decl->getPropertyValue("dependencies");
        depsNode && depsNode->getNodeType() == AST::List) {
      for (const auto &d : depsNode->getChildren()) {
        if (!d || d->getNodeType() != AST::Declaration) continue;
        auto dd = std::static_pointer_cast<DeclarationNode>(d);
        ComponentRequirement req;
        req.name = ASTQuery::stringProperty(dd, "name");
        if (req.name.empty()) {
          req.name = ASTQuery::stringProperty(dd, "component");
        }
        req.version.minVersion = ASTQuery::stringProperty(dd, "minVersion");
        req.version.maxVersion = ASTQuery::stringProperty(dd, "maxVersion");
        req.version.maxInclusive = readSwitch(dd, "maxInclusive", false);
        if (!req.name.empty()) {
          e.dependencies.push_back(std::move(req));
        }
      }
    }

    // Deduplicate by (name, version)
    bool replaced = false;
    for (auto &existing : m_entries) {
      if (existing.name == e.name && existing.version == e.version) {
        existing = e;
        replaced = true;
        break;
      }
    }
    if (!replaced) {
      m_entries.push_back(std::move(e));
    }
  }
  return true;
}

void ComponentIndex::loadDefault(const std::string &strideRoot,
                                 const std::string &userStrideDirOverride) {
  m_entries.clear();
  std::string err;
  if (!strideRoot.empty()) {
    loadFromFile((std::filesystem::path(strideRoot) / "Index.stride")
                     .generic_string(),
                 err);
  }
  std::string userDir = userStrideDirOverride.empty()
                            ? ComponentRegistry::defaultUserStrideDir()
                            : userStrideDirOverride;
  if (!userDir.empty()) {
    loadFromFile(
        (std::filesystem::path(userDir) / "index" / "Index.stride")
            .generic_string(),
        err);
  }
}

std::vector<ComponentIndexEntry>
ComponentIndex::search(const std::string &query) const {
  if (query.empty()) {
    return m_entries;
  }
  std::string q = toLower(query);
  auto matchesList = [&](const std::vector<std::string> &v) {
    for (const auto &s : v) {
      if (toLower(s).find(q) != std::string::npos) return true;
    }
    return false;
  };
  std::vector<ComponentIndexEntry> out;
  for (const auto &e : m_entries) {
    if (toLower(e.name).find(q) != std::string::npos ||
        toLower(e.description).find(q) != std::string::npos ||
        matchesList(e.provides.systems) ||
        matchesList(e.provides.frameworks) ||
        matchesList(e.provides.platforms) ||
        matchesList(e.provides.devices) ||
        matchesList(e.provides.boards)) {
      out.push_back(e);
    }
  }
  return out;
}

std::optional<ComponentIndexEntry>
ComponentIndex::find(const std::string &name,
                     const std::string &version) const {
  std::optional<ComponentIndexEntry> best;
  for (const auto &e : m_entries) {
    if (e.name != name) {
      continue;
    }
    if (!version.empty()) {
      if (e.version == version) {
        return e;
      }
      continue;
    }
    if (!best || compareVersions(e.version, best->version) > 0) {
      best = e;
    }
  }
  return best;
}

bool ComponentLockfile::load(const std::string &lockfilePath,
                             std::string &errorOut) {
  m_entries.clear();
  std::error_code ec;
  if (!std::filesystem::exists(lockfilePath, ec) ||
      !std::filesystem::is_regular_file(lockfilePath, ec)) {
    errorOut = "Lockfile not found: " + lockfilePath;
    return false;
  }
  ASTNode tree = AST::parseFile(lockfilePath.c_str(), nullptr);
  if (!tree) {
    errorOut = "Failed to parse Component.lock.stride: " + lockfilePath;
    return false;
  }
  for (const auto &child : tree->getChildren()) {
    if (!child || child->getNodeType() != AST::Declaration) {
      continue;
    }
    auto decl = std::static_pointer_cast<DeclarationNode>(child);
    if (decl->getEntityType() != "componentLock") {
      continue;
    }
    ComponentLockEntry e;
    e.name = ASTQuery::stringProperty(decl, "name");
    if (e.name.empty()) {
      e.name = decl->getName();
    }
    e.version = ASTQuery::stringProperty(decl, "componentVersion");
    e.gitUrl = ASTQuery::stringProperty(decl, "gitUrl");
    e.commit = ASTQuery::stringProperty(decl, "commit");
    e.manifestSha256 = ASTQuery::stringProperty(decl, "manifestSha256");
    e.pinned = readSwitch(decl, "pinned", false);
    upsert(e);
  }
  return true;
}

bool ComponentLockfile::save(const std::string &lockfilePath,
                             std::string &errorOut) const {
  std::error_code ec;
  std::filesystem::path p(lockfilePath);
  if (!p.parent_path().empty()) {
    std::filesystem::create_directories(p.parent_path(), ec);
  }
  std::ofstream f(p, std::ios::trunc);
  if (!f.good()) {
    errorOut = "Failed to open lockfile for writing: " + lockfilePath;
    return false;
  }
  f << "# Stride Component Lockfile (auto-generated by 'stride component')\n\n";

  std::vector<ComponentLockEntry> sorted = m_entries;
  std::sort(sorted.begin(), sorted.end(),
            [](const ComponentLockEntry &a, const ComponentLockEntry &b) {
              return a.name < b.name;
            });

  std::set<std::string> used;
  for (const auto &e : sorted) {
    f << "componentLock " << sanitizeLockId(e.name, used) << " {\n";
    f << "  name: \"" << e.name << "\"\n";
    f << "  componentVersion: \"" << e.version << "\"\n";
    if (!e.gitUrl.empty()) {
      f << "  gitUrl: \"" << e.gitUrl << "\"\n";
    }
    if (!e.commit.empty()) {
      f << "  commit: \"" << e.commit << "\"\n";
    }
    if (!e.manifestSha256.empty()) {
      f << "  manifestSha256: \"" << e.manifestSha256 << "\"\n";
    }
    f << "  pinned: " << (e.pinned ? "on" : "off") << "\n";
    f << "}\n\n";
  }
  return f.good();
}

void ComponentLockfile::upsert(const ComponentLockEntry &entry) {
  for (auto &e : m_entries) {
    if (e.name == entry.name) {
      e = entry;
      return;
    }
  }
  m_entries.push_back(entry);
}

bool ComponentLockfile::remove(const std::string &name) {
  size_t before = m_entries.size();
  m_entries.erase(std::remove_if(m_entries.begin(), m_entries.end(),
                                 [&](const ComponentLockEntry &e) {
                                   return e.name == name;
                                 }),
                  m_entries.end());
  return m_entries.size() != before;
}

bool ComponentLockfile::setPinned(const std::string &name,
                                  const std::string &version, bool pinned) {
  for (auto &e : m_entries) {
    if (e.name == name) {
      if (!version.empty()) {
        e.version = version;
      }
      e.pinned = pinned;
      return true;
    }
  }
  ComponentLockEntry e;
  e.name = name;
  e.version = version;
  e.pinned = pinned;
  m_entries.push_back(std::move(e));
  return true;
}

std::optional<ComponentLockEntry>
ComponentLockfile::find(const std::string &name) const {
  for (const auto &e : m_entries) {
    if (e.name == name) {
      return e;
    }
  }
  return std::nullopt;
}

bool ComponentLockfile::verifyManifestHash(const std::string &componentDir,
                                           const ComponentLockEntry &entry,
                                           std::string &errorOut) {
  if (entry.manifestSha256.empty()) {
    return true;
  }
  std::string manifestPath =
      (std::filesystem::path(componentDir) / "Component.stride")
          .generic_string();
  std::string actual;
  if (!sha256File(manifestPath, actual, errorOut)) {
    return false;
  }
  if (actual != entry.manifestSha256) {
    errorOut = "Component.stride SHA-256 mismatch for '" + entry.name +
               "' (lockfile: " + entry.manifestSha256 + ", disk: " + actual + ")";
    return false;
  }
  return true;
}

} // namespace strd

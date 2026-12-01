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

#ifndef STRIDE_COMPONENTINDEX_HPP
#define STRIDE_COMPONENTINDEX_HPP

#include "stride/stridegen/componentmanifest.hpp"

#include <optional>
#include <string>
#include <vector>

namespace strd {

struct ComponentIndexEntry {
  std::string name;
  std::string version;
  ComponentKind kind = ComponentKind::Code;
  std::string description;
  std::string gitUrl;
  std::string gitTag;
  std::string archiveUrl;
  std::string sha256;
  ProvidesSpec provides;
  LifecycleInfo lifecycle;
  std::vector<ComponentRequirement> dependencies;
};

class ComponentIndex {
public:
  bool loadFromFile(const std::string &indexPath, std::string &errorOut);
  void loadDefault(const std::string &strideRoot,
                   const std::string &userStrideDirOverride = "");

  const std::vector<ComponentIndexEntry> &entries() const { return m_entries; }

  /// Case-insensitive search across name, description, systems, frameworks,
  /// platforms, and hardware. Empty query returns all entries.
  std::vector<ComponentIndexEntry> search(const std::string &query) const;

  /// Find an exact component by name (and optional version; if version is empty,
  /// returns the highest semver entry).
  std::optional<ComponentIndexEntry>
  find(const std::string &name, const std::string &version = "") const;

private:
  std::vector<ComponentIndexEntry> m_entries;
};

struct ComponentLockEntry {
  std::string name;
  std::string version;
  std::string gitUrl;
  std::string commit;
  std::string manifestSha256;
  bool pinned = false;
};

class ComponentLockfile {
public:
  bool load(const std::string &lockfilePath, std::string &errorOut);
  bool save(const std::string &lockfilePath, std::string &errorOut) const;

  void upsert(const ComponentLockEntry &entry);
  bool remove(const std::string &name);
  bool setPinned(const std::string &name, const std::string &version,
                 bool pinned);

  std::optional<ComponentLockEntry> find(const std::string &name) const;
  const std::vector<ComponentLockEntry> &entries() const { return m_entries; }

  /// Verify that `<componentDir>/Component.stride` matches `entry.manifestSha256`.
  static bool verifyManifestHash(const std::string &componentDir,
                                 const ComponentLockEntry &entry,
                                 std::string &errorOut);

private:
  std::vector<ComponentLockEntry> m_entries;
};

} // namespace strd

#endif // STRIDE_COMPONENTINDEX_HPP

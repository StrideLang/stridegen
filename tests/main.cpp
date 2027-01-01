/*
    Stride is licensed under the terms of the GNU Affero General Public License version 3.

    Copyright (C) 2022-2026 Andres Cabrera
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

    Based on BSD/MIT code by Andres Cabrera and Joseph Tilbian.

    Author: Andres Cabrera
*/

#include "gtest/gtest.h"
#include "stride/utils/astfunctions.h"
#include "stride/utils/cachemanager.h"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <random>
#include <string>

namespace {

void setEnvironment(const char *name, const std::string &value) {
#ifdef _WIN32
  _putenv_s(name, value.c_str());
#else
  setenv(name, value.c_str(), 1);
#endif
}

// The tests write programs under fixed names, in the temporary and the working
// directory. Both are a new directory of this process, so that test runs at the
// same time don't overwrite each other's files. Removed at the end.
class ProcessDirectory {
public:
  ProcessDirectory() : m_previous(std::filesystem::current_path()) {
    // What is found from the working directory has to be found before it changes
    if (const char *root = std::getenv("STRIDEROOT"); root && *root) {
      setEnvironment("STRIDEROOT", std::filesystem::absolute(root).string());
    }
    strd::ASTFunctions::getDefaultStrideRoot();

    const auto base = std::filesystem::temp_directory_path();
    std::random_device random;
    // create_directory is false if another process has the directory already
    do {
      m_path = base / ("stridegen_tests_" + std::to_string(random()));
    } while (!std::filesystem::create_directory(m_path));

    for (const char *name : {"TMPDIR", "TMP", "TEMP"}) {
      setEnvironment(name, m_path.string());
    }
    std::filesystem::current_path(m_path);
  }

  ~ProcessDirectory() {
    std::error_code ec;
    std::filesystem::current_path(m_previous, ec);
    std::filesystem::remove_all(m_path, ec);
    if (ec) {
      std::cerr << "Can't remove " << m_path << ": " << ec.message() << "\n";
    }
  }

  ProcessDirectory(const ProcessDirectory &) = delete;
  ProcessDirectory &operator=(const ProcessDirectory &) = delete;

private:
  std::filesystem::path m_previous;
  std::filesystem::path m_path;
};

} // namespace

int main(int argc, char **argv) {
  // First: it resolves relative paths in the arguments (--gtest_output)
  ::testing::InitGoogleTest(&argc, argv);
  ProcessDirectory directory;
  // Never read from cache during tests, but always regenerate cache files.
  strd::CacheManager::instance().setEnabled(true);
  strd::CacheManager::instance().setForceRecompile(true);
  return RUN_ALL_TESTS();
}

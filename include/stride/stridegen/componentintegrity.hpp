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

#ifndef STRIDE_COMPONENTINTEGRITY_HPP
#define STRIDE_COMPONENTINTEGRITY_HPP

#include <string>
#include <vector>

namespace strd {

/// Compute lowercase hex SHA-256 digest of a file.
bool sha256File(const std::string &filePath, std::string &hexOut,
                std::string &error);

/// Generate `checksums.sha256` inside `componentDir` covering Component.stride
/// and all files under src/, hardware/, platforms/, frameworks/, native/.
bool generateComponentChecksums(const std::string &componentDir,
                                std::string &error);

/// Verify `checksums.sha256` inside `componentDir`.
bool verifyComponentChecksums(const std::string &componentDir,
                              std::string &error);

/// Verify `stride.sig` if present (or required when `requireSignature` is true).
bool verifyComponentSignature(const std::string &componentDir,
                              const std::string &keyringDir,
                              bool requireSignature, std::string &error);

/// Scan a native binary for high-risk OS API imports (e.g., system, execve,
/// dlopen, LoadLibrary, VirtualAlloc). Populates `flaggedApis`.
bool auditNativeBinary(const std::string &binaryPath,
                       std::vector<std::string> &flaggedApis,
                       std::string &error);

} // namespace strd

#endif // STRIDE_COMPONENTINTEGRITY_HPP

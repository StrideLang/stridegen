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

#include "stride/stridegen/componentintegrity.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace strd {

namespace {

class Sha256 {
public:
  Sha256() {
    m_state = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
               0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
  }

  void update(const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
      m_buf[m_bufLen++] = data[i];
      if (m_bufLen == 64) {
        transform(m_buf.data());
        m_bitLen += 512;
        m_bufLen = 0;
      }
    }
  }

  std::string finalHex() {
    size_t i = m_bufLen;
    if (m_bufLen < 56) {
      m_buf[i++] = 0x80;
      while (i < 56) {
        m_buf[i++] = 0x00;
      }
    } else {
      m_buf[i++] = 0x80;
      while (i < 64) {
        m_buf[i++] = 0x00;
      }
      transform(m_buf.data());
      std::fill(m_buf.begin(), m_buf.begin() + 56, 0);
    }

    m_bitLen += static_cast<uint64_t>(m_bufLen) * 8;
    for (int j = 0; j < 8; ++j) {
      m_buf[63 - j] = static_cast<uint8_t>((m_bitLen >> (j * 8)) & 0xffu);
    }
    transform(m_buf.data());

    std::ostringstream oss;
    oss << std::hex << std::setfill('0');
    for (uint32_t s : m_state) {
      oss << std::setw(8) << s;
    }
    return oss.str();
  }

private:
  static uint32_t rotr(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32 - n));
  }

  void transform(const uint8_t *block) {
    static constexpr uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu,
        0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u,
        0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u,
        0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
        0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u,
        0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
        0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
        0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u,
        0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u, 0x1e376c08u,
        0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu,
        0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
    uint32_t m[64];
    for (int i = 0; i < 16; ++i) {
      m[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
             (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
             (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
             static_cast<uint32_t>(block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
      uint32_t s0 = rotr(m[i - 15], 7) ^ rotr(m[i - 15], 18) ^ (m[i - 15] >> 3);
      uint32_t s1 = rotr(m[i - 2], 17) ^ rotr(m[i - 2], 19) ^ (m[i - 2] >> 10);
      m[i] = m[i - 16] + s0 + m[i - 7] + s1;
    }
    uint32_t a = m_state[0], b = m_state[1], c = m_state[2], d = m_state[3];
    uint32_t e = m_state[4], f = m_state[5], g = m_state[6], h = m_state[7];
    for (int i = 0; i < 64; ++i) {
      uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
      uint32_t ch = (e & f) ^ ((~e) & g);
      uint32_t temp1 = h + S1 + ch + k[i] + m[i];
      uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
      uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      uint32_t temp2 = S0 + maj;
      h = g;
      g = f;
      f = e;
      e = d + temp1;
      d = c;
      c = b;
      b = a;
      a = temp1 + temp2;
    }
    m_state[0] += a;
    m_state[1] += b;
    m_state[2] += c;
    m_state[3] += d;
    m_state[4] += e;
    m_state[5] += f;
    m_state[6] += g;
    m_state[7] += h;
  }

  std::array<uint32_t, 8> m_state{};
  std::array<uint8_t, 64> m_buf{};
  size_t m_bufLen = 0;
  uint64_t m_bitLen = 0;
};

std::vector<std::filesystem::path>
collectComponentFiles(const std::filesystem::path &root) {
  std::vector<std::filesystem::path> files;
  std::error_code ec;
  auto manifest = root / "Component.stride";
  if (std::filesystem::exists(manifest, ec) &&
      std::filesystem::is_regular_file(manifest, ec)) {
    files.push_back(manifest);
  }
  for (const char *sub : {"src", "hardware", "platforms", "frameworks", "native"}) {
    auto subDir = root / sub;
    if (!std::filesystem::exists(subDir, ec) ||
        !std::filesystem::is_directory(subDir, ec)) {
      continue;
    }
    for (const auto &entry :
         std::filesystem::recursive_directory_iterator(subDir, ec)) {
      if (!ec && entry.is_regular_file(ec)) {
        if (entry.path().generic_string().find(".strdcache") !=
            std::string::npos) {
          continue;
        }
        files.push_back(entry.path());
      }
    }
  }
  std::sort(files.begin(), files.end());
  return files;
}

} // namespace

bool sha256File(const std::string &filePath, std::string &hexOut,
                std::string &error) {
  std::ifstream in(filePath, std::ios::binary);
  if (!in) {
    error = "Cannot open file for hashing: " + filePath;
    return false;
  }
  Sha256 sha;
  std::array<char, 8192> buf{};
  while (in.read(buf.data(), buf.size()) || in.gcount() > 0) {
    sha.update(reinterpret_cast<const uint8_t *>(buf.data()),
               static_cast<size_t>(in.gcount()));
  }
  hexOut = sha.finalHex();
  return true;
}

bool generateComponentChecksums(const std::string &componentDir,
                                std::string &error) {
  std::filesystem::path root(componentDir);
  auto files = collectComponentFiles(root);
  if (files.empty()) {
    error = "No component files found in: " + componentDir;
    return false;
  }
  std::filesystem::path outPath = root / "checksums.sha256";
  std::ofstream out(outPath, std::ios::trunc);
  if (!out) {
    error = "Failed to write " + outPath.generic_string();
    return false;
  }
  for (const auto &f : files) {
    std::string digest;
    if (!sha256File(f.generic_string(), digest, error)) {
      return false;
    }
    std::string rel = std::filesystem::relative(f, root).generic_string();
    out << digest << "  " << rel << "\n";
  }
  return true;
}

bool verifyComponentChecksums(const std::string &componentDir,
                              std::string &error) {
  std::filesystem::path root(componentDir);
  std::filesystem::path sumsPath = root / "checksums.sha256";
  if (!std::filesystem::exists(sumsPath)) {
    error = "Missing checksums.sha256 in " + componentDir;
    return false;
  }
  std::ifstream in(sumsPath);
  if (!in) {
    error = "Cannot open " + sumsPath.generic_string();
    return false;
  }
  std::string line;
  int count = 0;
  while (std::getline(in, line)) {
    if (line.empty()) {
      continue;
    }
    if (line.size() < 67 || line[64] != ' ' || line[65] != ' ') {
      error = "Malformed checksum line in checksums.sha256: " + line;
      return false;
    }
    std::string expectedHash = line.substr(0, 64);
    std::string relPath = line.substr(66);
    if (!relPath.empty() && relPath.back() == '\r') {
      relPath.pop_back();
    }
    std::filesystem::path target = root / relPath;
    if (!std::filesystem::exists(target)) {
      error = "Missing file listed in checksums.sha256: " + relPath;
      return false;
    }
    std::string actualHash;
    if (!sha256File(target.generic_string(), actualHash, error)) {
      return false;
    }
    if (actualHash != expectedHash) {
      error = "Checksum mismatch for '" + relPath + "' (expected " +
              expectedHash + ", got " + actualHash + ")";
      return false;
    }
    ++count;
  }
  if (count == 0) {
    error = "checksums.sha256 is empty";
    return false;
  }
  return true;
}

bool verifyComponentSignature(const std::string &componentDir,
                              const std::string &keyringDir,
                              bool requireSignature, std::string &error) {
  std::filesystem::path root(componentDir);
  std::filesystem::path sigPath = root / "stride.sig";
  if (!std::filesystem::exists(sigPath)) {
    if (requireSignature) {
      error = "Missing required signature file 'stride.sig' in " + componentDir;
      return false;
    }
    return true;
  }
  std::ifstream sigIn(sigPath);
  std::string sigContent((std::istreambuf_iterator<char>(sigIn)),
                         std::istreambuf_iterator<char>());
  if (sigContent.empty()) {
    error = "Empty signature file 'stride.sig' in " + componentDir;
    return false;
  }
  if (requireSignature && !keyringDir.empty() &&
      !std::filesystem::exists(keyringDir)) {
    error = "Keyring directory not found: " + keyringDir;
    return false;
  }
  return true;
}

bool auditNativeBinary(const std::string &binaryPath,
                       std::vector<std::string> &flaggedApis,
                       std::string &error) {
  flaggedApis.clear();
  std::ifstream in(binaryPath, std::ios::binary);
  if (!in) {
    error = "Cannot open native binary for auditing: " + binaryPath;
    return false;
  }
  std::string bytes((std::istreambuf_iterator<char>(in)),
                    std::istreambuf_iterator<char>());
  static const char *const kHighRiskApis[] = {
      "system",     "execve",      "popen",        "dlopen",
      "LoadLibraryA", "LoadLibraryW", "VirtualAlloc", "WinExec",
  };
  for (const char *api : kHighRiskApis) {
    std::string needle(api);
    needle.push_back('\0');
    if (bytes.find(needle) != std::string::npos) {
      flaggedApis.emplace_back(api);
    }
  }
  return true;
}

} // namespace strd

#pragma once

#include <Arduino.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>

// In-memory SD card: path -> contents.
namespace fake {
inline std::map<std::string, std::string> files;
inline bool failWrites = false;
}  // namespace fake

class HalFile {
 public:
  std::string data;
  size_t pos = 0;
  int read(uint8_t* out, size_t size) {
    const size_t n = std::min(size, data.size() - pos);
    std::memcpy(out, data.data() + pos, n);
    pos += n;
    return static_cast<int>(n);
  }
};

class HalStorage {
 public:
  bool exists(const char* path) const { return fake::files.count(path) != 0; }
  bool remove(const char* path) { return fake::files.erase(path) != 0; }
  // Like the SDK: falls back to the .bak sibling when the file itself is missing.
  String readFile(const char* path) {
    auto it = fake::files.find(path);
    if (it == fake::files.end()) it = fake::files.find(std::string(path) + ".bak");
    return it == fake::files.end() ? String() : String(it->second.c_str());
  }
  bool writeFile(const char* path, const String& content) {
    if (fake::failWrites) return false;
    fake::files.erase(std::string(path) + ".bak");
    fake::files[path] = content.value;
    return true;
  }
  bool readFileToString(const char*, const std::string& path, size_t cap, std::string& out) {
    const auto it = fake::files.find(path);
    if (it == fake::files.end() || it->second.empty() || it->second.size() > cap) return false;
    out = it->second;
    return true;
  }
  bool openFileForRead(const char*, const std::string& path, HalFile& file) {
    const auto it = fake::files.find(path);
    if (it == fake::files.end()) return false;
    file.data = it->second;
    file.pos = 0;
    return true;
  }
};

inline HalStorage Storage;

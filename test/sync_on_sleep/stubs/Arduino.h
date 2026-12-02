#pragma once

#include <cstdint>
#include <string>

inline unsigned long fakeMillis = 0;
inline unsigned long millis() { return fakeMillis; }

class String {
 public:
  String() = default;
  String(const char* s) : value(s ? s : "") {}
  bool reserve(size_t n) {
    value.reserve(n);
    return true;
  }
  bool isEmpty() const { return value.empty(); }
  const char* c_str() const { return value.c_str(); }
  String& operator+=(const char* s) {
    value += s;
    return *this;
  }
  String& operator+=(char c) {
    value += c;
    return *this;
  }
  String& operator+=(unsigned n) {
    value += std::to_string(n);
    return *this;
  }
  std::string value;
};

#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>

constexpr int FILE_READ = 0, FILE_WRITE = 1;
struct {
  void println(const char*) {}
} Serial;

struct String {
  std::string bytes;
  bool reserve(size_t n) { bytes.reserve(n); return true; }
  size_t write(uint8_t c) { bytes.push_back(char(c)); return 1; }
  size_t write(const uint8_t* p, size_t n) {
    bytes.append(reinterpret_cast<const char*>(p), n);
    return n;
  }
  size_t length() const { return bytes.size(); }
  const char* c_str() const { return bytes.c_str(); }
};

struct File {
  std::string *data;
  bool shortWrite;
  size_t pos = 0;
  explicit operator bool() const { return data != nullptr; }
  size_t size() const { return data->size(); }
  size_t write(const uint8_t* buf, size_t n) {
    if (shortWrite && n) --n;
    data->assign(reinterpret_cast<const char*>(buf), n);
    return n;
  }
  int read() { return pos < size() ? uint8_t((*data)[pos++]) : -1; }
  size_t read(uint8_t* buf, size_t n) {
    n = std::min(n, size() - pos);
    memcpy(buf, data->data() + pos, n);
    pos += n;
    return n;
  }
  size_t readBytes(char *buf, size_t n) { return read(reinterpret_cast<uint8_t*>(buf), n); }
  void close() {}
};

struct {
  std::map<std::string,std::string> files;
  bool shortWrite = false, failRename = false;
  unsigned writes = 0;
  bool begin(bool format) { return format; }
  bool exists(const char *p) { return files.count(p) != 0; }
  bool remove(const char *p) { return files.erase(p) != 0; }
  bool rename(const char *from, const char *to) {
    if (failRename && !strcmp(to, "/config.json")) return false;
    files[to] = files.at(from);
    return remove(from);
  }
  File open(const char *p, int mode) {
    if (mode == FILE_WRITE) { ++writes; files[p].clear(); }
    return {exists(p) ? &files.at(p) : nullptr, shortWrite};
  }
} LittleFS;

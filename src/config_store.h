#pragma once
#include <LittleFS.h>
#include <esp_partition.h>
#include "config_validation.h"

namespace configStore {
constexpr char current[] = "/config.json";
constexpr char backup[] = "/config.bak";
constexpr char temp[] = "/config.tmp";
static bool currentValid = false;
static bool mounted = false;

// Bei der Erstinstallation nur eine vollständig leere Datenpartition formatieren.
inline bool mount() {
  if (LittleFS.begin(false)) return true;
  const auto *partition = esp_partition_find_first(
    ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "spiffs");
  if (!partition) return false;
  uint8_t bytes[512];
  for (size_t pos = 0; pos < partition->size; pos += sizeof(bytes)) {
    if (esp_partition_read(partition, pos, bytes, sizeof(bytes)) != ESP_OK) return false;
    for (auto byte : bytes) if (byte != 0xff) return false;
  }
  return LittleFS.begin(true);
}

inline bool read(const char *path, JsonDocument &doc) {
  if (!LittleFS.exists(path)) return false;
  File file = LittleFS.open(path, FILE_READ);
  if (!file || deserializeJson(doc, file)) return false;
  return doc["wifi"].is<JsonObject>() && !resolveConfig(doc);
}

inline bool load(JsonDocument &doc) {
  if (!mounted) return false;
  currentValid = read(current, doc);
  if (currentValid) return true;
  if (!read(backup, doc)) return false;
  Serial.println("Konfiguration aus Sicherung geladen");
  return true;
}

inline bool matches(const char *path, const String &data) {
  if (!LittleFS.exists(path)) return false;
  File file = LittleFS.open(path, FILE_READ);
  if (!file || file.size() != data.length()) return false;
  uint8_t buf[256];
  for (size_t pos = 0; pos < data.length();) {
    size_t n = file.read(buf, sizeof(buf));
    if (!n || n > data.length() - pos || memcmp(buf, data.c_str() + pos, n)) return false;
    pos += n;
  }
  return true;
}

inline bool save(const JsonDocument &doc) {
  if (!mounted || doc.overflowed()) return false;
  String data;
  const size_t size = measureJson(doc);
  if (!data.reserve(size) || serializeJson(doc, data) != size || data.length() != size) return false;
  if (currentValid && matches(current, data)) return true;
  File file = LittleFS.open(temp, FILE_WRITE);
  if (!file) return false;
  size_t written = file.write((const uint8_t*)data.c_str(), data.length());
  file.close();
  if (written != data.length() || !matches(temp, data)) return false;
  // Nach einem unterbrochenen Wechsel bleibt mindestens die Sicherung lesbar.
  if (currentValid) {
    if (LittleFS.exists(backup) && !LittleFS.remove(backup)) return false;
    if (!LittleFS.rename(current, backup)) return false;
    currentValid = false;
  } else if (LittleFS.exists(current) && !LittleFS.remove(current)) return false;
  currentValid = LittleFS.rename(temp, current);
  return currentValid;
}
}

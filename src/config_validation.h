#pragma once
#include <ArduinoJson.h>

// Alte Backups referenzieren Pattern per Index. Ab Version 2 hat die ID Vorrang.
// Auf dem Gerät bleibt der berechnete Index für den Player und alte Clients erhalten.
inline const char* resolveConfig(JsonDocument &doc) {
  if (!doc["patterns"].is<JsonArray>() || !doc["groups"].is<JsonArray>() ||
      !doc["lights"].is<JsonArray>()) return "Konfiguration unvollständig";
  if ((doc["version"] | 1) > 2) return "Unbekannte Konfigurationsversion";
  auto pats = doc["patterns"].as<JsonArray>();
  auto groups = doc["groups"].as<JsonArray>();
  int index = 0;
  for (JsonObject p : pats) {
    if (!p["steps"].is<JsonArray>()) return "Ungültiges Pattern";
    if (p["id"].isNull()) p["id"] = index;
    if (!p["id"].is<int>() || p["id"].as<int>() < 0) return "Ungültige Pattern-ID";
    for (int i = 0; i < index; ++i)
      if (pats[i]["id"] == p["id"]) return "Doppelte Pattern-ID";
    ++index;
    JsonArray steps = p["steps"].as<JsonArray>();
    for (JsonObject step : steps)
      if (!step["duration_ms"].is<uint16_t>() || !step["level"].is<uint8_t>())
        return "Ungültige Dauer oder Helligkeit";
  }
  index = 0;
  for (JsonObject g : groups) {
    if (!g["id"].is<int>()) return "Ungültige Gruppen-ID";
    for (int i = 0; i < index; ++i)
      if (groups[i]["id"] == g["id"]) return "Doppelte Gruppen-ID";
    ++index;
  }
  for (JsonObject l : doc["lights"].as<JsonArray>()) {
    if (!l["groupId"].is<int>()) return "Gruppen-ID fehlt";
    bool found = false;
    for (JsonObject g : groups) if (g["id"] == l["groupId"]) found = true;
    if (!found) return "Gruppe fehlt";
    if (!l["patternId"].isNull()) {
      if (!l["patternId"].is<int>()) return "Ungültige Pattern-ID";
      index = 0;
      for (JsonObject p : pats) {
        if (p["id"] == l["patternId"]) break;
        ++index;
      }
    } else index = l["patternIndex"] | -1;
    if (index < 0 || size_t(index) >= pats.size()) return "Pattern fehlt";
    l["patternIndex"] = index;
    l["patternId"] = pats[index]["id"].as<int>();
  }
  doc["version"] = 2;
  return doc.overflowed() ? "Konfiguration zu groß" : nullptr;
}

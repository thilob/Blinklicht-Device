#include <Arduino.h>
#include "web_ui.h"
#include <WiFi.h>
#include <esp_mac.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <LittleFS.h>
#include <ArduinoJson.h>
#include <FS.h>
#include <esp32-hal-bt.h>
#include <ESPmDNS.h>
#include <vector>
#include "board_config.h"  // Board-spezifische Pin-Konfiguration
#include "pwm_output.h"
#include "pattern_clock.h"
#include "config_store.h"
#include <mutex>
#include <algorithm>

/* =========================================================================
   Blaulicht-Controller (Multi-Board ESP32)
   - Flexible Ausgänge (board-abhängig), PWM (LEDC) 5 kHz / 8-bit, nicht-blockierend
   - Mehrere Patterns (letzter Step = Ruhepause), CRUD via Web-UI (AP/STA) ODER CLI
   - Lights: pin, channel, patternIndex, extraPauseMs, groupId, phase_ms
   - Gruppen an/aus (freeze der Zeit), Phasenverschiebung pro Ausgang
   - Persistenz: /config.json (LittleFS)
   - WLAN: AP (eindeutige SSID + Captive Portal) / STA (DHCP + mDNS Hostname)
   - JsonDocument-API (ArduinoJson v7)
   - NEU: /api/wifi (nur WLAN), /api/config (nur Logik) => getrenntes Anwenden
   - Board-System: Pin-Konfiguration via board_config.h + platformio.ini
   ========================================================================= */

/// -------------------- AP-/Netzwerk-Defaults --------------------
static const IPAddress AP_IP  (192,168,4,1);
static const IPAddress AP_GW  (192,168,4,1);
static const IPAddress AP_MASK(255,255,255,0);

/// -------------------- (Optionale) Gamma-Korrektur --------------------
constexpr bool GAMMA_CORRECTION = false;
static uint8_t gammaTable[256];
static inline uint8_t applyGamma(uint8_t v) {
  if (!GAMMA_CORRECTION) return v;
  return gammaTable[v];
}
static void buildGammaTable() {
  for (int i = 0; i < 256; ++i) {
    float norm = i / 255.0f;
    float gamma = powf(norm, 2.2f);
    gammaTable[i] = (uint8_t)roundf(gamma * 255.0f);
  }
}

/// -------------------- Datenmodelle --------------------

struct Pattern {
  int id = -1;
  String               name;
  std::vector<LEDStep> steps;  // letzter Step = Ruhepause
};

struct GroupCfg {
  int     id;
  String  name;
  bool    enabled;
  bool    inverted = false;
};

static bool isOutputPin(long pin) {
  if (pin < 0 || pin >= SOC_GPIO_PIN_COUNT || pin == RESET_WIFI_PIN) return false;
#if defined(CONFIG_IDF_TARGET_ESP32)
  if (pin >= 6 && pin <= 11) return false; // SPI flash
  if (pin == 20) return false; // Nicht am DevKit herausgeführt
  if (pin == 1 || pin == 3) return false; // UART0 für die serielle CLI
#endif
  return (SOC_GPIO_VALID_OUTPUT_GPIO_MASK & (1ULL << pin)) != 0;
}

struct LightCfg {
  int pin; // Auch ungültige Altwerte zur Korrektur anzeigen.
  int channel;
  int     patternIndex;   // Index in patterns[]
  int     extraPauseMs;   // -1 => keine Zusatzpause; sonst Zusatzdauer für den letzten Step
  int     groupId;
  int     phase_ms;       // Phasenverschiebung relativ zum Pattern-Zyklus (>=0)
};

static std::vector<Pattern>  patterns;
static std::vector<GroupCfg> groups;
static std::vector<LightCfg> lights;

static bool outputAvailable(int pin, int channel, int skip = -1) {
  if (!isOutputPin(pin) || channel < 0 || channel >= MAX_LEDC_CHANNELS) return false;
  for (size_t i = 0; i < lights.size(); ++i) {
    if ((int)i != skip && (lights[i].pin == pin || lights[i].channel == channel)) return false;
  }
  return true;
}

/// -------------------- WLAN-Config (persistiert) --------------------
static bool   wifiEnabled  = true;    // Hauptschalter
static String wifiModeCfg  = "ap";    // "ap" | "sta"
static String apSsidCfg    = "";      // leer => wird zu "Blaulicht-XXXX"
static String apPassCfg    = "";      // leer => offener AP
static String staSsidCfg   = "";
static String staPassCfg   = "";
static constexpr char HOST_NAME[] = "blaulicht";

static WebServer server(80);
static bool serverRunning = false;
// Captive-DNS (nur im AP-Modus aktiv)
static DNSServer dnsServer;
// Flag für verzögerten WiFi-Neustart (Race Condition vermeiden)
static bool wifiRestartPending = false;
// Flag für Setup-Phase (verhindert vorzeitige Player-Updates)
static bool systemReady = false;

/// -------------------- Helpers --------------------
static const GroupCfg* findGroup(int gid) {
  for (const auto &g : groups) if (g.id == gid) return &g;
  return nullptr;
}

static String uniqueMacSuffix() {
  uint8_t mac[6] = {}; esp_read_mac(mac, ESP_MAC_WIFI_STA);
  char buf[7]; snprintf(buf, sizeof(buf), "%02X%02X%02X", mac[3], mac[4], mac[5]);
  return String(buf);
}
static String makeDefaultApSsid() {
  return String("Blaulicht-") + uniqueMacSuffix();
}

/// -------------------- Player für EINEN Ausgang --------------------
static PwmTest pwmTest;

// Nur der PWM-Task und die kurzen Synchronisationsabschnitte greifen auf
// diese Kopien zu. Dateizugriffe und Netzwerkoperationen halten kein PWM-Lock.
struct PatternPlayer {
  int gpio, channel;
  bool enabled = false;
  PatternClock clock;
  PwmOutput output;
};
static std::vector<PatternPlayer> players;
static std::mutex pwmMutex;
static bool pwmTaskRunning = false;

static void tickLocked(uint32_t now) {
  if (!pwmTest.remaining(now)) pwmTest = {};
  for (auto &p : players) {
    auto duty = p.clock.sample(now, p.enabled);
    p.output.write(pwmTest.pin == p.gpio ? pwmTest.value(now) : applyGamma(duty));
  }
}

static void pwmLoop(void*) {
  for (;;) {
    {
      std::lock_guard<std::mutex> guard(pwmMutex);
      tickLocked(millis());
    }
    vTaskDelay(1);
  }
}

static void applyHardware() {
  std::lock_guard<std::mutex> guard(pwmMutex);
  pwmTest = {};
  for (auto it = players.begin(); it != players.end();) {
    bool keep = false;
    for (const auto &l : lights)
      if (l.pin == it->gpio && l.channel == it->channel) keep = true;
    if (keep) { ++it; continue; }
    if (!it->output.detach()) Serial.println("LEDC: Freigabe fehlgeschlagen");
    it = players.erase(it);
  }
  const uint32_t now = millis();
  bool used[MAX_LEDC_CHANNELS] = {};
  for (const auto &l : lights) {
    if (!isOutputPin(l.pin) || l.channel < 0 || l.channel >= MAX_LEDC_CHANNELS || used[l.channel]) continue;
    const auto *group = findGroup(l.groupId);
    const bool activeLow = group && group->inverted;
    auto it = std::find_if(players.begin(), players.end(), [&](const auto &p) {
      return p.gpio == l.pin && p.channel == l.channel;
    });
    if (it == players.end()) {
      players.emplace_back();
      auto &p = players.back();
      p.gpio = l.pin;
      p.channel = l.channel;
      if (!p.output.attach(p.gpio, p.channel, activeLow)) {
        Serial.printf("LEDC: GPIO %d, Kanal %d inaktiv\n", l.pin, l.channel);
        players.pop_back();
        continue;
      }
      it = players.end() - 1;
    }
    used[l.channel] = true;
    it->enabled = group && group->enabled;
    it->output.setActiveLow(activeLow);
    if (size_t(l.patternIndex) < patterns.size())
      it->clock.reset(patterns[l.patternIndex].steps, l.extraPauseMs, l.phase_ms, now);
    else it->clock.reset({}, 0, 0, now);
  }
  tickLocked(now);
}

static void updateGroup(const GroupCfg &group) {
  std::lock_guard<std::mutex> guard(pwmMutex);
  for (const auto &l : lights) {
    if (l.groupId != group.id) continue;
    for (auto &p : players) if (p.gpio == l.pin) {
      p.enabled = group.enabled;
      p.output.setActiveLow(group.inverted);
      if (pwmTest.pin == p.gpio) pwmTest = {};
    }
  }
  tickLocked(millis());
}

/// -------------------- Persistenz --------------------
static void encodeWifi(JsonDocument &doc, bool secrets) {
  JsonObject jw = doc["wifi"].to<JsonObject>();
  jw["enabled"] = wifiEnabled;
  jw["mode"]    = wifiModeCfg; // "ap" | "sta"
  JsonObject jwa = jw["ap"].to<JsonObject>();
  jwa["ssid"]     = apSsidCfg.length() ? apSsidCfg : makeDefaultApSsid();
  if (secrets) jwa["password"] = apPassCfg;
  else jwa["hasPassword"] = apPassCfg.length() != 0;
  JsonObject jws = jw["sta"].to<JsonObject>();
  jws["ssid"]     = staSsidCfg;
  if (secrets) jws["password"] = staPassCfg;
  else jws["hasPassword"] = staPassCfg.length() != 0;
}

static void encodeConfig(JsonDocument &doc, bool secrets) {
  doc["version"] = 2;
  encodeWifi(doc, secrets);

  // patterns
  JsonArray jPatterns = doc["patterns"].to<JsonArray>();
  for (const auto &p : patterns) {
    JsonObject jp = jPatterns.add<JsonObject>();
    jp["id"] = p.id;
    jp["name"] = p.name;
    JsonArray jSteps = jp["steps"].to<JsonArray>();
    for (const auto &st : p.steps) {
      JsonObject js = jSteps.add<JsonObject>();
      js["duration_ms"] = st.duration_ms;
      js["level"]       = st.level;
      js["fade"]        = st.fade;
    }
  }
  // groups
  JsonArray jGroups = doc["groups"].to<JsonArray>();
  for (const auto &g : groups) {
    JsonObject jg = jGroups.add<JsonObject>();
    jg["id"] = g.id; jg["name"] = g.name; jg["enabled"] = g.enabled;
    jg["inverted"] = g.inverted;
  }
  // lights
  JsonArray jLights = doc["lights"].to<JsonArray>();
  for (const auto &L : lights) {
    JsonObject jl = jLights.add<JsonObject>();
    jl["pin"]            = L.pin;
    jl["channel"]        = L.channel;
    if (size_t(L.patternIndex) < patterns.size()) jl["patternId"] = patterns[L.patternIndex].id;
    jl["patternIndex"]   = L.patternIndex;
    jl["extraPauseMs"]   = L.extraPauseMs;
    jl["groupId"]        = L.groupId;
    jl["phase_ms"]       = L.phase_ms;
  }

}

static bool saveConfig() {
  JsonDocument doc;
  encodeConfig(doc, true);
  return configStore::save(doc);
}

static void decodeWifi(JsonDocument &doc) {
  // WLAN
  wifiEnabled = (bool)(doc["wifi"]["enabled"] | true);
  wifiModeCfg = String(doc["wifi"]["mode"]    | "ap");
  if (doc["wifi"]["ap"].is<JsonObject>()) {
    apSsidCfg = String(doc["wifi"]["ap"]["ssid"]     | "");
    apPassCfg = String(doc["wifi"]["ap"]["password"] | "");
  }
  if (doc["wifi"]["sta"].is<JsonObject>()) {
    staSsidCfg= String(doc["wifi"]["sta"]["ssid"]     | "");
    staPassCfg= String(doc["wifi"]["sta"]["password"] | "");
  }

}

static void decodeLights(JsonDocument &doc) {
  patterns.clear(); groups.clear(); lights.clear();

  for (JsonObject jp : doc["patterns"].as<JsonArray>()) {
    Pattern p; p.id = jp["id"].as<int>(); p.name = jp["name"] | "";
    JsonArray steps = jp["steps"].as<JsonArray>();
    for (JsonObject js : steps) {
      LEDStep st;
      st.duration_ms = (uint16_t)(js["duration_ms"] | 0);
      st.level       = (uint8_t) (js["level"]       | 0);
      st.fade        = (bool)    (js["fade"]        | false);
      p.steps.push_back(st);
    }
    patterns.push_back(std::move(p));
  }

  for (JsonObject jg : doc["groups"].as<JsonArray>()) {
    GroupCfg g;
    g.id      = (int)(jg["id"]      | 0);
    g.name    = jg["name"] | "";
    g.enabled = (bool)(jg["enabled"] | true);
    g.inverted = jg["inverted"] | false;
    groups.push_back(std::move(g));
  }

  for (JsonObject jl : doc["lights"].as<JsonArray>()) {
    LightCfg L;
    L.pin            = jl["pin"].is<int>() ? jl["pin"].as<int>() : -1;
    L.channel        = jl["channel"] | -1;
    L.patternIndex   = jl["patternIndex"].as<int>();
    if (!jl["extraPauseMs"].isNull())      L.extraPauseMs = (int)(jl["extraPauseMs"] | -1);
    else                                   L.extraPauseMs = (int)(jl["restOverrideMs"] | -1);
    L.groupId        = (int)     (jl["groupId"]       | 0);
    L.phase_ms       = (int)     (jl["phase_ms"]      | 0);
    lights.push_back(std::move(L));
  }
}

static bool loadConfig() {
  JsonDocument doc;
  if (!configStore::load(doc)) return false;
  decodeWifi(doc);
  decodeLights(doc);
  return true;
}

static int nextPatternId() {
  int id = 0;
  for (const auto &p : patterns) if (p.id >= id && p.id < INT_MAX) id = p.id + 1;
  return id;
}

static void makeDefaultConfig() {
  wifiEnabled = true;
  wifiModeCfg = "ap";
  apSsidCfg   = "";     // automatisch "Blaulicht-XXXX"
  apPassCfg   = "";     // offen
  staSsidCfg  = "";
  staPassCfg  = "";

  patterns.clear(); groups.clear(); lights.clear();

  // Default-Patterns aus dem aktuellen Live-Stand des Devkits übernehmen
  {
    Pattern p; p.id = nextPatternId(); p.name = "Pat0-Blaulicht_Dreifachblitz";
    LEDStep s[] = {
      {30,255,false},{30,0,false},{30,255,false},{30,0,false},
      {150,255,false},{30,0,true},{30,255,false},{0,0,false},{250,0,false}
    };
    p.steps.assign(std::begin(s), std::end(s));
    patterns.push_back(std::move(p));
  }
  {
    Pattern p; p.id = nextPatternId(); p.name = "Pat1-DoppelStrobeWeich";
    LEDStep s[] = { {60,255,true},{40,0,true},{60,255,true},{40,0,true},{180,0,false} };
    p.steps.assign(std::begin(s), std::end(s));
    patterns.push_back(std::move(p));
  }
  {
    Pattern p; p.id = nextPatternId(); p.name = "Drehspiegel";
    LEDStep s[] = { {120,255,true},{500,0,false} };
    p.steps.assign(std::begin(s), std::end(s));
    patterns.push_back(std::move(p));
  }
  {
    Pattern p; p.id = nextPatternId(); p.name = "Xenonblitzer einfach";
    LEDStep s[] = { {30,255,false},{300,0,false} };
    p.steps.assign(std::begin(s), std::end(s));
    patterns.push_back(std::move(p));
  }
  {
    Pattern p; p.id = nextPatternId(); p.name = "Xenonblitz doppelt";
    LEDStep s[] = { {30,255,false},{100,0,false},{30,255,false},{300,0,false} };
    p.steps.assign(std::begin(s), std::end(s));
    patterns.push_back(std::move(p));
  }

  groups.push_back({0,"Front",true});
  groups.push_back({1,"Heck", true});

  // Automatisch Lights basierend auf Board-Konfiguration erstellen
  lights.clear();
  for (size_t i = 0; i < DEFAULT_LED_OUTPUTS; ++i) {
    LightCfg L;
    L.pin = LED_PINS[i];
    L.channel = (uint8_t)i;
    L.patternIndex = (i % 2 == 0) ? 0 : 1;  // Abwechselnd Pattern 0 und 1
    L.extraPauseMs = -1;
    L.groupId = (i < DEFAULT_LED_OUTPUTS / 2) ? 0 : 1;  // Vordere Hälfte = Front, Rest = Heck
    L.phase_ms = (int)(i * 50);  // Phasenverschiebung
    lights.push_back(L);
  }
}

/// -------------------- Static Files --------------------
static void serveUi() {
  server.sendHeader("Content-Encoding", "gzip");
  server.sendHeader("Cache-Control", "no-cache");
  server.send_P(200, "text/html; charset=utf-8", reinterpret_cast<const char*>(webUi), sizeof(webUi));
}

static void sendJSON(const String &json) {
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json; charset=utf-8", json);
}
static bool isAPModeActive() {
  return WiFi.getMode() == WIFI_AP || WiFi.getMode() == WIFI_AP_STA;
}

// Captive-Portal: nur für HTML, nie für API
static bool handleCaptivePortalRedirect()
{
  const String uri = server.uri();
  if (uri.startsWith("/api/")) return false;
  const String accept = server.header("Accept");
  if (accept.indexOf("application/json") >= 0) return false;
  if (!isAPModeActive()) return false;

  IPAddress ip = WiFi.softAPIP();
  String host = server.hostHeader(); host.toLowerCase();
  if (host != ip.toString()) {
    server.sendHeader("Location", String("http://") + ip.toString() + "/");
    server.send(302, "text/plain", "");
    return true;
  }
  return false;
}

/// -------------------- REST Endpoints --------------------
// --- Vollständige Konfiguration lesen (für UI) ---
static void handleGetConfig() {
  if (wifiRestartPending) { server.send(503, "text/plain", "Server restarting"); return; }
  JsonDocument doc;
  encodeConfig(doc, false);
  String out; serializeJson(doc, out);
  sendJSON(out);
}

// --- NUR Logik speichern (keine WLAN-Änderung / kein WLAN-Restart) ---
static void handlePutConfig() {
  if (wifiRestartPending) { server.send(503, "text/plain", "Server restarting"); return; }
  if (!server.hasArg("plain")) { server.send(400, "text/plain", "Missing body"); return; }
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, server.arg("plain"));
  if (err) { server.send(400, "text/plain", String("JSON error: ")+err.c_str()); return; }

  // Pflicht: patterns/groups/lights
  if (!doc["patterns"].is<JsonArray>() || !doc["lights"].is<JsonArray>() || !doc["groups"].is<JsonArray>()) {
    server.send(400,"text/plain","Invalid JSON structure (patterns/groups/lights required)"); return;
  }

  bool usedPins[SOC_GPIO_PIN_COUNT] = {};
  bool usedChannels[MAX_LEDC_CHANNELS] = {};
  for (JsonVariantConst light : doc["lights"].as<JsonArrayConst>()) {
    JsonVariantConst pin = light["pin"];
    JsonVariantConst channel = light["channel"];
    if (!pin.is<int>() || !isOutputPin(pin.as<int>()) || usedPins[pin.as<int>()]) {
      server.send(400, "text/plain", "Ungültiger GPIO für LED-Ausgang"); return;
    }
    if (!channel.is<unsigned>() || channel.as<unsigned>() >= MAX_LEDC_CHANNELS ||
        usedChannels[channel.as<unsigned>()]) {
      server.send(400, "text/plain", "LEDC-Kanal ungültig oder bereits belegt"); return;
    }
    usedPins[pin.as<int>()] = true;
    usedChannels[channel.as<unsigned>()] = true;
  }

  if (const char *error = resolveConfig(doc)) {
    server.send(400, "text/plain", error); return;
  }
  auto oldPatterns = std::move(patterns);
  auto oldGroups = std::move(groups);
  auto oldLights = std::move(lights);
  decodeLights(doc);
  doc.clear();
  if (!saveConfig()) {
    patterns = std::move(oldPatterns);
    groups = std::move(oldGroups);
    lights = std::move(oldLights);
    server.send(500, "text/plain", "Speichern fehlgeschlagen"); return;
  }
  applyHardware();
  server.send(200, "text/plain", "OK");
}

static void handleGroupToggle() {
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) || !doc["id"].is<int>() || !doc["enabled"].is<bool>()) {
    server.send(400, "text/plain", "Ungültige Gruppe"); return;
  }
  for (auto &g : groups) if (g.id == doc["id"].as<int>()) {
    bool old = g.enabled;
    g.enabled = doc["enabled"].as<bool>();
    if (old != g.enabled && !saveConfig()) {
      g.enabled = old;
      server.send(500, "text/plain", "Speichern fehlgeschlagen"); return;
    }
    if (old != g.enabled) updateGroup(g);
    server.send(200, "text/plain", "OK"); return;
  }
  server.send(404, "text/plain", "Gruppe zuerst speichern");
}

// --- NUR WLAN lesen/schreiben ---
static void handleGetWifi() {
  if (wifiRestartPending) { server.send(503, "text/plain", "Server restarting"); return; }
  JsonDocument doc;
  encodeWifi(doc, false);
  String out; serializeJson(doc, out);
  sendJSON(out);
}

static void stopWiFi(); // fwd
void   startWiFi();     // fwd

static void handlePutWifi() {
  if (wifiRestartPending) { server.send(503, "text/plain", "Server restarting"); return; }
  if (!server.hasArg("plain")) { server.send(400, "text/plain", "Missing body"); return; }
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, server.arg("plain"));
  if (err) { server.send(400, "text/plain", String("JSON error: ")+err.c_str()); return; }

  // Beide Formate unterstützen: direktes WLAN-Objekt und { "wifi": { ... } }.
  JsonVariant wifiDoc = doc["wifi"];
  if (!wifiDoc.is<JsonObject>() && doc.is<JsonObject>()) {
    wifiDoc = doc.as<JsonVariant>();
  }
  if (!wifiDoc.is<JsonObject>()) { server.send(400,"text/plain","Missing wifi object"); return; }

  JsonDocument previous;
  encodeWifi(previous, true);
  if (previous.overflowed()) { server.send(500, "text/plain", "Speicher voll"); return; }
  // Ein fehlendes Passwort behält den gespeicherten Wert bei.
  wifiEnabled = (bool)(wifiDoc["enabled"] | wifiEnabled);
  String newMode = String( wifiDoc["mode"] | wifiModeCfg.c_str() );
  newMode.toLowerCase();
  if (newMode == "ap" || newMode == "sta") wifiModeCfg = newMode;

  if (wifiDoc["ap"].is<JsonObject>()) {
    apSsidCfg = String( wifiDoc["ap"]["ssid"]     | apSsidCfg.c_str() );
    apPassCfg = String( wifiDoc["ap"]["password"] | apPassCfg.c_str() );
  }
  if (wifiDoc["sta"].is<JsonObject>()) {
    staSsidCfg= String( wifiDoc["sta"]["ssid"]     | staSsidCfg.c_str() );
    staPassCfg= String( wifiDoc["sta"]["password"] | staPassCfg.c_str() );
  }

  if ((apPassCfg.length() && apPassCfg.length() < 8) || apPassCfg.length() > 63 ||
      apSsidCfg.length() > 32 || staSsidCfg.length() > 32 || staPassCfg.length() > 64 ||
      (wifiEnabled && wifiModeCfg == "sta" && !staSsidCfg.length())) {
    decodeWifi(previous);
    server.send(400, "text/plain", "SSID oder Passwortlänge ungültig"); return;
  }
  if (!saveConfig()) {
    decodeWifi(previous);
    server.send(500, "text/plain", "WLAN konnte nicht gespeichert werden"); return;
  }
  server.send(200, "text/plain", "OK");
}

static void handleApplyConfig() {
  if (wifiRestartPending) { server.send(503, "text/plain", "Server restarting"); return; }
  applyHardware();
  server.send(200, "text/plain", "OK (config applied)");
}

static void handleApplyWifi() {
  if (wifiRestartPending) { server.send(503, "text/plain", "Server restarting"); return; }

  server.send(200, "text/plain", "OK (wifi applying)");

  serverRunning = false;
  wifiRestartPending = true;
}



static void handlePwmTest() {
  if (!systemReady || wifiRestartPending) {
    server.send(503, "text/plain", "Controller startet"); return;
  }
  JsonDocument doc;
  if (server.method() == HTTP_POST) {
    if (deserializeJson(doc, server.arg("plain"))) {
      server.send(400, "text/plain", "Ungültiges JSON"); return;
    }
    const String mode = doc["mode"] | "";
    if (mode == "stop") {
      std::lock_guard<std::mutex> guard(pwmMutex);
      pwmTest = {};
    } else {
      int pin = doc["pin"].is<int>() ? doc["pin"].as<int>() : -1;
      bool attached = false;
      for (const auto &player : players) if (player.gpio == pin) attached = true;
      if (!attached || (mode != "level" && mode != "fade") ||
          (mode == "level" && !doc["level"].is<uint8_t>()) ||
          (!doc["inverted"].isNull() && !doc["inverted"].is<bool>())) {
        server.send(400, "text/plain", "Ungültiger PWM-Test"); return;
      }
      std::lock_guard<std::mutex> guard(pwmMutex);
      pwmTest = {pin, millis(), doc["level"].as<uint8_t>(), mode == "fade", doc["inverted"] | false};
    }
    doc.clear();
  }
  std::unique_lock<std::mutex> guard(pwmMutex);
  tickLocked(millis());
  doc["pin"] = pwmTest.pin;
  doc["mode"] = pwmTest.pin < 0 ? "stop" : (pwmTest.fade ? "fade" : "level");
  doc["remaining_ms"] = pwmTest.remaining(millis());
  doc["inverted"] = pwmTest.inverted;
  JsonArray outputs = doc["outputs"].to<JsonArray>();
  for (const auto &player : players) {
    JsonObject row = outputs.add<JsonObject>();
    row["pin"] = player.gpio;
    // Arduino-ESP32 setzt bei 100 % den Hardware-Zähler auf 256.
    const auto level = uint8_t(min<uint32_t>(255, ledcRead(player.gpio)));
    row["level"] = level;
    row["activeLow"] = player.output.activeLow();
    row["brightness"] = patternLevel(level, player.output.activeLow());
  }
  guard.unlock();
  String json;
  serializeJson(doc, json);
  sendJSON(json);
}

/// -------------------- WIFI Start/Stop + Routen --------------------
static void startServerRoutes() {
  // Favicon & Touch-Icons -> leere 204-Antwort
  auto noContent = [](){ server.send(204, "text/plain", ""); };
  server.on("/favicon.ico", HTTP_ANY, noContent);
  server.on("/apple-touch-icon.png", HTTP_ANY, noContent);
  server.on("/apple-touch-icon-precomposed.png", HTTP_ANY, noContent);

  // Root
  server.on("/", HTTP_GET, [](){
    if (handleCaptivePortalRedirect()) return;
    serveUi();
  });

  // ---- Captive-Portal Connectivity Checks ----
  server.on("/generate_204", HTTP_ANY, [](){
    if (isAPModeActive()) { server.sendHeader("Location","/"); server.send(302, ""); }
    else { server.send(204); }
  });
  server.on("/hotspot-detect.html", HTTP_ANY, [](){
    if (isAPModeActive()) {
          server.send(200, "text/html",
        "<!doctype html><meta charset=utf-8>"
        "<title>Blaulicht-Controller</title>"
        "<p>Verbunden. <a href='/'>Zur Konfiguration</a></p>");
    } else { server.send(404,"text/plain","Not AP"); }
  });
  server.on("/ncsi.txt", HTTP_ANY, [](){
    if (isAPModeActive()) { server.sendHeader("Location","/"); server.send(302,""); }
    else { server.send(404); }
  });
  server.on("/connecttest.txt", HTTP_ANY, [](){
    if (isAPModeActive()) { server.sendHeader("Location","/"); server.send(302,""); }
    else { server.send(404); }
  });

  // APIs
  server.on("/api/group", HTTP_PUT, handleGroupToggle);
  server.on("/api/config",  HTTP_GET, handleGetConfig);
  server.on("/api/pwm", HTTP_GET, handlePwmTest);
  server.on("/api/pwm", HTTP_POST, handlePwmTest);
  server.on("/api/config",  HTTP_PUT, handlePutConfig);
  server.on("/api/config/apply", HTTP_POST, handleApplyConfig);

  server.on("/api/wifi",    HTTP_GET, handleGetWifi);
  server.on("/api/wifi",    HTTP_PUT, handlePutWifi);
  server.on("/api/wifi/apply", HTTP_POST, handleApplyWifi);

  server.on("/api/sysinfo", HTTP_GET, [](){
    JsonDocument doc;
    size_t totalBytes = LittleFS.totalBytes();
    size_t usedBytes  = LittleFS.usedBytes();
    doc["board_name"]        = BOARD_NAME;
    doc["max_led_outputs"]   = DEFAULT_LED_OUTPUTS;
    doc["max_pwm_channels"]  = MAX_LEDC_CHANNELS;
    doc["max_ledc_channels"] = MAX_LEDC_CHANNELS;
    doc["ledc_freq_hz"]      = LEDC_FREQ_HZ;
    doc["ledc_res_bits"]     = LEDC_RES_BITS;
    doc["num_lights"]        = (uint32_t)lights.size();
    doc["attached_outputs"]  = (uint32_t)players.size();
    doc["wifi_runtime"] = isAPModeActive() ? "ap" : (WiFi.status() == WL_CONNECTED ? "sta" : "connecting");
    if (WiFi.status() == WL_CONNECTED) doc["rssi"] = WiFi.RSSI();
    doc["reset_pin"]         = RESET_WIFI_PIN;
    JsonArray pins = doc["output_pins"].to<JsonArray>();
    for (int pin = 0; pin < SOC_GPIO_PIN_COUNT; ++pin) {
      if (isOutputPin(pin)) pins.add(pin);
    }
    doc["heap_free_bytes"]   = ESP.getFreeHeap();
    doc["heap_total_bytes"]  = ESP.getHeapSize();
    doc["fs_total_bytes"]    = (uint32_t)totalBytes;
    doc["fs_used_bytes"]     = (uint32_t)usedBytes;
    doc["fs_free_bytes"]     = (uint32_t)(totalBytes >= usedBytes ? (totalBytes - usedBytes) : 0U);
    String out; serializeJson(doc, out);
    sendJSON(out);
  });

  server.on("/index.html", HTTP_GET, serveUi);
  server.onNotFound([](){
    if (handleCaptivePortalRedirect()) return;
    if (isAPModeActive() && !server.uri().startsWith("/api/")) {
      server.sendHeader("Location","/");
      server.send(302);
      return;
    }
    server.send(404, "text/plain", "Not found");
  });
}

#include "wifi_runtime.h"

/// -------------------- CLI (Seriell) --------------------
static String cliLine;

static void cliHelp() {
  Serial.println(F(
    "\n=== CLI Befehle ===\n"
    "help                              : diese Hilfe\n"
    "status                            : Kurzstatus anzeigen\n"
    "save                              : Konfiguration speichern\n"
    "load                              : Konfiguration neu laden\n"
    "reboot                            : Neustart\n"
    "wifi on|off                       : WLAN/Webserver einschalten/abschalten (persistent)\n"
    "mode ap|sta                       : WLAN-Modus setzen (persistent)\n"
    "sta <ssid> <pass>                 : STA-Zugangsdaten setzen (persistent)\n"
    "ap  <ssid> [pass]                 : AP-SSID/PW setzen (pass optional)\n"
    "dhcp                              : im STA-Modus DHCP neu beziehen (reconnect)\n"
    "\n-- Gruppen --\n"
    "group list                        : Gruppen anzeigen\n"
    "group add <id> <name>             : Gruppe anlegen (enabled=1)\n"
    "group set <id> enabled <0|1>      : Gruppe schalten\n"
    "group set <id> inverted <0|1>     : 1 = Active Low (aus = HIGH)\n"
    "group set <id> name <text>        : Namen ändern\n"
    "group del <id>                    : Gruppe löschen\n"
    "\n-- Patterns --\n"
    "pat list                          : Patterns auflisten\n"
    "pat add <name>                    : Leeres Pattern anlegen\n"
    "pat del <idx>                     : Pattern löschen\n"
    "pat step add <pidx> <dur> <lvl> <fade0|1>\n"
    "pat step set <pidx> <sidx> <dur> <lvl> <fade0|1>\n"
    "pat step del <pidx> <sidx>\n"
    "\n-- Lights --\n"
    "light list                        : Lichter auflisten\n"
    "light add <pin> <ch> <pidx> <zusatzpause> <gid> <phase>\n"
    "light set <idx> <field> <value>   : field=pin|ch|pidx|zusatzpause|gid|phase\n"
    "light del <idx>                   : Ausgang löschen\n"
  ));
}

static long asLong(const String& s, long def=0){ char* e=nullptr; long v=strtol(s.c_str(), &e, 10); return (e && *e==0) ? v : def; }

static void cliStatus() {
  Serial.printf("wifi_enabled: %s, mode: %s, serverRunning: %d, host: %s\n",
    wifiEnabled?"true":"false", wifiModeCfg.c_str(), (int)serverRunning, HOST_NAME);
  if (WiFi.status()==WL_CONNECTED) {
    Serial.printf("STA IP=%s GW=%s SN=%s\n",
      WiFi.localIP().toString().c_str(),
      WiFi.gatewayIP().toString().c_str(),
      WiFi.subnetMask().toString().c_str());
  } else if (isAPModeActive()) {
    Serial.printf("AP  IP=%s SSID=%s\n",
      WiFi.softAPIP().toString().c_str(), WiFi.softAPSSID().c_str());
  }
  Serial.printf("patterns: %u, groups: %u, lights: %u\n", (unsigned)patterns.size(), (unsigned)groups.size(), (unsigned)lights.size());
}

static void cliGroupList() {
  for (auto &g: groups) Serial.printf("id=%d name='%s' enabled=%d inverted=%d\n", g.id, g.name.c_str(), g.enabled, g.inverted);
}
static void cliPatList() {
  for (size_t i=0;i<patterns.size();++i)
    Serial.printf("[%u] '%s' steps=%u\n", (unsigned)i, patterns[i].name.c_str(), (unsigned)patterns[i].steps.size());
}
static void cliLightList() {
  for (size_t i=0;i<lights.size();++i) {
    auto &L = lights[i];
    Serial.printf("[%u] pin=%d ch=%d pidx=%d zusatzpause=%d gid=%d phase=%d\n",
      (unsigned)i, L.pin, L.channel, L.patternIndex, L.extraPauseMs, L.groupId, L.phase_ms);
  }
}

static void cliDhcpRenew() {
  if (wifiModeCfg != "sta") { Serial.println("Nicht im STA-Modus."); return; }
  wifiRestartPending = true;
}

static bool commitCli() {
  if (!saveConfig()) {
    Serial.println("Speichern fehlgeschlagen");
    loadConfig();
    applyHardware();
    return false;
  }
  applyHardware();
  return true;
}

static void handleCliLine(const String& line) {
  std::vector<String> t; String cur;
  for (size_t i=0;i<line.length();++i) {
    char c=line[i];
    if (c==' '||c=='\t'){ if(cur.length()){t.push_back(cur); cur="";} }
    else cur+=c;
  }
  if(cur.length()) t.push_back(cur);
  if (t.empty()) return;
  String cmd = t[0]; cmd.toLowerCase();

  if (cmd=="help") { cliHelp(); return; }
  if (cmd=="status") { cliStatus(); return; }
  if (cmd=="save") { bool ok=saveConfig(); Serial.println(ok?"OK saved":"ERR save"); return; }
  if (cmd=="load") {
    if (!loadConfig()) { Serial.println("ERR load"); return; }
    applyHardware();
    wifiRestartPending = true;
    Serial.println("OK loaded");
    return;
  }
  if (cmd=="reboot") { Serial.println("Rebooting..."); delay(100); ESP.restart(); }

  if (cmd=="wifi" && t.size()>=2) {
    String v=t[1]; v.toLowerCase();
    if (v=="on")  { wifiEnabled=true;  if (!commitCli()) return; wifiRestartPending=true; Serial.println("WiFi ON (restarting...)"); }
    else if (v=="off"){ wifiEnabled=false; if (!commitCli()) return; wifiRestartPending=true; Serial.println("WiFi OFF (stopping...)"); }
    else Serial.println("Usage: wifi on|off");
    return;
  }
  if (cmd=="mode" && t.size()>=2) {
    String m=t[1]; m.toLowerCase();
    if (m=="ap"||m=="sta") { wifiModeCfg=m; if (!commitCli()) return; wifiRestartPending=true; Serial.println("OK (restarting...)"); }
    else Serial.println("mode ap|sta");
    return;
  }
  if (cmd=="sta" && t.size()>=3) {
    staSsidCfg=t[1]; staPassCfg=t[2]; if (!commitCli()) return; wifiRestartPending=true; Serial.println("OK (restarting...)");
    return;
  }
  if (cmd=="ap" && t.size()>=2) {
    apSsidCfg=t[1]; apPassCfg = (t.size()>=3)?t[2]:"";
    if (!commitCli()) return;
    wifiRestartPending=true; Serial.println("OK (restarting...)");
    return;
  }
  if (cmd=="dhcp") { cliDhcpRenew(); return; }

  // Gruppen
  if (cmd=="group" && t.size()>=2) {
    String sub=t[1]; sub.toLowerCase();
    if (sub=="list") { cliGroupList(); return; }
    if (sub=="add" && t.size()>=4) {
      int id=asLong(t[2]); String name=t[3];
      if (findGroup(id)) { Serial.println("ID belegt"); return; }
      groups.push_back({id,name,true}); if (!commitCli()) return; Serial.println("OK"); return;
    }
    if (sub=="set" && t.size()>=5) {
      int id=asLong(t[2]); String field=t[3]; field.toLowerCase(); String val=t[4];
      for (auto &g: groups) if (g.id==id) {
        if (field=="enabled") g.enabled = (asLong(val)!=0);
        else if (field=="inverted") g.inverted = (asLong(val)!=0);
        else if (field=="name") g.name = val;
        else { Serial.println("Unknown field"); return; }
        if (!commitCli()) return;
        Serial.println("OK"); return;
      }
      Serial.println("Group not found"); return;
    }
    if (sub=="del" && t.size()>=3) {
      int id=asLong(t[2]);
      for (const auto &l : lights) if (l.groupId == id) { Serial.println("Gruppe in Verwendung"); return; }
      for (size_t i=0;i<groups.size();++i) if (groups[i].id==id){ groups.erase(groups.begin()+i); if (!commitCli()) return; Serial.println("OK"); return; }
      Serial.println("Group not found"); return;
    }
  }

  // Patterns
  if (cmd=="pat" && t.size()>=2) {
    String sub=t[1]; sub.toLowerCase();
    if (sub=="list") { cliPatList(); return; }
    if (sub=="add" && t.size()>=3) { Pattern p; p.id = nextPatternId(); p.name=t[2]; patterns.push_back(std::move(p)); if (!commitCli()) return; cliPatList(); return; }
    if (sub=="del" && t.size()>=3) {
      int idx=asLong(t[2],-1); if (idx<0||idx>=(int)patterns.size()) {Serial.println("Index!"); return;}
      for (const auto &l : lights) if (l.patternIndex == idx) { Serial.println("Pattern in Verwendung"); return; }
      for (auto &l : lights) if (l.patternIndex > idx) --l.patternIndex;
      patterns.erase(patterns.begin()+idx); if (!commitCli()) return; cliPatList(); return;
    }
    if (sub=="step" && t.size()>=3) {
      String ssub=t[2]; ssub.toLowerCase();
      if (ssub=="add" && t.size()>=7) {
        int pidx=asLong(t[3],-1); uint16_t dur=asLong(t[4]); uint8_t lvl=asLong(t[5]); bool fade=asLong(t[6])!=0;
        if (pidx<0||pidx>=(int)patterns.size()) {Serial.println("pidx!"); return;}
        patterns[pidx].steps.push_back(LEDStep{dur,lvl,fade}); if (!commitCli()) return; Serial.println("OK"); return;
      }
      if (ssub=="set" && t.size()>=8) {
        int pidx=asLong(t[3],-1); int sidx=asLong(t[4],-1); uint16_t dur=asLong(t[5]); uint8_t lvl=asLong(t[6]); bool fade=asLong(t[7])!=0;
        if (pidx<0||pidx>=(int)patterns.size()) {Serial.println("pidx!"); return;}
        if (sidx<0||sidx>=(int)patterns[pidx].steps.size()) {Serial.println("sidx!"); return;}
        patterns[pidx].steps[sidx] = LEDStep{dur,lvl,fade}; if (!commitCli()) return; Serial.println("OK"); return;
      }
      if (ssub=="del" && t.size()>=5) {
        int pidx=asLong(t[3],-1); int sidx=asLong(t[4],-1);
        if (pidx<0||pidx>=(int)patterns.size()) {Serial.println("pidx!"); return;}
        if (sidx<0||sidx>=(int)patterns[pidx].steps.size()) {Serial.println("sidx!"); return;}
        patterns[pidx].steps.erase(patterns[pidx].steps.begin()+sidx); if (!commitCli()) return; Serial.println("OK"); return;
      }
    }
  }

  // Lichter
  if (cmd=="light" && t.size()>=2) {
    String sub=t[1]; sub.toLowerCase();
    if (sub=="list") { cliLightList(); return; }
    if (sub=="add" && t.size()>=8) {
      LightCfg L;
      L.pin=asLong(t[2], -1);
      L.channel=asLong(t[3], -1);
      if (!outputAvailable(L.pin, L.channel)) { Serial.println("GPIO/LEDC!"); return; }
      L.patternIndex=asLong(t[4]);
      L.extraPauseMs=asLong(t[5]); L.groupId=asLong(t[6]); L.phase_ms=asLong(t[7]);
      if (size_t(L.patternIndex) >= patterns.size() || !findGroup(L.groupId)) { Serial.println("Pattern/Gruppe fehlt"); return; }
      lights.push_back(L); if (!commitCli()) return; Serial.println("OK"); return;
    }
    if (sub=="set" && t.size()>=5) {
      int idx=asLong(t[2],-1); String field=t[3]; field.toLowerCase(); if (idx<0||idx>=(int)lights.size()) {Serial.println("idx!"); return;}
      long val=asLong(t[4]);
      auto &L = lights[idx];
      if (field=="pin" || field=="ch") {
        int pin = field=="pin" ? asLong(t[4], -1) : L.pin;
        int channel = field=="ch" ? asLong(t[4], -1) : L.channel;
        if (!outputAvailable(pin, channel, idx)) { Serial.println("GPIO/LEDC!"); return; }
        L.pin=pin;
        L.channel=channel;
      }
      else if (field=="pidx" && size_t(val)<patterns.size()) L.patternIndex=val;
      else if (field=="zusatzpause" || field=="extra" || field=="rest") L.extraPauseMs=val;
      else if (field=="gid" && findGroup(val)) L.groupId=val;
      else if (field=="phase") L.phase_ms=val;
      else { Serial.println("Unknown field"); return; }
      if (!commitCli()) return;
      Serial.println("OK"); return;
    }
    if (sub=="del" && t.size()>=3) {
      int idx=asLong(t[2],-1); if (idx<0||idx>=(int)lights.size()) {Serial.println("idx!"); return;}
      lights.erase(lights.begin()+idx); if (!commitCli()) return; Serial.println("OK"); return;
    }
  }

  Serial.println("Unknown or bad command. 'help' für Hilfe.");
}

static void cliPoll() {
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c=='\r') continue;

    // Echo inkl. Backspace
    if (c=='\b' || c==127) {
      if (cliLine.length()>0) {
        cliLine.remove(cliLine.length()-1);
        Serial.print("\b \b"); // visuelles Löschen
      }
      continue;
    }

    Serial.print(c); // Echo

    if (c=='\n') {
      Serial.print("\r"); // CR für hübsche Zeile
      String line = cliLine; cliLine = "";
      line.trim();
      if (line.length()) handleCliLine(line);
      Serial.print("> ");
    } else {
      cliLine += c;
    }
  }
}

/// -------------------- Setup & Loop --------------------
void setup() {
  if (GAMMA_CORRECTION) buildGammaTable();

  Serial.begin(115200);
  delay(200);
  setCpuFrequencyMhz(80); // Brownout-freundlich
#if SOC_BT_SUPPORTED
  btStop();               // Bluetooth aus
  delay(100);             // Bluetooth-Stop abwarten
#endif

  Serial.println("\n========================================");
  Serial.println("Blaulicht-Controller (Multi-Board)");
  Serial.println("========================================");
  Serial.printf("Board:         %s\n", BOARD_NAME);
  Serial.printf("LED Ausgänge:  %u\n", (unsigned)DEFAULT_LED_OUTPUTS);
  Serial.printf("LEDC Kanäle:   %u\n", MAX_LEDC_CHANNELS);
  Serial.printf("Reset Pin:     GPIO %d\n", RESET_WIFI_PIN);
  Serial.println("========================================");

  configStore::mounted = configStore::mount();
  if (!loadConfig()) {
    makeDefaultConfig();
    if (configStore::mounted && !LittleFS.exists(configStore::current) && !LittleFS.exists(configStore::backup)) {
      if (!saveConfig()) Serial.println("Standardkonfiguration nicht gespeichert");
    } else {
      Serial.println("Speicherfehler: Konfiguration unverändert, Ausgänge deaktiviert");
      lights.clear();
    }
  }

  applyHardware();
  pwmTaskRunning = xTaskCreate(pwmLoop, "blink", 4096, nullptr, 2, nullptr) == pdPASS;
  if (!pwmTaskRunning) Serial.println("PWM läuft im Hauptprogramm");

  startServerRoutes();
  if (wifiEnabled) {
    Serial.println("Starte WiFi (Brownout-kritisch)...");
    startWiFi();
  }
  else {
    WiFi.mode(WIFI_OFF);
    Serial.println("WLAN ist laut config.json deaktiviert (wifi_enabled=false).");
  }



  // System ist jetzt vollständig initialisiert
  systemReady = true;

  Serial.println("\nCLI bereit. 'help' eingeben.");
  Serial.print("> ");
}

void loop() {
  // WiFi-Neustart außerhalb von HTTP-Handler-Kontext
  if (wifiRestartPending) {
    { std::lock_guard<std::mutex> guard(pwmMutex); pwmTest = {}; }
    wifiRestartPending = false;
    stopWiFi();
    if (wifiEnabled) startWiFi();
    return;
  }

  serviceWiFi();
  if (serverRunning) {
    if (isAPModeActive()) dnsServer.processNextRequest(); // Captive DNS
    server.handleClient();
  }

  if (systemReady && !pwmTaskRunning) tickLocked(millis());

  cliPoll();
}

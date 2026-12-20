#include <Arduino.h>
#include <WiFi.h>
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
struct LEDStep {
  uint16_t duration_ms;   // Länge des Schritts
  uint8_t  level;         // Zielhelligkeit (0..255)
  bool     fade;          // weicher Übergang über die Dauer
};

struct Pattern {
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
  uint8_t patternIndex;   // Index in patterns[]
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
static volatile bool wifiRestartPending = false;
// Flag für Setup-Phase (verhindert vorzeitige Player-Updates)
static bool systemReady = false;

/// -------------------- Helpers --------------------
static const GroupCfg* findGroup(int gid) {
  for (const auto &g : groups) if (g.id == gid) return &g;
  return nullptr;
}

static String uniqueMacSuffix() {
  uint8_t mac[6]; WiFi.macAddress(mac);
  char buf[7]; snprintf(buf, sizeof(buf), "%02X%02X%02X", mac[3], mac[4], mac[5]);
  return String(buf);
}
static String makeDefaultApSsid() {
  return String("Blaulicht-") + uniqueMacSuffix();
}

/// -------------------- Player für EINEN Ausgang --------------------
static PwmTest pwmTest;

class PatternPlayer {
public:
  bool attach(int lightIndex) {
    boundLightIndex = lightIndex;
    const auto &light = lights[lightIndex];
    return output.attach(light.pin, light.channel);
  }

  bool detach() { return output.detach(); }
  int pin() const { return lights[boundLightIndex].pin; }

  void begin() {
    prev = 0;
    idx = 0;
    started = millis();
    lastDt = 0;
    initialized = false;
  }

  void update() {
    if (!isValidBinding()) return;
    updatePattern();
    output.write(pwmTest.pin == pin() ? pwmTest.value(millis()) : patternDuty);
  }

private:
  uint8_t patternDuty = 0;
  void updatePattern() {
    const LightCfg &L = lights[boundLightIndex];
    if ((size_t)L.patternIndex >= patterns.size()) { patternDuty = 0; return; }
    const Pattern &P = patterns[L.patternIndex];
    if (P.steps.empty()) { patternDuty = 0; return; }

    if (!initialized) {
      initWithPhase(L, P);
      initialized = true;
    }

    const GroupCfg* group = findGroup(L.groupId);
    if (group && !group->enabled) {
      patternDuty = 0;
      started = millis() - lastDt; // freeze
      return;
    }
    inverted = group && group->inverted;

    const LEDStep &s = P.steps[idx];
    const uint16_t dur = effectiveDuration(L, P, idx, s.duration_ms);

    const uint32_t now = millis();
    lastDt = now - started;

    if (lastDt >= dur) {
      writeLevel(target);
      nextStep(L, P);
      return;
    }

    const float t = dur > 0 ? (float)lastDt / (float)dur : 1.0f;
    uint8_t cur = s.fade
      ? (uint8_t)roundf(prev + (float)((int)target - (int)prev) * t)
      : target;
    writeLevel(cur);
  }

  PwmOutput output;
  int     boundLightIndex = -1;

  bool     initialized = false;
  bool     inverted = false;
  size_t   idx = 0;
  uint32_t started = 0;
  uint32_t lastDt  = 0;
  uint8_t  prev = 0;
  uint8_t  target = 0;

  inline void writeLevel(uint8_t lvl) {
    patternDuty = applyGamma(patternLevel(lvl, inverted));
  }

  bool isValidBinding() const {
    return boundLightIndex >= 0 && (size_t)boundLightIndex < lights.size();
  }

  static size_t restIndexOf(const Pattern &P) {
    return P.steps.empty() ? 0 : (P.steps.size() - 1);
  }

  static uint16_t effectiveDuration(const LightCfg &L, const Pattern &P, size_t i, uint16_t nominal) {
    if (i == restIndexOf(P) && L.extraPauseMs >= 0) {
      return (uint16_t)min<uint32_t>(65535UL, (uint32_t)nominal + (uint32_t)L.extraPauseMs);
    }
    return nominal;
  }

  static uint32_t patternTotalMs(const LightCfg &L, const Pattern &P) {
    uint32_t total = 0;
    for (size_t i = 0; i < P.steps.size(); ++i)
      total += effectiveDuration(L, P, i, P.steps[i].duration_ms);
    return total;
  }

  void initWithPhase(const LightCfg &L, const Pattern &P) {
    uint32_t total = patternTotalMs(L, P);
    uint32_t phase = (L.phase_ms >= 0 && total > 0) ? (uint32_t)L.phase_ms % total : 0;

    size_t step = 0; uint32_t acc = 0;
    while (step < P.steps.size()) {
      uint16_t dur = effectiveDuration(L, P, step, P.steps[step].duration_ms);
      if (phase < acc + dur) break;
      acc += dur; ++step;
    }
    if (step >= P.steps.size()) step = 0;

    idx = step;
    const LEDStep &s = P.steps[idx];
    prev = P.steps[ idx == 0 ? (P.steps.size()-1) : (idx-1) ].level;
    target = s.level;
    started = millis() - (phase - acc);
    lastDt  = (phase - acc);
  }

  void nextStep(const LightCfg &L, const Pattern &P) {
    prev = target;
    idx = (idx + 1) % P.steps.size();
    const LEDStep &s = P.steps[idx];
    target = s.level;
    if (!s.fade) writeLevel(target);
    started = millis();
    lastDt = 0;
  }
};

static std::vector<PatternPlayer> players;

/// -------------------- Persistenz --------------------
static bool saveConfig() {
  File f = LittleFS.open("/config.json", FILE_WRITE);
  if (!f) return false;

  JsonDocument doc;

  // wifi
  JsonObject jw = doc["wifi"].to<JsonObject>();
  jw["enabled"] = wifiEnabled;
  jw["mode"]    = wifiModeCfg; // "ap" | "sta"
  JsonObject jwa = jw["ap"].to<JsonObject>();
  jwa["ssid"]     = apSsidCfg.length() ? apSsidCfg : makeDefaultApSsid();
  jwa["password"] = apPassCfg;
  JsonObject jws = jw["sta"].to<JsonObject>();
  jws["ssid"]     = staSsidCfg;
  jws["password"] = staPassCfg;

  // patterns
  JsonArray jPatterns = doc["patterns"].to<JsonArray>();
  for (const auto &p : patterns) {
    JsonObject jp = jPatterns.add<JsonObject>();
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
    jl["patternIndex"]   = L.patternIndex;
    jl["extraPauseMs"]   = L.extraPauseMs;
    jl["groupId"]        = L.groupId;
    jl["phase_ms"]       = L.phase_ms;
  }

  bool ok = serializeJsonPretty(doc, f) > 0;
  f.close();
  return ok;
}

static bool loadConfig() {
  if (!LittleFS.exists("/config.json")) return false;
  File f = LittleFS.open("/config.json", FILE_READ);
  if (!f) return false;

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, f);
  f.close();
  if (err) return false;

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

  patterns.clear(); groups.clear(); lights.clear();

  for (JsonObject jp : doc["patterns"].as<JsonArray>()) {
    Pattern p; p.name = jp["name"].as<const char*>();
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
    g.name    = jg["name"].as<const char*>();
    g.enabled = (bool)(jg["enabled"] | true);
    g.inverted = jg["inverted"] | false;
    groups.push_back(std::move(g));
  }

  for (JsonObject jl : doc["lights"].as<JsonArray>()) {
    LightCfg L;
    L.pin            = jl["pin"].is<int>() ? jl["pin"].as<int>() : -1;
    L.channel        = jl["channel"] | -1;
    L.patternIndex   = (uint8_t)(jl["patternIndex"]   | 0);
    if (!jl["extraPauseMs"].isNull())      L.extraPauseMs = (int)(jl["extraPauseMs"] | -1);
    else                                   L.extraPauseMs = (int)(jl["restOverrideMs"] | -1);
    L.groupId        = (int)     (jl["groupId"]       | 0);
    L.phase_ms       = (int)     (jl["phase_ms"]      | 0);
    lights.push_back(std::move(L));
  }
  return true;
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
    Pattern p; p.name = "Pat0-Blaulicht_Dreifachblitz";
    LEDStep s[] = {
      {30,255,false},{30,0,false},{30,255,false},{30,0,false},
      {150,255,false},{30,0,true},{30,255,false},{0,0,false},{250,0,false}
    };
    p.steps.assign(std::begin(s), std::end(s));
    patterns.push_back(std::move(p));
  }
  {
    Pattern p; p.name = "Pat1-DoppelStrobeWeich";
    LEDStep s[] = { {60,255,true},{40,0,true},{60,255,true},{40,0,true},{180,0,false} };
    p.steps.assign(std::begin(s), std::end(s));
    patterns.push_back(std::move(p));
  }
  {
    Pattern p; p.name = "Drehspiegel";
    LEDStep s[] = { {120,255,true},{500,0,false} };
    p.steps.assign(std::begin(s), std::end(s));
    patterns.push_back(std::move(p));
  }
  {
    Pattern p; p.name = "Xenonblitzer einfach";
    LEDStep s[] = { {30,255,false},{300,0,false} };
    p.steps.assign(std::begin(s), std::end(s));
    patterns.push_back(std::move(p));
  }
  {
    Pattern p; p.name = "Xenonblitz doppelt";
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

static void setupHardware() {
  pwmTest = {};
  for (auto &player : players) {
    if (!player.detach()) Serial.println("LEDC: GPIO nicht freigegeben");
  }
  players.clear();
  players.reserve(min<size_t>(lights.size(), MAX_LEDC_CHANNELS));
  bool used[MAX_LEDC_CHANNELS] = {};
  for (size_t i = 0; i < lights.size(); ++i) {
    const auto &L = lights[i];
    PatternPlayer player;
    if (!isOutputPin(L.pin) || L.channel < 0 || L.channel >= MAX_LEDC_CHANNELS ||
        used[L.channel] || !player.attach(i)) {
      Serial.printf("LEDC: GPIO %d, Kanal %d inaktiv\n", L.pin, L.channel);
      continue;
    }
    used[L.channel] = true;
    players.push_back(std::move(player));
    delay(10);  // Brownout-Schutz: Stromspitzen vermeiden
  }
  Serial.println("LEDs initialisiert.");
}

/// Zeitbasis erst nach dem WLAN-Start setzen.
static void startPlayers() {
  for (auto &player : players) player.begin();
}

/// Hardware anwenden (LEDC setup/attach) + Player binden & (re)starten
static void applyHardware() {
  setupHardware();
  startPlayers();
}

/// -------------------- Static Files --------------------
static String contentTypeFor(const String& path) {
  if (path.endsWith(".html")) return "text/html; charset=utf-8";
  if (path.endsWith(".css"))  return "text/css; charset=utf-8";
  if (path.endsWith(".js"))   return "application/javascript; charset=utf-8";
  if (path.endsWith(".json")) return "application/json; charset=utf-8";
  if (path.endsWith(".ico"))  return "image/x-icon";
  if (path.endsWith(".png"))  return "image/png";
  if (path.endsWith(".jpg") || path.endsWith(".jpeg")) return "image/jpeg";
  if (path.endsWith(".svg"))  return "image/svg+xml; charset=utf-8";
  return "text/plain; charset=utf-8";
}
static bool handleFileRead(String path) {
  if (path.endsWith("/")) path += "index.html";
  if (!LittleFS.exists(path)) return false;
  File f = LittleFS.open(path, "r");
  if (!f) return false;
  server.streamFile(f, contentTypeFor(path));
  f.close();
  return true;
}

/// -------------------- CORS / Captive / JSON helper --------------------
static void addCORS() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.sendHeader("Access-Control-Allow-Methods", "GET,POST,PUT,DELETE,OPTIONS");
  server.sendHeader("Access-Control-Allow-Headers", "Content-Type, Accept");
}
static void sendJSON(const String &json) {
  server.sendHeader("Cache-Control", "no-store");
  addCORS();
  server.send(200, "application/json; charset=utf-8", json);
}
static bool isAPModeActive() {
  return (wifiEnabled && wifiModeCfg == "ap" && WiFi.getMode() == WIFI_AP);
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

  // WLAN
  JsonObject jw = doc["wifi"].to<JsonObject>();
  jw["enabled"] = wifiEnabled;
  jw["mode"]    = wifiModeCfg;
  JsonObject jwa = jw["ap"].to<JsonObject>();
  jwa["ssid"]     = apSsidCfg.length()?apSsidCfg:makeDefaultApSsid();
  jwa["password"] = apPassCfg;
  JsonObject jws = jw["sta"].to<JsonObject>();
  jws["ssid"]     = staSsidCfg;
  jws["password"] = staPassCfg;

  // patterns
  JsonArray jPatterns = doc["patterns"].to<JsonArray>();
  for (const auto &p : patterns) {
    JsonObject jp = jPatterns.add<JsonObject>();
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
    jl["patternIndex"]   = L.patternIndex;
    jl["extraPauseMs"]   = L.extraPauseMs;
    jl["groupId"]        = L.groupId;
    jl["phase_ms"]       = L.phase_ms;
  }

  String out; serializeJson(doc, out);
  sendJSON(out);
}

// --- NUR Logik speichern (keine WLAN-Änderung / kein WLAN-Restart) ---
static void handlePutConfig() {
  if (wifiRestartPending) { server.send(503, "text/plain", "Server restarting"); return; }
  if (!server.hasArg("plain")) { addCORS(); server.send(400, "text/plain", "Missing body"); return; }
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, server.arg("plain"));
  if (err) { addCORS(); server.send(400, "text/plain", String("JSON error: ")+err.c_str()); return; }

  // Pflicht: patterns/groups/lights
  if (!doc["patterns"].is<JsonArray>() || !doc["lights"].is<JsonArray>() || !doc["groups"].is<JsonArray>()) {
    addCORS(); server.send(400,"text/plain","Invalid JSON structure (patterns/groups/lights required)"); return;
  }

  bool usedPins[SOC_GPIO_PIN_COUNT] = {};
  bool usedChannels[MAX_LEDC_CHANNELS] = {};
  for (JsonVariantConst light : doc["lights"].as<JsonArrayConst>()) {
    JsonVariantConst pin = light["pin"];
    JsonVariantConst channel = light["channel"];
    if (!pin.is<int>() || !isOutputPin(pin.as<int>()) || usedPins[pin.as<int>()]) {
      addCORS(); server.send(400, "text/plain", "Ungültiger GPIO für LED-Ausgang"); return;
    }
    if (!channel.is<unsigned>() || channel.as<unsigned>() >= MAX_LEDC_CHANNELS ||
        usedChannels[channel.as<unsigned>()]) {
      addCORS(); server.send(400, "text/plain", "LEDC-Kanal ungültig oder bereits belegt"); return;
    }
    usedPins[pin.as<int>()] = true;
    usedChannels[channel.as<unsigned>()] = true;
  }

  // KEINE WLAN-Felder anfassen.
  patterns.clear(); groups.clear(); lights.clear();

  for (JsonObject jp : doc["patterns"].as<JsonArray>()) {
    Pattern p; p.name = jp["name"].as<const char*>();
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
    g.name    = jg["name"].as<const char*>();
    g.enabled = (bool)(jg["enabled"] | true);
    g.inverted = jg["inverted"] | false;
    groups.push_back(std::move(g));
  }
  for (JsonObject jl : doc["lights"].as<JsonArray>()) {
    LightCfg L;
    L.pin            = jl["pin"].as<int>();
    L.channel        = jl["channel"].as<int>();
    L.patternIndex   = (uint8_t)(jl["patternIndex"]   | 0);
    if (!jl["extraPauseMs"].isNull())      L.extraPauseMs = (int)(jl["extraPauseMs"] | -1);
    else                                   L.extraPauseMs = (int)(jl["restOverrideMs"] | -1);
    L.groupId        = (int)     (jl["groupId"]       | 0);
    L.phase_ms       = (int)     (jl["phase_ms"]      | 0);
    lights.push_back(std::move(L));
  }

  // Nur Logik anwenden
  applyHardware();

  // Speichern (inkl. unveränderter WLAN-Felder)
  bool ok = saveConfig();

  addCORS(); server.send(ok?200:500, "text/plain", ok?"OK (saved, no wifi restart)":"ERROR (save failed)");
}

// --- NUR WLAN lesen/schreiben ---
static void handleGetWifi() {
  if (wifiRestartPending) { server.send(503, "text/plain", "Server restarting"); return; }
  JsonDocument doc;
  JsonObject jw = doc["wifi"].to<JsonObject>();
  jw["enabled"] = wifiEnabled;
  jw["mode"]    = wifiModeCfg;
  JsonObject jwa = jw["ap"].to<JsonObject>();
  jwa["ssid"]     = apSsidCfg.length()?apSsidCfg:makeDefaultApSsid();
  jwa["password"] = apPassCfg;
  JsonObject jws = jw["sta"].to<JsonObject>();
  jws["ssid"]     = staSsidCfg;
  jws["password"] = staPassCfg;

  String out; serializeJson(doc, out);
  sendJSON(out);
}

static void stopWiFi(); // fwd
void   startWiFi();     // fwd

static void handlePutWifi() {
  if (wifiRestartPending) { server.send(503, "text/plain", "Server restarting"); return; }
  if (!server.hasArg("plain")) { addCORS(); server.send(400, "text/plain", "Missing body"); return; }
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, server.arg("plain"));
  if (err) { addCORS(); server.send(400, "text/plain", String("JSON error: ")+err.c_str()); return; }

  // Das Web-UI sendet fuer /api/wifi direkt das WLAN-Objekt. Fuer Abwaertskompatibilitaet
  // akzeptieren wir zusaetzlich das fruehere Format { "wifi": { ... } }.
  JsonVariant wifiDoc = doc["wifi"];
  if (!wifiDoc.is<JsonObject>() && doc.is<JsonObject>()) {
    wifiDoc = doc.as<JsonVariant>();
  }
  if (!wifiDoc.is<JsonObject>()) { addCORS(); server.send(400,"text/plain","Missing wifi object"); return; }

  // WLAN übernehmen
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

  bool ok = saveConfig();

  // Antwort zuerst (damit Client kein Verbindungsreset sieht)
  addCORS(); server.send(ok?200:500, "text/plain", ok?"OK (wifi saved, restarting...)":"ERROR (wifi save failed)");

  // WiFi-Neustart verzögert in loop() ausführen (Race Condition vermeiden)
  // Setze serverRunning auf false um weitere handleClient() Aufrufe zu blockieren
  serverRunning = false;
  wifiRestartPending = true;
}

static void handleApplyConfig() {
  if (wifiRestartPending) { server.send(503, "text/plain", "Server restarting"); return; }
  applyHardware();
  addCORS();
  server.send(200, "text/plain", "OK (config applied)");
}

static void handleApplyWifi() {
  if (wifiRestartPending) { server.send(503, "text/plain", "Server restarting"); return; }

  addCORS();
  server.send(200, "text/plain", "OK (wifi applying)");

  serverRunning = false;
  wifiRestartPending = true;
}

static void updateOutputs() {
  if (!pwmTest.remaining(millis())) pwmTest.pin = -1;
  for (auto &player : players) player.update();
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
      pwmTest = {};
    } else {
      int pin = doc["pin"].is<int>() ? doc["pin"].as<int>() : -1;
      bool attached = false;
      for (const auto &player : players) if (player.pin() == pin) attached = true;
      if (!attached || (mode != "level" && mode != "fade") ||
          (mode == "level" && !doc["level"].is<uint8_t>()) ||
          (!doc["inverted"].isNull() && !doc["inverted"].is<bool>())) {
        server.send(400, "text/plain", "Ungültiger PWM-Test"); return;
      }
      pwmTest = {pin, millis(), doc["level"].as<uint8_t>(), mode == "fade", doc["inverted"] | false};
    }
    doc.clear();
  }
  updateOutputs();
  doc["pin"] = pwmTest.pin;
  doc["mode"] = pwmTest.pin < 0 ? "stop" : (pwmTest.fade ? "fade" : "level");
  doc["remaining_ms"] = pwmTest.remaining(millis());
  doc["inverted"] = pwmTest.inverted;
  JsonArray outputs = doc["outputs"].to<JsonArray>();
  for (const auto &player : players) {
    JsonObject row = outputs.add<JsonObject>();
    row["pin"] = player.pin();
    // Arduino-ESP32 setzt bei 100 % den Hardware-Zähler auf 256.
    row["level"] = min<uint32_t>(255, ledcRead(player.pin()));
  }
  String json;
  serializeJson(doc, json);
  sendJSON(json);
}

/// -------------------- WIFI Start/Stop + Routen --------------------
static void startServerRoutes() {
  // Favicon & Touch-Icons -> leere 204-Antwort
  auto noContent = [](){ addCORS(); server.send(204, "text/plain", ""); };
  server.on("/favicon.ico", HTTP_ANY, noContent);
  server.on("/apple-touch-icon.png", HTTP_ANY, noContent);
  server.on("/apple-touch-icon-precomposed.png", HTTP_ANY, noContent);

  // Root
  server.on("/", HTTP_GET, [](){
    if (handleCaptivePortalRedirect()) return;
    if (!handleFileRead("/index.html")) { addCORS(); server.send(404,"text/plain","index.html not found"); }
  });

  // ---- Captive-Portal Connectivity Checks ----
  server.on("/generate_204", HTTP_ANY, [](){
    if (isAPModeActive()) { server.sendHeader("Location","/"); addCORS(); server.send(302, ""); }
    else { addCORS(); server.send(204); }
  });
  server.on("/hotspot-detect.html", HTTP_ANY, [](){
    if (isAPModeActive()) {
      addCORS();
      server.send(200, "text/html",
        "<!doctype html><meta charset=utf-8>"
        "<title>Blaulicht-Controller</title>"
        "<p>Verbunden. <a href='/'>Zur Konfiguration</a></p>");
    } else { addCORS(); server.send(404,"text/plain","Not AP"); }
  });
  server.on("/ncsi.txt", HTTP_ANY, [](){
    if (isAPModeActive()) { server.sendHeader("Location","/"); addCORS(); server.send(302,""); }
    else { addCORS(); server.send(404); }
  });
  server.on("/connecttest.txt", HTTP_ANY, [](){
    if (isAPModeActive()) { server.sendHeader("Location","/"); addCORS(); server.send(302,""); }
    else { addCORS(); server.send(404); }
  });

  // APIs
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

  // OPTIONS-Preflight & statische Dateien
  server.onNotFound([](){
    if (server.method() == HTTP_OPTIONS) { addCORS(); server.send(204); return; }
    if (handleCaptivePortalRedirect()) return;
    String path = server.uri();
    // Im AP-Modus: unbekannte (Nicht-/api/*) Pfade auf "/" umleiten
    if (isAPModeActive() && !path.startsWith("/api/")) {
      if (handleFileRead(path)) return;
      server.sendHeader("Location","/");
      addCORS(); server.send(302,"");
      return;
    }
    if (handleFileRead(path)) return;
    addCORS();
    server.send(404, "text/plain", "Not found");
  });
}

static void stopWiFi() {
  // serverRunning wurde bereits in handlePutWifi auf false gesetzt
  // oder wir setzen es hier nochmal zur Sicherheit
  if (serverRunning) {
    serverRunning = false;
    delay(100);  // Keine weiteren Requests mehr annehmen
  }
  
  server.stop();
  delay(200);  // Server-Stop abwarten
  
  // Nur stoppen wenn WiFi aktiv ist
  if (WiFi.getMode() != WIFI_OFF) {
    dnsServer.stop();
    MDNS.end();
    delay(100);  // MDNS cleanup
    WiFi.softAPdisconnect(true);
    WiFi.disconnect(true, true);
    delay(100);  // Disconnect abwarten
    WiFi.mode(WIFI_OFF);
  }
  
  Serial.println("WLAN/Server gestoppt.");
}

void startWiFi() {
  if (!wifiEnabled) { 
    WiFi.mode(WIFI_OFF);
    return; 
  }

  // STA-Modus?
  if (wifiModeCfg == "sta" && staSsidCfg.length()) {
    WiFi.mode(WIFI_STA);

    // DHCP erzwingen (setzt IP/GW/Subnet auf 0)
    WiFi.config((uint32_t)0U, (uint32_t)0U, (uint32_t)0U);

    WiFi.setHostname(HOST_NAME);
    WiFi.setTxPower(WIFI_POWER_8_5dBm); // Brownout-Schutz: TX Power begrenzen
    Serial.printf("STA connecting to SSID='%s' ...\n", staSsidCfg.c_str());
    WiFi.begin(staSsidCfg.c_str(), staPassCfg.c_str());

    uint32_t t0=millis();
    while (WiFi.status() != WL_CONNECTED && millis()-t0 < 15000) {
      delay(100);
      yield();  // Verhindert Watchdog-Reset
    }

    if (WiFi.status() == WL_CONNECTED) {
      Serial.printf("STA connected: IP=%s  GW=%s  SN=%s  Host='%s.local'\n",
        WiFi.localIP().toString().c_str(),
        WiFi.gatewayIP().toString().c_str(),
        WiFi.subnetMask().toString().c_str(),
        HOST_NAME);

      MDNS.begin(HOST_NAME);
      MDNS.addService("http", "tcp", 80);
    } else {
      Serial.println("STA connect failed. Fallback auf AP.");
      wifiModeCfg = "ap"; // AP fallback
    }
  }

  // AP-Modus (Fallback oder explizit)
  if (wifiModeCfg == "ap") {
    WiFi.mode(WIFI_AP);
    WiFi.softAPConfig(AP_IP, AP_GW, AP_MASK);
    String ssid = apSsidCfg.length()?apSsidCfg:makeDefaultApSsid();
    WiFi.setSleep(true);  // Vor softAP() setzen
    WiFi.setTxPower(WIFI_POWER_5dBm); // Brownout-Schutz: moderater TX-Pegel
    bool apok = WiFi.softAP(ssid.c_str(), apPassCfg.c_str()); // pass darf leer sein
    Serial.printf("AP gestartet: %s (%s), ok=%d\n", WiFi.SSID().c_str(), WiFi.softAPIP().toString().c_str(), apok);
    // Captive-DNS: alle Hostnamen -> AP-IP auflösen
    dnsServer.start(53, "*", AP_IP);
    // mDNS im AP-Modus weglassen (von Clients oft nicht beachtet)
  }

  startServerRoutes();
  server.begin();
  serverRunning = true;
}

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
    "group set <id> inverted <0|1>     : Pattern invertieren\n"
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
  if (WiFi.getMode()==WIFI_STA && WiFi.status()==WL_CONNECTED) {
    Serial.printf("STA IP=%s GW=%s SN=%s\n",
      WiFi.localIP().toString().c_str(),
      WiFi.gatewayIP().toString().c_str(),
      WiFi.subnetMask().toString().c_str());
  } else if (WiFi.getMode()==WIFI_AP) {
    Serial.printf("AP  IP=%s SSID=%s\n",
      WiFi.softAPIP().toString().c_str(), WiFi.SSID().c_str());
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
    Serial.printf("[%u] pin=%d ch=%d pidx=%u zusatzpause=%d gid=%d phase=%d\n",
      (unsigned)i, L.pin, L.channel, L.patternIndex, L.extraPauseMs, L.groupId, L.phase_ms);
  }
}

static void cliApplyAndMaybeStartWifi() {
  applyHardware();
  if (wifiEnabled && !serverRunning) startWiFi();
  if (!wifiEnabled && serverRunning) stopWiFi();
}

static void cliDhcpRenew() {
  if (wifiModeCfg != "sta") { Serial.println("Nicht im STA-Modus."); return; }
  if (!staSsidCfg.length()) { Serial.println("STA SSID nicht gesetzt."); return; }
  Serial.println("DHCP erneuern...");
  WiFi.mode(WIFI_STA);
  WiFi.disconnect(false,true);
  WiFi.config((uint32_t)0U, (uint32_t)0U, (uint32_t)0U);
  WiFi.begin(staSsidCfg.c_str(), staPassCfg.c_str());
  uint32_t t0=millis();
  while (WiFi.status() != WL_CONNECTED && millis()-t0 < 10000) delay(100);
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("Neue STA IP=%s\n", WiFi.localIP().toString().c_str());
  } else {
    Serial.println("DHCP fehlgeschlagen.");
  }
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
  if (cmd=="load") { bool ok=loadConfig(); Serial.println(ok?"OK loaded":"ERR load"); cliApplyAndMaybeStartWifi(); return; }
  if (cmd=="reboot") { Serial.println("Rebooting..."); delay(100); ESP.restart(); }

  if (cmd=="wifi" && t.size()>=2) {
    String v=t[1]; v.toLowerCase();
    if (v=="on")  { wifiEnabled=true;  saveConfig(); wifiRestartPending=true; Serial.println("WiFi ON (restarting...)"); }
    else if (v=="off"){ wifiEnabled=false; saveConfig(); wifiRestartPending=true; Serial.println("WiFi OFF (stopping...)"); }
    else Serial.println("Usage: wifi on|off");
    return;
  }
  if (cmd=="mode" && t.size()>=2) {
    String m=t[1]; m.toLowerCase();
    if (m=="ap"||m=="sta") { wifiModeCfg=m; saveConfig(); wifiRestartPending=true; Serial.println("OK (restarting...)"); }
    else Serial.println("mode ap|sta");
    return;
  }
  if (cmd=="sta" && t.size()>=3) {
    staSsidCfg=t[1]; staPassCfg=t[2]; saveConfig(); wifiRestartPending=true; Serial.println("OK (restarting...)");
    return;
  }
  if (cmd=="ap" && t.size()>=2) {
    apSsidCfg=t[1]; apPassCfg = (t.size()>=3)?t[2]:"";
    saveConfig(); wifiRestartPending=true; Serial.println("OK (restarting...)");
    return;
  }
  if (cmd=="dhcp") { cliDhcpRenew(); return; }

  // Gruppen
  if (cmd=="group" && t.size()>=2) {
    String sub=t[1]; sub.toLowerCase();
    if (sub=="list") { cliGroupList(); return; }
    if (sub=="add" && t.size()>=4) {
      int id=asLong(t[2]); String name=t[3];
      groups.push_back({id,name,true}); saveConfig(); Serial.println("OK"); return;
    }
    if (sub=="set" && t.size()>=5) {
      int id=asLong(t[2]); String field=t[3]; field.toLowerCase(); String val=t[4];
      for (auto &g: groups) if (g.id==id) {
        if (field=="enabled") g.enabled = (asLong(val)!=0);
        else if (field=="inverted") g.inverted = (asLong(val)!=0);
        else if (field=="name") g.name = val;
        else { Serial.println("Unknown field"); return; }
        saveConfig(); Serial.println("OK"); return;
      }
      Serial.println("Group not found"); return;
    }
    if (sub=="del" && t.size()>=3) {
      int id=asLong(t[2]);
      for (size_t i=0;i<groups.size();++i) if (groups[i].id==id){ groups.erase(groups.begin()+i); saveConfig(); Serial.println("OK"); return; }
      Serial.println("Group not found"); return;
    }
  }

  // Patterns
  if (cmd=="pat" && t.size()>=2) {
    String sub=t[1]; sub.toLowerCase();
    if (sub=="list") { cliPatList(); return; }
    if (sub=="add" && t.size()>=3) { Pattern p; p.name=t[2]; patterns.push_back(std::move(p)); saveConfig(); cliPatList(); return; }
    if (sub=="del" && t.size()>=3) {
      int idx=asLong(t[2],-1); if (idx<0||idx>=(int)patterns.size()) {Serial.println("Index!"); return;}
      patterns.erase(patterns.begin()+idx); saveConfig(); cliPatList(); return;
    }
    if (sub=="step" && t.size()>=3) {
      String ssub=t[2]; ssub.toLowerCase();
      if (ssub=="add" && t.size()>=7) {
        int pidx=asLong(t[3],-1); uint16_t dur=asLong(t[4]); uint8_t lvl=asLong(t[5]); bool fade=asLong(t[6])!=0;
        if (pidx<0||pidx>=(int)patterns.size()) {Serial.println("pidx!"); return;}
        patterns[pidx].steps.push_back(LEDStep{dur,lvl,fade}); saveConfig(); Serial.println("OK"); return;
      }
      if (ssub=="set" && t.size()>=8) {
        int pidx=asLong(t[3],-1); int sidx=asLong(t[4],-1); uint16_t dur=asLong(t[5]); uint8_t lvl=asLong(t[6]); bool fade=asLong(t[7])!=0;
        if (pidx<0||pidx>=(int)patterns.size()) {Serial.println("pidx!"); return;}
        if (sidx<0||sidx>=(int)patterns[pidx].steps.size()) {Serial.println("sidx!"); return;}
        patterns[pidx].steps[sidx] = LEDStep{dur,lvl,fade}; saveConfig(); Serial.println("OK"); return;
      }
      if (ssub=="del" && t.size()>=5) {
        int pidx=asLong(t[3],-1); int sidx=asLong(t[4],-1);
        if (pidx<0||pidx>=(int)patterns.size()) {Serial.println("pidx!"); return;}
        if (sidx<0||sidx>=(int)patterns[pidx].steps.size()) {Serial.println("sidx!"); return;}
        patterns[pidx].steps.erase(patterns[pidx].steps.begin()+sidx); saveConfig(); Serial.println("OK"); return;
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
      lights.push_back(L); saveConfig(); cliApplyAndMaybeStartWifi(); Serial.println("OK"); return;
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
      else if (field=="pidx") L.patternIndex=val;
      else if (field=="zusatzpause" || field=="extra" || field=="rest") L.extraPauseMs=val;
      else if (field=="gid") L.groupId=val;
      else if (field=="phase") L.phase_ms=val;
      else { Serial.println("Unknown field"); return; }
      saveConfig(); cliApplyAndMaybeStartWifi(); Serial.println("OK"); return;
    }
    if (sub=="del" && t.size()>=3) {
      int idx=asLong(t[2],-1); if (idx<0||idx>=(int)lights.size()) {Serial.println("idx!"); return;}
      lights.erase(lights.begin()+idx); saveConfig(); cliApplyAndMaybeStartWifi(); Serial.println("OK"); return;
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

  if (!LittleFS.begin(true)) Serial.println("LittleFS init fehlgeschlagen.");

  if (!loadConfig()) {
    Serial.println("Keine config.json gefunden – erstelle Default.");
    makeDefaultConfig();
    saveConfig();
  }

  // Nur Hardware (LEDC) initialisieren, Player noch nicht starten
  setupHardware();
  
  delay(200);  // Brownout-Schutz: Stromversorgung stabilisieren lassen

  if (wifiEnabled) {
    Serial.println("Starte WiFi (Brownout-kritisch)...");
    startWiFi();
  }
  else {
    WiFi.mode(WIFI_OFF);
    Serial.println("WLAN ist laut config.json deaktiviert (wifi_enabled=false).");
  }

  // Player erst NACH WiFi-Init starten, damit millis()-Zeitbasis korrekt ist
  startPlayers();

  // System ist jetzt vollständig initialisiert
  systemReady = true;

  Serial.println("\nCLI bereit. 'help' eingeben.");
  Serial.print("> ");
}

void loop() {
  // WiFi-Neustart außerhalb von HTTP-Handler-Kontext
  if (wifiRestartPending) {
    pwmTest = {};
    updateOutputs();
    wifiRestartPending = false;
    systemReady = false;  // Player während WiFi-Restart pausieren
    Serial.println("[WiFi] Restarting WiFi/Server...");
    delay(250);  // Letzte Responses aussenden
    stopWiFi();  // Erst stoppen
    delay(250);  // Stop abwarten
    if (wifiEnabled) startWiFi();
    systemReady = true;   // System wieder bereit
    return;  // Diesen Loop-Durchlauf beenden, kein handleClient() mehr
  }

  if (serverRunning) {
    if (isAPModeActive()) dnsServer.processNextRequest(); // Captive DNS
    server.handleClient();
  }

  if (systemReady) updateOutputs();

  cliPoll();
}

#pragma once

// Die gespeicherte Betriebsart bleibt bei einem vorübergehenden AP unverändert.
static bool stationRequested = false, stationOnline = false;
static uint32_t lastAttempt = 0;

static void startHttp() {
  if (!serverRunning) {
    server.begin();
    serverRunning = true;
  }
}

static void startAccessPoint() {
  WiFi.mode(stationRequested ? WIFI_AP_STA : WIFI_AP);
  WiFi.softAPConfig(AP_IP, AP_GW, AP_MASK);
  String ssid = apSsidCfg.length() ? apSsidCfg : makeDefaultApSsid();
  if (!WiFi.softAP(ssid.c_str(), apPassCfg.c_str())) {
    Serial.println("AP-Start fehlgeschlagen");
    return;
  }
  dnsServer.start(53, "*", AP_IP);
  startHttp();
  Serial.printf("AP %s (%s)\n", ssid.c_str(), WiFi.softAPIP().toString().c_str());
}

static void stopWiFi() {
  server.stop();
  serverRunning = false;
  dnsServer.stop();
  if (stationOnline) MDNS.end();
  stationOnline = stationRequested = false;
  WiFi.mode(WIFI_OFF);
}

void startWiFi() {
  if (!wifiEnabled) return;
  stationRequested = wifiModeCfg == "sta" && staSsidCfg.length();
  if (!stationRequested) {
    startAccessPoint();
    return;
  }
  WiFi.setHostname(HOST_NAME);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(false);
  WiFi.setTxPower(WIFI_POWER_8_5dBm);
  WiFi.begin(staSsidCfg.c_str(), staPassCfg.c_str());
  lastAttempt = millis();
}

static void serviceWiFi() {
  if (!stationRequested) return;
  const uint32_t now = millis();
  if (WiFi.status() == WL_CONNECTED) {
    if (!stationOnline) {
      if (isAPModeActive()) {
        dnsServer.stop();
        WiFi.enableAP(false);
      }
      stationOnline = true;
      startHttp();
      if (MDNS.begin(HOST_NAME)) MDNS.addService("http", "tcp", 80);
      Serial.printf("STA IP=%s\n", WiFi.localIP().toString().c_str());
    }
    return;
  }
  if (stationOnline) {
    MDNS.end();
    stationOnline = false;
    lastAttempt = now;
    WiFi.reconnect();
  }
  if (now - lastAttempt >= 15000 && !isAPModeActive()) startAccessPoint();
  if (now - lastAttempt >= 30000) {
    lastAttempt = now;
    WiFi.reconnect();
  }
}

# ESP32 Blaulicht-Controller mit Web-UI & CLI

Dieses Projekt ist ein **Blaulicht-Controller für Modellbau und ähnliche Anwendungen**.  
Die Software läuft auf verschiedenen ESP32-Boards und nutzt die jeweils vorhandenen **LEDC-PWM-Kanäle** der Zielhardware.  

---

## Features

- Bis zur **hardwareabhaengigen LEDC-Grenze** des jeweiligen ESP32-Ziels (PWM, 5 kHz, 8 Bit Helligkeit)  
- **Mehrere Blinkmuster (Patterns)**, die frei definierbar sind  
- **Gruppen-Funktion**: LEDs lassen sich zu Gruppen zusammenfassen und gemeinsam ein-/ausschalten  
- **Phasenverschiebung**: gleiche Muster können zeitlich versetzt starten  
- **Weboberfläche (GUI)**: läuft direkt im Browser (Handy, Tablet, PC), responsive gestaltet  
- **Serielle Konsole (CLI)**: alle Funktionen auch über USB-Terminal steuerbar  
- **Speicherung im Flash** (LittleFS): Konfiguration überlebt Neustarts  
- **WLAN-Betrieb**: Access Point (AP) oder Station (STA, DHCP) mit mDNS (`http://blaulicht.local`)
- **Captive Portal**: Im AP-Modus wird die Weboberfläche automatisch geöffnet  
- **Brownout-Schutz**: externe Kondensatoren empfohlen (siehe unten)  

---

## Hardware-Aufbau

### ESP32-DevKit
- Verwendet wird ein Standard-ESP32-DevKit (mit USB-Anschluss und Spannungsregler).  

### LED-Ausgänge
- PWM ist nicht auf "ein paar Spezialpins" begrenzt, sondern kann auf viele ausgabefaehige GPIOs gemappt werden.  
- Die eigentliche Grenze ist die Anzahl gleichzeitig verfuegbarer **LEDC-Kanaele** der jeweiligen ESP32-Variante.  
- Das Projekt begrenzt die Standard-Konfiguration automatisch auf die LEDC-Kapazitaet der gewaehlten Zielhardware.  
- Jeder Ausgang steuert eine LED oder LED-Baugruppe.  
- Vor jede LED gehört ein **Vorwiderstand** (typisch 220–470 Ω bei 5 V Betrieb).  

### Versorgung & Brownout-Schutz
Der ESP32 ist empfindlich gegenüber Spannungseinbrüchen („Brownout“).  
Das passiert besonders dann, wenn mehrere LEDs gleichzeitig leuchten oder wenn das WLAN viel Strom zieht.

👉 Deshalb unbedingt folgende Maßnahmen:
- **Ein großer Elektrolytkondensator** (470 µF bis 1000 µF, 6,3 V oder mehr) **zwischen 3,3 V und GND**, möglichst nah am ESP32 bzw. am `3V3`-Pin des Devkits.  
- **Ein Keramikkondensator** (100 nF) direkt am Board bzw. an `3V3`/`GND` als schnelle Stütze.  
- Wenn die Schaltung über USB versorgt wird und die LED-Last die `5V`-Schiene stark belastet, zusätzlich ein weiterer Elko **zwischen `USB 5V` und `GND`** nahe am Devkit oder an der Last.  

So werden Spannungsschwankungen abgefangen und der ESP32 läuft stabil.

---

## Schaltplan (vereinfacht)

### Prinzipdarstellung (ASCII)

```  
USB 5V ----+-----------------------------+
           |                             |
      [DevKit-Regler 3.3V]               |
           |                             |
          3V3 ---+---- ESP32             |
                 |      +-----+-----+    |
             [470uF]    |           |    |
                 |  GPIOx       GPIOy ...|
                GND  |            |      |
                    [R]          [R]     |
                     |            |      |
                    LED          LED     |
                     |            |      |
GND -----------------+------------+------+

Optional bei hoher LED-Last auf USB/5V:

USB 5V ---+--- [zus. Elko 470uF..1000uF] --- GND
```

- `[R]` = Vorwiderstand (220–470 Ω)  
- `[470uF]` = Pufferkondensator zwischen `3.3V` und `GND` gegen Brownouts  
- `[zus. Elko 470uF..1000uF]` = optionaler Puffer zwischen `USB 5V` und `GND`, wenn die `5V`-Versorgung durch LED-Last stark einbricht  

---

## Software-Prinzip

### Patterns (Blinkmuster)
Ein **Pattern** ist eine Liste von Schritten:
- `duration_ms` – Dauer in Millisekunden  
- `level` – Ziel-Helligkeit (0..255)  
- `fade` – weicher Übergang (true) oder harter Sprung (false)  

Beispiel für ein Doppelblitz-Pattern:

```cpp
{30, 255, false},  // LED an
{30,   0, false},  // aus
{30, 255, false},  // LED an
{150, 0,  true},   // langsam ausblenden
{250, 0,  false},  // Pause
```

### Gesamtdauer und Zusatzpause

Im Pattern-Editor zeigt **Gesamtdauer** die Summe aller Schritte einschließlich
Pausen und Überblendungen. Das Beispiel oben dauert 490 ms. Bei einer Summe von
0 ms bleibt die Helligkeit des letzten Schritts konstant.

Im Ausgangs-Editor kommt die **Zusatzpause** des jeweiligen Ausgangs hinzu.
Mit 100 ms Zusatzpause dauert das Beispiel 590 ms. Beide Editoren aktualisieren
die Dauer beim Bearbeiten. Auch die Listen zeigen die jeweilige Gesamtdauer.

- Die Zusatzpause verlängert den letzten Schritt auf höchstens 65 535 ms.
  Für eine Dunkelpause muss dieser Schritt Level 0 und Fade aus haben.
  Bei `-1` oder `0` bleibt die Schrittdauer unverändert.
- Die **Phase** verschiebt den Startpunkt innerhalb des Zyklus und ändert seine Länge nicht.

### Beispielmuster importieren

[demo-patterns.xml](docs/demo-patterns.xml) enthält elf Muster ohne GPIO-Zuordnungen
oder WLAN-Daten. Die folgenden fünf Blitzfolgen sind Annäherungen für die Demo.

| Pattern | Ablauf in Millisekunden | Zyklus |
|---|---|---:|
| DBS 4000 - Dreifachblitz | 30, 30 und 50 an, dazwischen je 40 aus, danach 210 aus | 400 ms |
| Movia SL LED | 100, 25 und 25 an, dazwischen je 40 aus, danach 220 aus | 450 ms |
| Sputnik Nano SL | Viermal 30 an, dazwischen je 30 aus, danach 230 aus | 440 ms |
| Polis VW - Blitz | Dreimal 50 an, dazwischen je 50 aus, danach 350 aus | 600 ms |
| Polis VW - Blinken | 300 aus, 250 an, 50 aus | 600 ms |

**Der XML-Import ersetzt die gesamte Pattern-Liste.** Sichere eigene Muster zuerst
mit **XML exportieren**. Wähle dann **XML importieren** und die Beispieldatei.
Jedes bereits verwendete Muster muss in der Datei unter demselben Namen genau einmal
vorkommen. Prüfe die Zuordnungen vor **Speichern & anwenden**.

Für das **Polis-Paar** beide Muster zwei Ausgängen derselben Gruppe zuweisen,
jeweils Phase `0` und Zusatzpause `-1` einstellen und gemeinsam speichern.
Die erste Seite blitzt dreimal. Während ihrer Pause leuchtet die zweite Seite
von 300 bis 550 ms. Zwischen den Seiten bleiben jeweils 50 ms dunkel.

### PWM-Diagnose

Im Reiter **PWM-Diagnose** wählst du einen eingerichteten GPIO. **Aus** und **Ein**
setzen die Helligkeit auf 0 bzw. 255 und berücksichtigen die Gruppenpolarität. **Wert testen** übernimmt den Schieberegler. **Fade**
blendet in je zwei Sekunden auf und ab. Die Testinvertierung gilt für Schieberegler
und Fade unabhängig von der Gruppe. Auch ein Ausgang einer ausgeschalteten Gruppe
kann so kurzzeitig leuchten.

Der ESP32 testet jeweils einen Pin. Das normale Pattern läuft im Hintergrund weiter.
**Test beenden**, ein Wechsel zu einem anderen Testausgang oder der Ablauf von
30 Sekunden geben den Ausgang wieder frei. Die Konfiguration bleibt unverändert.
Die Anzeige liest die LEDC-Werte in Stichproben aus. Bei Active Low muss im
ausgeschalteten Zustand **HIGH 256/256** erscheinen. In `/api/pwm` enthält
`duty` die HIGH-Takte (0–256), `level` den auf 255 begrenzten elektrischen
Wert und `brightness` die berechnete Helligkeit (0–255). Bei 255 von 256
Takten bliebe pro Periode ein kurzer Einschaltimpuls. Die Anzeige misst weder die Spannung
am Pin noch die Helligkeit der LED.

### Gruppen
- Mit `group set 3 inverted 1` invertierst du Gruppe 3 über die serielle Konsole. `group set 3 inverted 0` stellt sie zurück.
- Unter **Gruppen → Bearbeiten → Invertiert** kannst du für jede Gruppe **Ja** oder **Nein** wählen.
  Mit **Übernehmen** und anschließend **Speichern & anwenden** wird die Einstellung auf dem Gerät gespeichert.
- **Ja** ist die elektrische Einstellung **Active Low** für gemeinsam versorgte LEDs mit geschalteter Minusleitung.
  Erst am GPIO wird die Helligkeit mit `255 - Wert` umgerechnet. Aus, Pausen mit Level 0 und deaktivierte
  Gruppen ergeben durchgehend HIGH (256/256), volle Helligkeit ergibt LOW (0/256). Bei **Nein** gilt Active High.
  Die Pattern selbst verwenden immer 0 für aus und 255 für an. Bereits umgekehrt angelegte
  Pattern vor der Umstellung normalisieren. Die Einstellung gilt ab Einrichtung des PWM-Ausgangs.
- Mehrere Ausgänge können zu **Gruppen** zusammengefasst werden.  
- Eine Gruppe kann komplett **ein- oder ausgeschaltet** werden.  
- Ist eine Gruppe aus, bleiben die LEDs dunkel (das Pattern pausiert).  

---

## CLI (Serielle Konsole)

Über USB (115200 Baud) öffnet sich ein Terminal.  
Man sieht, was man tippt (Echo-Funktion ist aktiv).

### Wichtige Befehle:

- `help` → alle Befehle anzeigen  
- `status` → Status von WLAN, Patterns, Gruppen und Ausgängen  
- `wifi on|off` → WLAN/Webserver ein-/ausschalten  
- `mode ap|sta` → WLAN-Modus wählen  
- `sta <ssid> <pass>` → Zugangsdaten für Station-Modus setzen  
- `ap <ssid> [pass]` → SSID/PW für Access Point setzen  
- `dhcp` → im STA-Modus neue DHCP-Adresse beziehen  
- `pat list` → Patterns anzeigen  
- `pat add <name>` → neues Pattern anlegen  
- `pat step add <pidx> <dur> <lvl> <fade>` → Step zu Pattern hinzufügen  
- `group list` → Gruppen anzeigen  
- `group add <id> <name>` → Gruppe anlegen  
- `light list` → Ausgänge anzeigen  
- `light add <pin> <ch> <pidx> <zusatzpause> <gid> <phase>` → Ausgang hinzufügen  

---

## Weboberfläche (GUI)

Die Firmware liefert die komprimierte Weboberfläche direkt aus dem Programm-Flash.
`scripts/embed_ui.py` kombiniert `data/index.html`, `data/style.css` und `data/app.js`
beim Build. LittleFS enthält die Gerätekonfiguration und ihre Sicherung.
- Im AP-Modus erreichbar unter: `http://192.168.4.1`  
  (Captive Portal öffnet die Seite oft automatisch)  
- Im STA-Modus unter `http://blaulicht.local` oder über die vergebene DHCP-IP

### Funktionen:
- WLAN konfigurieren (AP oder STA)  
- Patterns mit grafischer Vorschau bearbeiten, duplizieren und Schritte per Drag-and-drop oder Pfeiltasten sortieren
- Gruppen verwalten und schalten  
- Ausgänge (Lights) hinzufügen, ändern, löschen  

Die Oberfläche zeigt ungespeicherte Änderungen der Lichtkonfiguration an.
**Speichern & anwenden** übernimmt gemeinsam Muster, Gruppen und Ausgänge.
Der Schalter einer gespeicherten Gruppe wirkt sofort und verändert keine anderen Entwürfe.

### Konfiguration und Migration

- Beim Laden alter Konfigurationen ordnet die Firmware jedem Pattern eine ID zu.
  Version 2 speichert diese ID am Ausgang als `patternId`. Der bisherige
  `patternIndex` bleibt für die serielle Konsole und ältere Daten erhalten.
- Vor dem Löschen eines verwendeten Patterns oder einer Gruppe müssen die zugehörigen
  Ausgänge neu zugeordnet werden. XML-Importe ordnen verwendete Muster über eindeutige Namen zu.
- Die Firmware prüft zuerst `/config.tmp`, bevor sie die letzte gültige
  `/config.json` nach `/config.bak` verschiebt. Unveränderte Daten werden nicht erneut
  geschrieben. Bei einer fehlerhaften Hauptdatei liest der Controller die Sicherung.
- Die JSON-Sicherung enthält keine WLAN-Passwörter. Beim Wiederherstellen auf demselben
  Gerät bleiben vorhandene Passwörter erhalten. Beim Gerätewechsel neu eingeben.
  Ältere Backups können Zugangsdaten enthalten und sollten vertraulich behandelt werden.
- Im WLAN-Formular behalten leere Eingabefelder gespeicherte Passwörter bei.
  Zum Löschen die entsprechende Option auswählen. **Speichern** übernimmt die Daten
  für den nächsten Start. **WLAN speichern und neu starten** verbindet sofort neu.

### Laufzeit

Ein eigener FreeRTOS-Task bedient die PWM-Ausgänge. Der zeitliche Verlauf wird aus
der verstrichenen Zeit berechnet. Deaktivierte Gruppen pausieren, während die übrigen
Gruppen ihre Phase behalten. Der WLAN-Client versucht im Hintergrund, sich zu verbinden.
Nach 15 Sekunden ohne Verbindung öffnet das Gerät einen temporären Access Point.
Alle 30 Sekunden versucht es die Verbindung erneut. Bei Erfolg schließt es den
temporären Access Point. Der gespeicherte Modus bleibt dabei unverändert.

Der Webserver besitzt keine Benutzeranmeldung. Das Gerät gehört in ein
vertrauenswürdiges Netz. Auch für den Fallback-AP sollte ein Passwort gesetzt werden.

---

## Build & Flash (PlatformIO)

Alle Profile verwenden Espressif32 9.0.0 mit Arduino-ESP32 4.0.0 und ArduinoJson 7.4.3.
WebServer, WLAN, mDNS und LittleFS stammen aus dem Arduino-Framework.

Seit Arduino-ESP32 3.0 richtet `ledcAttachChannel(pin, frequenz, auflösung, kanal)`
den PWM-Ausgang ein. `ledcWrite(pin, helligkeit)` und `ledcDetach(pin)` verwenden die
GPIO-Nummer. Jeder unabhängig gesteuerte Ausgang braucht einen eigenen GPIO und
LEDC-Kanal. Die Statusseite zeigt, wie viele Ausgänge die Firmware einrichten konnte.
Siehe [Espressifs Migrationsanleitung](https://docs.espressif.com/projects/arduino-esp32/en/latest/migration_guides/2.x_to_3.0.html#ledc)
und [LEDC-Referenz](https://docs.espressif.com/projects/arduino-esp32/en/latest/api/ledc.html).

**Bei einem Update zuerst die Konfiguration über die Weboberfläche sichern.**
Für ein Update bei unveränderter Partitionierung genügt **Upload**.
Das bisherige `uploadfs` überschreibt die Benutzereinstellungen und ist für die
Weboberfläche nicht mehr erforderlich.

Den PWM-Test kannst du auf dem Entwicklungsrechner ohne Board ausführen.
Er simuliert die LEDC-Aufrufe und prüft unter anderem die Zuordnung von GPIO 23
zu Kanal 0 und die Freigabe vor einem Pinwechsel.

```bash
# Nach pio run -e devkit-v1
for test in pwm_output pattern_clock config_validation config_store; do
  g++ -std=c++17 -Itests/fakes -I.pio/libdeps/devkit-v1/ArduinoJson/src \
    tests/$test.cpp -o .pio/$test && .pio/$test || exit 1
done

# Optional ein lokales JSON mit den Schlüsseln patterns, groups, lights prüfen
# .pio/config_validation ./blinklicht.json

# Testseite mit simuliertem ESP32 erzeugen
node tests/ui.cjs
```

Die erzeugte Datei `.pio/ui-test.html` lokal im Browser öffnen.
Bei Erfolg enthält das `body`-Element das Attribut `data-result="PASS"`.

Nach dem Upload prüft `python tests/device_smoke.py` die Weboberfläche, die API und
die eingerichteten PWM-Ausgänge über `http://blaulicht.local`. Der Test liest nur
Daten. Bei deaktivierten Gruppen prüft er zusätzlich den Rohwert `duty`,
sofern der jeweilige Ausgang nicht gerade im Diagnosetest ist.
Mit `--url http://<Geräte-IP>` lässt sich ein anderes Ziel angeben.
Optional vergleicht er den Stand mit einer Sicherung und der lokalen Firmware.

```bash
python tests/device_smoke.py --backup blinklicht.json --firmware .pio/build/devkit-v1/firmware.bin
```

Die Kompilierdatenbank für den Editor lässt sich mit `pio run -e devkit-v1 -t compiledb`
lokal erzeugen.

### Installation

1. Projekt in **VS Code / PlatformIO** öffnen  
2. **Build** → Firmware kompilieren  
3. **Upload** → ESP32 flashen  
4. Serielle Konsole mit 115200 Baud starten und die Ausgaben prüfen.

### CLI-Beispiele

```bash
# Firmware für ESP32 DevKit V1 / ESP32-WROOM bauen
$HOME/.platformio/penv/bin/pio run -e devkit-v1

# Firmware hochladen
$HOME/.platformio/penv/bin/pio run -e devkit-v1 -t upload

```

### Upload-Port / udev-Hinweise unter Linux

Beim Upload kann PlatformIO z. B. folgende Meldungen anzeigen:

```text
Looking for upload port...

Warning! Please install `99-platformio-udev.rules`.
More details: https://docs.platformio.org/en/latest/core/installation/udev-rules.html

Auto-detected: /dev/ttyS0
Uploading .pio/build/devkit-v1/littlefs.bin
esptool.py v4.11.0
Serial port /dev/ttyS0
```

Das bedeutet meist:
- Die empfohlenen PlatformIO-`udev`-Regeln für USB-Seriell-Geräte sind noch nicht installiert.
- PlatformIO hat vermutlich den falschen Port erkannt.
- `/dev/ttyS0` ist oft **nicht** der USB-Port des ESP32, sondern eine interne serielle Schnittstelle des PCs.

Prüfe in so einem Fall die tatsächlich vorhandenen USB-Ports, z. B.:

```bash
ls /dev/ttyUSB* /dev/ttyACM* 2>/dev/null
```

Und gib den Upload-Port dann explizit an:

```bash
$HOME/.platformio/penv/bin/pio run -e devkit-v1 -t upload --upload-port /dev/ttyUSB0
```

Wenn du unter Linux häufiger Upload-Probleme oder Zugriffsfehler auf serielle Geräte hast, installiere die PlatformIO-`udev`-Regeln:
- Doku: https://docs.platformio.org/en/latest/core/installation/udev-rules.html

### Richtigen Port beim Einstecken finden

Wenn unklar ist, welches Device zu deinem ESP32 gehört, öffne vor dem Einstecken ein Kernel-Log:

```bash
journalctl -k -f
```

Alternativ:

```bash
dmesg --follow
```

Stecke dann den ESP32 an. Typische Meldungen nennen danach den neu angelegten Port, z. B.:

```text
cdc_acm 1-1.3:1.0: ttyACM0: USB ACM device
```

oder:

```text
ch341-uart converter now attached to ttyUSB0
```

Diesen Port kannst du anschließend direkt für Upload und Monitor verwenden:

```bash
$HOME/.platformio/penv/bin/pio run -e devkit-v1 -t upload --upload-port /dev/ttyACM0
$HOME/.platformio/penv/bin/pio device monitor --port /dev/ttyACM0 --baud 115200
```

---

## Fazit

Mit diesem Projekt erhältst du eine **flexible Steuerung für Modellbau-Blaulichter**:  
- Komfortabel über **Web-GUI**  
- Alternativ robust über **CLI**  

Dank externer **Pufferkondensatoren** läuft der ESP32 stabil, auch wenn mehrere LEDs gleichzeitig blinken.  
Die Software ist modular aufgebaut und lässt sich leicht erweitern.  

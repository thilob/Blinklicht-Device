# Projekthinweise

## 20.12.2026 – Restleuchten bei ausgeschalteten Gruppen behoben

Die LEDs glimmten nach dem Ausschalten noch schwach. Beide Gruppen waren
deaktiviert und auf Active Low eingestellt. Für GPIO 23, 22, 21 und 18
meldete die PWM-Diagnose jeweils Pegel 255 und Helligkeit 0. Die tatsächliche
Spannung an den LEDs wurde bisher nicht gemessen.

Bei Arduino-ESP32 4 und 8 Bit PWM muss der Maximalpegel 255 als
256 HIGH-Takte an ledcWrite übergeben werden. 255 von 256 Takten
verursachten bei Active Low einen kurzen Einschaltimpuls pro Periode.
Bei künftigen PWM-Änderungen den Rohwert duty in /api/pwm prüfen.
Nach der Korrektur zeigten alle vier GPIOs in zehn Stichproben jeweils
256/256. Der Nutzer bestätigte im Dunkeln, dass alle LEDs aus sind.

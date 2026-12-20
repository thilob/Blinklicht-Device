# Offene Punkte

## 20.12.2026 – Restleuchten bei ausgeschalteten Gruppen

Die LEDs glimmten nach dem Ausschalten noch schwach. Beide Gruppen waren
deaktiviert und auf Active Low eingestellt. Für GPIO 23, 22, 21 und 18
meldete die PWM-Diagnose jeweils Pegel 255 und Helligkeit 0. Die tatsächliche
Spannung an den LEDs wurde bisher nicht gemessen.

Bei der nächsten Bearbeitung das Restleuchten reproduzieren und die Spannung
an den LEDs im ausgeschalteten Zustand prüfen. Die Ursache ist noch offen.
Erfolgskriterium ist, dass alle LEDs im Dunkeln vollständig erlöschen.

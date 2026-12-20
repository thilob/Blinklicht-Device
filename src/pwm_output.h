#pragma once

constexpr uint8_t patternLevel(uint8_t level, bool inverted) {
  return inverted ? 255 - level : level;
}

// Arduino-ESP32 4 übernimmt den Tastgrad in Zählschritten. 255/256
// lässt bei Active Low noch einen kurzen Einschaltimpuls pro Periode.
static_assert(LEDC_RES_BITS == 8, "PWM mapping requires 8-bit resolution");
constexpr uint32_t PWM_FULL_DUTY = 1U << LEDC_RES_BITS;
constexpr uint32_t pwmDuty(uint8_t level) {
  return level == 255 ? PWM_FULL_DUTY : level;
}

// Temporärer Test eines einzigen GPIO. Unsigned-Differenz übersteht millis()-Überlauf.
struct PwmTest {
  static constexpr uint32_t duration = 30000;
  int pin = -1;
  uint32_t started = 0;
  uint8_t level = 0;
  bool fade = false;
  bool inverted = false;

  uint32_t remaining(uint32_t now) const {
    const uint32_t elapsed = now - started;
    return pin < 0 || elapsed >= duration ? 0 : duration - elapsed;
  }

  uint8_t value(uint32_t now) const {
    if (!fade) return patternLevel(level, inverted);
    const uint32_t phase = (now - started) % 4000;
    const uint32_t ramp = phase <= 2000 ? phase : 4000 - phase;
    return patternLevel(static_cast<uint8_t>((ramp * 255 + 1000) / 2000), inverted);
  }
};

// Arduino-ESP32 ab 3.0 adressiert ledcWrite und ledcDetach über den GPIO.
// Der Kanal bleibt Teil der gespeicherten Konfiguration.
class PwmOutput {
public:
  bool attach(int pin, int channel, bool activeLow = false) {
    if (gpio >= 0 || pin < 0 || channel < 0 || channel >= MAX_LEDC_CHANNELS) return false;
    if (!ledcAttachChannel(pin, LEDC_FREQ_HZ, LEDC_RES_BITS, channel)) return false;
    gpio = pin;
    lowActive = activeLow;
    if (write(0)) return true;
    detach();
    return false;
  }

  void setActiveLow(bool activeLow) { lowActive = activeLow; }
  bool activeLow() const { return lowActive; }

  // Erst am GPIO umrechnen. Auch Start, Pause, Diagnose und Abmelden
  // verwenden damit dieselbe elektrische Definition von "aus".
  bool write(uint8_t brightness) {
    if (gpio < 0) return false;
    const uint8_t level = patternLevel(brightness, lowActive);
    if (level == lastLevel) return true;
    if (!ledcWrite(gpio, pwmDuty(level))) return false;
    lastLevel = level;
    return true;
  }

  bool detach() {
    if (gpio < 0) return true;
    write(0);
    if (!ledcDetach(gpio)) return false;
    gpio = -1;
    lastLevel = -1;
    return true;
  }

private:
  int gpio = -1;
  bool lowActive = false;
  int lastLevel = -1;
};

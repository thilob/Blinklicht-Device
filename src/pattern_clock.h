#pragma once
#include <stdint.h>
#include <vector>

struct LEDStep {
  uint16_t duration_ms;
  uint8_t level;
  bool fade;
  bool operator==(const LEDStep &s) const {
    return duration_ms == s.duration_ms && level == s.level && fade == s.fade;
  }
};

// Alle Player erhalten denselben Zeitstempel. Verspätete Updates holen die
// verstrichene Zeit nach, auch über einen millis()-Überlauf hinweg.
class PatternClock {
  uint32_t last = 0, period = 0, pos = 0;
  size_t index = 0;
  int initialPhase = -1;
  std::vector<LEDStep> steps;

public:
  void reset(std::vector<LEDStep> sequence, int pause, int phase, uint32_t now) {
    if (!sequence.empty() && pause > 0) {
      uint32_t duration = sequence.back().duration_ms + uint32_t(pause);
      sequence.back().duration_ms = duration > 65535 ? 65535 : static_cast<uint16_t>(duration);
    }
    if (initialPhase == phase && steps == sequence) return;
    initialPhase = phase;
    steps.swap(sequence);
    period = 0;
    for (const auto &step : steps) period += step.duration_ms;
    index = 0;
    pos = period && phase > 0 ? uint32_t(phase) % period : 0;
    last = now;
  }

  uint8_t sample(uint32_t now, bool enabled, bool inverted) {
    const uint32_t dt = now - last;
    last = now;
    if (!enabled || steps.empty()) return 0;
    uint8_t level = steps.back().level;
    if (period) {
      pos += dt % period;
      while (pos >= steps[index].duration_ms) {
        pos -= steps[index].duration_ms;
        index = (index + 1) % steps.size();
      }
      const auto &step = steps[index];
      level = step.level;
      if (step.fade) {
        const auto prev = steps[index ? index - 1 : steps.size() - 1].level;
        const uint32_t d = step.duration_ms;
        level = uint8_t((prev * (d - pos) + level * pos + d / 2) / d);
      }
    }
    return inverted ? 255 - level : level;
  }
};

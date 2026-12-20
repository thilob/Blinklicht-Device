// Hosttest ohne ESP32. Die Attrappen zeichnen die LEDC-Aufrufe auf.
#include <cassert>
#include <cstdint>
#include <vector>

constexpr int MAX_LEDC_CHANNELS = 16;
constexpr int LEDC_FREQ_HZ = 5000;
constexpr int LEDC_RES_BITS = 8;
static std::vector<int> calls;
static bool failWrite = false;

bool ledcAttachChannel(int pin, int frequency, int resolution, int channel) {
  assert(frequency == 5000 && resolution == 8);
  calls.insert(calls.end(), {1, pin, channel});
  return pin != 34;
}

bool ledcWrite(int pin, int duty) {
  calls.insert(calls.end(), {2, pin, duty});
  return !failWrite;
}

bool ledcDetach(int pin) {
  calls.insert(calls.end(), {3, pin});
  return true;
}

#include "../src/pwm_output.h"
#include "../src/pattern_clock.h"

int main() {
  PwmTest test;
  assert(test.remaining(0) == 0);
  test = {18, UINT32_MAX - 100, 64, false, false};
  assert(test.remaining(test.started) == 30000);
  assert(test.remaining(test.started + 29999) == 1);
  assert(test.remaining(test.started + 30000) == 0);
  assert(test.value(test.started) == 64);
  test.inverted = true;
  assert(test.value(test.started) == 191);
  test.fade = true;
  assert(test.value(test.started) == 255);
  assert(test.value(test.started + 2000) == 0);
  test.inverted = false;
  assert(test.value(test.started + 1000) == 128);
  assert(test.value(test.started + 2000) == 255);
  assert(test.value(test.started + 3000) == 128);
  assert(test.value(test.started + 4000) == 0);
  for (int level = 0; level <= 255; ++level) {
    auto input = static_cast<uint8_t>(level);
    assert(patternLevel(input, false) == level);
    assert(patternLevel(input, true) == 255 - level);
    assert(pwmDuty(input) == (level == 255 ? 256U : uint32_t(level)));
  }
  PwmOutput output;
  assert(!output.attach(-1, 0));
  assert(!output.attach(23, 16));
  assert(!output.attach(23, -1));
  assert(calls.empty());
  assert(!output.attach(34, 1));
  assert(!output.write(255));
  assert((calls == std::vector<int>{1,34,1}));
  calls.clear();

  assert(output.attach(23, 0));
  assert(output.write(255));
  assert(output.write(255));
  assert(output.write(100));
  assert(output.detach());
  assert(!output.write(255));
  assert((calls == std::vector<int>{1,23,0, 2,23,0, 2,23,256, 2,23,100, 2,23,0, 3,23}));

  calls.clear();
  assert(output.attach(17, 15));
  failWrite = true;
  assert(!output.write(128));
  failWrite = false;
  assert(output.write(128));
  assert(output.detach());
  assert((calls == std::vector<int>{1,17,15, 2,17,0, 2,17,128, 2,17,128, 2,17,0, 3,17}));

  calls.clear();
  PatternClock clock;
  clock.reset({{30,255,false},{100,0,false}}, -1, 0, 0);
  assert(output.attach(18, 3, true));
  assert(calls.back() == 256);
  assert(output.write(clock.sample(0, true)) && calls.back() == 0);
  assert(output.write(clock.sample(10, false)) && calls.back() == 256);
  assert(output.write(clock.sample(20, true)) && calls.back() == 0);
  assert(output.write(clock.sample(40, true)) && calls.back() == 256);
  assert(output.write(64) && calls.back() == 191);
  output.setActiveLow(false);
  assert(output.write(64) && calls.back() == 64);
  output.setActiveLow(true);
  assert(output.detach());
  assert(calls[calls.size()-3] == 256);
}

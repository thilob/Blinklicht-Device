#include <cassert>
#include "../src/pattern_clock.h"

int main() {
  PatternClock clock;
  const std::vector<LEDStep> steps{{30,255,false},{30,0,false},{0,0,false},{40,100,false}};
  clock.reset(steps, -1, 0, 1000);
  assert(clock.sample(1000, true, false) == 255);
  assert(clock.sample(1030, true, false) == 0);
  assert(clock.sample(1260, true, false) == 100);
  assert(clock.sample(1300, true, true) == 0);
  assert(clock.sample(1312, true, false) == 255);
  // Erneute Übernahme einer unveränderten Konfiguration bewahrt die Phase.
  clock.reset(steps, -1, 0, 1312);
  assert(clock.sample(1330, true, false) == 0);
  assert(clock.sample(5000, false, true) == 0);
  assert(clock.sample(5029, true, false) == 0);
  assert(clock.sample(5030, true, true) == 155);

  clock.reset({{100,255,true},{100,0,true}}, 0, 50, UINT32_MAX-49);
  assert(clock.sample(UINT32_MAX-49, true, false) == 128);
  assert(clock.sample(0, true, false) == 255);
  assert(clock.sample(50, true, false) == 128);
  clock.reset({{0,255,false}}, -1, 0, 0);
  assert(clock.sample(50000, true, false) == 255);
  clock.reset({}, -1, 0, 0);
  assert(clock.sample(1, true, true) == 0);
  clock.reset({{100,255,false},{100,0,false}}, 150, 100, 0);
  assert(clock.sample(249, true, false) == 0);
  assert(clock.sample(250, true, false) == 255);
}

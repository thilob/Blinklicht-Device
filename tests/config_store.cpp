#include <cassert>
#include "../src/config_store.h"

int main() {
  using namespace configStore;
  flash.first = 0;
  assert(!mount());
  flash.first = 0xff;
  mounted = mount();
  assert(mounted);
  JsonDocument doc;
  assert(!deserializeJson(doc, R"({"wifi":{},"patterns":[],"lights":[],"groups":[],"version":2})"));
  assert(save(doc));
  assert(save(doc) && LittleFS.writes == 1);
  auto original = LittleFS.files.at(current);
  doc["wifi"]["enabled"] = true;
  LittleFS.shortWrite = true;
  assert(!save(doc));
  assert(LittleFS.files.at(current) == original);
  LittleFS.shortWrite = false;
  LittleFS.failRename = true;
  assert(!save(doc));
  assert(load(doc) && doc["wifi"]["enabled"].isNull());
  assert(LittleFS.files.at(backup) == original);
  LittleFS.failRename = false;
  doc["wifi"]["enabled"] = true;
  assert(save(doc));
  assert(load(doc) && doc["wifi"]["enabled"].as<bool>());
  LittleFS.files[current] = "{";
  assert(load(doc) && doc["wifi"]["enabled"].isNull());
  assert(LittleFS.files.at(backup) == original);
}

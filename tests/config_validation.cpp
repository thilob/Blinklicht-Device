#include <cassert>
#include <fstream>
#include "../src/config_validation.h"

int main(int argc, char **argv) {
  JsonDocument doc;
  assert(!deserializeJson(doc, R"({
    "patterns":[{"steps":[]},{"steps":[]},{"steps":[{"duration_ms":0,"level":255}]}],
    "groups":[{"id":0}],"lights":[{"groupId":0,"patternIndex":2}]
  })"));
  assert(!resolveConfig(doc));
  assert(doc["lights"][0]["patternId"] == 2);
  doc["patterns"].remove(1);
  assert(!resolveConfig(doc));
  assert(doc["lights"][0]["patternIndex"] == 1);
  assert(doc["lights"][0]["patternId"] == 2);
  doc["patterns"][1]["steps"][0]["level"] = -1;
  assert(resolveConfig(doc));
  doc["patterns"][1]["steps"][0]["level"] = 255;
  doc["patterns"][1]["id"] = 0;
  assert(resolveConfig(doc));
  doc["patterns"][1]["id"] = 2;
  doc["patterns"].remove(1);
  assert(resolveConfig(doc));

  if (argc > 1) {
    std::ifstream input(argv[1]);
    assert(!deserializeJson(doc, input));
    assert(!resolveConfig(doc));
    std::string serialized;
    serializeJson(doc, serialized);
    assert(!deserializeJson(doc, serialized));
    assert(!resolveConfig(doc));
    for (JsonObject l : doc["lights"].as<JsonArray>()) {
      auto index = l["patternIndex"].as<int>();
      assert(doc["patterns"][index]["id"] == l["patternId"]);
    }
  }
}

#pragma once
constexpr int ESP_PARTITION_TYPE_DATA = 1, ESP_PARTITION_SUBTYPE_ANY = 0, ESP_OK = 0;
struct Partition { size_t size; uint8_t first; };
static Partition flash{512, 0xff};
inline Partition* esp_partition_find_first(int,int,const char*) { return &flash; }
inline int esp_partition_read(const Partition *p, size_t, uint8_t *buf, size_t n) {
  memset(buf, 0xff, n);
  buf[0] = p->first;
  return ESP_OK;
}

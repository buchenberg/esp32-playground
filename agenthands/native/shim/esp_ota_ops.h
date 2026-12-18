#pragma once

#include <cstddef>

// The firmware reads one field of the real struct: the running slot's label.
typedef struct {
  std::size_t address;
  std::size_t size;
  const char* label;
} esp_partition_t;

const esp_partition_t* esp_ota_get_running_partition();

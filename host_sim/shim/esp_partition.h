#pragma once
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

#define ESP_PARTITION_TYPE_DATA     1
#define ESP_PARTITION_SUBTYPE_ANY   0xFF
#define ESP_PARTITION_MMAP_DATA     0

typedef uint32_t esp_partition_mmap_handle_t;

typedef struct {
    uint32_t address;
    uint32_t size;
    const char *label;
} esp_partition_t;

/* the simulation loads the .sf2 straight from disk and hands it to bank.c
   exactly the way esp_partition_mmap hands it the flash partition */
extern const uint8_t *sim_sf2_data;
extern uint32_t sim_sf2_size;

const esp_partition_t *esp_partition_find_first(int type, int subtype, const char *label);
esp_err_t esp_partition_mmap(const esp_partition_t *part, uint32_t offset, uint32_t size,
                             int memory_type, const void **out_ptr,
                             esp_partition_mmap_handle_t *out_handle);

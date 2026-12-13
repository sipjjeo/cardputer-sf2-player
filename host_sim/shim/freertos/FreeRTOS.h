#pragma once
#include <stdint.h>

typedef int BaseType_t;
typedef uint32_t TickType_t;
typedef int32_t SemaphoreHandle_t;

#define pdPASS       1
#define pdFAIL       0
#define pdTRUE       1
#define pdFALSE      0
#define portMAX_DELAY ((TickType_t)0xFFFFFFFFu)
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))

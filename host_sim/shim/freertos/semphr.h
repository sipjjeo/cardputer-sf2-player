#pragma once
#include "FreeRTOS.h"
#include <stdlib.h>

/* the mixer takes the voice lock around the per-block voice sweep; on the host
   the render loop is single threaded, so the lock is a no-op */
static inline SemaphoreHandle_t xSemaphoreCreateMutex(void) { return 1; }
static inline BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t t)
{
    (void)s; (void)t;
    return pdTRUE;
}
static inline BaseType_t xSemaphoreGive(SemaphoreHandle_t s)
{
    (void)s;
    return pdTRUE;
}

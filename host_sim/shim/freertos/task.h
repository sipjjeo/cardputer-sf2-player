#pragma once
#include "FreeRTOS.h"

/* the simulation drives render_block() itself instead of starting the mixer
   task, so this only has to satisfy the reference in synth_start() */
static inline BaseType_t xTaskCreatePinnedToCore(void (*fn)(void *), const char *name,
                                                 uint32_t stack, void *arg,
                                                 uint32_t prio, void *handle,
                                                 int core)
{
    (void)fn; (void)name; (void)stack; (void)arg; (void)prio; (void)handle; (void)core;
    return pdPASS;
}

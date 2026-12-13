#pragma once
#include <stdio.h>

/* host build: firmware logs are silenced unless SIM_VERBOSE is set, so the
   simulation output stays readable */
extern int sim_verbose;

#define SIM_LOG(lvl, tag, fmt, ...)                                      \
    do {                                                                 \
        if (sim_verbose) {                                               \
            fprintf(stderr, "[%s] %s: " fmt "\n", lvl, tag,              \
                    ##__VA_ARGS__);                                      \
        }                                                                \
    } while (0)

#define ESP_LOGE(tag, fmt, ...) SIM_LOG("E", tag, fmt, ##__VA_ARGS__)
#define ESP_LOGW(tag, fmt, ...) SIM_LOG("W", tag, fmt, ##__VA_ARGS__)
#define ESP_LOGI(tag, fmt, ...) SIM_LOG("I", tag, fmt, ##__VA_ARGS__)
#define ESP_LOGD(tag, fmt, ...) SIM_LOG("D", tag, fmt, ##__VA_ARGS__)

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#define SMF_MAX_EVENTS 3072

typedef struct {
    char     title[48];
    uint16_t ntrks;
    uint16_t division;
    uint32_t duration_ms;
    uint32_t bpm;
    uint8_t  ts_num;
    uint8_t  ts_den;
    uint16_t event_count;
    bool     truncated;
} smf_info_t;

typedef struct {
    uint32_t t_ms;
    uint8_t  type;   /* 1 = note on, 0 = note off */
    uint8_t  ch;
    uint8_t  note;
    uint8_t  vel;
} smf_note_ev_t;

esp_err_t smf_load(const char *path);
void smf_free(void);
const smf_info_t *smf_info(void);
int smf_event_count(void);
const smf_note_ev_t *smf_events(void);
uint8_t smf_channel_program(int ch);

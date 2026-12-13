#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/* The esp_midi sound engine only ever plays the first SMF track, so a
   multi-track (format 1) file has to be collapsed into one track before it is
   handed to esp_midi_sound_parse(). This helper exposes the file as a virtual
   format-0 stream that is produced by a k-way merge of all real tracks, so the
   caller can keep feeding 2-4 KB chunks and never needs the whole file in RAM. */

typedef struct smf_stream smf_stream_t;

esp_err_t smf_stream_open(const char *path, smf_stream_t **out);

/* > 0: bytes written to buf, 0: end of stream, < 0: error */
int smf_stream_read(smf_stream_t *s, uint8_t *buf, size_t cap);

/* milliseconds of music in the file, valid once the stream has been fully read */
uint32_t smf_stream_duration_ms(const smf_stream_t *s);
uint16_t smf_stream_division(const smf_stream_t *s);
uint16_t smf_stream_bpm(const smf_stream_t *s);

void smf_stream_close(smf_stream_t *s);

#pragma once

#include "esp_err.h"
#include "keypad.h"

esp_err_t ui_init(void);
void ui_handle_key(key_code_t code, char ch);
void ui_toast(const char *msg);

/* console hooks */
void ui_play_track(int idx);
void ui_next_skin(void);
void ui_next_page(void);
void ui_goto_player(void);
int ui_track_count(void);
const char *ui_track_name(int idx);
const char *ui_track_path(int idx);
int ui_current_track(void);

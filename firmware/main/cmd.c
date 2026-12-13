#include "cmd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio.h"
#include "bank.h"
#include "imu.h"
#include "board.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "driver/usb_serial_jtag.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "bank.h"
#include "player.h"
#include "synth.h"
#include "ui.h"
#include "ext_sf2.h"

static const char *TAG = "cmd";

static void drum_test(void)
{
    static const uint8_t notes[] = {36, 38, 42, 46, 45, 49, 51, 39};
    ESP_LOGI(TAG, "drum test on ch9");
    for (int i = 0; i < (int)sizeof(notes); i++) {
        synth_note_on(9, notes[i], 110);
        vTaskDelay(pdMS_TO_TICKS(280));
        synth_note_off(9, notes[i]);
        vTaskDelay(pdMS_TO_TICKS(60));
        ESP_LOGI(TAG, "drum %u -> voices=%d", (unsigned)notes[i], synth_active_voices());
    }
}

static void chord_test(void)
{
    static const uint8_t notes[] = {60, 64, 67, 72};
    ESP_LOGI(TAG, "chord test on ch0, program %u", (unsigned)synth_channel_program(0));
    for (int i = 0; i < (int)sizeof(notes); i++) {
        synth_note_on(0, notes[i], 100);
    }
    for (int i = 0; i < 40; i++) {
        vTaskDelay(pdMS_TO_TICKS(50));
        if (i == 20) {
            ESP_LOGI(TAG, "chord peak=%u voices=%d", (unsigned)audio_get_peak(),
                     synth_active_voices());
        }
    }
    for (int i = 0; i < (int)sizeof(notes); i++) {
        synth_note_off(0, notes[i]);
    }
}

static void info(void)
{
    uint32_t ll = 0, rr = 0;
    synth_lr_level(&ll, &rr);
    ESP_LOGI(TAG, "info: heap=%u voices=%d track=%d/%d bank=\"%s\" %uKB L/R %lu/%lu "
             "rev=%d echo=%d speed=%u mode=%u",
             (unsigned)esp_get_free_heap_size(), synth_active_voices(), ui_current_track() + 1,
             ui_track_count(), bank_name(), (unsigned)(bank_file_size() / 1024),
             (unsigned long)ll, (unsigned long)rr, (int)synth_fx_reverb_get(),
             (int)synth_fx_echo_get(), (unsigned)player_get_speed(),
             (unsigned)synth_mode_bits());
}

static void handle_line(char *line)
{
    while (*line == ' ') {
        line++;
    }
    if (!*line) {
        return;
    }
    switch (line[0]) {
    case 'l': {
        int n = ui_track_count();
        ESP_LOGI(TAG, "tracks: %d", n);
        for (int i = 0; i < n && i < 60; i++) {
            ESP_LOGI(TAG, "  #%02d %s", i, ui_track_name(i));
        }
        break;
    }
    case 'p': {
        int idx = atoi(line + 1);
        if (idx >= 0 && idx < ui_track_count()) {
            ESP_LOGI(TAG, "play #%d %s", idx, ui_track_path(idx));
            ui_goto_player();
            ui_play_track(idx);
        } else {
            ESP_LOGW(TAG, "bad index %d", idx);
        }
        break;
    }
    case 'n': {
        int idx = ui_current_track() + 1;
        if (idx >= ui_track_count()) {
            idx = 0;
        }
        ui_goto_player();
        ui_play_track(idx);
        break;
    }
    case 'b': {
        int idx = ui_current_track() - 1;
        if (idx < 0) {
            idx = ui_track_count() - 1;
        }
        ui_goto_player();
        ui_play_track(idx);
        break;
    }
    case 't':
        player_toggle_pause();
        ESP_LOGI(TAG, "pause toggled -> %d", (int)player_state());
        break;
    case 's':
        player_stop();
        ESP_LOGI(TAG, "stopped");
        break;
    case 'd':
        drum_test();
        break;
    case 'c':
        chord_test();
        break;
    case 'i':
        info();
        break;
    case '+':
        audio_set_volume((uint8_t)(audio_get_volume() < 95 ? audio_get_volume() + 5 : 100));
        ESP_LOGI(TAG, "volume=%u", audio_get_volume());
        break;
    case '-':
        audio_set_volume((uint8_t)(audio_get_volume() > 5 ? audio_get_volume() - 5 : 0));
        ESP_LOGI(TAG, "volume=%u", audio_get_volume());
        break;
    case 'e': {
        bool ok = synth_fx_echo(!synth_fx_echo_get());
        ESP_LOGI(TAG, "echo %d (ok=%d) heap=%u", (int)synth_fx_echo_get(), (int)ok,
                 (unsigned)esp_get_free_heap_size());
        break;
    }
    case 'v': {
        bool ok = synth_fx_reverb(!synth_fx_reverb_get());
        ESP_LOGI(TAG, "reverb %d (ok=%d) heap=%u", (int)synth_fx_reverb_get(), (int)ok,
                 (unsigned)esp_get_free_heap_size());
        break;
    }
    case 'x': {
        uint16_t v = player_get_speed() + 25;
        if (v > 200) {
            v = 50;
        }
        player_set_speed(v);
        ESP_LOGI(TAG, "speed=%u%%", (unsigned)player_get_speed());
        break;
    }
    case '1':
    case '2':
    case '3':
        synth_send_reset((uint8_t)(line[0] - '1'));
        ESP_LOGI(TAG, "reset sent: %c mode=%u", line[0], (unsigned)synth_mode_bits());
        break;
    case 'a':
        ESP_LOGI(TAG, "imu: %d mg, shakes=%u",
                 imu_last_mg(), (unsigned)imu_shake_count());
        break;
    case 'k':
        ui_next_skin();
        ESP_LOGI(TAG, "next skin");
        break;
    case 'g':
        ui_next_page();
        ESP_LOGI(TAG, "next page");
        break;
    case 'h': {   /* heap diagnostics */
        ESP_LOGI(TAG, "heap: free=%u big=%u bank=%d", (unsigned)esp_get_free_heap_size(),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                 (int)bank_ready());
        break;
    }
    case 'B': {   /* debug: list + try loading the cached external bank */
        ext_sf2_bank_t list[EXT_SF2_MAX_BANKS];
        int n = ext_sf2_cached(list, EXT_SF2_MAX_BANKS);
        ESP_LOGI(TAG, "ext banks cached=%d", n);
        for (int i = 0; i < n; i++) {
            ESP_LOGI(TAG, "  [%d] '%s' size=%u path=%s", i, list[i].name,
                     (unsigned)list[i].file_size, list[i].path);
        }
        if (n > 0) {
            esp_err_t e = ext_sf2_select(0);
            ESP_LOGI(TAG, "ext_sf2_select(0) -> %s active=%d name=%s",
                     esp_err_to_name(e), (int)ext_sf2_active(), ext_sf2_name());
        }
        break;
    }
    case 'r':
        ESP_LOGW(TAG, "reboot");
        vTaskDelay(pdMS_TO_TICKS(50));
        esp_restart();
        break;
    case 'y': {
        i2c_master_bus_handle_t bus = board_i2c_bus();
        ESP_LOGI(TAG, "i2c scan:");
        for (int a = 0x08; a < 0x78; a++) {
            i2c_master_dev_handle_t d;
            i2c_device_config_t dc = {
                .dev_addr_length = I2C_ADDR_BIT_LEN_7,
                .device_address = (uint16_t)a,
                .scl_speed_hz = 100000,
            };
            if (i2c_master_bus_add_device(bus, &dc, &d) == ESP_OK) {
                uint8_t reg = 0x00, val = 0;
                if (i2c_master_transmit_receive(d, &reg, 1, &val, 1, 50) == ESP_OK) {
                    ESP_LOGI(TAG, "  found 0x%02x (id=0x%02x)", a, val);
                }
                i2c_master_bus_rm_device(d);
            }
        }
        break;
    }
    default:
        ESP_LOGW(TAG, "unknown command '%c'", line[0]);
        break;
    }
}

static void cmd_task(void *arg)
{
    (void)arg;
    usb_serial_jtag_driver_config_t cfg = {
        .tx_buffer_size = 512,
        .rx_buffer_size = 512,
    };
    if (usb_serial_jtag_driver_install(&cfg) != ESP_OK) {
        ESP_LOGE(TAG, "usb_serial_jtag driver install failed");
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "console ready (USB Serial/JTAG): l p<n> n b t s d c i g=page k=skin "
             "e=echo v=reverb x=speed 1/2/3=GM/GS/XG reset h=heap r=reboot");

    char line[96];
    int len = 0;
    uint8_t ch;
    for (;;) {
        int n = usb_serial_jtag_read_bytes(&ch, 1, pdMS_TO_TICKS(100));
        if (n <= 0) {
            continue;
        }
        if (ch == '\r' || ch == '\n') {
            line[len] = 0;
            if (len > 0) {
                handle_line(line);
            }
            len = 0;
            continue;
        }
        if (len < (int)sizeof(line) - 1) {
            line[len++] = (char)ch;
        }
    }
}

void cmd_start(void)
{
    xTaskCreate(cmd_task, "cmd", 4096, NULL, 4, NULL);
}


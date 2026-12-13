#include <stdarg.h>
#include <stdio.h>

#include "audio.h"
#include "bank.h"
#include "board.h"
#include "cmd.h"
#include "ext_sf2.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_system.h"
#include "imu.h"
#include "keypad.h"
#include "nvs_flash.h"
#include "player.h"
#include "ui.h"

static const char *TAG = "app";

/* The prebuilt esp_midi archive (built from esp-adf-libs) still references the
 * legacy esp_log() entry point, which no longer exists in IDF 5.x. Its real
 * argument layout is not the printf one, so a printing shim crashes; keep a
 * harmless sink instead and rely on our own log lines. */
void esp_log(void)
{
}

static void on_key(key_code_t code, char ch)
{
    ui_handle_key(code, ch);
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    ESP_ERROR_CHECK(board_init());

    /* SD is optional: the player still works with the internal bank */
    if (board_sd_mount() == ESP_OK) {
        /* Scan for external SoundFonts exactly once, while nothing is
         * playing: a FATFS directory walk on the SD SPI bus must not race
         * the MIDI reader (the UI only ever reads this cached list). */
        ext_sf2_bank_t banks[EXT_SF2_MAX_BANKS];
        int n = ext_sf2_scan(banks, EXT_SF2_MAX_BANKS);
        ESP_LOGI(TAG, "external soundfonts on card: %d", n);
    } else {
        ESP_LOGW(TAG, "no SD card, library will be empty");
    }

    if (audio_init() != ESP_OK) {
        ESP_LOGE(TAG, "audio init failed");
    }

    if (bank_init() != ESP_OK) {
        ESP_LOGE(TAG, "sound bank missing - flash the soundfile partition");
    }

    player_init();
    keypad_init(on_key);
    ui_init();
    if (imu_init() == ESP_OK) {
        imu_start();
    }
    cmd_start();

    ESP_LOGI(TAG, "boot done, free heap=%u", (unsigned)esp_get_free_heap_size());
}

#include "board.h"

#include <string.h>
#include <stdlib.h>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "driver/sdspi_host.h"

static const char *TAG = "board";

/* ---- display orientation tuning ------------------------------------------
 * If the picture is mirrored / rotated / shifted on your unit, flip these.
 *   SWAP_XY 1 + MIRROR_X 1 + MIRROR_Y 0  -> landscape, ribbon on top
 *   other combos: toggle MIRROR_X / MIRROR_Y until text reads correctly.
 * GAP: ST7789 GRAM is 240x320, the 135x240 window sits at (52,40) in
 * portrait; after the XY swap the offsets swap as well -> (40,52).
 * ------------------------------------------------------------------------- */
#define LCD_SWAP_XY   1
#define LCD_MIRROR_X  1
#define LCD_MIRROR_Y  0
#define LCD_GAP_X     40
#define LCD_GAP_Y     52
#define LCD_SPI_HZ    (40 * 1000 * 1000)

#define LVGL_BUF_LINES 32
/* The glass on this module shows one to two rows more than the 135-row
 * ST7789 window M5 documents, and those rows hold power-on garbage: with the
 * UI filling all 135 rows the bottom edge showed a thin noisy strip. Render
 * only 133 rows and keep the rest painted black. */
#define LV_V_RES       133
#define GUARD_ROWS     8

static i2c_master_bus_handle_t s_i2c;
static esp_lcd_panel_handle_t s_panel;
static esp_lcd_panel_io_handle_t s_io;
static lv_display_t *s_disp;
static SemaphoreHandle_t s_lvgl_mutex;
static StaticSemaphore_t s_lvgl_mutex_buf;

static uint8_t s_draw_buf1[LCD_H_RES * LVGL_BUF_LINES * 2];
static uint8_t s_draw_buf2[LCD_H_RES * LVGL_BUF_LINES * 2];
static volatile uint32_t s_flush_done;
static volatile uint32_t s_flush_calls;
static volatile bool s_flush_busy;
static volatile uint32_t s_flush_start_ms;

static bool lcd_color_trans_done(esp_lcd_panel_io_handle_t io,
                                 esp_lcd_panel_io_event_data_t *edata, void *ctx)
{
    (void)io;
    (void)edata;
    (void)ctx;
    s_flush_done++;
    s_flush_busy = false;
    if (s_disp) {
        lv_display_flush_ready(s_disp);
    }
    return false;
}

/* paint three solid bars straight through the panel driver: if the glass stays
   black after this, the problem is wiring / backlight, not LVGL */
/* paint the rows just below the UI window black, so any gate line the glass
 * exposes outside the documented window can never show stale GRAM */
static void lcd_guard_band(void)
{
    static uint16_t row[LCD_H_RES];
    memset(row, 0, sizeof(row));
    int y0 = LV_V_RES - 1;
    for (int y = y0; y < y0 + GUARD_ROWS; y++) {
        esp_lcd_panel_draw_bitmap(s_panel, 0, y, LCD_H_RES, y + 1, row);
    }
    ESP_LOGI(TAG, "guard band: rows %d..%d black", y0, y0 + GUARD_ROWS - 1);
}

static esp_err_t lcd_selftest(void)
{
    static uint8_t strip[LCD_H_RES * 16 * 2];
    const uint16_t colors[3] = {0xF800, 0x07E0, 0x001F};  /* red, green, blue */

    for (int y = 0; y < LCD_V_RES; y += 16) {
        int h = (y + 16 <= LCD_V_RES) ? 16 : (LCD_V_RES - y);
        uint16_t c = colors[(y * 3) / LCD_V_RES];
        uint16_t be = (uint16_t)((c << 8) | (c >> 8));
        for (int i = 0; i < LCD_H_RES * h; i++) {
            strip[i * 2] = (uint8_t)(be >> 8);
            strip[i * 2 + 1] = (uint8_t)(be & 0xFF);
        }
        esp_err_t err = esp_lcd_panel_draw_bitmap(s_panel, 0, y, LCD_H_RES, y + h, strip);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "selftest draw y=%d failed: %s", y, esp_err_to_name(err));
            return err;
        }
    }
    ESP_LOGI(TAG, "lcd selftest drawn, trans_done=%u", (unsigned)s_flush_done);
    return ESP_OK;
}

static void lvgl_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    if (s_flush_calls < 3) {
        ESP_LOGW(TAG, "flush #%u area %d,%d..%d,%d", (unsigned)s_flush_calls,
                 (int)area->x1, (int)area->y1, (int)area->x2, (int)area->y2);
    }
    s_flush_calls++;
    /* the SPI panel driver queues this transfer and returns at once, so LVGL must
       NOT be told the buffer is free here: doing that let the renderer overwrite
       a buffer the DMA was still shifting out, which showed up as a torn band of
       garbage along the bottom edge. Release happens in lcd_color_trans_done. */
    s_flush_busy = true;
    s_flush_start_ms = (uint32_t)(esp_timer_get_time() / 1000);
    esp_err_t err = esp_lcd_panel_draw_bitmap(s_panel, area->x1, area->y1,
                                              area->x2 + 1, area->y2 + 1, px_map);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "draw_bitmap failed: %s", esp_err_to_name(err));
        s_flush_busy = false;
        if (disp) {
            lv_display_flush_ready(disp);
        }
    }
}

static uint32_t lvgl_tick_cb(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void lvgl_task(void *arg)
{
    (void)arg;
    uint32_t last_report = 0;
    for (;;) {
        board_lvgl_lock();
        uint32_t wait = lv_timer_handler();
        board_lvgl_unlock();

        uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
        /* safety net: if a transfer-done callback ever goes missing, do not let
           the renderer wedge forever - release LVGL after 120 ms */
        if (s_flush_busy && (now - s_flush_start_ms) > 120) {
            s_flush_busy = false;
            ESP_LOGW(TAG, "flush timeout, force release");
            if (s_disp) {
                lv_display_flush_ready(s_disp);
            }
        }
        if (now - last_report > 1500) {
            last_report = now;
            ESP_LOGI(TAG, "lvgl: flush_calls=%u trans_done=%u",
                     (unsigned)s_flush_calls, (unsigned)s_flush_done);
        }

        if (wait > 20) {
            wait = 20;
        }
        if (wait < 2) {
            wait = 2;
        }
        vTaskDelay(pdMS_TO_TICKS(wait));
    }
}

static esp_err_t i2c_init(void)
{
    i2c_master_bus_config_t cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = PIN_I2C_SDA,
        .scl_io_num = PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    return i2c_new_master_bus(&cfg, &s_i2c);
}

static esp_err_t backlight_init(void)
{
    /* first park the pin as a plain GPIO at full brightness: this proves the
       panel is lit even if the LEDC path is misconfigured */
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << PIN_LCD_BL,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&io), TAG, "bl gpio");
    gpio_set_level(PIN_LCD_BL, 1);
    ESP_LOGI(TAG, "backlight pin %d driven high", PIN_LCD_BL);

    ledc_timer_config_t tcfg = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .timer_num = LEDC_TIMER_0,
        .duty_resolution = LEDC_TIMER_10_BIT,
        /* M5GFX drives this backlight at 256 Hz: the LCD's LED driver cannot
           follow fast PWM, dimming gets unreliable somewhere above a few kHz */
        .freq_hz = 256,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_RETURN_ON_ERROR(ledc_timer_config(&tcfg), TAG, "ledc timer");

    ledc_channel_config_t ccfg = {
        .gpio_num = PIN_LCD_BL,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_7,
        .timer_sel = LEDC_TIMER_0,
        .duty = 1023,
        .hpoint = 0,
    };
    return ledc_channel_config(&ccfg);
}

static esp_err_t lcd_init(void)
{
    spi_bus_config_t bus_cfg = {
        .mosi_io_num = PIN_LCD_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = PIN_LCD_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_H_RES * 64 * 2,
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(SPI2_HOST, &bus_cfg, SPI_DMA_CH_AUTO), TAG, "spi bus");

    esp_lcd_panel_io_spi_config_t io_cfg = {
        .dc_gpio_num = PIN_LCD_DC,
        .cs_gpio_num = PIN_LCD_CS,
        .pclk_hz = LCD_SPI_HZ,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .spi_mode = 0,
        .trans_queue_depth = 10,
        .on_color_trans_done = lcd_color_trans_done,
        .user_ctx = NULL,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI2_HOST, &io_cfg, &s_io),
                        TAG, "panel io");

    esp_lcd_panel_dev_config_t dev_cfg = {
        .reset_gpio_num = PIN_LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .data_endian = LCD_RGB_DATA_ENDIAN_LITTLE,
        .bits_per_pixel = 16,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_st7789(s_io, &dev_cfg, &s_panel), TAG, "panel");

    esp_lcd_panel_reset(s_panel);
    esp_lcd_panel_init(s_panel);
    esp_lcd_panel_invert_color(s_panel, true);
    esp_lcd_panel_set_gap(s_panel, LCD_GAP_X, LCD_GAP_Y);
    esp_lcd_panel_swap_xy(s_panel, LCD_SWAP_XY);
    esp_lcd_panel_mirror(s_panel, LCD_MIRROR_X, LCD_MIRROR_Y);
    esp_lcd_panel_disp_on_off(s_panel, true);
    ESP_LOGI(TAG, "lcd init done: %dx%d (ui %d) swap=%d mirror=%d,%d gap=%d,%d",
             LCD_H_RES, LCD_V_RES, LV_V_RES, LCD_SWAP_XY, LCD_MIRROR_X, LCD_MIRROR_Y,
             LCD_GAP_X, LCD_GAP_Y);
    lcd_selftest();
    lcd_guard_band();
    return ESP_OK;
}

esp_err_t board_lvgl_init(void)
{
    lv_init();
    lv_tick_set_cb(lvgl_tick_cb);

    s_disp = lv_display_create(LCD_H_RES, LV_V_RES);
    ESP_RETURN_ON_FALSE(s_disp, ESP_FAIL, TAG, "lv display");
    lv_display_set_color_format(s_disp, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(s_disp, s_draw_buf1, s_draw_buf2, sizeof(s_draw_buf1),
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(s_disp, lvgl_flush_cb);

    /* the trans-done callback is already installed through io_cfg; a second
       registration here would just overwrite it and log a warning */
    xTaskCreatePinnedToCore(lvgl_task, "lvgl", 6144, NULL, 3, NULL, 0);
    return ESP_OK;
}

esp_err_t board_init(void)
{
    s_lvgl_mutex = xSemaphoreCreateRecursiveMutexStatic(&s_lvgl_mutex_buf);

    ESP_RETURN_ON_ERROR(i2c_init(), TAG, "i2c");
    ESP_RETURN_ON_ERROR(backlight_init(), TAG, "backlight");
    ESP_RETURN_ON_ERROR(lcd_init(), TAG, "lcd");
    ESP_RETURN_ON_ERROR(board_lvgl_init(), TAG, "lvgl");

    board_backlight_set(100);
    ESP_LOGI(TAG, "board ready");
    return ESP_OK;
}

i2c_master_bus_handle_t board_i2c_bus(void)
{
    return s_i2c;
}

esp_lcd_panel_handle_t board_lcd_panel(void)
{
    return s_panel;
}

void board_lvgl_lock(void)
{
    if (s_lvgl_mutex) {
        xSemaphoreTakeRecursive(s_lvgl_mutex, portMAX_DELAY);
    }
}

void board_lvgl_unlock(void)
{
    if (s_lvgl_mutex) {
        xSemaphoreGiveRecursive(s_lvgl_mutex);
    }
}

void board_backlight_set(uint8_t percent)
{
    if (percent > 100) {
        percent = 100;
    }
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_7, (1023 * percent) / 100);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_7);
}

void board_rgb(uint8_t r, uint8_t g, uint8_t b)
{
    (void)r;
    (void)g;
    (void)b;
}

/* ---- SD bring-up probe ---------------------------------------------------
 * The card answers the driver's very first command (CMD52 IO reset) with
 * R1=0x09 (idle + CRC error), which sdmmc treats as fatal. Two candidate
 * causes: the card has not seen its 74 power-up clocks yet, or it validates
 * CRC on every command. So: clock it, wait, reset it with CMD0 and switch
 * command CRC checking off with CMD59 before the driver takes over. Every
 * response is logged so the card's real behaviour is visible.
 * ------------------------------------------------------------------------ */
static uint8_t crc7(const uint8_t frame[5])
{
    uint8_t crc = 0;
    for (int i = 0; i < 5; i++) {
        uint8_t d = frame[i];
        for (int b = 0; b < 8; b++) {
            crc <<= 1;
            if ((crc & 0x80) != (d & 0x80)) {
                crc ^= 0x09;
            }
            d <<= 1;
        }
    }
    return (uint8_t)((crc << 1) | 1);
}

/* returns R1, or 0xFF when the card never pulled the line low */
static uint8_t sd_cmd_raw(spi_device_handle_t dev, uint8_t idx, uint32_t arg,
                          uint8_t *body, int body_len)
{
    uint8_t frame[5] = { (uint8_t)(0x40 | idx), (uint8_t)(arg >> 24), (uint8_t)(arg >> 16),
                         (uint8_t)(arg >> 8), (uint8_t)arg };
    uint8_t tx[5 + 1 + 8];
    uint8_t rx[5 + 1 + 8];
    tx[0] = frame[0]; tx[1] = frame[1]; tx[2] = frame[2]; tx[3] = frame[3]; tx[4] = frame[4];
    tx[5] = crc7(frame);
    memset(&tx[6], 0xFF, 8);

    gpio_set_level(PIN_SD_CS, 0);
    spi_transaction_t t = { .length = sizeof(tx) * 8, .tx_buffer = tx, .rx_buffer = rx };
    esp_err_t err = spi_device_polling_transmit(dev, &t);

    uint8_t r1 = 0xFF;
    int r1_pos = 6;
    if (err == ESP_OK) {
        for (int i = 6; i < (int)sizeof(rx); i++) {
            if ((rx[i] & 0x80) == 0) {
                r1 = rx[i];
                r1_pos = i;
                break;
            }
        }
    }

    if (err == ESP_OK && body && body_len > 0) {
        int have = (int)sizeof(rx) - r1_pos - 1;
        int n = body_len < have ? body_len : have;
        if (n > 0) {
            memcpy(body, &rx[r1_pos + 1], n);
        }
        if (n < body_len) {
            memset(body + n, 0xFF, body_len - n);
        }
    }
    gpio_set_level(PIN_SD_CS, 1);
    /* one extra byte with CS high: the card needs 8 clocks to release DO */
    uint8_t dummy = 0xFF;
    spi_transaction_t td = { .length = 8, .tx_buffer = &dummy, .rx_buffer = NULL };
    spi_device_polling_transmit(dev, &td);
    return r1;
}

static void sd_preinit(void)
{
    gpio_config_t cs = {
        .pin_bit_mask = 1ULL << PIN_SD_CS,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&cs);
    gpio_set_level(PIN_SD_CS, 1);

    spi_device_interface_config_t dcfg = {
        .clock_speed_hz = 400 * 1000,
        .mode = 0,
        .spics_io_num = -1,   /* CS is driven by hand in sd_cmd_raw() */
        .queue_size = 1,
    };
    spi_device_handle_t dev = NULL;
    esp_err_t err = spi_bus_add_device(SPI3_HOST, &dcfg, &dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "sd probe: add device failed (%s)", esp_err_to_name(err));
        return;
    }

    /* 74+ clocks with CS high, then give the card a moment to finish power-up */
    uint8_t ones[10];
    memset(ones, 0xFF, sizeof(ones));
    spi_transaction_t t = { .length = sizeof(ones) * 8, .tx_buffer = ones, .rx_buffer = NULL };
    spi_device_polling_transmit(dev, &t);
    vTaskDelay(pdMS_TO_TICKS(20));

    uint8_t body[8];
    uint8_t r1 = sd_cmd_raw(dev, 0, 0, NULL, 0);
    ESP_LOGW(TAG, "sd probe: CMD0 -> 0x%02x", r1);

    r1 = sd_cmd_raw(dev, 8, 0x1AA, body, 4);
    ESP_LOGW(TAG, "sd probe: CMD8 -> 0x%02x echo=%02x %02x %02x %02x", r1,
             body[0], body[1], body[2], body[3]);

    r1 = sd_cmd_raw(dev, 59, 0, NULL, 0);
    ESP_LOGW(TAG, "sd probe: CMD59(crc off) -> 0x%02x", r1);

    r1 = sd_cmd_raw(dev, 58, 0, body, 4);
    ESP_LOGW(TAG, "sd probe: CMD58 -> 0x%02x ocr=%02x %02x %02x %02x", r1,
             body[0], body[1], body[2], body[3]);

    spi_bus_remove_device(dev);
}

esp_err_t board_sd_mount(void)
{
    esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        .max_files = 8,
        .allocation_unit_size = 16 * 1024,
    };

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI3_HOST;
    /* the card only answers reliably at low clock on this slot: at 24 MHz the
       CSD read comes back malformed (0x108 = invalid response) */
    host.max_freq_khz = 4000;

    sdspi_device_config_t slot_cfg = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_cfg.host_id = SPI3_HOST;
    slot_cfg.gpio_cs = PIN_SD_CS;

    spi_bus_config_t bus_cfg = {
        .mosi_io_num = PIN_SD_MOSI,
        .miso_io_num = PIN_SD_MISO,
        .sclk_io_num = PIN_SD_CLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 16384,
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(SPI3_HOST, &bus_cfg, SPI_DMA_CH_AUTO), TAG, "sd bus");

    sd_preinit();

    sdmmc_card_t *card = NULL;
    esp_err_t err = esp_vfs_fat_sdspi_mount("/sdcard", &host, &slot_cfg, &mount_cfg, &card);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SD mount failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "SD mounted: %s %uMB", card->cid.name, (unsigned)(card->csd.capacity / 2048));
    return ESP_OK;
}

const char *board_sd_root(void)
{
    return "/sdcard";
}

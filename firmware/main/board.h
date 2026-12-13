#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "driver/i2c_master.h"
#include "esp_lcd_types.h"
#include "lvgl.h"
#include "sdmmc_cmd.h"

/* ------------------------------------------------------------------ */
/*  Cardputer-ADV hardware map (from M5Stack schematic + M5GFX spec)   */
/* ------------------------------------------------------------------ */
#define PIN_I2C_SDA     8
#define PIN_I2C_SCL     9

#define PIN_LCD_MOSI    35
#define PIN_LCD_SCLK    36
#define PIN_LCD_CS      37
#define PIN_LCD_DC      34
#define PIN_LCD_RST     33
#define PIN_LCD_BL      38

#define PIN_SD_CS       12
#define PIN_SD_MOSI     14
#define PIN_SD_MISO     39
#define PIN_SD_CLK      40

#define PIN_I2S_BCLK    41
#define PIN_I2S_LRCK    43
#define PIN_I2S_DOUT    42
#define PIN_I2S_DIN     46

#define PIN_KBD_INT     11
#define PIN_RGB_LED     21

#define LCD_H_RES       240
#define LCD_V_RES       135

esp_err_t board_init(void);

i2c_master_bus_handle_t board_i2c_bus(void);
esp_lcd_panel_handle_t board_lcd_panel(void);

/* LVGL display bring-up (flush callback + tick) */
esp_err_t board_lvgl_init(void);
void board_lvgl_lock(void);
void board_lvgl_unlock(void);

void board_backlight_set(uint8_t percent);
void board_rgb(uint8_t r, uint8_t g, uint8_t b);

/* Initialize and mount the SD card (FATFS) locally at /sdcard. */
esp_err_t board_sd_mount(void);
const char *board_sd_root(void);

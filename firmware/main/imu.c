#include "imu.h"

#include <math.h>
#include <string.h>

#include "board.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "imu";

#define BMI_ADDR      0x69
#define BMI_CHIP_ID   0x24

/* registers */
#define R_CHIP_ID     0x00
#define R_INTERNAL    0x21
#define R_ACC_X       0x0C
#define R_ACC_CONF    0x40
#define R_ACC_RANGE   0x41
#define R_INIT_CTRL   0x59
#define R_INIT_ADDR_0 0x5B
#define R_INIT_ADDR_1 0x5C
#define R_INIT_DATA   0x5E
#define R_PWR_CONF    0x7C
#define R_PWR_CTRL    0x7D
#define R_CMD         0x7E

/* the 8 KiB BMI270 configuration blob, embedded by CMake */
extern const uint8_t bmi270_cfg_start[] asm("_binary_bmi270_config_bin_start");
extern const uint8_t bmi270_cfg_end[] asm("_binary_bmi270_config_bin_end");

static i2c_master_dev_handle_t s_dev;
static volatile uint32_t s_shake;
static volatile int s_mg;
static volatile bool s_on = true;

static esp_err_t reg_w(uint8_t reg, const uint8_t *buf, size_t n)
{
    uint8_t tmp[34];
    if (n > sizeof(tmp) - 1) {
        return ESP_ERR_INVALID_SIZE;
    }
    tmp[0] = reg;
    memcpy(tmp + 1, buf, n);
    return i2c_master_transmit(s_dev, tmp, n + 1, 100);
}

static esp_err_t reg_w1(uint8_t reg, uint8_t v)
{
    return reg_w(reg, &v, 1);
}

static esp_err_t reg_r(uint8_t reg, uint8_t *buf, size_t n)
{
    return i2c_master_transmit_receive(s_dev, &reg, 1, buf, n, 100);
}

static esp_err_t upload_config(void)
{
    const uint8_t *cfg = bmi270_cfg_start;
    size_t len = (size_t)(bmi270_cfg_end - bmi270_cfg_start);
    uint8_t v = 0;
    esp_err_t err = reg_w1(R_INIT_CTRL, 0);
    if (err != ESP_OK) {
        return err;
    }
    for (size_t off = 0; off < len; off += 32) {
        /* INIT_ADDR holds the address in 16-bit WORDS (bosch: index/2) */
        uint32_t word = (uint32_t)(off / 2);
        uint8_t a0 = (uint8_t)(word & 0x0F);
        uint8_t a1 = (uint8_t)((word >> 4) & 0xFF);
        reg_w1(R_INIT_ADDR_0, a0);
        reg_w1(R_INIT_ADDR_1, a1);
        err = reg_w(R_INIT_DATA, cfg + off, 32);
        if (err != ESP_OK) {
            return err;
        }
    }
    reg_w1(R_INIT_CTRL, 1);
    vTaskDelay(pdMS_TO_TICKS(30));
    uint8_t status = 0;
    for (int i = 0; i < 10; i++) {
        if (reg_r(R_INTERNAL, &status, 1) == ESP_OK && (status & 0x01)) {
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_LOGW(TAG, "init status 0x%02x", status);
    return ESP_FAIL;
}

esp_err_t imu_init(void)
{
    i2c_device_config_t dc = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = BMI_ADDR,
        .scl_speed_hz = 400000,
    };
    if (i2c_master_bus_add_device(board_i2c_bus(), &dc, &s_dev) != ESP_OK) {
        return ESP_FAIL;
    }
    uint8_t id = 0;
    if (reg_r(R_CHIP_ID, &id, 1) != ESP_OK || id != BMI_CHIP_ID) {
        ESP_LOGW(TAG, "no BMI270 (id=0x%02x)", id);
        return ESP_ERR_NOT_FOUND;
    }
    reg_w1(R_CMD, 0xB6);            /* soft reset */
    vTaskDelay(pdMS_TO_TICKS(10));

    /* must leave advanced power save BEFORE the config upload, otherwise the
       init engine answers INTERNAL_STATUS = 0x02 (init error) */
    reg_w1(R_PWR_CONF, 0x00);
    vTaskDelay(pdMS_TO_TICKS(5));

    if (upload_config() != ESP_OK) {
        ESP_LOGW(TAG, "config upload failed");
        return ESP_FAIL;
    }

    reg_w1(R_PWR_CONF, 0x00);       /* leave advanced power save */
    reg_w1(R_ACC_CONF, 0xA8);       /* 100 Hz, normal averaging */
    reg_w1(R_ACC_RANGE, 0x01);      /* +-4 g */
    vTaskDelay(pdMS_TO_TICKS(5));
    reg_w1(R_PWR_CTRL, 0x04);       /* accelerometer on */
    vTaskDelay(pdMS_TO_TICKS(60));

    ESP_LOGI(TAG, "BMI270 ready (shake to switch skin)");
    return ESP_OK;
}

void imu_enable(bool on)
{
    s_on = on;
}

uint32_t imu_shake_count(void)
{
    return s_shake;
}

int imu_last_mg(void)
{
    return s_mg;
}

/* --- shake detection: two impulses >0.7 g inside 900 ms ----------------- */
#define IMP_MS      900
#define IMP_GAP_MS  110
#define COOL_MS     900
#define TRIP_MG     700

static void imu_task(void *arg)
{
    (void)arg;
    int64_t t_first = 0;
    int64_t t_last = 0;
    int64_t t_cool = 0;
    int hits = 0;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(20));   /* 50 Hz sampling */
        if (!s_on) {
            hits = 0;
            continue;
        }
        uint8_t raw[6];
        if (reg_r(R_ACC_X, raw, sizeof(raw)) != ESP_OK) {
            continue;
        }
        int16_t x = (int16_t)((raw[1] << 8) | raw[0]);
        int16_t y = (int16_t)((raw[3] << 8) | raw[2]);
        int16_t z = (int16_t)((raw[5] << 8) | raw[4]);
        /* +-4 g full scale: 32768 / 4000 mg */
        int mg = (int)(sqrtf((float)x * x + (float)y * y + (float)z * z)
                       * 1000.0f / 8192.0f);
        s_mg = mg;

        int64_t now = esp_log_timestamp();
        int dev = mg - 1000;
        if (dev < 0) {
            dev = -dev;
        }
        if (dev > TRIP_MG && now - t_last > IMP_GAP_MS) {
            t_last = now;
            if (hits == 0) {
                t_first = now;
                hits = 1;
            } else if (now - t_first < IMP_MS) {
                hits = 0;
                if (now > t_cool + COOL_MS) {
                    t_cool = now;
                    s_shake++;
                }
            } else {
                t_first = now;   /* too slow, restart the pair */
                hits = 1;
            }
        }
    }
}

void imu_start(void)
{
    xTaskCreatePinnedToCore(imu_task, "imu", 3584, NULL, 3, NULL, 1);
}

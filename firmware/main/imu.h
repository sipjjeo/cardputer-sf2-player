#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/* BMI270 on the Cardputer-ADV (I2C 0x69, CHIP_ID 0x24). */
esp_err_t imu_init(void);
void imu_start(void);

/* non-zero once per detected "shake twice" gesture; the UI polls it */
uint32_t imu_shake_count(void);

/* last magnitude in mg (1 g = 1000) - handy for serial debugging */
int imu_last_mg(void);

/* suspend the detector while the board sits on a desk / during boot */
void imu_enable(bool on);

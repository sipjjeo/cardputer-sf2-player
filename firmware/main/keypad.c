#include "keypad.h"

#include <string.h>

#include "board.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "keypad";

#define TCA_ADDR        0x34
#define TCA_REG_CFG     0x01
#define TCA_REG_INT     0x02
#define TCA_REG_KLEC    0x03
#define TCA_REG_KEY_A   0x04
#define TCA_REG_KP1     0x1D
#define TCA_REG_KP2     0x1E
#define TCA_REG_KP3     0x1F

static i2c_master_dev_handle_t s_dev;
static key_cb_t s_cb;
static bool s_fn;
static bool s_shift;

/* Cardputer ADV keyboard grid, identical to M5Stack's official _key_value_map:
 *   row0 : ` 1 2 3 4 5 6 7 8 9 0 - =  BKSP
 *   row1 : TAB q w e r t y u i o p [ ] \
 *   row2 : FN SHIFT a s d f g h j k l ; ' ENTER
 *   row3 : CTRL OPT ALT z x c v b n m , . / SPACE
 * (the previous table was shifted by one column on rows 2/3 and had no BKSP)
 */
static const char s_map[4][14] = {
    {'`', '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', 0},
    {0,   'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', '\\'},
    {0,   0,   'a', 's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', 0},
    {0,   0,   0,   'z', 'x', 'c', 'v', 'b', 'n', 'm', ',', '.', '/',  ' '},
};

/* Fn layer: 0 = nothing, 1..12 = F1..F12, 20 = ESC, 21 = DEL */
static const uint8_t s_fn_map[4][14] = {
    {20, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 21},
    {0,  0, 0, 0, 0, 0, 0, 0, 0, 0, 0,  0,  0,  0},
    {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,  0,  0,  0},
    {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,  0,  0,  0},
};


static esp_err_t reg_read(uint8_t reg, uint8_t *val)
{
    return i2c_master_transmit_receive(s_dev, &reg, 1, val, 1, 100);
}

static esp_err_t reg_write(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = {reg, val};
    return i2c_master_transmit(s_dev, buf, sizeof(buf), 100);
}

static void emit(key_code_t code, char ch)
{
    if (s_cb) {
        s_cb(code, ch);
    }
}

static void handle_event(uint8_t ev)
{
    bool pressed = (ev & 0x80) != 0;
    uint8_t code = ev & 0x7F;
    if (code == 0) {
        return;
    }
    code--;

    uint8_t row_raw = code / 10;
    uint8_t col_raw = code % 10;
    if (row_raw > 6 || col_raw > 7) {
        return;
    }

    /* TCA8418 7x8 matrix -> Cardputer 4x14 grid */
    uint8_t col = row_raw * 2 + (col_raw > 3 ? 1 : 0);
    uint8_t row = (col_raw + 4) % 4;

    /* Fn / Shift are stateful modifiers */
    if (row == 2 && col == 0) {
        s_fn = pressed;
        return;
    }
    if (row == 2 && col == 1) {
        s_shift = pressed;
        return;
    }
    if (!pressed) {
        return;
    }

    if (s_fn) {
        switch (s_fn_map[row][col]) {
        case 20:
            emit(KEY_ESC, 0);
            return;
        case 21:
            emit(KEY_BACKSPACE, 0);
            return;
        case 1: case 2: case 3: case 4: case 5: case 6:
        case 7: case 8: case 9: case 10: case 11: case 12:
            emit(KEY_NONE, (char)('F'));   /* F1..F12: not used yet */
            return;
        default:
            break;
        }
        /* v0.8: Fn + ; , . / -> skin / page shortcuts.
         * (Bare presses of these keys now emit arrows; see below.) */
        if (row == 2 && col == 11) {   /* Fn + ;  -> next skin */
            emit(KEY_FN_UP, 0);
            return;
        }
        if (row == 3 && col == 11) {   /* Fn + .  -> prev skin */
            emit(KEY_FN_DOWN, 0);
            return;
        }
        if (row == 3 && col == 10) {   /* Fn + ,  -> prev page */
            emit(KEY_FN_LEFT, 0);
            return;
        }
        if (row == 3 && col == 12) {   /* Fn + /  -> next page */
            emit(KEY_FN_RIGHT, 0);
            return;
        }
    }

    /* v0.8: bare ; , . / are the arrow keys (no Fn needed).
     * Only reached when Fn is not held (the s_fn branch above returns). */
    if (row == 2 && col == 11) {   /* ; */
        emit(KEY_UP, 0);
        return;
    }
    if (row == 3 && col == 10) {   /* , */
        emit(KEY_LEFT, 0);
        return;
    }
    if (row == 3 && col == 11) {   /* . */
        emit(KEY_DOWN, 0);
        return;
    }
    if (row == 3 && col == 12) {   /* / */
        emit(KEY_RIGHT, 0);
        return;
    }

    if (row == 0 && col == 13) {
        emit(KEY_BACKSPACE, 0);
        return;
    }
    if (row == 1 && col == 0) {
        emit(KEY_TAB, 0);
        return;
    }
    if (row == 2 && col == 13) {
        emit(KEY_ENTER, 0);
        return;
    }
    if (row == 3 && col == 13) {
        emit(KEY_SPACE, 0);
        return;
    }

    char ch = s_map[row][col];
    if (ch == 0) {
        return;
    }
    if (ch == '-') {
        emit(KEY_MINUS, 0);
    } else if (ch == '=') {
        emit(KEY_PLUS, 0);
    } else if (ch >= 'a' && ch <= 'z' && s_shift) {
        emit(KEY_CHAR, (char)(ch - 'a' + 'A'));
    } else {
        emit(KEY_CHAR, ch);
    }
}

static void keypad_task(void *arg)
{
    (void)arg;
    for (;;) {
        uint8_t st = 0;
        if (reg_read(TCA_REG_INT, &st) == ESP_OK && (st & 0x01)) {
            uint8_t klec = 0;
            reg_read(TCA_REG_KLEC, &klec);
            int n = klec & 0x0F;
            for (int i = 0; i < n; i++) {
                uint8_t ev = 0;
                if (reg_read(TCA_REG_KEY_A, &ev) != ESP_OK) {
                    break;
                }
                handle_event(ev);
            }
            reg_write(TCA_REG_INT, 0x01);
        }
        vTaskDelay(pdMS_TO_TICKS(8));
    }
}

esp_err_t keypad_init(key_cb_t cb)
{
    s_cb = cb;

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = TCA_ADDR,
        .scl_speed_hz = 400000,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(board_i2c_bus(), &dev_cfg, &s_dev), TAG, "add dev");

    uint8_t id = 0;
    if (reg_read(0x00, &id) != ESP_OK) {
        ESP_LOGW(TAG, "TCA8418 not responding, keyboard disabled");
        return ESP_OK;
    }

    reg_write(TCA_REG_KP1, 0x7F);  /* 7 rows */
    reg_write(TCA_REG_KP2, 0xFF);  /* 8 columns */
    reg_write(TCA_REG_KP3, 0x00);
    reg_write(TCA_REG_CFG, 0x03);  /* key events + gpio interrupts */
    reg_write(TCA_REG_INT, 0x03);

    xTaskCreatePinnedToCore(keypad_task, "keypad", 3072, NULL, 4, NULL, 1);
    ESP_LOGI(TAG, "keypad ready");
    return ESP_OK;
}

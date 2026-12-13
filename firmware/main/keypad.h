#pragma once

#include <stdint.h>
#include "esp_err.h"

typedef enum {
    KEY_NONE = 0,
    KEY_UP,
    KEY_DOWN,
    KEY_LEFT,
    KEY_RIGHT,
    KEY_ENTER,
    KEY_ESC,
    KEY_SPACE,
    KEY_TAB,
    KEY_BACKSPACE,
    KEY_PLUS,
    KEY_MINUS,
    KEY_CHAR,
    /* Fn + arrow combos (v0.8): skin / page shortcuts.
     * The plain arrows above are produced by bare ; , . / presses. */
    KEY_FN_UP,      /* Fn + ;  -> next skin */
    KEY_FN_DOWN,    /* Fn + .  -> prev skin */
    KEY_FN_LEFT,    /* Fn + ,  -> prev page */
    KEY_FN_RIGHT,   /* Fn + /  -> next page */
} key_code_t;

typedef void (*key_cb_t)(key_code_t code, char ch);

esp_err_t keypad_init(key_cb_t cb);

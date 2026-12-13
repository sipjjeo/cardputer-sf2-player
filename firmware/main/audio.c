#include "audio.h"

#include <string.h>

#include "board.h"
#include "esp_check.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_log.h"
#include "esp_system.h"
#include "driver/i2s_std.h"

static const char *TAG = "audio";

static i2s_chan_handle_t s_tx;
static esp_codec_dev_handle_t s_codec;

static volatile uint32_t s_frames;
static volatile uint8_t s_peak;
static int8_t s_scope[AUDIO_SCOPE_POINTS];
static uint8_t s_volume = 75;

esp_err_t audio_init(void)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    /* More DMA descriptors than the default: the mixer task can be preempted
     * by the higher-priority midi task while a MIDI file is being parsed or a
     * track is switched. A deeper TX queue absorbs those stalls instead of
     * letting the DMA run dry, which in IDF 5.4 can race the TX callback's
     * queue wake-up and panic the core. 12 x 256 frames ~= 70 ms of audio. */
    chan_cfg.dma_desc_num = 12;
    chan_cfg.dma_frame_num = 256;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_tx, NULL), TAG, "i2s channel");

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = PIN_I2S_BCLK,
            .ws = PIN_I2S_LRCK,
            .dout = PIN_I2S_DOUT,
            .din = I2S_GPIO_UNUSED,
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx, &std_cfg), TAG, "i2s std");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_tx), TAG, "i2s enable");

    audio_codec_i2s_cfg_t i2s_cfg = {
        .port = I2S_NUM_0,
        .rx_handle = NULL,
        .tx_handle = s_tx,
    };
    const audio_codec_data_if_t *data_if = audio_codec_new_i2s_data(&i2s_cfg);
    ESP_RETURN_ON_FALSE(data_if, ESP_FAIL, TAG, "i2s data if");

    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = I2C_NUM_0,
        .addr = ES8311_CODEC_DEFAULT_ADDR,
        .bus_handle = board_i2c_bus(),
        .clock_speed_hz = 400000,
    };
    const audio_codec_ctrl_if_t *ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    ESP_RETURN_ON_FALSE(ctrl_if, ESP_FAIL, TAG, "i2c ctrl if");

    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();
    ESP_RETURN_ON_FALSE(gpio_if, ESP_FAIL, TAG, "gpio if");

    es8311_codec_cfg_t es_cfg = {
        .ctrl_if = ctrl_if,
        .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin = -1,
        .pa_reverted = false,
        .master_mode = false,
        .use_mclk = false,      /* Cardputer-ADV has no MCLK net: ES8311 derives it from SCLK */
        .digital_mic = false,
        .invert_mclk = false,
        .invert_sclk = false,
        .no_dac_ref = false,
        .mclk_div = 256,
    };
    const audio_codec_if_t *codec_if = es8311_codec_new(&es_cfg);
    ESP_RETURN_ON_FALSE(codec_if, ESP_FAIL, TAG, "es8311");

    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = codec_if,
        .data_if = data_if,
    };
    s_codec = esp_codec_dev_new(&dev_cfg);
    ESP_RETURN_ON_FALSE(s_codec, ESP_FAIL, TAG, "codec dev");

    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = 16,
        .channel = AUDIO_CHANNELS,
        .channel_mask = 0,
        .sample_rate = AUDIO_SAMPLE_RATE,
        .mclk_multiple = 256,
    };
    int ret = esp_codec_dev_open(s_codec, &fs);
    if (ret != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "codec open failed: %d", ret);
        return ESP_FAIL;
    }
    audio_set_volume(s_volume);

    ESP_LOGI(TAG, "audio ready: %d Hz / 16 bit / %d ch, heap=%u", AUDIO_SAMPLE_RATE,
             AUDIO_CHANNELS, (unsigned)esp_get_free_heap_size());
    return ESP_OK;
}

esp_err_t audio_write(const void *data, size_t bytes)
{
    if (!s_codec) {
        return ESP_FAIL;
    }
    int ret = esp_codec_dev_write(s_codec, (void *)data, (int)bytes);
    if (ret != ESP_CODEC_DEV_OK) {
        return ESP_FAIL;
    }
    s_frames += (uint32_t)(bytes / AUDIO_BYTES_PER_FRAME);
    return ESP_OK;
}

void audio_set_volume(uint8_t percent)
{
    if (percent > 100) {
        percent = 100;
    }
    s_volume = percent;
    if (s_codec) {
        esp_codec_dev_set_out_vol(s_codec, percent);
    }
}

uint8_t audio_get_volume(void)
{
    return s_volume;
}

uint32_t audio_frames_played(void)
{
    return s_frames;
}

void audio_clock_reset(void)
{
    s_frames = 0;
}

void audio_get_scope(int8_t *out, int points)
{
    if (points > AUDIO_SCOPE_POINTS) {
        points = AUDIO_SCOPE_POINTS;
    }
    memcpy(out, s_scope, points);
}

uint8_t audio_get_peak(void)
{
    return s_peak;
}

/* Called from the synth task with a freshly rendered block. */
void audio_analyze_block(const uint8_t *buf, uint32_t size)
{
    const int16_t *pcm = (const int16_t *)buf;
    uint32_t frames = size / AUDIO_BYTES_PER_FRAME;
    if (frames == 0) {
        return;
    }

    int16_t peak = 0;
    for (uint32_t i = 0; i < frames; i++) {
        int16_t s = pcm[i * AUDIO_CHANNELS];
        int16_t a = s < 0 ? (int16_t)-s : s;
        if (a > peak) {
            peak = a;
        }
    }
    s_peak = (uint8_t)(peak >> 8);

    uint32_t step = frames / AUDIO_SCOPE_POINTS;
    if (step == 0) {
        step = 1;
    }
    int w = 0;
    for (uint32_t i = 0; i < frames && w < AUDIO_SCOPE_POINTS; i += step) {
        s_scope[w++] = (int8_t)(pcm[i * AUDIO_CHANNELS] >> 8);
    }
}

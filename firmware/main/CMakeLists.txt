idf_component_register(
    SRCS
        "app_main.c"
        "board.c"
        "audio.c"
        "bank.c"
        "cmd.c"
        "ext_sf2.c"
        "imu.c"
        "keypad.c"
        "player.c"
        "smf.c"
        "smf_stream.c"
        "synth.c"
        "ui.c"
        "ui_font_cjk.c"
    INCLUDE_DIRS "."
    REQUIRES
        driver esp_driver_gpio esp_driver_i2c esp_driver_i2s esp_driver_spi esp_driver_ledc
        esp_lcd fatfs sdmmc nvs_flash esp_partition esp_timer esp_system
        espressif__esp_codec_dev lvgl__lvgl
)

# BMI270 needs an 8 KiB configuration upload before it produces data
target_add_binary_data(${COMPONENT_LIB} "bmi270_config.bin" BINARY)

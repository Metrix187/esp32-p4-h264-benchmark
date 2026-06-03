idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES
        esp_timer
        esp_psram
        esp_mm
        driver
        esp_driver_gpio
        espressif__esp_video
        espressif__esp_h264
)

idf_component_register(
    SRCS "freenove_bsp.c"
    INCLUDE_DIRS "include" "include/bsp"
    REQUIRES lvgl
    PRIV_REQUIRES esp_driver_gpio esp_driver_i2c esp_driver_ledc esp_driver_spi esp_lcd esp_lcd_st77922 esp_lcd_touch_st7123 esp_lvgl_port
)

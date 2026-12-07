idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES
        esp_lcd
        esp_lvgl_port
        lvgl
        driver
        esp_timer
        esp_lcd_ili9881c
        esp_lcd_touch
        esp_lcd_touch_gt911
)

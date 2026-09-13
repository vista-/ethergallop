idf_component_register(
    SRCS "display_ui.c"
    INCLUDE_DIRS "include"
    REQUIRES driver diag_cmd lvgl__lvgl espressif__esp_lvgl_port espressif__esp_lcd_ili9341 espressif__esp_lcd_touch_ft5x06
)

idf_component_register(
    SRCS "app_main.c"
    INCLUDE_DIRS "."
    REQUIRES ble_manager wifi_manager web_panel nvs_flash esp_app_format
)

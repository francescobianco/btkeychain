idf_component_register(
    SRCS "ble_manager.c"
    INCLUDE_DIRS "include"
    REQUIRES bt
    PRIV_REQUIRES esp_timer
)

idf_component_register(
    SRCS "web_panel.c"
    INCLUDE_DIRS "include"
    EMBED_TXTFILES "www/index.html"
    PRIV_REQUIRES esp_http_server esp_timer esp_system ble_manager wifi_manager
)

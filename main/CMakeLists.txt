idf_component_register(
    SRCS "app_main.c"
    PRIV_REQUIRES esp-tls esp_wifi esp_event esp_netif nvs_flash esp_driver_gpio mqtt
    INCLUDE_DIRS "."
)

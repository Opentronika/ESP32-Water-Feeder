idf_component_register(
    SRCS "app_main.c"
    PRIV_REQUIRES
        esp-tls esp_wifi esp_event esp_netif nvs_flash esp_driver_gpio mqtt
        esp_https_ota esp_http_client app_update esp_app_format
    INCLUDE_DIRS "."
)

idf_component_register(SRCS "main.c" "epd29b.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES nvs_flash esp_wifi esp_netif esp_http_client esp-tls mbedtls json driver esp_timer)

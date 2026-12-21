idf_component_register(SRCS "main.c" "watch.c" "report.c" "cbor.c" "config.c" "net.c" "setup.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES bt nvs_flash esp_timer esp_wifi esp_netif esp_event
                                     esp_http_server esp_driver_gpio lwip mbedtls tcp_transport
                                     kestrel)

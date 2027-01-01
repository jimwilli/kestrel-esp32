idf_component_register(SRCS "main.c" "watch.c" "report.c" "cbor.c" "config.c" "net.c" "setup.c" "gps.c"
                            "ring.c" "cache.c" "remote.c" "ota.c" "provision.c" "box.c"
                            "i2cbus.c" "oled.c" "display.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES bt nvs_flash esp_timer esp_wifi esp_netif esp_event
                                     esp_http_server esp_driver_gpio esp_driver_uart esp_driver_i2c lwip mbedtls tcp_transport
                                     esp_partition app_update esp_http_client esp_app_format
                                     kestrel)

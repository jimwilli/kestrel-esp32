idf_component_register(SRCS "main.c" "watch.c" "report.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES bt nvs_flash esp_timer kestrel)

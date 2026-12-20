idf_component_register(SRCS "main.c" "watch.c" "output.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES bt nvs_flash esp_timer kestrel)

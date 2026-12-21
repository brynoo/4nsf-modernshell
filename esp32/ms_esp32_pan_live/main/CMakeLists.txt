idf_component_register(SRCS "main.c" "net.c" "proto.c" "radio.c" "cover.c" "cover_rom.c" "pan_netif.c" "web.c"
                    PRIV_REQUIRES bt bt_app_core_utils nvs_flash esp_netif esp_event esp_driver_gpio lwip
                                  esp_wifi esp_http_client mbedtls esp_timer esp_rom esp_http_server
                    INCLUDE_DIRS ".")
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-unused-function -Wno-format-truncation)

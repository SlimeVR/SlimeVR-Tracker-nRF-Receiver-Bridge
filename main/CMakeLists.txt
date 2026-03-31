idf_component_register(SRCS "uart.c" "main.c" "gatt_svr.c" "udp_server.c"
                    PRIV_REQUIRES bt nvs_flash esp_driver_uart esp_driver_gpio esp_ringbuf
                    INCLUDE_DIRS ".")
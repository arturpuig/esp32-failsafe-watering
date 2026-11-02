idf_component_register(SRCS "app_main.c" "moisture_sensor.c" "pump.c" "net.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES watering_logic esp_adc esp_driver_gpio esp_timer esp_wifi
                                     esp_netif esp_event nvs_flash mqtt)

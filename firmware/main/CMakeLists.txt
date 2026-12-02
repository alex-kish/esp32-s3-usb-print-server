idf_component_register(
    SRCS "main.c" "usb_printer.c" "raw_server.c" "log_buffer.c" "web.c" "status_led.c" "wifi.c"
    INCLUDE_DIRS "."
    REQUIRES usb esp_driver_gpio esp_wifi esp_netif esp_event nvs_flash lwip esp_timer
             esp_http_server app_update esp_app_format
)

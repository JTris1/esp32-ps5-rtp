idf_component_register(
    SRCS "main.c" "wifi.c" "usb_descriptors.c" "uac1_driver.c" "audio_bridge.c" "rtp.c"
         "settings.c" "web.c"
    INCLUDE_DIRS "."
    EMBED_TXTFILES "web/index.html"
    WHOLE_ARCHIVE   # keep the strong usbd_app_driver_get_cb() over TinyUSB's weak stub
    REQUIRES esp_wifi esp_netif esp_event nvs_flash esp_timer lwip esp_http_server json
)

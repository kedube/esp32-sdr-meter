idf_component_register(
    SRCS "app_main.c" "app_config.c" "airspy.c" "airspy_attach.c" "auth.c" "captive.c" "captive_dns.c"
         "capture.c"
         "console.c" "health.c" "history.c" "improv.c" "meters.c" "mqtt_ha.c" "names.c" "network.c" "packet_log.c"
         "packet_rate.c" "quiet.c" "tune.c" "tune_plan.c" "update.c" "web.c"
    PRIV_REQUIRES amr_decoder nvs_flash esp_netif esp_event esp_eth esp_wifi esp_http_server
                  esp_timer esp_app_format esp_hw_support bootloader_support mbedtls app_update
                  esp-tls lwip esp_driver_uart esp_driver_usb_serial_jtag esp_driver_tsens esp_hal_uart esp_hal_usb
    EMBED_TXTFILES "index.html")

# See airspy_attach.c.
idf_component_get_property(usb_dir espressif__usb COMPONENT_DIR)
target_include_directories(${COMPONENT_LIB} PRIVATE "${usb_dir}/private_include")
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=usbh_dev_submit_ctrl_urb")

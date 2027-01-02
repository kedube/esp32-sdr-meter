idf_component_register(
    SRCS "address.c" "app_main.c" "app_config.c" "airspy.c" "airspy_attach.c" "auth.c" "captive.c" "captive_dns.c"
         "capture.c" "console.c" "health.c" "history.c" "improv.c" "meters.c" "mqtt_ha.c" "names.c" "network.c"
         "orion_rx.c" "packet_log.c" "packet_rate.c" "page_tls.c" "quiet.c" "reading.c" "rtlsdr.c" "tune.c" "tune_plan.c" "update.c" "web.c"
    PRIV_REQUIRES amr_decoder fsk_decoder wmbus nvs_flash esp_netif esp_event esp_eth esp_wifi esp_http_server esp_https_server
                  esp_timer esp_app_format esp_hw_support bootloader_support mbedtls app_update
                  esp-tls lwip esp_driver_uart esp_driver_usb_serial_jtag esp_driver_tsens esp_hal_uart esp_hal_usb)

set(page_tool "${CMAKE_CURRENT_LIST_DIR}/../tools/web_page.py")
set(page_gz "${CMAKE_CURRENT_BINARY_DIR}/index.html.gz")
set(page_h "${CMAKE_CURRENT_BINARY_DIR}/web_page.h")
idf_build_get_property(python PYTHON)
add_custom_command(OUTPUT "${page_gz}" "${page_h}"
    COMMAND ${python} "${page_tool}" "${CMAKE_CURRENT_LIST_DIR}/index.html" "${page_gz}" "${page_h}"
    DEPENDS index.html "${page_tool}" VERBATIM)
add_custom_target(web_page DEPENDS "${page_gz}" "${page_h}")
target_include_directories(${COMPONENT_LIB} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_add_binary_data(${COMPONENT_LIB} "${page_gz}" BINARY DEPENDS web_page)
add_dependencies(${COMPONENT_LIB} web_page)

# See airspy_attach.c.
idf_component_get_property(usb_dir espressif__usb COMPONENT_DIR)
target_include_directories(${COMPONENT_LIB} PRIVATE "${usb_dir}/private_include")
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=usbh_dev_submit_ctrl_urb")

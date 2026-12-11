# The FlowScript VM and device runtime as an ESP-IDF component.  The VM sources live in
# ../../../c (one copy for every target); a packaged component carries them in c/.
set(fs_c "${CMAKE_CURRENT_LIST_DIR}/../../../c")
if(NOT EXISTS "${fs_c}/flowscript.c")
    set(fs_c "${CMAKE_CURRENT_LIST_DIR}/c")
endif()

idf_component_register(
    SRCS "${fs_c}/flowscript.c" "${fs_c}/fs_text.c" "${fs_c}/fsdev.c" "${fs_c}/fsble.c"
         "${fs_c}/fswifi.c" "${fs_c}/fshttp.c" "fsdev_esp.c" "fsble_esp.c" "fswifi_esp.c" "fsnet_esp.c"
         "fshttp_esp.c"
    INCLUDE_DIRS "include" "${fs_c}"
    PRIV_INCLUDE_DIRS "."
    REQUIRES esp_driver_gpio esp_driver_rmt esp_driver_uart esp_driver_usb_serial_jtag
             esp_adc esp_partition esp_timer nvs_flash vfs
    PRIV_REQUIRES bt esp_wifi esp_netif esp_event lwip mdns esp_http_client esp-tls mbedtls)

target_compile_definitions(${COMPONENT_LIB} PUBLIC
    FS_MAX_PARAMS=${CONFIG_FLOWSCRIPT_MAX_PARAMS}
    FS_MEM_BYTES=${CONFIG_FLOWSCRIPT_MEM_BYTES})
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-unused-function)

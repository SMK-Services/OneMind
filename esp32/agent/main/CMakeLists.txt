idf_component_register(
    SRCS "main.c" "serial_prov.c"
    INCLUDE_DIRS "."
    REQUIRES htsn_agent htsn_prov htsn_version htsn_ota nvs_flash esp_wifi esp_netif esp_event driver lwip mdns
)

# Optional fixed per-board device id (overrides the runtime auto-detection):
#   idf.py build -D HTSN_DEVICE_ID=esp32-01
# Leave unset to auto-pick (BME280 present -> esp32-01, else esp32-02 relay).
if(DEFINED HTSN_DEVICE_ID)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE HTSN_DEVICE_ID="${HTSN_DEVICE_ID}")
    # esp32-02 uses GPIO2 as the 4th motor's EN pin (second L298N) -> no
    # status LED on that board.
    if("${HTSN_DEVICE_ID}" STREQUAL "esp32-02")
        target_compile_definitions(${COMPONENT_LIB} PRIVATE HTSN_LED_GPIO=-1)
    endif()
endif()

# Optional build-time MQTT broker host (fused into the image, skips mDNS).
# Standalone testing without the RPi; plain IP so no name resolution happens.
#   idf.py build -DHTSN_MQTT_OVERRIDE_HOST=192.168.1.10
if(DEFINED HTSN_MQTT_OVERRIDE_HOST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE HTSN_MQTT_OVERRIDE_HOST="${HTSN_MQTT_OVERRIDE_HOST}")
endif()

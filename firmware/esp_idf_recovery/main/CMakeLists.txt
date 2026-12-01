# The node's own adapters and portable sources; the linker drops what isn't used (I2C, ADC, GPIO).
set(TALOS_ROOT ${CMAKE_CURRENT_LIST_DIR}/../../..)
set(NODE ${TALOS_ROOT}/firmware/esp_idf/main)
idf_component_register(
  SRCS
    "main.cc"
    "${NODE}/esp_platform.cc"
    "${NODE}/thread_link.cc"
    "${TALOS_ROOT}/firmware/portable/coap_link.cc"
    "${TALOS_ROOT}/firmware/portable/serial_link.cc"
    "${TALOS_ROOT}/firmware/portable/wire.cc"
    "${TALOS_ROOT}/firmware/portable/ota.cc"
    "${TALOS_ROOT}/firmware/portable/recovery.cc"
    "${TALOS_ROOT}/common/coap/coap.cc"
    "${TALOS_ROOT}/common/sha256/sha256.cc"
  INCLUDE_DIRS "." "${NODE}" "${TALOS_ROOT}"
  REQUIRES driver esp_adc esp_driver_usb_serial_jtag esp_driver_i2c esp_driver_gpio esp_timer nvs_flash esp_system app_update
           openthread esp_pm vfs esp_event nvs_sec_provider)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra)

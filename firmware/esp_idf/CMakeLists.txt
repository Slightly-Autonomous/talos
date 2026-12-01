# ESP32-H2 node firmware (ADR 0013). Build with ESP-IDF:
#   cd firmware/esp_idf && idf.py set-target esp32h2 build
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# The release's version, a whole number: the updater compares it with the hub's offer (ota.h).
# Development builds are version 1. For a release: idf.py -D TALOS_FW_VERSION=<n> build
if(NOT DEFINED TALOS_FW_VERSION)
  set(TALOS_FW_VERSION 1)
endif()
if(NOT TALOS_FW_VERSION MATCHES "^[1-9][0-9]*$")
  message(FATAL_ERROR "TALOS_FW_VERSION must be a whole number from 1 (got '${TALOS_FW_VERSION}')")
endif()
set(PROJECT_VER ${TALOS_FW_VERSION})
project(talos_node)

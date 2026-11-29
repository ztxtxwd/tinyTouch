cmake_minimum_required(VERSION 3.16)

# Local hardware recovery only. Release builds leave this OFF and therefore
# require a matching enrolled fingerprint for every protected operation.
option(TINYTOUCH_DEVELOPMENT_SKIP_FINGERPRINT_AUTH
       "Allow local development firmware to bypass fingerprint authorization"
       OFF)
option(TINYTOUCH_RECOVERY_BUILD
       "Build one-time firmware that clears the fingerprint sensor and device state"
       OFF)

set(TINYTOUCH_VERSION_FILE "${CMAKE_CURRENT_LIST_DIR}/../../VERSION")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${TINYTOUCH_VERSION_FILE}")
file(READ "${TINYTOUCH_VERSION_FILE}" TINYTOUCH_VERSION)
string(STRIP "${TINYTOUCH_VERSION}" TINYTOUCH_VERSION)
set(PROJECT_VER "${TINYTOUCH_VERSION}")

# Release workflows can build a selected commit from a different workflow ref.
if(DEFINED ENV{RELEASE_COMMIT} AND NOT "$ENV{RELEASE_COMMIT}" STREQUAL "")
  string(SUBSTRING "$ENV{RELEASE_COMMIT}" 0 12 TINYTOUCH_BUILD_ID)
elseif(DEFINED ENV{GITHUB_SHA} AND NOT "$ENV{GITHUB_SHA}" STREQUAL "")
  string(SUBSTRING "$ENV{GITHUB_SHA}" 0 12 TINYTOUCH_BUILD_ID)
else()
  execute_process(
    COMMAND git rev-parse --short=12 HEAD
    WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}/../.."
    OUTPUT_VARIABLE TINYTOUCH_BUILD_ID
    OUTPUT_STRIP_TRAILING_WHITESPACE
  )
endif()
if(NOT TINYTOUCH_BUILD_ID)
  set(TINYTOUCH_BUILD_ID "development")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
if(NOT (IDF_VERSION_MAJOR EQUAL 5 AND IDF_VERSION_MINOR EQUAL 3))
  message(FATAL_ERROR
    "tinyTouch requires ESP-IDF 5.3.x; found ${IDF_VERSION}. "
    "Install or select ESP-IDF 5.3 before building.")
endif()
project(tiny_touch_unified)

# esp_tinyusb ships a fixed tusb_config.h that does not expose TinyUSB's UAC2
# class. Enable the audio class for the TinyUSB core target itself; main's
# tusb_config.h mirrors these values for the application side. Keep the two
# definitions in sync.
idf_build_get_property(tiny_touch_build_components BUILD_COMPONENTS)
if("espressif__tinyusb" IN_LIST tiny_touch_build_components)
  set(tiny_touch_tinyusb_component "espressif__tinyusb")
else()
  set(tiny_touch_tinyusb_component "tinyusb")
endif()
idf_component_get_property(tiny_touch_tinyusb_lib
                           ${tiny_touch_tinyusb_component} COMPONENT_LIB)
if(TARGET ${tiny_touch_tinyusb_lib})
  target_compile_definitions(${tiny_touch_tinyusb_lib} PRIVATE
    CFG_TUD_AUDIO=1
    CFG_TUD_AUDIO_FUNC_1_DESC_LEN=TUD_AUDIO_MIC_ONE_CH_DESC_LEN
    CFG_TUD_AUDIO_FUNC_1_CTRL_BUF_SZ=64
    CFG_TUD_AUDIO_ENABLE_EP_IN=1
    CFG_TUD_AUDIO_FUNC_1_SAMPLE_RATE=48000
    CFG_TUD_AUDIO_FUNC_1_N_BYTES_PER_SAMPLE_TX=2
    CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_TX=1
    CFG_TUD_AUDIO_FUNC_1_EP_IN_SZ_MAX=98
    CFG_TUD_AUDIO_FUNC_1_EP_IN_SW_BUF_SZ=512
    CFG_TUD_AUDIO_EP_IN_FLOW_CONTROL=1
  )
endif()

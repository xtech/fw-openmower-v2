cmake_minimum_required(VERSION 3.18)
project(openmower_host_tests LANGUAGES C CXX)
enable_testing()
set(CMAKE_CXX_STANDARD 17)
add_compile_options(-UNDEBUG)

get_filename_component(root ../.. ABSOLUTE)
set(deps "${root}/build/Release/_deps" CACHE PATH "Dependencies from a configured firmware build")
if(NOT EXISTS "${deps}/etl-src/include/etl")
  message(FATAL_ERROR "Configure the firmware first or set -Ddeps=/path/to/build/Debug/_deps")
endif()
set(xs ${root}/ext/xbot_framework/libxbot-service)
set(xi ${root}/ext/xbot_framework/libxbot-service-interface)
set(hs ${deps}/heatshrink-src)
set(json ${deps}/lwjson-src/lwjson/src)
set(ui ${root}/src/drivers/ui/yf_cover_ui)
include_directories(stubs ${root}/src ${deps}/etl-src/include)

file(GLOB panel_sources CONFIGURE_DEPENDS ${ui}/*.cpp)
add_executable(yf_cover_ui_protocol
  yf_cover_ui_protocol/main.cpp ${panel_sources}
  ${root}/src/ulog_rate_limit.cpp ${root}/src/json_stream.cpp
  ${root}/src/drivers/input/input_driver.cpp ${root}/src/services/input_service/input_service.cpp
  ${root}/src/debug/debuggable_driver.cpp ${root}/src/drivers/gps/gps_driver.cpp
  ${root}/src/drivers/gps/nmea_gps_driver.cpp ${root}/src/drivers/gps/ublox_gps_driver.cpp
  ${root}/ext/cobs/cobs.c ${root}/ext/minmea/minmea.c
  ${json}/lwjson/lwjson_stream.c ${json}/lwjson/lwjson.c
  ${hs}/src/heatshrink_decoder.c ${hs}/src/heatshrink_encoder.c
  ${xs}/src/DataSource.cpp ${xi}/src/HeatshrinkEncode.cpp)
target_include_directories(yf_cover_ui_protocol PRIVATE ${ui} ${root}/ext/cobs ${json}/include
  ${xs}/include ${xi}/include ${hs}/include ${hs}/src ${root}/ext/minmea)
target_compile_definitions(yf_cover_ui_protocol PRIVATE LWJSON_IGNORE_USER_OPTS HEATSHRINK_DYNAMIC_ALLOC=0
  HEATSHRINK_STATIC_WINDOW_BITS=9 HEATSHRINK_STATIC_LOOKAHEAD_BITS=5)
add_test(NAME yf_cover_ui_protocol COMMAND yf_cover_ui_protocol)

add_executable(power power/main.cpp
  ${root}/src/drivers/charger/bq_2576/bq_2576.cpp ${root}/src/services/power_service/power_service.cpp)
target_include_directories(power BEFORE PRIVATE power/stubs)
add_test(NAME power COMMAND power)

add_executable(sound_state_machine sound_state_machine/main.cpp
  ${root}/src/drivers/sound/sound_state_machine.cpp)
target_include_directories(sound_state_machine BEFORE PRIVATE sound_state_machine/stub
  ${root}/src/drivers/sound)
add_test(NAME sound_state_machine COMMAND sound_state_machine)

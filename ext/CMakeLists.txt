add_subdirectory(ChibiOS_21.11.3)

set(XBOT_BUILD_LIB_SERVICE ON)
set(XBOT_BUILD_LIB_SERVICE_INTERFACE OFF)
add_subdirectory(xbot_framework)

target_link_libraries(xbot-service PUBLIC ChibiOS etl::etl)
target_compile_definitions(xbot-service PUBLIC XBOT_ENABLE_STATIC_STACK)

# The firmware places the RPC buffer pool in SRAM4 itself (see src/main.cpp), so the
# framework default storage must not be linked in.
target_compile_definitions(xbot-service PUBLIC XBOT_BUFFER_DEFAULT_POOL=0)

add_subdirectory(LSM6DS3TR-C-PID)

# etl and lvgl are fetched in cmake/deps.cmake (before this subdirectory), so that
# a Docker layer can cache the download on its own.

# Add LittleFS
add_library(LittleFS littlefs/lfs.c littlefs/lfs_util.c)
target_include_directories(LittleFS PUBLIC littlefs ../cfg)
target_compile_definitions(LittleFS PUBLIC LFS_DEFINES=lfs_config.h)
target_link_libraries(LittleFS PUBLIC ulog ChibiOS etl::etl)

# dr_mp3 (dr_libs) is a header-only MP3 decoder (Unlicense/MIT-0).
# Exposed as an INTERFACE library; only the low-level drmp3dec_* API is used.
add_library(dr_mp3 INTERFACE)
target_include_directories(dr_mp3 INTERFACE dr_libs)

# COBS (Consistent Overhead Byte Stuffing), MIT, bounded destination buffers.
# Used by the YFR4 ESC driver, the mower ESC probe and the YardForce CoverUI (OM protocol).
add_library(cobs STATIC cobs/cobs.c)
target_include_directories(cobs PUBLIC cobs)
set_target_properties(cobs PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON)


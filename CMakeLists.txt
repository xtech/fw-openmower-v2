cmake_minimum_required(VERSION 3.22)

include(robots/CMakeLists.txt)

set(CONFIG_DIR ${CMAKE_CURRENT_SOURCE_DIR}/cfg)
set(BOARD_DIR ${CMAKE_CURRENT_SOURCE_DIR}/boards/XCORE)

# Set custom port path and extended service classes
set(XBOT_CUSTOM_PORT_PATH ${CMAKE_SOURCE_DIR}/portable/xbot)
set(XBOT_SERVICE_EXT "services/service_ext.hpp")

# Set the project name
set(CMAKE_PROJECT_NAME openmower-firmware)

# Include toolchain file
include("cmake/gcc-arm-none-eabi.cmake")

# Include git version script
include("cmake/GetGitVersion.cmake")

# Enable compile command to ease indexing with e.g. clangd
set(CMAKE_EXPORT_COMPILE_COMMANDS TRUE)


# Core project settings
project(${CMAKE_PROJECT_NAME})
message("Build type: " ${CMAKE_BUILD_TYPE})

# Generate git version header file
set(GENERATED_INCLUDE_DIR ${CMAKE_BINARY_DIR}/generated)
file(MAKE_DIRECTORY ${GENERATED_INCLUDE_DIR})
get_git_version(${GENERATED_INCLUDE_DIR})

# Enable CMake support for ASM and C languages
enable_language(C CXX ASM)

# Create an executable object type
add_executable(${CMAKE_PROJECT_NAME})
set_target_properties(${CMAKE_PROJECT_NAME} PROPERTIES
        CXX_STANDARD 17
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS ON
)

# Add generated include directory for git_version.h
target_include_directories(${CMAKE_PROJECT_NAME} PRIVATE ${GENERATED_INCLUDE_DIR})

target_compile_options(${CMAKE_PROJECT_NAME} PUBLIC -Wall -Wextra -Werror)

# Add lib subdirectory
include(cmake/deps.cmake)
add_subdirectory(ext)
target_compile_definitions(ulog PUBLIC ULOG_ENABLED)

# Expose project-specific ChibiOS LLD implementations (hal_i2s.c needs hal_i2s_lld.h, etc.)
target_include_directories(ChibiOS PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src/chibios_lld)

# The vendored ChibiOS CMake list has no RNGv1 LLD (HAL_USE_TRNG is off upstream),
# but the board enables the MCU's true random generator: compile the LLD here, so the
# vendored tree stays untouched by a ChibiOS update.
target_sources(ChibiOS PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/ext/ChibiOS_21.11.3/os/hal/ports/STM32/LLD/RNGv1/hal_trng_lld.c)
# ... and its header, which hal_trng.h includes (the ChibiOS list adds the other LLD dirs).
target_include_directories(ChibiOS PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/ext/ChibiOS_21.11.3/os/hal/ports/STM32/LLD/RNGv1)

# Link directories setup
target_link_directories(${CMAKE_PROJECT_NAME} PRIVATE
        # Add user defined library search paths
)

# Add LVGL assets (CONFIGURE_DEPENDS: new or removed asset files are picked up without a manual re-configure)
file(GLOB LVGL_ASSETS_SRC CONFIGURE_DEPENDS
    "src/drivers/ui/lvgl/assets/*.c"
    "src/drivers/ui/lvgl/assets/Orbitron/*.c"
    "src/drivers/ui/lvgl/assets/fontawesome-free-7.1.0-desktop/*.c"
)

# Compiled without LTO: these files define symbols that non-LTO newlib archive
# members reference (__assert_func from dtoa/mprec; _close & friends from the
# *_r reentrant wrappers). GCC14's LTO plugin was observed to claim such a
# symbol without emitting its code, failing the link with
# "undefined reference to `__assert_func' / Unknown destination type (ARM/Thumb)".
# The same direction happens to link fine for the syscall stubs under LTO, but
# the trigger was never pinned down and may depend on link order or build
# config - keep both files off LTO rather than gamble.
set_source_files_properties(src/assert_handler.cpp src/newlib_syscalls.c PROPERTIES COMPILE_OPTIONS "-fno-lto")

# Add sources to executable
target_sources(${CMAKE_PROJECT_NAME} PRIVATE
        boards/XCORE/board_utils.cpp
        src/main.cpp
        src/assert_handler.cpp
        src/newlib_syscalls.c
        src/globals.cpp
        src/heartbeat.c
        src/id_eeprom.c
        src/boot_service_discovery.cpp
        src/json_stream.cpp
        src/ulog_rate_limit.cpp
        src/services.cpp
        src/status_led.c
        src/drivers/adc/adc1.cpp
        src/drivers/adc/adc3.cpp
        # LittleFS helpers
        src/filesystem/file.cpp
        src/filesystem/filesystem.cpp
        src/services/imu_service/imu_service.cpp
        src/services/power_service/power_service.cpp
        src/services/bms_service/bms_service.cpp
        src/services/emergency_service/emergency_service.cpp
        src/services/diff_drive_service/diff_drive_service.cpp
        src/services/mower_service/mower_service.cpp
        src/services/gps_service/gps_service.cpp
        src/services/input_service/input_service.cpp
        src/services/high_level_service/high_level_service.cpp
        src/services/meta_service/meta_service.cpp
        src/services/file_service/file_service.cpp
        src/services/sound_service/sound_config.cpp
        src/services/sound_service/sound_service.cpp
        # BQ2567 driver
        src/drivers/charger/bq_2576/bq_2576.cpp
        # BQ25679 driver
        src/drivers/charger/bq_2579/bq_2579.cpp
        # VESC driver
        src/drivers/motor/vesc/buffer.cpp
        src/drivers/motor/vesc/crc.cpp
        src/drivers/motor/vesc/VescDriver.cpp
        # YFR4-ESC driver
        src/drivers/motor/yfr4esc/YFR4escDriver.cpp
        # PWM motor driver
        src/drivers/motor/pwm/pwm_motor_driver.cpp
        # GPS driver
        src/drivers/gps/gps_driver.cpp
        src/drivers/gps/ublox_gps_driver.cpp
        src/drivers/gps/nmea_gps_driver.cpp
        ext/minmea/minmea.c
        # Input driver
        src/drivers/input/input_driver.cpp
        src/drivers/input/gpio_input_driver.cpp
        src/drivers/input/sabo_input_driver.cpp
        src/drivers/input/worx_input_driver.cpp
        $<$<BOOL:${DEBUG_BUILD}>:src/drivers/input/simulated_input_driver.cpp>
        # Sound
        src/chibios_lld/hal_i2s_lld.c
        src/drivers/sound/sound_player.cpp
        src/drivers/sound/sound_playback.cpp
        src/drivers/sound/sound_random.cpp
        src/drivers/sound/sound_state_machine.cpp
        src/drivers/sound/sound_storage.cpp
        src/drivers/sound/sound_variants.cpp
        src/drivers/sound/sound_source.cpp
        src/drivers/sound/sound_mp3.cpp
        src/drivers/sound/sound_synth.cpp
        # YardForce Cover UI driver (yf_cover_ui — YardForce 500 panel via UART7)
        src/drivers/ui/yf_cover_ui/yf_cover_ui.cpp
        src/drivers/ui/yf_cover_ui/yf_cover_ui_debug.cpp
        src/drivers/ui/yf_cover_ui/yf_cover_ui_inputs.cpp
        src/drivers/ui/yf_cover_ui/yf_cover_ui_led_state.cpp
        src/drivers/ui/yf_cover_ui/yf_cover_ui_link.cpp
        src/drivers/ui/yf_cover_ui/yf_cover_ui_protocol_om.cpp
        src/drivers/ui/yf_cover_ui/yf_cover_ui_protocol_oem.cpp
        src/drivers/ui/yf_cover_ui/yf_cover_ui_protocol_oem_frame.cpp
        src/drivers/ui/yf_cover_ui/yf_cover_ui_protocol_oem_handshake.cpp
        # Sabo driver
        src/drivers/ui/SaboCoverUI/sabo_cover_ui_cabo_driver_base.cpp
        src/drivers/ui/SaboCoverUI/sabo_cover_ui_controller.cpp
        src/drivers/ui/SaboCoverUI/sabo_cover_ui_display_driver_uc1698.cpp
        src/drivers/ui/SaboCoverUI/sabo_cover_ui_display.cpp
        src/drivers/ui/lvgl/sabo/sabo_screen_boot.cpp
        src/drivers/ui/lvgl/sabo/sabo_screen_battery.cpp
        src/drivers/bms/sabo_bms_driver.cpp
        src/drivers/bms/sbs_debug.cpp
        src/drivers/gpio/tca_95xx/tca95xx.cpp
        # Raw driver debug interface
        src/debug/debug_tcp_interface.cpp
        src/debug/debug_udp_interface.cpp
        src/debug/debuggable_driver.cpp
        src/debug/thread_watermark.c
        robots/src/robot.cpp
        ${PLATFORM_SOURCES}
        ${LVGL_ASSETS_SRC}
)

# Add include paths
target_include_directories(${CMAKE_PROJECT_NAME} PRIVATE
        # Add user defined include paths
        src
        robots/include
        ext/minmea
        services
)

# Add project symbols (macros)
target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE
        # Add user defined symbols
        timegm=mktime
)

# Add linked libraries
target_link_libraries(${CMAKE_PROJECT_NAME} PUBLIC
        # Add user defined libraries
        ChibiOS
        LSM6DS3TR
        etl::etl
        LittleFS
        lwjson
        lvgl
        dr_mp3
        cobs
)

# The MP3 decoder is large; compile it for size even in debug builds.
set_source_files_properties(src/drivers/sound/sound_mp3.cpp PROPERTIES COMPILE_OPTIONS "-Os")

target_add_service(${CMAKE_PROJECT_NAME} ImuService ${CMAKE_CURRENT_SOURCE_DIR}/services/imu_service.json)
target_add_service(${CMAKE_PROJECT_NAME} PowerService ${CMAKE_CURRENT_SOURCE_DIR}/services/power_service.json)
target_add_service(${CMAKE_PROJECT_NAME} BmsService ${CMAKE_CURRENT_SOURCE_DIR}/services/bms_service.json)
target_add_service(${CMAKE_PROJECT_NAME} EmergencyService ${CMAKE_CURRENT_SOURCE_DIR}/services/emergency_service.json)
target_add_service(${CMAKE_PROJECT_NAME} DiffDriveService ${CMAKE_CURRENT_SOURCE_DIR}/services/diff_drive_service.json)
target_add_service(${CMAKE_PROJECT_NAME} MowerService ${CMAKE_CURRENT_SOURCE_DIR}/services/mower_service.json)
target_add_service(${CMAKE_PROJECT_NAME} GpsService ${CMAKE_CURRENT_SOURCE_DIR}/services/gps_service.json)
target_add_service(${CMAKE_PROJECT_NAME} InputService ${CMAKE_CURRENT_SOURCE_DIR}/services/input_service.json)
target_add_service(${CMAKE_PROJECT_NAME} HighLevelService ${CMAKE_CURRENT_SOURCE_DIR}/services/high_level_service.json)
target_add_service(${CMAKE_PROJECT_NAME} MetaService ${CMAKE_CURRENT_SOURCE_DIR}/services/meta_service.json)
target_add_service(${CMAKE_PROJECT_NAME} FileService ${CMAKE_CURRENT_SOURCE_DIR}/services/file_service.json)
target_add_service(${CMAKE_PROJECT_NAME} SoundService ${CMAKE_CURRENT_SOURCE_DIR}/services/sound_service.json)

set_target_properties(${CMAKE_PROJECT_NAME}
        PROPERTIES SUFFIX ".elf")

add_custom_command(TARGET ${CMAKE_PROJECT_NAME}
        POST_BUILD
        COMMAND ${CMAKE_OBJCOPY} -Obinary ${CMAKE_PROJECT_NAME}.elf ${CMAKE_PROJECT_NAME}.bin
        COMMAND ${CMAKE_OBJCOPY} -Oihex ${CMAKE_PROJECT_NAME}.elf ${CMAKE_PROJECT_NAME}.hex
        COMMAND ${CMAKE_OBJCOPY} --pad-to=0x8020000 -O binary ${CMAKE_CURRENT_SOURCE_DIR}/bootloader/xcore-boot-unsafe.elf ${CMAKE_PROJECT_NAME}-with-unsafe-bootloader.bin && cat ${CMAKE_PROJECT_NAME}.bin>>${CMAKE_PROJECT_NAME}-with-unsafe-bootloader.bin
)

add_custom_target(upload
        COMMAND docker run --rm --network=host -v ${CMAKE_BINARY_DIR}:/workdir ghcr.io/xtech/fw-xcore-boot:latest -i tap0 upload /workdir/${CMAKE_PROJECT_NAME}.bin
        DEPENDS ${CMAKE_PROJECT_NAME}
)

# Check if elf-size-analyze is available
find_program(ELF_SIZE_ANALYZE_EXECUTABLE elf-size-analyze)

if(ELF_SIZE_ANALYZE_EXECUTABLE)
    add_custom_command(
            TARGET ${CMAKE_PROJECT_NAME} POST_BUILD
            COMMAND ${ELF_SIZE_ANALYZE_EXECUTABLE} -R -t arm-none-eabi- ${CMAKE_PROJECT_NAME}.elf
            COMMENT "Running elf-size-analyze on target binary..."
    )
else()
    message(WARNING "elf-size-analyze not found! Skipping size analysis.")
endif()

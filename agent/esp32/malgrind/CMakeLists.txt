# The malgrind agent as an ESP-IDF component. malgrind adds this directory to EXTRA_COMPONENT_DIRS at build time,
# so the user's project does not change. Nothing references autostart.cpp, so `-u` forces its object into the link
# (IDF's WHOLE_ARCHIVE is not usable: PlatformIO places the --whole-archive markers around every component).
# IDF names a component after its directory, so the shared sources are wrapped here
# instead of registering core/ and platforms/esp32/ directly.
# IDF 6 no longer re-exports the esp_driver_* components through `driver`; they exist since IDF 5.3, the minimum
# (driver/uart_vfs.h) that the agent already needs.
if(IDF_VERSION_MAJOR LESS 5 OR (IDF_VERSION_MAJOR EQUAL 5 AND IDF_VERSION_MINOR LESS 3))
    message(FATAL_ERROR "malgrind needs ESP-IDF 5.3 or newer, but this project builds with ESP-IDF "
                        "${IDF_VERSION_MAJOR}.${IDF_VERSION_MINOR}. Use a newer espressif32 platform in platformio.ini.")
endif()
set(root "${CMAKE_CURRENT_LIST_DIR}/../../..")
idf_component_register(
    SRCS "${root}/core/src/profiler.cpp" "${root}/core/src/command.cpp" "${root}/core/src/events.cpp" "${root}/core/src/leakscan.cpp" "${root}/platforms/esp32/src/esp32.cpp" "autostart.cpp"
    INCLUDE_DIRS "${root}/core/include" "${root}/platforms/esp32/include"
    REQUIRES esp_driver_gptimer esp_driver_uart esp_driver_usb_serial_jtag esp_timer esp_system esp_hw_support freertos heap log
)
target_link_libraries(${COMPONENT_LIB} INTERFACE "-u malgrind_autostart_link")
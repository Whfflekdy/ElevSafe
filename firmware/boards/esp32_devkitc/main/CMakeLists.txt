set(common "${CMAKE_CURRENT_LIST_DIR}/../../../common")
set(sources main.cpp "${common}/door_controller.cpp" "${common}/device_protocol.cpp")
idf_component_register(
    SRCS ${sources}
    INCLUDE_DIRS "${common}"
    PRIV_REQUIRES bootloader_support esp_driver_gpio esp_driver_ledc esp_driver_uart esp_system esp_timer esp_hw_support esp_rom)
# Source options follow ESP-IDF's default directory-level C++ flags.
set_source_files_properties(${sources} PROPERTIES COMPILE_OPTIONS "-std=gnu++20")
if(ELEVSAFE_UART_DIAGNOSTICS)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE ELEVSAFE_UART_DIAGNOSTICS=1)
endif()

option(ELEVSAFE_UART_OTHER_CORE "Install the UART ISR on the other ESP32 core for diagnosis" OFF)
if(ELEVSAFE_UART_OTHER_CORE)
    if(CONFIG_FREERTOS_UNICORE)
        message(FATAL_ERROR "ELEVSAFE_UART_OTHER_CORE requires a dual-core ESP32 build")
    endif()
    target_compile_definitions(${COMPONENT_LIB} PRIVATE ELEVSAFE_UART_OTHER_CORE=1)
endif()

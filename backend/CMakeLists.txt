cmake_minimum_required(VERSION 3.20)

project(elevsafe_backend LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(cmake/WebSocketDependencies.cmake)
find_package(Threads REQUIRED)

add_library(elevsafe_websocket
    src/websocket_server.cpp
    src/websocket_message.cpp
)
target_include_directories(elevsafe_websocket PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(elevsafe_websocket PRIVATE elevsafe_boost_headers nlohmann_json::nlohmann_json Threads::Threads)
target_compile_options(elevsafe_websocket PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8> $<$<CXX_COMPILER_ID:MSVC>:/bigobj>)
if(WIN32)
    target_compile_definitions(elevsafe_websocket PRIVATE _WIN32_WINNT=0x0A00)
    target_link_libraries(elevsafe_websocket PRIVATE ws2_32 mswsock)
endif()

add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../signal_processing signal_processing)

add_library(elevsafe_backend_core
    src/retina_protocol.cpp
    src/retina_client.cpp
    src/frame_buffer.cpp
    src/backend_pipeline.cpp
)

target_include_directories(elevsafe_backend_core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

if(WIN32)
    target_link_libraries(elevsafe_backend_core PRIVATE ws2_32)
endif()

add_executable(elevsafe_backend
    src/main.cpp
)

add_library(elevsafe_signal_adapter src/signal_adapter.cpp)
target_link_libraries(elevsafe_signal_adapter PUBLIC elevsafe_backend_core radar_core)
target_compile_options(elevsafe_signal_adapter PUBLIC $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)

target_link_libraries(elevsafe_backend PRIVATE elevsafe_signal_adapter elevsafe_websocket)

add_library(elevsafe_door_simulation src/door_simulation.cpp)
target_include_directories(elevsafe_door_simulation PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include ../firmware/common)
target_link_libraries(elevsafe_backend PRIVATE elevsafe_door_simulation nlohmann_json::nlohmann_json)

# C's existing UTF-8 test strings also need UTF-8 under MSVC.
add_compile_options($<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
# C retains its own algorithms, tests and Eigen3 package requirement.
if(NOT TARGET tracking_core)
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../tracking tracking)
endif()
add_library(elevsafe_tracking_adapter src/tracking_adapter.cpp src/periodic_radar_publisher.cpp)
target_link_libraries(elevsafe_tracking_adapter PUBLIC elevsafe_signal_adapter tracking_core
    PRIVATE elevsafe_websocket nlohmann_json::nlohmann_json Threads::Threads)
target_compile_options(elevsafe_tracking_adapter PUBLIC $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
target_link_libraries(elevsafe_backend PRIVATE elevsafe_tracking_adapter)

add_library(elevsafe_model
    ../firmware/common/device_protocol.cpp
    ../firmware/common/door_controller.cpp
    ../firmware/virtual/virtual_transport.cpp
    src/exhibit_measured_follow.cpp
    src/hardware_bridge.cpp
    src/model_diagnostics.cpp
    src/serial_transport.cpp)
target_include_directories(elevsafe_model PUBLIC src ../firmware/common ../firmware/virtual
    PRIVATE include ../signal_processing/include)
target_compile_features(elevsafe_model PUBLIC cxx_std_20)
target_link_libraries(elevsafe_model PRIVATE Threads::Threads)
target_link_libraries(elevsafe_backend PRIVATE elevsafe_model)
add_executable(elevsafe_model_diagnose tools/model_diagnose.cpp)
target_link_libraries(elevsafe_model_diagnose PRIVATE elevsafe_model)

enable_testing()
add_executable(danger_display_stabilizer_test tests/danger_display_stabilizer_test.cpp)
target_link_libraries(danger_display_stabilizer_test PRIVATE elevsafe_tracking_adapter nlohmann_json::nlohmann_json)
add_test(NAME danger_display_stabilizer_test COMMAND danger_display_stabilizer_test)

add_executable(model_device_test tests/model_device_test.cpp)
target_link_libraries(model_device_test PRIVATE elevsafe_model elevsafe_door_simulation)
target_include_directories(model_device_test PRIVATE ../signal_processing/include)
add_test(NAME model_device_test COMMAND model_device_test)
add_executable(tracking_adapter_test tests/tracking_adapter_test.cpp)
target_link_libraries(tracking_adapter_test PRIVATE elevsafe_tracking_adapter elevsafe_websocket elevsafe_door_simulation nlohmann_json::nlohmann_json)
add_test(NAME tracking_adapter_test COMMAND tracking_adapter_test ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/signal_integration.cfg)
add_executable(door_simulation_test tests/door_simulation_test.cpp)
target_link_libraries(door_simulation_test PRIVATE elevsafe_door_simulation elevsafe_websocket nlohmann_json::nlohmann_json)
add_test(NAME door_simulation_test COMMAND door_simulation_test)

add_executable(ab_profile_test tests/ab_profile_test.cpp)
target_link_libraries(ab_profile_test PRIVATE elevsafe_backend_core)
add_test(NAME ab_profile_test COMMAND ab_profile_test)

add_executable(retina_protocol_test
    tests/retina_protocol_test.cpp
)

target_link_libraries(retina_protocol_test PRIVATE elevsafe_backend_core)

add_test(NAME retina_protocol_test COMMAND retina_protocol_test)

add_executable(retina_reconnect_test tests/retina_reconnect_test.cpp)
target_link_libraries(retina_reconnect_test PRIVATE elevsafe_backend_core elevsafe_boost_headers
    elevsafe_tracking_adapter elevsafe_websocket Threads::Threads)
target_compile_definitions(retina_reconnect_test PRIVATE $<$<PLATFORM_ID:Windows>:_WIN32_WINNT=0x0A00>)
add_test(NAME retina_reconnect_test COMMAND retina_reconnect_test)
set_tests_properties(retina_reconnect_test PROPERTIES TIMEOUT 10)
add_test(NAME radar_periodic_publisher_failure_test COMMAND retina_reconnect_test --publisher)
set_tests_properties(radar_periodic_publisher_failure_test PROPERTIES TIMEOUT 15 RUN_SERIAL TRUE)
if(WIN32)
    add_test(NAME radar_reconnect_cli_test COMMAND "$ENV{SystemRoot}/System32/WindowsPowerShell/v1.0/powershell.exe"
        -NoProfile -NonInteractive -Command
        "& ([scriptblock]::Create((Get-Content -LiteralPath '${CMAKE_CURRENT_SOURCE_DIR}/tests/radar_reconnect_fixture.ps1' -Raw -Encoding UTF8))) -BackendExe '$<TARGET_FILE:elevsafe_backend>' -SignalConfig '${CMAKE_CURRENT_SOURCE_DIR}/tests/data/signal_integration.cfg'")
    set_tests_properties(radar_reconnect_cli_test PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
    foreach(initial IN ITEMS CLOSED OPEN UNKNOWN)
        add_test(NAME radar_door_seed_${initial}_test COMMAND "$ENV{SystemRoot}/System32/WindowsPowerShell/v1.0/powershell.exe"
            -NoProfile -NonInteractive -Command
            "& ([scriptblock]::Create((Get-Content -LiteralPath '${CMAKE_CURRENT_SOURCE_DIR}/tests/tracking_radar_fixture.ps1' -Raw -Encoding UTF8))) -BackendExe '$<TARGET_FILE:elevsafe_backend>' -SignalConfig '${CMAKE_CURRENT_SOURCE_DIR}/tests/data/signal_integration.cfg' -SeedInitial ${initial}")
        set_tests_properties(radar_door_seed_${initial}_test PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
    endforeach()
endif()

add_executable(frame_buffer_test
    tests/frame_buffer_test.cpp
)

target_link_libraries(frame_buffer_test PRIVATE elevsafe_backend_core)

add_test(NAME frame_buffer_test COMMAND frame_buffer_test)

add_executable(backend_pipeline_test
    tests/backend_pipeline_test.cpp
)

target_link_libraries(backend_pipeline_test PRIVATE elevsafe_backend_core)

add_test(NAME backend_pipeline_test COMMAND backend_pipeline_test)

add_executable(relative_frame_clock_test
    tests/relative_frame_clock_test.cpp
)

target_link_libraries(relative_frame_clock_test PRIVATE elevsafe_backend_core)

add_test(NAME relative_frame_clock_test COMMAND relative_frame_clock_test)

add_executable(signal_adapter_test tests/signal_adapter_test.cpp)
target_link_libraries(signal_adapter_test PRIVATE elevsafe_signal_adapter)
add_test(NAME signal_adapter_test COMMAND signal_adapter_test)

add_executable(signal_integration_test tests/signal_integration_test.cpp)
target_link_libraries(signal_integration_test PRIVATE elevsafe_signal_adapter)
add_test(NAME signal_integration_test COMMAND signal_integration_test
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/signal_integration.cfg
    ${CMAKE_CURRENT_SOURCE_DIR}/../signal_processing/data/sample/tiny.csv
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/invalid_signal.cfg)
add_test(NAME ab_profile_replay_test COMMAND signal_integration_test --ab-profile
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/signal_integration.cfg
    ${CMAKE_CURRENT_SOURCE_DIR}/../signal_processing/data/sample/tiny.csv)

add_executable(signal_replay_compare tests/signal_replay_compare.cpp)
target_link_libraries(signal_replay_compare PRIVATE elevsafe_signal_adapter)
add_test(NAME signal_replay_compare_self_test COMMAND signal_replay_compare --self-test
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/signal_integration.cfg)
add_test(NAME signal_tcp_compare_self_test COMMAND signal_replay_compare --tcp-self-test
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/signal_integration.cfg)
set_tests_properties(signal_tcp_compare_self_test PROPERTIES TIMEOUT 30)
add_test(NAME signal_background_test COMMAND ${CMAKE_COMMAND}
    -DCOMPARE_EXE=$<TARGET_FILE:signal_replay_compare>
    -DOFF_CONFIG=${CMAKE_CURRENT_SOURCE_DIR}/tests/data/signal_integration.cfg
    -DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/background-self-tests
    -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/signal_background_test.cmake)
set_tests_properties(signal_background_test PROPERTIES TIMEOUT 60)

add_executable(websocket_message_test tests/websocket_message_test.cpp)
target_link_libraries(websocket_message_test PRIVATE elevsafe_websocket nlohmann_json::nlohmann_json)
add_test(NAME websocket_message_test COMMAND websocket_message_test)

add_executable(remote_door_control_test tests/remote_door_control_test.cpp)
target_link_libraries(remote_door_control_test PRIVATE elevsafe_websocket nlohmann_json::nlohmann_json)
add_test(NAME remote_door_control_test COMMAND remote_door_control_test)

add_executable(websocket_server_test tests/websocket_server_test.cpp)
target_link_libraries(websocket_server_test PRIVATE elevsafe_door_simulation elevsafe_websocket elevsafe_boost_headers nlohmann_json::nlohmann_json)
target_compile_options(websocket_server_test PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/bigobj>)
if(WIN32)
    target_compile_definitions(websocket_server_test PRIVATE _WIN32_WINNT=0x0A00)
endif()
add_test(NAME websocket_server_test COMMAND websocket_server_test)
set_tests_properties(websocket_server_test PROPERTIES TIMEOUT 40 RUN_SERIAL TRUE)
add_test(NAME websocket_publisher_shutdown_test COMMAND websocket_server_test --case publisher-shutdown --diagnostics)
set_tests_properties(websocket_publisher_shutdown_test PROPERTIES TIMEOUT 20 RUN_SERIAL TRUE)
add_test(NAME websocket_mock_scenarios_test COMMAND websocket_server_test --case mock-scenarios --diagnostics)
set_tests_properties(websocket_mock_scenarios_test PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
add_test(NAME websocket_door_risk_test COMMAND websocket_server_test --case door-risk-scenarios --diagnostics)
set_tests_properties(websocket_door_risk_test PROPERTIES TIMEOUT 40 RUN_SERIAL TRUE)
add_test(NAME websocket_cli_test COMMAND ${CMAKE_COMMAND}
    -DBACKEND_EXE=$<TARGET_FILE:elevsafe_backend> -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/websocket_cli_test.cmake)
set_tests_properties(websocket_message_test PROPERTIES TIMEOUT 30)
set_tests_properties(websocket_cli_test PROPERTIES TIMEOUT 40)

if(WIN32)
    add_test(NAME tracking_radar_websocket_test COMMAND "$ENV{SystemRoot}/System32/WindowsPowerShell/v1.0/powershell.exe"
        -NoProfile -NonInteractive -Command
        "& ([scriptblock]::Create((Get-Content -LiteralPath '${CMAKE_CURRENT_SOURCE_DIR}/tests/tracking_radar_fixture.ps1' -Raw -Encoding UTF8))) -BackendExe '$<TARGET_FILE:elevsafe_backend>' -SignalConfig '${CMAKE_CURRENT_SOURCE_DIR}/tests/data/signal_integration.cfg'")
    set_tests_properties(tracking_radar_websocket_test PROPERTIES TIMEOUT 25 RUN_SERIAL TRUE)
    add_test(NAME tracking_lost_display_websocket_test COMMAND "$ENV{SystemRoot}/System32/WindowsPowerShell/v1.0/powershell.exe"
        -NoProfile -NonInteractive -Command
        "& ([scriptblock]::Create((Get-Content -LiteralPath '${CMAKE_CURRENT_SOURCE_DIR}/tests/tracking_radar_fixture.ps1' -Raw -Encoding UTF8))) -BackendExe '$<TARGET_FILE:elevsafe_backend>' -SignalConfig '${CMAKE_CURRENT_SOURCE_DIR}/tests/data/signal_integration.cfg' -LostDisplay")
    set_tests_properties(tracking_lost_display_websocket_test PROPERTIES TIMEOUT 25 RUN_SERIAL TRUE)
    add_test(NAME emulator_door_websocket_test COMMAND "$ENV{SystemRoot}/System32/WindowsPowerShell/v1.0/powershell.exe"
        -NoProfile -NonInteractive -Command
        "& ([scriptblock]::Create((Get-Content -LiteralPath '${CMAKE_CURRENT_SOURCE_DIR}/tests/tracking_radar_fixture.ps1' -Raw -Encoding UTF8))) -BackendExe '$<TARGET_FILE:elevsafe_backend>' -SignalConfig '${CMAKE_CURRENT_SOURCE_DIR}/tests/data/signal_integration.cfg' -EmulatorDoorSim")
    set_tests_properties(emulator_door_websocket_test PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE)
    add_test(NAME emulator_door_arbitration_test COMMAND "$ENV{SystemRoot}/System32/WindowsPowerShell/v1.0/powershell.exe"
        -NoProfile -NonInteractive -Command
        "& ([scriptblock]::Create((Get-Content -LiteralPath '${CMAKE_CURRENT_SOURCE_DIR}/tests/tracking_radar_fixture.ps1' -Raw -Encoding UTF8))) -BackendExe '$<TARGET_FILE:elevsafe_backend>' -SignalConfig '${CMAKE_CURRENT_SOURCE_DIR}/tests/data/signal_integration.cfg' -EmulatorDoorSim -DoorArbitration")
    set_tests_properties(emulator_door_arbitration_test PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
    add_test(NAME model_c_safety_test COMMAND "$ENV{SystemRoot}/System32/WindowsPowerShell/v1.0/powershell.exe"
        -NoProfile -NonInteractive -Command
        "& ([scriptblock]::Create((Get-Content -LiteralPath '${CMAKE_CURRENT_SOURCE_DIR}/tests/tracking_radar_fixture.ps1' -Raw -Encoding UTF8))) -BackendExe '$<TARGET_FILE:elevsafe_backend>' -SignalConfig '${CMAKE_CURRENT_SOURCE_DIR}/tests/data/signal_integration.cfg' -EmulatorDoorSim -DoorArbitration -ModelVirtual")
    set_tests_properties(model_c_safety_test PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
    add_test(NAME model_feedback_c_safety_test COMMAND "$ENV{SystemRoot}/System32/WindowsPowerShell/v1.0/powershell.exe"
        -NoProfile -NonInteractive -Command
        "& ([scriptblock]::Create((Get-Content -LiteralPath '${CMAKE_CURRENT_SOURCE_DIR}/tests/tracking_radar_fixture.ps1' -Raw -Encoding UTF8))) -BackendExe '$<TARGET_FILE:elevsafe_backend>' -SignalConfig '${CMAKE_CURRENT_SOURCE_DIR}/tests/data/signal_integration.cfg' -EmulatorDoorSim -DoorArbitration -ModelFeedback")
    set_tests_properties(model_feedback_c_safety_test PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
    add_test(NAME emulator_auto_cycle_test COMMAND "$ENV{SystemRoot}/System32/WindowsPowerShell/v1.0/powershell.exe"
        -NoProfile -NonInteractive -Command
        "& ([scriptblock]::Create((Get-Content -LiteralPath '${CMAKE_CURRENT_SOURCE_DIR}/tests/tracking_radar_fixture.ps1' -Raw -Encoding UTF8))) -BackendExe '$<TARGET_FILE:elevsafe_backend>' -SignalConfig '${CMAKE_CURRENT_SOURCE_DIR}/tests/data/signal_integration.cfg' -EmulatorDoorSim -AutoCycle")
    add_test(NAME emulator_auto_cycle_occupied_test COMMAND "$ENV{SystemRoot}/System32/WindowsPowerShell/v1.0/powershell.exe"
        -NoProfile -NonInteractive -Command
        "& ([scriptblock]::Create((Get-Content -LiteralPath '${CMAKE_CURRENT_SOURCE_DIR}/tests/tracking_radar_fixture.ps1' -Raw -Encoding UTF8))) -BackendExe '$<TARGET_FILE:elevsafe_backend>' -SignalConfig '${CMAKE_CURRENT_SOURCE_DIR}/tests/data/signal_integration.cfg' -EmulatorDoorSim -DoorArbitration -AutoCycle")
    set_tests_properties(emulator_auto_cycle_test emulator_auto_cycle_occupied_test PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE)
    foreach(mode IN ITEMS blocking reconnect emulator idle)
        set(periodic_args -PeriodicSnapshot)
        if(mode STREQUAL "reconnect")
            list(APPEND periodic_args -PeriodicReconnect)
        elseif(mode STREQUAL "emulator")
            list(APPEND periodic_args -EmulatorDoorSim -AutoCycle)
        elseif(mode STREQUAL "idle")
            list(APPEND periodic_args -PeriodicIdle)
        endif()
        list(JOIN periodic_args " " periodic_args)
        add_test(NAME radar_periodic_snapshot_${mode}_test COMMAND "$ENV{SystemRoot}/System32/WindowsPowerShell/v1.0/powershell.exe"
            -NoProfile -NonInteractive -Command
            "& ([scriptblock]::Create((Get-Content -LiteralPath '${CMAKE_CURRENT_SOURCE_DIR}/tests/tracking_radar_fixture.ps1' -Raw -Encoding UTF8))) -BackendExe '$<TARGET_FILE:elevsafe_backend>' -SignalConfig '${CMAKE_CURRENT_SOURCE_DIR}/tests/data/signal_integration.cfg' ${periodic_args}")
        set_tests_properties(radar_periodic_snapshot_${mode}_test PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE)
    endforeach()
endif()

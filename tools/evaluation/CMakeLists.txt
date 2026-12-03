set(ELEVSAFE_EVALUATION_SOURCE_SHA "" CACHE STRING "Source Git SHA for a worktree shared across host OSes")
set(evaluation_source_sha "${ELEVSAFE_EVALUATION_SOURCE_SHA}")
if(NOT evaluation_source_sha)
    find_package(Git REQUIRED)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" rev-parse HEAD
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE evaluation_source_sha
        OUTPUT_STRIP_TRAILING_WHITESPACE
        COMMAND_ERROR_IS_FATAL ANY
    )
endif()
string(LENGTH "${evaluation_source_sha}" sha_length)
if(NOT sha_length EQUAL 40 OR NOT evaluation_source_sha MATCHES "^[0-9a-f]+$")
    message(FATAL_ERROR "Set ELEVSAFE_EVALUATION_SOURCE_SHA to the verified product Git SHA")
endif()

add_executable(pcr_evaluation_runner frame_runner.cpp)
target_link_libraries(pcr_evaluation_runner PRIVATE elevsafe_tracking_adapter nlohmann_json)
target_compile_features(pcr_evaluation_runner PRIVATE cxx_std_20)
target_compile_definitions(pcr_evaluation_runner PRIVATE ELEVSAFE_EVALUATION_SHA="${evaluation_source_sha}"
    ELEVSAFE_EVALUATION_CONFIGURATION="$<CONFIG>")
target_compile_options(pcr_evaluation_runner PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)

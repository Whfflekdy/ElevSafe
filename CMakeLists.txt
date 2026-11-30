cmake_minimum_required(VERSION 3.20)

project(ElevSafe LANGUAGES CXX)

enable_testing()
add_subdirectory(backend)

option(ELEVSAFE_BUILD_EVALUATION "Build the offline PCR evaluation runner" OFF)
if(ELEVSAFE_BUILD_EVALUATION)
    add_subdirectory(tools/evaluation)
endif()

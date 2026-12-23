# Host unit tests (NFR-QA-01): reminder engine, Pomodoro, config parser and
# the bottle-away prompt (FR-HYD-15),
# built with the PC compiler and the Unity test framework. No ESP-IDF needed.
#
#   cmake -S test/host -B build-host-tests -G Ninja
#   cmake --build build-host-tests
#   ctest --test-dir build-host-tests --output-on-failure
cmake_minimum_required(VERSION 3.16)
project(frost_host_tests C CXX)

# ESP-IDF 6 builds C++ as gnu++2b; match it.
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_EXTENSIONS ON)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)

include(FetchContent)
FetchContent_Declare(unity
    GIT_REPOSITORY https://github.com/ThrowTheSwitch/Unity.git
    GIT_TAG v2.6.0
    GIT_SHALLOW TRUE)
# Same cJSON as the firmware (espressif/cjson wraps upstream cJSON).
FetchContent_Declare(cjson
    GIT_REPOSITORY https://github.com/DaveGamble/cJSON.git
    GIT_TAG v1.7.18
    GIT_SHALLOW TRUE)
FetchContent_GetProperties(unity)
if(NOT unity_POPULATED)
    FetchContent_Populate(unity)
endif()
FetchContent_GetProperties(cjson)
if(NOT cjson_POPULATED)
    FetchContent_Populate(cjson)
endif()

set(FW ${CMAKE_CURRENT_SOURCE_DIR}/../../main)

add_library(unity_lib STATIC ${unity_SOURCE_DIR}/src/unity.c)
target_include_directories(unity_lib PUBLIC ${unity_SOURCE_DIR}/src)

add_library(cjson_lib STATIC ${cjson_SOURCE_DIR}/cJSON.c)
target_include_directories(cjson_lib PUBLIC ${cjson_SOURCE_DIR})

# Firmware sources under test, unchanged, with ESP-IDF and hardware stubs.
add_library(frost_logic STATIC
    ${FW}/reminder_engine.cpp
    ${FW}/pomodoro.cpp
    ${FW}/config_parser.cpp
    ${FW}/bottle_away.cpp
    ${FW}/action_log.cpp
    ${FW}/ble_security.cpp
    ${FW}/habit_log.cpp
    ${FW}/fault_detect.cpp
    ${FW}/aura_live.cpp
    stubs/stubs.cpp)
target_include_directories(frost_logic PUBLIC stubs ${FW})
target_link_libraries(frost_logic PUBLIC cjson_lib)
target_compile_options(frost_logic PRIVATE -Wall -Wno-unused-function -Wno-unused-variable)

enable_testing()
foreach(name test_reminder_engine test_pomodoro test_config_parser test_bottle_away test_ble_security test_habit_log test_fault_detect)
    add_executable(${name} ${name}.cpp)
    target_link_libraries(${name} PRIVATE frost_logic unity_lib)
    # time() in the firmware sources reads the fake clock in stubs.cpp.
    target_link_options(${name} PRIVATE -Wl,--wrap=time)
    target_compile_definitions(${name} PRIVATE
        FROST_DEFAULT_CONFIG_PATH="${FW}/assets/default_config.json")
    add_test(NAME ${name} COMMAND ${name})
    # Tests use local time; pin the zone so results do not depend on the runner.
    set_tests_properties(${name} PROPERTIES ENVIRONMENT "TZ=UTC0")
endforeach()

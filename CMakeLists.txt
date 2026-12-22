cmake_minimum_required(VERSION 3.20)
project(jcc LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

# The DEV_TAO_VM client library is built /MT; every target must match it.
if(MSVC)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  add_compile_options(/utf-8 /W4 /permissive-)
endif()

option(JCC_WITH_SDK "Link the DEV_TAO_VM kernel driver SDK" ON)
set(JCC_SDK_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/sdk/dev_tao_vm_2.4.5)

add_library(jcc_core STATIC
  src/drv/drv_mock.cpp
  src/drv/drv_sdk.cpp
  src/mem/mem.cpp
)
target_include_directories(jcc_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)

if(JCC_WITH_SDK AND EXISTS ${JCC_SDK_DIR}/lib/DEV_TAO_CLIENT_LIB.lib)
  message(STATUS "jcc: linking DEV_TAO_VM SDK from ${JCC_SDK_DIR}")
  target_compile_definitions(jcc_core PRIVATE JCC_WITH_SDK=1)
  target_include_directories(jcc_core PRIVATE ${JCC_SDK_DIR}/include)
  target_link_libraries(jcc_core PUBLIC ${JCC_SDK_DIR}/lib/DEV_TAO_CLIENT_LIB.lib)
  target_link_libraries(jcc_core PUBLIC advapi32 winhttp bcrypt user32)
else()
  message(STATUS "jcc: building without the SDK (stub driver only)")
endif()

add_library(jcc_counter STATIC
  src/counter/pool.cpp
  src/auto/picker.cpp
)
target_include_directories(jcc_counter PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(jcc_counter PUBLIC jcc_core)

enable_testing()

add_executable(jcc_selftest tests/selftest.cpp)
target_link_libraries(jcc_selftest PRIVATE jcc_core)
add_test(NAME selftest COMMAND jcc_selftest)

add_executable(jcc_countertest tests/countertest.cpp)
target_link_libraries(jcc_countertest PRIVATE jcc_counter)
add_test(NAME countertest
         COMMAND jcc_countertest ${CMAKE_CURRENT_SOURCE_DIR}/data/table.sample.txt)

add_executable(jcc_probe tools/probe.cpp)
target_link_libraries(jcc_probe PRIVATE jcc_core)

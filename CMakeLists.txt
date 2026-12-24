cmake_minimum_required(VERSION 3.20)
project(jcc LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

# SDK static library is built with /MT. Unify ALL configurations to MultiThreaded (/MT, including Debug)
# to eliminate LNK2038 RuntimeLibrary mismatches (ADR-007, docs/00 section 6).
if(MSVC)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
  add_compile_options(/utf-8 /W4 /permissive-)
endif()

option(JCC_WITH_SDK "Build resident jcc_drv_host and isolated SDK research library" ON)
option(JCC_WITH_INLINE_SDK_KEY "Allow compile-time sdk_key.h fallback for SDK key (default OFF; prefer env/file)" OFF)
option(JCC_ENABLE_MAP "Generate /MAP link maps for production targets" ON)

set(JCC_SDK_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/sdk/dev_tao_vm_2.4.5)
set(JCC_SDK_LIB ${JCC_SDK_DIR}/lib/DEV_TAO_CLIENT_LIB.lib)

# ---------------------------------------------------------------------------
# jcc_core_read: narrow IReadBackend + host file-queue read client + read-only mem/il2cpp/game binding.
# Links NO SDK static library, contains NO mock driver, NO write/writePhysical, NO ReadProcessMemory.
# ---------------------------------------------------------------------------
add_library(jcc_core_read STATIC
  src/drv/host_client_read_backend.cpp
  src/drv/process_identity_win.cpp
  src/mem/mem.cpp
  src/il2cpp/il2cpp_runtime.cpp
  src/game/game_reader.cpp
  src/game/snapshot_json.cpp
)
target_include_directories(jcc_core_read PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)

# ---------------------------------------------------------------------------
# jcc_counter: pure card-pool / probability / ruleset catalog / picker logic. Links nothing OS-specific.
# ---------------------------------------------------------------------------
add_library(jcc_counter STATIC
  src/counter/pool.cpp
  src/counter/probability.cpp
  src/counter/id_catalog.cpp
  src/counter/static_tables.cpp
  src/auto/picker.cpp
  src/game/counter_adapter.cpp
)
target_include_directories(jcc_counter PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)

# ---------------------------------------------------------------------------
# jcc_app_lib: Observe/Advise controller (no input backend, no SDK).
# ---------------------------------------------------------------------------
add_library(jcc_app_lib STATIC
  src/app/runtime_controller.cpp
)
target_include_directories(jcc_app_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(jcc_app_lib PUBLIC jcc_core_read jcc_counter)

# ---------------------------------------------------------------------------
# Production binaries (pure read-only, no SDK link)
# ---------------------------------------------------------------------------
add_executable(jcc src/app/cli_main.cpp)
target_link_libraries(jcc PRIVATE jcc_app_lib jcc_core_read jcc_counter)

add_executable(jcc_probe tools/probe.cpp)
target_link_libraries(jcc_probe PRIVATE jcc_core_read)

if(MSVC AND JCC_ENABLE_MAP)
  target_link_options(jcc PRIVATE /MAP)
  target_link_options(jcc_probe PRIVATE /MAP)
endif()

if(MSVC)
  target_sources(jcc PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/app/client.manifest)
  target_sources(jcc_probe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/app/client.manifest)
endif()

# ---------------------------------------------------------------------------
# SDK / resident host targets (isolated from jcc / jcc_probe / unit tests)
# ---------------------------------------------------------------------------
if(JCC_WITH_SDK AND EXISTS ${JCC_SDK_LIB})
  message(STATUS "jcc: building resident host jcc_drv_host with DEV_TAO_VM SDK")

  add_executable(jcc_drv_host tools/drv_host.cpp)
  target_include_directories(jcc_drv_host PRIVATE ${JCC_SDK_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_compile_definitions(jcc_drv_host PRIVATE JCC_WITH_SDK=1)
  if(JCC_WITH_INLINE_SDK_KEY)
    target_compile_definitions(jcc_drv_host PRIVATE JCC_WITH_INLINE_SDK_KEY=1)
  endif()
  target_link_libraries(jcc_drv_host PRIVATE ${JCC_SDK_LIB} advapi32 winhttp bcrypt user32)
  if(MSVC)
    target_sources(jcc_drv_host PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/app/drv_host.manifest)
    target_link_options(jcc_drv_host PRIVATE "/MANIFESTUAC:level='requireAdministrator' uiAccess='false'")
  endif()

  # Legacy writable Driver kept only in isolated research static library (never linked by prod/tests).
  add_library(jcc_sdk_research STATIC
    src/drv/drv_sdk.cpp
    src/drv/drv_mock.cpp
  )
  target_include_directories(jcc_sdk_research PRIVATE ${JCC_SDK_DIR}/include)
  target_include_directories(jcc_sdk_research PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_compile_definitions(jcc_sdk_research PRIVATE JCC_WITH_SDK=1)
  if(JCC_WITH_INLINE_SDK_KEY)
    target_compile_definitions(jcc_sdk_research PRIVATE JCC_WITH_INLINE_SDK_KEY=1)
  endif()
  target_link_libraries(jcc_sdk_research PRIVATE ${JCC_SDK_LIB} advapi32 winhttp bcrypt user32)
else()
  message(STATUS "jcc: SDK/host targets disabled (JCC_WITH_SDK=OFF or SDK lib missing)")
endif()

# ---------------------------------------------------------------------------
# Offline tests — all link jcc_core_read and/or jcc_counter (NEVER link real SDK)
# ---------------------------------------------------------------------------
enable_testing()
find_package(Python3 COMPONENTS Interpreter QUIET)

function(jcc_add_test_exe target source)
  add_executable(${target} ${source})
  target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/tests)
endfunction()

jcc_add_test_exe(jcc_selftest tests/selftest.cpp)
target_link_libraries(jcc_selftest PRIVATE jcc_core_read)
add_test(NAME selftest COMMAND jcc_selftest)
set_tests_properties(selftest PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

jcc_add_test_exe(jcc_countertest tests/countertest.cpp)
target_link_libraries(jcc_countertest PRIVATE jcc_counter)
add_test(NAME countertest COMMAND jcc_countertest ${CMAKE_CURRENT_SOURCE_DIR}/data/table.sample.txt)
set_tests_properties(countertest PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

jcc_add_test_exe(jcc_counter_model_test tests/counter_model_test.cpp)
target_link_libraries(jcc_counter_model_test PRIVATE jcc_counter)
add_test(NAME counter_model_test COMMAND jcc_counter_model_test)
set_tests_properties(counter_model_test PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

jcc_add_test_exe(jcc_id_catalog_test tests/id_catalog_test.cpp)
target_link_libraries(jcc_id_catalog_test PRIVATE jcc_counter)
add_test(NAME id_catalog_test COMMAND jcc_id_catalog_test)
set_tests_properties(id_catalog_test PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

jcc_add_test_exe(jcc_read_backend_test tests/read_backend_test.cpp)
target_link_libraries(jcc_read_backend_test PRIVATE jcc_core_read)
add_test(NAME read_backend_test COMMAND jcc_read_backend_test)
set_tests_properties(read_backend_test PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

jcc_add_test_exe(jcc_il2cpp_test tests/il2cpp_test.cpp)
target_link_libraries(jcc_il2cpp_test PRIVATE jcc_core_read)
add_test(NAME il2cpp_test COMMAND jcc_il2cpp_test)
set_tests_properties(il2cpp_test PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

jcc_add_test_exe(jcc_game_test tests/game_test.cpp)
target_link_libraries(jcc_game_test PRIVATE jcc_core_read jcc_counter)
add_test(NAME game_test COMMAND jcc_game_test)
set_tests_properties(game_test PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

jcc_add_test_exe(jcc_app_test tests/app_test.cpp)
target_link_libraries(jcc_app_test PRIVATE jcc_app_lib jcc_core_read jcc_counter)
add_test(NAME app_test COMMAND jcc_app_test)
set_tests_properties(app_test PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

jcc_add_test_exe(jcc_static_tables_test tests/static_tables_test.cpp)
target_link_libraries(jcc_static_tables_test PRIVATE jcc_counter)
add_test(NAME static_tables_test COMMAND jcc_static_tables_test)
set_tests_properties(static_tables_test PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

# Probe CLI exit-code regressions (mock mode needs no driver/host).
add_test(NAME probe_mock_ok COMMAND jcc_probe --mock)
set_tests_properties(probe_mock_ok PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

add_test(NAME probe_mock_self_name_ok COMMAND jcc_probe --mock --name jcc_probe.exe)
set_tests_properties(probe_mock_self_name_ok PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

add_test(NAME probe_mock_bad_name_rejected COMMAND jcc_probe --mock --name nonexistent_jcc_probe_target.exe)
set_tests_properties(probe_mock_bad_name_rejected PROPERTIES WILL_FAIL TRUE WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

add_test(NAME probe_mock_failed_read_nonzero COMMAND jcc_probe --mock --read 0x1 64)
set_tests_properties(probe_mock_failed_read_nonzero PROPERTIES WILL_FAIL TRUE WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

add_test(NAME probe_cli_key_rejected COMMAND jcc_probe --mock --key dummy_key_should_not_be_on_argv)
set_tests_properties(probe_cli_key_rejected PROPERTIES WILL_FAIL TRUE WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

if(Python3_Interpreter_FOUND)
  add_test(NAME audit_production_binaries
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/audit_binary.py
      --build-dir ${CMAKE_BINARY_DIR}
      --out-dir ${CMAKE_BINARY_DIR}/audit
      --exe $<TARGET_FILE:jcc>
      --exe $<TARGET_FILE:jcc_probe>)
  set_tests_properties(audit_production_binaries PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

  add_test(NAME ruleset_crosscheck
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/verify_ruleset_crosscheck.py)
  set_tests_properties(ruleset_crosscheck PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} RUN_SERIAL TRUE)

  add_test(NAME probability_realdata_crosscheck
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/verify_probability_realdata.py)
  set_tests_properties(probability_realdata_crosscheck PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} RUN_SERIAL TRUE)

  set_tests_properties(audit_production_binaries PROPERTIES RUN_SERIAL TRUE)
endif()

add_test(NAME jcc_cli_help COMMAND jcc --help)
set_tests_properties(jcc_cli_help PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

add_test(NAME jcc_self_check COMMAND jcc --self-check)
set_tests_properties(jcc_self_check PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

add_test(NAME jcc_replay_real_fixture
  COMMAND jcc --replay ${CMAKE_CURRENT_SOURCE_DIR}/data/replays/S20-19.19.3/prep_window_a_b.json)
set_tests_properties(jcc_replay_real_fixture PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

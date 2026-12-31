cmake_minimum_required(VERSION 3.20)

project(paymeback VERSION 0.1.0 LANGUAGES C CXX)

if(NOT WIN32)
    message(FATAL_ERROR "paymeback targets Windows x86_64 only")
endif()
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "paymeback requires a 64-bit (x86_64) toolchain")
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(PAYMEBACK_CORE_SOURCES
    loader/config.c
    loader/backend.c
    loader/vfs.c
    shims/shim_log.c
    shims/shim_jni.c
    shims/shim_android.c
    shims/shim_vfs.c
    loader/missing_syms.c
)

add_library(paymeback_core STATIC ${PAYMEBACK_CORE_SOURCES})
target_include_directories(paymeback_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/loader"
    "${CMAKE_CURRENT_SOURCE_DIR}/shims"
)
target_compile_definitions(paymeback_core PUBLIC
    _CRT_SECURE_NO_WARNINGS
    NOMINMAX
)
if(MSVC)
    target_compile_options(paymeback_core PRIVATE /W4 /utf-8)
endif()

add_executable(paymeback loader/main.c)
target_link_libraries(paymeback PRIVATE paymeback_core)
target_compile_definitions(paymeback PRIVATE
    _CRT_SECURE_NO_WARNINGS
    NOMINMAX
)
if(MSVC)
    target_compile_options(paymeback PRIVATE /W4 /utf-8)
endif()

set(PAYMEBACK_RUNTIME_DIR "${CMAKE_BINARY_DIR}/bin")
set_target_properties(paymeback PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${PAYMEBACK_RUNTIME_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${PAYMEBACK_RUNTIME_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${PAYMEBACK_RUNTIME_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${PAYMEBACK_RUNTIME_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${PAYMEBACK_RUNTIME_DIR}"
)

enable_testing()

add_executable(test_config tests/test_config.c)
target_link_libraries(test_config PRIVATE paymeback_core)
target_compile_definitions(test_config PRIVATE PB_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
if(MSVC)
    target_compile_options(test_config PRIVATE /W4 /utf-8)
endif()
set_target_properties(test_config PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${PAYMEBACK_RUNTIME_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${PAYMEBACK_RUNTIME_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${PAYMEBACK_RUNTIME_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${PAYMEBACK_RUNTIME_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${PAYMEBACK_RUNTIME_DIR}"
)
add_test(NAME test_config COMMAND test_config)

add_executable(test_vfs tests/test_vfs.c)
target_link_libraries(test_vfs PRIVATE paymeback_core)
if(MSVC)
    target_compile_options(test_vfs PRIVATE /W4 /utf-8)
endif()
set_target_properties(test_vfs PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${PAYMEBACK_RUNTIME_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${PAYMEBACK_RUNTIME_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${PAYMEBACK_RUNTIME_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${PAYMEBACK_RUNTIME_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${PAYMEBACK_RUNTIME_DIR}"
)
add_test(NAME test_vfs COMMAND test_vfs)

add_test(
    NAME smoke_load
    COMMAND "${CMAKE_COMMAND}"
        "-DPAYMEBACK_EXE=$<TARGET_FILE:paymeback>"
        "-DTEST_DIR=${CMAKE_BINARY_DIR}/smoke_work"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/smoke_load.cmake"
)

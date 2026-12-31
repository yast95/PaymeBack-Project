# Smoke test for paymeback.exe with no extracted/ directory present.
# Invoked by CTest as:
#   cmake -DPAYMEBACK_EXE=<exe> -DTEST_DIR=<work-dir> -P tests/smoke_load.cmake

if(NOT DEFINED PAYMEBACK_EXE)
    message(FATAL_ERROR "PAYMEBACK_EXE is not defined")
endif()
if(NOT DEFINED TEST_DIR)
    message(FATAL_ERROR "TEST_DIR is not defined")
endif()

file(REMOVE_RECURSE "${TEST_DIR}")
file(MAKE_DIRECTORY "${TEST_DIR}")

execute_process(
    COMMAND "${PAYMEBACK_EXE}"
    WORKING_DIRECTORY "${TEST_DIR}"
    RESULT_VARIABLE run_result
    OUTPUT_VARIABLE run_stdout
    ERROR_VARIABLE run_stderr
    TIMEOUT 30
)

if(NOT run_result EQUAL 0)
    message(FATAL_ERROR
        "paymeback.exe exited with ${run_result}\n"
        "stdout:\n${run_stdout}\n"
        "stderr:\n${run_stderr}")
endif()

if(NOT EXISTS "${TEST_DIR}/paymeback.log")
    message(FATAL_ERROR "paymeback.log was not created in ${TEST_DIR}")
endif()
if(EXISTS "${TEST_DIR}/paymeback_assets.log")
    message(FATAL_ERROR "paymeback_assets.log must not be created when log_assets=0")
endif()

file(READ "${TEST_DIR}/paymeback.log" log_text)
file(READ "${TEST_DIR}/paymeback.log" log_text_again)
if(NOT log_text STREQUAL log_text_again)
    message(FATAL_ERROR "paymeback.log read was not stable")
endif()

set(required_log_lines
    "[INIT] paymeback loader starting"
    "logging ready"
    "[CONFIG] file=paymeback.ini"
    "[CONFIG] width=1920 height=1080 borderless=0 swap_interval=1 sharpen=0 contrast=1.00 log_assets=0"
    "[VFS] mods/ overlay enabled"
    "[SHIM] module=shim_log symbols=3"
    "[SHIM] module=shim_jni symbols=0"
    "[SHIM] module=shim_android symbols=35"
    "[SHIM] module=shim_vfs symbols=2"
    "[UNIMPL] __sF"
    "[UNIMPL] SL_IID_ENGINE"
    "[BACKEND] configured=auto selected=unavailable"
    "[EXTRACT] missing directory"
    "extracted"
    "[EXIT] clean exit: extraction required"
    "[EXIT] diagnostics flushed"
)

foreach(needle IN LISTS required_log_lines)
    string(FIND "${log_text}" "${needle}" found_at)
    if(found_at EQUAL -1)
        message(FATAL_ERROR "paymeback.log is missing required text: ${needle}\n--- log ---\n${log_text}")
    endif()
endforeach()

string(REGEX MATCH "registered [1-9][0-9]* missing-symbol trampolines" trampoline_match "${log_text}")
if(trampoline_match STREQUAL "")
    message(FATAL_ERROR "paymeback.log does not report trampoline registration\n--- log ---\n${log_text}")
endif()
string(REGEX MATCH "registered [1-9][0-9]* implemented shim symbols" shim_match "${log_text}")
if(shim_match STREQUAL "")
    message(FATAL_ERROR "paymeback.log does not report implemented shim symbols\n--- log ---\n${log_text}")
endif()

string(FIND "${run_stderr}" "[EXTRACT] missing directory" stderr_extract)
if(stderr_extract EQUAL -1)
    message(FATAL_ERROR "stderr is missing the extraction diagnostic\n--- stderr ---\n${run_stderr}")
endif()
string(FIND "${run_stderr}" "[SHIM] registered" stderr_shim)
if(stderr_shim EQUAL -1)
    message(FATAL_ERROR "stderr is missing trampoline registration logs\n--- stderr ---\n${run_stderr}")
endif()

if(EXISTS "${TEST_DIR}/extracted")
    message(FATAL_ERROR "smoke run must not create extracted/")
endif()

message(STATUS "smoke_load: logging, trampoline registration, and clean missing-extraction exit verified")

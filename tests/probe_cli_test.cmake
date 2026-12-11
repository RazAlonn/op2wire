if(NOT DEFINED PROBE_EXE)
    message(FATAL_ERROR "PROBE_EXE must be specified")
endif()

function(expect_cli_case case_name expected_rc expected_stderr_substr)
    execute_process(
        COMMAND "${PROBE_EXE}" ${ARGN}
        RESULT_VARIABLE rc
        OUTPUT_VARIABLE out_txt
        ERROR_VARIABLE err_txt
    )
    if(NOT rc EQUAL expected_rc)
        message(FATAL_ERROR
            "[${case_name}] expected exit code ${expected_rc}, got ${rc}\n"
            "stdout: ${out_txt}\nstderr: ${err_txt}")
    endif()
    if(NOT expected_stderr_substr STREQUAL "")
        string(FIND "${err_txt}" "${expected_stderr_substr}" found_idx)
        if(found_idx EQUAL -1)
            message(FATAL_ERROR
                "[${case_name}] expected stderr containing '${expected_stderr_substr}', got:\n${err_txt}")
        endif()
    endif()
endfunction()

# B17: 32-bit unsigned multiplication overflow on k/K suffix must be rejected.
expect_cli_case("B17_overflow_zero_wrap" 2 "Invalid bitrate: 536870912k" listen 536870912k 1)
expect_cli_case("B17_overflow_nonzero_wrap" 2 "Invalid bitrate: 4294968k" listen 4294968k bad)
expect_cli_case("B17_suffix_only" 2 "Invalid bitrate: k" listen k 1)
expect_cli_case("B17_zero_k" 2 "Invalid bitrate: 0k" listen 0k 1)

# B20: Extra arguments and unknown flags must be rejected with usage error (exit 2).
expect_cli_case("B20_probe_extra_flag" 2 "Usage:" probe --unexpected-flag)
expect_cli_case("B20_vbatt_extra_arg" 2 "Usage:" vbatt 250k)
expect_cli_case("B20_listen_extra_arg" 2 "Usage:" listen 500k 5 --extra)
expect_cli_case("B20_unknown_cmd" 2 "Usage:" --unknown)

message(STATUS "openport2_probe_cli_tests: ALL PASSED")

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

function(expect_cli_stdout_case case_name expected_rc expected_stdout_substr)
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
    if(NOT expected_stdout_substr STREQUAL "")
        string(FIND "${out_txt}" "${expected_stdout_substr}" found_idx)
        if(found_idx EQUAL -1)
            message(FATAL_ERROR
                "[${case_name}] expected stdout containing '${expected_stdout_substr}', got:\n${out_txt}")
        endif()
    endif()
endfunction()

# Probe smoke checks (default subcommand and explicit probe subcommand).
expect_cli_stdout_case("probe_default_smoke" 0 "summary: ")
expect_cli_stdout_case("probe_explicit_smoke" 0 "summary: " probe)

# B17: 32-bit unsigned multiplication overflow on k/K suffix and invalid bitrates must be rejected.
expect_cli_case("B17_overflow_zero_wrap" 2 "Invalid bitrate: 536870912k" listen 536870912k 1)
expect_cli_case("B17_overflow_nonzero_wrap" 2 "Invalid bitrate: 4294968k" listen 4294968k bad)
expect_cli_case("B17_suffix_only" 2 "Invalid bitrate: k" listen k 1)
expect_cli_case("B17_zero_k" 2 "Invalid bitrate: 0k" listen 0k 1)
expect_cli_case("bitrate_zero" 2 "Invalid bitrate: 0" listen 0 1)
expect_cli_case("bitrate_negative" 2 "Invalid bitrate: -500" listen -500 1)
expect_cli_case("bitrate_bad_suffix" 2 "Invalid bitrate: 500m" listen 500m 1)

# Listen duration validation.
expect_cli_case("duration_zero" 2 "Invalid duration: 0" listen 500k 0)
expect_cli_case("duration_negative" 2 "Invalid duration: -1" listen 500k -1)
expect_cli_case("duration_non_numeric" 2 "Invalid duration: abc" listen 500k abc)
expect_cli_case("duration_trailing_suffix" 2 "Invalid duration: 5s" listen 500k 5s)
expect_cli_case("duration_uint32_overflow" 2 "Invalid duration: 4294967296" listen 500k 4294967296)

# B20: Extra arguments and unknown flags must be rejected with usage error (exit 2).
expect_cli_case("B20_probe_extra_flag" 2 "Usage:" probe --unexpected-flag)
expect_cli_case("B20_vbatt_extra_arg" 2 "Usage:" vbatt 250k)
expect_cli_case("B20_listen_extra_arg" 2 "Usage:" listen 500k 5 --extra)
expect_cli_case("B20_unknown_cmd" 2 "Usage:" --unknown)

# #18: Stdout write/flush failure must return exit code 1 with a diagnostic on stderr.
if(UNIX AND EXISTS "/dev/full")
    execute_process(
        COMMAND "${PROBE_EXE}" probe
        RESULT_VARIABLE full_rc
        OUTPUT_FILE "/dev/full"
        ERROR_VARIABLE full_err
    )
    if(NOT full_rc EQUAL 1)
        message(FATAL_ERROR
            "[stdout_dev_full] expected exit code 1 when stdout fails, got ${full_rc}\n"
            "stderr: ${full_err}")
    endif()
    string(FIND "${full_err}" "Failed to write standard output" full_found_idx)
    if(full_found_idx EQUAL -1)
        message(FATAL_ERROR
            "[stdout_dev_full] expected stderr containing 'Failed to write standard output', got:\n${full_err}")
    endif()
endif()

message(STATUS "openport2_probe_cli_tests: ALL PASSED")

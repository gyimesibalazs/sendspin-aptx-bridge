# Run a program with stdin and stdout redirected to files.
#
#   cmake -DPROGRAM=<exe> [-DARGS=<a;b;c>] -DINPUT=<file> -DOUTPUT=<file> -P run_stdio.cmake
#
# Fails if the program exits non-zero.

foreach(var PROGRAM INPUT OUTPUT)
    if(NOT DEFINED ${var})
        message(FATAL_ERROR "run_stdio.cmake: ${var} not set")
    endif()
endforeach()

execute_process(
    COMMAND "${PROGRAM}" ${ARGS}
    INPUT_FILE "${INPUT}"
    OUTPUT_FILE "${OUTPUT}"
    ERROR_VARIABLE err
    RESULT_VARIABLE rc)

if(NOT rc EQUAL 0)
    message(FATAL_ERROR "${PROGRAM} ${ARGS} failed (${rc}): ${err}")
endif()
file(SIZE "${OUTPUT}" size)
message(STATUS "${PROGRAM} ${ARGS}: wrote ${size} bytes to ${OUTPUT}")

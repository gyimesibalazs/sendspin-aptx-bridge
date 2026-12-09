# Check that a linked binary does not contain given symbols, e.g. to prove
# that --gc-sections dropped code the program never calls. PRESENT lists
# symbols that must be there, so a stripped binary cannot pass by accident.
# Symbol lists are comma separated.
#
#   cmake -DNM=<nm> -DBINARY=<file> -DABSENT=<a,b> -DPRESENT=<c,d> -P check_symbols.cmake

string(REPLACE "," ";" PRESENT "${PRESENT}")
string(REPLACE "," ";" ABSENT "${ABSENT}")

execute_process(
    COMMAND "${NM}" "${BINARY}"
    OUTPUT_VARIABLE syms
    RESULT_VARIABLE rc)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "${NM} ${BINARY} failed (${rc})")
endif()

set(errors "")
foreach(sym IN LISTS PRESENT)
    if(NOT syms MATCHES "[ \t]${sym}\n")
        list(APPEND errors "missing ${sym}")
    endif()
endforeach()
foreach(sym IN LISTS ABSENT)
    if(syms MATCHES "[ \t]${sym}\n")
        list(APPEND errors "unexpected ${sym}")
    endif()
endforeach()

if(errors)
    message(FATAL_ERROR "${BINARY}: ${errors}")
endif()
message(STATUS "${BINARY}: present [${PRESENT}], absent [${ABSENT}]")

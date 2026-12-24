# ctest's loopback: one 10-second ctoy match on this computer, `ctoy host | ctoy join -`.
# Pass: both END lines say result, with the same number of checkpoints equal and the same receipt id.
# -DCTOY= -DTOY= -DDIR= (work folder), -DEMU= (optional, e.g. wine for a cross build).
file(REMOVE "${DIR}/loop.omr" "${DIR}/loop-a.omr" "${DIR}/loop-b.omr")
execute_process(COMMAND ${EMU} ${TOY} make loop.omr 42 600 WORKING_DIRECTORY ${DIR} RESULT_VARIABLE r)
if(r)
  message(FATAL_ERROR "toy make: ${r}")
endif()
execute_process(COMMAND ${EMU} ${CTOY} host loop.omr loop-a.omr
                COMMAND ${EMU} ${CTOY} join - loop.omr 1 loop-b.omr
                WORKING_DIRECTORY ${DIR} OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 120)
string(REPLACE "\r" "" out "${out}")
message("${out}${err}")
string(REGEX MATCHALL "END [^\n]*" ends "${out}")
list(LENGTH ends n)
if(NOT n EQUAL 2)
  message(FATAL_ERROR "want two END lines, got ${n}")
endif()
list(GET ends 0 a)
list(GET ends 1 b)
if(NOT a STREQUAL b OR NOT a MATCHES "^END result, [1-9][0-9]* checkpoints equal, receipt complete [0-9a-f]+$")
  message(FATAL_ERROR "the two sides differ or did not finish")
endif()

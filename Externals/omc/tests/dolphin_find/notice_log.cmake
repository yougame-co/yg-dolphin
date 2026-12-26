# Compare the complete sequence so a missed, duplicated or split notice fails.
set(ENV{OMC_KIT_LOG} 1)
execute_process(COMMAND "${FIND}" --notices RESULT_VARIABLE result ERROR_VARIABLE log)
if(NOT result EQUAL 0 OR log MATCHES "private|second line|Try later")
  message(FATAL_ERROR "Notice fixture failed or leaked library text")
endif()
string(REGEX MATCHALL "\\[omc-kit\\] notice: [^\r\n]*" lines "${log}")
list(JOIN lines "\n" actual)
set(expected [=[[omc-kit] notice: Looking for an opponent...
[omc-kit] notice: [redacted]
[omc-kit] notice: [redacted]
[omc-kit] notice: Couldn't reach the other player. Searching again...
[omc-kit] notice: Stopped searching.
[omc-kit] notice: Looking for an opponent...
[omc-kit] notice: [redacted]
[omc-kit] notice: Looking for an opponent...
[omc-kit] notice: Couldn't reach the other player. Try again
[omc-kit] notice: Looking for an opponent...
[omc-kit] notice: The other player left. Searching again...
[omc-kit] notice: Stopped searching.]=])
if(NOT actual STREQUAL expected)
  message(FATAL_ERROR "Unexpected notice sequence:\n${actual}")
endif()

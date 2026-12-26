# A refusal gets one reason code. Untrusted error strings and display names stay out.
set(ENV{OMC_KIT_LOG} 1)
if(DEFINED STDIO)
  execute_process(COMMAND "${STDIO}" --no-slug RESULT_VARIABLE result ERROR_VARIABLE log)
  string(REGEX MATCHALL "shared search: [^\r\n]*" lines "${log}")
  if(NOT result EQUAL 0 OR NOT lines STREQUAL "shared search: no_slug")
    message(FATAL_ERROR "Missing listing must give exactly one notice and one reason")
  endif()
  return()
endif()
if(DEFINED ROOM)
  execute_process(COMMAND "${ROOM}" ${MODE} RESULT_VARIABLE result ERROR_VARIABLE log)
  if(NOT result EQUAL 0)
    message(FATAL_ERROR "Typed room fixture failed:\n${log}")
  endif()
  string(TOLOWER "${log}" log)
  if(log MATCHES "abc-?123|example#123|riley42|untrusted detail|def-?456|site words|come back")
    message(FATAL_ERROR "A typed room join logged its code, a name or library text")
  endif()
  if(NOT log MATCHES "join: a room code, 6 characters")
    message(FATAL_ERROR "Missing the typed room log line")
  endif()
  return()
endif()
execute_process(COMMAND "${FIND}" --refusals RESULT_VARIABLE result ERROR_VARIABLE log)
if(NOT result EQUAL 0 OR log MATCHES "untrusted detail|Example#123|Alex731|Riley42")
  message(FATAL_ERROR "Guest refusal fixture failed or leaked library text")
endif()
if(NOT log MATCHES "shared handoff route=guest player_name=no")
  message(FATAL_ERROR "Guest replacing Player is still a placeholder")
endif()
foreach(fields "account player_name=no" "guest player_name=yes" "private_guest player_name=yes")
  if(NOT log MATCHES "shared request route=${fields}")
    message(FATAL_ERROR "Missing shared route or display-name flag")
  endif()
endforeach()
string(REGEX MATCHALL "shared search: [^\r\n]*" lines "${log}")
list(JOIN lines "\n" actual)
set(expected [=[shared search: offline
shared search: busy
shared search: multiplayer_off
shared search: matchmaking_paused
shared search: no_pool
shared search: no_slug
shared search: signed_out
shared search: other
shared search: other
shared search: library_old
shared search: offline no_broker_guest]=])
if(NOT actual STREQUAL expected)
  message(FATAL_ERROR "Unexpected shared search reason sequence")
endif()

# YouGame's game SDK (MIT): single-file C headers.
add_library(yougame INTERFACE)
target_include_directories(yougame SYSTEM INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})

if(ENABLE_TESTS)
  set(YGONLINE_RECEIPTS_TEST ON)
  set(YGONLINE_REPLAYS_TEST ON)
  # The offline POSIX tests need only headers, including on systems without a curl SDK.
  if(NOT WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../curl/curl/include/curl/curl.h")
    set(CURL_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../curl/curl/include")
  endif()
endif()
if(WIN32 OR ENABLE_TESTS)
  add_subdirectory(online EXCLUDE_FROM_ALL)
endif()

if(WIN32)
  target_link_libraries(yougame INTERFACE advapi32 shell32 ole32)
  # Sign-in and online play with no YouGame app running: yougame_online.dll, which lands next to the
  # program. Only looked for when the program starts, so the program runs without it.
  add_dependencies(yougame yougame_online)
endif()

if(ENABLE_TESTS AND NOT MSVC)
  # The library uses exceptions and has its own warning policy.
  foreach(target ygonline_test_core receipts_test replays_test)
    target_compile_options(${target} PRIVATE -fexceptions -Wno-error)
  endforeach()
endif()

# The game's listing (yougame.co/g/<slug>) for a copy the YouGame app didn't start.
set(YOUGAME_GAME_SLUG "project-rollback" CACHE STRING "The game's YouGame listing")
option(YOUGAME_STAGING "Use YouGame's test site and test app instead of the live ones" OFF)
target_compile_definitions(yougame INTERFACE
  YOUGAME_GAME_SLUG="${YOUGAME_GAME_SLUG}"
  YOUGAME_STAGING=$<BOOL:${YOUGAME_STAGING}>
)

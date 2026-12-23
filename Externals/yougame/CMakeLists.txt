# YouGame's game SDK (MIT): single-file C headers.
add_library(yougame INTERFACE)
target_include_directories(yougame SYSTEM INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})

# Embed already owns stdin and moved protocol output off stdout. Give only Orca's
# implementation a stdio worker hook and the existing immediate controller callback.
# Keep the shipped headers, host ABI and online library untouched.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/yougame.h")
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/yougame.h" sdk)
function(orca_sdk_hook signature hook)
  string(FIND "${sdk}" "${signature}" at)
  if(at EQUAL -1)
    message(FATAL_ERROR "Review Orca's YouGame integration: missing ${signature}")
  endif()
  string(REPLACE "${signature}" "${signature}\n  ${hook}" sdk "${sdk}")
  set(sdk "${sdk}" PARENT_SCOPE)
endfunction()
# Tests supplying a local host must never discover a real desktop app.
orca_sdk_hook("yg__conn_open(int staging, yg__conn *c) {" "if (Omc::YouGame::s_injected_host) return 0;")
orca_sdk_hook("yg__stdio_main(void *arg) {" "if (Omc::YouGame::EmbeddedStdio()) return 0;")
orca_sdk_hook("yg__post_line(void *ctx, char *line, size_t len) {" "if (Omc::YouGame::TakePadLine({line, len})) return;")
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/orca_yougame.h" CONTENT "${sdk}" @ONLY)
target_include_directories(yougame SYSTEM INTERFACE "${CMAKE_CURRENT_BINARY_DIR}")

if(WIN32 OR ENABLE_TESTS OR (ENABLE_NOGUI AND NOT ANDROID))
  # POSIX loads curl at runtime. Use the vendored headers even without a system curl SDK.
  if(NOT WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../curl/curl/include/curl/curl.h")
    set(CURL_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../curl/curl/include")
  endif()
  add_subdirectory(online EXCLUDE_FROM_ALL)
  if(MSVC)
    # Keep Orca's /W4 /WX for the library. The bundled C dependencies
    # would otherwise inherit /W4 /WX alongside the SDK's /W0 and /WX-.
    remove_cxx_flag_from_target(yougame_online /WX-)
    foreach(vendor_target ygonline_juice ygonline_monocypher ygonline_omc)
      dolphin_disable_warnings(${vendor_target})
    endforeach()
  else()
    target_compile_options(yougame_online PRIVATE -fexceptions)
  endif()
endif()

if(WIN32)
  target_link_libraries(yougame INTERFACE advapi32 shell32 ole32)
  # Sign-in and online play with no YouGame app running: yougame_online.dll, which lands next to the
  # program. Only looked for when the program starts, so the program runs without it.
  add_dependencies(yougame yougame_online)
endif()

if(ENABLE_TESTS)
  # The bundle's CMake test project is Windows-only. Mirror its offline core
  # for Orca's two CTest targets, using only the replay file operations.
  find_package(Threads REQUIRED)
  add_library(ygonline_test_core STATIC EXCLUDE_FROM_ALL
    online/src/host.cpp online/src/receipts.cpp online/src/rooms.cpp online/src/together.cpp
    online/src/links.cpp online/src/player_key.cpp online/src/match.cpp online/src/match_link.cpp
    online/src/replays.cpp online/vendor/link/json.cpp)
  target_include_directories(ygonline_test_core BEFORE PUBLIC online/src online/vendor/link)
  target_link_libraries(ygonline_test_core PUBLIC ygonline_monocypher ygonline_omc Threads::Threads)
  if(WIN32)
    set(replay_platform online/src/win.cpp)
    target_compile_definitions(ygonline_test_core PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(ygonline_test_core PUBLIC winhttp bcrypt advapi32 shell32 ole32 ws2_32 iphlpapi)
  else()
    set(replay_platform online/src/posix.cpp)
  endif()
  add_executable(receipts_test EXCLUDE_FROM_ALL online/tests/receipts_test.cpp)
  add_executable(replays_test EXCLUDE_FROM_ALL online/tests/replays_test.cpp ${replay_platform})
  target_compile_definitions(replays_test PRIVATE YGONLINE_REPLAY_FILES_ONLY)
  target_link_libraries(receipts_test PRIVATE ygonline_test_core)
  target_link_libraries(replays_test PRIVATE ygonline_test_core)
  # The suites use assert even in Release, and filesystem::u8string must return std::string.
  set_target_properties(ygonline_test_core receipts_test replays_test PROPERTIES
    CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
  if(MSVC)
    # Only the offline tests compile in this directory. Avoid conflicting /D and /U
    # options while keeping the online subdirectory's Release flags intact.
    foreach(config RELEASE RELWITHDEBINFO MINSIZEREL)
      string(REGEX REPLACE "(^| )[-/]DNDEBUG( |$)" " " CMAKE_CXX_FLAGS_${config}
        "${CMAKE_CXX_FLAGS_${config}}")
    endforeach()
    target_compile_options(ygonline_test_core PUBLIC /utf-8)
  else()
    target_compile_options(ygonline_test_core PUBLIC -UNDEBUG -fexceptions -Wno-error)
  endif()
endif()

# The game's listing (yougame.co/g/<slug>) for a copy the YouGame app didn't start.
set(YOUGAME_GAME_SLUG "project-rollback" CACHE STRING "The game's YouGame listing")
option(YOUGAME_STAGING "Use YouGame's test site and test app instead of the live ones" OFF)
target_compile_definitions(yougame INTERFACE
  YOUGAME_GAME_SLUG="${YOUGAME_GAME_SLUG}"
  YOUGAME_STAGING=$<BOOL:${YOUGAME_STAGING}>
)

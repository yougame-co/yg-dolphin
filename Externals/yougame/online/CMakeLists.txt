cmake_minimum_required(VERSION 3.25)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  project(yougame_online LANGUAGES C CXX)
endif()

set(YGLINK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../desktop/native/link" CACHE PATH "YouGame link sources")
find_package(Threads REQUIRED)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/vendor")
  set(online_link "${CMAKE_CURRENT_SOURCE_DIR}/vendor/link")
  set(online_juice "${CMAKE_CURRENT_SOURCE_DIR}/vendor/libjuice")
else()
  include(FetchContent)
  # Match desktop/native/link's verified pins; never run the dependencies' CMake projects.
  FetchContent_Declare(ygonline_libjuice
    URL https://github.com/paullouisageneau/libjuice/archive/refs/tags/v1.7.4.tar.gz
    URL_HASH SHA256=95c088862aa1b88b73d62aa99577135010eb768fcafb252d13aa85a8515ef798
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE SOURCE_SUBDIR yg-fetch-only)
  FetchContent_MakeAvailable(ygonline_libjuice)
  set(online_link "${YGLINK_DIR}/src")
  set(online_juice "${CMAKE_CURRENT_BINARY_DIR}/libjuice-yougame")
  file(REMOVE_RECURSE "${online_juice}")
  file(COPY "${ygonline_libjuice_SOURCE_DIR}/src" "${ygonline_libjuice_SOURCE_DIR}/include"
    "${ygonline_libjuice_SOURCE_DIR}/LICENSE" DESTINATION "${online_juice}")
  include("${YGLINK_DIR}/patch-libjuice.cmake")
  yg_patch_libjuice("${online_juice}")
endif()

set(online_juice_sources addr agent base64 conn conn_mux conn_poll conn_thread const_time crc32
  hash hmac ice juice log random server stun tcp timestamp turn udp)
list(TRANSFORM online_juice_sources PREPEND "${online_juice}/src/")
list(TRANSFORM online_juice_sources APPEND ".c")
add_library(ygonline_juice STATIC ${online_juice_sources})
target_include_directories(ygonline_juice BEFORE PUBLIC "${online_juice}/include"
  PRIVATE "${online_juice}/include/juice" "${online_juice}/src")
target_compile_definitions(ygonline_juice PUBLIC JUICE_STATIC
  PRIVATE JUICE_EXPORTS USE_NETTLE=0 RELEASE=1 NO_SERVER)
target_link_libraries(ygonline_juice PRIVATE Threads::Threads)
set_target_properties(ygonline_juice PROPERTIES C_STANDARD 11 POSITION_INDEPENDENT_CODE ON
  C_VISIBILITY_PRESET hidden)

add_library(ygonline_monocypher STATIC third_party/monocypher/monocypher.c
  third_party/monocypher/monocypher-ed25519.c)
target_include_directories(ygonline_monocypher BEFORE PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/monocypher")
set_target_properties(ygonline_monocypher PROPERTIES C_STANDARD 99 POSITION_INDEPENDENT_CODE ON
  C_VISIBILITY_PRESET hidden)

if(WIN32)
  set(online_platform src/win.cpp)
  set(online_system winhttp bcrypt advapi32 shell32 ole32 ws2_32 iphlpapi)
else()
  # libcurl is the player's own, found when the game runs. Building needs its headers alone.
  find_path(CURL_INCLUDE_DIR curl/curl.h REQUIRED)
  set(online_platform src/posix.cpp)
  set(online_system ${CMAKE_DL_LIBS})
  if(APPLE)
    list(APPEND online_system "-framework CoreFoundation" "-framework Security")
  endif()
endif()
add_library(yougame_online SHARED src/online.cpp src/player_key.cpp src/host.cpp src/replays.cpp src/rooms.cpp src/together.cpp src/links.cpp ${online_platform}
  "${online_link}/main.cpp" "${online_link}/channel.cpp" "${online_link}/netinfo.cpp"
  "${online_link}/wire.cpp" "${online_link}/policy.cpp" "${online_link}/json.cpp"
  "${online_link}/random.cpp")
target_compile_features(yougame_online PRIVATE cxx_std_17)
# yougame.h sits in the folder above, here and in a game's own tree.
target_include_directories(yougame_online BEFORE PRIVATE src .. "${online_link}"
  "${online_juice}/include" "${CMAKE_CURRENT_SOURCE_DIR}/third_party/monocypher")
target_compile_definitions(yougame_online PRIVATE YG_LINK_EMBED)
target_link_libraries(yougame_online PRIVATE ygonline_juice ygonline_monocypher Threads::Threads ${online_system})
if(WIN32)
  set_target_properties(yougame_online PROPERTIES PREFIX "")
else()
  target_include_directories(yougame_online PRIVATE ${CURL_INCLUDE_DIR})
endif()
set_target_properties(yougame_online PROPERTIES OUTPUT_NAME "yougame_online"
  CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF
  WINDOWS_EXPORT_ALL_SYMBOLS OFF CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)

foreach(online_target yougame_online ygonline_juice ygonline_monocypher)
  if(WIN32)
    target_compile_definitions(${online_target} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
  endif()
  if(MSVC)
    # The including game's /WX must not turn vendor warnings into build failures.
    target_compile_options(${online_target} PRIVATE /WX-)
  else()
    target_compile_options(${online_target} PRIVATE -Wno-error)
  endif()
endforeach()
if(MSVC)
  target_compile_options(yougame_online PRIVATE /W4 /utf-8)
  target_compile_options(ygonline_juice PRIVATE /W0)
  target_compile_options(ygonline_monocypher PRIVATE /W0)
else()
  target_compile_options(yougame_online PRIVATE -Wall -Wextra)
  target_compile_options(ygonline_juice PRIVATE -w)
  target_compile_options(ygonline_monocypher PRIVATE -w)
endif()
if(MINGW)
  # Explicit dllexport still wins. Never auto-export juice or crypto from our static archives.
  target_link_options(yougame_online PRIVATE -Wl,--exclude-all-symbols)
elseif(UNIX AND NOT APPLE)
  # Hidden visibility leaves the C++ library's own templates exported, where they could mix with the game's.
  file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/online.map" "{ global: yougame_online_host; local: *; };\n")
  target_link_options(yougame_online PRIVATE "-Wl,--version-script=${CMAKE_CURRENT_BINARY_DIR}/online.map")
endif()

option(YGONLINE_WIN_SMOKE "Build the Windows online smoke program" OFF)
if(WIN32 AND YGONLINE_WIN_SMOKE)
  add_executable(win_smoke tests/win_smoke.cpp src/win.cpp src/replays.cpp src/player_key.cpp
    "${online_link}/main.cpp" "${online_link}/channel.cpp" "${online_link}/netinfo.cpp"
    "${online_link}/wire.cpp" "${online_link}/policy.cpp" "${online_link}/json.cpp"
    "${online_link}/random.cpp")
  target_compile_features(win_smoke PRIVATE cxx_std_17)
  set_target_properties(win_smoke PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
  target_compile_definitions(win_smoke PRIVATE YG_LINK_EMBED NOMINMAX WIN32_LEAN_AND_MEAN)
  target_include_directories(win_smoke BEFORE PRIVATE src "${online_link}"
    "${online_juice}/include" "${CMAKE_CURRENT_SOURCE_DIR}/third_party/monocypher")
  target_link_libraries(win_smoke PRIVATE ygonline_juice ygonline_monocypher Threads::Threads
    ${online_system})
  if(MINGW)
    target_compile_options(win_smoke PRIVATE -Wall -Wextra -Werror)
    target_link_options(win_smoke PRIVATE -static)
  endif()
endif()

option(YGONLINE_POSIX_SMOKE "Build the macOS and Linux smoke program (the library then keeps secrets in files)" OFF)
if(NOT WIN32 AND YGONLINE_POSIX_SMOKE)
  add_executable(posix_smoke tests/posix_smoke.cpp src/posix.cpp src/replays.cpp src/player_key.cpp
    "${online_link}/main.cpp" "${online_link}/channel.cpp" "${online_link}/netinfo.cpp"
    "${online_link}/wire.cpp" "${online_link}/policy.cpp" "${online_link}/json.cpp"
    "${online_link}/random.cpp")
  add_dependencies(posix_smoke yougame_online)
  set_target_properties(posix_smoke PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
  target_compile_definitions(posix_smoke PRIVATE YG_LINK_EMBED YG_LINK_TEST=1 YGONLINE_FILE_SECRETS)
  target_compile_definitions(yougame_online PRIVATE YGONLINE_FILE_SECRETS)
  target_include_directories(posix_smoke BEFORE PRIVATE src .. . "${online_link}"
    "${online_juice}/include" "${CMAKE_CURRENT_SOURCE_DIR}/third_party/monocypher" ${CURL_INCLUDE_DIR})
  target_link_libraries(posix_smoke PRIVATE ygonline_juice ygonline_monocypher Threads::Threads ${online_system})
endif()

option(YGONLINE_RECEIPTS_TEST "Build the match results test (a fake computer, no network)" OFF)
option(YGONLINE_REPLAYS_TEST "Build the offline replay file and retry tests" OFF)
if(YGONLINE_RECEIPTS_TEST OR YGONLINE_REPLAYS_TEST)
  enable_testing()
  add_library(ygonline_test_core STATIC src/host.cpp src/replays.cpp src/rooms.cpp src/together.cpp src/links.cpp
    src/player_key.cpp "${online_link}/main.cpp" "${online_link}/channel.cpp" "${online_link}/netinfo.cpp"
    "${online_link}/wire.cpp" "${online_link}/policy.cpp" "${online_link}/json.cpp" "${online_link}/random.cpp")
  set_target_properties(ygonline_test_core PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
  target_compile_definitions(ygonline_test_core PUBLIC YG_LINK_EMBED)
  target_include_directories(ygonline_test_core BEFORE PUBLIC src .. "${online_link}"
    "${online_juice}/include" "${CMAKE_CURRENT_SOURCE_DIR}/third_party/monocypher")
  target_link_libraries(ygonline_test_core PUBLIC ygonline_juice ygonline_monocypher Threads::Threads ${online_system})
  if(WIN32)
    target_compile_definitions(ygonline_test_core PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
  else()
    target_include_directories(ygonline_test_core PUBLIC ${CURL_INCLUDE_DIR})
  endif()
endif()
if(YGONLINE_RECEIPTS_TEST)
  add_executable(receipts_test tests/receipts_test.cpp)
  target_link_libraries(receipts_test PRIVATE ygonline_test_core)
  target_compile_features(receipts_test PRIVATE cxx_std_17)
  add_test(NAME receipts COMMAND receipts_test)
endif()
if(YGONLINE_REPLAYS_TEST)
  add_executable(replays_test tests/replays_test.cpp ${online_platform})
  set_target_properties(replays_test PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
  target_compile_definitions(replays_test PRIVATE YGONLINE_REPLAY_FILES_ONLY)
  target_link_libraries(replays_test PRIVATE ygonline_test_core)
  if(MSVC)
    target_compile_options(replays_test PRIVATE /utf-8)
  endif()
  add_test(NAME replays COMMAND replays_test)
endif()

cmake_minimum_required(VERSION 3.13)
project(omc VERSION 0.1.0 LANGUAGES C)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  set(OMC_STANDALONE ON)
  if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
  endif()
endif()
option(OMC_TOOLS "Build the omc command-line tool (records, fingerprints, conformance kit)" ${OMC_STANDALONE})
option(OMC_TESTS "Build the tests" ${OMC_STANDALONE})
option(OMC_GPL "Build omc-bpp0-ram, the P+ guest-memory readers (GPL-2.0-or-later), for GPL programs" ON)

add_library(omc STATIC
  src/hash.c
  src/pack.c
  src/record.c
  src/archive.c
  src/live.c
  src/evidence.c
  src/retention.c
  src/fingerprint.c
  src/session.c
  src/udp.c
  src/room_relay.c
  src/brawl_pplus0.c
  src/driver.c
  src/playback.c
  src/identity.c
  src/receipt_v4.c
  src/ticket.c
  src/crypto.c
  src/crypto_sha512.c)
target_include_directories(omc PUBLIC include)
# The version a playback result names: project version, plus libomc's own commit when built from its own
# git checkout. Vendored into a fork's tree (Externals/omc) the enclosing repo is the fork's, so its commit
# is not ours: then OMC_COMMIT (cache, e.g. from the vendoring script), else "+vendored".
set(OMC_COMMIT "" CACHE STRING "libomc's commit, for a vendored copy (empty = from git when it is libomc's own checkout)")
set(OMC_VERSION_TEXT "${PROJECT_VERSION}")
if(NOT OMC_COMMIT)
  find_package(Git QUIET)
  if(GIT_FOUND)
    execute_process(COMMAND ${GIT_EXECUTABLE} -C ${CMAKE_CURRENT_SOURCE_DIR} rev-parse --show-toplevel
                    OUTPUT_VARIABLE omc_git_top OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    get_filename_component(omc_git_top "${omc_git_top}" REALPATH)
    get_filename_component(omc_src_top "${CMAKE_CURRENT_SOURCE_DIR}" REALPATH)
    if(omc_git_top STREQUAL omc_src_top)
      execute_process(COMMAND ${GIT_EXECUTABLE} -C ${CMAKE_CURRENT_SOURCE_DIR} rev-parse --short=10 HEAD
                      OUTPUT_VARIABLE omc_git_commit OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    endif()
  endif()
endif()
if(OMC_COMMIT)
  set(OMC_VERSION_TEXT "${PROJECT_VERSION}+${OMC_COMMIT}")
elseif(omc_git_commit)
  set(OMC_VERSION_TEXT "${PROJECT_VERSION}+${omc_git_commit}")
else()
  set(OMC_VERSION_TEXT "${PROJECT_VERSION}+vendored")
endif()
set_source_files_properties(src/playback.c src/evidence.c PROPERTIES COMPILE_DEFINITIONS "OMC_VERSION_TEXT=\"${OMC_VERSION_TEXT}\"")
# The P+ guest-memory readers, ported from GPL code: a separate GPL-2.0-or-later library for the Dolphin forks.
if(OMC_GPL)
  add_library(omc-bpp0-ram STATIC src/gpl/brawl_pplus0_ram.c)
  target_link_libraries(omc-bpp0-ram PUBLIC omc)
  set_target_properties(omc-bpp0-ram PROPERTIES C_STANDARD 99 C_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON)
endif()
set_target_properties(omc PROPERTIES C_STANDARD 99 C_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON)
if(WIN32)
  target_link_libraries(omc PUBLIC ws2_32)
else()
  # room_relay.c: one mutex and condition variable (pthreads; Windows uses its own SRW locks).
  set(THREADS_PREFER_PTHREAD_FLAG ON)
  find_package(Threads REQUIRED)
  target_link_libraries(omc PUBLIC Threads::Threads)
  target_compile_definitions(omc PRIVATE _POSIX_C_SOURCE=200809L)
  # Darwin hides O_NOFOLLOW (evidence.c) under a strict POSIX feature set.
  if(APPLE)
    target_compile_definitions(omc PRIVATE _DARWIN_C_SOURCE)
  endif()
endif()
if(OMC_STANDALONE AND NOT MSVC)
  target_compile_options(omc PRIVATE -Wall -Wextra)
endif()

if(OMC_TOOLS)
  add_executable(omc-tool tools/omc.c tools/kit.c tools/table.c)
  set_target_properties(omc-tool PROPERTIES OUTPUT_NAME omc C_STANDARD 99)
  target_link_libraries(omc-tool PRIVATE omc)
  add_executable(toy examples/toy.c)
  add_executable(toy3 examples/toy3.c)
  target_link_libraries(toy3 PRIVATE omc)
  target_link_libraries(toy PRIVATE omc)
  add_executable(meet examples/meet.c)
  target_link_libraries(meet PRIVATE omc)
endif()
if(OMC_TESTS)
  enable_testing()
  target_compile_definitions(omc PRIVATE OMC_EVIDENCE_TESTS)
  foreach(t core session session_sizes suggest identity udp room_relay driver playback omc1 hazards)
    add_executable(test_${t} tests/test_${t}.c)
    target_link_libraries(test_${t} PRIVATE omc)
    if(t STREQUAL "core" AND OMC_GPL)
      target_link_libraries(test_core PRIVATE omc-bpp0-ram)
      target_compile_definitions(test_core PRIVATE OMC_BPP0_RAM)
    endif()
    target_include_directories(test_${t} PRIVATE examples)
  endforeach()
  set(matches "${CMAKE_CURRENT_SOURCE_DIR}/vectors/brawl-pplus@0")
  add_test(NAME core COMMAND test_core "${matches}/fox-marth.omr" "${matches}/zelda-sheik-fox.omr")
  add_test(NAME playback COMMAND test_playback "${matches}/fox-marth.omr")
  add_test(NAME stage_hazards COMMAND test_hazards "${matches}/fox-marth.omr")
  add_test(NAME session COMMAND test_session)
  add_test(NAME input_schema COMMAND test_session --schema)
  add_test(NAME F6_long_match COMMAND test_session --long-match)
  add_test(NAME pacing COMMAND test_session --pacing)
  add_test(NAME resim_budget COMMAND test_session --budget)
  add_test(NAME session_sizes COMMAND test_session_sizes)
  add_test(NAME suggest COMMAND test_suggest)
  # Optional interoperability run against an unmodified published OMC0 (0.9.66–71, 0.9.79).
  set(OMC_TEST_ORCA_OMC0 "" CACHE PATH "Orca Source/Core/Core/Omc/OMC0 directory")
  if(OMC_TEST_ORCA_OMC0)
    target_sources(test_suggest PRIVATE "${OMC_TEST_ORCA_OMC0}/session.c")
    target_include_directories(test_suggest PRIVATE "${OMC_TEST_ORCA_OMC0}" src)
    target_compile_definitions(test_suggest PRIVATE OMC_TEST_ORCA_OMC0)
  endif()
  add_test(NAME udp COMMAND test_udp)
  add_test(NAME migration COMMAND test_session --migration)
  add_test(NAME migration_security COMMAND test_udp --migration)
  add_test(NAME room_relay COMMAND test_room_relay)
  add_test(NAME driver COMMAND test_driver)
  add_test(NAME driver_leave COMMAND test_driver --leave)
  set(storage_cases full no_link retention overflow replay_export)
  if(NOT CMAKE_CROSSCOMPILING) # directory permissions and links must be native
    list(APPEND storage_cases readonly symlink id_link)
  endif()
  foreach(mode IN LISTS storage_cases)
    add_test(NAME evidence_${mode} COMMAND ${CMAKE_COMMAND} -DMODE=${mode}
             "-DEMU=${CMAKE_CROSSCOMPILING_EMULATOR}" -DDRIVER=$<TARGET_FILE:test_driver> -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/evidence.cmake)
  endforeach()
  add_test(NAME driver_picks COMMAND test_driver --picks)
  add_test(NAME driver_pacing COMMAND test_driver --pacing)
  add_test(NAME driver_input_timing COMMAND test_driver --input-timing)
  add_test(NAME driver_test_end COMMAND test_driver --test-end)
  add_test(NAME driver_budget COMMAND test_driver --budget)
  if(OMC_GPL) # the MIT library on its own: builds and passes with the GPL readers absent
    add_test(NAME mit_alone COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_CURRENT_SOURCE_DIR}
             -DOUT=${CMAKE_CURRENT_BINARY_DIR}/mit-alone -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/mit_alone.cmake)
  endif()
  add_test(NAME identity COMMAND test_identity "${CMAKE_CURRENT_SOURCE_DIR}/vectors/receipts.txt")
  add_test(NAME omc1_vectors COMMAND test_omc1 "${CMAKE_CURRENT_SOURCE_DIR}/vectors/omc1")
  add_executable(test_wire tests/test_wire.c)
  target_link_libraries(test_wire PRIVATE omc)
  target_include_directories(test_wire PRIVATE examples)
  if(OMC_TOOLS) # the conformance kit against the toy game
    find_package(Python3 3.7 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
      add_test(NAME two_seats COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/two_seats.py"
               --dry-run --rtt 60 --jitter 8 --run NoGUI launcher.dol seatA seatB)
      set_tests_properties(two_seats PROPERTIES PASS_REGULAR_EXPRESSION
        "26000[.][.]34000 us each way.*--platform headless --user seatA -e launcher.dol.*--user seatB -e launcher.dol")
    endif()
    # Generated inputs are scratch files. The record writer refuses to replace any existing file.
    add_test(NAME clean_record_inputs COMMAND ${CMAKE_COMMAND} -E remove -f toy.omr playback-in/toy.omr)
    set_tests_properties(clean_record_inputs PROPERTIES FIXTURES_SETUP fresh_inputs)
    add_test(NAME record COMMAND toy make toy.omr 1 900)
    add_test(NAME kit COMMAND omc-tool kit $<TARGET_FILE:toy> toy.omr --frames 300)
    file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/playback-in)
    add_test(NAME playback_record COMMAND toy make playback-in/toy.omr 2 600)
    add_test(NAME kit_playback COMMAND omc-tool kit $<TARGET_FILE:toy> --playback playback-in --build toy --out playback-out)
    set_tests_properties(record playback_record PROPERTIES FIXTURES_REQUIRED fresh_inputs)
    set_tests_properties(playback_record PROPERTIES FIXTURES_SETUP playback_in)
    # A junk recording beside the good one is skipped alone ("recording unreadable"): fail means a value differs.
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/playback-in/junk.omr "junk")
    set_tests_properties(kit_playback PROPERTIES FIXTURES_REQUIRED playback_in
                         PASS_REGULAR_EXPRESSION "1 passed, 0 failed, 1 skipped")
    # --rescore judges that run's replays again without starting the toy.
    add_test(NAME kit_rescore COMMAND omc-tool kit --rescore playback-in --build toy --out playback-out)
    set_tests_properties(kit_rescore PROPERTIES DEPENDS kit_playback FIXTURES_REQUIRED playback_in
                         PASS_REGULAR_EXPRESSION "1 passed, 0 failed, 1 skipped")
    set_tests_properties(kit PROPERTIES DEPENDS record)
    # omc table: two builds' playback.json files as one cross-build table.
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/table-in/on-b.json [=[{"omc_playback": 1, "build": "B", "name_tag": "",
  "recordings": [
    {"file": "a1.omr", "from_build": "A", "from_name_tag": "aa", "result": "pass"},
    {"file": "a2.omr", "from_build": "A", "from_name_tag": "aa", "result": "pass"},
    {"file": "c1.omr", "from_build": null, "from_name_tag": "cc", "result": "fail",
     "first_diff": {"frame": 1410, "field": "p1.x", "want": "42c80000", "got": "42c80001"}}],
  "passed": 2, "failed": 1, "skipped": 0, "proves": false,
  "coverage": {"frames": 10, "items": [{"item": "mode:1v1", "recordings": 2}, {"item": "stage:00", "recordings": 2}]}}
]=])
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/table-in/on-a.json [=[{"omc_playback": 1, "build": "A",
  "recordings": [{"file": "b1.omr", "from_build": "B", "result": "pass"},
                 {"file": "q.omr", "result": "skip", "why": "recorded in another mode"}],
  "passed": 1, "failed": 0, "skipped": 1, "proves": true, "coverage": {"frames": 5, "items": [{"item": "mode:1v1", "recordings": 1}]}}
]=])
    add_test(NAME table COMMAND omc-tool table table-in/on-b.json table-in/on-a.json --json table-out.json)
    set_tests_properties(table PROPERTIES PASS_REGULAR_EXPRESSION
      "cc +B +0 +1 +0 +p1.x@1410 \\(c1.omr\\) +2 +DIFFERENT.*A +SAME 2/2 +-.*\\? +- +UNPROVEN 0/1")
    # --from-index: a recording listed in index.tsv takes its build's name from there (matched by SHA-256).
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/table-in/rec/x.omr "a recording")
    file(SHA256 ${CMAKE_CURRENT_BINARY_DIR}/table-in/rec/x.omr omc_table_x)
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/table-in/index.tsv
      "file\trecording_build\tother\nrec/x.omr\torca 0.1.0-crossplay.24 (exe 69ff)\t\ngone.omr\tnobody\t\n")
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/table-in/on-d.json "{\"omc_playback\": 1, \"build\": \"D\", \"recordings\": [
  {\"file\": \"x.omr\", \"omr\": \"${omc_table_x}\", \"from_build\": \"orca\", \"result\": \"pass\"},
  {\"file\": \"y.omr\", \"omr\": \"00\", \"from_build\": \"orca\", \"result\": \"pass\"},
  {\"file\": \"z.omr\", \"from_build\": \"E\", \"result\": \"fail\", \"why\": \"the adapter exited with 1\"}]}")
    add_test(NAME table_index COMMAND omc-tool table table-in/on-d.json --from-index table-in/index.tsv)
    set_tests_properties(table_index PROPERTIES PASS_REGULAR_EXPRESSION
      "orca 0.1.0-crossplay.24 +D +1 +0 +0 .*SAME.*\norca +D +1 +0 +0 .*\nE +D +0 +1 +0 +the adapter exited with 1 \\(z.omr\\) +0 +UNPROVEN")
  endif()
  add_test(NAME wire COMMAND test_wire ${CMAKE_CURRENT_SOURCE_DIR}/vectors/toy.txt)
  # Creators build with mingw, and it shows what clang and MSVC hide (ctoy read a length in the same argument
  # list that set it: gcc on Windows passed 0). With x86_64-w64-mingw32-gcc installed, this cross-builds
  # everything (libomc, tests, tools, toy2) and, with wine too, runs those tests and toy2's loopback under it.
  if(NOT WIN32)
    find_program(OMC_MINGW_CC x86_64-w64-mingw32-gcc)
    find_program(OMC_WINE NAMES wine64 wine)
    if(OMC_MINGW_CC)
      add_test(NAME mingw COMMAND ${CMAKE_COMMAND} -DCC=${OMC_MINGW_CC} "-DWINE=${OMC_WINE}"
               -DSRC=${CMAKE_CURRENT_SOURCE_DIR} -DOUT=${CMAKE_CURRENT_BINARY_DIR}/mingw
               -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/mingw.cmake)
      set_tests_properties(mingw PROPERTIES SKIP_REGULAR_EXPRESSION "nothing ran")
    endif()
  endif()
endif()

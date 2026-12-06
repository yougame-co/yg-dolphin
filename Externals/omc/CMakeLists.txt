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

add_library(omc STATIC
  src/hash.c
  src/pack.c
  src/record.c
  src/fingerprint.c
  src/session.c
  src/udp.c
  src/brawl_pplus0.c
  src/identity.c
  src/crypto.c
  src/crypto_sha512.c)
target_include_directories(omc PUBLIC include)
set_target_properties(omc PROPERTIES C_STANDARD 99 C_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON)
if(WIN32)
  target_link_libraries(omc PUBLIC ws2_32)
else()
  target_compile_definitions(omc PRIVATE _POSIX_C_SOURCE=200809L)
endif()
if(OMC_STANDALONE AND NOT MSVC)
  target_compile_options(omc PRIVATE -Wall -Wextra)
endif()

if(OMC_TOOLS)
  add_executable(omc-tool tools/omc.c tools/kit.c)
  set_target_properties(omc-tool PROPERTIES OUTPUT_NAME omc C_STANDARD 99)
  target_link_libraries(omc-tool PRIVATE omc)
  add_executable(toy examples/toy.c)
  target_link_libraries(toy PRIVATE omc)
  add_executable(meet examples/meet.c)
  target_link_libraries(meet PRIVATE omc)
endif()
if(OMC_TESTS)
  enable_testing()
  foreach(t core session identity udp)
    add_executable(test_${t} tests/test_${t}.c)
    target_link_libraries(test_${t} PRIVATE omc)
    target_include_directories(test_${t} PRIVATE examples)
  endforeach()
  set(matches "${CMAKE_CURRENT_SOURCE_DIR}/vectors/brawl-pplus@0")
  add_test(NAME core COMMAND test_core "${matches}/fox-marth.omr" "${matches}/zelda-sheik-fox.omr")
  add_test(NAME session COMMAND test_session)
  add_test(NAME udp COMMAND test_udp)
  add_test(NAME identity COMMAND test_identity "${CMAKE_CURRENT_SOURCE_DIR}/vectors/receipts.txt")
  add_executable(test_wire tests/test_wire.c)
  target_link_libraries(test_wire PRIVATE omc)
  target_include_directories(test_wire PRIVATE examples)
  if(OMC_TOOLS) # the conformance kit against the toy game
    add_test(NAME record COMMAND toy make toy.omr 1 900)
    add_test(NAME kit COMMAND omc-tool kit $<TARGET_FILE:toy> toy.omr --frames 300)
    set_tests_properties(kit PROPERTIES DEPENDS record)
  endif()
  add_test(NAME wire COMMAND test_wire ${CMAKE_CURRENT_SOURCE_DIR}/vectors/toy.txt)
endif()

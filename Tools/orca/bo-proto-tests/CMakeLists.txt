# Standalone protocol checks. Configure with cmake -S Tools/orca/bo-proto-tests -B build-bp
# Set BO_GOLDEN_DIR in the environment to the directory containing room/, direct/, etc.
cmake_minimum_required(VERSION 3.22)
project(BoProtoTests LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
if(MSVC)
  add_compile_options(/utf-8)
  add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
endif()

get_filename_component(ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../.." ABSOLUTE)
set(EXT "${ROOT}/Externals")
set(BO "${EXT}/BrawlOnlineCore")
set(GEKKO "${BO}/dolphin-side/Core/Brawlback/include/gekkonet/GekkoLib")
set(PROTO "${ROOT}/Source/Core/Core/Orca/BoProto")
set(TESTS "${ROOT}/Source/UnitTests/Core/Orca/BoProto")
set(gtest_force_shared_crt ON CACHE BOOL "")
set(INSTALL_GTEST OFF CACHE BOOL "")
set(BUILD_GMOCK OFF CACHE BOOL "")
add_subdirectory("${EXT}/gtest" gtest EXCLUDE_FROM_ALL)
set(ZLIB_COMPAT ON)
set(ZLIB_ENABLE_TESTS OFF)
set(BUILD_SHARED_LIBS OFF)
set(SKIP_INSTALL_ALL ON)
add_subdirectory("${EXT}/zlib-ng/zlib-ng" zlib EXCLUDE_FROM_ALL)
add_library(xxhash STATIC "${EXT}/xxhash/xxHash/xxhash.c")
target_include_directories(xxhash PUBLIC "${EXT}/xxhash/xxHash")

# Automatically include the other BoProto modules and their tests as they land.
file(GLOB modules CONFIGURE_DEPENDS "${PROTO}/*.cpp")
file(GLOB tests CONFIGURE_DEPENDS "${TESTS}/*.cpp")
# Mm.cpp checks every address against the non-live allowlist.
add_library(bo-proto STATIC ${modules} "${ROOT}/Source/Core/Core/Orca/BoAllowlist.cpp"
  "${EXT}/picojson/picojson.cpp")
target_include_directories(bo-proto PUBLIC "${ROOT}/Source/Core" "${EXT}/picojson")
target_link_libraries(bo-proto PUBLIC xxhash zlib)
add_executable(bo-proto-tests ${tests})
target_link_libraries(bo-proto-tests PRIVATE bo-proto GTest::gtest_main)
enable_testing()
add_test(NAME bo-proto-tests COMMAND bo-proto-tests)

# Use only PeerData and GekkoNet's header-only messages, never the session driver.
add_subdirectory("${EXT}/fmt/fmt" fmt EXCLUDE_FROM_ALL)
target_sources(bo-proto PRIVATE "${BO}/core/src/Rollback/PeerData.cpp")
target_include_directories(bo-proto PUBLIC "${BO}/core/include"
  PRIVATE "${GEKKO}/include" "${GEKKO}/thirdparty")
target_compile_definitions(bo-proto PRIVATE GEKKONET_STATIC GEKKONET_NO_ASIO)
target_link_libraries(bo-proto PRIVATE fmt::fmt)

# The same version sources as the engine, with its -DORCA_VERSION override.
file(STRINGS "${ROOT}/Source/Core/CMakeLists.txt" version_line REGEX "^set[(]ORCA_VERSION ")
string(REGEX MATCH "[0-9]+[.][0-9]+[.][0-9]+" default_version "${version_line}")
set(ORCA_VERSION "${default_version}" CACHE STRING "Orca engine version")
file(STRINGS "${BO}/PIN.txt" pin REGEX "[(]release [0-9]+[.][0-9]+[.][0-9]+")
string(REGEX MATCH "[0-9]+[.][0-9]+[.][0-9]+" app_version "${pin}")
if(NOT app_version OR NOT ORCA_VERSION)
  message(FATAL_ERROR "Missing Orca or BO version")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${ROOT}/Source/Core/CMakeLists.txt" "${BO}/PIN.txt")
target_compile_definitions(bo-proto PUBLIC BRAWL_ONLINE_APP_VERSION="${app_version}"
  ORCA_ENGINE_VERSION="${ORCA_VERSION}")
add_subdirectory("${EXT}/enet/enet" enet EXCLUDE_FROM_ALL)
target_include_directories(enet PUBLIC "${EXT}/enet/enet/include")
if(WIN32)
  target_link_libraries(enet PUBLIC ws2_32 winmm)
endif()
add_library(bo-sha256 STATIC "${EXT}/mbedtls/library/sha256.c"
  "${EXT}/mbedtls/library/platform_util.c")
target_include_directories(bo-sha256 PUBLIC "${EXT}/mbedtls/include")
target_link_libraries(bo-proto PRIVATE enet bo-sha256)

add_executable(bo-match-probe bo-match-probe.cpp)
target_link_libraries(bo-match-probe PRIVATE bo-proto)

# Scheduler goldens compare the standalone code against the pinned functions.
include("${TESTS}/ChecksumOracle.cmake")
# Exercise the shipping sampler thread, stubbing only the platform thread name.
target_sources(bo-proto-tests PRIVATE "${ROOT}/Source/Core/Core/Omc/PadSampler.cpp")
target_compile_definitions(bo-proto-tests PRIVATE BO_TEST_OMC_SAMPLER)

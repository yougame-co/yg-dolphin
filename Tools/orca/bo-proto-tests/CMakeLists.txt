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
add_executable(bo-proto-tests ${tests} MultiPeerTest.cpp)
target_link_libraries(bo-proto-tests PRIVATE bo-proto GTest::gtest_main)
enable_testing()
add_test(NAME bo-proto-tests COMMAND bo-proto-tests)

# Use the pinned room and peer parsers and GekkoNet messages without the session driver.
add_subdirectory("${EXT}/fmt/fmt" fmt EXCLUDE_FROM_ALL)
target_sources(bo-proto PRIVATE "${BO}/core/src/Rollback/PeerData.cpp"
  "${BO}/core/src/Online/SetFormat.cpp"
  "${BO}/core/src/Online/MatchRules.cpp" "${BO}/core/src/Online/RoomMessages.cpp")
target_sources(bo-proto-tests PRIVATE "${TESTS}/../BrawlOnlineRoomPrivacyTest.cpp")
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
# Use the same IPv6 handle table and socket wrappers as the game.
set(ORCA_BRAWL_ONLINE ON)
add_subdirectory("${EXT}/enet" enet EXCLUDE_FROM_ALL)
# MmConnectTest plays the peer with a plain ENet host.
target_link_libraries(bo-proto-tests PRIVATE enet)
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

# Virtual time only. Keep socket sleeps and the hardware sampler out of the scenario run.
add_test(NAME bo-scenarios COMMAND bo-proto-tests
  --gtest_filter=BoScenario.*:BoControl.NormalDelayIsHerRuleFromTheRoundTrip:BoControl.DelaySettingMapsAsHers)
set_tests_properties(bo-scenarios PROPERTIES LABELS scenarios)

# Same client code, virtual connect timers. Separate executable so the scripted ENet calls
# never enter the real loopback tests. This is the only translation unit providing Mm here.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PROTO}/Mm.cpp")
file(READ "${PROTO}/Mm.cpp" client)
string(REPLACE "using Clock = std::chrono::steady_clock;" "using Clock = ReplayClock;" client "${client}")
string(REPLACE "std::this_thread::sleep_for(OPEN_LEAD);" "ReplayClock::at += OPEN_LEAD;" client "${client}")
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/ReplayMm.inc" CONTENT "@client@" @ONLY)
add_executable(bo-route-test RebindTest.cpp)
target_include_directories(bo-route-test PRIVATE "${CMAKE_BINARY_DIR}")
target_link_libraries(bo-route-test PRIVATE bo-proto GTest::gtest_main enet bo-sha256 fmt::fmt)
add_test(NAME bo-route COMMAND bo-route-test)
set_tests_properties(bo-route PROPERTIES LABELS scenarios TIMEOUT 10)
target_sources(bo-route-test PRIVATE "${ROOT}/Source/Core/Core/Omc/PadSampler.cpp")

# Exercise the shipping backend's status and GameBridge's GET_MATCH_STATE cleanup
# branch without pulling in the emulator or opening a matchmaking connection.
extract("${ROOT}/Source/Core/Core/Orca/BrawlOnline/ProtoBackend.cpp"
        "::Online::SessionStatus Status() const override" "\n};" status)
string(REPLACE " const override" "" status "${status}")
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/BackendStatus.inc" CONTENT "@status@" @ONLY)
extract("${BO}/core/src/Online/GameBridge.cpp" "// Slippi: the next GET_MATCH_STATE"
        "// A ranked game aborted" cleanup)
extract("${BO}/core/src/Online/GameBridge.cpp" "bool PeerGone(" "// Tells Ranked" peer_gone)
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/PeerGone.inc" CONTENT "@peer_gone@" @ONLY)
string(REPLACE "Gprb::Session::GetLobby()" "Gprb::Session::Lobby{}" cleanup "${cleanup}")
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/PeerCleanup.inc" CONTENT "@cleanup@" @ONLY)

# Test the two halves of the pinned Twos requeue across a simulated CSS round trip.
set(matchmaking "${BO}/core/include/BrawlOnline/Online/Matchmaking.h")
extract("${matchmaking}" "enum class Mode : u8" "// SlippiMatchmaking::ProcessState" queue_modes)
extract("${matchmaking}" "struct SearchSettings" "using ConnectedCallback" queue_settings)
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/QueueSettings.inc"
     CONTENT "struct Matchmaking {
@queue_modes@
@queue_settings@
};
" @ONLY)
set(bridge "${BO}/core/src/Online/GameBridge.cpp")
extract("${bridge}" "struct TwosRequeue" "// Ranked: the search" queue_types)
extract("${bridge}" "TwosRequeue rq;" "Client::Cleanup();" queue_end)
extract("${bridge}" "if (mode == u8(Matchmaking::Mode::Twos) && s_twos_requeue"
        "if (mode == u8(Matchmaking::Mode::Ranked) && s_ranked_requeue" queue_start)
foreach(part queue_end queue_start)
  string(REPLACE "std::chrono::steady_clock::now()" "now" ${part} "${${part}}")
endforeach()
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/TwosRequeue.inc" CONTENT
"@queue_types@
void Record(const std::optional<Gprb::Session::TwosEnd>& end, const State& ms, Clock::time_point now)
{
  if (end && end->kind == Gprb::Session::TwosEndKind::Search)
  {
    @queue_end@
}
void Apply(u8 mode, Options& options, Clock::time_point now)
{
  @queue_start@
}
" @ONLY)

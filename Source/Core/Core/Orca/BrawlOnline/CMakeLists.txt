# The Brawl Online core (Externals/BrawlOnlineCore, unchanged) built into Orca:
# ORCA_BRAWL_ONLINE builds only. Source/CMakeLists.txt adds this folder after Core, whose libraries
# the core calls into, with ORCA_BRAWL_ONLINE defined and the core's UI headers on every target's
# include path (VideoCommon/OnScreenDisplay.h forwards to the core's).
#
# The core is built the way its own Dolphin tree builds it: brawl_online_core and brawl_online_ui
# from their own CMakeLists, monocypher from its own, the Dolphin-side files it needs (and GekkoNet,
# which that tree compiles into core) compiled into brawl_online_core. What that tree has and Orca
# lacks is either a stand-in header here (include/) or a small addition to an Orca header, under
# ORCA_BRAWL_ONLINE.

set(BO_ROOT ${CMAKE_SOURCE_DIR}/Externals/BrawlOnlineCore)
set(BO_SIDE ${BO_ROOT}/dolphin-side/Core)
set(BO_GEKKO ${BO_SIDE}/Brawlback/include/gekkonet/GekkoLib)

add_subdirectory(${BO_ROOT}/monocypher ${CMAKE_BINARY_DIR}/brawl-online-monocypher)
add_subdirectory(${BO_ROOT}/core ${CMAKE_BINARY_DIR}/brawl-online-core)
add_subdirectory(${BO_ROOT}/core/ui ${CMAKE_BINARY_DIR}/brawl-online-ui)

# Keep Orca's session integration and reporting policy out of the pinned tree.
# Replace just these translation units with patched copies in the build directory. Reconfigure
# on either input changing and fail closed if a release no longer matches a patch.
function(orca_bo_patch_source source patch)
  set(original "${BO_ROOT}/core/src/${source}")
  set(copy "${CMAKE_CURRENT_BINARY_DIR}/core/src/${source}")
  set(diff "${CMAKE_SOURCE_DIR}/Tools/orca/bo-core-patches/${patch}")
  configure_file("${original}" "${copy}" COPYONLY)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${diff}")
  execute_process(COMMAND "${GIT_EXECUTABLE}" apply --no-index "${diff}"
    WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}" COMMAND_ERROR_IS_FATAL ANY)
  set_source_files_properties("${original}" TARGET_DIRECTORY brawl_online_core
    PROPERTIES HEADER_FILE_ONLY ON)
  target_sources(brawl_online_core PRIVATE "${copy}")
endfunction()

# The headless engine does not serve launcher skin previews. Use only the pinned
# LiveView stand-in, without shadowing any other Dolphin headers with compat/.
configure_file("${BO_ROOT}/core/compat/include/VideoCommon/LiveView.h"
               "include/VideoCommon/LiveView.h" COPYONLY)
find_package(Git REQUIRED)
# P2PLink::TakeHost releases the second punched socket. Expose it first, on
# the build copy only, and give every consumer the same class definition.
set(link_header "BrawlOnline/Online/OnlineSession.h")
set(link_patch "${CMAKE_SOURCE_DIR}/Tools/orca/bo-core-patches/orca-ProtoLink.patch")
configure_file("${BO_ROOT}/core/include/${link_header}" "include/${link_header}" COPYONLY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${link_patch}")
execute_process(COMMAND "${GIT_EXECUTABLE}" apply --no-index "${link_patch}"
  WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}" COMMAND_ERROR_IS_FATAL ANY)
target_include_directories(brawl_online_core BEFORE PUBLIC "${CMAKE_CURRENT_BINARY_DIR}/include")

orca_bo_patch_source(Online/User.cpp orca-AppAccount.patch)
orca_bo_patch_source(Online/GameBridge.cpp orca-ProtoBridge.patch)
# The Bo backend's session is the room game's session too (Rooms.cpp's 90 s start guard, its busy
# state and the room watch), read through Orca::BoProto::Backend, which falls back to hers.
orca_bo_patch_source(Online/Rooms.cpp orca-ProtoRooms.patch)
orca_bo_patch_source(Online/OnlineClient.cpp orca-ProtoRoomSet.patch)
orca_bo_patch_source(Online/RoomWatch.cpp orca-ProtoRoomWatch.patch)
# Only a LIVE build defaults to her matchmaking and accounts hosts; any other build names none.
orca_bo_patch_source(Config/OnlineSettings.cpp orca-NonliveHosts.patch)

orca_bo_patch_source(Rollback/GameplaySession.cpp orca-ProtoSession.patch)
# Only the hybrid build pairs YouGame matchmaking with BO accounts. Its matches must
# stay off BO's ladder and history. hers-full uses the stock queue and reporter.
if(ORCA_BO_SERVERS STREQUAL "hers")
  orca_bo_patch_source(Online/Ranked.cpp hers-Ranked.patch)
  orca_bo_patch_source(Rollback/ReplayRecorder.cpp hers-ReplayRecorder.patch)
endif()

set(BO_GEKKO_SOURCES
  ${BO_GEKKO}/src/backend.cpp
  ${BO_GEKKO}/src/event.cpp
  ${BO_GEKKO}/src/game_session.cpp
  ${BO_GEKKO}/src/gekkonet.cpp
  ${BO_GEKKO}/src/input.cpp
  ${BO_GEKKO}/src/net.cpp
  ${BO_GEKKO}/src/player.cpp
  ${BO_GEKKO}/src/replay.cpp
  ${BO_GEKKO}/src/replay_session.cpp
  ${BO_GEKKO}/src/spectator_session.cpp
  ${BO_GEKKO}/src/storage.cpp
  ${BO_GEKKO}/src/stress_session.cpp
  ${BO_GEKKO}/src/sync.cpp
)

target_sources(brawl_online_core PRIVATE
  # Orca's no-op definitions of what the core calls and its Dolphin tree defines elsewhere.
  ${CMAKE_CURRENT_SOURCE_DIR}/CpuTrace.cpp
  # Orca as the core's engine (BrawlOnline::Engine), and BO mode's hooks in Orca.
  ${CMAKE_CURRENT_SOURCE_DIR}/../BoProto/Account.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/BoMode.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/Refusal.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/BoMode.h
  ${CMAKE_CURRENT_SOURCE_DIR}/BoUi.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/BoUi.h
  ${CMAKE_CURRENT_SOURCE_DIR}/OrcaEngine.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/OrcaEngine.h
  ${CMAKE_CURRENT_SOURCE_DIR}/OrcaLink.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/OrcaLink.h
  ${BO_SIDE}/Online/MatchQoS.cpp
  ${BO_SIDE}/Online/MatchQoS.h
  ${BO_SIDE}/Online/SpecialAssets.cpp
  ${BO_SIDE}/Online/SpecialAssets.h
  ${BO_SIDE}/Rollback/CardFat.cpp
  ${BO_SIDE}/Rollback/CardFat.h
  ${BO_SIDE}/Rollback/FrameProfile.cpp
  ${BO_SIDE}/Rollback/FrameProfile.h
  ${BO_SIDE}/Rollback/InputSuggest.cpp
  ${BO_SIDE}/Rollback/InputSuggest.h
  ${BO_SIDE}/Rollback/InputSuggestSource.cpp
  ${BO_SIDE}/Rollback/InputSuggestSource.h
  ${BO_SIDE}/Rollback/InputTrace.cpp
  ${BO_SIDE}/Rollback/InputTrace.h
  ${BO_SIDE}/Rollback/ReplayPlayback.cpp
  ${BO_SIDE}/Rollback/ReplayPlayback.h
  ${BO_SIDE}/Rollback/UdpSocket6.cpp
  ${BO_SIDE}/Rollback/UdpSocket6.h
  ${BO_GEKKO_SOURCES}
)
# Matchmaking is YouGame's in every BO build (ORCA_BO_YOUGAME): the core's matchmaking (ENet tickets
# to its mm) and its IPv6 probe (mm's IPv6 listener) are not compiled; Orca's files implement the
# same headers (Online/Matchmaking.h, Online/Ipv6.h). The core's files stay in its list, unchanged,
# marked header-only here.
# hers-full is the exception: the core's own matchmaking and IPv6 probe, as her Dolphin builds them.
if(NOT ORCA_BO_SERVERS STREQUAL "hers-full")
  set_source_files_properties(
    ${BO_ROOT}/core/src/Online/Matchmaking.cpp
    ${BO_ROOT}/core/src/Online/Ipv6.cpp
    TARGET_DIRECTORY brawl_online_core
    PROPERTIES HEADER_FILE_ONLY ON)
  target_sources(brawl_online_core PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/YgIpv6.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/YgMatchmaking.cpp)
endif()
target_sources(brawl_online_core PRIVATE
  # The app's network broker (netOpen/netSend/netClose) and the queue on it.
  ${CMAKE_CURRENT_SOURCE_DIR}/YgNet.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/YgNet.h
  # The match's room as the "orca" session backend's link (OrcaLink.cpp).
  ${CMAKE_CURRENT_SOURCE_DIR}/YgRoomLink.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/YgRoomLink.h
)
# An engine for BO mode alone (the root CMakeLists.txt): on without ORCA_BO_MODE=1.
if(ORCA_BO_OWN_ENGINE)
  target_compile_definitions(brawl_online_core PRIVATE ORCA_BO_OWN_ENGINE)
  message(STATUS "Brawl Online core: BO mode is on in this engine (ORCA_BO_OWN_ENGINE)")
endif()
# hers-full: the core's own "gameplay" rollback session (GekkoNet), the one stock Brawl Online
# clients play, as her Dolphin registers it (her Core/Rollback/GameplayOnlineBackend.cpp, unchanged).
if(ORCA_BO_SERVERS STREQUAL "hers-full")
  target_sources(brawl_online_core PRIVATE
    ${BO_SIDE}/Rollback/GameplayOnlineBackend.cpp
    ${BO_SIDE}/Rollback/GameplayOnlineBackend.h
    # Its Brawl hooks, as her HLE_Misc.cpp has them (HLE.cpp installs them beside FRAME_END).
    ${CMAKE_CURRENT_SOURCE_DIR}/HersHooks.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/HersHooks.h
    # The session's Wii controller host decode (Gprb::WiiSource): the core's own no-Wii-pad
    # version, unchanged, so a Wii Remote's input reaches the session through the pad thread's pass.
    # Her Dolphin's WiiPadSource.cpp (reading Wii Remotes on the host) is a later port.
    ${BO_ROOT}/core/compat/src/WiiPadSource.cpp)
endif()
# Accounts, rooms, spectating and friends (the root CMakeLists.txt's ORCA_BO_SERVERS).
if(ORCA_BO_SERVERS MATCHES "^hers")
  # The core's own backend: its Rooms.cpp (the online connection to its mm: rooms, the spectating
  # upload, friends) is compiled as it is, and its User reads the launcher's user.json and asks
  # [Online] AccountsUrl. BoMode.cpp keeps the boot offline while any of those hosts is
  # brawlonline.net's, unless this is a live hers-full build, or a live hers build on a machine
  # with the opt-in file (BoMode.h HER_SERVERS_OPT_IN_FILE).
  # Like ORCA_BO_LIVE, never in a packaging, pinned-key or ORCA_STAGING_BUILD=1 build (the GitHub
  # bo-track2-build staging flavour sets neither, for a hand test only), with the same one exception
  # (Core/CMakeLists.txt): a staging hers-full test build for a hand test on the live servers.
  # Packaged for Mac and Linux (omc-mac-build / omc-linux-build with bo_hers_full_live), that hand
  # test may also be a macOS bundle or pin a key: only hers-full, ORCA_STAGING_BUILD=1, YouGame's
  # test site (YOUGAME_STAGING) and the STAGING flat-bundle key. The PRODUCTION key passes for one
  # build only: the public hers-full build with ORCA_BO_LIVE (CMake/OrcaBoDirect.cmake).
  set(_orca_bo_hers_hand_test_pkg OFF)
  if(ORCA_BO_SERVERS STREQUAL "hers-full" AND "$ENV{ORCA_STAGING_BUILD}" STREQUAL "1" AND
     YOUGAME_STAGING AND
     ("${ORCA_BUNDLE_PUBLIC_KEY}" STREQUAL "" OR
      "${ORCA_BUNDLE_PUBLIC_KEY}" STREQUAL "8422b8b28b82aff024427d77e6c72a38d9ea75bcb6533fe706c61006f742c0ab"))
    set(_orca_bo_hers_hand_test_pkg ON)
  endif()
  include(${CMAKE_SOURCE_DIR}/CMake/OrcaBoDirect.cmake)
  orca_bo_direct_public(_orca_bo_direct_public)
  if(((ORCA_MACOS_BUNDLE OR NOT "${ORCA_BUNDLE_PUBLIC_KEY}" STREQUAL "") AND
      NOT _orca_bo_hers_hand_test_pkg AND NOT _orca_bo_direct_public) OR
     ("$ENV{ORCA_STAGING_BUILD}" STREQUAL "1" AND NOT ORCA_BO_SERVERS STREQUAL "hers-full"))
    message(FATAL_ERROR "ORCA_BO_SERVERS=hers is refused in a packaging, pinned-key or staging "
                        "build (ORCA_MACOS_BUNDLE, ORCA_BUNDLE_PUBLIC_KEY, ORCA_STAGING_BUILD=1), "
                        "except a staging hers-full hand-test build (packaged or pinned: "
                        "YOUGAME_STAGING=ON and the STAGING key only) and the public live "
                        "hers-full build (the PRODUCTION key only, no staging setting)")
  endif()
  message(WARNING "Brawl Online core: accounts, rooms, spectating and friends on the core's own "
                  "backend (ORCA_BO_SERVERS=hers); matchmaking stays YouGame's")
else()
  # YouGame's: the core's rooms connection is not compiled either; YgRooms.cpp implements
  # Online/Rooms.h with no network.
  set_source_files_properties(
    ${BO_ROOT}/core/src/Online/Rooms.cpp
    TARGET_DIRECTORY brawl_online_core
    PROPERTIES HEADER_FILE_ONLY ON)
  target_sources(brawl_online_core PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/YgRooms.cpp)
  message(STATUS "Brawl Online core: YouGame's matchmaking and rooms (ORCA_BO_SERVERS=yougame)")
endif()
# brawl_online_ui is compiled as the core is (its own CMakeLists copies core's settings into both),
# so both get the include directories and definitions the core's Dolphin tree gives core.
foreach(bo_target brawl_online_core brawl_online_ui)
  target_include_directories(${bo_target} PRIVATE
    # Orca's stand-ins for the Dolphin-side headers the core uses and Orca has no counterpart of.
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    # The Dolphin-side files (Core/Online/..., Core/Rollback/..., Core/Brawlback/...).
    ${BO_ROOT}/dolphin-side
    # GekkoNet, as the core's Dolphin tree builds it.
    ${BO_GEKKO}/include
    ${BO_GEKKO}/include/private
    ${BO_GEKKO}/thirdparty
  )
  target_compile_definitions(${bo_target} PRIVATE GEKKONET_STATIC GEKKONET_NO_ASIO)
endforeach()
# The core copies core's include directories, which carry LZ4's bundled xxhash.h (an older one,
# without XXH3) ahead of xxHash's own: xxHash's goes first.
get_target_property(bo_xxhash xxhash::xxhash ALIASED_TARGET)
if(NOT bo_xxhash)
  set(bo_xxhash xxhash::xxhash)
endif()
target_include_directories(brawl_online_core BEFORE PRIVATE
  $<TARGET_PROPERTY:${bo_xxhash},INTERFACE_INCLUDE_DIRECTORIES>)
# The libraries the core's files include directly (core links them privately, so they are not on
# brawl_online_core's include path through it).
target_link_libraries(brawl_online_core PRIVATE
  imgui
  MbedTLS::mbedtls
  sfml-network
  xxhash::xxhash
  ZLIB::ZLIB
)
if(MSVC)
  set_source_files_properties(${BO_GEKKO_SOURCES} TARGET_DIRECTORY brawl_online_core
    PROPERTIES COMPILE_FLAGS "/WX- /wd4018 /wd4389 /wd4244 /wd4267")
else()
  set_source_files_properties(
    ${BO_GEKKO}/src/backend.cpp
    ${BO_GEKKO}/src/replay.cpp
    ${BO_GEKKO}/src/replay_session.cpp
    TARGET_DIRECTORY brawl_online_core
    PROPERTIES COMPILE_OPTIONS "-fexceptions")
endif()
# The on-screen messages are brawl_online_ui's (VideoCommon/OnScreenDisplay.h): everything that
# links videocommon links it.
target_link_libraries(videocommon PUBLIC brawl_online_ui)
target_link_libraries(dolphin-nogui PRIVATE brawl_online_core brawl_online_ui)
# Orca's core calls into the files above (the engine's registration, BO mode's hooks), as the core's
# own Dolphin tree's core does: static libraries that use each other, which CMake repeats on the
# link line where the linker needs it.
target_link_libraries(core PRIVATE brawl_online_core)
# Orca's OSD and presenter call BO mode's UI (BoUi.h) the same way.
target_link_libraries(videocommon PRIVATE brawl_online_core)

message(STATUS "Brawl Online core: built in (ORCA_BRAWL_ONLINE), from ${BO_ROOT}")

# Orca's BO protocol scheduler and CPU-thread hooks. The standalone tests build
# the same scheduler sources without the Dolphin-facing ProtoHooks adapter.
target_sources(core PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/ProtoHooks.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../BoProto/Checksum.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../BoProto/Pads.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../BoProto/Scheduler.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../BoProto/Suggest.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../BoProto/TimeSync.cpp
)
# These sources use the same GekkoLib message headers, XXH3, ENet, and mbedTLS
# include paths and definitions as the pinned message library.
target_sources(brawl_online_core PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/ProtoBackend.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../BoProto/Control.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../BoProto/SetupHash.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../BoProto/Mm.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../BoProto/Wire.cpp
)
# Mm.cpp's tickets carry her release as appVersion in every BO config. In hers-full the core's own
# files send it too (APP_VERSION, User.h). Only the files that name it get the definition, found at
# every configure, so a new release number compiles those few again and not the whole engine. Any
# other file would see User.h's default, so a header or another target that names it stops the
# configure.
if(ORCA_BO_SERVERS STREQUAL "hers-full")
  get_target_property(bo_sources brawl_online_core SOURCES)
  get_target_property(bo_source_dir brawl_online_core SOURCE_DIR)
  set(bo_version_files)
  foreach(source IN LISTS bo_sources)
    get_filename_component(source "${source}" ABSOLUTE BASE_DIR "${bo_source_dir}")
    if(source MATCHES "\\.(c|cpp)$" AND EXISTS "${source}")
      file(STRINGS "${source}" bo_uses REGEX "APP_VERSION")
      if(bo_uses)
        set_property(SOURCE "${source}" TARGET_DIRECTORY brawl_online_core
          APPEND PROPERTY COMPILE_DEFINITIONS "BRAWL_ONLINE_APP_VERSION=\"${ORCA_BO_APP_VERSION}\"")
        get_filename_component(bo_name "${source}" NAME)
        list(APPEND bo_version_files "${bo_name}")
      endif()
    endif()
  endforeach()
  list(REMOVE_DUPLICATES bo_version_files)
  foreach(name Matchmaking.cpp OnlineClient.cpp Rooms.cpp User.cpp Mm.cpp)
    if(NOT name IN_LIST bo_version_files)
      message(FATAL_ERROR "${name} no longer names APP_VERSION: check where the core sends its release")
    endif()
  endforeach()
  file(GLOB_RECURSE bo_other "${BO_ROOT}/core/include/*.h" "${BO_ROOT}/core/ui/*.h"
    "${BO_ROOT}/core/ui/*.cpp" "${BO_ROOT}/dolphin-side/Core/Online/*.h"
    "${BO_ROOT}/dolphin-side/Core/Rollback/*.h")
  list(FILTER bo_other EXCLUDE REGEX "/Online/User\\.h$")
  foreach(source IN LISTS bo_other)
    file(STRINGS "${source}" bo_uses REGEX "APP_VERSION")
    if(bo_uses)
      message(FATAL_ERROR "${source} names APP_VERSION: give its users BRAWL_ONLINE_APP_VERSION")
    endif()
  endforeach()
  message(STATUS "Brawl Online core: appVersion ${ORCA_BO_APP_VERSION} in ${bo_version_files}")
else()
  set_property(SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/../BoProto/Mm.cpp TARGET_DIRECTORY brawl_online_core
    APPEND PROPERTY COMPILE_DEFINITIONS "BRAWL_ONLINE_APP_VERSION=\"${ORCA_BO_APP_VERSION}\"")
endif()
if(MSVC)
  # zpp_bits' reflection bindings and unreachable fallback instantiate in the
  # wire codec. Keep warnings fatal for the rest of the protocol and engine.
  set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/../BoProto/Wire.cpp
    TARGET_DIRECTORY brawl_online_core PROPERTIES COMPILE_OPTIONS "/wd4189;/wd4702")
endif()

# The Brawl Online core (Externals/BrawlOnlineCore, its files unchanged except two hers-build
# switches: Ranked.cpp reports nothing and ReplayRecorder.cpp streams nothing) built into Orca:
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
  ${CMAKE_CURRENT_SOURCE_DIR}/BoMode.cpp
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
set_source_files_properties(
  ${BO_ROOT}/core/src/Online/Matchmaking.cpp
  ${BO_ROOT}/core/src/Online/Ipv6.cpp
  TARGET_DIRECTORY brawl_online_core
  PROPERTIES HEADER_FILE_ONLY ON)
target_sources(brawl_online_core PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/YgIpv6.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/YgMatchmaking.cpp
  # The app's network broker (netOpen/netSend/netClose) and the queue on it.
  ${CMAKE_CURRENT_SOURCE_DIR}/YgNet.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/YgNet.h
  # The match's room as the "orca" session backend's link (OrcaLink.cpp).
  ${CMAKE_CURRENT_SOURCE_DIR}/YgRoomLink.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/YgRoomLink.h
)
# Accounts, rooms, spectating and friends (the root CMakeLists.txt's ORCA_BO_SERVERS).
if(ORCA_BO_SERVERS STREQUAL "hers")
  # The core's own backend: its Rooms.cpp (the online connection to its mm: rooms, the spectating
  # upload, friends) is compiled as it is, and its User reads the launcher's user.json and asks
  # [Online] AccountsUrl. BoMode.cpp keeps the boot offline while any of those hosts is
  # brawlonline.net's, unless the machine has the opt-in file (BoMode.h HER_SERVERS_OPT_IN_FILE).
  # Like ORCA_BO_LIVE, never in a packaging, pinned-key or ORCA_STAGING_BUILD=1 build (the GitHub
  # bo-track2-build staging flavour sets neither, for a hand test only).
  if(ORCA_MACOS_BUNDLE OR NOT "${ORCA_BUNDLE_PUBLIC_KEY}" STREQUAL "" OR
     "$ENV{ORCA_STAGING_BUILD}" STREQUAL "1")
    message(FATAL_ERROR "ORCA_BO_SERVERS=hers is refused in a packaging, pinned-key or staging "
                        "build (ORCA_MACOS_BUNDLE, ORCA_BUNDLE_PUBLIC_KEY, ORCA_STAGING_BUILD=1)")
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

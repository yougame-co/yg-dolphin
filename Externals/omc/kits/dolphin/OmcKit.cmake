# The OMC Dolphin kit, for a fork's CMake. After add_subdirectory(Externals/omc):
#   include(Externals/omc/kits/dolphin/OmcKit.cmake)
#   omc_kit_attach(core)        # the target that builds Source/Core/Core
# It adds the kit and its game modules to that target, links libomc (and omc-bpp0-ram, GPL, for the
# Brawl P+ module), and picks the Dolphin memory API the fork has.
# SPDX-License-Identifier: MIT OR Apache-2.0
set(OMC_KIT_DIR ${CMAKE_CURRENT_LIST_DIR})
# With the YouGame library, OmcKitFind compiles yougame.h's implementation and, when the app starts the
# game, calls yg_init with caps "pads controls" for the app's controllers (OmcKitFind::AppPad). OFF for
# a fork that compiles yougame.h and calls yg_init itself (it puts "pads controls" in its own caps).
option(OMC_KIT_YG_CLIENT "OmcKitFind runs the game's yougame.h client (the app's pads)" ON)
option(OMC_KIT_TEST_EMBED_FOCUS "Report SI samples for the Windows embed integration test" OFF)
option(OMC_KIT_TWO_SEAT "Build the Project+ NoGUI input script for tools/two_seats.py" OFF)
# The YouGame library release the kit is built and tested against.
set(OMC_KIT_YOUGAME_NATIVE v0.1.10)

option(OMC_KIT_V4 "Compile the OMC1 group driver and advertise its wire minor" ON)

function(omc_kit_attach target)
  if(WIN32 AND OMC_KIT_TEST_EMBED_FOCUS)
    target_compile_definitions(${target} PRIVATE OMC_KIT_TEST_EMBED_FOCUS=1)
  endif()
  target_compile_definitions(${target} PRIVATE OMC_KIT_V4=$<BOOL:${OMC_KIT_V4}>)
  if(OMC_KIT_TWO_SEAT)
    target_compile_definitions(${target} PRIVATE OMC_KIT_TWO_SEAT=1)
  endif()
  file(GLOB omc_kit_profiles CONFIGURE_DEPENDS ${OMC_KIT_DIR}/profiles/*.cpp)
  # OmcKitMenu: a game's own online menu on the kit (OmcKitMenu.h); it needs only OmcKitFind's API,
  # so it builds with or without the YouGame library.
  target_sources(${target} PRIVATE ${OMC_KIT_DIR}/OmcKit.cpp ${OMC_KIT_DIR}/OmcKitMenu.cpp
    ${omc_kit_profiles})
  target_include_directories(${target} PRIVATE ${OMC_KIT_DIR})
  # GPL helpers the modules share (gpl/, GPL-2.0-or-later like the modules that use them): the Wii SD
  # card's gameplay fingerprint, read with the fork's File::IOFile (Common/IOFile.h, Dolphin since 2020).
  if(EXISTS ${PROJECT_SOURCE_DIR}/Source/Core/Common/IOFile.h)
    target_sources(${target} PRIVATE ${OMC_KIT_DIR}/gpl/CardFat.cpp ${OMC_KIT_DIR}/gpl/CardFingerprint.cpp)
    target_compile_definitions(${target} PRIVATE OMC_KIT_CARD=1)
    # Orca's IOFile has SharedAccess::ReadWrite; upstream Dolphin's Default already lets others write.
    file(STRINGS ${PROJECT_SOURCE_DIR}/Source/Core/Common/IOFile.h omc_kit_rw REGEX "^[ \t]*ReadWrite,")
    if(omc_kit_rw)
      target_compile_definitions(${target} PRIVATE OMC_KIT_CARD_RW=1)
    endif()
  endif()
  # Find on YouGame (OmcKitFind) when the YouGame online library's headers are there:
  # OMC_KIT_YOUGAME_DIR, else <fork>/Externals/yougame (yougame.h and online/yougame_online.h).
  if(NOT OMC_KIT_YOUGAME_DIR)
    set(OMC_KIT_YOUGAME_DIR ${PROJECT_SOURCE_DIR}/Externals/yougame)
  endif()
  # The library ships online/yougame_online.h; a fork that vendored the headers flat (Orca) works too.
  # Only these two headers reach the core, through forwarding headers in the build tree: the
  # library's folder itself never goes on the include path (its top holds VERSION, which a
  # case-insensitive disk hands to every `#include <version>`).
  set(online_h "")
  if(EXISTS ${OMC_KIT_YOUGAME_DIR}/online/yougame_online.h)
    set(online_h ${OMC_KIT_YOUGAME_DIR}/online/yougame_online.h)
  elseif(EXISTS ${OMC_KIT_YOUGAME_DIR}/yougame_online.h)
    set(online_h ${OMC_KIT_YOUGAME_DIR}/yougame_online.h)
  endif()
  if(online_h)
    # A library older than the kit's: stop here with the fix, not with a page of compile errors.
    file(STRINGS ${OMC_KIT_YOUGAME_DIR}/yougame.h omc_kit_pads REGEX "yg_pads_latest[ \t]*\\(")
    file(STRINGS ${OMC_KIT_YOUGAME_DIR}/yougame.h omc_kit_watch REGEX "on_replay_request")
    file(STRINGS ${OMC_KIT_YOUGAME_DIR}/yougame.h omc_kit_claim REGEX "yg_replay_claim[ \t]*\\(")
    file(STRINGS ${OMC_KIT_YOUGAME_DIR}/yougame.h omc_kit_read REGEX "yg_replay_read[ \t]*\\(")
    if(NOT omc_kit_pads OR NOT omc_kit_watch OR NOT omc_kit_claim OR NOT omc_kit_read)
      message(FATAL_ERROR "OMC kit: ${OMC_KIT_YOUGAME_DIR} is older than yougame-native "
        "${OMC_KIT_YOUGAME_NATIVE}, which the kit needs (pads and replay requests). Replace it with: git clone "
        "--depth 1 --branch ${OMC_KIT_YOUGAME_NATIVE} https://github.com/yougame-co/yougame-native "
        "Externals/yougame")
    endif()
    set(fwd ${CMAKE_CURRENT_BINARY_DIR}/omc_kit_yougame)
    file(CONFIGURE OUTPUT ${fwd}/yougame_online.h CONTENT "#include \"${online_h}\"\n")
    file(CONFIGURE OUTPUT ${fwd}/yougame.h CONTENT "#include \"${OMC_KIT_YOUGAME_DIR}/yougame.h\"\n")
    target_sources(${target} PRIVATE ${OMC_KIT_DIR}/OmcKitFind.cpp ${OMC_KIT_DIR}/OmcKitPool.cpp)
    target_include_directories(${target} SYSTEM PRIVATE ${fwd})
    target_link_libraries(${target} PRIVATE ${CMAKE_DL_LIBS})
    if(OMC_KIT_YG_CLIENT)
      target_compile_definitions(${target} PRIVATE OMC_KIT_YG_CLIENT=1)
      if(WIN32)
        target_link_libraries(${target} PRIVATE advapi32 shell32 ole32)  # yougame.h's implementation
      endif()
    else()
      target_compile_definitions(${target} PRIVATE OMC_KIT_YG_CLIENT=0)
    endif()
  else()
    # No library: Find says so and the rest of the kit (Play by code, the Qt menu) still links.
    target_sources(${target} PRIVATE ${OMC_KIT_DIR}/OmcKitFindNone.cpp)
  endif()
  target_link_libraries(${target} PRIVATE omc)
  if(TARGET omc-bpp0-ram)
    target_link_libraries(${target} PRIVATE omc-bpp0-ram)
  endif()
  # Dolphin since 2023 has Core::System and the CPUThreadGuard; older forks the global PowerPC state.
  if(EXISTS ${PROJECT_SOURCE_DIR}/Source/Core/Core/System.h)
    target_compile_definitions(${target} PRIVATE OMC_KIT_DOLPHIN_GUARD=1)
  else()
    target_compile_definitions(${target} PRIVATE OMC_KIT_DOLPHIN_GUARD=0)
  endif()
  # The list of modules, written here so the linker keeps each one (OMC_KIT_PROFILE in OmcProfile.h).
  set(decl "")
  set(rows "")
  foreach(p ${omc_kit_profiles})
    get_filename_component(n ${p} NAME_WE)
    string(APPEND decl "::OmcKit::Profile* omc_kit_make_${n}();\n")
    string(APPEND rows "  {\"${n}\", omc_kit_make_${n}},\n")
  endforeach()
  list(LENGTH omc_kit_profiles count)
  set(list_cpp ${CMAKE_CURRENT_BINARY_DIR}/OmcKitProfiles.cpp)
  file(CONFIGURE OUTPUT ${list_cpp} CONTENT "// Written by OmcKit.cmake.\n#include \"OmcProfile.h\"\n${decl}namespace OmcKit\n{\nextern const ProfileEntry omc_kit_profiles[] = {\n${rows}  {nullptr, nullptr}};\nextern const int omc_kit_profile_count = ${count};\n}\n")
  target_sources(${target} PRIVATE ${list_cpp})
endfunction()

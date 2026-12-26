# The OMC kit's Qt menu (OmcKitQt), for a Dolphin fork's frontend. After omc_kit_attach(core):
#   include(${CMAKE_SOURCE_DIR}/Externals/omc/kits/dolphin-qt/OmcKitQt.cmake)
#   omc_kit_attach_qt(<frontend target>)
# A fork with no YouGame code of its own also names its listing, and the kit puts the YouGame online
# library and its yougame-native.json next to the program (needs Externals/yougame, or
# OMC_KIT_YOUGAME_DIR, with the library's source):
#   omc_kit_attach_qt(<target> SLUG <listing slug> [PROFILE <omc profile>] [POOL <pool>] [STAGING]
#                     [EMBED_TITLE <window title>])
# SPDX-License-Identifier: MIT OR Apache-2.0
set(OMC_KIT_QT_DIR ${CMAKE_CURRENT_LIST_DIR})

function(omc_kit_attach_qt target)
  cmake_parse_arguments(PARSE_ARGV 1 A "STAGING" "SLUG;PROFILE;POOL;VERSION;EMBED_TITLE" "")
  target_sources(${target} PRIVATE ${OMC_KIT_QT_DIR}/OmcKitQt.cpp ${OMC_KIT_QT_DIR}/OmcKitQtWatch.cpp)
  if(WIN32 AND OMC_KIT_TEST_EMBED_FOCUS)
    target_compile_definitions(${target} PRIVATE OMC_KIT_TEST_EMBED_FOCUS=1)
  endif()
  target_include_directories(${target} PRIVATE ${OMC_KIT_QT_DIR} ${OMC_KIT_QT_DIR}/../dolphin)
  target_link_libraries(${target} PRIVATE omc)
  if(NOT A_SLUG)
    return()  # the fork ships the library and its yougame-native.json itself
  endif()
  if(NOT OMC_KIT_YOUGAME_DIR)
    set(OMC_KIT_YOUGAME_DIR ${PROJECT_SOURCE_DIR}/Externals/yougame)
  endif()
  if(NOT EXISTS ${OMC_KIT_YOUGAME_DIR}/online/CMakeLists.txt)
    message(FATAL_ERROR "omc_kit_attach_qt(SLUG ${A_SLUG}) builds the YouGame online library from "
      "${OMC_KIT_YOUGAME_DIR}/online, which isn't there. Clone it there (git clone --depth 1 --branch "
      "v0.1.24 https://github.com/yougame-co/yougame-native Externals/yougame) or set "
      "OMC_KIT_YOUGAME_DIR, or leave SLUG out to build without Find.")
  endif()
  if(NOT TARGET yougame_online)
    add_subdirectory(${OMC_KIT_YOUGAME_DIR}/online ${CMAKE_BINARY_DIR}/yougame_online EXCLUDE_FROM_ALL)
    if(NOT MSVC)
      # Dolphin builds with -fno-exceptions everywhere; the library uses try/catch at its C boundary.
      target_compile_options(yougame_online PRIVATE -fexceptions)
    endif()
  endif()
  add_dependencies(${target} yougame_online)
  if(APPLE)
    set(dir "$<TARGET_BUNDLE_CONTENT_DIR:${target}>/Frameworks")
  else()
    set(dir "$<TARGET_FILE_DIR:${target}>")
  endif()
  add_custom_command(TARGET ${target} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${dir}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:yougame_online> "${dir}" VERBATIM)
  # The library reads this beside the program: the listing, and the pool and profile of the builds
  # this one plays (the profile defaults to <slug>@0, the pool to the listing's own).
  set(json "{\"slug\": \"${A_SLUG}\", \"version\": \"${A_VERSION}\"")
  if(A_STAGING)
    string(APPEND json ", \"staging\": true")
  endif()
  if(A_PROFILE)
    string(APPEND json ", \"omc_profile\": \"${A_PROFILE}\"")
  endif()
  if(A_POOL)
    string(APPEND json ", \"pool\": \"${A_POOL}\"")
  endif()
  if(DEFINED A_EMBED_TITLE)
    # Match the launcher's window-name rules and keep the JSON string literal.
    string(LENGTH "${A_EMBED_TITLE}" title_length)
    if(title_length GREATER 64 OR NOT A_EMBED_TITLE MATCHES "^[A-Za-z0-9 ._:+-]+$")
      message(FATAL_ERROR "EMBED_TITLE needs 1-64 letters, digits, spaces or . _ : + -")
    endif()
    # QWindowsContext::classNamePrefix + registerWindowClass for a normal Qt 6 main window.
    if(NOT Qt6_VERSION MATCHES "^([0-9]+)\\.([0-9]+)\\.([0-9]+)")
      message(FATAL_ERROR "EMBED_TITLE needs find_package(Qt6 ...) before omc_kit_attach_qt")
    endif()
    set(prefix "Qt${CMAKE_MATCH_1}${CMAKE_MATCH_2}${CMAKE_MATCH_3}")
    if(TARGET Qt6::Core)
      get_target_property(debug_core Qt6::Core IMPORTED_LOCATION_DEBUG)
      if(debug_core)
        string(APPEND prefix "$<$<CONFIG:Debug>:d>")
      endif()
    endif()
    string(APPEND json ", \"embed\": {\"class\": \"${prefix}QWindowIcon\", \"title\": \"${A_EMBED_TITLE}\"}")
  endif()
  file(GENERATE OUTPUT "$<TARGET_FILE_DIR:${target}>/yougame-native.json" CONTENT "${json}}\n")
endfunction()

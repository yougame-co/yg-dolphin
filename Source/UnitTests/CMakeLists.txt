enable_testing()
if(ORCA_BUILD_DISC_TOOLS)
  add_test(NAME OrcaDiscToolVersion
    COMMAND ${CMAKE_COMMAND}
      -DTOOL=$<TARGET_FILE:orca-disc-tool> -DVERSION=${ORCA_VERSION}
      -DSOURCE=${CMAKE_SOURCE_DIR}
      -P ${CMAKE_CURRENT_SOURCE_DIR}/OrcaDiscToolVersion.cmake)
endif()
add_custom_target(unittests)
add_custom_command(TARGET unittests POST_BUILD COMMAND ${CMAKE_CTEST_COMMAND} "--output-on-failure")

string(APPEND CMAKE_RUNTIME_OUTPUT_DIRECTORY "/Tests")

add_executable(tests EXCLUDE_FROM_ALL UnitTestsMain.cpp StubHost.cpp)
set_target_properties(tests PROPERTIES FOLDER Tests)
target_link_libraries(tests PRIVATE fmt::fmt gtest::gtest core uicommon)
add_test(NAME tests COMMAND tests)
# The unittests target runs CTest here, outside the library's own test directory.
set_target_properties(receipts_test replays_test PROPERTIES
  FOLDER Tests RUNTIME_OUTPUT_DIRECTORY "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
# Exercise the packaged relay against the fake desktop. Refresh it even when only the SDK changed.
add_custom_target(test_online_host
  COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:yougame_online>" "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
  DEPENDS yougame_online VERBATIM)
add_dependencies(tests receipts_test replays_test test_online_host)
add_test(NAME receipts COMMAND receipts_test)
add_test(NAME replays COMMAND replays_test)
# File::GetSysDirectory uses the bundle layout even for the unbundled macOS test executable.
set(test_resources "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
if(APPLE)
  string(APPEND test_resources "/Contents/Resources")
endif()
add_custom_command(TARGET tests POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E remove_directory "${test_resources}/Sys"
  COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_SOURCE_DIR}/Data/Sys" "${test_resources}/Sys"
)
add_dependencies(unittests tests)

macro(add_dolphin_test target)
  add_library(${target} OBJECT ${ARGN})
  target_link_libraries(${target} PUBLIC fmt::fmt gtest::gtest PRIVATE core uicommon)
  target_link_libraries(tests PRIVATE ${target})
endmacro()

add_subdirectory(Common)
add_subdirectory(Core)
add_subdirectory(VideoCommon)

if(ORCA_BRAWL_ONLINE)
  add_dolphin_test(BrawlOnlineCoreTest Core/Orca/BrawlOnlineCoreTest.cpp)
  target_link_libraries(BrawlOnlineCoreTest PRIVATE brawl_online_core brawl_online_ui)
  target_include_directories(BrawlOnlineCoreTest PRIVATE
    ${CMAKE_SOURCE_DIR}/Source/Core/Core/Orca/BrawlOnline/include)
  add_dolphin_test(OrcaBrawlOnlineModeTest Core/Orca/BrawlOnlineModeTest.cpp)
  target_link_libraries(OrcaBrawlOnlineModeTest PRIVATE brawl_online_core brawl_online_ui)
  add_dolphin_test(OrcaBrawlOnlineStartupTest Core/Orca/BrawlOnlineStartupTest.cpp)
  target_link_libraries(OrcaBrawlOnlineStartupTest PRIVATE brawl_online_core brawl_online_ui)
  add_dolphin_test(OrcaBrawlOnlineUiTest Core/Orca/BrawlOnlineUiTest.cpp)
  target_link_libraries(OrcaBrawlOnlineUiTest PRIVATE brawl_online_core brawl_online_ui imgui)
  add_dolphin_test(OrcaBrawlOnlineYouGameTest Core/Orca/BrawlOnlineYouGameTest.cpp)
  target_link_libraries(OrcaBrawlOnlineYouGameTest PRIVATE brawl_online_core brawl_online_ui)
  add_dolphin_test(OrcaBrawlOnlineYgNetTest Core/Orca/BrawlOnlineYgNetTest.cpp)
  target_link_libraries(OrcaBrawlOnlineYgNetTest PRIVATE brawl_online_core brawl_online_ui)
  add_dolphin_test(OrcaBrawlOnlineYgRoomLinkTest Core/Orca/BrawlOnlineYgRoomLinkTest.cpp)
  target_link_libraries(OrcaBrawlOnlineYgRoomLinkTest PRIVATE brawl_online_core brawl_online_ui)
  target_link_libraries(tests PRIVATE brawl_online_core brawl_online_ui)
  orca_bo_copy_resources(tests)
  if(MSVC)
    # Every object of the core's libraries goes into the test program, not only those it calls:
    # the link proves all of the core resolves against Orca.
    target_link_options(tests PRIVATE
      "/WHOLEARCHIVE:$<TARGET_FILE:brawl_online_core>"
      "/WHOLEARCHIVE:$<TARGET_FILE:brawl_online_ui>")
  endif()
endif()
add_dolphin_test(LocalInputTest InputCommon/LocalInputTest.cpp)

add_dolphin_test(ShortcutsTest InputCommon/ShortcutsTest.cpp)
add_dolphin_test(MenuClickTest InputCommon/MenuClickTest.cpp)
add_dolphin_test(ShortcutMappingTest InputCommon/ShortcutMappingTest.cpp)
if(WIN32)
  add_dolphin_test(DInputKeyboardMouseTest InputCommon/DInputKeyboardMouseTest.cpp)
endif()

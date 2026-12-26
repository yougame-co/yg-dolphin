# Compile just the pinned reference functions alongside the memory-image tests.
# Neither the stock session nor its engine dependencies enter the executable.
if(NOT PROJECT_NAME STREQUAL "BoProtoTests")
  return()
endif()
get_filename_component(root "${CMAKE_CURRENT_LIST_DIR}/../../../../.." ABSOLUTE)
set(rollback "${root}/Externals/BrawlOnlineCore/core/src/Rollback")
function(extract file first last out)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${file}")
  file(READ "${file}" source)
  string(FIND "${source}" "${first}" start)
  if(start LESS 0)
    message(FATAL_ERROR "Missing reference function ${first}")
  endif()
  string(SUBSTRING "${source}" ${start} -1 source)
  string(FIND "${source}" "${last}" stop)
  if(stop LESS 0)
    message(FATAL_ERROR "Missing end marker ${last}")
  endif()
  string(SUBSTRING "${source}" 0 ${stop} section)
  set(${out} "${section}" PARENT_SCOPE)
endfunction()
extract("${rollback}/GameplayRollback.cpp" "template <typename Fn>\nstatic void ForEachMatchEntry(" "bool IsGameSet(" fighters)
extract("${rollback}/GameplaySession.cpp" "u32 FrameChecksum(" "// -----" checksum)
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/StockChecksum.inc" CONTENT "@fighters@\n@checksum@" @ONLY)
include_directories("${CMAKE_BINARY_DIR}")
add_compile_definitions(BO_CHECKSUM_ORACLE)

# Exercise the real GameCube conversion without linking the controller manager.
extract("${root}/Source/Core/Core/Omc/LocalPad.cpp" "std::array<u8, PAD_BYTES> GamePad("
        "std::optional<GCPadStatus> PeekPad(" converter)
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/GamePad.inc" CONTENT "@converter@" @ONLY)

# Compile the pinned report builders and set counter, with the network boundary
# replaced by a collector in RankedReports.inc. Fail on upstream drift.
set(ranked "${rollback}/../Online/Ranked.cpp")
extract("${ranked}" "constexpr int MAX_PLAYERS =" "std::mutex s_mutex" report_types)
extract("${ranked}" "// The current ranked set." "Clock::duration ReportBackoff" report_state)
extract("${ranked}" "void EnqueueLeave(" "}  // namespace" report_jobs)
extract("${rollback}/../Online/GameSetup.cpp" "std::optional<u8> SideOfPort("
        "std::optional<StepReport> TakeStepReport(" side_lookup)
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/StockSide.inc" CONTENT "@side_lookup@" @ONLY)
extract("${ranked}" "void OnGameResult(" "void OnPingDeclined(" report_game)
extract("${ranked}" "void OnCleanup(" "bool IsSetOver()" report_cleanup)
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/StockRanked.inc"
     CONTENT "@report_types@\n@report_state@\n" @ONLY)
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/StockReports.inc"
     CONTENT "@report_jobs@\n@report_game@\n@report_cleanup@" @ONLY)
target_link_libraries(bo-proto-tests PRIVATE fmt::fmt)

# Use the pinned team placement rules in the standalone backend tests too.
extract("${rollback}/../Online/GameSetup.cpp" "TeamSetup DecideTeams(" "int StagePickPort(" placement)
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/StockPlacement.cpp" CONTENT
     "#include <algorithm>\n#include \"BrawlOnline/Online/GameSetup.h\"\nnamespace Online::GameSetup {\n@placement@\n}\n" @ONLY)
target_sources(bo-proto PRIVATE "${CMAKE_BINARY_DIR}/StockPlacement.cpp")

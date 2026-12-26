# Orca's 1v1 protocol at 211740c678, with private omc0_ names. Its HELLO field 10
# offers SUGGEST (1) only, byte for byte as Orca 0.9.66 sent it, since upstream and the
# deployed kits use that field for the engine release. The feature mask (SUGGEST,
# time sync v2: each SYNC then carries 4 more bytes) is HELLO field 19 (OMC #151).
# Keep the arrival stamps, prediction, clock and timeouts together. Share the
# record, profile, ticket and identity code with upstream.
add_library(orca-omc0 STATIC session.c udp.c)
get_target_property(omc_source_dir omc SOURCE_DIR)
target_include_directories(orca-omc0 PRIVATE "${omc_source_dir}/src")
target_link_libraries(orca-omc0 PUBLIC omc)
set_target_properties(orca-omc0 PROPERTIES C_STANDARD 99 C_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON)
if(NOT WIN32)
  target_compile_definitions(orca-omc0 PRIVATE _POSIX_C_SOURCE=200809L)
endif()

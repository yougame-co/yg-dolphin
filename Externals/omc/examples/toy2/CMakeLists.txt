# toy2 and its partner: cmake -S examples/toy2 -B examples/toy2/build && cmake --build examples/toy2/build
#   omcshared  libomc as a shared library, for toy2.py (ctypes)
#   ctoy       the C toy (../toy.h) able to host as well as join, for live matches against toy2
#   omc, toy   the kit and the C toy's own adapter, as the top-level build makes them
cmake_minimum_required(VERSION 3.13)
project(toy2 LANGUAGES C)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

set(OMC_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)
set(OMC_TOOLS ON CACHE BOOL "" FORCE)
set(OMC_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(${OMC_ROOT} libomc)

file(GLOB OMC_SOURCES ${OMC_ROOT}/src/*.c)
add_library(omcshared SHARED ${OMC_SOURCES} shim.c)
target_include_directories(omcshared PRIVATE ${OMC_ROOT}/include)
set_target_properties(omcshared PROPERTIES C_STANDARD 99 WINDOWS_EXPORT_ALL_SYMBOLS ON
                      LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR} RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
if(MINGW) # shim.c's one dllexport would otherwise make GNU ld export only that (WINDOWS_EXPORT_ALL_SYMBOLS is MSVC's)
  target_link_options(omcshared PRIVATE -Wl,--export-all-symbols)
endif()
if(WIN32)
  target_link_libraries(omcshared PRIVATE ws2_32)
else()
  find_package(Threads REQUIRED)
  target_link_libraries(omcshared PRIVATE Threads::Threads)
  target_compile_definitions(omcshared PRIVATE _POSIX_C_SOURCE=200809L)
  if(APPLE)
    target_compile_definitions(omcshared PRIVATE _DARWIN_C_SOURCE)
  endif()
endif()

add_executable(ctoy ctoy.c)
target_link_libraries(ctoy PRIVATE omc)
set_target_properties(ctoy PROPERTIES C_STANDARD 99 RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
set_target_properties(omc-tool toy PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

enable_testing()
if(NOT CMAKE_CROSSCOMPILING)
  find_package(Python3 QUIET COMPONENTS Interpreter)
  if(Python3_Interpreter_FOUND)
    add_test(NAME ctypes_omc1 COMMAND ${CMAKE_COMMAND} -E env "TOY2_LIB=$<TARGET_FILE:omcshared>"
             "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/test_omc1.py")
    add_test(NAME ctypes_sizes COMMAND ${CMAKE_COMMAND} -E env "TOY2_LIB=$<TARGET_FILE:omcshared>"
             "${Python3_EXECUTABLE}" -B -c [=[
import toy2 as t
lib = t.library()
assert lib.omc_sizeof_config() == lib.omc_sizeof_config_v2() == t.C.sizeof(t.ConfigV2) == t.Config.input_schema.offset
assert lib.omc_sizeof_config_v3() == t.C.sizeof(t.Config)
assert t.Config.struct_size.offset == t.Stats.struct_size.offset == 0
assert t.Config.engine_release.offset == 152 and t.Config.resim_budget_us.offset == 160
assert t.Config.pacing.offset == 184 and t.Config.input_schema.offset == 192
assert t.C.sizeof(t.Config) == 200
assert t.Stats.resim_frames.offset == 80 and t.Stats.pacing_corrections.offset == 104
assert t.Stats.pacing_held_us.offset == 112 and t.C.sizeof(t.Stats) == 136
secret = t.C.create_string_buffer(10)
for layout, create in [(t.ConfigV2, lib.omc_session_new_v2), (t.Config, lib.omc_session_new_v3)]:
    c = layout(struct_size=t.C.sizeof(layout), profile=b"toy@0", build=b"sizes", input_bytes=1,
               hash_every=30, frame_us=16683, send=t.SEND(lambda *_: None),
               secret=t.C.addressof(secret), secret_len=10)
    if layout is t.Config:
        c.input_schema = b"toy-pad-v1"
    session = create(t.C.byref(c))
    assert session
    st = t.Stats(struct_size=t.C.sizeof(t.Stats))
    assert lib.omc_get_stats_v2(session, t.C.byref(st)) == 0
    lib.omc_session_free(session)
]=]
             WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
  endif()
endif()
add_test(NAME loopback COMMAND ${CMAKE_COMMAND} "-DEMU=${CMAKE_CROSSCOMPILING_EMULATOR}" -DCTOY=$<TARGET_FILE:ctoy>
         -DTOY=$<TARGET_FILE:toy> -DDIR=${CMAKE_BINARY_DIR} -P ${CMAKE_CURRENT_SOURCE_DIR}/loopback.cmake)

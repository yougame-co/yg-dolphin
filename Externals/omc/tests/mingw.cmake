# ctest's mingw: cross-builds libomc with its tests and tools, and examples/toy2, for Windows with mingw;
# with wine, runs both ctests under it. -DCC=<x86_64-w64-mingw32-gcc> -DSRC=<omc> -DOUT=<work folder> [-DWINE=]
set(args -DCMAKE_SYSTEM_NAME=Windows -DCMAKE_C_COMPILER=${CC} -DCMAKE_BUILD_TYPE=Release
         -DCMAKE_EXE_LINKER_FLAGS=-static)
if(WINE)
  list(APPEND args -DCMAKE_CROSSCOMPILING_EMULATOR=${WINE})
endif()
foreach(part omc toy2)
  set(src ${SRC})
  if(part STREQUAL toy2)
    set(src ${SRC}/examples/toy2)
  endif()
  execute_process(COMMAND ${CMAKE_COMMAND} -S ${src} -B ${OUT}/${part} ${args} RESULT_VARIABLE r
                  OUTPUT_QUIET)
  if(NOT r)
    execute_process(COMMAND ${CMAKE_COMMAND} --build ${OUT}/${part} --parallel RESULT_VARIABLE r)
  endif()
  if(r)
    message(FATAL_ERROR "mingw ${part}: build failed")
  endif()
  if(part STREQUAL toy2) # a game linking libomcshared.dll needs the omc_* functions exported, not just the shim's
    string(REGEX REPLACE "gcc(\\.exe)?$" "objdump" objdump "${CC}")
    execute_process(COMMAND ${objdump} -p ${OUT}/toy2/libomcshared.dll OUTPUT_VARIABLE dump RESULT_VARIABLE r)
    foreach(f omc_sizeof_config omc_sizeof_config_v3 omc_sizeof_stats omc_session_new_v2 omc_session_new_v3 omc_get_stats_v2
              omc_session_new_omc0_v4 omc_sizeof_config_omc0_v4 omc_suggest_prepare omc_suggest_build
              omc_suggest_packet omc_get_suggest omc_get_slack omc_get_slack_v4 omc_drv_link_clock
              omc_clock_now_us omc_link_poll_clock omc_drv_poll_clock_v4 omc_drv_frame_clock_v4
              omc_udp_recv omc_udp_take omc_setup omc_update omc_udp_host omc_record_load_file toy2_fp_rules)
      if(r OR NOT dump MATCHES "[ \t]${f}\n")
        message(FATAL_ERROR "mingw toy2: libomcshared.dll does not export ${f}")
      endif()
    endforeach()
  endif()
  if(WINE)
    execute_process(COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure WORKING_DIRECTORY ${OUT}/${part}
                    RESULT_VARIABLE r)
    if(r)
      message(FATAL_ERROR "mingw ${part}: tests failed under wine")
    endif()
  endif()
endforeach()
if(NOT WINE)
  message("mingw: built; no wine here, so nothing ran (run toy2's ctest on Windows)")
endif()

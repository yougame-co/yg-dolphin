# The MIT OR Apache-2.0 library must build and pass its tests without omc-bpp0-ram (GPL), so the two never tangle.
# SPDX-License-Identifier: MIT OR Apache-2.0
foreach(step "-S;${SRC};-B;${OUT};-DOMC_GPL=OFF;-DOMC_TESTS=ON;-DOMC_TOOLS=ON" "--build;${OUT};--config;Release")
  execute_process(COMMAND ${CMAKE_COMMAND} ${step} RESULT_VARIABLE r OUTPUT_QUIET)
  if(r)
    message(FATAL_ERROR "MIT-only ${step}: ${r}")
  endif()
endforeach()
execute_process(COMMAND ${CMAKE_CTEST_COMMAND} -C Release --output-on-failure WORKING_DIRECTORY ${OUT} RESULT_VARIABLE r)
if(r)
  message(FATAL_ERROR "MIT-only tests failed")
endif()

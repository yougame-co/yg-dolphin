# Standalone integration tests. No Dolphin checkout dependencies beyond the vendored libomc.
cmake_minimum_required(VERSION 3.20)
project(virtual_link_tests LANGUAGES C CXX)
set(root "${CMAKE_CURRENT_LIST_DIR}/../../../..")
add_subdirectory("${root}/Externals/omc" libomc)
add_subdirectory("${root}/Source/Core/Core/Omc/OMC0" omc0)
add_executable(test_clock test_clock.cpp "${root}/Source/Core/Core/Omc/VirtualLink.cpp")
target_include_directories(test_clock PRIVATE "${root}/Source/Core")
target_compile_features(test_clock PRIVATE cxx_std_17)
target_link_libraries(test_clock PRIVATE orca-omc0)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
enable_testing()
add_test(NAME clock COMMAND ${CMAKE_COMMAND} -E env --unset=YG_VCLOCK $<TARGET_FILE:test_clock>)
foreach(value 0 01)
  add_test(NAME clock_off_${value} COMMAND ${CMAKE_COMMAND} -E env YG_VCLOCK=${value} $<TARGET_FILE:test_clock>)
endforeach()
add_test(NAME relay COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/test_vclock_relay.py)
add_test(NAME pair COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/test_pair.py $<TARGET_FILE:test_clock>)
set_tests_properties(pair PROPERTIES TIMEOUT 120)

# Exercise the actual finder room adapter without a Dolphin or game build.
# The two-seat clock remains usable in source archives without GoogleTest.
set(OMC_GTEST_DIR "${root}/Externals/gtest" CACHE PATH "Local GoogleTest checkout")
if(EXISTS "${OMC_GTEST_DIR}/CMakeLists.txt")
  add_subdirectory("${OMC_GTEST_DIR}" googletest EXCLUDE_FROM_ALL)
  add_executable(test_mesh
    "${root}/Source/UnitTests/Core/Omc/MeshTest.cpp"
    "${root}/Source/Core/Core/Omc/Mesh.cpp"
    "${root}/Source/Core/Core/Omc/Peers.cpp"
    "${root}/Source/Core/Core/Orca/SafeJson.cpp")
  target_include_directories(test_mesh PRIVATE "${root}/Source/Core" "${root}/Externals/picojson")
  target_compile_features(test_mesh PRIVATE cxx_std_23)
  target_link_libraries(test_mesh PRIVATE omc gtest_main)
  add_test(NAME mesh COMMAND test_mesh)
endif()

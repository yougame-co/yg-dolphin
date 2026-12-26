option(DOLPHIN_CXX_FLAGS "Flags used to compile Dolphin-only sources" "")
if(DOLPHIN_CXX_FLAGS)
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${DOLPHIN_CXX_FLAGS}")
endif()

if(ORCA_BRAWL_ONLINE)
  # Before the precompiled header: its headers have the core's API surface under this definition.
  add_definitions(-DORCA_BRAWL_ONLINE)
  option(ORCA_GAP_TIMING "Time work between pictures for BO diagnostics" OFF)
  if(ORCA_GAP_TIMING)
    add_compile_definitions(ORCA_GAP_TIMING)
  endif()
  # Orca's matchmaking in place of the core's, always (Core/Orca/BrawlOnline/CMakeLists.txt); and,
  # with ORCA_BO_SERVERS=hers, the core's own backend for accounts, rooms, spectating and friends.
  # the vendored core: the core's own matchmaking and gameplay session too, so no ORCA_BO_YOUGAME.
  if(ORCA_BO_SERVERS STREQUAL "hers-full")
    add_definitions(-DORCA_BO_SERVERS_HERS -DORCA_BO_SERVERS_HERS_FULL
                    -DBRAWL_ONLINE_APP_VERSION="${ORCA_BO_APP_VERSION}")
  else()
    add_definitions(-DORCA_BO_YOUGAME)
    if(ORCA_BO_SERVERS STREQUAL "hers")
      add_definitions(-DORCA_BO_SERVERS_HERS)
    endif()
  endif()
  # VideoCommon/OnScreenDisplay.h forwards to the core's on-screen messages, included all over.
  include_directories(${CMAKE_SOURCE_DIR}/Externals/BrawlOnlineCore/core/ui/include)
  # Keep BO data in the app's Resources directory on macOS and beside other executables.
  function(orca_bo_copy_resources target)
    set(fonts
      "${CMAKE_SOURCE_DIR}/Data/BrawlOnline/Resources/NotoSans-Regular.ttf"
      "${CMAKE_SOURCE_DIR}/Data/BrawlOnline/Resources/NotoSansJP-Regular.ttf"
      "${CMAKE_SOURCE_DIR}/Data/BrawlOnline/Resources/NotoSans_OFL.txt")
    set(osd_font "${CMAKE_SOURCE_DIR}/Data/Sys/Resources/OSD_Font.ttf")
    set(region_set
      "${CMAKE_SOURCE_DIR}/Externals/BrawlOnlineCore/dolphin-side/Data/Sys/Rollback/gp-v29.json")

    get_target_property(is_bundle ${target} MACOSX_BUNDLE)
    if(APPLE AND is_bundle)
      # The original OSD font already has a package location in Sys. Give BO its own copy.
      set(bo_osd_font "${CMAKE_CURRENT_BINARY_DIR}/OSD_Font.ttf")
      configure_file("${osd_font}" "${bo_osd_font}" COPYONLY)
      target_sources(${target} PRIVATE ${fonts} "${bo_osd_font}")
      set_source_files_properties(${fonts} "${bo_osd_font}" PROPERTIES
        MACOSX_PACKAGE_LOCATION "Resources/BrawlOnline/Resources")
      if(ORCA_BO_SERVERS STREQUAL "hers-full")
        target_sources(${target} PRIVATE "${region_set}")
        set_source_files_properties("${region_set}" PROPERTIES
          MACOSX_PACKAGE_LOCATION "Resources/Sys/Rollback")
      endif()
      return()
    endif()

    set(dir "$<TARGET_FILE_DIR:${target}>/BrawlOnline/Resources")
    add_custom_command(TARGET ${target} POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E make_directory "${dir}"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different ${fonts} "${osd_font}" "${dir}")
    if(ORCA_BO_SERVERS STREQUAL "hers-full")
      set(rdir "$<TARGET_FILE_DIR:${target}>/Sys/Rollback")
      add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${rdir}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${region_set}" "${rdir}")
    endif()
  endfunction()
endif()

if(CMAKE_SYSTEM_NAME MATCHES "Windows")
  add_definitions(-DNOMINMAX)
  add_definitions(-DUNICODE)
  add_definitions(-D_UNICODE)
  add_definitions(-DWIN32_LEAN_AND_MEAN)
  add_definitions(-D_SCL_SECURE_NO_WARNINGS)
  add_definitions(-D_CRT_SECURE_NO_WARNINGS)
  add_definitions(-D_CRT_SECURE_NO_DEPRECATE)
  add_definitions(-D_CRT_NONSTDC_NO_WARNINGS)
  add_definitions(-D_SILENCE_CXX17_CODECVT_HEADER_DEPRECATION_WARNING)
endif()

if (NOT MSVC)
  set(CMAKE_CXX_STANDARD 23)
  set(CMAKE_CXX_STANDARD_REQUIRED ON)
  set(CMAKE_CXX_EXTENSIONS OFF)
endif()

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if (MSVC)
  # Compile PCH
  add_subdirectory(PCH)
else()
  check_and_add_flag(HAVE_WALL -Wall)
  # TODO: would like these but they produce overwhelming amounts of warnings
  #check_and_add_flag(EXTRA -Wextra)
  #check_and_add_flag(MISSING_FIELD_INITIALIZERS -Wmissing-field-initializers)
  #check_and_add_flag(SWITCH_DEFAULT -Wswitch-default)
  #check_and_add_flag(FLOAT_EQUAL -Wfloat-equal)
  #check_and_add_flag(CONVERSION -Wconversion)
  #check_and_add_flag(ZERO_AS_NULL_POINTER_CONSTANT -Wzero-as-null-pointer-constant)
  check_and_add_flag(TYPE_LIMITS -Wtype-limits)
  check_and_add_flag(SIGN_COMPARE -Wsign-compare)
  check_and_add_flag(IGNORED_QUALIFIERS -Wignored-qualifiers)
  check_and_add_flag(UNINITIALIZED -Wuninitialized)
  check_and_add_flag(LOGICAL_OP -Wlogical-op)
  check_and_add_flag(SHADOW -Wshadow)
  check_and_add_flag(SHADOW_FIELD_IN_CONSTRUCTOR -Wshadow-field-in-constructor)
  check_and_add_flag(INIT_SELF -Winit-self)
  check_and_add_flag(MISSING_DECLARATIONS -Wmissing-declarations)
  check_and_add_flag(MISSING_VARIABLE_DECLARATIONS -Wmissing-variable-declarations)
  check_and_add_flag(IMPLICIT_FALLTHROUGH -Wimplicit-fallthrough)

  # Disable -Wstringop-truncation warnings as they result in many false positives.
  # In most (all?) cases where std::strncpy is used, we want to fill the entire buffer
  # or match emulated code that also ignores the null terminator, so the warnings are not useful.
  # Given that Dolphin itself mostly uses std::string, they do not really help catch any bugs.
  check_cxx_compiler_flag(-Wstringop-truncation HAS_STRINGOP_TRUNCATION_WARNING)
  if (HAS_STRINGOP_TRUNCATION_WARNING)
    check_and_add_flag(NO_STRINGOP_TRUNCATION -Wno-stringop-truncation)
  endif()

  # Format string issues that the compiler can detect should be compile time errors.
  check_cxx_compiler_flag(-Wformat HAS_FORMAT_WARNING)
  if (HAS_FORMAT_WARNING)
    check_and_add_flag(FORMAT_WARNING_TO_ERROR -Werror=format)
  endif()

  # Trigraphs support is generally disabled by default, but some compilers (GCC) may still warn when
  # one hypothetical trigraph is encountered. The warning is generally not interesting.
  check_cxx_compiler_flag(-Wtrigraphs HAS_TRIGRAPHS_WARNING)
  if (HAS_TRIGRAPHS_WARNING)
    check_and_add_flag(NO_TRIGRAPHS_WARNING -Wno-trigraphs)
  endif()
endif()

# These aren't actually needed for C11/C++11
# but some dependencies require them (LLVM, libav).
add_definitions(-D__STDC_LIMIT_MACROS)
add_definitions(-D__STDC_CONSTANT_MACROS)

check_symbol_exists(elf_aux_info sys/auxv.h HAVE_ELF_AUX_INFO)
if(HAVE_ELF_AUX_INFO)
  add_definitions(-DHAVE_ELF_AUX_INFO)
endif()

add_subdirectory(Core)
if(ORCA_BRAWL_ONLINE)
  # After Core: the core calls into its libraries (Core/Orca/BrawlOnline/CMakeLists.txt).
  add_subdirectory(Core/Core/Orca/BrawlOnline ${CMAKE_BINARY_DIR}/orca-brawl-online)
endif()
if (ANDROID)
  add_subdirectory(Android/jni)
endif()

if (ENABLE_TESTS)
  add_subdirectory(UnitTests)
endif()

if (DSPTOOL)
  add_subdirectory(DSPTool)
endif()

# TODO: Add DSPSpy. Preferably make it option() and cpack component

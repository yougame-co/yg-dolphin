add_dolphin_test(SDReadAheadTest IOS/SDReadAheadTest.cpp)
if(NOT MSVC)
  set_property(SOURCE IOS/SDReadAheadTest.cpp APPEND PROPERTY COMPILE_OPTIONS -fexceptions)
endif()
add_dolphin_test(MMIOTest MMIOTest.cpp)
add_dolphin_test(EXIEthernetTest EXIEthernetTest.cpp)
if(TARGET cpp-ipc::ipc)
  target_link_libraries(EXIEthernetTest PRIVATE cpp-ipc::ipc)
endif()
add_dolphin_test(PageFaultTest PageFaultTest.cpp)
add_dolphin_test(CoreTimingTest CoreTimingTest.cpp)
add_dolphin_test(PatchAllowlistTest PatchAllowlistTest.cpp)
if(WIN32)
  add_dolphin_test(Win32ShutdownTest Win32ShutdownTest.cpp)
endif()
add_dolphin_test(EmbedMacTimingTest EmbedMacTimingTest.cpp)
target_link_libraries(EmbedMacTimingTest PRIVATE pugixml)

add_dolphin_test(DSPAcceleratorTest DSP/DSPAcceleratorTest.cpp)
add_dolphin_test(DSPAssemblyTest
  DSP/DSPAssemblyTest.cpp
  DSP/DSPTestBinary.cpp
  DSP/DSPTestText.cpp
  DSP/HermesBinary.cpp
  DSP/HermesText.cpp
)

add_dolphin_test(ESFormatsTest IOS/ES/FormatsTest.cpp)

add_dolphin_test(FileSystemTest IOS/FS/FileSystemTest.cpp)

add_dolphin_test(OmcMatchTest Omc/MatchTest.cpp Omc/HostedPoolTest.cpp Omc/LiveTest.cpp)
target_sources(OmcMatchTest PRIVATE Omc/RoomCodesTest.cpp)
target_link_libraries(OmcMatchTest PRIVATE omc yougame imgui)
add_dolphin_test(OmcPeersTest
  Omc/PeersTest.cpp
  Omc/MeshSessionTest.cpp
  Omc/MeshStartLossTest.cpp
  Omc/MeshTest.cpp
  Omc/MeshMatchTest.cpp
  Omc/TeamRoomTest.cpp
  Omc/TeamSetupTest.cpp
  Orca/Games/Brawl/TeamRamTest.cpp
)
target_link_libraries(OmcPeersTest PRIVATE omc)
target_compile_definitions(OmcPeersTest PRIVATE
  OMC1_VECTORS="${CMAKE_SOURCE_DIR}/Externals/omc/vectors/omc1")
add_dolphin_test(OmcResultsTest Omc/ResultsTest.cpp)
target_link_libraries(OmcResultsTest PRIVATE omc imgui)
target_compile_definitions(OmcResultsTest PRIVATE
  OMC1_VECTORS="${CMAKE_SOURCE_DIR}/Externals/omc/vectors/omc1")
add_dolphin_test(OmcSigningTest Omc/SigningTest.cpp Omc/MatchSetTest.cpp)
target_link_libraries(OmcSigningTest PRIVATE omc MbedTLS::mbedtls)
add_dolphin_test(OmcStartLossTest Omc/StartLossTest.cpp)
target_link_libraries(OmcStartLossTest PRIVATE omc)
add_dolphin_test(OmcArchiveTest Omc/ArchiveTest.cpp)
target_link_libraries(OmcArchiveTest PRIVATE omc CURL::libcurl)
# The kit's synthetic match (examples/toy.h) and its receipt vectors, and its live sender.
target_include_directories(OmcArchiveTest PRIVATE ${CMAKE_SOURCE_DIR}/Externals/omc/examples
  ${CMAKE_SOURCE_DIR}/Externals/omc/kits/dolphin)
target_compile_definitions(OmcArchiveTest PRIVATE
  OMC_VECTORS="${CMAKE_SOURCE_DIR}/Externals/omc/vectors")
add_dolphin_test(OmcSelectExitTest Omc/SelectExitTest.cpp)
add_dolphin_test(OmcLeftTextTest Omc/LeftTextTest.cpp)
add_dolphin_test(OmcQueueRulesTest Omc/QueueRulesTest.cpp)
add_dolphin_test(OmcOnlineModesTest Omc/OnlineModesTest.cpp)
target_link_libraries(OmcOnlineModesTest PRIVATE omc)
add_dolphin_test(OmcRecordsTest Omc/RecordsTest.cpp)
add_dolphin_test(OmcStandaloneRecordsTest Omc/StandaloneRecords.cpp)
target_link_libraries(OmcStandaloneRecordsTest PRIVATE omc yougame)
add_dolphin_test(OmcSpeedBoundaryTest Omc/SpeedBoundaryTest.cpp)
add_dolphin_test(OmcTimeTrimTest Omc/TimeTrimTest.cpp)
add_dolphin_test(OmcCatchUpTest Omc/CatchUpTest.cpp)
add_dolphin_test(OmcTimeSync2Test Omc/TimeSync2Test.cpp)
target_link_libraries(OmcTimeSync2Test PRIVATE omc)
add_dolphin_test(OmcRecordFolderTest Omc/RecordFolderTest.cpp)
target_link_libraries(OmcRecordFolderTest PRIVATE omc)
add_dolphin_test(OmcHelloCompatTest Omc/HelloCompatTest.cpp)
target_link_libraries(OmcHelloCompatTest PRIVATE omc)
add_dolphin_test(OmcEarlySplitTest Omc/EarlySplitTest.cpp)
add_dolphin_test(OmcRerunHideTest Omc/RerunHideTest.cpp)
add_dolphin_test(OmcDiagSummaryTest Omc/DiagSummaryTest.cpp)
add_dolphin_test(OmcPeerWaitTest Omc/PeerWaitTest.cpp)
target_link_libraries(OmcPeerWaitTest PRIVATE omc)
add_dolphin_test(OmcArrivalsTest Omc/ArrivalsTest.cpp)
target_link_libraries(OmcArrivalsTest PRIVATE omc)
add_dolphin_test(OmcSuggestTest Omc/SuggestTest.cpp)
target_link_libraries(OmcSuggestTest PRIVATE omc)
add_dolphin_test(OmcSeatOrderTest Omc/SeatOrderTest.cpp)
target_link_libraries(OmcSeatOrderTest PRIVATE omc)
target_link_libraries(OmcSpeedBoundaryTest PRIVATE omc)

add_dolphin_test(OrcaSessionTest Orca/SessionTest.cpp)
add_dolphin_test(OrcaNetplayTest
  Orca/NetplayTest.cpp
  Orca/NetplayChannelTest.cpp
  Orca/NetplayHostTest.cpp
  Orca/NetplayTunnelTest.cpp
)
add_test(NAME orca_netplay_in_process COMMAND tests --gtest_filter=OrcaNetplayInProcess.*)
set_tests_properties(orca_netplay_in_process PROPERTIES ENVIRONMENT "ORCA_NETPLAY=1")
add_dolphin_test(OrcaStatusTest Orca/StatusTest.cpp Orca/BootMemoryTest.cpp)
add_dolphin_test(OrcaPagePickTest Orca/PagePickTest.cpp)
if(NOT MSVC)
  set_property(SOURCE Orca/BootMemoryTest.cpp APPEND PROPERTY COMPILE_OPTIONS -fexceptions)
endif()
add_dolphin_test(OrcaRoomTest Orca/RoomTest.cpp Orca/OfflineReplayTest.cpp)
# RoomTest.cpp has more sections than MSVC's default object format allows (C1128).
if(MSVC)
  set_property(SOURCE Orca/RoomTest.cpp APPEND PROPERTY COMPILE_OPTIONS /bigobj)
endif()
add_dolphin_test(OrcaDirectLinkTest Orca/DirectLinkTest.cpp Orca/TurnRetryTest.cpp
  Orca/TurnRetryHarness.c)
# TURN stays test-only; the production libjuice target keeps NO_SERVER.
set(ORCA_TURN_SOURCE ${CMAKE_SOURCE_DIR}/Tools/orca/turn-fixture.c)
set(ORCA_JUICE_SOURCE ${CMAKE_SOURCE_DIR}/Externals/libjuice/libjuice)
target_sources(OrcaDirectLinkTest PRIVATE ${ORCA_TURN_SOURCE} ${ORCA_JUICE_SOURCE}/src/server.c)
target_include_directories(OrcaDirectLinkTest PRIVATE
  ${ORCA_JUICE_SOURCE}/src ${ORCA_JUICE_SOURCE}/include/juice)
target_compile_definitions(OrcaDirectLinkTest PRIVATE USE_NETTLE=0 RELEASE=1)
target_link_libraries(OrcaDirectLinkTest PRIVATE juice)
add_dolphin_test(OrcaJuicePollTest Orca/JuicePollTest.cpp Orca/JuicePollHarness.c)
set_target_properties(OrcaJuicePollTest PROPERTIES C_STANDARD 11)
target_include_directories(OrcaJuicePollTest PRIVATE
  ${CMAKE_BINARY_DIR}/Externals/libjuice
  ${ORCA_JUICE_SOURCE}/src ${ORCA_JUICE_SOURCE}/include/juice)
target_compile_definitions(OrcaJuicePollTest PRIVATE USE_NETTLE=0 RELEASE=1)
target_link_libraries(OrcaJuicePollTest PRIVATE juice)
add_executable(orca-turn-fixture EXCLUDE_FROM_ALL ${ORCA_TURN_SOURCE} ${ORCA_JUICE_SOURCE}/src/server.c)
target_include_directories(orca-turn-fixture PRIVATE
  ${ORCA_JUICE_SOURCE}/src ${ORCA_JUICE_SOURCE}/include/juice)
target_compile_definitions(orca-turn-fixture PRIVATE ORCA_TURN_FIXTURE_MAIN USE_NETTLE=0 RELEASE=1)
target_link_libraries(orca-turn-fixture PRIVATE juice)
set_target_properties(orca-turn-fixture PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Binaries/Tests)
add_dependencies(tests orca-turn-fixture)
# The stdio bridge and the sandbox's switches; Embed.cpp for --embed-adopted and the stdin reader.
add_dolphin_test(OrcaSandboxTest Orca/SandboxTest.cpp
  ${CMAKE_SOURCE_DIR}/Source/Core/DolphinNoGUI/Embed.cpp)
add_dolphin_test(OrcaDiscTest Orca/DiscTest.cpp)
add_dolphin_test(OrcaSessionIsolationTest Orca/SessionIsolationTest.cpp)
add_dolphin_test(OrcaSessionTextureTest Orca/SessionTextureTest.cpp)
add_dolphin_test(OrcaDiscReportTest Orca/DiscReportTest.cpp)
if(ORCA_BUILD_DISC_TOOLS)
  add_dolphin_test(OrcaDiscLayoutTest Orca/DiscLayoutTest.cpp)
  target_link_libraries(OrcaDiscLayoutTest PRIVATE orca-disc-tools)
endif()
add_dolphin_test(OrcaDiscVerifyTest Orca/DiscVerifyTest.cpp)
add_dolphin_test(OrcaPanicDiagTest Orca/PanicDiagTest.cpp)
add_dolphin_test(OrcaCrashNoteTest Orca/CrashNoteTest.cpp)
add_dolphin_test(OrcaGpuLostTest Orca/GpuLostTest.cpp)
add_dolphin_test(OrcaGpuDiagnosticsTest Orca/GpuDiagnosticsTest.cpp)
add_dolphin_test(OrcaBootLogsTest Orca/BootLogsTest.cpp)
add_dolphin_test(OrcaBootPhaseTest Orca/BootPhaseTest.cpp)
add_dolphin_test(OrcaBootThrottleTest Orca/BootThrottleTest.cpp)
add_dolphin_test(OrcaBootAuditTest Orca/BootAuditTest.cpp)
add_dolphin_test(OrcaBrandingTest Orca/BrandingTest.cpp)
add_dolphin_test(OrcaBrawlOnlineAccountTest Orca/BrawlOnlineAccountTest.cpp)
target_link_libraries(OrcaBrawlOnlineAccountTest PRIVATE imgui)
add_dolphin_test(OrcaBoAllowlistTest Orca/BoAllowlistTest.cpp)
add_dolphin_test(BroadcastRingTest
  Orca/BroadcastRingTest.cpp
  Orca/BroadcastPresentationTest.cpp
  Orca/BroadcastSinkTest.cpp
)
add_dolphin_test(OrcaLaunchTest Orca/LaunchTest.cpp)
add_dolphin_test(OrcaPPlus321Test Orca/PPlus321Test.cpp)
add_dolphin_test(OrcaLocalStoreTest Orca/LocalStoreTest.cpp)
add_dolphin_test(OrcaModTest Orca/ModTest.cpp)
# ModTest includes xxh3.h; core links xxhash PRIVATE, so the test needs it directly (MSVC has no
# system copy on its include path to hide that).
target_link_libraries(OrcaModTest PRIVATE xxhash::xxhash)
add_dolphin_test(OrcaBundleTest Orca/BundleTest.cpp)
# BundleTest signs bundles with Externals/ed25519 (core links it PRIVATE).
target_link_libraries(OrcaBundleTest PRIVATE ed25519 xxhash::xxhash)
# The keys the build pins (Source/Core/Core/CMakeLists.txt), so PinnedKey checks Bundle.cpp got them.
target_compile_definitions(OrcaBundleTest PRIVATE ${ORCA_BUNDLE_DEFINITIONS})
add_dolphin_test(OrcaCowTest Orca/CowTest.cpp)
add_dolphin_test(OrcaNw4rDedupeTest Orca/Nw4rDedupeTest.cpp)
add_dolphin_test(OrcaAudioPauseTest Orca/AudioPauseTest.cpp)
add_dolphin_test(OrcaRegionFileTest Orca/RegionFileTest.cpp)
add_dolphin_test(OrcaKeyframeTest Orca/KeyframeTest.cpp)
add_dolphin_test(OrcaFreshStartTest Orca/FreshStartTest.cpp)
add_dolphin_test(OrcaSnapshotTest Orca/SnapshotTest.cpp)
target_link_libraries(OrcaSnapshotTest PRIVATE imgui)
add_dolphin_test(OrcaDualCoreStreamTest Orca/DualCoreStreamTest.cpp)
add_dolphin_test(OrcaGenericModuleTest Orca/GenericModuleTest.cpp)
add_dolphin_test(OrcaUXTest Orca/UXTest.cpp)
add_dolphin_test(OrcaLocalPortsTest Orca/LocalPortsTest.cpp)
add_dolphin_test(OrcaSearchWaitTest Orca/SearchWaitTest.cpp)
# The overlay draw tests set up ImGui frames of their own.
target_link_libraries(OrcaUXTest PRIVATE imgui)
add_dolphin_test(OrcaKitTest Orca/KitTest.cpp)
target_link_libraries(OrcaKitTest PRIVATE imgui)
add_dolphin_test(OrcaTextEntryTest Orca/TextEntryTest.cpp)
target_link_libraries(OrcaTextEntryTest PRIVATE imgui omc)
add_dolphin_test(OrcaPadKeysTest Orca/PadKeysTest.cpp)
add_dolphin_test(OrcaDialogInputTest Orca/DialogInputTest.cpp)
target_link_libraries(OrcaDialogInputTest PRIVATE imgui)
add_dolphin_test(OrcaOnlineMenuTest Orca/Games/Brawl/OnlineMenuTest.cpp)
add_dolphin_test(OrcaGamePatchesTest Orca/GamePatchesTest.cpp)
add_dolphin_test(OrcaPauseTest Orca/PauseTest.cpp)
add_dolphin_test(OrcaJitWarmTest Orca/JitWarmTest.cpp)
# JitWarmTest includes xxh3.h too (see OrcaModTest).
target_link_libraries(OrcaJitWarmTest PRIVATE xxhash::xxhash)
add_dolphin_test(OrcaMusicTest Orca/MusicTest.cpp)
add_dolphin_test(OrcaActivityTest Orca/ActivityTest.cpp)
add_dolphin_test(OrcaResultsTest Orca/Games/Brawl/ResultsTest.cpp)
add_dolphin_test(OrcaRankedSetTest Orca/Games/Brawl/RankedSetTest.cpp)
add_dolphin_test(OrcaInputGateTest Orca/InputGateTest.cpp)
add_dolphin_test(OrcaOnlineRulesTest Orca/Games/Brawl/OnlineRulesTest.cpp)
add_dolphin_test(OrcaOnlineSeatsTest Orca/Games/Brawl/OnlineSeatsTest.cpp)
add_dolphin_test(OrcaQueueTest Orca/Games/Brawl/QueueTest.cpp)
add_dolphin_test(OrcaRankedTest Orca/RankedTest.cpp)
add_dolphin_test(OrcaRulesetTest Orca/RulesetTest.cpp)
add_dolphin_test(OrcaRulesetsTest Orca/Games/Brawl/RulesetsTest.cpp)
add_dolphin_test(OrcaBrawlStagesTest Orca/Games/Brawl/BrawlStagesTest.cpp)
add_dolphin_test(OrcaCharOrderTest Orca/Games/Brawl/CharOrderTest.cpp)
add_dolphin_test(OrcaCssTitleTest Orca/Games/Brawl/CssTitleTest.cpp)
add_dolphin_test(OrcaRelabelTest Orca/Games/Brawl/RelabelTest.cpp)
add_dolphin_test(OrcaSetEndTest Orca/SetEndTest.cpp)
# Its draw test sets up ImGui frames of its own.
target_link_libraries(OrcaSetEndTest PRIVATE imgui)
add_dolphin_test(OrcaNativeTextTest Orca/Games/Brawl/NativeTextTest.cpp)
add_dolphin_test(OrcaLayoutTest Orca/LayoutTest.cpp)
add_dolphin_test(OrcaPresentPacingTest Orca/PresentPacingTest.cpp)
add_dolphin_test(OrcaPerfTest Orca/PerfTest.cpp)
add_dolphin_test(OrcaVideoWaitTest Orca/VideoWaitTest.cpp)
add_dolphin_test(OrcaFrameLogTest Orca/FrameLogTest.cpp)
target_link_libraries(OrcaFrameLogTest PRIVATE omc)
add_dolphin_test(OrcaGraphicsSettingsTest Orca/GraphicsSettingsTest.cpp)
add_dolphin_test(OrcaRumbleTest Orca/RumbleTest.cpp)
add_dolphin_test(OrcaDeviceBudgetTest Orca/DeviceBudgetTest.cpp)
add_dolphin_test(OrcaNandQuotaTest Orca/NandQuotaTest.cpp)
add_dolphin_test(OrcaKeepSaveTest Orca/KeepSaveTest.cpp Orca/SoloSaveTest.cpp)

add_dolphin_test(SkylandersTest IOS/USB/SkylandersTest.cpp)

if(_M_X86_64)
  add_dolphin_test(PowerPCTest
    PowerPC/DivUtilsTest.cpp
    PowerPC/PageTableHostMappingTest.cpp
    PowerPC/Jit64Common/BackPatchTest.cpp
    PowerPC/Jit64Common/ConvertDoubleToSingle.cpp
    PowerPC/Jit64Common/Fres.cpp
    PowerPC/Jit64Common/Frsqrte.cpp
    PowerPC/Jit64Common/Ps1.cpp
    PowerPC/JitFloatSemantics.cpp
  )
elseif(_M_ARM_64)
  add_dolphin_test(PowerPCTest
    PowerPC/DivUtilsTest.cpp
    PowerPC/PageTableHostMappingTest.cpp
    PowerPC/JitArm64/ConvertSingleDouble.cpp
    PowerPC/JitArm64/FPRF.cpp
    PowerPC/JitArm64/Fres.cpp
    PowerPC/JitArm64/Frsqrte.cpp
    PowerPC/JitArm64/MovI2R.cpp
    PowerPC/JitArm64/VectorModImm.cpp
    PowerPC/JitFloatSemantics.cpp
  )
else()
  add_dolphin_test(PowerPCTest
    PowerPC/DivUtilsTest.cpp
    PowerPC/PageTableHostMappingTest.cpp
  )
endif()

target_sources(PowerPCTest PRIVATE
  PowerPC/TestValues.h
  StubJit.h
)
if(_M_X86_64 OR _M_ARM_64)
  target_sources(PowerPCTest PRIVATE PowerPC/JitHookCompileTest.cpp)
  # Rollback loads keeping compiled code: needs a host JIT.
  add_dolphin_test(OrcaKeepJitTest Orca/KeepJitTest.cpp)
endif()

add_dolphin_test(OrcaHarnessInputTest Orca/HarnessInputTest.cpp)
add_dolphin_test(OrcaVirtualPadOnlyTest Orca/VirtualPadOnlyTest.cpp)

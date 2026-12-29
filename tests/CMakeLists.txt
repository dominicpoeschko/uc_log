# Every ctest entry has a TIMEOUT: a hang ends at the limit instead of ctest's 1500 s default. The slowest run measured
# is about 120 s (tcp_server on clang); the values leave at least 2.5x for the slower CI containers.
set(UC_LOG_TEST_TIMEOUT
    120
    CACHE STRING "default ctest TIMEOUT (s) of a uc_log host test")

# The link groups of a host test or a must-fail case, each the one before plus its own: firmware (uc_log::uc_log, what a
# firmware TU sees), parser (+ remote_fmt's parser, fmt, enchantum: the log macros and frame decoding on the host),
# printer (+ the printer's headers uc_log::host, jlink, Boost). A test takes the smallest group its includes need: a
# parser test is compiled and linked without the printer and J-Link. The window's tests link uc_log_rtxui on top.
function(uc_log_link_group target group)
    set(groups firmware parser printer)
    if(NOT group IN_LIST groups)
        message(FATAL_ERROR "${target}: LINKS '${group}' is none of ${groups}")
    endif()
    set(libs uc_log::uc_log)
    if(NOT group STREQUAL "firmware")
        list(APPEND libs remote_fmt::parser fmt::fmt enchantum::enchantum Threads::Threads)
    endif()
    if(group STREQUAL "printer")
        list(APPEND libs uc_log::host jlink::jlink atomic ${Boost_Components})
    endif()
    target_link_libraries(${target} PRIVATE ${libs})
endfunction()

# uc_log_add_test(<name> <sources>... LINKS <group> [TIMEOUT <s>] [CASES <case>...]) LINKS: uc_log_link_group's group
# (required). CASES: one ctest entry <name>.<case> per case of the test's uc_log::test::run() (`--case <case>`), plus
# <name>.cases, which fails when the source's cases and this list differ (a case missing here would never run). Without
# CASES: one entry <name>, the whole executable.
function(uc_log_add_test name)
    cmake_parse_arguments(PARSE_ARGV 1 arg "" "TIMEOUT;LINKS" "CASES")
    if(NOT arg_LINKS)
        message(FATAL_ERROR "uc_log_add_test(${name}): LINKS <group> is required (uc_log_link_group)")
    endif()
    if(NOT arg_TIMEOUT)
        set(arg_TIMEOUT ${UC_LOG_TEST_TIMEOUT})
    endif()
    add_executable(${name} ${arg_UNPARSED_ARGUMENTS})
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    uc_log_link_group(${name} ${arg_LINKS})
    target_add_default_build_options(${name} PRIVATE)
    if(arg_CASES)
        foreach(c IN LISTS arg_CASES)
            add_test(NAME ${name}.${c} COMMAND ${name} --case ${c})
            set_tests_properties(${name}.${c} PROPERTIES TIMEOUT ${arg_TIMEOUT})
        endforeach()
        add_test(NAME ${name}.cases COMMAND ${name} --expect-cases ${arg_CASES})
        set_tests_properties(${name}.cases PROPERTIES TIMEOUT ${arg_TIMEOUT})
    else()
        add_test(NAME ${name} COMMAND ${name})
        set_tests_properties(${name} PROPERTIES TIMEOUT ${arg_TIMEOUT})
    endif()
endfunction()

# uc_log_add_fail_test(<family> <source> LINKS <group> [DEFINITIONS <def>...] CASES <value> <label> <expect> ...) Code
# that must NOT compile; a rejection is a hard compile error that cannot be observed as a bool, so each case is its own
# EXCLUDE_FROM_ALL target <family>_fail_<label>, and its test builds it. The source picks the case by
# UC_LOG_FAIL_CASE=<value>; a value may carry more definitions after commas (`3,UC_LOG_USE_AGLIO=0`). <expect> ACCEPT: a
# control, test <family>_accepts_<label>, that must build - it proves the stubs and includes are sound. Anything else is
# a regex of the rejection's own text in gcc's and clang's wording, test <family>_rejects_<label>: the build must print
# it (PASS_REGULAR_EXPRESSION), so a case that fails for an unrelated reason fails its test. Keep the cases in step with
# the source. The tests drive the build system and never run concurrently under "ctest -j" (RESOURCE_LOCK); label
# compile_check (the sanitizer CI jobs leave them out: `ctest -LE compile_check` - no sanitizer changes a compile).
function(uc_log_add_fail_test family source)
    cmake_parse_arguments(PARSE_ARGV 2 arg "" "LINKS" "DEFINITIONS;CASES")
    list(LENGTH arg_CASES count)
    math(EXPR rest "${count} % 3")
    if(NOT arg_LINKS
       OR count EQUAL 0
       OR NOT rest EQUAL 0)
        message(FATAL_ERROR "uc_log_add_fail_test(${family}): LINKS <group> and CASES <value> <label> <expect> ...")
    endif()
    math(EXPR last "${count} - 1")
    foreach(i RANGE 0 ${last} 3)
        math(EXPR i_label "${i} + 1")
        math(EXPR i_expect "${i} + 2")
        list(GET arg_CASES ${i} value)
        list(GET arg_CASES ${i_label} label)
        list(GET arg_CASES ${i_expect} expect)
        string(REPLACE "," ";" definitions "${value}")
        list(POP_FRONT definitions fail_case)
        set(target ${family}_fail_${label})
        add_executable(${target} EXCLUDE_FROM_ALL ${source})
        target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        uc_log_link_group(${target} ${arg_LINKS})
        target_add_default_build_options(${target} PRIVATE)
        target_compile_definitions(${target} PRIVATE ${arg_DEFINITIONS} UC_LOG_FAIL_CASE=${fail_case} ${definitions})
        if(expect STREQUAL "ACCEPT")
            set(test_name ${family}_accepts_${label})
        else()
            set(test_name ${family}_rejects_${label})
        endif()
        add_test(NAME ${test_name} COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --target ${target} --config
                                           $<CONFIG>)
        set_tests_properties(${test_name} PROPERTIES RESOURCE_LOCK uc_log_fail_build TIMEOUT 300 LABELS compile_check)
        if(NOT expect STREQUAL "ACCEPT")
            set_tests_properties(${test_name} PROPERTIES PASS_REGULAR_EXPRESSION "${expect}")
        endif()
    endforeach()
endfunction()

# The test support itself (support/Check.hpp): the failing cases must fail, with file:line in the text.
uc_log_add_test(
    uc_log_test_support_check
    support_check_tests.cpp
    LINKS
    parser
    CASES
    passes
    failsOnPurpose
    checkEqPrintsBothSides
    throwsOnPurpose)
set_tests_properties(uc_log_test_support_check.failsOnPurpose uc_log_test_support_check.checkEqPrintsBothSides
                     uc_log_test_support_check.throwsOnPurpose PROPERTIES WILL_FAIL TRUE)
add_test(NAME uc_log_test_support_check.fails_text COMMAND uc_log_test_support_check --case failsOnPurpose)
set_tests_properties(uc_log_test_support_check.fails_text
                     PROPERTIES PASS_REGULAR_EXPRESSION "FAIL: on purpose \\(.*support_check_tests.cpp:[0-9]+\\)")
add_test(NAME uc_log_test_support_check.eq_text COMMAND uc_log_test_support_check --case checkEqPrintsBothSides)
set_tests_properties(
    uc_log_test_support_check.eq_text
    PROPERTIES PASS_REGULAR_EXPRESSION
               "FAIL: eq on purpose: got \"41\" expected \"42\" \\(.*support_check_tests.cpp:[0-9]+\\)")
add_test(NAME uc_log_test_support_check.throws_text COMMAND uc_log_test_support_check --case throwsOnPurpose)
set_tests_properties(uc_log_test_support_check.throws_text
                     PROPERTIES PASS_REGULAR_EXPRESSION "FAIL: case throwsOnPurpose threw: thrown on purpose")
add_test(NAME uc_log_test_support_check.unknown COMMAND uc_log_test_support_check --case nope)
set_tests_properties(uc_log_test_support_check.unknown PROPERTIES WILL_FAIL TRUE)
set_tests_properties(uc_log_test_support_check.fails_text uc_log_test_support_check.eq_text
                     uc_log_test_support_check.throws_text uc_log_test_support_check.unknown PROPERTIES TIMEOUT 120)

uc_log_add_test(uc_log_test_logentry logentry_tests.cpp LINKS printer)
uc_log_add_test(uc_log_test_catalog_load catalog_load_tests.cpp LINKS printer)
uc_log_add_test(uc_log_test_rtt_channel rtt_channel_tests.cpp LINKS printer)
uc_log_add_test(uc_log_test_rtt_channel_map rtt_channel_map_tests.cpp LINKS printer)
uc_log_add_test(uc_log_test_time_delayed_queue time_delayed_queue_tests.cpp LINKS printer)
uc_log_add_test(uc_log_test_entry_store entry_store_tests.cpp LINKS printer)
uc_log_add_test(uc_log_test_tcp_server tcp_server_tests.cpp LINKS printer TIMEOUT 600)
uc_log_add_test(uc_log_test_control_server control_server_tests.cpp LINKS printer)
# the reader loop against the fake J-Link (support/FakeJLink.hpp): one binary, rtt_reader/rtt_reader_tests.cpp, whose
# cases live in one header per concern (rtt_reader/<concern>_tests.hpp) - one compile of the headers and the reader on
# the fake, one link. One ctest entry per case (each on a fresh fake): a new case goes into its header's table AND the
# list here, in the order of rtt_reader_tests.cpp (decode, target_ops, resets, recovery, flash_gate, boots).
uc_log_add_test(
    uc_log_test_rtt_reader
    rtt_reader/rtt_reader_tests.cpp
    LINKS
    printer
    CASES
    # decode
    framesDecode
    quietTargetOnlyWarns
    overflowReported
    hostOffsetOutOfRange
    lostConnectionReconnects
    scriptFileReachesEveryConnect
    probeOfTheConnection
    restartedCountersAreNotAWrap
    stopDecodesHeldLines
    directReaderStopsBetweenRecords
    silentAcrossConnections
    stopWithDecoderBacklog
    probeLostMidPass
    fullRingCutIsSaid
    skippedRingExpectsNoCut
    # target_ops
    accessTargetReadsAndWrites
    coreOpsThroughProbe
    haltsCaptured
    tuiCoreOps
    tuiHaltWhileWaitingForBlock
    haltPollRateUnderFlood
    faultHaltWhileWaiting
    faultInTheStartWhileWaiting
    imageWithoutRtt
    profileReadByTheReader
    # resets
    resetsAndFlashes
    outsideResetStartsOver
    answersFollowInTheWait
    epochFollowsInTheWait
    announcedReset
    lateAnswerDoesNotWriteNewBoot
    answerAfterTheDrainDoesNotWriteNewBoot
    announcedResetCarriesUnfinishedRecord
    lateArming
    aStopSignalEndsTheSession
    # recovery
    stallSaidAndRecovered
    stallWedgedFlash
    stallWordSetNowAndThen
    stallNeedsEveryCondition
    stallLadderAcrossReconnects
    stallFirstStep
    stallWhileWaitingForBlock
    lockupDetection
    lockupRecoveryKeepsAnswering
    parkedInBootRom
    parkInTheGate
    # flash_gate
    flashReadyWaitsForMapping
    flashNeverMapped
    namesFromTheImage
    resetInTheCheck
    resetBeforeTheCheck
    armedAfterFlashReads
    flashWindowGate
    flashLeavesTheCheck
    flashLeavesTheRecheck
    stopLeavesTheCheck
    flashLeavesTheWaitForTheFlash
    stringsBehindTheCheck
    # boots
    unreadBoots
    tornTailAcrossReboot
    landedReadOffsetSaid
    tailBehindTheLookRead
    resetSeenBehindItsBoot
    quietBootThatRuns
    fullRingInTheWait
    endedBootSigns)
# the wrap sweep is CPU-bound and slow under the sanitizers (its four quarters 12-20 s each in CI), hence the TIMEOUT
uc_log_add_test(
    uc_log_test_direct_rtt
    direct_rtt_tests.cpp
    LINKS
    printer
    TIMEOUT
    600
    CASES
    wrapSweep0
    wrapSweep1
    wrapSweep2
    wrapSweep3
    controlBlockLayout
    reinitInsideAnAccess
    reinitBetweenPasses
    logsInTheWindow
    landedReadOffset
    oddEpoch
    stream
    namesAndDown
    corruptOffsets)
# the same reading as a core without allocation or exceptions, as a debug probe runs it (src/uc_log/host_rtt/Rings.hpp);
# resetKeepsTheSession* and resetThenBoot* are CPU-bound sweeps, split so that each part ends far below the limit in CI
uc_log_add_test(
    uc_log_test_host_rtt_rings
    host_rtt_rings_tests.cpp
    LINKS
    printer
    CASES
    stream
    downRing
    notABlock
    cap
    bootInsideAPass
    bootBetweenPasses
    oddEpoch
    failures
    allotments
    intoStream
    intoTakesTheRing
    intoByTime
    intoInTurn
    intoChase
    intoBoot
    intoFailures
    batchedEqualsClassic
    resetKeepsTheSessionBoth
    resetKeepsTheSessionCut
    resetKeepsTheSessionChase
    resetKeepsTheSessionEpochZero
    resetShowsOnce
    resetThenBootBoth
    resetThenBootBothInside
    resetThenBootCut
    resetThenBootCutInside
    resetThenBootChase
    resetThenBootChaseInside
    resetAtOpen
    swallowedAcrossSessions
    sessionTakenOver
    zerosFarApart
    heldForGood
    bootWithEpochZero
    powerOn
    resetAtADownWrite
    blockBehindTheEpoch
    intoUnfenced
    intoPaced
    intoPacedGroups)
# A Kvasir debug probe as the printer's second backend: the wire protocol as a client has it (src/uc_log/probe/Wire.hpp)
uc_log_add_test(uc_log_test_probe_wire probe_wire_tests.cpp LINKS parser)
target_link_libraries(uc_log_test_probe_wire PRIVATE uc_log::probe)
# what a probe says of itself, in words (uc_log/probe/StatusText.hpp), and how often a printer says it
uc_log_add_test(uc_log_test_probe_status_text probe_status_text_tests.cpp LINKS parser)
target_link_libraries(uc_log_test_probe_status_text PRIVATE uc_log::probe)
# its frames, requests and answers as both ends' sessions build on them (src/uc_log/probe/Framing.hpp, Rpc.hpp), and the
# schema hash as text and shape
uc_log_add_test(
    uc_log_test_probe_framing
    probe_framing_tests.cpp
    LINKS
    parser
    CASES
    sameAsReference
    notFrames
    wanted
    inboxPieces
    rpcBytes
    rpcChecks)
target_link_libraries(uc_log_test_probe_framing PRIVATE uc_log::probe)
# Kvasir_SDK's containers for the session test (the probe's static family; uc_log itself never needs the SDK): the SDK
# this uc_log is a submodule of, else fetched (master, no submodules)
get_filename_component(UC_LOG_TEST_SDK_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../../src" ABSOLUTE)
if(NOT EXISTS "${UC_LOG_TEST_SDK_SRC}/kvasir/Util/ContainerFamily.hpp")
    include(FetchContent)
    FetchContent_Declare(
        kvasir_sdk
        GIT_REPOSITORY https://github.com/kvasir-io/Kvasir_SDK.git
        GIT_TAG master
        GIT_SHALLOW TRUE
        GIT_SUBMODULES "" SOURCE_SUBDIR fetch-only)
    FetchContent_MakeAvailable(kvasir_sdk)
    set(UC_LOG_TEST_SDK_SRC "${kvasir_sdk_SOURCE_DIR}/src")
endif()
# both ends of a connection without the connection (src/uc_log/probe/Session.hpp): on today's fake probe and under
# today's client, a std-container client against a static-container probe in memory
uc_log_add_test(
    uc_log_test_probe_session
    probe_session_tests.cpp
    LINKS
    printer
    CASES
    clientBytes
    onTheFake
    streamOpenedBy
    underClient
    mixedFamilies
    gate
    wholeNextRequest
    sniff
    streamInput
    notRequests
    staticClient
    testClientFrames)
target_link_libraries(uc_log_test_probe_session PRIVATE uc_log::probe)
target_include_directories(uc_log_test_probe_session SYSTEM PRIVATE "${UC_LOG_TEST_SDK_SRC}")
# mixedFamilies and staticClient count every way to the heap around the static side: the link sends this binary's calls
# of each global operator new (Itanium names: plain, array, aligned, nothrow) and of malloc, calloc, realloc and
# aligned_alloc through the test's __wrap_ functions (reserved identifiers for clang)
foreach(
    allocator
    _Znwm
    _Znam
    _ZnwmSt11align_val_t
    _ZnamSt11align_val_t
    _ZnwmRKSt9nothrow_t
    _ZnamRKSt9nothrow_t
    _ZnwmSt11align_val_tRKSt9nothrow_t
    _ZnamSt11align_val_tRKSt9nothrow_t
    malloc
    calloc
    realloc
    aligned_alloc)
    target_link_options(uc_log_test_probe_session PRIVATE -Wl,--wrap=${allocator})
endforeach()
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(uc_log_test_probe_session PRIVATE -Wno-reserved-identifier)
endif()
# the wire shape with plain char signed (the printer's x86-64) and unsigned (the probe's ARM): both builds must hold
# Wire.hpp's pinned value, for both container families (a compile-time check; the binary only returns 0)
foreach(char_sign signed unsigned)
    uc_log_add_test(uc_log_test_probe_shape_${char_sign}_char probe_shape_char_sign.cpp LINKS firmware)
    target_link_libraries(uc_log_test_probe_shape_${char_sign}_char PRIVATE uc_log::probe)
    target_include_directories(uc_log_test_probe_shape_${char_sign}_char SYSTEM PRIVATE "${UC_LOG_TEST_SDK_SRC}")
    target_compile_options(uc_log_test_probe_shape_${char_sign}_char PRIVATE -f${char_sign}-char)
endforeach()
# the probe's own update protocol beside it, which does not change with the schema (src/uc_log/probe/Update.hpp)
uc_log_add_test(
    uc_log_test_probe_update
    probe_update_tests.cpp
    LINKS
    parser
    CASES
    magic
    hello
    messages
    replies
    pieces
    notMessages)
target_link_libraries(uc_log_test_probe_update PRIVATE uc_log::probe)
# its TCP channel, on a connection to the test itself
uc_log_add_test(
    uc_log_test_probe_tcp_channel
    probe_tcp_channel_tests.cpp
    LINKS
    printer
    CASES
    bothWays
    peerGone
    nobodyListens
    writeDeadline)
target_link_libraries(uc_log_test_probe_tcp_channel PRIVATE uc_log::probe)
# its client and the reader's transport on it, against the fake probe (support/FakeProbe.hpp)
uc_log_add_test(
    uc_log_test_probe_client
    probe_client_tests.cpp
    LINKS
    printer
    CASES
    hello
    notThisProbe
    requests
    refusals
    inOrder
    dead
    stream
    settingsAndReboot
    transportConnects
    transportDebugKey
    search
    transportPorts
    transportMemory
    transportCore
    transportResets
    transportPump
    profileSum
    hostAndPortTexts
    transportWaits
    transportProfiles
    transportProfilesBesideTheLog
    transportFlash
    flashedLineTimes
    hostSha256
    flashPlansFirst
    flashAheadBySlots
    flashSkipsUnchangedUnits
    flashCorruptSoleSector
    flashCorruptOnce
    flashUnitAgain
    flashFirstUnitAgain
    flashFirstUnitAgainUnchanged
    flashCrcCollision
    flashPatience
    flashWriteDeadline
    flashEndWhilePending
    flashBeginBusy
    flashBeyondSize
    flashEndedByLine
    transportFlashRefusals
    transportFlashFailures
    flashExclusive
    transportFlashOfAnother
    pumpWhileAnotherFlashes
    transportRamImage
    transportReadOfAnother
    transportRamImageOfAnother
    flashEndsAProfile
    transportJoinsAtARecord
    transportProbeRestarted
    transportRestartHandsEverything
    transportPlaceInAFile
    transportAcknowledgedOnReceipt
    transportKilledPrinter
    transportHeldInReset
    transportJournalInFront
    transportImageReplaced
    transportBootBeganInAHole
    transportLeftOutGoesOn
    transportOwnBootBeganInAHole
    transportBootBehindAHole
    transportHoleWithoutAnEpoch
    transportTwoHoles
    transportFlashedBetween
    transportFlashedAndBack
    transportKilledInAnUnknownBoot
    transportNoBootWords
    transportNoBuildId
    transportSameCatalog
    transportKilledAtAFlash
    transportBootReadLast
    transportKilledCatchingUp
    transportAcknowledgementsLost
    transportPassEnds
    transportPassTakes
    transportPassTakesSoMuch
    transportRingsInStreamOrder
    transportAcknowledgementsBatched
    transportPlaceStarts
    transportMoreAcrossSessions
    pumpEndedAtABoot
    pumpAtThePrintersOwnReset)
target_link_libraries(uc_log_test_probe_client PRIVATE uc_log::probe)
# uc_log_probe_tool's work (uc_log/probe/ProbeTool.hpp) on the fake probe: its command line, a target's printer
# arguments, each command as what the probe is asked, the exit codes
uc_log_add_test(
    uc_log_test_probe_tool
    probe_tool_tests.cpp
    LINKS
    printer
    CASES
    commandLine
    argsFile
    status
    noProbe
    attach
    haltAndGo
    resets
    flash
    verify
    erase
    dump
    ramImage
    memory
    list)
target_link_libraries(uc_log_test_probe_tool PRIVATE uc_log::probe)
# the printer's place in the probe's stream as far as its log file has it, and its file
uc_log_add_test(
    uc_log_test_probe_place
    probe_place_tests.cpp
    LINKS
    printer
    CASES
    images
    text
    file)
target_link_libraries(uc_log_test_probe_place PRIVATE uc_log::probe)
# what a killed printer leaves (Journal.hpp, PlaceKeeper.hpp) and what the next one makes of it (Replay.hpp)
uc_log_add_test(
    uc_log_test_probe_journal
    probe_journal_tests.cpp
    LINKS
    printer
    CASES
    tornTail
    blocksKept
    begunAgain
    copied
    logFilesTail
    segments
    limit
    writeError
    killedAnywhere
    ofAnotherImage
    flashedBetween
    sameBootAgain
    gap
    gapCutsARecord
    endsBehindAGap
    gapSaidOnce
    lostAtTheProbe
    bootBetween
    bootInTheGap
    anotherImageInTheGap
    twoGaps
    moreOfTheUnknownBoot
    unknownWithoutAnEpoch
    bytesAgain
    bootsRead
    bootsToldOnce
    oneAtATime
    keptBeside
    movedDirectory
    forgotten)
target_link_libraries(uc_log_test_probe_journal PRIVATE uc_log::probe)

# its two channels on USB (UsbChannel.hpp) against a device that behaves as USB does (support/FakeUsbPort.hpp) in front
# of the fake probe, and the reader's transport on them; no libusb needed
uc_log_add_test(
    uc_log_test_probe_usb
    probe_usb_channel_tests.cpp
    LINKS
    printer
    CASES
    session
    packets
    timedTransfers
    shortReads
    stall
    probeEnds
    unplugAndBack
    unplugMidFrame
    stuckProbe
    silentProbe
    refusedOpen
    alive
    aliveWhileIdle
    finding
    transport)
target_link_libraries(uc_log_test_probe_usb PRIVATE uc_log::probe)
# the reader loop on the probe's transport: the log out of the target's ring through the fake probe
uc_log_add_test(
    uc_log_test_probe_reader
    probe_reader_tests.cpp
    LINKS
    printer
    CASES
    logThroughTheProbe
    fullRingCutThroughTheProbe
    backlogOfAPlaceExpectsNoCut
    announcedBlockTold
    readByThePrinter
    bootSeenByTheProbe
    sessionEnd
    twoPrinters
    targetRequests
    resetByThePrinter
    noLineSaidOnce
    resetFromOutside
    resetFromOutsideBehindAnUnfinishedDrain
    resetFromOutsideWhileTheStreamLags
    statusAskedAtTheHaltLook
    fewRequestsWhileTheRingIsBusy
    resetFromOutsideBehindAWholeDrain
    resetAtTheOpenBehindAnUnfinishedDrain
    connectionGoneBehindAHole
    resetWithTheBlockGoneToldOnce
    connectionCut
    awayWhileTheTargetLogs
    probeGoneAndBack
    askedForAnotherBoard
    onUsb
    anotherWay
    noControlBlockYet
    coreHeldWhileWaiting
    flashThroughTheProbe
    flashRetried
    flashAskedInTheReconnectPause
    flashSeenByAnotherPrinter
    flashByAnotherClient
    flashFailedByAnotherClient
    flashFailedLetRunByAnotherClient
    stopWhileAnotherFlashes
    unknownChip
    waitByTheProbe
    sampleByTheProbe
    placeKeptInAFile
    placeClosedByLeaving
    placeKeptAcrossAFlash
    cutRecordWithoutItsRest
    cutRecordThenABoot
    probeRestarted
    probeHealthSaid
    heldByTheProbe
    killedPrinter
    placeBehindTheLogFile
    freedWithoutAStream
    freedWhileReading
    freedBeforeThePrinter
    notFreed
    lostByThePrintersReset
    keptBootsNotUnread
    lateUnreadSaidExactly
    bootsBetweenPrinters
    probeRestartHandsEverything
    announcedResetClosesForThePause
    resetWhileTheDrainGoesOn
    placeClosedInThePause
    resetBackWhileEveryBootAnnounces
    cutBehindASessionsBeginning
    resetBetweenTheLookAndTheOpen
    ownResetIsTheSessionsBoot
    ownResetWhileAnotherReads
    ownFlashIsTheSessionsBoot
    noAnswerFromASourceEndedAtABoot
    resetAskedInThePause
    flashAskedInThePause
    stoppedInThePausedCheck
    pausedPlaceOfAnotherImage
    flashOverAnotherImagesPlace
    flashFirstCountsAnew
    resetBehindALostConnectionEndsTheSession
    resetBehindALostConnectionKeptSession
    stallThroughTheProbe
    stuckLeftAlone
    lockupLeftAlone
    stuckAtTheFlashGateLeftAlone
    noStallWhenTheWordMoves
    lockupThroughTheProbe
    haltCapturedThroughTheProbe
    flashReadyGateThroughTheProbe
    nmiHaltWhileWaitingThroughTheProbe)
target_link_libraries(uc_log_test_probe_reader PRIVATE uc_log::probe)
uc_log_add_test(uc_log_test_decode_worker decode_worker_tests.cpp LINKS printer)
uc_log_add_test(uc_log_test_segger_terms segger_terms_tests.cpp LINKS printer)
uc_log_add_test(
    uc_log_test_hex_token
    hex_token_tests.cpp
    LINKS
    printer
    CASES
    values
    tokens
    words)
uc_log_add_test(
    uc_log_test_message_log
    message_log_tests.cpp
    LINKS
    printer
    CASES
    wireNames
    counts
    historyAndStream
    statusFile
    observersOutsideTheLock
    haltKind
    formatErrorKind)
uc_log_add_test(
    uc_log_test_options
    options_tests.cpp
    LINKS
    printer
    CASES
    firmwareTreeLine
    defaults
    malformed
    offsetAndRefusals
    jlinkScriptFile
    debugKeyFile
    switches
    backendNotes
    noJLinkLibrary
    firstConnection)
target_link_libraries(uc_log_test_options PRIVATE uc_log_printer_core)
uc_log_add_test(
    uc_log_test_program_args
    program_args_tests.cpp
    LINKS
    printer
    CASES
    numbersFlagsPositional
    refusals)
uc_log_add_test(uc_log_test_printer_build printer_build_tests.cpp LINKS printer CASES
                aBuildRunsWithoutTheStopSignalsBlocked)
target_link_libraries(uc_log_test_printer_build PRIVATE uc_log_printer_core)

# target_add_uc_log_rtt_jlink's <target>.printer_args against goldens (printer_args/: a fixture project that includes
# cmake/RttJlink.cmake alone, no compiler). A deliberate change: the same command with -DUPDATE=ON writes the goldens.
add_test(
    NAME uc_log_test_printer_args
    COMMAND
        ${CMAKE_COMMAND} -DFIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/printer_args
        -DRTT_JLINK=${uc_log_dir}/cmake/RttJlink.cmake -DWORK=${CMAKE_CURRENT_BINARY_DIR}/printer_args
        -DGENERATOR=${CMAKE_GENERATOR} -P ${CMAKE_CURRENT_SOURCE_DIR}/printer_args/check.cmake)
set_tests_properties(uc_log_test_printer_args PROPERTIES TIMEOUT 120)

# uc_log's configure_host_build() call: every variable that changes the printer is forwarded (host_build_call/: a
# fixture project that adds uc_log as a cross build, with stand-ins for cmake_helpers; no compiler, no network).
add_test(
    NAME uc_log_test_host_build_call
    COMMAND
        ${CMAKE_COMMAND} -DFIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/host_build_call -DUC_LOG_DIR=${uc_log_dir}
        -DCMAKE_HELPERS=${cmake_helpers_SOURCE_DIR} -DWORK=${CMAKE_CURRENT_BINARY_DIR}/host_build_call
        -DGENERATOR=${CMAKE_GENERATOR} -P ${CMAKE_CURRENT_SOURCE_DIR}/host_build_call/check.cmake)
set_tests_properties(uc_log_test_host_build_call PROPERTIES TIMEOUT 120)
uc_log_add_test(
    uc_log_test_firmware_check
    firmware_check_tests.cpp
    LINKS
    printer
    CASES
    matchAndDifferent
    ramImage
    gate
    buildId
    buildIdLater
    leftForAFlash
    otherBuildByOneRead
    otherImageRuns
    ramImageThatRuns)
uc_log_add_test(
    uc_log_test_printer_services
    printer_services_tests.cpp
    LINKS
    printer
    CASES
    bootRows
    lossLedgerWatch
    lossLedgerOfAnotherImage
    lossLedgerOfTheRunningImage
    lossLedgerOfAHalfBuiltTree
    logFiles
    logFilesForAnOwner
    logFilesWithoutTheOwnerAgain)
# the reader in front of the two backends: a change from one kind of probe to the other, the list of both
uc_log_add_test(
    uc_log_test_switching_reader
    switching_reader_tests.cpp
    LINKS
    printer
    CASES
    thereAndBack
    sameKind
    sameKindDuringAFlash
    choicesCarried
    duringAFlash
    askedAgainMeanwhile
    notMadeAtOnce
    refusedKind
    bothListed
    kvasirAlone
    listAndChange
    endMeanwhile)
uc_log_add_test(
    uc_log_test_printer_model
    printer_model_tests.cpp
    LINKS
    printer
    CASES
    ports
    loopback
    commands
    reports
    statistics)
target_link_libraries(uc_log_test_printer_model PRIVATE uc_log_printer_core)
uc_log_add_test(
    uc_log_test_printer_view
    printer_view_tests.cpp
    LINKS
    printer
    CASES
    outliers
    rowText
    filterFile
    toggleSet
    metricValues)
uc_log_add_test(uc_log_test_map_facts map_facts_tests.cpp LINKS printer)
# which build's files a session works with, once the tree was built anew under the printer
uc_log_add_test(
    uc_log_test_kept_build
    kept_build_tests.cpp
    LINKS
    printer
    CASES
    rebuiltUnderTheLog
    rebuildUnderWay
    sameBoot
    flashedByAnotherTool
    aThirdImage
    aLoaderHandsOver
    flashedBehindTheGate
    nothingRead
    theWaitForABlock
    aTreeThatIsNoBuild
    thePrintersFlashing
    withoutABuildId
    theImagesConstants
    aRamImage
    aRamImageBuiltAnew
    theLedgerOfTheRunningBuild)
uc_log_add_test(uc_log_test_boot_ledger boot_ledger_tests.cpp LINKS printer)
uc_log_add_test(uc_log_test_told_resets told_resets_tests.cpp LINKS printer)
uc_log_add_test(uc_log_test_row_file row_file_tests.cpp LINKS printer)
uc_log_add_test(
    uc_log_test_log_dir_lock
    log_dir_lock_tests.cpp
    LINKS
    printer
    CASES
    theSecondIsTold
    aKilledOneLeavesItFree
    aDirectoryThatTakesNoFileIsNoReason)
uc_log_add_test(uc_log_test_hex_image hex_image_tests.cpp LINKS printer)
uc_log_add_test(uc_log_test_ram_image ram_image_tests.cpp LINKS printer)
uc_log_add_test(uc_log_test_announced_reset announced_reset_tests.cpp LINKS printer)
uc_log_add_test(uc_log_test_target_inspector target_inspector_tests.cpp LINKS printer)
# the record decoders, and the fixture target (data/records) through both of its maps
uc_log_add_test(
    uc_log_test_target_records
    target_records_tests.cpp
    LINKS
    printer
    CASES
    everyRecordRejectsDamage
    namesAndSizes
    fixtureThroughLld
    fixtureThroughGnu
    readerThroughLld
    readerThroughGnu
    readerKindsAndWhileReading)
target_compile_definitions(uc_log_test_target_records
                           PRIVATE UC_LOG_RECORDS_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/data/records")
uc_log_add_test(uc_log_test_target_loss target_loss_tests.cpp LINKS printer)
# the window's App, drawn headless (support/RtxWindow.hpp; RTTI as the window library has it): the window itself, its
# dialog, its panels and pages, a monkey on all of them
uc_log_add_test(
    uc_log_test_rtx_window
    rtx_window_tests.cpp
    LINKS
    printer
    CASES
    drawsStatusLogAndModeLine
    keysMoveTheView
    clickMarksARow
    markupIsText
    quietFramesFormatNothing
    badgeClickOpensMessages
    jumpExportScrollbar
    tabsAndButtons
    dragHintsAndPalette
    contextMenuAndScrollbarDrag)
uc_log_add_test(
    uc_log_test_rtx_dialog
    rtx_dialog_tests.cpp
    LINKS
    printer
    CASES
    searchDialog
    palette
    filterComboBox
    comboBoxRowsStayPut
    dialogClosesBeside
    directoryDialog)
uc_log_add_test(
    uc_log_test_rtx_page
    rtx_page_tests.cpp
    LINKS
    printer
    CASES
    messagesPanel
    helpAndDetails
    filterPanel
    filterFromTheLine
    metricsPanel
    metricsWindowGrows
    metricsTableScrolls
    settingsPage
    markerSwitches
    debuggerPage
    debuggerPageBothKinds
    probesLookedFor
    healthPage
    inspectPages
    profilePage)
# the window under a monkey: seeded clicks, drags, wheel turns, keys and resizes on every tab while the target goes on -
# nothing may read past what a page shows (ASan / the checked library catch any slip)
uc_log_add_test(
    uc_log_test_rtx_monkey
    rtx_monkey_tests.cpp
    LINKS
    printer
    CASES
    monkeyA
    monkeyB
    monkeyC)
# the longest cases first under "ctest -j" (a fresh tree has no cost data): seconds under the sanitizers
set_tests_properties(uc_log_test_rtx_monkey.monkeyA uc_log_test_rtx_monkey.monkeyB uc_log_test_rtx_monkey.monkeyC
                     PROPERTIES COST 30)
set_tests_properties(uc_log_test_direct_rtt.wrapSweep0 uc_log_test_direct_rtt.wrapSweep1
                     uc_log_test_direct_rtt.wrapSweep2 uc_log_test_direct_rtt.wrapSweep3 PROPERTIES COST 20)
foreach(test IN ITEMS uc_log_test_rtx_window uc_log_test_rtx_dialog uc_log_test_rtx_page uc_log_test_rtx_monkey)
    target_link_libraries(${test} PRIVATE uc_log_rtxui)
    target_compile_options(${test} PRIVATE -frtti)
endforeach()
# the window's theme: a colour by name, put in at compile time; a name it does not have does not compile
uc_log_add_fail_test(
    theme
    theme_fail.cpp
    LINKS
    printer
    CASES
    0
    known_colours
    ACCEPT
    1
    unknown_colour
    "noSuchThemeColour")
foreach(target theme_fail_known_colours theme_fail_unknown_colour)
    target_link_libraries(${target} PRIVATE uc_log_rtxui)
    target_compile_options(${target} PRIVATE -frtti)
endforeach()
# the front-end-neutral pages: settings, debugger, statistics, health, trace, watch (no window, no clock)
uc_log_add_test(
    uc_log_test_printer_pages
    printer_pages_tests.cpp
    LINKS
    printer
    CASES
    settingsRows
    debuggerRows
    refusedKindRows
    probeInUseRow
    statisticsRows
    appendKeepsActions
    gaugeValueName
    healthRows
    traceRows
    watchRows)
# the profile page without a window: ranked by the map's functions, shares, the totals line, the page's states, its
# questions, the follow of a running profile (no clock: the times are given)
uc_log_add_test(
    uc_log_test_profile_page
    profile_page_tests.cpp
    LINKS
    printer
    CASES
    rankByFunction
    twoCores
    sharesAddUp
    totalsAsTheCommandLine
    emptyProfiles
    onlyWithoutAnAddress
    uncountedShown
    pageStates
    longAndNarrow
    questions
    follow)
# the rate of samples: an mp-units quantity
target_link_libraries(uc_log_test_profile_page PRIVATE mp-units::mp-units)
# the front-end-neutral questions: what each says, the choices under its field (a directory tree of its own, no clock)
uc_log_add_test(
    uc_log_test_questions
    question_tests.cpp
    LINKS
    printer
    CASES
    everyQuestionSaysWhat
    recentAndNumbers
    addresses
    probes
    probeNames
    paths
    symbolsAndTimes)
# the front-end-neutral metric view: a series' numbers and tally, the braille plot, the ranges, the store's summaries,
# the metrics' table (no window, no clock)
uc_log_add_test(
    uc_log_test_metric_view
    metric_view_tests.cpp
    LINKS
    printer
    CASES
    summaryNumbers
    tallyMatchesTheSeries
    rateText
    storeSummaries
    tableGroupsAndFolds
    markMoves
    columnsLineUp
    columnsShowUnits
    trendCostsTheSame
    chartDots
    flatLine
    rangeEndsAtTheNewest)
# a metric's unit: mp-units' unit symbols and the ones by hand, the unit shown, its factor, decimals and base units
uc_log_add_test(
    uc_log_test_metric_unit
    metric_unit_tests.cpp
    LINKS
    printer
    CASES
    integerFirmware
    prefixes
    compounds
    portableSpelling
    namedUnits
    notRead
    numbers
    displayReadsBack
    keptUnits
    anyText)
# the front-end-neutral filter panel: its rows, the cursor, what switching an item does (no window, no clock)
uc_log_add_test(
    uc_log_test_filter_panel
    filter_panel_tests.cpp
    LINKS
    printer
    CASES
    levelsAndChannels
    moduleTree
    locationsCycle
    noisyLocations
    formBoxes
    summaryAndCompiled
    picksKeepTheirPlaces)
# the front-end-neutral panels and commands: Commands, StatusBadges' hit test, PanelText (no window, no clock)
uc_log_add_test(
    uc_log_test_panel_text
    panel_text_tests.cpp
    LINKS
    printer
    CASES
    commandKeys
    paletteMatching
    wordMatch
    badgeCommands
    cutPadWrap
    messagesAndBuild
    detailsAndHelp
    targetTime
    plainAndScrollbar)
# the front-end-neutral log view: LineText, LogViewport, FramePacer, LogScreen (no window, no clock)
uc_log_add_test(
    uc_log_test_log_view
    log_view_tests.cpp
    LINKS
    printer
    CASES
    shownTextMarkers
    ansiRunsColours
    viewportFollow
    viewportMoveAndPage
    viewportScrollBackToFollow
    viewportKeepsTheLine
    pacerOneFramePerInterval
    screenRowLayout
    screenMultilineAndKinds
    screenFormatsOnlyWhatChanged
    listCursorMovesAndFits)

# RTT ring layout wants 4-byte pointers: -m32 where that links, with the directory's stdlib options (libc++ has no
# 32-bit package on Arch, so those builds skip it).
include(CheckCXXSourceCompiles)
set(CMAKE_REQUIRED_FLAGS -m32)
set(CMAKE_REQUIRED_LINK_OPTIONS -m32)
if("${USE_STD_LIB}" STREQUAL "libc++" AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    set(CMAKE_REQUIRED_FLAGS "-m32 -stdlib=libc++")
    set(CMAKE_REQUIRED_LINK_OPTIONS -m32 -stdlib=libc++ -fuse-ld=lld)
endif()
check_cxx_source_compiles("#include <deque>\nint main() { std::deque<int> d{1}; return d[0] - 1; }" UC_LOG_HAS_M32)
unset(CMAKE_REQUIRED_FLAGS)
unset(CMAKE_REQUIRED_LINK_OPTIONS)
# uc_log_add_m32_test(<name> <source> [INCLUDES <dir>...]): a -m32 test with its own warning set (no
# target_add_default_build_options: those flags are the 64-bit host's), UBSan stopping at its first report.
function(uc_log_add_m32_test name source)
    cmake_parse_arguments(PARSE_ARGV 2 arg "" "" "INCLUDES")
    add_executable(${name} ${source})
    target_include_directories(${name} PRIVATE ${arg_INCLUDES})
    target_compile_features(${name} PRIVATE cxx_std_26)
    target_compile_options(${name} PRIVATE -m32 -Wall -Wextra -Wconversion -Wsign-conversion -Werror)
    target_link_options(${name} PRIVATE -m32)
    target_link_libraries(${name} PRIVATE Threads::Threads)
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES ENVIRONMENT "UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1" TIMEOUT
                                            ${UC_LOG_TEST_TIMEOUT})
endfunction()
if(UC_LOG_HAS_M32)
    # LossPolicy::Counted's ledger against a real ring (src/uc_log/detail/LossLedger.hpp)
    uc_log_add_m32_test(uc_log_test_loss_ledger loss_ledger_tests.cpp INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/../rtt/src
                        ${CMAKE_CURRENT_SOURCE_DIR}/../src ${CMAKE_CURRENT_SOURCE_DIR})
    # the duplex channels' read/write against the real control block, the test as the probe; FanOutBackend's hand-on
    # (src/uc_log/detail/RttBackendCore.hpp DuplexChannel<I>)
    uc_log_add_m32_test(
        uc_log_test_duplex_channel duplex_channel_tests.cpp INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/../rtt/src
        ${CMAKE_CURRENT_SOURCE_DIR}/../src ${CMAKE_CURRENT_SOURCE_DIR})
endif()

# Golden files in doc/control_protocol/: `update_control_protocol` rewrites them.
set(uc_log_control_protocol_dir "${CMAKE_CURRENT_SOURCE_DIR}/../doc/control_protocol")
uc_log_add_test(uc_log_test_control_protocol control_protocol_tests.cpp LINKS printer)
target_compile_definitions(
    uc_log_test_control_protocol PRIVATE UC_LOG_CONTROL_PROTOCOL_DIR="${uc_log_control_protocol_dir}"
                                         UC_LOG_RECORDS_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/data/records")
add_executable(uc_log_control_protocol_tool control_protocol_tool.cpp)
target_link_libraries(uc_log_control_protocol_tool PRIVATE remote_fmt::parser fmt::fmt Threads::Threads uc_log::host
                                                           ${Boost_Components} enchantum::enchantum)
target_add_default_build_options(uc_log_control_protocol_tool PRIVATE)
target_compile_definitions(uc_log_control_protocol_tool
                           PRIVATE UC_LOG_RECORDS_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/data/records")
add_custom_target(
    update_control_protocol
    COMMAND uc_log_control_protocol_tool dump "${uc_log_control_protocol_dir}"
    DEPENDS uc_log_control_protocol_tool
    COMMENT "Writing the control protocol's golden files")
# the fuzz dictionary holds every word of the golden requests (a new command or key is a new token), in every tree: the
# dictionary is a source file, the fuzzers that read it need libFuzzer
add_test(NAME uc_log_fuzz_dict COMMAND uc_log_control_protocol_tool dict
                                       "${CMAKE_CURRENT_SOURCE_DIR}/fuzz/control_protocol.dict")
set_tests_properties(uc_log_fuzz_dict PROPERTIES TIMEOUT ${UC_LOG_TEST_TIMEOUT})
# libFuzzer fuzzers of the control socket (tests/fuzz/README.md); ctest gives each a short run. On by default where the
# compiler ships libFuzzer and no other sanitizer is set that clashes with their address,undefined.
set(CMAKE_REQUIRED_FLAGS -fsanitize=fuzzer-no-link)
set(CMAKE_REQUIRED_LINK_OPTIONS -fsanitize=fuzzer-no-link)
check_cxx_source_compiles("int main() { return 0; }" UC_LOG_HAS_LIBFUZZER)
unset(CMAKE_REQUIRED_FLAGS)
unset(CMAKE_REQUIRED_LINK_OPTIONS)
set(uc_log_fuzz_default OFF)
if(UC_LOG_HAS_LIBFUZZER AND NOT "${USE_SANITIZER}" MATCHES "thread|memory|leak")
    set(uc_log_fuzz_default ON)
endif()
option(UC_LOG_BUILD_FUZZERS "build the control protocol fuzzers (needs libFuzzer)" ${uc_log_fuzz_default})
if(UC_LOG_BUILD_FUZZERS)
    set(uc_log_fuzz_seeds "${CMAKE_CURRENT_BINARY_DIR}/fuzz_seeds")
    add_test(NAME uc_log_fuzz_seeds COMMAND uc_log_control_protocol_tool seeds "${uc_log_fuzz_seeds}")
    set_tests_properties(uc_log_fuzz_seeds PROPERTIES FIXTURES_SETUP uc_log_fuzz_seeds TIMEOUT ${UC_LOG_TEST_TIMEOUT})
    # libFuzzer writes new inputs into the FIRST corpus directory: for ctest that one is emptied before every run, so
    # each starts from the same seeds instead of the last run's findings (fuzz_corpus/ stays for long local runs)
    set(uc_log_fuzz_new "${CMAKE_CURRENT_BINARY_DIR}/fuzz_new")
    add_test(NAME uc_log_fuzz_new_clean COMMAND ${CMAKE_COMMAND} -E rm -rf "${uc_log_fuzz_new}")
    add_test(NAME uc_log_fuzz_new_mkdir
             COMMAND ${CMAKE_COMMAND} -E make_directory "${uc_log_fuzz_new}/request" "${uc_log_fuzz_new}/event"
                     "${uc_log_fuzz_new}/session" "${uc_log_fuzz_new}/rtt_stream" "${uc_log_fuzz_new}/probe_session")
    set_tests_properties(uc_log_fuzz_new_clean uc_log_fuzz_new_mkdir PROPERTIES FIXTURES_SETUP uc_log_fuzz_seeds
                                                                                TIMEOUT ${UC_LOG_TEST_TIMEOUT})
    set_tests_properties(uc_log_fuzz_new_mkdir PROPERTIES DEPENDS uc_log_fuzz_new_clean)
    # Same inputs on every run, not only the same seed: -fno-sanitize-coverage=stack-depth (that feature is measured
    # from the stack start, which ASLR moves - the same input gave different features in every process) and, in the
    # tests, -use_cmp=0 (compare tracing feeds pointer operands into the mutations)
    set(uc_log_fuzz_flags -fsanitize=fuzzer,address,undefined -fno-sanitize-coverage=stack-depth
                          -fno-sanitize-recover=undefined)
    foreach(fuzzer request event session)
        set(fuzz_target uc_log_fuzz_control_${fuzzer})
        add_executable(${fuzz_target} fuzz/fuzz_control_${fuzzer}.cpp)
        target_link_libraries(${fuzz_target} PRIVATE remote_fmt::parser fmt::fmt Threads::Threads uc_log::host
                                                     ${Boost_Components} enchantum::enchantum)
        target_add_default_build_options(${fuzz_target} PRIVATE)
        target_compile_options(${fuzz_target} PRIVATE ${uc_log_fuzz_flags})
        target_link_options(${fuzz_target} PRIVATE -fsanitize=fuzzer,address,undefined)
        file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fuzz_corpus/${fuzzer}")
        # a fixed seed and a fixed number of runs, never a time budget: the same inputs on every machine; `just fuzz`
        # runs them for a time. The session fuzzer only replays its corpus here (-runs=0: the seeds and regressions,
        # once each): its coverage comes from a server's threads too, whose interleaving differs from run to run - new
        # inputs from it would differ as well
        set(fuzz_runs 20000)
        if(fuzzer STREQUAL "session")
            set(fuzz_runs 0)
        endif()
        add_test(
            NAME ${fuzz_target}
            COMMAND
                ${fuzz_target} -runs=${fuzz_runs} -seed=1 -use_cmp=0 -timeout=10
                -dict=${CMAKE_CURRENT_SOURCE_DIR}/fuzz/control_protocol.dict "${uc_log_fuzz_new}/${fuzzer}"
                "${uc_log_fuzz_seeds}/${fuzzer}" "${CMAKE_CURRENT_SOURCE_DIR}/fuzz/regressions/${fuzzer}")
        set_tests_properties(${fuzz_target} PROPERTIES FIXTURES_REQUIRED uc_log_fuzz_seeds TIMEOUT 300)
    endforeach()

    # the printer's frame extraction over arbitrary streams in arbitrary pieces (fuzz/fuzz_rtt_stream.cpp)
    add_executable(uc_log_fuzz_rtt_stream fuzz/fuzz_rtt_stream.cpp)
    target_include_directories(uc_log_fuzz_rtt_stream PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(uc_log_fuzz_rtt_stream PRIVATE remote_fmt::parser fmt::fmt uc_log::host enchantum::enchantum)
    target_add_default_build_options(uc_log_fuzz_rtt_stream PRIVATE)
    target_compile_definitions(uc_log_fuzz_rtt_stream PRIVATE REMOTE_FMT_USE_CATALOG=false)
    target_compile_options(uc_log_fuzz_rtt_stream PRIVATE ${uc_log_fuzz_flags})
    target_link_options(uc_log_fuzz_rtt_stream PRIVATE -fsanitize=fuzzer,address,undefined)
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fuzz_corpus/rtt_stream")
    # the seeds (the tool's `seeds`: frame starts where the resync has work), and regressions/rtt_stream/ once a run has
    # found something; no dictionary (the input is a byte stream)
    set(uc_log_fuzz_rtt_stream_corpora "${uc_log_fuzz_new}/rtt_stream" "${uc_log_fuzz_seeds}/rtt_stream")
    if(IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/fuzz/regressions/rtt_stream")
        list(APPEND uc_log_fuzz_rtt_stream_corpora "${CMAKE_CURRENT_SOURCE_DIR}/fuzz/regressions/rtt_stream")
    endif()
    add_test(NAME uc_log_fuzz_rtt_stream COMMAND uc_log_fuzz_rtt_stream -runs=20000 -seed=1 -use_cmp=0 -timeout=10
                                                 ${uc_log_fuzz_rtt_stream_corpora})
    set_tests_properties(uc_log_fuzz_rtt_stream PROPERTIES FIXTURES_REQUIRED uc_log_fuzz_seeds TIMEOUT 300)

    # a probe's end of a connection over arbitrary bytes in arbitrary pieces (fuzz/fuzz_probe_session.cpp), on the
    # probe's static containers; no seeds, no dictionary: half its inputs begin with a preamble and whole frames
    add_executable(uc_log_fuzz_probe_session fuzz/fuzz_probe_session.cpp)
    target_include_directories(uc_log_fuzz_probe_session PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_include_directories(uc_log_fuzz_probe_session SYSTEM PRIVATE "${UC_LOG_TEST_SDK_SRC}")
    target_link_libraries(uc_log_fuzz_probe_session PRIVATE uc_log::probe enchantum::enchantum)
    target_add_default_build_options(uc_log_fuzz_probe_session PRIVATE)
    target_compile_options(uc_log_fuzz_probe_session PRIVATE ${uc_log_fuzz_flags})
    target_link_options(uc_log_fuzz_probe_session PRIVATE -fsanitize=fuzzer,address,undefined)
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fuzz_corpus/probe_session")
    set(uc_log_fuzz_probe_session_corpora "${uc_log_fuzz_new}/probe_session")
    if(IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/fuzz/regressions/probe_session")
        list(APPEND uc_log_fuzz_probe_session_corpora "${CMAKE_CURRENT_SOURCE_DIR}/fuzz/regressions/probe_session")
    endif()
    add_test(NAME uc_log_fuzz_probe_session COMMAND uc_log_fuzz_probe_session -runs=20000 -seed=1 -use_cmp=0
                                                    -timeout=10 ${uc_log_fuzz_probe_session_corpora})
    set_tests_properties(uc_log_fuzz_probe_session PROPERTIES FIXTURES_REQUIRED uc_log_fuzz_seeds TIMEOUT 300)
endif()

find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
    add_test(NAME uc_log_test_client_protocol COMMAND ${Python3_EXECUTABLE}
                                                      "${CMAKE_CURRENT_SOURCE_DIR}/../tools/test_uc_log_client.py")
    set_tests_properties(
        uc_log_test_client_protocol
        PROPERTIES ENVIRONMENT "UC_LOG_CONTROL_PROTOCOL_TOOL=$<TARGET_FILE:uc_log_control_protocol_tool>" TIMEOUT 120)
endif()

# a probe tree's flash and reset (tools/uc_log_probe_target.py): through the printer that serves the target, else the
# tool - against a fake of each
if(Python3_FOUND)
    add_test(NAME uc_log_test_probe_target COMMAND ${Python3_EXECUTABLE} -B
                                                   "${CMAKE_CURRENT_SOURCE_DIR}/../tools/test_uc_log_probe_target.py")
    set_tests_properties(uc_log_test_probe_target PROPERTIES TIMEOUT 120)
endif()

# the C++ test writes sample rows, the Python one reads them back with the csv module
uc_log_add_test(uc_log_test_log_format log_format_tests.cpp LINKS printer)
set_tests_properties(uc_log_test_log_format PROPERTIES FIXTURES_SETUP uc_log_rttlog_sample)
if(Python3_FOUND)
    add_test(NAME uc_log_test_rttlog_csv
             COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_rttlog_format.py"
                     "${CMAKE_CURRENT_BINARY_DIR}")
    set_tests_properties(uc_log_test_rttlog_csv PROPERTIES FIXTURES_REQUIRED uc_log_rttlog_sample TIMEOUT 120)
endif()

uc_log_add_test(uc_log_test_log_macro log_macro_tests.cpp LINKS printer)
# Catalog mode, as on a target: the test decodes its own lines with the catalog the post-build step writes.
target_compile_definitions(uc_log_test_log_macro PRIVATE USE_UC_LOG)
set(uc_log_test_log_macro_catalog "${CMAKE_CURRENT_BINARY_DIR}/uc_log_test_log_macro_string_constants.json")
# ID_KEY_STRIP: uc_log's rule (UC_LOG_ID_KEY_STRIP, ../CMakeLists.txt), as on a target
target_generate_string_constants(uc_log_test_log_macro ID_KEY_STRIP "${UC_LOG_ID_KEY_STRIP}")
target_compile_definitions(uc_log_test_log_macro PRIVATE UC_LOG_TEST_CATALOG_JSON="${uc_log_test_log_macro_catalog}")

# FanOutBackend: every record in every sink, the primary's lost line in the primary only (catalog mode, like above).
uc_log_add_test(uc_log_test_fan_out fan_out_tests.cpp LINKS printer)
target_compile_definitions(uc_log_test_fan_out PRIVATE USE_UC_LOG)
target_generate_string_constants(uc_log_test_fan_out ID_KEY_STRIP "${UC_LOG_ID_KEY_STRIP}")
target_compile_definitions(
    uc_log_test_fan_out
    PRIVATE UC_LOG_TEST_CATALOG_JSON="${CMAKE_CURRENT_BINARY_DIR}/uc_log_test_fan_out_string_constants.json")

# mp-units for the quantity metric test: the one the top-level CMakeLists has for the probe's wire protocol.
target_link_libraries(uc_log_test_log_macro PRIVATE mp-units::mp-units)

# Same macros with a compile-time level floor (warn) and a backend exposing the optional transfer hooks.
uc_log_add_test(uc_log_test_log_min_level log_min_level_tests.cpp LINKS parser)
target_compile_definitions(uc_log_test_log_min_level PRIVATE USE_UC_LOG REMOTE_FMT_USE_CATALOG=false
                                                             UC_LOG_MIN_LEVEL=warn)

uc_log_add_test(uc_log_test_log_filter log_filter_tests.cpp LINKS parser)
target_compile_definitions(uc_log_test_log_filter PRIVATE USE_UC_LOG REMOTE_FMT_USE_CATALOG=false)
target_compile_options(uc_log_test_log_filter PRIVATE "--embed-dir=${CMAKE_CURRENT_SOURCE_DIR}/log_filter")

uc_log_add_test(uc_log_test_log_env log_env_tests.cpp LINKS parser)
target_compile_definitions(uc_log_test_log_env PRIVATE USE_UC_LOG REMOTE_FMT_USE_CATALOG=false UC_LOG_MIN_LEVEL=info)

# The macros without USE_UC_LOG: no code, no evaluation, no unused-argument warnings (the default build options carry
# the warning flags; the test checks the evaluation).
uc_log_add_test(uc_log_test_log_disabled log_disabled_tests.cpp LINKS parser)
# The headers a TU without USE_UC_LOG reads (the compiler's -H list of the same TU, with its include dirs and
# definitions): none of the formatting stack. A firmware's release variant includes uc_log.hpp the same way.
set(UC_LOG_NO_LOG_FORBIDDEN "remote_fmt/remote_fmt.hpp" "aglio/" "glaze/" "enchantum/" "mp-units/" "/fmt/")
add_test(
    NAME uc_log_no_log_includes
    COMMAND
        ${CMAKE_COMMAND} -DCXX=${CMAKE_CXX_COMPILER} -DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/log_disabled_tests.cpp
        "-DINCLUDES=$<JOIN:$<TARGET_PROPERTY:uc_log_test_log_disabled,INCLUDE_DIRECTORIES>,|>"
        "-DDEFINITIONS=$<JOIN:$<TARGET_PROPERTY:uc_log_test_log_disabled,COMPILE_DEFINITIONS>,|>"
        "-DFORBIDDEN=$<JOIN:${UC_LOG_NO_LOG_FORBIDDEN},|>" -P ${CMAKE_CURRENT_SOURCE_DIR}/no_log_includes.cmake)

# The ISR ring policies of the RTT backends, host-checkable parts only.
uc_log_add_test(uc_log_test_isr_policy isr_policy_tests.cpp LINKS parser)
# which RTT ring a write goes to, for every ring layout, policy, core and level
uc_log_add_test(uc_log_test_rtt_ring_choice rtt_ring_choice_tests.cpp LINKS parser)

# Arguments the UC_LOG macros must NOT accept (log_macro_fail.cpp; its backend stubs match log_macro_tests.cpp). Case 3
# is a reflectable struct with the aglio formatter switched off; the controls without aglio and the same struct with it
# must build, so case 3 fails for the switch and nothing else. Case 4 (shadow) builds with -Wshadow as an error, a scope
# environment and a backend that counts its losses: nothing UC_LOG_AT or RecordFrame::reportLost declares shadows. An
# argument without a formatter is named with its way out - the switch where it is off and would help (3, 7), with what a
# struct needs for it (9), else the specialization (6, 8: the switch is on already) -, and formatters of one's own are
# enough (5). A type that two formatters match is not one that has none (10). A pointer in a container is refused in the
# words for a pointer (11, 12).
uc_log_add_fail_test(
    log_macro
    log_macro_fail.cpp
    LINKS
    parser
    DEFINITIONS
    USE_UC_LOG
    REMOTE_FMT_USE_CATALOG=false
    CASES
    0,UC_LOG_USE_AGLIO=1
    control
    ACCEPT
    0,UC_LOG_USE_AGLIO=0
    control_without_aglio
    ACCEPT
    3,UC_LOG_USE_AGLIO=1
    reflected
    ACCEPT
    4,UC_LOG_USE_AGLIO=1
    shadow
    ACCEPT
    5,UC_LOG_USE_AGLIO=0
    own_formatter
    ACCEPT
    1,UC_LOG_USE_AGLIO=1
    1
    "typed pointers cannot be logged"
    2,UC_LOG_USE_AGLIO=1
    2
    "char pointers cannot be logged"
    3,UC_LOG_USE_AGLIO=0
    reflected_without_aglio
    "Reflected has no remote_fmt::formatter.*LOG_REFLECTED_STRUCTS ON.*or specialize remote_fmt::formatter<Reflected>"
    6,UC_LOG_USE_AGLIO=0
    opaque_without_aglio
    "Opaque has no remote_fmt::formatter[^\n]*: specialize remote_fmt::formatter<Opaque>"
    6,UC_LOG_USE_AGLIO=1
    opaque
    "Opaque has no remote_fmt::formatter[^\n]*: specialize remote_fmt::formatter<Opaque>"
    7,UC_LOG_USE_AGLIO=0
    element_without_aglio
    "Reflected has no remote_fmt::formatter.*LOG_REFLECTED_STRUCTS ON.*or specialize remote_fmt::formatter<Reflected>"
    8,UC_LOG_USE_AGLIO=1
    left_out
    "LeftOut has no remote_fmt::formatter[^\n]*: specialize remote_fmt::formatter<LeftOut>"
    9,UC_LOG_USE_AGLIO=0
    unnamed_without_aglio
    "::Unnamed has no remote_fmt::formatter[^\n]*LOG_REFLECTED_STRUCTS ON[^\n]*outside functions and unnamed namespaces"
    10,UC_LOG_USE_AGLIO=1
    two_formatters
    "ambiguous (partial specializations of|template instantiation for) [^\n]*formatter<"
    11,UC_LOG_USE_AGLIO=1
    char_pointer_element
    "char pointers cannot be logged"
    12,UC_LOG_USE_AGLIO=1
    pointer_element
    "typed pointers cannot be logged")
# The same arguments with the catalog, the way of every firmware: they go through Log::record then.
uc_log_add_fail_test(
    log_macro_catalog
    log_macro_fail.cpp
    LINKS
    parser
    DEFINITIONS
    USE_UC_LOG
    REMOTE_FMT_USE_CATALOG=true
    CASES
    0,UC_LOG_USE_AGLIO=0
    control
    ACCEPT
    1,UC_LOG_USE_AGLIO=1
    1
    "typed pointers cannot be logged"
    2,UC_LOG_USE_AGLIO=1
    2
    "char pointers cannot be logged"
    3,UC_LOG_USE_AGLIO=0
    reflected_without_aglio
    "Reflected has no remote_fmt::formatter.*LOG_REFLECTED_STRUCTS ON.*or specialize remote_fmt::formatter<Reflected>"
    7,UC_LOG_USE_AGLIO=0
    element_without_aglio
    "Reflected has no remote_fmt::formatter.*LOG_REFLECTED_STRUCTS ON.*or specialize remote_fmt::formatter<Reflected>")
# each of them is the only error of its build: none from inside remote_fmt behind it
foreach(
    case IN
    ITEMS log_macro_rejects_1
          log_macro_rejects_2
          log_macro_rejects_reflected_without_aglio
          log_macro_rejects_opaque_without_aglio
          log_macro_rejects_opaque
          log_macro_rejects_element_without_aglio
          log_macro_rejects_left_out
          log_macro_rejects_unnamed_without_aglio
          log_macro_rejects_char_pointer_element
          log_macro_rejects_pointer_element
          log_macro_catalog_rejects_1
          log_macro_catalog_rejects_2
          log_macro_catalog_rejects_reflected_without_aglio
          log_macro_catalog_rejects_element_without_aglio)
    set_tests_properties(${case} PROPERTIES FAIL_REGULAR_EXPRESSION "error: .*error: ")
endforeach()
# gcc says the ambiguity as an error wherever the formatter is asked for, and goes on; clang leaves it to the one place
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set_tests_properties(log_macro_rejects_two_formatters PROPERTIES FAIL_REGULAR_EXPRESSION
                                                                     "error: .*error: |has no remote_fmt::formatter")
endif()

# What a backend's LossPolicy parameter must NOT accept (loss_policy_fail.cpp).
uc_log_add_fail_test(
    loss_policy
    loss_policy_fail.cpp
    LINKS
    firmware
    CASES
    0
    control
    ACCEPT
    1
    1
    "(constraints not satisfied|template constraint failure) for .*RttComBackend"
    2
    2
    "the fastest CPU clock of the image in Hz, not 0"
    3
    3
    "too few template arguments for class template 'Counted'|wrong number of template arguments \\(0, should be at least 1\\)"
)

# Policy configurations IsrPolicy.hpp must NOT accept (isr_policy_fail.cpp).
uc_log_add_fail_test(
    isr_policy
    isr_policy_fail.cpp
    LINKS
    firmware
    CASES
    0
    control
    ACCEPT
    1
    1
    " Levels: each level once, in 0\\.\\.255"
    2
    2
    "a level cannot both have a ring \\(Levels\\) and be declared silent"
    3
    3
    "SilentLevels: each level once, in 0\\.\\.255"
    4
    4
    "PerLevel needs at least one served level")

# What RttLog's options and a fan-out's contexts must NOT accept (rtt_log_fail.cpp).
uc_log_add_fail_test(
    rtt_log
    rtt_log_fail.cpp
    LINKS
    firmware
    CASES
    0
    control
    ACCEPT
    1
    1
    "RttLog: two LossPolicies"
    2
    2
    "RttLog: an option is none of"
    3
    3
    "RttLog: give the ring sizes once"
    4
    4
    "a sink's ISR contexts are per core")

# uc_log::bootsThatLogged() (Runtime.hpp) on a tag whose backend counts no boots: a named static_assert
# (runtime_fail.cpp; panicMode() and drain() compile on every tag, the control).
uc_log_add_fail_test(
    runtime
    runtime_fail.cpp
    LINKS
    firmware
    CASES
    0
    control
    ACCEPT
    1
    backend_without_count
    "bootsThatLogged\\(\\): the tag's backend counts no boots"
    2
    no_backend
    "bootsThatLogged\\(\\): the tag's backend counts no boots")

# The stress stream's host side (src/uc_log/stress/Records.hpp and a firmware that logs it): the checker against
# synthetic streams and remote_fmt's own encoder (the command-line checker for a real run's .rttlog files is a host
# tool: uc_log_log_stress_check, host/log_stress_check.cpp).
uc_log_add_test(uc_log_test_log_stress_check stress/log_stress_check_tests.cpp LINKS printer)
target_compile_definitions(uc_log_test_log_stress_check PRIVATE REMOTE_FMT_USE_CATALOG=false REMOTE_FMT_FRAME_CHECK=0)
# the same with the frame check (REMOTE_FMT_FRAME_CHECK): checked frames through the same decoder
uc_log_add_test(uc_log_test_log_stress_check_framed stress/log_stress_check_tests.cpp LINKS printer)
target_compile_definitions(uc_log_test_log_stress_check_framed PRIVATE REMOTE_FMT_USE_CATALOG=false
                                                                       REMOTE_FMT_FRAME_CHECK=1)
# support/PieceRecords.hpp: records of the firmware's Printer in the reader tests' rings
target_compile_definitions(uc_log_test_rtt_reader PRIVATE REMOTE_FMT_USE_CATALOG=false)
target_compile_definitions(uc_log_test_probe_reader PRIVATE REMOTE_FMT_USE_CATALOG=false)
# gcc's LTO loses Printer::lowprint's bound (it copies into the staging array only when the span fits behind `staged`)
# and reports a write past it; the warning comes at link time, so it is turned off for the link too
foreach(target uc_log_test_log_stress_check uc_log_test_log_stress_check_framed uc_log_test_rtt_reader
               uc_log_test_probe_reader)
    target_compile_options(${target} PRIVATE $<$<CXX_COMPILER_ID:GNU>:-Wno-stringop-overflow>)
    target_link_options(${target} PRIVATE $<$<CXX_COMPILER_ID:GNU>:-Wno-stringop-overflow>)
endforeach()

# The config-header hook (UC_LOG_CONFIG_HEADER): uc_log.hpp reads the named header first, so a TU that includes only
# uc_log.hpp logs through the sink and clock specialised there.
uc_log_add_test(uc_log_test_config_header config_header_tests.cpp LINKS parser CASES logsThroughTheConfigHeader)
target_compile_definitions(
    uc_log_test_config_header PRIVATE USE_UC_LOG REMOTE_FMT_USE_CATALOG=false
                                      UC_LOG_CONFIG_HEADER="${CMAKE_CURRENT_SOURCE_DIR}/config_header/test_config.hpp")
# A config header that reaches uc_log.hpp must be the named #error; the control is the same TU with a clean config
# header.
uc_log_add_fail_test(
    config_header
    config_header_tests.cpp
    LINKS
    parser
    DEFINITIONS
    USE_UC_LOG
    REMOTE_FMT_USE_CATALOG=false
    UC_LOG_CONFIG_HEADER="${CMAKE_CURRENT_SOURCE_DIR}/config_header/test_config.hpp"
    CASES
    0
    control
    ACCEPT
    1,UC_LOG_CONFIG_HEADER_FAIL
    reentry
    "includes uc_log/uc_log.hpp, directly or through another header")

# The printer's model headers (host/uc_log/printer/ outside rtx/) never reach RTXUI (printer_layering_fail.cpp): a
# poisoned copy of every RTXUI header comes first on the include path, each an #error.
if(rtxui_SOURCE_DIR)
    set(layering_dir ${CMAKE_CURRENT_BINARY_DIR}/printer_layering)
    file(
        GLOB_RECURSE rtxui_headers
        RELATIVE ${rtxui_SOURCE_DIR}/include
        ${rtxui_SOURCE_DIR}/include/rtxui/*.hpp)
    foreach(header IN LISTS rtxui_headers)
        file(CONFIGURE OUTPUT ${layering_dir}/poison/${header} CONTENT
             "#error \"RTXUI reached from a printer model header: ${header}\"\n")
    endforeach()
    file(
        GLOB printer_headers CONFIGURE_DEPENDS
        RELATIVE ${PROJECT_SOURCE_DIR}/host
        ${PROJECT_SOURCE_DIR}/host/uc_log/printer/*.hpp ${PROJECT_SOURCE_DIR}/host/uc_log/printer/reader/*.hpp)
    list(TRANSFORM printer_headers REPLACE "(.+)" "#include \"\\1\"")
    list(JOIN printer_headers "\n" printer_includes)
    file(CONFIGURE OUTPUT ${layering_dir}/printer_headers.hpp CONTENT "${printer_includes}\n")
    uc_log_add_fail_test(
        printer_layering
        printer_layering_fail.cpp
        LINKS
        printer
        DEFINITIONS
        UC_LOG_PRINTER_HEADERS="${layering_dir}/printer_headers.hpp"
        CASES
        0
        model_headers
        ACCEPT
        1
        rtx_header
        "RTXUI reached from a printer model header")
    foreach(label IN ITEMS model_headers rtx_header)
        target_include_directories(printer_layering_fail_${label} BEFORE PRIVATE ${layering_dir}/poison)
        # every model header, the profile page's (its rate of samples an mp-units quantity) with them
        target_link_libraries(printer_layering_fail_${label} PRIVATE mp-units::mp-units)
    endforeach()
endif()

# A firmware target cannot include a printer header: they live under host/ (uc_log::host), and a firmware links only
# uc_log::uc_log. The control (a firmware header) must build, the printer header must be the one not found.
uc_log_add_fail_test(
    printer_include
    printer_include_fail.cpp
    LINKS
    firmware
    CASES
    0
    control
    ACCEPT
    1
    printer_header
    "uc_log/printer/ControlServer\\.hpp['\"]? file not found|uc_log/printer/ControlServer\\.hpp: No such file")

# SPDX-License-Identifier: GPL-3.0-or-later
# [limit-616] uploads of every network under the core's one upload limit (CoreRateLimiter), on 127.0.0.1 only.
# This folder comes after the plugins' own test folders (their test helpers are used here).
if(NOT MX_TEST_HOOKS OR NOT (TARGET mxcore AND TARGET mxnet_ed2k AND TARGET mxnet_gnutella AND TARGET mxnet_soulseek AND TARGET mxnet_ed3k
        AND TARGET mxnet_overlay AND TARGET mxnet_bt AND TARGET ed2k_test_support AND TARGET gnutella_test_support))
    return()
endif()
find_package(Qt6 REQUIRED COMPONENTS Core Network Test)
find_package(LibtorrentRasterbar 2.1 CONFIG REQUIRED)

set(MX_UPLIMIT_TMP ${CMAKE_BINARY_DIR}/uplimit-test-tmp)
file(MAKE_DIRECTORY ${MX_UPLIMIT_TMP})
set(MX_UPLIMIT_TMP_NATIVE ${MX_UPLIMIT_TMP})
if(WIN32 AND CMAKE_HOST_UNIX)
    set(MX_UPLIMIT_TMP_NATIVE "Z:${MX_UPLIMIT_TMP}")   # cross build, run under wine
endif()

add_executable(tst_uplimit tst_uplimit.cpp uplimit_fixture.h fx_ed2k.cpp fx_gnut.cpp fx_slsk.cpp fx_ed3k.cpp fx_ovl.cpp fx_bt.cpp
               ../slots_timeline.h ../soulseek/fake_server.h)
target_link_libraries(tst_uplimit PRIVATE mxcore mxnet_ed2k mxnet_gnutella mxnet_soulseek mxnet_ed3k mxnet_overlay mxnet_bt mxapi
                      ed2k_test_support gnutella_test_support LibtorrentRasterbar::torrent-rasterbar Qt6::Core Qt6::Network Qt6::Test)
target_include_directories(tst_uplimit PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../bt
                           ${CMAKE_CURRENT_SOURCE_DIR}/../overlay ${CMAKE_CURRENT_SOURCE_DIR}/../../src/net/overlay)
set_source_files_properties(fx_ovl.cpp PROPERTIES COMPILE_DEFINITIONS MX_TEST_TMP="${MX_UPLIMIT_TMP_NATIVE}")
# [limit-617] r4 libtorrent's own counters of each peer (Worker::peerBytesForTests()) exist in dev builds only
target_compile_definitions(tst_uplimit PRIVATE MX_TEST_HOOKS=1)
# [limit-617] r4 two entries of one program (tst_uplimit.cpp init()): uplimit, the rows that judge the shares of uploads
# of several networks; uplimit_rules, the limiter's and the slots' rules (every row not listed as a judge row, new ones
# too). TIMEOUT: 1.5 times what macOS needs (Linux times 1.7). Measured on Linux at ctest -j2, the two side by side:
# uplimit 611 and 582 s (with MX_REV_LIMIT=1 726 s), uplimit_rules 564 and 544 s (with MX_REV_LIMIT=1 1158 s).
# Rows added to an entry: its TIMEOUT again from its new Linux time, and its seconds in tools/mac/test-parts.txt.
# [upwin-617] r2 uplimit_rules has revUpwinLateAskThenDone, revUpwinReaskKeepsSlot and ed2kHonestPaddedEnd too (six rows,
# both states of the system): 824 s on Linux, macOS about 1470 s
# [i69b-618] uplimit has i69Shapes, ed2kLineBooksClient and spareRules too (about 125 s more: 723 s on Linux at ctest -j4
# beside the other upload entries, macOS about 1220 s), TIMEOUT 1.5 times that. r2 lateTurns, lateStall, ed2kBusyLoop and two
# spareRules rows: 963 to 1046 s on Linux the same way, macOS about 1770 s
add_test(NAME uplimit COMMAND tst_uplimit -maxwarnings 0)
set_tests_properties(uplimit PROPERTIES TIMEOUT 2650 ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MX_UPLIMIT_PART=judge")
add_test(NAME uplimit_rules COMMAND tst_uplimit -maxwarnings 0)
set_tests_properties(uplimit_rules PROPERTIES TIMEOUT 2200 ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MX_UPLIMIT_PART=rules")
# [flakes-618] r3 uplimit_limiter: the long rows of the limiter alone (tst_uplimit.cpp init(), limiterRows: the quiet slice
# and the reviewer's revFlakes rows, 31 rows timed by the clock, no sockets, no libtorrent), out of uplimit_rules, which
# had grown to about 1340 s on Linux (macOS about 2400 s). 530 s on Linux, alone or beside others (they wait on the
# clock, not on the processor): macOS about 880 s (Linux times 1.66, tools/mac/test-parts.py add), TIMEOUT 1.5 times that.
# They may run beside any other entry, an upload one too: no traffic of their own. Measured at ctest -j4 beside the
# other upload entries: uplimit_limiter 530 s, uplimit_rules 814 s (macOS about 1470 s again, its TIMEOUT stays)
add_test(NAME uplimit_limiter COMMAND tst_uplimit -maxwarnings 0)
set_tests_properties(uplimit_limiter PROPERTIES TIMEOUT 1320 ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MX_UPLIMIT_PART=limiter")
# [i69b-618] r2 uplimit_limiter2: the review's rows of the spare tokens (revI69Spare, 30 rows by the clock alone, 10 or 16 s
# each), out of uplimit_limiter (macOS part 2 is full). 390 s on Linux at ctest -j4 beside the other upload entries, macOS
# about 650 s, TIMEOUT 1.5 times that. [i69b-618] r3 with the review's revI69LateAlways rows (8 rows of 15 s): 542 s on
# Linux beside the other upload entries, macOS about 900 s (Linux times 1.66), TIMEOUT 1.5 times that. r4 the review's
# revI69Cap rows run on the limiter's test clock (CoreRateLimiter::setTestClockNs()): under a second in all (by the real
# clock, MX_REVCAP_REAL=1, about 130 s)
add_test(NAME uplimit_limiter2 COMMAND tst_uplimit -maxwarnings 0)
set_tests_properties(uplimit_limiter2 PROPERTIES TIMEOUT 1350 ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MX_UPLIMIT_PART=limiter2")
# [ed2kslots-617] the rows of the slot rules of issue 69 (the stall rule and the slow rule) are two more entries:
# uplimit_slots (seven long rows, 941 s on Linux) and uplimit_slots2 (the others, 968 s); measured in one run of both
# after each other on a loaded computer, 1909 s. TIMEOUT: 1.5 times what macOS needs (Linux times 1.7). [upwin-617]
# uplimit_slots has ed2kHonestSmallParts too (two rows of 150 s each, the time of the clock on every system): 1262 s
# on Linux, macOS about 1900 s; uplimit_slots2 ed2kSlowDiskNoStall and ed2kSlowAsksOften (four rows): 1066 s on Linux,
# macOS about 1800 s. [stall-618] the rows with the uploader's figure as on Windows (stallRule and slowRelease: five rows
# in uplimit_slots, 1488 s on Linux at ctest -j4, macOS about 2250 s; slowHonestKept: two in uplimit_slots2, 1143 s,
# macOS about 1930 s; [stall-618] r2 gnutSecondFileKeepsSlot, 62 s more: macOS about 2040 s)
add_test(NAME uplimit_slots COMMAND tst_uplimit -maxwarnings 0)
set_tests_properties(uplimit_slots PROPERTIES TIMEOUT 3400 ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MX_UPLIMIT_PART=slots")
add_test(NAME uplimit_slots2 COMMAND tst_uplimit -maxwarnings 0)
set_tests_properties(uplimit_slots2 PROPERTIES TIMEOUT 3100 ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MX_UPLIMIT_PART=slots2")
# [mac-617] uplimit_again: ed2kHonestPaddedEnd("the system tells") three times more, on macOS only (each about 90 s,
# at most 210; elsewhere it runs nothing). Alone (RUN_SERIAL): beside another upload entry its rates are not its own
add_test(NAME uplimit_again COMMAND tst_uplimit -maxwarnings 0 ed2kHonestPaddedEnd)
set_tests_properties(uplimit_again PROPERTIES TIMEOUT 900 RUN_SERIAL TRUE ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MX_UPLIMIT_PART=again")

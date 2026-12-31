# SPDX-License-Identifier: GPL-3.0-or-later
# tests/bt: offline, deterministic tests of mxnet_bt (two sessions on 127.0.0.1, DHT/LSD off).
# Owner: bt task. Also builds bt_probe (live network proof; not a ctest).
find_package(Qt6 REQUIRED COMPONENTS Core Network Test)
find_package(LibtorrentRasterbar 2.1 CONFIG REQUIRED)

foreach(t transfer inject restart pacing library trackers autotrackers rename parent dht seed drop frag_origin record partfile written map readd webtorrent listturns cmdorder onepass)   # [onepass-618] onepass; [maps-1] map; [readd-617] readd; [wt-617] webtorrent; [iss-12] rename; [i77-618] listturns; [i77c-618] cmdorder
    if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tst_bt_${t}.cpp)
        add_executable(tst_bt_${t} tst_bt_${t}.cpp bt_test_util.h)
        target_link_libraries(tst_bt_${t} PRIVATE mxnet_bt mxapi Qt6::Core Qt6::Network Qt6::Test
            LibtorrentRasterbar::torrent-rasterbar)
        target_include_directories(tst_bt_${t} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        add_test(NAME bt_${t} COMMAND tst_bt_${t})
        set_tests_properties(bt_${t} PROPERTIES TIMEOUT 300
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
    endif()
endforeach()
if(TARGET tst_bt_onepass)   # [onepass-618] the pieces a library's read gives (mx::hash::MultiHasher, btAutoPieceLength)
    target_link_libraries(tst_bt_onepass PRIVATE mxhash)
endif()
if(TEST bt_seed)   # [seed-611] 1,000 torrents in one function: measured 200 s on a quiet machine, near 300 s beside other builds
    set_tests_properties(bt_seed PROPERTIES TIMEOUT 2400)
    set_property(TEST bt_seed APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=900000")
endif()
if(TEST bt_frag_origin)   # its files on the build's disk: change times count only on file systems that keep them (/tmp may be a tmpfs)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/tmp)
    set_property(TEST bt_frag_origin APPEND PROPERTY ENVIRONMENT "TMPDIR=${CMAKE_BINARY_DIR}/tmp")
endif()
if(TARGET tst_bt_drop AND TARGET mxcore)   # [frag-611] partialNameTaken scans the library
    target_link_libraries(tst_bt_drop PRIVATE mxcore)
    target_compile_definitions(tst_bt_drop PRIVATE MX_HAVE_CORE=1)
endif()
# [pub-618] issue 78: a library seed of a 1 GiB file leaves next to nothing in the disk cache. Linux only (mincore), and
# review 6: it writes a gigabyte, so it runs only with MX_REV_LIMIT set, as the long uplimit rows (else it skips)
if(TEST bt_library AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_test(NAME bt_library_cache COMMAND tst_bt_library librarySeedLeavesNoDiskCache)
    set_tests_properties(bt_library_cache PROPERTIES TIMEOUT 900
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen;MX_BT_CACHE_ROW=1;QTEST_FUNCTION_TIMEOUT=840000")
endif()
if(TEST bt_library)   # [btaway-618] round 8: 265 s alone, timed out at 300 beside another suite
    set_tests_properties(bt_library PROPERTIES TIMEOUT 600)
endif()
if(TARGET tst_bt_library AND TARGET mxcore)   # [seedkeep-617] the library tells the files away below a shared folder
    target_link_libraries(tst_bt_library PRIVATE mxcore)
    target_compile_definitions(tst_bt_library PRIVATE MX_HAVE_CORE=1)
endif()
if(TEST bt_drop)   # [frag-611] 26 functions, many with a kill and a restart: about 5 minutes here, beyond the 300 s of the others
    set_tests_properties(bt_drop PROPERTIES TIMEOUT 2700)   # [btaway-618] round 8: about 27 to 30 minutes at -j2 now
endif()
if(TARGET tst_bt_drop AND MX_TEST_HOOKS)   # [btaway-618] r8b review: the proof's seams (MX_TEST_PROOF_*; else those rows skip)
    target_compile_definitions(tst_bt_drop PRIVATE MX_TEST_HOOKS=1)
endif()
if(TARGET tst_bt_readd AND MX_TEST_HOOKS)   # [readd-617] its first row uses BtPlugin::setLateRemovalsForTests (dev builds)
    target_compile_definitions(tst_bt_readd PRIVATE MX_TEST_HOOKS=1)
endif()
if(TARGET tst_bt_listturns AND MX_TEST_HOOKS)   # [i77-618] BtPlugin::setSlowPathsForTests (dev builds; else it skips)
    target_compile_definitions(tst_bt_listturns PRIVATE MX_TEST_HOOKS=1)
endif()
if(TARGET tst_bt_cmdorder)
    set_tests_properties(bt_cmdorder PROPERTIES TIMEOUT 1200)   # [btfix11-618] many rows now: over 300 s under a full ctest
endif()
if(TARGET tst_bt_cmdorder AND MX_TEST_HOOKS)   # [i77c-618] BtPlugin::knownForTests (dev builds; else it skips)
    target_compile_definitions(tst_bt_cmdorder PRIVATE MX_TEST_HOOKS=1)
endif()
if(TEST bt_readd)   # [readd-617] r5: 62 functions, many with a kill and a restart: 141 s here, beyond the 300 s of the others when loaded
    set_tests_properties(bt_readd PROPERTIES TIMEOUT 900)
endif()
if(TEST bt_webtorrent)   # [wt-617] 22 functions, 11 with WebRTC peers: about 310 s here
    set_tests_properties(bt_webtorrent PROPERTIES TIMEOUT 900)
    set_property(TEST bt_webtorrent APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=600000")
    target_sources(tst_bt_webtorrent PRIVATE ws_tracker.h)
    target_include_directories(tst_bt_webtorrent PRIVATE ${CMAKE_SOURCE_DIR}/tests/i2p)   # [wt-617 r2] its fake SAM bridge
endif()
if(TEST bt_restart)
    set_tests_properties(bt_restart PROPERTIES TIMEOUT 900)   # [i2p-2] at least 3 times what it needs on a slow machine (measured here under a full ctest: 55 s)
endif()

# [bw-1] libtorrent inside the core's shared budget (CoreRateLimiter: needs mxcore)
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tst_bt_limits.cpp AND TARGET mxcore)
    add_executable(tst_bt_limits tst_bt_limits.cpp bt_test_util.h)
    target_link_libraries(tst_bt_limits PRIVATE mxnet_bt mxcore mxapi Qt6::Core Qt6::Network Qt6::Test
        LibtorrentRasterbar::torrent-rasterbar)
    target_include_directories(tst_bt_limits PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    if(TARGET mxnet_http)   # [bw-2] BitTorrent + HTTP through one budget
        target_link_libraries(tst_bt_limits PRIVATE mxnet_http)
        target_compile_definitions(tst_bt_limits PRIVATE MX_HAVE_HTTP=1)
    endif()
    if(MX_TEST_HOOKS)   # [limit-617] r4 the stop's hold, the hung worker, libtorrent's counters (bt_plugin_impl.h)
        target_compile_definitions(tst_bt_limits PRIVATE MX_TEST_HOOKS=1)
    endif()
    add_test(NAME bt_limits COMMAND tst_bt_limits)
    set_tests_properties(bt_limits PROPERTIES TIMEOUT 1200 ENVIRONMENT "QT_QPA_PLATFORM=offscreen")   # [i2p-2] at least 3 times what it needs on a slow machine (measured here under a full ctest: 75 s)
endif()

# [net-611] G4 a folder switched off for BitTorrent (a slow seed through the core's limiter: needs mxcore)
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tst_bt_folder_off.cpp AND TARGET mxcore)
    add_executable(tst_bt_folder_off tst_bt_folder_off.cpp bt_test_util.h)
    target_link_libraries(tst_bt_folder_off PRIVATE mxnet_bt mxcore mxapi Qt6::Core Qt6::Network Qt6::Test
        LibtorrentRasterbar::torrent-rasterbar)
    target_include_directories(tst_bt_folder_off PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME bt_folder_off COMMAND tst_bt_folder_off)
    set_tests_properties(bt_folder_off PROPERTIES TIMEOUT 600 ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/bt_probe.cpp)
    add_executable(bt_probe bt_probe.cpp)
    target_link_libraries(bt_probe PRIVATE mxnet_bt mxapi Qt6::Core Qt6::Network)
endif()
if(TARGET tst_bt_parent AND TARGET mxnet_web)   # [rev2] a row reads a magnet link as mx::web::resultLink() keeps it
    target_link_libraries(tst_bt_parent PRIVATE mxnet_web)
endif()

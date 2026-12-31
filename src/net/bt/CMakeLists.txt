# SPDX-License-Identifier: GPL-3.0-or-later
# mxnet_bt: BitTorrent network plugin on libtorrent-rasterbar 2.1. Owner: bt task.
# Public header: bt_plugin.h (mx::createBitTorrentPlugin). Everything else is private.
find_package(Qt6 REQUIRED COMPONENTS Core Network)
find_package(LibtorrentRasterbar 2.1 CONFIG REQUIRED)

add_library(mxnet_bt STATIC
    bt_plugin.h
    bt_plugin_impl.h
    bt_plugin.cpp
    bt_common.h
    bt_common.cpp
    bt_worker.h
    bt_trackers.cpp
    bt_tracker_state.h   # [small-611]
    bt_worker.cpp
    bt_pacing.h
    bt_up_memory.h
    bt_pacing.cpp
    bt_i2p.h
    bt_i2p.cpp
    bt_rename.h
    bt_rename.cpp
    bt_norow.cpp   # [seed-611]
    bt_guard.cpp   # [ghost-618] issue 73: no file data without a row in Transfers
    bt_drop.cpp   # [frag-611]
    bt_probe.cpp   # [parent-files]
    bt_map.h
    bt_map.cpp   # [maps-1]
    bt_file_pass.cpp   # [onepass-618]
)
target_include_directories(mxnet_bt PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
if(MX_TEST_HOOKS)   # [readd-617] BtPlugin::setLateRemovalsForTests does something only in dev builds
    target_compile_definitions(mxnet_bt PRIVATE MX_TEST_HOOKS=1)
endif()
target_link_libraries(mxnet_bt
    PUBLIC mxapi Qt6::Core Qt6::Network
    PRIVATE LibtorrentRasterbar::torrent-rasterbar)
if(MX_TEST_HOOKS)   # [limit-617] r4 the counters of tests/uplimit and tests/bt/tst_bt_limits (Worker::peerBytesForTests() ...), dev builds only
    target_compile_definitions(mxnet_bt PRIVATE MX_TEST_HOOKS=1)
endif()

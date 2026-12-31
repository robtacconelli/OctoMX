# SPDX-License-Identifier: GPL-3.0-or-later
# [upd-618] The update path: profiles made by one version's engine (the maker, built from the 6.17 sources) and started by
# another's (the checker, built from the 6.18 sources). The same source builds in both trees. NOT in the default ctest
# list and not in the default build (it needs a second source tree): tools/dev/run-update-path.sh <6.17 build> <6.18 build>
# builds the target in both and runs every scenario (one line each). By hand: ninja -C <build> tst_update_path.
if(NOT TARGET mxnet_bt)
    return()
endif()
find_package(LibtorrentRasterbar 2.1 CONFIG REQUIRED)   # the test makes the swarm's .torrent files
add_executable(tst_update_path EXCLUDE_FROM_ALL tst_update_path.cpp
    ${CMAKE_SOURCE_DIR}/tests/engine/engine_fakes.h ${CMAKE_SOURCE_DIR}/tests/engine/engine_env.h
    ${CMAKE_SOURCE_DIR}/tests/engine/bt_node.h ${CMAKE_SOURCE_DIR}/tests/core/fake_plugin.h)
target_link_libraries(tst_update_path PRIVATE mxcore mxnet_bt Qt6::Test LibtorrentRasterbar::torrent-rasterbar)
target_include_directories(tst_update_path PRIVATE ${CMAKE_SOURCE_DIR}/tests/engine ${CMAKE_SOURCE_DIR}/tests/core)

# SPDX-License-Identifier: GPL-3.0-or-later
# Tests of the web search plugin (offline) + the live probe tool. Owner: web task.
add_executable(tst_web tst_web.cpp)
target_link_libraries(tst_web PRIVATE mxnet_web Qt6::Test Qt6::Network)
target_compile_definitions(tst_web PRIVATE MX_WEB_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data")
add_test(NAME web COMMAND tst_web)

add_executable(web_probe web_probe.cpp)
target_link_libraries(web_probe PRIVATE mxnet_web Qt6::Network)

# [maps-1] the map of the Networks page
add_executable(tst_web_map tst_web_map.cpp)
target_link_libraries(tst_web_map PRIVATE mxnet_web Qt6::Test Qt6::Network)
add_test(NAME web_map COMMAND tst_web_map)
set_tests_properties(web_map PROPERTIES TIMEOUT 300)   # [maps-3] a limit with plain ctest too (it takes about 4 s)

# [maps-3] Remove (it deletes a file of the user) and Try Now of the Web tab
add_executable(tst_web_actions tst_web_actions.cpp)
target_link_libraries(tst_web_actions PRIVATE mxnet_web Qt6::Test Qt6::Network)
# [maps-618] an https server of the test (a redirect from https to http is refused): with OpenSSL where there is one
find_package(OpenSSL QUIET)
if(OpenSSL_FOUND)
    target_link_libraries(tst_web_actions PRIVATE OpenSSL::SSL OpenSSL::Crypto)
    target_compile_definitions(tst_web_actions PRIVATE MX_TEST_TLS=1)
endif()
add_test(NAME web_actions COMMAND tst_web_actions)

# [rev2] second review: the links of results read as libtorrent reads them (W2)
add_executable(tst_rev2_web tst_rev2_web.cpp)
target_link_libraries(tst_rev2_web PRIVATE mxnet_web Qt6::Test Qt6::Network)
add_test(NAME web_rev2 COMMAND tst_rev2_web)

# [localidx-618] an index of the user's files that asks only this computer or its network waits for the user's yes
add_executable(tst_web_local tst_web_local.cpp)
target_link_libraries(tst_web_local PRIVATE mxnet_web Qt6::Test Qt6::Network)
add_test(NAME web_local COMMAND tst_web_local)

# SPDX-License-Identifier: GPL-3.0-or-later
# [iss-10] issues #36 (Transfers buttons to add a torrent or a link), #41 (the Network column is never empty), and no
# user text in clear in a problem report (every log line of the source tree)
mx_ui_test(tst_iss10)
mx_ui_test(tst_log_privacy)
if(TARGET tst_log_privacy)
    set(MX_LOG_SRC ${CMAKE_SOURCE_DIR})
    if(WIN32 AND CMAKE_HOST_UNIX)
        set(MX_LOG_SRC "Z:${CMAKE_SOURCE_DIR}")   # cross build, run under wine
    endif()
    target_compile_definitions(tst_log_privacy PRIVATE MX_SOURCE_DIR="${MX_LOG_SRC}")
endif()
# [iss-10] no log mark reaches a window, the API, the settings file (a real core)
mx_ui_test(tst_shown_text)
if(TARGET tst_shown_text)
    target_link_libraries(tst_shown_text PRIVATE mxcore Qt6::Network)
    target_include_directories(tst_shown_text PRIVATE ${CMAKE_SOURCE_DIR}/tests/engine ${CMAKE_SOURCE_DIR}/tests/core)
    target_sources(tst_shown_text PRIVATE ${CMAKE_SOURCE_DIR}/tests/engine/engine_fakes.h ${CMAKE_SOURCE_DIR}/tests/core/fake_plugin.h)
endif()

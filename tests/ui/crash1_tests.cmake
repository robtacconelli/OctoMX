# SPDX-License-Identifier: GPL-3.0-or-later
# [crash-1] the crash file of programs that really crash, and the problem report without personal data
mx_ui_test(tst_problem_report)
add_executable(crash_victim crash_victim.cpp)
target_link_libraries(crash_victim PRIVATE mxapi Qt6::Core ${CMAKE_DL_LIBS})
add_executable(tst_crash tst_crash.cpp)
target_link_libraries(tst_crash PRIVATE mxapi Qt6::Test)
target_compile_definitions(tst_crash PRIVATE MX_CRASH_VICTIM="$<TARGET_FILE:crash_victim>")
add_dependencies(tst_crash crash_victim)
if(TARGET octomx)
    target_compile_definitions(tst_crash PRIVATE MX_OCTOMX_EXE="$<TARGET_FILE:octomx>")
    add_dependencies(tst_crash octomx)
endif()
add_test(NAME ui_tst_crash COMMAND tst_crash)
set_tests_properties(ui_tst_crash PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;LC_ALL=C.UTF-8;MX_PORT_MAPPING=0;MX_OS_ROOT=${CMAKE_BINARY_DIR}/os-root"
    TIMEOUT 300)

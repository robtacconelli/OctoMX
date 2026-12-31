# SPDX-License-Identifier: GPL-3.0-or-later
# [logo-1] the OctoMX application icon at every size, the window and tray icons
mx_ui_test(tst_logo)
# [xmas-618] the pictures of --export-icons stay plain in the season: the row runs the program
if(TARGET octomx)
    target_compile_definitions(tst_logo PRIVATE MX_OCTOMX_EXE="$<TARGET_FILE:octomx>")
    add_dependencies(tst_logo octomx)
endif()
if(MX_TEST_HOOKS)
    target_compile_definitions(tst_logo PRIVATE MX_LOGO_TEST_HOOKS)
endif()

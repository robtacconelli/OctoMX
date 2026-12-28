# SPDX-License-Identifier: GPL-3.0-or-later
# ui-b tests (included from tests/ui/CMakeLists.txt; uses its mx_ui_test()).
mx_ui_test(tst_uib_shared)
mx_ui_test(tst_shared_unshared)   # [unshared-617] issue 76: greyed rows, Share Again, Show
mx_ui_test(tst_uib_chat)
mx_ui_test(tst_uib_windows)
mx_ui_test(tst_uib_bandwidth)

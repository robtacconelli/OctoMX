# SPDX-License-Identifier: GPL-3.0-or-later
# [iss-10] mxcli prints what the windows show (the state of every network, the transfers): never a log mark
# (« », mx/log_text.h). A profile with the network adapter "Quorvan Adapter", which no computer has: every
# network stays off (nothing goes online) and says why, naming the adapter; the output names it plainly.
#   cmake -DMXCLI=<mxcli> -DDIR=<empty dir> -P mxcli_marks.cmake
file(REMOVE_RECURSE "${DIR}")
file(MAKE_DIRECTORY "${DIR}/profile")
file(WRITE "${DIR}/profile/settings.json" "{\n    \"connection/bindInterface\": \"Quorvan Adapter\",\n    \"i2p/enabled\": true\n}\n")
execute_process(COMMAND "${MXCLI}" --profile "${DIR}/profile" status --wait 4
                OUTPUT_VARIABLE out ERROR_VARIABLE err RESULT_VARIABLE rc TIMEOUT 100)
message("${out}")
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "mxcli status: ${rc}\n${err}")
endif()
string(FIND "${out}" "Quorvan Adapter" named)
if(named EQUAL -1)
    message(FATAL_ERROR "the networks do not say which adapter they wait for")
endif()
foreach(mark "«" "»")
    string(FIND "${out}" "${mark}" at)
    if(NOT at EQUAL -1)
        message(FATAL_ERROR "a log mark in what mxcli prints")
    endif()
endforeach()
file(REMOVE_RECURSE "${DIR}")

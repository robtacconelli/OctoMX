# SPDX-License-Identifier: GPL-3.0-or-later
# mxhash: MD4/eD2k/AICH/SHA/Tiger-tree/BT piece hashing + magnet/ed2k links. Qt Core only.
add_library(mxhash STATIC
    mxhash/hasher.h
    mxhash/ed2k.h
    mxhash/aich.h
    mxhash/tiger_tree.h
    mxhash/bt_pieces.h
    mxhash/multi_hasher.h
    mxhash/encoding.h
    mxhash/links.h
    md4.cpp
    tiger.cpp
    ed2k.cpp
    aich.cpp
    tiger_tree.cpp
    bt_pieces.cpp
    multi_hasher.cpp
    encoding.cpp
    links.cpp
    mxhash/blake3.h
    blake3.cpp
    blake3/blake3.c
    blake3/blake3_dispatch.c
    blake3/blake3_portable.c
)
# [ed3k-1] BLAKE3: the portable C code only, the same on every platform
target_compile_definitions(mxhash PRIVATE BLAKE3_NO_SSE2 BLAKE3_NO_SSE41 BLAKE3_NO_AVX2 BLAKE3_NO_AVX512
                                          BLAKE3_USE_NEON=0)
target_include_directories(mxhash PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(mxhash PUBLIC mxapi Qt6::Core)

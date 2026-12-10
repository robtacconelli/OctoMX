// SPDX-License-Identifier: GPL-3.0-or-later
// The draft this module is built against, in one place. When the draft changes, read its history from
// this commit on, change the code, run tests/ed3k with the new vectors and move the values here.
#pragma once

namespace mx::ed3k::version {
// https://github.com/ed3k-protocol/ed3k-spec
inline constexpr char specCommit[] = "6609a35e2637ce11ed8d4b198c8901e4479510a8";   // 2026-12-10
inline constexpr char draft[] = "0.2";
inline constexpr int  wire = 1;
inline constexpr char alpn[] = "ed3k/1";                                // Protocol.md 4.1
inline constexpr unsigned char magic[4] = {0x65, 0x33, 0x6B, 0x01};     // Protocol.md 4.3
} // namespace mx::ed3k::version

// SPDX-License-Identifier: GPL-3.0-or-later
// ed3k: reading zstd data (RFC 8878) in the profile of Protocol.md 5.3: exactly one frame without its
// magic number, a window of at most 1 MiB, no dictionary. Written for this profile: small outputs, every
// read and copy checked. This client never sends compressed data.
#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QByteArrayView>

namespace mx::ed3k {

// false for anything that is not one valid frame, or when the output would be longer than maxOut
bool zstdDecode(QByteArrayView in, qint64 maxOut, QByteArray *out);
// the Dictionary_ID of a frame header; 0 = none (or an ID of 0), -1 = no header
qint64 zstdDictionaryId(QByteArrayView in);

} // namespace mx::ed3k

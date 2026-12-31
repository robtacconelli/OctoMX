// SPDX-License-Identifier: GPL-3.0-or-later
// [onepass-618] ed3k's values of a file in one pass (docs/designs/one-pass-hashing.md): the BLAKE3 chaining value of
// every 256 KiB block (Blake3::subtreeCv(block, offset / 1024), as ed3k's ShareIndex makes them) and the root, the
// BLAKE3 of the whole file. Above one block the root comes from the values, merged up the left-balanced tree as
// ed3k::HashTree does (mxhash does not link ed3k): one pass over the data, not two. Data of any length per update();
// at most one block is held (only when a call ends inside a block, or for the first block until more data comes).
#pragma once

#include <QtCore/QByteArray>

namespace mx::hash {

class Ed3kBlockHasher {
public:
    static constexpr qint64 kBlock = 256 * 1024;
    Ed3kBlockHasher() = default;
    void update(const char *data, qint64 len);
    void finish();                                  // call once, then values() and root()
    void reset();
    // above 256 KiB: 32 bytes per block, the last block shorter; else empty
    QByteArray values() const { return m_values; }
    QByteArray root() const { return m_root; }      // 32 bytes (a file of 0 bytes: the BLAKE3 of nothing)
    // the root of the tree over these values (two and more): what ed3k::HashTree(values).root() gives
    static QByteArray rootOf(const QByteArray &values);
private:
    void flush();
    QByteArray m_buf;                               // the block begun and not hashed yet (m_fill bytes)
    qint64 m_fill = 0;
    qint64 m_at = 0;                                // bytes of the file in m_values
    QByteArray m_values, m_root;
    bool m_finished = false;
};

} // namespace mx::hash

// SPDX-License-Identifier: GPL-3.0-or-later
#include "mxhash/ed3k_blocks.h"

#include "mxhash/blake3.h"

#include <cstring>

namespace mx::hash {

void Ed3kBlockHasher::reset()
{
    m_buf.clear();
    m_fill = 0;
    m_at = 0;
    m_values.clear();
    m_root.clear();
    m_finished = false;
}

void Ed3kBlockHasher::flush()
{
    m_values += Blake3::subtreeCv(QByteArrayView(m_buf.constData(), m_fill), quint64(m_at / 1024));
    m_at += m_fill;
    m_fill = 0;
}

void Ed3kBlockHasher::update(const char *data, qint64 len)
{
    if (m_finished) return;
    while (len > 0) {
        if (m_fill == kBlock) flush();              // more data comes: the full block held is not the whole file
        // whole blocks straight from the caller's data, without a copy; the first block only when more data follows
        // in this call (a file of exactly one block has the BLAKE3 of the block as its root, not this value)
        if (m_fill == 0 && len >= kBlock && (m_at > 0 || len > kBlock)) {
            m_values += Blake3::subtreeCv(QByteArrayView(data, kBlock), quint64(m_at / 1024));
            m_at += kBlock;
            data += kBlock;
            len -= kBlock;
            continue;
        }
        if (m_buf.size() < kBlock) m_buf.resize(kBlock);
        const qint64 take = qMin(len, kBlock - m_fill);
        std::memcpy(m_buf.data() + m_fill, data, size_t(take));
        m_fill += take;
        data += take;
        len -= take;
    }
}

void Ed3kBlockHasher::finish()
{
    if (m_finished) return;
    m_finished = true;
    if (m_at == 0) {                                // one block at most: the BLAKE3 of the data, no values
        m_root = Blake3::hash(QByteArrayView(m_buf.constData(), m_fill));
        m_values.clear();
    } else {
        if (m_fill > 0) flush();
        m_root = rootOf(m_values);
    }
    m_buf = QByteArray();
    m_fill = 0;
}

QByteArray Ed3kBlockHasher::rootOf(const QByteArray &values)
{
    if (values.size() < 64 || values.size() % 32) return {};
    // as ed3k::HashTree: pairs merged level by level, an odd last node goes up as it is, the two nodes below the root
    // merged with the root flag
    QByteArray l = values;
    while (l.size() > 64) {
        QByteArray up;
        up.reserve(l.size() / 2 + 32);
        for (qsizetype i = 0; i < l.size(); i += 64) {
            const QByteArrayView a = QByteArrayView(l).sliced(i, 32);
            if (i + 64 <= l.size()) up += Blake3::parentCv(a, QByteArrayView(l).sliced(i + 32, 32));
            else up += a;
        }
        l = up;
    }
    return Blake3::parentRoot(QByteArrayView(l).first(32), QByteArrayView(l).last(32));
}

} // namespace mx::hash

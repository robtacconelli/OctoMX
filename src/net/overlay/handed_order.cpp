// SPDX-License-Identifier: GPL-3.0-or-later
#include "handed_order.h"

namespace mx::ovl {

void HandedOrder::hand(quint64 serial, qint64 bytes)
{
    if (bytes <= 0) return;
    m_handed += bytes;
    m_handedNow += bytes;
    m_held += bytes;
    if (!m_order.empty() && m_order.back().serial == serial) m_order.back().bytes += bytes;
    else m_order.push_back({serial, bytes});
}

void HandedOrder::drop(qint64 bytes)
{
    while (bytes > 0 && !m_order.empty()) {
        Run &r = m_order.front();
        const qint64 n = qMin(bytes, r.bytes);
        r.bytes -= n;
        bytes -= n;
        m_held -= n;
        if (r.bytes == 0) m_order.pop_front();
    }
}

QHash<quint64, qint64> HandedOrder::sample(qint64 backlog, qint64 delivered)
{
    QHash<quint64, qint64> lost;
    qint64 took = 0;
    const qint64 at = backlog >= 0 ? m_handed - backlog : -1;
    // [upspeed-618] r3 librats' bytes for one handed: 1 at first, then more and more as measured (kUnitsPrior counts as
    // so many bytes that went 1 for 1); within 0.5 and 2
    const double prior = double(kUnitsPrior);
    const double perHanded = m_sumAt > -prior / 2 ? qBound(0.5, (m_sumWire + prior) / (m_sumAt + prior), 2.0) : 1.0;
    if (delivered > 0) {
        if (m_delivered >= 0 && delivered < m_delivered) {   // the path started again: what waited went with the old one
            for (const Run &r : m_order)
                if (r.serial) lost[r.serial] += r.bytes;
            m_order.clear();
            m_held = 0;
        } else if (m_delivered >= 0) {
            const qint64 wire = delivered - m_delivered;
            took = qint64(double(wire) / perHanded);
            if (at >= 0 && m_atLast >= 0) {
                m_sumWire += double(wire);
                m_sumAt += double(at - m_atLast);
            }
        }
        m_delivered = delivered;
    } else {
        const qint64 a = m_handed - qMax<qint64>(0, backlog);
        took = qMax<qint64>(0, a - m_at);
        m_at = qMax(m_at, a);
    }
    m_atLast = at;
    drop(took);
    // [upspeed-618] r3 never more than the backlog holds, with room for what librats' figures may not count yet (its
    // backlog is of the wire too: a few bytes in a hundred more than handed, room as well)
    if (backlog >= 0) drop(m_held - (backlog + kSlackBytes + m_handedNow + m_handedBefore));
    // nothing outstanding: librats samples its link about once a second, so a backlog of 0 right after a burst may be
    // from before it: only after two samples with nothing handed. Nothing known: all of it is taken
    m_quiet = m_handedNow == 0 ? m_quiet + 1 : 0;
    m_handedBefore = m_handedNow;
    m_handedNow = 0;
    if ((backlog == 0 && m_quiet >= 2) || (backlog < 0 && delivered <= 0)) {
        m_order.clear();
        m_held = 0;
    }
    return lost;
}

QHash<quint64, qint64> HandedOrder::waits() const
{
    QHash<quint64, qint64> w;
    for (const Run &r : m_order)
        if (r.serial) w[r.serial] += r.bytes;
    return w;
}

} // namespace mx::ovl

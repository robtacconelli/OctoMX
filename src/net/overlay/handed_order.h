// SPDX-License-Identifier: GPL-3.0-or-later
// [upspeed-618] r2 the Speed column of the OctoMX network's uploads: whose bytes a link still holds (HandedOrder)
#pragma once

#include <QtCore/QHash>
#include <QtCore/QtGlobal>

#include <deque>

namespace mx::ovl {

// [upspeed-618] r2 whose bytes a link to one node still holds, in the order they were handed to it (librats sends a
// link's messages in order): the uploads' data frames (by their serial) and the rest (serial 0: control messages, chat,
// a list the node browses), so that what the link took is taken off the right ones (the Speed column of each upload,
// OverlayPlugin::sampleShownRates()). What it took since the last sample: what it acknowledged (librats' count, all its
// traffic: the headers of librats' messages are not handed by us, a few bytes a message), else how far all handed less
// its backlog went. Nothing known (no backlog, no count), or nothing outstanding (a backlog of 0 two samples after the
// last bytes handed: librats' figures are up to a second old): all of it is taken. The count going back is a path that
// started again: what waited went with the old one (sample() returns it by upload: its count less that)
// [upspeed-618] r3 librats' count is of the link's wire: on TCP the system's acknowledged bytes (tcpi_bytes_acked), on
// UDP the bytes of its acknowledged packets: with librats' framing (a 4 B header a message), the encryption's tag (16 B
// a block), its own pings and handshake, none of them handed by us. Taken as it is, a link that is always busy (never
// quiet with nothing outstanding) drifted without end: more counted than handed led the figure, less let the order
// grow. So the count is turned into bytes handed by how the two went together so far (the count's growth against how
// far all handed less the backlog went, from 1 for 1 at first: kUnitsPrior; a backlog off by its framing moves that by
// a bounded amount only); and the order never holds more than the backlog and kSlackBytes beyond what was handed in the
// last two samples (librats' figures are up to a second old): the excess at its front counts as taken
class HandedOrder {
public:
    void hand(quint64 serial, qint64 bytes);
    void base(qint64 delivered) { m_delivered = delivered > 0 ? delivered : -1; }   // the link's count when the order starts
    // once a second (RatsNode::LinkStats); returns what of each upload went with a path that started again
    QHash<quint64, qint64> sample(qint64 backlog, qint64 delivered);
    QHash<quint64, qint64> waits() const;   // serial: bytes handed, not taken yet
    bool isEmpty() const { return m_order.empty(); }
    qint64 held() const { return m_held; }   // all bytes in the order
    static constexpr qint64 kSlackBytes = 64 * 1024;
    static constexpr qint64 kUnitsPrior = 64 * 1024;

private:
    struct Run {
        quint64 serial;
        qint64 bytes;
    };
    std::deque<Run> m_order;
    qint64 m_handed = 0;      // all handed since the order started
    qint64 m_delivered = -1;  // the link's count at the last sample (-1: none yet)
    qint64 m_at = 0;          // how far handed less backlog went at the last sample
    qint64 m_handedNow = 0;   // handed since the last sample
    int m_quiet = 0;          // samples in a row with nothing handed before them
    // [upspeed-618] r3
    void drop(qint64 bytes);   // from the front: taken
    qint64 m_held = 0;
    qint64 m_handedBefore = 0;   // handed in the interval before the last sample
    qint64 m_atLast = -1;        // handed less backlog at the last sample (-1: no backlog known)
    double m_sumWire = 0;        // librats' count's growth over the samples where the backlog was known
    double m_sumAt = 0;          // and how far handed less backlog went over them
};

} // namespace mx::ovl

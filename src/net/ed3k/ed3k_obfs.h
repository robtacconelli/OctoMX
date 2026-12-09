// SPDX-License-Identifier: GPL-3.0-or-later
// ed3k: the datagram format that hides QUIC's fixed bytes and sizes (Protocol.md 4.3 to 4.5).
// It is no encryption: the key derives from a public node ID, TLS inside QUIC protects the content.
#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QHash>
#include <QtCore/QList>

#include "ed3k_base.h"

namespace mx::ed3k {

enum class DgramKind : int { Data = 0, Handshake, Fragment, Probe };
enum Direction : char { ToAcceptor = 0, FromAcceptor = 1 };   // the node whose ID keys the datagrams accepts

struct Dgram { DgramKind kind = DgramKind::Data; QByteArray body; };

// salt: 8 bytes for tests, empty = random; pad < 0 = random (0 for a large DATA packet)
QByteArray maskDatagram(const QByteArray &netId, const QByteArray &obfId, Direction dir, DgramKind kind,
                        QByteArrayView body, int pad = -1, QByteArray salt = {}, const QByteArray &padBytes = {});
bool unmaskDatagram(const QByteArray &netId, const QByteArray &obfId, Direction dir, QByteArrayView datagram, Dgram *out);

// A long-header QUIC datagram as it goes on the wire: in pieces, or whole with padding.
QList<QByteArray> maskHandshake(const QByteArray &netId, const QByteArray &obfId, Direction dir, QByteArrayView quic, bool split);

class Reassembler {
public:
    // the complete QUIC datagram once its last piece arrived, else empty. A message is of (address and port,
    // flow, msg_id): flow = the obf_id and dir that unmasked it, so an outbound and an inbound flow sharing an
    // address and port do not mix their pieces (4.3, spec 334c62b)
    QByteArray add(const Endpoint &from, const QByteArray &flow, const QByteArray &fragmentBody, qint64 nowMs);
    int incomplete() const { return int(m_all.size()); }
private:
    struct Message {
        Endpoint from;
        QByteArray flow;
        int id = 0, total = 0;
        qint64 born = 0, bytes = 0;
        QHash<int, QByteArray> pieces;
    };
    QList<Message> m_all;          // oldest first
    qint64 m_bytes = 0;
    void drop(int i) { m_bytes -= m_all[i].bytes; m_all.removeAt(i); }
};

} // namespace mx::ed3k

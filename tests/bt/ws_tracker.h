// SPDX-License-Identifier: GPL-3.0-or-later
// [wt-617] A small WebTorrent tracker for the tests: plain ws:// on the loopback (RFC 6455 framing, text messages),
// the protocol libtorrent speaks (src/websocket_tracker_connection.cpp): JSON announces with "offers", which the
// tracker hands to the other peers of the same info hash one each, and "answer" messages, which it passes to the
// peer named in "to_peer_id". An offer that finds no other peer waits for the next one that announces. It notes
// every connection (with the address it came from) and every SDP it carries, for the rows to read. [wt-617 r2] A peer
// that sends "stopped" leaves the swarm; `rewrite` changes the SDPs on their way (a peer that names other candidates).
// [wt-617 r3b] `pidAs` gives a peer another peer_id in what the others get (a peer that claims a peer id of its
// choice), `silent` peers' offers are passed on to nobody.
#pragma once

#include <QtCore/QCryptographicHash>
#include <QtCore/QHash>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QList>
#include <QtCore/QPointer>
#include <QtCore/QSet>
#include <QtCore/QStringList>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>

#include <functional>

namespace bttest {

class WsTracker : public QTcpServer {
public:
    QList<QHostAddress> connectedFrom;   // one per TCP connection
    QList<QJsonObject> messages;         // every message, as it came
    QStringList offerSdps, answerSdps;   // every SDP passed on (and kept)
    int open = 0;                        // connections open now (after the handshake)
    // [wt-617 r2] what the SDP of an offer or answer is changed to on its way (empty: passed on as it came; offerSdps
    // and answerSdps keep it as it came)
    std::function<QString(const QString &)> rewrite;
    // [wt-617 r3b] the peer_id the others see for the nth peer to announce (0: the first; empty: its own), and the
    // peers (by that number) whose offers are passed on to nobody
    std::function<QString(int nth)> pidAs;
    QSet<int> silent;

    explicit WsTracker(const QHostAddress &on = QHostAddress::LocalHost)
    {
        listen(on);
        connect(this, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *s = nextPendingConnection()) {
                connectedFrom << s->peerAddress();
                m_clients.insert(s, Client{});
                connect(s, &QTcpSocket::readyRead, this, [this, s] { onRead(s); });
                connect(s, &QTcpSocket::disconnected, this, [this, s] {
                    if (m_clients.value(s).open) --open;
                    m_clients.remove(s);
                    for (auto &swarm : m_swarms)
                        for (auto it = swarm.begin(); it != swarm.end();)
                            it = it.value() == s ? swarm.erase(it) : std::next(it);
                    s->deleteLater();
                });
            }
        });
    }
    QString url() const { return QStringLiteral("ws://%1:%2/announce").arg(serverAddress().toString()).arg(serverPort()); }
    // the a=candidate lines of every SDP passed on
    QStringList candidates() const
    {
        QStringList out;
        for (const QString &sdp : offerSdps + answerSdps)
            for (const QString &line : sdp.split(QLatin1Char('\n')))
                if (line.trimmed().startsWith(QLatin1String("a=candidate:"))) out << line.trimmed();
        return out;
    }

private:
    struct Client {
        QByteArray buf, frag;
        bool open = false;
    };
    struct Offer {
        QString from;      // peer_id of the offering peer
        QJsonObject msg;   // as it is passed on
    };
    QHash<QTcpSocket *, Client> m_clients;
    QHash<QString, QHash<QString, QTcpSocket *>> m_swarms;   // info_hash -> peer_id -> its connection
    QHash<QString, QList<Offer>> m_waiting;                  // info_hash -> offers nobody took yet
    QHash<QString, int> m_nth;                               // [wt-617 r3b] peer_id -> in which order it came
    QHash<QString, QString> m_shown, m_real;                 // [wt-617 r3b] peer_id <-> the one the others see

    QString shown(const QString &pid) const { return m_shown.value(pid, pid); }

    void onRead(QTcpSocket *s)
    {
        Client &c = m_clients[s];
        c.buf += s->readAll();
        if (!c.open) {
            const int end = int(c.buf.indexOf("\r\n\r\n"));
            if (end < 0) return;
            QByteArray key;
            for (const QByteArray &line : c.buf.left(end).split('\n'))
                if (line.toLower().startsWith("sec-websocket-key:")) key = line.mid(line.indexOf(':') + 1).trimmed();
            c.buf.remove(0, end + 4);
            const QByteArray accept = QCryptographicHash::hash(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11", QCryptographicHash::Sha1).toBase64();
            s->write("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " + accept + "\r\n\r\n");
            c.open = true;
            ++open;
        }
        while (c.buf.size() >= 2) {
            const quint8 b0 = quint8(c.buf.at(0)), b1 = quint8(c.buf.at(1));
            quint64 len = b1 & 0x7f;
            int pos = 2;
            if (len == 126) {
                if (c.buf.size() < 4) return;
                len = (quint64(quint8(c.buf.at(2))) << 8) | quint8(c.buf.at(3));
                pos = 4;
            } else if (len == 127) {
                if (c.buf.size() < 10) return;
                len = 0;
                for (int i = 2; i < 10; ++i) len = (len << 8) | quint8(c.buf.at(i));
                pos = 10;
            }
            const bool masked = b1 & 0x80;
            QByteArray mask;
            if (masked) {
                if (c.buf.size() < pos + 4) return;
                mask = c.buf.mid(pos, 4);
                pos += 4;
            }
            if (quint64(c.buf.size()) < pos + len) return;
            QByteArray payload = c.buf.mid(pos, int(len));
            c.buf.remove(0, pos + int(len));
            if (masked)
                for (int i = 0; i < payload.size(); ++i) payload[i] = char(payload.at(i) ^ mask.at(i % 4));
            const bool fin = b0 & 0x80;
            const int op = b0 & 0x0f;
            if (op == 0x8) {   // close: answered, then the connection ends
                send(s, payload, 0x8);
                s->disconnectFromHost();
                return;
            }
            if (op == 0x9) { send(s, payload, 0xA); continue; }   // ping
            if (op == 0xA) continue;                               // pong
            if (op == 0x0) c.frag += payload;
            else c.frag = payload;
            if (fin) {
                const QByteArray text = c.frag;
                c.frag.clear();
                onMessage(s, text);
                if (!m_clients.contains(s)) return;
            }
        }
    }

    void send(QTcpSocket *s, const QByteArray &payload, int op = 0x1)
    {
        QByteArray f;
        f.append(char(0x80 | op));
        if (payload.size() < 126) {
            f.append(char(payload.size()));
        } else if (payload.size() < 65536) {
            f.append(char(126));
            f.append(char(payload.size() >> 8));
            f.append(char(payload.size() & 0xff));
        } else {
            f.append(char(127));
            for (int i = 7; i >= 0; --i) f.append(char((quint64(payload.size()) >> (8 * i)) & 0xff));
        }
        s->write(f + payload);
    }
    void sendJson(QTcpSocket *s, const QJsonObject &o) { send(s, QJsonDocument(o).toJson(QJsonDocument::Compact)); }
    QJsonObject rewritten(QJsonObject desc) const
    {
        if (rewrite) desc.insert(QStringLiteral("sdp"), rewrite(desc.value(QStringLiteral("sdp")).toString()));
        return desc;
    }

    void onMessage(QTcpSocket *s, const QByteArray &text)
    {
        const QJsonObject o = QJsonDocument::fromJson(text).object();
        messages << o;
        if (o.value(QStringLiteral("action")).toString() != QLatin1String("announce")) return;
        const QString ih = o.value(QStringLiteral("info_hash")).toString();
        const QString pid = o.value(QStringLiteral("peer_id")).toString();
        if (!m_nth.contains(pid)) {   // [wt-617 r3b]
            const int nth = int(m_nth.size());
            m_nth.insert(pid, nth);
            const QString as = pidAs ? pidAs(nth) : QString();
            if (!as.isEmpty()) {
                m_shown.insert(pid, as);
                m_real.insert(as, pid);
            }
        }
        auto &swarm = m_swarms[ih];
        if (o.value(QStringLiteral("event")).toString() == QLatin1String("stopped")) {   // [wt-617 r2] leaves the swarm
            swarm.remove(pid);
            auto &waiting = m_waiting[ih];
            for (auto it = waiting.begin(); it != waiting.end();)
                it = it->from == pid ? waiting.erase(it) : std::next(it);
            return;
        }
        swarm.insert(pid, s);
        if (o.contains(QStringLiteral("answer"))) {   // to the peer that made the offer
            const QJsonObject ans = o.value(QStringLiteral("answer")).toObject();
            answerSdps << ans.value(QStringLiteral("sdp")).toString();
            const QString toPid = o.value(QStringLiteral("to_peer_id")).toString();
            if (QTcpSocket *to = swarm.value(m_real.value(toPid, toPid))) {
                QJsonObject m;
                m.insert(QStringLiteral("action"), QStringLiteral("announce"));
                m.insert(QStringLiteral("info_hash"), ih);
                m.insert(QStringLiteral("peer_id"), shown(pid));
                m.insert(QStringLiteral("offer_id"), o.value(QStringLiteral("offer_id")));
                m.insert(QStringLiteral("answer"), rewritten(ans));
                sendJson(to, m);
            }
            return;
        }
        // offers of the others that waited for somebody: this peer takes one of each other peer
        QList<Offer> &waiting = m_waiting[ih];
        QSet<QString> took;
        for (auto it = waiting.begin(); it != waiting.end();) {
            if (it->from != pid && swarm.value(it->from) && !took.contains(it->from)) {
                took.insert(it->from);
                sendJson(s, it->msg);
                it = waiting.erase(it);
            } else {
                ++it;
            }
        }
        // this peer's offers: one to each other peer there now, the rest wait
        QList<QTcpSocket *> others;
        for (auto it = swarm.cbegin(); it != swarm.cend(); ++it)
            if (it.key() != pid) others << it.value();
        int next = 0;
        for (const QJsonValue &v : o.value(QStringLiteral("offers")).toArray()) {
            const QJsonObject of = v.toObject();
            offerSdps << of.value(QStringLiteral("offer")).toObject().value(QStringLiteral("sdp")).toString();
            if (silent.contains(m_nth.value(pid))) continue;   // [wt-617 r3b]
            QJsonObject m;
            m.insert(QStringLiteral("action"), QStringLiteral("announce"));
            m.insert(QStringLiteral("info_hash"), ih);
            m.insert(QStringLiteral("peer_id"), shown(pid));
            m.insert(QStringLiteral("offer_id"), of.value(QStringLiteral("offer_id")));
            m.insert(QStringLiteral("offer"), rewritten(of.value(QStringLiteral("offer")).toObject()));
            if (next < others.size()) sendJson(others.at(next++), m);
            else waiting << Offer{pid, m};
        }
        QJsonObject r;
        r.insert(QStringLiteral("action"), QStringLiteral("announce"));
        r.insert(QStringLiteral("info_hash"), ih);
        r.insert(QStringLiteral("interval"), 120);
        r.insert(QStringLiteral("complete"), 0);
        r.insert(QStringLiteral("incomplete"), int(swarm.size()));
        sendJson(s, r);
    }
};

} // namespace bttest

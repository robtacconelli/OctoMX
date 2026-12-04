// SPDX-License-Identifier: GPL-3.0-or-later
// Soulseek tests: a server on 127.0.0.1 that knows just enough: accounts, ports, passing connection
// requests and searches on, private messages, user status. Header-only.
#pragma once

#include "slsk_proto.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QHash>
#include <QtCore/QPointer>
#include <QtCore/QSet>
#include <QtCore/QTimer>
#include <QtNetwork/QHostAddress>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>

namespace slsktest {

using namespace mx::slsk;

class FakeServer : public QObject {
    Q_OBJECT
public:
    struct User {
        QPointer<QTcpSocket> sock;
        quint32 port = 0, obfType = 0, obfPort = 0;
        quint32 folders = 0, files = 0;
        int noParent = -1, acceptChildren = -1;
    };
    QTcpServer srv;
    QHash<QString, QByteArray> accounts;        // name -> password; a new name becomes an account
    QHash<QString, User> users;                 // logged in
    QHash<QString, quint32> realIp;             // where the server sees them, when not at 127.0.0.1
    QSet<QString> unreachable;                  // their address leads to a closed port
    QList<QPair<QString, quint32>> seen;        // every message that came in: user, code
    bool onlyObfuscatedPorts = false;           // the plain port told to others is a closed one, and no 'P' request is passed on
    bool relaySearches = true;
    bool kickSilently = false;                  // the connection ends right after the login, nothing says why
    bool dropConnect = false;                   // no connection request is passed on
    quint32 lastToken = 0;                      // of the last search
    QStringList searches, wishes;               // terms asked for
    QStringList logins;                         // every login attempt: user name
    QList<quint32> versions;
    QByteArray refuse;                          // answer to the next logins ("SVRFULL" ...)
    bool silent = false;                        // close instead of answering a login
    quint32 nextMessage = 100;
    QList<quint32> acked;
    QStringList uploadSpeeds;

    ~FakeServer() override { for (QTcpSocket *s : srv.findChildren<QTcpSocket *>()) s->disconnect(this); }
    bool start() { connect(&srv, &QTcpServer::newConnection, this, &FakeServer::accept); return srv.listen(QHostAddress::LocalHost, 0); }
    QString address() const { return QStringLiteral("127.0.0.1:%1").arg(srv.serverPort()); }
    void send(const QString &user, quint32 code, const QByteArray &body)
    {
        if (users.contains(user) && users[user].sock) users[user].sock->write(frame32(code, body));
    }
    int count(const QString &user, quint32 code) const
    {
        int n = 0;
        for (const auto &p : seen) if (p.first == user && p.second == code) ++n;
        return n;
    }

private:
    struct Conn { FrameReader in; QString user; };
    void accept()
    {
        while (QTcpSocket *s = srv.nextPendingConnection()) {
            auto c = std::make_shared<Conn>();
            connect(s, &QTcpSocket::readyRead, this, [this, s, c] {
                c->in.feed(s->readAll());
                QByteArray m;
                while (c->in.next(4, [](quint32) { return qint64(1 << 20); }, &m) == FrameReader::Frame) {
                    Reader r(m);
                    const quint32 code = r.u32();
                    handle(s, c.get(), code, m.mid(4));
                }
            });
            connect(s, &QTcpSocket::disconnected, this, [this, s, c] {
                if (users.contains(c->user) && users[c->user].sock == s) users.remove(c->user);
                s->deleteLater();
            });
        }
    }
    void login(QTcpSocket *s, Conn *c, const QByteArray &d)
    {
        Reader r(d);
        const QByteArray user = r.bytes(), pass = r.bytes();
        const quint32 major = r.u32();
        const QByteArray sum = r.bytes();
        r.u32();
        logins << QString::fromLatin1(user);
        versions << major;
        if (silent) { s->disconnectFromHost(); return; }
        auto no = [&](const QByteArray &why) { s->write(frame32(srv::Login, Writer().u8(0).str(why).d)); s->disconnectFromHost(); };
        if (!refuse.isEmpty()) return no(refuse);
        if (!r.ok() || sum != QCryptographicHash::hash(user + pass, QCryptographicHash::Md5).toHex()) return no("INVALIDVERSION");
        const QString u = QString::fromLatin1(user);
        if (accounts.contains(u) && accounts[u] != pass) return no("INVALIDPASS");
        accounts.insert(u, pass);
        if (users.contains(u) && users[u].sock) {   // the newer login wins
            QTcpSocket *old = users[u].sock;
            users.remove(u);
            old->write(frame32(srv::Relogged));
            // a moment later: closed at once while he is sending, Windows drops what he has not read yet
            // (kickSilently is that case)
            QTimer::singleShot(200, old, [old] { old->disconnectFromHost(); });
        }
        c->user = u;
        User x;
        x.sock = s;
        users.insert(u, x);
        s->write(frame32(srv::Login, Writer().u8(1).str(QStringLiteral("Welcome")).u32(0x7f000001)
                                         .str(QCryptographicHash::hash(pass, QCryptographicHash::Md5).toHex()).u8(0).d));
        if (kickSilently) s->disconnectFromHost();
    }
    void handle(QTcpSocket *s, Conn *c, quint32 code, const QByteArray &d)
    {
        if (code == srv::Login) return login(s, c, d);
        if (c->user.isEmpty() || !users.contains(c->user) || users[c->user].sock != s) return;
        seen << qMakePair(c->user, code);
        User &me = users[c->user];
        Reader r(d);
        switch (code) {
        case srv::SetWaitPort:
            me.port = r.u32();
            me.obfType = r.left() >= 8 ? r.u32() : 0;
            me.obfPort = r.left() >= 4 ? r.u32() : 0;
            break;
        case srv::GetPeerAddress: {
            const QString u = r.str();
            Writer w;
            w.str(u);
            if (!users.contains(u)) {
                w.u32(0).u32(0).u32(0).u8(0).u8(0);
            } else {
                const User &o = users[u];
                const bool hide = unreachable.contains(u);
                const quint16 obf = quint16(hide ? 0 : o.obfPort);
                w.u32(realIp.value(u, 0x7f000001)).u32(hide || onlyObfuscatedPorts ? 1 : o.port).u32(obf ? o.obfType : 0).u8(quint8(obf & 255)).u8(quint8(obf >> 8));
            }
            s->write(frame32(code, w.d));
            break;
        }
        case srv::ConnectToPeer: {
            const quint32 token = r.u32();
            const QString u = r.str(), type = r.str();
            if (dropConnect) break;
            if (onlyObfuscatedPorts && type == QLatin1String("P")) break;
            if (!users.contains(u)) { s->write(frame32(srv::CantConnectToPeer, Writer().u32(token).d)); break; }
            const bool hide = unreachable.contains(c->user);
            send(u, code, Writer().str(c->user).str(type).u32(0x7f000001).u32(hide ? 1 : me.port).u32(token).u8(0).u32(0).u32(0).d);
            break;
        }
        case srv::CantConnectToPeer: {
            const quint32 token = r.u32();
            send(r.str(), code, Writer().u32(token).d);
            break;
        }
        case srv::FileSearch:
        case srv::WishlistSearch: {
            const quint32 token = lastToken = r.u32();
            const QString q = r.str();
            (code == srv::FileSearch ? searches : wishes) << q;
            for (auto it = users.constBegin(); it != users.constEnd(); ++it)
                if (relaySearches && it.key() != c->user) send(it.key(), srv::FileSearch, Writer().str(c->user).u32(token).str(q).d);
            break;
        }
        case srv::SharedFoldersFiles: me.folders = r.u32(); me.files = r.u32(); break;
        case srv::HaveNoParent: me.noParent = r.u8(); break;
        case srv::AcceptChildren: me.acceptChildren = r.u8(); break;
        case srv::WatchUser: {
            const QString u = r.str();
            const bool on = users.contains(u);
            Writer w;
            w.str(u).u8(accounts.contains(u) ? 1 : 0);
            if (accounts.contains(u)) w.u32(on ? 2 : 0).u32(1000).u32(0).u32(0).u32(on ? users[u].files : 0).u32(0);
            s->write(frame32(code, w.d));
            break;
        }
        case srv::GetUserStats: {
            const QString u = r.str();
            s->write(frame32(code, Writer().str(u).u32(2 << 20).u32(0).u32(0).u32(users.value(u).files).u32(users.value(u).folders).d));
            break;
        }
        case srv::MessageUser: {
            const QString u = r.str(), text = r.str(65536);
            send(u, code, Writer().u32(nextMessage++).u32(1765000000).str(c->user).str(text).u8(1).d);
            break;
        }
        case srv::MessageAcked: acked << r.u32(); break;
        default: break;
        }
    }
};

} // namespace slsktest

// SPDX-License-Identifier: GPL-3.0-or-later
// server.met (eMule server list file) parse/write and the in-memory server record.
#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QList>
#include <QtCore/QString>

#include "mx/typed_text.h"

namespace mx::ed2k {

struct ServerInfo {
    quint32 ip = 0;            // eD2k byte order (see ed2k_io.h)
    quint16 port = 0;
    QString dynHost;           // ST_DYNIP hostname (resolved at connect time)
    QString name;
    QString description;
    QString version;
    quint32 users = 0, files = 0, maxUsers = 0, softFiles = 0, hardFiles = 0, lowIdUsers = 0;
    quint32 ping = 0;          // ms (last measured)
    quint32 failCount = 0;
    quint32 preference = 0;    // 0 normal, 1 high, 2 low (eMule convention)
    quint32 lastPingTime = 0;  // unix seconds
    quint32 udpFlags = 0;
    quint32 tcpFlags = 0;      // from OP_IDCHANGE (runtime)
    quint16 obfuscationTcpPort = 0, obfuscationUdpPort = 0;
    quint32 udpKey = 0, udpKeyIp = 0;
    bool    isStatic = false;  // user-added: never purged (stored as custom tag "mxstatic")
    bool    chosen = false;    // [share-ed2k] issue 55 the server the user connected to by hand last (custom tag "mxchosen")
    // runtime
    qint64  lastConnectAttemptMs = 0;
    qint64  nextRetryMs = 0;
    quint32 udpChallenge = 0;
    qint64  udpPingSentMs = 0;
    int     udpPingTries = 0;
    bool    obfFailed = false;
    quint32 fastDrops = 0;          // [iss-11] M1 logins in a row closed within 30 s; cleared only by a session over 30 s
    mx::TypedText lastError;              // [iss-11] the outcome of the last failed try (not saved): shown in the list row
    bool    pingedThisSession = false;

    QString address() const;   // "ip:port" (or "host:port" for dynamic servers without IP yet)
    QString id() const { return address(); }
};

// Parses a server.met (header 0x0E or 0xE0). Garbage entries are skipped; hostile counts bounded. [maps-3] An entry
// without an address whose host name cannot be one (usableHostName) is left out and counted in *refused; a host name of
// an entry that has an address is dropped; a dotted address as host name is that address
bool parseServerMet(const QByteArray &data, QList<ServerInfo> *out, QString *error = nullptr, int *refused = nullptr);
QByteArray writeServerMet(const QList<ServerInfo> &servers);

// server list as published on the web: plain server.met or gzip-compressed one (auto-detected)
bool parseServerMetDownload(const QByteArray &data, QList<ServerInfo> *out, QString *error = nullptr, int *refused = nullptr);

// [maps-3] review M2: a host name a server can have: an IPv4 or IPv6 address, or a DNS name (labels of letters, digits
// and hyphens, 1 to 63 each, not beginning or ending with a hyphen, 253 in all and at most 194, so that "host:port" fits
// an id of a map (mx/map_limits.h); a Unicode name by its ASCII form, which must be such a name). Anything else could
// never resolve. *ascii: the form to keep (the ASCII one)
bool usableHostName(const QString &host, QString *ascii);

// Known fake / spy servers (by name or address); also rejects absurd entries.
bool isKnownBadServer(const ServerInfo &s);
// Well-known long-running honest servers get a bonus in auto-connect ordering.
int serverTrustScore(const ServerInfo &s);

} // namespace mx::ed2k

// SPDX-License-Identifier: GPL-3.0-or-later
#include "mx/trackers.h"
#include "mx/ui_text.h"

#include <QtCore/QObject>
#include <QtCore/QRegularExpression>
#include <QtCore/QUrl>
#include <QtNetwork/QHostAddress>

#include <algorithm>

namespace mx {

namespace {
// the address as it is stored and asked: names with other letters in their network form
QString usable(const QString &line)
{
    for (const QChar c : line)
        if (c.unicode() > 126) return QString::fromLatin1(QUrl(line).toEncoded());
    return line;
}

} // namespace

QSet<QString> trackerKeys(const QList<Tracker> &list)
{
    QSet<QString> out;
    for (const Tracker &t : list) out.insert(trackerKey(t.url));
    return out;
}

QString trackerKey(const QString &url)
{
    const QUrl u(url.trimmed());
    if (!u.isValid() || u.host().isEmpty()) return url.trimmed();
    const QString scheme = u.scheme().toLower();
    // [wt-617] ws:// and wss:// (WebTorrent) have the ports of http and https
    const bool plain = scheme == QLatin1String("http") || scheme == QLatin1String("ws");
    const bool tls = scheme == QLatin1String("https") || scheme == QLatin1String("wss");
    const int port = u.port(plain ? 80 : tls ? 443 : -1);
    QString path = u.path(QUrl::FullyEncoded);
    if (path.endsWith(QLatin1Char('/'))) path.chop(1);
    if (scheme == QLatin1String("udp") && path == QLatin1String("/announce")) path.clear();   // not part of the UDP protocol
    const QString user = u.userInfo(QUrl::FullyEncoded);
    const QString query = u.query(QUrl::FullyEncoded);
    return scheme + QStringLiteral("://") + (user.isEmpty() ? QString() : user + QLatin1Char('@')) + u.host().toLower() + QLatin1Char(':')
           + QString::number(port) + path + (query.isEmpty() ? QString() : QLatin1Char('?') + query);
}

bool isTrackerScheme(const QString &scheme)
{
    const QString s = scheme.toLower();
    return s == QLatin1String("http") || s == QLatin1String("https") || s == QLatin1String("udp") || isWebSocketScheme(s);
}

bool isWebSocketScheme(const QString &scheme)
{
    const QString s = scheme.toLower();
    return s == QLatin1String("ws") || s == QLatin1String("wss");
}

bool isWebTorrentTracker(const QString &url)
{
    const QString s = url.trimmed();
    const int colon = int(s.indexOf(QLatin1String("://")));
    return colon > 0 && isWebSocketScheme(s.left(colon));
}

bool parseStunServer(const QString &text, QString *normalized)
{
    QString s = text.trimmed();
    if (s.startsWith(QLatin1String("stun:"), Qt::CaseInsensitive)) s = s.mid(5);
    QString host;
    QString port;
    if (s.startsWith(QLatin1Char('['))) {
        const int close = int(s.indexOf(QLatin1Char(']')));
        if (close < 0) return false;
        host = s.mid(1, close - 1);
        const QString rest = s.mid(close + 1);
        if (!rest.isEmpty()) {
            if (!rest.startsWith(QLatin1Char(':'))) return false;
            port = rest.mid(1);
        }
        // [wt-617 r3] no scope id ("fe80::1%NAME"): libtorrent takes none either
        if (host.contains(QLatin1Char('%')) || QHostAddress(host).protocol() != QAbstractSocket::IPv6Protocol) return false;
    } else {
        if (s.count(QLatin1Char(':')) > 1) return false;   // an IPv6 address without brackets, a URL
        const int colon = int(s.indexOf(QLatin1Char(':')));
        host = colon < 0 ? s : s.left(colon);
        if (colon >= 0) port = s.mid(colon + 1);
        if (host.isEmpty() || host.size() > 253 || host.startsWith(QLatin1Char('-')) || host.startsWith(QLatin1Char('.'))) return false;
        for (const QChar c : host)
            if (!(c.isLetterOrNumber() && c.unicode() < 128) && c != QLatin1Char('.') && c != QLatin1Char('-')) return false;
    }
    int n = 3478;
    if (!port.isNull()) {
        bool ok = false;
        n = port.toInt(&ok);
        if (!ok || port.size() > 5 || port.startsWith(QLatin1Char('+')) || n < 1 || n > 65535) return false;
    }
    if (host.isEmpty()) return false;
    if (normalized)
        *normalized = (host.contains(QLatin1Char(':')) ? QStringLiteral("[%1]").arg(host) : host) + QLatin1Char(':') + QString::number(n);
    return true;
}

QString trackerError(const QString &url)
{
    const QString s = url.trimmed();
    if (s.isEmpty()) return MX_TR("No address.");
    if (s.size() > 2000) return MX_TR("The address is too long.");
    for (const QChar c : s)
        if (c.isSpace() || c.unicode() < 32) return MX_TR("An address has no blanks in it.");
    const int colon = int(s.indexOf(QLatin1String("://")));
    const QString scheme = colon > 0 ? s.left(colon).toLower() : QString();
    // [wt-617] ws:// and wss:// are WebTorrent trackers: always accepted and kept, used only while WebTorrent is on
    if (!isTrackerScheme(scheme))
        //: A tracker address the user typed has another beginning. ws:// and wss:// are WebTorrent trackers
        return MX_TR("A tracker address starts with http://, https://, udp://, ws:// or wss://.");
    const QUrl u(s, QUrl::StrictMode);
    if (!u.isValid() || u.host().isEmpty()) return MX_TR("The name of the server is missing or wrong.");
    if (u.port() == 0) return MX_TR("The port must be between 1 and 65535.");
    if (scheme == QLatin1String("udp") && u.port() < 0) return MX_TR("A udp:// address needs a port, for example udp://tracker.example.org:1337.");
    return QString();
}

bool TrackerEdit::allows(const QString &url) const
{
    return !removed.contains(QStringLiteral("*")) && !removed.contains(trackerKey(url));
}

QList<Tracker> TrackerEdit::apply(const QList<Tracker> &current) const
{
    QList<Tracker> out = list;
    const QSet<QString> have = trackerKeys(list);
    for (const Tracker &t : current)
        if (allows(t.url) && !have.contains(trackerKey(t.url))) out << t;
    return out;
}

QVariantMap TrackerEdit::toVariant() const
{
    return {{QStringLiteral("list"), trackersToText(list)}, {QStringLiteral("removed"), removed}};
}

TrackerEdit TrackerEdit::fromVariant(const QVariantMap &m)
{
    TrackerEdit e;
    // not checked: a torrent can come with addresses nobody could type here, they stay as they are
    int tier = 0;
    for (const QString &line : m.value(QStringLiteral("list")).toString().split(QLatin1Char('\n'))) {
        if (line.isEmpty()) ++tier;
        else e.list << Tracker{line, tier};
    }
    e.removed = m.value(QStringLiteral("removed")).toStringList();
    return e;
}

QString trackersToText(const QList<Tracker> &list)
{
    QString out;
    int tier = 0;
    for (const Tracker &t : trackersSorted(list)) {
        if (!out.isEmpty()) out += t.tier == tier ? QStringLiteral("\n") : QStringLiteral("\n\n");
        out += t.url.simplified();
        tier = t.tier;
    }
    return out;
}

TrackerText trackersFromText(const QString &text)
{
    TrackerText r;
    QSet<QString> seen;
    int tier = 0, no = 0;
    for (const QString &raw : text.split(QLatin1Char('\n'))) {
        ++no;
        const QString line = raw.trimmed();
        if (line.isEmpty()) {
            ++tier;
            continue;
        }
        const QString bad = trackerError(line);
        if (!bad.isEmpty()) {
            r.errors << MX_TR("Line %1: %2").arg(QString::number(no), programText(bad));
            continue;
        }
        const QString url = usable(line);
        if (seen.contains(trackerKey(url))) continue;
        seen.insert(trackerKey(url));
        r.list << Tracker{url, tier};
    }
    r.list = trackersSorted(r.list);
    return r;
}

AutoTrackers autoTrackersFromText(const QString &text)
{
    static const QRegularExpression between(QStringLiteral("[;\\s]+"));
    const QStringList pieces = text.split(between, Qt::SkipEmptyParts);
    const TrackerText read = trackersFromText(pieces.join(QLatin1Char('\n')));
    AutoTrackers r;
    for (const Tracker &t : read.list) {   // the scheme in small letters: libtorrent knows "udp", not "UDP"
        const int colon = int(t.url.indexOf(QLatin1String("://")));
        r.urls << t.url.left(colon).toLower() + t.url.mid(colon);
    }
    r.ignored = int(read.errors.size());
    r.twice = int(pieces.size()) - r.ignored - int(r.urls.size());
    return r;
}

QList<Tracker> trackersSorted(QList<Tracker> list)
{
    std::stable_sort(list.begin(), list.end(), [](const Tracker &a, const Tracker &b) { return a.tier < b.tier; });
    int last = 0, no = -1;
    for (Tracker &t : list) {
        if (no < 0 || t.tier != last) ++no;
        last = t.tier;
        t.tier = no;
    }
    return list;
}

QList<Tracker> trackersMoved(QList<Tracker> list, const QStringList &keys, int step)
{
    QSet<int> shared;   // tiers with trackers that stay
    for (const Tracker &t : std::as_const(list))
        if (!keys.contains(trackerKey(t.url))) shared.insert(t.tier);
    for (Tracker &t : list) {
        const bool move = keys.contains(trackerKey(t.url));
        t.tier = 2 * t.tier + (!move ? 0 : shared.contains(t.tier) ? step : 2 * step);
    }
    return trackersSorted(list);
}

QList<Tracker> trackersAdded(const QList<Tracker> &list, const QList<Tracker> &add)
{
    QList<Tracker> out = trackersSorted(list);
    const int first = out.isEmpty() ? 0 : out.last().tier + 1;
    QSet<QString> have = trackerKeys(out);
    for (Tracker t : add) {
        const QString key = trackerKey(t.url);
        if (have.contains(key)) continue;
        have.insert(key);
        t.tier += first;
        out << t;
    }
    return trackersSorted(out);
}

QList<Tracker> trackersWithout(const QList<Tracker> &list, const QStringList &keys)
{
    QList<Tracker> out;
    for (const Tracker &t : list)
        if (!keys.contains(trackerKey(t.url))) out << t;
    return trackersSorted(out);
}

QList<Tracker> trackersReplaced(const QList<Tracker> &list, const QString &key, const QString &url)
{
    const QSet<QString> have = trackerKeys(list);
    if (!have.contains(key)) return list;
    if (trackerKey(url) != key && have.contains(trackerKey(url))) return trackersWithout(list, {key});   // it is there already
    QList<Tracker> out = list;
    for (Tracker &t : out)
        if (trackerKey(t.url) == key) t = Tracker(url, t.tier);
    return out;
}

TrackerEdit trackerEdit(const TorrentTrackers &now, const QList<Tracker> &list, bool exactly, bool reset)
{
    TrackerEdit e;
    for (const Tracker &t : trackersSorted(list)) e.list << Tracker{t.url, t.tier};
    if (exactly) {
        e.removed << QStringLiteral("*");
        return e;
    }
    QSet<QString> gone = trackerKeys(now.list);
    if (!reset) gone += QSet<QString>(now.removed.cbegin(), now.removed.cend());
    e.removed = (gone - trackerKeys(e.list)).values();
    e.removed.sort();
    return e;
}

QStringList foreignTrackerHosts(const TorrentTrackers &now, const QList<Tracker> &list)
{
    QSet<QString> known;
    for (const QList<Tracker> &l : {now.list, now.original})
        for (const Tracker &t : l) known.insert(QUrl(t.url).host().toLower());
    QStringList out;
    for (const Tracker &t : list) {
        const QString h = QUrl(t.url).host().toLower();
        if (!known.contains(h) && !out.contains(h)) out << h;
    }
    return out;
}

} // namespace mx

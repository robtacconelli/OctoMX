// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX [trk-1]: the tracker list of a torrent as the user edits it. Reading pasted lists, checking
// addresses, and TrackerEdit: what the user decided, applied again whenever the torrent is added (a
// restart, Restart Download), so a removed tracker stays removed.
#pragma once

#include <QtCore/QList>
#include <QtCore/QSet>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QVariantMap>

namespace mx {

struct Tracker {
    // [wt-617] NotUsed: a WebTorrent tracker (ws://, wss://) while WebTorrent cannot be used (off, a proxy): it stays in
    // the list and is not contacted; `message` says why
    enum State { Unknown = 0, Waiting, Working, Failed, NotUsed };
    QString url;
    int     tier = 0;              // 0 = the first tier
    State   state = Unknown;       // Unknown: not asked yet
    int     seeds = -1, peers = -1;   // as the tracker counts them (-1 = not told)
    QString message;               // what it said last (an error or a warning)
    enum NotUsedWhy { WebTorrentOff = 1, ProxySet = 2 };
    int     notUsedWhy = 0;        // [wt-617] with NotUsed
    Tracker() = default;
    explicit Tracker(const QString &address, int t = 0) : url(address), tier(t) {}
};

struct TorrentTrackers {
    QList<Tracker> list;           // by tier
    QList<Tracker> original;       // what the link or the .torrent file came with (empty = not known)
    QStringList removed;           // TrackerEdit::removed of the last change
    bool isPrivate = false;
};

// The user's change. `list` wins; trackers that are neither in it nor removed stay (found meanwhile).
struct TrackerEdit {
    QList<Tracker> list;           // url and tier
    QStringList removed;           // trackerKey() of each; "*" = nothing but `list`
    bool isEmpty() const { return list.isEmpty() && removed.isEmpty(); }
    bool allows(const QString &url) const;
    QList<Tracker> apply(const QList<Tracker> &current) const;
    QVariantMap toVariant() const;
    static TrackerEdit fromVariant(const QVariantMap &m);
};

// The same tracker written differently has the same key (upper case host, default port, last slash).
QString trackerKey(const QString &url);
QSet<QString> trackerKeys(const QList<Tracker> &list);
// Why this is no tracker address OctoMX can use (plain words); empty = it is fine. http, https, udp, and [wt-617] ws and
// wss (WebTorrent trackers: kept in every list, asked only while WebTorrent is on, Tracker::NotUsed otherwise).
QString trackerError(const QString &url);
bool isTrackerScheme(const QString &scheme);     // http, https, udp, ws, wss (any case)
bool isWebSocketScheme(const QString &scheme);   // [wt-617] ws, wss
bool isWebTorrentTracker(const QString &url);    // [wt-617] a ws:// or wss:// address
// [wt-617] the WebTorrent STUN server box: host[:port] (a name, an IPv4 address or an [IPv6] address; port 3478 when
// not given). True and *normalized = "host:port" ("[address]:port") for such a text; false for anything else (a URL,
// TURN credentials). The same rule as libtorrent's (patch -webtorrent-bind, parse_stun_server)
bool parseStunServer(const QString &text, QString *normalized);

// One address per line, a blank line starts the next tier (the form every client reads and writes).
QString trackersToText(const QList<Tracker> &list);
struct TrackerText {
    QList<Tracker> list;           // the good ones, each once
    QStringList errors;            // "Line 3: ..." for the others
};
TrackerText trackersFromText(const QString &text);
// [iss-4] bt/autoTrackerList, the trackers added to every torrent: one per line, also several on a line between ";" or
// blanks (a list pasted from a site). Blank lines are skipped; a piece that is no tracker address is ignored and counted.
struct AutoTrackers {
    QStringList urls;              // each once (trackerKey), in the order written
    int ignored = 0;               // pieces that are no tracker address OctoMX can announce to
    int twice = 0;                 // the same tracker written again
};
AutoTrackers autoTrackersFromText(const QString &text);

// The changes the windows offer, on one list
QList<Tracker> trackersAdded(const QList<Tracker> &list, const QList<Tracker> &add);   // new ones go into tiers of their own, last
QList<Tracker> trackersWithout(const QList<Tracker> &list, const QStringList &keys);
QList<Tracker> trackersReplaced(const QList<Tracker> &list, const QString &key, const QString &url);
// one step up (-1) or down (1): out of a shared tier into one of its own, else into the next one
QList<Tracker> trackersMoved(QList<Tracker> list, const QStringList &keys, int step);
QList<Tracker> trackersSorted(QList<Tracker> list);   // by tier, tiers numbered without gaps
// `now` becomes `list`; exactly: OctoMX adds no others by itself afterwards. reset: what was removed before is forgotten
TrackerEdit trackerEdit(const TorrentTrackers &now, const QList<Tracker> &list, bool exactly = false, bool reset = false);
// hosts in `list` that this torrent has not had before (a private tracker may ban for them)
QStringList foreignTrackerHosts(const TorrentTrackers &now, const QList<Tracker> &list);

} // namespace mx

Q_DECLARE_METATYPE(mx::TorrentTrackers)

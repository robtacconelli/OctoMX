// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of the OctoMX network (docs/designs/network-maps/octomx.md). Shared by the plugin
// (src/net/overlay/overlay_map.cpp), the demo core and the view.
//
// MapNode: a linked user has the id of the link (ServerEntry::id: the node id of the other side, 64 hex, known from the
// encrypted handshake before the hello); a user known through others "user:<user id>" (64 hex); a room
// roomNodeId(<room id>) ([maps-618] "room:" and the id encoded: roomIdOf() gives it back exactly). place = the start of the user id, so a dot keeps its angle when a link comes or goes; a link whose
// hello has not come has no user yet: the start of its own id, the node id (a second link to a user too); a room none.
// Links between other users are not known.
// [maps-3] The map is within the limits as the plugin builds it: links first, then rooms, then users known through
// others; what does not fit is counted in nodesLeftOut. Nothing of it is counted on the clock: a map in which nothing
// happened is the one before.
// [maps-2] Every node has a Node in its detail, the map its Figures; the counters are named by Counter.
#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QString>

#include "mx/network_map.h"

namespace mx::octomxmap {

// [maps-618] The node of a room carries the room's id EXACTLY (the view joins the room clicked by it: ChatPage::join()) and
// as safe text (a map text has no control or direction characters and at most kMapTextMax characters). So it is an
// encoding, not a cleaning:
// * an id of printable ASCII only (U+0020 to U+007E) that does not begin with "~": "room:" + the id, as it is (most rooms:
//   "music", "tiny room");
// * any other id: "room:~" + base64url, without padding, of its UTF-16 code units (little endian). UTF-16, not UTF-8: a
//   room id may end in half of a pair (the overlay cuts ids at 64 UTF-16 units, cleanText()), and UTF-8 has no form for it.
// The longest: an id of 64 units (the overlay's bound) is 128 bytes, 171 characters of base64url, 177 with "room:~": within
// kMapTextMax (200), which clampToLimits() would otherwise cut. An id longer than 64 units would not fit: the overlay has
// none (normaliseRoomName(), cleanText() at 64 units)
inline constexpr int kRoomIdMaxUnits = 64;
inline QString roomNodeId(const QString &roomId)
{
    bool plain = !roomId.startsWith(QLatin1Char('~'));
    for (const QChar c : roomId) plain = plain && c.unicode() >= 0x20 && c.unicode() <= 0x7E;
    if (plain) return QStringLiteral("room:") + roomId;
    QByteArray units;
    units.reserve(roomId.size() * 2);
    for (const QChar c : roomId) {
        units.append(char(c.unicode() & 0xFF));
        units.append(char(c.unicode() >> 8));
    }
    return QStringLiteral("room:~") + QString::fromLatin1(units.toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals));
}
// the room's id of a node of the map, exactly as the overlay has it (ChatRoomInfo::id); empty: no room's node
inline QString roomIdOf(const MapNode &node)
{
    if (!node.id.startsWith(QLatin1String("room:"))) return QString();
    const QStringView rest = QStringView(node.id).mid(5);
    if (!rest.startsWith(QLatin1Char('~'))) return rest.toString();
    const auto decoded = QByteArray::fromBase64Encoding(rest.mid(1).toLatin1(), QByteArray::Base64UrlEncoding | QByteArray::AbortOnBase64DecodingErrors);
    if (!decoded || decoded.decoded.size() % 2 != 0) return QString();
    QString id;
    id.reserve(decoded.decoded.size() / 2);
    for (qsizetype i = 0; i < decoded.decoded.size(); i += 2)
        id.append(QChar(char16_t(quint8(decoded.decoded.at(i)) | (quint8(decoded.decoded.at(i + 1)) << 8))));
    return id;
}

enum class Kind : quint8 {
    None = 0,
    User,              // linked (link is not None) or known through others (link None)
    Connecting,        // a link whose signed hello has not come: nobody knows yet who it is
    Room,              // a chat room; no row of the list
};
// a link of this computer; None: known through others. Other: a link of a kind the map has no word for
enum class Link : quint8 { None = 0, Tcp, Udp, Relay, I2p, Other };

// What a user says about themself: files, program, line, online
struct Node {                                  // MapNode::detail
    Kind    kind = Kind::None;
    Link    link = Link::None;
    bool    inbound = false;                   // a link: the other side opened it
    qint64  linkedSince = 0;                   // a link
    qint64  lastHeard = 0;                     // a link: its last message, in whole seconds; a keepalive (ping, pong) is no
                                               // message (the link is alive while it is there). A known user: the last sign
                                               // of life through others
    QString userId;                            // 64 hex, for the entries of a user's menu
    qint64  files = -1;                        // a user; -1 = not told
    QString program;
    QString line;                              // connection type
    qint64  onlineSince = 0;                   // in the user's own clock; 0 = not told
    bool    hotlist = false, ignored = false;
    bool    joined = false;                    // a room
    int     users = 0;                         // a room
    QString topic;                             // a room
    MX_MAP_FIELDS(Node, kind, link, inbound, linkedSince, lastHeard, userId, files, program, line, onlineSince, hotlist,
                  ignored, joined, users, topic)
};

struct Figures {                               // NetworkMap::detail; empty: the network does not run
    QString you;                               // the own name here (hidden over I2P: that identity's)
    int     files = 0;                         // files this computer offers here
    bool    hidden = false;                    // runs only over I2P
    MX_MAP_FIELDS(Figures, you, files, hidden)
};

// Signed messages of the pub-sub topics (PROTOCOL.md section 3). Received: each message once, although several
// neighbours bring it; this includes rooms this computer only passes on. Sent: own ones, not what is passed on.
enum class Message : quint8 { Presence = 0, RoomList, Rooms, Searches, Relayed, HashLinks };
inline constexpr int kMessages = int(Message::HashLinks) + 1;

// MapCounter::key: received and sent of each kind of message. The hidden identity counts under keys of its own: its
// map shows nothing of the open one's hour. counterOf() gives the key; the values are in the order it computes
enum class Counter : quint8 {
    None = 0,
    PresenceIn, HiddenPresenceIn, PresenceOut, HiddenPresenceOut,
    RoomListIn, HiddenRoomListIn, RoomListOut, HiddenRoomListOut,
    RoomsIn, HiddenRoomsIn, RoomsOut, HiddenRoomsOut,
    SearchesIn, HiddenSearchesIn, SearchesOut, HiddenSearchesOut,
    RelayedIn, HiddenRelayedIn, RelayedOut, HiddenRelayedOut,
    HashLinksIn, HiddenHashLinksIn, HashLinksOut, HiddenHashLinksOut,
};
constexpr Counter counterOf(Message m, bool sent, bool hidden)
{
    return Counter(1 + int(m) * 4 + (sent ? 2 : 0) + (hidden ? 1 : 0));
}
static_assert(counterOf(Message::Presence, false, false) == Counter::PresenceIn
              && counterOf(Message::Rooms, true, true) == Counter::HiddenRoomsOut
              && counterOf(Message::HashLinks, true, true) == Counter::HiddenHashLinksOut);
// the hidden identity neither searches nor tells of files
constexpr bool speaksOf(Message m, bool hidden) { return !hidden || (m != Message::Searches && m != Message::HashLinks); }

} // namespace mx::octomxmap

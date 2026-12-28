// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] Demo core: the tab "Gnutella" of the Networks page. All data is invented: addresses of the ranges for
// documentation (192.0.2.0/24, 198.51.100.0/24, 203.0.113.0/24), names of free works, made-up names of programs, times
// counted from `now`.
// [maps-3] The typed parts (mx/maps/gnutella_map.h); the numbers from demo::Dice, the same on every system.
#include <QtCore/QDateTime>
#include <QtCore/QLocale>

#include "mock/maps/demo_maps.h"
#include "mock/maps/demo_util.h"

#include "mx/maps/gnutella_map.h"
#include "mx/ui_text.h"

namespace mx::mock {

using namespace mx::gnutmap;
using demo::Dice;

namespace {
// the links of mock_data.cpp, and one that brought answers and was closed since
const QString kFirst = QStringLiteral("192.0.2.44:6346"), kSecond = QStringLiteral("192.0.2.91:6346"),
              kNew = QStringLiteral("198.51.100.200:6346"), kGone = QStringLiteral("203.0.113.37:6346");

MapNode link(const QString &id, const QString &program, Link state, bool tls, qint64 since, int ping, qint64 in, qint64 out, int messagesIn, int messagesOut)
{
    MapNode n;
    n.id = n.address = id;
    n.name = program;
    Node d;
    d.link = state;
    d.tls = tls;
    d.linkedSince = since;
    d.pingMs = ping;
    d.bytesIn = in;
    d.bytesOut = out;
    d.messagesIn = messagesIn;
    d.messagesOut = messagesOut;
    d.deflate = state == Link::Linked;
    d.table = state == Link::Linked ? Table::Current : Table::NotSent;
    n.detail = d;
    return n;
}

NetworkMap demoMap(qint64 now)
{
    NetworkMap m;
    m.nodes << link(kFirst, QStringLiteral("Quillnet/1.2.2 (2022-02-25; GTK2; Linux x86_64)"), Link::Linked, true, now - 8040 * 1000, 38, 4299161, 217088, 9120, 611)
            << link(kSecond, QStringLiteral("Ferngate/6.0.2"), Link::Linked, false, now - 720 * 1000, 121, 317440, 31744, 803, 94)
            << link(kNew, QString(), Link::Connecting, false, 0, -1, 0, 0, 0, 0);

    Dice rng(6346);
    MapRun r;
    r.id = QStringLiteral("1");
    r.subject = QStringLiteral("creative commons");
    r.started = now - 95 * 1000;
    r.ended = now - 21 * 1000;
    r.asked = 3;                                       // the ultrapeers it went to (kGone is closed since); not the users
    const char *const programs[] = {"Brookleaf", "Quillnet", "Ferngate", "Tidewell", "OctoMX"};
    const int perHop[] = {2, 11, 19, 24, 13, 5};       // by hops, 0: the ultrapeer itself
    for (int hops = 0; hops < 6; ++hops)
        for (int i = 0; i < perHop[hops]; ++i) {
            MapStep s;
            // a servent ID: 32 hexadecimal digits
            QString id;
            for (int k = 0; k < 4; ++k) id += QStringLiteral("%1").arg(rng.next(), 8, 16, QLatin1Char('0'));
            s.node = id.toUpper();
            const int via = hops == 0 ? i * 60 : rng.below(100);
            s.from = via < 55 ? kFirst : via < 85 ? kSecond : kGone;
            const bool firewalled = hops > 0 && rng.chance(35), busy = rng.chance(12);
            s.answered = r.started + 400 + hops * 700 + rng.below(6000);
            s.results = 1 + rng.below(4) * rng.below(5);
            Step d;
            d.answer = busy ? Answer::Busy : firewalled ? Answer::Firewalled : Answer::Direct;
            d.hops = hops;
            d.program = QString::fromLatin1(programs[rng.below(5)]);
            d.firewalled = firewalled;
            if (!firewalled) d.address = demo::docAddress(rng.below(762), 6346 + rng.below(900));
            s.detail = d;
            r.results += s.results;
            r.steps << s;
        }
    r.answered = int(r.steps.size());
    for (MapNode &n : m.nodes) {
        int found = 0;
        for (const MapStep &s : std::as_const(r.steps)) found += s.from == n.id ? 1 : 0;
        n.detail.edit<Node>().found = found;
    }
    m.runs << r;

    QByteArray cells(kCells, '\0');
    constexpr int kUsed = 1214;
    for (int i = 0; i < kUsed; ++i) {
        const int at = rng.below(kCells);
        cells[at] = char(cells.at(at) + 1);
    }
    Figures f;
    f.tableSlots = 65536;
    f.tableSlotsUsed = kUsed;
    f.cells = cells;
    f.files = 187;
    f.known = 1412;
    f.wanted = 3;
    m.detail = f;
    return m;
}

MapHistory demoHistory(qint64 now)
{
    MapHistory h;
    constexpr int kValues = 360;
    // by kind (Message), per minute: received, sent
    const struct { int in, out; } perMinute[kMessageKinds] = {{412, 3}, {38, 6}, {4, 1}, {83, 15}, {0, 2}, {11, 7}};
    Dice rng(1214);
    for (int k = 0; k < kMessageKinds; ++k)
        for (const bool in : {true, false}) {
            QList<qint64> v;
            const int each = in ? perMinute[k].in : perMinute[k].out;
            for (int i = 0; i < kValues; ++i) v << (each + rng.below(6)) / 6;
            h.series.insert(int(in ? kCounterIn[k] : kCounterOut[k]), v);
        }
    return h;
}

ServerEntry remembered(const QString &address, const QString &program, int ok, int failed, const QString &last)
{
    ServerEntry e;
    e.net = Net::Gnutella;
    e.id = e.address = address;
    e.name = program;
    e.state = ConnState::Disconnected;
    // [maps-618] the date as the plugin writes it: the system's regional format (gnut_plugin.cpp)
    const QString when = QLocale::system().toString(QDateTime::fromString(last, QStringLiteral("yyyy-MM-dd HH:mm")), QLocale::ShortFormat);
    e.description = MX_TT("%1, last connected %2").arg(MX_TT("%1 / %2").arg(MX_TN("%n ok", "%n ok", ok)).arg(MX_TN("%n failed", "%n failed", failed, "connections"))).user(when);
    e.ownDescription = true;
    return e;
}
} // namespace

DemoNetwork demoGnutella()
{
    DemoNetwork d;
    d.map = demoMap;
    d.history = demoHistory;
    d.servers = {remembered(kGone, QStringLiteral("Quillnet/1.2.3"), 21, 2, QStringLiteral("2026-12-20 18:02")),
                 remembered(QStringLiteral("192.0.2.253:6346"), QStringLiteral("Quillnet/1.2.2"), 36, 5, QStringLiteral("2026-12-20 15:40")),
                 remembered(QStringLiteral("198.51.100.171:6346"), QStringLiteral("Ferngate/6.0.2"), 17, 9, QStringLiteral("2026-12-19 21:13")),
                 remembered(QStringLiteral("203.0.113.90:21117"), QStringLiteral("Quillnet/1.2.3"), 4, 1, QStringLiteral("2026-12-18 09:27"))};
    return d;
}

} // namespace mx::mock

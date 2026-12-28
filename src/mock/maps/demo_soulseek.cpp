// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] Demo core: the tab "Soulseek" of the Networks page. All data is invented: addresses of the ranges for
// documentation (192.0.2.0/24, 198.51.100.0/24, 203.0.113.0/24), names of free works, times counted from `now`.
// [maps-3] The typed parts (mx/maps/soulseek_map.h); the numbers from demo::Dice, the same on every system.
#include "mock/maps/demo_maps.h"
#include "mock/maps/demo_util.h"
#include "mx/maps/soulseek_map.h"
#include "mx/ui_text.h"

#include <QtCore/QSet>

#include <cmath>

namespace mx::mock {

using namespace mx::slskmap;
using demo::Dice;

namespace {
const char kServer[] = "server.example.org:2242";
constexpr qint64 kMinute = 60000;

// 0 to less than 1
double unit(Dice &d) { return double(d.next() >> 8) / double(1 << 24); }

QString inventedUser(Dice &d)
{
    static const char *a[] = {"radio", "paper", "old", "north", "quiet", "pixel", "tape", "blue", "river", "lamp", "cloud", "stone"};
    static const char *b[] = {"hut", "boat", "vinyl", "wind", "cat", "head", "bird", "field", "leaf", "moth"};
    return QString::fromLatin1(a[d.below(12)]) + QString::fromLatin1(b[d.below(10)]) + QString::number(10 + d.below(90));
}

MapNode link(int number, Purpose purpose, const char *user, const char *address, qint64 since, Node d = {})
{
    MapNode n;
    n.id = QStringLiteral("link-%1").arg(number);
    n.name = QString::fromLatin1(user);
    n.address = QString::fromLatin1(address);
    d.kind = purpose == Purpose::Searches ? Kind::Parent : Kind::Connection;
    d.purpose = purpose;
    d.since = since;
    n.detail = d;
    return n;
}

MapRun demoRun(qint64 now)
{
    Dice d(20261224);
    MapRun r;
    r.id = QStringLiteral("search-3");
    r.subject = QStringLiteral("field recordings");
    r.started = now - 2 * kMinute;
    r.ended = r.started + 25000;
    const char *open[] = {"oldvinyl15", "paperboat55", "kiwi17", "pixelcat60"};   // still connected (demoMap)
    // nobody twice, and none of those who are connected for something else
    QSet<QString> taken;
    for (const char *u : {"oldvinyl15", "paperboat55", "kiwi17", "pixelcat60", "radiohut60", "paperboat33", "northwind14", "lampmoth71", "riverbird77", "bluefield22", "stoneleaf48"})
        taken.insert(QString::fromLatin1(u));
    for (int i = 0; i < 109 + 9; ++i) {
        MapStep s;
        if (i < 4) s.node = QString::fromLatin1(open[i]);
        while (s.node.isEmpty() || (i >= 4 && taken.contains(s.node))) s.node = inventedUser(d);
        taken.insert(s.node);
        const double wait = unit(d), files = unit(d), queue = unit(d);
        s.answered = r.started + 400 + qint64(2600 * -std::log(1 - 0.998 * wait) + (i % 17 == 0 ? 6000 * unit(d) : 0));
        // the last 9 had nothing that fits: a step without results, counted, not drawn
        s.results = i < 109 ? 1 + int(60 * files * files * files * files) : 0;
        Step a;
        a.queue = queue < 0.42 ? Queue::FreeSlot : queue < 0.8 ? Queue::Short : Queue::Long;
        const double speed = 40.0 * 1024 * std::pow(600.0, unit(d));
        a.bytesPerSecond = i % 9 == 4 ? qint64(0) : qint64(speed);
        a.waiting = a.queue == Queue::FreeSlot ? 0 : a.queue == Queue::Short ? 1 + d.below(19) : 20 + d.below(300);
        s.detail = a;
        r.results += s.results;
        r.steps << s;
    }
    r.answered = int(r.steps.size());       // a user once (MapSteps); the users are not asked themselves
    r.detail = Run{9, 0};
    return r;
}

NetworkMap demoMap(qint64 now)
{
    NetworkMap m;
    MapNode server;
    server.id = server.address = QString::fromLatin1(kServer);
    Node sd;
    sd.kind = Kind::Server;
    sd.since = now - 3 * 60 * kMinute;
    server.detail = sd;
    m.nodes << server;

    Node pd;
    pd.level = 5;
    m.nodes << link(12, Purpose::Searches, "tapehead", "198.51.100.2:51997", now - 22 * kMinute, pd);
    MapNode top;
    top.id = QStringLiteral("top-of-branch");
    top.name = QStringLiteral("quietriver");
    Node td;
    td.kind = Kind::BranchTop;
    top.detail = td;
    m.nodes << top;

    Node id;
    id.file = QStringLiteral("Rain on a tin roof.flac");
    id.inbound = true;
    Node od;
    od.file = QStringLiteral("Harbour at dawn.flac");
    m.nodes << link(31, Purpose::FileIn, "radiohut60", "198.51.100.176:58638", now - 15 * kMinute, id)
            << link(24, Purpose::FileOut, "paperboat33", "203.0.113.24:16600", now - 35 * kMinute, od);

    using P = Purpose;
    const struct { Purpose purpose; const char *user, *address; bool inbound, server, hidden, claimed; int seconds; } rest[] = {
        {P::AboutFiles, "radiohut60", "198.51.100.176:41522", false, false, true, false, 912},
        {P::AnsweredYou, "oldvinyl15", "198.51.100.204:14297", true, false, false, true, 118},
        {P::AnsweredYou, "paperboat55", "192.0.2.204:33232", true, false, true, true, 117},
        {P::AnsweredYou, "kiwi17", "198.51.100.191:48337", false, true, false, false, 116},
        {P::AnsweredYou, "pixelcat60", "192.0.2.224:30645", true, false, false, true, 112},
        {P::YourAnswer, "northwind14", "198.51.100.177:33366", false, false, true, false, 4},
        {P::YourAnswer, "lampmoth71", "203.0.113.85:2234", true, true, false, false, 2},
        {P::Messages, "riverbird77", "192.0.2.101:36170", true, true, false, false, 41},
        {P::Messages, "bluefield22", "203.0.113.140:2240", true, false, true, false, 19},
        {P::Opening, "stoneleaf48", "", false, false, true, false, 0},
    };
    int number = 40;
    for (const auto &c : rest) {
        Node d;
        d.inbound = c.inbound;
        d.throughServer = c.server;
        d.obfuscated = c.hidden;
        d.claimed = c.claimed;
        m.nodes << link(number++, c.purpose, c.user, c.address, c.seconds ? now - c.seconds * 1000 : 0, d);
    }
    m.runs << demoRun(now);
    Figures f;
    f.userName = QStringLiteral("northwind_demo");
    f.searchSource = slskmap::SearchSource::FromParent;
    f.level = 6;
    f.folders = 14;
    f.files = 187;
    f.reached = true;
    m.detail = f;
    return m;
}

MapHistory demoHistory(qint64 now)
{
    Dice d(42);
    MapHistory h;
    QList<qint64> passed, matched;
    double level = 40;
    for (int i = 0; i < 360; ++i) {          // a parent passes some 40 searches a second on
        level += (42 - level) * 0.06 + (unit(d) - 0.5) * 9;
        passed << qint64(qMax(4.0, level) * h.stepMs / 1000);
        matched << qint64((1.6 + 1.2 * std::sin(i / 25.0) + 1.5 * unit(d)) * h.stepMs / 1000);
    }
    h.series.insert(int(Counter::Passed), passed);
    h.series.insert(int(Counter::Matched), matched);
    return h;
}
}

DemoNetwork demoSoulseek()
{
    DemoNetwork d;
    NetworkStatus st;
    st.state = ConnState::Connected;
    st.statusText = MX_TT("Logged in");      // as SoulseekPlugin::status()
    st.peers = 1;
    d.status = st;
    ServerEntry e;                           // as SoulseekPlugin::servers()
    e.net = Net::Soulseek;
    e.id = e.address = QString::fromLatin1(kServer);
    e.name = MX_TR("Soulseek server");
    e.state = ConnState::Connected;
    e.description = MX_TT("Logged in");
    e.ownName = e.ownDescription = true;
    e.isStatic = true;
    d.servers << e;
    d.map = demoMap;
    d.history = demoHistory;
    return d;
}

} // namespace mx::mock

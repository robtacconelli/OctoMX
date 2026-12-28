// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] Demo core: the tab "Ed3k" of the Networks page. All data is invented: addresses of the ranges for
// documentation (192.0.2.0/24, 198.51.100.0/24, 203.0.113.0/24), names of free works, times counted from `now`.
#include "mock/maps/demo_maps.h"
#include "mock/maps/demo_util.h"

#include "mx/maps/ed3k_map.h"
#include "mx/ui_text.h"

namespace mx::mock {

namespace {
// an ID that looks like one and is the same at every start
QString idOf(int n)
{
    quint64 a = quint64(n) * 0x9e3779b97f4a7c15ull + 0x1234567ull, b = a;
    a = (a ^ (a >> 30)) * 0xbf58476d1ce4e5b9ull;
    b = (b ^ (b >> 27)) * 0x94d049bb133111ebull;
    return QStringLiteral("%1%2").arg(a ^ (a >> 31), 16, 16, QLatin1Char('0')).arg(b ^ (b >> 31), 16, 16, QLatin1Char('0'));
}
QString addressOf(int n) { return demo::docAddress(n, 4662 + (n * 7) % 40); }
constexpr int kIndex = 1, kRelay = 2, kUser = 10, kNode = 100;
constexpr int kBuckets[] = {10, 10, 9, 10, 8, 6, 4, 3, 1, 1};   // contacts by the bits they share with us
constexpr int kContacts = 62;

NetworkMap demoMap(qint64 now)
{
    using namespace ed3kmap;
    constexpr qint64 s = 1000, min = 60 * s;
    NetworkMap m;
    // a connection: its first role (kind) and the part with the others filled by the caller
    const auto open = [&](int n, Kind kind, const char *program, qint64 since, int ms, Node d) {
        MapNode x;
        x.id = idOf(n);
        x.name = QString::fromLatin1(program);
        x.address = addressOf(n);
        d.kind = kind;
        d.open = true;
        d.openSince = now - since - 25 * s;
        d.rttMs = ms;
        x.detail = d;
        return x;
    };
    Node relay, index, user, router;
    relay.relay = relay.router = true;
    index.indexNode = true;
    user.user = true;
    router.router = true;
    m.nodes << open(kRelay, Kind::Relay, "OctoMX 6.13", 112 * min, 44, relay)
            << open(kRelay + 1, Kind::Relay, "Larkspur 2.4", 34 * min, 58, relay)
            << open(kIndex, Kind::IndexNode, "ed3k index 0.4", 130 * min, 31, index);
    const struct { const char *file; int way; bool viaRelay; int minutes, ms; const char *program; } users[] = {
        {"Big Buck Bunny.mkv", 0, false, 40, 131, "OctoMX 6.13"},        {"Big Buck Bunny.mkv", 0, false, 37, 111, "Larkspur 2.4"},
        {"Big Buck Bunny.mkv", 1, false, 13, 110, "OctoMX 6.13"},        {"Sintel.mkv", 0, false, 27, 58, "OctoMX 6.12"},
        {"Elephants Dream.mkv", 2, true, 29, 80, "OctoMX 6.13"},         {"Elephants Dream.mkv", 3, true, 7, 83, "Larkspur 2.3"},
        {"Night on Bald Mountain.flac", 2, false, 4, 21, "OctoMX 6.13"},
    };
    int n = kUser;
    for (const auto &u : users) {
        Node d = user;
        const QString file = QString::fromLatin1(u.file);
        if (u.way < 2) (u.way == 0 ? d.downloads : d.waitsFor) = QStringList{file};
        else (u.way == 2 ? d.upload : d.uploadWaits) = file;
        d.inbound = u.way >= 2;
        if (u.viaRelay) d.introducedBy = idOf(kRelay);
        m.nodes << open(n++, Kind::User, u.program, u.minutes * min, u.ms, d);
    }
    // the routing table: some of its contacts are connected now
    int k = 0;
    for (int bits = 0; bits < int(std::size(kBuckets)); ++bits)
        for (int i = 0; i < kBuckets[bits]; ++i, ++k) {
            MapNode x;
            if (k % 4 == 1) {
                x = open(kNode + k, Kind::Router, k % 3 ? "OctoMX 6.13" : "Larkspur 2.4", (k * 5 % 23) * s, 24 + k * 13 % 160, router);
            } else {
                x.id = idOf(kNode + k);
                x.address = addressOf(kNode + k);
                Node d = router;
                d.kind = Kind::Router;
                x.detail = d;
            }
            Node &d = x.detail.edit<Node>();
            const int check = (k * 17 + 5) % 13;
            // [maps-3] as the plugin writes it: checked or failed, and due 60 minutes after the last check (the view says it)
            const bool failed = check == 0 && k % 4 != 1, due = check < 3 && k % 4 != 1;
            d.table = failed ? TableState::CheckFailed : TableState::Checked;
            d.lastCheck = now - (failed || due ? 65 + k % 40 : 2 + k % 50) * min;
            if (!failed) d.checkDueAt = d.lastCheck + 60 * min;
            const quint64 place = (0x8000000000000000ull | (quint64(k) * 0x1f3d5b79a7c5e311ull >> 1)) >> bits;
            for (int b = 7; b >= 0; --b) x.place += char(place >> (8 * b));
            m.nodes << x;
        }
    Figures f;
    f.reach = Reach::Closed;
    f.reachable = true;
    f.ownId = idOf(0);
    f.ownAddress = QStringLiteral("203.0.113.7:4662");
    f.canStore = true;
    f.filesRead = 171;
    f.filesWaiting = 16;
    f.placesDone = 158;
    f.placesWaiting = 13;
    f.wordsDone = 402;
    f.wordsWaiting = 61;
    f.wordsFailed = 5;
    f.wordsFull = 24;
    m.detail = f;
    return m;
}
} // namespace

DemoNetwork demoEd3k()
{
    DemoNetwork d;
    NetworkStatus st;
    st.state = ConnState::Connected;
    st.statusText = MX_TT("Connected (%1, %2)").arg(typedNoun(kContacts, MX_TR("node"))).arg(typedNoun(1, MX_TR("index node")));
    st.peers = kContacts + 1;
    st.primaryLinks = 1;
    st.firewalled = true;
    st.listenPort = 4662;
    d.status = st;
    // the nodes the user added: the index node is connected, the other one is not
    for (const int n : {kIndex, 90}) {
        ServerEntry e;
        e.id = idOf(n);
        e.address = addressOf(n);
        e.state = n == kIndex ? ConnState::Connected : ConnState::Disconnected;
        e.name = n == kIndex ? QStringLiteral("ed3k index 0.4") : e.id.left(12);
        e.isStatic = true;
        d.servers << e;
    }
    d.map = &demoMap;
    return d;
}

} // namespace mx::mock

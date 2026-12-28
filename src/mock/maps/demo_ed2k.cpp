// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] Demo core: the tab "eD2k" of the Networks page. All data is invented: addresses of the ranges for
// documentation (192.0.2.0/24, 198.51.100.0/24, 203.0.113.0/24), names of free works, times counted from `now`. The one
// exception is the first server, the row of mock_data.cpp that the demo has always shown (three suites compare it).
#include "mock/maps/demo_maps.h"

#include "mx/map_run_log.h"
#include "mx/maps/ed2k_map.h"

namespace mx::mock {

using namespace mx::ed2kmap;

namespace {

enum Can { Obfuscation = 1, LargeFiles = 2, Compression = 4 };
struct Server {
    const char *name, *address;
    ServerState state;
    int answerMs, minutes;               // measured this many minutes ago
    qint64 users, files;
    int fails, can;
    // the last search: rows it sent, those that were new; -1: silent, -3: not asked
    int sent, fresh;
};
// the first three are the rows of mock_data.cpp
const Server kServers[] = {
    {"eMule Security No1", "45.82.80.155:5687", ServerState::LoggedIn, 48, 9, 512341, 98123456, 0, Obfuscation | LargeFiles | Compression, 201, 200},
    {"DonkeyServer No2", "198.51.100.10:4661", ServerState::Connecting, 124, 14, 21400, 3900000, 1, LargeFiles, 40, 12},
    {"GrupoTS Server", "203.0.113.5:4232", ServerState::Answers, 71, 2, 241800, 52900000, 0, Obfuscation | LargeFiles, 97, 44},
    {"Nordlicht", "203.0.113.24:4661", ServerState::Answers, 36, 6, 96120, 18400000, 0, Obfuscation | LargeFiles, 80, 31},
    {"Mistral", "192.0.2.198:4661", ServerState::Answers, 92, 1, 58300, 9100000, 0, LargeFiles, 51, 17},
    {"Tramontana", "203.0.113.179:4661", ServerState::Answers, 63, 3, 12900, 2700000, 0, Obfuscation | LargeFiles, 22, 8},
    {"Sierra Norte", "192.0.2.135:4661", ServerState::Answers, 210, 11, 8200, 1200000, 0, LargeFiles, 14, 3},
    {"Night Owl", "198.51.100.189:4661", ServerState::Answers, 335, 13, 1450, 210000, 0, 0, 6, 0},
    {"Kiosk 24", "198.51.100.80:4661", ServerState::Answers, 158, 8, 640, 88000, 0, LargeFiles, -1, 0},
    {"Campus Relay", "198.51.100.221:4661", ServerState::NoAnswer, -1, 0, 4100, 600000, 3, 0, -3, 0},
    {"Lighthouse", "203.0.113.191:4661", ServerState::NoAnswer, -1, 0, 29800, 700000, 5, 0, -3, 0},
    {"", "192.0.2.61:4242", ServerState::NotAsked, -1, 0, 0, 0, 0, 0, -3, 0},
};

NetworkMap mapAt(qint64 now)
{
    NetworkMap m;
    MapRun run;
    run.id = QStringLiteral("1");
    run.subject = QStringLiteral("open movie");
    run.started = now - 150000;
    run.ended = now - 118000;
    qint64 turn = run.started;
    MapSteps steps;
    for (const Server &s : kServers) {
        MapNode n;
        n.id = n.address = QString::fromLatin1(s.address);
        n.name = QString::fromLatin1(s.name);
        Node d;
        d.state = s.state;
        d.statusAnswerMs = s.answerMs;
        if (s.answerMs >= 0) d.lastStatusAnswer = now - qint64(s.minutes) * 60000 - 20000;
        if (s.files) d.files = s.files;
        if (s.users) d.users = s.users;
        d.failedLogins = s.fails;
        d.obfuscation = s.can & Obfuscation;
        d.largeFiles = s.can & LargeFiles;
        d.compression = s.can & Compression;
        if (s.state == ServerState::LoggedIn) {
            d.loggedInSince = now - (3 * 3600 + 12 * 60 + 5) * qint64(1000);
            d.lowIdUsers = 201877;
            d.softFiles = 5000;
            d.hardFiles = 20000;
            d.version = QStringLiteral("17.15");
        }
        n.detail = d;
        m.nodes << n;

        if (s.sent == -3) continue;   // it gave no answer to the status request: not asked in a search
        Step k;
        k.overTcp = k.more = s.state == ServerState::LoggedIn;
        turn += 1000;
        steps.heard(n.id, run.started);
        MapStep *st = steps.ask(n.id, turn);
        k.state = StepState::Asked;
        if (s.sent >= 0) {
            st = steps.answer(n.id, turn + s.answerMs);
            k.sent = s.sent;
            k.state = StepState::Answered;
            st->results = s.fresh;
            run.results += s.fresh;
        }
        st->detail = k;
    }
    steps.writeTo(run);
    m.runs << run;
    Figures f;
    f.loggedIn = true;
    f.offered = 142;
    f.waiting = 37;
    f.tooLarge = 8;
    f.limit = 5000;
    f.perPacket = 200;
    f.packetEveryMs = 60000;
    f.nextPacket = now + 38000;
    m.detail = f;
    return m;
}

} // namespace

DemoNetwork demoEd2k()
{
    DemoNetwork d;
    for (const Server &s : kServers) {
        if (&s - kServers < 3) continue;
        ServerEntry e;
        e.net = Net::ED2K;
        e.id = e.address = QString::fromLatin1(s.address);
        e.name = *s.name ? QString::fromLatin1(s.name) : e.address;   // as the plugin names a server without a name
        e.state = ConnState::Disconnected;
        e.users = s.users ? s.users : -1;
        e.files = s.files ? s.files : -1;
        e.pingMs = s.answerMs;
        d.servers << e;
    }
    d.map = &mapAt;
    return d;
}

} // namespace mx::mock

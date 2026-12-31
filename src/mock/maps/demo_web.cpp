// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] Demo core: the tab "Web" of the Networks page. All data is invented: addresses of the names for
// documentation (*.example), names of free works, times counted from `now`.
// [maps-2] Typed as the plugin's map (mx/maps/web_map.h).
#include "mock/maps/demo_maps.h"

#include "mx/maps/web_map.h"
#include "mx/ui_text.h"

#include <QtCore/QUrl>

namespace mx::mock {

namespace {
using namespace mx::webmap;

struct DemoIndex {
    const char *id, *name, *address;
    State state;
    int answerMs, lastCount;     // -1 = none
    int heardMin;                // minutes since its last good answer
    // the last search: ms after its start (asked < 0: not asked), its results, and those no other index had
    int asked, first, ended, results, only;
    bool more;
    NotAsked noReason;
    int seed;                    // the pattern of its last day
};
constexpr DemoIndex kIndexes[] = {
    {"open-shelf", "Open Shelf", "https://openshelf.example/", State::Answers, 1480, 54, 4, 40, 420, 1900, 54, 48, false, NotAsked::None, 3},
    {"torrent-library", "Torrent Library", "https://library.example/", State::Answers, 460, 100, 4, 30, 310, 780, 100, 61, true, NotAsked::None, 5},
    {"free-swarm", "Free Swarm", "https://freeswarm.example/", State::Answers, 230, 63, 4, 20, 190, 260, 63, 22, false, NotAsked::None, 7},
    {"seed-finder", "Seed Finder", "https://seedfinder.example/", State::Answers, 700, 40, 4, 40, 640, 1340, 40, 9, true, NotAsked::None, 11},
    {"distro-tracker", "Distro Tracker", "https://distros.example/", State::Answers, 1090, 0, 4, 30, 1120, 1120, 0, 0, false, NotAsked::None, 13},
    {"old-harbour", "Old Harbour", "https://harbour.example/", State::Fails, -1, 12, 190, 30, 0, 2580, 0, 0, false, NotAsked::None, 2},
    {"anime-corner", "Anime Corner", "https://anime.example/", State::Answers, 350, 5, 11, -1, 0, 0, 0, 0, false, NotAsked::WrongKind, 17},
    {"second-hand", "Second Hand Index", "https://secondhand.example/", State::Off, -1, -1, 0, -1, 0, 0, 0, 0, false, NotAsked::SwitchedOff, 0},
    {"my-index", "My Index", "https://index.example/", State::Fails, -1, 8, 300, -1, 0, 0, 0, 0, false, NotAsked::WaitsAfterFailure, 1},
};
constexpr qint64 kMin = 60 * 1000;

NetworkMap webDemoMap(qint64 now)
{
    NetworkMap m;
    const qint64 started = now - 4 * kMin;
    MapRun run;
    run.id = QStringLiteral("1");
    run.subject = QStringLiteral("open movie");
    run.started = started;
    for (const DemoIndex &d : kIndexes) {
        const bool harbour = d.state == State::Fails && d.asked >= 0;
        const TypedText why = harbour ? MX_TT("HTTP %1, refused by the site's bot protection").num(403)
                                      : MX_TT("timed out, not reachable from this connection");
        MapNode n;
        Node nd;
        n.id = QString::fromLatin1(d.id);
        nd.state = d.state;
        n.name = QString::fromLatin1(d.name);
        n.address = QString::fromLatin1(d.address);
        nd.lastAnswerMs = d.answerMs;
        nd.lastGoodAnswer = d.state == State::Off ? 0 : now - d.heardMin * kMin;
        // a day in fields: a failure now and then, OctoMX was closed for some hours of the night
        for (int i = 0; i < kFields && d.seed > 0; ++i) {
            if (i >= 21 && i < 33) continue;
            const bool late = d.state == State::Fails && i >= kFields - (harbour ? 6 : 10);
            const bool fails = late || (d.seed <= 2 ? i % (d.seed + 3) == 1 : i % (d.seed * 4) == d.seed);
            if (!late) nd.answered[i] = quint8(1 + i % 2);
            if (fails) nd.failed[i] = 1;
            if (fails && d.seed <= 2) nd.answered[i] = 0;
        }
        nd.lastCount = d.lastCount;
        const qint64 next = now + (harbour ? 2 : 12) * kMin;
        if (d.state == State::Fails) {
            nd.why = MapReason{why};
            nd.nextTry = next;
        }
        n.detail = nd;
        m.nodes << n;

        MapStep s;
        Step sd;
        s.node = n.id;
        sd.name = n.name;
        if (d.asked < 0) {
            sd.state = StepState::NotAsked;
            sd.notAsked = d.noReason;
            if (d.noReason == NotAsked::WaitsAfterFailure) sd.nextTry = next;
        } else {
            ++run.asked;
            sd.state = harbour ? StepState::Failed : d.results > 0 ? StepState::Found : StepState::Nothing;
            s.heardOf = started;
            s.asked = started + d.asked;
            s.answered = harbour ? 0 : started + d.first;
            s.results = d.results;
            sd.ended = started + d.ended;
            if (d.results > 0) sd.onlyHere = d.only;
            if (d.id == QLatin1String("open-shelf")) sd.noHash = 6;
            sd.more = d.more;
            if (harbour) {
                sd.why = MapReason{why};
                sd.fail = Fail::Protected;
            } else {
                ++run.answered;
            }
            run.ended = qMax(run.ended, started + d.ended);
        }
        s.detail = sd;
        run.steps << s;
    }
    run.results = 193;
    m.runs << run;
    Figures f;
    f.dayFrom = (fieldOf(now) - kFields + 1) * kFieldMs;
    f.countsSince = now - 26 * 60 * kMin;
    m.detail = f;
    return m;
}
} // namespace

DemoNetwork demoWeb()
{
    DemoNetwork d;
    for (const DemoIndex &i : kIndexes) {
        ServerEntry e;
        e.id = QString::fromLatin1(i.id);
        e.name = QString::fromLatin1(i.name);
        e.address = QString::fromLatin1(i.address);
        e.state = i.state == State::Off ? ConnState::Disconnected : i.state == State::Fails ? ConnState::Error : ConnState::Connected;
        e.pingMs = i.answerMs;
        // [webtext-618] the state words of the row as WebSearchPlugin::servers() writes them: the index's host name, the
        // count of its last search, why it fails (the words of webDemoMap); a text of ours with the host as an outside value
        TypedText desc = TypedText::outside(QUrl(e.address).host());
        if (i.lastCount >= 0) desc = MX_TT("%1, %2 last search").arg(desc).arg(typedNoun(i.lastCount, MX_TR("result")));
        if (i.state == State::Fails)
            desc = MX_TT("%1 (%2)").arg(desc).arg(i.asked >= 0 ? MX_TT("HTTP %1, refused by the site's bot protection").num(403)
                                                               : MX_TT("timed out, not reachable from this connection"));
        e.description = desc;
        e.ownDescription = true;
        e.isStatic = e.id == QLatin1String("my-index");   // a definition the user installed
        // [maps-618] why Remove can take it or not, as the plugin says it: the built-in ones, one of them changed by a
        // file of the user, one in providers.json, one in a file of several indexes, and the installed one
        const QLatin1StringView id(i.id);
        e.removeReason = e.isStatic ? RemoveReason::Removable
                         : id == QLatin1String("second-hand") ? RemoveReason::BuiltInChangedByAFile
                         : id == QLatin1String("old-harbour") ? RemoveReason::InMainFile
                         : id == QLatin1String("anime-corner") ? RemoveReason::SharesItsFile
                                                               : RemoveReason::BuiltIn;
        e.removeFile = e.isStatic ? QStringLiteral("my-index.json")
                       : id == QLatin1String("second-hand") ? QStringLiteral("second-hand.json")
                       : id == QLatin1String("old-harbour") ? QStringLiteral("providers.json")
                       : id == QLatin1String("anime-corner") ? QStringLiteral("anime and more.json")
                                                             : QString();
        d.servers << e;
    }
    d.map = webDemoMap;
    return d;
}

} // namespace mx::mock

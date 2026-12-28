// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-2] The parts of a map (src/api/mx/network_map.h, mx/map_detail.h): what a network adds is read back only under
// its own type, a map in which one value changed is another map, the hub's cut to the limits, and which map is which.
// Every header of a network is included, so each of its structs compiles with MX_MAP_FIELDS listing every member.
#include <QtCore/QThread>
#include <QtTest/QtTest>

#include "mock/maps/demo_maps.h"
#include "mx/map_run_log.h"
#include "mx/network_map.h"
#include "mx/maps/bittorrent_map.h"
#include "mx/maps/ed2k_map.h"
#include "mx/maps/ed3k_map.h"
#include "mx/maps/gnutella_map.h"
#include "mx/maps/http_map.h"
#include "mx/maps/i2p_map.h"
#include "mx/maps/kad_map.h"
#include "mx/maps/octomx_map.h"
#include "mx/maps/rats_map.h"
#include "mx/maps/soulseek_map.h"
#include "mx/maps/web_map.h"

using namespace mx;

namespace {
// every part of every network (each struct with MX_MAP_FIELDS in src/api/mx/maps/*.h). For each: every member is in
// its MX_MAP_FIELDS, it can be a MapDetail, and the limits know every member type (mapfields::over and cut are made
// for it). The row everyPartIsListed reads the headers and fails when a part is missing here
#define MX_EVERY_PART(X)                                                                                            \
    X(btmap::Node) X(btmap::Run) X(btmap::Table) X(btmap::Figures)                                                   \
    X(ed2kmap::Node) X(ed2kmap::Step) X(ed2kmap::Figures)                                                            \
    X(ed3kmap::Node) X(ed3kmap::Figures)                                                                             \
    X(gnutmap::Node) X(gnutmap::Step) X(gnutmap::Figures)                                                            \
    X(httpmap::Node)                                                                                                 \
    X(i2pmap::Node) X(i2pmap::Router) X(i2pmap::Figures)                                                             \
    X(kadmap::Node) X(kadmap::Step) X(kadmap::Run) X(kadmap::Zone) X(kadmap::Figures)                                \
    X(octomxmap::Node) X(octomxmap::Figures)                                                                         \
    X(ratsmap::Node) X(ratsmap::Step) X(ratsmap::Figures)                                                            \
    X(slskmap::Node) X(slskmap::Step) X(slskmap::Run) X(slskmap::Figures)                                            \
    X(webmap::Node) X(webmap::Step) X(webmap::Figures)

template<class T>
constexpr bool checkedPart()
{
    static_assert(isMapPart<T> && everyFieldListed<T>());
    // the limits reach every member: this does not build for a member type they do not know
    using Over = decltype(mapfields::over(std::declval<const T &>()));
    using Cut = decltype(mapfields::cut(std::declval<T &>()));
    static_assert(std::is_same_v<Over, bool> && std::is_void_v<Cut>);
    return true;
}
#define MX_CHECK_PART(T) static_assert(checkedPart<T>());
MX_EVERY_PART(MX_CHECK_PART)
#undef MX_CHECK_PART
static_assert(checkedPart<MapNode>() && checkedPart<MapStep>() && checkedPart<MapRun>());
static_assert(std::tuple_size_v<decltype(std::declval<const NetworkMap &>().fields())> + 1 == mapFieldCount<NetworkMap>(),
              "NetworkMap compares every member but taken");
static_assert(!isMapPart<int> && !isMapPart<QString> && !isMapPart<MapDetail> && isMapPart<kadmap::Node>);

// the key of each type is its own (mx/map_detail.h, keyOf): a part made as A is read as A, and as no other type
template<class A, class... All>
bool readOnlyAsItself()
{
    const MapDetail d = A{};
    return d.get<A>() && ((std::is_same_v<A, All> || !d.get<All>()) && ...);
}
template<class... All>
QStringList typesReadAsAnother(const QStringList &names)
{
    QStringList wrong;
    int i = 0;
    ((readOnlyAsItself<All, All...>() ? void() : void(wrong << names.value(i)), ++i), ...);
    return wrong;
}

QStringList listedParts()
{
    QStringList l;
#define MX_NAME_PART(T) l << QStringLiteral(#T);
    MX_EVERY_PART(MX_NAME_PART)
#undef MX_NAME_PART
    return l;
}

MapNode kadNode(const QString &id, kadmap::Age age)
{
    MapNode n;
    n.id = n.address = id;
    kadmap::Node k;
    k.age = age;
    k.idHex = QStringLiteral("00112233445566778899aabbccddeeff");
    k.version = 9;
    n.detail = k;
    return n;
}

NetworkMap kadMap()
{
    NetworkMap m;
    m.id = mapIdOf(Net::Kad);
    m.nodes << kadNode(QStringLiteral("192.0.2.1:4672"), kadmap::Age::Over2Hours)
            << kadNode(QStringLiteral("198.51.100.7:4672"), kadmap::Age::NotChecked);
    MapRun r;
    r.id = QStringLiteral("1208");
    r.subject = QStringLiteral("Sample Show - Episode 3");
    r.detail = kadmap::Run{kadmap::RunKind::Search};
    MapStep s;
    s.node = QStringLiteral("203.0.113.9:4672");
    s.asked = 1000;
    s.detail = kadmap::Step{kadmap::StepState::Asked, 8, 0};
    r.steps << s;
    m.runs << r;
    kadmap::Figures f;
    f.users = 418000;
    kadmap::Zone z;
    z.level = 4;
    z.contacts[int(kadmap::Age::Over2Hours)] = 3;
    f.zones << z;
    m.detail = f;
    return m;
}
} // namespace

class TstNetworkMap : public QObject {
    Q_OBJECT
private slots:
    // a part added to a header of src/api/mx/maps is listed in MX_EVERY_PART, so the checks above cover it
    void everyPartIsListed()
    {
        const QDir dir(QStringLiteral(QT_TESTCASE_SOURCEDIR "/../../src/api/mx/maps"));
        const QStringList headers = dir.entryList({QStringLiteral("*_map.h")}, QDir::Files, QDir::Name);
        QCOMPARE(headers.size(), 11);
        QStringList found;
        const QRegularExpression ns(QStringLiteral("^namespace mx::(\\w+)"), QRegularExpression::MultilineOption);
        const QRegularExpression part(QStringLiteral("MX_MAP_FIELDS\\((\\w+)"));
        for (const QString &h : headers) {
            QFile f(dir.filePath(h));
            QVERIFY(f.open(QIODevice::ReadOnly));
            const QString text = QString::fromUtf8(f.readAll());
            const QString space = ns.match(text).captured(1);
            QVERIFY2(!space.isEmpty(), qPrintable(h));
            for (auto it = part.globalMatch(text); it.hasNext();) found << space + QStringLiteral("::") + it.next().captured(1);
        }
        found.sort();
        QStringList listed = listedParts();
        listed.sort();
        QCOMPARE(found, listed);
    }

    void aPartIsReadOnlyUnderItsOwnType()
    {
        MapNode n = kadNode(QStringLiteral("192.0.2.1:4672"), kadmap::Age::Over1Hour);
        QVERIFY(n.detail.get<kadmap::Node>());
        QCOMPARE(n.detail.get<kadmap::Node>()->age, kadmap::Age::Over1Hour);
        QCOMPARE(n.detail.get<kadmap::Step>(), nullptr);       // another struct of the same network
        QCOMPARE(n.detail.get<ratsmap::Node>(), nullptr);      // the node of another network
        const MapNode none;
        QVERIFY(none.detail.isEmpty());
        QCOMPARE(none.detail.get<kadmap::Node>(), nullptr);
    }

    void oneChangedValueMakesAnotherMap_data()
    {
        QTest::addColumn<int>("what");
        for (int i = 0; i < 9; ++i) QTest::addRow("%d", i) << i;
    }
    void oneChangedValueMakesAnotherMap()
    {
        QFETCH(int, what);
        const NetworkMap before = kadMap();
        NetworkMap after = kadMap();
        QCOMPARE(after, before);                                // made apart: equal by value
        switch (what) {
        case 0: after.detail.edit<kadmap::Figures>().users = 418001; break;               // one figure
        case 1: after.detail.edit<kadmap::Figures>().zones[0].contacts[1] = 4; break;      // one number of a zone
        case 2: after.nodes[1].detail.edit<kadmap::Node>().version = 8; break;           // a value of one node
        case 3: after.nodes[0].name = QStringLiteral("Sample Node"); break;
        case 4: after.runs[0].steps[0].detail.edit<kadmap::Step>().reached = 1200; break;
        case 5: after.runs[0].detail = kadmap::Run{kadmap::RunKind::PublishWord}; break;
        case 6: after.runs[0].steps[0].answered = 1100; break;
        case 7: after.detail = MapDetail(); break;                                       // the figures gone
        case 8: after.nodes[0].detail = ratsmap::Node(); break;                          // a part of another network
        }
        QVERIFY(after != before);
        after.taken = 12345;                                    // when it was read is no change
        QVERIFY(after != before);
    }

    void whenItWasReadIsNoChange()
    {
        NetworkMap a = kadMap(), b = kadMap();
        a.taken = 1000;
        b.taken = 2000;
        QCOMPARE(a, b);
    }

    void aCopyIsSharedUntilItIsChanged()
    {
        const NetworkMap one = kadMap();
        NetworkMap two = one;
        const kadmap::Node *shared = one.nodes.first().detail.get<kadmap::Node>();
        QCOMPARE(two.nodes.first().detail.get<kadmap::Node>(), shared);   // the same struct
        two.nodes.first().detail.edit<kadmap::Node>().version = 7;
        QCOMPARE(one.nodes.first().detail.get<kadmap::Node>()->version, quint8(9));
        QCOMPARE(two.nodes.first().detail.get<kadmap::Node>()->version, quint8(7));
        QCOMPARE(one.nodes.first().detail.get<kadmap::Node>(), shared);
    }

    void withinTheLimitsNothingIsCopied()
    {
        NetworkMap m = kadMap();
        const NetworkMap kept = m;                              // shares its lists with m, as a plugin's copy does
        QVERIFY(!clampToLimits(m));
        QVERIFY(m.nodes.constData() == kept.nodes.constData());
        QVERIFY(m.runs.constData() == kept.runs.constData());
    }

    void overTheLimitsIsCutAndCounted()
    {
        NetworkMap m = kadMap();
        m.nodesLeftOut = 10;
        while (m.nodes.size() < kMapMaxNodes + 3) m.nodes << kadNode(QStringLiteral("192.0.2.%1:4672").arg(m.nodes.size() % 250), kadmap::Age::Under1Hour);
        m.nodes[5].name = QString(kMapTextMax + 50, QLatin1Char('x'));
        MapRun &r = m.runs.first();
        r.subject = QString(kMapTextMax + 1, QLatin1Char('y'));
        r.stepsLeftOut = 2;
        while (r.steps.size() < kMapMaxSteps + 7) r.steps << r.steps.first();
        const MapRun extra = m.runs.first();
        while (m.runs.size() < kMapMaxRuns + 4) m.runs << extra;
        m.runs.last().id = QStringLiteral("the oldest");
        QVERIFY(clampToLimits(m));
        QCOMPARE(m.nodes.size(), kMapMaxNodes);
        QCOMPARE(m.nodesLeftOut, 10 + 3);
        QCOMPARE(m.nodes.at(5).name, QString(kMapTextMax, QLatin1Char('x')));
        QCOMPARE(m.runs.size(), kMapMaxRuns);
        QVERIFY(m.runs.last().id != QStringLiteral("the oldest"));
        QCOMPARE(m.runs.first().steps.size(), kMapMaxSteps);
        QCOMPARE(m.runs.first().stepsLeftOut, 2 + 7);
        QCOMPARE(m.runs.first().subject, QString(kMapTextMax, QLatin1Char('y')));
        QVERIFY(!clampToLimits(m));                             // once is enough
    }

    // the texts, byte arrays and lists of the common part and of every typed part are cut too: what a writer let through
    // is bounded all the same. Only what is over is copied; a node within them keeps sharing its part
    void everyPartIsCutToTheLimits()
    {
        NetworkMap m = kadMap();
        const QString longText = QString(kMapTextMax + 40, QLatin1Char('n'));
        m.nodes[0].id = longText;
        m.nodes[0].address = longText;
        m.nodes[0].place = QByteArray(kMapMaxBytes + 1, 'p');
        m.nodes[1].detail.edit<kadmap::Node>().idHex = QStringLiteral("\u202E") + longText;   // a turn of direction too
        ed3kmap::Node e;
        e.introducedBy = longText;
        for (int i = 0; i < kMapMaxList + 5; ++i) e.downloads << longText;
        for (int i = 0; i < kMapMaxList + 1; ++i) e.waitsFor << QStringLiteral("w");   // only too many
        MapNode third;
        third.id = QStringLiteral("203.0.113.30:4662");
        third.detail = e;
        m.nodes << third;
        MapNode fourth = kadNode(QStringLiteral("203.0.113.40:4672"), kadmap::Age::Under1Hour);
        m.nodes << fourth;
        m.runs[0].steps[0].from = longText;
        m.runs[0].target = QByteArray(kMapMaxBytes + 3, 't');
        gnutmap::Figures g;
        g.cells = QByteArray(kMapMaxBytes * 2, char(1));
        m.detail = g;
        const MapDetail plugins = m.nodes[2].detail;           // the plugin's copy shares the part
        QVERIFY(clampToLimits(m));
        const QString cut(kMapTextMax, QLatin1Char('n'));
        QCOMPARE(m.nodes[0].id, cut);
        QCOMPARE(m.nodes[0].address, cut);
        QCOMPARE(m.nodes[0].place.size(), kMapMaxBytes);
        QCOMPARE(m.nodes[1].detail.get<kadmap::Node>()->idHex, cut);   // through mapText: the turn is gone
        const ed3kmap::Node *e2 = m.nodes[2].detail.get<ed3kmap::Node>();
        QVERIFY(e2);
        QCOMPARE(e2->introducedBy, cut);
        QCOMPARE(e2->downloads.size(), kMapMaxList);
        QCOMPARE(e2->downloads.first(), cut);
        QCOMPARE(e2->downloads.last(), cut);
        QCOMPARE(e2->waitsFor.size(), kMapMaxList);
        QCOMPARE(m.nodes[3].detail.get<kadmap::Node>(), fourth.detail.get<kadmap::Node>());   // within: not copied
        QCOMPARE(m.runs[0].steps[0].from, cut);
        QCOMPARE(m.runs[0].target.size(), kMapMaxBytes);
        QCOMPARE(m.detail.get<gnutmap::Figures>()->cells.size(), kMapMaxBytes);
        QCOMPARE(m.nodes.size(), 4);                            // cut, not left out
        QCOMPARE(m.nodesLeftOut, 0);
        QVERIFY(!clampToLimits(m));                             // once is enough
        // a part shared with the plugin keeps its whole values there: the cut works on a copy
        QCOMPARE(plugins.get<ed3kmap::Node>()->downloads.size(), kMapMaxList + 5);
    }

    void partOfGivesThePartOrDefaults()
    {
        const MapNode n = kadNode(QStringLiteral("192.0.2.1:4672"), kadmap::Age::Over1Hour);
        QCOMPARE(&partOf<kadmap::Node>(n.detail), n.detail.get<kadmap::Node>());   // the part itself, no copy
        QCOMPARE(partOf<kadmap::Node>(n.detail).age, kadmap::Age::Over1Hour);
        const MapDetail none, other = ratsmap::Node();
        QVERIFY(partOf<kadmap::Node>(none) == kadmap::Node());
        QVERIFY(partOf<kadmap::Node>(other) == kadmap::Node());   // a part of another network
        QCOMPARE(&partOf<kadmap::Node>(none), &partOf<kadmap::Node>(other));   // one T of defaults
        QCOMPARE(partOf<kadmap::Node>(none).age, kadmap::Age::None);
    }

    // [maps-2] the type of a part is told by the address of a static of keyOf<T>() (mx/map_detail.h): one per type only
    // while every library is a static one. Parts made in another library (mxmock, as the plugins are) are read here,
    // in the test's own code, under their type; tst_kad_map and tst_rats_map do the same with the plugins' parts
    void oneKeyInEveryLibrary()
    {
        const NetworkMap kad = mock::demoNetwork(mapIdOf(Net::Kad)).map(1700000000000);
        QVERIFY(!kad.nodes.isEmpty() && !kad.runs.isEmpty());
        QVERIFY(kad.detail.get<kadmap::Figures>());
        QVERIFY(kad.nodes.first().detail.get<kadmap::Node>());
        QVERIFY(kad.runs.first().detail.get<kadmap::Run>());
        const NetworkMap rats = mock::demoNetwork(mapIdOf(Net::Rats)).map(1700000000000);
        QVERIFY(!rats.nodes.isEmpty());
        QVERIFY(rats.detail.get<ratsmap::Figures>());
        QVERIFY(rats.nodes.first().detail.get<ratsmap::Node>());
        QCOMPARE(rats.nodes.first().detail.get<kadmap::Node>(), nullptr);
        // and equal parts of two libraries are equal
        MapNode mine = kad.nodes.first();
        mine.detail = *kad.nodes.first().detail.get<kadmap::Node>();   // a copy made here
        QVERIFY(mine.detail.get<kadmap::Node>() != kad.nodes.first().detail.get<kadmap::Node>());
        QCOMPARE(mine, kad.nodes.first());
    }

    // [maps-2] every type of part has a key of its own, in this program as it is linked (a linker that folds equal data
    // would give two types one key: mx/map_detail.h, keyOf)
    void everyTypeHasAKeyOfItsOwn()
    {
#define MX_PART_TYPE(T) T,
        const QStringList wrong =
            typesReadAsAnother<MX_EVERY_PART(MX_PART_TYPE) MapNode, MapStep, MapRun>(listedParts() << QStringLiteral("MapNode")
                                                                                     << QStringLiteral("MapStep") << QStringLiteral("MapRun"));
#undef MX_PART_TYPE
        QCOMPARE(wrong, QStringList());
    }

    // [maps-2] the rule of a text of others (mx/map_limits.h, mapText): real names come out as they are
    void realNamesStayAsTheyAre_data()
    {
        QTest::addColumn<QString>("name");
        QTest::addRow("Persian, a zero width non-joiner") << QStringLiteral("\u062E\u0627\u0646\u0647\u200C\u0647\u0627");
        QTest::addRow("Persian, a sentence") << QStringLiteral("\u0645\u06CC\u200C\u062E\u0648\u0627\u0647\u0645 \u0628\u0631\u0648\u0645");
        QTest::addRow("Hindi, a zero width joiner") << QStringLiteral("\u0930\u093E\u091C\u0947\u0928\u094D\u200D\u0926\u094D\u0930");
        QTest::addRow("Hindi") << QStringLiteral("\u0939\u093F\u0928\u094D\u0926\u0940");
        QTest::addRow("Hindi, a joiner after a virama") << QStringLiteral("\u0915\u094D\u200D\u0937");
        QTest::addRow("Malayalam, a chillu inside a word") << QStringLiteral("\u0D05\u0D35\u0D7B\u0D28\u0D4D\u200D\u0D2E");
        QTest::addRow("Malayalam, a chillu at the end of words")
            << QStringLiteral("\u0D05\u0D35\u0D28\u0D4D\u200D \u0D35\u0D28\u0D4D\u0D28\u0D41 \u0D05\u0D35\u0D7E\u0D15\u0D4D\u200D");
        QTest::addRow("Persian, a non-joiner after a mark") << QStringLiteral("\u0645\u06CC\u0651\u200C\u0634\u0648\u062F");
        QTest::addRow("an OctoMX room id") << QStringLiteral("room:~AGEAYgBjAC0AZQB4AGEAbQBwAGwAZQ");
        QTest::addRow("Vietnamese") << QStringLiteral("Nguy\u1EC5n Th\u1ECB \u00C1nh");
        QTest::addRow("Vietnamese, two marks apart") << QStringLiteral("Nguye\u0302\u0303n");
        QTest::addRow("Thai") << QStringLiteral("\u0E2A\u0E27\u0E31\u0E2A\u0E14\u0E35\u0E04\u0E23\u0E31\u0E1A \u0E19\u0E49\u0E33");
        QTest::addRow("Hebrew with points and an accent")
            << QStringLiteral("\u05D1\u05B0\u05BC\u05E8\u05B5\u05D0\u05E9\u05C1\u05B4\u0596\u05D9\u05EA");
        QTest::addRow("Arabic") << QStringLiteral("\u0645\u062D\u0645\u062F");
        QTest::addRow("Arabic with its marks") << QStringLiteral("\u0645\u064F\u062D\u064E\u0645\u0651\u064E\u062F");
        QTest::addRow("an emoji family") << QStringLiteral("\U0001F468\u200D\U0001F469\u200D\U0001F467\u200D\U0001F466");
        QTest::addRow("emoji with a skin tone and a flag") << QStringLiteral("\U0001F44B\U0001F3FD \U0001F1EE\U0001F1F9 \u2764\uFE0F");
        QTest::addRow("Korean") << QStringLiteral("\uAE40\uBBFC\uC900");
        QTest::addRow("Japanese") << QStringLiteral("\u5C71\u7530 \u592A\u90CE \u3084\u307E\u3060");
        QTest::addRow("Russian") << QStringLiteral("\u0418\u0432\u0430\u043D \u041F\u0435\u0442\u0440\u043E\u0432");
        QTest::addRow("plain") << QStringLiteral("Sample Show - Episode 3 (2024) [x264].mkv");
    }
    void realNamesStayAsTheyAre()
    {
        QFETCH(QString, name);
        QVERIFY(isMapText(name));
        const QString out = mapText(name);
        QCOMPARE(out, name);
        QVERIFY(out.constData() == name.constData());           // not even copied
    }

    // [maps-2] what the rule takes away, and what the text is after it
    void theRuleOfATextOfOthers_data()
    {
        QTest::addColumn<QString>("text");
        QTest::addColumn<QString>("after");
        QTest::addRow("controls and line breaks") << QStringLiteral("a\tb\nc\rd\u0085e\u2028f\u2029g\u007Fh") << QStringLiteral("abcdefgh");
        QTest::addRow("turns of direction") << QStringLiteral("evil\u202Etxt.exe\u2066\u200F") << QStringLiteral("eviltxt.exe");
        QTest::addRow("a joiner at the start and the end") << QStringLiteral("\u200Dab\u200C") << QStringLiteral("ab");
        QTest::addRow("joiners one after the other") << QStringLiteral("a\u200D\u200D\u200Cb") << QStringLiteral("a\u200Db");
        QTest::addRow("a joiner beside a space") << QStringLiteral("a \u200Db c\u200C d") << QStringLiteral("a b c d");
        QTest::addRow("a joiner after a mark and before a space stays")
            << QStringLiteral("\u0D28\u0D4D\u200D \u0D28\u0D4D\u200D\u200D") << QStringLiteral("\u0D28\u0D4D\u200D \u0D28\u0D4D\u200D");
        QTest::addRow("other spaces") << QStringLiteral("a\u00A0b\u3000c\u2003d") << QStringLiteral("a b c d");
        QTest::addRow("spaces at the ends and in a row") << QStringLiteral("  a \u00A0 \u3000b  ") << QStringLiteral("a b");
        QTest::addRow("private use") << (QStringLiteral("a\uE000b") + QString::fromUcs4(U"\U000F0000") + QStringLiteral("c"))
                                     << QStringLiteral("abc");
        QTest::addRow("noncharacters") << (QStringLiteral("a\uFDD0b\uFFFEc") + QString::fromUcs4(U"\U0001FFFF") + QStringLiteral("d"))
                                       << QStringLiteral("abcd");
        QTest::addRow("not yet assigned: kept") << (QStringLiteral("a\u0378b") + QString::fromUcs4(U"\U0003FFFD"))
                                                << (QStringLiteral("a\u0378b") + QString::fromUcs4(U"\U0003FFFD"));
        QTest::addRow("marks with no letter") << QStringLiteral("\u0301\u0302ab \u0301c") << QStringLiteral("ab c");
        QTest::addRow("at most four marks") << QStringLiteral("a\u0301\u0302\u0303\u0304\u0305\u0306b")
                                            << QStringLiteral("a\u0301\u0302\u0303\u0304b");
        QTest::addRow("enclosing marks count") << QStringLiteral("a\u20DD\u20DD\u20DD\u20DD\u20DD") << QStringLiteral("a\u20DD\u20DD\u20DD\u20DD");
        QTest::addRow("lone surrogates at the ends")
            << (QString(QChar(0xDC00)) + QStringLiteral("ab") + QChar(0xD800)) << QStringLiteral("ab");
        QTest::addRow("an annotation without its end") << QStringLiteral("ab\uFFF9cd\uFFFA") << QStringLiteral("abcd");
        QTest::addRow("two annotations") << QStringLiteral("a\uFFF9x\uFFFBb\uFFF9y\uFFFAz\uFFFBc") << QStringLiteral("abc");
        QTest::addRow("nothing left") << QStringLiteral(" \u200B\n\u200D ") << QString();
        QTest::addRow("empty") << QString() << QString();
    }
    void theRuleOfATextOfOthers()
    {
        QFETCH(QString, text);
        QFETCH(QString, after);
        QCOMPARE(mapText(text), after);
        QCOMPARE(isMapText(text), text == after);
        QVERIFY(isMapText(after));                              // once is enough
        QCOMPARE(mapText(after), after);
    }

    // [maps-2] a text is cut at kMapTextMax UTF-16 code units, between two characters as the user sees them
    void aTextIsCutBetweenCharacters_data()
    {
        QTest::addColumn<int>("free");                          // code units left for the tail
        QTest::addColumn<QString>("tail");
        QTest::addColumn<int>("kept");                          // of the tail
        const QString family = QStringLiteral("\U0001F468\u200D\U0001F469\u200D\U0001F467");
        QTest::addRow("a pair of surrogates") << 1 << QStringLiteral("\U0001F469") << 0;
        QTest::addRow("a pair that fits") << 2 << QStringLiteral("\U0001F469") << 2;
        QTest::addRow("a letter and its marks") << 2 << QStringLiteral("e\u0301\u0302") << 0;
        QTest::addRow("a letter and a mark that fit") << 2 << QStringLiteral("e\u0301") << 2;
        QTest::addRow("an emoji sequence") << 7 << family << 0;
        QTest::addRow("a space where it is cut") << 1 << QStringLiteral(" yy") << 0;
        QTest::addRow("a conjunct of India, joined") << 3 << QStringLiteral("\u0915\u094D\u200D\u0937") << 0;
    }
    void aTextIsCutBetweenCharacters()
    {
        QFETCH(int, free);
        QFETCH(QString, tail);
        QFETCH(int, kept);
        const int head = kMapTextMax - free;
        const QString text = QString(head, QLatin1Char('x')) + tail + QStringLiteral("zz");
        const QString out = mapText(text);
        QCOMPARE(out, QString(head, QLatin1Char('x')) + tail.left(kept));
        QVERIFY(out.size() <= kMapTextMax);
        QVERIFY(isMapText(out));
    }

    // [maps-2] the record of a run (mx/map_run_log.h): every count counts a node once, those left out too
    void aRunCountsEveryNodeOnce()
    {
        MapSteps s;
        for (int i = 0; i < kMapMaxSteps + 10; ++i) s.ask(QString::number(i), 1000 + i);
        s.ask(QStringLiteral("3"), 5000);                       // asked again: one node
        s.ask(QString::number(kMapMaxSteps + 2), 5000);         // a node left out, asked again
        QCOMPARE(s.asked(), kMapMaxSteps + 10);
        QCOMPARE(s.steps().size(), kMapMaxSteps);
        QCOMPARE(s.leftOut(), 10);
        QCOMPARE(s.step(QStringLiteral("3"))->asked, 1003);    // the first time
        QCOMPARE(s.step(QString::number(kMapMaxSteps + 2)), nullptr);
        for (int k = 0; k < 3; ++k) {                           // three answers of one node, one of a left-out one
            s.answer(QStringLiteral("3"), 6000 + k);
            s.answer(QString::number(kMapMaxSteps + 2), 6000 + k);
        }
        QCOMPARE(s.answered(), 2);
        QCOMPARE(s.step(QStringLiteral("3"))->answered, 6000);
        QVERIFY(!s.knows(QStringLiteral("never")));
        s.heard(QStringLiteral("named"), 7000, QStringLiteral("3"));
        QCOMPARE(s.asked(), kMapMaxSteps + 10);                 // heard of is not asked
        QCOMPARE(s.leftOut(), 11);
        MapRun r;
        s.writeTo(r);
        QCOMPARE(r.asked, kMapMaxSteps + 10);
        QCOMPARE(r.answered, 2);
        QCOMPARE(r.stepsLeftOut, 11);
        QCOMPARE(r.steps.size(), kMapMaxSteps);
        // a flood: told apart up to kMaxNodes, then nothing more is counted
        MapSteps flood;
        for (int i = 0; i < MapSteps::kMaxNodes + 100; ++i) flood.answer(QString::number(i), 1);
        QCOMPARE(flood.answered(), MapSteps::kMaxNodes);
    }

    void theLastRunsOfALog()
    {
        MapRunLog log;
        for (int i = 1; i <= kMapUserRuns + 2; ++i) log.start(QString::number(i), QStringLiteral("Sample\nShow"), 1000 * i);
        QCOMPARE(log.runs().size(), kMapUserRuns);
        QCOMPARE(log.runs().first().id, QString::number(kMapUserRuns + 2));   // the newest first
        QCOMPARE(log.run(QStringLiteral("1")), nullptr);                     // the oldest went
        log.steps(QStringLiteral("7"))->ask(QStringLiteral("peer"), 7100);
        log.end(QStringLiteral("7"), 7000);                                  // never before its start
        QCOMPARE(log.runs().first().ended, 7001);
        QCOMPARE(log.runs().first().asked, 1);
        log.end(QStringLiteral("7"), 9000);                                  // once
        QCOMPARE(log.runs().first().ended, 7001);
        log.start(QStringLiteral("5"), QStringLiteral("Example Song"), 9000); // the same id again: replaced
        QCOMPARE(log.runs().size(), kMapUserRuns);
        QCOMPARE(log.runs().first().subject, QStringLiteral("Example Song"));
        // a run's pointers stay valid while other runs come and go (a list: nothing moves it)
        MapRun *newest = log.run(QStringLiteral("5"));
        MapSteps *its = log.steps(QStringLiteral("5"));
        for (int i = 10; i < 10 + kMapUserRuns - 1; ++i) log.start(QString::number(i), QStringLiteral("Sample Show"), 10000 + i);
        log.start(QStringLiteral("10"), QStringLiteral("Sample Show"), 20000);   // another one replaced
        QCOMPARE(log.run(QStringLiteral("5")), newest);
        QCOMPARE(log.steps(QStringLiteral("5")), its);
        its->ask(QStringLiteral("peer"), 21000);
        newest->results = 3;
        QCOMPARE(log.runs().last().id, QStringLiteral("5"));
        QCOMPARE(log.runs().last().asked, 1);
        QCOMPARE(log.runs().last().results, 3);
        log.forget();
        QVERIFY(log.isEmpty());
        QCOMPARE(log.steps(QStringLiteral("7")), nullptr);
    }

    // [maps-2] nodes are told apart by a hash of their text: a long name costs a run no more than a short one, and
    // names that differ only at the end are two nodes
    void nodesWithLongNamesAreToldApart()
    {
        MapSteps s;
        const QString stem(500, QLatin1Char('n'));
        for (int i = 0; i < 3; ++i) s.ask(stem + QString::number(i), 1000 + i);
        s.ask(stem + QString::number(1), 2000);
        QCOMPARE(s.asked(), 3);
        QVERIFY(s.knows(stem + QString::number(2)));
        QVERIFY(!s.knows(stem));
        QCOMPARE(s.step(stem + QString::number(1))->asked, 1001);
        // as many addresses as a run tells apart, alike but for a few digits: each is a node of its own
        MapSteps many;
        for (int i = 0; i < MapSteps::kMaxNodes; ++i)
            many.ask(QStringLiteral("198.%1.%2.%3:%4").arg(18 + (i % 512) / 256).arg(i % 256).arg(1 + i / 512).arg(4672 + i % 3), i);
        QCOMPARE(many.asked(), MapSteps::kMaxNodes);
        QCOMPARE(many.leftOut(), MapSteps::kMaxNodes - kMapMaxSteps);
    }

    // [maps-review] MX_MAP_FIELDS counts its members, but a member named twice and another left out has the right count:
    // the build passes and == ignores the one left out. Every reference of mapFieldRefs() is to another member
    void mapsReviewEveryFieldListedOnce()
    {
        const auto distinct = [](auto part) {
            QSet<const void *> at;
            int n = 0;
            std::apply([&](auto &...f) { ((at.insert(static_cast<const void *>(&f)), ++n), ...); }, part.mapFieldRefs());
            return at.size() == n;
        };
#define MX_DISTINCT_PART(T) QVERIFY2(distinct(T{}), #T);
        MX_EVERY_PART(MX_DISTINCT_PART)
        MX_DISTINCT_PART(MapNode) MX_DISTINCT_PART(MapStep) MX_DISTINCT_PART(MapRun)
#undef MX_DISTINCT_PART
    }

    // [maps-review] one map shared by two threads at once: each copies it, reads its parts and changes its own copy
    // (edit: copy on write), the cut to the limits on a copy too. For ThreadSanitizer
    void mapsReviewSharedAcrossThreads()
    {
        NetworkMap base = kadMap();
        base.nodes[0].name = QString(kMapTextMax + 10, QLatin1Char('n'));   // over: clampToLimits copies the node
        const NetworkMap shared = base;
        const auto work = [&shared] {
            for (int i = 0; i < 2000; ++i) {
                NetworkMap mine = shared;
                if (!mine.nodes.first().detail.get<kadmap::Node>()) return false;
                mine.nodes[1].detail.edit<kadmap::Node>().version = quint8(i);
                mine.detail.edit<kadmap::Figures>().users = i;
                clampToLimits(mine);
                if (mine == shared) return false;
            }
            return true;
        };
        bool other = false;
        QThread *t = QThread::create([&] { other = work(); });
        t->start();
        const bool mine = work();
        QVERIFY(t->wait(60000));
        delete t;
        QVERIFY(mine && other);
        QCOMPARE(shared.nodes[1].detail.get<kadmap::Node>()->version, quint8(9));
        QCOMPARE(shared.nodes[0].name.size(), kMapTextMax + 10);
    }

    // [maps-review] what mapText leaves in a text of others: invisible and format characters
    void mapsReviewMapTextInvisibles_data()
    {
        QTest::addColumn<QString>("text");
        QTest::addRow("U+200B zero width space") << QStringLiteral("ab\u200Bcd");
        QTest::addRow("U+FEFF zero width no-break") << QStringLiteral("ab\uFEFFcd");
        QTest::addRow("U+2060 word joiner") << QStringLiteral("ab\u2060cd");
        QTest::addRow("U+00AD soft hyphen") << QStringLiteral("ab\u00ADcd");
        QTest::addRow("U+206E national digit shapes") << QStringLiteral("ab\u206Ecd");
        QTest::addRow("U+FFF9 interlinear anchor") << QStringLiteral("ab\uFFF9hidden\uFFFBcd");
        QTest::addRow("U+E0041 tag") << (QStringLiteral("ab") + QString::fromUcs4(U"\U000E0041") + QStringLiteral("cd"));
        QTest::addRow("lone low surrogate") << (QStringLiteral("ab") + QChar(0xDC00) + QStringLiteral("cd"));
        QTest::addRow("lone high surrogate inside") << (QStringLiteral("ab") + QChar(0xD800) + QStringLiteral("cd"));
    }
    void mapsReviewMapTextInvisibles()
    {
        QFETCH(QString, text);
        const QString out = mapText(text);
        QVERIFY2(out.startsWith(QLatin1String("ab")) && out.endsWith(QLatin1String("cd")) && out.size() == 4,
                 qPrintable(QStringLiteral("kept %1 code units: ").arg(out.size()) + QString::fromLatin1(out.toUtf8().toHex(' '))));
    }

    // [maps-review] a flood of combining marks ("zalgo"): 10 letters and 190 marks pass whole
    void mapsReviewMapTextCombiningFlood()
    {
        QString zalgo;
        for (int i = 0; i < 10; ++i) {
            zalgo += QLatin1Char('a');
            for (int k = 0; k < 19; ++k) zalgo += QChar(0x0300 + k);
        }
        const QString out = mapText(zalgo);
        int marks = 0;
        for (const QChar c : out) marks += c.category() == QChar::Mark_NonSpacing ? 1 : 0;
        QVERIFY2(marks <= 10 * 4, qPrintable(QStringLiteral("%1 marks on 10 letters kept").arg(marks)));
    }

    // [maps-review] clampToLimits cuts only what is too long: a short text with a turn of direction or a line break that a
    // writer let through stays as it is
    void mapsReviewClampCleansShortTexts()
    {
        NetworkMap m = kadMap();
        m.nodes[0].name = QStringLiteral("evil\u202Etxt.exe\nsecond line");
        m.runs[0].steps[0].from = QStringLiteral("x\u2066y");
        clampToLimits(m);
        QCOMPARE(m.nodes[0].name, mapText(QStringLiteral("evil\u202Etxt.exe\nsecond line")));
        QCOMPARE(m.runs[0].steps[0].from, QStringLiteral("xy"));
    }

    // [maps-review] MapRunLog::start bounds the subject (the user's words) through mapText: a row that sees it
    void mapsReviewRunSubjectIsPlain()
    {
        MapRunLog log;
        log.start(QStringLiteral("1"), QStringLiteral("Sample\nShow\u202E") + QString(500, QLatin1Char('z')), 1000);
        const QString s = log.runs().first().subject;
        QCOMPARE(s.size(), kMapTextMax);
        QVERIFY(!s.contains(QLatin1Char('\n')) && !s.contains(QChar(0x202E)));
    }

    // [maps-review] the hub's work at the limits (rule 7: single-digit ms): a full map read again, equal by value but
    // built apart (no shared lists), is cut (nothing to cut) and compared with the last one
    void mapsReviewCostAtTheLimits()
    {
        const auto full = [] {
            NetworkMap m;
            for (int i = 0; i < kMapMaxNodes; ++i) {
                MapNode n = kadNode(QStringLiteral("192.0.2.%1:%2").arg(i % 250).arg(4000 + i), kadmap::Age::Under1Hour);
                n.name = QStringLiteral("Sample Node %1").arg(i);
                n.place = QByteArray(8, char(i));
                m.nodes << n;
            }
            for (int r = 0; r < kMapMaxRuns; ++r) {
                MapRun run;
                run.id = QString::number(r);
                run.subject = QStringLiteral("Sample Show - Episode %1").arg(r);
                for (int s = 0; s < kMapMaxSteps; ++s) {
                    MapStep st;
                    st.node = QStringLiteral("203.0.113.%1:%2").arg(s % 250).arg(4000 + s);
                    st.from = QStringLiteral("198.51.100.%1:4672").arg(s % 250);
                    st.asked = 1000 + s;
                    st.place = QByteArray(8, char(s));
                    st.detail = kadmap::Step{kadmap::StepState::Asked, 8, 0};
                    run.steps << st;
                }
                m.runs << run;
            }
            return m;
        };
        const NetworkMap last = full();
        QElapsedTimer t;
        qint64 worst = 0;
        for (int i = 0; i < 5; ++i) {
            NetworkMap fresh = full();
            t.start();
            QVERIFY(!clampToLimits(fresh));
            QVERIFY(fresh == last);
            worst = qMax(worst, t.nsecsElapsed());
        }
        qInfo("[maps-review] clamp + compare at the limits: %.2f ms (worst of 5)", worst / 1e6);
        QVERIFY(worst < 10 * 1000 * 1000);
    }

    void whichMapIsWhich()
    {
        QCOMPARE(NetworkMap().id, MapId::None);                 // nobody's map is no network's
        QCOMPARE(mapIdOf(Net::Unknown), MapId::None);
        QCOMPARE(netOf(mapIdOf(Net::Kad)), Net::Kad);
        QCOMPARE(netOf(mapIdOf(LastNet)), LastNet);
        QCOMPARE(netOf(MapId::I2p), Net::Unknown);
        QCOMPARE(netOf(MapId::None), Net::Unknown);
        QVERIFY(int(MapId::I2p) > int(LastNet));
        QCOMPARE(mapName(MapId::I2p), QStringLiteral("I2P"));
        QCOMPARE(mapName(mapIdOf(Net::Kad)), QStringLiteral("Kad"));
        QCOMPARE(mapName(MapId::None), QString());
    }
};

QTEST_GUILESS_MAIN(TstNetworkMap)
#include "tst_network_map.moc"

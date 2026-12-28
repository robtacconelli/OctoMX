// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The tab "Http" of the Networks page (ui/pages/maps/view_http.cpp) with the demo core: its columns, sorting by
// number, colours, Hide Addresses, and that it has a list and no picture.
// [maps-3] The rows are the nodes of the map (mx/maps/http_map.h); the words of a row come from its numbers. Every
// map of a test is made by the builders at the top: the one place that knows the fields of the model.
#include <QtCore/QTemporaryDir>
#include <QtTest/QtTest>
#include <QtWidgets/QApplication>
#include <QtWidgets/QHeaderView>
#include <QtWidgets/QPushButton>

#include "map_tab_checks.h"
#include "map_test_util.h"
#include "mock/maps/demo_util.h"
#include "mx/maps/http_map.h"
#include "mx/settings_keys.h"
#include "ui/kit/core_text.h"
#include "ui/kit/list_view.h"
#include "ui/kit/theme.h"
#include "ui/kit/translation.h"
#include "ui/kit/widgets.h"
#include "ui/pages/maps/network_view.h"
#include "ui/pages/networks/network_tab.h"
#include "ui/pages/networks_page.h"
#include "uib_helpers.h"

using namespace mx;
using namespace mx::ui;
namespace hm = mx::httpmap;
namespace colors = mx::keys::colors;

namespace {
// ------------------------------------------------------------------------------------- the builders of maps
MapNode server(const QString &host, int port, hm::Use use, int open = 0, int allowed = 4, int errors = 0)
{
    MapNode n;
    n.id = n.address = host + QLatin1Char(':') + QString::number(port);
    n.name = port == 443 ? host : n.id;
    hm::Node d;
    d.use = use;
    d.open = open;
    d.allowed = allowed;
    d.errors = errors;
    n.detail = d;
    return n;
}
MapNode failed(MapNode n, const TypedText &why)
{
    hm::Node d = *n.detail.get<hm::Node>();
    d.lastError = MapReason{why};
    n.detail = d;
    return n;
}
MapNode waitingFor(MapNode n, int requests)   // held back by the user's own limit
{
    hm::Node d = *n.detail.get<hm::Node>();
    d.waiting = requests;
    n.detail = d;
    return n;
}
// the list's own words as the language shown says them (a counted one in its plural form: English from octomx_en.ts)
QString own(const char *text, int n = -1) { return QCoreApplication::translate("NetworkMaps", text, nullptr, n); }
QString core(const char *text) { return QCoreApplication::translate("CoreText", text); }
NetworkMap mapOf(const QList<MapNode> &nodes)
{
    NetworkMap m;
    m.id = mapIdOf(Net::Http);
    m.taken = 1'800'000'000'000;
    m.nodes = nodes;
    return m;
}
} // namespace

class TstMapHttp : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    uib::App m_app;
    NetworksPage *page() const { return qobject_cast<NetworksPage *>(m_app.mw->page(QStringLiteral("networks"))); }
    NetworkTab *tab() const { return page()->tab(Net::Http); }
    QString cell(const QString &id, const char *title) const
    {
        const ServerModel *m = tab()->model();
        for (int c = 0; c < m->columnCount(); ++c)
            if (m->headerData(c, Qt::Horizontal, Qt::DisplayRole).toString() == QLatin1String(title))
                return m->indexOf(id).siblingAtColumn(c).data().toString();
        return QStringLiteral("no such column");
    }
    QColor colorOf(const QString &id) const { return tab()->model()->indexOf(id).data(Qt::ForegroundRole).value<QColor>(); }
    void show(const NetworkMap &m) const
    {
        tab()->view()->showFrame(QString());
        tab()->showMap(m, {});
    }

private slots:
    void initTestCase()
    {
        m_app.start(m_dir.path());
        m_app.mw->showPage(QStringLiteral("networks"));
        QVERIFY(page()->selectSubTab(QStringLiteral("http")));
    }
    void cleanupTestCase() { m_app.stop(); }

    void theList()
    {
        const ServerModel *m = tab()->model();
        QCOMPARE(m->rowCount(), int(m_app.core->network()->networkMap(mapIdOf(Net::Http)).nodes.size()));   // a row for every node
        QVERIFY(m->rowCount() >= 8);
        QVERIFY(m_app.core->network()->servers(Net::Http).isEmpty());
        QStringList titles;
        for (int c = 0; c < m->columnCount(); ++c) titles << m->headerData(c, Qt::Horizontal, Qt::DisplayRole).toString();
        QCOMPARE(titles, (QStringList{QStringLiteral("Server"), QStringLiteral("Connections"), QStringLiteral("Errors"), QStringLiteral("State")}));
        const QString full = QStringLiteral("mirror.example.net:443");
        QCOMPARE(cell(full, "Server"), QStringLiteral("mirror.example.net"));
        QCOMPARE(cell(full, "Connections"), QStringLiteral("4 of 4"));
        QCOMPARE(cell(full, "Errors"), QString());
        QCOMPARE(cell(full, "State"), QStringLiteral("Transferring, ") + own("%n requests wait for a free connection (your limit per server)", 3));
        QCOMPARE(cell(QStringLiteral("films.example.org:443"), "Errors"), QStringLiteral("2"));
        QCOMPARE(cell(QStringLiteral("films.example.org:443"), "State"), QStringLiteral("Transferring, the server allows no more connections"));
        QCOMPARE(cell(QStringLiteral("old.example.com:443"), "State"), QStringLiteral("Transferring (no range support)"));
        const maptest::FixedClock clock(m_app.core->network()->networkMap(mapIdOf(Net::Http)).taken);   // the demo's now
        QCOMPARE(cell(QStringLiteral("files.example.com:443"), "State"), QStringLiteral("Server busy, retry in 28 s"));
        QCOMPARE(cell(mx::mock::demo::docAddress(0, 8080), "Server"), mx::mock::demo::docAddress(0, 8080));
        for (int r = 0; r < m->rowCount(); ++r)
            for (const char *title : {"Server", "Connections", "State"}) QVERIFY(!cell(tab()->model()->rowAt(m->index(r, 0)).id, title).isEmpty());
    }

    // [maps-3] the words of every state, and the numbers in their places ("open of allowed")
    void theWordsOfEveryState()
    {
        show(mapOf({server(QStringLiteral("a.example.org"), 443, hm::Use::Transferring, 2, 5, 1), server(QStringLiteral("b.example.org"), 443, hm::Use::Ready),
                    server(QStringLiteral("c.example.org"), 443, hm::Use::Connecting),
                    failed(server(QStringLiteral("d.example.org"), 443, hm::Use::Retrying), MX_TT("Connection timed out")),
                    server(QStringLiteral("e.example.org"), 443, hm::Use::PassedOn), server(QStringLiteral("f.example.org"), 443, hm::Use::NotUsed),
                    failed(server(QStringLiteral("g.example.org"), 443, hm::Use::NotUsed), MX_TT("File not found (HTTP 404)")),
                    waitingFor(server(QStringLiteral("h.example.org"), 443, hm::Use::Transferring, 4, 4), 1)}));
        QCOMPARE(cell(QStringLiteral("a.example.org:443"), "Connections"), QStringLiteral("2 of 5"));
        QCOMPARE(cell(QStringLiteral("a.example.org:443"), "Errors"), QStringLiteral("1"));
        QCOMPARE(cell(QStringLiteral("a.example.org:443"), "State"), QStringLiteral("Transferring"));
        QCOMPARE(cell(QStringLiteral("b.example.org:443"), "State"), QStringLiteral("Ready"));
        QCOMPARE(cell(QStringLiteral("c.example.org:443"), "State"), QStringLiteral("Connecting..."));
        QCOMPARE(cell(QStringLiteral("d.example.org:443"), "State"), QStringLiteral("Connection timed out, trying again"));
        QCOMPARE(cell(QStringLiteral("e.example.org:443"), "State"), QStringLiteral("Passed on to another server"));
        QCOMPARE(cell(QStringLiteral("f.example.org:443"), "State"), QStringLiteral("Not used now"));
        QCOMPARE(cell(QStringLiteral("g.example.org:443"), "State"), QStringLiteral("File not found (HTTP 404)"));
        QCOMPARE(cell(QStringLiteral("f.example.org:443"), "Connections"), QStringLiteral("0 of 4"));
        QCOMPARE(cell(QStringLiteral("f.example.org:443"), "Errors"), QString());
        QCOMPARE(cell(QStringLiteral("h.example.org:443"), "State"), QStringLiteral("Transferring, ") + own("%n requests wait for a free connection (your limit per server)", 1));
        tab()->redraw();                                          // the core's map again
    }

    // the list stays as it is while paused (there is no picture, but there is a list to keep)
    void aListAndNoPicture()
    {
        QVERIFY(m_app.core->network()->maps().contains(mapIdOf(Net::Http)));
        QVERIFY(!tab()->panes());
        QVERIFY(tab()->findChild<QPushButton *>(QStringLiteral("btnNetSettings_http"))->isVisible());
        auto *pause = tab()->findChild<QPushButton *>(QStringLiteral("btnMapPause_http"));
        QVERIFY(pause && !pause->isHidden());
        show(mapOf({server(QStringLiteral("a.example.org"), 443, hm::Use::Ready)}));
        pause->click();
        QVERIFY(tab()->isPaused());
        emit m_app.core->network()->networkMapChanged(mapIdOf(Net::Http));
        QCOMPARE(tab()->model()->rowCount(), 1);                 // the list as it was
        pause->click();
        QVERIFY(!tab()->isPaused());
        QVERIFY(tab()->model()->rowCount() >= 8);                // the core's map again
    }

    void sortedByNumber()
    {
        MxListView *l = tab()->findChild<MxListView *>(QStringLiteral("serverList_http"));
        l->model()->sort(1, Qt::DescendingOrder);   // Connections
        int last = 99;
        for (int r = 0; r < l->model()->rowCount(); ++r) {
            const NetRow row = tab()->model()->rowAt(l->mapToSource(l->model()->index(r, 0)));
            const int n = row.node.detail.get<hm::Node>()->open;
            QVERIFY(n <= last);
            last = n;
        }
        QCOMPARE(l->model()->index(0, 0).data().toString(), QStringLiteral("mirror.example.net"));
        l->model()->sort(-1);
    }

    // used now, being asked, failed, only not used: each its map colour (probe colours: each key its own)
    void colours()
    {
        maptest::setProbeColors(m_app.core->settings());
        tab()->redraw();
        auto probe = [](QLatin1StringView key) { return QColor(maptest::probeColors().value(QString(key))); };
        QCOMPARE(colorOf(QStringLiteral("mirror.example.net:443")), probe(colors::MapGood));
        QCOMPARE(colorOf(QStringLiteral("files.example.com:443")), probe(colors::MapWaiting));
        QCOMPARE(colorOf(mx::mock::demo::docAddress(0, 8080)), probe(colors::MapWaiting));
        QCOMPARE(colorOf(QStringLiteral("archive.example.org:443")), probe(colors::MapBad));    // it failed
        QCOMPARE(colorOf(QStringLiteral("music.example.org:443")), probe(colors::MapIdle));     // it is only not used
        QCOMPARE(colorOf(QStringLiteral("download.example.net:443")), probe(colors::MapIdle));
        maptest::clearProbeColors(m_app.core->settings());
    }

    // [maps-3] Pause in the form every tab shares (maptest::pauseLies)
    void pauseInOneForm()
    {
        const QString lies = maptest::pauseLies(tab(), mapIdOf(Net::Http), m_app.core->network());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] the tick stops while the tab is paused and runs again after Go On (maptest::tickLies)
    void tickInOneForm()
    {
        const QString lies = maptest::tickLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] every column of numbers sorts as numbers (maptest::numericSortLies)
    void numbersSortAsNumbers()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Http)), m_app.core->network()->mapHistory(mapIdOf(Net::Http)));   // the demo core's data
        const QString lies = maptest::numericSortLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] the pictures write the names of the nodes whole where there is room (maptest::labelsCutLies)
    void namesAreWrittenWhole()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Http)), m_app.core->network()->mapHistory(mapIdOf(Net::Http)));   // the demo core's data
        const QString lies = maptest::labelsCutLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] F-13 every number is whole in its column, left of the scroll bar (maptest::numbersFitLies)
    void numbersFitTheirColumns()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Http)), m_app.core->network()->mapHistory(mapIdOf(Net::Http)));   // the demo core's data
        const QString lies = maptest::numbersFitLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B1 the program's own words (this computer's label, words of states and kinds) stay under Hide Addresses
    // (maptest::ownWordsLies, on the demo core's data)
    void ownWordsStayUnderHide()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Http)), m_app.core->network()->mapHistory(mapIdOf(Net::Http)));   // the demo core's data
        const QString lies = maptest::ownWordsLies(page(), tab(), {QStringLiteral("Transferring"), QStringLiteral("Not used now"), QStringLiteral("Passed on to another server")});
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B3 every count on the tab in the page's number form (maptest::longNumbersLies)
    void countsInThePageForm()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Http)), m_app.core->network()->mapHistory(mapIdOf(Net::Http)));   // the demo core's data
        const QString lies = maptest::longNumbersLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B5 no text column cuts its texts while another has room to spare (maptest::textsCutLies)
    void textsFitTheirColumns()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Http)), m_app.core->network()->mapHistory(mapIdOf(Net::Http)));   // the demo core's data
        const QString lies = maptest::textsCutLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] the failure of a redirect from the internet to this computer or its network (the longest reason of the
    // demo) in the State column of the small window: whole, or cut only while no other column has room to spare
    void theRefusedRedirectInTheSmallWindow()
    {
        const QSize was = m_app.mw->size();
        m_app.mw->resize(800, 600);
        QTest::qWait(30);
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Http)), {});
        QCOMPARE(cell(QStringLiteral("links.example.com:443"), "State"), QStringLiteral("Redirected from the internet to this computer or its network: refused"));
        const QString lies = maptest::textsCutLies(tab());
        m_app.mw->resize(was);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-3] Hide Addresses in all four places, on the demo map of the core (maptest::hiddenLies)
    void hiddenInAllFourPlaces()
    {
        NetworkService *s = m_app.core->network();
        const NetworkMap m = s->networkMap(mapIdOf(Net::Http));
        tab()->showMap(m, s->mapHistory(mapIdOf(Net::Http)));
        QString lies = maptest::hiddenLies(page(), tab(), maptest::addressesOf(m));
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
        // [maps-3] C10: an error that names hosts, its own and one it was sent on to (not a node of the map), in the places
        // of others (.user()); the words of others as a whole (Qt's, the server's); a reason with numbers and no host
        const NetworkMap errors = mapOf({failed(server(QStringLiteral("cdn.example.net"), 443, hm::Use::Retrying),
                                                MX_TT("Sent on to %1, refused by %2").user(QStringLiteral("relay.example.org (192.0.2.33:8443)")).user(QStringLiteral("cdn.example.net"))),
                                         failed(server(QStringLiteral("q.example.org"), 443, hm::Use::NotUsed), TypedText::outside(QStringLiteral("Connection to q.example.org closed"))),
                                         failed(server(QStringLiteral("movie.example.org"), 443, hm::Use::NotUsed),
                                                MX_TT("File changed on the server (size %1 → %2)").num(QStringLiteral("1.16 GB")).num(QStringLiteral("700.5 MB"))),
                                         server(QStringLiteral("b.example.org"), 443, hm::Use::Ready)});
        // paused, so that Hide Addresses does not bring the core's map back
        auto *pause = tab()->findChild<QPushButton *>(QStringLiteral("btnMapPause_http"));
        struct GoOn {                                    // also when a check fails: the next rows want a live tab
            NetworkTab *t;
            QPushButton *b;
            ~GoOn()
            {
                if (t->isPaused()) b->click();
            }
        } goOn{tab(), pause};
        pause->click();
        show(errors);
        QCOMPARE(cell(QStringLiteral("cdn.example.net:443"), "State"),
                 QStringLiteral("Sent on to relay.example.org (192.0.2.33:8443), refused by cdn.example.net, trying again"));   // shown, the error is whole
        QCOMPARE(cell(QStringLiteral("q.example.org:443"), "State"), QStringLiteral("Connection to q.example.org closed"));
        lies = maptest::hiddenLies(page(), tab(), maptest::addressesOf(errors) << QStringLiteral("relay.example.org") << QStringLiteral("192.0.2.33"));
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
        page()->setAddressesHidden(true);
        QCOMPARE(cell(QStringLiteral("cdn.example.net:443"), "State"), QStringLiteral("Sent on to hidden, refused by hidden, trying again"));
        QCOMPARE(cell(QStringLiteral("q.example.org:443"), "State"), QStringLiteral("hidden"));
        // the words and numbers of the program stay: nothing in them is taken for a host ("1.16 GB", "movie.mkv" before)
        QCOMPARE(cell(QStringLiteral("movie.example.org:443"), "State"), QStringLiteral("File changed on the server (size 1.16 GB → 700.5 MB)"));
        page()->setAddressesHidden(false);
    }

    // [maps-3] the reason of a failure is the core's text (MapReason): in the user's language, as the Transfers page shows it;
    // under Hide Addresses the value of others in it (here what Qt said) is hidden and the program's words around it stay
    // in that language. The states without a reason: the core's words, or the list's own
    void theReasonInTheUsersLanguage()
    {
        auto *pause = tab()->findChild<QPushButton *>(QStringLiteral("btnMapPause_http"));
        struct Back {                                    // also when a check fails: English, shown addresses, a live tab
            TstMapHttp *t;
            QPushButton *b;
            ~Back()
            {
                t->page()->setAddressesHidden(false);
                translation::setLanguage(QStringLiteral("en"));
                coretext::clearCache();
                if (t->tab()->isPaused()) b->click();
            }
        } back{this, pause};
        page()->setAddressesHidden(false);               // whatever a row before left
        pause->click();
        const QString qt = QStringLiteral("the certificate of cdn.example.net has expired");
        const NetworkMap m = mapOf({failed(server(QStringLiteral("cdn.example.net"), 443, hm::Use::Retrying), MX_TT("TLS error: %1").user(qt)),
                                    failed(server(QStringLiteral("g.example.org"), 443, hm::Use::NotUsed), MX_TT("Connection timed out")),
                                    server(QStringLiteral("f.example.org"), 443, hm::Use::NotUsed),
                                    waitingFor(server(QStringLiteral("t.example.org"), 443, hm::Use::Transferring, 4, 4), 1)});
        QVERIFY(translation::setLanguage(QStringLiteral("de")));
        coretext::clearCache();
        show(m);
        QVERIFY2(core("Connection timed out") != QLatin1String("Connection timed out"), "no German catalog");
        const auto comma = [](const QString &a, const QString &b) { return QCoreApplication::translate("NetworkMaps", "%1, %2").arg(a, b); };
        QCOMPARE(cell(QStringLiteral("g.example.org:443"), "State"), core("Connection timed out"));
        QCOMPARE(cell(QStringLiteral("cdn.example.net:443"), "State"), comma(core("TLS error: %1").arg(qt), own("trying again")));
        QCOMPARE(cell(QStringLiteral("f.example.org:443"), "State"), own("Not used now"));
        QCOMPARE(cell(QStringLiteral("t.example.org:443"), "State"), comma(core("Transferring"), own("%n requests wait for a free connection (your limit per server)", 1)));
        page()->setAddressesHidden(true);
        show(m);
        const QString hidden = QObject::tr("hidden");
        QCOMPARE(cell(QStringLiteral("cdn.example.net:443"), "State"), comma(core("TLS error: %1").arg(hidden), own("trying again")));
        QVERIFY2(core("TLS error: %1") != QLatin1String("TLS error: %1"), "no German words for the TLS error");
    }

    // [maps-review] the pattern that hides other hosts in an error text (view_http.cpp stateText), with what the writer
    // lets through (no '/', '?', '@'): which forms still show under Hide Addresses. Reports every miss at once
    void reviewHostsInErrorTexts()
    {
        struct Shown {
            NetworksPage *page;
            ~Shown() { page->setAddressesHidden(false); }
        } shownAgain{page()};
        const QStringList hosts{QStringLiteral("2001:db8::5"), QStringLiteral("[2001:db8::6]:8080"), QStringLiteral("intranet-box"),
                                QStringLiteral("my_host.example.com"), QStringLiteral("xn--bcher-kva.xn--p1ai"), QStringLiteral("b\u00fccher.example")};
        QList<MapNode> nodes;
        for (int i = 0; i < hosts.size(); ++i)
            nodes << failed(server(QStringLiteral("s%1.example.org").arg(i), 443, hm::Use::Retrying, 0, 4, 1),
                            TypedText::outside(QStringLiteral("Connection to %1 refused").arg(hosts.at(i))));
        page()->setAddressesHidden(true);
        show(mapOf(nodes));                    // (Hide draws again with the core's map)
        QStringList shown;
        for (int i = 0; i < hosts.size(); ++i) {
            const QString state = cell(QStringLiteral("s%1.example.org:443").arg(i), "State");
            if (state.contains(hosts.at(i).section(QLatin1Char('.'), 0, 0).remove(QLatin1Char('[')).left(8))) shown << state;
        }
        QVERIFY2(shown.isEmpty(), qPrintable(shown.join(QStringLiteral(" | "))));
    }

    // [maps-review] the cost of the State column under Hide Addresses at the limit (2,000 servers whose last request
    // failed), against the same paint with Hide off
    void reviewHiddenStateCost()
    {
        struct Shown {
            NetworksPage *page;
            ~Shown() { page->setAddressesHidden(false); }
        } shownAgain{page()};
        QList<MapNode> nodes;
        for (int i = 0; i < kMapMaxNodes; ++i)
            nodes << failed(server(QStringLiteral("h%1.example.org").arg(i), 443, hm::Use::NotUsed, 0, 4, 1), MX_TT("Connection refused"));
        show(mapOf(nodes));
        QElapsedTimer t;
        t.start();
        tab()->list()->viewport()->grab();
        const qint64 open = t.elapsed();       // the same paint with Hide off: what the list costs anyway
        page()->setAddressesHidden(true);
        t.restart();
        show(mapOf(nodes));
        const qint64 first = t.elapsed();
        nodes.first().name = QStringLiteral("changed.example.org");
        t.restart();
        show(mapOf(nodes));
        const qint64 again = t.elapsed();
        t.restart();
        tab()->list()->viewport()->grab();     // what the tick does every second: the visible rows painted again
        const qint64 paint = t.elapsed();
        qInfo("[maps-review] 2000 failed servers: one paint of the list %lld ms shown, %lld ms hidden; hidden map first %lld ms, again %lld ms", open, paint, first, again);
        // the list is painted once a second while the tab is watched: Hide may cost a little, not ten times the paint
        QVERIFY2(again < 100 && paint <= 4 * open + 10, qPrintable(QStringLiteral("%1 ms hidden, %2 ms shown").arg(paint).arg(open)));
    }

    // [maps-review] Hide Addresses on an error that names a host the pattern of the view does not know: an IPv6 address, a
    // host name in another script, a name of one label. The writer keeps such a text (plainReason() drops only texts with
    // "/", "?", "@" or a line break; a server's reason phrase is kept: "HTTP %1 %2"). What should hold: no host shown
    // under Hide Addresses (red at 5bec33fc, where the view hid hosts by a pattern)
    void reviewHiddenHostsTheViewDoesNotKnow()
    {
        auto *pause = tab()->findChild<QPushButton *>(QStringLiteral("btnMapPause_http"));
        struct GoOn {
            NetworksPage *p;
            NetworkTab *t;
            QPushButton *b;
            ~GoOn()
            {
                p->setAddressesHidden(false);
                if (t->isPaused()) b->click();
            }
        } goOn{page(), tab(), pause};
        pause->click();
        const QStringList hosts{QStringLiteral("2001:db8::7"), QStringLiteral("\u043f\u0440\u0438\u043c\u0435\u0440.\u0440\u0444"), QStringLiteral("backend-7")};
        QList<MapNode> nodes;
        for (int i = 0; i < hosts.size(); ++i)
            nodes << failed(server(QStringLiteral("s%1.example.org").arg(i), 443, hm::Use::Retrying),
                            MX_TT("HTTP %1 %2").num(502).user(QStringLiteral("upstream %1 refused").arg(hosts.at(i))));   // as the writer builds it (http_util.cpp)
        show(mapOf(nodes));
        page()->setAddressesHidden(true);
        QStringList shown;
        for (int i = 0; i < hosts.size(); ++i) {
            const QString text = cell(QStringLiteral("s%1.example.org:443").arg(i), "State");
            qInfo("hidden: %s", qPrintable(text));
            if (text.contains(hosts.at(i))) shown << hosts.at(i);
        }
        QVERIFY2(shown.isEmpty(), qPrintable(shown.join(QStringLiteral(", "))));
    }

    // [maps-3] B: "retry in" counts down by the clock alone: the list is drawn again each second (the base's one tick), not
    // ten seconds late with the next map; paused, the words and the list stand still
    void theRetryCountsDown()
    {
        const qint64 t0 = 1'800'000'000'000;
        maptest::FixedClock wall(t0);
        NetworkMap m = mapOf({server(QStringLiteral("busy.example.org"), 443, hm::Use::Busy, 0, 0)});
        hm::Node d = *m.nodes.first().detail.get<hm::Node>();
        d.busyUntil = t0 + 28000;
        m.nodes.first().detail = d;
        show(m);
        const QString id = QStringLiteral("busy.example.org:443");
        QCOMPARE(cell(id, "State"), QStringLiteral("Server busy, retry in 28 s"));
        // each tick draws the list again
        struct Paints : QObject {
            int n = 0;
            bool eventFilter(QObject *, QEvent *e) override
            {
                n += e->type() == QEvent::Paint;
                return false;
            }
        } paints;
        QWidget *port = tab()->list()->viewport();
        QVERIFY(port->isVisible());
        port->installEventFilter(&paints);
        QCoreApplication::processEvents();
        paints.n = 0;
        wall.set(t0 + 1000);
        tab()->view()->tickForTests();
        QTRY_VERIFY(paints.n > 0);
        QCOMPARE(cell(id, "State"), QStringLiteral("Server busy, retry in 27 s"));
        // paused: the moment of Pause, and the tick draws nothing
        auto *pause = tab()->findChild<QPushButton *>(QStringLiteral("btnMapPause_http"));
        struct GoOn {
            NetworkTab *t;
            QPushButton *b;
            QObject *filter;
            ~GoOn()
            {
                t->list()->viewport()->removeEventFilter(filter);
                if (t->isPaused()) b->click();
            }
        } goOn{tab(), pause, &paints};
        pause->click();
        QCoreApplication::processEvents();
        paints.n = 0;
        wall.set(t0 + 5000);
        tab()->view()->tickForTests();
        QCoreApplication::processEvents();
        QCOMPARE(paints.n, 0);
        QCOMPARE(cell(id, "State"), QStringLiteral("Server busy, retry in 27 s"));
        pause->click();                                  // Go On takes the core's map: this one again, at the wall's time
        show(m);
        QCOMPARE(cell(id, "State"), QStringLiteral("Server busy, retry in 23 s"));
        tab()->redraw();
    }

    void hiddenAddresses()
    {
        page()->setAddressesHidden(true);
        const ServerModel *m = tab()->model();
        for (const MapNode &n : m_app.core->network()->networkMap(mapIdOf(Net::Http)).nodes) {
            const QString host = n.id.section(QLatin1Char(':'), 0, 0);
            for (int r = 0; r < m->rowCount(); ++r)
                for (int c = 0; c < m->columnCount(); ++c)
                    QVERIFY2(!m->index(r, c).data().toString().contains(host), qPrintable(m->index(r, c).data().toString()));
            QVERIFY2(!tab()->stateText().contains(host), qPrintable(tab()->stateText()));
        }
        page()->setAddressesHidden(false);
        QCOMPARE(cell(QStringLiteral("mirror.example.net:443"), "Server"), QStringLiteral("mirror.example.net"));
    }

    void theStripWithOneTabMore()
    {
        auto *strip = page()->findChild<TabStrip *>(QStringLiteral("networkMapsTabs"));   // the chooser of Network Maps
        page()->selectSubTab(QStringLiteral("http"));
        for (const QSize &s : {QSize(1024, 689), QSize(800, 600)}) {
            m_app.mw->resize(s);
            QTest::qWait(30);
            for (int i = 0; i < strip->count(); ++i)
                QVERIFY2(strip->rect().contains(strip->tabButton(i)->geometry()), qPrintable(strip->tabText(i)));
        }
        m_app.mw->resize(1024, 689);
    }
};

int main(int argc, char **argv)
{
    preApplicationSetup();
    QApplication app(argc, argv);
    installClassicLook(&app);
    TstMapHttp t;
    return QTest::qExec(&t, argc, argv);
}
#include "tst_map_http.moc"

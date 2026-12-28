// SPDX-License-Identifier: GPL-3.0-or-later
// [27 Dec] The three tabs of the Networks page (docs/designs/network-maps/tabs.md, "Decided by the owner on 27 December
// 2026"): Overview, Protocol Networks (the tab Other Protocol Networks of 6.16, restored on the models of 6.17) and Network
// Maps (the chooser of a network and its view), with the demo core and the real main window.
//   - the tabs, their names, the one way to a network's view, the setting and the migration of 6.16;
//   - every network on the chooser visible and clickable at every width;
//   - a view is built when it is first chosen and its map is read only while it is on the screen; the tree reads its rows
//     only while it is on the screen;
//   - the tree as 6.16 had it: its rows, buttons, menu, keys; every row of the table "From Other Protocol Networks";
//   - what a network cannot do is greyed, the same action from the tree and from a network's view has the same effect;
//   - Hide Addresses: no address, host or port anywhere, also in hostile names;
//   - many rows stay fast (a NetworkService of its own with 2,000 OctoMX peers and 5,000 Kad contacts).
#include <QtCore/QElapsedTimer>
#include <QtCore/QPointer>
#include <QtCore/QTemporaryDir>
#include <QtTest/QtTest>
#include <QtGui/QClipboard>
#include <QtWidgets/QApplication>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QInputDialog>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QMenu>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QPushButton>

#include "map_tab_checks.h"
#include "uib_helpers.h"
#include "mx/settings_keys.h"
#include "mx/map_limits.h"
#include <QtCore/QScopeGuard>
#include "ui/dialogs/connection_test.h"
#include "ui/dialogs/server_messages.h"
#include "ui/dialogs/simple_dialogs.h"
#include "ui/kit/address_privacy.h"
#include "ui/kit/list_view.h"
#include "ui/kit/scale.h"
#include "ui/kit/session.h"
#include "ui/kit/theme.h"
#include "ui/kit/widgets.h"
#include "ui/models/network_tree_model.h"
#include "ui/models/server_model.h"
#include "ui/pages/networks/network_maps_tab.h"
#include "ui/pages/networks/network_tab.h"
#include "ui/pages/networks/overview_tab.h"
#include "ui/pages/networks/protocol_tab.h"
#include "ui/pages/networks/server_actions.h"
#include "ui/pages/networks/server_source.h"
#include "ui/pages/networks_page.h"
#include "ui/pages/maps/map_canvas.h"
#include "ui/script_driver.h"

using namespace mx;
using namespace mx::ui;

namespace {
// a NetworkService of its own: as many servers as a test wants, said changed when it wants
class ManyServers : public NetworkService {
public:
    QHash<Net, QList<ServerEntry>> lists;
    QHash<Net, QString> said;   // the words of a network's state
    int reads = 0;
    QList<NetworkStatus> networks() const override { return {status(Net::Overlay), status(Net::Kad)}; }
    NetworkStatus status(Net n) const override
    {
        NetworkStatus s;
        s.net = n;
        s.state = ConnState::Connected;
        s.statusText = ShownText::untyped(said.value(n));
        return s;
    }
    ConnState overallState() const override { return ConnState::Connected; }
    QString overallHeadline() const override { return {}; }
    QString overallDetail() const override { return {}; }
    void connectAll() override {}
    void disconnectAll() override {}
    void setEnabled(Net, bool) override {}
    bool isEnabled(Net) const override { return true; }
    void connectNetwork(Net) override {}
    void disconnectNetwork(Net) override {}
    QList<ServerEntry> servers(Net n) const override
    {
        ++const_cast<ManyServers *>(this)->reads;
        return lists.value(n);
    }
    void addServer(Net, const QString &, const QString &) override {}
    void removeServer(Net, const QString &) override {}
    void connectServer(Net, const QString &) override {}
    void disconnectServer(Net, const QString &) override {}
    QString screenName() const override { return {}; }
    void setScreenName(const QString &) override {}
    QString titleSummary() const override { return {}; }
};

QList<ServerEntry> peers(Net n, int count, int generation)
{
    QList<ServerEntry> l;
    l.reserve(count);
    for (int i = 0; i < count; ++i) {
        ServerEntry e;
        e.net = n == Net::Kad ? Net::Unknown : n;   // a core may leave it unset: ServerSource sets it
        e.id = QStringLiteral("198.51.%1.%2:%3").arg(i / 250).arg(i % 250).arg(4000 + generation);
        e.address = e.id;
        e.name = QStringLiteral("user_%1").arg(i);
        e.state = (i + generation) % 3 ? ConnState::Connected : ConnState::Connecting;
        e.files = i + generation;
        l << e;
    }
    return l;
}
} // namespace

class TstProtocolTab : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir, m_dir2;   // m_dir2: the program after removeAcrossEveryNetwork
    uib::App m_app;
    static int netOfName(const QString &name)
    {
        for (int n = 0; n <= int(LastNet); ++n)
            if (netName(Net(n)) == name) return n;
        return 0;
    }
    QHash<Net, ConnState> m_demo;   // the states of the demo at the start
    static inline const QString kHostileEd2k = QStringLiteral("192.0.2.211:4661");
    static inline const QString kHostileGnutella = QStringLiteral("192.0.2.212:6346");
    NetworksPage *page() const { return qobject_cast<NetworksPage *>(m_app.mw->page(QStringLiteral("networks"))); }
    NetworkService *net() const { return m_app.core->network(); }
    ProtocolTab *tree() const { return page()->protocolTab(); }
    NetworkTreeModel *model() const { return tree()->model(); }
    PushButton *button(ProtocolTab::Button b) const { return tree()->button(b); }
    // what the core said changed reaches the lists one turn of the event loop later (ServerSource tells it once per turn):
    // delivered now
    void settle() const { QCoreApplication::sendPostedEvents(page()->servers(), QEvent::MetaCall); }
    QModelIndex rowOf(Net n, const QString &id = QString()) const
    {
        settle();
        const QModelIndex p = model()->indexOfNet(n);
        if (id.isEmpty()) return p;
        for (int r = 0; r < model()->rowCount(p); ++r)
            if (model()->rowAt(model()->index(r, 0, p)).id == id) return model()->index(r, 0, p);
        return {};
    }
    void select(const QList<QModelIndex> &rows) const
    {
        MxListView *l = tree()->list();
        l->clearSelection();
        for (const QModelIndex &i : rows) {
            QVERIFY(i.isValid());
            if (i.parent().isValid()) l->expand(i.parent());
            l->selectionModel()->select(i, QItemSelectionModel::Select | QItemSelectionModel::Rows);
        }
    }
    // the first server of the network for which the test holds
    ServerEntry firstServer(Net n, const std::function<bool(const ServerEntry &)> &ok = {}) const
    {
        settle();
        for (const ServerEntry &e : page()->servers()->servers(n))
            if (!ok || ok(e)) return e;
        return {};
    }
    // the menu of the tree on a row (a menu closed before is deleted first: findChild finds the new one)
    QMenu *menuOn(const QModelIndex &i)
    {
        qDeleteAll(tree()->findChildren<QMenu *>(QStringLiteral("serverMenu")));
        tree()->showMenu(i, QPoint(10, 10));
        return tree()->findChild<QMenu *>(QStringLiteral("serverMenu"));
    }
    static QAction *entry(QMenu *m, const QString &text)
    {
        for (QAction *a : m->actions())
            if (a->text() == text) return a;
        return nullptr;
    }
    // the texts of the message boxes a click opens, each answered: a question with `answer`, any other box with Ok
    QStringList boxesOf(const std::function<void()> &click, QMessageBox::StandardButton answer)
    {
        return boxesOf(click, QList<QMessageBox::StandardButton>{answer});
    }
    // the same, the questions answered in turn with `answers` (the last one again for the questions after them)
    QStringList boxesOf(const std::function<void()> &click, const QList<QMessageBox::StandardButton> &answers)
    {
        QStringList said;
        int asked = 0;
        QTimer clicks;
        connect(&clicks, &QTimer::timeout, this, [&] {
            if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
                said << box->text();
                const bool question = box->standardButtons() & QMessageBox::Cancel;
                const QMessageBox::StandardButton answer = question ? answers.value(asked++, answers.last()) : QMessageBox::Ok;
                if (QAbstractButton *b = box->button(answer)) b->click();
                else box->reject();
            }
        });
        clicks.start(10);
        click();
        clicks.stop();
        return said;
    }
    // the cell of a network's view that names a row (the rule of its network, row_names.cpp): its column by its title
    static QString viewNameOf(NetworkTab *t, const QModelIndex &row)
    {
        static const QHash<Net, QString> titles{{Net::Overlay, QStringLiteral("Name")}, {Net::BitTorrent, QStringLiteral("Name or ID")},
                                                 {Net::ED2K, QStringLiteral("Name")},    {Net::Kad, QStringLiteral("ID")},
                                                 {Net::Gnutella, QStringLiteral("Program")}, {Net::Soulseek, QStringLiteral("User")},
                                                 {Net::Ed3k, QStringLiteral("ID")},     {Net::Rats, QStringLiteral("Program")},
                                                 {Net::Web, QStringLiteral("Name")},    {Net::Http, QStringLiteral("Server")}};
        const ServerModel *m = t->model();
        for (int c = 0; c < m->columnCount(); ++c)
            if (m->headerData(c, Qt::Horizontal, Qt::DisplayRole).toString() == titles.value(t->net()))
                return m->index(row.row(), c).data().toString();
        return QStringLiteral("<no column %1>").arg(titles.value(t->net()));
    }
    // a network's view on the screen with its map read
    NetworkTab *shownView(Net n)
    {
        page()->openNetwork(n);
        NetworkTab *t = page()->tab(n);
        settle();
        if (t) (void)QTest::qWaitFor([&] { return !t->view() || !t->view()->map().nodes.isEmpty() || net()->networkMap(mapIdOf(n)).nodes.isEmpty(); }, 5000);
        return t;
    }
    // [6.17] hostile rows: on every network a row the user added and a node met on the network whose names name
    // addresses, hosts and an ID; every map's nodes named so too (mockSetMapChange). What none of them may show while
    // Hide Addresses is on
    static inline const QStringList kHostileSecrets{QStringLiteral("203.0.113.7"), QStringLiteral("relay.example.org"), QStringLiteral("port:47181"),
                                                    QStringLiteral("203.0.113.8"), QStringLiteral("hub.example.org"), QStringLiteral("port:47182"),
                                                    QStringLiteral("5eed5eed")};
    static QString hostileName() { return QStringLiteral("Relay 203.0.113.8:47182 hub.example.org"); }
    void addHostileRows()
    {
        for (const NetworkTabInfo &t : networkTabs()) {
            // ed3k: a row is its node ID; HTTP: no list of its own; I2P: no Net
            if (t.net == Net::Ed3k || t.net == Net::Http || t.net == Net::Unknown) continue;
            net()->addServer(t.net, QStringLiteral("192.0.2.217:47184"), hostileName());
            ServerEntry met;
            met.net = t.net;
            met.id = met.address = QStringLiteral("192.0.2.218:47185");
            // named as each plugin names a node met on the network: Kad by its ID, an OctoMX or rats peer without a name of
            // its own by its ID (a name of ours), the others by a name of outside
            met.name = t.net == Net::Kad ? QStringLiteral("Kad 5eed5eed") : t.net == Net::Overlay ? QStringLiteral("OctoMX peer 5eed5eed")
                     : t.net == Net::Rats ? QStringLiteral("rats peer 5eed5eed") : hostileName();
            met.ownName = t.net == Net::Overlay || t.net == Net::Rats;
            met.isStatic = false;
            met.state = ConnState::Connected;
            mockInsertServer(m_app.core, met);
        }
        mockSetMapChange(m_app.core, [](NetworkMap &m) {
            for (MapNode &n : m.nodes) n.name = (n.name.isEmpty() ? QString() : n.name + QLatin1Char(' ')) + QStringLiteral("Relay 203.0.113.7:47181 relay.example.org");
        });
        settle();
    }
    void removeHostileRows()
    {
        mockSetMapChange(m_app.core, {});
        for (const NetworkTabInfo &t : networkTabs())
            for (const QString &id : {QStringLiteral("192.0.2.217:47184"), QStringLiteral("192.0.2.218:47185")}) {
                const QList<ServerEntry> l = net()->servers(t.net);
                if (std::any_of(l.begin(), l.end(), [&id](const ServerEntry &e) { return e.id == id; })) net()->removeServer(t.net, id);
            }
        settle();
    }
    // every text of the tree a user can see: the rows, open or folded, and their tool tips
    QStringList treeTexts() const
    {
        settle();
        QStringList l;
        for (int r = 0; r < model()->rowCount(); ++r) {
            const QModelIndex p = model()->index(r, 0);
            l << p.data().toString() << p.data(Qt::ToolTipRole).toString();
            for (int c = 0; c < model()->rowCount(p); ++c) {
                const QModelIndex i = model()->index(c, 0, p);
                l << i.data().toString() << i.data(Qt::ToolTipRole).toString();
            }
        }
        return l;
    }
    // what Hide Addresses hides of an address: itself, its host with and without its port (also of a URL)
    static QStringList formsOf(const QString &address)
    {
        QStringList l{address};
        if (address.contains(QLatin1String("://"))) {
            const QUrl u(address);
            l << u.host();
        } else if (address.lastIndexOf(QLatin1Char(':')) > 0 && !address.startsWith(QLatin1Char('['))) {
            l << address.left(address.lastIndexOf(QLatin1Char(':')));
        }
        l.removeAll(QString());
        return l;
    }

private slots:
    void initTestCase()
    {
        m_app.start(m_dir.path());
        m_app.mw->showPage(QStringLiteral("networks"));
        for (const NetworkStatus &s : net()->networks()) m_demo.insert(s.net, s.state);
    }
    // a row that failed leaves nothing behind: no hostile server, Hide Addresses off, no menu
    void cleanup()
    {
        const auto removeIfThere = [this](Net n, const QString &id) {
            const QList<ServerEntry> l = net()->servers(n);
            if (std::any_of(l.begin(), l.end(), [&id](const ServerEntry &e) { return e.id == id; })) net()->removeServer(n, id);
        };
        removeIfThere(Net::ED2K, kHostileEd2k);
        removeIfThere(Net::Gnutella, kHostileGnutella);
        page()->setAddressesHidden(false);
        qDeleteAll(page()->findChildren<QMenu *>());
        // after the last scale of everyNetworkCanBeChosen (or a failed one): the other rows at 100 %
        const bool scaling = qstrcmp(QTest::currentTestFunction(), "everyNetworkCanBeChosen") == 0;
        if (!qFuzzyCompare(uiScale(), 1.0) && (!scaling || QTest::currentTestFailed() || qstrcmp(QTest::currentDataTag(), "200 % 1700") == 0)) {
            m_app.stop();
            setUiScale(1.0);
            m_app.start(m_dir.path());
            m_app.mw->showPage(QStringLiteral("networks"));
            m_app.mw->resize(1024, 689);
        }
    }

    // the three tabs, their names, object names, tool tips; the names scripts and the setting use
    void theThreeTabs()
    {
        auto *strip = page()->findChild<TabStrip *>(QStringLiteral("networksTabs"));
        QVERIFY(strip);
        QCOMPARE(strip->count(), 3);
        QCOMPARE((QStringList{strip->tabText(0), strip->tabText(1), strip->tabText(2)}),
                 (QStringList{QStringLiteral("Overview"), QStringLiteral("Protocol Networks"), QStringLiteral("Network Maps")}));
        for (int i = 0; i < 3; ++i) {
            QVERIFY(!strip->tabButton(i)->toolTip().isEmpty());
            QVERIFY(!strip->tabButton(i)->square().isValid());   // no tab of a network
        }
        QCOMPARE(strip->tabButton(0)->objectName(), QStringLiteral("subtab_overview"));
        QCOMPARE(strip->tabButton(1)->objectName(), QStringLiteral("subtab_protocol"));
        QCOMPARE(strip->tabButton(2)->objectName(), QStringLiteral("subtab_maps"));
        struct Name { const char *asked, *tab; };
        for (const Name &n : {Name{"overview", "overview"}, Name{"0", "overview"}, Name{"wpn", "overview"}, Name{"winmx", "overview"},
                              Name{"protocol", "protocol"}, Name{"1", "protocol"}, Name{"other", "protocol"}, Name{"OpenNap", "protocol"},
                              Name{"maps", "maps"}, Name{"2", "maps"}, Name{"ed2k", "ed2k"}, Name{"I2P", "i2p"}, Name{"3", ""},
                              Name{"nonsense", ""}, Name{"-1", ""}})
            QCOMPARE(page()->tabName(QString::fromLatin1(n.asked)), QString::fromLatin1(n.tab));
        QVERIFY(page()->selectSubTab(QStringLiteral("other")));   // the name of 6.16
        QCOMPARE(page()->currentTop(), NetworksPage::ProtocolTop);
        QCOMPARE(page()->currentTab(), QStringLiteral("protocol"));
        QCOMPARE(m_app.core->settings()->s(keys::ui::NetworksTab), QStringLiteral("protocol"));
        QVERIFY(!page()->selectSubTab(QStringLiteral("3")));
        QCOMPARE(page()->currentTab(), QStringLiteral("protocol"));
        QVERIFY(page()->selectSubTab(QStringLiteral("overview")));
    }

    // a network's view is built when it is first chosen; a map is read only while Network Maps is on the screen with its
    // network chosen; the tree reads its rows only while it is on the screen
    void builtAndReadOnlyWhenShown()
    {
        QCOMPARE(page()->findChildren<NetworkTab *>().size(), 0);   // Overview at the start: no view yet
        QVERIFY(page()->selectSubTab(QStringLiteral("protocol")));
        QCOMPARE(page()->findChildren<NetworkTab *>().size(), 0);
        const auto watched = [this](Net n) { return !net()->networkMap(mapIdOf(n)).nodes.isEmpty(); };
        QVERIFY(!watched(Net::Kad));
        page()->openNetwork(Net::Kad);
        QCOMPARE(page()->currentTop(), NetworksPage::MapsTop);
        QCOMPARE(page()->findChildren<NetworkTab *>().size(), 1);   // only the network chosen: not the one stored before
        QVERIFY(page()->tab(Net::Kad)->isVisible());
        QTRY_VERIFY(watched(Net::Kad));
        page()->openNetwork(Net::Gnutella);
        QTRY_VERIFY(watched(Net::Gnutella));
        QVERIFY(!watched(Net::Kad));
        QVERIFY(page()->selectSubTab(QStringLiteral("protocol")));   // Network Maps not on the screen: no map is read
        QVERIFY(!watched(Net::Gnutella) && !watched(Net::Kad));
        QVERIFY(page()->selectSubTab(QStringLiteral("maps")));       // the network chosen last
        QCOMPARE(page()->currentTab(), QStringLiteral("gnutella"));
        QTRY_VERIFY(watched(Net::Gnutella));
        m_app.mw->showPage(QStringLiteral("search"));                // the page hidden: none
        QVERIFY(!watched(Net::Gnutella));
        m_app.mw->showPage(QStringLiteral("networks"));
        QTRY_VERIFY(watched(Net::Gnutella));

        // the tree: a change while it is not on the screen is read when it is shown, once
        const int reads = page()->servers()->reads();
        const QString id = QStringLiteral("192.0.2.71:6346");
        net()->addServer(Net::Gnutella, id, QString());
        settle();   // [6.17] told once at the end of the turn (ServerSource)
        QVERIFY(page()->tab(Net::Gnutella)->model()->indexOf(id).isValid());   // the view on the screen has it then
        QVERIFY(!rowOf(Net::Gnutella, id).isValid());
        page()->selectSubTab(QStringLiteral("protocol"));
        QVERIFY(rowOf(Net::Gnutella, id).isValid());
        QCOMPARE(page()->servers()->reads(), reads + 1);   // one read for the view, none more for the tree
        QVERIFY(model()->isActive());
        page()->selectSubTab(QStringLiteral("overview"));
        QVERIFY(!model()->isActive());
        net()->removeServer(Net::Gnutella, id);
        QVERIFY(rowOf(Net::Gnutella, id).isValid());       // not read while hidden
        page()->selectSubTab(QStringLiteral("protocol"));
        QVERIFY(!rowOf(Net::Gnutella, id).isValid());
    }

    // every way to a network's view is openNetwork(): the menu of Overview, the names of scripts
    void oneWayToANetwork()
    {
        page()->selectSubTab(QStringLiteral("protocol"));
        emit page()->overview()->openNetwork(Net::Soulseek);   // "Open Tab" of the menu of Overview
        QCOMPARE(page()->currentTab(), QStringLiteral("soulseek"));
        page()->selectSubTab(QStringLiteral("overview"));
        QVERIFY(page()->selectSubTab(QStringLiteral("web")));
        QCOMPARE(page()->currentTop(), NetworksPage::MapsTop);
        QCOMPARE(page()->mapsTab()->chooser()->button(page()->mapsTab()->chooser()->current())->text(), networkTabTitle(Net::Web));
        QVERIFY(page()->tab(Net::Web)->isVisible());
        QCOMPARE(m_app.core->settings()->s(keys::ui::NetworksMap), QStringLiteral("web"));
        page()->selectSubTab(QStringLiteral("overview"));
    }

    // every network of the chooser is visible, inside the page, apart from the others and clickable, at every scale and
    // width: a click shows its view (the three tabs too)
    void everyNetworkCanBeChosen_data()
    {
        QTest::addColumn<double>("scale");
        QTest::addColumn<QSize>("size");
        for (const double f : {1.0, 1.5, 2.0})
            for (const QSize &z : {QSize(640, 480), QSize(800, 600), QSize(1104, 760), QSize(1700, 900)})
                QTest::addRow("%d %% %d", int(f * 100), z.width()) << f << z;
    }
    void everyNetworkCanBeChosen()
    {
        QFETCH(double, scale);
        QFETCH(QSize, size);
        if (!qFuzzyCompare(uiScale(), scale)) {   // the scale is set before there are widgets
            m_app.stop();
            setUiScale(scale);
            m_app.start(m_dir.path());
            m_app.mw->showPage(QStringLiteral("networks"));
        }
        m_app.mw->resize(SS(size));
        page()->selectSubTab(QStringLiteral("maps"));
        QTest::qWait(30);
        auto *top = page()->findChild<TabStrip *>(QStringLiteral("networksTabs"));
        for (int i = 0; i < top->count(); ++i) {
            QAbstractButton *b = top->tabButton(i);
            QVERIFY2(b->isVisible() && QRect(QPoint(0, 0), top->size()).contains(b->geometry()), qPrintable(b->text()));
            QVERIFY2(b->fontMetrics().horizontalAdvance(b->text()) < b->width(), qPrintable(b->text()));
        }
        NetworkChooser *c = page()->mapsTab()->chooser();
        QCOMPARE(c->count(), int(networkTabs().size()));
        const QRect pageRect = page()->rect();
        for (int i = 0; i < c->count(); ++i) {
            QAbstractButton *b = c->button(i);
            QVERIFY2(b->isVisible(), qPrintable(b->text()));
            const QRect r(b->mapTo(page(), QPoint(0, 0)), b->size());
            QVERIFY2(pageRect.contains(r), qPrintable(b->text()));
            // painted whole: inside its strip and the chooser, which the view below does not cover
            QVERIFY2(QRect(QPoint(0, 0), b->parentWidget()->size()).contains(b->geometry()), qPrintable(b->text()));
            QVERIFY2(QRect(QPoint(0, 0), c->size()).contains(QRect(b->mapTo(c, QPoint(0, 0)), b->size())), qPrintable(b->text()));
            for (int k = i + 1; k < c->count(); ++k) QVERIFY(!b->geometry().intersects(c->button(k)->geometry()));
            QVERIFY2(b->fontMetrics().horizontalAdvance(b->text()) < b->width(), qPrintable(b->text()));
            QWidget *at = page()->childAt(r.center());
            QVERIFY2(at == b || b->isAncestorOf(at), qPrintable(b->text()));   // nothing lies over it
            QTest::mouseClick(b, Qt::LeftButton);
            QCOMPARE(page()->currentTab(), QLatin1String(networkTabs().at(i).key));
            NetworkTab *v = page()->tab(networkTabs().at(i).net);
            QVERIFY(v->isVisible());
            QVERIFY(QRect(v->mapTo(page(), QPoint(0, 0)), v->size()).top() >= c->mapTo(page(), QPoint(0, 0)).y() + c->height());
        }
        m_app.mw->resize(1024, 689);
        page()->selectSubTab(QStringLiteral("overview"));
    }

    // the tree as 6.16 had it: a row per network, its servers folded under it, the nine buttons, Connection Test...
    void theTreeOf616()
    {
        page()->selectSubTab(QStringLiteral("protocol"));
        const QList<NetworkStatus> nets = net()->networks();
        QCOMPARE(model()->rowCount(), int(nets.size()));
        for (int r = 0; r < nets.size(); ++r) {
            const QModelIndex p = model()->index(r, 0);
            QCOMPARE(model()->netAt(p), nets.at(r).net);
            QVERIFY2(p.data().toString().startsWith(QLatin1Char('[')), qPrintable(p.data().toString()));
            QVERIFY(!tree()->list()->isExpanded(p));   // folded until the user opens it
            const QList<ServerEntry> servers = page()->servers()->servers(nets.at(r).net);
            QCOMPARE(model()->rowCount(p), int(servers.size()));
            for (int c = 0; c < servers.size(); ++c) {
                const QString text = model()->index(c, 0, p).data().toString();
                QVERIFY2(text.contains(servers.at(c).address), qPrintable(text));
                QCOMPARE(text, QStringLiteral("[%1]  %2  %3").arg(ServerModel::rowName(ServerActions::serverRow(servers.at(c))), servers.at(c).address,
                                                                 ServerModel::serverStatusText(servers.at(c))));
            }
        }
        QCOMPARE(rowOf(Net::ED2K).data().toString().left(7), QStringLiteral("[eD2k] "));
        QVERIFY(rowOf(Net::ED2K, QStringLiteral("45.82.80.155:5687")).data().toString().startsWith(QStringLiteral("[eMule Security No1]  45.82.80.155:5687  ")));
        QStringList names, texts;
        for (int b = 0; b < ProtocolTab::ButtonCount; ++b) {
            names << button(ProtocolTab::Button(b))->objectName();
            texts << button(ProtocolTab::Button(b))->text();
            QVERIFY(!button(ProtocolTab::Button(b))->toolTip().isEmpty());
            if (b > 0) QVERIFY(button(ProtocolTab::Button(b))->x() > button(ProtocolTab::Button(b - 1))->x());
        }
        QCOMPARE(names, (QStringList{"btnSrvConnect", "btnSrvDisconnect", "btnSrvStop", "btnSrvAdd", "btnSrvEdit", "btnSrvRemove", "btnFindMet",
                                     "btnImportMet", "btnExportMet"}));
        QCOMPARE(texts, (QStringList{"Connect", "Disconnect", "Stop Attempts", "Add", "Edit", "Remove", "Find .MET", "Import .MET", "Export .MET"}));
        auto *test = tree()->findChild<QPushButton *>(QStringLiteral("btnConnectionTest2"));
        QVERIFY(test && test->x() > button(ProtocolTab::ExportMet)->x());
        QCOMPARE(tree()->list()->objectName(), QStringLiteral("serverList"));
    }

    // the table "From Other Protocol Networks": the row of a network with its state and reachability
    void networkRowSaysReach()
    {
        page()->selectSubTab(QStringLiteral("protocol"));
        ReachNote note;
        note.net = Net::ED2K;
        note.rowWords = ShownText::untyped(QStringLiteral("firewalled"));
        note.tip = ShownText::untyped(QStringLiteral("Others reach you only through the server"));
        tree()->setReachNotes({note});
        QVERIFY(rowOf(Net::ED2K).data().toString().contains(QStringLiteral(", firewalled")));
        QCOMPARE(rowOf(Net::ED2K).data(Qt::ToolTipRole).toString(), QStringLiteral("Others reach you only through the server"));
        tree()->setReachNotes({});
        QVERIFY(!rowOf(Net::ED2K).data().toString().contains(QStringLiteral("firewalled")));
    }

    // Connect / Disconnect with nothing selected: every network; on a network row: that one; Stop Attempts
    void connectAndDisconnectNetworks()
    {
        page()->selectSubTab(QStringLiteral("protocol"));
        tree()->list()->clearSelection();
        button(ProtocolTab::Disconnect)->click();
        for (const NetworkStatus &s : net()->networks())
            QVERIFY2(s.state == ConnState::Disconnected || s.state == ConnState::Disabled, qPrintable(netName(s.net)));
        button(ProtocolTab::Connect)->click();
        QVERIFY(net()->status(Net::ED2K).state != ConnState::Disconnected);
        QTRY_COMPARE_WITH_TIMEOUT(net()->status(Net::ED2K).state, ConnState::Connected, 10000);
        select({rowOf(Net::Kad)});
        button(ProtocolTab::Disconnect)->click();
        QCOMPARE(net()->status(Net::Kad).state, ConnState::Disconnected);
        QCOMPARE(net()->status(Net::ED2K).state, ConnState::Connected);
        button(ProtocolTab::Connect)->click();
        QVERIFY(net()->status(Net::Kad).state != ConnState::Disconnected);
        // Stop Attempts: the network of the selected row, as Disconnect in the header of its view
        select({rowOf(Net::Gnutella)});
        net()->connectNetwork(Net::Gnutella);
        QCOMPARE(net()->status(Net::Gnutella).state, ConnState::Connecting);
        QVERIFY(button(ProtocolTab::StopAttempts)->isEnabled());
        button(ProtocolTab::StopAttempts)->click();
        QCOMPARE(net()->status(Net::Gnutella).state, ConnState::Disconnected);
        tree()->list()->clearSelection();
        QVERIFY(!button(ProtocolTab::StopAttempts)->isEnabled());
        net()->connectAll();   // back to the states of the demo
        for (auto it = m_demo.cbegin(); it != m_demo.cend(); ++it)
            QTRY_COMPARE_WITH_TIMEOUT(net()->status(it.key()).state, it.value(), 10000);
    }

    // Connect, Disconnect on a server, double click on a server: as in the network's view (rowCan decides)
    void connectAServer()
    {
        page()->selectSubTab(QStringLiteral("protocol"));
        const ServerEntry e = firstServer(Net::ED2K, [](const ServerEntry &s) { return s.state == ConnState::Disconnected; });
        QVERIFY(!e.id.isEmpty());
        emit tree()->list()->rowActivated(tree()->list()->mapFromSource(rowOf(Net::ED2K, e.id)));   // a double click
        QTRY_VERIFY(firstServer(Net::ED2K, [&](const ServerEntry &s) { return s.id == e.id; }).state == ConnState::Connected);
        select({rowOf(Net::ED2K, e.id)});
        QVERIFY(button(ProtocolTab::Disconnect)->isEnabled());
        button(ProtocolTab::Disconnect)->click();
        QCOMPARE(firstServer(Net::ED2K, [&](const ServerEntry &s) { return s.id == e.id; }).state, ConnState::Disconnected);
        // a linked OctoMX user is there already: Connect does nothing to it, as in the view (greyed when it is alone)
        const ServerEntry linked = firstServer(Net::Overlay, [](const ServerEntry &s) { return s.state == ConnState::Connected; });
        select({rowOf(Net::Overlay, linked.id)});
        QVERIFY(!button(ProtocolTab::Connect)->isEnabled());
        QVERIFY(button(ProtocolTab::Disconnect)->isEnabled());
    }

    // what a network cannot do is greyed, by the table of the design (network_actions.h)
    void greyedByTheTable()
    {
        page()->selectSubTab(QStringLiteral("protocol"));
        tree()->list()->clearSelection();
        QVERIFY(button(ProtocolTab::Add)->isEnabled());   // nothing selected: the window of eD2k with the choice
        QVERIFY(!button(ProtocolTab::Edit)->isEnabled());
        QVERIFY(!button(ProtocolTab::Remove)->isEnabled());
        for (Net n : {Net::Soulseek, Net::Rats, Net::Web, Net::Http}) {   // [6.17] D1: Add as in 6.16, the window of eD2k
            select({rowOf(n)});
            QVERIFY2(button(ProtocolTab::Add)->isEnabled(), qPrintable(netName(n)));
        }
        const ServerEntry slsk = firstServer(Net::Soulseek);
        select({rowOf(Net::Soulseek, slsk.id)});
        QVERIFY(!button(ProtocolTab::Edit)->isEnabled() && !button(ProtocolTab::Remove)->isEnabled() && button(ProtocolTab::Add)->isEnabled());
        const ServerEntry contact = firstServer(Net::Kad, [](const ServerEntry &s) { return !s.isStatic; });
        if (!contact.id.isEmpty()) {
            select({rowOf(Net::Kad, contact.id)});
            QVERIFY(!button(ProtocolTab::Remove)->isEnabled());   // a contact met on the network
        }
        const ServerEntry builtIn = firstServer(Net::Web, [](const ServerEntry &s) { return !rowCan(Net::Web, NetworkActions::Remove, s); });
        QVERIFY(!builtIn.id.isEmpty());
        select({rowOf(Net::Web, builtIn.id)});
        QVERIFY(!button(ProtocolTab::Remove)->isEnabled());
        QCOMPARE(button(ProtocolTab::Remove)->toolTip(), ServerActions::removeWhyWords({ServerActions::serverRow(builtIn)}));
        QVERIFY(!button(ProtocolTab::Remove)->toolTip().isEmpty());
        const ServerEntry gnut = firstServer(Net::Gnutella);
        select({rowOf(Net::Gnutella, gnut.id)});
        QVERIFY(button(ProtocolTab::Edit)->isEnabled() && button(ProtocolTab::Remove)->isEnabled() && button(ProtocolTab::Add)->isEnabled());
        select({rowOf(Net::Gnutella, gnut.id), rowOf(Net::ED2K)});   // Edit works on one row
        QVERIFY(!button(ProtocolTab::Edit)->isEnabled());
    }

    // Add, Edit, Remove and the Delete key, through the windows of the network views
    void addEditRemove()
    {
        page()->selectSubTab(QStringLiteral("protocol"));
        tree()->list()->clearSelection();
        bool seen = false;
        QTimer::singleShot(0, this, [&] {
            auto *d = qobject_cast<ServerDialog *>(QApplication::activeModalWidget());
            if (!d) return;
            seen = d->windowTitle() == QStringLiteral("Add Server");
            QVERIFY(!d->findChild<QComboBox *>(QStringLiteral("serverNetwork"))->isHidden());   // the Network: choice of 6.13
            QCOMPARE(d->network(), Net::ED2K);
            d->findChild<QLineEdit *>(QStringLiteral("serverHost"))->setText(QStringLiteral("192.0.2.230"));
            d->accept();
        });
        button(ProtocolTab::Add)->click();
        QVERIFY(seen);
        QVERIFY(rowOf(Net::ED2K, QStringLiteral("192.0.2.230:4661")).isValid());
        // Edit: the window of the network's view, with the row's address
        QString host;
        select({rowOf(Net::ED2K, QStringLiteral("192.0.2.230:4661"))});
        QTimer::singleShot(0, this, [&] {
            if (auto *d = qobject_cast<ServerDialog *>(QApplication::activeModalWidget())) {
                host = d->findChild<QLineEdit *>(QStringLiteral("serverHost"))->text();
                d->accept();
            }
        });
        button(ProtocolTab::Edit)->click();
        QCOMPARE(host, QStringLiteral("192.0.2.230"));
        // Remove: the question of the network's view, answered No and Yes; the Delete key the same
        select({rowOf(Net::ED2K, QStringLiteral("192.0.2.230:4661"))});
        const NetRow row = model()->rowAt(rowOf(Net::ED2K, QStringLiteral("192.0.2.230:4661")));
        QStringList said = boxesOf([&] { button(ProtocolTab::Remove)->click(); }, QMessageBox::Cancel);
        QCOMPARE(said, QStringList{ServerActions::removeQuestion({row})});
        QVERIFY(rowOf(Net::ED2K, QStringLiteral("192.0.2.230:4661")).isValid());
        tree()->list()->setFocus();
        said = boxesOf([&] { QTest::keyClick(tree()->list(), Qt::Key_Delete); }, QMessageBox::Ok);
        QCOMPARE(said.size(), 1);
        QVERIFY(!rowOf(Net::ED2K, QStringLiteral("192.0.2.230:4661")).isValid());
    }

    // Find .MET, Import .MET (also an .ed3knod list), View Server Messages, Connection Test...
    void theListButtons()
    {
        page()->selectSubTab(QStringLiteral("protocol"));
        QTimer::singleShot(0, this, [] {
            if (auto *d = qobject_cast<QInputDialog *>(QApplication::activeModalWidget())) {
                d->setTextValue(QStringLiteral("https://servers.example.org/server.met"));
                d->accept();
            }
        });
        button(ProtocolTab::FindMet)->click();
        QCOMPARE(m_app.core->settings()->s(keys::ed2k::ServerListUrl), QStringLiteral("https://servers.example.org/server.met"));
        QTemporaryDir dir;
        const QString list = dir.filePath(QStringLiteral("servers.txt"));
        QFile f(list);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("192.0.2.240:4661 Imported One\n");
        f.close();
        NetworksPage::s_importHook = [list](QWidget *) { return list; };
        button(ProtocolTab::ImportMet)->click();
        NetworksPage::s_importHook = nullptr;
        QVERIFY2(!page()->lastImportMessage().isEmpty(), "Import .MET said nothing");
        // the Connection Test of the page
        tree()->findChild<QPushButton *>(QStringLiteral("btnConnectionTest2"))->click();
        QPointer<ConnectionTestDialog> d = ConnectionTestDialog::instance();
        QVERIFY(d && d->isVisible());
        d->close();
    }

    // the menu: Connect, Disconnect, Add, Edit, Remove, Enabled (network rows), View Server Messages, Select All; every
    // entry acts on all selected rows
    void theMenu()
    {
        page()->selectSubTab(QStringLiteral("protocol"));
        select({rowOf(Net::Gnutella)});
        QPointer<QMenu> m = menuOn(tree()->list()->mapFromSource(rowOf(Net::Gnutella)));
        QVERIFY(m);
        QStringList texts;
        for (QAction *a : m->actions())
            if (!a->isSeparator()) texts << a->text();
        QCOMPARE(texts, (QStringList{"Connect", "Disconnect", "Add", "Edit", "Remove", "Enabled", "View Server Messages", "Select All"}));
        QAction *en = entry(m, QStringLiteral("Enabled"));
        QVERIFY(en->isChecked());
        en->trigger();
        m->close();
        QVERIFY(!net()->isEnabled(Net::Gnutella));
        m = menuOn(tree()->list()->mapFromSource(rowOf(Net::Gnutella)));
        QVERIFY(!entry(m, QStringLiteral("Enabled"))->isChecked());
        entry(m, QStringLiteral("Enabled"))->trigger();
        m->close();
        QVERIFY(net()->isEnabled(Net::Gnutella));
        // two servers selected: the entries act on both; View Server Messages on one row only
        const QList<ServerEntry> ed2k = page()->servers()->servers(Net::ED2K);
        select({rowOf(Net::ED2K, ed2k.at(1).id), rowOf(Net::ED2K, ed2k.at(2).id)});
        m = menuOn(tree()->list()->mapFromSource(rowOf(Net::ED2K, ed2k.at(1).id)));
        QCOMPARE(entry(m, QStringLiteral("Remove"))->property("mxTargets").toStringList().size(), 2);
        QVERIFY(!entry(m, QStringLiteral("View Server Messages"))->isEnabled());
        QVERIFY(!entry(m, QStringLiteral("Edit"))->isEnabled());
        m->close();
        // one server: its messages, in the window of the page
        select({rowOf(Net::ED2K, ed2k.at(0).id)});
        m = menuOn(tree()->list()->mapFromSource(rowOf(Net::ED2K, ed2k.at(0).id)));
        entry(m, QStringLiteral("View Server Messages"))->trigger();
        if (m) m->close();
        auto *w = m_app.mw->findChild<ServerMessagesWindow *>(QStringLiteral("serverMessagesWindow"));
        QVERIFY(w && w->isVisible());
        w->close();
        // Select All
        m = menuOn(QModelIndex());
        entry(m, QStringLiteral("Select All"))->trigger();
        if (m) m->close();
        QVERIFY(tree()->list()->selectedSourceRows().size() >= model()->rowCount());
        tree()->list()->clearSelection();
    }

    // the same action from the tree and from a network's view has the same effect: the same question, the same reason
    // of a greyed Remove, the same window of Edit
    void sameActionSameEffect()
    {
        const ServerEntry e = firstServer(Net::Gnutella, [](const ServerEntry &s) { return rowCan(Net::Gnutella, NetworkActions::Remove, s); });
        page()->selectSubTab(QStringLiteral("protocol"));
        select({rowOf(Net::Gnutella, e.id)});
        const QStringList fromTree = boxesOf([&] { button(ProtocolTab::Remove)->click(); }, QMessageBox::Cancel);
        QString treeHost, viewHost;
        QTimer::singleShot(0, this, [&] {
            if (auto *d = qobject_cast<ServerDialog *>(QApplication::activeModalWidget())) {
                treeHost = d->findChild<QLineEdit *>(QStringLiteral("serverHost"))->text() + d->windowTitle();
                d->reject();
            }
        });
        button(ProtocolTab::Edit)->click();
        page()->selectSubTab(QStringLiteral("gnutella"));
        NetworkTab *t = page()->tab(Net::Gnutella);
        t->list()->clearSelection();
        t->list()->selectRow(t->list()->mapFromSource(t->model()->indexOf(e.id)));
        const QStringList fromView = boxesOf([&] { t->removeServer(); }, QMessageBox::Cancel);
        QCOMPARE(fromTree, fromView);
        QTimer::singleShot(0, this, [&] {
            if (auto *d = qobject_cast<ServerDialog *>(QApplication::activeModalWidget())) {
                viewHost = d->findChild<QLineEdit *>(QStringLiteral("serverHost"))->text() + d->windowTitle();
                d->reject();
            }
        });
        t->editServer();
        QCOMPARE(treeHost, viewHost);
        QVERIFY(!treeHost.isEmpty());
        // Web: the reason of a greyed Remove
        const ServerEntry builtIn = firstServer(Net::Web, [](const ServerEntry &s) { return !rowCan(Net::Web, NetworkActions::Remove, s); });
        page()->selectSubTab(QStringLiteral("web"));
        NetworkTab *web = page()->tab(Net::Web);
        web->list()->clearSelection();
        web->list()->selectRow(web->list()->mapFromSource(web->model()->indexOf(builtIn.id)));
        const QString viewTip = web->findChild<QPushButton *>(QStringLiteral("btnSrvRemove_web"))->toolTip();
        page()->selectSubTab(QStringLiteral("protocol"));
        select({rowOf(Net::Web, builtIn.id)});
        QCOMPARE(button(ProtocolTab::Remove)->toolTip(), viewTip);
        // Remove of a server from the tree removes it from the view
        select({rowOf(Net::Gnutella, e.id)});
        boxesOf([&] { button(ProtocolTab::Remove)->click(); }, QMessageBox::Ok);
        QVERIFY(!rowOf(Net::Gnutella, e.id).isValid());
        page()->selectSubTab(QStringLiteral("gnutella"));
        QVERIFY(!t->model()->rowAt(t->model()->indexOf(e.id)).hasServer);   // (a host of the map may keep the row)
        net()->addServer(Net::Gnutella, e.address, e.name);
    }

    // Hide Addresses: no address, host or port of any row of any network in the tree, in the lists of the views, in the
    // tool tips; Edit and Copy Address greyed; also names that are or hold an address
    void hideAddressesEverywhere_data()
    {
        QTest::addColumn<QString>("name");
        QTest::newRow("IPv4") << "192.0.2.199";
        QTest::newRow("IPv4 and port") << "192.0.2.199:4662";
        QTest::newRow("IPv6 in brackets") << "[2001:db8::7]:4662";
        QTest::newRow("IPv6") << "2001:db8::7";
        QTest::newRow("host and port") << "evil.example.net:4661";
        QTest::newRow("URL") << "udp://evil.example.net:6969/announce";
        QTest::newRow("https URL") << "https://evil.example.net/list";
        QTest::newRow("host in a label") << "Server at evil.example.net today";
        QTest::newRow("host alone") << "evil.example.net";
        QTest::newRow("URL of an IPv4") << "http://198.51.100.9:8080/list";
        QTest::newRow("own host in a label") << "Main %1 server";   // %1: the row's own host
    }
    void hideAddressesEverywhere()
    {
        QFETCH(QString, name);
        const auto named = [&name](const QString &address) { return name.contains(QLatin1String("%1")) ? name.arg(address.section(QLatin1Char(':'), 0, 0)) : name; };
        net()->addServer(Net::ED2K, kHostileEd2k, named(kHostileEd2k));
        net()->addServer(Net::Gnutella, kHostileGnutella, named(kHostileGnutella));
        page()->setAddressesHidden(true);
        QVERIFY(hideAddresses());
        // the forms an address can take: every address of every network, and the hostile name's
        QStringList forbidden{QStringLiteral("192.0.2.199"), QStringLiteral("2001:db8::7"), QStringLiteral("evil.example.net"), QStringLiteral("198.51.100.9")};
        for (const NetworkStatus &s : net()->networks())
            for (const ServerEntry &e : net()->servers(s.net)) forbidden << formsOf(e.address);
        forbidden.removeDuplicates();
        QVERIFY(forbidden.size() > 20);
        const auto clean = [&](const QString &text, const QString &where) {
            for (const QString &a : forbidden)
                if (text.contains(a, Qt::CaseInsensitive)) return QStringLiteral("%1 in %2: \"%3\"").arg(a, where, text);
            return QString();
        };
        page()->selectSubTab(QStringLiteral("protocol"));
        for (const QString &t : treeTexts()) {
            const QString bad = clean(t, QStringLiteral("the tree"));
            QVERIFY2(bad.isEmpty(), qPrintable(bad));
        }
        // the views of all eleven networks: every cell and its tool tip, the header, the tool tips of the map
        for (const NetworkTabInfo &info : networkTabs()) {
            page()->openNetwork(info.net);
            NetworkTab *v = page()->tab(info.net);
            ServerModel *m = v->model();
            for (int r = 0; r < m->rowCount(); ++r)
                for (int c = 0; c < m->columnCount(); ++c) {
                    const QString bad = clean(m->index(r, c).data().toString() + QLatin1Char(' ') + m->index(r, c).data(Qt::ToolTipRole).toString(),
                                              QStringLiteral("the view of %1").arg(netName(info.net)));
                    QVERIFY2(bad.isEmpty(), qPrintable(bad));
                }
            QString bad = clean(v->stateText(), QStringLiteral("the header of %1").arg(netName(info.net)));
            QVERIFY2(bad.isEmpty(), qPrintable(bad));
            for (MapCanvas *c : v->findChildren<MapCanvas *>())
                for (const MapHit &h : c->hits()) {
                    bad = clean(h.tipText(), QStringLiteral("the map of %1").arg(netName(info.net)));
                    QVERIFY2(bad.isEmpty(), qPrintable(bad));
                }
        }
        // Edit greyed with the reason, in the tree and its menu
        page()->selectSubTab(QStringLiteral("protocol"));
        select({rowOf(Net::ED2K, kHostileEd2k)});
        QVERIFY(!button(ProtocolTab::Edit)->isEnabled());
        QCOMPARE(button(ProtocolTab::Edit)->toolTip(), ServerActions::hiddenWindowWords());
        QPointer<QMenu> m = menuOn(tree()->list()->mapFromSource(rowOf(Net::ED2K, kHostileEd2k)));
        QVERIFY(m && !entry(m, QStringLiteral("Edit"))->isEnabled());
        m->close();
        // the question of Remove names the row as it shows
        const QStringList said = boxesOf([&] { button(ProtocolTab::Remove)->click(); }, QMessageBox::Cancel);
        QCOMPARE(said.size(), 1);
        QVERIFY2(clean(said.first(), QStringLiteral("the question")).isEmpty(), qPrintable(said.first()));
        // the clipboard: Copy Address of a view (the one way an address goes there) greyed, and a trigger does nothing
        QApplication::clipboard()->clear();
        page()->openNetwork(Net::ED2K);
        NetworkTab *t = page()->tab(Net::ED2K);
        const QModelIndex row = t->list()->mapFromSource(t->model()->indexOf(kHostileEd2k));
        t->list()->clearSelection();
        t->list()->selectRow(row);
        qDeleteAll(t->findChildren<QMenu *>(QStringLiteral("serverMenu")));
        t->showMenu(row, QPoint(10, 10));
        QPointer<QMenu> vm = t->findChild<QMenu *>(QStringLiteral("serverMenu"));
        QVERIFY(vm && entry(vm, QStringLiteral("Copy Address")) && !entry(vm, QStringLiteral("Copy Address"))->isEnabled());
        entry(vm, QStringLiteral("Copy Address"))->trigger();
        vm->close();
        QVERIFY2(clean(QApplication::clipboard()->text(), QStringLiteral("the clipboard")).isEmpty(), qPrintable(QApplication::clipboard()->text()));
        // a script finds no row by an address: the rows hold none (its error says only what was asked)
        page()->selectSubTab(QStringLiteral("protocol"));
        ScriptDriver d(m_app.mw);
        d.setStopOnError(false);
        d.setLines({QStringLiteral("expand-text serverList eD2k"), QStringLiteral("select-text serverList 192.0.2.211"), QStringLiteral("select-text serverList evil.example"),
                    QStringLiteral("select-text serverList hidden")});
        QSignalSpy done(&d, &ScriptDriver::finished);
        d.start(0);
        QVERIFY(done.wait(10000));
        QCOMPARE(d.errors().size(), 2);
        for (const QString &e : d.errors()) QVERIFY2(e.contains(QLatin1String("no row with")), qPrintable(e));
        page()->setAddressesHidden(false);
        page()->selectSubTab(QStringLiteral("protocol"));
        QVERIFY(rowOf(Net::ED2K, kHostileEd2k).data().toString().contains(kHostileEd2k));   // shown again at once
        page()->selectSubTab(QStringLiteral("overview"));
    }

    // a human label and a version stay under Hide Addresses. [rev2] a dotted quad is a version in a program's name only
    // (the type of the field says it): in a name an outside party chose it is an address
    void labelsStay()
    {
        page()->setAddressesHidden(true);
        for (const char *label : {"eMule Security No1", "BitTorrent DHT", "eMule 0.50a", "pixelcat_00030", "seed1"})
            QCOMPARE(withoutAddressesInName(QString::fromLatin1(label), {QStringLiteral("seed1.octomx.example:6699")}), QString::fromLatin1(label));
        for (const char *program : {"Client 2.7.10.2", "Shareaza 2.7.10.2", "eMule 0.50a", "Quillnet/1.2.2 (2022-02-25; GTK2; Linux x86_64)"})
            QCOMPARE(withoutAddressesInProgram(QString::fromLatin1(program), {}), QString::fromLatin1(program));
        QCOMPARE(withoutAddressesInName(QStringLiteral("Client 2.7.10.2"), {}), QStringLiteral("Client hidden"));
        QCOMPARE(withoutAddressesInProgram(QStringLiteral("Client 2.7.10.2:6346"), {}), QStringLiteral("Client hidden"));
        QCOMPARE(withoutAddressesInProgram(QStringLiteral("Relay ultra.example.net"), {}), QStringLiteral("Relay hidden"));
        QCOMPARE(withoutAddressesInName(QStringLiteral("tracker.example.org"), {QStringLiteral("udp://tracker.example.org:6969/announce")}), QStringLiteral("hidden"));
        // a text that names the host of a URL address: by the host, with its port and without (withoutAddresses)
        QCOMPARE(withoutAddresses(QStringLiteral("Tracker tracker.example.org, port tracker.example.org:6969"), {QStringLiteral("udp://tracker.example.org:6969/announce")}),
                 QStringLiteral("Tracker hidden, port hidden"));
        page()->setAddressesHidden(false);
        QCOMPARE(withoutAddressesInName(QStringLiteral("tracker.example.org"), {}), QStringLiteral("tracker.example.org"));
    }

    // the settings: the tab and the network are kept by name; 6.16's number becomes the name; the tree keeps its columns
    void theSettings()
    {
        Settings *s = m_app.core->settings();
        page()->selectSubTab(QStringLiteral("protocol"));
        QCOMPARE(s->s(keys::ui::NetworksTab), QStringLiteral("protocol"));
        page()->openNetwork(Net::Rats);
        QCOMPARE(s->s(keys::ui::NetworksTab), QStringLiteral("maps"));
        QCOMPARE(s->s(keys::ui::NetworksMap), QStringLiteral("rats"));
        {
            NetworksPage again(m_app.core, m_app.mw);
            QCOMPARE(again.currentTab(), QStringLiteral("rats"));
        }
        for (int number : {0, 1}) {
            s->setValue(QStringLiteral("ui/networksSubTab"), number);
            migrateLegacySettings(s);
            QVERIFY(!s->value(QStringLiteral("ui/networksSubTab")).isValid());
            QCOMPARE(s->s(keys::ui::NetworksTab), number ? QStringLiteral("protocol") : QStringLiteral("overview"));
        }
        // the columns of the tree: kept by the migration, read by the tree
        s->setValue(keys::ui::columnsKey(QStringLiteral("servers")), QVariantMap{{QStringLiteral("auto"), true}});
        migrateLegacySettings(s);
        QCOMPARE(s->value(keys::ui::columnsKey(QStringLiteral("servers"))).toMap(), (QVariantMap{{QStringLiteral("auto"), true}}));
        s->setValue(keys::ui::columnsKey(QStringLiteral("servers")), QVariant());
        s->setValue(keys::ui::NetworksMap, QStringLiteral("gone"));
        NetworksPage gone(m_app.core, m_app.mw);
        QVERIFY(gone.selectSubTab(QStringLiteral("maps")));
        QCOMPARE(gone.currentTab(), QStringLiteral("octomx"));   // the first network
        page()->selectSubTab(QStringLiteral("overview"));
    }

    // the row of a network says its state in the words of the core: under Hide Addresses without the addresses of its
    // servers or any other
    void networkRowHidesAddresses()
    {
        ManyServers ns;
        ns.lists.insert(Net::Overlay, peers(Net::Overlay, 3, 0));
        ns.said.insert(Net::Overlay, QStringLiteral("Linked to 198.51.0.1:4000 and 203.0.113.5"));
        ServerSource source(&ns);
        NetworkTreeModel m(&ns, &source);
        m.setActive(true);
        QVERIFY(m.indexOfNet(Net::Overlay).data().toString().contains(QStringLiteral("198.51.0.1:4000")));
        page()->setAddressesHidden(true);
        const QString row = m.indexOfNet(Net::Overlay).data().toString();
        QVERIFY2(!row.contains(QStringLiteral("198.51.0.1")) && !row.contains(QStringLiteral("203.0.113.5")), qPrintable(row));
        QVERIFY2(row.contains(QStringLiteral("Linked to hidden")), qPrintable(row));
        page()->setAddressesHidden(false);
    }

    // many rows stay fast: 2,000 OctoMX peers and 5,000 Kad contacts in the tree; a change of their states, and a change
    // of the rows themselves. Bound: 250 ms for each (about 15 ms on the Linux runner)
    void manyRowsStayFast()
    {
        ManyServers ns;
        ns.lists.insert(Net::Overlay, peers(Net::Overlay, 2000, 0));
        ns.lists.insert(Net::Kad, peers(Net::Kad, 5000, 0));
        ServerSource source(&ns);
        NetworkTreeModel m(&ns, &source);
        QCOMPARE(ns.reads, 0);   // nothing is read before the tab is shown
        MxListView view;
        view.setTreeMode(true);
        view.setModel(&m);
        view.resize(800, 600);
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));
        const auto drawn = [&view] {   // the view lays out and paints what changed
            view.viewport()->repaint();
            QCoreApplication::processEvents();
        };
        QElapsedTimer t;
        t.start();
        m.setActive(true);
        view.expandAll();
        drawn();
        QCOMPARE(m.rowCount(m.indexOfNet(Net::Kad)), 5000);
        const qint64 first = t.restart();
        const NetRow contact = m.rowAt(m.index(17, 0, m.indexOfNet(Net::Kad)));
        QCOMPARE(contact.server.net, Net::Kad);   // the network of the list, also when the core left it unset
        QVERIFY(ServerActions::any(NetworkActions::DisconnectRow, {contact}) == rowCan(Net::Kad, NetworkActions::DisconnectRow, contact.server));
        QCOMPARE(ns.reads, 2);
        // the same rows in other states: changed in place, the selection stays
        view.selectionModel()->select(m.index(17, 0, m.indexOfNet(Net::Kad)), QItemSelectionModel::Select | QItemSelectionModel::Rows);
        for (ServerEntry &e : ns.lists[Net::Kad]) {
            e.state = e.state == ConnState::Connected ? ConnState::Connecting : ConnState::Connected;
            ++e.files;
        }
        emit ns.serversChanged(Net::Kad);
        drawn();
        const qint64 states = t.restart();
        QCOMPARE(view.selectionModel()->selectedRows().size(), 1);
        for (int r = 0; r < 5000; ++r) m.index(r, 0, m.indexOfNet(Net::Kad)).data();   // every row said once
        const qint64 said = t.restart();
        ns.lists[Net::Overlay] = peers(Net::Overlay, 1999, 7);   // other rows
        emit ns.serversChanged(Net::Unknown);
        drawn();
        const qint64 rows = t.restart();
        QCOMPARE(m.rowCount(m.indexOfNet(Net::Overlay)), 1999);
        qInfo("7,000 rows: first %lld ms, states %lld ms, said %lld ms, new rows %lld ms", first, states, said, rows);
        for (qint64 ms : {first, states, said, rows}) QVERIFY2(ms < 250, qPrintable(QString::number(ms)));
        // hidden: a change is only noted
        m.setActive(false);
        const int reads = ns.reads;
        emit ns.serversChanged(Net::Kad);
        QCOMPARE(ns.reads, reads);
    }

    // ---------------------------------------------------------------------------------------- [rev-othertab] review rows
    // names an outside party chooses (eD2k server name, Gnutella vendor, OctoMX user name, index title) under Hide
    // Addresses: the part in `forbidden` must not be shown. The row's own address is another one (192.0.2.1:4661)
    void revNameHidesAddress_data()
    {
        QTest::addColumn<QString>("name");
        QTest::addColumn<QString>("forbidden");
        QTest::newRow("IPv4 and port in a label") << "Relay 203.0.113.7:6346" << "203.0.113.7";
        QTest::newRow("IPv4 in a label (by design)") << "Welcome 203.0.113.7" << "203.0.113.7";
        QTest::newRow("host with a trailing dot") << "evil.example.net." << "evil.example.net";
        QTest::newRow("host with a trailing dot in a label") << "Go to evil.example.net." << "evil.example.net";
        QTest::newRow("upper case host") << "EVIL.EXAMPLE.NET" << "EVIL.EXAMPLE.NET";
        QTest::newRow("punycode TLD") << "server.xn--p1ai" << "server.xn--p1ai";
        QTest::newRow("punycode label") << "xn--bcher-kva.example" << "xn--bcher-kva";
        QTest::newRow("non-ASCII host") << QString::fromUtf8("пример.рф") << QString::fromUtf8("пример.рф");
        QTest::newRow("ideographic full stops") << QString::fromUtf8("evil\u3002example\u3002net") << "example";
        QTest::newRow("i2p host") << "tracker2.postman.i2p" << "postman.i2p";
        QTest::newRow("b32 i2p destination") << "ukeu3k5oycgaauneqgtnvselmt4yemvoilkln7jpvamvfx7dnkdq.b32.i2p" << "ukeu3k5oycga";
        QTest::newRow("onion host") << "expyuzz4wqqyqhjn.onion" << "expyuzz4wqqyqhjn";
        QTest::newRow("IPv6 with a zone") << "fe80::1%eth0" << "fe80::1";
        QTest::newRow("v4-mapped IPv6") << "::ffff:203.0.113.7" << "203.0.113.7";
        QTest::newRow("bare IPv6 and port in a label") << "node 2001:db8::7 port 1" << "2001:db8::7";
    }
    void revNameHidesAddress()
    {
        QFETCH(QString, name);
        QFETCH(QString, forbidden);
        page()->setAddressesHidden(true);
        const QString shown = withoutAddressesInName(mapText(name), {QStringLiteral("192.0.2.1:4661")});
        page()->setAddressesHidden(false);
        QVERIFY2(!shown.contains(forbidden, Qt::CaseInsensitive), qPrintable(QStringLiteral("shown: \"%1\"").arg(shown)));
    }

    // the free-text rule (server messages, an outside description of a row) under Hide Addresses: a host name without a
    // port stays, while the same host as a row's name is hidden (6.17: "no address, host or port anywhere")
    void revFreeTextHidesHosts()
    {
        page()->setAddressesHidden(true);
        const QString text = withoutAddressesInText(QStringLiteral("Welcome to evil.example.net, your host is 203-0-113-7.dsl.example.it"));
        page()->setAddressesHidden(false);
        QVERIFY2(!text.contains(QLatin1String("evil.example.net")) && !text.contains(QLatin1String("dsl.example.it")), qPrintable(text));
    }

    // the window View Server Messages of a NETWORK row of the tree (everything the network's servers said): each line is
    // headed by the server's name through the free-text rule. A server named by a host shows it, the tree hides it
    void revNetworkMessagesWindowHidesServerNames()
    {
        net()->addServer(Net::ED2K, kHostileEd2k, QStringLiteral("evil.example.net"));
        page()->setAddressesHidden(true);
        page()->selectSubTab(QStringLiteral("protocol"));
        const QString row = rowOf(Net::ED2K, kHostileEd2k).data().toString();
        QVERIFY2(!row.contains(QLatin1String("evil.example.net")), qPrintable(row));   // the tree hides it
        page()->viewServerMessages(Net::ED2K, QString());
        auto *w = m_app.mw->findChild<ServerMessagesWindow *>(QStringLiteral("serverMessagesWindow"));
        QVERIFY(w);
        ServerMessage m;
        m.net = Net::ED2K;
        m.serverId = kHostileEd2k;
        m.serverName = QStringLiteral("evil.example.net");
        m.text = QStringLiteral("Welcome");
        m.time = QDateTime::currentDateTime();
        emit net()->serverMessageReceived(m);
        const QString text = w->plainText();
        w->close();
        QVERIFY2(!text.contains(QLatin1String("evil.example.net")), qPrintable(text));
    }

    // Hide Addresses: "Show no address and no ID on the Networks page". The views hide a node's ID (the ed3k ID column,
    // the Kad ID column hides the whole name "Kad 1a2b3c4d"); the tree shows it in the row's name
    void revTreeShowsIds()
    {
        const QString id = QStringLiteral("0123456789abcdef0123456789abcdef");
        net()->addServer(Net::Ed3k, QStringLiteral("ed3k:node?id=%1&ep=203.0.113.50:4242").arg(id), QString());
        const auto guard = qScopeGuard([&] { net()->removeServer(Net::Ed3k, id); });
        page()->setAddressesHidden(true);
        page()->selectSubTab(QStringLiteral("protocol"));
        const QModelIndex r = rowOf(Net::Ed3k, id);
        QVERIFY(r.isValid());
        // the view hides it in every cell
        page()->openNetwork(Net::Ed3k);
        NetworkTab *v = page()->tab(Net::Ed3k);
        for (int row = 0; row < v->model()->rowCount(); ++row)
            for (int c = 0; c < v->model()->columnCount(); ++c)
                QVERIFY(!v->model()->index(row, c).data().toString().contains(id.left(12)));
        page()->selectSubTab(QStringLiteral("protocol"));
        const QString ed3k = rowOf(Net::Ed3k, id).data().toString();
        // Kad: a contact's name "Kad <id>" (KadPlugin::servers), hidden by the Kad view (view_kad.cpp:285)
        ManyServers ns;
        ServerEntry k;
        k.net = Net::Kad;
        k.id = k.address = QStringLiteral("198.51.100.77:4672");
        k.name = QStringLiteral("Kad 1a2b3c4d");
        k.state = ConnState::Connected;
        ns.lists.insert(Net::Kad, {k});
        ServerSource source(&ns);
        NetworkTreeModel m(&ns, &source);
        m.setActive(true);
        const QString kad = m.index(0, 0, m.indexOfNet(Net::Kad)).data().toString();
        page()->setAddressesHidden(false);
        QVERIFY2(!ed3k.contains(id.left(12)) && !kad.contains(QLatin1String("1a2b3c4d")), qPrintable(ed3k + QStringLiteral(" | ") + kad));
    }

    // Select All (or any selection across networks), then Remove: an index the user installed is deleted from the disk
    // with the others, and the question is the plain "Remove these 2 servers?" of the servers: no word of a file, no
    // count per network (the Web view says "Their files are deleted").
    // [6.17] changed by the author of the fix: the selection is asked network by network in the tree's order, and eD2k
    // comes before Web there, so the reviewer's single Cancel ended at eD2k's question and never saw Web's. eD2k is
    // answered Ok (its server goes), Web's question is Web's own (the file is named and "deleted"), Cancel keeps it
    void revMixedRemoveQuestionNamesTheFile()
    {
        const ServerEntry mine = firstServer(Net::Web, [](const ServerEntry &s) { return rowCan(Net::Web, NetworkActions::Remove, s); });
        QVERIFY(!mine.id.isEmpty());
        const ServerEntry ed2k = firstServer(Net::ED2K, [](const ServerEntry &s) { return rowCan(Net::ED2K, NetworkActions::Remove, s); });
        const auto back = qScopeGuard([&] { net()->addServer(Net::ED2K, ed2k.address, ed2k.name); });
        page()->selectSubTab(QStringLiteral("protocol"));
        select({rowOf(Net::Web, mine.id), rowOf(Net::ED2K, ed2k.id)});
        QVERIFY(button(ProtocolTab::Remove)->isEnabled());
        const QString ed2kAlone = ServerActions::removeQuestion({model()->rowAt(rowOf(Net::ED2K, ed2k.id))});
        const QString webAlone = ServerActions::removeQuestion({model()->rowAt(rowOf(Net::Web, mine.id))});
        const QStringList said = boxesOf([&] { button(ProtocolTab::Remove)->click(); }, {QMessageBox::Ok, QMessageBox::Cancel});
        QCOMPARE(said, (QStringList{ed2kAlone, webAlone}));
        QVERIFY2(said.last().contains(QLatin1String("deleted")) && said.last().contains(mine.removeFile), qPrintable(said.last()));
        QVERIFY(!rowOf(Net::ED2K, ed2k.id).isValid());   // confirmed: gone
        QVERIFY(rowOf(Net::Web, mine.id).isValid());     // cancelled: stays
    }

    // [6.17] H1: Cancel at the first network's question stops the rest: nothing of the selection is removed, no other
    // network is asked
    void mixedRemoveCancelStopsTheRest()
    {
        const ServerEntry mine = firstServer(Net::Web, [](const ServerEntry &s) { return rowCan(Net::Web, NetworkActions::Remove, s); });
        const ServerEntry ed2k = firstServer(Net::ED2K, [](const ServerEntry &s) { return rowCan(Net::ED2K, NetworkActions::Remove, s); });
        page()->selectSubTab(QStringLiteral("protocol"));
        select({rowOf(Net::Web, mine.id), rowOf(Net::ED2K, ed2k.id)});
        const QStringList said = boxesOf([&] { button(ProtocolTab::Remove)->click(); }, QMessageBox::Cancel);
        QCOMPARE(said, QStringList{ServerActions::removeQuestion({model()->rowAt(rowOf(Net::ED2K, ed2k.id))})});
        QVERIFY(rowOf(Net::ED2K, ed2k.id).isValid() && rowOf(Net::Web, mine.id).isValid());
    }

    // [6.17] H2: one rule per network names a row: the tree's name of every server row is the cell of its network's view
    // that names it (where the view names it), under Hide Addresses, on the demo's rows and on hostile ones (a row the
    // user added and a node met on the network on every network, whose names name addresses, hosts and an ID); and
    // neither shows any of them
    void treeNamesAreTheViews()
    {
        addHostileRows();
        const auto guard = qScopeGuard([&] { removeHostileRows(); });
        page()->setAddressesHidden(true);
        int compared = 0;
        for (const NetworkTabInfo &info : networkTabs()) {
            if (info.net == Net::Unknown) continue;
            NetworkTab *t = shownView(info.net);
            QVERIFY(t);
            QHash<QString, QString> viewName;
            for (int r = 0; r < t->model()->rowCount(); ++r) {
                const QModelIndex i = t->model()->index(r, 0);
                const NetRow row = t->model()->rowAt(i);
                const QString cell = viewNameOf(t, i);
                QVERIFY2(maptest::secretIn({qMakePair(QStringLiteral("view"), cell)}, kHostileSecrets).isEmpty(), qPrintable(cell));
                if (row.hasServer) viewName.insert(row.id, cell);
            }
            page()->selectSubTab(QStringLiteral("protocol"));
            for (auto it = viewName.cbegin(); it != viewName.cend(); ++it) {
                const QString tree = rowOf(info.net, it.key()).data().toString();
                QVERIFY2(maptest::secretIn({qMakePair(QStringLiteral("tree"), tree)}, kHostileSecrets).isEmpty(), qPrintable(tree));
                if (it.value().isEmpty()) continue;   // the view leaves its name column empty (a Kad bootstrap node: Kind says it)
                QVERIFY2(tree.startsWith(QLatin1Char('[') + it.value() + QStringLiteral("]  ")), qPrintable(netName(info.net) + QStringLiteral(": tree \"") + tree + QStringLiteral("\", view \"") + it.value() + QLatin1Char('"')));
                ++compared;
            }
        }
        QVERIFY(compared >= 20);
    }

    // [6.17] M3: an outside name of a node is shown through the rule of its kind in every place of every view (list
    // cells, tool tips, map labels and words, windows: maptest::hiddenLies) while Hide Addresses is on
    void hostileNodeNamesHidden_data()
    {
        QTest::addColumn<int>("n");
        for (const NetworkTabInfo &t : networkTabs())
            if (t.net != Net::Unknown) QTest::newRow(t.key) << int(t.net);
    }
    void hostileNodeNamesHidden()
    {
        QFETCH(int, n);
        addHostileRows();
        const auto guard = qScopeGuard([&] { removeHostileRows(); });
        NetworkTab *t = shownView(Net(n));
        QVERIFY(t);
        const NetworkMap m = net()->networkMap(mapIdOf(Net(n)));
        if (t->view()) t->showMap(m, net()->mapHistory(mapIdOf(Net(n))));
        bool hostile = false;
        for (const MapNode &node : m.nodes) hostile = hostile || node.name.contains(QLatin1String("relay.example.org"));
        QVERIFY(hostile || m.nodes.isEmpty());
        const QString lies = maptest::hiddenLies(page(), t, maptest::addressesOf(m, kHostileSecrets));
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [6.17] M1: the window View Server Messages of a network heads each line by the server's name as its row has it
    // (the rule of its network): a Kad contact named by its ID, also one that is no longer in the list
    void networkMessagesNameServersByTheirRule()
    {
        ServerEntry contact;
        contact.net = Net::Kad;
        contact.id = contact.address = QStringLiteral("198.51.100.79:4672");
        contact.name = QStringLiteral("Kad 5eed5eed");
        contact.state = ConnState::Connected;
        mockInsertServer(m_app.core, contact);
        const auto guard = qScopeGuard([&] { net()->removeServer(Net::Kad, contact.id); });
        page()->setAddressesHidden(true);
        page()->viewServerMessages(Net::Kad, QString());
        auto *w = m_app.mw->findChild<ServerMessagesWindow *>(QStringLiteral("serverMessagesWindow"));
        QVERIFY(w);
        for (const QString &id : {contact.id, QStringLiteral("198.51.100.80:4672")}) {
            ServerMessage msg;
            msg.net = Net::Kad;
            msg.serverId = id;
            msg.serverName = contact.name;
            msg.text = QStringLiteral("Hello");
            msg.time = QDateTime::currentDateTime();
            emit net()->serverMessageReceived(msg);
        }
        const QString text = w->plainText();
        w->close();
        QVERIFY2(!text.contains(QLatin1String("5eed5eed")) && text.count(QStringLiteral("hidden: Hello")) == 2, qPrintable(text));
    }

    // [6.17] L2: under Hide Addresses the Web question names the index's file by the rule of a name (it is often named after
    // the index's host) and still says that a file is deleted; the reason of a refused Remove too
    void webFileNameHidden()
    {
        net()->addServer(Net::Web, QStringLiteral("C:/indexes/torrents.example.org.json"), QStringLiteral("Torrents"));
        const QString id = QStringLiteral("C:/indexes/torrents.example.org.json");
        const auto guard = qScopeGuard([&] { net()->removeServer(Net::Web, id); });
        page()->setAddressesHidden(true);
        const ServerEntry e = firstServer(Net::Web, [&id](const ServerEntry &s) { return s.id == id; });
        const QString q = ServerActions::removeQuestion({ServerActions::serverRow(e)});
        ServerEntry failed = e;
        failed.removeReason = RemoveReason::DeleteFailed;
        failed.removeError = QStringLiteral("Permission denied: torrents.example.org.json");
        const QString why = ServerActions::removeReasonWords(failed);
        page()->setAddressesHidden(false);
        QVERIFY2(q.contains(QLatin1String("deleted")) && !q.contains(QLatin1String("example.org")), qPrintable(q));
        QVERIFY2(!why.contains(QLatin1String("example.org")), qPrintable(why));
        QVERIFY(ServerActions::removeQuestion({ServerActions::serverRow(e)}).contains(QLatin1String("torrents.example.org.json")));   // shown again
    }

    // [6.17] D1 as in 6.16: Add of the tree is always enabled; its window opens on the selected row's network when that
    // network can add, else on eD2k
    void addAlwaysEnabled()
    {
        page()->selectSubTab(QStringLiteral("protocol"));
        const auto networkOfAdd = [&] {
            QString chosen;
            QTimer::singleShot(0, this, [&] {
                if (auto *d = qobject_cast<ServerDialog *>(QApplication::activeModalWidget())) {
                    if (auto *c = d->findChild<QComboBox *>()) chosen = c->currentText();
                    d->reject();
                }
            });
            button(ProtocolTab::Add)->click();
            return chosen;
        };
        tree()->list()->clearSelection();
        QVERIFY(button(ProtocolTab::Add)->isEnabled());
        QCOMPARE(networkOfAdd(), networkTabTitle(Net::ED2K));
        select({rowOf(Net::Gnutella)});
        QVERIFY(button(ProtocolTab::Add)->isEnabled());
        QCOMPARE(networkOfAdd(), networkTabTitle(Net::Gnutella));
        select({rowOf(Net::Rats)});   // rats: no Add of its own: eD2k
        QVERIFY(button(ProtocolTab::Add)->isEnabled());
        QCOMPARE(networkOfAdd(), networkTabTitle(Net::ED2K));
        tree()->list()->clearSelection();
    }

    // [6.17] D2 as in 6.16: Export .MET writes the names as they are (not as the screen shows them), and the list it
    // writes, imported again, is the same list
    void exportImportSameList()
    {
        net()->addServer(Net::ED2K, kHostileEd2k, QStringLiteral("Big ") + QChar(0x202E) + QStringLiteral("Server"));   // a name mapText changes
        const QString file = m_dir.filePath(QStringLiteral("servers.txt"));
        NetworksPage::s_exportHook = [&file](QWidget *) { return file; };
        const auto hook = qScopeGuard([] { NetworksPage::s_exportHook = {}; NetworksPage::s_importHook = {}; });
        page()->setAddressesHidden(true);   // Hide changes what the screen shows, not the file
        page()->exportList();
        page()->setAddressesHidden(false);
        const QList<ServerEntry> before = net()->servers(Net::ED2K);
        QFile f(file);
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QString written = QString::fromUtf8(f.readAll());
        f.close();
        QVERIFY2(written.contains(kHostileEd2k + QStringLiteral(" Big ") + QChar(0x202E) + QStringLiteral("Server")), qPrintable(written));
        for (const ServerEntry &e : before) net()->removeServer(Net::ED2K, e.id);
        NetworksPage::s_importHook = [&file](QWidget *) { return file; };
        page()->importList(Net::ED2K);
        QList<ServerEntry> after = net()->servers(Net::ED2K);
        QCOMPARE(after.size(), before.size());
        for (int i = 0; i < before.size(); ++i) {
            QCOMPARE(after.at(i).address, before.at(i).address);
            QCOMPARE(after.at(i).name, before.at(i).name);
        }
    }

    // [6.17] L4: what the page costs: a burst of serversChanged is one read of the core per network and turn of the event
    // loop; under Hide Addresses the network row of the tree does not read or make the forms again on every data(); a
    // window of messages does not read the core per line
    void costBounds()
    {
        ManyServers ns;
        ns.lists.insert(Net::Overlay, peers(Net::Overlay, 2000, 0));
        ns.said.insert(Net::Overlay, QStringLiteral("Connected to %1").arg(ns.lists.value(Net::Overlay).first().address));
        ServerSource source(&ns);
        QSignalSpy told(&source, &ServerSource::changed);
        NetworkTreeModel m(&ns, &source);
        m.setActive(true);
        // 50 signals in one turn: told once, read once
        int before = ns.reads;
        for (int i = 0; i < 50; ++i) emit ns.serversChanged(Net::Overlay);
        QCOMPARE(told.size(), 0);   // not before the turn ends
        QCoreApplication::sendPostedEvents(&source, QEvent::MetaCall);
        QCOMPARE(told.size(), 1);
        QCOMPARE(ns.reads - before, 1);
        // the network row under Hide: no read and no new forms per data()
        page()->setAddressesHidden(true);
        const QString first = m.indexOfNet(Net::Overlay).data().toString();
        before = ns.reads;
        QElapsedTimer t;
        t.start();
        for (int i = 0; i < 200; ++i) QCOMPARE(m.indexOfNet(Net::Overlay).data().toString(), first);
        const qint64 ms = t.elapsed();
        QCOMPARE(ns.reads - before, 0);
        QVERIFY2(!first.contains(ns.lists.value(Net::Overlay).first().address), qPrintable(first));
        // the forms are the same list until the servers change (shared, not made again)
        const QStringList a = source.forms(Net::Overlay), b = source.forms(Net::Overlay);
        QVERIFY(a.constData() == b.constData());
        emit ns.serversChanged(Net::Overlay);
        QVERIFY(source.forms(Net::Overlay).constData() != a.constData());
        page()->setAddressesHidden(false);
        qInfo("network row under Hide with 2,000 servers: 200 data() in %lld ms", ms);
        // a window of a network's messages: the core is read once for many lines, not per line
        page()->setAddressesHidden(true);
        page()->viewServerMessages(Net::ED2K, QString());
        auto *w = m_app.mw->findChild<ServerMessagesWindow *>(QStringLiteral("serverMessagesWindow"));
        QVERIFY(w);
        const int reads = page()->servers()->reads();
        for (int i = 0; i < 100; ++i) {
            ServerMessage msg;
            msg.net = Net::ED2K;
            msg.serverId = QStringLiteral("45.82.80.155:5687");
            msg.serverName = QStringLiteral("eMule Security No1");
            msg.text = QStringLiteral("line %1\nand 45.82.80.155").arg(i);
            msg.time = QDateTime::currentDateTime();
            emit net()->serverMessageReceived(msg);
        }
        const QString text = w->plainText();
        w->close();
        page()->setAddressesHidden(false);
        QVERIFY(page()->servers()->reads() - reads <= 1);
        QVERIFY2(!text.contains(QLatin1String("45.82.80.155")), qPrintable(text.left(300)));
    }

    // the migration of 6.16's sub-tab and values a 6.17 development profile may hold
    void revMigrationValues()
    {
        Settings *s = m_app.core->settings();
        const auto opened = [&](const QVariant &subTab, const QVariant &tab) {
            s->setValue(QStringLiteral("ui/networksSubTab"), subTab);
            s->setValue(keys::ui::NetworksTab, tab);
            migrateLegacySettings(s);
            NetworksPage p(m_app.core, m_app.mw);
            return p.currentTab();
        };
        QCOMPARE(opened(QStringLiteral("garbage"), QVariant()), QStringLiteral("overview"));
        QCOMPARE(opened(QStringLiteral("1"), QVariant()), QStringLiteral("protocol"));
        QCOMPARE(opened(7, QVariant()), QStringLiteral("overview"));
        QCOMPARE(opened(QVariant(), QStringLiteral("ed2k")), QStringLiteral("ed2k"));
        QCOMPARE(opened(QVariant(), QStringLiteral("999")), QStringLiteral("overview"));
        QCOMPARE(opened(QVariant(), QStringLiteral("other")), QStringLiteral("protocol"));
        s->setValue(keys::ui::NetworksTab, QStringLiteral("overview"));
        page()->selectSubTab(QStringLiteral("overview"));
    }

    // the cost of the row of a network under Hide Addresses: every data() replaces the forms of all its servers'
    // addresses (2,000 OctoMX peers); measured, and the reads of the core per change
    void revNetworkRowCostUnderHide()
    {
        ManyServers ns;
        ns.lists.insert(Net::Overlay, peers(Net::Overlay, 2000, 0));
        ServerSource source(&ns);
        NetworkTreeModel m(&ns, &source);
        m.setActive(true);
        page()->setAddressesHidden(true);
        QElapsedTimer t;
        t.start();
        for (int i = 0; i < 100; ++i) m.indexOfNet(Net::Overlay).data();
        const qint64 ms = t.elapsed();
        const int before = ns.reads;
        for (int i = 0; i < 50; ++i) emit ns.serversChanged(Net::Overlay);
        page()->setAddressesHidden(false);
        qInfo("network row under Hide: 100 data() %lld ms; 50 serversChanged: %d reads of the core", ms, ns.reads - before);
    }

    // [6.17] L3 (not changed, see tst_bt_transfer::liveReconfigureAndServers): Remove of a DHT bootstrap router takes it out of
    // the program's list of routers (the setting bt/dhtBootstrapNodes, as 6.16 did), from the tree as from the view
    void bootstrapRouterRemoved()
    {
        const ServerEntry router = firstServer(Net::BitTorrent, [](const ServerEntry &s) { return !s.isStatic; });
        QVERIFY(!router.id.isEmpty());
        const auto back = qScopeGuard([&] { mockInsertServer(m_app.core, router); });
        page()->selectSubTab(QStringLiteral("protocol"));
        select({rowOf(Net::BitTorrent, router.id)});
        QVERIFY(button(ProtocolTab::Remove)->isEnabled());
        const QStringList said = boxesOf([&] { button(ProtocolTab::Remove)->click(); }, QMessageBox::Ok);
        QCOMPARE(said.size(), 1);
        QVERIFY(!rowOf(Net::BitTorrent, router.id).isValid());
    }

    // [6.17] H1: Select All of the tree with every network of the demo, then Remove answered Ok each time: one question per
    // network that has rows Remove can take, in the tree's order, each the network's own; the rows that can go are gone,
    // the others stay. The last row: it removes the demo's servers, the program starts again after it
    void removeAcrossEveryNetwork()
    {
        page()->selectSubTab(QStringLiteral("protocol"));
        settle();
        QStringList expected, gone, kept;
        for (const NetworkStatus &st : net()->networks()) {
            QList<NetRow> victims;
            int stay = 0;
            for (const ServerEntry &e : page()->servers()->servers(st.net)) {
                if (rowCan(st.net, NetworkActions::Remove, e)) {
                    victims << ServerActions::serverRow(e);
                    gone << netName(st.net) + QLatin1Char('|') + e.id;
                } else {
                    ++stay;
                    kept << netName(st.net) + QLatin1Char('|') + e.id;
                }
            }
            if (!victims.isEmpty()) expected << ServerActions::removeQuestion(victims, st.net == Net::Web ? stay : 0);
        }
        QVERIFY(expected.size() >= 4);
        for (int r = 0; r < model()->rowCount(); ++r) tree()->list()->expand(tree()->list()->mapFromSource(model()->index(r, 0)));
        QMenu *m = menuOn(QModelIndex());
        entry(m, QStringLiteral("Select All"))->trigger();
        if (m) m->close();
        QStringList said = boxesOf([&] { button(ProtocolTab::Remove)->click(); }, QMessageBox::Ok);
        said.removeIf([](const QString &t) { return t.contains(QLatin1String("was not removed")); });   // Web's window after
        QCOMPARE(said, expected);
        settle();
        for (const QString &k : std::as_const(gone)) QVERIFY2(!rowOf(Net(netOfName(k.section(QLatin1Char('|'), 0, 0))), k.section(QLatin1Char('|'), 1)).isValid(), qPrintable(k));
        for (const QString &k : std::as_const(kept)) QVERIFY2(rowOf(Net(netOfName(k.section(QLatin1Char('|'), 0, 0))), k.section(QLatin1Char('|'), 1)).isValid(), qPrintable(k));
        // the program again, with the demo's servers
        m_app.stop();
        QVERIFY(m_dir2.isValid());
        m_app.start(m_dir2.path());
        m_app.mw->showPage(QStringLiteral("networks"));
    }

    // [rev-othertab r2] a program's name that is nothing but an IPv4 address is no version (an ultrapeer sends the
    // vendor string "203.0.113.7", which may be our own address), and a quad with a part of 100 or more is none either;
    // a version beside a name stays
    void revR2ProgramBareQuad()
    {
        page()->setAddressesHidden(true);
        ServerEntry e;
        e.net = Net::Gnutella;
        e.id = e.address = QStringLiteral("192.0.2.77:6346");
        e.name = QStringLiteral("203.0.113.7");
        e.state = ConnState::Connected;
        const QString name = ServerModel::rowName(ServerActions::serverRow(e));
        const QString whole = withoutAddressesInProgram(QStringLiteral(" 198.51.100.4 "), {});
        const QString beside = withoutAddressesInProgram(QStringLiteral("GTK 203.0.113.7"), {});
        const QString small = withoutAddressesInProgram(QStringLiteral("10.20.30.40"), {});
        const QString version = withoutAddressesInProgram(QStringLiteral("Shareaza 2.7.10.2"), {});
        page()->setAddressesHidden(false);
        QVERIFY2(!name.contains(QLatin1String("203.0.113.7")), qPrintable(name));
        QVERIFY2(!whole.contains(QLatin1String("198.51.100.4")), qPrintable(whole));
        QVERIFY2(!beside.contains(QLatin1String("203.0.113.7")), qPrintable(beside));
        QVERIFY2(!small.contains(QLatin1String("10.20.30.40")), qPrintable(small));
        QCOMPARE(version, QStringLiteral("Shareaza 2.7.10.2"));
    }

    void cleanupTestCase() { m_app.stop(); }
};

int main(int argc, char **argv)
{
    preApplicationSetup();
    QApplication app(argc, argv);
    installClassicLook(&app);
    TstProtocolTab t;
    return QTest::qExec(&t, argc, argv);
}

#include "tst_protocol_tab.moc"

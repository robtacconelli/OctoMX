// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The Networks page: Overview and one tab per network (docs/designs/network-maps/tabs.md). The tabs, their order
// and their names (those of 6.13 too), the buttons each network has and their state for each selection, that no row of
// servers() is lost, a map shown through its tab (the list, the header), the setting of the tab, the strip in a narrow
// window, the switches, hidden addresses, the classic Overview, and what a tab reads while it is not on the screen.
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QTemporaryDir>
#include <QtTest/QtTest>
#include <QtWidgets/QApplication>
#include <QtCore/QPointer>
#include <QtCore/QScopeGuard>
#include <QtCore/QSortFilterProxyModel>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QGroupBox>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QMenu>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QRadioButton>

#include "uib_helpers.h"
#include "map_tab_checks.h"
#include "mx/maps/ed2k_map.h"
#include "mx/map_limits.h"
#include "mx/settings_keys.h"
#include "ui/dialogs/simple_dialogs.h"
#include "ui/dialogs/connection_test.h"
#include "ui/dialogs/server_messages.h"
#include "ui/kit/colors.h"
#include "ui/kit/format.h"
#include "ui/kit/list_view.h"
#include "ui/kit/session.h"
#include "ui/kit/scale.h"
#include "ui/kit/theme.h"
#include "ui/kit/widgets.h"
#include "ui/models/network_list_model.h"
#include "ui/pages/maps/map_canvas.h"
#include "ui/pages/maps/network_view.h"
#include "ui/pages/networks/network_actions.h"
#include "ui/pages/networks/network_tab.h"
#include "ui/pages/networks/overview_tab.h"
#include "ui/pages/networks/server_source.h"
#include "ui/pages/networks_page.h"

using namespace mx;
using namespace mx::ui;

class TstNetworkTabs : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    uib::App m_app;
    NetworksPage *page() const { return qobject_cast<NetworksPage *>(m_app.mw->page(QStringLiteral("networks"))); }
    NetworkService *net() const { return m_app.core->network(); }
    QPushButton *button(NetworkTab *t, const char *name) const
    {
        return t->findChild<QPushButton *>(QLatin1String(name) + QLatin1Char('_') + t->key());
    }
    // the buttons of the selected rows, in this order: Connect Selected, Disconnect Selected, Edit, Remove
    QString rowButtons(NetworkTab *t) const
    {
        QString s;
        for (const char *n : {"btnSrvConnect", "btnSrvDisconnect", "btnSrvEdit", "btnSrvRemove"})
            s += button(t, n)->isEnabled() ? QLatin1Char('1') : QLatin1Char('0');
        return s;
    }
    void select(NetworkTab *t, const QStringList &ids) const
    {
        t->list()->clearSelection();
        for (const QString &id : ids) {
            const QModelIndex i = t->list()->mapFromSource(t->model()->indexOf(id));
            QVERIFY2(i.isValid(), qPrintable(id));
            t->list()->selectionModel()->select(i, QItemSelectionModel::Select | QItemSelectionModel::Rows);
        }
    }
    QStringList cells(NetworkTab *t, const QString &id) const
    {
        QStringList l;
        const QModelIndex i = t->model()->indexOf(id);
        for (int c = 0; c < t->model()->columnCount(); ++c) l << i.siblingAtColumn(c).data().toString();
        return l;
    }
    // [maps-1] an eD2k map of the three servers of the demo and one more: the one we are logged in to, two that answer,
    // one that does not (mx::ed2kmap)
    static NetworkMap ed2kMap()
    {
        using namespace mx::ed2kmap;
        NetworkMap m;
        m.id = mapIdOf(Net::ED2K);
        auto add = [&m](const QString &id, ServerState state, int ms) {
            MapNode n;
            n.id = id;
            n.address = id;
            Node d;
            d.state = state;
            d.statusAnswerMs = ms;
            n.detail = d;
            m.nodes << n;
            return &m.nodes.last();
        };
        add(QStringLiteral("45.82.80.155:5687"), ServerState::LoggedIn, 40);
        add(QStringLiteral("198.51.100.10:4661"), ServerState::Answers, 120);
        add(QStringLiteral("203.0.113.5:4232"), ServerState::NoAnswer, -1);
        MapNode *n = add(QStringLiteral("192.0.2.150:4661"), ServerState::Answers, 85);
        n->name = QStringLiteral("Sample Server Nine");
        Node &d = n->detail.edit<Node>();
        d.files = 56789;
        d.users = 1234;
        d.obfuscation = d.largeFiles = true;
        return m;
    }

private slots:
    void initTestCase()
    {
        m_app.start(m_dir.path());
        m_app.mw->showPage(QStringLiteral("networks"));
    }

    // [27 Dec] the networks on the chooser of Network Maps (the three tabs of the page: tst_protocol_tab)
    void theTabs()
    {
        auto *strip = page()->findChild<TabStrip *>(QStringLiteral("networkMapsTabs"));
        QVERIFY(strip);
        QStringList names, want;
        for (int i = 0; i < strip->count(); ++i) names << strip->tabText(i);
        for (const NetworkTabInfo &t : networkTabs())
            want << networkTabTitle(t.net);   // [maps-3] every network has its place from the start
        QCOMPARE(names, want);
        QCOMPARE(names.mid(0, 9), (QStringList{QStringLiteral("OctoMX"), QStringLiteral("BitTorrent"), QStringLiteral("eD2k"), QStringLiteral("Kad"),
                                              QStringLiteral("Gnutella"), QStringLiteral("Soulseek"), QStringLiteral("ed3k (preview)"), QStringLiteral("Rats"),
                                              QStringLiteral("Web")}));
        QVERIFY(page()->selectSubTab(QStringLiteral("kad")));
        for (int i = 0; i < strip->count(); ++i) {
            ThinButton *b = strip->tabButton(i);
            QVERIFY(!b->toolTip().isEmpty());
            QVERIFY(b->square().isValid());
            // no name is cut: "ed3k (preview)" puts the chooser in two rows when the window is narrow
            QVERIFY2(b->textLeft() + b->fontMetrics().horizontalAdvance(b->text()) <= b->width(), qPrintable(b->text()));
        }
        // a network's key opens Network Maps with it; a name that is none fails and changes nothing
        QCOMPARE(page()->currentTab(), QStringLiteral("kad"));
        QCOMPARE(page()->currentTop(), NetworksPage::MapsTop);
        for (const char *wrong : {"nonsense", "99", "-1", "3"}) {
            QVERIFY2(!page()->selectSubTab(QString::fromLatin1(wrong)), wrong);
            QVERIFY(page()->tabName(QString::fromLatin1(wrong)).isEmpty());
            QCOMPARE(page()->currentTab(), QStringLiteral("kad"));
        }
        for (const char *old : {"wpn", "winmx", "overview", "0"}) {
            page()->selectSubTab(QStringLiteral("kad"));
            QVERIFY(page()->selectSubTab(QString::fromLatin1(old)));
            QCOMPARE(page()->currentTab(), QStringLiteral("overview"));
        }
        for (const NetworkTabInfo &t : networkTabs()) {   // the name and the place of each network are one place
            QVERIFY(page()->selectSubTab(QLatin1String(t.key)));
            QCOMPARE(page()->currentTab(), QLatin1String(t.key));
            QCOMPARE(page()->tabName(page()->currentTab()), QLatin1String(t.key));
            QCOMPARE(strip->tabText(strip->currentIndex()), networkTabTitle(t.net));
        }
        page()->selectSubTab(QStringLiteral("overview"));
    }

    // a tab is built when it is opened first, the map of a network is read only while its tab is on the screen
    void aTabIsBuiltWhenOpened()
    {
        NetworksPage fresh(m_app.core, m_app.mw);
        QCOMPARE(fresh.findChildren<NetworkTab *>().size(), 0);
        QVERIFY(fresh.hasTab(Net::Kad));
        QVERIFY(fresh.selectSubTab(QStringLiteral("kad")));
        QCOMPARE(fresh.findChildren<NetworkTab *>().size(), 1);
        QCOMPARE(fresh.findChildren<NetworkTab *>().constFirst()->net(), Net::Kad);
        QVERIFY(fresh.tab(Net::Gnutella));
        QCOMPARE(fresh.findChildren<NetworkTab *>().size(), 2);
        page()->selectSubTab(QStringLiteral("overview"));
    }

    // the table "What each network can do" of the design
    void whatEachNetworkCanDo_data()
    {
        QTest::addColumn<QString>("key");
        QTest::addColumn<QStringList>("buttons");
        const QString c = QStringLiteral("btnSrvConnect"), d = QStringLiteral("btnSrvDisconnect"), a = QStringLiteral("btnSrvAdd"),
                      e = QStringLiteral("btnSrvEdit"), r = QStringLiteral("btnSrvRemove");
        QTest::newRow("OctoMX") << "octomx" << QStringList{c, d, a, e, r};
        QTest::newRow("BitTorrent") << "bittorrent" << QStringList{c, a, e, r};
        QTest::newRow("eD2k") << "ed2k" << QStringList{c, d, a, e, r, QStringLiteral("btnFindMet"), QStringLiteral("btnImportMet"), QStringLiteral("btnExportMet")};
        QTest::newRow("Kad") << "kad" << QStringList{c, a, e, r};
        QTest::newRow("Gnutella") << "gnutella" << QStringList{c, d, a, e, r};
        QTest::newRow("Soulseek") << "soulseek" << QStringList{c, d};
        QTest::newRow("ed3k") << "ed3k" << QStringList{a, r, QStringLiteral("btnImportNodes")};
        QTest::newRow("Rats") << "rats" << QStringList{d};
        QTest::newRow("Web") << "web" << QStringList{c, d, r};
    }
    void whatEachNetworkCanDo()
    {
        QFETCH(QString, key);
        QFETCH(QStringList, buttons);
        QVERIFY(page()->selectSubTab(key));
        QStringList have;
        for (NetworkTab *t : page()->findChildren<NetworkTab *>()) {
            if (t->key() != key) continue;
            for (QPushButton *b : t->findChildren<QPushButton *>(QString(), Qt::FindDirectChildrenOnly)) {
                const QString n = b->objectName().section(QLatin1Char('_'), 0, 0);
                if (n.startsWith(QLatin1String("btnSrv")) || n.endsWith(QLatin1String("Met")) || n == QLatin1String("btnImportNodes")) have << n;
                QVERIFY2(!b->toolTip().isEmpty(), qPrintable(b->objectName()));
                if (!b->isHidden()) QVERIFY2(t->rect().contains(b->geometry()), qPrintable(b->objectName()));
            }
            for (const char *n : {"btnNetConnect", "btnNetDisconnect", "btnNetSettings", "chkEnabled", "btnConnectionTest"})
                QVERIFY2(t->findChild<QWidget *>(QLatin1String(n) + QLatin1Char('_') + key), n);
        }
        have.sort();
        buttons.sort();
        QCOMPARE(have, buttons);
    }

    // [maps-618] F-8 the lists of the Networks page (the node list of every tab and the run lists) draw a selected row in
    // the theme's selected-text colour: for every theme and every map colour, selected and not, the drawn text reads on
    // its background (at least 4.5:1). A list of another page keeps the state colour on a selected row
    void selectedRowsReadInEveryTheme()
    {
        namespace c = keys::colors;
        const QLatin1StringView mapKeys[] = {c::MapGood, c::MapKnown, c::MapWaiting, c::MapBad, c::MapIdle, c::MapYou,
                                             c::MapThey, c::MapTarget, c::MapRelayed, c::MapFound, c::MapBusy};
        for (const char *theme : {"classic", "classic-light", "modern-dark", "modern-light"}) {
            m_app.core->settings()->setValue(keys::ui::Theme, QLatin1String(theme));
            QTest::qWait(30);
            for (const NetworkTabInfo &t : networkTabs()) {
                QVERIFY(page()->selectSubTab(QLatin1String(t.key)));
                NetworkTab *tab = page()->tab(t.net);
                QVERIFY(tab && tab->list()->plainSelection());   // (HTTP has no panes: its list is all)
                if (tab->view()) tab->showMap(net()->networkMap(mapIdOf(t.net)), net()->mapHistory(mapIdOf(t.net)));   // the demo core's rows
                for (MxListView *l : tab->findChildren<MxListView *>()) {
                    QVERIFY2(l->plainSelection(), qPrintable(QStringLiteral("%1: %2").arg(QLatin1String(t.key), l->objectName())));
                    // [maps-618] B6 the colour of every cell as the list draws it (the state colours, the dimmed ones too)
                    const QAbstractItemModel *m = l->model();
                    const QColor back = color(l->backgroundKey());
                    for (int r = 0; m && r < m->rowCount(); ++r)
                        for (int col = 0; col < m->columnCount(); ++col) {
                            const QModelIndex i = m->index(r, col);
                            if (i.data().toString().isEmpty()) continue;
                            const QColor own = i.data(Qt::ForegroundRole).value<QColor>();
                            const double plain = Colors::contrast(MxItemDelegate::textColor(own, false, true, back), back);
                            const double selected = Colors::contrast(MxItemDelegate::textColor(own, true, true), color(c::ListSelectedBackground));
                            // a dim row (off, not used): told by its slant, and at 7:1
                            const bool dim = MxItemDelegate::dimmedFont(own, back);
                            QVERIFY2(plain >= (dim ? 7.0 : 4.5) && selected >= 4.5, qPrintable(QStringLiteral("%1, %2 row %3 \"%4\" (%5): %6 / selected %7").arg(QLatin1String(theme), l->objectName())
                                                                              .arg(r).arg(i.data().toString(), own.name()).arg(plain).arg(selected)));
                        }
                }
            }
            for (const QLatin1StringView key : mapKeys) {
                const QColor own = color(key);
                const double plain = Colors::contrast(MxItemDelegate::textColor(own, false, true, color(c::ListBackground)), color(c::ListBackground));
                const double selected = Colors::contrast(MxItemDelegate::textColor(own, true, true), color(c::ListSelectedBackground));
                QVERIFY2(plain >= 4.5, qPrintable(QStringLiteral("%1, %2 not selected: %3").arg(QLatin1String(theme), key).arg(plain)));
                QVERIFY2(selected >= 4.5, qPrintable(QStringLiteral("%1, %2 selected: %3").arg(QLatin1String(theme), key).arg(selected)));
            }
        }
        m_app.core->settings()->setValue(keys::ui::Theme, QStringLiteral("classic"));
        QTest::qWait(30);
        MxListView other;                                  // a list of another page
        QVERIFY(!other.plainSelection());
        QCOMPARE(MxItemDelegate::textColor(color(c::MapBad), true, false), color(c::MapBad));
        page()->selectSubTab(QStringLiteral("overview"));
    }

    void noRowIsLost()
    {
        for (NetworkTab *t : page()->findChildren<NetworkTab *>()) {
            if (t->net() == Net::Unknown) continue;
            page()->selectSubTab(t->key());
            for (const ServerEntry &e : net()->servers(t->net())) QVERIFY2(t->model()->indexOf(e.id).isValid(), qPrintable(e.id));
        }
        // a network that is added is a row of Overview without anybody thinking of it
        const NetworkListModel *m = page()->overview()->model();
        for (const NetworkStatus &s : net()->networks()) QVERIFY2(m->indexOf(s.net).isValid(), qPrintable(netName(s.net)));
    }

    void onlyTheTabOnTheScreenIsFilled()
    {
        page()->selectSubTab(QStringLiteral("overview"));
        NetworkTab *gn = page()->tab(Net::Gnutella);
        const int rows = gn->model()->rowCount();
        net()->addServer(Net::Gnutella, QStringLiteral("192.0.2.77:6346"));
        QCOMPARE(gn->model()->rowCount(), rows);
        page()->selectSubTab(QStringLiteral("gnutella"));
        QVERIFY(gn->model()->indexOf(QStringLiteral("192.0.2.77:6346")).isValid());
        net()->addServer(Net::Gnutella, QStringLiteral("192.0.2.78:6346"));   // shown: at the end of the turn
        uib::settleServers(m_app.core);
        QVERIFY(gn->model()->indexOf(QStringLiteral("192.0.2.78:6346")).isValid());
        m_app.mw->showPage(QStringLiteral("search"));
        const int before = gn->model()->rowCount();
        net()->removeServer(Net::Gnutella, QStringLiteral("192.0.2.78:6346"));
        QCOMPARE(gn->model()->rowCount(), before);
        m_app.mw->showPage(QStringLiteral("networks"));
        QTRY_VERIFY(!gn->model()->indexOf(QStringLiteral("192.0.2.78:6346")).isValid());
    }

    void theSwitch()
    {
        page()->selectSubTab(QStringLiteral("gnutella"));
        NetworkTab *t = page()->tab(Net::Gnutella);
        auto *box = t->findChild<QCheckBox *>(QStringLiteral("chkEnabled_gnutella"));
        auto *con = t->findChild<QPushButton *>(QStringLiteral("btnNetConnect_gnutella"));
        auto *dis = t->findChild<QPushButton *>(QStringLiteral("btnNetDisconnect_gnutella"));
        QVERIFY(box->isChecked());
        QVERIFY(dis->isEnabled());          // connecting: Disconnect stops the attempts (the old button Stop Attempts)
        box->click();
        QVERIFY(!net()->isEnabled(Net::Gnutella));
        QTRY_COMPARE(t->stateText(), QStringLiteral("Disabled"));
        QVERIFY(con->isEnabled() && !dis->isEnabled());
        page()->selectSubTab(QStringLiteral("overview"));
        const NetworkListModel *m = page()->overview()->model();
        QCOMPARE(m->indexOf(Net::Gnutella).siblingAtColumn(NetworkListModel::State).data().toString(), QStringLiteral("Disabled"));
        net()->setEnabled(Net::Gnutella, true);
        net()->connectNetwork(Net::Gnutella);
        QTRY_VERIFY(m->indexOf(Net::Gnutella).siblingAtColumn(NetworkListModel::State).data().toString() != QStringLiteral("Disabled"));
        // on and not connected: Connect, not Disconnect [mutant 46]
        page()->selectSubTab(QStringLiteral("gnutella"));
        net()->disconnectNetwork(Net::Gnutella);
        QTRY_COMPARE(net()->status(Net::Gnutella).state, ConnState::Disconnected);
        QVERIFY(net()->isEnabled(Net::Gnutella));
        QTRY_VERIFY(con->isEnabled());
        QVERIFY(!dis->isEnabled());
        QVERIFY(box->isChecked());
        net()->connectNetwork(Net::Gnutella);
        QTRY_VERIFY(dis->isEnabled());
        QVERIFY(!con->isEnabled());
    }

    // the buttons of the rows for each selection: none, one, several, mixed; once per change of the selection
    void theButtonsOfTheSelection()
    {
        page()->selectSubTab(QStringLiteral("gnutella"));
        NetworkTab *t = page()->tab(Net::Gnutella);
        const QString up = QStringLiteral("192.0.2.44:6346"), up2 = QStringLiteral("192.0.2.91:6346");
        const QString half = QStringLiteral("198.51.100.200:6346");
        QCOMPARE(t->model()->rowAt(t->model()->indexOf(up)).server.state, ConnState::Connected);
        QCOMPARE(t->model()->rowAt(t->model()->indexOf(half)).server.state, ConnState::Connecting);
        select(t, {});
        QCOMPARE(rowButtons(t), QStringLiteral("0000"));
        select(t, {up});
        QCOMPARE(rowButtons(t), QStringLiteral("0111"));   // linked: no Connect
        select(t, {half});
        QCOMPARE(rowButtons(t), QStringLiteral("1111"));
        select(t, {up, up2});
        QCOMPARE(rowButtons(t), QStringLiteral("0101"));   // several: no Edit [mutant 17]
        select(t, {up, half});
        QCOMPARE(rowButtons(t), QStringLiteral("1101"));
        // a click on a row: one refresh of the buttons
        const int before = t->buttonRefreshes();
        const QModelIndex v = t->list()->mapFromSource(t->model()->indexOf(up2));
        QTest::mouseClick(t->list()->viewport(), Qt::LeftButton, {}, t->list()->visualRect(v).center());
        QCOMPARE(t->list()->selectedSourceRows().size(), 1);
        QCOMPARE(t->buttonRefreshes(), before + 1);
        QCOMPARE(rowButtons(t), QStringLiteral("0111"));
        // a row that goes while it is selected: the buttons follow
        select(t, {half});
        net()->removeServer(Net::Gnutella, half);
        uib::settleServers(m_app.core);
        QVERIFY(!t->model()->rowAt(t->model()->indexOf(half)).hasServer);   // a node of the map can keep the row
        QCOMPARE(rowButtons(t), QStringLiteral("0000"));
        net()->addServer(Net::Gnutella, half);
    }

    // [6.13] a double click (Enter) on a network connects it; "Open Tab" of its menu and the strip show its tab
    void overviewConnectsAndOpens()
    {
        page()->selectSubTab(QStringLiteral("overview"));
        MxListView *l = page()->networkList();
        net()->disconnectNetwork(Net::Soulseek);
        QTRY_COMPARE(net()->status(Net::Soulseek).state, ConnState::Disconnected);
        const QModelIndex v = l->mapFromSource(page()->overview()->model()->indexOf(Net::Soulseek).siblingAtColumn(NetworkListModel::State));
        QTest::mouseDClick(l->viewport(), Qt::LeftButton, {}, l->visualRect(v).center());
        QTRY_VERIFY(net()->status(Net::Soulseek).state != ConnState::Disconnected);
        QCOMPARE(page()->currentTab(), QStringLiteral("overview"));
        QVERIFY(net()->isEnabled(Net::Soulseek));
        // the menu of a row
        page()->overview()->showMenu(l->mapFromSource(page()->overview()->model()->indexOf(Net::Rats)), QPoint(10, 10));
        auto *menu = page()->findChild<QMenu *>(QStringLiteral("networkMenu"));
        QVERIFY(menu);
        QStringList texts;
        for (QAction *a : menu->actions())
            if (!a->isSeparator()) texts << a->text();
        QCOMPARE(texts, (QStringList{QStringLiteral("Open Tab"), QStringLiteral("Connect"), QStringLiteral("Disconnect"), QStringLiteral("Enabled"),
                                    QStringLiteral("View Server Messages"), QStringLiteral("Settings..."), QStringLiteral("Select All")}));
        for (QAction *a : menu->actions())
            if (a->text() == QStringLiteral("View Server Messages")) QVERIFY(a->isEnabled());
        menu->actions().constFirst()->trigger();
        menu->close();
        QCOMPARE(page()->currentTab(), QStringLiteral("rats"));
        page()->selectSubTab(QStringLiteral("overview"));
    }

    // the box before a network: its check state; a click on it or Space switches, a click beside it selects, a double
    // click on it switches once and connects nothing
    void theBoxOfANetwork()
    {
        page()->selectSubTab(QStringLiteral("overview"));
        MxListView *l = page()->networkList();
        NetworkListModel *m = page()->overview()->model();
        const QModelIndex src = m->indexOf(Net::Kad);
        QVERIFY(m->flags(src) & Qt::ItemIsUserCheckable);
        QVERIFY(!(m->flags(src.siblingAtColumn(NetworkListModel::State)) & Qt::ItemIsUserCheckable));
        QVERIFY(net()->isEnabled(Net::Kad));
        QCOMPARE(src.data(Qt::CheckStateRole).toInt(), int(Qt::Checked));
        QVERIFY(!src.data(Qt::DecorationRole).isValid());
        const QRect cell = l->visualRect(l->mapFromSource(src));
        const QPoint box(cell.left() + S(2) + S(13) / 2, cell.center().y());
        const QPoint beside(cell.left() + S(60), cell.center().y());
        QTest::mouseClick(l->viewport(), Qt::LeftButton, {}, beside);
        QVERIFY(net()->isEnabled(Net::Kad));
        QCOMPARE(l->selectedSourceRows(), QModelIndexList{src});
        QTest::mouseClick(l->viewport(), Qt::LeftButton, {}, box);
        QVERIFY(!net()->isEnabled(Net::Kad));
        QCOMPARE(m->indexOf(Net::Kad).data(Qt::CheckStateRole).toInt(), int(Qt::Unchecked));
        l->setFocus();
        l->setCurrentIndex(l->mapFromSource(src));
        QTest::keyClick(l, Qt::Key_Space);
        QVERIFY(net()->isEnabled(Net::Kad));
        QTest::keyClick(l, Qt::Key_Space);
        QVERIFY(!net()->isEnabled(Net::Kad));
        // a double click on the box, as Qt delivers it: press, release, press, double click, release. Two clicks, as on
        // the check box of Settings; the double click opens nothing and connects nothing
        const ConnState before = net()->status(Net::Kad).state;
        QVERIFY(!net()->isEnabled(Net::Kad));
        QSignalSpy activated(l, &MxListView::rowActivated);
        QTest::mousePress(l->viewport(), Qt::LeftButton, {}, box);
        QVERIFY(!net()->isEnabled(Net::Kad));
        QTest::mouseRelease(l->viewport(), Qt::LeftButton, {}, box);
        QVERIFY(net()->isEnabled(Net::Kad));
        QTest::mousePress(l->viewport(), Qt::LeftButton, {}, box);
        QTest::mouseDClick(l->viewport(), Qt::LeftButton, {}, box);
        QVERIFY(net()->isEnabled(Net::Kad));
        QTest::mouseRelease(l->viewport(), Qt::LeftButton, {}, box);
        QVERIFY(!net()->isEnabled(Net::Kad));
        QCOMPARE(net()->status(Net::Kad).state, before);
        QCOMPARE(activated.size(), 0);
        QCOMPARE(page()->currentTab(), QStringLiteral("overview"));
        auto doubleClick = [l](const QPoint &at) {
            QTest::mousePress(l->viewport(), Qt::LeftButton, {}, at);
            QTest::mouseRelease(l->viewport(), Qt::LeftButton, {}, at);
            QTest::mousePress(l->viewport(), Qt::LeftButton, {}, at);
            QTest::mouseDClick(l->viewport(), Qt::LeftButton, {}, at);
            QTest::mouseRelease(l->viewport(), Qt::LeftButton, {}, at);
        };
        // beside the box: the row is activated (connects), the box stays
        net()->setEnabled(Net::Kad, true);
        doubleClick(beside);
        QVERIFY(net()->isEnabled(Net::Kad));
        QCOMPARE(activated.size(), 1);
        // as with Settings: no question, and the box follows a change made elsewhere
        net()->setEnabled(Net::Kad, false);
        QTRY_COMPARE(m->indexOf(Net::Kad).data(Qt::CheckStateRole).toInt(), int(Qt::Unchecked));
        QVERIFY(m->setData(m->indexOf(Net::Kad), Qt::Checked, Qt::CheckStateRole));
        QVERIFY(net()->isEnabled(Net::Kad));
    }

    // the classic column: the three group boxes of the OctoMX Peer Network tab of 6.13, secondary first, explanations shown,
    // the list beside it; all inside the smallest window
    void theClassicOverview()
    {
        page()->selectSubTab(QStringLiteral("overview"));
        OverviewTab *o = page()->overview();
        QStringList titles;
        for (const char *n : {"groupConnectionStatus", "groupNetworkIdentity", "groupConnectionType"})
            titles << o->findChild<QGroupBox *>(QLatin1String(n))->title();
        QCOMPARE(titles, (QStringList{QStringLiteral("Connection Status"), QStringLiteral("Network Identity"), QStringLiteral("Connection Type")}));
        auto *second = o->findChild<QRadioButton *>(QStringLiteral("radioSecondary"));
        auto *first = o->findChild<QRadioButton *>(QStringLiteral("radioPrimary"));
        QVERIFY(second->y() < first->y());
        QCOMPARE(second->toolTip(), QStringLiteral("A shorter status line (only the time online) and no Host button for chat rooms. Searching, chat and downloads work the same."));
        QCOMPARE(first->toolTip(), QStringLiteral("The status line counts your connections and searches per minute, and the Chat page offers Host for new rooms (the default)."));
        const QList<WrapLabel *> texts = o->findChild<QGroupBox *>(QStringLiteral("groupConnectionType"))->findChildren<WrapLabel *>();
        QCOMPARE(texts.size(), 2);
        for (WrapLabel *w : texts) QVERIFY(w->isVisibleTo(o) && !w->text().isEmpty());
        const QSize was = m_app.mw->size();
        m_app.mw->resize(647, 542);
        QTRY_COMPARE(m_app.mw->width(), 647);
        QVERIFY(page()->networkList()->width() > S(100));
        QVERIFY(page()->networkList()->x() >= o->findChild<QGroupBox *>(QStringLiteral("groupConnectionType"))->geometry().right());
        for (QWidget *w : o->findChildren<QWidget *>(QString(), Qt::FindDirectChildrenOnly)) {
            if (w->isHidden() || w == page()->networkList()) continue;
            QVERIFY2(QRect(0, 0, S(486), o->height()).contains(w->geometry()), qPrintable(w->objectName()));
        }
        for (WrapLabel *w : texts) QVERIFY2(w->parentWidget()->rect().contains(w->geometry()), qPrintable(w->text()));
        m_app.mw->resize(was);
    }

    void connectionType()
    {
        page()->selectSubTab(QStringLiteral("overview"));
        auto *second = page()->findChild<QRadioButton *>(QStringLiteral("radioSecondary"));
        auto *first = page()->findChild<QRadioButton *>(QStringLiteral("radioPrimary"));
        second->click();
        QVERIFY(!m_app.core->settings()->b(keys::identity::PrimaryConnection));
        QCOMPARE(page()->statusFields(), QStringList{QStringLiteral("Online")});
        first->click();
        QVERIFY(m_app.core->settings()->b(keys::identity::PrimaryConnection));
    }

    void theWindowForAdding()
    {
        ServerDialog d(QStringLiteral("Add"));
        d.setNetworks({{Net::ED2K, QStringLiteral("eD2k"), 4661}, {Net::Gnutella, QStringLiteral("Gnutella"), 6346}}, Net::ED2K);
        auto *host = d.findChild<QLineEdit *>(QStringLiteral("serverHost"));
        auto *port = d.findChild<QLineEdit *>(QStringLiteral("serverPort"));
        auto *combo = d.findChild<QComboBox *>(QStringLiteral("serverNetwork"));
        QVERIFY(!combo->isHidden());
        host->setText(QStringLiteral("192.0.2.9"));
        QCOMPARE(d.address(), QStringLiteral("192.0.2.9:4661"));
        QCOMPARE(d.network(), Net::ED2K);
        combo->setCurrentIndex(1);   // a port nobody typed follows the network
        QCOMPARE(d.address(), QStringLiteral("192.0.2.9:6346"));
        QCOMPARE(d.network(), Net::Gnutella);
        port->setText(QStringLiteral("7000"));
        combo->setCurrentIndex(0);   // a typed one stays
        QCOMPARE(d.address(), QStringLiteral("192.0.2.9:7000"));
        // ed3k: one link
        ServerDialog link(QStringLiteral("Add"));
        link.setByLink();
        link.findChild<QLineEdit *>(QStringLiteral("serverHost"))->setText(QStringLiteral("ed3k:node:abc"));
        QCOMPARE(link.address(), QStringLiteral("ed3k:node:abc"));
        QVERIFY(link.findChild<QLineEdit *>(QStringLiteral("serverPort"))->isHidden());
        QVERIFY(link.findChild<QComboBox *>(QStringLiteral("serverNetwork"))->isHidden());
        // every shown row inside the window, the buttons below the last
        for (ServerDialog *w : {&d, &link})
            for (QWidget *c : w->findChildren<QWidget *>(QString(), Qt::FindDirectChildrenOnly))
                if (!c->isHidden()) QVERIFY2(w->rect().contains(c->geometry()), qPrintable(c->objectName()));
    }

    // the menu acts on the row it was opened on, kept when the selection changes while it is open
    void theMenuKeepsItsRow()
    {
        page()->selectSubTab(QStringLiteral("gnutella"));
        NetworkTab *t = page()->tab(Net::Gnutella);
        const QString up = QStringLiteral("192.0.2.44:6346");
        select(t, {QStringLiteral("192.0.2.91:6346")});
        t->showMenu(t->list()->mapFromSource(t->model()->indexOf(up)), QPoint(10, 10));
        // the window of Edit closes the menu, which deletes itself: a guarded pointer
        QPointer<QMenu> menu = t->findChild<QMenu *>(QStringLiteral("serverMenu"));
        QVERIFY(menu);
        QAction *edit = nullptr;
        for (QAction *a : menu->actions())
            if (a->text() == QStringLiteral("Edit")) edit = a;
        QVERIFY(edit && edit->isEnabled());
        t->list()->clearSelection();
        QString host;
        QTimer::singleShot(0, this, [&] {
            if (auto *d = qobject_cast<ServerDialog *>(QApplication::activeModalWidget())) {
                host = d->findChild<QLineEdit *>(QStringLiteral("serverHost"))->text();
                d->reject();
            }
        });
        edit->trigger();
        if (menu) menu->close();
        QCOMPARE(host, QStringLiteral("192.0.2.44"));
    }

    // [6.13] Edit moves a server to another network
    void editMovesAServer()
    {
        page()->selectSubTab(QStringLiteral("gnutella"));
        NetworkTab *t = page()->tab(Net::Gnutella);
        const QString id = QStringLiteral("192.0.2.91:6346");
        select(t, {id});
        bool seen = false;
        QTimer::singleShot(0, this, [&] {
            auto *d = qobject_cast<ServerDialog *>(QApplication::activeModalWidget());
            if (!d) return;
            seen = true;
            auto *combo = d->findChild<QComboBox *>(QStringLiteral("serverNetwork"));
            combo->setCurrentIndex(combo->findText(QStringLiteral("OctoMX")));
            QCOMPARE(d->findChild<QLineEdit *>(QStringLiteral("serverPort"))->text(), QStringLiteral("6699"));
            d->accept();
        });
        button(t, "btnSrvEdit")->click();
        QVERIFY(seen);
        bool there = false;
        for (const ServerEntry &e : net()->servers(Net::Overlay)) there = there || e.address == QStringLiteral("192.0.2.91:6699");
        QVERIFY(there);
        for (const ServerEntry &e : net()->servers(Net::Gnutella)) QVERIFY(e.id != id);
        uib::settleServers(m_app.core);
        QVERIFY(!t->model()->rowAt(t->model()->indexOf(id)).hasServer);
    }

    void whichRowsCanDoWhat()
    {
        ServerEntry e;
        e.id = QStringLiteral("x");
        e.state = ConnState::Connected;
        QVERIFY(!rowCan(Net::Kad, NetworkActions::Remove, e));       // a contact met on the network
        QVERIFY(!rowCan(Net::Overlay, NetworkActions::ConnectRow, e));   // linked already
        QVERIFY(rowCan(Net::Overlay, NetworkActions::DisconnectRow, e));
        QVERIFY(!rowCan(Net::Web, NetworkActions::Remove, e));       // a built-in index
        QVERIFY(!rowCan(Net::Rats, NetworkActions::ConnectRow, e));
        e.isStatic = true;
        QVERIFY(rowCan(Net::Kad, NetworkActions::Remove, e));
        QVERIFY(rowCan(Net::Web, NetworkActions::Remove, e));
        QVERIFY(!rowCan(Net::Http, NetworkActions::Add, e));
    }

    void hiddenAddresses()
    {
        page()->selectSubTab(QStringLiteral("ed2k"));
        ServerModel *m = page()->tab(Net::ED2K)->model();
        const QModelIndex i = m->index(0, 0);
        const QString address = m->rowAt(i).server.address;
        page()->setAddressesHidden(true);
        QVERIFY(m_app.core->settings()->b(keys::ui::NetworkMapHideAddresses));   // the setting, which every view follows
        QVERIFY(hideAddresses());
        for (int r = 0; r < m->rowCount(); ++r)
            QVERIFY(!m->index(r, 1).data().toString().contains(QLatin1Char(':')));
        // a server without a name is called by its address, in its row and in the state of its network
        NetRow r;
        r.hasServer = true;
        r.server.net = Net::ED2K;
        r.server.address = QStringLiteral("192.0.2.9:4661");
        for (const char *name : {"192.0.2.9:4661", "192.0.2.9"}) {
            r.server.name = QString::fromLatin1(name);
            QVERIFY2(!ServerModel::rowName(r).contains(QLatin1String("192.")), qPrintable(ServerModel::rowName(r)));
        }
        // [6.17] a version is no address; a dotted quad in a name its owner chose is one (only a program keeps it: H3)
        r.server.name = QStringLiteral("eMule 0.50a");
        QCOMPARE(ServerModel::rowName(r), r.server.name);
        r.server.name = QStringLiteral("Client 2.7.10.2");
        QCOMPARE(ServerModel::rowName(r), QStringLiteral("Client hidden"));
        const QString state = QStringLiteral("Connected to %1 (HighID)");
        QVERIFY(!page()->servers()->withoutNetworkAddresses(Net::ED2K, state.arg(address)).contains(address.section(QLatin1Char(':'), 0, 0)));
        page()->setAddressesHidden(false);
        QVERIFY(!hideAddresses());
        QCOMPARE(m->index(0, 1).data().toString(), address);
        QCOMPARE(page()->servers()->withoutNetworkAddresses(Net::ED2K, state.arg(address)), state.arg(address));
    }

    // a map through its tab: the rows and their cells, the header [mutant 16], no map words while the tab is not shown
    void aMapThroughItsTab()
    {
        page()->selectSubTab(QStringLiteral("ed2k"));
        NetworkTab *t = page()->tab(Net::ED2K);
        const NetworkMap map = ed2kMap();
        const QString base = NetworkTab::stateOf(net(), Net::ED2K, page()->reachNotes().value(0).net == Net::ED2K ? page()->reachNotes().value(0) : ReachNote()).text;
        QCOMPARE(base, QStringLiteral("Ready (%1 users, %2 files) High ID").arg(fmt::number(512341), fmt::number(98123456)));   // [maps-618] B3 in the page's form
        t->showMap(map, MapHistory());
        // [maps-3] the words of the view's context NetworkMaps ("3 of 4 servers answer" once the catalogue has them there)
        QCOMPARE(t->stateText(), base + QStringLiteral(", ")
                                     + QCoreApplication::translate("NetworkMaps", "%1 of %n server(s) answer", nullptr, 4).arg(fmt::number(3)));
        QCOMPARE(cells(t, QStringLiteral("192.0.2.150:4661")),
                 (QStringList{QStringLiteral("Sample Server Nine"), QStringLiteral("192.0.2.150:4661"), QStringLiteral("Answers"), QStringLiteral("85 ms"),
                              fmt::number(1234), fmt::number(56789), QString(), QStringLiteral("obfuscation, over 4 GB")}));
        QCOMPARE(cells(t, QStringLiteral("203.0.113.5:4232")).mid(0, 4),
                 (QStringList{QStringLiteral("GrupoTS Server"), QStringLiteral("203.0.113.5:4232"), QStringLiteral("No answer"), QString()}));
        QCOMPARE(t->model()->rowCount(), net()->servers(Net::ED2K).size() + 1);   // the servers, then the node that is none
        // the strip and a hidden tab never carry the words of a map
        auto *strip = page()->findChild<TabStrip *>(QStringLiteral("networkMapsTabs"));
        QVERIFY(!strip->tabButton(strip->currentIndex())->toolTip().contains(QStringLiteral("answer")));
        page()->selectSubTab(QStringLiteral("kad"));
        QCOMPARE(t->stateText(), base);
        page()->selectSubTab(QStringLiteral("ed2k"));
    }

    // [e H1] 2,000 rows, all selected (Ctrl+A), sorted by a column: a map in which nothing shown changed repaints nothing
    // and refreshes the buttons once; one in which everything changed is one dataChanged
    void twoThousandRowsAllSelected()
    {
        page()->selectSubTab(QStringLiteral("ed2k"));
        NetworkTab *t = page()->tab(Net::ED2K);
        NetworkMap map = ed2kMap();
        for (int i = 0; i < 2000; ++i) {
            MapNode n;
            n.id = QStringLiteral("203.0.113.%1:%2").arg(i % 250).arg(5000 + i / 250);
            n.address = n.id;
            mx::ed2kmap::Node d;
            d.state = mx::ed2kmap::ServerState::Answers;
            d.statusAnswerMs = 10 + i % 300;
            d.lastStatusAnswer = 1000;
            n.detail = d;
            map.nodes << n;
        }
        t->showMap(map, MapHistory());
        t->list()->sortByColumn(3, Qt::AscendingOrder);
        t->list()->setFocus();
        QTest::keyClick(t->list(), Qt::Key_A, Qt::ControlModifier);
        const int rows = t->model()->rowCount();   // the servers of eD2k and the nodes of the map
        QVERIFY(rows >= 2004);
        QCOMPARE(t->list()->selectedSourceRows().size(), rows);
        const auto *proxy = qobject_cast<const QSortFilterProxyModel *>(t->list()->model());
        QVERIFY(proxy);
        QSignalSpy changed(t->model(), &QAbstractItemModel::dataChanged);
        QSignalSpy layout(proxy, &QAbstractItemModel::layoutChanged);
        const int refreshes = t->buttonRefreshes();
        for (MapNode &n : map.nodes)   // no column shows it of a server that answers (of the one we are logged in to it does)
            if (n.detail.get<mx::ed2kmap::Node>()->state == mx::ed2kmap::ServerState::Answers) n.detail.edit<mx::ed2kmap::Node>().loggedInSince += 1000;
        QElapsedTimer clock;
        clock.start();
        t->showMap(map, MapHistory());
        const qint64 quietMs = clock.elapsed();
        QCOMPARE(changed.size(), 0);
        QCOMPARE(layout.size(), 0);
        QCOMPARE(t->buttonRefreshes(), refreshes + 1);
        for (int i = 4; i < map.nodes.size(); ++i) {   // the order turns round
            mx::ed2kmap::Node &d = map.nodes[i].detail.edit<mx::ed2kmap::Node>();
            d.statusAnswerMs = 1000 - d.statusAnswerMs;
        }
        clock.restart();
        t->showMap(map, MapHistory());
        const qint64 allMs = clock.elapsed();
        QCOMPARE(changed.size(), 1);
        QVERIFY2(layout.size() <= 1, qPrintable(QString::number(layout.size())));
        QCOMPARE(t->buttonRefreshes(), refreshes + 2);
        QCOMPARE(t->list()->selectedSourceRows().size(), rows);
        qInfo("2000 rows, all selected, sorted: nothing shown changed %lld ms, every ping changed %lld ms (shown, not checked)", quietMs, allMs);
        t->showMap(ed2kMap(), MapHistory());
        t->list()->clearSelection();
    }

    // Pause keeps the list and the picture as they are; Go On shows what came meanwhile
    void pauseKeepsTheList()
    {
        page()->selectSubTab(QStringLiteral("ed2k"));
        NetworkTab *t = page()->tab(Net::ED2K);
        QPushButton *pause = button(t, "btnMapPause");
        QVERIFY(!pause->isHidden());
        pause->click();
        QVERIFY(t->isPaused());
        QCOMPARE(pause->text(), QStringLiteral("Go On"));
        const QString id = QStringLiteral("192.0.2.160:4661");
        net()->addServer(Net::ED2K, id);
        QVERIFY(!t->model()->indexOf(id).isValid());
        pause->click();
        QVERIFY(!t->isPaused());
        QCOMPARE(pause->text(), QStringLiteral("Pause"));
        QVERIFY(t->model()->indexOf(id).isValid());
        net()->removeServer(Net::ED2K, id);
    }

    // [maps-618] the charts follow the history: the core says every 10 seconds that a watched map's history has a value more
    // (networkMapHistoryChanged), also while the map stays the same. A tab on the screen and not paused reads it and draws
    // its pictures again; a paused tab and one not on the screen draw nothing; Go On reads the history again
    void chartsFollowTheHistory()
    {
        m_app.mw->resize(1200, 760);
        int withCharts = 0;
        for (const NetworkTabInfo &t : networkTabs()) {
            QVERIFY(page()->selectSubTab(QLatin1String(t.key)));
            NetworkTab *tab = page()->tab(t.net);
            QVERIFY(tab);
            if (!tab->view()) continue;   // HTTP: only a list
            const MapId id = t.net == Net::Unknown ? MapId::I2p : mapIdOf(t.net);
            QVERIFY(!tab->isPaused());
            tab->showMap(net()->networkMap(id), net()->mapHistory(id));
            const MapHistory h0 = net()->mapHistory(id);
            if (h0.series.isEmpty()) {
                QVERIFY(!mockAddMapHistoryValue(m_app.core, id, -1, 1));   // the core says nothing of a map without a history
                continue;
            }
            ++withCharts;
            const QString key = QLatin1String(t.key);
            const QList<MapCanvas *> canvases = tab->findChildren<MapCanvas *>();
            const auto pictures = [&canvases] {
                QList<QImage> l;
                for (MapCanvas *c : canvases) l << c->grab().toImage();
                return l;
            };
            const auto lastOf = [](const MapHistory &h) {
                QList<qint64> l;
                for (const QList<qint64> &v : h.series) l << (v.isEmpty() ? -2 : v.constLast());
                return l;
            };
            qint64 big = 1000;
            for (const QList<qint64> &v : h0.series)
                for (qint64 x : v) big = std::max(big, 10 * x + 1000);
            const NetworkMap mapBefore = tab->view()->map();
            const QList<QImage> before = pictures();

            // on the screen, not paused: the same map, the new history, other pictures
            QVERIFY2(mockAddMapHistoryValue(m_app.core, id, -1, big), qPrintable(key));
            QVERIFY2(net()->networkMap(id) == mapBefore, qPrintable(key));
            QVERIFY2(tab->view()->map() == mapBefore, qPrintable(key));
            QVERIFY2(tab->view()->history().series == net()->mapHistory(id).series, qPrintable(key));
            QVERIFY2(lastOf(tab->view()->history()) == QList<qint64>(h0.series.size(), big), qPrintable(key));
            const QList<QImage> after = pictures();
            QVERIFY2(after != before, qPrintable(key + QStringLiteral(": no picture changed with the history")));

            // paused: the pictures and the history on the tab stand; Go On reads the history again
            QPushButton *pause = button(tab, "btnMapPause");
            pause->click();
            QVERIFY(tab->isPaused());
            const QList<QImage> atPause = pictures();
            QVERIFY2(mockAddMapHistoryValue(m_app.core, id, -1, 7 * big), qPrintable(key));
            emit net()->networkMapHistoryChanged(id);   // (a paused tab does not watch its map: the core would say nothing)
            QCOMPARE(lastOf(tab->view()->history()), QList<qint64>(h0.series.size(), big));
            QVERIFY2(pictures() == atPause, qPrintable(key + QStringLiteral(": a paused picture moved")));
            pause->click();
            QVERIFY(!tab->isPaused());
            QVERIFY2(lastOf(tab->view()->history()) == QList<qint64>(h0.series.size(), 7 * big), qPrintable(key + QStringLiteral(": Go On did not read the history")));

            // not on the screen: nothing is drawn, the history on the tab stands; shown again it is read again
            QVERIFY(page()->selectSubTab(QStringLiteral("overview")));
            QList<int> draws;
            for (MapCanvas *c : canvases) draws << c->draws();
            emit net()->networkMapHistoryChanged(id);
            QList<int> drawsAfter;
            for (MapCanvas *c : canvases) drawsAfter << c->draws();
            QCOMPARE(drawsAfter, draws);
            QCOMPARE(lastOf(tab->view()->history()), QList<qint64>(h0.series.size(), 7 * big));
            mockForgetMapHistoryValues(m_app.core);
            QVERIFY(page()->selectSubTab(key));
            QVERIFY2(tab->view()->history().series == h0.series, qPrintable(key + QStringLiteral(": shown again, the history was not read")));
        }
        QVERIFY(withCharts >= 5);
    }

    // a double click on a dot goes to its row and connects nothing
    void doubleClickOnTheMap()
    {
        m_app.mw->activateWindow();
        page()->selectSubTab(QStringLiteral("ed2k"));
        NetworkTab *t = page()->tab(Net::ED2K);
        t->list()->clearSelection();
        QSignalSpy changed(net(), &NetworkService::serversChanged);
        bool found = false;
        for (MapCanvas *c : t->findChildren<MapCanvas *>())
            for (const MapHit &h : c->hits()) {
                if (h.id.isEmpty() || !t->model()->indexOf(h.id).isValid()) continue;
                // the smallest thing under the mouse is the one meant, which can be another dot
                QTest::mouseDClick(c, Qt::LeftButton, {}, (h.area.center() + c->contentsRect().topLeft()).toPoint());
                found = true;
                break;
            }
        QVERIFY(found);
        QCOMPARE(t->list()->selectedSourceRows().size(), 1);
        QCOMPARE(m_app.mw->focusWidget(), static_cast<QWidget *>(t->list()));
        QVERIFY(changed.isEmpty());
    }

    // ed3k's Import Nodes gives every file to ed3k, never to eD2k (the button of 6.13 sniffed the file: that stays with
    // eD2k's Import .MET). The demo core takes any text list as a list of nodes.
    void importNodesOfEd3k()
    {
        QTemporaryDir dir;
        const QString junk = dir.filePath(QStringLiteral("servers.txt"));
        QFile f(junk);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("192.0.2.31:4661 Sample Server\n");
        f.close();
        const qsizetype ed2k = net()->servers(Net::ED2K).size(), ed3k = net()->servers(Net::Ed3k).size();
        NetworksPage::s_importHook = [junk](QWidget *) { return junk; };
        page()->selectSubTab(QStringLiteral("ed3k"));
        button(page()->tab(Net::Ed3k), "btnImportNodes")->click();
        NetworksPage::s_importHook = nullptr;
        QCOMPARE(page()->lastImportMessage(), QStringLiteral("1 ed3k node imported."));
        QCOMPARE(net()->servers(Net::ED2K).size(), ed2k);
        QCOMPARE(net()->servers(Net::Ed3k).size(), ed3k + 1);
    }

    // the texts of the message boxes a click opens, each answered: a question with `answer`, any other box with Ok
    QStringList boxesOf(const std::function<void()> &click, QMessageBox::StandardButton answer)
    {
        QStringList said;
        QTimer clicks;
        connect(&clicks, &QTimer::timeout, this, [&] {
            if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
                said << box->text();
                const bool question = box->standardButtons() & QMessageBox::Cancel;
                if (QAbstractButton *b = box->button(question ? answer : QMessageBox::Ok)) b->click();
                else box->reject();
            }
        });
        clicks.start(10);
        click();
        clicks.stop();
        return said;
    }
    QString webId(RemoveReason why) const
    {
        for (const ServerEntry &e : net()->servers(Net::Web))
            if (e.removeReason == why) return e.id;
        return {};
    }

    // [maps-3] Web: Remove deletes an installed index's file for good, and the question says so; [maps-618] A3 it names
    // what goes: the index and its file, or the names of up to 10 indexes and "and %n more", and how many of the
    // selection stay. An index Remove cannot take is never named in it; the other tabs keep the released question
    void webRemoveSaysTheFileIsDeleted()
    {
        page()->selectSubTab(QStringLiteral("web"));
        NetworkTab *t = page()->tab(Net::Web);
        QList<NetRow> mine, builtIn;
        for (const NetRow &r : t->model()->rows())
            if (r.hasServer) (rowCan(Net::Web, NetworkActions::Remove, r.server) ? mine : builtIn) << r;
        QVERIFY(!mine.isEmpty() && builtIn.size() >= 2);
        const QString name = ServerModel::rowName(mine.first());
        QCOMPARE(name, QStringLiteral("My Index"));
        QCOMPARE(ServerActions::removeQuestion({mine.first()}), QStringLiteral("Remove the index My Index? Its file my-index.json is deleted."));
        NetRow noFile = mine.first();
        noFile.server.removeFile.clear();
        QCOMPARE(ServerActions::removeQuestion({noFile}), QStringLiteral("Remove the index My Index? Its definition file is deleted."));
        QCOMPARE(ServerActions::removeQuestion({mine.first(), mine.first(), mine.first()}),
                 QStringLiteral("Remove these 3 indexes? Their files are deleted:\nMy Index\nMy Index\nMy Index"));
        QList<NetRow> twelve;
        for (int i = 0; i < 12; ++i) {
            NetRow r = mine.first();
            r.server.name = QStringLiteral("Index %1").arg(i + 1);
            twelve << r;
        }
        QStringList lines{QStringLiteral("Remove these 12 indexes? Their files are deleted:")};
        for (int i = 0; i < 10; ++i) lines << QStringLiteral("Index %1").arg(i + 1);
        lines << QStringLiteral("and 2 more");
        QCOMPARE(ServerActions::removeQuestion(twelve), lines.join(QLatin1Char('\n')));
        // (one left out: "stays" in the English catalogue, tools/lang/en_plurals.txt)
        QCOMPARE(ServerActions::removeQuestion({mine.first()}, 3),
                 QStringLiteral("Remove the index My Index? Its file my-index.json is deleted.\n\n3 of the selected indexes cannot be removed here and stay in the list."));
        // the question on the screen, for the one index and for a selection that mixes it with built-in ones: only the
        // installed one goes, the question names it alone and counts the others; Cancel removes nothing
        const qsizetype before = net()->servers(Net::Web).size();
        const QString one = QStringLiteral("Remove the index My Index? Its file my-index.json is deleted.");
        const QString left = one + QStringLiteral("\n\n2 of the selected indexes cannot be removed here and stay in the list.");
        for (const auto &[ids, want] : QList<QPair<QStringList, QString>>{{{mine.first().id}, one}, {{mine.first().id, builtIn.at(0).id, builtIn.at(1).id}, left}}) {
            select(t, ids);
            QVERIFY(button(t, "btnSrvRemove")->isEnabled());
            const QStringList said = boxesOf([&] { button(t, "btnSrvRemove")->click(); }, QMessageBox::Cancel);
            QCOMPARE(said, QStringList{want});
            for (const NetRow &b : builtIn) QVERIFY2(!said.first().contains(ServerModel::rowName(b)), qPrintable(ServerModel::rowName(b)));
            QCOMPARE(net()->servers(Net::Web).size(), before);
        }
        // nothing of the selection can go (the Del key): no question, the reason in a window
        select(t, {webId(RemoveReason::BuiltIn), webId(RemoveReason::SharesItsFile)});
        const QStringList why = boxesOf([&] { t->removeServer(); }, QMessageBox::Ok);
        QCOMPARE(why.size(), 1);
        QVERIFY2(!why.first().contains(QLatin1String("Remove these")) && !why.first().contains(QLatin1String("Remove the index")), qPrintable(why.first()));
        QVERIFY2(why.first().endsWith(QLatin1String("A built-in index can only be switched off.")) || why.first().contains(QLatin1String("holds other indexes too")), qPrintable(why.first()));
        QCOMPARE(net()->servers(Net::Web).size(), before);
        // eD2k: the released question
        t->list()->clearSelection();
        page()->selectSubTab(QStringLiteral("ed2k"));
        NetworkTab *e = page()->tab(Net::ED2K);
        QList<NetRow> servers;
        for (const NetRow &r : e->model()->rows())
            if (r.hasServer && rowCan(Net::ED2K, NetworkActions::Remove, r.server)) servers << r;
        QVERIFY(servers.size() >= 2);
        QCOMPARE(ServerActions::removeQuestion({servers.first()}), QStringLiteral("Remove the server %1?").arg(ServerModel::rowName(servers.first())));
        QCOMPARE(ServerActions::removeQuestion(servers.mid(0, 2)), QStringLiteral("Remove these 2 servers?"));
    }

    // [maps-618] A1 THE reason of every case, word for word: one function for the button's tip, status tip and
    // accessible description, the menu entry's tip and the window. The file is the user's name, shown also with Hide
    // Addresses (it is no address)
    void webRemoveSaysTheTrueReason()
    {
        const QString yours = QStringLiteral(" Remove here deletes only a file that holds one index alone. Edit or delete this file yourself: it is with your index definitions in OctoMX's profile folder.");
        const QList<QPair<RemoveReason, QString>> want{
            {RemoveReason::BuiltIn, QStringLiteral("A built-in index can only be switched off.")},
            {RemoveReason::BuiltInChangedByAFile, QStringLiteral("This built-in index is changed by your file a.json. It can only be switched off; without that file it is the built-in index again.") + yours},
            {RemoveReason::SharesItsFile, QStringLiteral("Its file a.json holds other indexes too.") + yours},
            {RemoveReason::FileHoldsMore, QStringLiteral("Its file a.json holds more than this index, or this index twice.") + yours},
            {RemoveReason::InTwoFiles, QStringLiteral("It is defined in more than one of your files (the first is a.json).") + yours},
            {RemoveReason::InMainFile, QStringLiteral("It is defined in a.json, the file of several indexes.") + yours},
            {RemoveReason::NotAPlainFile, QStringLiteral("Its file a.json or the folder of your index definitions is a link, so OctoMX does not delete it.") + yours},
            {RemoveReason::Gone, QStringLiteral("Its file is no longer there.")},
            {RemoveReason::DeleteFailed, QStringLiteral("Its file a.json could not be deleted: Access is denied")},
            {RemoveReason::Removable, QString()},
        };
        for (const auto &[why, words] : want) {
            ServerEntry e;
            e.net = Net::Web;
            e.id = QStringLiteral("x");
            e.removeReason = why;
            e.removeFile = QStringLiteral("a.json");
            e.removeError = QStringLiteral("Access is denied");
            e.isStatic = why == RemoveReason::Removable;
            QCOMPARE(ServerActions::removeReasonWords(e), words);   // (the system's words as they came)
        }
        // on the screen: each demo index that cannot go says its own reason, in every place, also with Hide Addresses
        page()->selectSubTab(QStringLiteral("web"));
        NetworkTab *t = page()->tab(Net::Web);
        QPushButton *rm = button(t, "btnSrvRemove");
        for (const bool hidden : {false, true}) {
            page()->setAddressesHidden(hidden);
            for (const ServerEntry &e : net()->servers(Net::Web)) {
                if (e.removeReason == RemoveReason::Removable) continue;
                select(t, {e.id});
                const QString why = ServerActions::removeReasonWords(e);
                QVERIFY(!why.isEmpty());
                // [6.17] L2: under Hide Addresses the file's name follows the rule of a name (often the index's host)
                if (!e.removeFile.isEmpty() && e.removeReason != RemoveReason::BuiltIn) QVERIFY2(why.contains(e.removeFile) != hidden, qPrintable(why));
                QVERIFY(!rm->isEnabled());
                QCOMPARE(rm->toolTip(), why);
                QCOMPARE(rm->statusTip(), why);
                QCOMPARE(rm->accessibleDescription(), why);
                uib::armMenu();
                t->showMenu(t->list()->mapFromSource(t->model()->indexOf(e.id)), m_app.mw->mapToGlobal(QPoint(50, 50)));
                QMenu *menu = uib::waitMenu("web, an index Remove cannot take");
                QVERIFY(menu);
                QAction *entry = nullptr;
                for (QAction *a : menu->actions())
                    if (a->text().remove(QLatin1Char('&')) == QLatin1String("Remove")) entry = a;
                QVERIFY(entry && !entry->isEnabled());
                QCOMPARE(entry->toolTip().replace(QLatin1Char('\n'), QLatin1Char(' ')), why);   // (a menu's tip is wrapped into lines)
                QCOMPARE(entry->statusTip().replace(QLatin1Char('\n'), QLatin1Char(' ')), why);
                menu->close();
                QTRY_VERIFY(!uib::openMenu());
            }
        }
        page()->setAddressesHidden(false);
        QCOMPARE(ServerActions::removeReasonWords(net()->servers(Net::Web).at(0)).isEmpty(), net()->servers(Net::Web).at(0).removeReason == RemoveReason::Removable);
        t->list()->clearSelection();
        QCOMPARE(rm->accessibleDescription(), QString());
    }

    // [maps-618] A2 the plugin decides again when Remove is pressed: a row still there after it was refused or its file
    // could not be deleted, and a window says why at once (not only a line in Server Messages): the system's words as
    // they came
    void webRemoveRefusedSaysWhyInAWindow()
    {
        page()->selectSubTab(QStringLiteral("web"));
        NetworkTab *t = page()->tab(Net::Web);
        net()->addServer(Net::Web, QStringLiteral("/home/user/indexes/locked-index.json"), QStringLiteral("Locked Index"));   // the demo cannot delete it
        net()->addServer(Net::Web, QStringLiteral("/home/user/indexes/spare-index.json"), QStringLiteral("Spare Index"));
        uib::settleServers(m_app.core);
        QString locked, spare;
        for (const ServerEntry &e : net()->servers(Net::Web)) {
            if (e.name == QLatin1String("Locked Index")) locked = e.id;
            if (e.name == QLatin1String("Spare Index")) spare = e.id;
        }
        QVERIFY(!locked.isEmpty() && !spare.isEmpty());
        select(t, {locked});
        QStringList said = boxesOf([&] { button(t, "btnSrvRemove")->click(); }, QMessageBox::Ok);
        QCOMPARE(said, (QStringList{QStringLiteral("Remove the index Locked Index? Its file locked-index.json is deleted."),
                                    QStringLiteral("The index Locked Index was not removed. Its file locked-index.json could not be deleted: Permission denied")}));
        QVERIFY(t->model()->indexOf(locked).isValid());
        // now the row says it (greyed, the same words). [mac-617] once the list has the server's new state: it comes with
        // the next refresh of the servers, which a slow runner had not done yet (Mac run 7, arm64: the button still had its
        // own tip)
        uib::settleServers(m_app.core);
        QTRY_COMPARE_WITH_TIMEOUT([&] { select(t, {locked}); return button(t, "btnSrvRemove")->toolTip(); }(),
                                  QStringLiteral("Its file locked-index.json could not be deleted: Permission denied"), 5000);
        // one that goes: no second window
        select(t, {spare});
        said = boxesOf([&] { button(t, "btnSrvRemove")->click(); }, QMessageBox::Ok);
        QCOMPARE(said, QStringList{QStringLiteral("Remove the index Spare Index? Its file spare-index.json is deleted.")});
        uib::settleServers(m_app.core);
        QVERIFY(!t->model()->indexOf(spare).isValid());
        net()->removeServer(Net::Web, locked);   // (the demo keeps it: it says why)
        t->list()->clearSelection();
    }

    // [maps-3] Web: a greyed Remove says why, on the button and in the menu; nothing is hidden or moved, and the other
    // tabs keep their tip
    void webRemoveGreyedSaysWhy()
    {
        page()->selectSubTab(QStringLiteral("web"));
        NetworkTab *t = page()->tab(Net::Web);
        QPushButton *rm = button(t, "btnSrvRemove");
        const QString classic = QStringLiteral("Remove the selected server from the list");
        const QString mineId = webId(RemoveReason::Removable), builtInId = webId(RemoveReason::BuiltIn);
        QVERIFY(!mineId.isEmpty() && !builtInId.isEmpty());
        t->list()->clearSelection();
        QVERIFY(!rm->isEnabled() && rm->isVisible());
        QCOMPARE(rm->toolTip(), classic);                              // nothing selected: nothing to explain
        select(t, {builtInId});
        QVERIFY(!rm->isEnabled() && rm->isVisible());
        QCOMPARE(rm->toolTip(), ServerActions::builtInIndexWords());
        QCOMPARE(rm->toolTip(), QStringLiteral("A built-in index can only be switched off."));
        uib::armMenu();
        t->showMenu(t->list()->mapFromSource(t->model()->indexOf(builtInId)), m_app.mw->mapToGlobal(QPoint(50, 50)));
        QMenu *menu = uib::waitMenu("web, a built-in index");
        QVERIFY(menu);
        QAction *entry = nullptr;
        for (QAction *a : menu->actions())
            if (a->text().remove(QLatin1Char('&')) == QLatin1String("Remove")) entry = a;
        QVERIFY(entry && !entry->isEnabled() && entry->isVisible());
        QCOMPARE(entry->toolTip(), ServerActions::builtInIndexWords());
        QVERIFY(menu->toolTipsVisible());
        menu->close();
        QTRY_VERIFY(!uib::openMenu());
        // two that cannot go: the first one's reason after its name
        select(t, {builtInId, webId(RemoveReason::SharesItsFile)});
        QVERIFY(!rm->isEnabled());
        QVERIFY2(rm->toolTip().contains(QLatin1String(": ")), qPrintable(rm->toolTip()));
        select(t, {mineId, builtInId});                                // mixed: Remove can act (on the installed one)
        QVERIFY(rm->isEnabled());
        QCOMPARE(rm->toolTip(), classic);
        select(t, {mineId});
        QVERIFY(rm->isEnabled());
        QCOMPARE(rm->toolTip(), classic);
        // eD2k: the classic tip also when greyed
        NetworkTab *e = page()->tab(Net::ED2K);
        page()->selectSubTab(QStringLiteral("ed2k"));
        e->list()->clearSelection();
        QCOMPARE(button(e, "btnSrvRemove")->toolTip(), classic);
        t->list()->clearSelection();
    }

    // a wrong ed3k link: the user is told, and the window comes back with it
    void aWrongLinkIsSaid()
    {
        page()->selectSubTab(QStringLiteral("ed3k"));
        NetworkTab *t = page()->tab(Net::Ed3k);
        const qsizetype before = net()->servers(Net::Ed3k).size();
        const QString wrong = QStringLiteral("ed3k:node?id=12&ep=nowhere");
        int step = 0;
        QString said, again;
        QTimer clicks;
        connect(&clicks, &QTimer::timeout, this, [&] {
            QWidget *w = QApplication::activeModalWidget();
            if (auto *box = qobject_cast<QMessageBox *>(w)) {
                said = box->text();
                step = 2;
                box->accept();
            } else if (auto *d = qobject_cast<ServerDialog *>(w)) {
                auto *host = d->findChild<QLineEdit *>(QStringLiteral("serverHost"));
                if (step == 0) {
                    host->setText(wrong);
                    step = 1;
                    d->accept();
                } else if (step == 2) {
                    again = host->text();
                    step = 3;
                    d->reject();
                }
            }
        });
        clicks.start(20);
        t->findChild<QPushButton *>(QStringLiteral("btnSrvAdd_ed3k"))->click();
        clicks.stop();
        QCOMPARE(step, 3);
        QVERIFY2(said.contains(wrong), qPrintable(said));
        QCOMPARE(again, wrong);
        QCOMPARE(net()->servers(Net::Ed3k).size(), before);
    }

    // [maps-618] ed3k: a node the network refuses (an address of a local network) is refused by the plugin and only
    // written in the log; the tab sees no row of it after Add and says so in a window. A node it takes: no window
    void aRefusedNodeIsSaid()
    {
        page()->selectSubTab(QStringLiteral("ed3k"));
        NetworkTab *t = page()->tab(Net::Ed3k);
        const qsizetype before = net()->servers(Net::Ed3k).size();
        const auto add = [&](const QString &link) {
            QStringList said;
            bool typed = false;
            QTimer clicks;
            connect(&clicks, &QTimer::timeout, this, [&] {
                QWidget *w = QApplication::activeModalWidget();
                if (auto *box = qobject_cast<QMessageBox *>(w)) {
                    said << box->text();
                    box->accept();
                } else if (auto *d = qobject_cast<ServerDialog *>(w); d && !typed) {
                    d->findChild<QLineEdit *>(QStringLiteral("serverHost"))->setText(link);
                    typed = true;
                    d->accept();
                }
            });
            clicks.start(20);
            button(t, "btnSrvAdd")->click();
            QTest::qWait(60);   // a window after the dialog
            clicks.stop();
            return said;
        };
        const QString refused = QStringLiteral("ed3k:node?id=00112233445566778899aabbccddee01&ep=192.168.1.23:4662");
        QCOMPARE(add(refused), QStringList{QStringLiteral("The node was not added. The reason is in the log file (logs/octomx.log in your profile).")});
        QCOMPARE(net()->servers(Net::Ed3k).size(), before);
        const QString taken = QStringLiteral("ed3k:node?id=00112233445566778899AABBCCDDEE02&ep=192.0.2.32:4662");
        QCOMPARE(add(taken), QStringList());
        QCOMPARE(net()->servers(Net::Ed3k).size(), before + 1);
        QCOMPARE(add(taken), QStringList());   // there already: it stays, nothing to say
        QCOMPARE(net()->servers(Net::Ed3k).size(), before + 1);
        net()->removeServer(Net::Ed3k, QStringLiteral("00112233445566778899aabbccddee02"));
        QCOMPARE(net()->servers(Net::Ed3k).size(), before);
    }

    // [rev2] R1: with Hide Addresses on, the Edit window the tab opens shows no address (it is a window of the page: a
    // screen that is shared shows it)
    void rev2EditUnderHideShowsNoAddress()
    {
        page()->selectSubTab(QStringLiteral("gnutella"));
        NetworkTab *t = page()->tab(Net::Gnutella);
        const QString id = QStringLiteral("192.0.2.44:6346");
        select(t, {id});
        page()->setAddressesHidden(true);
        const auto shownAgain = qScopeGuard([this] { page()->setAddressesHidden(false); });
        QString host, port;
        bool seen = false;
        QTimer::singleShot(0, this, [&] {
            if (auto *d = qobject_cast<ServerDialog *>(QApplication::activeModalWidget())) {
                seen = true;
                host = d->findChild<QLineEdit *>(QStringLiteral("serverHost"))->text();
                port = d->findChild<QLineEdit *>(QStringLiteral("serverPort"))->text();
                d->reject();
            }
        });
        button(t, "btnSrvEdit")->click();
        // [rev2, seventh pass] the fix greys Edit under Hide Addresses (the coordinator's A1-1): then no window opens, and
        // the slot itself (a shortcut, a later caller) opens none either; the button says why. A window that opens
        // must show no address (below)
        if (!seen) {
            QVERIFY2(!button(t, "btnSrvEdit")->isEnabled(), "no Edit window opened and the button is not greyed");
            QVERIFY2(button(t, "btnSrvEdit")->toolTip() == ServerActions::hiddenWindowWords(), "the greyed Edit does not say why");
            QTimer::singleShot(0, this, [&] {
                if (auto *d = qobject_cast<ServerDialog *>(QApplication::activeModalWidget())) {
                    seen = true;
                    host = d->findChild<QLineEdit *>(QStringLiteral("serverHost"))->text();
                    port = d->findChild<QLineEdit *>(QStringLiteral("serverPort"))->text();
                    d->reject();
                }
            });
            t->editServer();
            QCoreApplication::processEvents();
        }
        t->list()->clearSelection();
        QVERIFY2(!host.contains(QLatin1String("192.0.2.44")) && port != QLatin1String("6346"),
                 qPrintable(QStringLiteral("Hide Addresses is on and the Edit window shows host \"%1\" port \"%2\"").arg(host, port)));
    }

    // [rev2] R1: with Hide Addresses on, the window after a wrong ed3k link repeats the link, and with it the address
    void rev2WrongLinkUnderHideShowsNoAddress()
    {
        page()->selectSubTab(QStringLiteral("ed3k"));
        NetworkTab *t = page()->tab(Net::Ed3k);
        page()->setAddressesHidden(true);
        const auto shownAgain = qScopeGuard([this] { page()->setAddressesHidden(false); });
        const QString wrong = QStringLiteral("ed3k:node?id=12&ep=198.51.100.77:4662");
        int step = 0;
        QString said;
        QTimer clicks;
        connect(&clicks, &QTimer::timeout, this, [&] {
            QWidget *w = QApplication::activeModalWidget();
            if (auto *box = qobject_cast<QMessageBox *>(w)) {
                said = box->text();
                step = 2;
                box->accept();
            } else if (auto *d = qobject_cast<ServerDialog *>(w)) {
                if (step == 0) {
                    d->findChild<QLineEdit *>(QStringLiteral("serverHost"))->setText(wrong);
                    step = 1;
                    d->accept();
                } else if (step == 2) {
                    step = 3;
                    d->reject();
                }
            }
        });
        clicks.start(20);
        t->findChild<QPushButton *>(QStringLiteral("btnSrvAdd_ed3k"))->click();
        clicks.stop();
        QCOMPARE(step, 3);
        QVERIFY2(!said.contains(QLatin1String("198.51.100.77")), qPrintable(QStringLiteral("Hide Addresses is on and the window says: ") + said));
    }

    // [rev2] R5: a name or description of a server comes from outside (a server.met, a server's own words, a vendor
    // string): in every list cell of every tab it follows the rule of mapText (no direction marks, no zero width
    // characters, at most kMapTextMax), as the same name in the map does
    void rev2ServerTextsFollowTheMapRule_data()
    {
        QTest::addColumn<int>("n");
        QTest::addColumn<int>("cap");   // what the writer keeps of the outside text (it removes no direction mark)
        QTest::newRow("eD2k server name (server.met, ST_SERVERNAME: left(256))") << int(Net::ED2K) << 256;
        QTest::newRow("Gnutella vendor (User-Agent: left(80))") << int(Net::Gnutella) << 80;
    }
    void rev2ServerTextsFollowTheMapRule()
    {
        QFETCH(int, n);
        QFETCH(int, cap);
        const Net net_ = Net(n);
        NetworkTab *t = page()->tab(net_);
        QVERIFY(t);
        ServerModel *m = t->model();
        ServerEntry e;
        e.net = net_;
        e.id = QStringLiteral("rev2-row");
        e.address = QStringLiteral("198.51.100.200:4661");
        // U+202E turns the rest of the cell around ("Users 10,000"), U+200B and U+2066 hide, then a flood of letters
        e.name = QStringLiteral("Fast ") + QChar(0x202E) + QStringLiteral("000,01 sresU") + QChar(0x200B) + QChar(0x2066)
                 + QString(3000, QLatin1Char('x'));
        e.name.truncate(cap);
        e.description = mx::TypedText::outside(QStringLiteral("desc ") + QChar(0x202E) + QStringLiteral("tsaf yrev"));
        e.state = ConnState::Connected;
        e.isStatic = true;
        const QList<ServerEntry> real = net()->servers(net_);
        m->setServers(real + QList<ServerEntry>{e});
        const auto back = qScopeGuard([&] { m->setServers(real); });
        const QModelIndex row = m->indexOf(e.id);
        QVERIFY(row.isValid());
        for (int c = 0; c < m->columnCount(); ++c)
            for (int role : {int(Qt::DisplayRole), int(Qt::ToolTipRole)}) {
                const QString text = row.siblingAtColumn(c).data(role).toString();
                QVERIFY2(mx::isMapText(text), qPrintable(QStringLiteral("column \"%1\" role %2 shows a text against the rule of mapText (%3 characters, U+202E: %4)")
                                                            .arg(m->headerData(c, Qt::Horizontal, Qt::DisplayRole).toString()).arg(role).arg(text.size())
                                                            .arg(text.contains(QChar(0x202E)) ? QStringLiteral("yes") : QStringLiteral("no"))));
            }
    }

    // [rev2] R1: the windows the page opens follow Hide Addresses: View Server Messages (a server's message that names
    // the user's address; the title of a server without a name) and the Connection Test
    void rev2WindowsOfThePageUnderHide()
    {
        page()->selectSubTab(QStringLiteral("ed2k"));
        NetworkTab *t = page()->tab(Net::ED2K);
        const QList<ServerEntry> servers = net()->servers(Net::ED2K);
        QVERIFY(!servers.isEmpty());
        const ServerEntry s = servers.first();
        page()->setAddressesHidden(true);
        const auto shownAgain = qScopeGuard([this] { page()->setAddressesHidden(false); });
        // the menu entry of the row
        select(t, {s.id});
        t->showMenu(t->list()->mapFromSource(t->model()->indexOf(s.id)), QPoint(10, 10));
        QPointer<QMenu> menu = t->findChild<QMenu *>(QStringLiteral("serverMenu"));
        QVERIFY(menu);
        QAction *msgs = nullptr;
        for (QAction *a : menu->actions())
            if (a->text() == QStringLiteral("View Server Messages")) msgs = a;
        QVERIFY(msgs && msgs->isEnabled());
        msgs->trigger();
        if (menu) menu->close();
        t->list()->clearSelection();
        auto *w = m_app.mw->findChild<ServerMessagesWindow *>(QStringLiteral("serverMessagesWindow"));
        QVERIFY(w);
        // a message of the server while the window is open (eD2k servers greet with the address they see)
        emit net()->serverMessageReceived(ServerMessage{Net::ED2K, s.id, s.name, QStringLiteral("Welcome, your IP is 203.0.113.77"), QDateTime::currentDateTime()});
        QVERIFY(w->plainText().contains(QLatin1String("Welcome")));
        const QString text = w->windowTitle() + QLatin1Char('\n') + w->plainText();
        w->close();
        const QString host = s.address.section(QLatin1Char(':'), 0, 0);
        QStringList seen;
        if (text.contains(QLatin1String("203.0.113.77"))) seen << QStringLiteral("the user's address in a message");
        if (text.contains(host)) seen << QStringLiteral("the server's address ") + host;
        // the Connection Test, opened by the page's button
        m_app.core->settings()->setValue(QString(keys::diag::HideAddresses), false);
        button(t, "btnConnectionTest")->click();
        ConnectionTestDialog *d = ConnectionTestDialog::instance();
        QVERIFY(d);
        auto *hide = d->findChild<QCheckBox *>(QStringLiteral("diagHideAddresses"));
        if (hide && !hide->isChecked()) seen << QStringLiteral("the Connection Test shows its addresses (its own switch is off)");
        d->close();
        QVERIFY2(seen.isEmpty(), qPrintable(QStringLiteral("Hide Addresses is on: ") + seen.join(QStringLiteral("; "))));
    }

    // [rev2] R1: the Overview is a tab of the page as well: with Hide Addresses on, none of its texts (labels, tips, the
    // cells of the list of networks) names the address of a server or node of a network
    void rev2OverviewUnderHide()
    {
        page()->selectSubTab(QStringLiteral("overview"));
        QStringList hosts;
        for (const Net n : {Net::ED2K, Net::Gnutella, Net::Ed3k, Net::Overlay, Net::BitTorrent, Net::Soulseek})
            for (const ServerEntry &e : net()->servers(n)) {
                const QString h = e.address.startsWith(QLatin1Char('[')) ? e.address.mid(1, e.address.indexOf(QLatin1Char(']')) - 1)
                                                                          : e.address.section(QLatin1Char(':'), 0, 0);
                if (h.contains(QLatin1Char('.')) || h.contains(QLatin1Char(':'))) hosts << h;
            }
        hosts.removeDuplicates();
        QVERIFY(!hosts.isEmpty());
        page()->setAddressesHidden(true);
        const auto shownAgain = qScopeGuard([this] { page()->setAddressesHidden(false); });
        QCoreApplication::processEvents();
        OverviewTab *o = page()->overview();
        QStringList texts;
        QList<QWidget *> widgets = o->findChildren<QWidget *>();
        widgets << o;
        for (QWidget *w : std::as_const(widgets)) {
            texts << w->toolTip() << w->statusTip() << w->accessibleName() << w->accessibleDescription();
            const QVariant t = w->property("text");
            if (t.typeId() == QMetaType::QString) texts << t.toString();
            if (auto *v = qobject_cast<QAbstractItemView *>(w); v && v->model())
                for (int r = 0; r < v->model()->rowCount(); ++r)
                    for (int c = 0; c < v->model()->columnCount(); ++c)
                        for (int role : {int(Qt::DisplayRole), int(Qt::ToolTipRole)}) texts << v->model()->index(r, c).data(role).toString();
        }
        for (const QString &t : std::as_const(texts))
            for (const QString &h : std::as_const(hosts))
                QVERIFY2(!t.contains(h), qPrintable(QStringLiteral("Hide Addresses is on and the Overview says \"%1\"").arg(t.left(200))));
    }

    // [rev2] R2: Hide Addresses switched on while a tab is away (another tab is shown), live and paused: when the user
    // comes back, nothing of the addresses is on the tab before anything else happens
    // [rev2, seventh pass] the windows of the page that are not modal follow Hide Addresses while they are open: the
    // Connection Test (the stricter of the two switches: ticked and greyed while the page's switch is on, its own switch
    // again after) and View Server Messages (the title and every message again)
    void rev2WindowsFollowHideWhileOpen()
    {
        page()->selectSubTab(QStringLiteral("ed2k"));
        NetworkTab *t = page()->tab(Net::ED2K);
        const ServerEntry s = net()->servers(Net::ED2K).first();
        Settings *set = m_app.core->settings();
        const bool own = set->b(keys::diag::HideAddresses);
        const auto back = qScopeGuard([&] {
            page()->setAddressesHidden(false);
            set->setValue(QString(keys::diag::HideAddresses), own);
        });
        set->setValue(QString(keys::diag::HideAddresses), false);
        button(t, "btnConnectionTest")->click();
        QPointer<ConnectionTestDialog> d = ConnectionTestDialog::instance();
        QVERIFY(d);
        auto *hide = d->findChild<QCheckBox *>(QStringLiteral("diagHideAddresses"));
        QVERIFY(hide && !hide->isChecked() && hide->isEnabled());
        page()->setAddressesHidden(true);
        QVERIFY2(hide->isChecked() && !hide->isEnabled(), "the open Connection Test does not follow Hide Addresses switched on");
        QCOMPARE(set->b(keys::diag::HideAddresses), false);   // its own switch is kept
        page()->setAddressesHidden(false);
        QVERIFY2(!hide->isChecked() && hide->isEnabled(), "the open Connection Test does not come back to its own switch");
        d->close();
        // View Server Messages, open while the switch changes
        page()->viewServerMessages(Net::ED2K, s.id);
        ServerMessagesWindow *w = nullptr;
        for (ServerMessagesWindow *o : m_app.mw->findChildren<ServerMessagesWindow *>(QStringLiteral("serverMessagesWindow")))
            if (o->isVisible()) w = o;
        QVERIFY(w);
        emit net()->serverMessageReceived(ServerMessage{Net::ED2K, s.id, s.name, QStringLiteral("Welcome, your IP is 203.0.113.77"), QDateTime::currentDateTime()});
        QVERIFY(w->plainText().contains(QLatin1String("203.0.113.77")));
        page()->setAddressesHidden(true);
        QVERIFY2(!w->plainText().contains(QLatin1String("203.0.113.77")) && w->plainText().contains(QLatin1String("your IP is hidden")),
                 qPrintable(QStringLiteral("the open window after Hide Addresses: ") + w->plainText().right(200)));
        page()->setAddressesHidden(false);
        QVERIFY(w->plainText().contains(QLatin1String("203.0.113.77")));
        w->close();
    }

    // [rev2, seventh pass] the free text of a server (its messages, a name, a description) without addresses while Hide
    // Addresses is on (withoutAddressesInText): IPv4 with and without a port, IPv6 bare, in brackets, IPv4-mapped, a host
    // name followed by a port; a version, a time, a ratio and a number stay. Without Hide Addresses the text as it is
    void freeTextAddressesUnderHide_data()
    {
        QTest::addColumn<QString>("text");
        QTest::addColumn<QString>("hidden");
        QTest::newRow("dotted quad") << QStringLiteral("your IP is 203.0.113.77") << QStringLiteral("your IP is hidden");
        QTest::newRow("dotted quad, port, full stop") << QStringLiteral("from 192.0.2.1:4662.") << QStringLiteral("from hidden.");
        QTest::newRow("bracketed IPv6 with port") << QStringLiteral("at [2001:db8::1]:4662 now") << QStringLiteral("at hidden now");
        QTest::newRow("bracketed IPv6") << QStringLiteral("([2001:db8:0:0:0:0:0:7])") << QStringLiteral("(hidden)");
        QTest::newRow("bare IPv6") << QStringLiteral("seen as 2001:db8::42, fine") << QStringLiteral("seen as hidden, fine");
        QTest::newRow("IPv4-mapped") << QStringLiteral("peer ::ffff:192.0.2.9") << QStringLiteral("peer hidden");
        QTest::newRow("IPv4-mapped, bracketed with port") << QStringLiteral("[::ffff:198.51.100.3]:80") << QStringLiteral("hidden");
        QTest::newRow("host name with port") << QStringLiteral("go to hub.example.net:47126 now") << QStringLiteral("go to hidden now");
        QTest::newRow("two of them") << QStringLiteral("192.0.2.5 and 198.51.100.6:1") << QStringLiteral("hidden and hidden");
        QTest::newRow("version of three") << QStringLiteral("eMule 0.50.1 server 17.15") << QStringLiteral("eMule 0.50.1 server 17.15");
        QTest::newRow("version of four from 0") << QStringLiteral("lugdunum 0.50.1.0") << QStringLiteral("lugdunum 0.50.1.0");
        QTest::newRow("time") << QStringLiteral("up since 12:30:05, 10:30") << QStringLiteral("up since 12:30:05, 10:30");
        QTest::newRow("ratio and numbers") << QStringLiteral("ratio 4:3, 10,000 users, 1.2.3") << QStringLiteral("ratio 4:3, 10,000 users, 1.2.3");
        QTest::newRow("a row of five numbers") << QStringLiteral("1.2.3.4.5") << QStringLiteral("1.2.3.4.5");
        // [6.17] a host is hidden in a free text too (M2); a number above 65535 after it is no port and stays
        QTest::newRow("no port above 65535") << QStringLiteral("name.example:99999") << QStringLiteral("hidden:99999");
        QTest::newRow("host without a port") << QStringLiteral("Welcome to evil.example.net.") << QStringLiteral("Welcome to hidden.");
        QTest::newRow("unspecified IPv6") << QStringLiteral("bound to ::") << QStringLiteral("bound to ::");
    }
    void freeTextAddressesUnderHide()
    {
        QFETCH(QString, text);
        QFETCH(QString, hidden);
        QCOMPARE(withoutAddressesInText(text), text);
        page()->setAddressesHidden(true);
        const auto shownAgain = qScopeGuard([this] { page()->setAddressesHidden(false); });
        QCOMPARE(withoutAddressesInText(text), hidden);
    }

    void rev2HiddenWhileAway()
    {
        for (const bool paused : {false, true}) {
            page()->selectSubTab(QStringLiteral("ed2k"));
            NetworkTab *t = page()->tab(Net::ED2K);
            auto *b = t->findChild<QPushButton *>(QStringLiteral("btnMapPause_ed2k"));
            QVERIFY(b);
            if (t->isPaused()) b->click();
            const NetworkMap map = ed2kMap();
            t->showMap(map, MapHistory());
            if (paused) b->click();
            const QStringList secrets = maptest::addressesOf(map);
            QVERIFY(!maptest::wordsShown(t, secrets).isEmpty());   // shown before
            page()->selectSubTab(QStringLiteral("kad"));
            page()->setAddressesHidden(true);
            const auto shownAgain = qScopeGuard([&] {
                page()->setAddressesHidden(false);
                if (t->isPaused()) b->click();
            });
            page()->selectSubTab(QStringLiteral("ed2k"));
            const QString lie = maptest::wordsShown(t, secrets);
            QVERIFY2(lie.isEmpty(), qPrintable((paused ? QStringLiteral("paused: ") : QStringLiteral("live: ")) + lie));
        }
    }

    void theTabIsKeptByName()
    {
        Settings *s = m_app.core->settings();
        page()->selectSubTab(QStringLiteral("soulseek"));
        QCOMPARE(s->value(keys::ui::NetworksTab).toString(), QStringLiteral("maps"));
        QCOMPARE(s->value(keys::ui::NetworksMap).toString(), QStringLiteral("soulseek"));
        NetworksPage again(m_app.core, m_app.mw);
        QCOMPARE(again.currentTab(), QStringLiteral("soulseek"));
        s->setValue(keys::ui::NetworksTab, QStringLiteral("gone"));
        NetworksPage unknown(m_app.core, m_app.mw);
        QCOMPARE(unknown.currentTab(), QStringLiteral("overview"));
        // a value of the development of 6.17 (a network's key) opens that network
        s->setValue(keys::ui::NetworksTab, QStringLiteral("gnutella"));
        NetworksPage dev(m_app.core, m_app.mw);
        QCOMPARE(dev.currentTab(), QStringLiteral("gnutella"));
        // the settings of 6.16: the number of the sub-tab becomes its name, the columns of its tree stay (tst_protocol_tab)
        s->setValue(QStringLiteral("ui/networksSubTab"), 1);
        s->setValue(keys::ui::columnsKey(QStringLiteral("servers")), QVariantMap{{QStringLiteral("auto"), true}});
        migrateLegacySettings(s);
        QVERIFY(!s->value(QStringLiteral("ui/networksSubTab")).isValid());
        QCOMPARE(s->value(keys::ui::NetworksTab).toString(), QStringLiteral("protocol"));
        QCOMPARE(s->value(keys::ui::columnsKey(QStringLiteral("servers"))).toMap(), (QVariantMap{{QStringLiteral("auto"), true}}));
        NetworksPage old(m_app.core, m_app.mw);
        QCOMPARE(old.currentTab(), QStringLiteral("protocol"));
        page()->selectSubTab(QStringLiteral("overview"));
    }

    void theStripInANarrowWindow()
    {
        TabStrip s;
        s.setStretch(true);
        s.setTwoRows(true);
        for (int i = 0; i < 12; ++i) s.addTab(QStringLiteral("BitTorrent"));
        QCOMPARE(s.rowsFor(S(1400)), 1);
        QCOMPARE(s.rowsFor(S(600)), 2);
        s.setFixedHeight(s.heightFor(S(600)));
        s.resize(S(600), s.heightFor(S(600)));
        s.show();   // a widget that was never shown gets its size event late
        QCOMPARE(s.height(), 2 * S(21) + S(2));
        for (int i = 0; i < 12; ++i) {
            QVERIFY(s.rect().contains(s.tabButton(i)->geometry()));
            for (int k = i + 1; k < 12; ++k) QVERIFY(!s.tabButton(i)->geometry().intersects(s.tabButton(k)->geometry()));
        }
        QCOMPARE(s.tabButton(6)->y() > s.tabButton(5)->y(), true);
    }

    // [maps-3] B.h, behind MX_MAP_LIMITS=1: every view's present() and the drawing of its canvases with the demo map of
    // the core blown up to the limits (2,000 nodes, 25 runs of 500 steps, an hour of every counter). Prints the times
    // (median of 7, a changed map each time); fails over 10 ms for present() and 50 ms for the drawing
    void limitsOfEveryView()
    {
        if (!qEnvironmentVariableIsSet("MX_MAP_LIMITS")) QSKIP("MX_MAP_LIMITS not set");
        m_app.mw->resize(1200, 760);
        QStringList slow;
        for (const NetworkTabInfo &t : networkTabs()) {
            page()->selectSubTab(QLatin1String(t.key));
            NetworkTab *tab = page()->tab(t.net);
            const MapId id = t.net == Net::Unknown ? MapId::I2p : mapIdOf(t.net);
            NetworkMap big = net()->networkMap(id);
            MapHistory h = net()->mapHistory(id);
            const QList<MapNode> nodes = big.nodes;
            big.nodes.clear();
            for (int i = 0; !nodes.isEmpty() && i < kMapMaxNodes; ++i) {
                MapNode n = nodes.at(i % nodes.size());
                if (i >= nodes.size()) n.id += QStringLiteral("~%1").arg(i);
                big.nodes << n;
            }
            const QList<MapRun> runs = big.runs;
            big.runs.clear();
            for (int i = 0; !runs.isEmpty() && i < kMapMaxRuns; ++i) {
                MapRun r = runs.at(i % runs.size());
                if (i >= runs.size()) r.id += QStringLiteral("~%1").arg(i);
                const QList<MapStep> steps = r.steps;
                r.steps.clear();
                for (int k = 0; !steps.isEmpty() && k < kMapMaxSteps; ++k) {
                    MapStep s = steps.at(k % steps.size());
                    if (k >= steps.size()) s.node += QStringLiteral("~%1").arg(k);
                    r.steps << s;
                }
                big.runs << r;
            }
            for (auto it = h.series.begin(); it != h.series.end(); ++it) {
                QList<qint64> l = it.value();
                for (int k = 0; !it.value().isEmpty() && l.size() < 360; ++k) l << it.value().at(k % it.value().size());
                it.value() = l;
            }
            QList<double> present, drawing, whole;
            for (int round = 0; round < 7; ++round) {
                NetworkMap m = big;
                if (!m.nodes.isEmpty()) m.nodes.first().name = QStringLiteral("round %1").arg(round);   // a changed map
                m.nodesLeftOut = round;
                QElapsedTimer c;
                c.start();
                tab->view()->present(QString(), m, h);
                present << c.nsecsElapsed() / 1e6;
                c.restart();
                for (MapCanvas *x : tab->findChildren<MapCanvas *>()) {
                    QElapsedTimer one;
                    one.start();
                    x->hits();
                    if (round == 6 && one.nsecsElapsed() > 10'000'000)
                        qInfo("[limits]   %s %.2f ms", qPrintable(x->objectName()), one.nsecsElapsed() / 1e6);
                }
                drawing << c.nsecsElapsed() / 1e6;
                m.nodesLeftOut = 100 + round;
                c.restart();
                tab->showMap(m, h);   // the list's merge and the header too
                whole << c.nsecsElapsed() / 1e6;
            }
            std::sort(present.begin(), present.end());
            std::sort(drawing.begin(), drawing.end());
            std::sort(whole.begin(), whole.end());
            qInfo("[limits] %-12s nodes %5lld runs %3lld steps %4lld: present %6.2f ms, drawing %6.2f ms, showMap %6.2f ms", t.key,
                  qlonglong(big.nodes.size()), qlonglong(big.runs.size()), qlonglong(big.runs.isEmpty() ? 0 : big.runs.first().steps.size()),
                  present.at(3), drawing.at(3), whole.at(3));
            if (present.at(3) > 10 || drawing.at(3) > 50) slow << QLatin1String(t.key);
            tab->showMap(net()->networkMap(id), net()->mapHistory(id));
        }
        QVERIFY2(slow.isEmpty(), qPrintable(slow.join(QLatin1Char(' '))));
    }

    // [maps-3] C, behind MX_MAP_SHOTS=<folder>: every tab with the demo data of the mock core at 1200x760, in the default
    // theme and a light one, with Hide Addresses off and on: <folder>/<theme>/<tab>.png and <tab>-hidden.png. Another size
    // with MX_MAP_SHOTS_SIZE=<width>x<height> (800x600: the smallest window); with a catalogue: MX_MAP_SHOTS_QM (main())
    void pictures()
    {
        const QString dir = qEnvironmentVariable("MX_MAP_SHOTS");
        if (dir.isEmpty()) QSKIP("MX_MAP_SHOTS not set");
        m_app.mw->showPage(QStringLiteral("networks"));
        const QStringList size = qEnvironmentVariable("MX_MAP_SHOTS_SIZE", QStringLiteral("1200x760")).split(QLatin1Char('x'));
        QCOMPARE(size.size(), 2);
        m_app.mw->resize(size.at(0).toInt(), size.at(1).toInt());
        QTest::qWait(30);
        QCOMPARE(m_app.mw->size(), QSize(size.at(0).toInt(), size.at(1).toInt()));
        for (const char *theme : {"classic", "classic-light", "modern-dark"}) {
            m_app.core->settings()->setValue(keys::ui::Theme, QLatin1String(theme));
            QTest::qWait(30);
            QVERIFY(QDir().mkpath(dir + QLatin1Char('/') + QLatin1String(theme)));
            for (const bool hidden : {false, true}) {
                page()->setAddressesHidden(hidden);
                for (const NetworkTabInfo &t : networkTabs()) {
                    page()->selectSubTab(QLatin1String(t.key));
                    NetworkTab *tab = page()->tab(t.net);
                    const MapId id = t.net == Net::Unknown ? MapId::I2p : mapIdOf(t.net);
                    tab->showMap(net()->networkMap(id), net()->mapHistory(id));
                    QTest::qWait(20);
                    const QString file = QStringLiteral("%1/%2/%3%4.png").arg(dir, QLatin1String(theme), QLatin1String(t.key), hidden ? QStringLiteral("-hidden") : QString());
                    QVERIFY2(m_app.mw->grab().save(file), qPrintable(file));
                    // [maps-618] Kad again with the search that waits chosen (the first lookup of the demo)
                    if (t.net == Net::Kad && !hidden) {
                        auto *lookups = tab->findChild<MxListView *>(QStringLiteral("mapLookups_kad"));
                        QVERIFY(lookups && lookups->model()->rowCount() > 0);
                        lookups->selectRow(lookups->model()->index(0, 0));
                        QTest::qWait(20);
                        const QString waiting = QStringLiteral("%1/%2/kad-waiting.png").arg(dir, QLatin1String(theme));
                        QVERIFY2(m_app.mw->grab().save(waiting), qPrintable(waiting));
                        lookups->clearSelection();
                        lookups->setCurrentIndex(QModelIndex());
                    }
                }
            }
            page()->setAddressesHidden(false);
        }
        m_app.core->settings()->setValue(keys::ui::Theme, QStringLiteral("classic"));
    }
};

int main(int argc, char **argv)
{
    preApplicationSetup();
    QApplication app(argc, argv);
    // [maps-618] the pictures with a catalogue (MX_MAP_SHOTS_QM=<a .qm>, the English one: the words as the user reads them)
    QTranslator catalogue;
    if (const QString qm = qEnvironmentVariable("MX_MAP_SHOTS_QM"); !qm.isEmpty()) {
        if (!catalogue.load(qm)) qFatal("cannot load %s", qPrintable(qm));
        QCoreApplication::installTranslator(&catalogue);
    }
    installClassicLook(&app);
    TstNetworkTabs t;
    return QTest::qExec(&t, argc, argv);
}
#include "tst_network_tabs.moc"

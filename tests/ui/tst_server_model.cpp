// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] ServerModel (ui/models/server_model.h), the list of a network's tab, on its own: a merge of the servers and the
// nodes of a map keeps each row's identity, puts the rows in the network's order, keeps the selection under a sorted
// proxy, and tells the views only what changed (counted signals, never times). QAbstractItemModelTester watches the
// model, and the proxy where there is one, in every row.
#include <QtTest/QAbstractItemModelTester>
#include <QtCore/QElapsedTimer>
#include <QtCore/QItemSelectionModel>
#include <QtCore/QSortFilterProxyModel>
#include <QtTest/QtTest>

#include <memory>

#include "ui/models/roles.h"
#include "ui/models/server_model.h"

using namespace mx;
using namespace mx::ui;

namespace {
enum Col { Name = 0, Users, State };

ServerEntry server(const QString &id, qint64 users = 10)
{
    ServerEntry e;
    e.net = Net::ED2K;
    e.id = id;
    e.address = id;
    e.name = QStringLiteral("Sample Server ") + id;
    e.users = users;
    e.state = ConnState::Disconnected;
    return e;
}

// the part of a node of this test's own network (mx/map_detail.h)
struct TestNode {
    int    state = 1;
    qint64 heard = 1000;
    qint64 size = 5;
    MX_MAP_FIELDS(TestNode, state, heard, size)
};
const TestNode &testOf(const MapNode &n) { return partOf<TestNode>(n.detail); }
TestNode &edit(MapNode &n) { return n.detail.edit<TestNode>(); }
// MX_MAP_FIELDS gives both comparisons; this test uses only ==, and clang names the other one unused
[[maybe_unused]] const bool kTestNodesDiffer = TestNode{1, 1, 1} != TestNode{2, 2, 2};

MapNode node(const QString &id, int state = 1, qint64 heard = 1000)
{
    MapNode n;
    n.id = id;
    n.name = QStringLiteral("Sample Node ") + id;
    edit(n).state = state;
    edit(n).heard = heard;
    return n;
}

// three columns that read the server and the node; nothing shows `heard`
QList<RowColumn> columns()
{
    RowColumn name;
    name.title = QStringLiteral("Name");
    name.text = [](const NetRow &r) { return r.hasServer ? r.server.name : r.node.name; };
    RowColumn users;
    users.title = QStringLiteral("Users");
    users.right = true;
    users.text = [](const NetRow &r) { return QString::number(r.hasServer ? r.server.users : testOf(r.node).size); };
    users.sort = [](const NetRow &r) { return QVariant(r.hasServer ? r.server.users : testOf(r.node).size); };
    RowColumn state;
    state.title = QStringLiteral("State");
    state.text = [](const NetRow &r) { return r.hasNode ? QStringLiteral("state %1").arg(testOf(r.node).state) : QStringLiteral("server"); };
    return {name, users, state};
}

QList<ServerEntry> servers(const QStringList &ids)
{
    QList<ServerEntry> l;
    for (const QString &id : ids) l << server(id);
    return l;
}

QStringList split(const char *ids) { return QString::fromLatin1(ids).split(QLatin1Char(','), Qt::SkipEmptyParts); }
}

class TstServerModel : public QObject {
    Q_OBJECT
    std::unique_ptr<ServerModel> m_model;
    std::unique_ptr<QAbstractItemModelTester> m_tester;

    QStringList ids(const QAbstractItemModel *m) const
    {
        QStringList l;
        for (int r = 0; r < m->rowCount(); ++r) l << m->index(r, 0).data(IdRole).toString();
        return l;
    }
    QString cell(const QString &id, int column) const { return m_model->indexOf(id).siblingAtColumn(column).data().toString(); }

private slots:
    void init()
    {
        m_model = std::make_unique<ServerModel>();
        m_model->setColumns(columns());
        m_tester = std::make_unique<QAbstractItemModelTester>(m_model.get(), QAbstractItemModelTester::FailureReportingMode::QtTest);
    }
    void cleanup()
    {
        m_tester.reset();
        m_model.reset();
    }

    void theFirstFillIsOneInsert()
    {
        QSignalSpy inserted(m_model.get(), &QAbstractItemModel::rowsInserted);
        QSignalSpy changed(m_model.get(), &QAbstractItemModel::dataChanged);
        m_model->setServers(servers(split("a,b,c")));
        QCOMPARE(ids(m_model.get()), split("a,b,c"));
        QCOMPARE(inserted.size(), 1);
        QCOMPARE(inserted.at(0).at(1).toInt(), 0);
        QCOMPARE(inserted.at(0).at(2).toInt(), 2);
        QCOMPARE(changed.size(), 0);
        QCOMPARE(cell(QStringLiteral("b"), Name), QStringLiteral("Sample Server b"));
        QCOMPARE(m_model->index(1, 0).data(KindRole).toInt(), 1);
    }

    // the nodes that are no server come after the servers; a node of a server's id is that row
    void aNodeOfAServerIsItsRow()
    {
        m_model->setServers(servers(split("a,b,c")));
        QSignalSpy inserted(m_model.get(), &QAbstractItemModel::rowsInserted);
        QSignalSpy changed(m_model.get(), &QAbstractItemModel::dataChanged);
        m_model->setNodes({node(QStringLiteral("n1")), node(QStringLiteral("b"), 4)});
        QCOMPARE(ids(m_model.get()), split("a,b,c,n1"));
        QCOMPARE(inserted.size(), 1);
        QCOMPARE(inserted.at(0).at(1).toInt(), 3);
        QCOMPARE(inserted.at(0).at(2).toInt(), 3);
        // the row of b shows its node now: its state and its kind changed, nothing else
        QCOMPARE(changed.size(), 1);
        QCOMPARE(changed.at(0).at(0).toModelIndex(), m_model->index(1, 0));
        QCOMPARE(changed.at(0).at(1).toModelIndex(), m_model->index(1, State));
        QVERIFY(changed.at(0).at(2).value<QList<int>>().contains(KindRole));
        QCOMPARE(cell(QStringLiteral("b"), State), QStringLiteral("state 4"));
        QCOMPARE(cell(QStringLiteral("n1"), Name), QStringLiteral("Sample Node n1"));
        QCOMPARE(m_model->index(3, 0).data(KindRole).toInt(), 2);
    }

    void aRowGoes_data()
    {
        QTest::addColumn<QString>("gone");
        QTest::addColumn<int>("row");
        QTest::newRow("first") << "a" << 0;
        QTest::newRow("middle") << "c" << 2;
        QTest::newRow("last") << "e" << 4;
    }
    void aRowGoes()
    {
        QFETCH(QString, gone);
        QFETCH(int, row);
        m_model->setServers(servers(split("a,b,c,d,e")));
        QSignalSpy removed(m_model.get(), &QAbstractItemModel::rowsRemoved);
        QSignalSpy changed(m_model.get(), &QAbstractItemModel::dataChanged);
        QStringList now = split("a,b,c,d,e");
        now.removeOne(gone);
        m_model->setServers(servers(now));
        QCOMPARE(ids(m_model.get()), now);
        QCOMPARE(removed.size(), 1);
        QCOMPARE(removed.at(0).at(1).toInt(), row);
        QCOMPARE(removed.at(0).at(2).toInt(), row);
        QCOMPARE(changed.size(), 0);
        QVERIFY(!m_model->indexOf(gone).isValid());
        for (int r = 0; r < now.size(); ++r) QCOMPARE(m_model->indexOf(now.at(r)).row(), r);
    }

    // rows that are not next to each other: a removal each, from the end
    void rowsGoInRuns()
    {
        m_model->setServers(servers(split("a,b,c,d,e,f")));
        QSignalSpy removed(m_model.get(), &QAbstractItemModel::rowsRemoved);
        m_model->setServers(servers(split("a,d,f")));
        QCOMPARE(ids(m_model.get()), split("a,d,f"));
        QCOMPARE(removed.size(), 2);
        QCOMPARE(removed.at(0).at(1).toInt(), 4);   // e
        QCOMPARE(removed.at(0).at(2).toInt(), 4);
        QCOMPARE(removed.at(1).at(1).toInt(), 1);   // b and c
        QCOMPARE(removed.at(1).at(2).toInt(), 2);
    }

    void aNewRowComesAtItsPlace()
    {
        m_model->setServers(servers(split("a,c")));
        QSignalSpy inserted(m_model.get(), &QAbstractItemModel::rowsInserted);
        m_model->setServers(servers(split("a,b,c,d")));
        QCOMPARE(ids(m_model.get()), split("a,b,c,d"));
        QCOMPARE(inserted.size(), 2);
        QCOMPARE(inserted.at(0).at(1).toInt(), 1);
        QCOMPARE(inserted.at(1).at(1).toInt(), 3);
    }

    // one field shown in one column: one dataChanged, that cell, the roles it changes
    void oneFieldChanges()
    {
        QList<ServerEntry> l = servers(split("a,b,c"));
        m_model->setServers(l);
        QSignalSpy changed(m_model.get(), &QAbstractItemModel::dataChanged);
        l[2].users = 4242;
        m_model->setServers(l);
        QCOMPARE(changed.size(), 1);
        QCOMPARE(changed.at(0).at(0).toModelIndex(), m_model->index(2, Users));
        QCOMPARE(changed.at(0).at(1).toModelIndex(), m_model->index(2, Users));
        QCOMPARE(changed.at(0).at(2).value<QList<int>>(), (QList<int>{Qt::DisplayRole, SortRole}));
        QCOMPARE(cell(QStringLiteral("c"), Users), QStringLiteral("4242"));
        // the state colours the row
        changed.clear();
        l[0].state = ConnState::Connected;
        m_model->setServers(l);
        QCOMPARE(changed.size(), 1);
        QCOMPARE(changed.at(0).at(0).toModelIndex(), m_model->index(0, Name));
        QCOMPARE(changed.at(0).at(1).toModelIndex(), m_model->index(0, State));
        QCOMPARE(changed.at(0).at(2).value<QList<int>>(), QList<int>{Qt::ForegroundRole});
        QCOMPARE(m_model->index(0, 0).data(Qt::ForegroundRole).value<QColor>(), ServerModel::stateColor(ConnState::Connected));
        // the same list again: nothing
        changed.clear();
        m_model->setServers(l);
        QCOMPARE(changed.size(), 0);
    }

    // rows next to each other that changed: one dataChanged for all of them
    void changedRowsInOneRun()
    {
        QList<ServerEntry> l = servers(split("a,b,c,d,e"));
        m_model->setServers(l);
        QSignalSpy changed(m_model.get(), &QAbstractItemModel::dataChanged);
        l[1].users = 1;
        l[2].users = 2;
        l[4].users = 4;
        m_model->setServers(l);
        QCOMPARE(changed.size(), 2);
        QCOMPARE(changed.at(0).at(0).toModelIndex(), m_model->index(1, Users));
        QCOMPARE(changed.at(0).at(1).toModelIndex(), m_model->index(2, Users));
        QCOMPARE(changed.at(1).at(0).toModelIndex(), m_model->index(4, Users));
        QCOMPARE(changed.at(1).at(1).toModelIndex(), m_model->index(4, Users));
    }

    // a node alone whose state changed: its row shows it
    void onlyTheNodeChanges()
    {
        m_model->setNodes({node(QStringLiteral("n1")), node(QStringLiteral("n2"))});
        QSignalSpy changed(m_model.get(), &QAbstractItemModel::dataChanged);
        m_model->setNodes({node(QStringLiteral("n1")), node(QStringLiteral("n2"), 7)});
        QCOMPARE(cell(QStringLiteral("n2"), State), QStringLiteral("state 7"));
        QCOMPARE(changed.size(), 1);
        QCOMPARE(changed.at(0).at(0).toModelIndex(), m_model->index(1, State));
        QCOMPARE(changed.at(0).at(1).toModelIndex(), m_model->index(1, State));
    }

    // what no column shows changes nothing on the screen (a busy DHT hears from most nodes every second)
    void whatNoColumnShowsIsNoChange()
    {
        QList<MapNode> l;
        for (int i = 0; i < 50; ++i) l << node(QStringLiteral("n%1").arg(i));
        m_model->setNodes(l);
        for (MapNode &n : l) edit(n).heard += 1000;
        QSignalSpy changed(m_model.get(), &QAbstractItemModel::dataChanged);
        QSignalSpy layout(m_model.get(), &QAbstractItemModel::layoutChanged);
        m_model->setNodes(l);
        QCOMPARE(changed.size(), 0);
        QCOMPARE(layout.size(), 0);
        QCOMPARE(testOf(m_model->rows().at(3).node).heard, qint64(2000));   // kept for the columns that would read it
    }

    // the network's own order (eD2k: most users first), also after rows came and went
    void theNetworksOrder()
    {
        m_model->setServers(servers(split("a,b,c,d")));
        const QPersistentModelIndex a(m_model->indexOf(QStringLiteral("a")));
        QSignalSpy layout(m_model.get(), &QAbstractItemModel::layoutChanged);
        QSignalSpy inserted(m_model.get(), &QAbstractItemModel::rowsInserted);
        QSignalSpy removed(m_model.get(), &QAbstractItemModel::rowsRemoved);
        m_model->setServers(servers(split("c,a,d,b")));
        QCOMPARE(ids(m_model.get()), split("c,a,d,b"));
        QCOMPARE(layout.size(), 1);
        QCOMPARE(inserted.size(), 0);
        QCOMPARE(removed.size(), 0);
        QCOMPARE(a.row(), 1);
        QCOMPARE(a.data(IdRole).toString(), QStringLiteral("a"));
        // a row removed and added again comes back at its place, not at the end
        m_model->setServers(servers(split("c,d,b")));
        m_model->setServers(servers(split("c,a,d,b")));
        QCOMPARE(ids(m_model.get()), split("c,a,d,b"));
        // the same order: no move
        layout.clear();
        m_model->setServers(servers(split("c,a,d,b")));
        QCOMPARE(layout.size(), 0);
    }

    void noRowTwice()
    {
        QList<ServerEntry> l = servers(split("a,b,a"));
        m_model->setServers(l);
        m_model->setNodes({node(QStringLiteral("n1")), node(QStringLiteral("n1"), 3), node(QStringLiteral("b"))});
        QCOMPARE(ids(m_model.get()), split("a,b,n1"));
    }

    // under a sorted proxy (a clicked header) the selected rows stay selected while rows change, move, go and come
    void theSelectionStaysUnderASortedProxy()
    {
        QSortFilterProxyModel proxy;
        proxy.setSourceModel(m_model.get());
        proxy.setSortRole(SortRole);
        QAbstractItemModelTester proxyTester(&proxy, QAbstractItemModelTester::FailureReportingMode::QtTest);
        QList<ServerEntry> l;
        for (int i = 0; i < 6; ++i) l << server(QStringLiteral("s%1").arg(i), 100 + i);
        m_model->setServers(l);
        proxy.sort(Users, Qt::DescendingOrder);
        QItemSelectionModel sel(&proxy);
        auto select = [&](const QString &id) {
            sel.select(proxy.mapFromSource(m_model->indexOf(id)), QItemSelectionModel::Select | QItemSelectionModel::Rows);
        };
        select(QStringLiteral("s1"));
        select(QStringLiteral("s4"));
        sel.setCurrentIndex(proxy.mapFromSource(m_model->indexOf(QStringLiteral("s4"))), QItemSelectionModel::NoUpdate);
        auto selected = [&] {
            QStringList ids;
            for (const QModelIndex &i : sel.selectedRows()) ids << i.data(IdRole).toString();
            ids.sort();
            return ids;
        };
        QCOMPARE(selected(), split("s1,s4"));
        // s1 goes to the top, s0 goes, s9 comes, the network reorders the rest
        l[1].users = 999;
        l.removeFirst();
        l.prepend(server(QStringLiteral("s9"), 50));
        std::reverse(l.begin(), l.end());
        m_model->setServers(l);
        QCOMPARE(proxy.index(0, 0).data(IdRole).toString(), QStringLiteral("s1"));
        QCOMPARE(selected(), split("s1,s4"));
        QCOMPARE(sel.currentIndex().data(IdRole).toString(), QStringLiteral("s4"));
    }

    // [e H1] 2,000 rows, sorted, all selected (Ctrl+A), a tick of the map: the signals counted, not the time
    void twoThousandRowsOneTick()
    {
        QSortFilterProxyModel proxy;
        proxy.setSourceModel(m_model.get());
        proxy.setSortRole(SortRole);
        QList<MapNode> l;
        for (int i = 0; i < 2000; ++i) l << node(QStringLiteral("n%1").arg(i), 1, 1000);
        m_model->setNodes(l);
        proxy.sort(Users, Qt::DescendingOrder);
        QItemSelectionModel sel(&proxy);
        sel.select(QItemSelection(proxy.index(0, 0), proxy.index(proxy.rowCount() - 1, 0)), QItemSelectionModel::Select | QItemSelectionModel::Rows);
        QCOMPARE(sel.selectedRows().size(), 2000);
        QSignalSpy changed(m_model.get(), &QAbstractItemModel::dataChanged);
        QSignalSpy proxyLayout(&proxy, &QAbstractItemModel::layoutChanged);
        QSignalSpy selection(&sel, &QItemSelectionModel::selectionChanged);
        // every node was heard again: nothing the list shows
        for (MapNode &n : l) edit(n).heard += 1000;
        QElapsedTimer t;
        t.start();
        m_model->setNodes(l);
        const qint64 heardMs = t.elapsed();
        QCOMPARE(changed.size(), 0);
        QCOMPARE(proxyLayout.size(), 0);
        // every node changed what the list shows and sorts by: one dataChanged, one new order of the proxy
        for (int i = 0; i < l.size(); ++i) edit(l[i]).size = 10 + (i * 7919) % 2000;
        t.restart();
        m_model->setNodes(l);
        const qint64 allMs = t.elapsed();
        QCOMPARE(changed.size(), 1);
        QCOMPARE(changed.at(0).at(0).toModelIndex(), m_model->index(0, Users));
        QCOMPARE(changed.at(0).at(1).toModelIndex(), m_model->index(1999, Users));
        QVERIFY2(proxyLayout.size() <= 1, qPrintable(QString::number(proxyLayout.size())));
        QCOMPARE(sel.selectedRows().size(), 2000);
        QCOMPARE(selection.size(), 0);
        qInfo("2000 rows, all selected, sorted: heard again %lld ms, all changed %lld ms (shown, not checked)", heardMs, allMs);
    }
};

QTEST_MAIN(TstServerModel)
#include "tst_server_model.moc"

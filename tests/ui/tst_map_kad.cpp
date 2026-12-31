// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of the tab "Kad" (src/ui/pages/maps/view_kad.cpp) with the demo core: the contacts in the list and in
// the routing table, the lookups and the path of the chosen one, hidden addresses, the sentences instead of a picture,
// every scale and both kinds of theme, and what a large table costs to draw.
// [maps-3] On the common base: the look of every contact and every node of a path (colour key and shape, read from the
// marks the painter noted, and the pixels under them), the legends against the pictures, the hint under the frame's
// sentence, the one clock and Pause, and an unchanged map that is not drawn again (tests/ui/map_test_util.h).
#include <QtCore/QRegularExpression>
#include <QtCore/QTemporaryDir>
#include <QtTest/QtTest>

#include <algorithm>
#include <optional>
#include <QtGui/QFontMetrics>
#include <QtWidgets/QApplication>
#include <QtWidgets/QHeaderView>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QSplitter>

#include "mx/maps/kad_map.h"
#include "ui/kit/format.h"
#include "ui/models/server_model.h"
#include "ui/kit/translation.h"
#include "ui/kit/core_text.h"
#include "ui/kit/list_view.h"
#include "ui/kit/scale.h"
#include "ui/kit/theme.h"
#include "mx/settings_keys.h"
#include "ui/kit/widgets.h"
#include "ui/models/roles.h"
#include "ui/pages/maps/map_canvas.h"
#include "ui/pages/maps/map_pane.h"
#include "ui/pages/maps/network_view.h"
#include "ui/pages/networks/network_tab.h"
#include "ui/pages/networks_page.h"
#include "map_tab_checks.h"
#include "map_test_util.h"
#include "uib_helpers.h"

using namespace mx;
using namespace mx::ui;
namespace km = mx::kadmap;
using mx::ui::mapdraw::Look;
using mx::ui::mapdraw::Shape;

class TstMapKad : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    uib::App m_app;
    NetworkTab *m_tab = nullptr;
    MapCanvas *m_table = nullptr, *m_path = nullptr;
    MxListView *m_runs = nullptr;

    NetworksPage *page() const { return qobject_cast<NetworksPage *>(m_app.mw->page(QStringLiteral("networks"))); }
    NetworkMap map() const { return m_app.core->network()->networkMap(mapIdOf(Net::Kad)); }
    MapPane *paneOf(QWidget *content) const { return qobject_cast<MapPane *>(content->parentWidget()); }
    static QStringList tips(MapCanvas *c)
    {
        QStringList l;
        for (const MapHit &h : c->hits()) l << h.tipText();
        return l;
    }
    // [kadfit-618] the cells of the routing table: one for each contact, at most ten a zone
    int cellsOfTable() const
    {
        const NetworkMap m = map();
        int want = 0;
        for (const km::Zone &z : m.detail.get<km::Figures>()->zones) want += qMin(10, z.count());
        return want;
    }
    // [kadfit-618] the routing table drawn at `size`: nothing outside it (no mark, no word); its `want` cells under the
    // "10", or in a canvas too low for ten rows fewer under a "..."; lower than a line of text nothing at all. Empty: all
    // right
    QString tableLies(const QSize &size, int want) const
    {
        maptest::TextLog log(size.expandedTo(QSize(1, 1)));
        QList<MapHit> hits;
        {
            QPainter p(&log);
            p.setFont(m_table->font());
            m_table->painter()(p, QRect(QPoint(0, 0), size), hits);
        }
        const QRectF all(QPointF(0, 0), QSizeF(size));
        int drawn = 0;
        for (const MapHit &h : std::as_const(hits)) {
            if (!maptest::inside(all, h))
                return QStringLiteral("drawn outside: %1,%2 %3 x %4").arg(QString::number(h.area.x()), QString::number(h.area.y()), QString::number(h.area.width()), QString::number(h.area.height()));
            if (h.look.isMark()) ++drawn;
        }
        QStringList texts;
        for (const auto &[text, box] : log.places()) {
            if (!all.adjusted(-0.5, -0.5, 0.5, 0.5).contains(box.adjusted(0.5, 0.5, -0.5, -0.5))) return QStringLiteral("\"%1\" leaves it").arg(text);
            texts << text;
        }
        const bool more = texts.contains(QStringLiteral("...")), ten = texts.contains(QStringLiteral("10"));
        if (size.height() < QFontMetrics(m_table->font()).height()) return hits.isEmpty() && texts.isEmpty() ? QString() : QStringLiteral("drawn lower than a line");
        if ((drawn == want && ten && !more) || (more && !ten && drawn > 0 && drawn < want)) return {};
        return QStringLiteral("%1 of %2 cells drawn; %3").arg(QString::number(drawn), QString::number(want), texts.join(QLatin1Char('|')));
    }
    void click(MapCanvas *c, const QRectF &area) { QTest::mouseClick(c, Qt::LeftButton, {}, (area.center() + c->contentsRect().topLeft()).toPoint()); }

    void open()
    {
        m_app.start(m_dir.path());
        m_app.mw->showPage(QStringLiteral("networks"));
        QVERIFY(page()->selectSubTab(QStringLiteral("kad")));
        m_tab = page()->tab(Net::Kad);
        QTRY_VERIFY(m_tab->panes());
        m_table = m_tab->findChild<MapCanvas *>(QStringLiteral("mapTable_kad"));
        m_path = m_tab->findChild<MapCanvas *>(QStringLiteral("mapPath_kad"));
        m_runs = m_tab->findChild<MxListView *>(QStringLiteral("mapLookups_kad"));
        QVERIFY(m_table && m_path && m_runs);
        QTest::qWait(50);
        if (S(100) != 100) return;                                      // the window opens too small for the others
        // the panes have the shares they were given, not those of a window that was still small
        QVERIFY2(qAbs(paneOf(m_table)->width() - paneOf(m_path)->width()) < 60, qPrintable(QStringLiteral("%1, %2").arg(paneOf(m_table)->width()).arg(paneOf(m_path)->width())));
        QVERIFY2(paneOf(m_table)->height() > paneOf(m_runs)->height(), qPrintable(QStringLiteral("%1, %2").arg(paneOf(m_table)->height()).arg(paneOf(m_runs)->height())));
    }

private slots:
    void initTestCase() { open(); }

    void theList()
    {
        const NetworkMap m = map();
        QVERIFY(m.nodes.size() > 500);
        const ServerModel *l = m_tab->model();
        for (const ServerEntry &e : m_app.core->network()->servers(Net::Kad)) QVERIFY(l->indexOf(e.id).isValid());
        QStringList titles;
        for (int i = 0; i < l->columnCount(); ++i) titles << l->headerData(i, Qt::Horizontal, Qt::DisplayRole).toString();
        QCOMPARE(titles, (QStringList{QStringLiteral("ID"), QStringLiteral("Kind"), QStringLiteral("Bits"), QStringLiteral("Address"), QStringLiteral("Version"),
                                      QStringLiteral("Known For"), QStringLiteral("Since"), QStringLiteral("Last Answer")}));
        const MapNode &n = m.nodes.first();
        const QModelIndex i = l->indexOf(n.id);
        QVERIFY(i.isValid());
        QCOMPARE(i.sibling(i.row(), 0).data().toString(), n.detail.get<km::Node>()->idHex.left(8).toUpper());
        QCOMPARE(i.sibling(i.row(), 1).data().toString(), QStringLiteral("Contact"));
        QCOMPARE(i.sibling(i.row(), 3).data().toString(), n.address);
        const QModelIndex boot = l->indexOf(QStringLiteral("203.0.113.250:4672"));
        QCOMPARE(boot.sibling(boot.row(), 1).data().toString(), QStringLiteral("Bootstrap node"));
        QVERIFY(m_tab->stateText().contains(QStringLiteral("about 418")));
        for (int r = 0; r < l->rowCount(); ++r) {                       // a row that is neither says nothing
            const NetRow row = l->rowAt(l->index(r, 0));
            QCOMPARE(l->index(r, 1).data().toString() == QStringLiteral("Contact"), row.hasNode && !(row.hasServer && row.server.isStatic));
        }
    }

    void theRoutingTableHasEveryContact()
    {
        const NetworkMap m = map();
        QSet<QString> drawn;
        int zones = 0;
        const QRectF all(QPointF(0, 0), QSizeF(m_table->contentsRect().size()));
        for (const MapHit &h : m_table->hits()) {
            QVERIFY(maptest::inside(all, h));
            QVERIFY(h.look.isMark() || !h.tipText().isEmpty());
            if (!h.look.isMark()) ++zones;                              // a zone is only an area with its tool tip
            else if (!h.id.isEmpty()) drawn << h.id;
        }
        QCOMPARE(drawn.size(), m.nodes.size());
        QCOMPARE(zones, m.detail.get<km::Figures>()->zones.size());
        // a click on a contact selects its row, a click on the row marks the contact
        const MapHit hit = maptest::nodes(m_table).at(maptest::nodes(m_table).size() / 2);
        click(m_table, hit.area);
        QCOMPARE(m_tab->list()->selectedSourceRows().size(), 1);
        QCOMPARE(m_tab->model()->rowAt(m_tab->list()->selectedSourceRows().first()).id, hit.id);
        const QString other = m.nodes.last().id;
        m_tab->selectNode(other);
        QCOMPARE(m_table->selected(), other);
        QCOMPARE(m_path->selected(), other);
        m_tab->selectNode(QString());
    }

    void thePathOfALookup()
    {
        const NetworkMap m = map();
        maptest::FixedClock wall(m.taken);                              // [maps-618] (eachNodeOfAPathHasTheLookOfItsState)
        m_path->refresh();
        QCOMPARE(m_runs->model()->rowCount(), m.runs.size());
        // nothing chosen: the newest search with a path ([maps-618] the newest run is a search that waits, without one)
        QVERIFY(m.runs.first().detail.get<km::Run>()->waiting);
        const auto withPath = std::find_if(m.runs.cbegin(), m.runs.cend(), [](const MapRun &r) { return !r.steps.isEmpty(); });
        QVERIFY(withPath != m.runs.cend());
        const MapRun &search = *withPath;
        QCOMPARE(search.detail.get<km::Run>()->kind, km::RunKind::Search);
        QVERIFY(paneOf(m_path)->caption().contains(search.subject));
        QCOMPARE(maptest::nodes(m_path).size(), search.steps.size());
        QSet<km::StepState> states;                                     // the demo shows everything the legend names
        int silent = 0;
        for (const MapStep &s : search.steps) {                         // [maps-3] Silent: asked kSilentMs ago, by the view's clock
            const km::StepState k = s.detail.get<km::Step>()->state;
            const bool late = k == km::StepState::Asked && m_tab->view()->now() - s.asked > km::kSilentMs;
            states << (late ? km::StepState::Silent : k);
            silent += late;
        }
        const QList<MapHit> dots = maptest::nodes(m_path);              // the view says it of a search that runs
        QVERIFY(silent > 0);
        QVERIFY(std::count_if(dots.cbegin(), dots.cend(), [](const MapHit &h) { return h.look == Look{keys::colors::MapBad, Shape::SquareRing}; }) >= silent);
        QCOMPARE(states, (QSet<km::StepState>{km::StepState::HeardOf, km::StepState::Asked, km::StepState::Answered,
                                              km::StepState::GaveResults, km::StepState::Silent}));
        const QRectF all(QPointF(0, 0), QSizeF(m_path->contentsRect().size()));
        for (const MapHit &h : m_path->hits()) QVERIFY(maptest::inside(all, h));
        // what a dot says
        for (const MapStep &s : search.steps) {
            if (s.results < 2) continue;
            const MapHit *h = maptest::markOf(m_path, s.node);
            QVERIFY(h);
            const QString tip = h->tipText();
            QVERIFY(tip.contains(s.node) && tip.contains(s.from));
            QVERIFY2(tip.contains(QStringLiteral("%1 results").arg(s.results)), qPrintable(tip));   // the English plural, not "(s)"
            break;
        }
        // a click in the list of lookups
        for (int i = 0; i < m.runs.size(); ++i) {
            m_runs->selectRow(m_runs->model()->index(i, 0));
            QCOMPARE(maptest::nodes(m_path).size(), m.runs.at(i).steps.size());
            if (!m.runs.at(i).subject.isEmpty()) QVERIFY(paneOf(m_path)->caption().contains(m.runs.at(i).subject));
        }
        m_runs->clearSelection();
        QVERIFY(paneOf(m_path)->caption().contains(search.subject));
    }

    // [maps-3] B: a step asked more than 10 s ago without an answer turns silent by the clock alone: the tick draws it,
    // without a new map, and not while paused
    void silentFollowsTheClock()
    {
        const qint64 t0 = 1'800'000'000'000;
        NetworkMap m = map();
        MapRun &run = m.runs[1];                                         // the newest search with a path (the first waits)
        m_runs->clearSelection();
        MapStep st;
        st.node = QStringLiteral("198.51.100.77:4672");
        st.place = run.steps.first().place;
        st.heardOf = t0 - 6000;
        st.asked = t0 - 5000;
        km::Step k;
        k.state = km::StepState::Asked;
        st.detail = k;
        run.steps << st;
        {
            maptest::FixedClock at(t0);
            m_tab->showMap(m, {});
        }
        const auto read = [this, node = st.node] { return maptest::lookName(maptest::markOf(m_path, node)->look); };
        const QString lie = maptest::clockLies(m_tab, t0, t0 + 20000, read);
        QVERIFY2(lie.isEmpty(), qPrintable(lie));
        QCOMPARE(read(), QStringLiteral("colors/mapBad SquareRing"));
        m_tab->showMap(map(), {});
    }

    // [maps-3] D6: the writer folds the leaves under one prefix of 32 bits into one zone, which can hold more than ten
    // contacts: its tool tip says the count alone, and its column stays inside the picture
    void aFoldedZoneSaysItsCount()
    {
        NetworkMap m = map();
        km::Figures &f = m.detail.edit<km::Figures>();
        km::Zone &z = f.zones.first();
        z.level = km::kZoneLevels;
        z.contacts = {};
        z.contacts[int(km::Age::Over2Hours)] = 20;
        z.contacts[int(km::Age::Under1Hour)] = 5;
        m_tab->showMap(m, {});
        const QStringList all = tips(m_table);
        const QString want = QCoreApplication::translate("NetworkMaps", "Zones at bit %1 and deeper: %n contact(s)", nullptr, 25).arg(32) + QLatin1Char('\n') +
                             QCoreApplication::translate("NetworkMaps", "%n of them known for over 2 hours", nullptr, 20);
        QVERIFY2(std::any_of(all.cbegin(), all.cend(), [&](const QString &t) { return t.startsWith(want); }), qPrintable(want));
        QVERIFY(std::none_of(all.cbegin(), all.cend(), [](const QString &t) { return t.contains(QLatin1String("25 of 10")); }));
        const QRectF box(QPointF(0, 0), QSizeF(m_table->contentsRect().size()));
        for (const MapHit &h : m_table->hits()) QVERIFY(maptest::inside(box, h));
        m_tab->showMap(map(), {});
    }

    // [maps-3] the legend says the words of the list's "Known for"; the version sorts as a number
    void theWordsOfTheAgesAndTheVersion()
    {
        QStringList legend;
        for (const LegendEntry &e : paneOf(m_table)->legend()) legend << e.text;
        QCOMPARE(legend, (QStringList{QStringLiteral("over 2 h"), QStringLiteral("over 1 h"), QStringLiteral("under 1 h"), QStringLiteral("not checked"),
                                      QStringLiteral("no answer")}));
        const ServerModel *l = m_tab->model();
        QSet<QString> known;
        for (int r = 0; r < l->rowCount(); ++r) known << l->index(r, 5).data().toString();
        known.remove(QString());
        for (const QString &w : std::as_const(legend))
            if (w != QLatin1String("no answer")) QVERIFY2(known.contains(w), qPrintable(w));
        for (int r = 0; r < l->rowCount(); ++r) {
            const QModelIndex v = l->index(r, 4);
            if (v.data().toString().isEmpty()) continue;
            QCOMPARE(v.data(SortRole).toInt(), v.data().toString().mid(1).toInt());   // "v10" sorts as 10, after "v9"
        }
    }

    // [maps-3] a node named at 0 s stays right of the numbers of the axis (the demo's search has some)
    void theDotsOfAPathLeaveTheAxisFree()
    {
        m_tab->showMap(map(), {});
        m_runs->clearSelection();
        QList<QRectF> numbers;
        for (const auto &t : maptest::textPlaces(m_path)) {
            bool digits = false;
            t.first.toInt(&digits);
            if (digits) numbers << t.second;
        }
        QVERIFY(numbers.size() >= 2);
        double axis = 0;                                 // the plot begins S(6) right of the numbers (right aligned)
        for (const QRectF &n : std::as_const(numbers)) axis = qMax(axis, n.right() + S(6));
        for (const MapHit &h : maptest::marks(m_path))
            QVERIFY2(h.area.left() >= axis - 0.5, qPrintable(QStringLiteral("%1 at %2, the axis at %3").arg(h.id).arg(h.area.left()).arg(axis)));
    }

    void theChosenLookupStaysChosen()
    {
        NetworkMap m = map();
        m_runs->selectRow(m_runs->model()->index(2, 0));
        const QString subject = m.runs.at(2).subject;
        MapRun fresh = m.runs.at(1);                                     // (the first one waits: it has no path)
        QVERIFY(!fresh.steps.isEmpty());
        fresh.id = QStringLiteral("9999");
        fresh.subject = QStringLiteral("a newer one");
        m.runs.prepend(fresh);
        m.runs.removeLast();
        m_tab->showMap(m, {});
        QVERIFY(paneOf(m_path)->caption().contains(subject));
        QCOMPARE(m_runs->selectedSourceRows().size(), 1);
        QCOMPARE(m_runs->selectedSourceRows().first().row(), 3);
        // it is gone: the newest search again
        m.runs.removeAt(3);
        m_tab->showMap(m, {});
        m_runs->clearSelection();
        QVERIFY(paneOf(m_path)->caption().contains(fresh.subject));
        // one that nobody recorded, and none at all
        m.runs = {fresh};
        m.runs.first().steps.clear();
        m_tab->showMap(m, {});
        m_runs->selectRow(m_runs->model()->index(0, 0));
        QVERIFY(m_path->message().contains(QStringLiteral("not recorded")));
        m_tab->showMap({}, {});
        QVERIFY(m_path->message().startsWith(QStringLiteral("Search for something")));
        QVERIFY(m_table->hits().isEmpty());
        m_tab->showMap(map(), {});
        QVERIFY(m_path->message().isEmpty());
    }

    // [maps-618] a search of the user whose lookup has not started (kadmap::Run::waiting): its state is "waiting", it has
    // no numbers yet (no "0 answers" that reads as a failure) and no path, only the sentence why; when its lookup starts,
    // a run of another id with the same target takes its place and a choice follows it (one search, not two)
    void aWaitingSearch()
    {
        m_tab->showMap(map(), {});
        m_runs->clearSelection();
        const NetworkMap m = map();
        const MapRun &w = m.runs.first();
        QVERIFY(w.detail.get<km::Run>()->waiting && w.steps.isEmpty() && w.id.startsWith(QLatin1Char('q')));
        const QAbstractItemModel *runs = m_runs->model();
        const int row = 0;
        QCOMPARE(runs->index(row, 0).data().toString(), QStringLiteral("Search"));
        QCOMPARE(runs->index(row, 1).data().toString(), w.subject);
        for (int c : {2, 3, 4}) QVERIFY2(runs->index(row, c).data().toString().isEmpty(), qPrintable(runs->index(row, c).data().toString()));
        QCOMPARE(runs->index(row, 5).data().toString(), QStringLiteral("waiting"));
        QCOMPARE(runs->index(row, 0).data(Qt::ForegroundRole).value<QColor>(), color(keys::colors::MapWaiting));
        QCOMPARE(runs->index(1, 5).data().toString(), QStringLiteral("running"));   // the others as they were
        QCOMPARE(runs->index(1, 2).data().toString(), fmt::number(m.runs.at(1).asked));
        // nothing chosen: the path shows a search with one, not the waiting one
        QVERIFY(!maptest::nodes(m_path).isEmpty());
        // chosen: no path, no axes, no "not recorded", the sentence why
        m_runs->selectRow(runs->index(row, 0));
        QVERIFY(paneOf(m_path)->caption().contains(w.subject));
        QVERIFY(m_path->hits().isEmpty());
        QVERIFY2(m_path->message().startsWith(QStringLiteral("This search waits for its turn")), qPrintable(m_path->message()));
        QVERIFY(!maptest::textsDrawn(m_path).join(QLatin1Char(' ')).contains(QStringLiteral("bits")));
        // its lookup starts: a run with a number and the same target in its place; the choice follows
        NetworkMap started = m;
        MapRun lookup = m.runs.at(1);
        lookup.id = QStringLiteral("1209");
        lookup.target = w.target;
        lookup.subject = w.subject;
        lookup.started = w.started + 2000;
        started.runs.first() = lookup;
        m_tab->showMap(started, {});
        QCOMPARE(runs->rowCount(), m.runs.size());
        QCOMPARE(m_runs->selectedSourceRows().size(), 1);
        QCOMPARE(runs->index(m_runs->selectedSourceRows().first().row(), 5).data().toString(), QStringLiteral("running"));
        QCOMPARE(m_runs->selectedSourceRows().first().row(), 0);
        QCOMPARE(maptest::nodes(m_path).size(), lookup.steps.size());
        QVERIFY(m_path->message().isEmpty());
        // not chosen: nothing is chosen for the user (no current row either: Qt moves a removed current row)
        m_runs->clearSelection();
        m_runs->setCurrentIndex(QModelIndex());
        m_tab->showMap(m, {});
        m_tab->showMap(started, {});
        QVERIFY(m_runs->selectedSourceRows().isEmpty());
        // gone without a lookup of its own: a run of the same target that was there already is not it (chosen without a
        // current row, which Qt would move to another row)
        NetworkMap gone = m;
        gone.runs.removeFirst();
        m_tab->showMap(m, {});
        m_runs->setCurrentIndex(QModelIndex());
        m_runs->selectionModel()->select(m_runs->mapFromSource(runs->index(row, 0)), QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
        QVERIFY(m_path->message().startsWith(QStringLiteral("This search waits")));
        m_tab->showMap(gone, {});
        QVERIFY(m_runs->selectedSourceRows().isEmpty());
        m_tab->showMap(map(), {});
    }

    // [maps-618] the core's "Bootstrap node" (a text of ours: ServerEntry::ownName) in the user's language, in the Kind
    // column of the Kad tab and as the row's name (ServerModel::rowName: the Name column of the classic list, and the
    // questions and tips that name a row)
    void bootstrapNodeInTheUsersLanguage()
    {
        struct Back {
            ~Back()
            {
                translation::setLanguage(QStringLiteral("en"));
                coretext::clearCache();
            }
        } back;
        QVERIFY(translation::setLanguage(QStringLiteral("de")));
        coretext::clearCache();
        const QString de = QCoreApplication::translate("CoreText", "Bootstrap node");
        QVERIFY2(de != QLatin1String("Bootstrap node"), "no German catalogue");
        m_tab->showMap(map(), {});
        const ServerModel *l = m_tab->model();
        for (const QString &id : {QStringLiteral("203.0.113.250:4672"), QStringLiteral("kad.example.org:4672")}) {
            const QModelIndex boot = l->indexOf(id);
            QVERIFY(boot.isValid());
            QCOMPARE(boot.sibling(boot.row(), 1).data().toString(), de);
            QCOMPARE(ServerModel::rowName(l->rowAt(boot)), de);
        }
    }

    // [maps-3] Pause in the form every tab shares (maptest::pauseLies)
    void pauseInOneForm()
    {
        const QString lies = maptest::pauseLies(m_tab, mapIdOf(Net::Kad), m_app.core->network());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] the tick stops while the tab is paused and runs again after Go On (maptest::tickLies)
    void tickInOneForm()
    {
        const QString lies = maptest::tickLies(m_tab);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] every column of numbers sorts as numbers (maptest::numericSortLies)
    void numbersSortAsNumbers()
    {
        m_tab->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Kad)), m_app.core->network()->mapHistory(mapIdOf(Net::Kad)));   // the demo core's data
        const QString lies = maptest::numericSortLies(m_tab);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] the pictures write the names of the nodes whole where there is room (maptest::labelsCutLies)
    void namesAreWrittenWhole()
    {
        m_tab->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Kad)), m_app.core->network()->mapHistory(mapIdOf(Net::Kad)));   // the demo core's data
        const QString lies = maptest::labelsCutLies(m_tab);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] F-13 every number is whole in its column, left of the scroll bar (maptest::numbersFitLies)
    void numbersFitTheirColumns()
    {
        m_tab->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Kad)), m_app.core->network()->mapHistory(mapIdOf(Net::Kad)));   // the demo core's data
        const QString lies = maptest::numbersFitLies(m_tab);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B1 the program's own words (this computer's label, words of states and kinds) stay under Hide Addresses
    // (maptest::ownWordsLies, on the demo core's data)
    void ownWordsStayUnderHide()
    {
        m_tab->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Kad)), m_app.core->network()->mapHistory(mapIdOf(Net::Kad)));   // the demo core's data
        const QString lies = maptest::ownWordsLies(page(), m_tab, {QStringLiteral("Contact"), QStringLiteral("Bootstrap node"), QStringLiteral("over 2 h"), QStringLiteral("not checked"), QStringLiteral("nearest to your ID")});
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B3 every count on the tab in the page's number form (maptest::longNumbersLies)
    void countsInThePageForm()
    {
        m_tab->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Kad)), m_app.core->network()->mapHistory(mapIdOf(Net::Kad)));   // the demo core's data
        const QString lies = maptest::longNumbersLies(m_tab);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B5 no text column cuts its texts while another has room to spare (maptest::textsCutLies)
    void textsFitTheirColumns()
    {
        m_tab->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Kad)), m_app.core->network()->mapHistory(mapIdOf(Net::Kad)));   // the demo core's data
        const QString lies = maptest::textsCutLies(m_tab);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] F-2 the Forget of the search history takes the words of the searches off the tab, paused or not, on
    // the screen or not (maptest::forgetLies, on the runs of the demo core)
    void forgetInOneForm()
    {
        QStringList words;
        const NetworkMap demoMap = m_app.core->network()->networkMap(mapIdOf(Net::Kad));
        for (const MapRun &r : demoMap.runs)
            if (r.subject.size() >= 4) words << r.subject;
        QVERIFY(!words.isEmpty());
        const QString lies = maptest::forgetLies(page(), m_tab, m_app.core, words);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-3] Hide Addresses in all four places, on the demo map of the core (maptest::hiddenLies)
    void hiddenInAllFourPlaces()
    {
        NetworkService *s = m_app.core->network();
        const NetworkMap m = s->networkMap(mapIdOf(Net::Kad));
        m_tab->showMap(m, s->mapHistory(mapIdOf(Net::Kad)));
        const QString lies = maptest::hiddenLies(page(), m_tab, maptest::addressesOf(m));
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    void hiddenAddresses()
    {
        page()->setAddressesHidden(true);
        static const QRegularExpression address(QStringLiteral("\\d+\\.\\d+\\.\\d+\\.\\d+"));
        const NetworkMap m = map();
        const QStringList texts = tips(m_table) + tips(m_path);
        for (const QString &t : texts) QVERIFY2(!t.contains(address), qPrintable(t));
        const QString id = m.nodes.first().detail.get<km::Node>()->idHex.left(8).toUpper();
        QVERIFY(!texts.join(QLatin1Char(' ')).contains(id));
        const ServerModel *l = m_tab->model();
        for (int r = 0; r < l->rowCount(); ++r)
            for (int c = 0; c < l->columnCount(); ++c) {
                const QString t = l->index(r, c).data().toString();
                QVERIFY2(!t.contains(address) && t != id, qPrintable(t));
            }
        page()->setAddressesHidden(false);
        QVERIFY(tips(m_table).join(QLatin1Char(' ')).contains(id));
    }

    void switchedOffAndPaused()
    {
        auto *pause = m_tab->findChild<QPushButton *>(QStringLiteral("btnMapPause_kad"));
        QVERIFY(pause && pause->isVisible());
        pause->click();
        QVERIFY(!m_table->hits().isEmpty());                            // the picture stays
        pause->click();
        QVERIFY(!m_table->hits().isEmpty());
        m_app.core->network()->setEnabled(Net::Kad, false);
        m_app.mw->showPage(QStringLiteral("search"));
        m_app.mw->showPage(QStringLiteral("networks"));
        QTRY_VERIFY(m_table->message().contains(QStringLiteral("switched off")));
        QCOMPARE(m_path->message(), m_table->message());
        m_app.core->network()->setEnabled(Net::Kad, true);
        m_app.mw->showPage(QStringLiteral("search"));
        m_app.mw->showPage(QStringLiteral("networks"));
        QTRY_VERIFY(m_table->message().isEmpty());
    }

    // [maps-3] every contact has the look of its age, in the routing table and in its pixels; the legend says the same
    void eachContactHasTheLookOfItsAge()
    {
        namespace c = keys::colors;
        const QHash<km::Age, Look> want{{km::Age::Over2Hours, {c::MapGood, Shape::Square}}, {km::Age::Over1Hour, {c::MapKnown, Shape::Square}},
                                        {km::Age::Under1Hour, {c::MapWaiting, Shape::Square}}, {km::Age::NoAnswer, {c::MapBad, Shape::Ring}},
                                        {km::Age::NotChecked, {c::MapIdle, Shape::SquareRing}}};
        maptest::setProbeColors(m_app.core->settings());
        const NetworkMap m = map();
        QSet<km::Age> ages;
        for (const MapNode &n : m.nodes) {
            const km::Age age = n.detail.get<km::Node>()->age;
            ages << age;
            const MapHit *h = maptest::markOf(m_table, n.id);
            QVERIFY2(h, qPrintable(n.id + QLatin1String(" is not drawn")));
            QVERIFY2(h->look == want.value(age), qPrintable(n.id + QLatin1String(": ") + maptest::lookName(h->look)));
        }
        QVERIFY(ages.size() >= 3);                                      // the demo has enough of them to say something
        const QString lies = maptest::legendLies(m_table, paneOf(m_table), {QStringLiteral("colors/mapBad Ring"), QStringLiteral("colors/mapIdle SquareRing")});
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
        for (const km::Age age : std::as_const(ages)) {                 // every age the table shows has its entry
            bool listed = false;
            for (const LegendEntry &e : paneOf(m_table)->legend()) listed = listed || (e.colorKey == QString(want.value(age).colorKey) && e.shape == want.value(age).shape);
            QVERIFY2(listed, qPrintable(maptest::lookName(want.value(age))));
        }
        int checked = 0;
        const QString wrong = maptest::pixelsLie(m_table, &checked);
        QVERIFY2(wrong.isEmpty(), qPrintable(wrong));
        QVERIFY(checked > 100);
        // the probe colour of "good" is in the picture: the table is drawn with the map keys
        const QImage im = m_table->picture().toImage();
        std::optional<MapHit> good;                       // a copy: nodes() gives a list that is gone after the loop
        for (const MapHit &h : maptest::nodes(m_table)) if (h.look.colorKey == c::MapGood) good = h;
        QVERIFY(good);
        QCOMPARE(im.pixelColor(good->area.center().toPoint()).name(), QStringLiteral("#11ee22"));
        maptest::clearProbeColors(m_app.core->settings());
    }

    // [maps-3] every node of a path has the look of its state; the legend names what is drawn and nothing else
    void eachNodeOfAPathHasTheLookOfItsState()
    {
        namespace c = keys::colors;
        const QHash<km::StepState, Look> want{{km::StepState::GaveResults, {c::MapFound, Shape::Square}}, {km::StepState::Answered, {c::MapGood, Shape::Full}},
                                              {km::StepState::Asked, {c::MapWaiting, Shape::Ring}}, {km::StepState::Silent, {c::MapBad, Shape::SquareRing}},
                                              {km::StepState::HeardOf, {c::MapIdle, Shape::Ring}}};
        const NetworkMap m = map();
        // [maps-618] the view's clock at the moment of the demo's map: which asked step is silent does not depend on how
        // long the rows before took (a slow build, the sanitizers, turned the last waiting steps silent)
        maptest::FixedClock wall(m.taken);
        m_path->refresh();
        const MapRun &search = m.runs.at(1);                            // the newest search with a path (the first waits)
        QHash<QString, km::StepState> last;                             // a node asked twice: its last step is on top
        for (const MapStep &s : search.steps) last.insert(s.node, s.detail.get<km::Step>()->state);
        QSet<QString> lines;
        for (const MapHit &h : maptest::marks(m_path)) if (h.look.shape == Shape::Line) lines << maptest::lookName(h.look);
        QVERIFY(!lines.isEmpty());                                      // who named whom
        int n = 0;
        for (const MapHit &h : maptest::nodes(m_path)) {
            ++n;
            QVERIFY2(want.values().contains(h.look), qPrintable(h.id + QLatin1String(": ") + maptest::lookName(h.look)));
        }
        QCOMPARE(n, search.steps.size());
        for (auto i = last.cbegin(); i != last.cend(); ++i) {
            const MapHit *h = maptest::markOf(m_path, i.key());
            QVERIFY2(h, qPrintable(i.key() + QLatin1String(" is not drawn")));
        }
        // drawn in the order of what says most: a node that gave results is never under one that was only named
        const QList<MapHit> nodes = maptest::nodes(m_path);
        for (int i = 1; i < nodes.size(); ++i)
            QVERIFY(!(nodes.at(i - 1).look == want.value(km::StepState::GaveResults) && nodes.at(i).look == want.value(km::StepState::HeardOf)));
        const QString lies = maptest::legendLies(m_path, paneOf(m_path), {}, lines);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
        int checked = 0;
        const QString wrong = maptest::pixelsLie(m_path, &checked);
        QVERIFY2(wrong.isEmpty() && checked > 0, qPrintable(wrong));
    }

    // [maps-3] the frame's sentence covers the view's hint and takes nothing away from it; a sentence that stays the
    // same draws nothing again
    void theHintUnderTheFrame()
    {
        NetworkView *v = m_tab->view();
        m_tab->showMap({}, {});
        QCOMPARE(m_table->hint(), QStringLiteral("No contacts yet."));
        QCOMPARE(m_table->message(), m_table->hint());
        v->showFrame(QStringLiteral("Kad is switched off."));
        QCOMPARE(m_table->message(), QStringLiteral("Kad is switched off."));
        QCOMPARE(m_path->message(), QStringLiteral("Kad is switched off."));
        QCOMPARE(m_table->hint(), QStringLiteral("No contacts yet."));   // still there, under the frame's sentence
        m_table->hits();
        const int draws = m_table->draws();
        v->showFrame(QStringLiteral("Kad is switched off."));
        m_table->hits();
        QCOMPARE(m_table->draws(), draws);
        v->showFrame(QString());
        QCOMPARE(m_table->message(), QStringLiteral("No contacts yet."));
        m_tab->showMap(map(), {});
        QVERIFY(m_table->message().isEmpty() && m_table->hint().isEmpty());
        QVERIFY(!m_table->hits().isEmpty());
    }

    // [maps-3] M5: the same map again draws nothing; a changed one draws; redraw() (Hide Addresses) draws again
    void anUnchangedMapIsNotDrawnAgain()
    {
        NetworkMap m = map();
        m_tab->showMap(m, {});
        m_table->hits();
        m_path->hits();
        const int table = m_table->draws(), path = m_path->draws();
        m.taken += 1000;                                                // a newer read of the same map
        m_tab->showMap(m, {});
        m_table->hits();
        m_path->hits();
        QCOMPARE(m_table->draws(), table);
        QCOMPARE(m_path->draws(), path);
        QCOMPARE(m_tab->view()->map().taken, m.taken);                  // map() is the newest read
        m.nodes.first().detail.edit<km::Node>().lastHello += 1;
        m_tab->showMap(m, {});
        m_table->hits();
        QCOMPARE(m_table->draws(), table + 1);
        m_tab->redraw();
        m_table->hits();
        QCOMPARE(m_table->draws(), table + 2);
        m_tab->showMap(map(), {});
    }

    // [maps-3] the one clock: the wall clock, and the time of the map while the tab is paused; the tick only runs
    // while the tab is on the screen
    void pauseFreezesTheClock()
    {
        maptest::FixedClock wall(1'800'000'000'000);
        NetworkView *v = m_tab->view();
        NetworkMap m = map();
        m.taken = 1'700'000'000'000;
        m_tab->showMap(m, {});
        QCOMPARE(v->now(), 1'800'000'000'000);
        QVERIFY(v->ageTickRunning());
        auto *pause = m_tab->findChild<QPushButton *>(QStringLiteral("btnMapPause_kad"));
        wall.set(1'800'000'030'000);
        m_table->hits();
        const int draws = m_table->draws();
        pause->click();                                                 // the moment of Pause, not the time of the map
        QVERIFY(m_tab->isPaused());
        QCOMPARE(v->now(), 1'800'000'030'000);
        m_table->hits();
        QCOMPARE(m_table->draws(), draws + 1);                          // the picture shows the same frozen instant
        wall.set(1'800'000'090'000);
        QCOMPARE(v->now(), 1'800'000'030'000);                          // a minute later: still the moment of Pause
        const QString minute = maptest::agoWords(60);
        QCOMPARE(v->ageText(1'799'999'970'000), minute);
        pause->click();
        QCOMPARE(v->now(), 1'800'000'090'000);
        QCOMPARE(v->ageText(1'800'000'030'000), minute);
        m_app.mw->showPage(QStringLiteral("search"));
        QVERIFY(!v->ageTickRunning());
        m_app.mw->showPage(QStringLiteral("networks"));
        QVERIFY(v->ageTickRunning());
        m_tab->showMap(map(), {});
    }

    // [maps-3] the panes are named by the one scheme and the splitters keep their sizes as saveState()
    void namesAndSplitters()
    {
        auto *across = m_tab->findChild<QSplitter *>(QStringLiteral("mapPanes_kad"));
        auto *left = m_tab->findChild<QSplitter *>(QStringLiteral("mapPanesLeft_kad"));
        QVERIFY(across && left);
        QVERIFY(across->isVisible());
        QList<int> sizes = across->sizes();
        across->setSizes({sizes.at(0) + sizes.at(1) - S(200), S(200)});
        emit across->splitterMoved(S(200), 1);
        QCOMPARE(m_app.core->settings()->value(keys::ui::splitterKey(QStringLiteral("mapPanes_kad"))).toByteArray(), across->saveState());
        across->setSizes(sizes);                                        // as it was, and nothing kept: the next window
        m_app.core->settings()->resetToDefaults(keys::ui::splitterKey(QStringLiteral("mapPanes_kad")));   // starts from the design sizes
        QVERIFY(m_app.core->settings()->value(keys::ui::splitterKey(QStringLiteral("mapPanes_kad"))).toByteArray().isEmpty());
    }

    void everySizeAndTheme_data()
    {
        QTest::addColumn<double>("scale");
        for (const double f : {1.25, 1.5, 2.0, 1.0}) QTest::addRow("%d %%", int(f * 100)) << f;
    }
    void everySizeAndTheme()
    {
        QFETCH(double, scale);
        // [mac-617] not a scale the program uses on this screen (maptest::scaleNotUsedHere)
        if (const QString why = maptest::scaleNotUsedHere(scale); !why.isEmpty()) QSKIP(qPrintable(why));
        m_app.stop();                                                   // the scale is set before there are widgets
        setUiScale(scale);
        open();
        if (QTest::currentTestFailed()) return;
        for (const char *theme : {"light", "dark"}) {
            m_app.core->settings()->setValue(QStringLiteral("ui/colorTheme"), QLatin1String(theme));
            // [27 Dec] 800 x 624: the room the map had at 800 x 600 before the three tabs of the page (the strip of the tabs
            // above the chooser takes 24 px); at 800 x 600 the squares of the table are under 3 px, too small to read a colour
            for (const QSize s : {QSize(800, 624), QSize(1600, 1000), QSize(1024, 689)}) {
                m_app.mw->resize(SS(s));
                QTest::qWait(20);
                QVERIFY(!m_tab->grab().isNull());
                // a screen lower than the window (wine's 1,178 px at 200 %) gives the table less room than the design: its
                // squares may be too small to read a colour, and only what is read must be right
                const bool asked = m_app.mw->height() >= SS(s).height();
                for (MapCanvas *c : {m_table, m_path}) {
                    const MapPane *pane = paneOf(c);
                    const QString where = QStringLiteral("%1, %2 px, %3: %4 px").arg(QLatin1String(theme)).arg(s.width()).arg(c->objectName()).arg(pane->width());
                    const QRectF all(QPointF(0, 0), QSizeF(c->contentsRect().size()));
                    QVERIFY2(!c->hits().isEmpty(), qPrintable(where));
                    // [kadfit-618] also where the screen is lower than the window (the Mac runners' 970 px at 200 %): the
                    // routing table keeps inside its canvas (6.17 drew its top rows above it, lowWindows below)
                    const bool allInside = std::all_of(c->hits().cbegin(), c->hits().cend(), [&](const MapHit &h) { return maptest::inside(all, h); });
                    QVERIFY2(allInside, qPrintable(QStringLiteral("%1, canvas %2 px high").arg(where).arg(all.height())));
                    QVERIFY2(pane->legendFits(), qPrintable(where));
                    int checked = 0;                                    // drawn in the colours of this theme
                    const QString wrong = maptest::pixelsLie(c, &checked);
                    QVERIFY2(wrong.isEmpty() && (checked > 0 || !asked), qPrintable(where + QLatin1String(": ") + wrong));
                }
            }
        }
        // [kadfit-618] the low windows (maptest::lowWindowLies): 6.17 drew the table's top rows above its canvas in a window
        // under about 480 px of the design high. The table shows a cell for each contact a column has room for, or, where
        // the canvas is too low for its ten rows, the rows it has room for under a "..."
        if (scale == 1.25) return;
        if (qEnvironmentVariableIsSet("MX_MAP_SHOTS")) {               // pictures for the eye (maptest::saveShot), light
            const QSize window = scale == 2.0 ? QSize(1920, 970) : scale == 1.0 ? QSize(800, 400) : QSize();
            m_app.core->settings()->setValue(QStringLiteral("ui/colorTheme"), QStringLiteral("light"));
            if (window.isValid()) {
                m_app.mw->resize(window);
                QTest::qWait(20);
                maptest::saveShot(m_tab, QStringLiteral("kad-%1-%2x%3").arg(QString::number(qRound(scale * 100)), QString::number(m_app.mw->width()),
                                                                             QString::number(m_app.mw->height())));
            }
        }
        m_app.mw->resize(SS(800, 600));
        const int cells = cellsOfTable();
        const auto rowsShown = [this, cells](MapCanvas *c) { return c == m_table ? tableLies(c->contentsRect().size(), cells) : QString(); };
        const QString low = maptest::lowWindowLies(m_app.mw, m_tab, rowsShown);
        QVERIFY2(low.isEmpty(), qPrintable(low));
        // and at every height up to that of its ten rows of two lines with the words under them (a pane can be lower than
        // the window gives it: a splitter)
        const int width = m_table->contentsRect().width(), roomy = QFontMetrics(m_table->font()).height() + S(2) + 1 + 10 * 2 * uiLine() + S(8);
        for (int h = 0; h <= roomy; ++h) {
            const QString lies = tableLies(QSize(width, h), cells);
            QVERIFY2(lies.isEmpty(), qPrintable(QStringLiteral("%1 x %2: %3").arg(QString::number(width), QString::number(h), lies)));
        }
    }

    void aLargeTableIsDrawnFast()
    {
        NetworkMap m = map();
        QList<km::Zone> zones;                                          // as deep as a table gets, with 5 zones a level
        for (int level = 31; level >= 4; --level)
            for (int i = level == 31 ? 0 : 5; i < (level == 4 ? 16 : 10); ++i) {
                km::Zone z;
                z.level = level;
                z.prefix = quint32(i) << (32 - level);
                for (int k = 0; k < 10; ++k) ++z.contacts[1 + k % (km::kAges - 1)];
                zones << z;
            }
        m.detail.edit<km::Figures>().zones = zones;
        m.nodesLeftOut = int(zones.size()) * 10 - int(m.nodes.size());
        MapRun r = m.runs.at(1);                                        // (the first waits: it has no steps)
        const QList<MapStep> some = r.steps;
        while (r.steps.size() < kMapMaxSteps) r.steps << some.at(r.steps.size() % some.size());
        r.stepsLeftOut = 12;
        m.runs = {r};
        m_tab->showMap(m, {});
        QElapsedTimer t;
        t.start();
        QCOMPARE(maptest::nodes(m_path).size(), kMapMaxSteps);
        const qint64 path = t.restart();
        QVERIFY(m_table->hits().size() >= zones.size());
        qInfo("%d zones: %lld ms, %d steps: %lld ms", int(zones.size()), t.elapsed(), kMapMaxSteps, path);
        QVERIFY(t.elapsed() < 200 && path < 200);
        m_tab->showMap(map(), {});
    }


    // M5: what one refresh of the tab costs with 2,000 contacts: a changed map (the list, the view, both pictures) and
    // the same map again. Printed for the design note; the ceiling only catches a hang
    void refreshCost()
    {
        NetworkMap m = map();
        QList<km::Zone> zones;
        QList<MapNode> nodes;
        const MapNode model = m.nodes.first();
        for (int z = 0; z < 250; ++z) {
            km::Zone zone;
            zone.level = 8;
            zone.prefix = quint32(z) << 24;
            for (int k = 0; k < 8; ++k) {
                MapNode n = model;
                n.id = QStringLiteral("198.51.%1.%2:4672").arg(z).arg(k);
                n.address = n.id;
                QByteArray place(8, '\0');
                place[0] = char(z);
                place[1] = char(k * 16);
                n.place = place;
                km::Node d = *model.detail.get<km::Node>();
                d.age = km::Age(1 + k % (km::kAges - 1));
                d.idHex = QStringLiteral("%1").arg(z * 8 + k, 32, 16, QLatin1Char('0'));
                n.detail = d;
                ++zone.contacts[int(d.age)];
                nodes << n;
            }
            zones << zone;
        }
        m.nodes = nodes;
        m.nodesLeftOut = 0;
        m.detail.edit<km::Figures>().zones = zones;
        QList<qint64> changed, same;
        for (int i = 0; i < 9; ++i) {
            NetworkMap fresh = m;
            fresh.nodes[i].detail.edit<km::Node>().lastHello = 1000 + i;   // one contact answered again
            QElapsedTimer t;
            t.start();
            m_tab->showMap(fresh, {});
            m_table->hits();
            m_path->hits();
            changed << t.nsecsElapsed() / 1000;
            t.restart();
            m_tab->showMap(fresh, {});
            m_table->hits();
            m_path->hits();
            same << t.nsecsElapsed() / 1000;
        }
        std::sort(changed.begin(), changed.end());
        std::sort(same.begin(), same.end());
        qInfo("2000 contacts, one refresh: changed map %lld us, same map %lld us (median of 9)", changed.at(4), same.at(4));
        QVERIFY(changed.at(4) < 1000000);
        m_tab->showMap(map(), {});
    }

    void cleanupTestCase() { m_app.stop(); }
};

int main(int argc, char **argv)
{
    preApplicationSetup();
    QApplication app(argc, argv);
    installClassicLook(&app);
    TstMapKad t;
    return QTest::qExec(&t, argc, argv);
}
#include "tst_map_kad.moc"

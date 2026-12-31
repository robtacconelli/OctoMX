// SPDX-License-Identifier: GPL-3.0-or-later
// [uprow-618] The uploads list has one row per user and file. A network ends an upload and starts the next one of the
// same user on the same file under a new id (an eD2k session is about one part); the core's UploadTracker lets it go on
// in the ended row. Here: what the list does with it (the real tracker, the uploads model, the list view).
//   * the row keeps its id, its place and its selection while a new session takes it over: no row comes or goes;
//   * its Size cell and tip say the sum, also when that is more than the file (a part taken twice): the true
//     figures, the bar full, the sorting as of any row;
//   * the tip of a cell follows the cell while it is shown (the Size tip of an upload that had just started said
//     "0 bytes of N bytes" for as long as it stayed up, beside a cell that counted megabytes);
//   * the demo's list has that shape too.
#include <QtCore/QElapsedTimer>
#include <QtGui/QHelpEvent>
#include <QtTest/QSignalSpy>
#include <QtTest/QtTest>
#include <QtGui/QContextMenuEvent>
#include <QtWidgets/QApplication>
#include <QtWidgets/QMenu>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QToolTip>

#include "core/real_core.h"
#include "core/upload_tracker.h"
#include "fake_plugin.h"
#include "mock/mock_core.h"
#include "mx/settings_keys.h"
#include "mx/simple_settings.h"
#include "mx/services.h"
#include "ui/kit/colors.h"
#include "ui/kit/format.h"
#include "ui/kit/list_view.h"
#include "ui/kit/theme.h"
#include "ui/models/roles.h"
#include "ui/main_window.h"
#include "ui/models/transfer_model.h"

using namespace mx;
using namespace mx::ui;
using namespace mx::test;

namespace {
TransferInfo up(const QString &id, const QString &user, char file, qint64 size, qint64 done, TransferState st, const QString &text = QString())
{
    TransferInfo t;
    t.id = id;
    t.name = QStringLiteral("Sample Show %1.avi").arg(QLatin1Char(file));
    t.size = size;
    t.done = done;
    t.state = st;
    t.statusText = ShownText::untyped(!text.isEmpty() ? text : st == TransferState::Transferring ? QStringLiteral("Uploading")
                                                                  : st == TransferState::Queued     ? QStringLiteral("Queued (position 1 of 2)")
                                                                                                    : QString());
    t.rateUpBps = st == TransferState::Transferring ? 100 * 1024 : 0;
    t.hashes.ed2k = QByteArray(16, file);
    t.networks = {Net::ED2K};
    t.peer.net = Net::ED2K;
    t.peer.id = user;
    t.peer.name = user;
    return t;
}

void session(FakePlugin &p, const QString &id, const QString &user, char file, qint64 size, qint64 sent)
{
    p.emitUpload(up(id, user, file, size, 0, TransferState::Queued));
    p.emitUpload(up(id, user, file, size, sent, TransferState::Transferring));
    p.emitUpload(up(id, user, file, size, sent, TransferState::Completed, QStringLiteral("Finished")));
    p.emitUploadFinished(id);
}

// a network with a queue: what Start Transfer, Cancel and the priority ask of it
class QueuePlugin : public FakePlugin {
public:
    using FakePlugin::FakePlugin;
    QStringList startedUploads;
    bool startUploadNow(const QString &uploadId) override { startedUploads << uploadId; return true; }
    bool setUploadPriority(const QString &, int) override { return true; }
};

// the tracker's rows in the uploads model, as the Transfers page has them
struct List {
    SimpleSettings settings;
    UploadTracker tracker{&settings};
    FakePlugin plugin{Net::ED2K, NetworkPlugin::CanServe};
    TransferModel model{nullptr, true};
    MxListView view;
    List()
    {
        settings.setValue(keys::transfers::AutoClearUploads, false);
        settings.setValue(keys::transfers::ClearIncompleteUploads, false);
        tracker.attach(&plugin);
        QObject::connect(&tracker, &UploadTracker::uploadAdded, &model, &TransferModel::addTransfer);
        QObject::connect(&tracker, &UploadTracker::uploadChanged, &model, &TransferModel::updateTransfer);
        QObject::connect(&tracker, &UploadTracker::uploadRemoved, &model, &TransferModel::removeTransfer);
        view.setRowHeight(14);
        view.setModel(&model);
        view.setDefaultColumnWidths({230, 110, 96, 104, 130, 62, 60, 80, 68, 116, 100, 46});
        view.resize(900, 300);
    }
    void flush() { QTest::qWait(700); }   // the tracker hands a running row's changes on twice a second
    QString cell(const QString &id, int col, int role = Qt::DisplayRole) const
    {
        const int r = model.rowOfId(id);
        return r < 0 ? QStringLiteral("<no row>") : model.data(model.index(r, col), role).toString();
    }
};

// the pointer rests on a cell: the tip shown for it (empty: none)
QString hover(MxListView &v, const QModelIndex &idx, QPoint *at = nullptr)
{
    const QRect r = v.visualRect(idx);
    const QPoint p(r.left() + qMin(r.width() / 2, 20), r.center().y());
    if (at) *at = p;
    QHelpEvent he(QEvent::ToolTip, p, v.viewport()->mapToGlobal(p));
    QApplication::sendEvent(v.viewport(), &he);
    return QToolTip::isVisible() ? QToolTip::text() : QString();
}
} // namespace

class TstUprow : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { registerMetaTypes(); }
    void cleanup()
    {
        QToolTip::hideText();
        QTRY_VERIFY(!QToolTip::isVisible());
    }

    // a new session takes the ended row over: the list keeps the row where it is, selected as it was, and an index
    // held on it (a context menu open on it) stays the row's; nothing is inserted, removed or moved
    void rowKeepsItsPlaceAndSelection()
    {
        List l;
        const qint64 size = 698LL << 20, part = 9728000 + 20480;
        session(l.plugin, QStringLiteral("a1"), QStringLiteral("user_a"), 'A', size, part);
        session(l.plugin, QStringLiteral("b1"), QStringLiteral("user_b"), 'A', size, part);
        session(l.plugin, QStringLiteral("c1"), QStringLiteral("user_c"), 'A', size, part);
        QCOMPARE(l.model.transferCount(), 3);
        const QString id = QStringLiteral("up:ed2k:b1");
        const int row = l.model.rowOfId(id);
        QCOMPARE(row, 1);
        l.view.selectionModel()->select(l.model.index(row, 0), QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
        l.view.setCurrentIndex(l.model.index(row, 0));
        const QPersistentModelIndex held(l.model.index(row, transfers::UBytes));
        QSignalSpy inserted(&l.model, &QAbstractItemModel::rowsInserted), removed(&l.model, &QAbstractItemModel::rowsRemoved),
            moved(&l.model, &QAbstractItemModel::rowsMoved), layout(&l.model, &QAbstractItemModel::layoutChanged),
            reset(&l.model, &QAbstractItemModel::modelReset);
        QCOMPARE(l.cell(id, transfers::UStatus), QStringLiteral("Finished"));
        QCOMPARE(l.cell(id, transfers::UBytes), fmt::sizeOf(part, size));

        // user_b's next session: queued, with what it had
        l.plugin.emitUpload(up(QStringLiteral("b2"), QStringLiteral("user_b"), 'A', size, 0, TransferState::Queued));
        QCOMPARE(l.model.transferCount(), 3);
        QCOMPARE(l.cell(id, transfers::UStatus), QStringLiteral("Queued (position 1 of 2)"));
        QCOMPARE(l.cell(id, transfers::UBytes), fmt::sizeOf(part, size));
        QCOMPARE(l.cell(id, transfers::URate), QString());
        // uploading: the sum
        l.plugin.emitUpload(up(QStringLiteral("b2"), QStringLiteral("user_b"), 'A', size, 4 << 20, TransferState::Transferring));
        l.flush();
        QCOMPARE(l.cell(id, transfers::UStatus), QStringLiteral("Uploading"));
        QCOMPARE(l.cell(id, transfers::UBytes), fmt::sizeOf(part + (4 << 20), size));
        QCOMPARE(l.cell(id, transfers::UBytes, Qt::ToolTipRole),
                 QStringLiteral("%1 of %2").arg(fmt::exactBytes(part + (4 << 20)), fmt::exactBytes(size)));
        QCOMPARE(l.cell(id, transfers::URate), fmt::rate(100 * 1024));
        // ended
        l.plugin.emitUploadFinished(QStringLiteral("b2"));
        QCOMPARE(l.cell(id, transfers::UStatus), QStringLiteral("Finished"));
        QCOMPARE(l.cell(id, transfers::UBytes), fmt::sizeOf(part + (4 << 20), size));
        QCOMPARE(l.cell(id, transfers::URate), QString());

        QCOMPARE(inserted.size() + removed.size() + moved.size() + layout.size() + reset.size(), 0);
        QCOMPARE(l.model.transferCount(), 3);
        QCOMPARE(l.model.rowOfId(id), row);
        QVERIFY(held.isValid());
        QCOMPARE(held.row(), row);
        QCOMPARE(held.data(IdRole).toString(), id);
        const QModelIndexList sel = l.view.selectionModel()->selectedRows();
        QCOMPARE(sel.size(), 1);
        QCOMPARE(sel.first().data(IdRole).toString(), id);
        QCOMPARE(l.view.currentIndex().data(IdRole).toString(), id);
        // the other users' rows said nothing new
        QCOMPARE(l.cell(QStringLiteral("up:ed2k:a1"), transfers::UBytes), fmt::sizeOf(part, size));
        QCOMPARE(l.cell(QStringLiteral("up:ed2k:c1"), transfers::UStatus), QStringLiteral("Finished"));
        QCOMPARE(l.model.summaryText(), TransferModel(nullptr, true).summaryText());   // nothing runs
    }

    // sorted by Size: the row that goes on moves as any row whose figures change, and stays the selected one
    void sortedListFollowsTheSum()
    {
        List l;
        l.model.setSortInterval(0);
        session(l.plugin, QStringLiteral("a1"), QStringLiteral("user_a"), 'A', 9000, 3000);
        session(l.plugin, QStringLiteral("b1"), QStringLiteral("user_b"), 'A', 9000, 1000);
        session(l.plugin, QStringLiteral("c1"), QStringLiteral("user_c"), 'A', 9000, 2000);
        l.model.sort(transfers::UBytes, Qt::AscendingOrder);
        const QString b = QStringLiteral("up:ed2k:b1");
        QCOMPARE(l.model.rowOfId(b), 0);
        l.view.selectionModel()->select(l.model.index(0, 0), QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
        session(l.plugin, QStringLiteral("b2"), QStringLiteral("user_b"), 'A', 9000, 5000);   // 6000: the most now
        QTRY_COMPARE_WITH_TIMEOUT(l.model.rowOfId(b), 2, 3000);
        QCOMPARE(l.model.transferCount(), 3);
        const QModelIndexList sel = l.view.selectionModel()->selectedRows();
        QCOMPARE(sel.size(), 1);
        QCOMPARE(sel.first().data(IdRole).toString(), b);
    }

    // more sent than the file is long (a part went twice): the true figures in the cell and its tip, the bar full
    // and no more, the percentage 100, and the sorting by Size and by Status as of any row; painting it is safe
    void sumOverTheFileSize()
    {
        List l;
        const qint64 size = 698LL << 20;
        session(l.plugin, QStringLiteral("a1"), QStringLiteral("user_a"), 'A', size, 400LL << 20);
        TransferInfo run = up(QStringLiteral("a2"), QStringLiteral("user_a"), 'A', size, 320LL << 20, TransferState::Transferring,
                              QStringLiteral("Transferring"));   // the plain state: the Status cell is the bar
        l.plugin.emitUpload(run);
        const QString id = QStringLiteral("up:ed2k:a1");
        const qint64 sum = 720LL << 20;
        QCOMPARE(l.model.transferAt(l.model.rowOfId(id)).done, sum);
        const QString cell = l.cell(id, transfers::UBytes);
        QCOMPARE(cell, fmt::sizeOf(sum, size));
        QVERIFY2(cell.startsWith(QStringLiteral("720")) && cell.contains(QStringLiteral("698")) && cell.endsWith(QStringLiteral("MB")), qPrintable(cell));
        QCOMPARE(l.cell(id, transfers::UBytes, Qt::ToolTipRole), QStringLiteral("%1 of %2").arg(fmt::exactBytes(sum), fmt::exactBytes(size)));
        const QModelIndex status = l.model.index(l.model.rowOfId(id), transfers::UStatus);
        QCOMPARE(status.data(ProgressRole).toInt(), 100);
        QCOMPARE(status.data(Qt::DisplayRole).toString(), QStringLiteral("100%"));
        // beside a row under its size and a finished one, sorted both ways by Size and by Status
        session(l.plugin, QStringLiteral("b1"), QStringLiteral("user_b"), 'A', size, 10LL << 20);
        l.plugin.emitUpload(up(QStringLiteral("c1"), QStringLiteral("user_c"), 'A', size, 100LL << 20, TransferState::Transferring, QStringLiteral("Transferring")));
        const QString b = QStringLiteral("up:ed2k:b1"), c = QStringLiteral("up:ed2k:c1");
        l.model.sort(transfers::UBytes, Qt::AscendingOrder);   // the same size: by what was sent
        QCOMPARE((QList<int>{l.model.rowOfId(b), l.model.rowOfId(c), l.model.rowOfId(id)}), (QList<int>{0, 1, 2}));
        l.model.sort(transfers::UBytes, Qt::DescendingOrder);
        QCOMPARE((QList<int>{l.model.rowOfId(b), l.model.rowOfId(c), l.model.rowOfId(id)}), (QList<int>{2, 1, 0}));
        l.model.sort(transfers::UStatus, Qt::AscendingOrder);   // finished, then what runs, the further first
        QCOMPARE((QList<int>{l.model.rowOfId(b), l.model.rowOfId(id), l.model.rowOfId(c)}), (QList<int>{0, 1, 2}));
        l.model.sort(transfers::UStatus, Qt::DescendingOrder);
        QCOMPARE((QList<int>{l.model.rowOfId(b), l.model.rowOfId(id), l.model.rowOfId(c)}), (QList<int>{2, 1, 0}));
        l.view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&l.view));
        const QImage img = l.view.grab().toImage();
        QVERIFY(!img.isNull());
        // the bar of the row over its size ends inside its cell
        const QRect bar = l.view.visualRect(l.model.index(l.model.rowOfId(id), transfers::UStatus));
        QVERIFY(bar.isValid() && l.view.viewport()->rect().contains(bar));
        // ended: the figures stay, and the sum over the size does not make it "Complete"
        l.plugin.emitUploadFinished(QStringLiteral("a2"));
        QCOMPARE(l.cell(id, transfers::UBytes), fmt::sizeOf(sum, size));
        QCOMPARE(l.cell(id, transfers::UStatus), QStringLiteral("Finished"));
    }

    // the tip of the Size cell while it is shown: it says what the cell says. Shown when the upload had sent nothing,
    // it stayed "0 bytes of N bytes" beside a cell that counted on (seen in 6.17)
    void shownTipFollowsItsCell()
    {
        List l;
        const qint64 size = 698LL << 20;
        l.plugin.emitUpload(up(QStringLiteral("a1"), QStringLiteral("user_a"), 'A', size, 0, TransferState::Transferring));
        l.plugin.emitUpload(up(QStringLiteral("b1"), QStringLiteral("user_b"), 'B', size, 0, TransferState::Transferring));
        l.view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&l.view));
        const QString id = QStringLiteral("up:ed2k:a1");
        const QModelIndex cell = l.model.index(l.model.rowOfId(id), transfers::UBytes);
        const QString first = hover(l.view, cell);
        QCOMPARE(first, QStringLiteral("%1 of %2").arg(fmt::exactBytes(0), fmt::exactBytes(size)));
        const QPoint where = [&] {
            for (QWidget *w : QApplication::topLevelWidgets())
                if (w->isVisible() && w->inherits("QTipLabel")) return w->pos();
            return QPoint(-1, -1);
        }();
        // another row changes: this tip is left alone
        l.plugin.emitUpload(up(QStringLiteral("b1"), QStringLiteral("user_b"), 'B', size, 1 << 20, TransferState::Transferring));
        l.flush();
        QVERIFY(QToolTip::isVisible());
        QCOMPARE(QToolTip::text(), first);
        // its own row counts on
        l.plugin.emitUpload(up(QStringLiteral("a1"), QStringLiteral("user_a"), 'A', size, 5 << 20, TransferState::Transferring));
        l.flush();
        QCOMPARE(l.cell(id, transfers::UBytes), fmt::sizeOf(5 << 20, size));
        QVERIFY(QToolTip::isVisible());
        QCOMPARE(QToolTip::text(), QStringLiteral("%1 of %2").arg(fmt::exactBytes(5 << 20), fmt::exactBytes(size)));
        for (QWidget *w : QApplication::topLevelWidgets())
            if (w->isVisible() && w->inherits("QTipLabel")) QCOMPARE(w->pos(), where);   // where it was
        // a change that leaves the cell's tip as it is leaves the tip alone
        TransferInfo same = up(QStringLiteral("a1"), QStringLiteral("user_a"), 'A', size, 5 << 20, TransferState::Transferring);
        same.rateUpBps = 7;
        l.plugin.emitUpload(same);
        l.flush();
        QCOMPARE(QToolTip::text(), QStringLiteral("%1 of %2").arg(fmt::exactBytes(5 << 20), fmt::exactBytes(size)));
    }

    // a tip that went (the pointer left, its time was over) is not shown again by a change of its cell, and a tip of
    // something else is not replaced
    void hiddenTipStaysHidden()
    {
        List l;
        const qint64 size = 698LL << 20;
        l.plugin.emitUpload(up(QStringLiteral("a1"), QStringLiteral("user_a"), 'A', size, 0, TransferState::Transferring));
        l.view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&l.view));
        const QModelIndex cell = l.model.index(0, transfers::UBytes);
        QVERIFY(!hover(l.view, cell).isEmpty());
        QToolTip::hideText();
        QTRY_VERIFY(!QToolTip::isVisible());
        l.plugin.emitUpload(up(QStringLiteral("a1"), QStringLiteral("user_a"), 'A', size, 1 << 20, TransferState::Transferring));
        l.flush();
        QVERIFY(!QToolTip::isVisible());
        // the tip of another widget is up while the cell changes
        QPoint at;
        QVERIFY(!hover(l.view, cell, &at).isEmpty());
        QToolTip::showText(l.view.mapToGlobal(QPoint(5, 5)), QStringLiteral("a tip of something else"), &l.view);
        QCOMPARE(QToolTip::text(), QStringLiteral("a tip of something else"));
        l.plugin.emitUpload(up(QStringLiteral("a1"), QStringLiteral("user_a"), 'A', size, 2 << 20, TransferState::Transferring));
        l.flush();
        QVERIFY(QToolTip::isVisible());
        QCOMPARE(QToolTip::text(), QStringLiteral("a tip of something else"));
    }

    // the rows moved under a resting pointer (one above left the list): the tip of the cell that was there is not
    // left beside another row's figures
    void tipOfACellThatMovedAway()
    {
        List l;
        const qint64 size = 698LL << 20;
        session(l.plugin, QStringLiteral("a1"), QStringLiteral("user_a"), 'A', size, 1 << 20);
        l.plugin.emitUpload(up(QStringLiteral("b1"), QStringLiteral("user_b"), 'A', size, 0, TransferState::Queued));
        l.plugin.emitUpload(up(QStringLiteral("c1"), QStringLiteral("user_c"), 'A', size, 3 << 20, TransferState::Transferring));
        l.view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&l.view));
        const QModelIndex queued = l.model.index(l.model.rowOfId(QStringLiteral("up:ed2k:b1")), transfers::UBytes);
        QCOMPARE(hover(l.view, queued), QStringLiteral("%1 of %2").arg(fmt::exactBytes(0), fmt::exactBytes(size)));
        l.tracker.clearFinished();   // user_a's row goes: user_c's running row is under the pointer now
        l.plugin.emitUpload(up(QStringLiteral("c1"), QStringLiteral("user_c"), 'A', size, 4 << 20, TransferState::Transferring));
        QTRY_VERIFY2_WITH_TIMEOUT(!QToolTip::isVisible(), qPrintable(QToolTip::text()), 3000);   // taken away, not rewritten
    }

    // a text put into a tip that is up does not keep it up: it goes when it would have gone (about ten seconds after
    // it came), also while its cell changes ten times a second
    void tipKeepsItsTime()
    {
        TransferModel model(nullptr, true);
        MxListView view;
        view.setRowHeight(14);
        view.setModel(&model);
        view.resize(900, 300);
        const qint64 size = 698LL << 20;
        auto row = [&](qint64 done) {
            TransferInfo t = up(QStringLiteral("a1"), QStringLiteral("user_a"), 'A', size, done, TransferState::Transferring);
            t.isUpload = true;
            return t;
        };
        model.addTransfer(row(0));
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));
        QElapsedTimer since;
        since.start();
        const QString first = hover(view, model.index(0, transfers::UBytes));
        QVERIFY(!first.isEmpty());
        qint64 goneAt = -1, lastSeen = 0;
        QString lastText;
        for (int n = 1; since.elapsed() < 14000; ++n) {
            model.updateTransfer(row(qint64(n) << 16));
            QTest::qWait(100);
            if (QToolTip::isVisible()) {
                lastSeen = since.elapsed();
                lastText = QToolTip::text();
                QVERIFY2(goneAt < 0, "the tip came back");
            } else if (goneAt < 0) {
                goneAt = since.elapsed();
            }
        }
        QVERIFY2(lastText != first, qPrintable(lastText));   // it did follow
        QVERIFY2(goneAt > 8000 && goneAt < 12500, qPrintable(QStringLiteral("gone at %1 ms, last seen at %2").arg(goneAt).arg(lastSeen)));
    }

    // the pointer left the cell: Qt takes the tip away after a moment, and a change of the cell in that moment does
    // not bring it back
    void pointerLeftTheCell()
    {
        TransferModel model(nullptr, true);
        MxListView view;
        view.setRowHeight(14);
        view.setModel(&model);
        view.resize(900, 300);
        const qint64 size = 698LL << 20;
        auto row = [&](qint64 done) {
            TransferInfo t = up(QStringLiteral("a1"), QStringLiteral("user_a"), 'A', size, done, TransferState::Transferring);
            t.isUpload = true;
            return t;
        };
        model.addTransfer(row(0));
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));
        const QString first = hover(view, model.index(0, transfers::UBytes));
        QVERIFY(!first.isEmpty());
        QEvent leave(QEvent::Leave);
        QApplication::sendEvent(view.viewport(), &leave);
        for (int n = 1; n <= 30; ++n) {   // three seconds of changes
            model.updateTransfer(row(qint64(n) << 16));
            QTest::qWait(100);
            if (QToolTip::isVisible()) QCOMPARE(QToolTip::text(), first);   // going: not rewritten
        }
        QVERIFY(!QToolTip::isVisible());
    }

    // no tip is shown: a change costs the list no look at any cell's tip (thousands of rows that change every second)
    void noTipNoWork()
    {
        struct Counting : TransferModel {
            using TransferModel::TransferModel;
            mutable int tips = 0;
            QVariant data(const QModelIndex &i, int role) const override
            {
                if (role == Qt::ToolTipRole) ++tips;
                return TransferModel::data(i, role);
            }
        };
        Counting model(nullptr, true);
        MxListView view;
        view.setRowHeight(14);
        view.setModel(&model);
        view.resize(900, 300);
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));
        for (int i = 0; i < 3000; ++i) {
            TransferInfo t = up(QStringLiteral("r%1").arg(i), QStringLiteral("user_%1").arg(i), 'A', 9000000, 0, TransferState::Transferring);
            t.isUpload = true;
            model.addTransfer(t);
        }
        QCoreApplication::processEvents();
        model.tips = 0;
        for (int round = 0; round < 3; ++round)
            for (int i = 0; i < 3000; ++i) {
                TransferInfo t = up(QStringLiteral("r%1").arg(i), QStringLiteral("user_%1").arg(i), 'A', 9000000, 1000 * (round + 1), TransferState::Transferring);
                t.isUpload = true;
                model.updateTransfer(t);
            }
        QCoreApplication::processEvents();
        QCOMPARE(model.tips, 0);
        // with a tip up: only its own cell is asked, and only when its row changed
        const QModelIndex cell = model.index(5, transfers::UBytes);
        QVERIFY(!hover(view, cell).isEmpty());
        model.tips = 0;
        for (int i = 0; i < 3000; ++i) {
            if (i == 5) continue;
            TransferInfo t = up(QStringLiteral("r%1").arg(i), QStringLiteral("user_%1").arg(i), 'A', 9000000, 7000, TransferState::Transferring);
            t.isUpload = true;
            model.updateTransfer(t);
        }
        QCOMPARE(model.tips, 0);
        TransferInfo t = up(QStringLiteral("r5"), QStringLiteral("user_5"), 'A', 9000000, 7000, TransferState::Transferring);
        t.isUpload = true;
        model.updateTransfer(t);
        QVERIFY2(model.tips >= 1 && model.tips <= 2, qPrintable(QString::number(model.tips)));
        // (the cell is narrow here: its tip is the cut text and the model's tip under it)
        QVERIFY2(QToolTip::text().endsWith(QStringLiteral("%1 of %2").arg(fmt::exactBytes(7000), fmt::exactBytes(9000000))), qPrintable(QToolTip::text()));
    }

    // the Transfers page (a real core with a network that has a queue, the real window): a row that a new session took
    // over while its menu was open, or while it is selected, is acted on as the row it is now: Clear and Cancel stop
    // the session of now, Start Transfer asks for that one, Clear Complete leaves a row that waits again
    void pageActsOnTheRowAsItIsNow()
    {
        QTemporaryDir dir;
        auto *ed = new QueuePlugin(Net::ED2K, NetworkPlugin::CanSearch | NetworkPlugin::CanServe);   // the core's from here
        Core *core = createRealCore(dir.filePath(QStringLiteral("profile")), QList<NetworkPlugin *>{ed});
        Settings *s = core->settings();
        s->setValue(keys::enabledKey(Net::ED2K), true);
        s->setValue(QString(keys::connection::Upnp), false);
        s->setValue(QString(keys::connection::NatPmp), false);
        s->setValue(keys::transfers::IncomingDir, dir.filePath(QStringLiteral("incoming")));
        s->setValue(keys::transfers::IncompleteDir, dir.filePath(QStringLiteral("incomplete")));
        s->setValue(keys::transfers::AutoClearUploads, false);
        s->setValue(keys::transfers::ClearIncompleteUploads, false);
        Colors::instance()->attach(s);
        core->start();
        auto *mw = new MainWindow(core);
        mw->resize(1024, 689);
        mw->show();
        QVERIFY(QTest::qWaitForWindowExposed(mw));
        mw->showPage(QStringLiteral("transfers"));
        auto *l = mw->findChild<MxListView *>(QStringLiteral("uploadList"));
        QVERIFY(l && l->isVisible());
        const qint64 size = 698LL << 20, part = 9728000 + 20480;
        auto rowOf = [&](const QString &id) {
            for (int r = 0; r < l->model()->rowCount(); ++r)
                if (l->model()->index(r, 0).data(IdRole).toString() == id) return l->model()->index(r, 0);
            return QModelIndex();
        };
        auto status = [&](const QString &id) { return rowOf(id).siblingAtColumn(transfers::UStatus).data().toString(); };
        auto openMenu = [] {
            for (QWidget *w : QApplication::topLevelWidgets())
                if (auto *m = qobject_cast<QMenu *>(w); m && m->isVisible() && m->objectName() == QLatin1String("uploadMenu")) return m;
            return static_cast<QMenu *>(nullptr);
        };
        auto closeMenus = [] {
            for (QWidget *w : QApplication::topLevelWidgets())
                if (auto *m = qobject_cast<QMenu *>(w); m && m->isVisible()) m->close();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        };
        auto rightClick = [&](const QString &id) {
            closeMenus();
            const QModelIndex v = rowOf(id);
            l->scrollTo(v);
            const QPoint p = l->visualRect(v).center() + QPoint(20, 0);
            QTest::mousePress(l->viewport(), Qt::RightButton, Qt::NoModifier, p);
            QTest::mouseRelease(l->viewport(), Qt::RightButton, Qt::NoModifier, p);
            QContextMenuEvent ce(QContextMenuEvent::Mouse, p, l->viewport()->mapToGlobal(p));
            QApplication::sendEvent(l->viewport(), &ce);
            return openMenu();
        };
        auto entry = [](QMenu *m, const QString &text) {
            for (QAction *a : m->actions())
                if (QString(a->text()).remove(QLatin1Char('&')) == text) return a;
            return static_cast<QAction *>(nullptr);
        };
        const QString a = QStringLiteral("up:ed2k:a1"), b = QStringLiteral("up:ed2k:b1"), c = QStringLiteral("up:ed2k:c1");
        session(*ed, QStringLiteral("a1"), QStringLiteral("user_a"), 'A', size, part);
        session(*ed, QStringLiteral("b1"), QStringLiteral("user_b"), 'A', size, part);
        session(*ed, QStringLiteral("c1"), QStringLiteral("user_c"), 'A', size, part);
        QTRY_COMPARE(l->model()->rowCount(), 3);
        QCOMPARE(core->transfers()->uploads().size(), 3);

        // the menu of user_b's finished row is open while its next session begins: Clear takes the row and stops that
        QMenu *m = rightClick(b);
        QVERIFY(m);
        QVERIFY(entry(m, QStringLiteral("Cancel")) && !entry(m, QStringLiteral("Cancel"))->isEnabled());   // nothing ran then
        ed->emitUpload(up(QStringLiteral("b2"), QStringLiteral("user_b"), 'A', size, 0, TransferState::Queued));
        ed->emitUpload(up(QStringLiteral("b2"), QStringLiteral("user_b"), 'A', size, 1 << 20, TransferState::Transferring));
        QTRY_COMPARE(status(b), QStringLiteral("Uploading"));
        QCOMPARE(l->model()->rowCount(), 3);
        QVERIFY(openMenu() == m);   // the menu is still that row's
        entry(m, QStringLiteral("Clear"))->trigger();
        QCOMPARE(ed->cancelledUploads, QStringList{QStringLiteral("b2")});
        QTRY_COMPARE(l->model()->rowCount(), 2);
        QVERIFY(!rowOf(b).isValid());

        // the menu of user_c's row, waiting in its second session, is open while that one ends and a third runs: Cancel
        // stops the third
        ed->emitUpload(up(QStringLiteral("c2"), QStringLiteral("user_c"), 'A', size, 0, TransferState::Queued));
        QTRY_COMPARE(status(c), QStringLiteral("Queued (position 1 of 2)"));
        m = rightClick(c);
        QVERIFY(m);
        QVERIFY(entry(m, QStringLiteral("Cancel"))->isEnabled());
        QVERIFY(entry(m, QStringLiteral("Start Transfer"))->isEnabled());
        ed->emitUpload(up(QStringLiteral("c2"), QStringLiteral("user_c"), 'A', size, 500, TransferState::Transferring));
        ed->emitUploadFinished(QStringLiteral("c2"));
        ed->emitUpload(up(QStringLiteral("c3"), QStringLiteral("user_c"), 'A', size, 700, TransferState::Transferring));
        QTRY_COMPARE(status(c), QStringLiteral("Uploading"));
        entry(m, QStringLiteral("Cancel"))->trigger();
        QCOMPARE(ed->cancelledUploads, (QStringList{QStringLiteral("b2"), QStringLiteral("c3")}));
        QTRY_COMPARE(l->model()->rowCount(), 1);
        closeMenus();

        // user_a's row, selected: its next session waits. Clear Complete leaves it, Start Transfer asks for that
        // session, the Cancel button stops it
        l->selectionModel()->select(rowOf(a), QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
        ed->emitUpload(up(QStringLiteral("a2"), QStringLiteral("user_a"), 'A', size, 0, TransferState::Queued));
        QTRY_COMPARE(status(a), QStringLiteral("Queued (position 1 of 2)"));
        QCOMPARE(l->selectionModel()->selectedRows().size(), 1);
        QCOMPARE(l->selectionModel()->selectedRows().first().data(IdRole).toString(), a);
        auto *clearComplete = mw->findChild<QPushButton *>(QStringLiteral("ulClearComplete"));
        auto *clearIncomplete = mw->findChild<QPushButton *>(QStringLiteral("ulClearIncomplete"));
        auto *cancel = mw->findChild<QPushButton *>(QStringLiteral("ulCancel"));
        QVERIFY(clearComplete && clearIncomplete && cancel);
        clearComplete->click();
        clearIncomplete->click();
        QTest::qWait(50);
        QCOMPARE(l->model()->rowCount(), 1);
        QCOMPARE(core->transfers()->uploads().size(), 1);
        QCOMPARE(core->transfers()->uploads().first().done, part);
        m = rightClick(a);
        QVERIFY(m);
        entry(m, QStringLiteral("Start Transfer"))->trigger();
        QCOMPARE(ed->startedUploads, QStringList{QStringLiteral("a2")});
        closeMenus();
        QCOMPARE(l->selectionModel()->selectedRows().size(), 1);
        cancel->click();
        QCOMPARE(ed->cancelledUploads, (QStringList{QStringLiteral("b2"), QStringLiteral("c3"), QStringLiteral("a2")}));
        QTRY_COMPARE(l->model()->rowCount(), 0);

        closeMenus();
        delete mw;
        core->shutdown();
        delete core;
        Colors::instance()->attach(nullptr);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }

    // the demo's uploads: a row per user and file there too (it has no sessions of its own to join)
    void demoListIsOneRowPerUserAndFile()
    {
        QTemporaryDir dir;
        MockOptions o;
        std::unique_ptr<Core> core(createMockCoreWithOptions(dir.filePath(QStringLiteral("profile")), o));
        QVERIFY(core);
        const QList<TransferInfo> ups = core->transfers()->uploads();
        QVERIFY(ups.size() >= 3);
        QSet<QString> seen;
        for (const TransferInfo &t : ups) {
            QVERIFY(t.uploadUser.isEmpty());
            const QString key = QStringLiteral("%1|%2|%3|%4").arg(int(t.peer.net)).arg(t.peer.id, t.name).arg(t.size);
            QVERIFY2(!seen.contains(key), qPrintable(key));
            seen.insert(key);
        }
    }
};

int main(int argc, char **argv)
{
    preApplicationSetup();
    QApplication app(argc, argv);
    installClassicLook(&app);
    TstUprow t;
    return QTest::qExec(&t, argc, argv);
}

#include "tst_uprow.moc"

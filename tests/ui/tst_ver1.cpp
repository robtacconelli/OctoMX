// SPDX-License-Identifier: GPL-3.0-or-later
// [ver-1] Transfers: "Verify File" and "Restart Download..." in the context menu of a download: the
// entries and their enabled state per download state (with the tool tip that says why not), the
// notice with the outcome, the question of Restart (default "No"; No changes nothing; it names what
// is thrown away), multi-selection, and the script driver verbs. The demo core.
#include <QtCore/QFile>
#include <QtCore/QTemporaryDir>
#include <QtTest/QtTest>
#include <QtWidgets/QAbstractButton>
#include <QtWidgets/QApplication>
#include <QtWidgets/QMenu>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QToolTip>
#include <QtGui/QHelpEvent>

#include "uib_helpers.h"
#include "mock/mock_core.h"
#include "ui/kit/core_text.h"
#include "mx/trash.h"
#include "ui/kit/list_view.h"
#include "ui/pages/transfers_page.h"
#include "ui/script_driver.h"

using namespace mx;
using namespace mx::ui;

namespace {
QAction *action(QMenu *m, const QString &name)
{
    if (!m) return nullptr;
    for (QAction *a : m->actions())
        if (a->objectName() == name) return a;
    return nullptr;
}
} // namespace

class TstVer1 : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    uib::App m_app;
    QStringList m_asked;
    int m_answer = QMessageBox::No;

    MxListView *downloads() const { return m_app.mw->findChild<MxListView *>(QStringLiteral("downloadList")); }
    TransfersPage *page() const { return m_app.mw->findChild<TransfersPage *>(); }
    QModelIndex rowOf(const QString &namePart) const
    {
        MxListView *l = downloads();
        for (int i = 0; i < l->visibleRowCount(); ++i) {
            const QModelIndex v = l->visibleRow(i);
            if (!v.parent().isValid() && v.data().toString().contains(namePart)) return v;
        }
        return {};
    }
    QString idOf(const QString &namePart) const
    {
        for (const TransferInfo &t : m_app.core->transfers()->downloads())
            if (t.name.contains(namePart)) return t.id;
        return {};
    }
    TransferInfo info(const QString &namePart) const { return m_app.core->transfers()->transfer(idOf(namePart)); }
    QMenu *menuFor(const QStringList &names)
    {
        MxListView *l = downloads();
        l->clearSelection();
        QModelIndex first;
        for (const QString &n : names) {
            const QModelIndex v = rowOf(n);
            if (!v.isValid()) return nullptr;
            if (!first.isValid()) first = v;
            l->selectionModel()->select(v, QItemSelectionModel::Select | QItemSelectionModel::Rows);
        }
        emit l->contextMenuAt(first, l->viewport()->mapToGlobal(QPoint(30, 30)));
        return uib::openMenu();
    }
    void closeMenus(bool wait = true)
    {
        for (QWidget *w : QApplication::topLevelWidgets())
            if (auto *m = qobject_cast<QMenu *>(w); m && m->isVisible()) m->close();
        if (wait) QTest::qWait(10);
    }
    QString notice() const { return page()->statusFields().join(QLatin1Char('|')); }
    // [btfix10-618] (4) the tip the menu shows on each greyed entry (a help event on it, as the pointer resting there):
    // none, or a text; never an empty window. Change Destination... has none (no text gives its reason)
    void greyedTips(QMenu *m, const QString &row)
    {
        m->setActiveAction(nullptr);
        for (QAction *a : m->actions()) {
            if (a->isSeparator() || a->isEnabled() || a->menu()) continue;
            const QPoint at = m->actionGeometry(a).center();
            QToolTip::hideText();
            QTRY_VERIFY(!QToolTip::isVisible());   // (it hides after a moment)
            QHelpEvent he(QEvent::ToolTip, at, m->mapToGlobal(at));
            QApplication::sendEvent(m, &he);
            const QString shown = QToolTip::isVisible() ? QToolTip::text() : QString();
            qInfo("%s greyed: '%s' shows '%s'", qPrintable(row), qPrintable(a->text()), qPrintable(shown.left(60)));
            QVERIFY2(!QToolTip::isVisible() || !shown.trimmed().isEmpty(), qPrintable(a->text()));
            QString name = a->text();
            name.remove(QLatin1String("...")).remove(QLatin1Char('&'));
            QVERIFY2(shown.trimmed() != name.trimmed(), qPrintable(row + QStringLiteral(": ") + a->text()));   // only its own name
            if (a->objectName() == QLatin1String("actChangeDestination"))
                QVERIFY2(shown.isEmpty(), qPrintable(shown));
        }
        QToolTip::hideText();
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_dir.isValid());
        QVERIFY2(trash::redirected(), "MX_OS_ROOT must point into the build tree");
        m_app.start(m_dir.filePath(QStringLiteral("p")));
        m_app.mw->showPage(QStringLiteral("transfers"));
        QTest::qWait(30);
        TransfersPage::s_askHook = [this](const QString &title, const QString &text) {
            m_asked << title + QLatin1Char('|') + text;
            return m_answer;
        };
    }
    void cleanupTestCase()
    {
        TransfersPage::s_askHook = {};
        m_app.stop();
    }

    // the two entries, enabled per state, each with a tool tip
    void entriesPerState()
    {
        struct Want { const char *name; bool verify; };
        const Want wants[] = {
            {"Big Buck Bunny", true},           // finished, still in the list
            {"Best Of Velorine", true},         // running: it pauses for the check by itself
            {"Elephants Dream", true},          // paused
            {"Marigold", true},                 // stopped with an error
            {"Sintel", false},                  // queued, nothing received yet
            {"Moonlit Ferry", false},           // finding sources, nothing received yet
        };
        for (const Want &w : wants) {
            QMenu *m = menuFor({QString::fromLatin1(w.name)});
            QVERIFY2(m, w.name);
            QAction *v = action(m, QStringLiteral("actVerifyFile"));
            QAction *r = action(m, QStringLiteral("actRestartDownload"));
            QVERIFY(v && r);
            QCOMPARE(v->text(), QStringLiteral("Verify File"));
            QCOMPARE(r->text(), QStringLiteral("Restart Download..."));
            QCOMPARE(v->isEnabled(), w.verify);
            QVERIFY2(r->isEnabled(), w.name);   // offered for every download
            QVERIFY(!v->toolTip().isEmpty() && !r->toolTip().isEmpty());
            if (!w.verify) QVERIFY2(v->toolTip().contains(QStringLiteral("Nothing of it has been received yet")), qPrintable(v->toolTip()));
            else QVERIFY2(v->toolTip().contains(QStringLiteral("only damaged parts are downloaded again")), qPrintable(v->toolTip()));
            QVERIFY2(r->toolTip().contains(QStringLiteral("from the beginning")), qPrintable(r->toolTip()));
            closeMenus();
        }
    }

    // Verify File: the row says Verifying, then the answer is the page's notice and the row's text
    void verifyNotice()
    {
        QMenu *m = menuFor({QStringLiteral("Big Buck Bunny")});
        action(m, QStringLiteral("actVerifyFile"))->trigger();
        // [i2p-2] looked at before any event is handled: the demo's check lasts 300 ms (its timer), and the 10 ms wait of
        // closeMenus() took longer than that on a slow Mac (Intel, cocoa: "Verifying" was over when it was compared).
        // Opening the menu handles no event either
        QCOMPARE(info(QStringLiteral("Big Buck Bunny")).state, TransferState::Verifying);
        closeMenus(false);
        m = menuFor({QStringLiteral("Big Buck Bunny")});
        QVERIFY(!action(m, QStringLiteral("actVerifyFile"))->isEnabled());   // one check at a time
        QVERIFY(action(m, QStringLiteral("actVerifyFile"))->toolTip().contains(QStringLiteral("being verified now")));
        closeMenus();
        QTRY_VERIFY_WITH_TIMEOUT(notice().contains(QStringLiteral("Verified: 'Big Buck Bunny 1080p.mkv' is intact.")), 5000);
        QCOMPARE(info(QStringLiteral("Big Buck Bunny")).state, TransferState::Completed);
        QCOMPARE(info(QStringLiteral("Big Buck Bunny")).statusText, QStringLiteral("Complete, verified intact"));
    }

    // several selected downloads: every one that can be checked is checked, the answers together
    void multiSelection()
    {
        QTest::qWait(8200);   // the earlier notice is gone
        QMenu *m = menuFor({QStringLiteral("Marigold"), QStringLiteral("Sintel"), QStringLiteral("Best Of Velorine")});
        QAction *v = action(m, QStringLiteral("actVerifyFile"));
        QVERIFY(v && v->isEnabled());
        v->trigger();
        // [i2p-2] before any event is handled: see verifyNotice()
        QCOMPARE(info(QStringLiteral("Marigold")).state, TransferState::Verifying);
        QCOMPARE(info(QStringLiteral("Best Of Velorine")).state, TransferState::Verifying);
        QCOMPARE(info(QStringLiteral("Sintel")).state, TransferState::Queued);
        closeMenus();
        QTRY_VERIFY_WITH_TIMEOUT(notice().contains(QStringLiteral("'Velorine - Marigold.mp3'")) &&
                                     notice().contains(QStringLiteral("'Velorine - The Best Of Velorine")), 5000);
        QCOMPARE(info(QStringLiteral("Marigold")).state, TransferState::Error);
    }

    // Restart Download...: the question (default No) names what goes; No changes nothing
    void restartQuestionNo()
    {
        const TransferInfo before = info(QStringLiteral("Big Buck Bunny"));
        QVERIFY(QFile::exists(before.savePath));
        m_asked.clear();
        m_answer = QMessageBox::No;
        QMenu *m = menuFor({QStringLiteral("Big Buck Bunny")});
        action(m, QStringLiteral("actRestartDownload"))->trigger();
        closeMenus();
        QCOMPARE(m_asked.size(), 1);
        QVERIFY2(m_asked.first().contains(QStringLiteral("the finished file (")) && m_asked.first().contains(QStringLiteral(") is deleted permanently")),
                 qPrintable(m_asked.first()));   // [del-611]
        QVERIFY(m_asked.first().startsWith(QStringLiteral("Restart Download|Restart \"Big Buck Bunny 1080p.mkv\" from the beginning?")));
        const TransferInfo after = info(QStringLiteral("Big Buck Bunny"));
        QCOMPARE(after.state, before.state);
        QCOMPARE(after.done, before.done);
        QVERIFY(QFile::exists(before.savePath));
        // a partial one: the bytes received so far
        m_asked.clear();
        m = menuFor({QStringLiteral("Marigold")});
        action(m, QStringLiteral("actRestartDownload"))->trigger();
        closeMenus();
        QCOMPARE(m_asked.size(), 1);
        QVERIFY2(m_asked.first().contains(QStringLiteral("nothing was received yet")) || m_asked.first().contains(QStringLiteral("received so far")),
                 qPrintable(m_asked.first()));
        QCOMPARE(info(QStringLiteral("Marigold")).state, TransferState::Error);
    }

    // the real box: "No" is its default button
    void restartBoxDefaultsToNo()
    {
        TransfersPage::s_askHook = {};
        bool sawBox = false, defaultNo = false;
        QTimer::singleShot(200, this, [&] {
            for (QWidget *w : QApplication::topLevelWidgets()) {
                auto *box = qobject_cast<QMessageBox *>(w);
                if (!box || box->objectName() != QStringLiteral("restartQuestion")) continue;
                sawBox = true;
                defaultNo = box->defaultButton() == box->button(QMessageBox::No);
                QTest::keyClick(box, Qt::Key_Return);   // Enter = the default = No
            }
        });
        QMenu *m = menuFor({QStringLiteral("Big Buck Bunny")});
        action(m, QStringLiteral("actRestartDownload"))->trigger();
        closeMenus();
        QTRY_VERIFY(sawBox);
        QVERIFY(defaultNo);
        QCOMPARE(info(QStringLiteral("Big Buck Bunny")).state, TransferState::Completed);
        TransfersPage::s_askHook = [this](const QString &title, const QString &text) {
            m_asked << title + QLatin1Char('|') + text;
            return m_answer;
        };
    }

    // Yes: the finished file is deleted for good ([del-611]), the download starts again from zero
    void restartYes()
    {
        QTest::qWait(8200);
        const TransferInfo before = info(QStringLiteral("Big Buck Bunny"));
        m_answer = QMessageBox::Yes;
        QMenu *m = menuFor({QStringLiteral("Big Buck Bunny")});
        action(m, QStringLiteral("actRestartDownload"))->trigger();
        closeMenus();
        m_answer = QMessageBox::No;
        const TransferInfo after = info(QStringLiteral("Big Buck Bunny"));
        QCOMPARE(after.id, before.id);
        QCOMPARE(after.done, qint64(0));
        QVERIFY(after.state != TransferState::Completed && after.state != TransferState::Paused);
        QVERIFY(!QFile::exists(before.savePath));
        QTRY_VERIFY_WITH_TIMEOUT(notice().contains(QStringLiteral("'Big Buck Bunny 1080p.mkv' starts again from zero")), 3000);
    }

    // the script driver verbs: verify-file <name>, restart-download <name> yes|no
    void scriptVerbs()
    {
        QTest::qWait(8200);
        ScriptDriver drv(m_app.mw);
        drv.setLines({QStringLiteral("page transfers"), QStringLiteral("verify-file Elephants Dream"), QStringLiteral("wait 600"),
                      QStringLiteral("restart-download Marigold no"), QStringLiteral("verify-file Sintel")});
        QSignalSpy done(&drv, &ScriptDriver::finished);
        drv.start(10);
        QTRY_VERIFY_WITH_TIMEOUT(!done.isEmpty(), 10000);
        // the last line fails: nothing of Sintel can be checked
        QCOMPARE(drv.errors().size(), 1);
        QVERIFY2(drv.errors().first().contains(QStringLiteral("cannot be verified now")), qPrintable(drv.errors().first()));
        QVERIFY(notice().contains(QStringLiteral("Elephants Dream")));
        QCOMPARE(info(QStringLiteral("Marigold")).state, TransferState::Error);   // "no": nothing changed
        ScriptDriver drv2(m_app.mw);
        drv2.setLines({QStringLiteral("restart-download Marigold yes")});
        QSignalSpy done2(&drv2, &ScriptDriver::finished);
        drv2.start(10);
        QTRY_VERIFY_WITH_TIMEOUT(!done2.isEmpty(), 10000);
        QVERIFY(drv2.errors().isEmpty());
        QCOMPARE(info(QStringLiteral("Marigold")).done, qint64(0));
    }

    // [btfix10-618] a finished torrent kept as changed (a file of it was changed after it finished): (2a) its Status tip
    // says why under the status line; (2b) Verify File asks first (No: nothing; Yes: verified; the real box's default is
    // No); (3) Select Files... is greyed with the same reason; (4) a greyed entry without a reason has no empty tip
    void keptChangedRow()
    {
        QTest::qWait(8200);
        TransferInfo t;
        t.id = QStringLiteral("ver1-kept");
        t.name = QStringLiteral("Sample Coastal Paths");
        t.size = t.done = 3000000;
        t.state = TransferState::Completed;
        t.statusText = MX_TT("%1, but %2: Verify File repairs it").arg(transferStateTyped(TransferState::Completed)).arg(MX_TT("a file was changed"));
        t.keptChanged = MX_TT("A file of it was changed after it finished, so it is not shared. Verify File repairs it and overwrites the change: to keep the changed file, move it away first.");
        t.diagnosis = t.keptChanged;
        t.isBundle = true;
        t.hashes.btih = QByteArray(20, '\x5c');
        t.networks = {Net::BitTorrent};
        t.i2pMode = 0;        // [uifix-618] as the engine says it: a torrent whose I2P mode cannot be changed now
        t.i2pLocked = true;
        t.savePath = m_dir.filePath(QStringLiteral("Sample Coastal Paths"));
        for (int i = 0; i < 3; ++i) {
            BundleFile f;
            f.index = i;
            f.path = QStringLiteral("Part %1.mkv").arg(i + 1);
            f.size = 1000000;
            f.wanted = true;
            f.done = f.size;
            t.files << f;
        }
        mockInsertDownload(m_app.core, t);
        QTest::qWait(50);
        // (2a) the Status tip
        const QModelIndex row = rowOf(QStringLiteral("Sample Coastal Paths"));
        QVERIFY(row.isValid());
        bool statusTip = false;
        for (int c = 0; c < downloads()->model()->columnCount(); ++c) {
            const QString x = downloads()->model()->index(row.row(), c).data(Qt::ToolTipRole).toString();
            if (x.startsWith(QStringLiteral("Complete, but a file was changed")))
                statusTip = x.contains(QStringLiteral("so it is not shared. Verify File repairs it")) && x.indexOf(QStringLiteral("so it is not shared")) > x.indexOf(QLatin1Char('\n'));
        }
        QVERIFY2(statusTip, "the Status tip of the kept row does not say why under its status line");
        // (3) Select Files... greyed with the reason; (4) no greyed entry with an empty tip
        QMenu *m = menuFor({QStringLiteral("Sample Coastal Paths")});
        QVERIFY(m);
        QAction *files = nullptr;
        for (QAction *a : m->actions())
            if (a->text() == QStringLiteral("Select Files...")) files = a;
        QVERIFY(files);
        QVERIFY(!files->isEnabled());
        QVERIFY2(files->toolTip().simplified().contains(QStringLiteral("so it is not shared. Verify File repairs it")), qPrintable(files->toolTip()));
        greyedTips(m, QStringLiteral("kept"));
        // [uifix-618] the greyed Pause: a torrent that does not seed now, with its status; no I2P menu, also with I2P on
        const auto pauseTip = [](QMenu *menu) {
            QAction *p = action(menu, QStringLiteral("actPause"));
            return p && !p->isEnabled() ? p->toolTip().simplified() : QStringLiteral("(no greyed Pause)");
        };
        QCOMPARE(pauseTip(m), QStringLiteral("Nothing to pause: the torrent does not seed now (Complete, but a file was changed: Verify File repairs it)."));
        closeMenus();
        const bool i2pWas = m_app.core->settings()->b(keys::i2p::Enabled);
        m_app.core->settings()->setValue(keys::i2p::Enabled, true);
        m = menuFor({QStringLiteral("Sample Coastal Paths")});
        QVERIFY(!m->findChild<QMenu *>(QStringLiteral("i2pMenu")));
        closeMenus();
        m = menuFor({QStringLiteral("Elephants Dream")});
        QVERIFY(m->findChild<QMenu *>(QStringLiteral("i2pMenu")));
        closeMenus();
        m_app.core->settings()->setValue(keys::i2p::Enabled, i2pWas);
        // the seed held for its folder: the torrent's tip too; a finished eD2k file keeps the other one
        m = menuFor({QStringLiteral("Sample Mountain Rail Journey (2019)")});
        QCOMPARE(pauseTip(m), QStringLiteral("Nothing to pause: the torrent does not seed now (Waiting for its folder)."));
        closeMenus();
        TransferInfo e;
        e.id = QStringLiteral("ver1-ed2k");
        e.name = QStringLiteral("Sample Paper Boats.mp3");
        e.size = e.done = 1000000;
        e.state = TransferState::Completed;
        e.statusText = transferStateTyped(TransferState::Completed);
        e.hashes.ed2k = QByteArray(16, '\x3a');
        e.networks = {Net::ED2K};
        e.savePath = m_dir.filePath(e.name);
        mockInsertDownload(m_app.core, e);
        QTest::qWait(50);
        m = menuFor({QStringLiteral("Sample Paper Boats")});
        QVERIFY2(pauseTip(m).startsWith(QStringLiteral("Nothing to pause: a finished file of eD2k, Gnutella, OctoMX or Soulseek")), qPrintable(pauseTip(m)));
        closeMenus();
        m = menuFor({QStringLiteral("Sample Coastal Paths")});
        // (2b) Verify File asks; No does nothing
        m_asked.clear();
        m_answer = QMessageBox::No;
        QAction *v = action(m, QStringLiteral("actVerifyFile"));
        QVERIFY(v && v->isEnabled());
        v->trigger();
        closeMenus(false);
        QCOMPARE(m_asked.size(), 1);
        QCOMPARE(m_asked.first(), QStringLiteral("Verify File|Verify File will write this download's data over the change made to its file. "
                                                 "To keep the changed file, move it away first. Repair it now?"));
        QCOMPARE(m_app.core->transfers()->transfer(t.id).state, TransferState::Completed);
        // a row that is not kept is not asked about
        m_asked.clear();
        m = menuFor({QStringLiteral("Elephants Dream")});
        action(m, QStringLiteral("actVerifyFile"))->trigger();
        closeMenus(false);
        QVERIFY(m_asked.isEmpty());
        QTest::qWait(1500);
        // the real box: No is its default
        TransfersPage::s_askHook = {};
        bool sawBox = false, defaultNo = false;
        QTimer::singleShot(200, this, [&] {
            for (QWidget *w : QApplication::topLevelWidgets()) {
                auto *box = qobject_cast<QMessageBox *>(w);
                if (!box || box->objectName() != QStringLiteral("verifyKeptQuestion")) continue;
                sawBox = true;
                defaultNo = box->defaultButton() == box->button(QMessageBox::No);
                QTest::keyClick(box, Qt::Key_Return);
            }
        });
        m = menuFor({QStringLiteral("Sample Coastal Paths")});
        action(m, QStringLiteral("actVerifyFile"))->trigger();
        closeMenus();
        QTRY_VERIFY(sawBox);
        QVERIFY(defaultNo);
        QCOMPARE(m_app.core->transfers()->transfer(t.id).state, TransferState::Completed);
        TransfersPage::s_askHook = [this](const QString &title, const QString &text) {
            m_asked << title + QLatin1Char('|') + text;
            return m_answer;
        };
        // Yes: verified
        m_answer = QMessageBox::Yes;
        m = menuFor({QStringLiteral("Sample Coastal Paths")});
        action(m, QStringLiteral("actVerifyFile"))->trigger();
        m_answer = QMessageBox::No;
        QCOMPARE(m_app.core->transfers()->transfer(t.id).state, TransferState::Verifying);
        closeMenus();
    }

    // [btfix10-618] (4) rows of the demo in several states (the held ones wait for their folder): no greyed entry shows an
    // empty tip, nor only its own name
    void heldRowsNoEmptyTip()
    {
        for (const QString &n : {QStringLiteral("Sample Mountain Rail Journey (2019)"), QStringLiteral("Sample Harbour Lights - Episode 04"),
                                 QStringLiteral("Big Buck Bunny"), QStringLiteral("Sintel"), QStringLiteral("Marigold")}) {
            QMenu *m = menuFor({n});
            QVERIFY2(m, qPrintable(n));
            greyedTips(m, n);
            closeMenus();
        }
    }
};

QTEST_MAIN(TstVer1)
#include "tst_ver1.moc"

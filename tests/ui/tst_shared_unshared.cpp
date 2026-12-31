// SPDX-License-Identifier: GPL-3.0-or-later
// [unshared-617] issue 76 on the Shared Files page (frozen demo core): what the user stopped sharing stays as greyed rows
// (the demo shows a file and a folder); Un-share turns a row grey at once and Share Again brings it back at once, waiting
// for its hashes; the context menu offers exactly the right entries for shared, greyed and mixed selections; Show (all,
// only shared, only not shared) works, says itself in the status bar and is kept across a restart; the counts are of
// the shared files only; Del and the Delete entries never touch a greyed row; sorting by every column with greyed rows
// stays a strict weak order; the model of 2,000 greyed and 2,000 shared rows is built in a bounded time in each Show.
// [hashview-618] Show by the library's own pass: Only Hashed Files and Only Files Waiting To Be Hashed show exactly their
// files (no greyed row), the file being read says "Hashing", the list follows the hashing in place (no reset, the
// selection and the row at the top stay), the choice is kept across a restart; 50,000 files: the switch and the cost
// of each hashed file measured.
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QScopeGuard>
#include <QtTest/QSignalSpy>
#include <QtWidgets/QHeaderView>
#include <QtWidgets/QMenu>
#include <QtWidgets/QScrollBar>

#include "mock/mock_data.h"
#include "mx/settings_keys.h"
#include "uib_helpers.h"
#include "ui/dialogs/remove_dialogs.h"
#include "ui/kit/colors.h"
#include "ui/kit/list_view.h"
#include "ui/kit/selection_menu.h"
#include "ui/models/roles.h"
#include "ui/models/shared_model.h"
#include "ui/pages/shared_page.h"

using namespace mx;
using namespace mx::ui;

namespace {
QStringList texts(const QMenu *m)
{
    QStringList t;
    for (QAction *a : m->actions())
        t << (a->isSeparator() ? QStringLiteral("-") : a->text().remove(QLatin1Char('&')));
    return t;
}

QStringList targetsOf(const QAction *a)
{
    return a ? a->property(selmenu::kTargets).toStringList() : QStringList();
}
} // namespace

class TstSharedUnshared : public QObject {
    Q_OBJECT
private:
    QTemporaryDir m_dir;
    uib::App m_app;
    QString m_share;

    SharedPage *page() const { return qobject_cast<SharedPage *>(m_app.mw->page(QStringLiteral("shared"))); }
    QString profile() const { return m_dir.filePath(QStringLiteral("profile")); }
    QString file(const QString &name) const { return QDir::toNativeSeparators(m_share + QLatin1Char('/') + name); }

    static void touch(const QString &path, int bytes)
    {
        QDir().mkpath(QFileInfo(path).absolutePath());
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(QByteArray(bytes, 'x'));
    }
    // the view row of a source index, its folder expanded
    QModelIndex viewOf(const QModelIndex &src) const
    {
        SharedPage *p = page();
        if (src.parent().isValid())
            p->list()->expand(p->list()->mapFromSource(src.parent()));
        return p->list()->mapFromSource(src);
    }
    QMenu *menuOn(const QModelIndex &vi)
    {
        uib::closeMenus();
        page()->showContextMenu(vi, page()->list()->viewport()->mapToGlobal(QPoint(40, 8)));
        return uib::openMenu();
    }
    void selectOnly(const QList<QModelIndex> &srcRows)
    {
        MxListView *l = page()->list();
        l->clearSelection();
        for (const QModelIndex &s : srcRows)
            l->selectionModel()->select(viewOf(s), QItemSelectionModel::Select | QItemSelectionModel::Rows);
    }
    QAction *named(QMenu *m, const char *name) const { return m ? m->findChild<QAction *>(QString::fromLatin1(name)) : nullptr; }

    // [hashview-618] a library of n files, 20 to a folder below /lib, every waitEvery-th one waiting to be hashed (sorted by
    // path, as the library gives them)
    static SharedPage::Content library(int n, int waitEvery)
    {
        SharedPage::Content c;
        SharedFolder r;
        r.path = QStringLiteral("/lib");
        c.roots << r;
        for (int i = 0; i < n; ++i) {
            SharedFile f;
            f.name = QStringLiteral("Track %1.mp3").arg(i, 5, 10, QLatin1Char('0'));
            f.path = QStringLiteral("/lib/Artist %1/").arg(i / 20, 4, 10, QLatin1Char('0')) + f.name;
            f.size = 3000000 + i;
            f.bitrateKbps = 192;
            f.hashed = i % waitEvery != 0;
            c.files << f;
        }
        return c;
    }
    static QString artist(int i) { return QStringLiteral("/lib/Artist %1").arg(i, 4, 10, QLatin1Char('0')); }
    // the paths of the file rows of a model, in order; folders: the folder rows' keys
    static QStringList fileRows(const SharedFilesModel *m, QStringList *folders = nullptr)
    {
        QStringList l;
        for (int r = 0; r < m->rowCount(); ++r) {
            const QModelIndex f = m->index(r, 0);
            if (folders) *folders << m->folderKey(f);
            for (int k = 0; k < m->rowCount(f); ++k)
                l << m->index(k, 0, f).data(IdRole).toString();
        }
        return l;
    }
    static QStringList selectedIds(const MxListView *l)
    {
        QStringList ids;
        for (const QModelIndex &s : l->selectedSourceRows()) ids << s.data(IdRole).toString();
        return ids;
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_dir.isValid());
        m_share = QDir::cleanPath(m_dir.filePath(QStringLiteral("My Music")));
        touch(m_share + QStringLiteral("/keep.mp3"), 1000);
        touch(m_share + QStringLiteral("/grey.mp3"), 2000);
        touch(m_share + QStringLiteral("/other.mp3"), 3000);
        touch(m_share + QStringLiteral("/Sub/x.mp3"), 4000);
        m_app.start(profile());
        m_app.mw->showPage(QStringLiteral("shared"));
        QTest::qWait(50);
        QString err;
        QVERIFY(page()->scriptCommand(QStringLiteral("share-folder"), {QDir::toNativeSeparators(m_share)}, &err));
        QTRY_VERIFY(page()->model()->fileIndex(file(QStringLiteral("keep.mp3"))).isValid());
    }

    void cleanupTestCase()
    {
        DeleteFilesDialog::s_execHook = nullptr;
        SharedPage::s_messageHook = nullptr;
        m_app.stop();
    }

    // the demo shows the feature: a greyed file in its folder and a greyed folder, in the list's inactive colour, slanted,
    // with their tool tips; the file's size, no hash columns
    void demoShowsGreyedRows()
    {
        SharedPage *p = page();
        const QList<UnsharedPath> demo = mock::demoUnshared();
        QCOMPARE(demo.size(), 2);
        QCOMPARE(p->model()->unsharedCount(), 2);
        const QModelIndex f = p->model()->fileIndex(demo.at(0).path);
        const QModelIndex d = p->model()->folderIndex(shared::dirKey(demo.at(1).path));
        QVERIFY(f.isValid() && d.isValid());
        QVERIFY(p->model()->isUnsharedRow(f) && p->model()->isUnsharedRow(d));
        QVERIFY(!p->model()->fileAt(f));   // nothing that needs a shared file reaches it
        QCOMPARE(p->model()->folderKey(f), shared::dirKey(QFileInfo(demo.at(0).path).path()));   // in its folder
        QVERIFY(!p->model()->isUnsharedRow(f.parent()));   // a shared folder holding a greyed file is a normal folder row
        QCOMPARE(p->model()->rowCount(d), 0);
        for (const QModelIndex &i : {f, d}) {
            QCOMPARE(i.data(Qt::ForegroundRole).value<QColor>(), color(ckeys::ListInactive));
            QVERIFY(i.data(Qt::FontRole).value<QFont>().italic());
        }
        QVERIFY(f.data(Qt::ToolTipRole).toString().endsWith(QStringLiteral("Not shared: other users do not see this file")));
        QCOMPARE(d.data(Qt::ToolTipRole).toString(), QStringLiteral("Not shared: other users do not see this folder or anything in it"));
        QCOMPARE(f.data().toString(), QStringLiteral("Captain Lentil - Unfinished Basement Dub.mp3"));
        QVERIFY(!f.siblingAtColumn(shared::Size).data().toString().isEmpty());
        for (int c : {int(shared::Bitrate), int(shared::Time), int(shared::Freq), int(shared::Published)})
            QVERIFY(f.siblingAtColumn(c).data().toString().isEmpty());
        // the unhashed look (grey, upright) and the greyed look (grey, slanted) differ
        QVERIFY(!p->model()->index(0, 0).data(Qt::FontRole).isValid());
    }

    // Un-share File on a row: the row turns grey at once in its folder (never gone and back); the counts are of the shared
    // files only (the status bar, the folder's tool tip)
    void unshareTurnsGreyAtOnce()
    {
        SharedPage *p = page();
        const QString path = file(QStringLiteral("grey.mp3"));
        QModelIndex src = p->model()->fileIndex(path);
        QVERIFY(src.isValid() && !p->model()->isUnsharedRow(src));
        bool lost = false;
        QMetaObject::Connection c = connect(p->model(), &QAbstractItemModel::modelReset, this, [&] {
            lost = lost || !p->model()->fileIndex(path).isValid();
        });
        const QModelIndex vi = viewOf(src);
        p->list()->clearSelection();
        p->list()->selectRow(vi);
        QMenu *m = menuOn(vi);
        QAction *un = uib::menuAction(m, QStringLiteral("Un-share File"));
        QVERIFY(un);
        QVERIFY(!named(m, "actShareAgain"));
        un->trigger();
        uib::closeMenus();
        QTRY_VERIFY(p->model()->isUnsharedRow(p->model()->fileIndex(path)));
        QTest::qWait(400);
        disconnect(c);
        QVERIFY2(!lost, "the row disappeared before it came back greyed");
        src = p->model()->fileIndex(path);
        QCOMPARE(p->model()->folderKey(src), shared::dirKey(m_share));
        QCOMPARE(p->list()->selectedSourceRows().value(0), src);   // still selected
        // counts: shared only
        LibraryService *lib = m_app.core->library();
        QCOMPARE(p->model()->fileCount(), lib->fileCount());
        QCOMPARE(p->model()->totalBytes(), lib->totalBytes());
        QVERIFY(p->statusFields().value(0).startsWith(QString::number(lib->fileCount()) + QLatin1Char(' ')));
        const QString tip = p->model()->folderIndex(shared::dirKey(m_share)).data(Qt::ToolTipRole).toString();
        QVERIFY2(tip.startsWith(QStringLiteral("2 files,")), qPrintable(tip));   // keep.mp3 and other.mp3
    }

    // what the menu offers: a shared row, a greyed file, a greyed folder, mixed selections, the empty area
    void menuEntries()
    {
        SharedPage *p = page();
        const QString keep = file(QStringLiteral("keep.mp3")), grey = file(QStringLiteral("grey.mp3"));
        const QModelIndex sKeep = p->model()->fileIndex(keep), sGrey = p->model()->fileIndex(grey);
        const QModelIndex sFolder = p->model()->folderIndex(shared::dirKey(mock::demoUnshared().at(1).path));
        QVERIFY(sKeep.isValid() && sGrey.isValid() && sFolder.isValid());
        auto showOk = [&](QMenu *m) {
            QAction *show = named(m, "actShow");
            if (!show || !show->menu() || m->actions().constLast() != show) return false;
            // [hashview-618] two more after a line: by the library's own pass
            const QStringList want{QStringLiteral("All Files"), QStringLiteral("Only Shared Files"), QStringLiteral("Only Files Not Shared"),
                                   QStringLiteral("-"), QStringLiteral("Only Hashed Files"), QStringLiteral("Only Files Waiting To Be Hashed")};
            if (texts(show->menu()) != want) return false;
            int checked = 0;
            for (QAction *a : show->menu()->actions()) checked += a->isCheckable() && a->isChecked();
            const int at = p->show() + (p->show() >= int(SharedFilesModel::Show::Hashed) ? 1 : 0);   // (the line)
            return checked == 1 && show->menu()->actions().at(at)->isChecked();
        };
        // a shared file alone: as before, Show at the end, no Share Again
        selectOnly({sKeep});
        QMenu *m = menuOn(viewOf(sKeep));
        QVERIFY(m);
        QVERIFY(uib::menuAction(m, QStringLiteral("Un-share File")) && named(m, "actDeleteFile") && named(m, "actWhereShared"));
        QVERIFY(!named(m, "actShareAgain"));
        QVERIFY(showOk(m));
        // a greyed file alone: open it, share it again, Show; nothing that needs a hash, a network or deletes
        selectOnly({sGrey});
        m = menuOn(viewOf(sGrey));
        QVERIFY(m);
        QCOMPARE(texts(m), (QStringList{QStringLiteral("Open File"), QStringLiteral("Open Containing Folder"), QStringLiteral("-"),
                                        QStringLiteral("Share Again"), QStringLiteral("-"), QStringLiteral("Show")}));
        QCOMPARE(targetsOf(named(m, "actShareAgain")), QStringList{grey});
        QCOMPARE(m->defaultAction(), named(m, "actOpenFile"));
        QVERIFY(showOk(m));
        // a greyed folder alone
        selectOnly({sFolder});
        m = menuOn(viewOf(sFolder));
        QCOMPARE(texts(m), (QStringList{QStringLiteral("Open Folder"), QStringLiteral("-"), QStringLiteral("Share Again"),
                                        QStringLiteral("-"), QStringLiteral("Show")}));
        // mixed, clicked on the shared row: Un-share acts on the shared one, Share Again on the greyed one, Delete on the shared
        selectOnly({sKeep, sGrey});
        m = menuOn(viewOf(sKeep));
        QCOMPARE(targetsOf(uib::menuAction(m, QStringLiteral("Un-share File"))), QStringList{keep});
        QCOMPARE(targetsOf(named(m, "actShareAgain")), QStringList{grey});
        QCOMPARE(targetsOf(named(m, "actDeleteFile")), QStringList{keep});
        QCOMPARE(named(m, "actDeleteFile")->text(), QStringLiteral("Delete File..."));
        QVERIFY(!named(m, "actOpenFile")->isEnabled());   // one row at a time: two are selected
        // mixed, clicked on the greyed row: no Delete
        m = menuOn(viewOf(sGrey));
        QCOMPARE(texts(m), (QStringList{QStringLiteral("Open File"), QStringLiteral("Open Containing Folder"), QStringLiteral("-"),
                                        QStringLiteral("Un-share File"), QStringLiteral("Share Again"), QStringLiteral("-"), QStringLiteral("Show")}));
        QCOMPARE(targetsOf(uib::menuAction(m, QStringLiteral("Un-share File"))), QStringList{keep});
        QCOMPARE(targetsOf(named(m, "actShareAgain")), QStringList{grey});
        // two greyed rows and a shared folder: Share Again on both greyed ones
        const QModelIndex sRoot = p->model()->folderIndex(shared::dirKey(m_share));
        selectOnly({sGrey, sFolder, sRoot});
        m = menuOn(viewOf(sRoot));
        QCOMPARE(targetsOf(named(m, "actShareAgain")).size(), 2);
        QCOMPARE(targetsOf(named(m, "actDeleteFolder")), QStringList{shared::dirKey(m_share)});
        QCOMPARE(named(m, "actDeleteFolder")->text(), QStringLiteral("Delete Folder..."));
        // the empty area
        p->list()->clearSelection();
        m = menuOn(QModelIndex());
        QCOMPARE(texts(m), (QStringList{QStringLiteral("Share Folder..."), QStringLiteral("Refresh"), QStringLiteral("-"), QStringLiteral("Show")}));
        QVERIFY(showOk(m));
        uib::closeMenus();
    }

    // Show, three ways, from the menu; said in the status bar; the counts stay of the shared files
    void showThreeWays()
    {
        SharedPage *p = page();
        SharedFilesModel *mo = p->model();
        LibraryService *lib = m_app.core->library();
        const QString count = p->statusFields().value(0);
        // the rows after this one see every row, also when this one fails half way
        const auto all = qScopeGuard([this] { m_app.core->settings()->setValue(keys::ui::SharedShow, QStringLiteral("all")); });
        auto pick = [&](const char *name) {
            QMenu *m = menuOn(QModelIndex());
            QAction *a = named(m, "actShow") ? named(m, "actShow")->menu()->findChild<QAction *>(QString::fromLatin1(name)) : nullptr;
            if (!a) return false;
            a->trigger();
            uib::closeMenus();
            return true;
        };
        auto everyRow = [&](const std::function<bool(const QModelIndex &)> &ok) {
            for (int r = 0; r < mo->rowCount(); ++r) {
                const QModelIndex f = mo->index(r, 0);
                if (!ok(f)) return false;
                for (int k = 0; k < mo->rowCount(f); ++k)
                    if (!ok(mo->index(k, 0, f))) return false;
            }
            return true;
        };
        QVERIFY(pick("actShowUnshared"));
        QCOMPARE(m_app.core->settings()->s(keys::ui::SharedShow), QStringLiteral("unshared"));
        QCOMPARE(mo->show(), SharedFilesModel::Show::Unshared);
        QVERIFY(everyRow([&](const QModelIndex &i) {
            if (mo->isUnsharedRow(i)) return true;
            if (!mo->isFolderRow(i)) return false;   // a shared file
            for (int k = 0; k < mo->rowCount(i); ++k)
                if (!mo->isUnsharedRow(mo->index(k, 0, i))) return false;
            return mo->rowCount(i) > 0;   // a folder only for the greyed rows in it
        }));
        QVERIFY(mo->isUnsharedRow(mo->fileIndex(file(QStringLiteral("grey.mp3")))));
        QVERIFY(!mo->fileIndex(file(QStringLiteral("keep.mp3"))).isValid());
        QCOMPARE(p->statusFields().value(0), count);
        QCOMPARE(p->statusFields().constLast(), QStringLiteral("Only files that are not shared are shown"));
        QVERIFY(pick("actShowShared"));
        QCOMPARE(m_app.core->settings()->s(keys::ui::SharedShow), QStringLiteral("shared"));
        QVERIFY(everyRow([&](const QModelIndex &i) { return !mo->isUnsharedRow(i); }));
        QVERIFY(mo->fileIndex(file(QStringLiteral("keep.mp3"))).isValid());
        QVERIFY(!mo->fileIndex(file(QStringLiteral("grey.mp3"))).isValid());
        QCOMPARE(mo->fileCount(), lib->fileCount());
        QCOMPARE(p->statusFields().value(0), count);
        QCOMPARE(p->statusFields().constLast(), QStringLiteral("Only shared files are shown"));
        // kept across a restart
        m_app.stop();
        m_app.start(profile());
        m_app.mw->showPage(QStringLiteral("shared"));
        p = page();
        mo = p->model();
        QCOMPARE(mo->show(), SharedFilesModel::Show::Shared);
        QTRY_VERIFY(mo->fileIndex(file(QStringLiteral("keep.mp3"))).isValid());
        QVERIFY(!mo->fileIndex(file(QStringLiteral("grey.mp3"))).isValid());
        QVERIFY(pick("actShowAll"));
        QCOMPARE(m_app.core->settings()->s(keys::ui::SharedShow), QStringLiteral("all"));
        QVERIFY(mo->isUnsharedRow(mo->fileIndex(file(QStringLiteral("grey.mp3")))));
        QCOMPARE(p->statusFields().size(), 1);
        // the script verb
        QString err;
        QVERIFY(p->scriptCommand(QStringLiteral("shared-show"), {QStringLiteral("nonsense")}, &err));
        QVERIFY(!err.isEmpty());
        QCOMPARE(p->show(), int(SharedFilesModel::Show::All));
    }

    // nothing unshared and Show > Only Files Not Shared: an empty list that says why (a new profile, its demo rows shared again)
    void emptyNotSharedSaysSo()
    {
        uib::App a;
        QTemporaryDir d;
        a.start(d.filePath(QStringLiteral("p")));
        a.mw->showPage(QStringLiteral("shared"));
        auto *p = qobject_cast<SharedPage *>(a.mw->page(QStringLiteral("shared")));
        QStringList all;
        for (const UnsharedPath &u : a.core->library()->unsharedPaths()) all << u.path;
        QCOMPARE(all.size(), 2);
        a.core->library()->shareAgain(all);
        p->setShow(int(SharedFilesModel::Show::Unshared));
        QTRY_COMPARE(p->model()->rowCount(), 0);
        QCOMPARE(p->statusFields().constLast(), QStringLiteral("Only files that are not shared are shown, and there are none"));
        p->setShow(int(SharedFilesModel::Show::All));
        a.stop();
    }

    // Share Again: the row is a shared file waiting for its hashes at once (never gone and back), then a full row
    void shareAgainBringsBack()
    {
        SharedPage *p = page();
        const QString path = file(QStringLiteral("other.mp3"));
        QString err;
        QVERIFY(p->scriptCommand(QStringLiteral("unshare-file"), {path}, &err));
        QTRY_VERIFY(p->model()->isUnsharedRow(p->model()->fileIndex(path)));
        bool lost = false, waited = false;
        QMetaObject::Connection c = connect(p->model(), &QAbstractItemModel::modelReset, this, [&] {
            const QModelIndex i = p->model()->fileIndex(path);
            lost = lost || !i.isValid();
            if (const SharedFile *f = p->model()->fileAt(i))
                waited = waited || !f->hashed;
        });
        const QModelIndex src = p->model()->fileIndex(path);
        selectOnly({src});
        QMenu *m = menuOn(viewOf(src));
        QAction *again = named(m, "actShareAgain");
        QVERIFY(again);
        again->trigger();
        uib::closeMenus();
        QTRY_VERIFY(p->model()->fileAt(p->model()->fileIndex(path)));
        QTRY_VERIFY(p->model()->fileAt(p->model()->fileIndex(path))->hashed);
        disconnect(c);
        QVERIFY2(!lost, "the row disappeared before it came back");
        QVERIFY2(waited, "never shown as waiting for its hashes");
        QVERIFY(!p->model()->isUnsharedRow(p->model()->fileIndex(path)));
        QVERIFY(p->model()->fileIndex(path).siblingAtColumn(shared::Path).data(Qt::ForegroundRole).value<QColor>() != color(ckeys::ListInactive));
    }

    // sorting by every column, both ways, with greyed rows and greyed folders: the proxy's order is strict and weak (no
    // pair both less than the other, the rows in order by it)
    void sortingWithGreyedRows()
    {
        SharedPage *p = page();
        auto *proxy = qobject_cast<QSortFilterProxyModel *>(p->list()->model());
        QVERIFY(proxy);
        auto less = [](const QModelIndex &a, const QModelIndex &b) {   // as SharedProxy::lessThan
            const QVariant va = a.data(SortRole), vb = b.data(SortRole);
            if (va.typeId() == QMetaType::QString || vb.typeId() == QMetaType::QString)
                return va.toString() < vb.toString();
            return va.toLongLong() < vb.toLongLong();
        };
        auto check = [&](const QModelIndex &parent, int col, Qt::SortOrder order) {
            const int n = proxy->rowCount(parent);
            for (int i = 0; i < n; ++i) {
                const QModelIndex a = proxy->mapToSource(proxy->index(i, col, parent));
                if (less(a, a)) return false;
                for (int j = i + 1; j < n; ++j) {
                    const QModelIndex b = proxy->mapToSource(proxy->index(j, col, parent));
                    if (less(a, b) && less(b, a)) return false;
                    if (order == Qt::AscendingOrder ? less(b, a) : less(a, b)) return false;   // out of order
                }
            }
            return true;
        };
        for (const UnsharedPath &u : m_app.core->library()->unsharedPaths()) qInfo("unshared: %s", qPrintable(u.path));
        QVERIFY2(p->model()->unsharedCount() >= 3, qPrintable(QString::number(p->model()->unsharedCount())));
        for (int col = 0; col < shared::ColumnCount; ++col)
            for (Qt::SortOrder order : {Qt::AscendingOrder, Qt::DescendingOrder}) {
                proxy->sort(col, order);
                QVERIFY2(check(QModelIndex(), col, order), qPrintable(QString::number(col)));
                for (int r = 0; r < proxy->rowCount(); ++r)
                    QVERIFY2(check(proxy->index(r, 0), col, order), qPrintable(QString::number(col)));
            }
        proxy->sort(0, Qt::AscendingOrder);
    }

    // Del and Delete never touch a greyed row: Del on greyed rows does nothing, the greyed rows' menus have no Delete, a
    // selection of both deletes the shared one only, an explicit list with a greyed path ignores it, a shared folder's
    // Delete leaves the greyed files in it (and so the folder) on the disk
    void deleteNeverTouchesGreyedRows()
    {
        SharedPage *p = page();
        int asked = 0;
        DeleteFilesDialog::s_execHook = [&asked](DeleteFilesDialog *) {
            ++asked;
            return int(QDialog::Accepted);
        };
        QStringList problems;
        SharedPage::s_messageHook = [&problems](const QString &, const QString &t) { problems << t; };
        const QString grey = file(QStringLiteral("grey.mp3")), keep = file(QStringLiteral("keep.mp3"));
        QString err;
        QVERIFY(p->scriptCommand(QStringLiteral("unshare-folder"), {file(QStringLiteral("Sub"))}, &err));
        QTRY_VERIFY(p->model()->isUnsharedRow(p->model()->folderIndex(shared::dirKey(m_share + QStringLiteral("/Sub")))));
        const QModelIndex sGrey = p->model()->fileIndex(grey);
        const QModelIndex sSub = p->model()->folderIndex(shared::dirKey(m_share + QStringLiteral("/Sub")));
        QVERIFY(p->model()->isUnsharedRow(sGrey) && p->model()->isUnsharedRow(sSub));
        // Del (the key) on the greyed rows
        selectOnly({sGrey, sSub});
        p->list()->setFocus();
        QTest::keyClick(p->list(), Qt::Key_Delete);
        p->deleteSelected();
        QCOMPARE(asked, 0);
        QVERIFY(problems.isEmpty());
        QVERIFY(QFile::exists(grey) && QFile::exists(m_share + QStringLiteral("/Sub/x.mp3")));
        // an explicit list with greyed paths
        p->deleteSelected({grey, shared::dirKey(m_share + QStringLiteral("/Sub"))});
        QCOMPARE(asked, 0);
        QVERIFY(QFile::exists(grey));
        // the menus of greyed rows: no Delete
        for (const QModelIndex &s : {sGrey, sSub}) {
            selectOnly({s});
            QMenu *m = menuOn(viewOf(s));
            QVERIFY(m && !named(m, "actDeleteFile") && !named(m, "actDeleteFolder"));
            for (QAction *a : m->actions())
                QVERIFY2(!a->text().startsWith(QStringLiteral("Delete")), qPrintable(a->text()));
        }
        uib::closeMenus();
        // a selection of both, Del: only the shared file goes
        selectOnly({p->model()->fileIndex(keep), sGrey});
        QTest::keyClick(p->list(), Qt::Key_Delete);
        QTRY_COMPARE(asked, 1);
        QTRY_VERIFY(!QFile::exists(keep));
        QVERIFY(QFile::exists(grey));
        // the menu's Delete of a selection of both: the shared file only
        touch(m_share + QStringLiteral("/keep2.mp3"), 1500);
        QVERIFY(p->scriptCommand(QStringLiteral("rescan"), {}, &err));
        QTRY_VERIFY(p->model()->fileAt(p->model()->fileIndex(file(QStringLiteral("keep2.mp3")))));
        const QModelIndex sKeep2 = p->model()->fileIndex(file(QStringLiteral("keep2.mp3")));
        selectOnly({sKeep2, p->model()->fileIndex(grey)});
        QMenu *m = menuOn(viewOf(p->model()->fileIndex(file(QStringLiteral("keep2.mp3")))));
        QAction *del = named(m, "actDeleteFile");
        QVERIFY(del);
        QCOMPARE(targetsOf(del), QStringList{file(QStringLiteral("keep2.mp3"))});
        del->trigger();
        uib::closeMenus();
        QTRY_COMPARE(asked, 2);
        QTRY_VERIFY(!QFile::exists(m_share + QStringLiteral("/keep2.mp3")));
        QVERIFY(QFile::exists(grey));
        // the shared folder itself, Delete Folder...: its shared files go, the greyed file and folder stay (and so the folder)
        const QModelIndex sRoot = p->model()->folderIndex(shared::dirKey(m_share));
        selectOnly({sRoot});
        m = menuOn(viewOf(sRoot));
        del = named(m, "actDeleteFolder");
        QVERIFY(del);
        del->trigger();
        uib::closeMenus();
        QTRY_COMPARE(asked, 3);
        QTest::qWait(300);
        QVERIFY(QFile::exists(grey));
        QVERIFY(QFile::exists(m_share + QStringLiteral("/Sub/x.mp3")));
        DeleteFilesDialog::s_execHook = nullptr;
        SharedPage::s_messageHook = nullptr;
    }

    // [unshared-617] round 2: Delete needs a shared file the list shows: a folder row there only for its greyed rows (a
    // share root whose files are all unshared) has no Delete entry and Del does nothing (its share stays, and with it the
    // unshares below it); with Show > Only Files Not Shared nothing on the page deletes anything
    void deleteNeedsAShownSharedFile()
    {
        SharedPage *p = page();
        int asked = 0;
        DeleteFilesDialog::s_execHook = [&asked](DeleteFilesDialog *) {
            ++asked;
            return int(QDialog::Accepted);
        };
        int refused = 0;   // (a refusal of the plan: asked too, in a way)
        SharedPage::s_messageHook = [&refused](const QString &, const QString &) { ++refused; };
        const auto unhook = qScopeGuard([] {
            DeleteFilesDialog::s_execHook = nullptr;
            SharedPage::s_messageHook = nullptr;
        });
        const QString greyRoot = QDir::cleanPath(m_dir.filePath(QStringLiteral("Grey Root")));
        const QString g = QDir::toNativeSeparators(greyRoot + QStringLiteral("/g.mp3"));
        touch(greyRoot + QStringLiteral("/g.mp3"), 2500);
        QString err;
        QVERIFY(p->scriptCommand(QStringLiteral("share-folder"), {QDir::toNativeSeparators(greyRoot)}, &err));
        QTRY_VERIFY(p->model()->fileAt(p->model()->fileIndex(g)));
        QVERIFY(p->scriptCommand(QStringLiteral("unshare-file"), {g}, &err));
        QTRY_VERIFY(p->model()->isUnsharedRow(p->model()->fileIndex(g)));
        const QModelIndex sRoot = p->model()->folderIndex(shared::dirKey(greyRoot));
        QVERIFY(sRoot.isValid() && !p->model()->isUnsharedRow(sRoot));
        auto rootShared = [&] {
            for (const SharedFolder &f : m_app.core->library()->folders())
                if (QDir::cleanPath(QDir::fromNativeSeparators(f.path)) == greyRoot) return true;
            return false;
        };
        QVERIFY(rootShared());
        // the folder row alone, and with the greyed file
        for (const QList<QModelIndex> &sel : {QList<QModelIndex>{sRoot}, QList<QModelIndex>{sRoot, p->model()->fileIndex(g)}}) {
            selectOnly(sel);
            QMenu *m = menuOn(viewOf(sRoot));
            QVERIFY(m);
            QVERIFY2(!named(m, "actDeleteFolder") && !named(m, "actDeleteFile"), "a Delete on a folder that shows no shared file");
            QVERIFY(uib::menuAction(m, QStringLiteral("Un-share Folder")));   // (the rest of its menu as before)
            uib::closeMenus();
            p->list()->setFocus();
            QTest::keyClick(p->list(), Qt::Key_Delete);
            p->deleteSelected();
        }
        p->deleteSelected({shared::dirKey(greyRoot)});
        QTest::qWait(200);
        QCOMPARE(asked + refused, 0);
        QVERIFY(rootShared());
        QVERIFY(QFile::exists(greyRoot + QStringLiteral("/g.mp3")));
        QVERIFY(p->model()->isUnsharedRow(p->model()->fileIndex(g)));
        // Show > Only Files Not Shared: a folder of shared files (shown there for its greyed rows) has no Delete either
        p->setShow(int(SharedFilesModel::Show::Unshared));
        const auto showAll = qScopeGuard([p] { p->setShow(int(SharedFilesModel::Show::All)); });
        const QString demoDir = QFileInfo(mock::demoUnshared().at(0).path).path();   // shared files and the demo's greyed file
        const QModelIndex sShare = p->model()->folderIndex(shared::dirKey(demoDir));
        QVERIFY(sShare.isValid());
        QVERIFY(!p->model()->filesInFolder(shared::dirKey(demoDir)).isEmpty());   // (it has shared files, not shown here)
        selectOnly({sShare});
        QMenu *m = menuOn(viewOf(sShare));
        QVERIFY(m && !named(m, "actDeleteFolder") && !named(m, "actDeleteFile"));
        uib::closeMenus();
        QTest::keyClick(p->list(), Qt::Key_Delete);
        p->deleteSelected();
        p->deleteSelected({shared::dirKey(demoDir), mock::demoUnshared().at(0).path});
        QTest::qWait(200);
        QCOMPARE(asked + refused, 0);
    }

    // [unshared-617] round 3: the other side of that rule: a folder row that holds no greyed row deletes as before, also
    // when it shows no shared file: an empty share (its share goes, and the empty folder), and a share whose files the
    // text filter hides (asked as before: what the list does not show stays)
    void emptyOrFilteredRootDeletesAsBefore()
    {
        SharedPage *p = page();
        int asked = 0;
        int answer = int(QDialog::Accepted);
        DeleteFilesDialog::s_execHook = [&asked, &answer](DeleteFilesDialog *) {
            ++asked;
            return answer;
        };
        int refused = 0;
        SharedPage::s_messageHook = [&refused](const QString &, const QString &) { ++refused; };
        const auto unhook = qScopeGuard([] {
            DeleteFilesDialog::s_execHook = nullptr;
            SharedPage::s_messageHook = nullptr;
        });
        auto shared = [this](const QString &root) {
            for (const SharedFolder &f : m_app.core->library()->folders())
                if (QDir::cleanPath(QDir::fromNativeSeparators(f.path)) == root) return true;
            return false;
        };
        QString err;
        // an empty share
        const QString empty = QDir::cleanPath(m_dir.filePath(QStringLiteral("Empty Root")));
        QVERIFY(QDir().mkpath(empty));
        QVERIFY(p->scriptCommand(QStringLiteral("share-folder"), {QDir::toNativeSeparators(empty)}, &err));
        QTRY_VERIFY(p->model()->folderIndex(shared::dirKey(empty)).isValid());
        const QModelIndex sEmpty = p->model()->folderIndex(shared::dirKey(empty));
        QVERIFY(p->deleteRule().allows(shared::dirKey(empty)));
        selectOnly({sEmpty});
        QMenu *m = menuOn(viewOf(sEmpty));
        QAction *del = named(m, "actDeleteFolder");
        QVERIFY2(del, "an empty share lost its Delete Folder...");
        del->trigger();
        uib::closeMenus();
        QTRY_COMPARE(asked, 1);
        QTRY_VERIFY(!shared(empty));   // its share went (as before)
        // a share whose files the text filter hides
        const QString hidden = QDir::cleanPath(m_dir.filePath(QStringLiteral("Hidden Root")));
        touch(hidden + QStringLiteral("/h.mp3"), 1200);
        QVERIFY(p->scriptCommand(QStringLiteral("share-folder"), {QDir::toNativeSeparators(hidden)}, &err));
        QTRY_VERIFY(p->model()->fileAt(p->model()->fileIndex(QDir::toNativeSeparators(hidden + QStringLiteral("/h.mp3")))));
        p->list()->setFilterText(QStringLiteral("nothing-is-called-so"));
        QTRY_VERIFY(!p->list()->filterPending());
        const auto noFilter = qScopeGuard([p] { p->list()->setFilterText(QString()); });
        QVERIFY(p->shownSharedFiles(shared::dirKey(hidden)).isEmpty());
        QVERIFY(p->deleteRule().allows(shared::dirKey(hidden)));
        answer = int(QDialog::Rejected);
        p->deleteSelected({shared::dirKey(hidden)});
        QTRY_COMPARE(asked, 2);   // asked, as before
        QCOMPARE(refused, 0);
        QVERIFY(shared(hidden) && QFile::exists(hidden + QStringLiteral("/h.mp3")));
    }

    // [unshared-617] round 3: the menu of a Select All of 3,000 folders opens in a bounded time (the rule of Delete is made
    // in one pass, not a walk of every folder row for each selected folder)
    void selectAllMenuOfManyFoldersStaysFast()
    {
        QTemporaryDir d;
        const QString root = QDir::cleanPath(d.filePath(QStringLiteral("Many")));
        for (int i = 0; i < 3000; ++i)
            touch(root + QStringLiteral("/Folder %1/t.mp3").arg(i), 100 + i % 50);
        uib::App a;
        a.start(d.filePath(QStringLiteral("p")));
        a.mw->showPage(QStringLiteral("shared"));
        auto *p = qobject_cast<SharedPage *>(a.mw->page(QStringLiteral("shared")));
        // (the demo core's answers for the Published column walk every file for each folder drawn: its cost, not the page's)
        p->list()->header()->hideSection(shared::Published);
        QString err;
        QVERIFY(p->scriptCommand(QStringLiteral("share-folder"), {QDir::toNativeSeparators(root)}, &err));
        QTRY_VERIFY_WITH_TIMEOUT(p->model()->folderCount() > 3000, 60000);
        QTRY_VERIFY_WITH_TIMEOUT(p->model()->fileIndex(QDir::toNativeSeparators(root + QStringLiteral("/Folder 2999/t.mp3"))).isValid(), 60000);
        QTest::qWait(1500);   // (the page's reloads after the share have run)
        p->list()->selectAll();
        const QModelIndex first = p->list()->mapFromSource(p->model()->folderIndex(shared::dirKey(root + QStringLiteral("/Folder 0"))));
        QVERIFY(first.isValid());
        uib::closeMenus();
        QElapsedTimer t;
        t.start();
        p->showContextMenu(first, p->list()->viewport()->mapToGlobal(QPoint(40, 8)));
        const qint64 ms = t.elapsed();
        QMenu *m = uib::openMenu();
        QVERIFY(m);
        const int folders = p->model()->folderCount();
        qInfo("menu of a Select All of %d folders: %lld ms", folders, ms);
        QVERIFY(targetsOf(named(m, "actDeleteFolder")).size() >= 3000);
        uib::closeMenus();
        QVERIFY2(ms < 150, qPrintable(QString::number(ms)));   // (7 ms here; one walk of the folder rows per folder: 375 ms)
        a.stop();
    }

    // [hashview-618] Only Hashed Files / Only Files Waiting To Be Hashed: exactly their files, each in its folder, a folder row
    // only where such a file is; no greyed row (its record has no hashes); the counts are of every shared file
    void hashedAndWaitingShowExactlyTheirFiles()
    {
        SharedPage::Content c = library(200, 7);
        for (int i = 0; i < 3; ++i) {   // a folder whose files all wait
            SharedFile f;
            f.name = QStringLiteral("New %1.mp3").arg(i);
            f.path = QStringLiteral("/lib/Zz New/") + f.name;
            f.size = 10 + i;
            c.files << f;
        }
        UnsharedPath g;
        g.path = artist(1) + QStringLiteral("/Greyed.mp3");
        g.size = 5;
        UnsharedPath gf;
        gf.path = QStringLiteral("/lib/Greyed Folder");
        gf.folder = true;
        c.unshared << g << gf;
        int hashed = 0;
        for (const SharedFile &f : std::as_const(c.files)) hashed += f.hashed;
        SharedFilesModel m;
        for (SharedFilesModel::Show s : {SharedFilesModel::Show::Hashed, SharedFilesModel::Show::Waiting}) {
            m.setContent(c.roots, c.files, c.unshared, s);
            QStringList want;
            for (const SharedFile &f : std::as_const(c.files))
                if (f.hashed == (s == SharedFilesModel::Show::Hashed)) want << f.path;
            QStringList folders;
            QStringList got = fileRows(&m, &folders);
            std::sort(want.begin(), want.end());
            std::sort(got.begin(), got.end());
            QCOMPARE(got, want);
            for (int r = 0; r < m.rowCount(); ++r) {
                const QModelIndex f = m.index(r, 0);
                QVERIFY(!m.isUnsharedRow(f));
                QVERIFY(m.rowCount(f) > 0);
                for (int k = 0; k < m.rowCount(f); ++k) {
                    QVERIFY(!m.isUnsharedRow(m.index(k, 0, f)));
                    QCOMPARE(m.fileAt(m.index(k, 0, f))->hashed, s == SharedFilesModel::Show::Hashed);
                }
            }
            QVERIFY(!folders.contains(QStringLiteral("/lib")));   // the root holds no file of its own
            QCOMPARE(folders.contains(QStringLiteral("/lib/Zz New")), s == SharedFilesModel::Show::Waiting);
            QVERIFY(!m.fileIndex(g.path).isValid());
            QVERIFY(!m.folderIndex(gf.path).isValid());
            QCOMPARE(m.fileCount(), int(c.files.size()));
            QCOMPARE(m.hashedCount(), hashed);
            QCOMPARE(m.unsharedCount(), 2);
            // a folder row's tool tip: all its shared files (20), whatever is shown
            QVERIFY(m.folderIndex(artist(2)).data(Qt::ToolTipRole).toString().startsWith(QStringLiteral("20 file")));
            QCOMPARE(m.show(), s);
            QCOMPARE(SharedFilesModel::showFromId(SharedFilesModel::showId(s)), s);
        }
    }

    // [hashview-618] Show > Only Files Waiting To Be Hashed follows the hashing in place: a file whose hashing ended leaves
    // (its folder row with its last such file), no reset, the selection and the row at the top of the view stay; under
    // Only Hashed Files it comes in at its place (with a new folder row); anything else is rebuilt as before
    void waitingFollowsHashingInPlace()
    {
        SharedPage *p = page();
        SharedFilesModel *mo = p->model();
        MxListView *l = p->list();
        SharedPage::Content c = library(2000, 3);
        SharedPage::s_contentHook = [&c] { return c; };
        const auto restore = qScopeGuard([p] {
            SharedPage::s_contentHook = nullptr;
            p->setShow(int(SharedFilesModel::Show::All));
            p->reload();
        });
        p->setShow(int(SharedFilesModel::Show::Waiting));
        QCOMPARE(fileRows(mo).size(), 667);
        l->expandAll();
        // a row far down selected and scrolled to the top of the view
        const QString keep = c.files.at(1503).path;
        const QModelIndex vKeep = l->mapFromSource(mo->fileIndex(keep));
        QVERIFY(vKeep.isValid());
        l->selectionModel()->setCurrentIndex(vKeep, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
        l->scrollTo(vKeep, QAbstractItemView::PositionAtTop);
        QCoreApplication::processEvents();
        const QString topId = l->indexAt(QPoint(1, 1)).data(IdRole).toString();
        QVERIFY(!topId.isEmpty());
        const int scroll = l->verticalScrollBar()->value();
        QVERIFY(scroll > 0);
        QSignalSpy reset(mo, &QAbstractItemModel::modelReset), removed(mo, &QAbstractItemModel::rowsRemoved),
            inserted(mo, &QAbstractItemModel::rowsInserted);
        auto keptPlace = [&] {
            QCoreApplication::processEvents();
            return selectedIds(l) == QStringList{keep} && l->currentIndex().data(IdRole).toString() == keep
                && l->indexAt(QPoint(1, 1)).data(IdRole).toString() == topId;
        };
        // a waiting file above the view is hashed
        c.files[30].hashed = true;
        p->refresh();
        QVERIFY(p->lastRefreshInPlace());
        QCOMPARE(reset.count(), 0);
        QCOMPARE(removed.count(), 1);
        QVERIFY(!mo->fileIndex(c.files.at(30).path).isValid());
        QVERIFY(keptPlace());
        // the last waiting files of a folder: its row goes too
        for (int i = 100; i < 120; ++i) c.files[i].hashed = true;
        p->refresh();
        QVERIFY(p->lastRefreshInPlace());
        QVERIFY(!mo->folderIndex(artist(5)).isValid());
        QVERIFY(mo->folderIndex(artist(6)).isValid());
        QCOMPARE(reset.count(), 0);
        QVERIFY(keptPlace());
        QCOMPARE(fileRows(mo).size(), 667 - 1 - 6);
        // a file the library reads again (it changed): back in its place, in its folder
        c.files[105].hashed = false;
        p->refresh();
        QVERIFY(p->lastRefreshInPlace());
        QVERIFY(mo->folderIndex(artist(5)).isValid());
        QCOMPARE(mo->rowCount(mo->folderIndex(artist(5))), 1);
        QCOMPARE(reset.count(), 0);
        QVERIFY(inserted.count() >= 1);
        QVERIFY(keptPlace());
        // the other Shows: nothing moves, the row is redrawn
        p->setShow(int(SharedFilesModel::Show::All));
        reset.clear();
        removed.clear();
        inserted.clear();
        QSignalSpy changed(mo, &QAbstractItemModel::dataChanged);
        c.files[3].hashed = true;
        p->refresh();
        QVERIFY(p->lastRefreshInPlace());
        QCOMPARE(reset.count() + removed.count() + inserted.count(), 0);
        QVERIFY(changed.count() >= 1);
        QVERIFY(mo->fileAt(mo->fileIndex(c.files.at(3).path))->hashed);
        // Only Hashed Files: a file hashed comes in at its place among the names
        p->setShow(int(SharedFilesModel::Show::Hashed));
        reset.clear();
        inserted.clear();
        c.files[6].hashed = true;
        p->refresh();
        QVERIFY(p->lastRefreshInPlace());
        QCOMPARE(reset.count(), 0);
        QCOMPARE(inserted.count(), 1);
        const QModelIndex six = mo->fileIndex(c.files.at(6).path);
        QVERIFY(six.isValid());
        QCOMPARE(six.siblingAtRow(six.row() - 1).data(IdRole).toString(), c.files.at(5).path);
        QCOMPARE(six.siblingAtRow(six.row() + 1).data(IdRole).toString(), c.files.at(7).path);
        // a folder whose files all wait has no row there; its first hashed file brings it, in the order of the folders
        for (int i = 140; i < 160; ++i) c.files[i].hashed = false;
        p->reload();
        QVERIFY(!mo->folderIndex(artist(7)).isValid());
        inserted.clear();
        c.files[150].hashed = true;
        p->refresh();
        QVERIFY(p->lastRefreshInPlace());
        const QModelIndex seven = mo->folderIndex(artist(7));
        QVERIFY(seven.isValid());
        QCOMPARE(mo->rowCount(seven), 1);
        QCOMPARE(mo->index(seven.row() - 1, 0).data(IdRole).toString(), artist(6));
        QCOMPARE(mo->index(seven.row() + 1, 0).data(IdRole).toString(), artist(8));
        QCOMPARE(mo->fileIndex(c.files.at(150).path).parent(), seven);
        QCOMPARE(mo->fileIndex(c.files.at(170).path).parent(), mo->folderIndex(artist(8)));   // (the rows below it: their folder)
        // anything else than new records: rebuilt as before
        SharedFile extra;
        extra.name = QStringLiteral("Extra.mp3");
        extra.path = artist(1) + QStringLiteral("/Extra.mp3");
        c.files << extra;
        p->refresh();
        QVERIFY(!p->lastRefreshInPlace());
    }

    // [hashview-618] the file the library reads now says "Hashing" in its Published cell (by its path, or by its name as the
    // real library gives it; a name two waiting files have marks none); when its hashing ends nothing says it
    void fileBeingHashedSaysHashing()
    {
        SharedPage *p = page();
        SharedFilesModel *mo = p->model();
        LibraryService *lib = m_app.core->library();
        SharedPage::Content c = library(100, 4);
        c.files[16].name = c.files.at(12).name;   // two waiting files of one name
        SharedPage::s_contentHook = [&c] { return c; };
        const auto restore = qScopeGuard([p, lib] {
            emit lib->scanProgress(lib->fileCount(), lib->fileCount(), QString());
            SharedPage::s_contentHook = nullptr;
            p->setShow(int(SharedFilesModel::Show::All));
            p->reload();
        });
        p->setShow(int(SharedFilesModel::Show::Waiting));
        auto published = [&](int i) { return mo->fileIndex(c.files.at(i).path).siblingAtColumn(shared::Published).data().toString(); };
        auto marked = [&] {
            QStringList m;
            for (const QString &path : fileRows(mo))
                if (mo->isHashingNow(mo->fileIndex(path))) m << path;
            return m;
        };
        emit lib->scanProgress(25, 100, c.files.at(4).path);
        QCOMPARE(published(4), QStringLiteral("Hashing"));
        QCOMPARE(marked(), QStringList{c.files.at(4).path});
        QVERIFY(published(8) != QStringLiteral("Hashing"));
        QVERIFY(p->statusFields().contains(QStringLiteral("Hashing 26 of 100: Track 00004.mp3")));
        emit lib->scanProgress(26, 100, c.files.at(8).name);   // the real library: the name
        QCOMPARE(marked(), QStringList{c.files.at(8).path});
        QVERIFY(published(4) != QStringLiteral("Hashing"));
        emit lib->scanProgress(27, 100, c.files.at(12).name);   // two of that name
        QCOMPARE(marked(), QStringList());
        emit lib->scanProgress(27, 100, c.files.at(8).name);
        c.files[8].hashed = true;   // its hashing ended
        p->refresh();
        QVERIFY(!mo->fileIndex(c.files.at(8).path).isValid());
        QCOMPARE(marked(), QStringList());
        // in Show > All Files the hashed file is a full row, nothing says Hashing
        p->setShow(int(SharedFilesModel::Show::All));
        QVERIFY(published(8) != QStringLiteral("Hashing"));
        emit lib->scanProgress(27, 100, c.files.at(4).path);
        QCOMPARE(published(4), QStringLiteral("Hashing"));
        emit lib->scanProgress(100, 100, QString());
        QVERIFY(published(4) != QStringLiteral("Hashing"));
    }

    // [hashview-618] the two entries from the menu: their files, said in the status bar, kept across a restart, the verb
    void hashShowsFromTheMenuAndKept()
    {
        SharedPage *p = page();
        SharedFilesModel *mo = p->model();
        const auto all = qScopeGuard([this] { m_app.core->settings()->setValue(keys::ui::SharedShow, QStringLiteral("all")); });
        auto pick = [&](const char *name) {
            QMenu *m = menuOn(QModelIndex());
            QAction *a = named(m, "actShow") ? named(m, "actShow")->menu()->findChild<QAction *>(QString::fromLatin1(name)) : nullptr;
            if (!a) return false;
            a->trigger();
            uib::closeMenus();
            return true;
        };
        // the frozen demo has hashed everything
        QVERIFY(pick("actShowWaiting"));
        QCOMPARE(m_app.core->settings()->s(keys::ui::SharedShow), QStringLiteral("waiting"));
        QCOMPARE(mo->show(), SharedFilesModel::Show::Waiting);
        QCOMPARE(mo->rowCount(), 0);
        QCOMPARE(p->statusFields().constLast(), QStringLiteral("Only files waiting to be hashed are shown, and there are none"));
        QVERIFY(pick("actShowHashed"));
        QCOMPARE(m_app.core->settings()->s(keys::ui::SharedShow), QStringLiteral("hashed"));
        QCOMPARE(fileRows(mo).size(), m_app.core->library()->fileCount());
        const QString one = m_app.core->library()->files().constFirst().path;
        QVERIFY(mo->fileIndex(one).isValid());
        for (const UnsharedPath &u : m_app.core->library()->unsharedPaths())
            QVERIFY(!mo->fileIndex(u.path).isValid() && !mo->folderIndex(u.path).isValid());
        QCOMPARE(p->statusFields().constLast(), QStringLiteral("Only hashed files are shown"));
        // kept across a restart
        m_app.stop();
        m_app.start(profile());
        m_app.mw->showPage(QStringLiteral("shared"));
        p = page();
        mo = p->model();
        QCOMPARE(mo->show(), SharedFilesModel::Show::Hashed);
        QTRY_VERIFY(mo->fileIndex(one).isValid());
        QCOMPARE(p->statusFields().constLast(), QStringLiteral("Only hashed files are shown"));
        QString err;
        QVERIFY(p->scriptCommand(QStringLiteral("shared-show"), {QStringLiteral("waiting")}, &err));
        QVERIFY(err.isEmpty());
        QCOMPARE(p->show(), int(SharedFilesModel::Show::Waiting));
        QVERIFY(pick("actShowAll"));
        QCOMPARE(p->show(), int(SharedFilesModel::Show::All));
    }

    // [hashview-618] with the demo's hasher (not frozen): new files wait in Only Files Waiting To Be Hashed, and leave one by
    // one as they are hashed: no reset, the selected file stays selected while it waits; at the end the list is empty
    void waitingListFollowsTheHasher()
    {
        QTemporaryDir d;
        const QString root = QDir::cleanPath(d.filePath(QStringLiteral("Fresh")));
        QStringList fresh;
        for (int i = 0; i < 24; ++i) {
            const QString f = root + QStringLiteral("/Sub %1/f %2.mp3").arg(i / 8).arg(i % 8, 2, 10, QLatin1Char('0'));
            touch(f, 500 + i);
            fresh << QDir::toNativeSeparators(f);
        }
        uib::App a;
        a.start(d.filePath(QStringLiteral("p")), false);
        Settings *st = a.core->settings();
        st->setValue(keys::library::HashPaused, true);   // they wait until the row lets the hasher go
        st->setValue(keys::ui::SharedShow, QStringLiteral("waiting"));
        a.mw->showPage(QStringLiteral("shared"));
        auto *p = qobject_cast<SharedPage *>(a.mw->page(QStringLiteral("shared")));
        SharedFilesModel *mo = p->model();
        QString err;
        QVERIFY(p->scriptCommand(QStringLiteral("share-folder"), {QDir::toNativeSeparators(root)}, &err));
        auto waitingShown = [&] {
            const QStringList rows = fileRows(mo);
            for (const QString &f : std::as_const(fresh))
                if (!rows.contains(f)) return false;
            return true;
        };
        QTRY_VERIFY_WITH_TIMEOUT(waitingShown(), 15000);
        for (const QString &path : fileRows(mo))
            QVERIFY(!mo->fileAt(mo->fileIndex(path))->hashed);
        p->list()->expandAll();
        const QString last = fresh.constLast();   // the hasher takes it last
        p->list()->selectionModel()->select(p->list()->mapFromSource(mo->fileIndex(last)), QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
        QSignalSpy reset(mo, &QAbstractItemModel::modelReset), removed(mo, &QAbstractItemModel::rowsRemoved);
        const int before = int(fileRows(mo).size());
        st->setValue(keys::library::HashPaused, false);
        QElapsedTimer t;
        t.start();
        int seen = before, steps = 0;
        bool selectionKept = true;
        qint64 told = 0;
        while (t.elapsed() < 40000) {
            QTest::qWait(50);
            if (t.elapsed() - told >= 500) {   // as the real library says it every 500 ms while it hashes (the demo's seldom)
                told = t.elapsed();
                emit a.core->library()->filesChanged();
            }
            const int now = int(fileRows(mo).size());
            if (now != seen) {
                ++steps;
                seen = now;
                if (mo->fileIndex(last).isValid())
                    selectionKept = selectionKept && selectedIds(p->list()) == QStringList{last};
            }
            if (now == 0) break;
        }
        qInfo("%d files waited, left in %d steps, %d rows removed, %d resets", before, steps, int(removed.count()), int(reset.count()));
        QCOMPARE(seen, 0);
        QVERIFY(steps >= 2);   // one by one as the hasher went, not all at the end
        QCOMPARE(reset.count(), 0);
        QVERIFY(selectionKept);
        QTRY_COMPARE(p->statusFields().constLast(), QStringLiteral("Only files waiting to be hashed are shown, and there are none"));
        st->setValue(keys::ui::SharedShow, QStringLiteral("all"));
        a.stop();
    }

    // [hashview-618] 50,000 files in 2,500 folders, all expanded, half of them waiting: the switch of the Show (a rebuild),
    // and each hashed file while Only Files Waiting To Be Hashed is shown (in place), with the window's events after it
    void fiftyThousandFilesStayFast()
    {
        SharedPage *p = page();
        SharedFilesModel *mo = p->model();
        MxListView *l = p->list();
        SharedPage::Content c = library(50000, 2);
        SharedPage::s_contentHook = [&c] { return c; };
        // (the demo core's answers for the Published column are not the library's: their cost is not the page's)
        l->header()->hideSection(shared::Published);
        const auto restore = qScopeGuard([p, l] {
            SharedPage::s_contentHook = nullptr;
            l->header()->showSection(shared::Published);
            p->setShow(int(SharedFilesModel::Show::All));
            p->reload();
        });
        p->setShow(int(SharedFilesModel::Show::All));
        p->reload();
        l->expandAll();
        QCoreApplication::processEvents();
        auto timed = [&](const std::function<void()> &f) {
            QElapsedTimer t;
            t.start();
            f();
            QCoreApplication::processEvents();   // the view's layout and paint of the change
            return t.elapsed();
        };
        QList<qint64> switches;
        for (SharedFilesModel::Show s : {SharedFilesModel::Show::Waiting, SharedFilesModel::Show::Hashed, SharedFilesModel::Show::All,
                                         SharedFilesModel::Show::Waiting}) {
            switches << timed([&] { p->setShow(int(s)); });
            qInfo("50,000 files, switch to %s: %lld ms (%d rows)", qPrintable(SharedFilesModel::showId(s)), switches.constLast(),
                  int(fileRows(mo).size()));
        }
        QCOMPARE(fileRows(mo).size(), 25000);
        // (the demo core writes its settings file, synced to the disk, half a second after the choice, on this thread: up to
        // a second here when the disk is busy. The program's own settings are written by another thread)
        m_app.core->settings()->sync();
        l->expandAll();
        l->scrollTo(l->mapFromSource(mo->fileIndex(c.files.at(30000).path)), QAbstractItemView::PositionAtTop);
        QCoreApplication::processEvents();
        QSignalSpy reset(mo, &QAbstractItemModel::modelReset);
        QList<qint64> each;
        for (int k = 0; k < 40; ++k) {
            const int i = (k * 1250) % 50000;   // waiting ones (even), above, inside and below the view
            QVERIFY(!c.files.at(i).hashed);
            c.files[i].hashed = true;
            each << timed([p] { p->refresh(); });
            QVERIFY(p->lastRefreshInPlace());
        }
        QCOMPARE(reset.count(), 0);
        QCOMPARE(fileRows(mo).size(), 25000 - 40);
        // twenty files at once (a burst of small files between two refreshes)
        for (int i = 2; i < 42; i += 2) c.files[i].hashed = true;
        const qint64 burst = timed([p] { p->refresh(); });
        std::sort(each.begin(), each.end());
        const qint64 p90 = each.at(each.size() * 9 / 10);
        qInfo("50,000 files, Waiting: one hashed file %lld ms (median), %lld ms (9 of 10), %lld ms (most); 20 at once %lld ms",
              each.at(each.size() / 2), p90, each.constLast(), burst);
        // (in place, no reset: checked above; the times with some room for a machine that runs other work too)
        QVERIFY2(p90 < 100, qPrintable(QString::number(p90)));
        QVERIFY2(burst < 200, qPrintable(QString::number(burst)));
        QVERIFY2(*std::max_element(switches.begin(), switches.end()) < 3000, "a switch of the Show takes too long");
    }

    // [unshared-617] the bounded-cost row of the page: 2,000 greyed and 2,000 shared rows in 40 folders, built in each Show
    void twoThousandGreyedRowsStayFast()
    {
        SharedFolder r;
        r.path = QStringLiteral("/big");
        QList<SharedFile> files;
        QList<UnsharedPath> grey;
        for (int i = 0; i < 2000; ++i) {
            SharedFile f;
            f.name = QStringLiteral("Track %1.mp3").arg(i);
            f.path = QStringLiteral("/big/Artist %1/").arg(i % 40) + f.name;
            f.size = 4000000 + i;
            f.hashed = true;
            files << f;
            UnsharedPath u;
            u.path = QStringLiteral("/big/Artist %1/Unshared %2.mp3").arg(i % 40).arg(i);
            u.size = 3000000 + i;
            grey << u;
        }
        SharedFilesModel m;
        for (SharedFilesModel::Show s : {SharedFilesModel::Show::All, SharedFilesModel::Show::Shared, SharedFilesModel::Show::Unshared}) {
            QElapsedTimer t;
            t.start();
            m.setContent({r}, files, grey, s);
            int rows = 0;
            for (int f = 0; f < m.rowCount(); ++f) rows += m.rowCount(m.index(f, 0));
            const qint64 ms = t.elapsed();
            qInfo("2000 shared and 2000 greyed files, show %s: %lld ms, %d rows", qPrintable(SharedFilesModel::showId(s)), ms, rows);
            QCOMPARE(rows, s == SharedFilesModel::Show::All ? 4000 : 2000);
            QCOMPARE(m.fileCount(), 2000);
            QCOMPARE(m.unsharedCount(), 2000);
            QVERIFY2(ms < 1500, qPrintable(QString::number(ms)));
        }
        // shared again (not listed by the library yet): shared files waiting for their hashes, counted
        for (UnsharedPath &u : grey) u.again = true;
        QElapsedTimer t;
        t.start();
        m.setContent({r}, files, grey, SharedFilesModel::Show::All);
        QVERIFY(t.elapsed() < 1500);
        QCOMPARE(m.fileCount(), 4000);
        QCOMPARE(m.hashedCount(), 2000);
        QCOMPARE(m.unsharedCount(), 0);
    }
};

QTEST_MAIN(TstSharedUnshared)
#include "tst_shared_unshared.moc"

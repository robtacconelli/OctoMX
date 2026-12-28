// SPDX-License-Identifier: GPL-3.0-or-later
// [unshared-617] issue 76: what the user stopped sharing stays listed (LibraryService::unsharedPaths) for the greyed rows of
// Shared Files, and Share Again (shareAgain) shares it again. A file and a folder unshared are listed at once with what is
// known of them; shared again they are given as such until the scan has listed them, then they are shared files; a
// deleted one is not listed; across a restart the scan's look finds them again; what the Shared File Types leave out is
// not listed; what OctoMX keeps out itself (keepOut: a torrent only over I2P) is never listed, until it lets it go;
// 2,000 files cost a bounded time on the main thread and nothing is read from the disk there.
#include <QtTest/QtTest>
#include <QtTest/QSignalSpy>

#include "core/database.h"
#include "core/library.h"
#include "mx/settings_keys.h"
#include "mx/simple_settings.h"

#include <QtCore/QElapsedTimer>
#include <QtCore/QTemporaryDir>

using namespace mx;

namespace {
void writeFile(const QString &path, const QByteArray &data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    QCOMPARE(f.write(data), qint64(data.size()));
}

QString norm(const QString &p)
{
    return QDir::cleanPath(QFileInfo(p).absoluteFilePath());
}

const UnsharedPath *find(const QList<UnsharedPath> &l, const QString &path)
{
    for (const UnsharedPath &u : l)
        if (u.path == norm(path)) return &u;
    return nullptr;
}

bool isShared(const Library &lib, const QString &path)
{
    for (const SharedFile &f : lib.files())
        if (f.path == norm(path)) return true;
    return false;
}

bool hashedShared(const Library &lib, const QString &path)
{
    for (const SharedFile &f : lib.files())
        if (f.path == norm(path)) return f.hashed;
    return false;
}
} // namespace

class TstLibraryUnshared : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    QString m_share;

    struct Lib {
        Database db;
        SimpleSettings settings;
        std::unique_ptr<Library> lib;
        bool up(const QString &dbPath, const QStringList &shares, int waitMs = 60000)
        {
            if (!db.open(dbPath)) return false;
            settings.setValue(keys::library::WatchFolders, false);
            settings.setValue(keys::transfers::ShareCompleted, false);
            lib = std::make_unique<Library>(&settings, &db);
            for (const QString &s : shares) lib->addFolder(s, true);
            lib->start();
            return lib->waitIdle(waitMs);
        }
        ~Lib()
        {
            if (lib) lib->stop();
            lib.reset();
            db.close();
        }
    };

private slots:
    void initTestCase()
    {
        QVERIFY(m_dir.isValid());
        m_share = m_dir.filePath(QStringLiteral("Share"));
        writeFile(m_share + QStringLiteral("/a.mp3"), QByteArray(3000, 'a'));
        writeFile(m_share + QStringLiteral("/b.mp3"), QByteArray(4000, 'b'));
        writeFile(m_share + QStringLiteral("/c.mp3"), QByteArray(5000, 'c'));
        writeFile(m_share + QStringLiteral("/notes.txt"), QByteArray(600, 'n'));
        writeFile(m_share + QStringLiteral("/Sub/d.mp3"), QByteArray(6000, 'd'));
        writeFile(m_share + QStringLiteral("/Sub/e.mp3"), QByteArray(7000, 'e'));
        QDir().mkpath(m_share + QStringLiteral("/Empty"));
    }

    // a file and a folder: listed at once (no look needed: their entries tell), with what is known; the files of the
    // folder are not listed (its row stands for them), an empty folder after the look; shared again: given as such at
    // once, then shared files after the scan (and no longer listed)
    void unshareListShareAgain()
    {
        Lib L;
        QVERIFY(L.up(m_dir.filePath(QStringLiteral("a.db")), {m_share}));
        Library &lib = *L.lib;
        QCOMPARE(lib.fileCount(), 6);
        QVERIFY(lib.unsharedPaths().isEmpty());
        const QString a = m_share + QStringLiteral("/a.mp3"), sub = m_share + QStringLiteral("/Sub"), empty = m_share + QStringLiteral("/Empty");
        lib.unshareFile(a);
        lib.excludeFolder(sub, true);
        QList<UnsharedPath> l = lib.unsharedPaths();
        QCOMPARE(l.size(), 2);
        const UnsharedPath *ua = find(l, a), *us = find(l, sub);
        QVERIFY(ua && us);
        QVERIFY(!ua->folder && !ua->again);
        QCOMPARE(ua->size, qint64(3000));
        QVERIFY(ua->mtime.isValid());
        QVERIFY(us->folder);
        QCOMPARE(us->size, qint64(-1));
        QVERIFY(!find(l, sub + QStringLiteral("/d.mp3")));
        QVERIFY(!isShared(lib, a) && !isShared(lib, sub + QStringLiteral("/d.mp3")));
        QCOMPARE(lib.fileCount(), 3);
        // an empty sub folder: nothing tells it is a folder, the look on the scan's thread does
        QSignalSpy changed(&lib, &LibraryService::foldersChanged);
        lib.excludeFolder(empty, true);
        QTRY_VERIFY(find(lib.unsharedPaths(), empty));
        QVERIFY(find(lib.unsharedPaths(), empty)->folder);
        QVERIFY(changed.count() >= 1);
        // a file of an unshared folder unshared too: the folder's row stands for it, until the folder is shared again
        lib.unshareFile(sub + QStringLiteral("/e.mp3"));
        QVERIFY(!find(lib.unsharedPaths(), sub + QStringLiteral("/e.mp3")));

        // Share Again: at once given as shared again (the page shows them waiting for their hashes), then listed
        lib.shareAgain({norm(a), norm(sub)});
        l = lib.unsharedPaths();
        QVERIFY(find(l, a) && find(l, a)->again);
        QCOMPARE(find(l, a)->size, qint64(3000));
        QVERIFY(find(l, sub) && find(l, sub)->again && find(l, sub)->folder);
        QVERIFY(lib.waitIdle(30000));
        l = lib.unsharedPaths();
        QVERIFY(!find(l, a) && !find(l, sub));
        QVERIFY(hashedShared(lib, a));
        QVERIFY(hashedShared(lib, sub + QStringLiteral("/d.mp3")));
        QVERIFY(!isShared(lib, sub + QStringLiteral("/e.mp3")));
        QTRY_VERIFY(find(lib.unsharedPaths(), sub + QStringLiteral("/e.mp3")));   // its own row now (looked at)
        QCOMPARE(find(lib.unsharedPaths(), sub + QStringLiteral("/e.mp3"))->size, qint64(7000));
        lib.shareAgain({norm(sub + QStringLiteral("/e.mp3")), norm(empty)});
        QVERIFY(lib.waitIdle(30000));
        QTRY_VERIFY(lib.unsharedPaths().isEmpty());
        QCOMPARE(lib.fileCount(), 6);
        QVERIFY(lib.excludedPaths().isEmpty());
    }

    // a deleted unshared file is not listed (and forgotten as before); across a restart the look of the first scan finds
    // the unshared ones again, with their sizes; what the Shared File Types leave out is not listed
    void deletedRestartAndTypes()
    {
        const QString dbPath = m_dir.filePath(QStringLiteral("b.db"));
        const QString b = m_share + QStringLiteral("/b.mp3"), c = m_share + QStringLiteral("/c.mp3"), notes = m_share + QStringLiteral("/notes.txt");
        const QString gone = m_share + QStringLiteral("/gone.mp3");
        writeFile(gone, QByteArray(900, 'g'));
        {
            Lib L;
            QVERIFY(L.up(dbPath, {m_share}));
            Library &lib = *L.lib;
            lib.unshareFiles({b, c, notes, gone});
            QCOMPARE(lib.unsharedPaths().size(), 4);
            QVERIFY(QFile::remove(gone));
            lib.rescan();
            QVERIFY(lib.waitIdle(30000));
            QTRY_VERIFY(!find(lib.unsharedPaths(), gone));
            QCOMPARE(lib.unsharedPaths().size(), 3);
        }
        {
            Lib L;
            QVERIFY(L.up(dbPath, {m_share}));
            Library &lib = *L.lib;
            QTRY_COMPARE(lib.unsharedPaths().size(), 3);
            QCOMPARE(find(lib.unsharedPaths(), b)->size, qint64(4000));
            QCOMPARE(find(lib.unsharedPaths(), c)->size, qint64(5000));
            QVERIFY(!find(lib.unsharedPaths(), gone));
            // only audio is shared now: the unshared text file is left out by the types, not by the user: not listed
            L.settings.setValue(keys::library::ShareUnlistedTypes, false);
            L.settings.setValue(keys::library::SharedTypes, QStringList{QStringLiteral("audio")});
            QVERIFY(lib.waitIdle(30000));
            QTRY_VERIFY(!find(lib.unsharedPaths(), notes));
            QCOMPARE(lib.unsharedPaths().size(), 2);
            L.settings.setValue(keys::library::SharedTypes, sharedTypeIds());
            L.settings.setValue(keys::library::ShareUnlistedTypes, true);
            QVERIFY(lib.waitIdle(30000));
            QTRY_VERIFY(find(lib.unsharedPaths(), notes));
            lib.shareAgain({norm(b), norm(c), norm(notes)});
            QVERIFY(lib.waitIdle(30000));
            QTRY_VERIFY(lib.unsharedPaths().isEmpty());
        }
    }

    // what OctoMX keeps out itself (the files of a torrent that runs only over I2P) is never listed, also when the user had
    // unshared it before, and across a restart; let go of (the torrent left "only"), it is listed as unshared; a
    // reshareFile (the engine's undo) takes the mark along
    void keptOutIsNotListed()
    {
        const QString dbPath = m_dir.filePath(QStringLiteral("c.db"));
        const QString a = m_share + QStringLiteral("/a.mp3"), b = m_share + QStringLiteral("/b.mp3"), sub = m_share + QStringLiteral("/Sub");
        {
            Lib L;
            QVERIFY(L.up(dbPath, {m_share}));
            Library &lib = *L.lib;
            QCOMPARE(lib.keepOut(a), 2);
            QCOMPARE(lib.keepOut(a), 0);
            QVERIFY(!isShared(lib, a));
            QVERIFY(lib.excludedPaths().contains(norm(a)));
            lib.unshareFile(b);
            QVERIFY(find(lib.unsharedPaths(), b));
            QCOMPARE(lib.keepOut(b), 1);   // unshared by the user before: marked, no longer listed
            QCOMPARE(lib.keepOut(sub), 2);
            lib.rescan();
            QVERIFY(lib.waitIdle(30000));
            QTest::qWait(200);   // a look of the scan
            QVERIFY2(lib.unsharedPaths().isEmpty(), "kept out by OctoMX, listed as unshared by the user");
        }
        {
            Lib L;
            QVERIFY(L.up(dbPath, {m_share}));
            Library &lib = *L.lib;
            QVERIFY(lib.keptOut(a) && lib.keptOut(b) && lib.keptOut(sub));
            QTest::qWait(200);
            QVERIFY(lib.unsharedPaths().isEmpty());
            QVERIFY(!isShared(lib, a) && !isShared(lib, sub + QStringLiteral("/d.mp3")));
            lib.releaseKeptOut({b, sub});   // the torrent no longer only over I2P: still unshared, listed now
            QTRY_COMPARE(lib.unsharedPaths().size(), 2);
            QVERIFY(find(lib.unsharedPaths(), sub)->folder);
            QVERIFY(!isShared(lib, b));
            lib.reshareFile(a);   // the engine's undo of a refused change: shared again, no mark left
            QVERIFY(!lib.keptOut(a));
            lib.shareAgain({norm(b), norm(sub)});
            QVERIFY(lib.waitIdle(30000));
            QTRY_VERIFY(lib.unsharedPaths().isEmpty());
            QCOMPARE(lib.fileCount(), 6);
        }
        {
            Lib L;   // the marks went with the shares
            QVERIFY(L.up(dbPath, {m_share}));
            QVERIFY(!L.lib->keptOut(a) && !L.lib->keptOut(b) && !L.lib->keptOut(sub));
        }
    }

    // [rev-unshared-617] Share Again never takes a path OctoMX keeps out: a greyed row the page still shows after the torrent
    // became "only" (its reload comes later), a menu open meanwhile, or the script verb share-again. It stays unshared and
    // marked
    void shareAgainLeavesKeptOut()
    {
        Lib L;
        QVERIFY(L.up(m_dir.filePath(QStringLiteral("rev.db")), {m_share}));
        Library &lib = *L.lib;
        const QString c = m_share + QStringLiteral("/c.mp3");
        lib.unshareFile(c);
        QVERIFY(find(lib.unsharedPaths(), c));   // the page's greyed row (its menu open)
        QCOMPARE(lib.keepOut(c), 1);             // meanwhile the torrent of that file became "only"
        lib.shareAgain({norm(c)});               // Share Again of the stale row
        QVERIFY2(lib.excludedPaths().contains(norm(c)), "a kept-out path was shared again");
        QVERIFY(lib.keptOut(c));
        QVERIFY(lib.waitIdle(30000));
        QVERIFY(!isShared(lib, c));
    }

    // [rev-unshared-617 r3] a shared folder that holds a kept-out file is removed and shared again in the same session:
    // the file stays out (its entry went with the folder before, and the file was offered until the next start); a
    // user's own unshared file of that folder is forgotten with the folder, as the rule of stored data says; the
    // kept-out entry goes once its mark went and no shared folder holds it
    void keptOutSurvivesItsFolder()
    {
        const QString other = m_dir.filePath(QStringLiteral("Other"));
        writeFile(other + QStringLiteral("/k.mp3"), QByteArray(3100, 'k'));
        writeFile(other + QStringLiteral("/u.mp3"), QByteArray(3200, 'u'));
        writeFile(other + QStringLiteral("/s.mp3"), QByteArray(3300, 's'));
        const QString k = other + QStringLiteral("/k.mp3"), u = other + QStringLiteral("/u.mp3"), s = other + QStringLiteral("/s.mp3");
        Lib L;
        QVERIFY(L.up(m_dir.filePath(QStringLiteral("kept.db")), {m_share, other}));
        Library &lib = *L.lib;
        QCOMPARE(lib.keepOut(k), 2);
        lib.unshareFile(u);
        QVERIFY(lib.waitIdle(30000));
        QVERIFY(isShared(lib, s) && !isShared(lib, k) && !isShared(lib, u));
        lib.removeFolder(other);
        QVERIFY(lib.waitIdle(30000));
        QVERIFY2(lib.excludedPaths().contains(norm(k)), "the kept-out entry went with its shared folder");
        QVERIFY(lib.keptOut(k));
        QVERIFY2(!lib.excludedPaths().contains(norm(u)), "the user's unshared file outlived its shared folder");
        lib.addFolder(other, true);
        QVERIFY(lib.waitIdle(30000));
        QTRY_VERIFY(isShared(lib, s));
        QVERIFY2(!isShared(lib, k), "a kept-out file is offered after its folder was shared again");
        QVERIFY(isShared(lib, u));
        lib.removeFolder(other);
        QVERIFY(lib.waitIdle(30000));
        lib.releaseKeptOut({k});   // the torrent left: the entry restricts nothing any more
        QVERIFY(!lib.keptOut(k));
        lib.addFolder(other, true);
        lib.removeFolder(other);   // the next look at what no shared folder holds
        QVERIFY(lib.waitIdle(30000));
        QVERIFY2(!lib.excludedPaths().contains(norm(k)), "an entry without a mark outlived its shared folder");
    }

    // [unshared-617] round 2: a library whose engine makes the marks of what it keeps out at its load (waitForKeptOut, as
    // DownloadEngine's constructor does) lists nothing until the engine says they are made (keptOutKnown); without an
    // engine it lists from the start (the rows above)
    void waitsForTheEngine()
    {
        Lib L;
        QVERIFY(L.up(m_dir.filePath(QStringLiteral("wait.db")), {m_share}));
        Library &lib = *L.lib;
        lib.waitForKeptOut();
        const QString d = m_share + QStringLiteral("/b.mp3");
        lib.unshareFile(d);
        QVERIFY(lib.excludedPaths().contains(norm(d)));
        QVERIFY(lib.unsharedPaths().isEmpty());
        QSignalSpy told(&lib, &LibraryService::foldersChanged);
        lib.keptOutKnown();
        QVERIFY(told.count() >= 1);   // the page reloads
        QVERIFY(find(lib.unsharedPaths(), d));
        lib.shareAgain({norm(d)});
        QVERIFY(lib.waitIdle(30000));
    }

    // [unshared-617] round 2: an unsharing that cannot be written to the database changes nothing (the file stays shared,
    // also in the list), where before memory said unshared and the next start shared it again
    void unwrittenUnshareStaysShared()
    {
        Lib L;
        QVERIFY(L.up(m_dir.filePath(QStringLiteral("unwritten.db")), {m_share}));
        Library &lib = *L.lib;
        const QString e = m_share + QStringLiteral("/a.mp3");
        QVERIFY(isShared(lib, e));
        bool ok = false;
        L.db.exec(QStringLiteral("ALTER TABLE library_excluded RENAME TO library_excluded_away"), {}, &ok);
        QVERIFY(ok);
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("unsharing could not be written")));
        lib.unshareFiles({e, m_share + QStringLiteral("/b.mp3")});
        QVERIFY(!lib.excludedPaths().contains(norm(e)));
        QVERIFY(!find(lib.unsharedPaths(), e));
        QVERIFY(lib.waitIdle(30000));
        QVERIFY(isShared(lib, e));
        L.db.exec(QStringLiteral("ALTER TABLE library_excluded_away RENAME TO library_excluded"), {}, &ok);
        QVERIFY(ok);
    }

    // 2,000 files unshared at once, listed, shared again: a bounded time on the main thread for each step, and nothing read
    // from the disk there (the looks run on the scan's thread: an unsharing of rows with entries needs none)
    void twoThousandBounded()
    {
        const QString big = m_dir.filePath(QStringLiteral("Big"));
        QStringList paths;
        for (int i = 0; i < 2000; ++i) {
            const QString p = big + QStringLiteral("/Album %1/Track %2.mp3").arg(i / 50).arg(i);
            writeFile(p, QByteArray(10 + i % 7, 'x'));
            paths << norm(p);
        }
        Lib L;
        QVERIFY(L.up(m_dir.filePath(QStringLiteral("d.db")), {big}, 300000));
        Library &lib = *L.lib;
        QCOMPARE(lib.fileCount(), 2000);
        const qint64 looksBefore = lib.unsharedLooksForTest();
        QElapsedTimer t;
        t.start();
        lib.unshareFiles(paths);
        const qint64 unshareMs = t.elapsed();
        t.restart();
        QList<UnsharedPath> l;
        for (int i = 0; i < 10; ++i) l = lib.unsharedPaths();
        const qint64 listMs = t.elapsed() / 10;
        QCOMPARE(l.size(), 2000);
        QCOMPARE(lib.fileCount(), 0);
        QCOMPARE(lib.unsharedLooksForTest(), looksBefore);   // known from the entries: nothing looked at
        t.restart();
        lib.shareAgain(paths);
        const qint64 againMs = t.elapsed();
        t.restart();
        l = lib.unsharedPaths();
        const qint64 listAgainMs = t.elapsed();
        QCOMPARE(l.size(), 2000);
        for (const UnsharedPath &u : std::as_const(l)) QVERIFY(u.again);
        qInfo("2000 unshared files: unshare %lld ms, list %lld ms, share again %lld ms, list again %lld ms", unshareMs, listMs,
              againMs, listAgainMs);
        // generous: 10 to 40 ms here; a slow runner may be ten times slower
        QVERIFY2(unshareMs < 3000, qPrintable(QString::number(unshareMs)));
        QVERIFY2(listMs < 1000, qPrintable(QString::number(listMs)));
        QVERIFY2(againMs < 3000, qPrintable(QString::number(againMs)));
        QVERIFY(lib.waitIdle(120000));
        QTRY_VERIFY(lib.unsharedPaths().isEmpty());
        QCOMPARE(lib.fileCount(), 2000);
    }
};

QTEST_MAIN(TstLibraryUnshared)
#include "tst_library_unshared.moc"

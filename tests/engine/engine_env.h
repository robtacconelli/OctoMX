// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX engine tests: one "profile": settings, database, upload tracker, optional library,
// plugins and a DownloadEngine that can be torn down and rebuilt on the same profile.
#pragma once

#include <QtCore/QCoreApplication>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QMutex>
#include <QtCore/QRegularExpression>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlQuery>
#include <QtCore/QThread>
#include <QtTest/QSignalSpy>
#include <QtTest/QTest>

#include <cstdlib>
#include <functional>
#include <memory>

#include "core/dao.h"
#include "core/database.h"
#include "core/engine/engine.h"
#include "core/library.h"
#include "core/upload_tracker.h"
#include "engine_fakes.h"
#include "plugin_users.h"
#include "mx/settings_keys.h"
#include "mx/simple_settings.h"
#include "mxhash/ed2k.h"

namespace mx::etest {

// [small-611] The folder of this run: <MX_ENGINE_TEST_DIR, else engine-test-data beside the test>/run-<pid>-<ms>, so that
// two runs of the same tests at once (two ctest runs of one build, copies under load) never share or delete each
// other's files. A child process of the test gets its parent's folder (MX_ENGINE_TEST_RUN, inherited). The run that
// made the folder removes it when it ends (MX_ENGINE_TEST_KEEP=1 keeps it to look at), and a folder of an earlier run
// that is older than 3 hours (a run that was killed) goes at the start of the next one.
inline QString testRoot()
{
    static const QString root = [] {
        QString base = qEnvironmentVariable("MX_ENGINE_TEST_DIR");
        if (base.isEmpty()) base = QCoreApplication::applicationDirPath() + QStringLiteral("/engine-test-data");
        base = QDir::cleanPath(QDir::fromNativeSeparators(base));
        QString run = qEnvironmentVariable("MX_ENGINE_TEST_RUN");
        if (run.isEmpty()) {
            run = QStringLiteral("run-%1-%2").arg(QCoreApplication::applicationPid()).arg(QDateTime::currentMSecsSinceEpoch());
            qputenv("MX_ENGINE_TEST_RUN", run.toUtf8());
            const QDateTime old = QDateTime::currentDateTimeUtc().addSecs(-3 * 3600);
            for (const QFileInfo &fi : QDir(base).entryInfoList({QStringLiteral("run-*")}, QDir::Dirs | QDir::NoDotAndDotDot))
                if (fi.lastModified().toUTC() < old) QDir(fi.absoluteFilePath()).removeRecursively();
            static QString mine;
            mine = base + QLatin1Char('/') + run;
            if (!qEnvironmentVariableIsSet("MX_ENGINE_TEST_KEEP"))
                std::atexit([] { QDir(mine).removeRecursively(); });
        }
        const QString d = base + QLatin1Char('/') + run;
        QDir().mkpath(d);
        return d;
    }();
    QDir().mkpath(root);
    return root;
}

inline QByteArray readFile(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    return f.readAll();
}

// [i77c-618] a list of the engine as the engine reads it at a start: the list, or while a write of it puts the new
// one in place (the old one is .old for that moment) the one before
// [winrows-618] Windows: while the list is renamed to .old it cannot be opened (a sharing violation, about half a
// millisecond), and the .old before is already gone: neither can be read at that moment, so it is looked again
inline QByteArray readList(const QString &path)
{
    QByteArray b;
    for (int i = 0; i < 200 && b.isEmpty(); ++i) {
        if (i > 0) QThread::msleep(5);
        b = readFile(path);
        if (b.isEmpty()) b = readFile(path + QStringLiteral(".old"));
    }
    return b;
}

inline engine::Tuning fastTuning()
{
    engine::Tuning t;
    t.requestTimeoutMs = 3000;
    t.slowForMs = 1500;
    t.slowHoldMs = 3000;
    t.reservationIdleMs = 1500;
    t.reservationMaxMs = 20000;
    t.sourceRetryBaseMs = 300;
    t.persistIntervalMs = 300;
    t.findSourcesBaseMs = 60000;
    return t;
}

// [audit-611] a new profile's clock counts what is older than its first start from that start (mx/profile_clock.h): its
// kept entry made as a profile's that has had its clock for long
inline void asRunningProfile(const QString &dbPath)
{
    const QString conn = QStringLiteral("asRunningProfile");
    {
        QSqlDatabase d = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
        d.setDatabaseName(dbPath);
        QVERIFY(d.open());
        const QByteArray w = QByteArray::number(ProfileClock::wallMs());
        QSqlQuery q(d);
        q.prepare(QStringLiteral("UPDATE kv SET value=? WHERE ns='profileClock' AND key='clock'"));
        q.addBindValue(w + ' ' + w + ' ' + w + " 0");
        QVERIFY(q.exec() && q.numRowsAffected() == 1);
        d.close();
    }
    QSqlDatabase::removeDatabase(conn);
}

class Env {
public:
    // keep: the folder of an earlier run stays ([iss-12] a child process left it there)
    explicit Env(const QString &name, bool withLibrary = false, bool keep = false) : withLibrary(withLibrary)
    {
        root = testRoot() + QLatin1Char('/') + name;
        if (!keep) QDir(root).removeRecursively();
        QDir().mkpath(root);
        settings.setValue(QString(keys::transfers::IncomingDir), root + QStringLiteral("/incoming"));
        settings.setValue(QString(keys::transfers::IncompleteDir), root + QStringLiteral("/incomplete"));
        settings.setValue(QString(keys::transfers::MinFreeSpaceMB), 0);
        db = std::make_unique<Database>();
        QString err;
        QVERIFY2(db->open(root + QStringLiteral("/octomx.db"), &err), qPrintable(err));
        if (!keep) {   // [audit-611] a profile whose clock has run for a while: a stamp a test writes counts from its time
            db->close();
            asRunningProfile(root + QStringLiteral("/octomx.db"));
            db = std::make_unique<Database>();
            QVERIFY2(db->open(root + QStringLiteral("/octomx.db"), &err), qPrintable(err));
        }
        uploads = std::make_unique<UploadTracker>(&settings);
        if (withLibrary) library = std::make_unique<Library>(&settings, db.get());
    }
    ~Env()
    {
        engineDown(true);
        releasePlugins(this);
        if (library) library->stop(2000);
        library.reset();
        uploads.reset();
        if (db) db->close();
        qDeleteAll(plugins);
    }

    TestPlugin *addPlugin(Net net, int caps)
    {
        auto *p = new TestPlugin(net, caps);
        p->start();
        plugins << p;
        return p;
    }
    void engineUp(TorrentBackend *backend = nullptr, NetworkPlugin *torrentPlugin = nullptr)
    {
        EngineContext ctx;
        ctx.settings = &settings;
        ctx.db = db.get();
        ctx.library = library.get();
        ctx.uploads = uploads.get();
        for (NetworkPlugin *p : std::as_const(plugins)) ctx.plugins << p;
        for (NetworkPlugin *p : std::as_const(realPlugins)) ctx.plugins << p;   // [iss-47] round 3
        if (torrentPlugin && !ctx.plugins.contains(torrentPlugin)) ctx.plugins << torrentPlugin;
        ctx.torrents = backend;
        ctx.torrentPlugin = torrentPlugin;
        ctx.profileDir = root;
        // [ghost-618] MX_TEST_EXPECT_ROWS: the backend's guard on, as the real program has it. r6 set for every test of
        // tests/engine and tests/stream by their ENVIRONMENT (CMakeLists.txt); a test run by hand without it has it off
        if (backend && qEnvironmentVariableIsSet("MX_TEST_EXPECT_ROWS")) backend->expectRows();
        engine = std::make_unique<DownloadEngine>(ctx);
        usePlugin(torrentPlugin, this, [this] { engineDown(true); });   // [eng-1] see plugin_users.h
        useBackend(backend, this, [this] { engineDown(true); });   // [i77f-618] a fake backend the row declared after the Env
        engine->setTuning(tuning);
        completed = std::make_unique<QSignalSpy>(engine.get(), &TransferService::downloadCompleted);
        if (library && !libraryStarted) {
            engine->holdForLibrary();   // [net-611] as RealCore does
            library->start();
            libraryStarted = true;
            if (afterLibraryStart) afterLibraryStart();   // [net-611] a slow start: the library works before the engine
        }
        engine->start();
    }
    // clean = shutdown() first; otherwise a kill-style teardown (only what was persisted survives)
    void engineDown(bool clean)
    {
        releasePlugins(this);
        if (!engine) return;
        if (clean) engine->shutdown();
        completed.reset();
        engine.reset();
        if (!clean) db->flush();   // what the DB already queued reaches disk anyway (WAL)
        QCoreApplication::processEvents();
    }
    TransferInfo info(const QString &id) const { return engine->transfer(id); }
    bool waitState(const QString &id, TransferState st, int ms)
    {
        return QTest::qWaitFor([&] { return engine->transfer(id).state == st; }, ms);
    }
    bool waitDone(const QString &id, int ms) { return waitState(id, TransferState::Completed, ms); }

    QString root;
    bool withLibrary = false;
    bool libraryStarted = false;
    std::function<void()> afterLibraryStart;   // [net-611] between the library's start and the engine's
    SimpleSettings settings;
    std::unique_ptr<Database> db;
    std::unique_ptr<UploadTracker> uploads;
    std::unique_ptr<Library> library;
    QList<TestPlugin *> plugins;
    QList<NetworkPlugin *> realPlugins;   // [iss-47] round 3: real plugins the test owns (an OctoMX network node)
    std::unique_ptr<DownloadEngine> engine;
    std::unique_ptr<QSignalSpy> completed;
    engine::Tuning tuning = fastTuning();
};

// [small2-618] the engine's quit line ("engine shut down in ...") while a QuitWatch lives. A row that proves a quit does
// not wait for something judges the quit without the syncs a busy disk can hold for seconds, which is not what such a
// row is about; the short form has no stages (under 1 s). [small3-618] Only the two syncs the long form names in its
// records stage (the write of pending-deletes.json, the database's commits) are left out: the rest of that stage (the
// look for a download's save folder, anything a change may add there) counts against the row's limit
class QuitWatch {
public:
    QuitWatch()
    {
        QMutexLocker l(&mutex());
        line().clear();
        previous() = qInstallMessageHandler(&QuitWatch::handler);
    }
    ~QuitWatch() { qInstallMessageHandler(previous()); }
    QString lastLine() const
    {
        QMutexLocker l(&mutex());
        return line();
    }
    // the ms of the last quit's syncs the row may leave out: the database's commits, with the write of the delete list
    // too for Syncs::DeleteListAndDatabase; 0 for the short form, -1 when no quit line came or its shape is not known
    enum class Syncs { Database, DeleteListAndDatabase };
    qint64 syncsMs(Syncs which) const
    {
        const QString text = lastLine();
        static const QRegularExpression shortForm(QStringLiteral("^engine shut down in \\d+ ms: "));
        static const QRegularExpression longForm(QStringLiteral(", records \\d+ \\(delete list (\\d+), database (\\d+)\\)\\): "));
        if (shortForm.match(text).hasMatch()) return 0;
        const QRegularExpressionMatch m = longForm.match(text);
        if (!m.hasMatch()) return -1;
        return m.captured(2).toLongLong() + (which == Syncs::DeleteListAndDatabase ? m.captured(1).toLongLong() : 0);
    }
    // "<the stage that took the most> <ms>" of the long form; empty for the short form
    QString longestStage() const
    {
        QString best;
        qint64 most = -1;
        static const QRegularExpression stage(QStringLiteral("(?:\\(|, )([a-z ]+) (\\d+)"));
        for (auto it = stage.globalMatch(lastLine()); it.hasNext();) {
            const QRegularExpressionMatch m = it.next();
            if (m.captured(2).toLongLong() > most) {
                most = m.captured(2).toLongLong();
                best = m.captured(1) + QLatin1Char(' ') + m.captured(2);
            }
        }
        return best;
    }
    // the failure text of such a row: what it waited for, the ms without the syncs, the longest stage, the line
    QString why(const char *waitedFor, qint64 judgedMs) const
    {
        return QStringLiteral("the quit waited for %1: %2 ms without its syncs (longest stage: %3); %4")
            .arg(QLatin1String(waitedFor), QString::number(judgedMs), longestStage().isEmpty() ? QStringLiteral("none named") : longestStage(),
                 lastLine());
    }

private:
    static QMutex &mutex()
    {
        static QMutex m;
        return m;
    }
    static QString &line()
    {
        static QString s;
        return s;
    }
    static QtMessageHandler &previous()
    {
        static QtMessageHandler h = nullptr;
        return h;
    }
    static void handler(QtMsgType type, const QMessageLogContext &context, const QString &text)
    {
        if (text.startsWith(QLatin1String("engine shut down in"))) {
            QMutexLocker l(&mutex());
            line() = text;
        }
        if (QtMessageHandler p = previous()) p(type, context, text);
    }
};

// A link of this program's library (it hashed the file and made the torrent of it) names the torrent `tid` beside the
// download's hashes, and the download asks the links again (Find More Sources): a torrent proved by a whole read may take
// a download over (a torrent only another party named never does)
inline void libraryNamesTorrent(Env &env, const QString &id, const QString &tid)
{
    const TransferInfo t = env.info(id);
    FileHashes all = t.hashes;
    all.btih = QByteArray::fromHex(tid.toLatin1());
    HashLinksDao(env.db.get()).upsert(all, t.size, QStringLiteral("Sample Show"), QStringLiteral("library"));
    env.engine->findMoreSources(id);
}

inline FileHashes hashesOf(const QByteArray &data, int kinds)
{
    FileHashes h;
    if (kinds & 1) h.sha1 = QCryptographicHash::hash(data, QCryptographicHash::Sha1);
    if (kinds & 2) {
        hash::Ed2kHasher e;
        e.update(data);
        h.ed2k = e.finish();
    }
    if (kinds & 4) h.sha256 = QCryptographicHash::hash(data, QCryptographicHash::Sha256);
    return h;
}

inline QList<QByteArray> ed2kParts(const QByteArray &data)
{
    hash::Ed2kHasher e;
    e.update(data);
    e.finish();
    return e.partHashes();
}

} // namespace mx::etest

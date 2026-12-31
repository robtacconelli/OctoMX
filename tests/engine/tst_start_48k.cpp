// SPDX-License-Identifier: GPL-3.0-or-later
// [i77c-618] issue 77: what the window's thread does at a start with the reporter's size of library, 48,000 shared files
// in 4,800 folders restored from the hash cache, the disk at its speed (nothing slowed): the library's start and a
// rescan, the first list handed to each network, the Shared page's model rebuilt with every row. Each step's longest
// stand-still of the event loop (a timer every 10 ms) is printed as a table; the library's own (start and rescan) is
// held under a second (the aim is 250 ms on a quiet machine). A long row: MX_TEST_BIG=1 (ctest engine_start_48k)
#include <QtTest/QtTest>

#include "core/dao.h"
#include "core/database.h"
#include "core/library.h"
#include "mx/plugin.h"
#include "mx/settings_keys.h"
#include "mx/simple_settings.h"
#include "ui/models/shared_model.h"

#include "bt_plugin.h"
#include "ed2k_plugin.h"
#include "ed3k_plugin.h"
#include "gnutella_plugin.h"
#include "overlay_plugin.h"
#include "soulseek_plugin.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QElapsedTimer>
#include <QtCore/QTemporaryDir>
#include <QtCore/QTimer>

#include <memory>

using namespace mx;

namespace {

// the event loop's longest stand-still while it runs
struct Stalls {
    QElapsedTimer clock;
    QTimer tick;
    qint64 last = 0, longest = 0;
    Stalls()
    {
        tick.setTimerType(Qt::PreciseTimer);
        QObject::connect(&tick, &QTimer::timeout, &tick, [this] { note(); });
    }
    void note()
    {
        longest = qMax(longest, clock.elapsed() - last);
        last = clock.elapsed();
    }
    void begin()
    {
        longest = 0;
        clock.start();
        last = 0;
        tick.start(10);
    }
    qint64 end()
    {
        note();
        tick.stop();
        return longest;
    }
};

struct Row {
    QString step;
    qint64 callMs = -1;   // the call itself on the window's thread (-1: not one call)
    qint64 longest = 0;   // the longest stand-still of the event loop during the step and the 5 s after it
};

} // namespace

class TstStart48k : public QObject {
    Q_OBJECT
private slots:
    void startWith48000Files();
};

void TstStart48k::startWith48000Files()
{
    if (qgetenv("MX_TEST_BIG") != "1") QSKIP("a long row: ctest engine_start_48k");
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString share = QDir::cleanPath(dir.path()) + QStringLiteral("/Drive/Shared");
    constexpr int kFolders = 4800, kPerFolder = 10;
    for (int i = 0; i < kFolders; ++i) {
        const QString folder = share + QStringLiteral("/Season %1").arg(i);
        QVERIFY(QDir().mkpath(folder));
        for (int j = 0; j < kPerFolder; ++j) {
            QFile f(folder + QStringLiteral("/Sample Show %1x%2.bin").arg(i).arg(j));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(QByteArray(200 + j, char('a' + j)) + QByteArray::number(i));
        }
    }
    const int files = kFolders * kPerFolder;
    {   // the hash cache as a first start leaves it (hashing 48,000 files takes longer than the row may)
        Database db;
        QVERIFY(db.open(dir.filePath(QStringLiteral("octomx.db"))));
        LibraryDao dao(&db);
        QVERIFY(dao.addFolder(share, true));
        const QDateTime now = QDateTime::currentDateTime();
        for (int i = 0; i < kFolders; ++i)
            for (int j = 0; j < kPerFolder; ++j) {
                const QString path = share + QStringLiteral("/Season %1/Sample Show %1x%2.bin").arg(i).arg(j);
                const QFileInfo fi(path);
                const QByteArray seed = path.toUtf8();
                LibraryRecord r;
                r.path = path;
                r.size = fi.size();
                r.mtimeMs = fi.lastModified().toMSecsSinceEpoch();
                r.hashes.ed2k = QCryptographicHash::hash(seed, QCryptographicHash::Md4);
                r.hashes.md5 = QCryptographicHash::hash(seed, QCryptographicHash::Md5);
                r.hashes.sha1 = QCryptographicHash::hash(seed, QCryptographicHash::Sha1);
                r.hashes.aich = QCryptographicHash::hash(seed + "a", QCryptographicHash::Sha1);
                r.hashes.sha256 = QCryptographicHash::hash(seed, QCryptographicHash::Sha256);
                r.hashes.blake3 = QCryptographicHash::hash(seed + "b", QCryptographicHash::Sha256);
                r.hashes.tth = QCryptographicHash::hash(seed, QCryptographicHash::Sha256).left(24);
                r.hashedAt = now;
                dao.store(r);
            }
        db.flush();
        db.close();
    }
    QList<Row> rows;
    Database db;
    QVERIFY(db.open(dir.filePath(QStringLiteral("octomx.db"))));
    SimpleSettings settings;
    settings.setValue(keys::library::WatchFolders, true);
    settings.setValue(keys::transfers::ShareCompleted, false);
    Library lib(&settings, &db);
    lib.addFolder(share, true);
    Stalls s;

    // ---- the library: start until idle (the cache taken in, the scan, the first list), then a rescan
    int lists = 0;
    connect(&lib, &Library::sharedFilesUpdated, this, [&lists](const QList<SharedFile> &) { ++lists; });
    s.begin();
    QElapsedTimer t;
    t.start();
    lib.start();
    const qint64 startCall = t.elapsed();
    QVERIFY(QTest::qWaitFor([&] { return lib.waitIdle(20); }, 600000));
    const qint64 idleMs = t.elapsed();
    QTest::qWait(3000);
    rows << Row{QStringLiteral("library start (until idle %1 ms, lists %2)").arg(idleMs).arg(lists), startCall, s.end()};
    QCOMPARE(lib.fileCount(), files);
    s.begin();
    t.start();
    lib.rescan();
    const qint64 rescanCall = t.elapsed();
    QVERIFY(QTest::qWaitFor([&] { return lib.waitIdle(20); }, 600000));
    QTest::qWait(3000);
    rows << Row{QStringLiteral("library rescan (until idle %1 ms)").arg(t.elapsed()), rescanCall, s.end()};
    t.start();
    const QList<SharedFile> list = lib.sharedFiles();
    rows << Row{QStringLiteral("Library::sharedFiles() (one push's list)"), t.elapsed(), t.elapsed()};
    QCOMPARE(list.size(), files);
    const QList<SharedFile> again = lib.sharedFiles();   // the next push's list (a list of its own)

    // ---- the Shared page's model, every row
    {
        ui::SharedFilesModel model;
        s.begin();
        t.start();
        model.setContent(lib.folders(), lib.files(), lib.unsharedPaths());
        const qint64 call = t.elapsed();
        QTest::qWait(500);
        rows << Row{QStringLiteral("Shared page model setContent (folders(), files(), unsharedPaths())"), call, s.end()};
    }

    // ---- each network: the first list, then the same list again (a rescan's push); started, on the loopback only
    struct Net {
        QString name;
        std::function<NetworkPlugin *()> make;
    };
    const QList<Net> nets{
        {QStringLiteral("BitTorrent"), [] { return createBitTorrentPlugin(); }},
        {QStringLiteral("eD2k + Kad"), [] { return nullptr; }},
        {QStringLiteral("ed3k"), [] { return createEd3kPlugin(); }},
        {QStringLiteral("Gnutella"), [] { return createGnutellaPlugin(); }},
        {QStringLiteral("Soulseek"), [] { return createSoulseekPlugin(); }},
        {QStringLiteral("OctoMX network"), [] { return createOverlayPlugin(); }},
    };
    for (const Net &n : nets) {
        QList<NetworkPlugin *> made;
        if (n.name.startsWith(QLatin1String("eD2k"))) made = createEd2kPlugins();
        else made << n.make();
        SimpleSettings ps;
        ps.setValue(QString(keys::connection::BindInterface), QStringLiteral("127.0.0.1"));
        ps.setValue(QString(keys::connection::Upnp), false);
        ps.setValue(QString(keys::connection::NatPmp), false);
        ps.setValue(QString(keys::bt::Dht), false);
        ps.setValue(QString(keys::bt::Lsd), false);
        const QString profile = dir.filePath(QStringLiteral("net-") + QString::number(qHash(n.name)));
        QDir().mkpath(profile);
        for (NetworkPlugin *p : made) {
            PluginContext ctx;
            ctx.settings = &ps;
            ctx.library = &lib;
            ctx.profileDir = profile;
            ctx.dataDir = profile + QLatin1Char('/') + QString::number(int(p->net()));
            ctx.clientName = QStringLiteral("OctoMX");
            ctx.clientVersion = QStringLiteral(MX_VERSION_STRING);
            p->init(ctx);
            p->start();
        }
        QTest::qWait(1500);
        for (int pass = 0; pass < 2; ++pass) {
            s.begin();
            qint64 call = 0;
            for (NetworkPlugin *p : std::as_const(made)) {
                if (!(p->capabilities() & NetworkPlugin::CanServe)) continue;
                t.start();
                p->setSharedFiles(pass == 0 ? list : again);   // (a push: one list for every network)
                call += t.elapsed();
            }
            QTest::qWait(5000);
            rows << Row{n.name + (pass == 0 ? QStringLiteral(": setSharedFiles, the first list") : QStringLiteral(": setSharedFiles, the same list again")),
                        call, s.end()};
        }
        for (NetworkPlugin *p : std::as_const(made)) p->stop();
        QTest::qWait(500);
        qDeleteAll(made);
    }

    qInfo("%d files; the window's thread, step by step (ms):", files);
    for (const Row &r : std::as_const(rows))
        qInfo("  %-90s call %6lld   longest stand-still %6lld", qPrintable(r.step), r.callMs, r.longest);
    // 250 ms is the aim on a quiet machine (about 180 here); the bound held is wider: beside other suites (-j4) the same
    // start measured 307 ms, most of it the profile database's sync in start()
    QVERIFY2(rows.at(0).longest < 1000, qPrintable(QStringLiteral("the library's start stood the event loop still %1 ms").arg(rows.at(0).longest)));
    QVERIFY2(rows.at(1).longest < 1000, qPrintable(QStringLiteral("a rescan stood the event loop still %1 ms").arg(rows.at(1).longest)));
    lib.stop(5000);
    db.close();
}

QTEST_MAIN(TstStart48k)
#include "tst_start_48k.moc"

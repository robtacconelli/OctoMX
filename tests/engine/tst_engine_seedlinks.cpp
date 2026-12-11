// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX engine test [iss-9]: the shared files seeded as torrents (bt/seedLibrary) are linked with the
// library's hashes (HashLinksDao) with one lookup per file. Going through the library's whole list for
// every seeded file made adding a library of N files cost N * N; the test counts the library entries that
// were gone through instead of timing it.
#include <QtTest/QtTest>

#include "core/dao.h"
#include "engine_env.h"

using namespace mx;
using namespace mx::etest;

namespace {
// the bt plugin's event object has seedReady(path, id) (BitTorrentEvents); the engine connects it by name
class SeedEvents : public TorrentEvents {
    Q_OBJECT
public:
    using TorrentEvents::TorrentEvents;
signals:
    void seedReady(const QString &path, const QString &id);
};

class SeedBackend : public FakeTorrentBackend {
public:
    SeedEvents *seeds = new SeedEvents(this);
    QObject *torrentEvents() override { return seeds; }
};
} // namespace

class TstEngineSeedLinks : public QObject {
    Q_OBJECT
private slots:
    void linkingTheLibraryLooksUpEachFile()
    {
        const int n = 300;
        Env env(QStringLiteral("seedlinks"), true);
        const QString dir = env.root + QStringLiteral("/lib");
        QDir().mkpath(dir);
        for (int i = 0; i < n; ++i) {
            QFile f(QStringLiteral("%1/file%2.bin").arg(dir).arg(i, 4, 10, QLatin1Char('0')));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(QByteArray(3000 + i, char(i & 0x7f)) + QByteArray::number(i));
        }
        SeedBackend be;
        env.engineUp(&be);
        env.library->addFolder(dir, true);
        QVERIFY(env.library->waitIdle(120000));
        const QList<SharedFile> files = env.library->files();
        QCOMPARE(int(files.size()), n);

        const qint64 before = env.library->entriesListed();
        QHash<QString, QByteArray> btih;
        for (const SharedFile &f : files) {
            const QByteArray id = QCryptographicHash::hash(f.path.toUtf8(), QCryptographicHash::Sha1);
            btih.insert(f.path, id);
            emit be.seeds->seedReady(f.path, QString::fromLatin1(id.toHex()));
        }
        const qint64 listed = env.library->entriesListed() - before;
        qInfo("%d seeded files: %lld library entries gone through (one list per file: %d)", n, static_cast<long long>(listed), n * n);
        QVERIFY2(listed <= n, qPrintable(QString::number(listed)));

        // and every one of them is linked: its info-hash leads to its other hashes
        HashLinksDao links(env.db.get());
        for (const SharedFile &f : files) {
            FileHashes h;
            h.btih = btih.value(f.path);
            const FileHashes all = links.expand(h);
            QCOMPARE(all.ed2k, f.hashes.ed2k);
            QCOMPARE(all.sha1, f.hashes.sha1);
        }
    }
};

QTEST_GUILESS_MAIN(TstEngineSeedLinks)
#include "tst_engine_seedlinks.moc"

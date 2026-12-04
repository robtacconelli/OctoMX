// SPDX-License-Identifier: GPL-3.0-or-later
// Soulseek: packing, frames, obfuscation, the parsers of what other users send (also damaged and
// hostile input), what others see of the shared files, the pace of searches.
#include "slsk_plugin_impl.h"
#include "slsk_proto.h"
#include "slsk_shares.h"

#include <QtCore/QRandomGenerator>
#include <QtTest/QTest>

using namespace mx::slsk;

namespace {
mx::SharedFile shared(const QString &path, qint64 size)
{
    mx::SharedFile f;
    f.path = path;
    f.name = path.section(QLatin1Char('/'), -1);
    f.size = size;
    f.hashes.sha1 = QCryptographicHash::hash(path.toUtf8(), QCryptographicHash::Sha1);
    f.hashed = true;
    return f;
}

QByteArray answer(const QString &user, quint32 token, const QList<QPair<QString, qint64>> &files)
{
    Writer w;
    w.str(user).u32(token).u32(quint32(files.size()));
    for (const auto &f : files) writeFile(w, f.first.toUtf8(), shared(f.first, f.second));
    w.u8(1).u32(500000).u32(3).u32(0).u32(0);
    return w.d;
}

qint64 any(quint32) { return 1 << 20; }
}

class TestSoulseekUnit : public QObject {
    Q_OBJECT
private slots:
    void packing()
    {
        Writer w;
        w.u8(7).u32(0x01020304).u64(1234567890123ull).str(QStringLiteral("b\u00fcck"));
        QCOMPARE(w.d.left(5).toHex(), QByteArray("0704030201"));
        Reader r(w.d);
        QCOMPARE(int(r.u8()), 7);
        QCOMPARE(r.u32(), 0x01020304u);
        QCOMPARE(r.u64(), 1234567890123ull);
        bool latin = true;
        QCOMPARE(r.str(100, &latin), QStringLiteral("b\u00fcck"));
        QVERIFY(!latin && r.ok() && r.atEnd());
        QCOMPARE(int(r.u8()), 0);
        QVERIFY(!r.ok());
        // a length beyond the data, or beyond the limit, allocates nothing and fails
        const QByteArray longLen = Writer().u32(0xfffffff0u).d + "abc";
        Reader bad(longLen);
        QVERIFY(bad.bytes().isEmpty() && !bad.ok());
        const QByteArray ten = Writer().str(QByteArray(10, 'x')).d;
        Reader lim(ten);
        QVERIFY(lim.bytes(9).isEmpty() && !lim.ok());
        // Latin-1 names of older programs go back as they came
        const QByteArray old = Writer().str(QByteArray("caf\xe9")).d;
        Reader l(old);
        const QString s = l.str(100, &latin);
        QVERIFY(latin);
        QCOMPARE(encodePath(s, true), QByteArray("caf\xe9"));
    }

    void obfuscation()
    {
        // the example of the protocol documentation
        const QByteArray plain = QByteArray::fromHex("0800000079000000e8030000");
        const QByteArray wire = QByteArray::fromHex("1494ee4a2028dd952850ba2b4aa37457");
        QCOMPARE(deobfuscate(wire), plain);
        QCOMPARE(obfuscate(plain, 0x4aee9414u), wire);
        for (int n = 0; n < 200; ++n) {
            const QByteArray d(n, char(n));
            QCOMPARE(deobfuscate(obfuscate(d)), d);
        }
        QVERIFY(deobfuscate("abc").isEmpty());
    }

    void frames()
    {
        for (const bool obf : {false, true}) {
            QByteArray wire;
            for (int i = 0; i < 20; ++i) {
                const QByteArray f = frame32(quint32(i), QByteArray(i * 7, 'a'));
                wire += obf ? obfuscate(f) : f;
            }
            for (int step : {1, 3, 1000000}) {   // however the bytes come in
                FrameReader fr;
                fr.setObfuscated(obf);
                int got = 0;
                for (int at = 0; at < wire.size(); at += step) {
                    fr.feed(wire.mid(at, step));
                    QByteArray m;
                    while (fr.next(4, any, &m) == FrameReader::Frame) {
                        Reader r(m);
                        QCOMPARE(int(r.u32()), got);
                        QCOMPARE(m.size(), 4 + got * 7);
                        ++got;
                    }
                }
                QCOMPARE(got, 20);
                QCOMPARE(fr.buffered(), 0);
            }
            // too long for its kind, or shorter than its code
            FrameReader fr;
            fr.setObfuscated(obf);
            QByteArray f = Writer().u32(0x7fffffff).u32(9).d;
            fr.feed(obf ? obfuscate(f) : f);
            QByteArray m;
            QCOMPARE(fr.next(4, any, &m), FrameReader::Bad);
            FrameReader sh;
            sh.setObfuscated(obf);
            f = Writer().u32(1).d + "x";
            sh.feed(obf ? obfuscate(f) : f);
            QCOMPARE(sh.next(4, any, &m), FrameReader::Bad);
        }
    }

    void searchAnswers()
    {
        SearchResponse a;
        QVERIFY(parseSearchResponse(deflateZ(answer(QStringLiteral("bob"), 77, {{QStringLiteral("Films\\Big Buck Bunny.mkv"), 276000000},
                                                                               {QStringLiteral("x\\y.txt"), 5}})), &a));
        QCOMPARE(a.user, QStringLiteral("bob"));
        QCOMPARE(a.token, 77u);
        QCOMPARE(a.files.size(), 2);
        QCOMPARE(a.files.first().path, QStringLiteral("Films\\Big Buck Bunny.mkv"));
        QCOMPARE(a.files.first().size, qint64(276000000));
        QVERIFY(a.slotFree);
        QCOMPARE(a.queue, 3u);
        QCOMPARE(baseName(a.files.first().path), QStringLiteral("Big Buck Bunny.mkv"));
        // a size no file has is left out
        Writer w;
        w.str(QStringLiteral("bob")).u32(1).u32(1).u8(1).str(QStringLiteral("a")).u64(~0ull).str(QByteArray()).u32(0).u8(0).u32(0).u32(0);
        SearchResponse b;
        QVERIFY(parseSearchResponse(deflateZ(w.d), &b));
        QVERIFY(b.files.isEmpty());
    }

    // whatever comes in: no crash, no endless loop, no large allocation
    void hostileInput()
    {
        QRandomGenerator g(4711);
        const QByteArray good = answer(QStringLiteral("bob"), 1, {{QStringLiteral("a\\b.mp3"), 1000}, {QStringLiteral("c\\d.mp3"), 2000}});
        for (int i = 0; i < 4000; ++i) {
            QByteArray d = good;
            for (int k = g.bounded(1, 6); k > 0; --k) d[g.bounded(int(d.size()))] = char(g.generate());
            if (i % 3 == 0) d.truncate(g.bounded(int(d.size())));
            SearchResponse a;
            parseSearchResponse(deflateZ(d), &a);
            QVERIFY(a.files.size() <= 2000);
            QList<File> f;
            parseShares(deflateZ(d), &f);
            UserInfo u;
            parseUserInfo(d, &u);
            QByteArray z = deflateZ(good);
            z[g.bounded(int(z.size()))] = char(g.generate());
            SearchResponse c;
            parseSearchResponse(z, &c);
            FrameReader fr;
            fr.setObfuscated(i & 1);
            fr.feed(d);
            QByteArray m;
            for (int n = 0; n < 1000 && fr.next(i & 2 ? 4 : 1, any, &m) == FrameReader::Frame; ++n) {}
        }
        // counts that promise four thousand million entries
        SearchResponse a;
        QVERIFY(!parseSearchResponse(deflateZ(Writer().str(QStringLiteral("b")).u32(1).u32(0xffffffffu).d), &a));
        QList<File> f;
        QVERIFY(!parseShares(deflateZ(Writer().u32(0xffffffffu).d), &f));
        QVERIFY(!parseShares(deflateZ(Writer().u32(1).str(QStringLiteral("x")).u32(0xffffffffu).d), &f));
        // a small message that grows without end
        QByteArray out;
        QVERIFY(!inflateZ(deflateZ(QByteArray(50 << 20, '\0')), 1 << 20, &out));
        QVERIFY(out.isEmpty());
        QVERIFY(!inflateZ("not zlib", 1000, &out));
        QVERIFY(!inflateZ(QByteArray(), 1000, &out));
    }

    void sharedFilesOfOurs()
    {
        ShareIndex x;
        mx::SharedFile noHash = shared(QStringLiteral("/disk1/Music/Live/new.mp3"), 10);
        noHash.hashes = mx::FileHashes();
        x.set({shared(QStringLiteral("/disk1/Music/Live/song one.mp3"), 1000), shared(QStringLiteral("/disk1/Other/Live/song one.mp3"), 2000),
               shared(QStringLiteral("/disk1/Films/Big Buck Bunny.mkv"), 3000), noHash});
        QCOMPARE(x.files(), 3);        // what cannot be read yet is neither offered nor counted
        QCOMPARE(x.folders(), 3);      // the two "Live" folders stay two
        QVERIFY(x.findFile(QStringLiteral("/disk1/Music/Live/song one.mp3")) && x.findFile(QStringLiteral("/disk1/Other/Live/song one.mp3")));
        QVERIFY(x.findFile(QStringLiteral("/disk1/Music/Live/song one.mp3"))->path.startsWith(QLatin1String("OctoMX\\Live (")));
        QVERIFY(x.find(QStringLiteral("OctoMX\\Films\\Big Buck Bunny.mkv")));
        // only names of the list: no path on the disk, no way out of the folders
        for (const char *p : {"/disk1/Music/Live/song one.mp3", "OctoMX\\Live\\..\\..\\private", "OctoMX\\Live\\../../../etc/passwd", "..\\song one.mp3",
                              "C:\\Windows\\win.ini", "", "OctoMX", "OctoMX\\Live", "OctoMX\\Live\\song one.mp3\\", "octomx\\live\\song one.mp3"})
            QVERIFY2(!x.find(QString::fromLatin1(p)), p);
        QList<File> f;
        QVERIFY(parseShares(x.sharesMessage(), &f));
        QCOMPARE(f.size(), 3);
        for (const File &e : std::as_const(f)) QVERIFY2(!e.path.contains(QLatin1String("disk1")) && x.find(e.path), qPrintable(e.path));
        // searches of others
        QCOMPARE(x.search(QStringLiteral("SONG one"), 10, {}).size(), 2);
        QCOMPARE(x.search(QStringLiteral("song one"), 1, {}).size(), 1);
        QCOMPARE(x.search(QStringLiteral("bunny buck -song"), 10, {}).size(), 1);
        QCOMPARE(x.search(QStringLiteral("song -one"), 10, {}).size(), 0);
        QCOMPARE(x.search(QStringLiteral("song"), 10, {QStringLiteral("Song ONE")}).size(), 0);   // the server's excluded phrases
        QCOMPARE(x.search(QStringLiteral("octomx"), 10, {}).size(), 0);
        QCOMPARE(x.search(QStringLiteral("o"), 10, {}).size(), 0);
        QCOMPARE(x.search(QStringLiteral("-song"), 10, {}).size(), 0);
        QCOMPARE(x.search(QString(), 10, {}).size(), 0);
    }

    void names()
    {
        QVERIFY(validUserName(QStringLiteral("Quill_233")));
        for (const char *n : {"", " a", "a ", "1234567890123456789012345678901", "a\tb"}) QVERIFY(!validUserName(QString::fromLatin1(n)));
        QVERIFY(!validUserName(QStringLiteral("J\u00fcrgen")));
        QCOMPARE(searchText(QStringLiteral("  Big.Buck-Bunny  -trailer (2008) ")), QStringLiteral("big buck bunny -trailer 2008"));
        QCOMPARE(searchText(QStringLiteral("- / *")), QString());
    }

    // never more searches than the server takes: 34 within 220 seconds shut a client out
    void searchPace()
    {
        SearchPace p;
        int in220 = 0;
        for (qint64 t = 0; t < 220000; t += 100) if (p.take(t)) ++in220;
        QVERIFY2(in220 >= 25 && in220 < 34, qPrintable(QString::number(in220)));
        SearchPace q;
        for (int i = 0; i < q.burst; ++i) QVERIFY(q.take(1000));
        QVERIFY(!q.take(1000));
        const qint64 w = q.waitMs(1000);
        QVERIFY(w > 0 && !q.take(1000 + w / 2) && q.take(1000 + w));
    }
};

QTEST_GUILESS_MAIN(TestSoulseekUnit)
#include "tst_soulseek_unit.moc"

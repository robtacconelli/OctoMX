// SPDX-License-Identifier: GPL-3.0-or-later
// [i2p-1] The I2P router as a program of its own: started with I2P, stopped with it, gone with OctoMX
// however that ends. This program plays the router (--router) and the OctoMX that is killed (--owner).
#include "fake_sam.h"

#include "mx/i2p.h"
#include "mx/net_policy.h"
#include "mx/settings_keys.h"
#include "mx/simple_settings.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QElapsedTimer>
#include <QtCore/QProcess>
#include <QtCore/QThread>
#include <QtTest/QtTest>

#include <cstdio>
#include <iostream>
#include <string>

namespace k = mx::keys;

static QByteArray readAll(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}
static void append(const char *line)
{
    QFile f(QStringLiteral("seen.txt"));
    if (f.open(QIODevice::Append)) f.write(QByteArray(line) + '\n');
}

// the part octomx-i2p plays: reads its options, tells its state, ends with stdin ([i2p-3] or, hung, never)
static int router(bool hung, bool old = false)
{
    std::string line;
    append("start");
    while (std::getline(std::cin, line) && !line.empty() && line != "\r") append(line.c_str());
    if (old)   // [limit-617] r2 an octomx-i2p of before 6.17: passed= only
        std::puts("sam 4321\nstate routers=90 in=3 out=3 transit=0 online=1 clock=ok net=ok passed=300");
    else
        std::puts("sam 4321\nstate routers=90 in=3 out=3 transit=0 online=1 clock=ok net=ok passed=300 received=1000 sent=2000");
    std::fflush(stdout);
    while (hung) {
        append("beat");
        QThread::msleep(50);
    }
    while (std::getline(std::cin, line)) {
        append(line.c_str());
        if (line.rfind("bandwidth 99", 0) == 0) return 7;   // "crash"
    }
    append("end");
    return 0;
}

static void prepare(const QString &dir)
{
    QDir().mkpath(dir + QStringLiteral("/i2p"));
    QFile::remove(dir + QStringLiteral("/i2p/seen.txt"));
}

static int owner(const QString &dir)
{
    mx::SimpleSettings s;
    s.setValue(QString(k::i2p::Enabled), true);
    mx::I2p i2p(&s, dir);
    i2p.setProgram(QCoreApplication::applicationFilePath(), {QStringLiteral("--router")});
    i2p.setActive(true);
    QObject::connect(&i2p, &mx::I2p::changed, [&] {
        if (i2p.ready()) {
            std::puts("ready");
            std::fflush(stdout);
        }
    });
    return QCoreApplication::exec();
}

class TstI2pRouter : public QObject {
    Q_OBJECT
    QString m_dir;
    QByteArray seen() const { return readAll(m_dir + QStringLiteral("/i2p/seen.txt")).replace("\r", ""); }
    void setUp(mx::I2p &i) { i.setProgram(QCoreApplication::applicationFilePath(), {QStringLiteral("--router")}); }
private slots:
    void init()
    {
        m_dir = QCoreApplication::applicationDirPath() + QStringLiteral("/i2p-router-test");
        QDir(m_dir).removeRecursively();
        prepare(m_dir);
    }
    void cleanupTestCase() { QDir(m_dir).removeRecursively(); }

    void startsStopsAndRestarts()
    {
        mx::SimpleSettings s;
        mx::I2p i(&s, m_dir);
        setUp(i);
        i.setActive(true);
        QTest::qWait(500);
        QCOMPARE(i.routerPid(), qint64(0));   // off by default
        QVERIFY(seen().isEmpty());
        s.setValue(QString(k::i2p::Enabled), true);
        QTRY_VERIFY(i.ready());
        QCOMPARE(i.samPort(), quint16(4321));
        QCOMPARE(i.samHost(), QStringLiteral("127.0.0.1"));
        QCOMPARE(i.routerTraffic().received, 1000);   // [limit-617] its bytes, as it says them
        QVERIFY(i.routerTraffic().inOut);
        s.setValue(QString(k::i2p::Enabled), false);
        QTRY_COMPARE(i.status().state, mx::I2pStatus::Off);
        QTRY_VERIFY(seen().endsWith("end\n"));
        s.setValue(QString(k::i2p::Enabled), true);
        QTRY_VERIFY(i.ready());
        QCOMPARE(i.routerTraffic().received, 2000);   // [limit-617] the first router's and the second one's
        QCOMPARE(i.routerTraffic().sent, 4000);
        QCOMPARE(i.routerTraffic().passed, 600);
        // it ends by itself: told, and started again
        s.setValue(QString(k::i2p::PassKBps), 99);
        QTRY_COMPARE(i.status().state, mx::I2pStatus::Error);
        QCOMPARE(i.samPort(), quint16(0));
        s.setValue(QString(k::i2p::PassKBps), 32);
        QTRY_VERIFY_WITH_TIMEOUT(i.ready(), 15000);
        i.setActive(false);   // the networks are disconnected
        QTRY_COMPARE(i.status().state, mx::I2pStatus::Off);
        QCOMPARE(i.routerPid(), qint64(0));
    }

    void optionsAndLimits()
    {
        mx::SimpleSettings s;
        s.setValue(QString(k::i2p::Enabled), true);
        s.setValue(QString(k::i2p::PassTraffic), false);
        s.setValue(QString(k::i2p::PassKBps), 40);
        s.setValue(QString(k::connection::BindInterface), QStringLiteral("127.0.0.1"));
        mx::I2p i(&s, m_dir);
        setUp(i);
        i.setActive(true);
        QTRY_VERIFY(i.ready());
        QVERIFY2(seen().contains("notransit\nbandwidth=40\n"), seen().constData());
        QVERIFY(seen().contains("address4=127.0.0.1\n"));
        s.setValue(QString(k::i2p::PassTraffic), true);
        QTRY_VERIFY(seen().contains("transit on\nbandwidth 40\n"));
        // a proxy: TCP through it only, its password not on a command line
        s.setValue(QString(k::connection::BindInterface), QString());
        s.setValue(QString(k::connection::ProxyType), QStringLiteral("http"));
        s.setValue(QString(k::connection::ProxyHost), QStringLiteral("192.0.2.1"));
        s.setValue(QString(k::connection::ProxyPort), 8080);
        s.setValue(QString(k::connection::ProxyAuth), true);
        s.setValue(QString(k::connection::ProxyUser), QStringLiteral("u"));
        s.setValue(QString(k::connection::ProxyPassword), QStringLiteral("p"));
        QTRY_VERIFY2(seen().contains("ssu2.enabled=false\nntcp2.proxy=http://u:p@192.0.2.1:8080\n"), seen().constData());
        s.setValue(QString(k::i2p::PassTraffic), false);
        const QString real = mx::I2p::programPath();   // the real router understands every one of them
        if (QFileInfo(real).exists()) {
            s.setValue(QString(k::connection::BindInterface), QStringLiteral("127.0.0.1"));
            QProcess p;
            p.start(real, {QStringLiteral("--check")});
            QVERIFY(p.waitForStarted(20000));
            p.write(i.routerOptions().join(QLatin1Char('\n')).toUtf8() + "\n\n");
            QVERIFY(p.waitForFinished(30000));
            const QByteArray said = p.readAllStandardOutput() + p.readAllStandardError();
            QVERIFY2(said.contains("options ok") && i.routerOptions().size() >= 8, said.constData());
            s.setValue(QString(k::connection::BindInterface), QString());
        }
        // an adapter that is not there: nothing runs
        s.setValue(QString(k::connection::ProxyType), QStringLiteral("none"));
        s.setValue(QString(k::connection::BindInterface), QStringLiteral("no-such-adapter"));
        QTRY_COMPARE(i.status().state, mx::I2pStatus::Error);
        QCOMPARE(i.routerPid(), qint64(0));
    }

    void ownRouter()
    {
        i2ptest::FakeSam sam;
        mx::SimpleSettings s;
        s.setValue(QString(k::i2p::Enabled), true);
        s.setValue(QString(k::i2p::OwnRouter), sam.address());
        mx::I2p i(&s, m_dir);
        setUp(i);
        i.setActive(true);
        QTRY_VERIFY(i.ready());
        QCOMPARE(i.samPort(), sam.port());
        QVERIFY(seen().isEmpty());   // the one of OctoMX does not run
        s.setValue(QString(k::i2p::OwnRouter), QStringLiteral("127.0.0.1:1"));
        QTRY_COMPARE_WITH_TIMEOUT(i.status().state, mx::I2pStatus::Error, 60000);   // Windows tries for a while
    }

    // OctoMX is killed: the router ends by itself
    // [i2p-3] closing with a router that hangs: endRouter() kills it after its grace, before the networks end
    // [limit-617] r2 an older router says passed= only: its in and out are not known (the traffic line says nothing of
    // them), not 0
    void olderRouterWithoutInOut()
    {
        mx::SimpleSettings s;
        mx::I2p i(&s, m_dir);
        i.setProgram(QCoreApplication::applicationFilePath(), {QStringLiteral("--router-old")});
        i.setActive(true);
        QVERIFY(!i.routerTraffic().ran && !i.routerTraffic().running);   // [limit-617] r3 none ran yet
        s.setValue(QString(k::i2p::Enabled), true);
        QTRY_VERIFY(i.ready());
        QTRY_COMPARE(i.routerTraffic().passed, 300);
        QVERIFY(!i.routerTraffic().inOut);
        QVERIFY(i.routerTraffic().ran && i.routerTraffic().running);   // [limit-617] r3
        i.setActive(false);
        QTRY_COMPARE(i.status().state, mx::I2pStatus::Off);
        QVERIFY(!i.routerTraffic().inOut);   // the router that ended: still not known
        QVERIFY(i.routerTraffic().ran && !i.routerTraffic().running);   // [limit-617] r3 stopped after it ran
    }

    // [limit-617] r3 an older router after a newer one: the sums of in and out would lack its bytes, so they are no
    // longer said (r2 kept them once a run had said them); a newer one after it does not bring them back
    void olderRouterAfterNewer()
    {
        mx::SimpleSettings s;
        mx::I2p i(&s, m_dir);
        setUp(i);
        i.setActive(true);
        s.setValue(QString(k::i2p::Enabled), true);
        QTRY_VERIFY(i.ready());
        QTRY_VERIFY(i.routerTraffic().inOut);
        s.setValue(QString(k::i2p::Enabled), false);
        QTRY_COMPARE(i.status().state, mx::I2pStatus::Off);
        QVERIFY(i.routerTraffic().inOut);   // the newer one that ended
        i.setProgram(QCoreApplication::applicationFilePath(), {QStringLiteral("--router-old")});
        s.setValue(QString(k::i2p::Enabled), true);
        QTRY_VERIFY(i.ready());
        QTRY_COMPARE(i.routerTraffic().passed, 600);
        QVERIFY(!i.routerTraffic().inOut);   // the older one runs
        s.setValue(QString(k::i2p::Enabled), false);
        QTRY_COMPARE(i.status().state, mx::I2pStatus::Off);
        QVERIFY(!i.routerTraffic().inOut);   // and ended
        setUp(i);
        s.setValue(QString(k::i2p::Enabled), true);
        QTRY_VERIFY(i.ready());
        QTRY_COMPARE(i.routerTraffic().passed, 900);
        QVERIFY(!i.routerTraffic().inOut);   // the older run is still in the sums
        i.setActive(false);
        QTRY_COMPARE(i.status().state, mx::I2pStatus::Off);
    }

    void hungRouterIsKilled()
    {
        mx::SimpleSettings s;
        s.setValue(QString(k::i2p::Enabled), true);
        mx::I2p i(&s, m_dir);
        i.setProgram(QCoreApplication::applicationFilePath(), {QStringLiteral("--router-hung")});
        i.setActive(true);
        QTRY_VERIFY(i.ready());
        QTRY_VERIFY(seen().contains("beat"));
        i.setActive(false);   // NetworkManager::stopAll()
        QElapsedTimer t;
        t.start();
        i.endRouter(500);
        QVERIFY2(t.elapsed() < 2500, qPrintable(QString::number(t.elapsed())));
        const QByteArray then = seen();
        QTest::qWait(500);
        QCOMPARE(seen(), then);   // it beats no more
    }

    void noOrphan()
    {
        QProcess p;
        p.start(QCoreApplication::applicationFilePath(), {QStringLiteral("--owner"), m_dir});
        QVERIFY(p.waitForReadyRead(15000));
        QCOMPARE(p.readAll().trimmed(), QByteArray("ready"));
        QVERIFY(!seen().contains("end"));
        p.kill();
        QVERIFY(p.waitForFinished(5000));
        QTRY_VERIFY_WITH_TIMEOUT(seen().endsWith("end\n"), 10000);
    }
};

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (app.arguments().contains(QStringLiteral("--router"))) return router(false);
    if (app.arguments().contains(QStringLiteral("--router-hung"))) return router(true);
    if (app.arguments().contains(QStringLiteral("--router-old"))) return router(false, true);   // [limit-617] r2
    if (app.arguments().value(1) == QLatin1String("--owner")) return owner(app.arguments().value(2));
    TstI2pRouter t;
    return QTest::qExec(&t, argc, argv);
}
#include "tst_i2p_router.moc"

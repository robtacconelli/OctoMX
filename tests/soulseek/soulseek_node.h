// SPDX-License-Identifier: GPL-3.0-or-later
// Soulseek tests: one user: settings, shared files and the plugin.
#pragma once

#include "../gnutella/test_support.h"
#include "fake_server.h"
#include "slsk_plugin_impl.h"

#include "mx/settings_keys.h"
#include "mx/soulseek_account.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QRandomGenerator>
#include <QtTest/QTest>

namespace slsktest {

// Counts what moves, and paces uploads to upBps when that is set (a user with a slow line)
struct PacedLimiter : gnuttest::CountingLimiter {
    int upBps = 0;
    double tokens = 0;
    QElapsedTimer clock;
    qint64 acquire(Dir d, qint64 bytes) override
    {
        if (d != Up || upBps <= 0) return bytes;
        if (!clock.isValid()) clock.start();
        tokens = qMin<double>(upBps / 10.0, tokens + double(clock.restart()) * upBps / 1000.0);
        const qint64 n = qMin<qint64>(bytes, qint64(tokens));
        tokens -= double(n);
        return n;
    }
};

struct Node {
    gnuttest::MemSettings settings;
    gnuttest::FileLibrary library;
    PacedLimiter limiter;
    SoulseekPlugin plugin;
    QString dir;

    Node(const QString &name, const FakeServer &server, const QString &password = QStringLiteral("pass-one"))
    {
        dir = QDir::fromNativeSeparators(QCoreApplication::applicationDirPath()) + QStringLiteral("/soulseek-test-data/")
              + QCoreApplication::applicationName() + QLatin1Char('-') + name;   // ctest runs the programs at the same time
        QDir(dir).removeRecursively();
        QDir().mkpath(dir);
        namespace k = mx::keys;
        settings.setValue(k::soulseek::UserName, name);
        settings.setValue(k::soulseek::Password, password);
        settings.setValue(k::soulseek::Server, server.address());
        confirm();
        settings.setValue(k::transfers::MaxUploads, 4);
        settings.setValue(k::transfers::MaxUploadsPerUser, 2);
        settings.setValue(k::messages::AllowBrowse, QStringLiteral("everyone"));
        plugin.timing.reconnectBaseMs = 300;
        plugin.timing.queueFirstAskMs = 200;
        plugin.timing.queueAskMs = 1500;
        plugin.timing.requeueMs = 300;
        plugin.timing.searchMs = 3000;
        plugin.init(gnuttest::makeContext(&settings, &library, &limiter, dir));
    }
    // what the Log In button does before it starts the network
    void confirm()
    {
        namespace k = mx::keys;
        settings.setValue(k::soulseek::Confirmed, mx::soulseekAccountMark(settings.s(k::soulseek::UserName), settings.s(k::soulseek::Password),
                                                                          settings.s(k::soulseek::Server)));
    }
    QString addFile(const QString &rel, const QByteArray &data)
    {
        const QString p = dir + QStringLiteral("/share/") + rel;
        QDir().mkpath(QFileInfo(p).path());
        if (!gnuttest::writeFile(p, data)) return QString();
        library.addFile(p);
        return p;
    }
    void share() { plugin.setSharedFiles(library.sharedFiles()); }
    bool up(int ms = 8000)
    {
        plugin.start();
        return QTest::qWaitFor([this] { return plugin.loggedIn(); }, ms);
    }
};

} // namespace slsktest

// SPDX-License-Identifier: GPL-3.0-or-later
// The tests' Soulseek server as a program, to try OctoMX by hand without the real network:
//   soulseek_server            prints its address; enter it in Settings, Soulseek, Server
#include "fake_server.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QTimer>

#include <cstdio>

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    slsktest::FakeServer s;
    if (!s.start()) return 1;
    std::printf("%s\n", qPrintable(s.address()));
    std::fflush(stdout);
    QTimer t;
    qsizetype seen = 0;
    QObject::connect(&t, &QTimer::timeout, [&] {
        for (; seen < s.logins.size(); ++seen) std::printf("login: %s\n", qPrintable(s.logins.at(seen)));
        std::fflush(stdout);
    });
    t.start(500);
    return app.exec();
}

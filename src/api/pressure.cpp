// SPDX-License-Identifier: GPL-3.0-or-later
#include "mx/pressure.h"

#include <QtCore/QElapsedTimer>
#include <QtCore/QList>
#include <QtCore/QStringList>

#include <cstdio>
#include <mutex>

namespace mx::pressure {

namespace {
#if defined(Q_OS_LINUX)
QByteArray readSmall(const char *path)
{
    // procfs: one read (QFile is too slow for the few hundred bytes read once a second)
    FILE *f = std::fopen(path, "re");
    if (!f) return {};
    char buf[512];
    const size_t n = std::fread(buf, 1, sizeof buf, f);
    std::fclose(f);
    return QByteArray(buf, qsizetype(n));
}
#endif

QString figure(double v) { return QString::number(v, 'f', 2); }
} // namespace

Psi parse(const QByteArray &text)
{
    Psi p;
    for (const QByteArray &l : text.split('\n')) {
        const QList<QByteArray> w = l.split(' ');
        if (w.size() < 3 || !w[1].startsWith("avg10=") || !w[2].startsWith("avg60=")) continue;
        bool ok10 = false, ok60 = false;
        Line line;
        line.avg10 = w[1].mid(6).toDouble(&ok10);
        line.avg60 = w[2].mid(6).toDouble(&ok60);
        if (!ok10 || !ok60) continue;
        if (w[0] == "some") {
            p.some = line;
            p.known = true;
        } else if (w[0] == "full") {
            p.full = line;
        }
    }
    return p;
}

QString text(const Psi &p)
{
    if (!p.known) return QString();
    QStringList parts;
    parts << QStringLiteral("some %1/%2").arg(figure(p.some.avg10), figure(p.some.avg60));
    if (p.full.avg10 >= 0) parts << QStringLiteral("full %1/%2").arg(figure(p.full.avg10), figure(p.full.avg60));
    return parts.join(QStringLiteral(", "));
}

Now system()
{
#if defined(Q_OS_LINUX)
    static std::mutex mutex;
    static QElapsedTimer clock;
    static Now last;
    std::lock_guard<std::mutex> l(mutex);
    if (!clock.isValid() || clock.elapsed() >= 1000) {
        last.memory = parse(readSmall("/proc/pressure/memory"));
        last.io = parse(readSmall("/proc/pressure/io"));
        clock.start();
    }
    return last;
#else
    return {};
#endif
}

} // namespace mx::pressure

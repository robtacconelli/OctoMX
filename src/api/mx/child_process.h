// SPDX-License-Identifier: GPL-3.0-or-later
// [iss-11] L-a OctoMX: programs it starts (the I2P router, a player, the file manager, the updater, a sound
// player, ...). OctoMX raises its own open-file limit at the start (ProcessMemory::raiseFileLimit); a program
// it starts gets back the limit OctoMX was started with, set in the child before it runs. Every place that
// starts a program goes through prepare() or startDetached() here. (Windows has no such limit.)
#pragma once

#include <QtCore/QString>
#include <QtCore/QStringList>

class QProcess;

namespace mx {
// [macsafe-618] Linux and macOS: SIGPIPE ignored in the whole program, called first in main() before anything opens a
// socket: a write to a socket or pipe whose other end is gone fails (EPIPE) instead of ending the program without a
// word (the crash handler does not catch SIGPIPE). Before, only Qt did it, at its first write to a TCP socket, so the
// start and a program doing only UDP (librats' sockets carry no SO_NOSIGPIPE on macOS) were not covered. A program
// OctoMX starts gets the default back (Qt's QProcess resets it in the child, both start() and startDetached(); see
// tests/core/tst_memory_watch.cpp brokenPipe). Nothing on Windows (it has no SIGPIPE).
void ignoreBrokenPipe();
} // namespace mx

namespace mx::child {

// the soft open-file limit the program was started with (called before it is raised)
void setStartFileLimit(qint64 soft);
qint64 startFileLimit();   // -1: not raised
// the child restores the start limit before the program runs (Unix)
void prepare(QProcess *p);
// QProcess::startDetached with prepare()
bool startDetached(const QString &program, const QStringList &args = {}, const QString &workDir = QString(), qint64 *pid = nullptr);

} // namespace mx::child

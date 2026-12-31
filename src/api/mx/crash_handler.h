// SPDX-License-Identifier: GPL-3.0-or-later
// [crash-1] The crash file: when the program crashes, a small text file in the profile says what
// happened (version, system, signal or exception, uptime, the stack of the crashing thread as
// module + offset). Nothing is sent anywhere, and the file holds no memory contents, no paths, no
// names: only what the report window (mx/problem_report.h) shows at the next start.
//
// The part that runs in the crashed process allocates nothing, takes no lock of its own and uses no
// Qt: everything it needs (the file name, the version and system lines, buffers, an own stack for
// the main thread) is prepared by install(). A crash inside the handler ends that step of the report
// and the next step runs; a step that hangs is given up after some seconds. Then the crash goes to
// the system as if there were no handler: core dump, Windows Error Reporting, the macOS crash
// reporter, with the original place of the crash.
//
// Not covered: a stack overflow of a thread other than the main one (Linux and macOS: the system
// cannot call a handler there), a kill, a power cut, and crashes for which Windows ends the process
// without asking it (heap corruption found by the system, __fastfail). Those leave no file; the next
// start still says that OctoMX was not closed properly.
#pragma once

#include <QtCore/QDateTime>
#include <QtCore/QString>

namespace mx::crash {

// Call once, early, in the main thread, after the profile folder exists and this process is the only
// one on the profile. A file left by the session before is kept as crashFile(). false = no handler.
bool install(const QString &profileDir);
// The session before this one left a crash file (install() found it).
bool previousSessionCrashed();
// Where the crash file of the last crash is kept: <profile>/crash.txt (may not exist).
QString crashFile(const QString &profileDir);
// The time in the text of a crash file (invalid if there is none).
QDateTime crashTime(const QString &text);
// qFatal() (Qt's message handlers call it): Windows ends the process there without any handler, so
// the file is written first. Elsewhere qFatal() aborts and the abort is recorded.
void noteQtFatal();
// [i77-618] the system, the processor and the build id of this program, as the crash file's "build:" line has them
// (tools/crash-names.py finds the symbols by it); also in a stall report (mx/stall_watch.h)
QByteArray programBuild();

} // namespace mx::crash

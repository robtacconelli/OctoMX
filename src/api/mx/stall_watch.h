// SPDX-License-Identifier: GPL-3.0-or-later
// [i77] The window's thread that stops turning: a thread of its own looks every second whether the main thread's
// event loop ran (a timer of the main thread stamps the time). When it has not for stallMs, the log gets what every
// thread is doing at that moment, once, and again when it is still stuck after five times as long, and a line when
// it turns again with how long it stood. Only the program's own data: module + offset of each frame (the released
// program is stripped; its symbols are kept with the release), the threads' names, their state and the kernel's
// name of the wait (wchan) and the system call they are in (Linux). No paths, no memory contents.
//
// Linux: every thread's state, wchan and system call; the window's thread alone is asked for its frames by a signal
// ([i77-618]: the others get none, a signal ends a library's select() with EINTR; one that answers late writes
// nothing). macOS: the window's thread's frames. Windows (x86-64): the instruction the window's thread stands at,
// suspended for that moment only. A computer that slept is no stall, nor is the close (aboutToQuit): the watch stands
// down then. A look takes at most 5 s and stop() ends it at once. The build line names the program for
// tools/crash-names.py (docs/RELEASE.md: reading a stall report).
#pragma once

namespace mx::stallwatch {

// Call once in the main thread, after the log handler is installed and with a running event loop to come.
void start(int stallMs = 20000);
// Before the end of the program (the event loop stopped turning on purpose): the thread ends.
void stop();
// Reports written since start() (tests).
int reports();
// [i77-618] the program closes (QCoreApplication::aboutToQuit calls it too): no report from now on, a slow close is no stall
void closing();
// [i77-618] answers of a thread to the look that came when nobody waited for them (given up, or another thread's): they
// wrote nothing. Tests (Linux, macOS; Windows: 0)
int lateAnswers();

} // namespace mx::stallwatch

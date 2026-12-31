// SPDX-License-Identifier: GPL-3.0-or-later
// [pub-618] What the system says of how much programs wait for memory and for the disks (Linux's pressure stall
// information, /proc/pressure/memory and /proc/pressure/io). One reader for all who ask: the memory line of the log
// and of the problem report (core/memory_watch), the disk control's "memory is short" (mx/disk_load.h) and the
// hashing gate's back-off (mx/hash_gate.h). Elsewhere, and on a kernel without it, nothing is known.
#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QString>

namespace mx::pressure {

struct Line {
    double avg10 = -1;   // percent of the last 10 s; -1: not told
    double avg60 = -1;
};

struct Psi {
    bool known = false;  // the file was there and had a "some" line
    Line some;           // at least one task waited
    Line full;           // every task that wanted to run waited (not for the CPU, nor for memory on old kernels)
};

struct Now {
    Psi memory;
    Psi io;
};

// "some avg10=0.12 avg60=0.05 avg300=0.00 total=1\nfull avg10=..." of a pressure file (also a cgroup's)
Psi parse(const QByteArray &text);
// "some 0.12/0.05, full 0.10/0.03" (avg10/avg60), as the memory line has shown it since [iss-11]; empty: not known
QString text(const Psi &p);
// The system's figures now: read at most once a second, the same answer for every caller in that second.
// Thread-safe.
Now system();

} // namespace mx::pressure

// SPDX-License-Identifier: GPL-3.0-or-later
// [hashkeep-618] Issues 63, 64, 73: when a file of the library that was hashed is read again.
//
// The owner's rule: a file already hashed is not read again, also after a restart, another mount point or drive letter,
// a time zone or daylight-saving change; its SIZE decides. "Filemtime can be used, but we must be sure that OS will not
// mess up": a time is believed changed by the SYSTEM only when the system explains it for a whole shared folder at once.
//  1. A size that differs from the record: read again. Size and time the same: the record (as before).
//  2. The same size, a time that is not in the future and less than stillMs old (2 minutes): still changing (another
//     program writes it): not offered, not read, until it has been still that long; then read in full.
//  3. The same size, another time: read in full (as before 6.18), unless the file's shared folder as a whole shows one
//     transformation T of a system (settleFolder): a step by whole quarter hours up to 26 h (a time zone or daylight
//     saving on a volume that keeps local times: FAT on Windows), a cut or rounding to a coarser
//     unit (whole seconds down or up; even seconds down or up: FAT), or a step and a cut together (FAT with local times).
//     The times are compared in milliseconds (what is below one does not show). T is the system's for the folder only if
//      (a) at least kQuorum of its recorded files that kept their size changed by exactly T;
//      (b) a step: none of those files kept its exact time (a real time zone step moves every file of the volume);
//          a pure cut or rounding: every file that kept its time is already on that unit;
//      (c) the files with any other change are at most kOthersPercent of them (those are read in full).
//      (d) the VOLUME explains it (where that cannot be told: read). A step: the folder's volume is local (not a
//          network one) and Windows reads its times as local ones (FAT, FAT12, FAT16, FAT32 by the volume's own type
//          name: localTimeVolume), and the step is exactly the UTC offset when the record was taken minus the one now
//          (not zero; a FAT time is local time L, read as UTC = L - the offset of the moment it is read, so a growing
//          offset moves every time back); a record without its offset cannot tell. Not on exFAT (its times carry
//          their own UTC offset where the writer set it: no shift then, a shift where it did not), not on Linux (the
//          kernel applies its own zone, sys_tz, or the mount's tz/time_offset, not the C library's offset, and keeps it
//          until a reboot) nor macOS (msdos: the same question): cannot tell, read. A cut or rounding: the folder's volume is not
//          the one of the last complete scan (another stable identity, or the same one under another file system type:
//          a copy to another disk, another driver); the same volume cannot have changed its precision (a cut time is a
//          write that put the time back), and a volume not noted yet, or whose identity is not a stable one, cannot
//          tell. Known: a periodic job on a FAT volume whose run falls exactly on a daylight-saving change is taken
//          once; its next run is read (the step is no offset change any more).
//     Then the files that show T take the new time without a reading; every other file of the folder whose time
//     differs is read in full. A folder with fewer such files, or that fails (b), (c) or (d): all of them read in full.
//  4. A file not found by its path is a moved file when a record whose own path is gone (or whose folder is away) has
//     its size and its name with the same time (or a time T explains by its folder's quorum), or has its size and exact
//     time and is the only one of them on each side (a rename), or is the very same file by its identity (a linked
//     parent: the same device and inode, or volume and file id) with the same size and time. The record follows it,
//     nothing is read. Name and size with another time: read in full (repacks and archives of a fixed part size share
//     names and sizes).
// Pure decisions here; Library (core/library.cpp) asks them on the scan's thread and does the reading.
#pragma once

#include <QtCore/QList>
#include <QtCore/QPair>
#include <QtCore/QString>
#include <QtCore/QStringList>

#include <functional>

namespace mx::hashkeep {

inline constexpr qint64 kStepMs = 15 * 60 * 1000;               // time zones are whole quarter hours
inline constexpr int kMaxSteps = 26 * 4;                        // UTC-12 to UTC+14
inline constexpr int kQuorum = 3;                               // files of one shared folder that show T
inline constexpr int kOthersPercent = 5;                        // other changes a folder that shows T may have
inline constexpr int kNoOffset = -2147483647 - 1;               // a record without the UTC offset of its reading

// what the record says of a file, what the disk says now
struct Known {
    qint64 size = 0;
    qint64 mtimeMs = 0;
};
struct Seen {
    qint64 size = 0;
    qint64 mtimeMs = 0;
};

enum class Verdict { Same, TimeDiffers, Rehash, StillChanging };
enum class Why {
    None,
    Size,       // Rehash: the size changed
    Time,       // read in full: another time, not its folder's system transformation
    Changing,   // StillChanging
    Shift,      // its folder's system transformation: a step by whole quarter hours (and maybe a cut)
    Cut,        // its folder's system transformation: a cut or rounding to whole or even seconds
};
// rules 1 and 2 for one file found at its own path (nowMs: the wall clock now; stillMs: how long a file must have been
// still); TimeDiffers: rule 3 decides, for its whole folder
Verdict verdict(const Known &k, const Seen &s, qint64 nowMs, qint64 stillMs);

// a system's transformation of a time: `steps` quarter hours added, then a cut (up: rounded up) to `unitMs` (0: none)
struct Transform {
    int steps = 0;
    int unitMs = 0;
    bool up = false;
    bool any() const { return steps != 0 || unitMs != 0; }
    qint64 apply(qint64 ms) const;
    bool operator==(const Transform &o) const { return steps == o.steps && unitMs == o.unitMs && up == o.up; }
};
// every transformation that turns `oldMs` into `newMs` (none when they are equal)
QList<Transform> transformsOf(qint64 oldMs, qint64 newMs);

// rule 3 for one shared folder: the times (record, now) of its recorded files that kept their size, seen in one scan
struct Quorum {
    Transform t;            // the transformation most of its changed files show (none: no file changed)
    bool adopted = false;
    int files = 0;          // recorded files that kept their size
    int showed = 0;         // ... changed by exactly t
    int kept = 0;           // ... kept their exact time
    int others = 0;         // ... changed otherwise
    QString folder;         // the shared folder (Library sets it; for the log)
    QString volume;         // (d) for the log: what the volume said
    Why why() const { return t.steps != 0 ? Why::Shift : Why::Cut; }
};
Quorum settleFolder(const QList<QPair<qint64, qint64>> &times);

// rule 3 (d): what a shared folder's volume is: its file system type (QStorageInfo) and its identity: on Linux and macOS
// storageRootOf's ("uuid:..." the file system's UUID, "fsid:..." a device number, not stable), on Windows the volume
// serial ("serial:..."); "" none
enum class System { Windows, Linux, Mac, Other };
#if defined(Q_OS_WIN)
constexpr System kThisSystem = System::Windows;
#elif defined(Q_OS_LINUX)
constexpr System kThisSystem = System::Linux;
#elif defined(Q_OS_MACOS)
constexpr System kThisSystem = System::Mac;
#else
constexpr System kThisSystem = System::Other;
#endif
struct Volume {
    QString type;
    QString identity;
    bool remote = false;   // a network volume (Windows: a remote drive or a UNC path)
    System system = kThisSystem;   // the system that reads it (tests: another one); not part of the note
    bool operator==(const Volume &o) const { return type == o.type && identity == o.identity && remote == o.remote; }
};
bool localTimeVolume(const Volume &v);   // a local FAT volume read by Windows: its times shift with the UTC offset
bool stableIdentity(const QString &identity);   // a file system UUID or a volume serial (not a device number)
enum class VolumeChange { Changed, Same, Unknown };
VolumeChange volumeChange(const Volume &before, const Volume &now);
// a step of `steps` quarter hours is what a local-time volume shows between a record taken at UTC offset `recordS` and
// the offset now: exactly recordS - nowS (a local time read as UTC moves back as the offset grows), not zero;
// kNoOffset: cannot tell
bool offsetExplains(int steps, int nowS, int recordS);

// rule 4
struct Arrived {        // a file listed now without a record at its path
    QString path;
    QString root;       // its shared folder
    qint64 size = 0;
    qint64 mtimeMs = 0;
};
struct Vanished {       // a record whose file was not listed now
    QString path;
    Known known;
};
struct Moved {
    int vanished = -1;  // index in the vanished list, -1: none
    bool exact = false; // the same time; false: the same name and size, another time (its folder's quorum decides)
};
// roots: the shared folders (a record's own root is the one its path lies below). gone(path): the record's file is not
// there now (or its folder is away); sameFile(a, b): two paths are one file (by its identity). Both are asked only of
// records that fit. One record serves one file at most; two records that fit as well serve none; a file whose time is
// still changing is not matched (it is a new file for now)
QList<Moved> matchMoved(const QList<Arrived> &arrived, const QList<Vanished> &vanished, const QStringList &roots,
                        qint64 nowMs, qint64 stillMs, const std::function<bool(const QString &)> &gone,
                        const std::function<bool(const QString &, const QString &)> &sameFile);

// what a scan and the readings after it decided, for the one line per round in the log
struct Counts {
    int shifted = 0;       // time taken: its folder's step by quarter hours
    int cut = 0;           // time taken: its folder's cut to whole or even seconds
    int moved = 0;         // record followed the file
    int reread = 0;        // read again in full for a time or a size (with a record)
    int changing = 0;      // still changing: waits
    int folders = 0;       // shared folders whose changed times showed one transformation: taken as the system's
    int refused = 0;       // ... not taken (too few files, a file kept its time, too many other changes)
    int showed = 0, kept = 0;   // in the folders not taken: files that showed it, files that kept their time
    bool any() const { return shifted || cut || moved || reread || changing || folders || refused; }
    void add(const Counts &o);
    void add(const Quorum &q);
};
QString countsLine(const Counts &c);
// one folder's verdict (numbers only: no path)
QString quorumLine(const Quorum &q);
const char *whyText(Why why);

} // namespace mx::hashkeep

// SPDX-License-Identifier: GPL-3.0-or-later
// [hash-1] What the library's hashing threads ask between two blocks of a file: may they go on, and how
// long does the disk rest first. Paused by the user, held back while a finished download's own hashes are
// computed, slower while downloads run or a torrent is checked (never stopped by those: hashing the
// shares always goes on), and not faster than the user's limit. Thread-safe, no Qt event loop needed.
// [hash-612] And not faster than the disk allows while other programs use it or memory is short: one
// DiskLoad per disk, stepped in pace() at most twice a second while something is read (no thread, no timer,
// no work while nothing is read). [hash-612c] Only with setByDisk(true) (library/hashByDisk, off by default in
// 6.12 until a real Windows has shown it right): off, no DiskLoad is made and the system is asked nothing; the
// pacing is that of 6.11, and asked jobs (Verify File) are held by nothing.
#pragma once

#include "mx/disk_load.h"
#include "mx/pressure.h"

#include <QtCore/QString>
#include <QtCore/QtGlobal>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace mx {

// [pub-618] Issue 78: reading the shares for hours on a computer whose programs wait for memory makes every page that
// comes back from the disk slower. What the system says of it (mx/pressure.h, Linux; elsewhere and on a kernel without
// the pressure files nothing changes) holds the background reading back, by MEMORY pressure only:
//   Slow   memory "some" avg10 above 10 %: a rest of at least 4 times the work after each block (at most 5 s). Left
//          again only below 7 %
//   Stand  memory "some" avg10 above 40 %: nothing is read, the file closed (HashGate::mustWait, as a pause), until it is
//          under 10 %. Never longer than 10 minutes in a row: then a minute of work at the Slow pace, so that a computer
//          always under pressure still gets its library read
// Round 3: not the disks' pressure. Linux counts io "full" when tasks wait for the disk and none runs: on a computer
// that does nothing else our own reader waiting for its next block is enough, and it held itself back for good (2.2
// times slower on an 80 MB/s disk) or flipped on and off. Our own reading, with its pages dropped behind it, does not
// raise the memory figure (measured in a 300 MB memory limit: none).
// Asked at most once a second. One log line when an episode begins; the line of its end only after 60 s without
// pressure (a figure that hovers at a threshold gives two lines, not hundreds).
// Under ctest (MX_GATE_PRESSURE=0, CMakeLists.txt) the system is not asked: no test depends on the load of its computer.
class PressureHold {
public:
    enum class Level { None, Slow, Stand };
    using Source = std::function<pressure::Now()>;
    using Clock = std::function<qint64()>;      // milliseconds, steady
    static constexpr double kSlowMemory = 10, kCalmMemory = 7;
    static constexpr double kStandMemory = 40, kStandEndMemory = 10;
    static constexpr qint64 kStandMaxMs = 10LL * 60 * 1000;
    static constexpr qint64 kSliceMs = 60LL * 1000;
    static constexpr qint64 kAskEveryMs = 1000;
    static constexpr qint64 kQuietEndMs = 60LL * 1000;   // an episode ends after this long without pressure

    explicit PressureHold(Source source = {}, Clock clock = {});   // empty: the system's (pressure::system())
    // the level now; *log: a line to write when an episode began or ended
    Level level(QString *log = nullptr);
    static qint64 restUs(Level level, qint64 workUs);

private:
    Source m_source;
    Clock m_clock;
    Level m_level = Level::None;
    bool m_standing = false;                    // above 40 % and not yet under 10 % (also during a slice of work)
    qint64 m_askedMs = -1;
    qint64 m_heldSinceMs = 0;
    qint64 m_standSinceMs = 0;                  // the stand in a row now began (after the last slice)
    qint64 m_sliceUntilMs = -1;
    qint64 m_stoodMs = 0;                       // stood still in this episode, for the log
    qint64 m_stoodFromMs = -1;
    bool m_episode = false;                     // its start line written, its end line not yet
    qint64 m_calmSinceMs = -1;                  // no pressure since (in an episode)
};

class HashGate {
public:
    enum class Load { None, Downloads, Check };
    // One file being hashed. prompt = somebody waits for its hashes (a download just finished): it
    // neither pauses nor rests, also when it was started as a file of the shares.
    // last = torrents built of the shared files (bt/seedLibrary): they wait until the library has read all
    // of its own, so that only one of the two reads the disk.
    // asked = the user waits for it (Verify File): no pause, no rest, not the user's hashing limit; only what
    // the disk allows (others, memory) holds it back, and only with setByDisk(true).
    struct Job {
        explicit Job(bool last = false, bool asked = false) : last(last), asked(asked) {}
        std::atomic<bool> prompt{false};
        std::atomic<bool> cancelled{false};
        const bool last;
        const bool asked;
        mutable std::atomic<int> disk{-1};       // [hash-612] what onFile() found; -1 = none (no disk control)
        mutable QString path;                    // [hash-612c] the file of onFile(), under the gate's lock: its
                                                 // disk is looked up when the control is switched on meanwhile
        mutable QString turnDisk;                // [pub-618] review 3: the disk of a last job's file (its turn), under
                                                 // the gate's lock; "" = not known
        mutable bool turnFree = false;           // [pub-618] that disk is known to have no heads (ssd, nvme): no turn
    };

    HashGate();
    ~HashGate();

    void setPaused(bool on);                     // the user's pause
    void setLimit(qint64 bytesPerSec);           // 0 = none; one limit for all threads together
    void setLoad(Load load);                     // what the download engine is doing
    void setPromptJobs(int n);                   // finished downloads being hashed right now
    void setBulkJobs(int n);                     // shared files the library reads now or still has to read
    void promote(Job &job);                      // it became prompt
    void cancel(Job &job);                       // only this job: its waits return false
    void cancel();                               // the program ends: every wait returns false
    void reset();                                // ... and starts again (Library::start)

    // [hash-612c] the control by the disk (off: as 6.11). Switched while jobs read: a job finds its disk at its
    // next block, a job that waits for its disk goes on at once when it is switched off
    void setByDisk(bool on);
    bool byDisk() const;
    // [hash-612] the job reads this file from now on: with the control on, the disk below it is looked up (once
    // per file system); off, only the path is kept
    void onFile(const Job &job, const QString &path);
    // [hash-614] as onFile() for a job of one file, unless setPath() gave it a path already (its file was renamed
    // before the job began): the path it reads
    QString startFile(const Job &job, const QString &path);
    // a disk read in the last 3 s gives way now (others, memory, slow): the hashing note says so
    bool diskBusy() const;
    void setSystem(std::shared_ptr<DiskSystem> system);   // tests: a fake disk and clock (before any onFile)
    qint64 diskRate(const Job &job) const;               // tests: bytes a second, 0 = no limit of the disk's
    DiskLoad::State diskState(const Job &job) const;     // tests
    int diskCount() const;                               // tests: controllers made (0 while the control was off)
    // tests: what the last pace() that let its job go on waited for; every deadline counted from its start, in us
    // (0: that deadline did not apply), and how long it really took
    struct Waited {
        qint64 restUs = 0, limitUs = 0, diskUs = 0, holdUs = 0;
        qint64 untilUs = 0;     // the latest of them: what it waited for
        qint64 tookUs = 0;      // from its start until it let the job go on (the clock's oversleep is in here)
        qint64 diskRate = 0;    // the disk's rate it used (bytes a second), 0 = none
        int waits = 0;          // how often it waited on the condition variable
        qint64 pressureUs = 0;  // [pub-618] the rest the pressure asked (Slow); 0 = none
        bool stood = false;     // [pub-618] it stood still for the pressure (Stand: wait(), the file closed)
    };
    Waited lastWait() const;
    // [pub-618] tests: the pressure figures and their clock (a fake); empty source: none known
    void setPressure(PressureHold::Source source, PressureHold::Clock clock = {});
    // [pub-618] round 3: the background reading is held back by the pressure now (Slow or Stand), for the status; and
    // what is called (under the gate's lock: post, do not wait) when that changes. Empty: nothing
    bool pressureHeld() const { return m_pressureLevel.load() != int(PressureHold::Level::None); }
    void setOnPressureHeld(std::function<void()> changed);

    // [hash-614] A rename on the disk (Rename... of a download): until release(), every job whose file (onFile) is at or
    // under `path` stands still (mustWait, also prompt and asked jobs: on Windows a file that is read cannot be renamed),
    // a job resting after a block goes on to close it at once, and no mx::background::Reader opens a file there. The
    // caller waits for background::openUnder(path) to be 0. A file renamed meanwhile is read on under its new name
    // when its owner says so with setPath() before the release (the library does: Library::renamePaths).
    quint64 hold(const QString &path);
    void release(quint64 token);
    void setPath(const Job &job, const QString &path);
    QString pathOf(const Job &job) const;        // the file of onFile() or setPath(); empty before onFile()

    // [pub-618] Long reads of the shares after the library's own (the `last` jobs: torrents of the shared files, ed3k's
    // BLAKE3 trees) take turns by FILE, not by block: two of them at once made a hard disk seek between two files at
    // every block (issue 79: ed3k read a tree for every ten torrents). A last job that reads takes the turn (onFile,
    // pace, wait); another one stands still (mustWait) until fileDone() of the one that has it, or until that one has
    // read kTurnSlice in its turn while another waits (a very big file does not hold the other for hours), or has
    // touched the gate for kTurnStale (a job that ended without fileDone). The turn goes to the one waiting longest.
    // Prompt and asked jobs, and the library's own, never wait for it.
    // Review 3: one turn PER DISK (DiskSystem::diskOf: the whole disk below the file system). A disk known to have no
    // heads (kind ssd or nvme: Linux /sys/block/<disk>/queue/rotational, Windows the seek penalty of the disk, macOS
    // the medium type of the storage driver) has no turn: both read at once, as before. Unknown (a USB disk, a
    // network share, a pool of several disks, a file not found): turns, the safe side for a hard disk.
    static constexpr qint64 kTurnSlice = 1024LL * 1024 * 1024;
    static constexpr qint64 kTurnStaleUs = 30LL * 1000 * 1000;
    void fileDone(const Job &job);               // also the end of its reader's place (setReaders)
    bool hasTurn(const Job &job) const;          // tests

    // [onereader-618] ONE number for all the background reading: the library's own hashing, the ed3k trees and the
    // torrents of library seeds read at most n files at the same moment, all disks together (library/hashThreads,
    // default 1: one file at a time, also on a disk without heads). A background job (neither prompt nor asked) that
    // has no place stands still (mustWait: its file closed, no memory held) until one is free. The places go:
    //   - to the library's own pass first: as many places as the library can use (its files to read, setBulkJobs, at
    //     most n) are its own; a last job reads only in a place the library leaves free, and gives its place up at its
    //     next block when the library's pass begins and has none (with n = 1: never beside the library's pass)
    //   - then first come first served, by file: in the order the jobs began to wait (a job that skips the line, at
    //     its first mustWait, comes after all of those that wait and could go)
    // A place is taken by the mustWait() that says "go", kept while the job reads its file, and given back by
    // fileDone(), cancel(job), promote(), by a job that waits for the library or its disk's turn, or after kTurnStale
    // without a word from its job. A job that stands still for everybody (the pause, a finished download hashed, the
    // memory pressure) keeps its place: the others stand still too, and it goes on first. Never counted and never made to
    // wait for a place: prompt jobs (a finished download's hashes) and asked ones (Verify File, a recheck).
    void setReaders(int n);
    int readersNow() const;                      // tests: places taken
    int readersWaiting() const;                  // tests: jobs in wait() for a place, or for anything else

    // True while the job has to stand still: the caller closes the file and calls wait().
    bool mustWait(const Job &job) const;
    bool wait(const Job &job);                   // until it may go on; false = cancelled
    // After a block of `bytes` that took workUs to read and hash, readUs of it waiting for the disk:
    // rests as long as it must. False = cancelled.
    bool pace(const Job &job, qint64 bytes, qint64 workUs, qint64 readUs);

    // The rest after a block. The disk gets at least as much time for others as this read took; while
    // downloads run hashing works a quarter of the time, during a check a tenth. At most 5 seconds, so
    // a slow disk does not stop it.
    static qint64 restUs(Load load, qint64 workUs, qint64 readUs);

private:
    struct Disk;
    bool mustWaitLocked(const Job &job) const;
    void stepDisk(std::unique_lock<std::mutex> &l, Disk &d);
    int attach(std::unique_lock<std::mutex> &l, const QString &path);   // the disk's index; lock held on return

    mutable std::mutex m_mutex;
    std::condition_variable m_cond;
    bool m_paused = false;
    bool m_cancelled = false;
    int m_promptJobs = 0;
    int m_bulkJobs = 0;
    Load m_load = Load::None;
    qint64 m_limit = 0;
    qint64 m_freeAtUs = 0;                       // the speed limit: when the bytes so far are paid for
    bool m_byDisk = false;
    Waited m_lastWait;
    std::shared_ptr<DiskSystem> m_system;
    std::vector<std::unique_ptr<Disk>> m_disks;  // index = Job::disk; never shrinks while the gate lives
    // [pub-618] the turn of the long reads, one per disk: its jobs compared, never followed (a job may be gone)
    struct Turn {
        const Job *job = nullptr;
        qint64 bytes = 0;
        qint64 touchUs = 0;
        std::vector<const Job *> queue;          // last jobs in wait() for this disk, longest first
    };
    bool turnTakenLocked(const Job &job) const;
    void takeTurnLocked(const Job &job);
    void passTurnLocked(Turn &turn);
    void dropTurnsLocked(const Job &job);        // passes every turn the job has
    PressureHold m_pressure;                     // [pub-618]
    std::atomic<int> m_pressureLevel{0};         // its last level (PressureHold::Level)
    std::function<void()> m_onPressureHeld;
    void askPressureLocked(const Job &job);      // the level again (once a second), for a job it holds back
    std::map<QString, Turn> m_turns;             // by Job::turnDisk
    // [onereader-618] the readers' places: jobs compared; followed only while they are in wait() (alive)
    struct Place {
        const Job *job = nullptr;
        qint64 touchUs = 0;
        bool last = false;                       // a last job's (else the library's own pass)
    };
    int m_readers = 1;
    mutable std::vector<Place> m_places;         // taken by mustWaitLocked() (the "go" it answers)
    std::vector<const Job *> m_line;             // background jobs in wait(), in the order they came
    bool placeBarredLocked(const Job &job) const;   // no place for it now; takes a free one that is its
    bool holdsPlaceLocked(const Job &job) const;
    void dropPlaceLocked(const Job &job);
    bool yieldsLocked(const Job &job) const;     // waits for the library or its disk's turn: its place goes
    int libraryWantsLocked() const;              // places the library's pass still wants (beyond those it has)
};

} // namespace mx

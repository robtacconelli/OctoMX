// SPDX-License-Identifier: GPL-3.0-or-later
// [hash-1] What the library's hashing threads ask between two blocks of a file: may they go on, and how
// long does the disk rest first. Paused by the user, held back while a finished download's own hashes are
// computed, slower while downloads run or a torrent is checked (never stopped by those: hashing the
// shares always goes on), and not faster than the user's limit. Thread-safe, no Qt event loop needed.
#pragma once

#include <QtCore/QtGlobal>

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>

namespace mx {

class HashGate {
public:
    enum class Load { None, Downloads, Check };
    // One file being hashed. prompt = somebody waits for its hashes (a download just finished): it
    // neither pauses nor rests, also when it was started as a file of the shares.
    // last = torrents built of the shared files (bt/seedLibrary): they wait until the library has read all
    // of its own, so that only one of the two reads the disk.
    struct Job {
        explicit Job(bool last = false) : last(last) {}
        std::atomic<bool> prompt{false};
        std::atomic<bool> cancelled{false};
        const bool last;
    };

    void setPaused(bool on);                     // the user's pause
    void setLimit(qint64 bytesPerSec);           // 0 = none; one limit for all threads together
    void setLoad(Load load);                     // what the download engine is doing
    void setPromptJobs(int n);                   // finished downloads being hashed right now
    void setBulkJobs(int n);                     // shared files the library reads now or still has to read
    void promote(Job &job);                      // it became prompt
    void cancel(Job &job);                       // only this job: its waits return false
    void cancel();                               // the program ends: every wait returns false
    void reset();                                // ... and starts again (Library::start)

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
    bool mustWaitLocked(const Job &job) const;

    mutable std::mutex m_mutex;
    std::condition_variable m_cond;
    bool m_paused = false;
    bool m_cancelled = false;
    int m_promptJobs = 0;
    int m_bulkJobs = 0;
    Load m_load = Load::None;
    qint64 m_limit = 0;
    qint64 m_freeAtUs = 0;                       // the speed limit: when the bytes so far are paid for
};

} // namespace mx

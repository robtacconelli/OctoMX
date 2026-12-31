// SPDX-License-Identifier: GPL-3.0-or-later
#include "mx/hash_gate.h"

#include "mx/background.h"

#include <QtCore/QLoggingCategory>

#include <algorithm>
#include <chrono>

Q_LOGGING_CATEGORY(lcHashGate, "mx.hash")

namespace mx {

namespace {
using Clock = std::chrono::steady_clock;
qint64 nowUs()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
}

constexpr qint64 LogGapMs = 30000;   // a disk whose state goes back and forth: one line in 30 s at most

QString mbs(qint64 bytesPerSec)
{
    return bytesPerSec > 0 ? QStringLiteral("%1 MB/s").arg(double(bytesPerSec) / (1024.0 * 1024.0), 0, 'f', 0)
                           : QStringLiteral("no limit of its own");
}
} // namespace

// [hash-612] one disk below the files read
struct HashGate::Disk {
    explicit Disk(const DiskSystem::Disk &info) : info(info), load(info.kind) {}
    DiskSystem::Disk info;
    DiskLoad load;
    quint64 hashed = 0;              // bytes read from it through the gate
    std::vector<double> samples;     // read time per MiB of the whole blocks since the last step
    qint64 freeAtUs = 0;             // its rate: when the bytes so far are paid for
    qint64 holdUntilUs = 0;          // [hash-612c] a look at the others while we read nothing (DiskLoad's probe)
    qint64 lastStepMs = -1;
    quint64 hashedAtStep = 0;        // `hashed` at the last step (the log: what hashing read since)
    bool stepping = false;
    // the log: what it said last and when
    DiskLoad::State logged = DiskLoad::State::Free;
    qint64 loggedMs = -1;
    int changes = 0;                 // state changes since that line
};

// ------------------------------------------------------------------------------------------- [pub-618] PressureHold
// the system's figures; MX_GATE_PRESSURE=0 (every ctest test, CMakeLists.txt): none, so that a test's pace does not
// depend on what else the computer that runs it does (rows that test the back-off bring their own, setPressure)
static pressure::Now systemPressure()
{
    static const bool off = qgetenv("MX_GATE_PRESSURE").trimmed() == "0";
    return off ? pressure::Now{} : pressure::system();
}

PressureHold::PressureHold(Source source, Clock clock)
    : m_source(source ? std::move(source) : Source(systemPressure))
    , m_clock(clock ? std::move(clock) : Clock([] { return nowUs() / 1000; }))
{
}

qint64 PressureHold::restUs(Level level, qint64 workUs)
{
    return level == Level::Slow ? std::clamp<qint64>(4 * workUs, 0, 5000000) : 0;
}

PressureHold::Level PressureHold::level(QString *log)
{
    const qint64 now = m_clock();
    if (m_askedMs >= 0 && now - m_askedMs < kAskEveryMs) return m_level;
    m_askedMs = now;
    // round 3: memory only (the disks' figure counts our own reader waiting for its blocks: see the header)
    const pressure::Now p = m_source();
    const double memory = p.memory.known ? p.memory.some.avg10 : 0;
    const Level before = m_level;
    if (m_standing && memory < kStandEndMemory) m_standing = false;
    if (!m_standing && memory > kStandMemory) {
        m_standing = true;
        m_standSinceMs = now;
        m_sliceUntilMs = -1;
    }
    Level next = Level::None;
    if (m_standing) {
        if (m_sliceUntilMs >= 0 && now >= m_sliceUntilMs) {   // the slice of work is over: standing again
            m_sliceUntilMs = -1;
            m_standSinceMs = now;
        }
        if (m_sliceUntilMs < 0 && now - m_standSinceMs >= kStandMaxMs) m_sliceUntilMs = now + kSliceMs;
        next = m_sliceUntilMs >= 0 ? Level::Slow : Level::Stand;
    } else if (memory > kSlowMemory || (before != Level::None && memory >= kCalmMemory)) {
        next = Level::Slow;
    }
    // the time stood still, for the line at the end
    if (next == Level::Stand && m_stoodFromMs < 0) m_stoodFromMs = now;
    if (next != Level::Stand && m_stoodFromMs >= 0) {
        m_stoodMs += now - m_stoodFromMs;
        m_stoodFromMs = -1;
    }
    m_level = next;
    // one start line per episode; its end line after kQuietEndMs without pressure
    if (next != Level::None) {
        m_calmSinceMs = -1;
        if (!m_episode) {
            m_episode = true;
            m_heldSinceMs = now;
            m_stoodMs = 0;
            if (log)
                *log = QStringLiteral("hashing of the shares holds back: programs wait for memory %1 % of the time (%2)")
                           .arg(QString::number(memory, 'f', 1),
                                next == Level::Stand ? QStringLiteral("it stands still until memory is under 10 %")
                                                     : QStringLiteral("it rests four times as long as it works"));
        }
    } else if (m_episode) {
        if (m_calmSinceMs < 0) m_calmSinceMs = now;
        if (now - m_calmSinceMs >= kQuietEndMs) {
            m_episode = false;
            if (log)
                *log = QStringLiteral("hashing of the shares goes on at its pace: programs wait for memory %1 % of the time (held back %2 s, of them %3 s standing still)")
                           .arg(QString::number(memory, 'f', 1), QString::number((m_calmSinceMs - m_heldSinceMs) / 1000),
                                QString::number(m_stoodMs / 1000));
        }
    }
    return m_level;
}

// ------------------------------------------------------------------------------------------- HashGate
HashGate::HashGate() = default;

void HashGate::setPressure(PressureHold::Source source, PressureHold::Clock clock)
{
    std::lock_guard<std::mutex> l(m_mutex);
    m_pressure = PressureHold(source ? std::move(source) : PressureHold::Source([] { return pressure::Now{}; }), std::move(clock));
    m_pressureLevel = int(PressureHold::Level::None);
}

void HashGate::setOnPressureHeld(std::function<void()> changed)
{
    std::lock_guard<std::mutex> l(m_mutex);
    m_onPressureHeld = std::move(changed);
}

// [pub-618] the background reading only: never a finished download's own hashes (prompt) nor Verify File (asked)
void HashGate::askPressureLocked(const Job &job)
{
    if (job.prompt || job.asked) return;
    QString line;
    const PressureHold::Level level = m_pressure.level(&line);
    if (!line.isEmpty()) qCInfo(lcHashGate).noquote() << line;
    const bool was = m_pressureLevel.load() != int(PressureHold::Level::None);
    m_pressureLevel = int(level);
    if (was != (level != PressureHold::Level::None) && m_onPressureHeld) m_onPressureHeld();   // the status says it
}
HashGate::~HashGate() = default;

void HashGate::setSystem(std::shared_ptr<DiskSystem> system)
{
    std::lock_guard<std::mutex> l(m_mutex);
    m_system = std::move(system);
}

void HashGate::setByDisk(bool on)
{
    { std::lock_guard<std::mutex> l(m_mutex); m_byDisk = on; }
    m_cond.notify_all();   // a job that waits for its disk goes on at once when it is switched off
}

bool HashGate::byDisk() const
{
    std::lock_guard<std::mutex> l(m_mutex);
    return m_byDisk;
}

void HashGate::onFile(const Job &job, const QString &path)
{
    std::unique_lock<std::mutex> l(m_mutex);
    job.path = path;
    if (job.last && !job.prompt && !job.asked) {   // [pub-618] review 3: the turn of its disk
        if (!m_system) m_system = DiskSystem::real();
        const auto sys = m_system;
        l.unlock();
        const DiskSystem::Disk info = sys->diskOf(path);   // a stat; the rest once per file system
        l.lock();
        // not found ("?") is the turn of the files not looked up (""): one line for all the unknown
        const QString key = info.key == QLatin1String("?") ? QString() : info.key;
        if (key != job.turnDisk) dropTurnsLocked(job);   // a turn on the disk of its last file
        job.turnDisk = key;
        job.turnFree = info.kind == QLatin1String("ssd") || info.kind == QLatin1String("nvme");
        if (job.turnFree) dropTurnsLocked(job);
    }
    takeTurnLocked(job);
    // [hash-612c] off: nothing is looked up and no controller is made (6.11); pace() finds the disk when the
    // control is switched on while this file is read
    job.disk = m_byDisk ? attach(l, path) : -1;
}

QString HashGate::startFile(const Job &job, const QString &path)
{
    std::unique_lock<std::mutex> l(m_mutex);
    if (job.path.isEmpty()) job.path = path;
    const QString p = job.path;
    job.disk = m_byDisk ? attach(l, p) : -1;
    return p;
}

int HashGate::attach(std::unique_lock<std::mutex> &l, const QString &path)
{
    if (!m_system) m_system = DiskSystem::real();
    const auto sys = m_system;
    l.unlock();
    const DiskSystem::Disk info = sys->diskOf(path);   // a stat, and sysfs once per file system
    l.lock();
    for (size_t i = 0; i < m_disks.size(); ++i)
        if (m_disks[i]->info.key == info.key) return int(i);
    m_disks.push_back(std::make_unique<Disk>(info));   // its line comes with its first step (stepDisk)
    return int(m_disks.size()) - 1;
}

HashGate::Waited HashGate::lastWait() const
{
    std::lock_guard<std::mutex> l(m_mutex);
    return m_lastWait;
}

int HashGate::diskCount() const
{
    std::lock_guard<std::mutex> l(m_mutex);
    return int(m_disks.size());
}

bool HashGate::diskBusy() const
{
    std::lock_guard<std::mutex> l(m_mutex);
    if (!m_byDisk || !m_system) return false;
    const qint64 now = m_system->nowMs();
    for (const auto &d : m_disks)
        if (d->load.state() != DiskLoad::State::Free && d->lastStepMs >= 0 && now - d->lastStepMs < 3000) return true;
    return false;
}

qint64 HashGate::diskRate(const Job &job) const
{
    std::lock_guard<std::mutex> l(m_mutex);
    const int i = job.disk;
    return i >= 0 && i < int(m_disks.size()) ? m_disks[size_t(i)]->load.rate() : 0;
}

DiskLoad::State HashGate::diskState(const Job &job) const
{
    std::lock_guard<std::mutex> l(m_mutex);
    const int i = job.disk;
    return i >= 0 && i < int(m_disks.size()) ? m_disks[size_t(i)]->load.state() : DiskLoad::State::Free;
}

// Called with the lock held, returns with it held; the system is asked without it (files of /proc, PDH, IOKit)
void HashGate::stepDisk(std::unique_lock<std::mutex> &l, Disk &d)
{
    d.stepping = true;
    DiskLoad::Window w;
    w.hashed = d.hashed;
    w.usPerMiB.swap(d.samples);
    const auto sys = m_system;
    const DiskSystem::Disk info = d.info;
    l.unlock();
    w.counters = sys->counters(info, &w.disk);
    w.ownKnown = sys->ownBytes(&w.ownRead, &w.ownWritten);
    w.memoryShort = sys->memoryShort();
    w.nowMs = sys->nowMs();
    l.lock();
    d.stepping = false;
    const bool first = d.lastStepMs < 0;
    const double secs = first ? 0.0 : double(w.nowMs - d.lastStepMs) / 1000.0;
    const double hashedPerSec = secs > 0 ? double(w.hashed - d.hashedAtStep) / secs : 0.0;
    d.lastStepMs = w.nowMs;
    d.hashedAtStep = w.hashed;
    const qint64 rateBefore = d.load.rate();
    if (d.load.step(w)) ++d.changes;
    if (d.load.rate() != rateBefore) {   // the new rate counts from now, also for those waiting already
        d.freeAtUs = 0;
        m_cond.notify_all();
    }
    const QString disk = info.kind + (info.scheduler.isEmpty() ? QString() : QStringLiteral(", scheduler ") + info.scheduler);
    QString line;
    if (first) {
        // [hash-612] one line when hashing first reads a disk, for a problem report (no names, no paths): what kind
        // of disk, and whether the two figures the controller compares are there. Own byte counts that are all 0
        // after the program has started are no counts (a system that only pretends: our reads would look like
        // another program's)
        const bool own = w.ownKnown && w.ownRead + w.ownWritten > 0;
        line = QStringLiteral("hashing reads a disk (%1): disk counters %2, own byte counts %3, %4, starts at %5")
                   .arg(disk, w.counters ? QStringLiteral("yes") : QStringLiteral("no"),
                        own ? QStringLiteral("yes") : QStringLiteral("no"),
                        w.counters ? QStringLiteral("other programs are seen in them")
                                   : QStringLiteral("judged by its own read time"),
                        mbs(d.load.rate()));
    }
    // one line when the state changed, not one a step; a state that goes back and forth: at most one in 30 s
    if (d.load.state() != d.logged && (d.loggedMs < 0 || w.nowMs - d.loggedMs >= LogGapMs)) {
        const char *why = "";
        switch (d.load.state()) {
        case DiskLoad::State::Free: why = "the disk is free again"; break;
        case DiskLoad::State::Others: why = "other programs use the disk"; break;
        case DiskLoad::State::Memory: why = "memory is short"; break;
        case DiskLoad::State::Slow: why = "the disk answers slower than before"; break;
        }
        // with "others": what was seen of them and what hashing read in that half second, so that a report can tell
        // other programs from our own reads taken for theirs (then the two figures are about the same)
        const QString seen = d.load.state() == DiskLoad::State::Others
            ? QStringLiteral(" (others read %1 MB/s, write %2 MB/s, %3 operations/s; hashing read %4 MB/s)")
                  .arg(d.load.othersRead() / DiskLoad::MiB, 0, 'f', 0).arg(d.load.othersWritten() / DiskLoad::MiB, 0, 'f', 0)
                  .arg(d.load.othersOps(), 0, 'f', 0).arg(hashedPerSec / DiskLoad::MiB, 0, 'f', 0)
            : d.load.state() == DiskLoad::State::Free && d.load.follow() > 0
            // [hash-612c] a follower (a virus scanner): the owner's check on Windows looks for this
            ? QStringLiteral(" (others read along with hashing, about %1 % of what it reads: not a reason to slow down)")
                  .arg(d.load.follow() * 100, 0, 'f', 0)
            : QString();
        if (!line.isEmpty()) line += QLatin1Char('\n');
        line += QStringLiteral("hashing on a disk (%1): %2, %3%4%5")
                    .arg(disk, QLatin1String(why), mbs(d.load.rate()), seen,
                         d.changes > 1 ? QStringLiteral(" (%1 changes since the last line)").arg(d.changes) : QString());
        d.logged = d.load.state();
        d.loggedMs = w.nowMs;
        d.changes = 0;
    }
    if (!line.isEmpty()) {
        l.unlock();
        for (const QString &one : line.split(QLatin1Char('\n'))) qCInfo(lcHashGate).noquote() << one;
        l.lock();
    }
}

void HashGate::setPaused(bool on)
{
    { std::lock_guard<std::mutex> l(m_mutex); m_paused = on; }
    m_cond.notify_all();
}

void HashGate::setLimit(qint64 bytesPerSec)
{
    { std::lock_guard<std::mutex> l(m_mutex); m_limit = qMax<qint64>(0, bytesPerSec); m_freeAtUs = 0; }
    m_cond.notify_all();
}

void HashGate::setLoad(Load load)
{
    { std::lock_guard<std::mutex> l(m_mutex); m_load = load; }
    m_cond.notify_all();
}

void HashGate::setPromptJobs(int n)
{
    { std::lock_guard<std::mutex> l(m_mutex); m_promptJobs = n; }
    m_cond.notify_all();
}

void HashGate::setBulkJobs(int n)
{
    { std::lock_guard<std::mutex> l(m_mutex); if (m_bulkJobs == n) return; m_bulkJobs = n; }
    m_cond.notify_all();
}

void HashGate::cancel(Job &job)
{
    {
        std::lock_guard<std::mutex> l(m_mutex);
        job.cancelled = true;
        dropTurnsLocked(job);   // [pub-618]
        dropPlaceLocked(job);   // [onereader-618]
    }
    m_cond.notify_all();
}

void HashGate::promote(Job &job)
{
    {
        std::lock_guard<std::mutex> l(m_mutex);
        job.prompt = true;
        dropPlaceLocked(job);   // [onereader-618] a prompt job is not counted
    }
    m_cond.notify_all();
}

void HashGate::cancel()
{
    { std::lock_guard<std::mutex> l(m_mutex); m_cancelled = true; }
    m_cond.notify_all();
}

void HashGate::reset()
{
    std::lock_guard<std::mutex> l(m_mutex);
    m_cancelled = false;
    m_bulkJobs = 0;
    m_places.clear();   // [onereader-618] the jobs of before are cancelled
}

// ------------------------------------------------------------------------------------------- [onereader-618] places
void HashGate::setReaders(int n)
{
    { std::lock_guard<std::mutex> l(m_mutex); m_readers = qMax(1, n); }
    m_cond.notify_all();
}

int HashGate::readersNow() const
{
    std::lock_guard<std::mutex> l(m_mutex);
    const qint64 now = nowUs();
    return int(std::count_if(m_places.begin(), m_places.end(), [now](const Place &p) { return now - p.touchUs < kTurnStaleUs; }));
}

int HashGate::readersWaiting() const
{
    std::lock_guard<std::mutex> l(m_mutex);
    return int(m_line.size());
}

bool HashGate::holdsPlaceLocked(const Job &job) const
{
    return std::any_of(m_places.begin(), m_places.end(), [&job](const Place &p) { return p.job == &job; });
}

void HashGate::dropPlaceLocked(const Job &job)
{
    m_places.erase(std::remove_if(m_places.begin(), m_places.end(), [&job](const Place &p) { return p.job == &job; }), m_places.end());
}

int HashGate::libraryWantsLocked() const
{
    const int has = int(std::count_if(m_places.begin(), m_places.end(), [](const Place &p) { return !p.last; }));
    return qMax(0, qMin(m_bulkJobs, m_readers) - has);
}

bool HashGate::yieldsLocked(const Job &job) const
{
    if (!job.last) return false;
    if (turnTakenLocked(job)) return true;
    // the library's pass wants a place and none is free: a last job that reads gives its own
    const int free = m_readers - int(m_places.size());
    return holdsPlaceLocked(job) && libraryWantsLocked() > free;
}

bool HashGate::placeBarredLocked(const Job &job) const
{
    const qint64 now = nowUs();
    for (Place &p : m_places)
        if (p.job == &job) {
            p.touchUs = now;
            return false;
        }
    // a job that ended without a word (no fileDone): its place is free after kTurnStale
    m_places.erase(std::remove_if(m_places.begin(), m_places.end(), [now](const Place &p) { return now - p.touchUs >= kTurnStaleUs; }),
                   m_places.end());
    // the library's pass first: a last job only in a place it leaves; then first come first served, among those that
    // could go now (a last job that waits for its disk's turn keeps no place from another)
    int left = m_readers - int(m_places.size()) - (job.last ? libraryWantsLocked() : 0);
    for (const Job *j : m_line) {
        if (left <= 0) break;
        if (j == &job) break;
        if (j->cancelled || j->last != job.last || holdsPlaceLocked(*j) || (j->last && turnTakenLocked(*j))) continue;
        --left;
    }
    if (left <= 0) return true;
    m_places.push_back({&job, now, job.last});
    return false;
}

bool HashGate::mustWaitLocked(const Job &job) const
{
    // [hash-614] a rename holds its file: every job lets go of it, also one somebody waits for
    if (background::heldFile(job.path)) return true;
    if (job.prompt || job.asked) return false;
    // [pub-618] round 3: standing still for the memory is a pause: the file is closed meanwhile (askPressureLocked)
    if (m_paused || m_promptJobs > 0 || m_pressureLevel.load() == int(PressureHold::Level::Stand) || yieldsLocked(job)) return true;
    return placeBarredLocked(job);   // [onereader-618] one number for all background readers; "go" takes the place
}

// [pub-618] the turn of the long reads
bool HashGate::turnTakenLocked(const Job &job) const
{
    if (job.turnFree) return false;   // review 3: a disk without heads
    const auto it = m_turns.find(job.turnDisk);
    return it != m_turns.end() && it->second.job && it->second.job != &job && nowUs() - it->second.touchUs < kTurnStaleUs;
}

void HashGate::takeTurnLocked(const Job &job)
{
    if (!job.last || job.prompt || job.asked || job.turnFree) return;
    Turn &t = m_turns[job.turnDisk];
    if (t.job == &job) {
        t.touchUs = nowUs();
    } else if (!turnTakenLocked(job)) {
        t.job = &job;
        t.bytes = 0;
        t.touchUs = nowUs();
    }
}

void HashGate::passTurnLocked(Turn &t)
{
    // review 2: the one handed the turn stays in the line until it leaves wait() (it may still wait, for the library;
    // robbed of the turn by the stale rule meanwhile, it is still the first in the line)
    const auto next = std::find_if(t.queue.begin(), t.queue.end(), [&t](const Job *j) { return j != t.job; });
    t.job = next == t.queue.end() ? nullptr : *next;
    t.bytes = 0;
    t.touchUs = nowUs();
}

void HashGate::dropTurnsLocked(const Job &job)
{
    for (auto &kv : m_turns)
        if (kv.second.job == &job) passTurnLocked(kv.second);
}

void HashGate::fileDone(const Job &job)
{
    {
        std::lock_guard<std::mutex> l(m_mutex);
        dropTurnsLocked(job);
        dropPlaceLocked(job);   // [onereader-618]
    }
    m_cond.notify_all();
}

bool HashGate::hasTurn(const Job &job) const
{
    std::lock_guard<std::mutex> l(m_mutex);
    const auto it = m_turns.find(job.turnDisk);
    return it != m_turns.end() && it->second.job == &job;
}

quint64 HashGate::hold(const QString &path)
{
    const quint64 token = background::holdFiles(path);
    { std::lock_guard<std::mutex> l(m_mutex); }   // a job between its look and its wait sees it on waking
    m_cond.notify_all();   // a job resting after a block goes on to close its file now
    return token;
}

void HashGate::release(quint64 token)
{
    background::releaseFiles(token);
    { std::lock_guard<std::mutex> l(m_mutex); }
    m_cond.notify_all();
}

void HashGate::setPath(const Job &job, const QString &path)
{
    std::lock_guard<std::mutex> l(m_mutex);
    job.path = path;
}

QString HashGate::pathOf(const Job &job) const
{
    std::lock_guard<std::mutex> l(m_mutex);
    return job.path;
}

bool HashGate::mustWait(const Job &job) const
{
    std::lock_guard<std::mutex> l(m_mutex);
    return mustWaitLocked(job);
}

bool HashGate::wait(const Job &job)
{
    std::unique_lock<std::mutex> l(m_mutex);
    // [pub-618] a last job waits in line for the turn; it is looked at again when the one that has it went quiet
    const QString disk = job.turnDisk;   // set by onFile() on this thread, before
    if (job.last && !job.turnFree) {
        std::vector<const Job *> &queue = m_turns[disk].queue;
        if (std::find(queue.begin(), queue.end(), &job) == queue.end()) queue.push_back(&job);
    }
    // [onereader-618] in the line for a place, in the order it came (also with a place: it keeps it while everybody
    // stands still, and stays in the line if it gives it up)
    const bool background = !job.prompt && !job.asked;
    if (background && std::find(m_line.begin(), m_line.end(), &job) == m_line.end()) m_line.push_back(&job);
    askPressureLocked(job);
    bool stood = false;
    while (!(m_cancelled || job.cancelled || !mustWaitLocked(job))) {
        stood = stood || m_pressureLevel.load() == int(PressureHold::Level::Stand);
        for (Place &p : m_places)
            if (p.job == &job) p.touchUs = nowUs();      // standing still keeps its place
        if (yieldsLocked(job) && holdsPlaceLocked(job)) {   // the library's pass, or its disk's turn: the place goes
            dropPlaceLocked(job);
            m_cond.notify_all();
        }
        m_cond.wait_for(l, std::chrono::seconds(1));
        askPressureLocked(job);   // [pub-618] once a second: the end of a stand is seen within a second
    }
    m_line.erase(std::remove(m_line.begin(), m_line.end(), &job), m_line.end());
    if (stood) m_lastWait.stood = true;
    const auto it = m_turns.find(disk);
    if (it != m_turns.end()) it->second.queue.erase(std::remove(it->second.queue.begin(), it->second.queue.end(), &job), it->second.queue.end());
    const bool go = !m_cancelled && !job.cancelled;
    if (go) {
        takeTurnLocked(job);
    } else {
        dropTurnsLocked(job);
        dropPlaceLocked(job);   // [onereader-618]
        l.unlock();
        m_cond.notify_all();
    }
    return go;
}

qint64 HashGate::restUs(Load load, qint64 workUs, qint64 readUs)
{
    qint64 rest = readUs;
    if (load == Load::Downloads) rest = qMax(rest, 3 * workUs);
    else if (load == Load::Check) rest = qMax(rest, 9 * workUs);
    return std::clamp<qint64>(rest, 0, 5000000);
}

bool HashGate::pace(const Job &job, qint64 bytes, qint64 workUs, qint64 readUs)
{
    std::unique_lock<std::mutex> l(m_mutex);
    if (job.last && !job.prompt && !job.asked) {   // [pub-618] the turn of the long reads, a slice at most while another waits
        takeTurnLocked(job);
        const auto it = m_turns.find(job.turnDisk);
        if (it != m_turns.end() && it->second.job == &job && (it->second.bytes += bytes) >= kTurnSlice) {
            const std::vector<const Job *> &queue = it->second.queue;
            if (std::any_of(queue.begin(), queue.end(), [&job](const Job *j) { return j != &job; })) {
                passTurnLocked(it->second);
                m_cond.notify_all();
            }
        }
    }
    // [hash-612] the disk below: its bytes, its read times, a step at most every half second. [hash-612c] Only
    // with the control on; switched on while this file is read: its disk is found now
    if (m_byDisk && job.disk < 0 && !job.path.isEmpty()) job.disk = attach(l, job.path);
    Disk *d = m_byDisk && job.disk >= 0 && job.disk < int(m_disks.size()) ? m_disks[size_t(job.disk)].get() : nullptr;
    if (d && bytes > 0) {
        d->hashed += quint64(bytes);
        if (bytes >= (1 << 20) && readUs > 0) d->samples.push_back(double(readUs) * 1048576.0 / double(bytes));
        if (d->samples.size() > 256) d->samples.erase(d->samples.begin());
        if (!d->stepping && (d->lastStepMs < 0 || m_system->nowMs() - d->lastStepMs >= DiskLoad::StepMs)) stepDisk(l, *d);
    }
    // [hash-612c] the controller looks at the others while we read nothing: everything read through the gate
    // from this disk waits that long (except a finished download's own hashes)
    if (d) {
        const qint64 holdMs = d->load.holdUntilMs() - m_system->nowMs();
        if (holdMs > 0) d->holdUntilUs = std::max(d->holdUntilUs, nowUs() + std::min<qint64>(holdMs, 5000) * 1000);
    }
    const qint64 start = nowUs();
    qint64 paidUs = 0;
    if (m_limit > 0 && !job.prompt && !job.asked) {
        m_freeAtUs = qMax(m_freeAtUs, start - workUs) + bytes * 1000000 / m_limit;
        paidUs = m_freeAtUs;
    }
    const qint64 limitNow = m_limit;
    // what the disk allows, for everything read from it through the gate together (asked jobs too)
    const qint64 diskRate = d && !job.prompt ? d->load.rate() : 0;
    qint64 diskPaidUs = 0;
    if (diskRate > 0) {
        d->freeAtUs = qMax(d->freeAtUs, start - workUs) + bytes * 1000000 / diskRate;
        diskPaidUs = d->freeAtUs;
    }
    Waited w;   // [hash-612d] what it waits for, for the tests (lastWait)
    w.diskRate = diskRate;
    for (;;) {
        if (m_cancelled || job.cancelled) return false;
        // a pause is the caller's to handle. [hash-614b] Not for an asked job (Verify File): it never stands still, also
        // not for a rename's hold (it does not ask mustWait), so it keeps its pace under one
        askPressureLocked(job);   // [pub-618] once a second at most; Stand makes mustWait true
        if (job.prompt || (!job.asked && mustWaitLocked(job))) return true;
        // every change (a download that started or ended, another limit) is looked at again at once
        qint64 until = job.asked ? start : start + restUs(m_load, workUs, readUs);
        w.restUs = until - start;
        w.limitUs = w.diskUs = w.holdUs = w.pressureUs = 0;
        // [pub-618] the system's pressure: background reading only (never a finished download's own hashes, prompt,
        // which returned above, nor Verify File, asked). Stand: mustWait above, the caller closes the file and waits
        if (!job.asked) {
            if (m_pressureLevel.load() == int(PressureHold::Level::Slow)) {
                w.pressureUs = PressureHold::restUs(PressureHold::Level::Slow, workUs);
                until = qMax(until, start + w.pressureUs);
            }
        }
        if (limitNow > 0 && m_limit == limitNow) {
            until = qMax(until, paidUs);
            w.limitUs = paidUs - start;
        }
        // the rest after a block, the user's limit and the disk's: the latest of them, never their sum
        if (diskRate > 0 && m_byDisk && d->load.rate() == diskRate) {
            until = qMax(until, diskPaidUs);
            w.diskUs = diskPaidUs - start;
        }
        if (d && !job.prompt && m_byDisk) {
            until = qMax(until, d->holdUntilUs);
            w.holdUs = qMax<qint64>(0, d->holdUntilUs - start);
        }
        const qint64 now = nowUs();
        if (until <= now) {
            w.untilUs = until - start;
            w.tookUs = now - start;
            m_lastWait = w;
            return true;
        }
        ++w.waits;
        m_cond.wait_for(l, std::chrono::microseconds(until - now));
    }
}

} // namespace mx

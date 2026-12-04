// SPDX-License-Identifier: GPL-3.0-or-later
#include "mx/hash_gate.h"

#include <algorithm>
#include <chrono>

namespace mx {

namespace {
using Clock = std::chrono::steady_clock;
qint64 nowUs()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
}
} // namespace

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
    { std::lock_guard<std::mutex> l(m_mutex); job.cancelled = true; }
    m_cond.notify_all();
}

void HashGate::promote(Job &job)
{
    { std::lock_guard<std::mutex> l(m_mutex); job.prompt = true; }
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
}

bool HashGate::mustWaitLocked(const Job &job) const
{
    return !job.prompt && (m_paused || m_promptJobs > 0 || (job.last && m_bulkJobs > 0));
}

bool HashGate::mustWait(const Job &job) const
{
    std::lock_guard<std::mutex> l(m_mutex);
    return mustWaitLocked(job);
}

bool HashGate::wait(const Job &job)
{
    std::unique_lock<std::mutex> l(m_mutex);
    m_cond.wait(l, [&] { return m_cancelled || job.cancelled || !mustWaitLocked(job); });
    return !m_cancelled && !job.cancelled;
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
    const qint64 start = nowUs();
    qint64 paidUs = 0;
    if (m_limit > 0 && !job.prompt) {
        m_freeAtUs = qMax(m_freeAtUs, start - workUs) + bytes * 1000000 / m_limit;
        paidUs = m_freeAtUs;
    }
    const qint64 limitNow = m_limit;
    for (;;) {
        if (m_cancelled || job.cancelled) return false;
        if (job.prompt || mustWaitLocked(job)) return true;   // a pause is the caller's to handle
        // every change (a download that started or ended, another limit) is looked at again at once
        qint64 until = start + restUs(m_load, workUs, readUs);
        if (limitNow > 0 && m_limit == limitNow) until = qMax(until, paidUs);
        const qint64 now = nowUs();
        if (until <= now) return true;
        m_cond.wait_for(l, std::chrono::microseconds(until - now));
    }
}

} // namespace mx

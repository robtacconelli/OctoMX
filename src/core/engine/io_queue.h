// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX engine: serial task queues on a shared worker pool.
// Every store owns one IoQueue: its tasks (writes, reads, hashing, moves) run one after another
// on a pool thread, in submission order, so a verification task queued after a write always sees
// the written bytes. Results are posted back to a main-thread QObject with post().
#pragma once

#include <QtCore/QCoreApplication>
#include <QtCore/QMutex>
#include <QtCore/QObject>
#include <QtCore/QPointer>
#include <QtCore/QThreadPool>
#include <QtCore/QWaitCondition>

#include <atomic>
#include <deque>
#include <functional>
#include <memory>

namespace mx::engine {

class IoQueue {
public:
    explicit IoQueue(QThreadPool *pool);
    ~IoQueue();                                     // waits for the running task (not the backlog)
    IoQueue(const IoQueue &) = delete;
    IoQueue &operator=(const IoQueue &) = delete;

    void run(std::function<void()> task);           // enqueue
    int pending() const;                             // queued + running
    // Wait until everything queued so far has run (bounded). True when drained (a held queue with tasks: false at once).
    bool drain(int timeoutMs);
    // [i77b-618] a held queue takes tasks and runs none of them until release() (any thread): a part file's new store
    // waits so for the earlier store of the same file (PartStore's path gate)
    void hold();
    void release();
    // Drop tasks that have not started yet (shutdown / cancel); the running one finishes.
    void discardPending();
    // [sls-618] the pool it was made with goes while the queue stays (a part file's store let go of, held in its path gate
    // behind an older store when its engine ended without its shutdown, or after Close now): what it runs later runs on
    // `to`. Only when its pool is `from`; any thread
    void replacePool(QThreadPool *from, QThreadPool *to);
    QThreadPool *pool() const { return m_pool.load(); }
    // A shared "cancel" flag tasks may poll (set by discardPending and the destructor).
    const std::atomic<bool> *cancelFlag() const { return &m_state->cancel; }

    // Run fn on the main thread (in ctx's thread) unless ctx was destroyed meanwhile.
    template <typename F>
    static void post(QObject *ctx, F &&fn)
    {
        QPointer<QObject> guard(ctx);
        QMetaObject::invokeMethod(ctx, [guard, f = std::forward<F>(fn)]() mutable {
            if (guard) f();
        }, Qt::QueuedConnection);
    }
    // [libgo-618] the same for a task that may outlive ctx (a main-thread object): its guard made on the main thread
    // before the task, so the task never names ctx on its thread (post() makes its guard from the raw pointer there)
    template <typename T, typename F>
    static void postGuarded(const QPointer<T> &guard, F &&fn)
    {
        QMetaObject::invokeMethod(qApp, [guard, f = std::forward<F>(fn)]() mutable {
            if (guard) f();
        }, Qt::QueuedConnection);
    }

private:
    struct State {
        QMutex mutex;
        QWaitCondition idle;
        std::deque<std::function<void()>> tasks;
        bool running = false;
        bool held = false;   // [i77b-618]
        std::atomic<bool> cancel{false};
    };
    void pump(const std::shared_ptr<State> &st);
    std::atomic<QThreadPool *> m_pool;   // [sls-618] replacePool() (another thread may let the queue run meanwhile)
    std::shared_ptr<State> m_state;
};

} // namespace mx::engine

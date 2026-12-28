// SPDX-License-Identifier: GPL-3.0-or-later
#include "mx/map_run_log.h"

namespace mx {

quint64 MapSteps::keyOf(const QString &node)
{
    // FNV-1a over the UTF-16 units, then the finalizer of splitmix64 so that every bit depends on every unit. Its own
    // and not qHash with a fixed seed: Qt's hash with one seed folded 27 of 700 addresses of a test onto others
    quint64 h = 0xCBF29CE484222325ull;
    for (const QChar c : node) {
        h ^= c.unicode();
        h *= 0x100000001B3ull;
    }
    h ^= h >> 30;
    h *= 0xBF58476D1CE4E5B9ull;
    h ^= h >> 27;
    h *= 0x94D049BB133111EBull;
    return h ^ (h >> 31);
}

MapSteps::Seen *MapSteps::see(const QString &node, qint64 at, const QString &from)
{
    const quint64 key = keyOf(node);
    const auto it = m_seen.find(key);
    if (it != m_seen.end()) return &it.value();
    if (m_seen.size() >= kMaxNodes) return nullptr;   // told apart no more: counted no more
    Seen s;
    if (qsizetype(m_steps.size()) < kMapMaxSteps) {
        MapStep step;
        step.node = node;
        step.from = from;
        step.heardOf = at;
        s.at = int(m_steps.size());
        m_steps.push_back(step);
    }
    return &m_seen.insert(key, s).value();
}

MapStep *MapSteps::heard(const QString &node, qint64 at, const QString &from)
{
    Seen *s = see(node, at, from);
    return s && s->at >= 0 ? &m_steps[s->at] : nullptr;
}

MapStep *MapSteps::ask(const QString &node, qint64 at)
{
    Seen *s = see(node, at, QString());
    if (!s) return nullptr;
    if (!s->asked) {
        s->asked = true;
        ++m_asked;
        if (s->at >= 0) m_steps[s->at].asked = at;
    }
    return s->at >= 0 ? &m_steps[s->at] : nullptr;
}

MapStep *MapSteps::answer(const QString &node, qint64 at)
{
    Seen *s = see(node, at, QString());
    if (!s) return nullptr;
    if (!s->answered) {
        s->answered = true;
        ++m_answered;
        if (s->at >= 0) m_steps[s->at].answered = at;
    }
    return s->at >= 0 ? &m_steps[s->at] : nullptr;
}

MapStep *MapSteps::step(const QString &node)
{
    const auto it = m_seen.constFind(keyOf(node));
    return it == m_seen.constEnd() || it->at < 0 ? nullptr : &m_steps[it->at];
}

const MapStep *MapSteps::step(const QString &node) const
{
    const auto it = m_seen.constFind(keyOf(node));
    return it == m_seen.constEnd() || it->at < 0 ? nullptr : &m_steps.at(it->at);
}

void MapSteps::writeTo(MapRun &run) const
{
    run.steps = QList<MapStep>(m_steps.cbegin(), m_steps.cend());
    run.asked = m_asked;
    run.answered = m_answered;
    run.stepsLeftOut = leftOut();
}

MapRunLog::Entry *MapRunLog::find(const QString &id)
{
    for (Entry &e : m_runs)
        if (e.run.id == id) return &e;
    return nullptr;
}

MapRun &MapRunLog::start(const QString &id, const QString &subject, qint64 at)
{
    for (auto it = m_runs.begin(); it != m_runs.end(); ++it)
        if (it->run.id == id) {
            m_runs.erase(it);
            break;
        }
    Entry &e = m_runs.emplace_front();
    e.run.id = id;
    e.run.subject = mapText(subject);
    e.run.started = at;
    while (int(m_runs.size()) > m_keep) m_runs.pop_back();
    return m_runs.front().run;
}

MapRun *MapRunLog::run(const QString &id)
{
    Entry *e = find(id);
    return e ? &e->run : nullptr;
}

MapSteps *MapRunLog::steps(const QString &id)
{
    Entry *e = find(id);
    return e ? &e->steps : nullptr;
}

void MapRunLog::end(const QString &id, qint64 at)
{
    Entry *e = find(id);
    if (e && e->run.ended == 0) e->run.ended = qMax(at, e->run.started + 1);
}

QList<MapRun> MapRunLog::runs() const
{
    QList<MapRun> l;
    l.reserve(qsizetype(m_runs.size()));
    for (const Entry &e : m_runs) {
        MapRun r = e.run;
        e.steps.writeTo(r);
        l << r;
    }
    return l;
}

} // namespace mx

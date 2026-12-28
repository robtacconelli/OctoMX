// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] What the map of eD2k needs beyond what ServerManager keeps anyway: which server was asked for the user's last
// searches and what it brought. In memory only. The map itself: ServerManager::fillMap (ed2k_map.cpp).
// [maps-2] The searches are kept by the shared run log (mx/map_run_log.h): a server is one step of a search, however
// it was asked, and the counts are of servers.
#pragma once

#include "mx/map_run_log.h"

#include <QtCore/QStringList>

namespace mx::ed2k {

class SearchRecorder {
public:
    // `udp`: the servers to ask over UDP, in that order. A search the program makes by itself is only counted
    void begin(quint32 queryId, const QString &words, const QStringList &udp, bool background);
    void asked(quint32 queryId, const QString &server, bool tcp);
    // `sent` rows came, `fresh` of them were new to the search
    void answered(quint32 queryId, const QString &server, bool tcp, int sent, int fresh);
    void more(quint32 queryId, const QString &server);
    void done(quint32 queryId);
    void forget() { m_log.forget(); }
    QList<mx::MapRun> runs() const { return m_log.runs(); }   // the newest first
    qint64 results() const { return m_results; }

private:
    // the steps of a search that runs (and the run); null when it ended, never started or was forgotten
    mx::MapSteps *running(quint32 queryId, mx::MapRun **run = nullptr);
    mx::MapRunLog m_log;
    qint64 m_results = 0;
};

} // namespace mx::ed2k

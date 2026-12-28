// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] What the network map needs and the plugin did not keep: messages by kind, and who answered the user's last
// searches (docs/designs/network-maps/gnutella.md). In memory only. GnutellaPlugin::networkMap() is in gnut_map.cpp.
#pragma once

#include "mx/map_run_log.h"
#include "mx/maps/gnutella_map.h"
#include "mx/network_map.h"

#include <QtCore/QBitArray>
#include <QtCore/QByteArray>
#include <QtCore/QHash>
#include <QtCore/QList>
#include <QtCore/QString>

namespace mx::gnut {

// Messages of all links by kind since the start: plain numbers, counted where a link counts its totals. Shared by the
// links, so the sums stay when one closes.
struct MessageCounts {
    qint64 in[mx::gnutmap::kMessageKinds] = {}, out[mx::gnutmap::kMessageKinds] = {};   // by int(gnutmap::Message)
    static int kindOf(quint8 type);          // int(gnutmap::Message) of a MsgType
};

// [maps-3] L7: the used slots of each of the kCells parts of a search table, for Figures::cells: counted in an int, then at most
// 255 in a byte. Right for any size of table: the parts of a small table have few slots (or none: 0), those of a large one
// many (a full part says 255, it does not wrap around)
QByteArray mapCells(const QBitArray &present, int nslots);

// The user's last searches (mx::kMapUserRuns of them) with one step per user who answered. [maps-3] On MapRunLog: a user
// is counted once (answered, stepsLeftOut); past MapSteps::kMaxNodes users of one search both counts stop together and
// mean "at least", while the files of the answers are still counted (L6 of the review: mx/maps/gnutella_map.h says it).
class MapSearches {
public:
    struct Answer {
        QString user;            // SourceDesc::userId()
        QString from;            // the ultrapeer that brought it
        int hops = 0;            // as the message says
        bool firewalled = false, busy = false;
        QString program, address;
    };
    void started(quint32 id, const QString &words, qint64 now);
    // the search has gone to this many ultrapeers so far, each counted once (SearchState::sentTo): MapRun::asked
    void asked(quint32 id, int ultrapeers);
    void ended(quint32 id, qint64 now);
    // the same user again (another file, another ultrapeer) is the same step, with the shorter way
    void answered(quint32 id, const Answer &a, qint64 now);
    void addResults(quint32 id, const QString &user, int files);
    void clear();
    QList<mx::MapRun> runs() const;          // the newest first

private:
    mx::MapRunLog m_log;
    // [maps-3] by run id, of the runs in m_log: the ultrapeers are nodes of the map and no steps, so MapSteps does not
    // count them and runs() puts this number into MapRun::asked
    QHash<QString, int> m_ultrapeers;
};

} // namespace mx::gnut

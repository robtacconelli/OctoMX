// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX web module: [maps-1] what the map of the Networks page needs to be noted while it happens (private). In memory
// only: nothing of it goes to the disk or to the log, and nothing here sends a request.
// [maps-2] The user's last searches are a MapRunLog (mx/map_run_log.h), the day of an index its DayFields (day_fields.h).
#pragma once

#include <QtCore/QList>

#include "day_fields.h"
#include "mx/map_run_log.h"
#include "mx/network_map.h"

namespace mx::web {

class HitMerger;

// results, only here, also elsewhere: from the merged results of a search, into the steps; returns the run's results
int countResults(const HitMerger &merger, QList<MapStep> &steps);
int countResults(const HitMerger &merger, MapSteps &steps);   // the steps of a run while it runs

} // namespace mx::web

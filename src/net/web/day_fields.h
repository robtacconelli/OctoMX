// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX web module: [maps-1] how often an index answered and failed in the last day, for the map of the Networks page
// (private). In memory only: nothing of it goes to the disk or to the log.
#pragma once

#include "mx/maps/web_map.h"

namespace mx::web {

// In fields of 30 minutes (webmap::kFields of them, beginning at the full half hours since 1970).
class DayFields {
public:
    void note(bool ok, qint64 now);
    // the fields of the day that ends with the field of `now`, the oldest first
    webmap::Day answered(qint64 now) const { return window(m_ok, now); }
    webmap::Day failed(qint64 now) const { return window(m_bad, now); }
    qint64 last() const { return m_last; }   // [maps-3] the number of the newest field noted; -1 = none

private:
    webmap::Day window(const webmap::Day &from, qint64 now) const;
    qint64 m_last = -1;          // the number of the newest field (webmap::fieldOf)
    webmap::Day m_ok{}, m_bad{}; // ending with m_last
};

} // namespace mx::web

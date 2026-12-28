// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-2] A text of the program with its values, as a member of a network's map struct (web_map.h, http_map.h). Two are
// equal when their English is: a map in which nothing changed has to be equal to the one before.
#pragma once

#include "mx/map_limits.h"
#include "mx/typed_text.h"

namespace mx {

struct MapReason {
    TypedText text;
    bool isNull() const { return text.isNull(); }   // no reason given
    friend bool operator==(const MapReason &a, const MapReason &b) { return a.text.english() == b.text.english(); }
    friend bool operator!=(const MapReason &a, const MapReason &b) { return !(a == b); }
};

// the limits of a map (mx/map_detail.h reaches a member of this type through these two): a reason whose English does
// not follow the rule of a map's texts (too long, a character mapText drops) stays as the words of others, through it
inline bool mapOverLimits(const MapReason &r) { return !isMapText(r.text.english()); }   // too long, or against the rule
inline void mapCutToLimits(MapReason &r)
{
    if (mapOverLimits(r)) r.text = TypedText::outside(mapText(r.text.english()));
}

} // namespace mx

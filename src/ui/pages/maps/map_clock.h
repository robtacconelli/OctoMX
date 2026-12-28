// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-3] The one clock of the maps and the words of an age.
//
// The model's rule (mx/network_map.h): every time in a map is a point of the wall clock, ms since 1970, 0 = not known.
// An age is "now - time". Which now, THE RULE: NetworkView::now() is the wall clock (mapclock::wall()) while the tab is
// live, and the moment Pause was pressed while it is paused (NetworkTab::setPaused -> NetworkView::setPausedAt). At
// that moment the base draws every canvas once more with that now, and the list's tick stops: list and picture show
// the same frozen instant and no age moves until Pause is released. Not the `taken` of the map on the screen: MapHub
// passes on only a changed map, so on a quiet network `taken` can be minutes old and every age would jump back when
// Pause is pressed. Nothing else in the maps reads a clock: no QDateTime::currentMSecsSinceEpoch(), no QElapsedTimer, no
// map().taken for an age in a view.
//
// The words live here and not beside the model: mx/ (QtCore only) carries numbers, the interface says them.
#pragma once

#include <QtCore/QString>
#include <QtCore/QtGlobal>

namespace mx::ui::mapclock {

// the wall clock (QDateTime::currentMSecsSinceEpoch), or the time a test fixed
qint64 wall();
// tests: the wall clock stands at `ms` from now on; 0 = the real clock again. Rows are right by construction, not by
// how fast the machine is (a slow runner sees the same text)
void setWallForTests(qint64 ms);

// how long from `since` to `now` in the words of the Transfers page's Time Left ("44 s", "4 min 34 s", "3 h 12 min");
// empty when `since` is not known (0). A time after now (another clock) reads as 0 s
QString durationText(qint64 now, qint64 since);
// how long ago, coarse and steady, as the released lists read (the Networks page's diagnostics, CoreText): one unit only.
// "just now" below 5 s; then "%1 s ago" in steps of 5 s (5, 10 ... 55: the text changes at most every 5 s, and its
// width by one digit once); "%1 min ago" below an hour, "%1 h ago" below a day, "%1 d ago". Never "0 s ago", never two
// units. Empty when `when` is not known (0). A measured length of time (an answer time, a run) is durationText()
QString ageText(qint64 now, qint64 when);
// seconds with `places` decimals in the language's form: "2 s", "1.25 s" (an answer time, a step of an axis)
QString secondsText(qint64 ms, int places);
// the number alone, rounded: "2", "1.3" (for a sentence that has its own "%1 s")
QString secondsNumber(qint64 ms, int places);
// whole seconds from `since` to `now` for sorting; -1 when not known
qint64 ageSeconds(qint64 now, qint64 since);

} // namespace mx::ui::mapclock

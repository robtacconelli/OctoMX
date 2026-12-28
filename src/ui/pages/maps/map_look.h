// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-3] How a state of a map is drawn: a colour key and a shape (green and red look alike to some people, so a state is
// told by both). Every view writes its states as one function per state type returning a Look (view_kad.cpp lookOf):
// the picture, the legend and the list take their colour from that one place.
#pragma once

#include <QtCore/QLatin1StringView>
#include <QtGui/QColor>

namespace mx::ui::mapdraw {

enum class Shape {
    Full,          // a filled dot
    Ring,          // a round outline
    Square,        // a filled square (also the swatch of a legend entry)
    SquareRing,    // a square outline
    Line,          // a line between two places (the legend shows it as a swatch, like Square)
};

struct Look {
    QLatin1StringView colorKey;    // a key of keys::colors, for the maps one of colors/map* (settings_keys.h)
    Shape shape = Shape::Full;

    QColor color() const;          // the colour of the key in the theme now
    bool isMark() const { return !colorKey.isEmpty(); }
    friend bool operator==(const Look &a, const Look &b) { return a.colorKey == b.colorKey && a.shape == b.shape; }
    friend bool operator!=(const Look &a, const Look &b) { return !(a == b); }
};

} // namespace mx::ui::mapdraw

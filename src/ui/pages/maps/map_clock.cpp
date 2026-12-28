// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/pages/maps/map_clock.h"

#include <QtCore/QDateTime>

#include <climits>

#include "mx/typed_text.h"
#include "ui/kit/core_text.h"
#include "ui/kit/format.h"
#include "ui/pages/maps/map_words.h"

namespace mx::ui::mapclock {

namespace {
qint64 g_fixed = 0;   // tests only
constexpr qint64 kJustNowS = 5, kSecondStepS = 5;   // ageText(): "just now", then seconds in steps of 5
}

qint64 wall() { return g_fixed > 0 ? g_fixed : QDateTime::currentMSecsSinceEpoch(); }

void setWallForTests(qint64 ms) { g_fixed = ms; }

qint64 ageSeconds(qint64 now, qint64 since)
{
    return since > 0 ? qMax<qint64>(0, now - since) / 1000 : -1;
}

QString durationText(qint64 now, qint64 since)
{
    const qint64 s = ageSeconds(now, since);
    return s < 0 ? QString() : fmt::etaText(int(qMin<qint64>(s, INT_MAX)));
}

QString ageText(qint64 now, qint64 when)
{
    const qint64 s = ageSeconds(now, when);
    if (s < 0) return QString();
    //: Networks page, a map: something happened less than 5 seconds ago
    if (s < kJustNowS) return MapWords::tr("just now");
    // the texts of the released lists (CoreText: translated since 6.16)
    if (s < 60) return coreText(MX_TT("%1 s ago").num(s / kSecondStepS * kSecondStepS));
    if (s < 3600) return coreText(MX_TT("%1 min ago").num(s / 60));
    if (s < 86400) return coreText(MX_TT("%1 h ago").num(s / 3600));
    //: Networks page, a map: how many days ago something happened. %1: a number
    return MapWords::tr("%1 d ago").arg(fmt::number(s / 86400));
}

QString secondsNumber(qint64 ms, int places)
{
    return places > 0 ? QString::number(ms / 1000.0, 'f', places).replace(QLatin1Char('.'), fmt::decimalPoint())
                      : fmt::number((ms + 500) / 1000);
}

QString secondsText(qint64 ms, int places) { return words::seconds(secondsNumber(ms, places)); }

} // namespace mx::ui::mapclock

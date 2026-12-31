// SPDX-License-Identifier: GPL-3.0-or-later
// [xmas-618] The program icon changes with the season (ui/kit/icons.h: a Santa hat from 8 December to
// 6 January) also while the program runs: it is open for days, and a window system keeps the picture it
// was handed. LogoSeason looks at the local date at every local midnight, at least once an hour (a
// computer that slept, a clock that was set) and when the program becomes the active one; on the day
// the icon changes, every open window that carries the program icon gets the new one, and changed()
// tells the tray.
#pragma once

#include <QtCore/QDateTime>
#include <QtCore/QObject>
#include <QtCore/QTimer>

namespace mx::ui {

class LogoSeason : public QObject {
    Q_OBJECT
public:
    // one for the program, made at the first call (the main window makes it), gone with the application
    static LogoSeason *instance();
    // looks at the day now (the timer calls it; a test calls it after setLogoDayForTest())
    void check();
    // the time from `now` to the next look, in ms: a second after the next local midnight, an hour at most
    static int msToNextCheck(const QDateTime &now);
    // whether the icons handed out so far are the festive ones
    bool festive() const { return m_festive; }

signals:
    // the program icon of today is not the one of the last look: appIcon() and trayIcon() are new
    void changed();

private:
    explicit LogoSeason(QObject *parent);
    QTimer m_timer;
    bool m_festive = false;
};

} // namespace mx::ui

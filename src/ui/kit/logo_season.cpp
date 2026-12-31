// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/kit/logo_season.h"

#include "ui/kit/icons.h"

#include <QtCore/QPointer>
#include <QtWidgets/QApplication>
#include <QtWidgets/QWidget>

namespace mx::ui {

namespace {

// the 16 px picture of the program icon a window holds, to tell it from a window with an icon of its own
QImage small(const QIcon &icon)
{
    return icon.pixmap(QSize(16, 16), 1.0).toImage().convertToFormat(QImage::Format_ARGB32);
}

} // namespace

LogoSeason *LogoSeason::instance()
{
    static QPointer<LogoSeason> one;
    if (!one)
        one = new LogoSeason(QCoreApplication::instance());
    return one;
}

LogoSeason::LogoSeason(QObject *parent) : QObject(parent), m_festive(logoFestiveNow())
{
    m_timer.setSingleShot(true);
    m_timer.setTimerType(Qt::PreciseTimer);   // one shot an hour: the exact second after midnight costs nothing
    connect(&m_timer, &QTimer::timeout, this, &LogoSeason::check);
    if (auto *app = qobject_cast<QGuiApplication *>(QCoreApplication::instance()))
        connect(app, &QGuiApplication::applicationStateChanged, this, [this](Qt::ApplicationState s) {
            if (s == Qt::ApplicationActive)
                check();
        });
    m_timer.start(msToNextCheck(QDateTime::currentDateTime()));
}

int LogoSeason::msToNextCheck(const QDateTime &now)
{
    const qint64 toMidnight = now.msecsTo(now.date().addDays(1).startOfDay()) + 1000;
    return int(qBound(qint64(1000), toMidnight, qint64(60 * 60 * 1000)));
}

void LogoSeason::check()
{
    const bool now = logoFestiveNow();
    if (now != m_festive) {
        const QImage was = logoImage(16, m_festive).convertToFormat(QImage::Format_ARGB32);
        m_festive = now;
        const QIcon fresh = appIcon();
        // the main window, the floating pages and every dialog that is open over midnight; a window with
        // an icon of its own (Settings, a chat, a browse) keeps it
        for (QWidget *w : QApplication::topLevelWidgets())
            if (w->testAttribute(Qt::WA_SetWindowIcon) && small(w->windowIcon()) == was)
                w->setWindowIcon(fresh);
        emit changed();
    }
    m_timer.start(msToNextCheck(QDateTime::currentDateTime()));
}

} // namespace mx::ui

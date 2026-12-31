// SPDX-License-Identifier: GPL-3.0-or-later
// [logo-1] The OctoMX application icon (the round MX badge with a pink octopus hugging the letters):
// drawn at every size the program and its resources use, transparent around a round badge, crisp
// pixel art (no partly transparent pixels), green and pink in sensible proportions, the same image on
// every call, and handed to the window title bar and the tray at the exact sizes (nothing scaled).
// With MX_LOGO_SHOTS=<dir> the tray and window icon pixmaps are also written there (contact sheet).
// [xmas-618] From 8 December to 6 January the icon wears a Santa hat: the days, the festive drawing at
// every size (the cap's red and white, the badge's green, crisp, nothing cut off by the canvas), the
// icons that follow the day, the windows and the tray renewed on the day the season starts and ends,
// the pictures of --export-icons that stay plain. The rows about the plain logo are drawn for a day in
// July, whatever the day of the test run. With MX_LOGO_SHOTS the plain and the festive logo are also
// written at every size (logo-<plain|festive>-<size>.png).
#include <QtCore/QDir>
#include <QtCore/QProcess>
#include <QtCore/QTemporaryDir>
#include <QtTest/QSignalSpy>
#include <QtTest/QtTest>
#include <QtWidgets/QApplication>
#include <QtWidgets/QDialog>
#include <QtWidgets/QSystemTrayIcon>

#include <cmath>

#include "mock/mock_core.h"
#include "ui/kit/colors.h"
#include "ui/kit/icons.h"
#include "ui/kit/logo_season.h"
#include "ui/main_window.h"
#include "ui/os_integration.h"
#include "ui/tray.h"

using namespace mx;
using namespace mx::ui;

namespace {

const QList<int> kSizes = {16, 20, 22, 24, 28, 32, 36, 40, 44, 48, 64, 96, 128, 256, 512};

bool isGreen(QRgb p) { return qGreen(p) > 100 && qRed(p) < 80 && qBlue(p) < 80; }
bool isPink(QRgb p) { return qRed(p) > 150 && qBlue(p) > 80 && qGreen(p) < qRed(p) - 60; }

QImage argb(const QImage &i) { return i.convertToFormat(QImage::Format_ARGB32); }

// [xmas-618]
const QDate kSummer(2026, 7, 1);
bool isHatRed(QRgb p) { return qRed(p) > 140 && qGreen(p) < 115 && qBlue(p) < 100 && qRed(p) > 2 * qGreen(p); }   // not the octopus's shadow pink
bool isWhite(QRgb p) { return qRed(p) > 185 && qGreen(p) > 195 && qBlue(p) > 205; }
QImage iconAt(const QIcon &icon, int s) { return argb(icon.pixmap(QSize(s, s), 1.0).toImage()); }

} // namespace

class TstLogo : public QObject {
    Q_OBJECT
private slots:
    // every row draws for a day it names itself; the rows written for the plain logo get a day in July
    void init() { setLogoDayForTest(kSummer); }
    void cleanupTestCase() { setLogoDayForTest(QDate()); }

    void everySize_data()
    {
        QTest::addColumn<int>("size");
        for (int s : kSizes)
            QTest::addRow("%d px", s) << s;
    }
    void everySize()
    {
        QFETCH(int, size);
        const QImage img = argb(iconImage(IconId::App, size));
        QCOMPARE(img.size(), QSize(size, size));
        // transparent corners, and nothing outside the round badge: it sits well in a task bar
        for (QPoint c : {QPoint(0, 0), QPoint(size - 1, 0), QPoint(0, size - 1), QPoint(size - 1, size - 1)})
            QCOMPARE(qAlpha(img.pixel(c)), 0);
        int opaque = 0, green = 0, pink = 0;
        for (int y = 0; y < size; ++y)
            for (int x = 0; x < size; ++x) {
                const QRgb p = img.pixel(x, y);
                QVERIFY2(qAlpha(p) == 0 || qAlpha(p) == 255, "a partly transparent pixel: blurred");
                if (!qAlpha(p))
                    continue;
                ++opaque;
                QVERIFY2(std::hypot(x + 0.5 - size / 2.0, y + 0.5 - size / 2.0) <= size / 2.0, "a pixel outside the badge");
                green += isGreen(p);
                pink += isPink(p);
            }
        QVERIFY(opaque > size * size * 7 / 10);
        const double g = double(green) / opaque, k = double(pink) / opaque;
        const QByteArray what = QByteArray::number(g, 'f', 3) + " green, " + QByteArray::number(k, 'f', 3) + " pink";
        QVERIFY2(g > 0.12 && g < 0.35, what.constData());   // the MX
        QVERIFY2(k > 0.08 && k < 0.35, what.constData());   // the octopus
        QVERIFY2(g / k > 0.6 && k / g > 0.4, what.constData());   // neither drowns the other
    }

    void sameOnEveryCall()
    {
        for (int s : kSizes)
            QCOMPARE(argb(iconImage(IconId::App, s)), argb(iconImage(IconId::App, s)));
    }

    // the icon the program hands to the window title bar and to the system tray: the drawn image at
    // each size the system asks for, not a scaled copy of another size
    void windowAndTrayIcons()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        TrayController::setTrayAvailableOverride(1);   // offscreen has no tray: pretend there is one
        MockOptions o;
        o.frozen = true;
        Core *core = createMockCoreWithOptions(dir.filePath(QStringLiteral("profile")), o);
        Colors::instance()->attach(core->settings());
        core->start();
        auto *mw = new MainWindow(core);
        mw->show();
        QCoreApplication::processEvents();
        auto *tray = mw->findChild<QSystemTrayIcon *>(QStringLiteral("trayIcon"));
        QVERIFY(tray);
        const QString shots = qEnvironmentVariable("MX_LOGO_SHOTS");
        if (!shots.isEmpty())
            QDir().mkpath(shots);
        for (int s : {16, 20, 22, 24, 32, 40, 48}) {
            const QImage want = argb(iconImage(IconId::App, s));
            const QImage t = argb(tray->icon().pixmap(QSize(s, s)).toImage());
            const QImage w = argb(mw->windowIcon().pixmap(QSize(s, s)).toImage());
            QCOMPARE(t, want);
            QCOMPARE(w, want);
            if (!shots.isEmpty()) {
                t.save(QDir(shots).filePath(QStringLiteral("tray-%1.png").arg(s)));
                w.save(QDir(shots).filePath(QStringLiteral("window-%1.png").arg(s)));
            }
        }
        delete mw;
        delete core;
    }

    // ---- [xmas-618] the festive icon ----

    void festiveDays_data()
    {
        QTest::addColumn<QDate>("day");
        QTest::addColumn<bool>("festive");
        QTest::newRow("7 December: not yet") << QDate(2026, 12, 7) << false;
        QTest::newRow("8 December: the first day") << QDate(2026, 12, 8) << true;
        QTest::newRow("24 December") << QDate(2026, 12, 24) << true;
        QTest::newRow("31 December") << QDate(2026, 12, 31) << true;
        QTest::newRow("1 January") << QDate(2027, 1, 1) << true;
        QTest::newRow("6 January: the last day") << QDate(2027, 1, 6) << true;
        QTest::newRow("7 January: over") << QDate(2027, 1, 7) << false;
        QTest::newRow("1 December") << QDate(2026, 12, 1) << false;
        QTest::newRow("31 January") << QDate(2027, 1, 31) << false;
        QTest::newRow("a day in July") << kSummer << false;
        QTest::newRow("leap year, 29 February") << QDate(2028, 2, 29) << false;
        QTest::newRow("leap year, 7 December") << QDate(2028, 12, 7) << false;
        QTest::newRow("leap year, 8 December") << QDate(2028, 12, 8) << true;
        QTest::newRow("leap year, 31 December (day 366)") << QDate(2028, 12, 31) << true;
        QTest::newRow("leap year, 6 January") << QDate(2028, 1, 6) << true;
        QTest::newRow("leap year, 7 January") << QDate(2028, 1, 7) << false;
        QTest::newRow("after a leap year, 6 January") << QDate(2029, 1, 6) << true;
        QTest::newRow("no date") << QDate() << false;
    }
    void festiveDays()
    {
        QFETCH(QDate, day);
        QFETCH(bool, festive);
        QCOMPARE(logoFestive(day), festive);
        if (day.isValid()) {
            setLogoDayForTest(day);
            QCOMPARE(logoDay(), day);
            QCOMPARE(logoFestiveNow(), festive);
        }
    }

    // every year the same thirty days in one piece, 8 December to 6 January
    void thirtyDaysEveryYear()
    {
        for (int year = 2024; year <= 2032; ++year) {
            int days = 0;
            QDate first, last;
            for (QDate d(year, 7, 1); d < QDate(year + 1, 7, 1); d = d.addDays(1)) {
                if (!logoFestive(d))
                    continue;
                ++days;
                if (!first.isValid())
                    first = d;
                last = d;
            }
            QCOMPARE(days, 30);
            QCOMPARE(first, QDate(year, 12, 8));
            QCOMPARE(last, QDate(year + 1, 1, 6));
            QCOMPARE(first.daysTo(last), 29);
        }
    }

    void festiveEverySize_data()
    {
        QTest::addColumn<int>("size");
        for (int s : kSizes)
            QTest::addRow("%d px", s) << s;
    }
    void festiveEverySize()
    {
        QFETCH(int, size);
        const QImage img = argb(logoImage(size, true));
        QCOMPARE(img.size(), QSize(size, size));
        QVERIFY(img != argb(logoImage(size, false)));
        QCOMPARE(argb(logoImage(size, true)), img);   // the same picture on every call
        int opaque = 0, red = 0, green = 0, white = 0, pink = 0;
        for (int y = 0; y < size; ++y)
            for (int x = 0; x < size; ++x) {
                const QRgb p = img.pixel(x, y);
                QVERIFY2(qAlpha(p) == 0 || qAlpha(p) == 255, "a partly transparent pixel: blurred");
                if (!qAlpha(p))
                    continue;
                ++opaque;
                red += isHatRed(p);
                green += isGreen(p);
                white += isWhite(p);
                pink += isPink(p);
            }
        QVERIFY(opaque > size * size * 6 / 10);
        const double r = double(red) / opaque, g = double(green) / opaque, w = double(white) / opaque, k = double(pink) / opaque;
        const QByteArray what = QByteArray::number(r, 'f', 3) + " red, " + QByteArray::number(g, 'f', 3) + " green, "
                                + QByteArray::number(w, 'f', 3) + " white, " + QByteArray::number(k, 'f', 3) + " pink";
        QVERIFY2(r > 0.03 && r < 0.2, what.constData());   // the cap, and it does not bury the badge
        QVERIFY2(g > 0.1 && g < 0.35, what.constData());   // the MX as before
        QVERIFY2(w > 0.03, what.constData());              // the fur band and the pompom (and the rim's bevel)
        QVERIFY2(k > 0.04, what.constData());              // the octopus is still there
        // the plain logo has none of the cap's red: the red counted above is the cap
        const QImage plain = argb(logoImage(size, false));
        int plainRed = 0;
        for (int y = 0; y < size; ++y)
            for (int x = 0; x < size; ++x)
                plainRed += qAlpha(plain.pixel(x, y)) && isHatRed(plain.pixel(x, y));
        QCOMPARE(plainRed, 0);
        // the canvas's lower corners are free as before (the cap is at the top)
        QCOMPARE(qAlpha(img.pixel(0, size - 1)), 0);
        QCOMPARE(qAlpha(img.pixel(size - 1, size - 1)), 0);
        // nothing of the drawing is cut off by the canvas: drawn with a margin round the canvas, the
        // margin stays empty and the canvas holds the same picture
        const int bleed = qMax(4, size / 8);
        const QImage wide = argb(logoImage(size, true, bleed));
        QCOMPARE(wide.size(), QSize(size + 2 * bleed, size + 2 * bleed));
        QCOMPARE(wide.copy(bleed, bleed, size, size), img);
        for (int y = 0; y < wide.height(); ++y)
            for (int x = 0; x < wide.width(); ++x)
                if (x < bleed || y < bleed || x >= bleed + size || y >= bleed + size)
                    QVERIFY2(qAlpha(wide.pixel(x, y)) == 0, qPrintable(QStringLiteral("a pixel outside the canvas at %1, %2").arg(x - bleed).arg(y - bleed)));
        const QString shots = qEnvironmentVariable("MX_LOGO_SHOTS");
        if (!shots.isEmpty()) {
            QDir().mkpath(shots);
            img.save(QDir(shots).filePath(QStringLiteral("logo-festive-%1.png").arg(size)));
            plain.save(QDir(shots).filePath(QStringLiteral("logo-plain-%1.png").arg(size)));
        }
    }

    // the plain logo drawn with a margin is the plain logo (the margin is the test's own tool)
    void plainWithMargin()
    {
        for (int s : {16, 22, 48, 256}) {
            const QImage wide = argb(logoImage(s, false, 5));
            QCOMPARE(wide.copy(5, 5, s, s), argb(logoImage(s, false)));
            QCOMPARE(qAlpha(wide.pixel(2, 2)), 0);
        }
    }

    // what the program hands out follows the day: the image, the multi-size icon, the icon that follows
    // the theme, the cached 16 px pixmap
    void iconsFollowTheDay()
    {
        const QIcon themed = icon(IconId::App);   // made in July, asked again in December
        const int px = int(iconPixmap(IconId::App).width());
        for (const auto &[day, festive] : {std::pair(QDate(2026, 12, 7), false), std::pair(QDate(2026, 12, 8), true),
                                           std::pair(QDate(2027, 1, 6), true), std::pair(QDate(2027, 1, 7), false)}) {
            setLogoDayForTest(day);
            for (int s : {16, 20, 22, 24, 28, 32, 40, 48, 64}) {
                const QImage want = argb(logoImage(s, festive));
                QCOMPARE(argb(iconImage(IconId::App, s)), want);
                QCOMPARE(iconAt(appIcon(), s), want);
                QCOMPARE(iconAt(trayIcon(), s), want);
            }
            for (int s : {16, 24, 32, 48})
                QCOMPARE(iconAt(themed, s), argb(logoImage(s, festive)));
            QCOMPARE(argb(iconPixmap(IconId::App).toImage()), argb(logoImage(px, festive)));
            // the other icons have no season
            QCOMPARE(argb(iconImage(IconId::Search, 16)), argb(iconImage(IconId::Search, 16)));
        }
        setLogoDayForTest(kSummer);
        const QImage search = argb(iconImage(IconId::Search, 16));
        setLogoDayForTest(QDate(2026, 12, 24));
        QCOMPARE(argb(iconImage(IconId::Search, 16)), search);
    }

    // the program stays open over the night to 8 December and over the night to 7 January: the main
    // window, a floating page, an open dialog with the program icon and the tray get the icon of the
    // new day at the next look; a window with an icon of its own keeps it
    void renewedWhenTheSeasonChanges()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        TrayController::setTrayAvailableOverride(1);
        setLogoDayForTest(QDate(2026, 12, 7));
        LogoSeason::instance()->check();   // the watcher lives as long as the program: it knows the day of this row
        MockOptions o;
        o.frozen = true;
        Core *core = createMockCoreWithOptions(dir.filePath(QStringLiteral("profile")), o);
        Colors::instance()->attach(core->settings());
        core->start();
        auto *mw = new MainWindow(core);
        mw->show();
        mw->floatPage(QStringLiteral("search"));
        QCoreApplication::processEvents();
        auto *tray = mw->findChild<QSystemTrayIcon *>(QStringLiteral("trayIcon"));
        QVERIFY(tray);
        QWidget *floating = nullptr;
        for (QWidget *w : QApplication::topLevelWidgets())
            if (w->objectName() == QLatin1String("float_search"))
                floating = w;
        QVERIFY(floating);
        QDialog dialog;   // as every dialog of the program: setWindowIcon(appIcon())
        dialog.setWindowIcon(appIcon());
        dialog.show();
        QDialog own;      // as the Settings window: an icon of its own
        own.setWindowIcon(icon(IconId::Settings));
        own.show();
        const QImage ownIcon = iconAt(own.windowIcon(), 16);
        QSignalSpy changed(LogoSeason::instance(), &LogoSeason::changed);
        auto shows = [&](bool festive) {
            for (int s : {16, 20, 22, 24, 32, 40, 48}) {
                const QImage want = argb(logoImage(s, festive));
                if (iconAt(mw->windowIcon(), s) != want || iconAt(tray->icon(), s) != want || iconAt(floating->windowIcon(), s) != want
                    || iconAt(dialog.windowIcon(), s) != want)
                    return false;
            }
            return iconAt(own.windowIcon(), 16) == ownIcon;
        };
        QVERIFY(shows(false));
        QVERIFY(!LogoSeason::instance()->festive());

        // 7 December, later that day: nothing changes
        LogoSeason::instance()->check();
        QCOMPARE(changed.count(), 0);
        QVERIFY(shows(false));
        // midnight: 8 December. Until the look the windows hold the old pictures; the look renews them
        setLogoDayForTest(QDate(2026, 12, 8));
        QVERIFY(shows(false));
        LogoSeason::instance()->check();
        QCOMPARE(changed.count(), 1);
        QVERIFY(shows(true));
        QVERIFY(LogoSeason::instance()->festive());
        // the days of the season, the new year: the icon stays, nothing is handed out again
        for (QDate d : {QDate(2026, 12, 9), QDate(2026, 12, 31), QDate(2027, 1, 1), QDate(2027, 1, 6)}) {
            setLogoDayForTest(d);
            LogoSeason::instance()->check();
            QCOMPARE(changed.count(), 1);
            QVERIFY(shows(true));
        }
        // a window opened in the season has the festive icon from the start, and loses it with the others
        QDialog late;
        late.setWindowIcon(appIcon());
        late.show();
        QCOMPARE(iconAt(late.windowIcon(), 16), argb(logoImage(16, true)));
        // midnight: 7 January
        setLogoDayForTest(QDate(2027, 1, 7));
        LogoSeason::instance()->check();
        QCOMPARE(changed.count(), 2);
        QVERIFY(shows(false));
        QCOMPARE(iconAt(late.windowIcon(), 16), argb(logoImage(16, false)));
        // a clock set back into the season (or a computer that slept from November to December)
        setLogoDayForTest(QDate(2026, 12, 20));
        LogoSeason::instance()->check();
        QCOMPARE(changed.count(), 3);
        QVERIFY(shows(true));
        setLogoDayForTest(kSummer);
        LogoSeason::instance()->check();
        QCOMPARE(changed.count(), 4);
        QVERIFY(shows(false));
        delete mw;
        delete core;
    }

    // the next look at the date: a second after the next local midnight, an hour away at most
    void nextLook_data()
    {
        QTest::addColumn<QDateTime>("now");
        QTest::addColumn<int>("ms");
        const QDate d(2026, 12, 7);
        QTest::newRow("noon: in an hour") << QDateTime(d, QTime(12, 0)) << 3600000;
        QTest::newRow("23:00:00: in an hour") << QDateTime(d, QTime(23, 0)) << 3600000;
        QTest::newRow("23:00:02: a second after midnight") << QDateTime(d, QTime(23, 0, 2)) << 3599000;
        QTest::newRow("23:30") << QDateTime(d, QTime(23, 30)) << 1801000;
        QTest::newRow("23:59:30") << QDateTime(d, QTime(23, 59, 30)) << 31000;
        QTest::newRow("23:59:59.900") << QDateTime(d, QTime(23, 59, 59, 900)) << 1100;
        QTest::newRow("midnight: in an hour") << QDateTime(d.addDays(1), QTime(0, 0)) << 3600000;
        QTest::newRow("6 January 23:59") << QDateTime(QDate(2027, 1, 6), QTime(23, 59)) << 61000;
        QTest::newRow("31 December 23:59:59") << QDateTime(QDate(2026, 12, 31), QTime(23, 59, 59)) << 2000;
    }
    void nextLook()
    {
        QFETCH(QDateTime, now);
        QFETCH(int, ms);
        QCOMPARE(LogoSeason::msToNextCheck(now), ms);
        // the look after that one is on the new day
        QVERIFY(now.addMSecs(ms).date() == now.date().addDays(1) || ms == 3600000);
    }

    // the pictures of --export-icons become the program file's icon and the website's logo: the plain
    // logo on every day of the year (this row tells in the season); with the hook of the picture
    // scripts (a build with test hooks) they are the festive ones
    void exportedPicturesArePlain()
    {
#ifndef MX_OCTOMX_EXE
        QSKIP("needs the program");
#else
        QTemporaryDir dir(QCoreApplication::applicationDirPath() + QStringLiteral("/tst_logo-XXXXXX"));
        QVERIFY(dir.isValid());
        auto exported = [&](const QString &name, const QString &day, QImage *at16, QImage *at256) {
            QProcess p;
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
            env.remove(QStringLiteral("MX_LOGO_DATE"));
            if (!day.isEmpty())
                env.insert(QStringLiteral("MX_LOGO_DATE"), day);
            p.setProcessEnvironment(env);
            p.start(QStringLiteral(MX_OCTOMX_EXE), {QStringLiteral("--profile"), dir.filePath(QStringLiteral("profile")),
                                                    QStringLiteral("--export-icons"), dir.filePath(name)});
            if (!p.waitForFinished(120000) || p.exitCode() != 0)
                return false;
            *at16 = argb(QImage(dir.filePath(name + QStringLiteral("/octomx-16.png"))));
            *at256 = argb(QImage(dir.filePath(name + QStringLiteral("/octomx-256.png"))));
            return !at16->isNull() && !at256->isNull();
        };
        QImage a16, a256;
        QVERIFY(exported(QStringLiteral("today"), QString(), &a16, &a256));
        QCOMPARE(a16, argb(logoImage(16, false)));
        QCOMPARE(a256, argb(logoImage(256, false)));
#ifdef MX_LOGO_TEST_HOOKS
        QVERIFY(exported(QStringLiteral("december"), QStringLiteral("2026-12-24"), &a16, &a256));
        QCOMPARE(a16, argb(logoImage(16, true)));
        QCOMPARE(a256, argb(logoImage(256, true)));
        QVERIFY(exported(QStringLiteral("july"), QStringLiteral("2026-07-01"), &a16, &a256));
        QCOMPARE(a16, argb(logoImage(16, false)));
#endif
#endif
    }
};

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    TstLogo t;
    return QTest::qExec(&t, argc, argv);
}

#include "tst_logo.moc"

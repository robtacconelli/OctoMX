// SPDX-License-Identifier: GPL-3.0-or-later
// [iss-1] issue 8: on Linux the text of OctoMX was "way too small to read", on Windows it was right.
// The same build draws the same pixels on both (11-px Tahoma at 100 %, measured under wine and X11): the
// reporter's Windows ran at 125 %, the scale Windows recommends for a 15.6-inch 1920x1080 panel, while
// GNOME at 100 % tells 96 dpi and OctoMX chose 100 %. Automatic now follows the pixel density on X11 /
// Wayland at 100 %. Pinned here: the scale decision and the font of the classic 100 % look.
#include <QtGui/QFontInfo>
#include <QtGui/QPainter>
#include <QtTest/QtTest>
#include <QtWidgets/QApplication>

#include "ui/kit/scale.h"
#include "ui/kit/theme.h"

using namespace mx::ui;

namespace {
// millimetres of a panel of this diagonal (inches) and pixel size
QSizeF panel(double inches, const QSize &px)
{
    const double d = std::hypot(double(px.width()), double(px.height()));
    return QSizeF(inches * 25.4 * px.width() / d, inches * 25.4 * px.height() / d);
}
} // namespace

class TstIss1Scale : public QObject {
    Q_OBJECT
private slots:
    // the scale Windows recommends for common panels
    void densityPicksWhatWindowsRecommends_data()
    {
        QTest::addColumn<double>("inches");
        QTest::addColumn<QSize>("pixels");
        QTest::addColumn<double>("scale");
        QTest::newRow("24 inch 1920x1080 monitor") << 24.0 << QSize(1920, 1080) << 1.0;
        QTest::newRow("21.5 inch 1920x1080 monitor") << 21.5 << QSize(1920, 1080) << 1.0;
        QTest::newRow("27 inch 2560x1440 monitor") << 27.0 << QSize(2560, 1440) << 1.0;
        QTest::newRow("17.3 inch 1920x1080 laptop") << 17.3 << QSize(1920, 1080) << 1.25;
        QTest::newRow("15.6 inch 1920x1080 laptop (issue 8)") << 15.6 << QSize(1920, 1080) << 1.25;
        QTest::newRow("14 inch 1920x1080 laptop") << 14.0 << QSize(1920, 1080) << 1.5;
        QTest::newRow("13.3 inch 1920x1080 laptop") << 13.3 << QSize(1920, 1080) << 1.5;
        QTest::newRow("27 inch 3840x2160 monitor") << 27.0 << QSize(3840, 2160) << 1.5;
        QTest::newRow("15.6 inch 3840x2160 laptop") << 15.6 << QSize(3840, 2160) << 2.5;
        QTest::newRow("15.6 inch 1366x768 laptop") << 15.6 << QSize(1366, 768) << 1.0;
    }
    void densityPicksWhatWindowsRecommends()
    {
        QFETCH(double, inches);
        QFETCH(QSize, pixels);
        QFETCH(double, scale);
        QCOMPARE(densityScale(pixels, panel(inches, pixels)), scale);
    }

    // sizes that cannot be the panel's say nothing
    void implausibleSizesAreIgnored()
    {
        const QSize fhd(1920, 1080);
        QCOMPARE(densityScale(fhd, QSizeF()), 0.0);                 // no EDID
        QCOMPARE(densityScale(fhd, QSizeF(16, 9)), 0.0);            // a projector's aspect ratio
        QCOMPARE(densityScale(fhd, QSizeF(160, 90)), 0.0);          // the same in centimetres
        QCOMPARE(densityScale(fhd, QSizeF(344, 344)), 0.0);         // not the shape of the screen
        QCOMPARE(densityScale(fhd, QSizeF(2000, 1125)), 0.0);       // a made-up size
        QCOMPARE(densityScale(QSize(), QSizeF(344, 194)), 0.0);
    }

    // the reporter's screen (Zorin OS, X11, 1920x1080 at 96 dpi, scale 100 %) and the other cases
    void automaticChoice()
    {
        const QSize fhd(1920, 1080);
        const QSizeF laptop = panel(15.6, fhd), monitor = panel(24, fhd);
        // X11 / Wayland at 100 %: the density decides (was 100 % before issue 8)
        QCOMPARE(autoScaleFor(96, fhd, laptop, false), 1.25);
        QCOMPARE(autoScaleFor(96, fhd, monitor, false), 1.0);
        QCOMPARE(autoScaleFor(96, fhd, QSizeF(), false), 1.0);
        // Windows / macOS at 100 %: the user's own setting, the density is not asked
        QCOMPARE(autoScaleFor(96, fhd, laptop, true), 1.0);
        // a desktop scale setting always wins (GNOME large text 1.25 or Xft.dpi 120, 200 %)
        QCOMPARE(autoScaleFor(120, fhd, monitor, false), 1.25);
        QCOMPARE(autoScaleFor(192, QSize(3840, 2160), panel(15.6, QSize(3840, 2160)), false), 2.0);
        QCOMPARE(autoScaleFor(144, fhd, laptop, true), 1.5);
        // large screens without a size, as before
        QCOMPARE(autoScaleFor(96, QSize(2560, 1440), QSizeF(), true), 1.25);
        QCOMPARE(autoScaleFor(96, QSize(3840, 2160), QSizeF(), true), 1.5);
        // the larger of the two
        QCOMPARE(autoScaleFor(96, QSize(2560, 1440), panel(27, QSize(2560, 1440)), false), 1.25);
        // Wayland (qtwayland 6.8 QWaylandScreen: geometry in logical pixels, logicalDpi 96, devicePixelRatio the
        // compositor's integer scale, applied by Qt also with its scaling off; OctoMX's rounding policy Floor keeps
        // Qt off the fractional-scale protocol, so a fractional scale comes as a 2x buffer the compositor shrinks).
        // The effective size is the compositor's scale times OctoMX's: never a density on top of a compositor scale
        const QSize uhd(3840, 2160);
        const QSizeF uhdLaptop = panel(15.6, uhd);
        auto effective = [](double compositor, double kit) { return compositor * kit; };
        // 15.6-inch 4K at 200 %: logical 1920x1080, ratio 2 -> 200 % (at most the 250 % the density gives)
        QCOMPARE(autoScaleFor(96, uhd / 2, uhdLaptop, false, 2.0), 1.0);
        QVERIFY(effective(2.0, autoScaleFor(96, uhd / 2, uhdLaptop, false, 2.0)) <= 2.5);
        // 15.6-inch 4K at fractional 150 %: logical 2560x1440 from a 2x buffer -> 150 % (the density on top: 262 %)
        QCOMPARE(autoScaleFor(96, QSize(2560, 1440), uhdLaptop, false, 2.0), 1.0);
        // 15.6-inch FHD at fractional 125 %: logical 1536x864, ratio 2 (Mutter) or 1 -> 125 % either way
        QCOMPARE(autoScaleFor(96, QSize(1536, 864), laptop, false, 2.0), 1.0);
        QCOMPARE(autoScaleFor(96, QSize(1536, 864), laptop, false, 1.0), 1.0);
        // 15.6-inch FHD at 100 %: ratio 1, logical = device pixels -> the density, 125 % (issue 8)
        QCOMPARE(autoScaleFor(96, fhd, laptop, false, 1.0), 1.25);
        // macOS Retina (ratio 2) keeps its own rules: the desktop's scale only
        QCOMPARE(autoScaleFor(96, QSize(1440, 900), panel(13.3, QSize(2880, 1800)), true, 2.0), 1.0);
        // only X11 and Wayland desktops leave the scale to the density (the tests run offscreen, on Windows
        // under wine, and with the real macOS platform on the Mac test machines)
        const QString platform = QGuiApplication::platformName();
        const bool x11OrWayland = platform.startsWith(QLatin1String("xcb")) || platform.startsWith(QLatin1String("wayland"));
        QVERIFY2(desktopTellsScale() == !x11OrWayland, qPrintable(platform));
    }

    // the classic 100 % face: the bundled Tahoma (the system has none here), 11 px whatever the logical
    // DPI, full hinting, no antialiasing; "Networks" measures as on Windows at 100 % (44x9 px, all black)
    void classicFontAtHundredPercent()
    {
        QCOMPARE(uiScale(), 1.0);
        QVERIFY(!smoothFonts());
        const QFont f = normalFont();
        QCOMPARE(f.family(), uiFontFamily());
#ifndef Q_OS_WIN
        QCOMPARE(uiFontFamily(), QStringLiteral("OctoMX Tahoma"));
#endif
        QCOMPARE(f.pixelSize(), 11);
        QCOMPARE(f.pointSize(), -1);   // a pixel size: the logical DPI cannot change it
        QCOMPARE(QFontInfo(f).pixelSize(), 11);
        QCOMPARE(f.hintingPreference(), QFont::PreferFullHinting);
        QVERIFY(f.styleStrategy() & QFont::NoAntialias);
        QImage img(80, 24, QImage::Format_RGB32);
        img.fill(QColor(212, 208, 200));
        QPainter p(&img);
        p.setPen(Qt::black);
        p.setFont(f);
        p.drawText(4, 16, QStringLiteral("Networks"));
        p.end();
        int left = 99, right = -1, top = 99, bottom = -1, grey = 0;
        for (int y = 0; y < img.height(); ++y)
            for (int x = 0; x < img.width(); ++x) {
                const int g = qGray(img.pixel(x, y));
                if (g >= 160)
                    continue;
                left = qMin(left, x);
                right = qMax(right, x);
                top = qMin(top, y);
                bottom = qMax(bottom, y);
                grey += g > 0;
            }
        QCOMPARE(right - left + 1, 44);
        QCOMPARE(bottom - top + 1, 9);
        QCOMPARE(grey, 0);   // no smoothing at 100 %
    }
};

int main(int argc, char **argv)
{
    preApplicationSetup();
    QApplication app(argc, argv);
    installClassicLook(&app);
    TstIss1Scale t;
    return QTest::qExec(&t, argc, argv);
}

#include "tst_iss1_scale.moc"

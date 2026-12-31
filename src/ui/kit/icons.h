// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX UI: the 16×16 pixel-art icons of UI_SPEC §1.9, drawn procedurally into QImages
// (no smoothing, no scaling: on an integer high-DPI scale factor they are pixel-doubled).
#pragma once

#include <QtCore/QDate>
#include <QtGui/QIcon>
#include <QtGui/QImage>
#include <QtGui/QPixmap>

namespace mx::ui {

enum class IconId {
    App,             // black disc, gray ring, green "MX"
    Networks,        // PC with teal screen
    SharedFiles,     // open yellow folder with papers
    Chat,            // speech balloon
    Search,          // magnifier
    Hotlist,         // flames over a card
    Transfers,       // green up/down arrows
    Bandwidth,       // area chart
    Ignored,         // red no-entry sign
    Settings,        // crossed tools
    Help,            // yellow question mark
    ShareFolder,     // green plus
    UnshareFolder,   // red minus bar
    Refresh,         // green circular arrow
    SharedFileTypes, // page with "?"
    ScanForMedia,    // page with magnifier
    OpenNewSearch,   // magnifier + sparkle
    SearchTab,       // small magnifier
    ListChannels,    // balloon + star
    ChannelTab,      // white square with '#'
    Browse,          // binoculars
    Folder,          // small closed yellow folder (list rows)
    File,            // small white page (list rows)
};

// 16×16 (or `size` for App: 16, 32, 48, 256) image with transparent background.
QImage iconImage(IconId id, int size = 16);
QPixmap iconPixmap(IconId id);
QIcon icon(IconId id);
// The multi-size application icon (16 ... 64 px, every size a title bar or a tray uses).
QIcon appIcon();
// [xmas-618] The program icon wears a Santa hat from 8 December to 6 January (both days included, the
// local date, every year): appIcon(), trayIcon() without a theme's own, icon(IconId::App) and
// iconImage(IconId::App) are the festive drawing on those days. There is no setting for it. The files
// made by --export-icons are the plain logo on every day.
bool logoFestive(QDate day);
// the day the icon is drawn for: today's local date
QDate logoDay();
bool logoFestiveNow();
// tests: the icon is drawn for `day` (an invalid date: for today again). Not reachable by a user.
void setLogoDayForTest(QDate day);
// the plain or the festive logo whatever the day; `bleed` adds that many transparent pixels on every
// side, where a part of the drawing that the canvas would cut off shows (tests)
QImage logoImage(int size, bool festive, int bleed = 0);
// [ui-e] every icon id and its name ("networks", "help" ...), icon export / review
QList<IconId> allIcons();
QString iconName(IconId id);
// [theme-1] the names a theme can replace in [icons] (every icon but the program's own, which stays
// ours, plus "tray" and "information"), and the tray icon (the program icon unless the theme has one)
QStringList themableIconNames();
QIcon trayIcon();
// [ui-h] the information sign of the original WinMX's own message boxes (a blue disc with a white "i"), drawn the
// same on every platform (the style's icon is wine's generic one under wine), `px` pixels square
QPixmap informationPixmap(int px);

} // namespace mx::ui

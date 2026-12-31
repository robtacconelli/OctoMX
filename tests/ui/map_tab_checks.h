// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-3] The rows every network's tab shares, in one form (tst_map_<network>.cpp): Pause (pauseLies), the words that
// follow from the clock (clockLies), Hide Addresses in all places on the live and the paused tab (hiddenLies: every
// text of the tab, textsOfTab(), the words the pictures write read from the painter through a device that keeps the
// texts, textsDrawn(), and what the Copy entries of the menu copy), [maps-618] the Forget of the search history
// (forgetLies), the tick while paused (tickLies), columns of numbers sorted as numbers (numericSortLies) and names of
// nodes written whole where there is room (labelsCutLies); [maps-618] pass 5: the program's own words kept under Hide
// Addresses (ownWordsLies), counts in the page's number form (longNumbersLies) and text columns that cut nothing while
// another column has room to spare (textsCutLies). [rev2] hiddenLies also reads every window the page opens for a row
// (Edit, Remove's question, View Server Messages, Add and the windows after it, the Connection Test), every entry of the
// menus, the main window's title, status bars and tray tip, counts distinctive ports as secrets and finds characters
// that turn a text around or hide (outside text follows the rule of mapText).
// Each returns what is wrong as text; empty: all right.
#pragma once

#include <QtCore/QElapsedTimer>
#include <QtCore/QPointer>
#include <QtCore/QScopeGuard>
#include <QtCore/QRegularExpression>
#include <QtCore/QTimer>
#include <QtCore/QSet>
#include <QtCore/QSortFilterProxyModel>
#include <QtGui/QClipboard>
#include <QtGui/QGuiApplication>
#include <QtGui/QPaintDevice>
#include <QtGui/QPaintEngine>
#include <QtGui/QPainter>
#include <QtGui/QStandardItemModel>
#include <QtGui/QTransform>
#include <QtTest/QTest>
#include <QtWidgets/QAbstractItemView>
#include <QtWidgets/QApplication>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QDialog>
#include <QtWidgets/QHeaderView>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QMenu>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QSystemTrayIcon>

#include <functional>

#include "map_test_util.h"
#include "mx/services.h"
#include "mx/settings_keys.h"
#include "uib_helpers.h"
#include "ui/kit/list_view.h"
#include "ui/kit/scale.h"
#include "ui/kit/status_bar.h"
#include "ui/dialogs/connection_test.h"
#include "ui/models/roles.h"
#include "ui/pages/maps/map_pane.h"
#include "ui/pages/maps/network_view.h"
#include "ui/pages/networks/network_tab.h"
#include "ui/pages/networks_page.h"

namespace maptest {

// a paint device that draws nothing and keeps every text written on it
class TextLog : public QPaintDevice {
public:
    explicit TextLog(const QSize &size) : m_size(size) {}
    QPaintEngine *paintEngine() const override { return &m_engine; }
    QStringList texts() const { return m_engine.texts; }
    QList<QPair<QString, QRectF>> places() const { return m_engine.places; }   // each text with its box

protected:
    int metric(PaintDeviceMetric m) const override
    {
        switch (m) {
        case PdmWidth: return m_size.width();
        case PdmHeight: return m_size.height();
        case PdmDpiX: case PdmDpiY: case PdmPhysicalDpiX: case PdmPhysicalDpiY: return 96;
        case PdmDepth: return 32;
        case PdmNumColors: return INT_MAX;
        case PdmDevicePixelRatio: return 1;
        case PdmDevicePixelRatioScaled: return int(QPaintDevice::devicePixelRatioFScale());
        default: return 0;
        }
    }

private:
    struct Engine : QPaintEngine {
        Engine() : QPaintEngine(QPaintEngine::AllFeatures) {}
        bool begin(QPaintDevice *) override { return true; }
        bool end() override { return true; }
        void updateState(const QPaintEngineState &s) override
        {
            if (s.state() & QPaintEngine::DirtyTransform) t = s.transform();
        }
        void drawPixmap(const QRectF &, const QPixmap &, const QRectF &) override {}
        void drawTextItem(const QPointF &p, const QTextItem &ti) override
        {
            texts << ti.text();
            places << qMakePair(ti.text(), t.mapRect(QRectF(p.x(), p.y() - ti.ascent(), ti.width(), ti.ascent() + ti.descent())));
        }
        void drawPolygon(const QPointF *, int, PolygonDrawMode) override {}
        void drawPath(const QPainterPath &) override {}
        Type type() const override { return QPaintEngine::User; }
        QStringList texts;
        QList<QPair<QString, QRectF>> places;
        QTransform t;
    };
    QSize m_size;
    mutable Engine m_engine;
};

// the words a canvas writes now: its sentence, or what its painter writes
inline QStringList textsDrawn(MapCanvas *c)
{
    if (!c->message().isEmpty()) return {c->message()};
    if (!c->painter()) return {};
    const QSize size = c->contentsRect().size().expandedTo(QSize(400, 300));
    TextLog log(size);
    {
        QPainter p(&log);
        p.setFont(c->font());
        QList<MapHit> hits;
        c->painter()(p, QRect(QPoint(0, 0), size), hits);
    }
    return log.texts();
}

// the words a canvas writes now with their boxes, at the canvas's own size (two words that overlap are found)
inline QList<QPair<QString, QRectF>> textPlaces(MapCanvas *c)
{
    if (!c->painter() || !c->message().isEmpty()) return {};
    const QSize size = c->contentsRect().size();
    TextLog log(size);
    {
        QPainter p(&log);
        p.setFont(c->font());
        QList<MapHit> hits;
        c->painter()(p, QRect(QPoint(0, 0), size), hits);
    }
    return log.places();
}
// words of a canvas that overlap each other, or leave it (empty: none)
inline QString wordsOverlap(MapCanvas *c)
{
    const QList<QPair<QString, QRectF>> l = textPlaces(c);
    const QRectF all(QPointF(0, 0), QSizeF(c->contentsRect().size()));
    QStringList wrong;
    for (qsizetype i = 0; i < l.size(); ++i) {
        const QRectF a = l.at(i).second.adjusted(0.5, 0.5, -0.5, -0.5);
        if (!all.adjusted(-0.5, -0.5, 0.5, 0.5).contains(a)) wrong << QStringLiteral("\"%1\" leaves the picture").arg(l.at(i).first);
        for (qsizetype k = i + 1; k < l.size(); ++k)
            if (a.intersects(l.at(k).second.adjusted(0.5, 0.5, -0.5, -0.5))) wrong << QStringLiteral("\"%1\" and \"%2\"").arg(l.at(i).first, l.at(k).first);
    }
    return wrong.join(QStringLiteral("; "));
}

// [maps-3] THE clock row, in one form for every word that follows from now() alone (a Kad step silent 10 s after it was
// asked, an ed3k check due, the Web day moving on): `read` gives the word as the screen has it (the marks or tips a
// canvas noted when it was drawn, a caption), the clock goes from `before` to `after`, and no new map comes.
// * Paused at `before`: the tick at `after` changes nothing.
// * Live: at `after` the word is still the old one until the tick (nothing draws by itself), and the new one after it.
// The row's map stays on the screen: after Go On, which takes the core's map, it is shown again.
// Empty: all right
inline QString clockLies(mx::ui::NetworkTab *tab, qint64 before, qint64 after, const std::function<QString()> &read)
{
    FixedClock wall(before);
    auto *b = tab->findChild<QPushButton *>(QStringLiteral("btnMapPause_") + tab->key());
    if (!b) return QStringLiteral("no Pause button");
    if (tab->isPaused()) b->click();
    tab->view()->tickForTests();
    const QString was = read();
    const mx::NetworkMap shown = tab->view()->map();
    const mx::MapHistory history = tab->view()->history();
    b->click();                                          // Pause at `before`
    wall.set(after);
    tab->view()->tickForTests();
    if (read() != was) return QStringLiteral("the word changed while paused: %1 -> %2").arg(was, read());
    b->click();                                          // Go On: the tab takes the core's map again ...
    tab->showMap(shown, history);                        // ... and the row's map comes back, drawn at `after`
    if (read() == was) return QStringLiteral("the word is the same at both times: %1").arg(was);
    wall.set(before);
    tab->view()->tickForTests();
    if (read() != was) return QStringLiteral("the tick at the first time gave %1, not %2").arg(read(), was);
    wall.set(after);
    if (read() != was) return QStringLiteral("the word changed without the tick: %1").arg(read());
    tab->view()->tickForTests();
    if (read() == was) return QStringLiteral("the tick did not change the word: %1").arg(was);
    return {};
}

// [maps-3] THE Pause row, in one form for every tab (tst_map_<network>::pauseInOneForm): an empty map that is not the
// core's on the screen; Pause 30 s later: now() is that moment and every canvas draws once (the frozen instant); a
// minute later the clock still stands and a new map of the core draws nothing; Go On: the wall clock again and the
// core's map is drawn. Empty: all right
inline QString pauseLies(mx::ui::NetworkTab *tab, mx::MapId id, mx::NetworkService *net)
{
    const qint64 t0 = 1'800'000'000'000;
    FixedClock wall(t0);
    auto *b = tab->findChild<QPushButton *>(QStringLiteral("btnMapPause_") + tab->key());
    if (!b || b->isHidden()) return QStringLiteral("no Pause button");
    if (tab->isPaused()) b->click();
    mx::NetworkMap other;
    other.id = id;
    tab->showMap(other, {});
    const QList<MapCanvas *> canvases = tab->findChildren<MapCanvas *>();
    const auto draws = [&canvases] {
        QList<int> d;
        for (MapCanvas *c : canvases) {
            c->grab();
            d << c->draws();
        }
        return d;
    };
    const QList<int> before = draws();
    wall.set(t0 + 30'000);
    b->click();
    if (!tab->isPaused()) return QStringLiteral("Pause did not pause");
    if (tab->view()->now() != t0 + 30'000) return QStringLiteral("now() is not the moment of Pause");
    const QList<int> atClick = draws();
    for (qsizetype i = 0; i < canvases.size(); ++i)
        if (atClick.at(i) != before.at(i) + 1)
            return QStringLiteral("%1 drew %2 times at the click").arg(canvases.at(i)->objectName(), QString::number(atClick.at(i) - before.at(i)));
    wall.set(t0 + 90'000);
    if (tab->view()->now() != t0 + 30'000) return QStringLiteral("the clock runs while paused");
    emit net->networkMapChanged(id);
    const QList<int> paused = draws();
    for (qsizetype i = 0; i < canvases.size(); ++i)
        if (paused.at(i) != atClick.at(i)) return QStringLiteral("%1 drew while paused").arg(canvases.at(i)->objectName());
    b->click();
    if (tab->isPaused()) return QStringLiteral("Go On did not go on");
    if (tab->view()->now() != t0 + 90'000) return QStringLiteral("now() is not the wall clock after Go On");
    if (!canvases.isEmpty() && draws() == paused) return QStringLiteral("nothing was drawn after Go On");
    return {};
}

// [maps-618] every text the tab shows or says now, with where: the cells and tips of the tab's list and of every other
// list on it (and their headers), the tips of the pictures and the words they write, every widget's tool tip, status
// tip, What's This, accessible name and description and its "text", the captions and legends of the panes, the header
inline QList<QPair<QString, QString>> textsOfTab(mx::ui::NetworkTab *tab)
{
    QList<QPair<QString, QString>> seen;   // where, text
    const auto cells = [&seen](const QString &where, const QAbstractItemModel *m) {
        if (!m) return;
        for (int c = 0; c < m->columnCount(); ++c)   // [rev2] and the tool tip of the header section
            for (int role : {int(Qt::DisplayRole), int(Qt::ToolTipRole)})
                seen << qMakePair(where + QStringLiteral(" header %1").arg(c), m->headerData(c, Qt::Horizontal, role).toString());
        for (int r = 0; r < m->rowCount(); ++r)
            for (int c = 0; c < m->columnCount(); ++c)
                for (int role : {int(Qt::DisplayRole), int(Qt::ToolTipRole), int(Qt::AccessibleTextRole)})
                    seen << qMakePair(QStringLiteral("%1 cell %2,%3").arg(where, QString::number(r), QString::number(c)), m->index(r, c).data(role).toString());
    };
    cells(QStringLiteral("list"), tab->model());
    for (QAbstractItemView *v : tab->findChildren<QAbstractItemView *>())
        if (v != tab->list()) cells(v->objectName(), v->model());
    for (MapCanvas *c : tab->findChildren<MapCanvas *>()) {
        c->refresh();
        for (const MapHit &h : c->hits()) seen << qMakePair(c->objectName() + QStringLiteral(" tip"), h.tipText());
        for (const QString &t : textsDrawn(c)) seen << qMakePair(c->objectName() + QStringLiteral(" words"), t);
    }
    QList<QWidget *> widgets = tab->findChildren<QWidget *>();
    widgets.prepend(tab);
    for (QWidget *w : std::as_const(widgets)) {
        const QString where = QString::fromLatin1(w->metaObject()->className()) + QLatin1Char(' ') + w->objectName();
        seen << qMakePair(where + QStringLiteral(" toolTip"), w->toolTip()) << qMakePair(where + QStringLiteral(" statusTip"), w->statusTip())
             << qMakePair(where + QStringLiteral(" whatsThis"), w->whatsThis()) << qMakePair(where + QStringLiteral(" accessibleName"), w->accessibleName())
             << qMakePair(where + QStringLiteral(" accessibleDescription"), w->accessibleDescription());
        const QVariant text = w->property("text");
        if (text.typeId() == QMetaType::QString) seen << qMakePair(where + QStringLiteral(" text"), text.toString());
        if (auto *pane = qobject_cast<mx::ui::MapPane *>(w)) {
            seen << qMakePair(where + QStringLiteral(" caption"), pane->caption());
            for (const mx::ui::LegendEntry &e : pane->legend()) seen << qMakePair(where + QStringLiteral(" legend"), e.text);
        }
    }
    seen << qMakePair(QStringLiteral("header"), tab->stateText());
    return seen;
}

// the first of `words` the tab shows anywhere (textsOfTab), as text; empty: none of them
inline QString wordsShown(mx::ui::NetworkTab *tab, const QStringList &words, const QList<QPair<QString, QString>> &more = {})
{
    const QList<QPair<QString, QString>> seen = textsOfTab(tab) + more;
    for (const auto &s : seen)
        for (const QString &w : words)
            if (!w.isEmpty() && s.second.contains(w, Qt::CaseInsensitive))
                return QStringLiteral("%1 shows \"%2\": %3").arg(s.first, w, s.second.left(200));
    return {};
}

using Seen = QList<QPair<QString, QString>>;

// [rev2] every text a window shows or says: its title, and of each widget in it the tool tip, status tip, What's This,
// accessible name and description, its text (a label, a button, a line edit, a message box with its informative and
// detailed text, a text view), its placeholder, the entries of a combo box and the cells (and headers) of a list
inline void textsOfWindow(QWidget *w, const QString &where, Seen &seen)
{
    seen << qMakePair(where + QStringLiteral(" title"), w->windowTitle());
    QList<QWidget *> all = w->findChildren<QWidget *>();
    all.prepend(w);
    for (QWidget *c : std::as_const(all)) {
        const QString at = where + QLatin1Char(' ') + QString::fromLatin1(c->metaObject()->className()) + QLatin1Char(' ') + c->objectName();
        seen << qMakePair(at + QStringLiteral(" toolTip"), c->toolTip()) << qMakePair(at + QStringLiteral(" statusTip"), c->statusTip())
             << qMakePair(at + QStringLiteral(" whatsThis"), c->whatsThis()) << qMakePair(at + QStringLiteral(" accessibleName"), c->accessibleName())
             << qMakePair(at + QStringLiteral(" accessibleDescription"), c->accessibleDescription());
        for (const char *prop : {"text", "plainText", "placeholderText", "informativeText", "detailedText", "currentText"}) {
            const QVariant v = c->property(prop);
            if (v.typeId() == QMetaType::QString) seen << qMakePair(at + QLatin1Char(' ') + QLatin1String(prop), v.toString());
        }
        if (auto *box = qobject_cast<QComboBox *>(c))
            for (int i = 0; i < box->count(); ++i) seen << qMakePair(at + QStringLiteral(" item"), box->itemText(i));
        if (auto *v = qobject_cast<QAbstractItemView *>(c); v && v->model()) {
            const QAbstractItemModel *m = v->model();
            for (int col = 0; col < m->columnCount(); ++col) seen << qMakePair(at + QStringLiteral(" header"), m->headerData(col, Qt::Horizontal).toString());
            std::function<void(const QModelIndex &)> rows = [&](const QModelIndex &parent) {
                for (int r = 0; r < m->rowCount(parent); ++r)
                    for (int col = 0; col < m->columnCount(parent); ++col) {
                        const QModelIndex i = m->index(r, col, parent);
                        for (int role : {int(Qt::DisplayRole), int(Qt::ToolTipRole)}) seen << qMakePair(at + QStringLiteral(" cell"), i.data(role).toString());
                        if (col == 0) rows(i);
                    }
            };
            rows(QModelIndex());
        }
    }
}

// [rev2] every entry of a menu (and of its submenus): its text, tool tip and status tip
inline void textsOfMenu(QMenu *menu, const QString &where, Seen &seen)
{
    for (QAction *a : menu->actions()) {
        seen << qMakePair(where + QStringLiteral(" entry"), a->text()) << qMakePair(where + QStringLiteral(" entry toolTip"), a->toolTip())
             << qMakePair(where + QStringLiteral(" entry statusTip"), a->statusTip());
        if (a->menu()) textsOfMenu(a->menu(), where + QStringLiteral(" > ") + a->text(), seen);
    }
}

// [rev2] what the main window shows around the page: its title (the tray's tip is the title), the tray icon's own tip,
// every status bar's fields, their tips and summary
inline void textsAroundTab(mx::ui::NetworkTab *tab, Seen &seen)
{
    QWidget *mw = tab->window();
    seen << qMakePair(QStringLiteral("main window title"), mw->windowTitle());
    for (QSystemTrayIcon *t : mw->findChildren<QSystemTrayIcon *>()) seen << qMakePair(QStringLiteral("tray tip"), t->toolTip());
    for (mx::ui::StatusBar *b : mw->findChildren<mx::ui::StatusBar *>()) {
        for (const QString &f : b->fields()) seen << qMakePair(QStringLiteral("status bar field"), f);
        for (const QString &f : b->fieldTips()) seen << qMakePair(QStringLiteral("status bar tip"), f);
        seen << qMakePair(QStringLiteral("status bar summary"), b->shownSummary()) << qMakePair(QStringLiteral("status bar toolTip"), b->toolTip());
    }
}

// [rev2] closes a window as the user does who changes nothing: Cancel (the Escape button of a message box), reject
inline void closeWindow(QWidget *w)
{
    if (auto *box = qobject_cast<QMessageBox *>(w)) {
        if (QAbstractButton *b = box->escapeButton()) b->click();
        else box->reject();
    } else if (auto *d = qobject_cast<QDialog *>(w)) {
        d->reject();
    } else {
        w->close();
    }
}

// [rev2] what `act` opens, read: every modal window that comes (Edit, Add, a question, a warning, the window after a
// window) is read while it is the active one, then `drive` may act on it (true: it did, the window stays) or it is
// closed (closeWindow); a window that is not modal (Server Messages, Connection Test) is read after `act`, then closed.
// The count of windows read
inline int windowsOf(const QString &where, const std::function<void()> &act, Seen &seen, const std::function<bool(QWidget *, int)> &drive = {})
{
    QSet<QWidget *> before;
    for (QWidget *w : QApplication::topLevelWidgets())
        if (w->isVisible()) before.insert(w);
    int n = 0;
    QTimer t;
    QObject::connect(&t, &QTimer::timeout, [&] {
        QWidget *w = QApplication::activeModalWidget();
        if (!w) return;
        textsOfWindow(w, QStringLiteral("%1, window %2").arg(where).arg(n), seen);
        const int step = n++;
        if (n < 12 && drive && drive(w, step)) return;
        closeWindow(w);
    });
    t.start(20);
    act();
    QTest::qWait(80);   // a window after the window
    t.stop();
    for (QWidget *w : QApplication::topLevelWidgets()) {
        const Qt::WindowType type = w->windowType();
        if (!w->isVisible() || before.contains(w) || qobject_cast<QMenu *>(w) || type == Qt::ToolTip || type == Qt::Popup) continue;
        textsOfWindow(w, QStringLiteral("%1, window %2").arg(where).arg(n++), seen);
        w->close();
    }
    QCoreApplication::processEvents();
    return n;
}

// [rev2] a port of an address as a secret: "port:<n>" in the list of secrets is found as a whole number. A port counts
// when others would not write the number for something else: five digits, and not one of the usual ports of a network
inline QStringList portsOf(const QStringList &addresses)
{
    QStringList l;
    for (const QString &a : addresses) {
        const qsizetype c = a.lastIndexOf(QLatin1Char(':'));
        if (c < 0 || (a.startsWith(QLatin1Char('[')) && a.lastIndexOf(QLatin1Char(']')) > c)) continue;
        bool ok = false;
        const int p = a.mid(c + 1).toInt(&ok);
        if (ok && p >= 10000 && p != 51413 && p != 65535) l << QStringLiteral("port:%1").arg(p);
    }
    l.removeDuplicates();
    return l;
}

// [rev2] the first of `secrets` (hosts, addresses, IDs, "port:<n>") in `seen`, as text; empty: none
inline QString secretIn(const Seen &seen, const QStringList &secrets)
{
    QStringList words, ports;
    for (const QString &w : secrets)
        if (w.startsWith(QLatin1String("port:"))) ports << w.mid(5);
        else if (!w.isEmpty()) words << w;
    // the ports in one expression, made once (a text after another: thousands of them on a busy tab)
    const QRegularExpression port(QStringLiteral("(?<![\\d.,])(%1)(?!\\d)").arg(ports.join(QLatin1Char('|'))));
    QSet<QString> looked;
    for (const auto &s : seen) {
        if (s.second.isEmpty() || looked.contains(s.second)) continue;
        looked.insert(s.second);
        for (const QString &w : std::as_const(words))
            if (s.second.contains(w, Qt::CaseInsensitive)) return QStringLiteral("%1 shows \"%2\": %3").arg(s.first, w, s.second.left(200));
        if (const QRegularExpressionMatch m = port.match(s.second); !ports.isEmpty() && m.hasMatch())
            return QStringLiteral("%1 shows the port %2: %3").arg(s.first, m.captured(1), s.second.left(200));
    }
    return {};
}

// [rev2] how many windows a chain read (the walker names them "..., window <n>")
inline int windowsOfLink(const Seen &chain)
{
    QSet<QString> w;
    for (const auto &c : chain)
        if (c.first.endsWith(QLatin1String(" title"))) w.insert(c.first);
    return int(w.size());
}

// the server rows of the tab's model
inline QStringList serverIdsOf(const mx::ui::ServerModel *m)
{
    QStringList l;
    for (int r = 0; r < m->rowCount(); ++r)
        if (m->index(r, 0).data(mx::ui::KindRole).toInt() == 1) l << m->index(r, 0).data(mx::ui::IdRole).toString();
    return l;
}

// one look with addresses hidden on the page (shown again before it returns): every text of the tab, and what an
// enabled "Copy ..." entry of the menu of all rows copies. [rev2] also: a row of the walker's own among the rows (an
// address with a port of five digits, a name and a description that name addresses); the selected row's texts when Hide
// Addresses is switched on (the tab keeps its selection); every entry of the menus with its tips; the main window's
// title, status bars and tray tip; and every window the page opens for a row (Edit, Remove's question, View Server
// Messages, Add with the windows after a wrong ed3k link and after a refused node, the Connection Test), read while it is
// open and closed again (Cancel). Ports of five digits of the rows and of the map's nodes count as secrets too
inline QString hiddenOnce(mx::ui::NetworksPage *page, mx::ui::NetworkTab *tab, const QStringList &secretsIn)
{
    mx::ui::ServerModel *m = tab->model();
    // the walker's row: an address of the documentation range with a distinctive port, a name and a description that
    // name it and another address (the description is said by the State column of a row with an error)
    mx::ServerEntry probe;
    probe.net = tab->net();
    probe.id = QStringLiteral("walker-row");
    probe.address = QStringLiteral("198.51.100.178:47125");
    // and characters that turn a text around or hide (U+202E, U+2066, U+200B): outside text follows the rule of mapText
    probe.name = QStringLiteral("Probe 198.51.100.178:47125 hub ") + QChar(0x202E) + QStringLiteral("buh") + QChar(0x2066) + QChar(0x200B);
    probe.description = mx::TypedText::outside(QStringLiteral("Refused: your IP is 203.0.113.178, ask hub.example.net:47126 ") + QChar(0x202E) + QStringLiteral("!"));
    probe.state = mx::ConnState::Error;
    const bool withProbe = tab->net() != mx::Net::Unknown;
    mx::NetworkService *net = tab->core()->network();
    const QStringList realIds = serverIdsOf(m);
    if (withProbe) m->setServers(net->servers(tab->net()) << probe);
    QStringList secrets = secretsIn;
    if (withProbe) secrets << QStringLiteral("198.51.100.178") << QStringLiteral("203.0.113.178") << QStringLiteral("hub.example.net") << QStringLiteral("203.0.113.179")
                           << QStringLiteral("2001:db8::179") << QStringLiteral("port:47126") << QStringLiteral("port:47127");
    QStringList addresses{probe.address};
    for (const mx::MapNode &n : tab->view()->map().nodes) addresses << n.address;
    for (const mx::ServerEntry &e : net->servers(tab->net())) addresses << e.address;
    struct Shown {
        mx::ui::NetworksPage *page;
        mx::ui::NetworkTab *tab;
        bool probe;
        ~Shown()
        {
            page->setAddressesHidden(false);
            if (probe) tab->model()->setServers(tab->core()->network()->servers(tab->net()));
        }
    } shownAgain{page, tab, withProbe};
    QList<QPair<QString, QString>> copied;
    Seen seen;
    // the Connection Test with its own switch off and Hide Addresses off: the addresses it shows are secrets of the look
    // with Hide Addresses on (its window must follow the page's switch)
    QPushButton *test = nullptr;   // "btnConnectionTest_<tab>"
    for (QPushButton *b : tab->findChildren<QPushButton *>())
        if (b->objectName().startsWith(QLatin1String("btnConnectionTest"))) test = b;
    const bool withTest = test && test->isEnabled() && test->isVisible();
    mx::Settings *settings = tab->core()->settings();
    const bool diagHide = settings->b(mx::keys::diag::HideAddresses);
    const auto diagBack = qScopeGuard([&] { settings->setValue(QString(mx::keys::diag::HideAddresses), diagHide); });
    if (withTest) {
        settings->setValue(QString(mx::keys::diag::HideAddresses), false);
        if (auto *d = mx::ui::ConnectionTestDialog::instance()) d->close();
        QCoreApplication::processEvents();
        Seen open;
        const qsizetype before = secrets.size();
        if (windowsOf(QStringLiteral("Connection Test, addresses shown"), [test] { test->click(); }, open) == 0) return QStringLiteral("the Connection Test opened no window");
        static const QRegularExpression quad(QStringLiteral("(?<![\\d.])(\\d{1,3}(?:\\.\\d{1,3}){3})(?![\\d.])"));
        for (const auto &o : std::as_const(open))
            for (auto it = quad.globalMatch(o.second); it.hasNext();)
                if (const QString a = it.next().captured(1); !a.startsWith(QLatin1String("127.")) && !a.startsWith(QLatin1String("0."))) secrets << a;
        secrets.removeDuplicates();
        if (secrets.size() == before) return QStringLiteral("the Connection Test shows no address with its switch off");
    }
    // the first row selected before Hide Addresses is switched on: its texts (a detail, a pane that follows the selection)
    if (!realIds.isEmpty()) {
        tab->list()->clearSelection();
        tab->list()->setCurrentIndex(tab->list()->mapFromSource(m->indexOf(realIds.first())));
    }
    page->setAddressesHidden(true);
    seen << textsOfTab(tab);
    textsAroundTab(tab, seen);
    tab->list()->clearSelection();
    const auto menuOf = [&](const QString &where, const QModelIndex &at) -> QMenu * {
        uib::armMenu();
        tab->showMenu(tab->list()->mapFromSource(at), tab->mapToGlobal(QPoint(40, 40)));
        QMenu *menu = uib::waitMenu("hiddenLies");
        if (menu) textsOfMenu(menu, where, seen);
        return menu;
    };
    const auto entry = [](QMenu *menu, const QString &text) -> QAction * {
        for (QAction *a : menu->actions())
            if (a->text().remove(QLatin1Char('&')) == text) return a;
        return nullptr;
    };
    if (m->rowCount() > 0) {
        tab->list()->selectAll();
        QMenu *menu = menuOf(QStringLiteral("menu of all rows"), m->index(0, 0));
        if (!menu) return QStringLiteral("no menu");
        QList<QAction *> copies;
        for (QAction *a : menu->actions())
            if (a->text().remove(QLatin1Char('&')).startsWith(QLatin1String("Copy")) && a->isEnabled()) copies << a;
        for (QAction *a : copies) {
            QGuiApplication::clipboard()->clear();
            a->trigger();
            copied << qMakePair(a->text(), QGuiApplication::clipboard()->text());
        }
        menu->close();
        tab->list()->clearSelection();
    }
    // the windows of a row: the first server row of the network, then the walker's own
    int opened = 0;   // windows of rows
    QStringList rows = realIds.mid(0, 1);
    if (withProbe) rows << probe.id;
    for (const QString &id : rows) {
        for (const QString &text : {QStringLiteral("Edit"), QStringLiteral("Remove"), QStringLiteral("View Server Messages")}) {
            const QModelIndex at = m->indexOf(id);
            if (!at.isValid()) continue;
            tab->list()->setCurrentIndex(tab->list()->mapFromSource(at));
            QPointer<QMenu> menu = menuOf(QStringLiteral("menu of row ") + id, at);
            if (!menu) return QStringLiteral("no menu of a row");
            QAction *a = entry(menu, text);
            if (a && a->isEnabled()) {   // the menu (and its entry) is gone after the window
                // a server's message while its window is open names the user's address (as eD2k servers greet)
                const mx::Net n = tab->net();
                const auto act = [a, net, n, id, text] {
                    a->trigger();
                    if (text == QLatin1String("View Server Messages"))
                        emit net->serverMessageReceived(mx::ServerMessage{n, id, QString(), QStringLiteral("Welcome, your IP is 203.0.113.179, seen from [2001:db8::179]:47127 ") + QChar(0x202E),
                                                                         QDateTime::currentDateTime()});
                };
                if (windowsOf(text + QStringLiteral(" of row ") + id, act, seen) == 0)
                    return QStringLiteral("%1 of row %2 opened no window").arg(text, id);
                ++opened;
            }
            if (menu) menu->close();
            tab->list()->clearSelection();
        }
    }
    // Add: an empty window (nothing of the list in it); on a tab that adds by link (ed3k: one field, no port) a wrong
    // link that names an address, then a link of a node the network refuses
    if (auto *add = tab->findChild<QPushButton *>(QStringLiteral("btnSrvAdd_") + tab->key()); add && add->isEnabled() && add->isVisible()) {
        if (windowsOf(QStringLiteral("Add"), [add] { add->click(); }, seen) == 0) return QStringLiteral("Add opened no window");
        const QString wrong = QStringLiteral("ed3k:node?id=12&ep=198.51.100.177:47123");
        const QString refused = QStringLiteral("ed3k:node?id=00112233445566778899aabbccddee0f&ep=192.168.1.177:47124");
        for (const QString &link : {wrong, refused}) {
            bool byLink = false, typed = false;
            Seen chain;
            windowsOf(QStringLiteral("Add ") + link, [add] { add->click(); }, chain, [&](QWidget *w, int) {
                auto *host = w->findChild<QLineEdit *>(QStringLiteral("serverHost"));
                auto *port = w->findChild<QLineEdit *>(QStringLiteral("serverPort"));
                if (!host || !port || typed) return false;
                byLink = port->isHidden();
                if (!byLink) return false;
                host->setText(link);   // the user types the link (the window may show what was typed)
                typed = true;
                static_cast<QDialog *>(w)->accept();
                return true;
            });
            if (!byLink) break;
            if (chain.size() < 2 || windowsOfLink(chain) < 2) return QStringLiteral("Add %1: no window after the link").arg(link);
            for (const auto &c : std::as_const(chain))
                if (c.second != link) seen << c;
        }
        secrets << QStringLiteral("198.51.100.177") << QStringLiteral("port:47123") << QStringLiteral("192.168.1.177") << QStringLiteral("port:47124");
    }
    // the Connection Test the page's button opens (it may be open already: closed first, to be read when it opens)
    if (withTest) {
        if (auto *d = mx::ui::ConnectionTestDialog::instance()) d->close();
        QCoreApplication::processEvents();
        if (windowsOf(QStringLiteral("Connection Test"), [test] { test->click(); }, seen) == 0) return QStringLiteral("the Connection Test opened no window");
    }
    secrets << portsOf(addresses);
    secrets.removeDuplicates();
    if (qEnvironmentVariableIsSet("MX_WALKER_SAY"))
        qInfo("[walker] %s: %lld texts, %d row windows, secrets %s", qPrintable(tab->key()), qint64(seen.size()), opened, qPrintable(secrets.join(QLatin1Char(' '))));
    // the tab once more, as it is after the windows (with Hide Addresses still on), and what the Copy entries copied
    seen << textsOfTab(tab) << copied;
    const QString lie = secretIn(seen, secrets);
    if (!lie.isEmpty()) return lie;
    // outside text by the rule of mapText: nothing turns a text around or hides in it
    for (const auto &t : std::as_const(seen))
        for (const QChar c : {QChar(0x202E), QChar(0x2066), QChar(0x200B)})
            if (t.second.contains(c))
                return QStringLiteral("%1 has U+%2: %3").arg(t.first, QString::number(c.unicode(), 16).toUpper(), t.second.left(200));
    return {};
}

// Hide Addresses in all places (textsOfTab and the Copy entries): with addresses hidden on the page, none of `secrets`
// (addresses, hosts, IDs, names the classic page hides) is shown or said anywhere on the tab. [maps-618] F-1: twice, on
// the live tab and on the paused one (Pause, then Hide: the frozen map is made again at once); a tab paused already is
// looked at paused only. The tab's map stays (after Go On it is shown again). Shows the addresses again before it
// returns. Empty: all right
inline QString hiddenLies(mx::ui::NetworksPage *page, mx::ui::NetworkTab *tab, const QStringList &secrets)
{
    auto *b = tab->findChild<QPushButton *>(QStringLiteral("btnMapPause_") + tab->key());
    const bool wasPaused = tab->isPaused();
    if (!wasPaused) {
        const QString live = hiddenOnce(page, tab, secrets);
        if (!live.isEmpty() || !b || b->isHidden()) return live.isEmpty() ? QString() : QStringLiteral("live: ") + live;
    }
    const mx::NetworkMap shown = tab->view()->map();
    const mx::MapHistory history = tab->view()->history();
    if (!wasPaused) b->click();                          // Pause, then Hide
    const QString paused = hiddenOnce(page, tab, secrets);
    if (!wasPaused) {
        b->click();                                      // Go On takes the core's map: the row's map again
        tab->showMap(shown, history);
    }
    return paused.isEmpty() ? QString() : QStringLiteral("paused: ") + paused;
}

// [maps-618] F-2, THE Forget row: the user clears the search history (the core's clearHistory()) and no word of a search
// (`words`, which the tab must show first) is shown or said anywhere on the tab (textsOfTab):
// * a paused tab on the screen, at once and after Go On;
// * a paused tab that is not on the screen during the Forget (another tab is), when it is shown again, and after Go On.
// Before the second, a search brings the runs back (the demo core). Ends live, on the tab, with the core's map. Empty:
// all right
inline QString forgetLies(mx::ui::NetworksPage *page, mx::ui::NetworkTab *tab, mx::Core *core, const QStringList &words)
{
    auto *b = tab->findChild<QPushButton *>(QStringLiteral("btnMapPause_") + tab->key());
    if (!b || b->isHidden()) return QStringLiteral("no Pause button");
    if (tab->isPaused()) b->click();
    page->selectSubTab(tab->key());
    const auto search = [core] {
        mx::SearchQuery q;
        q.text = QStringLiteral("anything");
        core->search()->stopSearch(core->search()->startSearch(q));
    };
    search();
    if (wordsShown(tab, words).isEmpty()) return QStringLiteral("the tab shows none of the words before the Forget");
    b->click();                                          // paused, on the screen
    core->search()->clearHistory();
    if (const QString w = wordsShown(tab, words); !w.isEmpty()) return QStringLiteral("paused: ") + w;
    if (!tab->isPaused()) return QStringLiteral("the Forget ended the Pause");
    b->click();
    if (const QString w = wordsShown(tab, words); !w.isEmpty()) return QStringLiteral("after Go On: ") + w;
    search();                                            // the runs come back
    if (wordsShown(tab, words).isEmpty()) return QStringLiteral("a new search did not bring the words back");
    b->click();                                          // paused, then another tab
    page->selectSubTab(QStringLiteral("overview"));
    core->search()->clearHistory();
    page->selectSubTab(tab->key());
    if (const QString w = wordsShown(tab, words); !w.isEmpty()) return QStringLiteral("not on the screen during the Forget, paused: ") + w;
    b->click();
    if (const QString w = wordsShown(tab, words); !w.isEmpty()) return QStringLiteral("not on the screen during the Forget, after Go On: ") + w;
    search();
    return {};
}

// [maps-618] THE tick row, for every tab: the base's tick runs while the tab is on the screen and stops while it is
// paused (every age stands still), and runs again after Go On. Empty: all right
inline QString tickLies(mx::ui::NetworkTab *tab)
{
    auto *b = tab->findChild<QPushButton *>(QStringLiteral("btnMapPause_") + tab->key());
    if (!b || b->isHidden()) return QStringLiteral("no Pause button");
    if (tab->isPaused()) b->click();
    if (!tab->isVisible()) return QStringLiteral("the tab is not on the screen");
    if (!tab->view()->ageTickRunning()) return QStringLiteral("no tick on the live tab");
    QList<int> before;
    const QList<MapCanvas *> canvases = tab->findChildren<MapCanvas *>();
    for (MapCanvas *c : canvases) {
        c->grab();
        before << c->draws();
    }
    const qint64 now = tab->view()->now();
    b->click();
    const qint64 frozen = tab->view()->now();
    // [mac-617] what the click itself set going lands first (the button's new word lays the tab out again; under a real
    // window system the window's size and expose events come later than offscreen): well under the tick's second
    QTest::qWait(150);
    for (MapCanvas *c : canvases) c->grab();
    QList<int> atPause;
    QList<QSize> sizeAtPause;
    for (MapCanvas *c : canvases) {
        atPause << c->draws();
        sizeAtPause << c->size() * c->devicePixelRatioF();
    }
    tab->view()->tickForTests();
    tab->view()->tickForTests();
    QTest::qWait(2 * mx::ui::NetworkView::kAgeTickMs + 200);
    for (qsizetype i = 0; i < canvases.size(); ++i) {
        canvases.at(i)->grab();
        if (canvases.at(i)->draws() != atPause.at(i)) {
            // [mac-617] a canvas the window system gave another size meanwhile draws for its new size: that is no tick
            // (Mac run 7, arm64, its screen smaller than the window). Said, not counted
            const QSize sizeNow = canvases.at(i)->size() * canvases.at(i)->devicePixelRatioF();
            if (sizeNow != sizeAtPause.at(i)) {
                qInfo("%s drew while paused for a new size (%dx%d to %dx%d pixels), not a tick", qPrintable(canvases.at(i)->objectName()),
                      sizeAtPause.at(i).width(), sizeAtPause.at(i).height(), sizeNow.width(), sizeNow.height());
                continue;
            }
            b->click();
            return QStringLiteral("%1 drew while paused (%2 draws, %3x%4 pixels as at the Pause)")
                .arg(canvases.at(i)->objectName()).arg(canvases.at(i)->draws() - atPause.at(i)).arg(sizeNow.width()).arg(sizeNow.height());
        }
    }
    const bool frozenClock = tab->view()->now() == frozen;
    b->click();
    if (!frozenClock) return QStringLiteral("the clock ran while paused");
    if (now > frozen) return QStringLiteral("Pause went back in time");
    if (!tab->view()->ageTickRunning()) return QStringLiteral("no tick after Go On");
    return {};
}

// [maps-618] THE sort row, for every tab: each column of the tab's list flagged as numbers (aligned to the right) sorts
// by number. Its sort value is a number on every row, and the list sorts by that value: 9, 10 and 100 come in that
// order, not as the texts "10" < "100" < "9". Empty: all right
inline QString numericSortLies(mx::ui::NetworkTab *tab)
{
    const mx::ui::ServerModel *m = tab->model();
    if (m->rowCount() == 0) return QStringLiteral("the list has no rows");
    const auto isNumber = [](const QVariant &v) {
        switch (v.typeId()) {
        case QMetaType::Int: case QMetaType::UInt: case QMetaType::LongLong: case QMetaType::ULongLong: case QMetaType::Double:
        case QMetaType::Long: case QMetaType::ULong: case QMetaType::Float: return true;
        default: return false;
        }
    };
    int numeric = 0;
    for (int c = 0; c < m->columnCount(); ++c) {
        if (!(Qt::Alignment(m->headerData(c, Qt::Horizontal, Qt::TextAlignmentRole).toInt()) & Qt::AlignRight)) continue;
        ++numeric;
        for (int r = 0; r < m->rowCount(); ++r) {
            const QVariant v = m->index(r, c).data(mx::ui::SortRole);
            if (!isNumber(v))
                return QStringLiteral("the column \"%1\" sorts the row \"%2\" by %3 \"%4\"")
                    .arg(m->headerData(c, Qt::Horizontal, Qt::DisplayRole).toString(), m->index(r, c).data().toString(), QString::fromLatin1(v.typeName()), v.toString());
        }
    }
    if (numeric == 0) return {};                         // (the I2P list has none)
    // the list sorts by the sort value of the model: 9, 10, 100 as numbers
    const auto *proxy = qobject_cast<const QSortFilterProxyModel *>(tab->list()->model());
    if (!proxy || proxy->sourceModel() != m) return QStringLiteral("the list does not sort through a proxy of the model");
    if (proxy->sortRole() != mx::ui::SortRole) return QStringLiteral("the list does not sort by the sort value");
    QStandardItemModel three;
    for (const int n : {100, 9, 10}) {
        auto *item = new QStandardItem(QString::number(n));
        item->setData(n, mx::ui::SortRole);
        three.appendRow(item);
    }
    QSortFilterProxyModel same;
    same.setSortRole(proxy->sortRole());
    same.setSortCaseSensitivity(proxy->sortCaseSensitivity());
    same.setSourceModel(&three);
    same.sort(0);
    QStringList order;
    for (int r = 0; r < same.rowCount(); ++r) order << same.index(r, 0).data().toString();
    if (order != QStringList{QStringLiteral("9"), QStringLiteral("10"), QStringLiteral("100")}) return QStringLiteral("9, 10, 100 sort as ") + order.join(QStringLiteral(", "));
    return {};
}

// [maps-618] F-13 THE row of whole numbers, for every tab: a column of numbers (aligned to the right) is wide enough for
// each of its values with the margins the list draws (2 px before, 4 px after, ui/kit/list_view.cpp, and in the last
// column the room kept clear of the scroll bar, MxListView::lastColumnRoom(), at least 4 px), and it ends inside the
// viewport, left of the scroll bar. Empty: all right
inline QString numbersFitLies(mx::ui::NetworkTab *tab)
{
    mx::ui::MxListView *list = tab->list();
    QCoreApplication::processEvents();                   // the layout as the screen has it (no new layout of the columns)
    const mx::ui::ServerModel *m = tab->model();
    const QFontMetrics fm(list->font());
    const QHeaderView *h = list->header();
    if (list->lastColumnRoom() < mx::ui::S(4)) return QStringLiteral("the last column has no room before the scroll bar");
    int last = -1;
    for (int v = 0; v < h->count(); ++v)
        if (!h->isSectionHidden(h->logicalIndex(v))) last = h->logicalIndex(v);
    for (int c = 0; c < m->columnCount(); ++c) {
        if (h->isSectionHidden(c) || !(Qt::Alignment(m->headerData(c, Qt::Horizontal, Qt::TextAlignmentRole).toInt()) & Qt::AlignRight)) continue;
        const int left = h->sectionViewportPosition(c), width = h->sectionSize(c);
        if (left + width > list->viewport()->width())
            return QStringLiteral("the column \"%1\" ends at %2, the viewport at %3").arg(m->headerData(c, Qt::Horizontal, Qt::DisplayRole).toString()).arg(left + width).arg(list->viewport()->width());
        for (int r = 0; r < m->rowCount(); ++r) {
            const QString text = m->index(r, c).data().toString();
            const int need = fm.horizontalAdvance(text) + mx::ui::S(2) + mx::ui::S(4) + (c == last ? list->lastColumnRoom() : 0);
            if (need > width)
                return QStringLiteral("the column \"%1\" (%2 px) cuts \"%3\" (%4 px)").arg(m->headerData(c, Qt::Horizontal, Qt::DisplayRole).toString()).arg(width).arg(text).arg(need);
        }
    }
    return {};
}

// [maps-618] THE label row, for every tab: a picture with room for them writes the names of the nodes whole. Drawn at a
// size with room to spare, no word of a picture is a node's name cut short ("Lim...") while that name is narrower than
// the room a label has at the least (100 px). Empty: all right
inline QString labelsCutLies(mx::ui::NetworkTab *tab)
{
    QStringList names;
    for (const mx::MapNode &n : tab->view()->map().nodes)
        if (!n.name.trimmed().isEmpty()) names << n.name;
    if (names.isEmpty()) return {};
    static const QString dots = QStringLiteral("...");
    for (MapCanvas *c : tab->findChildren<MapCanvas *>()) {
        if (!c->painter() || !c->message().isEmpty()) continue;
        const QSize size(1800, 1200);
        TextLog log(size);
        {
            QPainter p(&log);
            p.setFont(c->font());
            QList<MapHit> hits;
            c->painter()(p, QRect(QPoint(0, 0), size), hits);
        }
        const QFontMetrics fm(c->font());
        for (const QString &t : log.texts()) {
            if (!t.endsWith(dots) && !t.endsWith(QChar(0x2026))) continue;
            const QString stem = t.endsWith(dots) ? t.chopped(dots.size()) : t.chopped(1);
            for (const QString &n : std::as_const(names))
                if (n != t && n.startsWith(stem) && fm.horizontalAdvance(n) <= 100)
                    return QStringLiteral("%1 writes \"%2\" for the name \"%3\"").arg(c->objectName(), t, n);
        }
    }
    return {};
}

// [maps-618] B1 THE row of the program's own words: with addresses hidden on the page, each of `words` (the label of
// this computer's node, words of states and kinds: texts of OctoMX, never an address) is still shown somewhere on the tab
// (textsOfTab), as it is without Hide. Shows the addresses again before it returns. Empty: all right
inline QString ownWordsLies(mx::ui::NetworksPage *page, mx::ui::NetworkTab *tab, const QStringList &words)
{
    const auto missing = [&]() -> QString {
        const QList<QPair<QString, QString>> seen = textsOfTab(tab);
        for (const QString &w : words) {
            bool found = false;
            for (const auto &s : seen) found = found || s.second.contains(w);
            if (!found) return w;
        }
        return {};
    };
    if (const QString w = missing(); !w.isEmpty()) return QStringLiteral("\"%1\" is not shown even without Hide Addresses").arg(w);
    struct Shown {
        mx::ui::NetworksPage *page;
        ~Shown() { page->setAddressesHidden(false); }
    } shownAgain{page};
    page->setAddressesHidden(true);
    if (const QString w = missing(); !w.isEmpty()) return QStringLiteral("with Hide Addresses \"%1\" is gone").arg(w);
    return {};
}

// [maps-618] B3 THE row of counts: no text of the tab (textsOfTab) has a run of 5 or more digits: a count is written in
// the page's number form ("98,123,456"). Not counts: an ID, a hash, an address with or without its port, a port, a
// version, a time of day or a date (the list's ID, Address and Version columns, a word with ':' or '.' between digits,
// hexadecimal of 8 or more, "port 41234", "TCP 41234"). Empty: all right
inline QString longNumbersLies(mx::ui::NetworkTab *tab)
{
    static const QRegularExpression notCounts(QStringLiteral(
        "\\S*\\d[.:]\\d\\S*"                                  // an address, a host:port, a version, a time, a date
        "|\\b[0-9a-fA-F]{8,}\\b"                              // an ID, a hash
        "|(?:[Pp]ort|TCP|UDP|tcp|udp)s? \\d+"                 // a port
        "|\\S*/\\S*"));                                       // a link, a path
    static const QRegularExpression five(QStringLiteral("(?<!\\w)\\d{5,}(?!\\w)"));   // a whole word: "mapleleaf_12018" is a name
    QSet<int> idColumns;
    const mx::ui::ServerModel *m = tab->model();
    for (int c = 0; c < m->columnCount(); ++c) {
        const QString t = m->headerData(c, Qt::Horizontal, Qt::DisplayRole).toString();
        if (t == QLatin1String("ID") || t == QLatin1String("Address") || t == QLatin1String("Version") || t.contains(QLatin1String("Hash"))) idColumns << c;
    }
    for (const auto &[where, text] : textsOfTab(tab)) {
        if (where.startsWith(QLatin1String("list cell "))) {
            const int c = where.section(QLatin1Char(','), 1, 1).toInt();
            if (idColumns.contains(c)) continue;
        }
        QString t = text;
        t.replace(notCounts, QStringLiteral(" "));
        if (const QRegularExpressionMatch k = five.match(t); k.hasMatch())
            return QStringLiteral("%1 writes the count %2 without the page's number form: %3").arg(where, k.captured(0), text.left(200));
    }
    return {};
}

// [maps-618] B5 THE row of text columns, the twin of numbersFitLies(): while another column of the tab's list has more
// room than its texts need (MxListView::contentWidth()), no column cuts a text of its own. The layout as the screen has
// it after the rows came. Empty: all right
inline QString textsCutLies(mx::ui::NetworkTab *tab)
{
    mx::ui::MxListView *list = tab->list();
    QTest::qWait(1);                                     // the new layout after the rows (one pass of the event loop)
    QCoreApplication::processEvents();
    const QHeaderView *h = list->header();
    const QAbstractItemModel *m = list->model();
    int spare = 0;
    QString cut;
    for (int c = 0; c < m->columnCount(); ++c) {
        if (h->isSectionHidden(c)) continue;
        const int need = list->contentWidth(c), width = h->sectionSize(c);
        if (need < width) spare += width - need;
        else if (need > width && cut.isEmpty())
            cut = QStringLiteral("the column \"%1\" (%2 px) cuts its texts (%3 px)").arg(m->headerData(c, Qt::Horizontal, Qt::DisplayRole).toString()).arg(width).arg(need);
    }
    // (a pixel or two of rounding is no room)
    return !cut.isEmpty() && spare > mx::ui::S(4) ? cut + QStringLiteral(", while the others have %1 px to spare").arg(spare) : QString();
}

// [maps-618] B7 THE row of the numbers of bars side by side (the messages of Gnutella and OctoMX): drawn at `size` (the
// size the pane has in a small window), every bar of the `values` bars has its number written while the picture has
// room for one line per row; no two words overlap. Empty: all right
inline QString barNumbersLies(MapCanvas *c, const QSize &size, int values)
{
    if (!c->painter()) return QStringLiteral("no picture");
    TextLog log(size);
    {
        QPainter p(&log);
        p.setFont(c->font());
        QList<MapHit> hits;
        c->painter()(p, QRect(QPoint(0, 0), size), hits);
    }
    static const QRegularExpression number(QStringLiteral("^[\\d.,\\x{a0}\\x{202f}' ]+$"));
    int numbers = 0;
    const QList<QPair<QString, QRectF>> l = log.places();
    for (qsizetype i = 0; i < l.size(); ++i) {
        if (number.match(l.at(i).first).hasMatch()) ++numbers;
        const QRectF a = l.at(i).second.adjusted(0.5, 0.5, -0.5, -0.5);
        for (qsizetype k = i + 1; k < l.size(); ++k)
            if (a.intersects(l.at(k).second.adjusted(0.5, 0.5, -0.5, -0.5)))
                return QStringLiteral("at %1x%2 \"%3\" and \"%4\" overlap").arg(size.width()).arg(size.height()).arg(l.at(i).first, l.at(k).first);
    }
    return numbers >= values ? QString() : QStringLiteral("at %1x%2 %3 of %4 numbers are written").arg(size.width()).arg(size.height()).arg(numbers).arg(values);
}

// what hiddenLies() looks for in a map: every node's address without its port (a host, an IPv4 or IPv6 address, a b32
// destination), and `more`
inline QStringList addressesOf(const mx::NetworkMap &map, const QStringList &more = {})
{
    QStringList l = more;
    for (const mx::MapNode &n : map.nodes) {
        QString a = n.address;
        if (a.isEmpty()) continue;
        if (const qsizetype scheme = a.indexOf(QLatin1String("://")); scheme > 0) a = a.mid(scheme + 3).section(QLatin1Char('/'), 0, 0);
        if (a.startsWith(QLatin1Char('['))) a = a.mid(1, a.indexOf(QLatin1Char(']')) - 1);
        else if (a.count(QLatin1Char(':')) == 1) a = a.left(a.indexOf(QLatin1Char(':')));
        l << a;
    }
    l.removeDuplicates();
    return l;
}

// [kadfit-618] with MX_MAP_SHOTS set to a folder (the switch of the pictures of tst_network_tabs), a picture of `w` is
// saved there as <name>.png (for the eye; nothing is checked)
inline void saveShot(QWidget *w, const QString &name)
{
    const QString dir = qEnvironmentVariable("MX_MAP_SHOTS");
    if (dir.isEmpty()) return;
    w->grab().save(dir + QLatin1Char('/') + name + QStringLiteral(".png"));
}

// [kadfit-618] the main window sizes of the low-window row: as low as the program lets it be (300 px of the design; at
// its least width, 682 px above 100 %) and two heights in between, where the pictures have less room than at 800 x 600
inline QList<QSize> lowWindowSizes() { return {QSize(400, 300), QSize(640, 380), QSize(800, 460)}; }

// [kadfit-618] r2: the work areas of real screens (device px) that hold the window above 100 %: wine's 1600 x 1178, a
// 1080p screen at 200 % with a task bar (1920 x 970), a 1366 x 768 laptop (1366 x 728). The window is the first-run
// size (800 x 600 of the design) bounded to the screen (MainWindow), and the screen itself (maximized); a screen the
// program does not use this scale on (maxScaleForArea) is left out. [mac-618] 1920 x 942 is what a title bar of 28 px
// leaves of a work area of 1920 x 970: macOS lets no window be higher, so there the higher ones get this height too
inline QList<QSize> screenWindowSizes()
{
    QList<QSize> l;
    if (mx::ui::uiScale() <= 1.0) return l;
    for (const QSize screen : {QSize(1600, 1178), QSize(1920, 970), QSize(1920, 942), QSize(1366, 728)}) {
        if (mx::ui::maxScaleForArea(screen) < mx::ui::uiScale() - 1e-6) continue;
        for (const QSize w : {mx::ui::SS(800, 600).boundedTo(screen), screen})
            if (!l.contains(w)) l << w;
    }
    return l;
}

// [kadfit-618] what a canvas shows: its sentence, or a mark or a word of its picture (a chart's empty frame is nothing)
inline bool showsSomething(MapCanvas *c) { return !c->message().isEmpty() || !marks(c).isEmpty() || !textPlaces(c).isEmpty(); }

// [mac-618] THE KNOWN FAULT OF 6.18: three pictures give up while they have room for two lines of text, and the user sees an
// empty black box under the caption (1080p at 200 %: windows of 922 to 960 px; a 1366 x 768 laptop at 150 %: 700 px and
// less). The least height each one draws at, as its painter counts it; 0: not one of the three. Goes with the fix of 6.19
// (map_draw.cpp history(), BittorrentView::paintBuckets, Ed3kView::paintFiles): lowWindowLies fails when one of them
// shows something below this height, so the list cannot outlive the fault
inline int knownEmptyBelow(const MapCanvas *c)
{
    const int line = c->fontMetrics().height();
    if (c->objectName() == QLatin1String("mapBuckets_bittorrent")) return mx::ui::S(5) + mx::ui::S(14) + line;
    if (c->objectName() == QLatin1String("mapFiles_ed3k")) return mx::ui::S(8) + 3 * (mx::ui::S(6) + mx::ui::S(2));
    if (c->objectName() == QLatin1String("mapSearches_soulseek")) return mx::ui::S(8) + mx::ui::S(10) + line;
    return 0;
}

// [kadfit-618] THE low-window row, for every tab with pictures: in the main window at each of lowWindowSizes() and, above
// 100 %, at each of screenWindowSizes(), nothing a picture of the tab draws leaves its canvas: no mark (maptest::inside)
// and no word (its box, as the font engine gives it: up to S(2) beyond the edge is the empty room under the letters of
// some fonts, not a cut word). [r2] At the sizes of real screens a canvas with room for two lines of text shows something
// (a picture that has no room for all of it shows less of it, never nothing); [mac-618] but for knownEmptyBelow(), each
// printed, and not on a screen the program does not use this scale on (scaleNotUsedHere): a window system that holds the
// window inside the screen (macOS) gives a height there that no user has at this scale. `more`: a check of the view's own for each
// canvas at each size (empty: all right). With MX_MAP_SHOTS the tab at 200 % in the first-run window of the screens of
// 1178 and 970 px is saved (saveShot). The window has its size of before again at the end. Empty: all right
inline QString lowWindowLies(QWidget *window, mx::ui::NetworkTab *tab, const std::function<QString(MapCanvas *)> &more = {})
{
    const QSize before = window->size();
    QElapsedTimer took;
    took.start();
    QStringList wrong, known;
    const bool scaleUsed = scaleNotUsedHere(mx::ui::uiScale()).isEmpty();
    QList<QPair<QSize, bool>> sizes;                     // device px, a real screen's
    for (const QSize &s : lowWindowSizes()) sizes << qMakePair(mx::ui::SS(s), false);
    for (const QSize &s : screenWindowSizes()) sizes << qMakePair(s, true);
    for (const auto &[size, screen] : std::as_const(sizes)) {
        window->resize(size);                            // (never below its minimum)
        QTest::qWait(20);
        const QString at = QStringLiteral("window %1 x %2").arg(QString::number(window->width()), QString::number(window->height()));
        if (screen && qRound(mx::ui::uiScale() * 100) == 200 && window->width() == 1600) {
            const QString name = QStringLiteral("%1-200-%2x%3").arg(tab->key(), QString::number(window->width()), QString::number(window->height()));
            saveShot(tab, name);
            const QString dir = qEnvironmentVariable("MX_MAP_SHOTS");
            for (MapCanvas *c : tab->findChildren<MapCanvas *>())   // each picture alone too: they compare (the list's times change)
                if (c->isVisible() && !dir.isEmpty()) c->picture().save(dir + QLatin1Char('/') + name + QLatin1Char('-') + c->objectName() + QStringLiteral(".png"));
        }
        for (MapCanvas *c : tab->findChildren<MapCanvas *>()) {
            if (!c->isVisible()) continue;
            const QRectF all(QPointF(0, 0), QSizeF(c->contentsRect().size()));
            const QString where = QStringLiteral("%1, %2 (%3 x %4)").arg(at, c->objectName(), QString::number(all.width()), QString::number(all.height()));
            int out = 0;
            QRectF first;
            for (const MapHit &h : c->hits())
                if (!inside(all, h) && !out++) first = h.area;
            if (out > 0)
                wrong << QStringLiteral("%1: %2 mark(s) outside, the first at %3,%4 %5 x %6")
                             .arg(where, QString::number(out), QString::number(first.x()), QString::number(first.y()), QString::number(first.width()),
                                  QString::number(first.height()));
            const double slack = 0.5 + mx::ui::S(2);
            for (const auto &[text, box] : textPlaces(c))
                if (!all.adjusted(-slack, -slack, slack, slack).contains(box)) {
                    wrong << QStringLiteral("%1: \"%2\" leaves it (%3,%4 %5 x %6)")
                                 .arg(where, text, QString::number(box.x()), QString::number(box.y()), QString::number(box.width()), QString::number(box.height()));
                    break;
                }
            if (screen && scaleUsed && all.height() >= 2 * c->fontMetrics().height()) {
                const bool knownEmpty = all.height() < knownEmptyBelow(c);
                if (!showsSomething(c)) (knownEmpty ? known : wrong) << where + QStringLiteral(": shows nothing");
                else if (knownEmpty && c->message().isEmpty()) wrong << where + QStringLiteral(": shows something, the known fault is gone: take it out of knownEmptyBelow()");
            }
            if (more)
                if (const QString w = more(c); !w.isEmpty()) wrong << where + QStringLiteral(": ") + w;
        }
    }
    window->resize(before);
    QTest::qWait(20);
    known.removeDuplicates();
    for (const QString &k : std::as_const(known)) qInfo("KNOWN FAULT of 6.18 (fix in 6.19): %s", qPrintable(k));
    qInfo("low windows at %d %%: %lld ms", mx::ui::S(100), took.elapsed());   // (what the row costs the suite)
    return wrong.join(QStringLiteral("; "));
}

} // namespace maptest

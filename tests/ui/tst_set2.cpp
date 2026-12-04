// SPDX-License-Identifier: GPL-3.0-or-later
// [set-2] The search field of the Settings window: every page and every setting of the registry is found
// (nothing is registered by hand, so a page or setting added later is covered here too), the tree shows
// only the pages with matches, the matches are marked, Enter / Tab / Esc / arrows, and the window is the
// same as before once the field is empty again.
#include <QtCore/QElapsedTimer>
#include <QtCore/QTemporaryDir>
#include <QtTest/QtTest>
#include <QtWidgets/QAbstractButton>
#include <QtWidgets/QAbstractSpinBox>
#include <QtWidgets/QApplication>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QGroupBox>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QScrollArea>
#include <QtWidgets/QTreeWidget>

#include "mock/mock_core.h"
#include "mx/services.h"
#include "mx/settings_keys.h"
#include "settings_registry.h"
#include "ui/dialogs/settings_binding.h"
#include "ui/dialogs/settings_dialog.h"
#include "ui/dialogs/settings_pages.h"
#include "ui/dialogs/settings_search.h"
#include "ui/kit/colors.h"
#include "ui/kit/scale.h"
#include "ui/kit/theme.h"

using namespace mx;
using namespace mx::ui;

class TstSet2 : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    Core *m_core = nullptr;

    static QLineEdit *field(SettingsDialog &d) { return d.findChild<QLineEdit *>(QStringLiteral("settingsFind")); }
    static QStringList shownPages(SettingsDialog &d)
    {
        QStringList out;
        for (QTreeWidgetItemIterator it(d.tree(), QTreeWidgetItemIterator::NotHidden); *it; ++it)
            out << (*it)->data(0, Qt::UserRole).toString();
        return out;
    }
    static QStringList openItems(SettingsDialog &d)
    {
        QStringList out;
        for (QTreeWidgetItemIterator it(d.tree()); *it; ++it)
            if ((*it)->isExpanded() && (*it)->childCount())
                out << (*it)->data(0, Qt::UserRole).toString();
        return out;
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_dir.isValid());
        installClassicLook(qApp);   // also: no animated system style between two pictures
        MockOptions o;
        o.frozen = true;
        m_core = createMockCoreWithOptions(m_dir.filePath(QStringLiteral("p")), o);
        Colors::instance()->attach(m_core->settings());
        SettingsBinder::setMessageHook([](QWidget *, const QString &, const QString &) {});
    }
    void cleanupTestCase()
    {
        SettingsBinder::setMessageHook({});
        Colors::instance()->attach(nullptr);
        delete m_core;
    }

    // each visible setting of the registry is found by its name, in any case and word order, and its
    // control is marked on its page
    void everySettingIsFound()
    {
        SettingsDialog d(m_core, nullptr);
        QHash<QString, QString> pageOf;
        for (const QString &id : d.pageIds())
            for (const QString &k : d.binder()->keysOf(d.pageWidget(id)))
                if (!pageOf.contains(k))
                    pageOf.insert(k, id);
        QStringList errors;
        int n = 0;
        for (const mxreg::Proof &p : mxreg::kProofs) {
            const QString key = QString::fromLatin1(p.key);
            const SettingDef *def = findSetting(key);
            if (!def || def->hidden)
                continue;
            ++n;
            const QString page = pageOf.value(key);
            QStringList words = (def->label.isEmpty() ? key : def->label).split(QLatin1Char(' '), Qt::SkipEmptyParts);
            std::reverse(words.begin(), words.end());
            field(d)->setText(words.join(QLatin1Char(' ')).toUpper());
            if (page.isEmpty() || !d.search()->pages().contains(page)) {
                errors << QStringLiteral("%1: page \"%2\" not found for \"%3\"").arg(key, page, field(d)->text());
                continue;
            }
            d.showPage(page);
            bool marked = false;
            for (QWidget *w : d.search()->marked())
                marked |= w->property(kKeyProp).toString().split(QLatin1Char(',')).contains(key);
            if (!marked)
                errors << QStringLiteral("%1: not marked on %2 for \"%3\"").arg(key, page, field(d)->text());
        }
        QVERIFY2(errors.isEmpty(), qPrintable(errors.join(QLatin1Char('\n'))));
        QVERIFY(n > 350);
    }

    // each text the pages show, each tool tip and each choice leads to its page
    void everyTextIsFound()
    {
        SettingsDialog d(m_core, nullptr);
        QStringList errors;
        int n = 0;
        for (const QString &id : d.pageIds()) {
            QStringList texts{d.pageLabel(id)};
            for (QWidget *w : d.pageWidget(id)->findChildren<QWidget *>()) {
                if (!w->property(kPartOfProp).toString().isEmpty())
                    continue;
                // the parts of a combo or spin box (its popup list, its edit) are no texts of the page
                bool part = false;
                for (QWidget *p = w->parentWidget(); p && p != d.pageWidget(id); p = p->parentWidget())
                    part |= qobject_cast<QComboBox *>(p) || qobject_cast<QAbstractSpinBox *>(p) || qobject_cast<QLineEdit *>(p)
                        || qobject_cast<QAbstractItemView *>(p);
                if (part)
                    continue;
                texts << w->toolTip();
                if (auto *b = qobject_cast<QAbstractButton *>(w))
                    texts << b->text();
                else if (auto *s = qobject_cast<StaticText *>(w))
                    texts << s->text();
                else if (auto *l = qobject_cast<WrapLabel *>(w))
                    texts << l->text();
                else if (auto *g = qobject_cast<QGroupBox *>(w))
                    texts << g->title();
                else if (auto *c = qobject_cast<QComboBox *>(w))
                    for (int i = 0; i < c->count(); ++i)
                        texts << c->itemText(i);
            }
            texts.removeDuplicates();
            for (const QString &t : std::as_const(texts)) {
                if (!t.contains(QRegularExpression(QStringLiteral("\\w"))))
                    continue;
                ++n;
                field(d)->setText(QString(t).replace(QLatin1Char('\n'), QLatin1Char(' ')));
                if (!d.search()->pages().contains(id))
                    errors << id + QStringLiteral(": ") + t;
            }
        }
        qInfo("%d texts", n);
        QVERIFY2(errors.isEmpty(), qPrintable(errors.join(QLatin1Char('\n'))));
    }

    // a page another worker adds later, after the window was built
    void pageAddedLaterIsFound()
    {
        SettingsDialog d(m_core, nullptr);
        field(d)->setText(QStringLiteral("zebra"));
        QCOMPARE(d.search()->pages(), QStringList());
        PageKit k(&d, d.addPage(QStringLiteral("test/later"), QStringLiteral("Later"), QStringLiteral("transfers")));
        auto *c = new QCheckBox(QStringLiteral("Paint a Zebra"));
        k.place(c, 220, 20, 200, 16);
        field(d)->clear();
        field(d)->setText(QStringLiteral("ZEB paint"));
        QCOMPARE(d.search()->pages(), QStringList{QStringLiteral("test/later")});
        QCOMPARE(shownPages(d), (QStringList{QStringLiteral("transfers"), QStringLiteral("test/later")}));
        d.search()->next();
        QCOMPARE(d.currentPageId(), QStringLiteral("test/later"));
        QCOMPARE(d.search()->current(), c);
    }

    void otherWordsFindSettings()
    {
        SettingsDialog d(m_core, nullptr);
        const auto table = SettingsSearch::synonymTable();
        QVERIFY(table.size() > 20);
        for (const auto &s : table) {
            field(d)->setText(s.first);
            QVERIFY2(!d.search()->pages().isEmpty(), qPrintable(s.first));
            QVERIFY(!s.second.isEmpty());
            for (const QString &to : s.second) {   // no word that leads nowhere
                field(d)->setText(to);
                QVERIFY2(!d.search()->pages().isEmpty(), qPrintable(s.first + QStringLiteral(" -> ") + to));
            }
        }
        const QList<QPair<const char *, const char *>> wanted = {
            {"speed limit", "throttle"}, {"LIMIT speed", "throttle"}, {"port", "connection/incoming"},
            {"dark", "appearance"}, {"seed", "bt/seeding"}, {"proxy", "connection/outgoing"},
            {"soulseek", "soulseek"}, {"soulseek password", "soulseek"}, {"log in soulseek", "soulseek"}, {"obfuscated connections", "soulseek"}};   // [slsk-1]
        for (const auto &w : wanted) {
            field(d)->setText(QString::fromLatin1(w.first));
            const QStringList pages = d.search()->pages();
            QVERIFY2(pages.contains(d.resolvePage(QString::fromLatin1(w.second))),
                     qPrintable(QString::fromLatin1(w.first) + QStringLiteral(": ") + pages.join(QLatin1Char(' '))));
            QVERIFY2(pages.size() < d.pageIds().size() / 2, qPrintable(QStringLiteral("%1: %2 pages").arg(QString::fromLatin1(w.first)).arg(pages.size())));
        }
    }

    void keyboard()
    {
        SettingsDialog d(m_core, nullptr);
        d.show();
        QVERIFY(QTest::qWaitForWindowExposed(&d));
        d.activateWindow();
        // Ctrl+F is a window shortcut: it works only in the window that has the keyboard.
        // A macOS test machine without a user at it sometimes keeps another program in front.
        if (!QTest::qWaitForWindowActive(&d))
            QSKIP("the system did not give the window the keyboard");
        d.showPage(QStringLiteral("appearance"));
        const QStringList open = openItems(d);
        const QStringList all = shownPages(d);
        const QImage before = d.grab().toImage();

        QTest::keyClick(&d, Qt::Key_F, Qt::ControlModifier);
        QTRY_VERIFY(field(d)->hasFocus());
        QTest::keyClicks(field(d), QStringLiteral("proxy login"));
        const QStringList pages = d.search()->pages();
        QVERIFY(pages.contains(d.resolvePage(QStringLiteral("Outgoing TCP Connections"))));
        QVERIFY(!pages.contains(QStringLiteral("appearance")));
        QCOMPARE(d.currentPageId(), QStringLiteral("appearance"));   // typing opens no other page
        QVERIFY(shownPages(d).size() < all.size());
        // Enter: every match in turn, then the first again; the field keeps the focus
        QTest::keyClick(field(d), Qt::Key_Return);
        QCOMPARE(d.currentPageId(), pages.first());
        QWidget *first = d.search()->current();
        QVERIFY(first);
        QVERIFY(field(d)->hasFocus());
        QSet<QString> seen{d.currentPageId()};
        int steps = 0;
        do {
            QTest::keyClick(field(d), Qt::Key_Return);
            seen.insert(d.currentPageId());
            QVERIFY(++steps < 200);
        } while (d.search()->current() != first);
        QCOMPARE(seen, QSet<QString>(pages.begin(), pages.end()));
        // Esc clears: the tree and the open page as before the search
        QTest::keyClick(field(d), Qt::Key_Escape);
        QVERIFY(d.isVisible());
        QVERIFY(field(d)->text().isEmpty());
        QVERIFY(d.findChildren<SearchMark *>().isEmpty());
        QCOMPARE(shownPages(d), all);
        d.showPage(QStringLiteral("appearance"));
        QCOMPARE(openItems(d), open);
        d.tree()->setFocus();
        QWidget *had = d.focusWidget();
        QVERIFY(had);
        // the arrows in the tree begin at the first page with a match
        field(d)->setText(QStringLiteral("flood"));
        QTest::keyClick(d.tree(), Qt::Key_Down);
        QCOMPARE(d.currentPageId(), shownPages(d).first());
        // Tab: from the field into the setting
        field(d)->setText(QStringLiteral("mute a sender"));
        field(d)->setFocus();
        QTest::keyClick(field(d), Qt::Key_Return);
        QWidget *flood = d.search()->current();
        QVERIFY(flood && flood->property(kKeyProp).toString() == QLatin1String("messages/floodLimit"));
        QTest::keyClick(field(d), Qt::Key_Tab);
        QTRY_VERIFY(flood->hasFocus() || flood->isAncestorOf(d.focusWidget()));
        // Esc in another field of the window ends the search, the next one closes the window
        QTest::keyClick(d.focusWidget(), Qt::Key_Escape);
        QVERIFY(d.isVisible() && field(d)->text().isEmpty());
        // nothing of the search is left to see
        d.showPage(QStringLiteral("appearance"));
        field(d)->clearFocus();
        d.findChild<QAbstractButton *>(QStringLiteral("settingsWizard"))->setFocus();
        const QImage after = d.grab().toImage();
        field(d)->setText(QStringLiteral("scheme"));
        QVERIFY(d.grab().toImage() != after);
        field(d)->clear();
        QCOMPARE(d.grab().toImage(), after);
        QCOMPARE(after.size(), before.size());
        QTest::keyClick(&d, Qt::Key_Escape);
        QVERIFY(!d.isVisible());
    }

    // the Advanced page: the list scrolls to the match, also when the page's own Find hid it
    void advancedPage()
    {
        SettingsDialog d(m_core, nullptr);
        d.show();
        const QStringList keys = d.advancedKeys();
        QVERIFY(!keys.isEmpty());
        const QString key = keys.last();
        d.showPage(QStringLiteral("advanced"));
        d.findChild<QLineEdit *>(QStringLiteral("advancedFind"))->setText(QStringLiteral("no such setting"));
        field(d)->setText(key);
        QWidget *hit = nullptr;
        for (QWidget *w : d.search()->marked())
            if (w->property(kKeyProp).toString() == key)
                hit = w;
        QVERIFY2(hit, qPrintable(key));
        QVERIFY(hit->isVisible());
        for (int i = 0; i < 300 && d.search()->current() != hit; ++i)
            d.search()->next();
        auto *area = d.findChild<QScrollArea *>(QStringLiteral("advancedArea"));
        QCOMPARE(d.search()->current(), hit);
        QVERIFY(area->viewport()->rect().contains(QRect(hit->mapTo(area->viewport(), QPoint()), hit->size())));
    }

    void fitsAtEveryScale()
    {
        const double was = uiScale();
        for (const double f : {1.0, 1.25, 1.5, 1.75, 2.0}) {
            setUiScale(f);
            installClassicLook(qApp);   // the fonts of this scale
            SettingsDialog d(m_core, nullptr);
            QLineEdit *e = field(d);
            QVERIFY(d.rect().contains(e->geometry()));
            for (QWidget *w : d.findChildren<QWidget *>(QString(), Qt::FindDirectChildrenOnly))
                if (w != e && !w->isWindow())
                    QVERIFY2(!w->geometry().intersects(e->geometry()), qPrintable(w->objectName()));
            QVERIFY(e->fontMetrics().horizontalAdvance(e->placeholderText()) < e->width() - S(8));
            QVERIFY(e->fontMetrics().height() <= e->height() - 4);
        }
        setUiScale(was);
        installClassicLook(qApp);
    }

    // the cost: nothing when the window opens, a few ms per typed letter
    void cost()
    {
        QElapsedTimer t;
        t.start();
        SettingsDialog d(m_core, nullptr);
        const qint64 open = t.nsecsElapsed();
        t.restart();
        const int n = 10;
        for (int i = 0; i < n; ++i) {
            field(d)->setText(QStringLiteral("port"));
            field(d)->setText(QStringLiteral("por"));
        }
        qInfo("window built in %.1f ms, %.1f ms per typed letter", open / 1e6, t.nsecsElapsed() / 1e6 / (2 * n));
        QVERIFY(t.elapsed() / (2 * n) < 500);
    }
};

QTEST_MAIN(TstSet2)
#include "tst_set2.moc"

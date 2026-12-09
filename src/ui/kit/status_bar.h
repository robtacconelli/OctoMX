// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX UI: the 20-px status bar (UI_SPEC §1.4): borderless text fields on the left,
// the "Float"/"Dock" sheet tab and the size grip on the right.
#pragma once

#include <QtWidgets/QWidget>

class QSizeGrip;

namespace mx::ui {

class FloatTab : public QWidget {
    Q_OBJECT
public:
    explicit FloatTab(QWidget *parent = nullptr);
    void setText(const QString &t);
    QString text() const { return m_text; }
    QSize sizeHint() const override { return QSize(38, 12); }

signals:
    void clicked();

protected:
    void paintEvent(QPaintEvent *) override;
    void mousePressEvent(QMouseEvent *) override;

private:
    QString m_text;
};

class StatusBar : public QWidget {
    Q_OBJECT
public:
    explicit StatusBar(QWidget *parent = nullptr);
    // tips: [iss-2] the tool tip of each field, by position (missing or empty = none)
    void setFields(const QStringList &fields, const QStringList &tips = QStringList());
    QStringList fields() const { return m_fields; }
    QStringList fieldTips() const { return m_fieldTips; }
    QString fieldTipAt(const QPoint &pos) const;   // [iss-2] the tip of the field under pos
    QString text() const { return m_fields.join(QStringLiteral("  ")); }
    // [ui-l] one more text at the right end, in the room the fields leave: the first of `variants` (longest
    // first) that fits, else none. The fields always come first.
    void setSummary(const QStringList &variants, const QString &toolTip);
    QString shownSummary() const;
    FloatTab *floatTab() const { return m_float; }
    void setSizeGripVisible(bool v);
    QSize sizeHint() const override { return QSize(200, 20); }

protected:
    void paintEvent(QPaintEvent *) override;
    void resizeEvent(QResizeEvent *) override;
    bool event(QEvent *) override;

private:
    QRect summaryRect(QString *text) const;
    QStringList m_fields;
    QStringList m_fieldTips;
    QStringList m_summary;
    QString m_summaryTip;
    FloatTab *m_float;
    QSizeGrip *m_grip;
};

} // namespace mx::ui

// SPDX-License-Identifier: GPL-3.0-or-later
// The tab "Network Maps" of the Networks page (docs/designs/network-maps/tabs.md): the chooser of a network above, and below it
// the view of the network chosen (networks/network_tab.h: its state, controls, map and list). The page builds a network's
// view the first time it is chosen and puts it here (addView); the tab only shows it.
//
// NetworkChooser is the one piece that chooses the network, so another form (a drop-down, a list at the left) replaces it
// alone. Today it is the row of the eleven networks, each with the square of its state, in two rows when the widest name
// does not fit (TabStrip).
#pragma once

#include <QtWidgets/QWidget>

#include "ui/pages/networks/network_actions.h"

class QAbstractButton;
class QStackedWidget;

namespace mx::ui {

class TabStrip;

class NetworkChooser : public QWidget {
    Q_OBJECT
public:
    NetworkChooser(const QList<NetworkTabInfo> &networks, QWidget *parent = nullptr);
    int count() const;
    int current() const;
    void setCurrent(int index);                         // signals currentChanged when it changes
    void setState(int index, const QColor &color, const QString &tip);
    int heightFor(int width) const;                     // the height it needs at this width
    QAbstractButton *button(int index) const;           // tests and pictures

signals:
    void currentChanged(int index);
    void heightMayChange();                             // a state, the font or the style changed: ask heightFor again

protected:
    void resizeEvent(QResizeEvent *) override;
    void changeEvent(QEvent *e) override;

private:
    TabStrip *m_strip;
};

class NetworkMapsTab : public QWidget {
    Q_OBJECT
public:
    NetworkMapsTab(const QList<NetworkTabInfo> &networks, QWidget *parent = nullptr);
    NetworkChooser *chooser() const { return m_chooser; }
    void addView(QWidget *view);                        // a network's view, built when it was first chosen
    void showView(QWidget *view);

protected:
    void resizeEvent(QResizeEvent *) override;
    void showEvent(QShowEvent *) override;

private:
    void relayout();
    NetworkChooser *m_chooser;
    QStackedWidget *m_stack;
};

} // namespace mx::ui

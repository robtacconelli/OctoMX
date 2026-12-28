// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/pages/networks/network_maps_tab.h"

#include <QtCore/QEvent>
#include <QtWidgets/QStackedWidget>

#include "ui/kit/scale.h"
#include "ui/kit/widgets.h"

namespace mx::ui {

// ------------------------------------------------------------------------------------------ NetworkChooser

NetworkChooser::NetworkChooser(const QList<NetworkTabInfo> &networks, QWidget *parent) : QWidget(parent)
{
    setObjectName(QStringLiteral("networkChooser"));
    m_strip = new TabStrip(this);
    m_strip->setObjectName(QStringLiteral("networkMapsTabs"));
    m_strip->setStretch(true);
    m_strip->setTwoRows(true);
    for (const NetworkTabInfo &info : networks)
        m_strip->tabButton(m_strip->addTab(networkTabTitle(info.net)))->setObjectName(QStringLiteral("subtab_") + QLatin1String(info.key));
    connect(m_strip, &TabStrip::currentChanged, this, &NetworkChooser::currentChanged);
}

int NetworkChooser::count() const { return m_strip->count(); }

int NetworkChooser::current() const { return m_strip->currentIndex(); }

void NetworkChooser::setCurrent(int index) { m_strip->setCurrentIndex(index); }

void NetworkChooser::setState(int index, const QColor &color, const QString &tip)
{
    ThinButton *b = m_strip->tabButton(index);
    if (!b) return;
    b->setSquare(color);
    b->setToolTip(tip);
    emit heightMayChange();
}

// the squares are part of the width a name needs (TabStrip::rowsFor): the owner asks after setState
int NetworkChooser::heightFor(int width) const { return m_strip->heightFor(width); }

QAbstractButton *NetworkChooser::button(int index) const { return m_strip->tabButton(index); }

void NetworkChooser::resizeEvent(QResizeEvent *)
{
    m_strip->setFixedHeight(height());   // a strip is one row high unless it is told otherwise
    m_strip->setGeometry(rect());
}

void NetworkChooser::changeEvent(QEvent *e)
{
    QWidget::changeEvent(e);
    if (e->type() == QEvent::FontChange || e->type() == QEvent::StyleChange)
        emit heightMayChange();
}

// ------------------------------------------------------------------------------------------ NetworkMapsTab

NetworkMapsTab::NetworkMapsTab(const QList<NetworkTabInfo> &networks, QWidget *parent) : QWidget(parent)
{
    setObjectName(QStringLiteral("networkMapsTab"));
    m_chooser = new NetworkChooser(networks, this);
    m_stack = new QStackedWidget(this);
    connect(m_chooser, &NetworkChooser::heightMayChange, this, &NetworkMapsTab::relayout);
}

void NetworkMapsTab::addView(QWidget *view) { m_stack->addWidget(view); }

void NetworkMapsTab::showView(QWidget *view)
{
    if (view) m_stack->setCurrentWidget(view);
}

void NetworkMapsTab::resizeEvent(QResizeEvent *) { relayout(); }

// the fonts and the squares are final only when the tab is shown: its size alone may come before them
void NetworkMapsTab::showEvent(QShowEvent *e)
{
    QWidget::showEvent(e);
    relayout();
}

void NetworkMapsTab::relayout()
{
    // the chooser as the strip of the page was before: 2 pixels in from the sides, its rows as it asks
    const int w = width() - S(4), h = m_chooser->heightFor(w);
    m_chooser->setGeometry(S(2), S(3), w, h);
    const int top = S(3) + h;
    m_stack->setGeometry(0, top, width(), qMax(0, height() - top));
}

} // namespace mx::ui

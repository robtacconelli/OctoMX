// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// [lang-2a] The width a push button needs for its text, measured the way kit/fit_check.cpp measures it
// (the style's contents rect, a line of room on each side, the icon). Used by the hand-placed button rows
// that grow in a translation; English keeps the designed widths.

#include "ui/kit/scale.h"

#include <QtGui/QFontMetrics>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QStyle>
#include <QtWidgets/QStyleOption>

namespace mx::ui {

// [maps-618] F-10 the style option of a push button from its public state, as QPushButton::initStyleOption fills it (that
// one is protected: reaching it through a cast to a class the button is not of was undefined behaviour)
inline void buttonOption(const QPushButton *b, QStyleOptionButton *opt)
{
    opt->initFrom(b);
    opt->features = QStyleOptionButton::None;
    if (b->isFlat()) opt->features |= QStyleOptionButton::Flat;
    if (b->menu()) opt->features |= QStyleOptionButton::HasMenu;
    if (b->autoDefault()) opt->features |= QStyleOptionButton::AutoDefaultButton;
    if (b->isDefault()) opt->features |= QStyleOptionButton::DefaultButton;
    if (b->isDown()) opt->state |= QStyle::State_Sunken;
    if (b->isChecked()) opt->state |= QStyle::State_On;
    else if (!b->isDown()) opt->state |= QStyle::State_Raised;
    opt->text = b->text();
    opt->icon = b->icon();
    opt->iconSize = b->iconSize();
}

inline int buttonNeed(const QPushButton *b)
{
    QStyleOptionButton opt;
    buttonOption(b, &opt);
    const int frame = b->width() - b->style()->subElementRect(QStyle::SE_PushButtonContents, &opt, b).width() + 2 * uiLine();
    const int icon = opt.icon.isNull() ? 0 : opt.iconSize.width() + S(4);
    return QFontMetrics(b->font()).horizontalAdvance(QString(b->text()).remove(QLatin1Char('&'))) + frame + icon;
}

} // namespace mx::ui

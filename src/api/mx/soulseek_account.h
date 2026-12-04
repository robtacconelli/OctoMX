// SPDX-License-Identifier: GPL-3.0-or-later
// [slsk-1] The account the user has logged in to Soulseek with. The first login with a name nobody has
// makes an account, and any server that is entered gets the password, so the program logs in by itself
// only with exactly the name, password and server the user pressed Log In for: "Log In" stores this
// mark (soulseek/confirmed), the network compares it.
#pragma once

#include <QtCore/QCryptographicHash>
#include <QtCore/QString>

namespace mx {

inline QString soulseekAccountMark(const QString &user, const QString &password, const QString &server)
{
    const QString all = QString::number(user.size()) + QLatin1Char(':') + user + QString::number(password.size()) + QLatin1Char(':')
                        + password + server.trimmed().toLower();
    return QString::fromLatin1(QCryptographicHash::hash(all.toUtf8(), QCryptographicHash::Sha256).toHex());
}

} // namespace mx

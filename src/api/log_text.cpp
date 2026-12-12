// SPDX-License-Identifier: GPL-3.0-or-later
// [iss-10] see mx/log_text.h
#include "mx/log_text.h"

#include <algorithm>

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QUrl>

namespace mx {

ShownTextCheck g_shownTextCheck = nullptr;

void setShownTextCheck(ShownTextCheck check) { g_shownTextCheck = check; }

QString userText(const QString &text)
{
    QString out;
    out.reserve(text.size() + 4);
    out += QChar(kUserTextOpen);
    for (const QChar c : text) {
        if (c == QChar(kUserTextOpen) || c == QChar(kUserTextClose)) {
            out += c;   // doubled: one mark alone ends the piece
            out += c;
        } else if (c.unicode() < 0x20 || c == QChar(0x2028) || c == QChar(0x2029)) {
            out += QLatin1Char(' ');   // a line break would start a new log line, outside the marks
        } else {
            out += c;
        }
    }
    out += QChar(kUserTextClose);
    return out;
}

QString userText(const QByteArray &utf8) { return userText(QString::fromUtf8(utf8)); }
QString userText(const char *utf8) { return userText(QString::fromUtf8(utf8)); }
QString userText(const std::string &utf8) { return userText(QString::fromStdString(utf8)); }
QString userText(const QUrl &url) { return userText(url.toString()); }

QString userText(const QStringList &list)
{
    QStringList out;
    out.reserve(list.size());
    for (const QString &s : list) out << userText(s);
    return out.join(QStringLiteral(", "));
}

QString withoutUserTextMarks(const QString &text)
{
    const QChar open(kUserTextOpen), close(kUserTextClose);
    QString out;
    out.reserve(text.size());
    bool inside = false;
    for (qsizetype i = 0; i < text.size(); ++i) {
        const QChar c = text.at(i);
        if (!inside) {
            if (c == open) inside = true;
            else out += c;
            continue;
        }
        if (c == open || c == close) {
            if (i + 1 < text.size() && text.at(i + 1) == c) {   // doubled: a character of the value
                out += c;
                ++i;
            } else if (c == close) {
                inside = false;
            } else {
                out += c;   // a single « inside: not written by userText(), kept
            }
            continue;
        }
        out += c;
    }
    return out;
}

QString userValuesIn(const QString &text, const QStringList &values)
{
    QStringList v;
    for (const QString &s : values)
        if (s.size() >= 2) v << s;
    v.removeDuplicates();
    std::sort(v.begin(), v.end(), [](const QString &a, const QString &b) { return a.size() > b.size(); });
    if (v.isEmpty()) return text;
    const QChar open(kUserTextOpen), close(kUserTextClose);
    QString out;
    out.reserve(text.size() + 8);
    bool inside = false;
    for (qsizetype i = 0; i < text.size();) {
        const QChar c = text.at(i);
        if (inside) {   // a piece marked before: as it is
            out += c;
            if ((c == open || c == close) && i + 1 < text.size() && text.at(i + 1) == c) {
                out += c;
                i += 2;
                continue;
            }
            if (c == close) inside = false;
            ++i;
            continue;
        }
        if (c == open) {
            inside = true;
            out += c;
            ++i;
            continue;
        }
        bool done = false;
        if (i == 0 || !text.at(i - 1).isLetterOrNumber() || !text.at(i).isLetterOrNumber()) {
            for (const QString &s : std::as_const(v)) {
                if (!QStringView(text).mid(i).startsWith(s)) continue;
                const qsizetype end = i + s.size();
                if (end < text.size() && text.at(end).isLetterOrNumber() && s.back().isLetterOrNumber()) continue;
                out += userText(s);
                i = end;
                done = true;
                break;
            }
        }
        if (done) continue;
        out += c;
        ++i;
    }
    return out;
}

QString userPathsIn(const QString &text)
{
    QStringList v;
    const QString program = QCoreApplication::instance() ? QCoreApplication::applicationDirPath() : QString();
    for (const QString &d : {QDir::homePath(), program}) {
        if (d.size() < 4) continue;   // "/" or "C:/": not a person's folder
        v << d << QDir::toNativeSeparators(d);
    }
    return userValuesIn(text, v);
}

Sentence &Sentence::arg(const QString &programText)
{
    m_shown = m_shown.arg(programText);
    m_logged = m_logged.arg(programText);
    return *this;
}

Sentence &Sentence::arg(qint64 n)
{
    m_shown = m_shown.arg(n);
    m_logged = m_logged.arg(n);
    return *this;
}

Sentence &Sentence::user(const QString &value)
{
    m_shown = m_shown.arg(value);
    m_logged = m_logged.arg(userText(value));
    return *this;
}

Sentence &Sentence::both(const QString &shown, const QString &logged)
{
    m_shown = m_shown.arg(shown);
    m_logged = m_logged.arg(logged);
    return *this;
}

Sentence &Sentence::operator+=(const Sentence &other)
{
    m_shown += other.m_shown;
    m_logged += other.m_logged;
    return *this;
}

Sentence &Sentence::operator+=(const QString &programText)
{
    m_shown += programText;
    m_logged += programText;
    return *this;
}

} // namespace mx

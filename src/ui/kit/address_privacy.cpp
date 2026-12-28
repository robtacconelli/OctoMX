// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/kit/address_privacy.h"

#include <algorithm>
#include <functional>

#include <QtCore/QRegularExpression>
#include <QtCore/QUrl>
#include <QtNetwork/QHostAddress>

#include "mx/services.h"   // Settings
#include "mx/settings_keys.h"

namespace mx::ui {

AddressPrivacy *AddressPrivacy::instance()
{
    static AddressPrivacy *p = new AddressPrivacy;
    return p;
}

void AddressPrivacy::attach(mx::Settings *s)
{
    if (m_conn)
        disconnect(m_conn);
    m_settings = s;
    const bool before = m_hidden;
    m_hidden = s && s->b(keys::ui::NetworkMapHideAddresses);
    if (s)
        m_conn = connect(s, &mx::Settings::changed, this, [this](const QString &key, const QVariant &v) {
            if (key != QLatin1String(keys::ui::NetworkMapHideAddresses) || v.toBool() == m_hidden)
                return;
            m_hidden = v.toBool();
            emit changed(m_hidden);
        });
    if (m_hidden != before)
        emit changed(m_hidden);
}

bool hideAddresses() { return AddressPrivacy::instance()->hidden(); }

QString shownAddress(const QString &address)
{
    //: Networks page: in place of an address or ID while "Hide Addresses" is on
    return hideAddresses() && !address.isEmpty() ? QObject::tr("hidden") : address;
}

QStringList addressForms(const QStringList &addresses)
{
    QStringList all;   // each with its port, then without: a server without a name is called by its host
    for (const QString &a : addresses) {
        if (a.isEmpty()) continue;
        all << a;
        if (a.contains(QLatin1String("://"))) {   // a tracker's udp://host:port/announce, an index's https://host/...: by its host too
            const QUrl u(a);
            if (!u.host().isEmpty()) {
                if (u.port() > 0) all << QStringLiteral("%1:%2").arg(u.host(), QString::number(u.port()));
                all << u.host();
            }
            continue;
        }
        const qsizetype port = a.lastIndexOf(QLatin1Char(':'));
        if (port > 0) all << a.left(port);
    }
    all.removeDuplicates();
    std::sort(all.begin(), all.end(), [](const QString &a, const QString &b) { return a.size() > b.size(); });
    return all;
}

QString withoutAddressForms(const QString &text, const QStringList &forms)
{
    if (!hideAddresses() || text.isEmpty())
        return text;
    QString t = text;
    for (const QString &a : forms)
        if (t.contains(a, Qt::CaseInsensitive)) t.replace(a, shownAddress(a), Qt::CaseInsensitive);
    return t;
}

QString withoutAddresses(const QString &text, const QStringList &addresses)
{
    if (!hideAddresses() || text.isEmpty())
        return text;
    return withoutAddressForms(text, addressForms(addresses));
}

namespace {
// every kind of address in a text, as "hidden". bareQuads: also an IPv4 address without a port (not in a program's name,
// where a dotted quad is its version: "Shareaza 2.7.10.2"); with a port it is an address everywhere. hosts: also a host
// name without a port and a link (a text someone else wrote; not the program's own report, whose file names read as
// hosts)
// A dotted quad without a port in a program's name: its version when every part is under 100 and something stands
// beside it ("Shareaza 2.7.10.2"); an address when it is the whole field ("203.0.113.7" as a vendor: no version stands
// alone) or when a part is 100 or more (few versions have one, nearly every address has: "GTK 203.0.113.7"). The other
// side chooses this text and knows our address, so the doubt goes to hiding.
bool programQuadIsAddress(const QString &text, const QRegularExpressionMatch &m)
{
    if (text.trimmed() == m.captured(0)) return true;
    const QStringList parts = m.captured(1).split(QLatin1Char('.'));
    for (const QString &part : parts)
        if (part.toInt() >= 100) return true;
    return false;
}

QString withoutAddressesIn(const QString &text, bool bareQuads, bool hosts)
{
    // replaced one kind after the other; "hidden" has no digit, dot or colon, so no later kind reads into it
    const auto replace = [](const QString &in, const QRegularExpression &re, const std::function<bool(const QRegularExpressionMatch &)> &isAddress) {
        QString out;
        qsizetype last = 0;
        for (auto it = re.globalMatch(in); it.hasNext();) {
            const QRegularExpressionMatch m = it.next();
            if (!isAddress(m)) continue;
            out += in.mid(last, m.capturedStart() - last) + shownAddress(m.captured());
            last = m.capturedEnd();
        }
        return out + in.mid(last);
    };
    const auto port = [](const QRegularExpressionMatch &m, int group) { return m.captured(group).isEmpty() || m.captured(group).toInt() <= 65535; };
    const auto any = [](const QRegularExpressionMatch &) { return true; };
    // udp://tracker.example.org:6969/announce, https://203.0.113.7/list
    static const QRegularExpression url(QStringLiteral("[A-Za-z][A-Za-z0-9+.-]*://\\S+"));
    // [2001:db8::1]:4662, [::ffff:192.0.2.1]
    static const QRegularExpression bracketed(QStringLiteral("\\[([0-9A-Fa-f:.]+)(?:%[\\w.]+)?\\](?::(\\d{1,5}))?(?!\\d)"));
    // 2001:db8::1, fe80::1, ::ffff:192.0.2.1 (a time such as 12:30:05 is no address)
    static const QRegularExpression bare6(QStringLiteral("(?<![\\w:.])((?:[0-9A-Fa-f]{0,4}:){2,7}(?:\\d{1,3}(?:\\.\\d{1,3}){3}|[0-9A-Fa-f]{1,4})?)(?![\\w:]|\\.\\d)"));
    // 192.0.2.1, 192.0.2.1:4662 (not a part of a longer row of numbers: 1.2.3.4.5)
    static const QRegularExpression quad(QStringLiteral("(?<![\\w.])(\\d{1,3}(?:\\.\\d{1,3}){3})(?::(\\d{1,5}))?(?![\\w]|\\.\\d)"));
    // server.example.org:4661 (the last label starts with a letter: 12.30:05 is a time)
    static const QRegularExpression hostPort(QStringLiteral("(?<![\\w.-])((?:[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?\\.)+[A-Za-z][A-Za-z0-9-]*):(\\d{1,5})(?!\\d)"));
    // a host name: two labels or more of letters (any script), digits and hyphens, the last of letters, a punycode label
    // or "i2p": "tracker.example.org", "EVIL.EXAMPLE.NET", "server.xn--p1ai", "пример.рф", "postman.i2p", "<52>.b32.i2p",
    // "x.onion", with ideographic full stops too ("evil。example。net"); a dot at its end stays as the end of a sentence.
    // Not "0.50a", "v1.2", "file.mp3" (a last label with a digit)
    static const QString dot = QStringLiteral("[.\\x{3002}\\x{FF0E}\\x{FF61}]");
    static const QRegularExpression host(QStringLiteral("(?<![\\p{L}\\p{N}_.\\-\\x{3002}\\x{FF0E}\\x{FF61}])(?:[\\p{L}\\p{N}](?:[\\p{L}\\p{N}\\-]{0,61}[\\p{L}\\p{N}])?%1)+"
                                                        "(?:xn--[A-Za-z0-9\\-]{1,59}|i2p|\\p{L}{2,63})(?![\\p{L}\\p{N}_\\-]|%1[\\p{L}\\p{N}])")
                                             .arg(dot));
    QString t = hosts ? replace(text, url, any) : text;
    t = replace(t, bracketed, [&](const QRegularExpressionMatch &m) { return port(m, 2) && QHostAddress(m.captured(1)).protocol() == QAbstractSocket::IPv6Protocol; });
    t = replace(t, bare6, [](const QRegularExpressionMatch &m) {
        const QHostAddress a(m.captured(1));
        return a.protocol() == QAbstractSocket::IPv6Protocol && a != QHostAddress(QHostAddress::AnyIPv6);
    });
    t = replace(t, quad, [&](const QRegularExpressionMatch &m) {
        const QHostAddress a(m.captured(1));
        const bool withPort = !m.captured(2).isEmpty();
        return (bareQuads || withPort || programQuadIsAddress(text, m)) && port(m, 2) && a.protocol() == QAbstractSocket::IPv4Protocol
               && !m.captured(1).startsWith(QLatin1String("0."));
    });
    t = replace(t, hostPort, [&](const QRegularExpressionMatch &m) { return port(m, 2); });
    return hosts ? replace(t, host, any) : t;
}
} // namespace

QString withoutAddressesInText(const QString &text)
{
    if (!hideAddresses() || text.isEmpty())
        return text;
    return withoutAddressesIn(text, true, true);
}

QString withoutAddressesInName(const QString &name, const QStringList &own)
{
    if (!hideAddresses() || name.isEmpty())
        return name;
    return withoutAddressesIn(withoutAddresses(name, own), true, true);
}

QString withoutAddressesInProgram(const QString &program, const QStringList &own)
{
    if (!hideAddresses() || program.isEmpty())
        return program;
    return withoutAddressesIn(withoutAddresses(program, own), false, true);
}

QString withoutPageAddresses(const QStringList &pageForms, const QString &text)
{
    if (!hideAddresses() || text.isEmpty())
        return text;
    return withoutAddressesIn(withoutAddressForms(text, pageForms), true, false);
}

namespace {
TypedText hiddenValues(const TypedText &t, int depth)
{
    const TypedNode *n = t.node();
    if (!n) return t;
    switch (n->type) {
    case TypedNode::Type::Outside: return n->english.isEmpty() ? t : TypedText::outside(shownAddress(n->english));
    case TypedNode::Type::Untyped:
    case TypedNode::Type::Noun: return t;   // ours
    case TypedNode::Type::Template: break;
    }
    TypedText out = n->counted ? TypedText::counted(n->one, n->text, n->n, n->disambiguation) : TypedText(n->text);
    for (const TypedValue &v : n->values) {
        switch (v.kind) {
        case 't':   // a text of ours, with values of its own (too deep: all of it hidden)
            out.arg(!v.node ? TypedText() : depth < 64 ? hiddenValues(TypedText::fromShared(v.node), depth + 1) : TypedText::outside(shownAddress(v.text)));
            break;
        case 'n': out.num(v.text); break;
        case 'r': out.ours(v.text); break;
        default: out.user(shownAddress(v.text)); break;   // o, and an e that may be a library's or the other side's words
        }
    }
    return out;
}
} // namespace

TypedText withoutOthersValues(const TypedText &text)
{
    return hideAddresses() ? hiddenValues(text, 0) : text;
}

} // namespace mx::ui

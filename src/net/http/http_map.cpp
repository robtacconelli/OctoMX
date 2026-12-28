// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The web servers downloads use now or used in this session, for the tab "Http" of the Networks page
// (docs/designs/network-maps/http.md). Read from memory; kept in memory only. Of an address only host and port.
#include "http_plugin_impl.h"
#include "http_source.h"

#include "mx/maps/http_map.h"
#include "mx/network_map.h"
#include "mx/ui_text.h"

#include <QtCore/QCryptographicHash>

#include <algorithm>

namespace mx {

namespace {
// Why a request failed, without what an address can hold: a redirect names its whole target, and Qt's or the server's
// own words may repeat the link. A host is left out as well: the row names it, and Hide Addresses has to work.
TypedText plainReason(const TypedText &why)
{
    const TypedNode *n = why.node();
    if (!n) return MX_TT("Request failed");
    if (n->type == TypedNode::Type::Template) {
        if (n->text.startsWith(QLatin1String("Host not found"))) return MX_TT("Host not found");
        if (n->text.startsWith(QLatin1String("File changed on the server"))) return MX_TT("File changed on the server");
        if (n->text.contains(QLatin1String("redirect"), Qt::CaseInsensitive)) return MX_TT("Redirect not followed");
    }
    const QString all = why.english();
    if (all.size() > kMapTextMax) return MX_TT("Request failed");   // [maps-3] a server's own words, bounded as every text of a map
    for (const char c : {'/', '?', '@', '\n'})
        if (all.contains(QLatin1Char(c))) return MX_TT("Request failed");
    // [maps-3] and plain as every text of a map: no control character (\r, ESC), no mark that turns the direction of the
    // text. A text of the program that is plain already keeps its pieces, so it is shown in the user's language
    const QString plain = mapText(all);
    return plain == all ? why : TypedText::outside(plain);
}

// [maps-3] a host and a port as a map holds them: plain (mapText) and at most kMapTextMax characters in all, the host
// cut so that the port stays. `tag`: put before the port when the host was cut (the id: unique all the same)
QString hostAndPort(const QString &host, const QString &port, const QString &tag = QString())
{
    const QString tail = port.isEmpty() ? QString() : QLatin1Char(':') + port;
    QString h = mapText(host);
    if (h.size() + tail.size() <= kMapTextMax) return h + tail;
    h.truncate(kMapTextMax - tail.size() - tag.size());
    if (!h.isEmpty() && h.back().isHighSurrogate()) h.chop(1);
    return h + tag + tail;
}
// MapNode::id and address from httpHostKey(): "host:port" (mx/maps/http_map.h)
QString nodeIdOf(const QString &key)
{
    const qsizetype colon = key.lastIndexOf(QLatin1Char(':'));
    const QString tag = QLatin1Char('~') + QString::fromLatin1(QCryptographicHash::hash(key.toUtf8(), QCryptographicHash::Sha256).toHex().left(8));
    return hostAndPort(key.left(colon), key.mid(colon + 1), tag);
}
} // namespace

void HttpRangeSource::addTo(HttpServerNow *n) const
{
    if (m_phase != PProbing && m_phase != PReady) return;
    ++n->sources;
    if (m_busyUntilMs > now()) {   // [maps-3] the moment noted when the server said so: a map that does not count down
        n->busyUntil = n->busyUntil == 0 ? m_busyUntilWall : qMin(n->busyUntil, m_busyUntilWall);
        return;
    }
    if (m_phase == PProbing) { ++n->asking; return; }
    if (!m_supportsRanges) n->noRanges = true;
    if (m_adaptiveLimit < qMin(m_cfg.connectionsPerSource, m_cfg.maxPerHost)) n->refusesMore = true;
    for (const auto &q : m_reqs) {
        if (q->reply) continue;
        if (q->notBeforeMs > now()) ++n->later;
        else if (!q->hasSlot) ++n->waiting;
    }
}

HttpPlugin::ServerSeen &HttpPlugin::seen(const QUrl &url)
{
    const QString key = httpHostKey(url);
    if (const auto it = m_seen.find(key); it != m_seen.end()) {
        it->lastUsed = ++m_useCount;
        return *it;
    }
    if (m_seen.size() >= kMaxServersSeen) {     // the one not used for the longest time (a scan only when one is new)
        auto oldest = m_seen.begin();
        for (auto it = m_seen.begin(); it != m_seen.end(); ++it)
            if (it->lastUsed < oldest->lastUsed) oldest = it;
        m_seen.erase(oldest);
    }
    ServerSeen s;
    s.key = key;
    s.name = hostAndPort(url.host(), QString());
    if (url.port() > 0 && url.port() != (url.scheme().toLower() == QLatin1String("https") ? 443 : 80))
        s.name = hostAndPort(url.host().contains(QLatin1Char(':')) ? QLatin1Char('[') + url.host() + QLatin1Char(']') : url.host(),
                             QString::number(url.port()));
    s.firstUsed = s.lastUsed = ++m_useCount;
    return *m_seen.insert(key, s);
}

void HttpPlugin::serverUsed(const QUrl &url, const QUrl &from)
{
    if (from.isValid() && httpHostKey(from) != httpHostKey(url)) seen(from).passedOn = true;
    seen(url);
}

void HttpPlugin::serverFailed(const QUrl &url, const TypedText &why)
{
    ServerSeen &s = seen(url);
    ++s.errors;
    s.lastError = plainReason(why);
}

void HttpPlugin::serverGave(const QUrl &url)
{
    ServerSeen &s = seen(url);
    s.gave = true;
    s.lastError.clear();
}

NetworkMap HttpPlugin::networkMap() const
{
    NetworkMap map;
    QHash<QString, HttpServerNow> now;
    for (const QPointer<HttpRangeSource> &s : m_sources)
        if (s) s->addTo(&now[httpHostKey(s->finalUrl())]);
    QList<const ServerSeen *> order;
    order.reserve(m_seen.size());
    for (const ServerSeen &s : m_seen) order << &s;
    std::sort(order.begin(), order.end(), [](const ServerSeen *a, const ServerSeen *b) { return a->firstUsed < b->firstUsed; });
    const int allowed = config().maxPerHost;
    for (const ServerSeen *s : std::as_const(order)) {
        const HttpServerNow n = now.value(s->key);
        httpmap::Node d;
        d.open = m_hostActive.value(s->key);
        d.allowed = allowed;
        d.errors = s->errors;
        d.noRanges = n.noRanges;
        d.refusesMore = n.refusesMore;
        if (d.open > 0) {
            d.use = httpmap::Use::Transferring;
        } else if (n.busyUntil > 0) {
            d.use = httpmap::Use::Busy;
            d.busyUntil = n.busyUntil;
        } else if (n.sources > 0 && !s->lastError.isNull() && (n.asking > 0 || n.later > 0)) {
            d.use = httpmap::Use::Retrying;
        } else if (n.asking > 0) {
            d.use = httpmap::Use::Connecting;
        } else if (n.sources > 0) {
            d.use = httpmap::Use::Ready;
        } else {
            d.use = s->passedOn && !s->gave && s->lastError.isNull() ? httpmap::Use::PassedOn : httpmap::Use::NotUsed;
        }
        if (d.use == httpmap::Use::Retrying || d.use == httpmap::Use::NotUsed) d.lastError = MapReason{s->lastError};
        if (d.open >= allowed) d.waiting = n.waiting;   // held back by the user's own limit, not by the server
        MapNode node;
        node.id = node.address = nodeIdOf(s->key);   // host and port, never more of a link
        node.name = s->name;
        node.detail = d;
        map.nodes << node;
    }
    return map;
}

} // namespace mx

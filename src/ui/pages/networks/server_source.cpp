// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/pages/networks/server_source.h"

#include <algorithm>
#include <utility>


#include "mx/services.h"
#include "ui/kit/address_privacy.h"
#include "ui/models/server_model.h"

namespace mx::ui {

ServerSource *ServerSource::of(NetworkService *net)
{
    static const QString name = QStringLiteral("mxServerSource");
    if (auto *s = net->findChild<ServerSource *>(name, Qt::FindDirectChildrenOnly))
        return s;
    auto *s = new ServerSource(net, net);
    s->setObjectName(name);
    return s;
}

ServerSource::ServerSource(NetworkService *net, QObject *parent) : QObject(parent), m_net(net)
{
    connect(net, &NetworkService::serversChanged, this, &ServerSource::markOld);
}

void ServerSource::markOld(Net n)
{
    if (n == Net::Unknown) {
        for (List &l : m_lists) l.old = true;
    } else {
        m_lists[n].old = true;
    }
    // [6.17] told once per turn of the event loop: a burst of changes (a plugin that says it for every row) is one read
    // (a queued call: tests deliver it with QCoreApplication::sendPostedEvents(source, QEvent::MetaCall))
    if (m_pending.isEmpty())
        QMetaObject::invokeMethod(this, &ServerSource::tellChanged, Qt::QueuedConnection);
    m_pending.insert(n);
}

void ServerSource::tellChanged()
{
    const QSet<Net> pending = std::exchange(m_pending, {});
    if (pending.contains(Net::Unknown)) {
        emit changed(Net::Unknown);
        return;
    }
    for (Net n : pending) emit changed(n);
}

ServerSource::List &ServerSource::fresh(Net n)
{
    List &l = m_lists[n];
    if (l.old) {
        l.old = false;
        ++m_reads;
        l.raw = m_net->servers(n);
        l.shown.clear();
        l.shown.reserve(l.raw.size());
        QStringList addresses;
        addresses.reserve(l.raw.size());
        for (ServerEntry &e : l.raw) {
            e.net = n;
            ServerEntry shown = ServerModel::shownServer(e);   // [rev2] the outside texts by the rule of mapText
            l.shown << shown;
            addresses << e.address;
        }
        l.forms = addressForms(addresses);
    }
    return l;
}

QList<ServerEntry> ServerSource::servers(Net n)
{
    return n == Net::Unknown ? QList<ServerEntry>() : fresh(n).shown;
}

QList<ServerEntry> ServerSource::raw(Net n)
{
    return n == Net::Unknown ? QList<ServerEntry>() : fresh(n).raw;
}

QList<ServerEntry> ServerSource::readNow(Net n)
{
    if (m_lists.contains(n))
        m_lists[n].old = true;
    return servers(n);
}

QStringList ServerSource::forms(Net n)
{
    return n == Net::Unknown ? QStringList() : fresh(n).forms;
}

QString ServerSource::withoutNetworkAddresses(Net n, const QString &text)
{
    // [6.17] as the tree's network row: the state words may hold a server's name ("Connected to %1"), outside text
    return hideAddresses() && !text.isEmpty() ? withoutAddressesInText(withoutAddressForms(text, forms(n))) : text;
}

QStringList ServerSource::pageForms()
{
    QStringList l;
    for (const NetworkStatus &s : m_net->networks()) l << forms(s.net);
    l.removeDuplicates();
    std::sort(l.begin(), l.end(), [](const QString &a, const QString &b) { return a.size() > b.size(); });
    return l;
}

} // namespace mx::ui

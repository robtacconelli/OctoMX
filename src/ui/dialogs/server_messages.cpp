// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/dialogs/server_messages.h"

#include <QtGui/QCloseEvent>
#include <QtWidgets/QVBoxLayout>

#include "mx/services.h"
#include "mx/map_limits.h"
#include "mx/settings_keys.h"
#include "ui/kit/address_privacy.h"
#include "ui/kit/core_text.h"
#include "ui/kit/plain_text.h"
#include "ui/kit/colors.h"
#include "ui/kit/icons.h"
#include "ui/kit/status_bar.h"
#include "ui/kit/scale.h"
#include "ui/models/server_model.h"
#include "ui/pages/networks/server_source.h"
#include "ui/pages/chat_view.h"

namespace mx::ui {

namespace {
constexpr int kKept = 1000;   // messages the window keeps (and shows)
}

ServerMessagesWindow::ServerMessagesWindow(mx::Core *core, Net net, const QString &serverId, QWidget *parent)
    : QWidget(parent, Qt::Window), m_core(core), m_servers(ServerSource::of(core->network())), m_net(net), m_serverId(serverId)
{
    setObjectName(QStringLiteral("serverMessagesWindow"));
    setAttribute(Qt::WA_DeleteOnClose);
    setWindowIcon(appIcon());
    updateTitle();
    auto *lay = new QVBoxLayout(this);
    lay->setContentsMargins(0, 0, 0, 0);
    lay->setSpacing(0);
    m_out = new ChatOutput(this);
    m_out->setObjectName(QStringLiteral("serverMessagesText"));
    m_out->setMaxLines(kKept);
    m_out->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::LinksAccessibleByMouse);   // no text cursor
    lay->addWidget(m_out, 1);
    m_status = new StatusBar(this);
    m_status->floatTab()->hide();
    lay->addWidget(m_status);

    const QByteArray g = core->settings()->value(keys::ui::dialogKey(QStringLiteral("serverMessages"))).toByteArray();
    if (g.isEmpty() || !restoreGeometry(g))
        resize(SS(520, 300));
    m_restored = true;

    for (const ServerMessage &m : core->network()->serverMessages(net))
        if (wants(m))
            m_messages << m;
    showAll();
    connect(core->network(), &NetworkService::serverMessageReceived, this, [this](const ServerMessage &m) {
        if (!wants(m)) return;
        m_messages << m;
        if (m_messages.size() > kKept) m_messages.removeFirst();
        append(m);
    });
    // [rev2] Hide Addresses switched while the window is open: the title and the messages again, at once
    connect(AddressPrivacy::instance(), &AddressPrivacy::changed, this, &ServerMessagesWindow::showAll);
    connect(Colors::instance(), &Colors::changed, m_out, &ChatOutput::applyColors);
    updateStatus();
}

void ServerMessagesWindow::updateTitle()
{
    QString title = tr("[%1] Server Messages").arg(netName(m_net));
    if (!m_serverId.isEmpty())
        title = tr("[%1] %2 - Server Messages").arg(netName(m_net), serverName(m_serverId, QString()));
    setWindowTitle(literalTitle(title));   // [iss-13] a server's name is outside text
}

// [6.17] a server's name as its row in the list and the tree has it (ServerModel::rowName, the rule of its network);
// a server that is no longer in the list by the name its message came with: while Hide Addresses is on hidden whole
// (without its row nothing says whether the name is one of ours that holds an ID: "rats peer 1a2b3c4d")
QString ServerMessagesWindow::serverName(const QString &serverId, const QString &name) const
{
    NetRow r;
    r.net = m_net;
    r.id = serverId;
    r.hasServer = true;
    for (const ServerEntry &e : m_servers->servers(m_net))
        if (e.id == serverId) {
            r.server = e;
            return ServerModel::rowName(r);
        }
    if (hideAddresses()) return shownAddress(oneLine(mapText(name)));
    r.server.net = m_net;
    r.server.id = serverId;
    r.server.name = name;
    return ServerModel::rowName(r);
}

QString ServerMessagesWindow::shown(const QString &outside) const
{
    // [rev2] a server's words: each line by the rule of mapText (one line, no direction marks or invisible characters,
    // at most kMapTextMax), and while Hide Addresses is on without an address: the addresses of the network's servers
    // (ServerSource::forms, read once per change of the list), then every address and host in the free text (a server
    // tells the user their own address: "your IP is ...")
    const QStringList forms = hideAddresses() ? m_servers->forms(m_net) : QStringList();
    QStringList lines = outside.split(QLatin1Char('\n'));
    for (QString &l : lines)
        l = withoutAddressesInText(withoutAddressForms(mapText(l), forms));
    return lines.join(QLatin1Char('\n'));
}

void ServerMessagesWindow::showAll()
{
    updateTitle();
    m_out->clearView();
    m_count = 0;
    for (const ServerMessage &m : std::as_const(m_messages)) append(m);
    if (m_count == 0)
        m_out->appendLine(tr("No messages from this server yet."), keys::colors::ChatTimestamp);
    updateStatus();
}

bool ServerMessagesWindow::wants(const ServerMessage &m) const
{
    return m.net == m_net && (m_serverId.isEmpty() || m.serverId == m_serverId);
}

void ServerMessagesWindow::append(const ServerMessage &m)
{
    if (m_count == 0)
        m_out->clearView();
    ++m_count;
    QList<Segment> segs;
    // servers send their MOTD in one burst: the time tells old from new lines
    const QDateTime t = m.time.isValid() ? m.time.toLocalTime() : QDateTime::currentDateTime();
    segs << Segment{t.toString(QStringLiteral("[hh:mm] ")), color(keys::colors::ChatTimestamp), QString(keys::colors::ChatTimestamp)};
    if (m_serverId.isEmpty() && !m.serverName.isEmpty())
        segs << Segment{QStringLiteral("%1: ").arg(serverName(m.serverId, m.serverName)), color(keys::colors::ChatSystem), QString(keys::colors::ChatSystem)};
    segs << Segment{shown(m.text), color(keys::colors::ChatMotd), QString(keys::colors::ChatMotd)};
    m_out->appendSegments(segs);
    updateStatus();
}

void ServerMessagesWindow::updateStatus()
{
    m_status->setFields({tr("%n message(s)", nullptr, m_count)});   // [qa-1] no "(s)"
}

int ServerMessagesWindow::lineCount() const
{
    return m_count;
}

QString ServerMessagesWindow::plainText() const
{
    return m_out->plainText();
}

void ServerMessagesWindow::closeEvent(QCloseEvent *e)
{
    m_core->settings()->setValue(keys::ui::dialogKey(QStringLiteral("serverMessages")), saveGeometry());
    QWidget::closeEvent(e);
}

void ServerMessagesWindow::moveEvent(QMoveEvent *e)
{
    QWidget::moveEvent(e);
    if (m_restored && isVisible())
        m_core->settings()->setValue(keys::ui::dialogKey(QStringLiteral("serverMessages")), saveGeometry());
}

void ServerMessagesWindow::resizeEvent(QResizeEvent *e)
{
    QWidget::resizeEvent(e);
    if (m_restored && isVisible())
        m_core->settings()->setValue(keys::ui::dialogKey(QStringLiteral("serverMessages")), saveGeometry());
}

} // namespace mx::ui

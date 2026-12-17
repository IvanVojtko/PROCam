// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause
#include "wificonnector.h"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusError>
#include <QDBusMetaType>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QPointer>

namespace {

const QString ConnmanService = QStringLiteral("net.connman");
const QString WifiTechnology = QStringLiteral("/net/connman/technology/wifi");
const QString ServiceRoot = QStringLiteral("/net/connman/service");

// The whole attempt, power to connected, before giving up.
const int AttemptTimeoutMs = 90000;
// Connman answers Connect once the network is up or has failed.
const int ConnectTimeoutMs = 60000;
// Wait for the service's Error after a failure before reading it.
const int ErrorSettleMs = 800;

struct StringPair
{
    QString key;
    QString value;
};

// Found by argument-dependent lookup from QtDBus' templates.
QDBusArgument &operator<<(QDBusArgument &argument, const StringPair &pair)
{
    argument.beginStructure();
    argument << pair.key << pair.value;
    argument.endStructure();
    return argument;
}

const QDBusArgument &operator>>(const QDBusArgument &argument, StringPair &pair)
{
    argument.beginStructure();
    argument >> pair.key >> pair.value;
    argument.endStructure();
    return argument;
}

} // namespace

Q_DECLARE_METATYPE(StringPair)
Q_DECLARE_METATYPE(QList<StringPair>)

WifiConnector::WifiConnector(QObject *parent)
    : QObject(parent)
{
    qDBusRegisterMetaType<StringPair>();
    qDBusRegisterMetaType<QList<StringPair>>();
    m_watchdog.setSingleShot(true);
    m_watchdog.setInterval(AttemptTimeoutMs);
    connect(&m_watchdog, &QTimer::timeout, this, [this]() {
        note(QStringLiteral("timeout"));
        finish(QStringLiteral("failed"));
    });
}

void WifiConnector::start(const QDBusMessage &request, const WifiLogic::Network &network)
{
    m_request = request;
    m_network = network;
    m_servicePath.clear();
    m_state.clear();
    m_error.clear();
    m_detail.clear();
    m_poweredNow = false;
    m_busy = true;
    ++m_run;
    m_watchdog.start();
    powerOn();
}

QDBusPendingCallWatcher *WifiConnector::callConnman(const QString &path, const QString &interface,
                                                    const QString &method, const QVariantList &arguments,
                                                    int timeoutMs)
{
    QDBusMessage call = QDBusMessage::createMethodCall(ConnmanService, path, interface, method);
    call.setArguments(arguments);
    return new QDBusPendingCallWatcher(QDBusConnection::systemBus().asyncCall(call, timeoutMs), this);
}

void WifiConnector::powerOn()
{
    QDBusPendingCallWatcher *watcher = callConnman(
                WifiTechnology, QStringLiteral("net.connman.Technology"), QStringLiteral("SetProperty"),
                QVariantList() << QStringLiteral("Powered") << QVariant::fromValue(QDBusVariant(true)), 10000);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, run = m_run](QDBusPendingCallWatcher *call) {
        call->deleteLater();
        if (!current(run))
            return;
        const QDBusPendingReply<> reply = *call;
        if (!reply.isError()) {
            // Wi-Fi was off: give the device a moment before scanning.
            note(QStringLiteral("power=on"));
            m_poweredNow = true;
            QTimer::singleShot(1500, this, [this, run = m_run]() { if (current(run)) scan(0); });
        } else if (reply.error().name() == QLatin1String("net.connman.Error.AlreadyEnabled")) {
            note(QStringLiteral("power=already"));
            scan(0);
        } else {
            note(QStringLiteral("power=") + reply.error().name());
            finish(QStringLiteral("failed"));
        }
    });
}

void WifiConnector::scan(int attempt)
{
    QDBusPendingCallWatcher *watcher = callConnman(
                WifiTechnology, QStringLiteral("net.connman.Technology"), QStringLiteral("Scan"),
                QVariantList(), 20000);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, attempt, run = m_run](QDBusPendingCallWatcher *call) {
        call->deleteLater();
        if (!current(run))
            return;
        const QDBusPendingReply<> reply = *call;
        if (reply.isError() && m_poweredNow && attempt < 6) {
            // Just switched on: Connman may not be ready to scan yet.
            QTimer::singleShot(1000, this, [this, attempt, run = m_run]() { if (current(run)) scan(attempt + 1); });
            return;
        }
        // A failed scan is not fatal: the network may still be known.
        note(QStringLiteral("scan=") + (reply.isError() ? reply.error().name() : QStringLiteral("ok")));
        addNetwork();
    });
}

void WifiConnector::addNetwork()
{
    // Service object names only, never their properties (see the class).
    QDBusPendingCallWatcher *watcher = callConnman(
                ServiceRoot, QStringLiteral("org.freedesktop.DBus.Introspectable"),
                QStringLiteral("Introspect"), QVariantList(), 10000);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, run = m_run](QDBusPendingCallWatcher *call) {
        call->deleteLater();
        if (!current(run))
            return;
        const QDBusPendingReply<QString> listing = *call;
        const QList<WifiLogic::ServiceNode> nodes = listing.isError()
                ? QList<WifiLogic::ServiceNode>() : WifiLogic::wifiNodes(listing.value());
        const QStringList visible = WifiLogic::visibleSecurities(nodes, m_network.ssid);
        const QString security = WifiLogic::connmanSecurity(m_network, visible);
        // How many Wi-Fi services Connman listed (or why not): tells a
        // network out of range from a listing that failed.
        note(listing.isError() ? QStringLiteral("list=") + listing.error().name()
                               : QStringLiteral("list=%1").arg(nodes.size()));
        note(QStringLiteral("visible=") + (visible.isEmpty() ? QStringLiteral("no") : visible.join(QLatin1Char(',')))
             + QStringLiteral(" security=") + security);

        QList<StringPair> settings;
        const QList<QPair<QString, QString>> pairs = WifiLogic::createSettings(m_network, security);
        for (const QPair<QString, QString> &pair : pairs)
            settings.append(StringPair { pair.first, pair.second });
        QDBusPendingCallWatcher *create = callConnman(
                    QStringLiteral("/"), QStringLiteral("net.connman.Manager"), QStringLiteral("CreateService"),
                    QVariantList() << QStringLiteral("wifi") << QString() << QString()
                                   << QVariant::fromValue(settings), 15000);
        const bool inRange = !visible.isEmpty();
        connect(create, &QDBusPendingCallWatcher::finished, this, [this, inRange, run = m_run](QDBusPendingCallWatcher *call) {
            call->deleteLater();
            if (!current(run))
                return;
            const QDBusPendingReply<QDBusObjectPath> reply = *call;
            if (reply.isError()) {
                note(QStringLiteral("add=") + reply.error().name());
                finish(QStringLiteral("failed"));
                return;
            }
            m_servicePath = reply.value().path();
            note(QStringLiteral("add=ok"));
            if (!inRange && !m_network.hidden) {
                // Saved with AutoConnect: Connman joins it when it is in range.
                finish(QStringLiteral("saved"));
                return;
            }
            connectService();
        });
    });
}

void WifiConnector::connectService()
{
    QDBusConnection::systemBus().connect(ConnmanService, m_servicePath, QStringLiteral("net.connman.Service"),
                                         QStringLiteral("PropertyChanged"), this,
                                         SLOT(servicePropertyChanged(QString,QDBusVariant)));
    QDBusPendingCallWatcher *watcher = callConnman(
                m_servicePath, QStringLiteral("net.connman.Service"), QStringLiteral("Connect"),
                QVariantList(), ConnectTimeoutMs);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, run = m_run](QDBusPendingCallWatcher *call) {
        call->deleteLater();
        if (!current(run))
            return;
        const QDBusPendingReply<> reply = *call;
        if (!reply.isError() || reply.error().name() == QLatin1String("net.connman.Error.AlreadyConnected")) {
            note(QStringLiteral("connect=ok"));
            finish(QStringLiteral("connected"));
            return;
        }
        const QString name = reply.error().name();
        if (name == QLatin1String("net.connman.Error.InProgress")) {
            // Someone else is connecting it: wait for its state.
            note(QStringLiteral("connect=in-progress"));
            return;
        }
        note(QStringLiteral("connect=") + name);
        const QString text = name + QLatin1Char(' ') + reply.error().message();
        QTimer::singleShot(ErrorSettleMs, this, [this, text, run = m_run]() {
            if (current(run))
                finish(WifiLogic::wrongPassword(m_error) || WifiLogic::wrongPassword(text)
                       ? QStringLiteral("wrong-password") : QStringLiteral("failed"));
        });
    });
}

void WifiConnector::servicePropertyChanged(const QString &name, const QDBusVariant &value)
{
    if (!m_busy)
        return;
    if (name == QLatin1String("Error")) {
        m_error = value.variant().toString();
    } else if (name == QLatin1String("State")) {
        m_state = value.variant().toString();
        if (m_state == QLatin1String("ready") || m_state == QLatin1String("online")) {
            finish(QStringLiteral("connected"));
        } else if (m_state == QLatin1String("failure")) {
            QTimer::singleShot(ErrorSettleMs, this, [this, run = m_run]() {
                if (current(run))
                    finish(WifiLogic::wrongPassword(m_error) ? QStringLiteral("wrong-password")
                                                             : QStringLiteral("failed"));
            });
        }
    }
}

void WifiConnector::note(const QString &text)
{
    m_detail.append(text);
}

void WifiConnector::finish(const QString &result)
{
    if (!m_busy)
        return;
    m_busy = false;
    m_watchdog.stop();
    if (!m_servicePath.isEmpty()) {
        QDBusConnection::systemBus().disconnect(ConnmanService, m_servicePath, QStringLiteral("net.connman.Service"),
                                                QStringLiteral("PropertyChanged"), this,
                                                SLOT(servicePropertyChanged(QString,QDBusVariant)));
    }
    if (!m_state.isEmpty() || !m_error.isEmpty())
        note(QStringLiteral("state=") + m_state + QStringLiteral(" error=") + m_error);
    // The detail goes to ProCam's capture log: never the password.
    QDBusConnection::sessionBus().send(m_request.createReply(
            QVariantList() << result << m_detail.join(QLatin1Char(' '))));
    m_request = QDBusMessage();
    m_network.password.clear();
    emit finished();
}

WifiService::WifiService(WifiConnector *connector, QObject *parent)
    : QDBusVirtualObject(parent)
    , m_connector(connector)
{
}

bool WifiService::handleMessage(const QDBusMessage &message, const QDBusConnection &connection)
{
    const QString interface = message.interface();
    const QString member = message.member();
    if (interface == QLatin1String("com.procam.wifi") && member == QLatin1String("Connect")) {
        if (message.signature() != QLatin1String("sssb")) {
            connection.send(message.createErrorReply(QDBusError::InvalidArgs,
                                                     QStringLiteral("Connect takes (ssid, password, kind, hidden)")));
            return true;
        }
        const QVariantList arguments = message.arguments();
        WifiLogic::Network network;
        network.ssid = arguments.at(0).toString();
        network.password = arguments.at(1).toString();
        network.kind = arguments.at(2).toString();
        network.hidden = arguments.at(3).toBool();
        if (m_connector->busy()) {
            connection.send(message.createReply(QVariantList() << QStringLiteral("busy") << QString()));
            return true;
        }
        const QString invalid = WifiLogic::validate(network);
        if (!invalid.isEmpty()) {
            connection.send(message.createReply(QVariantList() << QStringLiteral("invalid") << invalid));
            return true;
        }
        m_connector->start(message, network);
        return true;
    }
    if (interface == QLatin1String("org.freedesktop.Application")
            && (member == QLatin1String("Activate") || member == QLatin1String("Open")
                || member == QLatin1String("ActivateAction"))) {
        // Nothing to show: the helper has no window and only acts for ProCam.
        connection.send(message.createReply());
        return true;
    }
    connection.send(message.createErrorReply(QDBusError::UnknownMethod,
                                             QStringLiteral("No such method: %1.%2").arg(interface, member)));
    return true;
}

QString WifiService::introspect(const QString &) const
{
    return QStringLiteral(
        "  <interface name=\"com.procam.wifi\">\n"
        "    <method name=\"Connect\">\n"
        "      <arg name=\"ssid\" type=\"s\" direction=\"in\"/>\n"
        "      <arg name=\"password\" type=\"s\" direction=\"in\"/>\n"
        "      <arg name=\"kind\" type=\"s\" direction=\"in\"/>\n"
        "      <arg name=\"hidden\" type=\"b\" direction=\"in\"/>\n"
        "      <arg name=\"result\" type=\"s\" direction=\"out\"/>\n"
        "      <arg name=\"detail\" type=\"s\" direction=\"out\"/>\n"
        "    </method>\n"
        "  </interface>\n"
        "  <interface name=\"org.freedesktop.Application\">\n"
        "    <method name=\"Activate\">\n"
        "      <arg name=\"platform_data\" type=\"a{sv}\" direction=\"in\"/>\n"
        "    </method>\n"
        "    <method name=\"Open\">\n"
        "      <arg name=\"uris\" type=\"as\" direction=\"in\"/>\n"
        "      <arg name=\"platform_data\" type=\"a{sv}\" direction=\"in\"/>\n"
        "    </method>\n"
        "    <method name=\"ActivateAction\">\n"
        "      <arg name=\"action_name\" type=\"s\" direction=\"in\"/>\n"
        "      <arg name=\"parameter\" type=\"av\" direction=\"in\"/>\n"
        "      <arg name=\"platform_data\" type=\"a{sv}\" direction=\"in\"/>\n"
        "    </method>\n"
        "  </interface>\n");
}

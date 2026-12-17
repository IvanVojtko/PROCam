// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause
#ifndef PROCAM_WIFILOGIC_H
#define PROCAM_WIFILOGIC_H

// The Wi-Fi helper's decisions, without D-Bus: which network a QR code
// means, which Connman security to add it with, the settings for
// net.connman.Manager.CreateService and how to read a failure.
//
// The helper never lists Connman's services with their properties: for a
// caller in the privileged group those carry every saved password. It
// reads the service object names instead (introspection of
// /net/connman/service), which hold the network name in hex and the
// security: wifi_<device>_<ssid hex>_<mode>_<security>, or
// wifi_<device>_hidden_<bssid>_<mode>_<security> for a hidden network.

#include <QByteArray>
#include <QList>
#include <QPair>
#include <QRegularExpression>
#include <QString>
#include <QStringList>

namespace WifiLogic {

// What ProCam sends: WifiQr.parse() of the code. kind is "none", "wep",
// "wpa" (WPA/WPA2 personal) or "sae" (WPA3 personal).
struct Network {
    QString ssid;
    QString password;
    QString kind;
    bool hidden = false;
};

struct ServiceNode {
    QString name;      // object name under /net/connman/service
    QString ssidHex;   // empty for a hidden network
    QString security;  // none, wep, psk, ieee8021x, sae, ...
};

inline bool isHex(const QString &text)
{
    for (const QChar c : text) {
        if (!((c >= QLatin1Char('0') && c <= QLatin1Char('9'))
              || (c >= QLatin1Char('a') && c <= QLatin1Char('f'))
              || (c >= QLatin1Char('A') && c <= QLatin1Char('F'))))
            return false;
    }
    return !text.isEmpty();
}

// Empty when the network can be added, else why not.
inline QString validate(const Network &network)
{
    const QByteArray ssid = network.ssid.toUtf8();
    if (ssid.isEmpty() || ssid.size() > 32)
        return QStringLiteral("ssid-length");
    if (network.ssid.contains(QChar(0)) || network.password.contains(QChar(0)))
        return QStringLiteral("nul");
    const int length = network.password.size();
    if (network.kind == QLatin1String("none"))
        return QString();
    if (network.kind == QLatin1String("wpa")) {
        // A passphrase of 8 to 63 characters, or the 64 hex digit key.
        if ((length >= 8 && length <= 63) || (length == 64 && isHex(network.password)))
            return QString();
        return QStringLiteral("password-length");
    }
    if (network.kind == QLatin1String("sae"))
        return length >= 1 && length <= 128 ? QString() : QStringLiteral("password-length");
    if (network.kind == QLatin1String("wep"))
        return length > 0 ? QString() : QStringLiteral("password-length");
    // Enterprise networks need certificates and are set up in Settings.
    return QStringLiteral("kind");
}

inline QString ssidHex(const QString &ssid)
{
    return QString::fromLatin1(ssid.toUtf8().toHex());
}

// Wi-Fi service object names from Connman's introspection XML.
inline QList<ServiceNode> wifiNodes(const QString &introspectXml)
{
    QList<ServiceNode> nodes;
    static const QRegularExpression nodeName(QStringLiteral("<node\\s+name=\"(wifi_[A-Za-z0-9_]+)\""));
    QRegularExpressionMatchIterator it = nodeName.globalMatch(introspectXml);
    while (it.hasNext()) {
        const QString name = it.next().captured(1);
        const QStringList parts = name.split(QLatin1Char('_'));
        // wifi, device, ssid hex (or "hidden", bssid), mode, security
        if (parts.size() < 5)
            continue;
        ServiceNode node;
        node.name = name;
        node.security = parts.last();
        if (parts.at(2) != QLatin1String("hidden") && parts.size() == 5 && isHex(parts.at(2)))
            node.ssidHex = parts.at(2).toLower();
        nodes.append(node);
    }
    return nodes;
}

// Securities Connman shows for a network of this name (in range or saved).
inline QStringList visibleSecurities(const QList<ServiceNode> &nodes, const QString &ssid)
{
    const QString hex = ssidHex(ssid);
    QStringList securities;
    for (const ServiceNode &node : nodes) {
        if (node.ssidHex == hex && !securities.contains(node.security))
            securities.append(node.security);
    }
    return securities;
}

inline bool passwordSecurity(const QString &security)
{
    return security == QLatin1String("psk") || security == QLatin1String("psksae")
            || security == QLatin1String("sae");
}

// The Connman security to add the network with. The code's own type, unless
// Connman already shows the network under a related one: a WPA2/WPA3 router
// must be added under the security Connman uses for it, or Connman makes a
// second, never-seen network of the same name. An open code never turns
// into a password network and the other way round.
inline QString connmanSecurity(const Network &network, const QStringList &visible)
{
    QString own;
    if (network.kind == QLatin1String("none"))
        own = QStringLiteral("none");
    else if (network.kind == QLatin1String("wep"))
        own = QStringLiteral("wep");
    else if (network.kind == QLatin1String("wpa"))
        own = QStringLiteral("psk");
    else if (network.kind == QLatin1String("sae"))
        own = QStringLiteral("sae");
    if (visible.contains(own))
        return own;
    if (passwordSecurity(own)) {
        for (const QString &security : visible) {
            if (passwordSecurity(security))
                return security;
        }
    }
    return own;
}

// Settings for net.connman.Manager.CreateService (the keys Settings' "Add
// network" dialog sends).
inline QList<QPair<QString, QString>> createSettings(const Network &network, const QString &security)
{
    QList<QPair<QString, QString>> settings;
    settings.append(qMakePair(QStringLiteral("Name"), network.ssid));
    settings.append(qMakePair(QStringLiteral("Security"), security));
    if (security != QLatin1String("none"))
        settings.append(qMakePair(QStringLiteral("Passphrase"), network.password));
    if (network.hidden)
        settings.append(qMakePair(QStringLiteral("Hidden"), QStringLiteral("true")));
    settings.append(qMakePair(QStringLiteral("AutoConnect"), QStringLiteral("true")));
    return settings;
}

// Whether a Connman service error (its Error property, or a Connect error's
// name and message) means the password was refused.
inline bool wrongPassword(const QString &error)
{
    QString text = error.toLower();
    text.remove(QLatin1Char(' ')).remove(QLatin1Char('-')).remove(QLatin1Char('_'));
    return text.contains(QLatin1String("invalidkey")) || text.contains(QLatin1String("authfailed"));
}

} // namespace WifiLogic

#endif // PROCAM_WIFILOGIC_H

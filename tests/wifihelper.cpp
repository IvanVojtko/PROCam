// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause
#include "../wifi/wifilogic.h"
#undef NDEBUG
#include <cassert>

using namespace WifiLogic;

static Network network(const char *ssid, const char *password, const char *kind, bool hidden = false)
{
    Network n;
    n.ssid = QString::fromUtf8(ssid);
    n.password = QString::fromUtf8(password);
    n.kind = QString::fromLatin1(kind);
    n.hidden = hidden;
    return n;
}

int main()
{
    // Validation: name length in bytes, WPA passphrase or hex key, no
    // enterprise networks.
    assert(validate(network("Home", "12345678", "wpa")).isEmpty());
    assert(validate(network("Home", "1234567", "wpa")) == QLatin1String("password-length"));
    assert(validate(network("Home", QByteArray(63, 'a').constData(), "wpa")).isEmpty());
    assert(!validate(network("Home", QByteArray(64, 'x').constData(), "wpa")).isEmpty());
    assert(validate(network("Home", QByteArray(64, 'a').constData(), "wpa")).isEmpty());
    assert(validate(network("Free", "", "none")).isEmpty());
    assert(validate(network("New", "pw", "sae")).isEmpty());
    assert(validate(network("Old", "", "wep")) == QLatin1String("password-length"));
    assert(validate(network("Corp", "pw", "eap")) == QLatin1String("kind"));
    assert(validate(network("", "12345678", "wpa")) == QLatin1String("ssid-length"));
    assert(validate(network(QByteArray(33, 'n').constData(), "12345678", "wpa")) == QLatin1String("ssid-length"));
    // 11 two-byte characters are 22 bytes: fine; 17 are 34: too long.
    assert(validate(network("ččččččččččč", "12345678", "wpa")).isEmpty());
    assert(!validate(network("ččččččččččččččččč", "12345678", "wpa")).isEmpty());

    // Names in hex of their UTF-8 bytes, as Connman's object names have them.
    assert(ssidHex(QStringLiteral("procam-test-net")) == QLatin1String("70726f63616d2d746573742d6e6574"));
    assert(ssidHex(QString::fromUtf8("č")) == QLatin1String("c48d"));

    // Service object names from introspection (shape of the phone's reply).
    const QString xml = QStringLiteral(
        "<node><interface name=\"org.freedesktop.DBus.Introspectable\"/>"
        "<node name=\"wifi_5056a8072138_486f6d65_managed_psk\"/>"
        "<node name=\"wifi_5056a8072138_486f6d65_managed_sae\"/>"
        "<node name=\"wifi_5056a8072138_hidden_924732a4258d_managed_psk\"/>"
        "<node name=\"wifi_5056a8072138_46726565_managed_none\"/>"
        "<node name=\"cellular_244051234567890_context1\"/>"
        "<node name=\"vpn_88_212_47_159_sailfishos_org\"/>"
        "</node>");
    const QList<ServiceNode> nodes = wifiNodes(xml);
    assert(nodes.size() == 4);
    assert(nodes.at(0).ssidHex == QLatin1String("486f6d65") && nodes.at(0).security == QLatin1String("psk"));
    assert(nodes.at(2).ssidHex.isEmpty() && nodes.at(2).security == QLatin1String("psk"));
    assert(visibleSecurities(nodes, QStringLiteral("Home")) == (QStringList() << QStringLiteral("psk") << QStringLiteral("sae")));
    assert(visibleSecurities(nodes, QStringLiteral("Free")) == QStringList(QStringLiteral("none")));
    assert(visibleSecurities(nodes, QStringLiteral("Away")).isEmpty());

    // Security: the code's own, unless Connman shows the network under a
    // related password security; open and password networks never mix.
    const Network wpa = network("x", "12345678", "wpa");
    assert(connmanSecurity(wpa, QStringList()) == QLatin1String("psk"));
    assert(connmanSecurity(wpa, QStringList(QStringLiteral("psksae"))) == QLatin1String("psksae"));
    assert(connmanSecurity(wpa, QStringList(QStringLiteral("sae"))) == QLatin1String("sae"));
    assert(connmanSecurity(wpa, QStringList() << QStringLiteral("sae") << QStringLiteral("psk")) == QLatin1String("psk"));
    assert(connmanSecurity(network("x", "pw", "sae"), QStringList()) == QLatin1String("sae"));
    assert(connmanSecurity(network("x", "pw", "sae"), QStringList(QStringLiteral("psk"))) == QLatin1String("psk"));
    assert(connmanSecurity(network("x", "", "none"), QStringList(QStringLiteral("psk"))) == QLatin1String("none"));
    assert(connmanSecurity(wpa, QStringList(QStringLiteral("none"))) == QLatin1String("psk"));
    assert(connmanSecurity(network("x", "0123456789", "wep"), QStringList(QStringLiteral("wep"))) == QLatin1String("wep"));

    // CreateService settings: no passphrase for open networks, Hidden only
    // when set.
    typedef QPair<QString, QString> P;
    QList<P> s = createSettings(wpa, QStringLiteral("psksae"));
    assert(s == (QList<P>() << P(QStringLiteral("Name"), QStringLiteral("x"))
                            << P(QStringLiteral("Security"), QStringLiteral("psksae"))
                            << P(QStringLiteral("Passphrase"), QStringLiteral("12345678"))
                            << P(QStringLiteral("AutoConnect"), QStringLiteral("true"))));
    s = createSettings(network("Free", "", "none", true), QStringLiteral("none"));
    assert(s == (QList<P>() << P(QStringLiteral("Name"), QStringLiteral("Free"))
                            << P(QStringLiteral("Security"), QStringLiteral("none"))
                            << P(QStringLiteral("Hidden"), QStringLiteral("true"))
                            << P(QStringLiteral("AutoConnect"), QStringLiteral("true"))));

    // Refused passwords, however Connman words them.
    assert(wrongPassword(QStringLiteral("invalid-key")));
    assert(wrongPassword(QStringLiteral("auth-failed")));
    assert(wrongPassword(QStringLiteral("net.connman.Error.InvalidKey")));
    assert(!wrongPassword(QStringLiteral("connect-failed")));
    assert(!wrongPassword(QStringLiteral("net.connman.Error.OperationTimeout")));
    return 0;
}

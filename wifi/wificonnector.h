// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause
#ifndef PROCAM_WIFICONNECTOR_H
#define PROCAM_WIFICONNECTOR_H

#include "wifilogic.h"

#include <QDBusMessage>
#include <QDBusVariant>
#include <QDBusVirtualObject>
#include <QObject>
#include <QTimer>

class QDBusPendingCallWatcher;

// Adds a Wi-Fi network from a QR code and connects to it, for ProCam.
//
// Connman calls, each allowed by one of the helper's own sandbox
// permissions (wifi/sailjail/*.permission) and nothing else:
//   ProCamWifiPower   Technology.SetProperty / Scan on the Wi-Fi technology
//   ProCamWifiAdd     Manager.CreateService, introspection of the service
//                     list (object names only)
//   ProCamWifiConnect Service.Connect and the services' PropertyChanged
//                     signals (state and error; passwords come only in
//                     RestrictedPropertyChanged, which stays blocked)
// Connman lets only the privileged group make these calls, hence the
// helper's Privileged permission. It never asks Connman for service
// properties: for privileged callers those include every saved password.
class WifiConnector : public QObject
{
    Q_OBJECT
public:
    explicit WifiConnector(QObject *parent = nullptr);

    bool busy() const { return m_busy; }

    // Starts on a com.procam.wifi.Connect request; replies to it when done
    // with (result, detail). result: connected, saved (out of range; Connman
    // connects when it is), wrong-password, failed, busy, invalid.
    void start(const QDBusMessage &request, const WifiLogic::Network &network);

signals:
    void finished();

private slots:
    void servicePropertyChanged(const QString &name, const QDBusVariant &value);

private:
    QDBusPendingCallWatcher *callConnman(const QString &path, const QString &interface,
                                         const QString &method, const QVariantList &arguments,
                                         int timeoutMs);
    void powerOn();
    void scan(int attempt);
    void addNetwork();
    void connectService();
    bool current(int run) const { return m_busy && run == m_run; }
    void note(const QString &text);
    void finish(const QString &result);

    QDBusMessage m_request;
    WifiLogic::Network m_network;
    QString m_servicePath;
    QString m_state;
    QString m_error;
    QStringList m_detail;
    QTimer m_watchdog;
    bool m_busy = false;
    // Numbers the attempts: replies and timers of a finished one are ignored.
    int m_run = 0;
    bool m_poweredNow = false;
};

// The helper's object, /com/procam/wifi: com.procam.wifi.Connect for
// ProCam, and org.freedesktop.Application, which D-Bus activated Sailfish
// apps implement (no-ops here).
class WifiService : public QDBusVirtualObject
{
    Q_OBJECT
public:
    explicit WifiService(WifiConnector *connector, QObject *parent = nullptr);

    bool handleMessage(const QDBusMessage &message, const QDBusConnection &connection) override;
    QString introspect(const QString &path) const override;

private:
    WifiConnector *m_connector;
};

#endif // PROCAM_WIFICONNECTOR_H

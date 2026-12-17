// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause

// procam-wifi: ProCam's Wi-Fi helper. ProCam has no network permissions;
// when someone taps Connect on a Wi-Fi QR code, ProCam calls this helper
// (com.procam.wifi on the session bus, started by D-Bus activation through
// Sailjail, which asks the user for its permissions the first time). It has
// no window, does the one connection and quits.

#include "wificonnector.h"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QTimer>

Q_DECL_EXPORT int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    app.setOrganizationName(QStringLiteral("com.procam"));
    app.setApplicationName(QStringLiteral("wifi"));

    WifiConnector connector;
    WifiService service(&connector);
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.registerVirtualObject(QStringLiteral("/com/procam/wifi"), &service)) {
        qWarning("procam-wifi: cannot register /com/procam/wifi");
        return 1;
    }
    if (!bus.registerService(QStringLiteral("com.procam.wifi"))) {
        qWarning("procam-wifi: cannot own com.procam.wifi");
        return 1;
    }

    // Quit shortly after answering, or when started without a request.
    QTimer idle;
    idle.setSingleShot(true);
    idle.setInterval(60000);
    QObject::connect(&idle, &QTimer::timeout, &app, [&app, &connector, &idle]() {
        if (connector.busy())
            idle.start();
        else
            app.quit();
    });
    QObject::connect(&connector, &WifiConnector::finished, &app, [&idle]() {
        idle.start(2000);
    });
    idle.start();
    return app.exec();
}

#pragma once

#include <QObject>
#include <QString>

namespace carfish {

// Client for the privileged WiFi helper (WifiHelper, exported on the system
// bus as interface org.carfish.Helper1 at /org/carfish/Helper). On a stock
// Sailfish OS the app runs as the unprivileged device user, which connman won't
// let manage WiFi, so the actual connman connect + routing happens in the root
// helper. See docs/dbus-helper.md.
class WifiJoiner : public QObject
{
    Q_OBJECT
public:
    // service: the bus name the helper owns (see system/wifihelper.h).
    explicit WifiJoiner(QObject *parent = nullptr,
                        const QString &service = QStringLiteral("org.carfish.Helper"));

    void join(const QString &ssid, const QString &passphrase, const QString &bssid);
    void cancel();

signals:
    void joined(const QString &localAddress);
    void failed(const QString &reason);
    void log(const QString &line);

private slots:
    void onJoined(const QString &localAddress);
    void onFailed(const QString &reason);
    void onLog(const QString &line);

private:
    QString m_service;
};

} // namespace carfish

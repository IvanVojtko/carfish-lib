#include "carfish/wifijoiner.h"

#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusMessage>
#include <QDBusPendingCall>

namespace carfish {

static const QString kPath = QStringLiteral("/org/carfish/Helper");
static const QString kIface = QStringLiteral("org.carfish.Helper1");

WifiJoiner::WifiJoiner(QObject *parent, const QString &service)
    : QObject(parent)
    , m_service(service)
{
    QDBusConnection bus = QDBusConnection::systemBus();
    bus.connect(m_service, kPath, kIface, QStringLiteral("Joined"), this, SLOT(onJoined(QString)));
    bus.connect(m_service, kPath, kIface, QStringLiteral("Failed"), this, SLOT(onFailed(QString)));
    bus.connect(m_service, kPath, kIface, QStringLiteral("Log"), this, SLOT(onLog(QString)));
}

void WifiJoiner::join(const QString &ssid, const QString &passphrase, const QString &bssid)
{
    QDBusInterface helper(m_service, kPath, kIface, QDBusConnection::systemBus());
    // The helper's Join returns at once (it starts the connect and reports the
    // result via the Joined/Failed signals). If the helper is missing this call
    // errors and we say so.
    const QDBusMessage r = helper.call(QStringLiteral("Join"), ssid, passphrase, bssid);
    if (r.type() == QDBusMessage::ErrorMessage) {
        emit failed(QStringLiteral("WiFi helper unavailable: %1 — is the helper service (%2) running?")
                        .arg(r.errorMessage(), m_service));
    }
}

void WifiJoiner::cancel()
{
    QDBusInterface helper(m_service, kPath, kIface, QDBusConnection::systemBus());
    helper.asyncCall(QStringLiteral("Release"));
}

void WifiJoiner::onJoined(const QString &localAddress) { emit joined(localAddress); }
void WifiJoiner::onFailed(const QString &reason) { emit failed(reason); }
void WifiJoiner::onLog(const QString &line) { emit log(line); }

} // namespace carfish

#include "carfish/usbgadgetclient.h"

#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusMessage>
#include <QDBusPendingCall>

namespace carfish {

static const QString kPath = QStringLiteral("/org/carfish/Usb");
static const QString kIface = QStringLiteral("org.carfish.Usb1");

UsbGadgetClient::UsbGadgetClient(QObject *parent, const QString &service)
    : QObject(parent)
    , m_service(service)
{
    QDBusConnection bus = QDBusConnection::systemBus();
    bus.connect(m_service, kPath, kIface, QStringLiteral("Ready"), this, SIGNAL(ready(QString)));
    bus.connect(m_service, kPath, kIface, QStringLiteral("Failed"), this, SIGNAL(failed(QString)));
    bus.connect(m_service, kPath, kIface, QStringLiteral("Log"), this, SIGNAL(log(QString)));
    // StartRequested carries (model, serial) on the bus; we forward only the
    // model. Qt D-Bus matches on the signal name and drops the trailing arg.
    bus.connect(m_service, kPath, kIface, QStringLiteral("StartRequested"),
                this, SIGNAL(startRequested(QString)));
}

UsbGadgetClient::~UsbGadgetClient()
{
    stop();
}

void UsbGadgetClient::start()
{
    if (m_started)
        return;
    m_started = true;
    QDBusInterface usb(m_service, kPath, kIface, QDBusConnection::systemBus());
    usb.asyncCall(QStringLiteral("Start"));
}

void UsbGadgetClient::stop()
{
    if (!m_started)
        return;
    m_started = false;
    QDBusInterface usb(m_service, kPath, kIface, QDBusConnection::systemBus());
    usb.asyncCall(QStringLiteral("Stop"));
}

} // namespace carfish

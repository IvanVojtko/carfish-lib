#include "carfish/mirrorlinkgadgetclient.h"

#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusMessage>
#include <QDBusPendingCall>

namespace carfish {

static const QString kPath = QStringLiteral("/org/carfish/MirrorLink");
static const QString kIface = QStringLiteral("org.carfish.MirrorLink1");

MirrorLinkGadgetClient::MirrorLinkGadgetClient(QObject *parent, const QString &service)
    : QObject(parent)
    , m_service(service)
{
    QDBusConnection bus = QDBusConnection::systemBus();
    bus.connect(m_service, kPath, kIface, QStringLiteral("Ready"), this, SIGNAL(ready(QString,QString)));
    bus.connect(m_service, kPath, kIface, QStringLiteral("CarAddress"), this, SIGNAL(carAddress(QString)));
    bus.connect(m_service, kPath, kIface, QStringLiteral("UsbCommand"), this, SIGNAL(usbCommand(QString)));
    bus.connect(m_service, kPath, kIface, QStringLiteral("BusState"), this, SIGNAL(busState(QString)));
    bus.connect(m_service, kPath, kIface, QStringLiteral("NoUsbHost"), this, SIGNAL(noUsbHost()));
    bus.connect(m_service, kPath, kIface, QStringLiteral("Failed"), this, SIGNAL(failed(QString)));
    bus.connect(m_service, kPath, kIface, QStringLiteral("Log"), this, SIGNAL(log(QString)));
}

MirrorLinkGadgetClient::~MirrorLinkGadgetClient()
{
    stop();
}

void MirrorLinkGadgetClient::start()
{
    if (m_started)
        return;
    m_started = true;
    QDBusInterface gadget(m_service, kPath, kIface, QDBusConnection::systemBus());
    gadget.asyncCall(QStringLiteral("Start"));
}

void MirrorLinkGadgetClient::stop()
{
    if (!m_started)
        return;
    m_started = false;
    QDBusInterface gadget(m_service, kPath, kIface, QDBusConnection::systemBus());
    gadget.asyncCall(QStringLiteral("Stop"));
}

} // namespace carfish

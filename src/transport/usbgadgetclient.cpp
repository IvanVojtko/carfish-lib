#include "carfish/usbgadgetclient.h"

#include <QDBusConnection>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>

namespace carfish {

static const QString kPath = QStringLiteral("/org/carfish/Usb");
static const QString kIface = QStringLiteral("org.carfish.Usb1");

UsbGadgetClient::UsbGadgetClient(QObject *parent, const QString &service)
    : QObject(parent)
    , m_service(service)
{
    QDBusConnection bus = QDBusConnection::systemBus();
    bus.connect(m_service, kPath, kIface, QStringLiteral("Ready"), this, SIGNAL(ready(QString)));
    bus.connect(m_service, kPath, kIface, QStringLiteral("Unasked"), this, SIGNAL(unasked(QString)));
    bus.connect(m_service, kPath, kIface, QStringLiteral("Retracted"), this, SIGNAL(retracted(QString)));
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
    // By message: a QDBusInterface asks the helper to describe itself first,
    // and blocks until it does.
    const QDBusPendingCall call = QDBusConnection::systemBus().asyncCall(
        QDBusMessage::createMethodCall(m_service, kPath, kIface, QStringLiteral("Start")));
    auto *w = new QDBusPendingCallWatcher(call, this);
    connect(w, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *w) {
        w->deleteLater();
        if (!w->isError() || !m_started)
            return;
        // Slow is not refused: its signals tell how it went.
        if (w->error().type() == QDBusError::NoReply || w->error().type() == QDBusError::Timeout)
            return;
        m_started = false; // nothing of ours runs there, so nothing to stop
        emit failed(QStringLiteral("USB helper unavailable: %1 — is the helper service (%2) running?")
                        .arg(w->error().message(), m_service));
    });
}

void UsbGadgetClient::carAnswered()
{
    if (!m_started)
        return;
    QDBusConnection::systemBus().asyncCall(
        QDBusMessage::createMethodCall(m_service, kPath, kIface, QStringLiteral("CarAnswered")));
}

void UsbGadgetClient::stop()
{
    if (!m_started)
        return;
    m_started = false;
    QDBusConnection::systemBus().asyncCall(
        QDBusMessage::createMethodCall(m_service, kPath, kIface, QStringLiteral("Stop")));
}

} // namespace carfish

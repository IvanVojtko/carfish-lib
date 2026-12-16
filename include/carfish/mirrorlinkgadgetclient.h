#pragma once

#include <QObject>
#include <QString>

namespace carfish {

// App-side proxy for the privileged MirrorLink USB bring-up (MirrorLinkGadget,
// exported on the system bus as interface org.carfish.MirrorLink1 at
// /org/carfish/MirrorLink). MirrorLink runs over an IP network on the USB
// cable: the helper turns the phone's USB gadget into a CDC-NCM network
// adapter, gives the phone its address and serves the car one by DHCP — all
// of which needs root. The application then runs a MirrorLinkSession on the
// address ready() reports. See docs/transport-mirrorlink.md.
class MirrorLinkGadgetClient : public QObject
{
    Q_OBJECT
public:
    // service: the bus name the helper owns (see system/mirrorlinkgadget.h).
    explicit MirrorLinkGadgetClient(QObject *parent = nullptr,
                                    const QString &service = QStringLiteral("org.carfish.Helper"));
    ~MirrorLinkGadgetClient() override;

    void start(); // switch the USB gadget to the MirrorLink network
    void stop();  // tear down and restore the normal USB mode

signals:
    // The network is up: the interface name (e.g. "usb0") and the phone's
    // address on it, for MirrorLinkSession::Config.
    void ready(const QString &interface, const QString &address);
    // The car took an address: it is on the network now
    // (MirrorLinkSession::announce()).
    void carAddress(const QString &address);
    // The car sent the MirrorLink USB command: it is a MirrorLink head unit of
    // that version ("1.1").
    void usbCommand(const QString &version);
    void failed(const QString &reason);
    void log(const QString &line);

private:
    QString m_service;
    bool m_started = false;
};

} // namespace carfish
